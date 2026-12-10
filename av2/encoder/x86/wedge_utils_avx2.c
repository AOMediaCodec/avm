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
#include <smmintrin.h>

#include "config/av2_rtcd.h"

#include "avm_dsp/x86/synonyms.h"
#include "avm_dsp/x86/synonyms_avx2.h"
#include "avm/avm_integer.h"

#include "av2/common/reconinter.h"

#define MAX_MASK_VALUE (1 << WEDGE_WEIGHT_BITS)

#define WEDGE_SSE_16(OFFSET, ACCUM_VALUE)                                     \
  do {                                                                        \
    const __m256i v_r0_w =                                                    \
        _mm256_lddqu_si256((const __m256i *)(r1 + n + OFFSET));               \
    const __m256i v_d0_w =                                                    \
        _mm256_lddqu_si256((const __m256i *)(d + n + OFFSET));                \
    const __m128i v_m01_b =                                                   \
        _mm_lddqu_si128((const __m128i *)(m + n + OFFSET));                   \
                                                                              \
    const __m256i v_rd0l_w = _mm256_unpacklo_epi16(v_d0_w, v_r0_w);           \
    const __m256i v_rd0h_w = _mm256_unpackhi_epi16(v_d0_w, v_r0_w);           \
    const __m256i v_m0_w = _mm256_cvtepu8_epi16(v_m01_b);                     \
                                                                              \
    const __m256i v_m0l_w = _mm256_unpacklo_epi16(v_m0_w, v_mask_max_w);      \
    const __m256i v_m0h_w = _mm256_unpackhi_epi16(v_m0_w, v_mask_max_w);      \
                                                                              \
    const __m256i v_t0l_d = _mm256_madd_epi16(v_rd0l_w, v_m0l_w);             \
    const __m256i v_t0h_d = _mm256_madd_epi16(v_rd0h_w, v_m0h_w);             \
                                                                              \
    const __m256i v_t0_w = _mm256_packs_epi32(v_t0l_d, v_t0h_d);              \
                                                                              \
    const __m256i v_sq0_d = _mm256_madd_epi16(v_t0_w, v_t0_w);                \
                                                                              \
    const __m256i v_sum0_q = _mm256_add_epi64(                                \
        _mm256_and_si256(v_sq0_d, v_zext_q), _mm256_srli_epi64(v_sq0_d, 32)); \
                                                                              \
    ACCUM_VALUE = v_sum0_q;                                                   \
  } while (0)

/**
 * See av2_wedge_sse_from_residuals_c
 */
uint64_t av2_wedge_sse_from_residuals_avx2(const int16_t *r1, const int16_t *d,
                                           const uint8_t *m, int N) {
  int n = -N;

  uint64_t csse;

  const __m256i v_mask_max_w = _mm256_set1_epi16(MAX_MASK_VALUE);
  const __m256i v_zext_q = yy_set1_64_from_32i(0xffffffff);

  __m256i v_acc0_q = _mm256_setzero_si256();
  __m256i v_acc0_q_offset_0, v_acc0_q_offset_16, v_acc0_q_offset_32,
      v_acc0_q_offset_48;

  assert(N % 64 == 0);

  r1 += N;
  d += N;
  m += N;

  do {
    WEDGE_SSE_16(0, v_acc0_q_offset_0);
    WEDGE_SSE_16(16, v_acc0_q_offset_16);
    WEDGE_SSE_16(32, v_acc0_q_offset_32);
    WEDGE_SSE_16(48, v_acc0_q_offset_48);

    v_acc0_q = _mm256_add_epi64(v_acc0_q, v_acc0_q_offset_0);
    v_acc0_q = _mm256_add_epi64(v_acc0_q, v_acc0_q_offset_16);
    v_acc0_q = _mm256_add_epi64(v_acc0_q, v_acc0_q_offset_32);
    v_acc0_q = _mm256_add_epi64(v_acc0_q, v_acc0_q_offset_48);

    n += 64;
  } while (n);

  v_acc0_q = _mm256_add_epi64(v_acc0_q, _mm256_srli_si256(v_acc0_q, 8));
  __m128i v_acc_q_0 = _mm256_castsi256_si128(v_acc0_q);
  __m128i v_acc_q_1 = _mm256_extracti128_si256(v_acc0_q, 1);
  v_acc_q_0 = _mm_add_epi64(v_acc_q_0, v_acc_q_1);
#if ARCH_X86_64
  csse = (uint64_t)_mm_extract_epi64(v_acc_q_0, 0);
#else
  xx_storel_64(&csse, v_acc_q_0);
#endif

  return ROUND_POWER_OF_TWO(csse, 2 * WEDGE_WEIGHT_BITS);
}

/**
 * See av2_wedge_sign_from_residuals_c
 */
int8_t av2_wedge_sign_from_residuals_avx2(const int16_t *ds, const uint8_t *m,
                                          int N, int64_t limit) {
  int64_t acc;
  __m256i v_acc0_d = _mm256_setzero_si256();

  // Input size limited to 8192 by the use of 32 bit accumulators and m
  // being between [0, 64]. Overflow might happen at larger sizes,
  // though it is practically impossible on real video input.
  assert(N < 8192);
  assert(N % 64 == 0);

  do {
    const __m256i v_m01_b = _mm256_lddqu_si256((__m256i *)(m));
    const __m256i v_m23_b = _mm256_lddqu_si256((__m256i *)(m + 32));

    const __m256i v_d0_w = _mm256_lddqu_si256((__m256i *)(ds));
    const __m256i v_d1_w = _mm256_lddqu_si256((__m256i *)(ds + 16));
    const __m256i v_d2_w = _mm256_lddqu_si256((__m256i *)(ds + 32));
    const __m256i v_d3_w = _mm256_lddqu_si256((__m256i *)(ds + 48));

    const __m256i v_m0_w =
        _mm256_cvtepu8_epi16(_mm256_castsi256_si128(v_m01_b));
    const __m256i v_m1_w =
        _mm256_cvtepu8_epi16(_mm256_extracti128_si256(v_m01_b, 1));
    const __m256i v_m2_w =
        _mm256_cvtepu8_epi16(_mm256_castsi256_si128(v_m23_b));
    const __m256i v_m3_w =
        _mm256_cvtepu8_epi16(_mm256_extracti128_si256(v_m23_b, 1));

    const __m256i v_p0_d = _mm256_madd_epi16(v_d0_w, v_m0_w);
    const __m256i v_p1_d = _mm256_madd_epi16(v_d1_w, v_m1_w);
    const __m256i v_p2_d = _mm256_madd_epi16(v_d2_w, v_m2_w);
    const __m256i v_p3_d = _mm256_madd_epi16(v_d3_w, v_m3_w);

    const __m256i v_p01_d = _mm256_add_epi32(v_p0_d, v_p1_d);
    const __m256i v_p23_d = _mm256_add_epi32(v_p2_d, v_p3_d);

    const __m256i v_p0123_d = _mm256_add_epi32(v_p01_d, v_p23_d);

    v_acc0_d = _mm256_add_epi32(v_acc0_d, v_p0123_d);

    ds += 64;
    m += 64;

    N -= 64;
  } while (N);

  __m256i v_sign_d = _mm256_srai_epi32(v_acc0_d, 31);
  v_acc0_d = _mm256_add_epi64(_mm256_unpacklo_epi32(v_acc0_d, v_sign_d),
                              _mm256_unpackhi_epi32(v_acc0_d, v_sign_d));

  __m256i v_acc_q = _mm256_add_epi64(v_acc0_d, _mm256_srli_si256(v_acc0_d, 8));

  __m128i v_acc_q_0 = _mm256_castsi256_si128(v_acc_q);
  __m128i v_acc_q_1 = _mm256_extracti128_si256(v_acc_q, 1);
  v_acc_q_0 = _mm_add_epi64(v_acc_q_0, v_acc_q_1);

#if ARCH_X86_64
  acc = (uint64_t)_mm_extract_epi64(v_acc_q_0, 0);
#else
  xx_storel_64(&acc, v_acc_q_0);
#endif

  return acc > limit;
}

/**
 * av2_wedge_compute_delta_squares_c
 */
void av2_wedge_compute_delta_squares_avx2(int16_t *d, const int16_t *a,
                                          const int16_t *b, int N) {
  const __m256i v_neg_w = _mm256_set1_epi32(0xffff0001);

  assert(N % 64 == 0);

  do {
    const __m256i v_a0_w = _mm256_lddqu_si256((__m256i *)(a));
    const __m256i v_b0_w = _mm256_lddqu_si256((__m256i *)(b));
    const __m256i v_a1_w = _mm256_lddqu_si256((__m256i *)(a + 16));
    const __m256i v_b1_w = _mm256_lddqu_si256((__m256i *)(b + 16));
    const __m256i v_a2_w = _mm256_lddqu_si256((__m256i *)(a + 32));
    const __m256i v_b2_w = _mm256_lddqu_si256((__m256i *)(b + 32));
    const __m256i v_a3_w = _mm256_lddqu_si256((__m256i *)(a + 48));
    const __m256i v_b3_w = _mm256_lddqu_si256((__m256i *)(b + 48));

    const __m256i v_ab0l_w = _mm256_unpacklo_epi16(v_a0_w, v_b0_w);
    const __m256i v_ab0h_w = _mm256_unpackhi_epi16(v_a0_w, v_b0_w);
    const __m256i v_ab1l_w = _mm256_unpacklo_epi16(v_a1_w, v_b1_w);
    const __m256i v_ab1h_w = _mm256_unpackhi_epi16(v_a1_w, v_b1_w);
    const __m256i v_ab2l_w = _mm256_unpacklo_epi16(v_a2_w, v_b2_w);
    const __m256i v_ab2h_w = _mm256_unpackhi_epi16(v_a2_w, v_b2_w);
    const __m256i v_ab3l_w = _mm256_unpacklo_epi16(v_a3_w, v_b3_w);
    const __m256i v_ab3h_w = _mm256_unpackhi_epi16(v_a3_w, v_b3_w);

    // Negate top word of pairs
    const __m256i v_abl0n_w = _mm256_sign_epi16(v_ab0l_w, v_neg_w);
    const __m256i v_abh0n_w = _mm256_sign_epi16(v_ab0h_w, v_neg_w);
    const __m256i v_abl1n_w = _mm256_sign_epi16(v_ab1l_w, v_neg_w);
    const __m256i v_abh1n_w = _mm256_sign_epi16(v_ab1h_w, v_neg_w);
    const __m256i v_abl2n_w = _mm256_sign_epi16(v_ab2l_w, v_neg_w);
    const __m256i v_abh2n_w = _mm256_sign_epi16(v_ab2h_w, v_neg_w);
    const __m256i v_abl3n_w = _mm256_sign_epi16(v_ab3l_w, v_neg_w);
    const __m256i v_abh3n_w = _mm256_sign_epi16(v_ab3h_w, v_neg_w);

    const __m256i v_r0l_w = _mm256_madd_epi16(v_ab0l_w, v_abl0n_w);
    const __m256i v_r0h_w = _mm256_madd_epi16(v_ab0h_w, v_abh0n_w);
    const __m256i v_r1l_w = _mm256_madd_epi16(v_ab1l_w, v_abl1n_w);
    const __m256i v_r1h_w = _mm256_madd_epi16(v_ab1h_w, v_abh1n_w);
    const __m256i v_r2l_w = _mm256_madd_epi16(v_ab2l_w, v_abl2n_w);
    const __m256i v_r2h_w = _mm256_madd_epi16(v_ab2h_w, v_abh2n_w);
    const __m256i v_r3l_w = _mm256_madd_epi16(v_ab3l_w, v_abl3n_w);
    const __m256i v_r3h_w = _mm256_madd_epi16(v_ab3h_w, v_abh3n_w);

    const __m256i v_r0_w = _mm256_packs_epi32(v_r0l_w, v_r0h_w);
    const __m256i v_r1_w = _mm256_packs_epi32(v_r1l_w, v_r1h_w);
    const __m256i v_r2_w = _mm256_packs_epi32(v_r2l_w, v_r2h_w);
    const __m256i v_r3_w = _mm256_packs_epi32(v_r3l_w, v_r3h_w);

    _mm256_store_si256((__m256i *)(d), v_r0_w);
    _mm256_store_si256((__m256i *)(d + 16), v_r1_w);
    _mm256_store_si256((__m256i *)(d + 32), v_r2_w);
    _mm256_store_si256((__m256i *)(d + 48), v_r3_w);

    a += 64;
    b += 64;
    d += 64;
    N -= 64;
  } while (N);
}

int64_t av2_wedge_init_delta_squares_avx2(int16_t *ds, const int16_t *r1,
                                          const int16_t *d, int N, int bd) {
  const int shift = 2 * (bd - 8) + 1;
  const __m256i v_ones = _mm256_set1_epi16(1);
  __m256i v_acc_d = _mm256_setzero_si256();

  assert(N % 64 == 0);

  do {
    for (int k = 0; k < 64; k += 16) {
      const __m256i v_r1 = _mm256_lddqu_si256((const __m256i *)(r1 + k));
      const __m256i v_d = _mm256_lddqu_si256((const __m256i *)(d + k));
      const __m256i v_sum = _mm256_add_epi16(_mm256_slli_epi16(v_r1, 1), v_d);
      const __m256i v_lo = _mm256_mullo_epi16(v_d, v_sum);
      const __m256i v_hi = _mm256_mulhi_epi16(v_d, v_sum);
      const __m256i v_p0 =
          _mm256_srai_epi32(_mm256_unpacklo_epi16(v_lo, v_hi), shift);
      const __m256i v_p1 =
          _mm256_srai_epi32(_mm256_unpackhi_epi16(v_lo, v_hi), shift);
      const __m256i v_ds = _mm256_packs_epi32(v_p0, v_p1);
      _mm256_storeu_si256((__m256i *)(ds + k), v_ds);
      v_acc_d = _mm256_add_epi32(v_acc_d, _mm256_madd_epi16(v_ds, v_ones));
    }
    ds += 64;
    r1 += 64;
    d += 64;
    N -= 64;
  } while (N);

  const __m256i v_sign = _mm256_srai_epi32(v_acc_d, 31);
  const __m256i v_q0 = _mm256_unpacklo_epi32(v_acc_d, v_sign);
  const __m256i v_q1 = _mm256_unpackhi_epi32(v_acc_d, v_sign);
  __m256i v_acc_q = _mm256_add_epi64(v_q0, v_q1);
  v_acc_q = _mm256_add_epi64(v_acc_q, _mm256_srli_si256(v_acc_q, 8));
  const __m128i v_sum_q = _mm_add_epi64(_mm256_castsi256_si128(v_acc_q),
                                        _mm256_extracti128_si256(v_acc_q, 1));
#if ARCH_X86_64
  return (int64_t)_mm_extract_epi64(v_sum_q, 0);
#else
  int64_t ds_sum;
  xx_storel_64(&ds_sum, v_sum_q);
  return ds_sum;
#endif
}

static AVM_INLINE int64_t summary_4x64_avx2(const __m256i sum_4x64) {
  int64_t sum;
  const __m128i sum_2x64 = _mm_add_epi64(_mm256_castsi256_si128(sum_4x64),
                                         _mm256_extracti128_si256(sum_4x64, 1));
  const __m128i sum_1x64 = _mm_add_epi64(sum_2x64, _mm_srli_si128(sum_2x64, 8));
  xx_storel_64(&sum, sum_1x64);
  return sum;
}

static AVM_INLINE void summary_32_avx2(const __m256i *sum32, __m256i *sum) {
  const __m256i sum0_4x64 =
      _mm256_cvtepu32_epi64(_mm256_castsi256_si128(*sum32));
  const __m256i sum1_4x64 =
      _mm256_cvtepu32_epi64(_mm256_extracti128_si256(*sum32, 1));
  const __m256i sum_4x64 = _mm256_add_epi64(sum0_4x64, sum1_4x64);
  *sum = _mm256_add_epi64(*sum, sum_4x64);
}

void av2_wedge_headroom_sse_avx2(const int16_t *residual1,
                                 const int16_t *diff10, int pels,
                                 int64_t *sse) {
  assert(pels % 16 == 0);
  __m256i tot0 = _mm256_setzero_si256();
  __m256i tot1 = tot0, tot2 = tot0;
  int i = 0;
  while (i < pels) {
    const int end = (i + 128 < pels) ? i + 128 : pels;
    __m256i err0 = _mm256_setzero_si256();
    __m256i err1 = err0, errw = err0;
    for (; i < end; i += 16) {
      const __m256i res1 = _mm256_loadu_si256((const __m256i *)(residual1 + i));
      const __m256i diff = _mm256_loadu_si256((const __m256i *)(diff10 + i));
      const __m256i res0 = _mm256_add_epi16(res1, diff);
      const __m256i res_min =
          _mm256_min_epi16(_mm256_abs_epi16(res1), _mm256_abs_epi16(res0));
      err0 = _mm256_add_epi32(err0, _mm256_madd_epi16(res0, res0));
      err1 = _mm256_add_epi32(err1, _mm256_madd_epi16(res1, res1));
      errw = _mm256_add_epi32(errw, _mm256_madd_epi16(res_min, res_min));
    }
    summary_32_avx2(&err0, &tot0);
    summary_32_avx2(&err1, &tot1);
    summary_32_avx2(&errw, &tot2);
  }
  sse[0] = summary_4x64_avx2(tot0);
  sse[1] = summary_4x64_avx2(tot1);
  sse[2] = summary_4x64_avx2(tot2);
}
