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

#ifndef AVM_AV2_ENCODER_HASH_MOTION_H_
#define AVM_AV2_ENCODER_HASH_MOTION_H_

#include <assert.h>
#include <stdbool.h>
#include <stddef.h>

#include "config/avm_config.h"

#include "avm/avm_integer.h"
#include "avm_scale/yv12config.h"
#include "av2/encoder/hash.h"
#ifdef __cplusplus
extern "C" {
#endif

// Block size used for force_integer_mv decisions
#define FORCE_INT_MV_DECISION_BLOCK_SIZE 8

// store a block's hash info.
// x and y are the position from the top left of the picture
// hash_value2 is used to store the full 32-bit CRC-32C hash value
typedef struct _block_hash {
  uint16_t x;
  uint16_t y;
  uint32_t hash_value2;
} block_hash;

// The rectangle of the frame, in luma pixels, that a hash table takes its
// blocks from. The end values are exclusive.
typedef struct {
  int x_start;
  int y_start;
  int x_end;
  int y_end;
} IntraBCHashRegion;

// Supported square IntraBC hash block sizes: 4x4, 8x8, 16x16, 32x32.
#define NUM_INTRABC_HASH_BLOCK_SIZES 4

// The most tables built for a frame, to keep memory bounded. Frames with more
// tiles than this let neighboring tiles share a table.
#define MAX_INTRABC_HASH_TABLES 16

// A table keeps its buffers from frame to frame. cpi->td.mb owns it and frees
// it with the encoder. The encoder threads build the tables before the tiles
// are encoded, one table at a time per thread. After that they only read them
// through the tile_tables pointer in their own MACROBLOCK, so a table must not
// change while the tiles are encoded.
typedef struct _hash_table {
  // For each block size from 4x4 to 32x32, the number of entries in each bucket
  // and the index of the first one. Each array has 1 << 16 elements, one for
  // each bucket. NULL for the sizes not built.
  uint16_t *bucket_count[NUM_INTRABC_HASH_BLOCK_SIZES];
  uint32_t *bucket_start[NUM_INTRABC_HASH_BLOCK_SIZES];
  // The entries of each block size, stored bucket after bucket, and how many
  // entries each array has room for.
  block_hash *block_hashes[NUM_INTRABC_HASH_BLOCK_SIZES];
  uint32_t block_hashes_size[NUM_INTRABC_HASH_BLOCK_SIZES];
} hash_table;

struct intrabc_hash_info;

typedef struct intrabc_hash_info {
  // Buffer for hash value calculation of a single block, used only in
  // av2_get_block_hash_value() [two buffers used ping-pong]. Each buffer is
  // AVM_BUFFER_SIZE_FOR_BLOCK_HASH elements long.
  uint32_t *hash_value_buffer[2];
  // The tables in raster order, table_cols x table_rows of them. Each one
  // covers a rectangle of tile_cols_per_table x tile_rows_per_table tiles.
  // Every tile has its own table unless the frame has more than
  // MAX_INTRABC_HASH_TABLES tiles.
  hash_table *tile_tables;
  int num_tile_tables;
  int table_cols;
  int table_rows;
  int tile_cols_per_table;
  int tile_rows_per_table;
  // Per-pixel hash scratch buffers. Kept across frames when
  // --enable-intrabc-ext is active to avoid repeated large allocations on
  // high-SAD delta frames, and freed right after table construction otherwise.
  // The first buffer holds the 8x8 hashes; the second holds the 4x4 hashes when
  // the 4x4 table is built and alternates with the first for sizes above 8x8.
  uint32_t *frame_hash_buffer[2];
  size_t frame_hash_buffer_size[2];
  int frame_hash_width;
  int frame_hash_height;

  CRC32C crc_calculator;
  int crc_initialized;
} IntraBCHashInfo;

// Returns the index of the table that covers the given tile.
static INLINE int av2_intrabc_hash_table_idx(
    const IntraBCHashInfo *intrabc_hash_info, int tile_row, int tile_col) {
  assert(tile_row >= 0 && tile_col >= 0);
  assert(intrabc_hash_info->tile_rows_per_table > 0 &&
         intrabc_hash_info->tile_cols_per_table > 0 &&
         intrabc_hash_info->table_cols > 0);
  return (tile_row / intrabc_hash_info->tile_rows_per_table) *
             intrabc_hash_info->table_cols +
         tile_col / intrabc_hash_info->tile_cols_per_table;
}

void av2_hash_table_init(IntraBCHashInfo *intrabc_hash_info);
// Makes num_tables empty tables. Their buffers are kept for the next frame
// while the number of tables stays the same.
bool av2_hash_tables_create(IntraBCHashInfo *intrabc_hash_info, int num_tables);
// Frees the per-pixel frame hash scratch buffers without discarding tables.
void av2_hash_free_frame_buffers(IntraBCHashInfo *intrabc_hash_info);
// Frees the tables and the persistent frame hash buffers.
void av2_hash_tables_destroy(IntraBCHashInfo *intrabc_hash_info);
int32_t av2_hash_table_count(const hash_table *p_hash_table,
                             uint32_t hash_value);
// Returns the first of the av2_hash_table_count() entries for hash_value.
const block_hash *av2_hash_get_first_block_hash(const hash_table *p_hash_table,
                                                uint32_t hash_value);
// Fills the hash values of the blocks inside region in one pass using a compact
// ring buffer. Writes 8x8 hashes into hash_8x8, and 4x4 hashes into hash_4x4
// unless hash_4x4 is NULL. Returns false on allocation failure.
bool av2_generate_block_8x8_hash_value(IntraBCHashInfo *intrabc_hash_info,
                                       const YV12_BUFFER_CONFIG *picture,
                                       const IntraBCHashRegion *region,
                                       uint32_t *hash_4x4, uint32_t *hash_8x8,
                                       int pic_block_hash_stride);
// Hashes block_size blocks from the block_size / 2 hashes in src.
void av2_generate_block_hash_value(IntraBCHashInfo *intrabc_hash_info,
                                   const IntraBCHashRegion *region,
                                   int block_size,
                                   const uint32_t *src_pic_block_hash,
                                   uint32_t *dst_pic_block_hash,
                                   int pic_block_hash_stride);
bool av2_add_to_hash_map_by_row_with_precal_data(
    hash_table *p_hash_table, const uint32_t *pic_hash, int pic_hash_stride,
    const IntraBCHashRegion *region, int block_size);

// check whether the block starts from (x_start, y_start) with the size of
// block_size x block_size has the same color in all rows
int av2_hash_is_horizontal_perfect(const YV12_BUFFER_CONFIG *picture,
                                   int block_size, int x_start, int y_start);
// check whether the block starts from (x_start, y_start) with the size of
// block_size x block_size has the same color in all columns
int av2_hash_is_vertical_perfect(const YV12_BUFFER_CONFIG *picture,
                                 int block_size, int x_start, int y_start);

void av2_get_block_hash_value(IntraBCHashInfo *intrabc_hash_info,
                              const uint16_t *y_src, int stride, int block_size,
                              uint32_t *hash_value1, uint32_t *hash_value2);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_ENCODER_HASH_MOTION_H_
