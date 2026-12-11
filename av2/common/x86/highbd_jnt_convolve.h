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

#ifndef AVM_AV2_COMMON_X86_HIGHBD_JNT_CONVOLVE_H_
#define AVM_AV2_COMMON_X86_HIGHBD_JNT_CONVOLVE_H_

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

// Defines the per-call constants struct `type` and its setup function `fn`
// for the x kernels, on `bits`-wide vectors (256 or 512). The average path
// reads the fused vectors. The store path folds the output offset into
// round_const, so it has no offset add. Unused fields stay zero.
#define HIGHBD_CWP_DEFINE_X_SETUP(bits, type, fn)                     \
  typedef struct {                                                    \
    __m##bits##i round_const;                                         \
    __m128i round_shift;                                              \
    __m##bits##i fused_weights;                                       \
    __m##bits##i fused_c;                                             \
    __m128i fused_shift;                                              \
    __m##bits##i clip_pixel_to_bd;                                    \
  } type;                                                             \
                                                                      \
  static INLINE type fn(const ConvolveParams *conv_params, int bd) {  \
    /* Compound output always has round_1 == FILTER_BITS */           \
    /* (COMPOUND_ROUND1_BITS), so the kernels skip the shift by */    \
    /* FILTER_BITS - round_1, which is zero. */                       \
    assert(conv_params->round_1 == FILTER_BITS);                      \
    const __m##bits##i zero = _mm##bits##_setzero_si##bits();         \
    const HighbdCwpConsts sc = highbd_cwp_consts(conv_params, bd);    \
    const int round_const = (1 << conv_params->round_0) >> 1;         \
    type k;                                                           \
    k.round_shift = _mm_cvtsi32_si128(conv_params->round_0);          \
    k.round_const = _mm##bits##_set1_epi32(                           \
        conv_params->do_average                                       \
            ? round_const                                             \
            : round_const + (sc.offset << conv_params->round_0));     \
    k.fused_weights = zero;                                           \
    k.fused_c = zero;                                                 \
    k.fused_shift = _mm_setzero_si128();                              \
    k.clip_pixel_to_bd = zero;                                        \
    if (conv_params->do_average) {                                    \
      const int w0 = conv_params->fwd_offset;                         \
      k.fused_weights = _mm##bits##_set1_epi32(                       \
          highbd_cwp_madd_weight_pair(w0, conv_params->bck_offset));  \
      k.fused_c = _mm##bits##_set1_epi32(highbd_cwp_madd_c(&sc, w0)); \
      k.fused_shift = _mm_cvtsi32_si128(sc.fused_shift);              \
      k.clip_pixel_to_bd = _mm##bits##_set1_epi16(sc.clip_max);       \
    }                                                                 \
    return k;                                                         \
  }

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_COMMON_X86_HIGHBD_JNT_CONVOLVE_H_
