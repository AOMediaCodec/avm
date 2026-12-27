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

#include "config/av2_rtcd.h"

#include "avm/avm_integer.h"

#include "avm_ports/mem.h"

#include "avm_dsp/avm_dsp_common.h"

#include "av2/common/reconinter.h"

#include "av2/encoder/compound_type.h"

#define MAX_MASK_VALUE (1 << WEDGE_WEIGHT_BITS)

/**
 * Computes SSE of a compound predictor constructed from 2 fundamental
 * predictors p0 and p1 using blending with mask.
 *
 * r1:  Residuals of p1.
 *      (source - p1)
 * d:   Difference of p1 and p0.
 *      (p1 - p0)
 * m:   The blending mask
 * N:   Number of pixels
 *
 * 'r1', 'd', and 'm' are contiguous.
 *
 * Computes:
 *  Sum((MAX_MASK_VALUE*r1 + mask*d)**2), which is equivalent to:
 *  Sum((mask*r0 + (MAX_MASK_VALUE-mask)*r1)**2),
 *    where r0 is (source - p0), and r1 is (source - p1), which is in turn
 *    is equivalent to:
 *  Sum((source*MAX_MASK_VALUE - (mask*p0 + (MAX_MASK_VALUE-mask)*p1))**2),
 *    which is the SSE of the residuals of the compound predictor scaled up by
 *    MAX_MASK_VALUE**2.
 *
 * Note that we clamp the partial term in the loop to 16 bits signed. This is
 * to facilitate equivalent SIMD implementation. It should have no effect if
 * residuals are within 16 - WEDGE_WEIGHT_BITS (=10) signed, which always
 * holds for 8 bit input, and on real input, it should hold practically always,
 * as residuals are expected to be small.
 */
uint64_t av2_wedge_sse_from_residuals_c(const int16_t *r1, const int16_t *d,
                                        const uint8_t *m, int N) {
  uint64_t csse = 0;
  int i;

  for (i = 0; i < N; i++) {
    int32_t t = MAX_MASK_VALUE * r1[i] + m[i] * d[i];
    t = clamp(t, INT16_MIN, INT16_MAX);
    csse += t * t;
  }
  return ROUND_POWER_OF_TWO(csse, 2 * WEDGE_WEIGHT_BITS);
}

/**
 * Choose the mask sign for a compound predictor.
 *
 * ds:    Difference of the squares of the residuals.
 *        r0**2 - r1**2
 * m:     The blending mask
 * N:     Number of pixels
 * limit: Pre-computed threshold value.
 *        MAX_MASK_VALUE/2 * (sum(r0**2) - sum(r1**2))
 *
 * 'ds' and 'm' are contiguous.
 *
 * Returns true if the negated mask has lower SSE compared to the positive
 * mask. Computation is based on:
 *  Sum((mask*r0 + (MAX_MASK_VALUE-mask)*r1)**2)
 *                                     >
 *                                Sum(((MAX_MASK_VALUE-mask)*r0 + mask*r1)**2)
 *
 *  which can be simplified to:
 *
 *  Sum(mask*(r0**2 - r1**2)) > MAX_MASK_VALUE/2 * (sum(r0**2) - sum(r1**2))
 *
 *  The right hand side does not depend on the mask, and needs to be passed as
 *  the 'limit' parameter.
 *
 *  After pre-computing (r0**2 - r1**2), which is passed in as 'ds', the left
 *  hand side is simply a scalar product between an int16_t and uint8_t vector.
 *
 *  Note that for efficiency, ds is stored on 16 bits. Real input residuals
 *  being small, this should not cause a noticeable issue.
 */
int8_t av2_wedge_sign_from_residuals_c(const int16_t *ds, const uint8_t *m,
                                       int N, int64_t limit) {
  int64_t acc = 0;

  do {
    acc += *ds++ * *m++;
  } while (--N);

  return acc > limit;
}

/**
 * Compute the element-wise difference of the squares of 2 arrays.
 *
 * d: Difference of the squares of the inputs: a**2 - b**2
 * a: First input array
 * b: Second input array
 * N: Number of elements
 *
 * 'd', 'a', and 'b' are contiguous.
 *
 * The result is saturated to signed 16 bits.
 */
void av2_wedge_compute_delta_squares_c(int16_t *d, const int16_t *a,
                                       const int16_t *b, int N) {
  int i;

  for (i = 0; i < N; i++)
    d[i] = clamp(a[i] * a[i] - b[i] * b[i], INT16_MIN, INT16_MAX);
}

/**
 * Precompute bit-depth-scaled (r0^2 - r1^2) values and return their block sum.
 *
 * Using d = r0 - r1, r0^2 - r1^2 = d * (2 * r1 + d) is right-shifted by
 * 2 * (bd - 8) + 1 so 8-, 10-, and 12-bit differences fit in int16_t without
 * saturation. The returned sum scales into the sign-selection threshold.
 */
int64_t av2_wedge_init_delta_squares_c(int16_t *ds, const int16_t *r1,
                                       const int16_t *d, int N, int bd) {
  // Shift guarantees ((r1 + d)^2 - r1^2) >> shift fits cleanly in int16_t
  // without saturation for all valid 8/10/12-bit residuals.
  const int shift = 2 * (bd - 8) + 1;
  int64_t ds_sum = 0;
  for (int i = 0; i < N; ++i) {
    const int32_t sum_r = 2 * (int32_t)r1[i] + d[i];
    const int16_t v = (int16_t)(((int32_t)d[i] * sum_r) >> shift);
    ds[i] = v;
    ds_sum += v;
  }
  return ds_sum;
}

/**
 * Compute wedge block pixel's weight.
 *
 * residual1 = src - p1.
 * diff10 = p1 - p0.
 * implies, residual0 = src - p0 = residual1 + diff10.
 * en = residual1^2 - residual0^2.
 *
 * The weight is |en| >> shift, with shift scaling it to 8-bit samples, limited
 * to INT16_MAX. s_buf = w if p0 is the better predictor (en >= 0) and -w
 * otherwise. Returns the sum of the weights and sets sum_p0 to the sum of the
 * weights of the pixels where p0 is the better predictor.
 *
 * residual1, diff10, s_buf are contiguous.
 */
int64_t av2_wedge_pixel_weights_c(const int16_t *residual1,
                                  const int16_t *diff10, int pels, int shift,
                                  int16_t *s_buf, int64_t *sum_p0) {
  assert(pels % 16 == 0);
  int64_t sum_w = 0;
  int64_t sum_w0 = 0;
  for (int i = 0; i < pels; ++i) {
    const int e1 = residual1[i];
    const int e0 = e1 + diff10[i];
    const int en = e1 * e1 - e0 * e0;
    int w = abs(en) >> shift;
    if (w > INT16_MAX) w = INT16_MAX;
    s_buf[i] = (int16_t)(en < 0 ? -w : w);
    sum_w += w;
    if (en >= 0) sum_w0 += w;
  }
  *sum_p0 = sum_w0;
  return sum_w;
}

// For a given block, wedge candidate and pixel index i, if,
//   mask[i] > (1 << (WEDGE_WEIGHT_BITS - 1))
// is true then the pixel is classified as p0 and p1 otherwise.
// This function returns sum of the pixel weights s_buf over the p0 side of a
// wedge mask. Operates on 4 masks at once.
void av2_wedge_mask_dot_c(const int16_t *s_buf, const uint8_t *const *masks,
                          int pels, int64_t *sum_p0_masks) {
  for (int k = 0; k < 4; ++k) {
    int64_t sum = 0;
    for (int i = 0; i < pels; ++i) {
      if (masks[k][i] > (1 << (WEDGE_WEIGHT_BITS - 1))) sum += s_buf[i];
    }
    sum_p0_masks[k] = sum;
  }
}

void av2_wedge_sse_from_residuals_x4_c(const int16_t *r1, const int16_t *d,
                                       const uint8_t *const *masks, int N,
                                       uint64_t *sse_out) {
  for (int k = 0; k < 4; ++k) {
    sse_out[k] = av2_wedge_sse_from_residuals_c(r1, d, masks[k], N);
  }
}

void av2_wedge_sse_from_residuals_x2_both_signs_c(const int16_t *r1,
                                                  const int16_t *d,
                                                  const uint8_t *m0,
                                                  const uint8_t *m1, int N,
                                                  uint64_t *sse_out) {
  const uint8_t *const ms[2] = { m0, m1 };
  for (int k = 0; k < 2; ++k) {
    uint64_t csse0 = 0, csse1 = 0;
    const uint8_t *const m = ms[k];
    for (int i = 0; i < N; ++i) {
      int32_t t0 = MAX_MASK_VALUE * r1[i] + m[i] * d[i];
      int32_t t1 = MAX_MASK_VALUE * r1[i] + (MAX_MASK_VALUE - m[i]) * d[i];
      t0 = clamp(t0, INT16_MIN, INT16_MAX);
      t1 = clamp(t1, INT16_MIN, INT16_MAX);
      csse0 += (uint64_t)(t0 * t0);
      csse1 += (uint64_t)(t1 * t1);
    }
    sse_out[2 * k] = ROUND_POWER_OF_TWO(csse0, 2 * WEDGE_WEIGHT_BITS);
    sse_out[2 * k + 1] = ROUND_POWER_OF_TWO(csse1, 2 * WEDGE_WEIGHT_BITS);
  }
}

void av2_wedge_sign_from_residuals_x4_c(const int16_t *ds,
                                        const uint8_t *const *masks, int N,
                                        int64_t limit, int8_t *signs) {
  for (int k = 0; k < 4; ++k) {
    signs[k] = av2_wedge_sign_from_residuals_c(ds, masks[k], N, limit);
  }
}

/**
 * Function to estimate lowest possible wedge prediction mode error.
 *
 * residual1 = src - p1.
 * diff10 = p1 - p0.
 * implies, residual0 = src - p0 = residual1 + diff10.
 *
 * Computes,
 *  sse[0] = sum residual0^2
 *  sse[1] = sum residual1^2
 *  sse[2] = sum min(|residual0|, |residual1|)^2
 *
 *  residual1, diff10 are contiguous.
 */
void av2_wedge_headroom_sse_c(const int16_t *residual1, const int16_t *diff10,
                              int pels, int64_t *sse) {
  av2_zero_array(sse, 3);
  for (int i = 0; i < pels; ++i) {
    const int res1 = residual1[i];
    const int res0 = res1 + diff10[i];
    const int res1_abs = abs(res1);
    const int res0_abs = abs(res0);
    const int res_min = AVMMIN(res0_abs, res1_abs);
    sse[0] += (int64_t)res0 * res0;
    sse[1] += (int64_t)res1 * res1;
    sse[2] += (int64_t)res_min * res_min;
  }
}

int av2_wedge_select_candidates(const int16_t *s_buf, int64_t sum_w,
                                int64_t sum_p0, BLOCK_SIZE bsize, int num_cand,
                                uint8_t *cand, int *mask_err) {
  const int wedge_types = get_wedge_types_lookup(bsize);
  const int pels = block_size_wide[bsize] * block_size_high[bsize];
  const int8_t boundary = get_wedge_boundary_type(bsize);
  assert(sum_w > 0);
  assert(wedge_types > 0);

  if (num_cand > 2 * wedge_types) num_cand = 2 * wedge_types;
  uint64_t best[2 * MAX_WEDGE_TYPES];
  int n = 0;
  for (int base = 0; base < wedge_types; base += 4) {
    const int num_masks = AVMMIN(4, wedge_types - base);
    const uint8_t *masks[4];
    int64_t sum_p0_masks[4];
    // Pad with the first mask when fewer than 4 are left.
    for (int k = 0; k < 4; ++k) {
      masks[k] = av2_get_all_contiguous_soft_mask(
          (int8_t)(base + (k < num_masks ? k : 0)), 0, bsize, boundary);
    }
    av2_wedge_mask_dot(s_buf, masks, pels, sum_p0_masks);
    for (int k = 0; k < num_masks; ++k) {
      const int idx = base + k;
      for (int sign = 0; sign < 2; ++sign) {
        // m is 1 where the mask takes p0 (mask > 32) and 0 where it takes p1.
        // err0, err1 are the squared errors of p0 and p1 and s_buf = err1 -
        // err0 (scaled down and clamped), positive where p0 is better.
        // sse1      = sum(err1)
        // sse(mask) = sum(m * err0 + (1 - m) * err1)
        //           = sse1 - sum(m * s_buf)
        // sse_ideal = sse1 - sum_p0          // p0 wherever s_buf > 0
        // err = sse(mask) - sse_ideal = sum_p0 - sum(m * s_buf)
        // sign 1: mask side takes p1, so err = (sum_w - sum_p0) +
        //         sum_p0_masks[k]
        const int64_t err = sign ? (sum_w - sum_p0) + sum_p0_masks[k]
                                 : sum_p0 - sum_p0_masks[k];
        assert(err >= 0);
        const uint64_t key = ((uint64_t)err << 8) | (uint64_t)(2 * idx + sign);
        if (n < num_cand || key < best[n - 1]) {
          int j = (n < num_cand) ? n++ : n - 1;
          while (j > 0 && best[j - 1] > key) {
            best[j] = best[j - 1];
            --j;
          }
          best[j] = key;
        }
      }
    }
  }
  for (int i = 0; i < n; ++i) cand[i] = (uint8_t)best[i];
  *mask_err = (int)(((best[0] >> 8) * 100 + sum_w - 1) / sum_w);
  return n;
}
