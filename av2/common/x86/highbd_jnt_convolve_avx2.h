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

#ifndef AVM_AV2_COMMON_X86_HIGHBD_JNT_CONVOLVE_AVX2_H_
#define AVM_AV2_COMMON_X86_HIGHBD_JNT_CONVOLVE_AVX2_H_

#include <assert.h>
#include <immintrin.h>

#include "av2/common/convolve.h"

#ifdef __cplusplus
extern "C" {
#endif

// madd_epi16 requires signed 16-bit lanes. D - 32768 maps unsigned D to a
// signed lane. Hence the fused equation becomes
// clip((w0*(D-32768) + (w1*2^b)*s + fused_c) >> (b+4)).
// See highbd_cwp_madd_c() for fused_c.
static INLINE __m256i highbd_cwp_do_average(const __m256i data, const __m256i f,
                                            const __m256i *weights,
                                            const __m256i *fused_c,
                                            const __m128i fused_shift,
                                            const __m256i clip_pixel_to_bd) {
  const __m256i bias = _mm256_set1_epi16((short)0x8000);
  const __m256i d_signed = _mm256_xor_si256(data, bias);
  const __m256i lo_pairs = _mm256_unpacklo_epi16(d_signed, f);
  const __m256i hi_pairs = _mm256_unpackhi_epi16(d_signed, f);
  const __m256i lo = _mm256_sra_epi32(
      _mm256_add_epi32(_mm256_madd_epi16(lo_pairs, *weights), *fused_c),
      fused_shift);
  const __m256i hi = _mm256_sra_epi32(
      _mm256_add_epi32(_mm256_madd_epi16(hi_pairs, *weights), *fused_c),
      fused_shift);
  return _mm256_min_epu16(_mm256_packus_epi32(lo, hi), clip_pixel_to_bd);
}

// madd_epi16 weights: w0 on the stored-sample lane, f_weight on the F lane.
static INLINE int32_t highbd_cwp_madd_weight_pair(int w0, int f_weight) {
  assert(w0 >= -32768 && w0 <= 32767);
  assert(f_weight >= -32768 && f_weight <= 32767);
  return (int32_t)(((uint32_t)(uint16_t)f_weight << 16) | (uint16_t)w0);
}

// The kernels feed D - 32768 to the signed madd lane. w0 * 32768 undoes it.
static INLINE int32_t highbd_cwp_madd_c(const HighbdCwpConsts *sc, int w0) {
  return w0 * 32768 + sc->avg_c;
}

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_COMMON_X86_HIGHBD_JNT_CONVOLVE_AVX2_H_
