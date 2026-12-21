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

#ifndef AVM_AVM_DSP_X86_LOOPFILTER_X86_H_
#define AVM_AVM_DSP_X86_LOOPFILTER_X86_H_

#include <smmintrin.h>

#include "config/avm_config.h"

#include "avm/avm_integer.h"
#include "avm_dsp/loopfilter.h"

// Pre-scaled coefficients (w_mult[len - 1] * coeff) << 4 for pmulhrsw:
// pmulhrsw(d, c << 4) = ((d * c * 16) + 16384) >> 15 = (d * c + 1024) >> 11,
// bit-exact with ROUND_POWER_OF_TWO(d * w_mult * coeff, 3 + DF_SHIFT) whenever
// |d| <= 32767.
DECLARE_ALIGNED(16, static const int16_t,
                k_lpf_neg_coeff[MAX_DBL_FLT_LEN][8]) = {
  { 0, 0, 0, 0, 0, 0, 0, 1360 },                  // len = 1 (w = 85)
  { 0, 0, 0, 0, 0, 0, 816, 1632 },                // len = 2 (w = 51)
  { 0, 0, 0, 0, 0, 592, 1184, 1776 },             // len = 3 (w = 37)
  { 0, 0, 0, 0, 448, 896, 1344, 1792 },           // len = 4 (w = 28)
  { 0, 0, 0, 368, 736, 1104, 1472, 1840 },        // len = 5 (w = 23)
  { 0, 0, 320, 640, 960, 1280, 1600, 1920 },      // len = 6 (w = 20)
  { 0, 272, 544, 816, 1088, 1360, 1632, 1904 },   // len = 7 (w = 17)
  { 240, 480, 720, 960, 1200, 1440, 1680, 1920 }  // len = 8 (w = 15)
};

DECLARE_ALIGNED(16, static const int16_t,
                k_lpf_pos_coeff[MAX_DBL_FLT_LEN][8]) = {
  { 1360, 0, 0, 0, 0, 0, 0, 0 },                  // len = 1 (w = 85)
  { 1632, 816, 0, 0, 0, 0, 0, 0 },                // len = 2 (w = 51)
  { 1776, 1184, 592, 0, 0, 0, 0, 0 },             // len = 3 (w = 37)
  { 1792, 1344, 896, 448, 0, 0, 0, 0 },           // len = 4 (w = 28)
  { 1840, 1472, 1104, 736, 368, 0, 0, 0 },        // len = 5 (w = 23)
  { 1920, 1600, 1280, 960, 640, 320, 0, 0 },      // len = 6 (w = 20)
  { 1904, 1632, 1360, 1088, 816, 544, 272, 0 },   // len = 7 (w = 17)
  { 1920, 1680, 1440, 1200, 960, 720, 480, 240 }  // len = 8 (w = 15)
};

static INLINE __m128i mm_round_power_of_two_epi32_sse(__m128i value, int n) {
  const __m128i offset = _mm_set1_epi32(1 << (n - 1));
  return _mm_srai_epi32(_mm_add_epi32(value, offset), n);
}

static INLINE __m128i mm_clip_pixel_highbd_epu16_sse(__m128i pixels,
                                                     __m128i max_val) {
  const __m128i zero = _mm_setzero_si128();
  return _mm_min_epi16(_mm_max_epi16(pixels, zero), max_val);
}

// Extracts 4 uint16_t values from the low 64 bits of an XMM register without
// spilling to stack.
static INLINE void extract_4xu16_lo(__m128i v, int *v0, int *v1, int *v2,
                                    int *v3) {
#if ARCH_X86_64
  const uint64_t packed = (uint64_t)_mm_cvtsi128_si64(v);
  *v0 = (int)(packed & 0xFFFFu);
  *v1 = (int)((packed >> 16) & 0xFFFFu);
  *v2 = (int)((packed >> 32) & 0xFFFFu);
  *v3 = (int)(packed >> 48);
#else
  const uint32_t lo = (uint32_t)_mm_cvtsi128_si32(v);
  const uint32_t hi = (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(v, 4));
  *v0 = (int)(lo & 0xFFFFu);
  *v1 = (int)(lo >> 16);
  *v2 = (int)(hi & 0xFFFFu);
  *v3 = (int)(hi >> 16);
#endif
}

static INLINE void filter_hor_pair_x86(uint16_t *ptr_neg, uint16_t *ptr_pos,
                                       const __m128i *r_neg,
                                       const __m128i *r_pos,
                                       const __m128i *d_pair, int16_t c_neg,
                                       int16_t c_pos, const __m128i *sign_np,
                                       const __m128i *max_val) {
  const __m128i row_pair = _mm_unpacklo_epi64(*r_neg, *r_pos);
  const __m128i c_pair =
      _mm_unpacklo_epi64(_mm_set1_epi16(c_neg), _mm_set1_epi16(c_pos));
  const __m128i adj =
      _mm_sign_epi16(_mm_mulhrs_epi16(*d_pair, c_pair), *sign_np);
  const __m128i res =
      mm_clip_pixel_highbd_epu16_sse(_mm_add_epi16(row_pair, adj), *max_val);
  _mm_storel_epi64((__m128i *)ptr_neg, res);
  _mm_storel_epi64((__m128i *)ptr_pos, _mm_srli_si128(res, 8));
}

static INLINE void filter_hor_pos_tail_x86(uint16_t *s, int pitch, int min_len,
                                           int width_pos,
                                           const int16_t *coeffs_pos,
                                           const __m128i *d_pair,
                                           const __m128i *max_val) {
  for (int r = min_len; r < width_pos;) {
    uint16_t *const ptr0 = s + r * pitch;
    if (r + 1 < width_pos) {
      uint16_t *const ptr1 = s + (r + 1) * pitch;
      const __m128i row_pair =
          _mm_unpacklo_epi64(_mm_loadl_epi64((const __m128i *)ptr0),
                             _mm_loadl_epi64((const __m128i *)ptr1));
      const __m128i c_pair = _mm_unpacklo_epi64(
          _mm_set1_epi16(coeffs_pos[r]), _mm_set1_epi16(coeffs_pos[r + 1]));
      const __m128i adj = _mm_mulhrs_epi16(*d_pair, c_pair);
      const __m128i res = mm_clip_pixel_highbd_epu16_sse(
          _mm_sub_epi16(row_pair, adj), *max_val);
      _mm_storel_epi64((__m128i *)ptr0, res);
      _mm_storel_epi64((__m128i *)ptr1, _mm_srli_si128(res, 8));
      r += 2;
    } else {
      const __m128i r0 = _mm_loadl_epi64((const __m128i *)ptr0);
      const __m128i adj =
          _mm_mulhrs_epi16(*d_pair, _mm_set1_epi16(coeffs_pos[r]));
      const __m128i res =
          mm_clip_pixel_highbd_epu16_sse(_mm_sub_epi16(r0, adj), *max_val);
      _mm_storel_epi64((__m128i *)ptr0, res);
      r += 1;
    }
  }
}

static INLINE int check_hor_side_diff_x86(const __m128i *row_m1p0,
                                          const uint16_t *s, int stride,
                                          int neg_off, int pos_off, int use_neg,
                                          const __m128i *d1_mult,
                                          int end_dir_thresh, __m128i *out_neg,
                                          __m128i *out_pos) {
  const __m128i row_neg =
      use_neg ? _mm_loadl_epi64((const __m128i *)&s[neg_off * stride])
              : _mm_setzero_si128();
  const __m128i row_pos =
      _mm_loadl_epi64((const __m128i *)&s[pos_off * stride]);
  if (out_neg) *out_neg = row_neg;
  if (out_pos) *out_pos = row_pos;
  const __m128i row_mp = _mm_unpacklo_epi64(row_neg, row_pos);
  __m128i diff = _mm_sub_epi16(_mm_sub_epi16(*row_m1p0, row_mp), *d1_mult);
  diff = _mm_abs_epi16(diff);
  const __m128i avg = _mm_avg_epu16(diff, _mm_srli_epi64(diff, 48));
  const int diff_neg = (int)((uint32_t)_mm_cvtsi128_si32(avg) & 0xFFFFu);
  const int diff_pos =
      (int)((uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(avg, 8)) & 0xFFFFu);
  return AVMMAX(use_neg ? diff_neg : 0, diff_pos) > end_dir_thresh;
}

// Determines horizontal filter length for a 4px block while returning the
// already-loaded inner rows [-3..+2] (and [-4, +3] when loaded) in registers.
static INLINE int filt_choice_highbd_hor_px4_x86(
    const uint16_t *s, int stride, int max_filt_neg, int max_filt_pos,
    int q_thresh, int side_thresh, __m128i *out_m3, __m128i *out_m2,
    __m128i *out_m1, __m128i *out_p0, __m128i *out_p1, __m128i *out_p2,
    __m128i *out_m4, __m128i *out_p3) {
  if (!q_thresh || !side_thresh) return 0;

  const int max_samples_neg = max_filt_neg == 0 ? 0 : (max_filt_neg >> 1) - 1;
  const int max_samples_pos = (max_filt_pos >> 1) - 1;

  assert(max_samples_pos == 1 || max_samples_pos == 3 || max_samples_pos == 4 ||
         max_samples_pos == 6 || max_samples_pos == 8);

  if ((max_samples_pos < 1) | (max_samples_pos < max_samples_neg)) return 0;

  const __m128i row_m3 = _mm_loadl_epi64((const __m128i *)&s[-3 * stride]);
  const __m128i row_m2 = _mm_loadl_epi64((const __m128i *)&s[-2 * stride]);
  const __m128i row_m1 = _mm_loadl_epi64((const __m128i *)&s[-1 * stride]);
  const __m128i row_p0 = _mm_loadl_epi64((const __m128i *)&s[0]);
  const __m128i row_p1 = _mm_loadl_epi64((const __m128i *)&s[1 * stride]);
  const __m128i row_p2 = _mm_loadl_epi64((const __m128i *)&s[2 * stride]);

  *out_m3 = row_m3;
  *out_m2 = row_m2;
  *out_m1 = row_m1;
  *out_p0 = row_p0;
  *out_p1 = row_p1;
  *out_p2 = row_p2;
  *out_m4 = _mm_setzero_si128();
  *out_p3 = _mm_setzero_si128();

  // Compute second derivatives at -2 (lo64) and +1 (hi64).
  const __m128i row_m3p0 = _mm_unpacklo_epi64(row_m3, row_p0);
  const __m128i row_m2p1 = _mm_unpacklo_epi64(row_m2, row_p1);
  const __m128i row_m1p2 = _mm_unpacklo_epi64(row_m1, row_p2);
  __m128i sd_outer = _mm_sub_epi16(_mm_add_epi16(row_m3p0, row_m1p2),
                                   _mm_slli_epi16(row_m2p1, 1));
  sd_outer = _mm_abs_epi16(sd_outer);
  const __m128i avg_outer =
      _mm_avg_epu16(sd_outer, _mm_srli_epi64(sd_outer, 48));
  const int sd_m2 = (int)((uint32_t)_mm_cvtsi128_si32(avg_outer) & 0xFFFFu);
  const int sd_p1 =
      (int)((uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(avg_outer, 8)) &
            0xFFFFu);
  const int max_sd_outer = AVMMAX(sd_m2, sd_p1);

  // Testing for 1 sample modification.
  if (max_sd_outer > side_thresh) return 0;
  if ((max_samples_pos == 1) | (max_sd_outer > (side_thresh >> 2))) return 1;

  // Compute second derivatives at -1 (lo64) and 0 (hi64).
  const __m128i row_m2m1 = _mm_unpacklo_epi64(row_m2, row_m1);
  const __m128i row_m1p0 = _mm_unpacklo_epi64(row_m1, row_p0);
  const __m128i row_p0p1 = _mm_unpacklo_epi64(row_p0, row_p1);
  __m128i sd_inner = _mm_sub_epi16(_mm_add_epi16(row_m2m1, row_p0p1),
                                   _mm_slli_epi16(row_m1p0, 1));
  sd_inner = _mm_abs_epi16(sd_inner);
  const __m128i avg_inner =
      _mm_avg_epu16(sd_inner, _mm_srli_epi64(sd_inner, 48));
  const int sd_m1 = (int)((uint32_t)_mm_cvtsi128_si32(avg_inner) & 0xFFFFu);
  const int sd_p0 =
      (int)((uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(avg_inner, 8)) &
            0xFFFFu);
  const int sd_inner_sum = sd_m1 + sd_p0;

  // Testing for 2 sample modification.
  if (sd_inner_sum > q_thresh * DF_6_THRESH) return 1;

  // Testing for 3 sample modification.
  if ((max_sd_outer > (side_thresh >> FILT_8_THRESH_SHIFT)) |
      (sd_inner_sum > q_thresh * DF_8_THRESH)) {
    return 2;
  }

  const __m128i d1 = _mm_sub_epi16(row_m1p0, row_m2p1);
  const __m128i d1_x4 = _mm_slli_epi16(d1, 2);
  const __m128i d1_x3 = _mm_sub_epi16(d1_x4, d1);

  if (check_hor_side_diff_x86(&row_m1p0, s, stride, -4, 3, max_samples_neg > 2,
                              &d1_x3, (side_thresh * 3) >> 4, out_m4, out_p3)) {
    return 2;
  }
  if (max_samples_pos == 3) return 3;

  // Testing for 4 sample modification and above.
  const int transition = sd_inner_sum << DF_Q_THRESH_SHIFT;
  if (transition > q_thresh * q_first[0]) return 3;

  if (check_hor_side_diff_x86(&row_m1p0, s, stride, -5, 4, max_samples_neg >= 4,
                              &d1_x4, (side_thresh * 4) >> 4, NULL, NULL)) {
    return 3;
  }
  if (max_samples_pos <= 4) return 4;

  // 6 sample modification.
  if (transition > q_thresh * q_first[2]) return 4;

  const __m128i d1_x8 = _mm_add_epi16(d1_x4, d1_x4);
  const __m128i d1_x7 = _mm_sub_epi16(d1_x8, d1);
  const __m128i d1_x6 = _mm_sub_epi16(d1_x7, d1);

  if (check_hor_side_diff_x86(&row_m1p0, s, stride, -7, 6, max_samples_neg >= 6,
                              &d1_x6, (side_thresh * 6) >> 4, NULL, NULL)) {
    return 4;
  }
  if (max_samples_pos <= 6) return 6;

  // 8 sample modification (using diff_7 so it stays within 8 pixels).
  if (transition > q_thresh * q_first[4]) return 6;

  if (check_hor_side_diff_x86(&row_m1p0, s, stride, -8, 7, max_samples_neg >= 7,
                              &d1_x7, (side_thresh * 8) >> 4, NULL, NULL)) {
    return 6;
  }
  if (max_samples_pos <= 8) return 8;

  return MAX_DBL_FLT_LEN;
}

// Evaluates vertical filter lengths 0..3 for a 4px block while returning
// already-loaded rows 0 and 3 ([-4..+3]) and their [-2..+1] pair in registers.
// Returns 0..3 if resolved early, or -1 if lengths >= 4 should be tested.
static INLINE int filt_choice_highbd_vertical_short_x86(
    const uint16_t *s, int stride, int max_filt_neg, int max_filt_pos,
    int q_thresh, int side_thresh, __m128i *out_r0_4, __m128i *out_r3_4,
    __m128i *out_r03_m2p1, int *out_transition, int *out_max_samples_neg,
    int *out_max_samples_pos) {
  if (!q_thresh || !side_thresh) return 0;

  const int max_samples_neg = max_filt_neg == 0 ? 0 : (max_filt_neg >> 1) - 1;
  const int max_samples_pos = (max_filt_pos >> 1) - 1;

  assert(max_samples_pos == 1 || max_samples_pos == 3 || max_samples_pos == 4 ||
         max_samples_pos == 6 || max_samples_pos == 8);

  if ((max_samples_pos < 1) | (max_samples_pos < max_samples_neg)) return 0;

  const __m128i r0_4 = _mm_loadu_si128((const __m128i *)(s - 4));
  const __m128i r3_4 = _mm_loadu_si128((const __m128i *)(s + 3 * stride - 4));
  *out_r0_4 = r0_4;
  *out_r3_4 = r3_4;

  // Extract windows [-3..0], [-2..+1], [-1..+2] for row 0 (lo64) and row 3
  // (hi64).
  const __m128i a =
      _mm_unpacklo_epi64(_mm_srli_si128(r0_4, 2), _mm_srli_si128(r3_4, 2));
  const __m128i b =
      _mm_unpacklo_epi64(_mm_srli_si128(r0_4, 4), _mm_srli_si128(r3_4, 4));
  const __m128i c =
      _mm_unpacklo_epi64(_mm_srli_si128(r0_4, 6), _mm_srli_si128(r3_4, 6));
  *out_r03_m2p1 = b;

  // Second derivatives at [-2, -1, 0, +1] for row 0 (lo64) and row 3 (hi64).
  __m128i sd = _mm_sub_epi16(_mm_add_epi16(a, c), _mm_slli_epi16(b, 1));
  sd = _mm_abs_epi16(sd);
  const __m128i sd_avg = _mm_avg_epu16(sd, _mm_srli_si128(sd, 8));

  int sd_m2, sd_m1, sd_p0, sd_p1;
  extract_4xu16_lo(sd_avg, &sd_m2, &sd_m1, &sd_p0, &sd_p1);
  const int max_sd_outer = AVMMAX(sd_m2, sd_p1);

  // Testing for 1 sample modification.
  if (max_sd_outer > side_thresh) return 0;

  // Testing for 2 sample modification.
  const int sd_inner_sum = sd_m1 + sd_p0;
  if ((max_samples_pos == 1) | (max_sd_outer > (side_thresh >> 2)) |
      (sd_inner_sum > q_thresh * DF_6_THRESH)) {
    return 1;
  }

  // Testing for 3 sample modification.
  if ((max_sd_outer > (side_thresh >> FILT_8_THRESH_SHIFT)) |
      (sd_inner_sum > q_thresh * DF_8_THRESH)) {
    return 2;
  }

  // diff_neg(3) = -m4 + 3*m2 - 2*m1, diff_pos(3) = -2*p0 + 3*p1 - p3.
  const __m128i r03_m4_m1 = _mm_unpacklo_epi64(r0_4, r3_4);
  const __m128i r03_p0_p3 = _mm_unpackhi_epi64(r0_4, r3_4);
  const __m128i k_d3_neg = _mm_set_epi16(-2, 3, 0, -1, -2, 3, 0, -1);
  const __m128i k_d3_pos = _mm_set_epi16(-1, 0, 3, -2, -1, 0, 3, -2);
  const __m128i d3_neg = _mm_madd_epi16(r03_m4_m1, k_d3_neg);
  const __m128i d3_pos = _mm_madd_epi16(r03_p0_p3, k_d3_pos);
  const __m128i d3_abs = _mm_abs_epi32(_mm_hadd_epi32(d3_neg, d3_pos));
  const __m128i d3_avg = _mm_avg_epu16(d3_abs, _mm_srli_epi64(d3_abs, 32));
  const int diff3_neg = _mm_cvtsi128_si32(d3_avg);
  const int diff3_pos = _mm_cvtsi128_si32(_mm_srli_si128(d3_avg, 8));

  if (AVMMAX(max_samples_neg > 2 ? diff3_neg : 0, diff3_pos) >
      ((side_thresh * 3) >> 4)) {
    return 2;
  }
  if (max_samples_pos == 3) return 3;

  // Testing for 4 sample modification and above.
  const int transition = sd_inner_sum << DF_Q_THRESH_SHIFT;
  if (transition > q_thresh * q_first[0]) return 3;

  *out_transition = transition;
  *out_max_samples_neg = max_samples_neg;
  *out_max_samples_pos = max_samples_pos;
  return -1;
}

// 32-bit fallback for horizontal filtering when bd == 12 and |delta_m2| may
// exceed 32767 (q_thresh * q_thresh_mults > 32767). Marked noinline to keep
// register pressure low in the hot 16-bit pmulhrsw path.
static AVM_NOINLINE void filt_generic_hor_32bit_sse4_1(
    __m128i xmm_delta_m2, int filter_len_neg, int filter_len_pos, uint16_t *src,
    int stride, __m128i max_val) {
  const __m128i xmm_delta_m2_neg =
      _mm_mullo_epi32(xmm_delta_m2, _mm_set1_epi32(w_mult[filter_len_neg - 1]));
  const __m128i xmm_delta_m2_pos =
      _mm_mullo_epi32(xmm_delta_m2, _mm_set1_epi32(w_mult[filter_len_pos - 1]));
  const __m128i zero = _mm_setzero_si128();

  __m128i adj_neg = zero;
  for (int row = filter_len_neg - 1; row >= 0; --row) {
    uint16_t *ptr = src + (-row - 1) * stride;
    const __m128i pix =
        _mm_cvtepu16_epi32(_mm_loadl_epi64((const __m128i *)ptr));
    adj_neg = _mm_add_epi32(adj_neg, xmm_delta_m2_neg);
    const __m128i rounded =
        mm_round_power_of_two_epi32_sse(adj_neg, 3 + DF_SHIFT);
    __m128i res = _mm_packus_epi32(_mm_add_epi32(pix, rounded), zero);
    res = mm_clip_pixel_highbd_epu16_sse(res, max_val);
    _mm_storel_epi64((__m128i *)ptr, res);
  }

  __m128i adj_pos = zero;
  for (int row = filter_len_pos - 1; row >= 0; --row) {
    uint16_t *ptr = src + row * stride;
    const __m128i pix =
        _mm_cvtepu16_epi32(_mm_loadl_epi64((const __m128i *)ptr));
    adj_pos = _mm_add_epi32(adj_pos, xmm_delta_m2_pos);
    const __m128i rounded =
        mm_round_power_of_two_epi32_sse(adj_pos, 3 + DF_SHIFT);
    __m128i res = _mm_packus_epi32(_mm_sub_epi32(pix, rounded), zero);
    res = mm_clip_pixel_highbd_epu16_sse(res, max_val);
    _mm_storel_epi64((__m128i *)ptr, res);
  }
}

// 32-bit fallback for vertical filtering when bd == 12 and |delta_m2| may
// exceed 32767 (register-only, no stack spills). Marked noinline to keep
// register pressure low in the hot 16-bit pmulhrsw path.
static AVM_NOINLINE void filt_generic_ver_32bit_sse4_1(
    __m128i xmm_delta_m2, int filter_len_neg, int filter_len_pos, uint16_t *src,
    int stride, __m128i max_val) {
  const int filter_len = AVMMAX(filter_len_neg, filter_len_pos);
  const __m128i delta_neg =
      _mm_mullo_epi32(xmm_delta_m2, _mm_set1_epi32(w_mult[filter_len_neg - 1]));
  const __m128i delta_pos =
      _mm_mullo_epi32(xmm_delta_m2, _mm_set1_epi32(w_mult[filter_len_pos - 1]));

  const __m128i coeff_neg =
      _mm_subs_epu16(_mm_set1_epi16((int16_t)filter_len_neg),
                     _mm_set_epi16(0, 1, 2, 3, 4, 5, 6, 7));
  const __m128i coeff_neg_lo = _mm_cvtepu16_epi32(coeff_neg);
  const __m128i coeff_neg_hi = _mm_cvtepu16_epi32(_mm_srli_si128(coeff_neg, 8));

  const __m128i coeff_pos =
      _mm_subs_epu16(_mm_set1_epi16((int16_t)filter_len_pos),
                     _mm_set_epi16(7, 6, 5, 4, 3, 2, 1, 0));
  const __m128i coeff_pos_lo = _mm_cvtepu16_epi32(coeff_pos);
  const __m128i coeff_pos_hi = _mm_cvtepu16_epi32(_mm_srli_si128(coeff_pos, 8));

  __m128i d_neg_lanes[4] = {
    _mm_shuffle_epi32(delta_neg, _MM_SHUFFLE(0, 0, 0, 0)),
    _mm_shuffle_epi32(delta_neg, _MM_SHUFFLE(1, 1, 1, 1)),
    _mm_shuffle_epi32(delta_neg, _MM_SHUFFLE(2, 2, 2, 2)),
    _mm_shuffle_epi32(delta_neg, _MM_SHUFFLE(3, 3, 3, 3))
  };
  __m128i d_pos_lanes[4] = {
    _mm_shuffle_epi32(delta_pos, _MM_SHUFFLE(0, 0, 0, 0)),
    _mm_shuffle_epi32(delta_pos, _MM_SHUFFLE(1, 1, 1, 1)),
    _mm_shuffle_epi32(delta_pos, _MM_SHUFFLE(2, 2, 2, 2)),
    _mm_shuffle_epi32(delta_pos, _MM_SHUFFLE(3, 3, 3, 3))
  };

  uint16_t *s = src;
  const __m128i zero = _mm_setzero_si128();
  for (int row = 0; row < 4; ++row) {
    const __m128i dn = d_neg_lanes[row];
    const __m128i dp = d_pos_lanes[row];
    const __m128i adj_neg_hi = mm_round_power_of_two_epi32_sse(
        _mm_mullo_epi32(dn, coeff_neg_hi), 3 + DF_SHIFT);
    const __m128i adj_pos_lo = mm_round_power_of_two_epi32_sse(
        _mm_mullo_epi32(dp, coeff_pos_lo), 3 + DF_SHIFT);

    if (filter_len > 4) {
      const __m128i adj_neg_lo = mm_round_power_of_two_epi32_sse(
          _mm_mullo_epi32(dn, coeff_neg_lo), 3 + DF_SHIFT);
      const __m128i adj_neg = _mm_packs_epi32(adj_neg_lo, adj_neg_hi);
      __m128i src_neg = _mm_loadu_si128((const __m128i *)(s - 8));
      src_neg = mm_clip_pixel_highbd_epu16_sse(_mm_add_epi16(src_neg, adj_neg),
                                               max_val);
      _mm_storeu_si128((__m128i *)(s - 8), src_neg);

      const __m128i adj_pos_hi = mm_round_power_of_two_epi32_sse(
          _mm_mullo_epi32(dp, coeff_pos_hi), 3 + DF_SHIFT);
      const __m128i adj_pos = _mm_packs_epi32(adj_pos_lo, adj_pos_hi);
      __m128i src_pos = _mm_loadu_si128((const __m128i *)s);
      src_pos = mm_clip_pixel_highbd_epu16_sse(_mm_sub_epi16(src_pos, adj_pos),
                                               max_val);
      _mm_storeu_si128((__m128i *)s, src_pos);
    } else {
      const __m128i adj =
          _mm_packs_epi32(adj_neg_hi, _mm_sub_epi32(zero, adj_pos_lo));
      __m128i pix = _mm_loadu_si128((const __m128i *)(s - 4));
      pix = mm_clip_pixel_highbd_epu16_sse(_mm_add_epi16(pix, adj), max_val);
      _mm_storeu_si128((__m128i *)(s - 4), pix);
    }
    s += stride;
  }
}

// Computes clamped horizontal delta_m2 and packs into *out_d_pair.
// Returns 0 if delta is zero or handled by the 12-bit 32-bit fallback.
static INLINE int calc_hor_delta_x86(
    const __m128i *row_m2, const __m128i *row_m1, const __m128i *row_p0,
    const __m128i *row_p1, uint16_t *s, int pitch, int width_neg, int width_pos,
    int q_thresh, int bd, __m128i *out_max_val, __m128i *out_d_pair) {
  // delta_m2_tmp = 3 * (s[0] - s[-pitch]) - (s[pitch] - s[-2 * pitch])
  const __m128i diff1 = _mm_sub_epi16(*row_p0, *row_m1);
  const __m128i term1 = _mm_sub_epi16(_mm_slli_epi16(diff1, 2), diff1);
  const __m128i diff2 = _mm_sub_epi16(*row_p1, *row_m2);
  const __m128i delta_tmp16 = _mm_sub_epi16(term1, diff2);
  if (_mm_testz_si128(delta_tmp16, delta_tmp16)) return 0;

  const int filter_len = AVMMAX(width_neg, width_pos);
  const int q_clamp_val = q_thresh * q_thresh_mults[filter_len - 1];
  const __m128i max_val = _mm_set1_epi16((int16_t)((1 << bd) - 1));

  __m128i delta_m2 = _mm_slli_epi32(_mm_cvtepi16_epi32(delta_tmp16), 2);
  delta_m2 = _mm_max_epi32(delta_m2, _mm_set1_epi32(-q_clamp_val));
  delta_m2 = _mm_min_epi32(delta_m2, _mm_set1_epi32(q_clamp_val));

  if (bd == 12 && q_clamp_val > 32767) {
    filt_generic_hor_32bit_sse4_1(delta_m2, width_neg, width_pos, s, pitch,
                                  max_val);
    return 0;
  }

  *out_max_val = max_val;
  *out_d_pair = _mm_packs_epi32(delta_m2, delta_m2);
  return 1;
}

// Computes clamped vertical delta_m2 across 4 rows and packs duplicated 16-bit
// deltas into *out_d_dup. Returns 0 if delta is zero or handled by the 12-bit
// 32-bit fallback.
static INLINE int calc_ver_delta_x86(const __m128i *r03_m2p1,
                                     const __m128i *r12_m2p1, int q_clamp_val,
                                     int bd, int width_neg, int width_pos,
                                     uint16_t *s, int pitch,
                                     __m128i *out_max_val, __m128i *out_d_dup) {
  const __m128i k_delta_m2 = _mm_set_epi16(-4, 12, -12, 4, -4, 12, -12, 4);
  const __m128i m03 = _mm_madd_epi16(*r03_m2p1, k_delta_m2);
  const __m128i m12 = _mm_madd_epi16(*r12_m2p1, k_delta_m2);
  __m128i delta_m2 =
      _mm_shuffle_epi32(_mm_hadd_epi32(m03, m12), _MM_SHUFFLE(1, 3, 2, 0));
  if (_mm_testz_si128(delta_m2, delta_m2)) return 0;

  const __m128i max_val = _mm_set1_epi16((int16_t)((1 << bd) - 1));
  delta_m2 = _mm_max_epi32(delta_m2, _mm_set1_epi32(-q_clamp_val));
  delta_m2 = _mm_min_epi32(delta_m2, _mm_set1_epi32(q_clamp_val));

  if (bd == 12 && q_clamp_val > 32767) {
    filt_generic_ver_32bit_sse4_1(delta_m2, width_neg, width_pos, s, pitch,
                                  max_val);
    return 0;
  }

  const __m128i d_packed = _mm_packs_epi32(delta_m2, delta_m2);
  *out_max_val = max_val;
  *out_d_dup = _mm_unpacklo_epi16(d_packed, d_packed);
  return 1;
}

#endif  // AVM_AVM_DSP_X86_LOOPFILTER_X86_H_
