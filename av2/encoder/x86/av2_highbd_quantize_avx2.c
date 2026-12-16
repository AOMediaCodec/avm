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
#include <immintrin.h>
#include <limits.h>

#include "config/av2_rtcd.h"

#include "avm/avm_integer.h"
#include "avm_dsp/avm_dsp_common.h"

// Round, quant, dequant and the TCQ zero threshold; lane 0 holds the DC values
// until update_qp().
static INLINE void set_dq10(__m256i *qp) {
  qp[3] = _mm256_add_epi32(_mm256_slli_epi32(qp[2], 3),
                           _mm256_add_epi32(qp[2], qp[2]));
}

static INLINE void update_qp(__m256i *qp) {
  qp[0] = _mm256_permute2x128_si256(qp[0], qp[0], 0x11);
  qp[1] = _mm256_permute2x128_si256(qp[1], qp[1], 0x11);
  qp[2] = _mm256_permute2x128_si256(qp[2], qp[2], 0x11);
  set_dq10(qp);
}

static INLINE void init_qp(const int32_t *round_ptr, const int32_t *quant_ptr,
                           const int32_t *dequant_ptr, int log_scale,
                           __m256i *qp) {
  qp[0] = _mm256_loadu_si256((const __m256i *)round_ptr);
  qp[1] = _mm256_loadu_si256((const __m256i *)quant_ptr);
  qp[2] = _mm256_loadu_si256((const __m256i *)dequant_ptr);

  if (log_scale > 0) {
    const __m256i rnd = _mm256_set1_epi32((int16_t)(1 << (log_scale - 1)));
    qp[0] = _mm256_add_epi32(qp[0], rnd);
    qp[0] = _mm256_srai_epi32(qp[0], log_scale);
  }
  set_dq10(qp);
}

// Get the max eob from the lower 128 bits.
static AVM_FORCE_INLINE uint16_t get_max_eob(__m256i eob) {
  __m256i eob_s;
  eob_s = _mm256_shuffle_epi32(eob, 0xe);
  eob = _mm256_max_epi16(eob, eob_s);
  eob_s = _mm256_shufflelo_epi16(eob, 0xe);
  eob = _mm256_max_epi16(eob, eob_s);
  eob_s = _mm256_shufflelo_epi16(eob, 1);
  eob = _mm256_max_epi16(eob, eob_s);
  return (uint16_t)_mm256_extract_epi16(eob, 0);
}

static AVM_FORCE_INLINE __m256i get_max_lane_eob(const int16_t *iscan_ptr,
                                                 __m256i eobmax,
                                                 __m256i nz_mask) {
  const __m256i packed_nz_mask = _mm256_packs_epi32(nz_mask, nz_mask);
  const __m256i packed_nz_mask_perm =
      _mm256_permute4x64_epi64(packed_nz_mask, 0xD8);
  const __m256i iscan =
      _mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)iscan_ptr));
  const __m256i iscan_plus1 = _mm256_sub_epi16(iscan, packed_nz_mask_perm);
  const __m256i nz_iscan = _mm256_and_si256(iscan_plus1, packed_nz_mask_perm);
  return _mm256_max_epi16(eobmax, nz_iscan);
}

// Mask of the coefficients that quantize to zero.
static AVM_FORCE_INLINE __m256i zero_mask(const __m256i *qp, __m256i abs_coeff,
                                          int log_scale,
                                          int use_tcq_deadzone_boost) {
  const __m256i abs_s =
      _mm256_slli_epi32(abs_coeff, 1 + log_scale + QUANT_TABLE_BITS);
  if (use_tcq_deadzone_boost == 1) {
    const __m256i abs_s9 = _mm256_add_epi32(_mm256_slli_epi32(abs_s, 3), abs_s);
    return _mm256_cmpgt_epi32(qp[3], abs_s9);
  }
  return _mm256_cmpgt_epi32(qp[2], abs_s);
}

// Quantizes 8 coefficients, of which the ones in mask quantize to zero.
static AVM_FORCE_INLINE void quantize(const __m256i *qp, __m256i coeff,
                                      __m256i abs_coeff, __m256i mask,
                                      const int16_t *iscan_ptr, int log_scale,
                                      tran_low_t *qcoeff, tran_low_t *dqcoeff,
                                      __m256i *eob) {
  // If all the transformed coefficient values are less than the dequantized
  // value then reset both qcoeff and dqcoeff and skip further computations of
  // quantization and dequantization.
  if (LIKELY(_mm256_testc_si256(mask, _mm256_set1_epi32(-1)))) {
    const __m256i zero = _mm256_setzero_si256();
    _mm256_storeu_si256((__m256i *)qcoeff, zero);
    _mm256_storeu_si256((__m256i *)dqcoeff, zero);
    return;
  }
  const __m256i round = _mm256_set1_epi32((1 << QUANT_TABLE_BITS) >> 1);
  __m256i q = _mm256_add_epi32(abs_coeff, qp[0]);
  __m256i q_lo = _mm256_mul_epi32(q, qp[1]);
  __m256i q_hi = _mm256_srli_epi64(q, 32);
  const __m256i qp_hi = _mm256_srli_epi64(qp[1], 32);
  q_hi = _mm256_mul_epi32(q_hi, qp_hi);
  q_lo = _mm256_srli_epi64(q_lo, 16 - log_scale + QUANT_FP_BITS);
  q_hi = _mm256_slli_epi64(q_hi, 32 - (16 - log_scale + QUANT_FP_BITS));
  q = _mm256_blend_epi32(q_lo, q_hi, 0xAA);
  q = _mm256_andnot_si256(mask, q);

  __m256i dq = _mm256_mullo_epi32(q, qp[2]);
  dq = _mm256_add_epi64(dq, round);
  dq = _mm256_srai_epi32(dq, log_scale + QUANT_TABLE_BITS);
  const __m256i nz_mask = _mm256_cmpgt_epi32(q, _mm256_setzero_si256());
  q = _mm256_sign_epi32(q, coeff);
  dq = _mm256_sign_epi32(dq, coeff);

  _mm256_storeu_si256((__m256i *)qcoeff, q);
  _mm256_storeu_si256((__m256i *)dqcoeff, dq);

  *eob = get_max_lane_eob(iscan_ptr, *eob, nz_mask);
}

static AVM_FORCE_INLINE void quantize_8(const __m256i *qp,
                                        const tran_low_t *coeff_ptr,
                                        const int16_t *iscan_ptr, int log_scale,
                                        tran_low_t *qcoeff, tran_low_t *dqcoeff,
                                        __m256i *eob,
                                        int use_tcq_deadzone_boost) {
  const __m256i coeff = _mm256_loadu_si256((const __m256i *)coeff_ptr);
  const __m256i abs_coeff = _mm256_abs_epi32(coeff);
  quantize(qp, coeff, abs_coeff,
           zero_mask(qp, abs_coeff, log_scale, use_tcq_deadzone_boost),
           iscan_ptr, log_scale, qcoeff, dqcoeff, eob);
}

static AVM_FORCE_INLINE void quantize_fp(
    const int use_tcq_deadzone_boost, const tran_low_t *coeff_ptr,
    intptr_t n_coeffs, const int32_t *round_ptr, const int32_t *quant_ptr,
    tran_low_t *qcoeff_ptr, tran_low_t *dqcoeff_ptr, const int32_t *dequant_ptr,
    uint16_t *eob_ptr, const int16_t *iscan, int log_scale) {
  __m256i qp[4];
  init_qp(round_ptr, quant_ptr, dequant_ptr, log_scale, qp);

  __m256i eob = _mm256_setzero_si256();
  // The first 8 coefficients include the DC one.
  quantize_8(qp, coeff_ptr, iscan, log_scale, qcoeff_ptr, dqcoeff_ptr, &eob,
             use_tcq_deadzone_boost);
  coeff_ptr += 8;
  qcoeff_ptr += 8;
  dqcoeff_ptr += 8;
  iscan += 8;
  n_coeffs -= 8;
  update_qp(qp);

  // Most AC coefficients quantize to zero: test 16 of them at a time.
  const __m256i all_ones = _mm256_set1_epi32(-1);
  for (; n_coeffs >= 16; n_coeffs -= 16) {
    const __m256i coeff0 = _mm256_loadu_si256((const __m256i *)coeff_ptr);
    const __m256i coeff1 = _mm256_loadu_si256((const __m256i *)(coeff_ptr + 8));
    const __m256i abs0 = _mm256_abs_epi32(coeff0);
    const __m256i abs1 = _mm256_abs_epi32(coeff1);
    const __m256i mask0 =
        zero_mask(qp, abs0, log_scale, use_tcq_deadzone_boost);
    const __m256i mask1 =
        zero_mask(qp, abs1, log_scale, use_tcq_deadzone_boost);
    if (_mm256_testc_si256(_mm256_and_si256(mask0, mask1), all_ones)) {
      const __m256i zero = _mm256_setzero_si256();
      _mm256_storeu_si256((__m256i *)qcoeff_ptr, zero);
      _mm256_storeu_si256((__m256i *)(qcoeff_ptr + 8), zero);
      _mm256_storeu_si256((__m256i *)dqcoeff_ptr, zero);
      _mm256_storeu_si256((__m256i *)(dqcoeff_ptr + 8), zero);
    } else {
      quantize(qp, coeff0, abs0, mask0, iscan, log_scale, qcoeff_ptr,
               dqcoeff_ptr, &eob);
      quantize(qp, coeff1, abs1, mask1, iscan + 8, log_scale, qcoeff_ptr + 8,
               dqcoeff_ptr + 8, &eob);
    }
    coeff_ptr += 16;
    qcoeff_ptr += 16;
    dqcoeff_ptr += 16;
    iscan += 16;
  }
  if (n_coeffs > 0) {
    quantize_8(qp, coeff_ptr, iscan, log_scale, qcoeff_ptr, dqcoeff_ptr, &eob,
               use_tcq_deadzone_boost);
  }
  *eob_ptr = get_max_eob(eob);
}

void av2_highbd_quantize_fp_avx2(
    const int use_tcq_deadzone_boost, const tran_low_t *coeff_ptr,
    intptr_t n_coeffs, const int32_t *zbin_ptr, const int32_t *round_ptr,
    const int32_t *quant_ptr, const int32_t *quant_shift_ptr,
    tran_low_t *qcoeff_ptr, tran_low_t *dqcoeff_ptr, const int32_t *dequant_ptr,
    uint16_t *eob_ptr, const int16_t *scan, const int16_t *iscan,
    int log_scale) {
  (void)scan;
  (void)zbin_ptr;
  (void)quant_shift_ptr;
  // n_coeffs is a multiple of 8.
  if (use_tcq_deadzone_boost == 1) {
    quantize_fp(1, coeff_ptr, n_coeffs, round_ptr, quant_ptr, qcoeff_ptr,
                dqcoeff_ptr, dequant_ptr, eob_ptr, iscan, log_scale);
  } else {
    quantize_fp(0, coeff_ptr, n_coeffs, round_ptr, quant_ptr, qcoeff_ptr,
                dqcoeff_ptr, dequant_ptr, eob_ptr, iscan, log_scale);
  }
}

static AVM_FORCE_INLINE __m256i sum_sq_epi32_avx2(__m256i v) {
  const __m256i vh = _mm256_srli_epi64(v, 32);
  return _mm256_add_epi64(_mm256_mul_epi32(v, v), _mm256_mul_epi32(vh, vh));
}

static AVM_FORCE_INLINE void quantize_yrd_8(
    const __m256i *qp, __m256i abs_coeff, __m256i mask,
    const int16_t *iscan_ptr, int log_scale, int compute_sse, __m256i *eob,
    __m256i *sum_satd, __m256i *sum_dist, __m256i *sum_sse) {
  if (LIKELY(_mm256_testc_si256(mask, _mm256_set1_epi32(-1)))) {
    if (compute_sse) {
      const __m256i c2 = sum_sq_epi32_avx2(abs_coeff);
      *sum_sse = _mm256_add_epi64(*sum_sse, c2);
      *sum_dist = _mm256_add_epi64(*sum_dist, c2);
    }
    return;
  }
  const __m256i round = _mm256_set1_epi32((1 << QUANT_TABLE_BITS) >> 1);
  __m256i q = _mm256_add_epi32(abs_coeff, qp[0]);
  __m256i q_lo = _mm256_mul_epi32(q, qp[1]);
  __m256i q_hi = _mm256_srli_epi64(q, 32);
  const __m256i qp_hi = _mm256_srli_epi64(qp[1], 32);
  q_hi = _mm256_mul_epi32(q_hi, qp_hi);
  q_lo = _mm256_srli_epi64(q_lo, 16 - log_scale + QUANT_FP_BITS);
  q_hi = _mm256_slli_epi64(q_hi, 32 - (16 - log_scale + QUANT_FP_BITS));
  q = _mm256_blend_epi32(q_lo, q_hi, 0xAA);
  q = _mm256_andnot_si256(mask, q);

  __m256i dq = _mm256_mullo_epi32(q, qp[2]);
  dq = _mm256_add_epi64(dq, round);
  dq = _mm256_srai_epi32(dq, log_scale + QUANT_TABLE_BITS);

  const __m256i nz_mask = _mm256_cmpgt_epi32(q, _mm256_setzero_si256());
  *sum_satd = _mm256_add_epi32(*sum_satd, q);
  *eob = get_max_lane_eob(iscan_ptr, *eob, nz_mask);

  const __m256i diff = _mm256_sub_epi32(abs_coeff, dq);
  const __m256i d2 = sum_sq_epi32_avx2(diff);
  const __m256i c2 = sum_sq_epi32_avx2(abs_coeff);
  if (compute_sse) {
    *sum_sse = _mm256_add_epi64(*sum_sse, c2);
    *sum_dist = _mm256_add_epi64(*sum_dist, d2);
  } else {
    *sum_dist = _mm256_add_epi64(*sum_dist, _mm256_sub_epi64(d2, c2));
  }
}

static AVM_FORCE_INLINE void quantize_fp_yrd_impl(
    const tran_low_t *coeff_ptr, intptr_t n_coeffs, const int32_t *round_ptr,
    const int32_t *quant_ptr, const int32_t *dequant_ptr, const int16_t *iscan,
    int log_scale, int bd, int compute_sse, uint16_t *eob_ptr, int *satd_ptr,
    int64_t *dist_ptr, int64_t *sse_ptr) {
  __m256i qp[4];
  init_qp(round_ptr, quant_ptr, dequant_ptr, log_scale, qp);

  __m256i eob = _mm256_setzero_si256();
  __m256i sum_satd = _mm256_setzero_si256();
  __m256i sum_dist = _mm256_setzero_si256();
  __m256i sum_sse = _mm256_setzero_si256();

  const __m256i c_dc = _mm256_loadu_si256((const __m256i *)coeff_ptr);
  const __m256i abs_dc = _mm256_abs_epi32(c_dc);
  quantize_yrd_8(qp, abs_dc, zero_mask(qp, abs_dc, log_scale, 0), iscan,
                 log_scale, compute_sse, &eob, &sum_satd, &sum_dist, &sum_sse);
  coeff_ptr += 8;
  iscan += 8;
  n_coeffs -= 8;
  update_qp(qp);

  const __m256i all_ones = _mm256_set1_epi32(-1);
  for (; n_coeffs >= 16; n_coeffs -= 16) {
    const __m256i coeff0 = _mm256_loadu_si256((const __m256i *)coeff_ptr);
    const __m256i coeff1 = _mm256_loadu_si256((const __m256i *)(coeff_ptr + 8));
    const __m256i abs0 = _mm256_abs_epi32(coeff0);
    const __m256i abs1 = _mm256_abs_epi32(coeff1);
    const __m256i mask0 = zero_mask(qp, abs0, log_scale, 0);
    const __m256i mask1 = zero_mask(qp, abs1, log_scale, 0);
    if (_mm256_testc_si256(_mm256_and_si256(mask0, mask1), all_ones)) {
      if (compute_sse) {
        const __m256i c2 =
            _mm256_add_epi64(sum_sq_epi32_avx2(abs0), sum_sq_epi32_avx2(abs1));
        sum_sse = _mm256_add_epi64(sum_sse, c2);
        sum_dist = _mm256_add_epi64(sum_dist, c2);
      }
    } else {
      quantize_yrd_8(qp, abs0, mask0, iscan, log_scale, compute_sse, &eob,
                     &sum_satd, &sum_dist, &sum_sse);
      quantize_yrd_8(qp, abs1, mask1, iscan + 8, log_scale, compute_sse, &eob,
                     &sum_satd, &sum_dist, &sum_sse);
    }
    coeff_ptr += 16;
    iscan += 16;
  }
  if (n_coeffs > 0) {
    const __m256i coeff0 = _mm256_loadu_si256((const __m256i *)coeff_ptr);
    const __m256i abs0 = _mm256_abs_epi32(coeff0);
    quantize_yrd_8(qp, abs0, zero_mask(qp, abs0, log_scale, 0), iscan,
                   log_scale, compute_sse, &eob, &sum_satd, &sum_dist,
                   &sum_sse);
  }

  *eob_ptr = get_max_eob(eob);

  const __m128i satd_128 = _mm_add_epi32(_mm256_castsi256_si128(sum_satd),
                                         _mm256_extracti128_si256(sum_satd, 1));
  const __m128i satd_64 = _mm_add_epi32(satd_128, _mm_srli_si128(satd_128, 8));
  const __m128i satd_32 = _mm_add_epi32(satd_64, _mm_srli_epi64(satd_64, 32));
  *satd_ptr = _mm_cvtsi128_si32(satd_32);

  int64_t d_arr[4];
  _mm256_storeu_si256((__m256i *)d_arr, sum_dist);
  const int64_t error = d_arr[0] + d_arr[1] + d_arr[2] + d_arr[3];
  if (compute_sse) {
    int64_t s_arr[4];
    _mm256_storeu_si256((__m256i *)s_arr, sum_sse);
    const int64_t sqcoeff = s_arr[0] + s_arr[1] + s_arr[2] + s_arr[3];
    const int shift = 2 * (bd - 8);
    const int rounding = shift > 0 ? (1 << (shift - 1)) : 0;
    *dist_ptr = (error + rounding) >> shift;
    *sse_ptr = (sqcoeff + rounding) >> shift;
  } else {
    *dist_ptr = error;
    *sse_ptr = 0;
  }
}

void av2_highbd_quantize_fp_yrd_avx2(
    const tran_low_t *coeff_ptr, intptr_t n_coeffs, const int32_t *round_ptr,
    const int32_t *quant_ptr, const int32_t *dequant_ptr, const int16_t *iscan,
    int log_scale, int bd, int compute_sse, uint16_t *eob_ptr, int *satd_ptr,
    int64_t *dist_ptr, int64_t *sse_ptr) {
  if (compute_sse) {
    quantize_fp_yrd_impl(coeff_ptr, n_coeffs, round_ptr, quant_ptr, dequant_ptr,
                         iscan, log_scale, bd, 1, eob_ptr, satd_ptr, dist_ptr,
                         sse_ptr);
  } else {
    quantize_fp_yrd_impl(coeff_ptr, n_coeffs, round_ptr, quant_ptr, dequant_ptr,
                         iscan, log_scale, bd, 0, eob_ptr, satd_ptr, dist_ptr,
                         sse_ptr);
  }
}

static AVM_FORCE_INLINE void hadamard_col8_epi16_sse2(__m128i *in, int iter) {
  __m128i a0 = in[0];
  __m128i a1 = in[1];
  __m128i a2 = in[2];
  __m128i a3 = in[3];
  __m128i a4 = in[4];
  __m128i a5 = in[5];
  __m128i a6 = in[6];
  __m128i a7 = in[7];

  __m128i b0 = _mm_add_epi16(a0, a1);
  __m128i b1 = _mm_sub_epi16(a0, a1);
  __m128i b2 = _mm_add_epi16(a2, a3);
  __m128i b3 = _mm_sub_epi16(a2, a3);
  __m128i b4 = _mm_add_epi16(a4, a5);
  __m128i b5 = _mm_sub_epi16(a4, a5);
  __m128i b6 = _mm_add_epi16(a6, a7);
  __m128i b7 = _mm_sub_epi16(a6, a7);

  a0 = _mm_add_epi16(b0, b2);
  a1 = _mm_add_epi16(b1, b3);
  a2 = _mm_sub_epi16(b0, b2);
  a3 = _mm_sub_epi16(b1, b3);
  a4 = _mm_add_epi16(b4, b6);
  a5 = _mm_add_epi16(b5, b7);
  a6 = _mm_sub_epi16(b4, b6);
  a7 = _mm_sub_epi16(b5, b7);

  if (iter == 0) {
    b0 = _mm_add_epi16(a0, a4);
    b7 = _mm_add_epi16(a1, a5);
    b3 = _mm_add_epi16(a2, a6);
    b4 = _mm_add_epi16(a3, a7);
    b2 = _mm_sub_epi16(a0, a4);
    b6 = _mm_sub_epi16(a1, a5);
    b1 = _mm_sub_epi16(a2, a6);
    b5 = _mm_sub_epi16(a3, a7);

    a0 = _mm_unpacklo_epi16(b0, b1);
    a1 = _mm_unpacklo_epi16(b2, b3);
    a2 = _mm_unpacklo_epi16(b4, b5);
    a3 = _mm_unpacklo_epi16(b6, b7);
    a4 = _mm_unpackhi_epi16(b0, b1);
    a5 = _mm_unpackhi_epi16(b2, b3);
    a6 = _mm_unpackhi_epi16(b4, b5);
    a7 = _mm_unpackhi_epi16(b6, b7);

    b0 = _mm_unpacklo_epi32(a0, a1);
    b1 = _mm_unpacklo_epi32(a2, a3);
    b2 = _mm_unpackhi_epi32(a0, a1);
    b3 = _mm_unpackhi_epi32(a2, a3);
    b4 = _mm_unpacklo_epi32(a4, a5);
    b5 = _mm_unpacklo_epi32(a6, a7);
    b6 = _mm_unpackhi_epi32(a4, a5);
    b7 = _mm_unpackhi_epi32(a6, a7);

    // Match avm_highbd_hadamard_8x8_avx2 column permutation [0,4,1,5,2,6,3,7]
    // for exact EOB parity with the 32-bit AVX2 Hadamard transform.
    in[0] = _mm_unpacklo_epi64(b0, b1);
    in[1] = _mm_unpacklo_epi64(b4, b5);
    in[2] = _mm_unpackhi_epi64(b0, b1);
    in[3] = _mm_unpackhi_epi64(b4, b5);
    in[4] = _mm_unpacklo_epi64(b2, b3);
    in[5] = _mm_unpacklo_epi64(b6, b7);
    in[6] = _mm_unpackhi_epi64(b2, b3);
    in[7] = _mm_unpackhi_epi64(b6, b7);
  } else {
    in[0] = _mm_add_epi16(a0, a4);
    in[7] = _mm_add_epi16(a1, a5);
    in[3] = _mm_add_epi16(a2, a6);
    in[4] = _mm_add_epi16(a3, a7);
    in[2] = _mm_sub_epi16(a0, a4);
    in[6] = _mm_sub_epi16(a1, a5);
    in[1] = _mm_sub_epi16(a2, a6);
    in[5] = _mm_sub_epi16(a3, a7);
  }
}

static AVM_FORCE_INLINE void hadamard_col8_epi16_avx2(__m256i *in, int iter) {
  __m256i a0 = in[0];
  __m256i a1 = in[1];
  __m256i a2 = in[2];
  __m256i a3 = in[3];
  __m256i a4 = in[4];
  __m256i a5 = in[5];
  __m256i a6 = in[6];
  __m256i a7 = in[7];

  __m256i b0 = _mm256_add_epi16(a0, a1);
  __m256i b1 = _mm256_sub_epi16(a0, a1);
  __m256i b2 = _mm256_add_epi16(a2, a3);
  __m256i b3 = _mm256_sub_epi16(a2, a3);
  __m256i b4 = _mm256_add_epi16(a4, a5);
  __m256i b5 = _mm256_sub_epi16(a4, a5);
  __m256i b6 = _mm256_add_epi16(a6, a7);
  __m256i b7 = _mm256_sub_epi16(a6, a7);

  a0 = _mm256_add_epi16(b0, b2);
  a1 = _mm256_add_epi16(b1, b3);
  a2 = _mm256_sub_epi16(b0, b2);
  a3 = _mm256_sub_epi16(b1, b3);
  a4 = _mm256_add_epi16(b4, b6);
  a5 = _mm256_add_epi16(b5, b7);
  a6 = _mm256_sub_epi16(b4, b6);
  a7 = _mm256_sub_epi16(b5, b7);

  if (iter == 0) {
    b0 = _mm256_add_epi16(a0, a4);
    b7 = _mm256_add_epi16(a1, a5);
    b3 = _mm256_add_epi16(a2, a6);
    b4 = _mm256_add_epi16(a3, a7);
    b2 = _mm256_sub_epi16(a0, a4);
    b6 = _mm256_sub_epi16(a1, a5);
    b1 = _mm256_sub_epi16(a2, a6);
    b5 = _mm256_sub_epi16(a3, a7);

    a0 = _mm256_unpacklo_epi16(b0, b1);
    a1 = _mm256_unpacklo_epi16(b2, b3);
    a2 = _mm256_unpacklo_epi16(b4, b5);
    a3 = _mm256_unpacklo_epi16(b6, b7);
    a4 = _mm256_unpackhi_epi16(b0, b1);
    a5 = _mm256_unpackhi_epi16(b2, b3);
    a6 = _mm256_unpackhi_epi16(b4, b5);
    a7 = _mm256_unpackhi_epi16(b6, b7);

    b0 = _mm256_unpacklo_epi32(a0, a1);
    b1 = _mm256_unpacklo_epi32(a2, a3);
    b2 = _mm256_unpackhi_epi32(a0, a1);
    b3 = _mm256_unpackhi_epi32(a2, a3);
    b4 = _mm256_unpacklo_epi32(a4, a5);
    b5 = _mm256_unpacklo_epi32(a6, a7);
    b6 = _mm256_unpackhi_epi32(a4, a5);
    b7 = _mm256_unpackhi_epi32(a6, a7);

    // Match avm_highbd_hadamard_8x8_avx2 column permutation [0,4,1,5,2,6,3,7]
    // for exact EOB parity with the 32-bit AVX2 Hadamard transform.
    in[0] = _mm256_unpacklo_epi64(b0, b1);
    in[1] = _mm256_unpacklo_epi64(b4, b5);
    in[2] = _mm256_unpackhi_epi64(b0, b1);
    in[3] = _mm256_unpackhi_epi64(b4, b5);
    in[4] = _mm256_unpacklo_epi64(b2, b3);
    in[5] = _mm256_unpacklo_epi64(b6, b7);
    in[6] = _mm256_unpackhi_epi64(b2, b3);
    in[7] = _mm256_unpackhi_epi64(b6, b7);
  } else {
    in[0] = _mm256_add_epi16(a0, a4);
    in[7] = _mm256_add_epi16(a1, a5);
    in[3] = _mm256_add_epi16(a2, a6);
    in[4] = _mm256_add_epi16(a3, a7);
    in[2] = _mm256_sub_epi16(a0, a4);
    in[6] = _mm256_sub_epi16(a1, a5);
    in[1] = _mm256_sub_epi16(a2, a6);
    in[5] = _mm256_sub_epi16(a3, a7);
  }
}

static AVM_FORCE_INLINE void quantize_yrd_16_ac_epi16(
    const __m256i *qp, __m256i coeff16, __m256i v_thresh_ac,
    const int16_t *iscan_ptr, int log_scale, int compute_sse, __m256i *eob,
    __m256i *sum_satd, __m256i *sum_dist, __m256i *sum_sse) {
  const __m256i abs16 = _mm256_abs_epi16(coeff16);
  const __m256i mask16 = _mm256_cmpgt_epi16(v_thresh_ac, abs16);
  if (LIKELY(_mm256_testc_si256(mask16, _mm256_set1_epi32(-1)))) {
    if (compute_sse) {
      const __m256i sq32 = _mm256_madd_epi16(abs16, abs16);
      const __m256i mask32 = _mm256_set1_epi64x(0xFFFFFFFFULL);
      const __m256i c2 = _mm256_add_epi64(_mm256_and_si256(sq32, mask32),
                                          _mm256_srli_epi64(sq32, 32));
      *sum_sse = _mm256_add_epi64(*sum_sse, c2);
      *sum_dist = _mm256_add_epi64(*sum_dist, c2);
    }
    return;
  }
  const __m128i abs_lo = _mm256_castsi256_si128(abs16);
  const __m128i abs_hi = _mm256_extracti128_si256(abs16, 1);
  const __m128i mask_lo = _mm256_castsi256_si128(mask16);
  const __m128i mask_hi = _mm256_extracti128_si256(mask16, 1);
  quantize_yrd_8(qp, _mm256_cvtepu16_epi32(abs_lo),
                 _mm256_cvtepi16_epi32(mask_lo), iscan_ptr, log_scale,
                 compute_sse, eob, sum_satd, sum_dist, sum_sse);
  quantize_yrd_8(qp, _mm256_cvtepu16_epi32(abs_hi),
                 _mm256_cvtepi16_epi32(mask_hi), iscan_ptr + 8, log_scale,
                 compute_sse, eob, sum_satd, sum_dist, sum_sse);
}

static AVM_FORCE_INLINE void finish_yrd_8bit(__m256i eob, __m256i sum_satd,
                                             __m256i sum_dist, __m256i sum_sse,
                                             int compute_sse, uint16_t *eob_ptr,
                                             int *satd_ptr, int64_t *dist_ptr,
                                             int64_t *sse_ptr) {
  *eob_ptr = get_max_eob(eob);
  const __m128i satd_128 = _mm_add_epi32(_mm256_castsi256_si128(sum_satd),
                                         _mm256_extracti128_si256(sum_satd, 1));
  const __m128i satd_64 = _mm_add_epi32(satd_128, _mm_srli_si128(satd_128, 8));
  const __m128i satd_32 = _mm_add_epi32(satd_64, _mm_srli_epi64(satd_64, 32));
  *satd_ptr = _mm_cvtsi128_si32(satd_32);

  int64_t d_arr[4];
  _mm256_storeu_si256((__m256i *)d_arr, sum_dist);
  *dist_ptr = d_arr[0] + d_arr[1] + d_arr[2] + d_arr[3];
  if (compute_sse) {
    int64_t s_arr[4];
    _mm256_storeu_si256((__m256i *)s_arr, sum_sse);
    *sse_ptr = s_arr[0] + s_arr[1] + s_arr[2] + s_arr[3];
  } else {
    *sse_ptr = 0;
  }
}

static AVM_FORCE_INLINE void hadamard_8x8_quantize_fp_yrd_impl(
    const int16_t *src_diff, ptrdiff_t src_stride, const int32_t *round_ptr,
    const int32_t *quant_ptr, const int32_t *dequant_ptr, const int16_t *iscan,
    int compute_sse, uint16_t *eob_ptr, int *satd_ptr, int64_t *dist_ptr,
    int64_t *sse_ptr) {
  __m128i r[8];
  r[0] = _mm_loadu_si128((const __m128i *)src_diff);
  r[1] = _mm_loadu_si128((const __m128i *)(src_diff += src_stride));
  r[2] = _mm_loadu_si128((const __m128i *)(src_diff += src_stride));
  r[3] = _mm_loadu_si128((const __m128i *)(src_diff += src_stride));
  r[4] = _mm_loadu_si128((const __m128i *)(src_diff += src_stride));
  r[5] = _mm_loadu_si128((const __m128i *)(src_diff += src_stride));
  r[6] = _mm_loadu_si128((const __m128i *)(src_diff += src_stride));
  r[7] = _mm_loadu_si128((const __m128i *)(src_diff + src_stride));

  hadamard_col8_epi16_sse2(r, 0);
  hadamard_col8_epi16_sse2(r, 1);

  __m256i qp[4];
  init_qp(round_ptr, quant_ptr, dequant_ptr, /*log_scale=*/0, qp);
  const int shift_dz = 1 + QUANT_TABLE_BITS;
  const int thresh_ac = (dequant_ptr[1] + (1 << shift_dz) - 1) >> shift_dz;
  assert(thresh_ac >= 0 && thresh_ac <= INT16_MAX);
  const __m256i v_thresh_ac = _mm256_set1_epi16((int16_t)thresh_ac);

  __m256i eob = _mm256_setzero_si256();
  __m256i sum_satd = _mm256_setzero_si256();
  __m256i sum_dist = _mm256_setzero_si256();
  __m256i sum_sse = _mm256_setzero_si256();

  const __m256i abs_dc = _mm256_cvtepu16_epi32(_mm_abs_epi16(r[0]));
  quantize_yrd_8(qp, abs_dc, zero_mask(qp, abs_dc, 0, 0), iscan, 0, compute_sse,
                 &eob, &sum_satd, &sum_dist, &sum_sse);
  update_qp(qp);

  const __m256i abs_r1 = _mm256_cvtepu16_epi32(_mm_abs_epi16(r[1]));
  quantize_yrd_8(qp, abs_r1, zero_mask(qp, abs_r1, 0, 0), iscan + 8, 0,
                 compute_sse, &eob, &sum_satd, &sum_dist, &sum_sse);

  quantize_yrd_16_ac_epi16(
      qp, _mm256_inserti128_si256(_mm256_castsi128_si256(r[2]), r[3], 1),
      v_thresh_ac, iscan + 16, 0, compute_sse, &eob, &sum_satd, &sum_dist,
      &sum_sse);
  quantize_yrd_16_ac_epi16(
      qp, _mm256_inserti128_si256(_mm256_castsi128_si256(r[4]), r[5], 1),
      v_thresh_ac, iscan + 32, 0, compute_sse, &eob, &sum_satd, &sum_dist,
      &sum_sse);
  quantize_yrd_16_ac_epi16(
      qp, _mm256_inserti128_si256(_mm256_castsi128_si256(r[6]), r[7], 1),
      v_thresh_ac, iscan + 48, 0, compute_sse, &eob, &sum_satd, &sum_dist,
      &sum_sse);

  finish_yrd_8bit(eob, sum_satd, sum_dist, sum_sse, compute_sse, eob_ptr,
                  satd_ptr, dist_ptr, sse_ptr);
}

static AVM_FORCE_INLINE void hadamard_16x16_quantize_fp_yrd_impl(
    const int16_t *src_diff, ptrdiff_t src_stride, const int32_t *round_ptr,
    const int32_t *quant_ptr, const int32_t *dequant_ptr, const int16_t *iscan,
    int compute_sse, uint16_t *eob_ptr, int *satd_ptr, int64_t *dist_ptr,
    int64_t *sse_ptr) {
  __m256i top[8];
  const int16_t *p = src_diff;
  for (int i = 0; i < 8; ++i) {
    top[i] = _mm256_loadu_si256((const __m256i *)p);
    p += src_stride;
  }
  hadamard_col8_epi16_avx2(top, 0);
  hadamard_col8_epi16_avx2(top, 1);

  __m256i bot[8];
  for (int i = 0; i < 8; ++i) {
    bot[i] = _mm256_loadu_si256((const __m256i *)p);
    p += src_stride;
  }
  hadamard_col8_epi16_avx2(bot, 0);
  hadamard_col8_epi16_avx2(bot, 1);

  __m256i qp[4];
  init_qp(round_ptr, quant_ptr, dequant_ptr, /*log_scale=*/0, qp);
  const int shift_dz = 1 + QUANT_TABLE_BITS;
  const int thresh_ac = (dequant_ptr[1] + (1 << shift_dz) - 1) >> shift_dz;
  assert(thresh_ac >= 0 && thresh_ac <= INT16_MAX);
  const __m256i v_thresh_ac = _mm256_set1_epi16((int16_t)thresh_ac);

  __m256i eob = _mm256_setzero_si256();
  __m256i sum_satd = _mm256_setzero_si256();
  __m256i sum_dist = _mm256_setzero_si256();
  __m256i sum_sse = _mm256_setzero_si256();

  for (int k = 0; k < 4; ++k) {
    const __m256i q0 =
        _mm256_permute2x128_si256(top[2 * k], top[2 * k + 1], 0x20);
    const __m256i q1 =
        _mm256_permute2x128_si256(top[2 * k], top[2 * k + 1], 0x31);
    const __m256i q2 =
        _mm256_permute2x128_si256(bot[2 * k], bot[2 * k + 1], 0x20);
    const __m256i q3 =
        _mm256_permute2x128_si256(bot[2 * k], bot[2 * k + 1], 0x31);

    const __m256i b0 = _mm256_srai_epi16(_mm256_add_epi16(q0, q1), 1);
    const __m256i b1 = _mm256_srai_epi16(_mm256_sub_epi16(q0, q1), 1);
    const __m256i b2 = _mm256_srai_epi16(_mm256_add_epi16(q2, q3), 1);
    const __m256i b3 = _mm256_srai_epi16(_mm256_sub_epi16(q2, q3), 1);

    const __m256i c0 = _mm256_add_epi16(b0, b2);
    const __m256i c1 = _mm256_add_epi16(b1, b3);
    const __m256i c2 = _mm256_sub_epi16(b0, b2);
    const __m256i c3 = _mm256_sub_epi16(b1, b3);

    const int off = 16 * k;
    if (k == 0) {
      const __m256i abs_c0 = _mm256_abs_epi16(c0);
      const __m256i abs_dc =
          _mm256_cvtepu16_epi32(_mm256_castsi256_si128(abs_c0));
      quantize_yrd_8(qp, abs_dc, zero_mask(qp, abs_dc, 0, 0), iscan, 0,
                     compute_sse, &eob, &sum_satd, &sum_dist, &sum_sse);
      update_qp(qp);
      const __m256i abs_hi =
          _mm256_cvtepu16_epi32(_mm256_extracti128_si256(abs_c0, 1));
      quantize_yrd_8(qp, abs_hi, zero_mask(qp, abs_hi, 0, 0), iscan + 8, 0,
                     compute_sse, &eob, &sum_satd, &sum_dist, &sum_sse);
    } else {
      quantize_yrd_16_ac_epi16(qp, c0, v_thresh_ac, iscan + off, 0, compute_sse,
                               &eob, &sum_satd, &sum_dist, &sum_sse);
    }
    quantize_yrd_16_ac_epi16(qp, c1, v_thresh_ac, iscan + 64 + off, 0,
                             compute_sse, &eob, &sum_satd, &sum_dist, &sum_sse);
    quantize_yrd_16_ac_epi16(qp, c2, v_thresh_ac, iscan + 128 + off, 0,
                             compute_sse, &eob, &sum_satd, &sum_dist, &sum_sse);
    quantize_yrd_16_ac_epi16(qp, c3, v_thresh_ac, iscan + 192 + off, 0,
                             compute_sse, &eob, &sum_satd, &sum_dist, &sum_sse);
  }

  finish_yrd_8bit(eob, sum_satd, sum_dist, sum_sse, compute_sse, eob_ptr,
                  satd_ptr, dist_ptr, sse_ptr);
}

void av2_highbd_hadamard_8x8_quantize_fp_yrd_avx2(
    const int16_t *src_diff, ptrdiff_t src_stride, const int32_t *round_ptr,
    const int32_t *quant_ptr, const int32_t *dequant_ptr, const int16_t *iscan,
    int compute_sse, uint16_t *eob_ptr, int *satd_ptr, int64_t *dist_ptr,
    int64_t *sse_ptr) {
  if (compute_sse) {
    hadamard_8x8_quantize_fp_yrd_impl(src_diff, src_stride, round_ptr,
                                      quant_ptr, dequant_ptr, iscan, 1, eob_ptr,
                                      satd_ptr, dist_ptr, sse_ptr);
  } else {
    hadamard_8x8_quantize_fp_yrd_impl(src_diff, src_stride, round_ptr,
                                      quant_ptr, dequant_ptr, iscan, 0, eob_ptr,
                                      satd_ptr, dist_ptr, sse_ptr);
  }
}

void av2_highbd_hadamard_16x16_quantize_fp_yrd_avx2(
    const int16_t *src_diff, ptrdiff_t src_stride, const int32_t *round_ptr,
    const int32_t *quant_ptr, const int32_t *dequant_ptr, const int16_t *iscan,
    int compute_sse, uint16_t *eob_ptr, int *satd_ptr, int64_t *dist_ptr,
    int64_t *sse_ptr) {
  if (compute_sse) {
    hadamard_16x16_quantize_fp_yrd_impl(src_diff, src_stride, round_ptr,
                                        quant_ptr, dequant_ptr, iscan, 1,
                                        eob_ptr, satd_ptr, dist_ptr, sse_ptr);
  } else {
    hadamard_16x16_quantize_fp_yrd_impl(src_diff, src_stride, round_ptr,
                                        quant_ptr, dequant_ptr, iscan, 0,
                                        eob_ptr, satd_ptr, dist_ptr, sse_ptr);
  }
}
