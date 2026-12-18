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

#include <immintrin.h>

#include "config/avm_config.h"
#include "config/avm_dsp_rtcd.h"

#include "avm_dsp/loopfilter.h"
#include "avm_dsp/x86/loopfilter_x86.h"
#include "avm_dsp/x86/synonyms_avx2.h"

static INLINE __m256i mm256_clip_pixel_highbd_epu16_avx2(__m256i pixels,
                                                         __m256i max_val) {
  const __m256i zero = _mm256_setzero_si256();
  return _mm256_min_epi16(_mm256_max_epi16(pixels, zero), max_val);
}

static INLINE void filter_hor_2pairs_avx2(
    uint16_t *ptr_neg0, uint16_t *ptr_pos0, uint16_t *ptr_neg1,
    uint16_t *ptr_pos1, const __m128i *rn0, const __m128i *rp0,
    const __m128i *rn1, const __m128i *rp1, const __m256i *y_d, int16_t cn0,
    int16_t cp0, int16_t cn1, int16_t cp1, const __m256i *y_sign_np,
    const __m256i *y_max_val) {
  const __m256i y_rows = yy_set_m128i(_mm_unpacklo_epi64(*rn1, *rp1),
                                      _mm_unpacklo_epi64(*rn0, *rp0));
  const __m128i c0 =
      _mm_unpacklo_epi64(_mm_set1_epi16(cn0), _mm_set1_epi16(cp0));
  const __m128i c1 =
      _mm_unpacklo_epi64(_mm_set1_epi16(cn1), _mm_set1_epi16(cp1));
  const __m256i y_c = yy_set_m128i(c1, c0);
  const __m256i y_adj =
      _mm256_sign_epi16(_mm256_mulhrs_epi16(*y_d, y_c), *y_sign_np);
  const __m256i y_res = mm256_clip_pixel_highbd_epu16_avx2(
      _mm256_add_epi16(y_rows, y_adj), *y_max_val);

  const __m128i res0 = _mm256_castsi256_si128(y_res);
  const __m128i res1 = _mm256_extracti128_si256(y_res, 1);
  _mm_storel_epi64((__m128i *)ptr_neg0, res0);
  _mm_storel_epi64((__m128i *)ptr_pos0, _mm_srli_si128(res0, 8));
  _mm_storel_epi64((__m128i *)ptr_neg1, res1);
  _mm_storel_epi64((__m128i *)ptr_pos1, _mm_srli_si128(res1, 8));
}

static INLINE int check_vert_diff_avx2(const __m256i *y_r0, const __m256i *y_r3,
                                       __m256i y_k, int use_neg,
                                       int end_dir_thresh) {
  __m256i p0 = _mm256_madd_epi16(*y_r0, y_k);
  __m256i p3 = _mm256_madd_epi16(*y_r3, y_k);
  p0 = _mm256_add_epi32(p0, _mm256_srli_si256(p0, 8));
  p3 = _mm256_add_epi32(p3, _mm256_srli_si256(p3, 8));
  p0 = _mm256_add_epi32(p0, _mm256_srli_epi64(p0, 32));
  p3 = _mm256_add_epi32(p3, _mm256_srli_epi64(p3, 32));
  const __m256i avg =
      _mm256_avg_epu16(_mm256_abs_epi32(p0), _mm256_abs_epi32(p3));
  const int diff_neg = _mm_cvtsi128_si32(_mm256_castsi256_si128(avg));
  const int diff_pos = _mm_cvtsi128_si32(_mm256_extracti128_si256(avg, 1));
  return AVMMAX(use_neg ? diff_neg : 0, diff_pos) > end_dir_thresh;
}

static INLINE void filter_ver_wide_row_avx2(uint16_t *dst, const __m256i *y_r,
                                            const __m256i *y_d,
                                            const __m256i *y_c,
                                            const __m256i *y_sign,
                                            const __m256i *y_max_val) {
  const __m256i y_adj =
      _mm256_sign_epi16(_mm256_mulhrs_epi16(*y_d, *y_c), *y_sign);
  _mm256_storeu_si256((__m256i *)(dst - 8),
                      mm256_clip_pixel_highbd_epu16_avx2(
                          _mm256_add_epi16(*y_r, y_adj), *y_max_val));
}

static INLINE int filt_choice_highbd_vertical_px4_avx2(
    const uint16_t *s, int stride, int max_filt_neg, int max_filt_pos,
    int q_thresh, int side_thresh, __m128i *out_r0_4, __m128i *out_r3_4,
    __m128i *out_r03_m2p1, __m256i *out_y_r0, __m256i *out_y_r3) {
  int transition = 0;
  int max_samples_neg = 0;
  int max_samples_pos = 0;
  const int short_len = filt_choice_highbd_vertical_short_x86(
      s, stride, max_filt_neg, max_filt_pos, q_thresh, side_thresh, out_r0_4,
      out_r3_4, out_r03_m2p1, &transition, &max_samples_neg, &max_samples_pos);
  if (short_len >= 0) return short_len;

  const __m256i y_r0 = _mm256_loadu_si256((const __m256i *)(s - 8));
  const __m256i y_r3 =
      _mm256_loadu_si256((const __m256i *)(s + 3 * stride - 8));
  *out_y_r0 = y_r0;
  *out_y_r3 = y_r3;

  // 4 sample modification.
  if (check_vert_diff_avx2(&y_r0, &y_r3,
                           _mm256_set_epi16(0, 0, 0, -1, 0, 0, 4, -3,   // pos
                                            -3, 4, 0, 0, -1, 0, 0, 0),  // neg
                           max_samples_neg >= 4, (side_thresh * 4) >> 4)) {
    return 3;
  }
  if (max_samples_pos <= 4) return 4;

  // 6 sample modification.
  if (transition > q_thresh * q_first[2]) return 4;
  if (check_vert_diff_avx2(&y_r0, &y_r3,
                           _mm256_set_epi16(0, -1, 0, 0, 0, 0, 6, -5,   // pos
                                            -5, 6, 0, 0, 0, 0, -1, 0),  // neg
                           max_samples_neg >= 6, (side_thresh * 6) >> 4)) {
    return 4;
  }
  if (max_samples_pos <= 6) return 6;

  // 8 sample modification (using diff_7 so it stays within 8 pixels).
  if (transition > q_thresh * q_first[4]) return 6;
  if (check_vert_diff_avx2(&y_r0, &y_r3,
                           _mm256_set_epi16(-1, 0, 0, 0, 0, 0, 7, -6,   // pos
                                            -6, 7, 0, 0, 0, 0, 0, -1),  // neg
                           max_samples_neg >= 7, (side_thresh * 8) >> 4)) {
    return 6;
  }
  if (max_samples_pos <= 8) return 8;

  return MAX_DBL_FLT_LEN;
}

void avm_highbd_lpf_horizontal_generic_avx2(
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

  __m128i max_val128, d_pair;
  if (!calc_hor_delta_x86(&row_m2, &row_m1, &row_p0, &row_p1, s, pitch,
                          width_neg, width_pos, *q_thresh, bd, &max_val128,
                          &d_pair)) {
    return;
  }

  const __m128i sign_np128 = _mm_set_epi16(-1, -1, -1, -1, 1, 1, 1, 1);
  const int16_t *const coeffs_neg = k_lpf_pos_coeff[width_neg - 1];
  const int16_t *const coeffs_pos = k_lpf_pos_coeff[width_pos - 1];
  const int min_len = AVMMIN(width_neg, width_pos);

  // Fast 128-bit VEX path when min_len <= 2 (avoids YMM setup overhead).
  if (min_len <= 2) {
    filter_hor_pair_x86(s - pitch, s, &row_m1, &row_p0, &d_pair, coeffs_neg[0],
                        coeffs_pos[0], &sign_np128, &max_val128);
    if (min_len == 2) {
      filter_hor_pair_x86(s - 2 * pitch, s + pitch, &row_m2, &row_p1, &d_pair,
                          coeffs_neg[1], coeffs_pos[1], &sign_np128,
                          &max_val128);
    }
  } else {
    const __m256i y_d = _mm256_broadcastsi128_si256(d_pair);
    const __m256i y_sign_np = _mm256_broadcastsi128_si256(sign_np128);
    const __m256i y_max_val = _mm256_broadcastsi128_si256(max_val128);

    // Rows 0 & 1 (already in registers).
    filter_hor_2pairs_avx2(s - pitch, s, s - 2 * pitch, s + pitch, &row_m1,
                           &row_p0, &row_m2, &row_p1, &y_d, coeffs_neg[0],
                           coeffs_pos[0], coeffs_neg[1], coeffs_pos[1],
                           &y_sign_np, &y_max_val);

    if (min_len == 3) {
      filter_hor_pair_x86(s - 3 * pitch, s + 2 * pitch, &row_m3, &row_p2,
                          &d_pair, coeffs_neg[2], coeffs_pos[2], &sign_np128,
                          &max_val128);
    } else {
      // Rows 2 & 3 (already in registers).
      filter_hor_2pairs_avx2(s - 3 * pitch, s + 2 * pitch, s - 4 * pitch,
                             s + 3 * pitch, &row_m3, &row_p2, &row_m4, &row_p3,
                             &y_d, coeffs_neg[2], coeffs_pos[2], coeffs_neg[3],
                             coeffs_pos[3], &y_sign_np, &y_max_val);
      int r = 4;
      for (; r + 1 < min_len; r += 2) {
        uint16_t *const ptr_neg0 = s + (-r - 1) * pitch;
        uint16_t *const ptr_pos0 = s + r * pitch;
        uint16_t *const ptr_neg1 = s + (-r - 2) * pitch;
        uint16_t *const ptr_pos1 = s + (r + 1) * pitch;
        const __m128i rn0 = _mm_loadl_epi64((const __m128i *)ptr_neg0);
        const __m128i rp0 = _mm_loadl_epi64((const __m128i *)ptr_pos0);
        const __m128i rn1 = _mm_loadl_epi64((const __m128i *)ptr_neg1);
        const __m128i rp1 = _mm_loadl_epi64((const __m128i *)ptr_pos1);
        filter_hor_2pairs_avx2(ptr_neg0, ptr_pos0, ptr_neg1, ptr_pos1, &rn0,
                               &rp0, &rn1, &rp1, &y_d, coeffs_neg[r],
                               coeffs_pos[r], coeffs_neg[r + 1],
                               coeffs_pos[r + 1], &y_sign_np, &y_max_val);
      }
      if (r < min_len) {
        uint16_t *const ptr_neg = s + (-r - 1) * pitch;
        uint16_t *const ptr_pos = s + r * pitch;
        const __m128i r_neg = _mm_loadl_epi64((const __m128i *)ptr_neg);
        const __m128i r_pos = _mm_loadl_epi64((const __m128i *)ptr_pos);
        filter_hor_pair_x86(ptr_neg, ptr_pos, &r_neg, &r_pos, &d_pair,
                            coeffs_neg[r], coeffs_pos[r], &sign_np128,
                            &max_val128);
      }
    }
  }

  filter_hor_pos_tail_x86(s, pitch, min_len, width_pos, coeffs_pos, &d_pair,
                          &max_val128);
}

void avm_highbd_lpf_vertical_generic_avx2(
    uint16_t *s, int pitch, int filt_width_neg, int filt_width_pos,
    const uint16_t *q_thresh, const uint16_t *side_thresh, int bd,
    int is_lossless_neg, int is_lossless_pos) {
  (void)is_lossless_neg;
  (void)is_lossless_pos;

  __m128i r0_4, r3_4, r03_m2p1;
  __m256i y_r0 = _mm256_setzero_si256();
  __m256i y_r3 = _mm256_setzero_si256();
  const int filter = filt_choice_highbd_vertical_px4_avx2(
      s, pitch, filt_width_neg, filt_width_pos, *q_thresh, *side_thresh, &r0_4,
      &r3_4, &r03_m2p1, &y_r0, &y_r3);

  const int filt_neg = (filt_width_neg >> 1) - 1;
  const int width_neg = AVMMIN(filter, filt_neg);
  const int width_pos = filter;
  if ((width_neg < 1) | (width_pos < 1)) return;

  const int filter_len = AVMMAX(width_neg, width_pos);
  const int q_clamp_val = (int)(*q_thresh) * q_thresh_mults[filter_len - 1];
  __m128i max_val128, d_dup;

  if (filter_len <= 4) {
    const __m128i r1_4 = _mm_loadu_si128((const __m128i *)(s + pitch - 4));
    const __m128i r2_4 = _mm_loadu_si128((const __m128i *)(s + 2 * pitch - 4));
    const __m128i r12_m2p1 =
        _mm_unpacklo_epi64(_mm_srli_si128(r1_4, 4), _mm_srli_si128(r2_4, 4));
    if (!calc_ver_delta_x86(&r03_m2p1, &r12_m2p1, q_clamp_val, bd, width_neg,
                            width_pos, s, pitch, &max_val128, &d_dup)) {
      return;
    }

    const __m256i y_max_val = _mm256_broadcastsi128_si256(max_val128);
    const __m256i y_d_dup = _mm256_broadcastsi128_si256(d_dup);
    const __m256i y_d01 = _mm256_blend_epi32(
        _mm256_shuffle_epi32(y_d_dup, _MM_SHUFFLE(0, 0, 0, 0)),
        _mm256_shuffle_epi32(y_d_dup, _MM_SHUFFLE(1, 1, 1, 1)), 0xF0);
    const __m256i y_d23 = _mm256_blend_epi32(
        _mm256_shuffle_epi32(y_d_dup, _MM_SHUFFLE(2, 2, 2, 2)),
        _mm256_shuffle_epi32(y_d_dup, _MM_SHUFFLE(3, 3, 3, 3)), 0xF0);

    const __m128i c_neg4 =
        _mm_loadl_epi64((const __m128i *)&k_lpf_neg_coeff[width_neg - 1][4]);
    const __m128i c_pos4 =
        _mm_loadl_epi64((const __m128i *)&k_lpf_pos_coeff[width_pos - 1][0]);
    const __m256i y_c =
        _mm256_broadcastsi128_si256(_mm_unpacklo_epi64(c_neg4, c_pos4));
    const __m256i y_sign = _mm256_set_epi16(-1, -1, -1, -1, 1, 1, 1, 1, -1, -1,
                                            -1, -1, 1, 1, 1, 1);

    const __m256i y_r01 = yy_set_m128i(r1_4, r0_4);
    const __m256i y_r23 = yy_set_m128i(r3_4, r2_4);
    const __m256i y_adj01 =
        _mm256_sign_epi16(_mm256_mulhrs_epi16(y_d01, y_c), y_sign);
    const __m256i y_adj23 =
        _mm256_sign_epi16(_mm256_mulhrs_epi16(y_d23, y_c), y_sign);
    const __m256i y_res01 = mm256_clip_pixel_highbd_epu16_avx2(
        _mm256_add_epi16(y_r01, y_adj01), y_max_val);
    const __m256i y_res23 = mm256_clip_pixel_highbd_epu16_avx2(
        _mm256_add_epi16(y_r23, y_adj23), y_max_val);

    yy_storeu2_128(s + pitch - 4, s - 4, y_res01);
    yy_storeu2_128(s + 3 * pitch - 4, s + 2 * pitch - 4, y_res23);
  } else {
    const __m256i y_r1 = _mm256_loadu_si256((const __m256i *)(s + pitch - 8));
    const __m256i y_r2 =
        _mm256_loadu_si256((const __m256i *)(s + 2 * pitch - 8));
    const __m128i r12_m2p1 =
        _mm_unpacklo_epi64(_mm_alignr_epi8(_mm256_extracti128_si256(y_r1, 1),
                                           _mm256_castsi256_si128(y_r1), 12),
                           _mm_alignr_epi8(_mm256_extracti128_si256(y_r2, 1),
                                           _mm256_castsi256_si128(y_r2), 12));
    if (!calc_ver_delta_x86(&r03_m2p1, &r12_m2p1, q_clamp_val, bd, width_neg,
                            width_pos, s, pitch, &max_val128, &d_dup)) {
      return;
    }

    const __m256i y_max_val = _mm256_broadcastsi128_si256(max_val128);
    const __m256i y_d_dup = _mm256_broadcastsi128_si256(d_dup);
    const __m256i y_c = yy_set_m128i(
        _mm_load_si128((const __m128i *)k_lpf_pos_coeff[width_pos - 1]),
        _mm_load_si128((const __m128i *)k_lpf_neg_coeff[width_neg - 1]));
    const __m256i y_sign = _mm256_set_epi16(-1, -1, -1, -1, -1, -1, -1, -1, 1,
                                            1, 1, 1, 1, 1, 1, 1);

    const __m256i y_d0 = _mm256_shuffle_epi32(y_d_dup, _MM_SHUFFLE(0, 0, 0, 0));
    const __m256i y_d1 = _mm256_shuffle_epi32(y_d_dup, _MM_SHUFFLE(1, 1, 1, 1));
    const __m256i y_d2 = _mm256_shuffle_epi32(y_d_dup, _MM_SHUFFLE(2, 2, 2, 2));
    const __m256i y_d3 = _mm256_shuffle_epi32(y_d_dup, _MM_SHUFFLE(3, 3, 3, 3));

    filter_ver_wide_row_avx2(s, &y_r0, &y_d0, &y_c, &y_sign, &y_max_val);
    filter_ver_wide_row_avx2(s + pitch, &y_r1, &y_d1, &y_c, &y_sign,
                             &y_max_val);
    filter_ver_wide_row_avx2(s + 2 * pitch, &y_r2, &y_d2, &y_c, &y_sign,
                             &y_max_val);
    filter_ver_wide_row_avx2(s + 3 * pitch, &y_r3, &y_d3, &y_c, &y_sign,
                             &y_max_val);
  }
}
