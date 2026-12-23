/*
 * Copyright (c) 2026, Alliance for Open Media. All rights reserved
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
#include <immintrin.h>

#include "config/av2_rtcd.h"

#include "avm/avm_integer.h"
#include "avm_dsp/x86/mem_sse2.h"
#include "av2/common/av2_common_int.h"
#include "av2/common/txb_common.h"
#include "av2/encoder/x86/encodetxb_avx2.h"

static INLINE __m512i load_32x2_table_512(const uint8_t *r0, const uint8_t *r1,
                                          uint8_t fill) {
  __m512i v = _mm512_set1_epi8((char)fill);
  v = _mm512_inserti32x4(v, _mm_load_si128((const __m128i *)r0), 0);
  return _mm512_inserti32x4(v, _mm_load_si128((const __m128i *)r1), 2);
}

static INLINE __m512i load_8x8_packed_avx512(const uint8_t *const src) {
  const __m128i r01 = load_8bit_8x2_to_1_reg_sse2(src, 12);
  const __m128i r23 = load_8bit_8x2_to_1_reg_sse2(src + 24, 12);
  const __m128i r45 = load_8bit_8x2_to_1_reg_sse2(src + 48, 12);
  const __m128i r67 = load_8bit_8x2_to_1_reg_sse2(src + 72, 12);
  __m512i v = _mm512_castsi128_si512(r01);
  v = _mm512_inserti32x4(v, r23, 1);
  v = _mm512_inserti32x4(v, r45, 2);
  return _mm512_inserti32x4(v, r67, 3);
}

static INLINE __m512i load_16x4_packed_avx512(const uint8_t *const src,
                                              const int stride) {
  const __m128i r0 = _mm_loadu_si128((const __m128i *)src);
  const __m128i r1 = _mm_loadu_si128((const __m128i *)(src + stride));
  const __m128i r2 = _mm_loadu_si128((const __m128i *)(src + 2 * stride));
  const __m128i r3 = _mm_loadu_si128((const __m128i *)(src + 3 * stride));
  __m512i v = _mm512_castsi128_si512(r0);
  v = _mm512_inserti32x4(v, r1, 1);
  v = _mm512_inserti32x4(v, r2, 2);
  return _mm512_inserti32x4(v, r3, 3);
}

static INLINE __m512i load_32x2_packed_avx512(const uint8_t *const src,
                                              const int stride) {
  const __m256i r0 = _mm256_loadu_si256((const __m256i *)src);
  const __m256i r1 = _mm256_loadu_si256((const __m256i *)(src + stride));
  return _mm512_inserti64x4(_mm512_castsi256_si512(r0), r1, 1);
}

// Move each 32-byte row's high 16-byte lane into its low 16-byte lane and zero
// the high 16-byte lane, enabling 1-op vpalignr right shifts within each row.
static INLINE __m512i shift_32x2_hi_avx512(__m512i v) {
  return _mm512_maskz_shuffle_i32x4(0x0F0F, v, v, _MM_SHUFFLE(0, 3, 0, 1));
}

static INLINE void store_16x4_stride32_avx512(int8_t *cc, __m512i cnt) {
  _mm_storeu_si128((__m128i *)(cc + 0), _mm512_castsi512_si128(cnt));
  _mm_storeu_si128((__m128i *)(cc + 32), _mm512_extracti32x4_epi32(cnt, 1));
  _mm_storeu_si128((__m128i *)(cc + 64), _mm512_extracti32x4_epi32(cnt, 2));
  _mm_storeu_si128((__m128i *)(cc + 96), _mm512_extracti32x4_epi32(cnt, 3));
}

static INLINE __m512i get_coeff_contexts_2d_kernel_avx512(
    const __m512i *const level, __m512i clip1, __m512i clip2) {
  const __m512i zero = _mm512_setzero_si512();
  __m512i count = _mm512_min_epu8(level[0], clip1);
  count = _mm512_add_epi8(count, _mm512_min_epu8(level[1], clip1));
  count = _mm512_add_epi8(count, _mm512_min_epu8(level[2], clip1));
  count = _mm512_add_epi8(count, _mm512_min_epu8(level[3], clip1));
  count = _mm512_add_epi8(count, _mm512_min_epu8(level[4], clip1));
  count = _mm512_avg_epu8(count, zero);
  return _mm512_min_epu8(count, clip2);
}

static INLINE void store_32x2_head_2d_avx512(__m512i cur, __m512i nxt,
                                             int row_pair, int8_t *cc) {
  const __m512i cur_hi = shift_32x2_hi_avx512(cur);
  const __m512i l1 = _mm512_alignr_epi64(nxt, cur, 4);
  const __m512i l1_hi = shift_32x2_hi_avx512(l1);
  __m512i level[5];
  level[0] = _mm512_alignr_epi8(cur_hi, cur, 1);
  level[1] = l1;
  level[2] = _mm512_alignr_epi8(cur_hi, cur, 2);
  level[3] = _mm512_alignr_epi8(l1_hi, l1, 1);
  level[4] = nxt;
  const int r0 = row_pair * 2;
  const __m512i c1 = load_32x2_table_512(av2_nz_map_clip1_2d_row16[r0],
                                         av2_nz_map_clip1_2d_row16[r0 + 1], 3);
  const __m512i c2 = (row_pair == 0)
                         ? load_32x2_table_512(av2_nz_map_clip2_2d_row16[0],
                                               av2_nz_map_clip2_2d_row16[1], 4)
                         : _mm512_set1_epi8(4);
  const __m512i off = load_32x2_table_512(
      av2_nz_map_offset_2d_row16[r0], av2_nz_map_offset_2d_row16[r0 + 1], 10);
  const __m512i cnt = get_coeff_contexts_2d_kernel_avx512(level, c1, c2);
  _mm512_storeu_si512((__m512i *)cc, _mm512_add_epi8(cnt, off));
}

static INLINE void calc_32x2_pairs_avx512(__m512i c, __m512i *p,
                                          __m512i *p_s1) {
  const __m512i c_hi = shift_32x2_hi_avx512(c);
  const __m512i c_s1 = _mm512_alignr_epi8(c_hi, c, 1);
  const __m512i c_s2 = _mm512_alignr_epi8(c_hi, c, 2);
  *p = _mm512_add_epi8(c, c_s1);
  *p_s1 = _mm512_add_epi8(c_s1, c_s2);
}

static INLINE void get_8_coeff_contexts_2d_avx512(const uint8_t *levels,
                                                  const int height,
                                                  const int active_h4,
                                                  int8_t *coeff_contexts) {
  const int stride = 8 + TX_PAD_HOR;
  const __m512i zero = _mm512_setzero_si512();
  const __m512i const_3 = _mm512_set1_epi8(3);
  const __m512i const_4 = _mm512_set1_epi8(4);
  const __m512i offset_large = _mm512_set1_epi8(10);

  assert(active_h4 >= 8 && !(active_h4 % 4));
  const __m512i cur = load_8x8_packed_avx512(levels);
  const __m512i nxt_raw =
      (active_h4 > 8)
          ? load_8x8_packed_avx512(levels + 8 * stride)
          : ((height > 8) ? _mm512_castsi128_si512(load_8bit_8x2_to_1_reg_sse2(
                                levels + 8 * stride, 12))
                          : zero);
  __m512i level[5];
  level[0] = _mm512_srli_epi64(cur, 8);
  level[1] = _mm512_alignr_epi64(nxt_raw, cur, 1);
  level[2] = _mm512_srli_epi64(cur, 16);
  level[3] = _mm512_srli_epi64(level[1], 8);
  level[4] = _mm512_alignr_epi64(nxt_raw, cur, 2);
  __m512i cnt = get_coeff_contexts_2d_kernel_avx512(
      level, _mm512_load_si512((const __m512i *)av2_nz_map_clip1_2d_row8),
      _mm512_load_si512((const __m512i *)av2_nz_map_clip2_2d_row8));
  _mm512_storeu_si512(
      (__m512i *)coeff_contexts,
      _mm512_add_epi8(
          cnt, _mm512_load_si512((const __m512i *)av2_nz_map_offset_2d_row8)));
  if (active_h4 == 8) return;

  __m512i c_cur = _mm512_min_epu8(nxt_raw, const_3);
  __m512i p_cur = _mm512_add_epi8(c_cur, _mm512_srli_epi64(c_cur, 8));
  const uint8_t *lv = levels + 16 * stride;
  int8_t *cc = coeff_contexts + 64;
  int row = active_h4 - 8;
  do {
    const __m512i c_nxt =
        (row > 8)
            ? _mm512_min_epu8(load_8x8_packed_avx512(lv), const_3)
            : ((row == 8 && active_h4 < height)
                   ? _mm512_min_epu8(_mm512_castsi128_si512(
                                         load_8bit_8x2_to_1_reg_sse2(lv, 12)),
                                     const_3)
                   : zero);
    const __m512i p_nxt = _mm512_add_epi8(c_nxt, _mm512_srli_epi64(c_nxt, 8));
    const __m512i p_l1 = _mm512_alignr_epi64(p_nxt, p_cur, 1);
    const __m512i l4 = _mm512_alignr_epi64(c_nxt, c_cur, 2);
    __m512i sum = _mm512_add_epi8(_mm512_srli_epi64(p_cur, 8), p_l1);
    sum = _mm512_add_epi8(sum, l4);
    const __m512i out = _mm512_add_epi8(
        _mm512_min_epu8(_mm512_avg_epu8(sum, zero), const_4), offset_large);
    if (row >= 8) {
      _mm512_storeu_si512((__m512i *)cc, out);
    } else {
      _mm256_storeu_si256((__m256i *)cc, _mm512_castsi512_si256(out));
    }
    c_cur = c_nxt;
    p_cur = p_nxt;
    lv += 8 * stride;
    cc += 64;
    row -= 8;
  } while (row > 0);
}

static INLINE void get_16_coeff_contexts_2d_avx512(const uint8_t *levels,
                                                   const int active_h4,
                                                   int8_t *coeff_contexts) {
  const int stride = 16 + TX_PAD_HOR;
  const __m512i zero = _mm512_setzero_si512();
  const __m512i const_3 = _mm512_set1_epi8(3);
  const __m512i const_4 = _mm512_set1_epi8(4);

  assert(!(active_h4 % 4));
  const __m512i cur = load_16x4_packed_avx512(levels, stride);
  const __m512i nxt = load_16x4_packed_avx512(levels + 4 * stride, stride);
  __m512i level[5];
  level[0] = _mm512_bsrli_epi128(cur, 1);
  level[2] = _mm512_bsrli_epi128(cur, 2);
  level[1] = _mm512_alignr_epi64(nxt, cur, 2);
  level[3] = _mm512_bsrli_epi128(level[1], 1);
  level[4] = _mm512_alignr_epi64(nxt, cur, 4);
  __m512i cnt = get_coeff_contexts_2d_kernel_avx512(
      level, _mm512_load_si512((const __m512i *)av2_nz_map_clip1_2d_row16),
      _mm512_load_si512((const __m512i *)av2_nz_map_clip2_2d_row16));
  _mm512_storeu_si512(
      (__m512i *)coeff_contexts,
      _mm512_add_epi8(
          cnt, _mm512_load_si512((const __m512i *)av2_nz_map_offset_2d_row16)));
  if (active_h4 == 4) return;

  __m512i offset =
      _mm512_load_si512((const __m512i *)av2_nz_map_offset_2d_row16[4]);
  const __m512i offset_large = _mm512_set1_epi8(10);
  __m512i c_cur = _mm512_min_epu8(nxt, const_3);
  __m512i p_cur = _mm512_add_epi8(c_cur, _mm512_bsrli_epi128(c_cur, 1));
  const uint8_t *lv = levels + 8 * stride;
  int8_t *cc = coeff_contexts + 64;
  int row = active_h4 - 4;
  do {
    const __m512i c_nxt =
        _mm512_min_epu8(load_16x4_packed_avx512(lv, stride), const_3);
    const __m512i p_nxt = _mm512_add_epi8(c_nxt, _mm512_bsrli_epi128(c_nxt, 1));
    const __m512i p_l1 = _mm512_alignr_epi64(p_nxt, p_cur, 2);
    const __m512i l4 = _mm512_alignr_epi64(c_nxt, c_cur, 4);
    __m512i sum = _mm512_add_epi8(_mm512_bsrli_epi128(p_cur, 1), p_l1);
    sum = _mm512_add_epi8(sum, l4);
    cnt = _mm512_min_epu8(_mm512_avg_epu8(sum, zero), const_4);
    _mm512_storeu_si512((__m512i *)cc, _mm512_add_epi8(cnt, offset));
    offset = offset_large;
    c_cur = c_nxt;
    p_cur = p_nxt;
    lv += 4 * stride;
    cc += 64;
    row -= 4;
  } while (row);
}

static INLINE void get_32_coeff_contexts_2d_avx512(const uint8_t *levels,
                                                   const int active_h,
                                                   const int active_w,
                                                   int8_t *coeff_contexts) {
  const int stride = 32 + TX_PAD_HOR;
  const __m512i zero = _mm512_setzero_si512();
  const __m512i const_3 = _mm512_set1_epi8(3);
  const __m512i const_4 = _mm512_set1_epi8(4);
  const __m512i offset_large = _mm512_set1_epi8(10);

  if (active_w <= 16) {
    const int active_h4 = (active_h + 3) & ~3;
    __m512i cur = load_16x4_packed_avx512(levels, stride);
    __m512i cur_s1 = load_16x4_packed_avx512(levels + 1, stride);
    __m512i cur_s2 = load_16x4_packed_avx512(levels + 2, stride);
    const uint8_t *lv = levels + 4 * stride;
    int8_t *cc = coeff_contexts;
    int row = active_h4;
    int r_idx = 0;
    do {
      const __m512i nxt = load_16x4_packed_avx512(lv, stride);
      const __m512i nxt_s1 = load_16x4_packed_avx512(lv + 1, stride);
      __m512i level[5];
      level[0] = cur_s1;
      level[1] = _mm512_alignr_epi64(nxt, cur, 2);
      level[2] = cur_s2;
      level[3] = _mm512_alignr_epi64(nxt_s1, cur_s1, 2);
      level[4] = _mm512_alignr_epi64(nxt, cur, 4);
      const __m512i c1 =
          (r_idx == 0)
              ? _mm512_load_si512((const __m512i *)av2_nz_map_clip1_2d_row16)
              : const_3;
      const __m512i c2 =
          (r_idx == 0)
              ? _mm512_load_si512((const __m512i *)av2_nz_map_clip2_2d_row16)
              : const_4;
      const __m512i off =
          (r_idx < 8) ? _mm512_load_si512(
                            (const __m512i *)av2_nz_map_offset_2d_row16[r_idx])
                      : offset_large;
      store_16x4_stride32_avx512(
          cc, _mm512_add_epi8(
                  get_coeff_contexts_2d_kernel_avx512(level, c1, c2), off));
      cur = nxt;
      cur_s1 = nxt_s1;
      row -= 4;
      if (row) cur_s2 = load_16x4_packed_avx512(lv + 2, stride);
      lv += 4 * stride;
      cc += 128;
      r_idx += 4;
    } while (row);
    return;
  }

  // Full 32-wide: 2 rows per ZMM, using 1-instruction in-register 32B shifts
  // (vshufi32x4{k}{z} + vpalignr) since cols 32..35 are zero-padded.
  const int active_h2 = (active_h + 1) & ~1;
  __m512i cur = load_32x2_packed_avx512(levels, stride);
  __m512i nxt = load_32x2_packed_avx512(levels + 2 * stride, stride);
  store_32x2_head_2d_avx512(cur, nxt, 0, coeff_contexts);
  if (active_h2 <= 2) return;

  cur = nxt;
  nxt = load_32x2_packed_avx512(levels + 4 * stride, stride);
  store_32x2_head_2d_avx512(cur, nxt, 1, coeff_contexts + 64);
  if (active_h2 <= 4) return;

  // Rows 4..active_h2-1: uniform clip1 = 3, clip2 = 4, 1 load_32x2 per 2 rows
  // with sliding row pair sums and in-register 32B shifts.
  __m512i p0, p0_s1;
  calc_32x2_pairs_avx512(_mm512_min_epu8(nxt, const_3), &p0, &p0_s1);
  __m512i off0 = load_32x2_table_512(av2_nz_map_offset_2d_row16[4],
                                     av2_nz_map_offset_2d_row16[5], 10);
  __m512i off1 = load_32x2_table_512(av2_nz_map_offset_2d_row16[6],
                                     av2_nz_map_offset_2d_row16[7], 10);
  const uint8_t *lv = levels + 6 * stride;
  int8_t *cc = coeff_contexts + 128;
  int row = active_h2 - 4;
  do {
    const __m512i c1 =
        _mm512_min_epu8(load_32x2_packed_avx512(lv, stride), const_3);
    __m512i p1, p1_s1;
    calc_32x2_pairs_avx512(c1, &p1, &p1_s1);
    const __m512i p_l1 = _mm512_alignr_epi64(p1, p0, 4);
    const __m512i sum = _mm512_add_epi8(_mm512_add_epi8(p0_s1, p_l1), c1);
    const __m512i cnt = _mm512_min_epu8(_mm512_avg_epu8(sum, zero), const_4);
    _mm512_storeu_si512((__m512i *)cc, _mm512_add_epi8(cnt, off0));
    off0 = off1;
    off1 = offset_large;
    p0 = p1;
    p0_s1 = p1_s1;
    lv += 2 * stride;
    cc += 64;
    row -= 2;
  } while (row);
}

static INLINE void get_coeff_contexts_2d_chroma_avx512(
    const uint8_t *levels, const int width, const int height,
    const int active_h, const int active_w, int8_t *coeff_contexts,
    const int plane) {
  const int stride = width + TX_PAD_HOR;
  const __m512i zero = _mm512_setzero_si512();
  const __m512i const_3 = _mm512_set1_epi8(3);
  const __m512i offset = (plane == AVM_PLANE_U) ? zero : _mm512_set1_epi8(4);
  const uint8_t *const lv_base = levels;
  int8_t *cc = coeff_contexts;

  if (width == 8) {
    const int active_h4 = (active_h + 3) & ~3;
    __m512i cur = _mm512_min_epu8(load_8x8_packed_avx512(levels), const_3);
    const uint8_t *lv = levels + 8 * stride;
    int row = active_h4;
    do {
      const __m512i nxt =
          (row > 8)
              ? _mm512_min_epu8(load_8x8_packed_avx512(lv), const_3)
              : ((row == 8 && active_h4 < height)
                     ? _mm512_min_epu8(_mm512_castsi128_si512(_mm_loadl_epi64(
                                           (const __m128i *)lv)),
                                       const_3)
                     : zero);
      const __m512i l1 = _mm512_alignr_epi64(nxt, cur, 1);
      __m512i sum = _mm512_add_epi8(_mm512_srli_epi64(cur, 8), l1);
      sum = _mm512_add_epi8(sum, _mm512_srli_epi64(l1, 8));
      const __m512i out = _mm512_add_epi8(
          _mm512_min_epu8(_mm512_avg_epu8(sum, zero), const_3), offset);
      if (row >= 8) {
        _mm512_storeu_si512((__m512i *)cc, out);
      } else {
        _mm256_storeu_si256((__m256i *)cc, _mm512_castsi512_si256(out));
      }
      cur = nxt;
      lv += 8 * stride;
      cc += 64;
      row -= 8;
    } while (row > 0);
  } else if (width == 16) {
    const int active_h4 = (active_h + 3) & ~3;
    __m512i cur =
        _mm512_min_epu8(load_16x4_packed_avx512(levels, stride), const_3);
    const uint8_t *lv = levels + 4 * stride;
    int row = active_h4;
    do {
      const __m512i nxt =
          _mm512_min_epu8(load_16x4_packed_avx512(lv, stride), const_3);
      const __m512i l1 = _mm512_alignr_epi64(nxt, cur, 2);
      __m512i sum = _mm512_add_epi8(_mm512_bsrli_epi128(cur, 1), l1);
      sum = _mm512_add_epi8(sum, _mm512_bsrli_epi128(l1, 1));
      __m512i cnt = _mm512_min_epu8(_mm512_avg_epu8(sum, zero), const_3);
      _mm512_storeu_si512((__m512i *)cc, _mm512_add_epi8(cnt, offset));
      cur = nxt;
      lv += 4 * stride;
      cc += 64;
      row -= 4;
    } while (row);
  } else if (active_w <= 16) {
    const int active_h4 = (active_h + 3) & ~3;
    const uint8_t *lv = levels;
    int row = active_h4;
    do {
      const __m512i l0 =
          _mm512_min_epu8(load_16x4_packed_avx512(lv + 1, stride), const_3);
      const __m512i l1 = _mm512_min_epu8(
          load_16x4_packed_avx512(lv + stride, stride), const_3);
      const __m512i l2 = _mm512_min_epu8(
          load_16x4_packed_avx512(lv + stride + 1, stride), const_3);
      const __m512i sum = _mm512_add_epi8(_mm512_add_epi8(l0, l1), l2);
      store_16x4_stride32_avx512(
          cc,
          _mm512_add_epi8(_mm512_min_epu8(_mm512_avg_epu8(sum, zero), const_3),
                          offset));
      lv += 4 * stride;
      cc += 128;
      row -= 4;
    } while (row);
  } else {
    const int active_h2 = (active_h + 1) & ~1;
    const uint8_t *lv = levels;
    const __m512i c0 =
        _mm512_min_epu8(load_32x2_packed_avx512(lv, stride), const_3);
    __m512i c0_s1 = _mm512_alignr_epi8(shift_32x2_hi_avx512(c0), c0, 1);
    __m512i p0 = _mm512_add_epi8(c0, c0_s1);
    lv += 2 * stride;
    int row = active_h2;
    do {
      const __m512i c1 =
          _mm512_min_epu8(load_32x2_packed_avx512(lv, stride), const_3);
      const __m512i c1_s1 = _mm512_alignr_epi8(shift_32x2_hi_avx512(c1), c1, 1);
      const __m512i p1 = _mm512_add_epi8(c1, c1_s1);
      const __m512i p_l1 = _mm512_alignr_epi64(p1, p0, 4);
      const __m512i sum = _mm512_add_epi8(c0_s1, p_l1);
      const __m512i cnt = _mm512_min_epu8(_mm512_avg_epu8(sum, zero), const_3);
      _mm512_storeu_si512((__m512i *)cc, _mm512_add_epi8(cnt, offset));
      c0_s1 = c1_s1;
      p0 = p1;
      lv += 2 * stride;
      cc += 64;
      row -= 2;
    } while (row);
  }

  fixup_dc_chroma_2d(lv_base, stride, plane, coeff_contexts);
}

void av2_get_nz_map_contexts_avx512(const uint8_t *const levels,
                                    const int16_t *const scan,
                                    const uint16_t eob, const TX_SIZE tx_size,
                                    const TX_CLASS tx_class,
                                    int8_t *const coeff_contexts,
                                    const int plane) {
  assert(eob > 0);
  const int last_idx = eob - 1;
  if (!last_idx) {
    coeff_contexts[0] = 0;
    return;
  }
  if (tx_class != TX_CLASS_2D) {
    av2_get_nz_map_contexts_avx2(levels, scan, eob, tx_size, tx_class,
                                 coeff_contexts, plane);
    return;
  }
  const TX_SIZE adj_tx_size = av2_get_adjusted_tx_size(tx_size);
  const int width = tx_size_wide[adj_tx_size];
  const int height = tx_size_high[adj_tx_size];
  const int bwl = tx_size_wide_log2[adj_tx_size];
  assert(!((intptr_t)coeff_contexts & 0xf));

  int active_h, active_w;
  get_nz_map_active_bounds(scan, last_idx, width, height, bwl, 0, TX_CLASS_2D,
                           &active_h, &active_w);

  if (width == 4) {
    if (plane == 0) {
      get_4_nz_map_contexts_2d_sse2(levels, height, (active_h + 3) & ~3,
                                    coeff_contexts);
    } else {
      get_4_nz_map_contexts_2d_chroma_sse2(levels, height, (active_h + 3) & ~3,
                                           coeff_contexts, plane);
    }
  } else if (width == 8 && active_h <= 4) {
    get_8x4_nz_map_contexts_2d_avx2(levels, height, coeff_contexts, plane);
  } else if ((width == 16 && active_h <= 2) ||
             (width == 32 && active_w <= 16 && active_h <= 2) ||
             (width == 32 && active_w > 16 && active_h <= 1)) {
    av2_get_nz_map_contexts_avx2(levels, scan, eob, tx_size, tx_class,
                                 coeff_contexts, plane);
    return;
  } else if (plane == 0) {
    if (width == 8) {
      get_8_coeff_contexts_2d_avx512(levels, height, (active_h + 3) & ~3,
                                     coeff_contexts);
    } else if (width == 16) {
      get_16_coeff_contexts_2d_avx512(levels, (active_h + 3) & ~3,
                                      coeff_contexts);
    } else {
      get_32_coeff_contexts_2d_avx512(levels, active_h, active_w,
                                      coeff_contexts);
    }
  } else {
    get_coeff_contexts_2d_chroma_avx512(levels, width, height, active_h,
                                        active_w, coeff_contexts, plane);
  }

  set_eob_nz_map_ctx(scan, last_idx, height, bwl, coeff_contexts);
}

void av2_get_nz_map_contexts_skip_avx512(const uint8_t *const levels,
                                         const int16_t *const scan,
                                         const uint16_t bob, const uint16_t eob,
                                         const TX_SIZE tx_size,
                                         int8_t *const coeff_contexts) {
  if (bob >= eob) return;
  const TX_SIZE adj_tx_size = av2_get_adjusted_tx_size(tx_size);
  const int width = tx_size_wide[adj_tx_size];
  const int height = tx_size_high[adj_tx_size];
  const int bwl = tx_size_wide_log2[adj_tx_size];
  if (bob + 1 == eob) {
    coeff_contexts[scan[bob]] = get_lower_levels_ctx_bob(bwl, height, bob);
    return;
  }

  const int stride = width + TX_PAD_LEFT;
  const uint8_t *lv = levels + TX_PAD_LEFT;
  int8_t *cc = coeff_contexts;
  if (width == 4) {
    get_4_nz_map_contexts_skip_sse2(levels, height, coeff_contexts);
    coeff_contexts[scan[bob]] = get_lower_levels_ctx_bob(bwl, height, bob);
    return;
  }
  if (width == 8 && height < 8) {
    get_8x4_nz_map_contexts_skip_avx2(lv, cc);
    coeff_contexts[scan[bob]] = get_lower_levels_ctx_bob(bwl, height, bob);
    return;
  }

  const __m512i const_3 = _mm512_set1_epi8(3);
  __m512i prev = _mm512_setzero_si512();
  int row = height;

  if (width == 8) {
    do {
      const __m512i cur = _mm512_min_epu8(load_8x8_packed_avx512(lv), const_3);
      const __m512i left = _mm512_slli_epi64(cur, 8);
      const __m512i above = _mm512_alignr_epi64(cur, prev, 7);
      _mm512_storeu_si512((__m512i *)cc, _mm512_add_epi8(left, above));
      prev = cur;
      lv += 8 * stride;
      cc += 64;
      row -= 8;
    } while (row);
  } else if (width == 16) {
    do {
      const __m512i cur =
          _mm512_min_epu8(load_16x4_packed_avx512(lv, stride), const_3);
      const __m512i left = _mm512_bslli_epi128(cur, 1);
      const __m512i above = _mm512_alignr_epi64(cur, prev, 6);
      _mm512_storeu_si512((__m512i *)cc, _mm512_add_epi8(left, above));
      prev = cur;
      lv += 4 * stride;
      cc += 64;
      row -= 4;
    } while (row);
  } else {
    assert(width == 32);
    do {
      const __m512i cur =
          _mm512_min_epu8(load_32x2_packed_avx512(lv, stride), const_3);
      const __m512i lo =
          _mm512_maskz_shuffle_i32x4(0xF0F0, cur, cur, _MM_SHUFFLE(2, 0, 0, 0));
      const __m512i left = _mm512_alignr_epi8(cur, lo, 15);
      const __m512i above = _mm512_alignr_epi64(cur, prev, 4);
      _mm512_storeu_si512((__m512i *)cc, _mm512_add_epi8(left, above));
      prev = cur;
      lv += 2 * stride;
      cc += 64;
      row -= 2;
    } while (row);
  }

  coeff_contexts[scan[bob]] = get_lower_levels_ctx_bob(bwl, height, bob);
}
