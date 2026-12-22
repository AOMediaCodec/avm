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

#ifndef AVM_AV2_ENCODER_X86_ENCODETXB_AVX2_H_
#define AVM_AV2_ENCODER_X86_ENCODETXB_AVX2_H_

#include <immintrin.h>

#include "avm_dsp/x86/mem_sse2.h"
#include "av2/encoder/x86/encodetxb_x86.h"

// Portable replacement for _mm256_set_m128i(hi, lo).
static INLINE __m256i pack_2x128_avx2(__m128i lo, __m128i hi) {
  return _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1);
}

static INLINE __m256i load_8x4_packed_avx2(const uint8_t *const src) {
  const __m128i r01 = load_8bit_8x2_to_1_reg_sse2(src, 12);
  const __m128i r23 = load_8bit_8x2_to_1_reg_sse2(src + 24, 12);
  return pack_2x128_avx2(r01, r23);
}

static INLINE void get_8x4_nz_map_contexts_2d_avx2(const uint8_t *levels,
                                                   const int height,
                                                   int8_t *const coeff_contexts,
                                                   const int plane) {
  const int stride = 8 + TX_PAD_HOR;
  const __m256i zero = _mm256_setzero_si256();
  const __m256i cur = load_8x4_packed_avx2(levels);
  const __m256i nxt =
      (height > 4) ? load_8x4_packed_avx2(levels + 4 * stride) : zero;
  const __m256i cur_nxt = _mm256_permute2x128_si256(cur, nxt, 0x21);
  if (plane == 0) {
    const __m256i l0 = _mm256_srli_epi64(cur, 8);
    const __m256i l1 = _mm256_alignr_epi8(cur_nxt, cur, 8);
    const __m256i l2 = _mm256_srli_epi64(cur, 16);
    const __m256i l3 = _mm256_srli_epi64(l1, 8);
    const __m256i l4 = cur_nxt;
    const __m256i c1 =
        _mm256_load_si256((const __m256i *)av2_nz_map_clip1_2d_row8);
    const __m256i c2 =
        _mm256_load_si256((const __m256i *)av2_nz_map_clip2_2d_row8);
    __m256i cnt = _mm256_min_epu8(l0, c1);
    cnt = _mm256_add_epi8(cnt, _mm256_min_epu8(l1, c1));
    cnt = _mm256_add_epi8(cnt, _mm256_min_epu8(l2, c1));
    cnt = _mm256_add_epi8(cnt, _mm256_min_epu8(l3, c1));
    cnt = _mm256_add_epi8(cnt, _mm256_min_epu8(l4, c1));
    cnt = _mm256_min_epu8(_mm256_avg_epu8(cnt, zero), c2);
    _mm256_storeu_si256(
        (__m256i *)coeff_contexts,
        _mm256_add_epi8(cnt, _mm256_load_si256(
                                 (const __m256i *)av2_nz_map_offset_2d_row8)));
    return;
  }
  const __m256i const_3 = _mm256_set1_epi8(3);
  const __m256i off = (plane == AVM_PLANE_U) ? zero : _mm256_set1_epi8(4);
  const __m256i c_cur = _mm256_min_epu8(cur, const_3);
  const __m256i c_nxt = _mm256_min_epu8(nxt, const_3);
  const __m256i c_cn = _mm256_permute2x128_si256(c_cur, c_nxt, 0x21);
  const __m256i l1 = _mm256_alignr_epi8(c_cn, c_cur, 8);
  const __m256i sum =
      _mm256_add_epi8(_mm256_add_epi8(_mm256_srli_epi64(c_cur, 8), l1),
                      _mm256_srli_epi64(l1, 8));
  const __m256i cnt = _mm256_min_epu8(_mm256_avg_epu8(sum, zero), const_3);
  _mm256_storeu_si256((__m256i *)coeff_contexts, _mm256_add_epi8(cnt, off));
  fixup_dc_chroma_2d(levels, stride, plane, coeff_contexts);
}

static INLINE void get_8x4_nz_map_contexts_skip_avx2(const uint8_t *lv,
                                                     int8_t *const cc) {
  const __m256i const_3 = _mm256_set1_epi8(3);
  const __m256i cur = _mm256_min_epu8(load_8x4_packed_avx2(lv), const_3);
  const __m256i left = _mm256_slli_epi64(cur, 8);
  const __m256i prev_cur =
      _mm256_permute2x128_si256(_mm256_setzero_si256(), cur, 0x21);
  const __m256i above = _mm256_alignr_epi8(cur, prev_cur, 8);
  _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(left, above));
}

#endif  // AVM_AV2_ENCODER_X86_ENCODETXB_AVX2_H_
