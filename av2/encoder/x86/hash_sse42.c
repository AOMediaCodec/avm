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
#include <nmmintrin.h>
#include <stdint.h>
#include <string.h>

#include "config/avm_config.h"
#include "config/av2_rtcd.h"

#include "avm/avm_integer.h"
#ifdef __x86_64__
#include "avm_ports/avm_once.h"
#endif

// Byte-boundary alignment issues
#define ALIGN_SIZE 8
#define ALIGN_MASK (ALIGN_SIZE - 1)

#define CALC_CRC(op, crc, type, buf, len) \
  while ((len) >= sizeof(type)) {         \
    (crc) = op((crc), *(type *)(buf));    \
    (len) -= sizeof(type);                \
    buf += sizeof(type);                  \
  }

#ifdef __x86_64__
// Bytes per stream of the two three-stream loops below.
#define CRC32C_LONG 8192
#define CRC32C_SHORT 256

// crc32c_long[k][b] and crc32c_short[k][b]: the CRC register that the register
// (b << 8 * k) becomes after CRC32C_LONG or CRC32C_SHORT zero bytes.
static uint32_t crc32c_long[4][256];
static uint32_t crc32c_short[4][256];

// The register update is linear over GF(2): find what len zero bytes do to
// each of the 32 register bits, and combine these per register byte.
static void crc32c_fill_shift_table(uint32_t zeros[4][256], size_t len) {
  uint32_t basis[32];
  for (int bit = 0; bit < 32; ++bit) {
    uint64_t crc = (uint64_t)1 << bit;
    for (size_t i = 0; i < len; i += 8) crc = _mm_crc32_u64(crc, 0);
    basis[bit] = (uint32_t)crc;
  }
  for (int k = 0; k < 4; ++k) {
    for (int b = 0; b < 256; ++b) {
      uint32_t crc = 0;
      for (int bit = 0; bit < 8; ++bit) {
        if (b & (1 << bit)) crc ^= basis[8 * k + bit];
      }
      zeros[k][b] = crc;
    }
  }
}

static void crc32c_init_shift_tables(void) {
  crc32c_fill_shift_table(crc32c_long, CRC32C_LONG);
  crc32c_fill_shift_table(crc32c_short, CRC32C_SHORT);
}

// The CRC register after the zero bytes that the table stands for.
static AVM_INLINE uint64_t crc32c_shift(const uint32_t zeros[4][256],
                                        uint64_t crc) {
  return zeros[0][crc & 0xff] ^ zeros[1][(crc >> 8) & 0xff] ^
         zeros[2][(crc >> 16) & 0xff] ^ zeros[3][(crc >> 24) & 0xff];
}

// CRC of three consecutive streams of stream_len bytes at buf, continuing from
// crc. The CRC instruction has a latency of three cycles and a throughput of
// one per cycle, so three independent streams run three times as fast as one.
// The register after a stream that starts from crc is the register after the
// same number of zero bytes that start from crc, XOR the register after the
// stream that starts from zero.
static AVM_INLINE uint64_t crc32c_three_streams(const uint32_t zeros[4][256],
                                                uint64_t crc,
                                                const uint8_t *buf,
                                                size_t stream_len) {
  uint64_t crc1 = 0;
  uint64_t crc2 = 0;
  const uint8_t *const end = buf + stream_len;
  do {
    crc = _mm_crc32_u64(crc, *(const uint64_t *)buf);
    crc1 = _mm_crc32_u64(crc1, *(const uint64_t *)(buf + stream_len));
    crc2 = _mm_crc32_u64(crc2, *(const uint64_t *)(buf + 2 * stream_len));
    buf += 8;
  } while (buf < end);
  crc = crc32c_shift(zeros, crc) ^ crc1;
  return crc32c_shift(zeros, crc) ^ crc2;
}
#endif  // __x86_64__

/**
 * Calculates 32-bit CRC for the input buffer
 * polynomial is 0x11EDC6F41
 * @return A 32-bit unsigned integer representing the CRC
 */
uint32_t av2_get_crc32c_value_sse4_2(void *crc_calculator, uint8_t *p,
                                     size_t len) {
  (void)crc_calculator;
  const uint8_t *buf = p;
  uint32_t crc = 0xFFFFFFFF;

  // Align the input to the word boundary
  for (; (len > 0) && ((intptr_t)buf & ALIGN_MASK); len--, buf++) {
    crc = _mm_crc32_u8(crc, *buf);
  }

#ifdef __x86_64__
  uint64_t crc64 = crc;
  if (len >= 3 * CRC32C_SHORT) {
    avm_once(crc32c_init_shift_tables);
    while (len >= 3 * CRC32C_LONG) {
      crc64 = crc32c_three_streams(crc32c_long, crc64, buf, CRC32C_LONG);
      buf += 3 * CRC32C_LONG;
      len -= 3 * CRC32C_LONG;
    }
    while (len >= 3 * CRC32C_SHORT) {
      crc64 = crc32c_three_streams(crc32c_short, crc64, buf, CRC32C_SHORT);
      buf += 3 * CRC32C_SHORT;
      len -= 3 * CRC32C_SHORT;
    }
  }
  CALC_CRC(_mm_crc32_u64, crc64, uint64_t, buf, len);
  crc = (uint32_t)crc64;
#endif
  CALC_CRC(_mm_crc32_u32, crc, uint32_t, buf, len);
  CALC_CRC(_mm_crc32_u16, crc, uint16_t, buf, len);
  CALC_CRC(_mm_crc32_u8, crc, uint8_t, buf, len);
  return (crc ^ 0xFFFFFFFF);
}

void av2_combine_block_hashes_sse4_2(void *crc_calculator, const uint32_t *top,
                                     const uint32_t *bottom, uint32_t *dst,
                                     int width, int sub_size) {
  (void)crc_calculator;
  assert(width >= 0);
  if (width <= 0) return;
  assert(sub_size > 0);
  assert(top != NULL && bottom != NULL && dst != NULL);
  assert(dst != top && dst != bottom);
  assert(dst != top + sub_size && dst != bottom + sub_size);

  const uint32_t *const top_right = top + sub_size;
  const uint32_t *const bottom_right = bottom + sub_size;
  int x = 0;
#if ARCH_X86_64 && (defined(__x86_64__) || defined(_M_X64))
  // Process 4 positions per iteration so independent 3-cycle CRC32 chains
  // overlap and saturate the 1/cycle execution throughput.
  for (; x + 4 <= width; x += 4) {
    uint64_t c0 =
        _mm_crc32_u64(0xFFFFFFFFu, top[x] | ((uint64_t)top_right[x] << 32));
    uint64_t c1 = _mm_crc32_u64(
        0xFFFFFFFFu, top[x + 1] | ((uint64_t)top_right[x + 1] << 32));
    uint64_t c2 = _mm_crc32_u64(
        0xFFFFFFFFu, top[x + 2] | ((uint64_t)top_right[x + 2] << 32));
    uint64_t c3 = _mm_crc32_u64(
        0xFFFFFFFFu, top[x + 3] | ((uint64_t)top_right[x + 3] << 32));
    c0 = _mm_crc32_u64(c0, bottom[x] | ((uint64_t)bottom_right[x] << 32));
    c1 = _mm_crc32_u64(c1,
                       bottom[x + 1] | ((uint64_t)bottom_right[x + 1] << 32));
    c2 = _mm_crc32_u64(c2,
                       bottom[x + 2] | ((uint64_t)bottom_right[x + 2] << 32));
    c3 = _mm_crc32_u64(c3,
                       bottom[x + 3] | ((uint64_t)bottom_right[x + 3] << 32));
    dst[x] = (uint32_t)c0 ^ 0xFFFFFFFFu;
    dst[x + 1] = (uint32_t)c1 ^ 0xFFFFFFFFu;
    dst[x + 2] = (uint32_t)c2 ^ 0xFFFFFFFFu;
    dst[x + 3] = (uint32_t)c3 ^ 0xFFFFFFFFu;
  }
  for (; x < width; ++x) {
    uint64_t crc =
        _mm_crc32_u64(0xFFFFFFFFu, top[x] | ((uint64_t)top_right[x] << 32));
    crc = _mm_crc32_u64(crc, bottom[x] | ((uint64_t)bottom_right[x] << 32));
    dst[x] = (uint32_t)crc ^ 0xFFFFFFFFu;
  }
#else
  for (; x + 4 <= width; x += 4) {
    uint32_t c0 = _mm_crc32_u32(0xFFFFFFFFu, top[x]);
    uint32_t c1 = _mm_crc32_u32(0xFFFFFFFFu, top[x + 1]);
    uint32_t c2 = _mm_crc32_u32(0xFFFFFFFFu, top[x + 2]);
    uint32_t c3 = _mm_crc32_u32(0xFFFFFFFFu, top[x + 3]);
    c0 = _mm_crc32_u32(c0, top_right[x]);
    c1 = _mm_crc32_u32(c1, top_right[x + 1]);
    c2 = _mm_crc32_u32(c2, top_right[x + 2]);
    c3 = _mm_crc32_u32(c3, top_right[x + 3]);
    c0 = _mm_crc32_u32(c0, bottom[x]);
    c1 = _mm_crc32_u32(c1, bottom[x + 1]);
    c2 = _mm_crc32_u32(c2, bottom[x + 2]);
    c3 = _mm_crc32_u32(c3, bottom[x + 3]);
    c0 = _mm_crc32_u32(c0, bottom_right[x]);
    c1 = _mm_crc32_u32(c1, bottom_right[x + 1]);
    c2 = _mm_crc32_u32(c2, bottom_right[x + 2]);
    c3 = _mm_crc32_u32(c3, bottom_right[x + 3]);
    dst[x] = c0 ^ 0xFFFFFFFFu;
    dst[x + 1] = c1 ^ 0xFFFFFFFFu;
    dst[x + 2] = c2 ^ 0xFFFFFFFFu;
    dst[x + 3] = c3 ^ 0xFFFFFFFFu;
  }
  for (; x < width; ++x) {
    uint32_t crc = 0xFFFFFFFFu;
    crc = _mm_crc32_u32(crc, top[x]);
    crc = _mm_crc32_u32(crc, top_right[x]);
    crc = _mm_crc32_u32(crc, bottom[x]);
    crc = _mm_crc32_u32(crc, bottom_right[x]);
    dst[x] = crc ^ 0xFFFFFFFFu;
  }
#endif
}

static AVM_INLINE uint32_t crc32c_u64_sse42(uint32_t crc, uint64_t v) {
#ifdef __x86_64__
  return (uint32_t)_mm_crc32_u64(crc, v);
#else
  crc = _mm_crc32_u32(crc, (uint32_t)v);
  return _mm_crc32_u32(crc, (uint32_t)(v >> 32));
#endif
}

uint64_t av2_tx_cache_hash_sse4_2(const int16_t *residual, int stride, int tx_w,
                                  int tx_h, int qindex, int txb_skip_ctx,
                                  int dc_sign_ctx) {
  assert(stride >= tx_w);
  assert((tx_w & 3) == 0);
  uint32_t crc_lo = 0xFFFFFFFFu;
  uint32_t crc_hi = 0x9E3779B9u;
  for (int r = 0; r < tx_h; ++r) {
    const int16_t *row = residual + (size_t)r * stride;
    for (int c = 0; c < tx_w; c += 4) {
      uint64_t v;
      memcpy(&v, &row[c], sizeof(v));
      crc_lo = crc32c_u64_sse42(crc_lo, v);
      crc_hi = crc32c_u64_sse42(crc_hi, v ^ 0xA5A5A5A5A5A5A5A5ULL);
    }
  }
  const uint64_t meta0 = ((uint64_t)qindex << 32) |
                         ((uint64_t)txb_skip_ctx << 16) | (uint32_t)dc_sign_ctx;
  const uint64_t meta1 = ((uint64_t)tx_w << 32) | (uint32_t)tx_h;
  crc_lo = crc32c_u64_sse42(crc_lo, meta0);
  crc_hi = crc32c_u64_sse42(crc_hi, meta1);
  return ((uint64_t)crc_hi << 32) | crc_lo;
}
