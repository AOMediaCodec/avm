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
#include <arm_neon.h>

#include "config/av2_rtcd.h"

void av2_nn_propagate_layer_m_to_1_neon(const float *input, int in_dim,
                                        const float *weights, const float *bias,
                                        float *output, int out_dim,
                                        int apply_relu) {
  assert(out_dim == 1);
  (void)out_dim;
  float32x4_t vadd = vdupq_n_f32(0);
  int in = 0;
  for (; in + 4 <= in_dim; in += 4) {
    const float32x4_t v_input = vld1q_f32(&input[in]);
    const float32x4_t v_weight = vld1q_f32(&weights[in]);
    vadd = vmlaq_f32(vadd, v_input, v_weight);
  }
  float total = bias[0];
#if defined(__aarch64__)
  total += vaddvq_f32(vadd);
#else
  float32x2_t vadd_lo = vadd_f32(vget_low_f32(vadd), vget_high_f32(vadd));
  vadd_lo = vpadd_f32(vadd_lo, vadd_lo);
  total += vget_lane_f32(vadd_lo, 0);
#endif
  for (; in < in_dim; in++) total += input[in] * weights[in];
  output[0] = apply_relu ? AVMMAX(total, 0.0f) : total;
}
