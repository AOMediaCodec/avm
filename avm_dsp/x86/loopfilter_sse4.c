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

#include <emmintrin.h>
#include <smmintrin.h>

#include "config/avm_config.h"
#include "config/avm_dsp_rtcd.h"

#include "avm_dsp/loopfilter.h"
#include "avm_dsp/x86/loopfilter_x86.h"

static INLINE int calc_vert_side_diff_sse4_1(__m128i r0, __m128i r3,
                                             __m128i k) {
  __m128i p0 = _mm_madd_epi16(r0, k);
  __m128i p3 = _mm_madd_epi16(r3, k);
  p0 = _mm_add_epi32(p0, _mm_srli_si128(p0, 8));
  p3 = _mm_add_epi32(p3, _mm_srli_si128(p3, 8));
  p0 = _mm_add_epi32(p0, _mm_srli_epi64(p0, 32));
  p3 = _mm_add_epi32(p3, _mm_srli_epi64(p3, 32));
  const __m128i avg = _mm_avg_epu16(_mm_abs_epi32(p0), _mm_abs_epi32(p3));
  return _mm_cvtsi128_si32(avg);
}

static INLINE void filter_ver_wide_row_sse4_1(
    uint16_t *dst, const __m128i *r_neg8, const __m128i *r_pos8,
    const __m128i *d, const __m128i *c_neg8, const __m128i *c_pos8,
    const __m128i *max_val) {
  _mm_storeu_si128(
      (__m128i *)(dst - 8),
      mm_clip_pixel_highbd_epu16_sse(
          _mm_add_epi16(*r_neg8, _mm_mulhrs_epi16(*d, *c_neg8)), *max_val));
  _mm_storeu_si128(
      (__m128i *)dst,
      mm_clip_pixel_highbd_epu16_sse(
          _mm_sub_epi16(*r_pos8, _mm_mulhrs_epi16(*d, *c_pos8)), *max_val));
}

static INLINE int filt_choice_highbd_vertical_px4_sse4_1(
    const uint16_t *s, int stride, int max_filt_neg, int max_filt_pos,
    int q_thresh, int side_thresh, __m128i *out_r0_4, __m128i *out_r3_4,
    __m128i *out_r03_m2p1, __m128i *out_r0_neg8, __m128i *out_r0_pos8,
    __m128i *out_r3_neg8, __m128i *out_r3_pos8) {
  int transition = 0;
  int max_samples_neg = 0;
  int max_samples_pos = 0;
  const int short_len = filt_choice_highbd_vertical_short_x86(
      s, stride, max_filt_neg, max_filt_pos, q_thresh, side_thresh, out_r0_4,
      out_r3_4, out_r03_m2p1, &transition, &max_samples_neg, &max_samples_pos);
  if (short_len >= 0) return short_len;

  const __m128i r0_neg8 = _mm_loadu_si128((const __m128i *)(s - 8));
  const __m128i r0_pos8 = _mm_loadu_si128((const __m128i *)s);
  const __m128i r3_neg8 =
      _mm_loadu_si128((const __m128i *)(s + 3 * stride - 8));
  const __m128i r3_pos8 = _mm_loadu_si128((const __m128i *)(s + 3 * stride));
  *out_r0_neg8 = r0_neg8;
  *out_r0_pos8 = r0_pos8;
  *out_r3_neg8 = r3_neg8;
  *out_r3_pos8 = r3_pos8;

  // 4 sample modification.
  int end_dir_thresh = (side_thresh * 4) >> 4;
  if (calc_vert_side_diff_sse4_1(r0_pos8, r3_pos8,
                                 _mm_set_epi16(0, 0, 0, -1, 0, 0, 4, -3)) >
          end_dir_thresh ||
      (max_samples_neg >= 4 &&
       calc_vert_side_diff_sse4_1(r0_neg8, r3_neg8,
                                  _mm_set_epi16(-3, 4, 0, 0, -1, 0, 0, 0)) >
           end_dir_thresh)) {
    return 3;
  }
  if (max_samples_pos <= 4) return 4;

  // 6 sample modification.
  if (transition > q_thresh * q_first[2]) return 4;
  end_dir_thresh = (side_thresh * 6) >> 4;
  if (calc_vert_side_diff_sse4_1(r0_pos8, r3_pos8,
                                 _mm_set_epi16(0, -1, 0, 0, 0, 0, 6, -5)) >
          end_dir_thresh ||
      (max_samples_neg >= 6 &&
       calc_vert_side_diff_sse4_1(r0_neg8, r3_neg8,
                                  _mm_set_epi16(-5, 6, 0, 0, 0, 0, -1, 0)) >
           end_dir_thresh)) {
    return 4;
  }
  if (max_samples_pos <= 6) return 6;

  // 8 sample modification (using diff_7 so it stays within 8 pixels).
  if (transition > q_thresh * q_first[4]) return 6;
  end_dir_thresh = (side_thresh * 8) >> 4;
  if (calc_vert_side_diff_sse4_1(r0_pos8, r3_pos8,
                                 _mm_set_epi16(-1, 0, 0, 0, 0, 0, 7, -6)) >
          end_dir_thresh ||
      (max_samples_neg >= 7 &&
       calc_vert_side_diff_sse4_1(r0_neg8, r3_neg8,
                                  _mm_set_epi16(-6, 7, 0, 0, 0, 0, 0, -1)) >
           end_dir_thresh)) {
    return 6;
  }
  if (max_samples_pos <= 8) return 8;

  return MAX_DBL_FLT_LEN;
}

void avm_highbd_lpf_horizontal_generic_sse4_1(
    uint16_t *s, int pitch, int filt_width_neg, int filt_width_pos,
    const uint16_t *q_thresh, const uint16_t *side_thresh, int bd,
    int is_lossless_neg, int is_lossless_pos) {
  (void)is_lossless_neg;
  (void)is_lossless_pos;

  __m128i row_m3, row_m2, row_m1, row_p0, row_p1, row_p2, row_m4, row_p3;
  const int filter = filt_choice_highbd_hor_px4_x86(
      s, pitch, filt_width_neg, filt_width_pos, *q_thresh, *side_thresh,
      &row_m3, &row_m2, &row_m1, &row_p0, &row_p1, &row_p2, &row_m4, &row_p3);

  const int filt_neg = (filt_width_neg >> 1) - 1;
  const int width_neg = AVMMIN(filter, filt_neg);
  const int width_pos = filter;
  if ((width_neg < 1) | (width_pos < 1)) return;

  __m128i max_val, d_pair;
  if (!calc_hor_delta_x86(&row_m2, &row_m1, &row_p0, &row_p1, s, pitch,
                          width_neg, width_pos, *q_thresh, bd, &max_val,
                          &d_pair)) {
    return;
  }

  const __m128i sign_np = _mm_set_epi16(-1, -1, -1, -1, 1, 1, 1, 1);
  const int16_t *const coeffs_neg = k_lpf_pos_coeff[width_neg - 1];
  const int16_t *const coeffs_pos = k_lpf_pos_coeff[width_pos - 1];
  const int min_len = AVMMIN(width_neg, width_pos);

  // Reuse already-loaded rows [-4..-1] and [0..+3] directly in registers
  // without materializing a stack array.
  filter_hor_pair_x86(s - pitch, s, &row_m1, &row_p0, &d_pair, coeffs_neg[0],
                      coeffs_pos[0], &sign_np, &max_val);
  if (min_len >= 2) {
    filter_hor_pair_x86(s - 2 * pitch, s + pitch, &row_m2, &row_p1, &d_pair,
                        coeffs_neg[1], coeffs_pos[1], &sign_np, &max_val);
    if (min_len >= 3) {
      filter_hor_pair_x86(s - 3 * pitch, s + 2 * pitch, &row_m3, &row_p2,
                          &d_pair, coeffs_neg[2], coeffs_pos[2], &sign_np,
                          &max_val);
      if (min_len >= 4) {
        filter_hor_pair_x86(s - 4 * pitch, s + 3 * pitch, &row_m4, &row_p3,
                            &d_pair, coeffs_neg[3], coeffs_pos[3], &sign_np,
                            &max_val);
        for (int r = 4; r < min_len; ++r) {
          uint16_t *const ptr_neg = s + (-r - 1) * pitch;
          uint16_t *const ptr_pos = s + r * pitch;
          const __m128i r_neg = _mm_loadl_epi64((const __m128i *)ptr_neg);
          const __m128i r_pos = _mm_loadl_epi64((const __m128i *)ptr_pos);
          filter_hor_pair_x86(ptr_neg, ptr_pos, &r_neg, &r_pos, &d_pair,
                              coeffs_neg[r], coeffs_pos[r], &sign_np, &max_val);
        }
      }
    }
  }

  filter_hor_pos_tail_x86(s, pitch, min_len, width_pos, coeffs_pos, &d_pair,
                          &max_val);
}

void avm_highbd_lpf_vertical_generic_sse4_1(
    uint16_t *s, int pitch, int filt_width_neg, int filt_width_pos,
    const uint16_t *q_thresh, const uint16_t *side_thresh, int bd,
    int is_lossless_neg, int is_lossless_pos) {
  (void)is_lossless_neg;
  (void)is_lossless_pos;

  __m128i r0_4, r3_4, r03_m2p1;
  __m128i r0_neg8 = _mm_setzero_si128();
  __m128i r0_pos8 = _mm_setzero_si128();
  __m128i r3_neg8 = _mm_setzero_si128();
  __m128i r3_pos8 = _mm_setzero_si128();
  const int filter = filt_choice_highbd_vertical_px4_sse4_1(
      s, pitch, filt_width_neg, filt_width_pos, *q_thresh, *side_thresh, &r0_4,
      &r3_4, &r03_m2p1, &r0_neg8, &r0_pos8, &r3_neg8, &r3_pos8);

  const int filt_neg = (filt_width_neg >> 1) - 1;
  const int width_neg = AVMMIN(filter, filt_neg);
  const int width_pos = filter;
  if ((width_neg < 1) | (width_pos < 1)) return;

  const int filter_len = AVMMAX(width_neg, width_pos);
  const int q_clamp_val = (int)(*q_thresh) * q_thresh_mults[filter_len - 1];
  __m128i max_val, d_dup;

  if (filter_len <= 4) {
    const __m128i r1_4 = _mm_loadu_si128((const __m128i *)(s + pitch - 4));
    const __m128i r2_4 = _mm_loadu_si128((const __m128i *)(s + 2 * pitch - 4));
    const __m128i r12_m2p1 =
        _mm_unpacklo_epi64(_mm_srli_si128(r1_4, 4), _mm_srli_si128(r2_4, 4));
    if (!calc_ver_delta_x86(&r03_m2p1, &r12_m2p1, q_clamp_val, bd, width_neg,
                            width_pos, s, pitch, &max_val, &d_dup)) {
      return;
    }

    const __m128i c_neg4 =
        _mm_loadl_epi64((const __m128i *)&k_lpf_neg_coeff[width_neg - 1][4]);
    const __m128i c_pos4 =
        _mm_loadl_epi64((const __m128i *)&k_lpf_pos_coeff[width_pos - 1][0]);
    const __m128i c_row = _mm_unpacklo_epi64(c_neg4, c_pos4);
    const __m128i sign_np = _mm_set_epi16(-1, -1, -1, -1, 1, 1, 1, 1);

    const __m128i d0 = _mm_shuffle_epi32(d_dup, _MM_SHUFFLE(0, 0, 0, 0));
    const __m128i d1 = _mm_shuffle_epi32(d_dup, _MM_SHUFFLE(1, 1, 1, 1));
    const __m128i d2 = _mm_shuffle_epi32(d_dup, _MM_SHUFFLE(2, 2, 2, 2));
    const __m128i d3 = _mm_shuffle_epi32(d_dup, _MM_SHUFFLE(3, 3, 3, 3));

    const __m128i adj0 = _mm_sign_epi16(_mm_mulhrs_epi16(d0, c_row), sign_np);
    const __m128i adj1 = _mm_sign_epi16(_mm_mulhrs_epi16(d1, c_row), sign_np);
    const __m128i adj2 = _mm_sign_epi16(_mm_mulhrs_epi16(d2, c_row), sign_np);
    const __m128i adj3 = _mm_sign_epi16(_mm_mulhrs_epi16(d3, c_row), sign_np);

    _mm_storeu_si128(
        (__m128i *)(s - 4),
        mm_clip_pixel_highbd_epu16_sse(_mm_add_epi16(r0_4, adj0), max_val));
    _mm_storeu_si128(
        (__m128i *)(s + pitch - 4),
        mm_clip_pixel_highbd_epu16_sse(_mm_add_epi16(r1_4, adj1), max_val));
    _mm_storeu_si128(
        (__m128i *)(s + 2 * pitch - 4),
        mm_clip_pixel_highbd_epu16_sse(_mm_add_epi16(r2_4, adj2), max_val));
    _mm_storeu_si128(
        (__m128i *)(s + 3 * pitch - 4),
        mm_clip_pixel_highbd_epu16_sse(_mm_add_epi16(r3_4, adj3), max_val));
  } else {
    const __m128i r1_neg8 = _mm_loadu_si128((const __m128i *)(s + pitch - 8));
    const __m128i r1_pos8 = _mm_loadu_si128((const __m128i *)(s + pitch));
    const __m128i r2_neg8 =
        _mm_loadu_si128((const __m128i *)(s + 2 * pitch - 8));
    const __m128i r2_pos8 = _mm_loadu_si128((const __m128i *)(s + 2 * pitch));

    const __m128i r12_m2p1 =
        _mm_unpacklo_epi64(_mm_alignr_epi8(r1_pos8, r1_neg8, 12),
                           _mm_alignr_epi8(r2_pos8, r2_neg8, 12));
    if (!calc_ver_delta_x86(&r03_m2p1, &r12_m2p1, q_clamp_val, bd, width_neg,
                            width_pos, s, pitch, &max_val, &d_dup)) {
      return;
    }

    const __m128i c_neg8 =
        _mm_load_si128((const __m128i *)k_lpf_neg_coeff[width_neg - 1]);
    const __m128i c_pos8 =
        _mm_load_si128((const __m128i *)k_lpf_pos_coeff[width_pos - 1]);

    const __m128i d0 = _mm_shuffle_epi32(d_dup, _MM_SHUFFLE(0, 0, 0, 0));
    const __m128i d1 = _mm_shuffle_epi32(d_dup, _MM_SHUFFLE(1, 1, 1, 1));
    const __m128i d2 = _mm_shuffle_epi32(d_dup, _MM_SHUFFLE(2, 2, 2, 2));
    const __m128i d3 = _mm_shuffle_epi32(d_dup, _MM_SHUFFLE(3, 3, 3, 3));

    filter_ver_wide_row_sse4_1(s, &r0_neg8, &r0_pos8, &d0, &c_neg8, &c_pos8,
                               &max_val);
    filter_ver_wide_row_sse4_1(s + pitch, &r1_neg8, &r1_pos8, &d1, &c_neg8,
                               &c_pos8, &max_val);
    filter_ver_wide_row_sse4_1(s + 2 * pitch, &r2_neg8, &r2_pos8, &d2, &c_neg8,
                               &c_pos8, &max_val);
    filter_ver_wide_row_sse4_1(s + 3 * pitch, &r3_neg8, &r3_pos8, &d3, &c_neg8,
                               &c_pos8, &max_val);
  }
}
