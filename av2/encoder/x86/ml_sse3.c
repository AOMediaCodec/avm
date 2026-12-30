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
#include <pmmintrin.h>

#include "config/av2_rtcd.h"

void av2_nn_propagate_layer_m_to_1_sse3(const float *input, int in_dim,
                                        const float *weights, const float *bias,
                                        float *output, int out_dim,
                                        int apply_relu) {
  assert(out_dim == 1);
  (void)out_dim;
  __m128 acc = _mm_setzero_ps();
  int in = 0;
  for (; in + 4 <= in_dim; in += 4) {
    const __m128 in_v = _mm_loadu_ps(&input[in]);
    const __m128 w_v = _mm_loadu_ps(&weights[in]);
    acc = _mm_add_ps(acc, _mm_mul_ps(in_v, w_v));
  }
  const __m128 hadd1 = _mm_hadd_ps(acc, acc);
  const __m128 hadd2 = _mm_hadd_ps(hadd1, hadd1);
  float total = bias[0] + _mm_cvtss_f32(hadd2);
  for (; in < in_dim; in++) total += input[in] * weights[in];
  output[0] = apply_relu ? (total > 0.0f ? total : 0.0f) : total;
}
