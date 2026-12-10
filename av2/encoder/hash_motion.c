/*
 * Copyright (c) 2021, Alliance for Open Media. All rights reserved
 *
 * This source code is subject to the terms of the BSD 3-Clause Clear License
 * and the Alliance for Open Media Patent License 1.0. If the BSD 3-Clause Clear
 * License was not distributed with this source code in the LICENSE file, you
 * can obtain it at aomedia.org/license/software-license/bsd-3-c-c/.  If the
 * Alliance for Open Media Patent License 1.0 was not distributed with this
 * source code in the PATENTS file, you can obtain it at
 * aomedia.org/license/patent-license/.
 */

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "config/av2_rtcd.h"

#include "avm_dsp/avm_dsp_common.h"
#include "avm_mem/avm_mem.h"
#include "av2/encoder/hash.h"
#include "av2/encoder/hash_motion.h"

#define kSrcBits 16
// Each of the NUM_INTRABC_HASH_BLOCK_SIZES supported block sizes (4, 8, 16, 32)
// has its own set of 1 << kSrcBits buckets, indexed by the return value of
// hash_block_size_to_index().
#define kBucketsPerBlockSize (1u << kSrcBits)
#define kMaxCandidatesPerHashBucket 256u

// The hash value (hash_value1) consists of two parts: the upper bits encode the
// block size index and the lower 16 bits encode the CRC-32C bucket index.
static int hash_block_size_to_index(int block_size) {
  switch (block_size) {
    case 4: return 0;
    case 8: return 1;
    case 16: return 2;
    case 32: return 3;
    default: return -1;
  }
}

static INLINE uint32_t get_xor_hash_value_hbd(uint16_t a, uint16_t b,
                                              uint16_t c, uint16_t d) {
  // Pack the lower 8 bits of each pixel into 32 bits, XORed with its upper 8
  // bits so no high bit-depth information is discarded. For 8-bit inputs
  // (upper byte 0), this is identical to packing the four bytes directly.
  return (((uint32_t)(a ^ (a >> 8)) & 0xffu) << 24) |
         (((uint32_t)(b ^ (b >> 8)) & 0xffu) << 16) |
         (((uint32_t)(c ^ (c >> 8)) & 0xffu) << 8) |
         ((uint32_t)(d ^ (d >> 8)) & 0xffu);
}

void av2_hash_table_init(IntraBCHashInfo *intrabc_hash_info) {
  if (!intrabc_hash_info->crc_initialized) {
    av2_crc32c_calculator_init(&intrabc_hash_info->crc_calculator);
    intrabc_hash_info->crc_initialized = 1;
  }
}

static void hash_table_destroy(hash_table *p_hash_table) {
  for (int i = 0; i < NUM_INTRABC_HASH_BLOCK_SIZES; i++) {
    avm_free(p_hash_table->bucket_count[i]);
    avm_free(p_hash_table->bucket_start[i]);
    avm_free(p_hash_table->block_hashes[i]);
  }
  memset(p_hash_table, 0, sizeof(*p_hash_table));
}

// Empties the table. The buffers are kept for the next frame.
static void hash_table_clear(hash_table *p_hash_table) {
  for (int i = 0; i < NUM_INTRABC_HASH_BLOCK_SIZES; i++) {
    if (p_hash_table->bucket_count[i] == NULL) continue;
    memset(p_hash_table->bucket_count[i], 0,
           kBucketsPerBlockSize * sizeof(*p_hash_table->bucket_count[i]));
  }
}

static void free_tile_tables(IntraBCHashInfo *intrabc_hash_info) {
  for (int i = 0; i < intrabc_hash_info->num_tile_tables; i++) {
    hash_table_destroy(&intrabc_hash_info->tile_tables[i]);
  }
  avm_free(intrabc_hash_info->tile_tables);
  intrabc_hash_info->tile_tables = NULL;
  intrabc_hash_info->num_tile_tables = 0;
  intrabc_hash_info->table_cols = 0;
  intrabc_hash_info->table_rows = 0;
  intrabc_hash_info->tile_cols_per_table = 0;
  intrabc_hash_info->tile_rows_per_table = 0;
}

bool av2_hash_tables_create(IntraBCHashInfo *intrabc_hash_info,
                            int num_tables) {
  if (num_tables <= 0) return false;
  if (intrabc_hash_info->num_tile_tables != num_tables) {
    free_tile_tables(intrabc_hash_info);
    intrabc_hash_info->tile_tables = (hash_table *)avm_calloc(
        (size_t)num_tables, sizeof(*intrabc_hash_info->tile_tables));
    if (intrabc_hash_info->tile_tables == NULL) return false;
    intrabc_hash_info->num_tile_tables = num_tables;
  }
  for (int i = 0; i < num_tables; i++) {
    hash_table_clear(&intrabc_hash_info->tile_tables[i]);
  }
  return true;
}

void av2_hash_free_frame_buffers(IntraBCHashInfo *intrabc_hash_info) {
  for (int i = 0; i < 2; i++) {
    avm_free(intrabc_hash_info->frame_hash_buffer[i]);
    intrabc_hash_info->frame_hash_buffer[i] = NULL;
    intrabc_hash_info->frame_hash_buffer_size[i] = 0;
  }
  intrabc_hash_info->frame_hash_width = 0;
  intrabc_hash_info->frame_hash_height = 0;
}

void av2_hash_tables_destroy(IntraBCHashInfo *intrabc_hash_info) {
  free_tile_tables(intrabc_hash_info);
  av2_hash_free_frame_buffers(intrabc_hash_info);
}

// Makes room for the buckets of one block size, if it has none yet. Only the
// block sizes that get built have buckets.
static bool hash_table_reserve_buckets(hash_table *p_hash_table,
                                       int size_index) {
  if (p_hash_table->bucket_count[size_index] != NULL) return true;
  p_hash_table->bucket_count[size_index] = (uint16_t *)avm_calloc(
      kBucketsPerBlockSize, sizeof(*p_hash_table->bucket_count[size_index]));
  p_hash_table->bucket_start[size_index] = (uint32_t *)avm_malloc(
      kBucketsPerBlockSize * sizeof(*p_hash_table->bucket_start[size_index]));
  if (p_hash_table->bucket_count[size_index] == NULL ||
      p_hash_table->bucket_start[size_index] == NULL) {
    avm_free(p_hash_table->bucket_count[size_index]);
    avm_free(p_hash_table->bucket_start[size_index]);
    p_hash_table->bucket_count[size_index] = NULL;
    p_hash_table->bucket_start[size_index] = NULL;
    return false;
  }
  return true;
}

// Makes sure block_hashes[size_index] has room for at least size entries. Its
// old entries are lost even when the function fails.
static bool hash_table_reserve_block_hashes(hash_table *p_hash_table,
                                            int size_index, uint32_t size) {
  if (size <= p_hash_table->block_hashes_size[size_index]) return true;
  avm_free(p_hash_table->block_hashes[size_index]);
  p_hash_table->block_hashes[size_index] = (block_hash *)avm_malloc(
      (size_t)size * sizeof(*p_hash_table->block_hashes[size_index]));
  if (p_hash_table->block_hashes[size_index] == NULL) {
    p_hash_table->block_hashes_size[size_index] = 0;
    return false;
  }
  p_hash_table->block_hashes_size[size_index] = size;
  return true;
}

static INLINE void add_to_bucket_count(uint16_t *count, uint32_t n) {
  const uint32_t sum = (uint32_t)*count + n;
  *count = (uint16_t)AVMMIN(sum, kMaxCandidatesPerHashBucket);
}

int32_t av2_hash_table_count(const hash_table *p_hash_table,
                             uint32_t hash_value) {
  const uint32_t size_index = hash_value >> kSrcBits;
  if (size_index >= NUM_INTRABC_HASH_BLOCK_SIZES) return 0;
  const uint16_t *const bucket_count = p_hash_table->bucket_count[size_index];
  if (bucket_count == NULL) return 0;
  return bucket_count[hash_value & (kBucketsPerBlockSize - 1u)];
}

const block_hash *av2_hash_get_first_block_hash(const hash_table *p_hash_table,
                                                uint32_t hash_value) {
  assert(av2_hash_table_count(p_hash_table, hash_value) > 0);
  const uint32_t size_index = hash_value >> kSrcBits;
  const uint32_t bucket = hash_value & (kBucketsPerBlockSize - 1u);
  const block_hash *const block_hashes = p_hash_table->block_hashes[size_index];
  return &block_hashes[p_hash_table->bucket_start[size_index][bucket]];
}

// Hashes width 2x2 blocks in a row, the first one at (x, y).
static void hash_2x2_row(const YV12_BUFFER_CONFIG *picture, int x, int y,
                         int width, uint32_t *dst) {
  const int stride = picture->y_stride;
  const uint16_t *const top = picture->y_buffer + (size_t)y * stride + x;
  const uint16_t *const bottom = top + stride;
  for (int i = 0; i < width; i++) {
    dst[i] =
        get_xor_hash_value_hbd(top[i], top[i + 1], bottom[i], bottom[i + 1]);
  }
}

// A 4x4 hash at row y reads the 2x2 rows y and y + 2, and an 8x8 hash the 4x4
// rows y and y + 4. The pass keeps only the rows it still needs.
#define kRingRows2x2 3
#define kRingRows4x4 5

bool av2_generate_block_8x8_hash_value(IntraBCHashInfo *intrabc_hash_info,
                                       const YV12_BUFFER_CONFIG *picture,
                                       const IntraBCHashRegion *region,
                                       uint32_t *hash_4x4, uint32_t *hash_8x8,
                                       int pic_block_hash_stride) {
  const int x_start = region->x_start;
  const int y_start = region->y_start;
  const int width = region->x_end - x_start;
  const int height = region->y_end - y_start;
  const int width_4x4 = width - 3;
  const int height_4x4 = height - 3;
  const int width_8x8 = width - 7;
  // Without the 4x4 table only 8x8 hashes are written.
  const int min_size = hash_4x4 != NULL ? 4 : 8;
  if (width < min_size || height < min_size) return true;

  // The 4x4 rows only need the ring when hash_4x4 does not hold them.
  const int ring_rows = kRingRows2x2 + (hash_4x4 != NULL ? 0 : kRingRows4x4);
  uint32_t *const ring =
      (uint32_t *)avm_malloc(sizeof(*ring) * (size_t)width * ring_rows);
  if (ring == NULL) return false;
  uint32_t *const rows_2x2 = ring;
  // The 4x4 rows go to hash_4x4 instead when the caller needs all of them.
  uint32_t *rows_4x4 = ring + (size_t)kRingRows2x2 * width;
  int rows_4x4_stride = width;
  int num_rows_4x4 = kRingRows4x4;
  if (hash_4x4 != NULL) {
    rows_4x4 = hash_4x4 + (size_t)y_start * pic_block_hash_stride + x_start;
    rows_4x4_stride = pic_block_hash_stride;
    num_rows_4x4 = height_4x4;
  }
  uint32_t *const out_8x8 =
      hash_8x8 + (size_t)y_start * pic_block_hash_stride + x_start;
  CRC32C *const calc = &intrabc_hash_info->crc_calculator;

  hash_2x2_row(picture, x_start, y_start, width - 1, rows_2x2);
  hash_2x2_row(picture, x_start, y_start + 1, width - 1, rows_2x2 + width);
  int r2_top = 0;
  int r2_bot = 2;
  int r4_cur = 0;
  int r4_top = 0;
  for (int y = 0; y < height_4x4; y++) {
    uint32_t *const next_2x2 = rows_2x2 + (size_t)r2_bot * width;
    hash_2x2_row(picture, x_start, y_start + y + 2, width - 1, next_2x2);
    uint32_t *const row_4x4 = rows_4x4 + (size_t)r4_cur * rows_4x4_stride;
    av2_combine_block_hashes(calc, rows_2x2 + (size_t)r2_top * width, next_2x2,
                             row_4x4, width_4x4, 2);
    if (y >= 4) {
      if (width_8x8 > 0) {
        const uint32_t *const top_4x4 =
            rows_4x4 + (size_t)r4_top * rows_4x4_stride;
        av2_combine_block_hashes(
            calc, top_4x4, row_4x4,
            out_8x8 + (size_t)(y - 4) * pic_block_hash_stride, width_8x8, 4);
      }
      if (++r4_top == num_rows_4x4) r4_top = 0;
    }
    if (++r2_top == kRingRows2x2) r2_top = 0;
    if (++r2_bot == kRingRows2x2) r2_bot = 0;
    if (++r4_cur == num_rows_4x4) r4_cur = 0;
  }
  avm_free(ring);
  return true;
}

void av2_generate_block_hash_value(IntraBCHashInfo *intrabc_hash_info,
                                   const IntraBCHashRegion *region,
                                   int block_size,
                                   const uint32_t *src_pic_block_hash,
                                   uint32_t *dst_pic_block_hash,
                                   int pic_block_hash_stride) {
  const int x_end = region->x_end - block_size + 1;
  const int y_end = region->y_end - block_size + 1;
  if (x_end <= region->x_start || y_end <= region->y_start) return;
  const int sub_size = block_size >> 1;
  const int row_width = x_end - region->x_start;
  const size_t sub_row_offset = (size_t)sub_size * pic_block_hash_stride;

  // Build up a bigger block from 4 smaller, non-overlapping source block
  // hashes, and compute its hash.
  for (int y_pos = region->y_start; y_pos < y_end; y_pos++) {
    const size_t pos = (size_t)y_pos * pic_block_hash_stride + region->x_start;
    av2_combine_block_hashes(&intrabc_hash_info->crc_calculator,
                             src_pic_block_hash + pos,
                             src_pic_block_hash + pos + sub_row_offset,
                             dst_pic_block_hash + pos, row_width, sub_size);
  }
}

// Adds the blocks of one block size that lie inside region to the table. The
// counts of that block size must be zero on entry, as av2_hash_tables_create()
// leaves them. On return they hold the number of entries in each bucket.
bool av2_add_to_hash_map_by_row_with_precal_data(
    hash_table *p_hash_table, const uint32_t *pic_hash, int pic_hash_stride,
    const IntraBCHashRegion *region, int block_size) {
  const int x_start = region->x_start;
  const int y_start = region->y_start;
  const int x_end = region->x_end - block_size + 1;
  const int y_end = region->y_end - block_size + 1;

  const int size_index = hash_block_size_to_index(block_size);
  assert(size_index >= 0);
  const uint32_t crc_mask = kBucketsPerBlockSize - 1u;
  int step = block_size;
  int x_offset = 0;
  int y_offset = 0;

  // No block of this size fits in the region.
  if (x_end <= x_start || y_end <= y_start) return true;
  if (!hash_table_reserve_buckets(p_hash_table, size_index)) return false;
  uint16_t *const bucket_count = p_hash_table->bucket_count[size_index];
  uint32_t *const bucket_start = p_hash_table->bucket_start[size_index];

  // Count the blocks per bucket in raster order, collapsing flat runs into a
  // single update and capping each bucket at kMaxCandidatesPerHashBucket (256).
  for (int y_pos = y_start; y_pos < y_end; y_pos++) {
    const uint32_t *const row_hash = pic_hash + (size_t)y_pos * pic_hash_stride;
    uint32_t bucket = row_hash[x_start] & crc_mask;
    uint32_t run = 0;
    for (int x_pos = x_start; x_pos < x_end; x_pos++) {
      const uint32_t curr_bucket = row_hash[x_pos] & crc_mask;
      if (curr_bucket != bucket) {
        add_to_bucket_count(&bucket_count[bucket], run);
        bucket = curr_bucket;
        run = 0;
      }
      run++;
    }
    add_to_bucket_count(&bucket_count[bucket], run);
  }

  // Prefix sum bucket counts to lay out contiguous flat storage.
  uint32_t num_block_hashes = 0;
  for (uint32_t i = 0; i <= crc_mask; i++) {
    bucket_start[i] = num_block_hashes;
    num_block_hashes += bucket_count[i];
    bucket_count[i] = 0;
  }
  if (!hash_table_reserve_block_hashes(p_hash_table, size_index,
                                       num_block_hashes)) {
    return false;
  }
  block_hash *const block_hashes = p_hash_table->block_hashes[size_index];

  // Explore the region hierarchically from coarse steps (block_size) down to
  // step 2 so capped buckets keep spatially dispersed candidates with minimal
  // overlap. Every candidate coordinate in [x_start, x_end) x [y_start, y_end)
  // is visited exactly once.
  while (step > 1) {
    for (int x_pos = x_start + x_offset; x_pos < x_end; x_pos += step) {
      for (int y_pos = y_start + y_offset; y_pos < y_end; y_pos += step) {
        const uint32_t h = pic_hash[(size_t)y_pos * pic_hash_stride + x_pos];
        const uint32_t bucket = h & crc_mask;
        const uint32_t count = bucket_count[bucket];
        assert(count <= kMaxCandidatesPerHashBucket);
        if (count == kMaxCandidatesPerHashBucket) continue;

        block_hash *const curr_block_hash =
            &block_hashes[bucket_start[bucket] + count];
        assert(x_pos >= 0 && x_pos <= UINT16_MAX && y_pos >= 0 &&
               y_pos <= UINT16_MAX);
        curr_block_hash->x = (uint16_t)x_pos;
        curr_block_hash->y = (uint16_t)y_pos;
        curr_block_hash->hash_value2 = h;
        bucket_count[bucket] = (uint16_t)(count + 1u);
      }
    }

    if (x_offset == 0 && y_offset == 0) {
      x_offset = step / 2;
    } else if (x_offset == step / 2 && y_offset == 0) {
      x_offset = 0;
      y_offset = step / 2;
    } else if (x_offset == 0 && y_offset == step / 2) {
      x_offset = step / 2;
    } else {
      assert(x_offset == step / 2 && y_offset == step / 2);
      step /= 2;
      x_offset = step / 2;
      y_offset = 0;
    }
  }

  return true;
}

int av2_hash_is_horizontal_perfect(const YV12_BUFFER_CONFIG *picture,
                                   int block_size, int x_start, int y_start) {
  const int stride = picture->y_stride;
  const uint16_t *p = picture->y_buffer + y_start * stride + x_start;

  for (int i = 0; i < block_size; i++) {
    for (int j = 1; j < block_size; j++) {
      if (p[j] != p[0]) {
        return 0;
      }
    }
    p += stride;
  }

  return 1;
}

int av2_hash_is_vertical_perfect(const YV12_BUFFER_CONFIG *picture,
                                 int block_size, int x_start, int y_start) {
  const int stride = picture->y_stride;
  const uint16_t *p = picture->y_buffer + y_start * stride + x_start;

  for (int i = 0; i < block_size; i++) {
    for (int j = 1; j < block_size; j++) {
      if (p[j * stride + i] != p[i]) {
        return 0;
      }
    }
  }
  return 1;
}

void av2_get_block_hash_value(IntraBCHashInfo *intrabc_hash_info,
                              const uint16_t *y_src, int stride, int block_size,
                              uint32_t *hash_value1, uint32_t *hash_value2) {
  const int size_index = hash_block_size_to_index(block_size);
  assert(size_index >= 0);
  const uint32_t add_value = (uint32_t)size_index << kSrcBits;
  const uint32_t crc_mask = kBucketsPerBlockSize - 1u;

  CRC32C *const calc = &intrabc_hash_info->crc_calculator;
  uint32_t **const buf = intrabc_hash_info->hash_value_buffer;

  // 2x2 sub-block hash values in current block.
  int sub_block_in_width = block_size >> 1;
  for (int y_pos = 0; y_pos < block_size; y_pos += 2) {
    const uint16_t *const top = y_src + (size_t)y_pos * stride;
    const uint16_t *const bottom = top + stride;
    const int row_base = (y_pos >> 1) * sub_block_in_width;
    for (int x_pos = 0; x_pos < block_size; x_pos += 2) {
      const int pos = row_base + (x_pos >> 1);
      assert(pos < AVM_BUFFER_SIZE_FOR_BLOCK_HASH);
      buf[0][pos] = get_xor_hash_value_hbd(top[x_pos], top[x_pos + 1],
                                           bottom[x_pos], bottom[x_pos + 1]);
    }
  }

  int src_sub_block_in_width = sub_block_in_width;
  sub_block_in_width >>= 1;

  int src_idx = 0;
  int dst_idx = 0;

  // Combine 2x2 hashes upward through 4x4, 8x8, ..., block_size.
  for (int sub_width = 4; sub_width <= block_size;
       sub_width *= 2, src_idx = !src_idx) {
    dst_idx = !src_idx;
    int dst_pos = 0;
    for (int y_pos = 0; y_pos < sub_block_in_width; y_pos++) {
      for (int x_pos = 0; x_pos < sub_block_in_width; x_pos++) {
        const int src_pos =
            (y_pos << 1) * src_sub_block_in_width + (x_pos << 1);
        assert(src_pos + 1 < AVM_BUFFER_SIZE_FOR_BLOCK_HASH);
        assert(src_pos + src_sub_block_in_width + 1 <
               AVM_BUFFER_SIZE_FOR_BLOCK_HASH);
        assert(dst_pos < AVM_BUFFER_SIZE_FOR_BLOCK_HASH);
        av2_combine_block_hashes(
            calc, &buf[src_idx][src_pos],
            &buf[src_idx][src_pos + src_sub_block_in_width],
            &buf[dst_idx][dst_pos], 1, 1);
        dst_pos++;
      }
    }
    src_sub_block_in_width = sub_block_in_width;
    sub_block_in_width >>= 1;
  }

  *hash_value1 = (buf[dst_idx][0] & crc_mask) + add_value;
  *hash_value2 = buf[dst_idx][0];
}
