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

static AVM_INLINE float hsum256_ps(__m256 v) {
  __m128 lo = _mm256_castps256_ps128(v);
  const __m128 hi = _mm256_extractf128_ps(v, 1);
  lo = _mm_add_ps(lo, hi);
  const __m128 shuf = _mm_movehdup_ps(lo);
  __m128 sums = _mm_add_ps(lo, shuf);
  sums = _mm_add_ss(sums, _mm_movehl_ps(shuf, sums));
  return _mm_cvtss_f32(sums);
}

void av2_nn_propagate_layer_m_to_1_avx2(const float *input, int in_dim,
                                        const float *weights, const float *bias,
                                        float *output, int out_dim,
                                        int apply_relu) {
  assert(out_dim == 1);
  (void)out_dim;
  __m256 acc8 = _mm256_setr_ps(bias[0], 0, 0, 0, 0, 0, 0, 0);
  int in = 0;
  for (; in + 8 <= in_dim; in += 8) {
    const __m256 in_v = _mm256_loadu_ps(&input[in]);
    const __m256 w_v = _mm256_loadu_ps(&weights[in]);
    acc8 = _mm256_add_ps(acc8, _mm256_mul_ps(in_v, w_v));
  }
  float total = hsum256_ps(acc8);
  if (in + 4 <= in_dim) {
    const __m128 in_v = _mm_loadu_ps(&input[in]);
    const __m128 w_v = _mm_loadu_ps(&weights[in]);
    const __m128 mul = _mm_mul_ps(in_v, w_v);
    const __m128 hadd1 = _mm_hadd_ps(mul, mul);
    const __m128 hadd2 = _mm_hadd_ps(hadd1, hadd1);
    total += _mm_cvtss_f32(hadd2);
    in += 4;
  }
  for (; in < in_dim; in++) total += input[in] * weights[in];
  output[0] = apply_relu ? (total > 0.0f ? total : 0.0f) : total;
}
