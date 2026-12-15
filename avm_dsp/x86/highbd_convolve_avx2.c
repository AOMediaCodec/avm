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
#include <string.h>

#include "config/avm_dsp_rtcd.h"

#include "avm_dsp/x86/convolve.h"
#include "avm_dsp/x86/convolve_avx2.h"
#include "avm_dsp/x86/synonyms.h"

// -----------------------------------------------------------------------------
// Copy and average

DECLARE_ALIGNED(32, static const uint8_t, shuffle_mask_0[32]) = {
  0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 8, 9,
  0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 8, 9,
};
DECLARE_ALIGNED(32, static const uint8_t, shuffle_mask_1[32]) = {
  4, 5, 6, 7, 6, 7, 8, 9, 8, 9, 10, 11, 10, 11, 12, 13,
  4, 5, 6, 7, 6, 7, 8, 9, 8, 9, 10, 11, 10, 11, 12, 13,
};
DECLARE_ALIGNED(32, static const uint8_t, shuffle_mask_2[32]) = {
  2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 8, 9, 8, 9, 10, 11,
  2, 3, 4, 5, 4, 5, 6, 7, 6, 7, 8, 9, 8, 9, 10, 11,
};
DECLARE_ALIGNED(32, static const uint8_t, shuffle_mask_3[32]) = {
  6, 7, 8, 9, 8, 9, 10, 11, 10, 11, 12, 13, 12, 13, 14, 15,
  6, 7, 8, 9, 8, 9, 10, 11, 10, 11, 12, 13, 12, 13, 14, 15,
};
DECLARE_ALIGNED(32, static const uint8_t, shuffle_mask_even_odd[32]) = {
  0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15,
  0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15,
};

static INLINE void prepare_coeffs_12t(const InterpFilterParams *filter_params,
                                      int subpel_q4, __m256i *coeffs) {
  const int16_t *filter = av2_get_interp_filter_subpel_kernel(
      filter_params, subpel_q4 & SUBPEL_MASK);

  const __m128i coeff_lo = _mm_loadu_si128((const __m128i *)filter);
  const __m128i coeff_hi = _mm_loadl_epi64((const __m128i *)(filter + 8));
  const __m256i c_lo = _mm256_broadcastsi128_si256(coeff_lo);
  const __m256i c_hi = _mm256_broadcastsi128_si256(coeff_hi);

  coeffs[0] = _mm256_shuffle_epi32(c_lo, 0x00);
  coeffs[1] = _mm256_shuffle_epi32(c_lo, 0x55);
  coeffs[2] = _mm256_shuffle_epi32(c_lo, 0xaa);
  coeffs[3] = _mm256_shuffle_epi32(c_lo, 0xff);
  coeffs[4] = _mm256_shuffle_epi32(c_hi, 0x00);
  coeffs[5] = _mm256_shuffle_epi32(c_hi, 0x55);
}

static INLINE __m256i convolve_12tap(const __m256i *s, const __m256i *coeffs) {
  const __m256i res_01 = _mm256_add_epi32(_mm256_madd_epi16(s[0], coeffs[0]),
                                          _mm256_madd_epi16(s[1], coeffs[1]));
  const __m256i res_23 = _mm256_add_epi32(_mm256_madd_epi16(s[2], coeffs[2]),
                                          _mm256_madd_epi16(s[3], coeffs[3]));
  const __m256i res_45 = _mm256_add_epi32(_mm256_madd_epi16(s[4], coeffs[4]),
                                          _mm256_madd_epi16(s[5], coeffs[5]));
  return _mm256_add_epi32(_mm256_add_epi32(res_01, res_23), res_45);
}

static INLINE void reuse_src_data_12tap_avx2(const __m256i *src, __m256i *dst) {
  dst[0] = src[0];
  dst[1] = src[1];
  dst[2] = src[2];
  dst[3] = src[3];
  dst[4] = src[4];
}

static AVM_FORCE_INLINE void highbd_store_2rows_128_avx2(uint16_t *dst,
                                                         int dst_stride,
                                                         __m256i res) {
  _mm_storeu_si128((__m128i *)dst, _mm256_castsi256_si128(res));
  _mm_storeu_si128((__m128i *)(dst + dst_stride),
                   _mm256_extracti128_si256(res, 1));
}

static AVM_FORCE_INLINE __m256i highbd_load_2rows_128_avx2(const void *p0,
                                                           const void *p1) {
  return _mm256_inserti128_si256(
      _mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)p0)),
      _mm_loadu_si128((const __m128i *)p1), 1);
}

static AVM_FORCE_INLINE void highbd_load_unpack_vert_pair_avx2(
    const int16_t *src, int src_stride, __m256i *s_lo, __m256i *s_hi,
    int is_load_256) {
  __m256i s0, s1;
  if (is_load_256) {
    s0 = _mm256_loadu_si256((const __m256i *)src);
    s1 = _mm256_loadu_si256((const __m256i *)(src + src_stride));
  } else {
    s0 = highbd_load_2rows_128_avx2(src, src + src_stride);
    s1 = highbd_load_2rows_128_avx2(src + src_stride, src + 2 * src_stride);
  }
  *s_lo = _mm256_unpacklo_epi16(s0, s1);
  *s_hi = _mm256_unpackhi_epi16(s0, s1);
}

static AVM_FORCE_INLINE void highbd_sr_horiz_12tap_8w_avx2(
    const uint16_t *src, int src_stride, int16_t *dst, int dst_stride, int h,
    const __m256i *coeffs_x, int round_0, int bd, int do_clip) {
  const __m256i round_const_x = _mm256_set1_epi32((1 << round_0) >> 1);
  const __m256i shuf0 = _mm256_load_si256((const __m256i *)shuffle_mask_0);
  const __m256i shuf1 = _mm256_load_si256((const __m256i *)shuffle_mask_1);
  const __m256i shuf2 = _mm256_load_si256((const __m256i *)shuffle_mask_2);
  const __m256i shuf3 = _mm256_load_si256((const __m256i *)shuffle_mask_3);

  for (int i = 0; i < h; i += 2) {
    const uint16_t *p0 = &src[i * src_stride];
    const uint16_t *p1 = (i + 1 < h) ? (p0 + src_stride) : p0;

    const __m256i r0 = highbd_load_2rows_128_avx2(p0, p1);
    const __m256i r1 = highbd_load_2rows_128_avx2(p0 + 4, p1 + 4);
    const __m256i r2 = highbd_load_2rows_128_avx2(p0 + 8, p1 + 8);
    const __m256i r3 = highbd_load_2rows_128_avx2(p0 + 11, p1 + 11);

    __m256i s[8];
    s[0] = _mm256_shuffle_epi8(r0, shuf0);
    s[1] = _mm256_shuffle_epi8(r0, shuf1);
    s[2] = _mm256_shuffle_epi8(r1, shuf0);
    s[3] = _mm256_shuffle_epi8(r1, shuf1);
    s[4] = _mm256_shuffle_epi8(r2, shuf0);
    s[5] = _mm256_shuffle_epi8(r2, shuf1);
    s[6] = _mm256_shuffle_epi8(r3, shuf2);
    s[7] = _mm256_shuffle_epi8(r3, shuf3);

    __m256i res_lo = _mm256_srai_epi32(
        _mm256_add_epi32(convolve_12tap(s, coeffs_x), round_const_x), round_0);
    __m256i res_hi = _mm256_srai_epi32(
        _mm256_add_epi32(convolve_12tap(s + 2, coeffs_x), round_const_x),
        round_0);

    if (do_clip) {
      const int bits = FILTER_BITS - round_0;
      assert(bits >= 0);
      const __m256i round_const_bits = _mm256_set1_epi32((1 << bits) >> 1);
      const __m256i clip_value = _mm256_set1_epi16((1 << bd) - 1);
      res_lo =
          _mm256_srai_epi32(_mm256_add_epi32(res_lo, round_const_bits), bits);
      res_hi =
          _mm256_srai_epi32(_mm256_add_epi32(res_hi, round_const_bits), bits);
      const __m256i res =
          _mm256_min_epi16(_mm256_packus_epi32(res_lo, res_hi), clip_value);
      highbd_store_2rows_128_avx2((uint16_t *)&dst[i * dst_stride], dst_stride,
                                  res);
    } else {
      const __m256i res = _mm256_packs_epi32(res_lo, res_hi);
      _mm256_store_si256((__m256i *)&dst[i * dst_stride], res);
    }
  }
}

static AVM_FORCE_INLINE void highbd_sr_horiz_12tap_16w_avx2(
    const uint16_t *src, int src_stride, int16_t *dst, int dst_stride, int h,
    const __m256i *coeffs_x, int round_0, int bd, int do_clip) {
  const __m256i round_const_x = _mm256_set1_epi32((1 << round_0) >> 1);
  for (int i = 0; i < h; ++i) {
    const uint16_t *p = &src[i * src_stride];
    __m256i s[6];

    // Even pixels
    for (int k = 0; k < 6; ++k) {
      s[k] = _mm256_loadu_si256((const __m256i *)(p + 2 * k));
    }
    __m256i res_even = _mm256_srai_epi32(
        _mm256_add_epi32(convolve_12tap(s, coeffs_x), round_const_x), round_0);

    // Odd pixels
    for (int k = 0; k < 6; ++k) {
      s[k] = _mm256_loadu_si256((const __m256i *)(p + 2 * k + 1));
    }
    __m256i res_odd = _mm256_srai_epi32(
        _mm256_add_epi32(convolve_12tap(s, coeffs_x), round_const_x), round_0);

    if (do_clip) {
      const int bits = FILTER_BITS - round_0;
      assert(bits >= 0);
      const __m256i round_const_bits = _mm256_set1_epi32((1 << bits) >> 1);
      const __m256i clip_value = _mm256_set1_epi16((1 << bd) - 1);
      res_even =
          _mm256_srai_epi32(_mm256_add_epi32(res_even, round_const_bits), bits);
      res_odd =
          _mm256_srai_epi32(_mm256_add_epi32(res_odd, round_const_bits), bits);
      const __m256i res = _mm256_min_epi16(
          _mm256_shuffle_epi8(
              _mm256_packus_epi32(res_even, res_odd),
              _mm256_load_si256((const __m256i *)shuffle_mask_even_odd)),
          clip_value);
      _mm256_storeu_si256((__m256i *)&dst[i * dst_stride], res);
    } else {
      const __m256i res = _mm256_shuffle_epi8(
          _mm256_packs_epi32(res_even, res_odd),
          _mm256_load_si256((const __m256i *)shuffle_mask_even_odd));
      _mm256_store_si256((__m256i *)&dst[i * dst_stride], res);
    }
  }
}

static AVM_FORCE_INLINE void highbd_sr_vert_12tap_avx2(
    const int16_t *src, int src_stride, uint16_t *dst, int dst_stride, int w,
    int h, const __m256i *coeffs_y, int round_shift_y, int bd,
    int is_im_block) {
  const __m256i round_const_y = _mm256_set1_epi32((1 << round_shift_y) >> 1);
  const __m256i clip_value = _mm256_set1_epi16((1 << bd) - 1);
  const int is_load_256 = (w == 16) || is_im_block;
  const int num_row_passes = (w == 16) ? 2 : 1;

  for (int row_offset = 0; row_offset < num_row_passes; ++row_offset) {
    const int16_t *s_ptr = src + row_offset * src_stride;
    uint16_t *d_ptr = dst + row_offset * dst_stride;
    __m256i s[12];

    for (int k = 0; k < 5; ++k) {
      highbd_load_unpack_vert_pair_avx2(s_ptr + 2 * k * src_stride, src_stride,
                                        &s[k], &s[k + 6], is_load_256);
    }

    for (int i = 0; i < h; i += 2) {
      highbd_load_unpack_vert_pair_avx2(s_ptr + (i + 10) * src_stride,
                                        src_stride, &s[5], &s[11], is_load_256);

      const __m256i res_a = _mm256_srai_epi32(
          _mm256_add_epi32(convolve_12tap(s, coeffs_y), round_const_y),
          round_shift_y);
      const __m256i res_b = _mm256_srai_epi32(
          _mm256_add_epi32(convolve_12tap(s + 6, coeffs_y), round_const_y),
          round_shift_y);
      const __m256i res =
          _mm256_min_epi16(_mm256_packus_epi32(res_a, res_b), clip_value);
      if (w == 16) {
        _mm256_storeu_si256((__m256i *)&d_ptr[i * dst_stride], res);
      } else {
        highbd_store_2rows_128_avx2(&d_ptr[i * dst_stride], dst_stride, res);
      }

      reuse_src_data_12tap_avx2(s + 1, s);
      reuse_src_data_12tap_avx2(s + 7, s + 6);
    }
  }
}

static void highbd_convolve_y_sr_12tap_avx2(
    const uint16_t *src, int src_stride, uint16_t *dst, int dst_stride, int w,
    int h, const InterpFilterParams *filter_params_y, int subpel_y_qn, int bd) {
  assert((w == 8 || w == 16) && (h == 8 || h == 16));
  const uint16_t *src_ptr = src - 5 * src_stride;
  __m256i coeffs_y[6];
  prepare_coeffs_12t(filter_params_y, subpel_y_qn, coeffs_y);

  if (w == 16) {
    highbd_sr_vert_12tap_avx2((const int16_t *)src_ptr, src_stride, dst,
                              dst_stride, 16, h, coeffs_y, FILTER_BITS, bd, 0);
  } else {
    highbd_sr_vert_12tap_avx2((const int16_t *)src_ptr, src_stride, dst,
                              dst_stride, 8, h, coeffs_y, FILTER_BITS, bd, 0);
  }
}

void av2_highbd_convolve_y_sr_avx2(const uint16_t *src, int src_stride,
                                   uint16_t *dst, int dst_stride, int w, int h,
                                   const InterpFilterParams *filter_params_y,
                                   const int subpel_y_qn, int bd) {
  if (filter_params_y->taps == 12) {
    highbd_convolve_y_sr_12tap_avx2(src, src_stride, dst, dst_stride, w, h,
                                    filter_params_y, subpel_y_qn, bd);
    return;
  }

  int i, j;
  const int fo_vert = filter_params_y->taps / 2 - 1;
  const uint16_t *const src_ptr = src - fo_vert * src_stride;

  __m256i s[8], coeffs_y[4];

  const int bits = FILTER_BITS;

  const __m128i round_shift_bits = _mm_cvtsi32_si128(bits);
  const __m256i round_const_bits = _mm256_set1_epi32((1 << bits) >> 1);
  const __m256i clip_pixel =
      _mm256_set1_epi16(bd == 10 ? 1023 : (bd == 12 ? 4095 : 255));
  const __m256i zero = _mm256_setzero_si256();

  prepare_coeffs(filter_params_y, subpel_y_qn, coeffs_y);

  for (j = 0; j < w; j += 8) {
    const uint16_t *data = &src_ptr[j];
    /* Vertical filter */
    {
      __m256i src6;
      __m256i s01 = _mm256_permute2x128_si256(
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 0 * src_stride))),
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 1 * src_stride))),
          0x20);
      __m256i s12 = _mm256_permute2x128_si256(
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 1 * src_stride))),
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 2 * src_stride))),
          0x20);
      __m256i s23 = _mm256_permute2x128_si256(
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 2 * src_stride))),
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 3 * src_stride))),
          0x20);
      __m256i s34 = _mm256_permute2x128_si256(
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 3 * src_stride))),
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 4 * src_stride))),
          0x20);
      __m256i s45 = _mm256_permute2x128_si256(
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 4 * src_stride))),
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 5 * src_stride))),
          0x20);
      src6 = _mm256_castsi128_si256(
          _mm_loadu_si128((__m128i *)(data + 6 * src_stride)));
      __m256i s56 = _mm256_permute2x128_si256(
          _mm256_castsi128_si256(
              _mm_loadu_si128((__m128i *)(data + 5 * src_stride))),
          src6, 0x20);

      s[0] = _mm256_unpacklo_epi16(s01, s12);
      s[1] = _mm256_unpacklo_epi16(s23, s34);
      s[2] = _mm256_unpacklo_epi16(s45, s56);

      s[4] = _mm256_unpackhi_epi16(s01, s12);
      s[5] = _mm256_unpackhi_epi16(s23, s34);
      s[6] = _mm256_unpackhi_epi16(s45, s56);

      for (i = 0; i < h; i += 2) {
        data = &src_ptr[i * src_stride + j];

        const __m256i s67 = _mm256_permute2x128_si256(
            src6,
            _mm256_castsi128_si256(
                _mm_loadu_si128((__m128i *)(data + 7 * src_stride))),
            0x20);

        src6 = _mm256_castsi128_si256(
            _mm_loadu_si128((__m128i *)(data + 8 * src_stride)));

        const __m256i s78 = _mm256_permute2x128_si256(
            _mm256_castsi128_si256(
                _mm_loadu_si128((__m128i *)(data + 7 * src_stride))),
            src6, 0x20);

        s[3] = _mm256_unpacklo_epi16(s67, s78);
        s[7] = _mm256_unpackhi_epi16(s67, s78);

        const __m256i res_a = convolve(s, coeffs_y);

        __m256i res_a_round = _mm256_sra_epi32(
            _mm256_add_epi32(res_a, round_const_bits), round_shift_bits);

        if (w - j > 4) {
          const __m256i res_b = convolve(s + 4, coeffs_y);
          __m256i res_b_round = _mm256_sra_epi32(
              _mm256_add_epi32(res_b, round_const_bits), round_shift_bits);

          __m256i res_16bit = _mm256_packs_epi32(res_a_round, res_b_round);
          res_16bit = _mm256_min_epi16(res_16bit, clip_pixel);
          res_16bit = _mm256_max_epi16(res_16bit, zero);

          _mm_storeu_si128((__m128i *)&dst[i * dst_stride + j],
                           _mm256_castsi256_si128(res_16bit));
          _mm_storeu_si128((__m128i *)&dst[i * dst_stride + j + dst_stride],
                           _mm256_extracti128_si256(res_16bit, 1));
        } else if (w == 4 || (w - j == 4)) {
          res_a_round = _mm256_packs_epi32(res_a_round, res_a_round);
          res_a_round = _mm256_min_epi16(res_a_round, clip_pixel);
          res_a_round = _mm256_max_epi16(res_a_round, zero);

          _mm_storel_epi64((__m128i *)&dst[i * dst_stride + j],
                           _mm256_castsi256_si128(res_a_round));
          _mm_storel_epi64((__m128i *)&dst[i * dst_stride + j + dst_stride],
                           _mm256_extracti128_si256(res_a_round, 1));
        } else {
          res_a_round = _mm256_packs_epi32(res_a_round, res_a_round);
          res_a_round = _mm256_min_epi16(res_a_round, clip_pixel);
          res_a_round = _mm256_max_epi16(res_a_round, zero);

          xx_storel_32((__m128i *)&dst[i * dst_stride + j],
                       _mm256_castsi256_si128(res_a_round));
          xx_storel_32((__m128i *)&dst[i * dst_stride + j + dst_stride],
                       _mm256_extracti128_si256(res_a_round, 1));
        }

        s[0] = s[1];
        s[1] = s[2];
        s[2] = s[3];

        s[4] = s[5];
        s[5] = s[6];
        s[6] = s[7];
      }
    }
  }
}

void highbd_convolve_x_sr_avx2_shuffle(
    const uint16_t *src, int src_stride, uint16_t *dst, int dst_stride, int w,
    int h, const InterpFilterParams *filter_params_x, const int subpel_x_qn,
    ConvolveParams *conv_params, int bd) {
  int i, j;
  const int fo_horiz = filter_params_x->taps / 2 - 1;
  const uint16_t *const src_ptr = src - fo_horiz;

  // Check that, even with 12-bit input, the intermediate values will fit
  // into an unsigned 16-bit intermediate array.
  assert(bd + FILTER_BITS + 2 - conv_params->round_0 <= 16);

  __m256i s[4], coeffs_x[4];

  const __m256i round_const_x =
      _mm256_set1_epi32(((1 << conv_params->round_0) >> 1));
  const __m128i round_shift_x = _mm_cvtsi32_si128(conv_params->round_0);

  const int bits = FILTER_BITS - conv_params->round_0;
  const __m128i round_shift_bits = _mm_cvtsi32_si128(bits);
  const __m256i round_const_bits = _mm256_set1_epi32((1 << bits) >> 1);
  const __m256i clip_pixel =
      _mm256_set1_epi16(bd == 10 ? 1023 : (bd == 12 ? 4095 : 255));
  const __m256i zero = _mm256_setzero_si256();

  assert(bits >= 0);
  assert((FILTER_BITS - conv_params->round_1) >= 0 ||
         ((conv_params->round_0 + conv_params->round_1) == 2 * FILTER_BITS));

  prepare_coeffs(filter_params_x, subpel_x_qn, coeffs_x);

  for (j = 0; j < w; j += 8) {
    /* Horizontal filter */
    for (i = 0; i < h; i += 2) {
      const __m256i row0 =
          _mm256_loadu_si256((__m256i *)&src_ptr[i * src_stride + j]);
      __m256i row1 =
          _mm256_loadu_si256((__m256i *)&src_ptr[(i + 1) * src_stride + j]);

      const __m256i r0 = _mm256_permute2x128_si256(row0, row1, 0x20);
      const __m256i r1 = _mm256_permute2x128_si256(row0, row1, 0x31);

      // even pixels
      s[0] = r0;
      s[1] = _mm256_alignr_epi8(r1, r0, 4);
      s[2] = _mm256_alignr_epi8(r1, r0, 8);
      s[3] = _mm256_alignr_epi8(r1, r0, 12);

      __m256i res_even = convolve(s, coeffs_x);
      res_even = _mm256_sra_epi32(_mm256_add_epi32(res_even, round_const_x),
                                  round_shift_x);

      // odd pixels
      s[0] = _mm256_alignr_epi8(r1, r0, 2);
      s[1] = _mm256_alignr_epi8(r1, r0, 6);
      s[2] = _mm256_alignr_epi8(r1, r0, 10);
      s[3] = _mm256_alignr_epi8(r1, r0, 14);

      __m256i res_odd = convolve(s, coeffs_x);
      res_odd = _mm256_sra_epi32(_mm256_add_epi32(res_odd, round_const_x),
                                 round_shift_x);

      res_even = _mm256_sra_epi32(_mm256_add_epi32(res_even, round_const_bits),
                                  round_shift_bits);
      res_odd = _mm256_sra_epi32(_mm256_add_epi32(res_odd, round_const_bits),
                                 round_shift_bits);

      __m256i res_even1 = _mm256_packs_epi32(res_even, res_even);
      __m256i res_odd1 = _mm256_packs_epi32(res_odd, res_odd);

      __m256i res = _mm256_unpacklo_epi16(res_even1, res_odd1);
      res = _mm256_min_epi16(res, clip_pixel);
      res = _mm256_max_epi16(res, zero);

      if (w - j > 4) {
        _mm_storeu_si128((__m128i *)&dst[i * dst_stride + j],
                         _mm256_castsi256_si128(res));
        _mm_storeu_si128((__m128i *)&dst[i * dst_stride + j + dst_stride],
                         _mm256_extracti128_si256(res, 1));
      } else if (w == 4 || (w - j == 4)) {
        _mm_storel_epi64((__m128i *)&dst[i * dst_stride + j],
                         _mm256_castsi256_si128(res));
        _mm_storel_epi64((__m128i *)&dst[i * dst_stride + j + dst_stride],
                         _mm256_extracti128_si256(res, 1));
      } else {
        xx_storel_32((__m128i *)&dst[i * dst_stride + j],
                     _mm256_castsi256_si128(res));
        xx_storel_32((__m128i *)&dst[i * dst_stride + j + dst_stride],
                     _mm256_extracti128_si256(res, 1));
      }
    }
  }
}

void highbd_convolve_x_sr_avx2_loadonly(
    const uint16_t *src, int src_stride, uint16_t *dst, int dst_stride, int w,
    int h, const InterpFilterParams *filter_params_x, const int subpel_x_qn,
    ConvolveParams *conv_params, int bd) {
  const int fo_horiz = filter_params_x->taps / 2 - 1;
  const uint16_t *const src_ptr = src - fo_horiz;

  assert(bd + FILTER_BITS + 2 - conv_params->round_0 <= 16);

  __m256i s[4], coeffs_x[4];

  const __m256i round_const_x =
      _mm256_set1_epi32(((1 << conv_params->round_0) >> 1));
  const __m128i round_shift_x = _mm_cvtsi32_si128(conv_params->round_0);

  const int bits = FILTER_BITS - conv_params->round_0;
  const __m128i round_shift_bits = _mm_cvtsi32_si128(bits);
  const __m256i round_const_bits = _mm256_set1_epi32((1 << bits) >> 1);
  const __m256i clip_pixel =
      _mm256_set1_epi16(bd == 10 ? 1023 : (bd == 12 ? 4095 : 255));

  assert(bits >= 0);
  assert((FILTER_BITS - conv_params->round_1) >= 0 ||
         ((conv_params->round_0 + conv_params->round_1) == 2 * FILTER_BITS));

  prepare_coeffs(filter_params_x, subpel_x_qn, coeffs_x);

  for (int i = 0; i < h; ++i) {
    for (int jc = 0; jc < w; jc += 16) {
      const int j = (jc + 16 <= w) ? jc : (w - 16);
      const uint16_t *const p = &src_ptr[i * src_stride + j];

      // Even pixels
      s[0] = _mm256_loadu_si256((const __m256i *)(p + 0));
      s[1] = _mm256_loadu_si256((const __m256i *)(p + 2));
      s[2] = _mm256_loadu_si256((const __m256i *)(p + 4));
      s[3] = _mm256_loadu_si256((const __m256i *)(p + 6));
      __m256i res_even = convolve(s, coeffs_x);
      res_even = _mm256_sra_epi32(_mm256_add_epi32(res_even, round_const_x),
                                  round_shift_x);
      // Odd pixels
      s[0] = _mm256_loadu_si256((const __m256i *)(p + 1));
      s[1] = _mm256_loadu_si256((const __m256i *)(p + 3));
      s[2] = _mm256_loadu_si256((const __m256i *)(p + 5));
      s[3] = _mm256_loadu_si256((const __m256i *)(p + 7));
      __m256i res_odd = convolve(s, coeffs_x);
      res_odd = _mm256_sra_epi32(_mm256_add_epi32(res_odd, round_const_x),
                                 round_shift_x);

      res_even = _mm256_sra_epi32(_mm256_add_epi32(res_even, round_const_bits),
                                  round_shift_bits);
      res_odd = _mm256_sra_epi32(_mm256_add_epi32(res_odd, round_const_bits),
                                 round_shift_bits);

      const __m256i res_even1 = _mm256_packus_epi32(res_even, res_even);
      const __m256i res_odd1 = _mm256_packus_epi32(res_odd, res_odd);
      __m256i res = _mm256_unpacklo_epi16(res_even1, res_odd1);
      res = _mm256_min_epi16(res, clip_pixel);

      uint16_t *const d = &dst[i * dst_stride + j];
      _mm_storeu_si128((__m128i *)d, _mm256_castsi256_si128(res));
      _mm_storeu_si128((__m128i *)(d + 8), _mm256_extracti128_si256(res, 1));
    }
  }
}

static void highbd_convolve_x_sr_12tap_avx2(
    const uint16_t *src, int src_stride, uint16_t *dst, int dst_stride, int w,
    int h, const InterpFilterParams *filter_params_x, int subpel_x_qn,
    ConvolveParams *conv_params, int bd) {
  assert((w == 8 || w == 16) && (h == 8 || h == 16));
  const uint16_t *src_ptr = src - 5;
  __m256i coeffs_x[6];
  prepare_coeffs_12t(filter_params_x, subpel_x_qn, coeffs_x);

  if (w == 16) {
    highbd_sr_horiz_12tap_16w_avx2(src_ptr, src_stride, (int16_t *)dst,
                                   dst_stride, h, coeffs_x,
                                   conv_params->round_0, bd, 1);
  } else {
    highbd_sr_horiz_12tap_8w_avx2(src_ptr, src_stride, (int16_t *)dst,
                                  dst_stride, h, coeffs_x, conv_params->round_0,
                                  bd, 1);
  }
}

void av2_highbd_convolve_2d_sr_12tap_avx2(
    const uint16_t *src, int src_stride, uint16_t *dst, int dst_stride, int w,
    int h, const InterpFilterParams *filter_params_x,
    const InterpFilterParams *filter_params_y, int subpel_x_qn, int subpel_y_qn,
    ConvolveParams *conv_params, int bd) {
  assert((w == 8 || w == 16) && (h == 8 || h == 16));
  assert(conv_params->round_0 + conv_params->round_1 == 2 * FILTER_BITS);

  const int im_h = h + 11;
  const uint16_t *src_ptr = src - 5 * src_stride - 5;

  __m256i coeffs_x[6];
  __m256i coeffs_y[6];
  prepare_coeffs_12t(filter_params_x, subpel_x_qn, coeffs_x);
  prepare_coeffs_12t(filter_params_y, subpel_y_qn, coeffs_y);

  DECLARE_ALIGNED(32, int16_t, im_block[27 * 16]);

  if (w == 16) {
    highbd_sr_horiz_12tap_16w_avx2(src_ptr, src_stride, im_block, 16, im_h,
                                   coeffs_x, conv_params->round_0, bd, 0);
    highbd_sr_vert_12tap_avx2(im_block, 16, dst, dst_stride, 16, h, coeffs_y,
                              conv_params->round_1, bd, 1);
  } else {
    highbd_sr_horiz_12tap_8w_avx2(src_ptr, src_stride, im_block, 8, im_h,
                                  coeffs_x, conv_params->round_0, bd, 0);
    highbd_sr_vert_12tap_avx2(im_block, 8, dst, dst_stride, 8, h, coeffs_y,
                              conv_params->round_1, bd, 1);
  }
}

void av2_highbd_convolve_x_sr_avx2(const uint16_t *src, int src_stride,
                                   uint16_t *dst, int dst_stride, int w, int h,
                                   const InterpFilterParams *filter_params_x,
                                   const int subpel_x_qn,
                                   ConvolveParams *conv_params, int bd) {
  if (filter_params_x->taps == 12) {
    highbd_convolve_x_sr_12tap_avx2(src, src_stride, dst, dst_stride, w, h,
                                    filter_params_x, subpel_x_qn, conv_params,
                                    bd);
    return;
  }

  if (w >= 16)
    highbd_convolve_x_sr_avx2_loadonly(src, src_stride, dst, dst_stride, w, h,
                                       filter_params_x, subpel_x_qn,
                                       conv_params, bd);
  else
    highbd_convolve_x_sr_avx2_shuffle(src, src_stride, dst, dst_stride, w, h,
                                      filter_params_x, subpel_x_qn, conv_params,
                                      bd);
}

#define CONV8_ROUNDING_BITS (7)

// -----------------------------------------------------------------------------
// Horizontal and vertical filtering

static const uint8_t signal_pattern_0[32] = { 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6,
                                              7, 6, 7, 8, 9, 0, 1, 2, 3, 2, 3,
                                              4, 5, 4, 5, 6, 7, 6, 7, 8, 9 };

static const uint8_t signal_pattern_1[32] = { 4, 5, 6,  7,  6,  7,  8,  9,
                                              8, 9, 10, 11, 10, 11, 12, 13,
                                              4, 5, 6,  7,  6,  7,  8,  9,
                                              8, 9, 10, 11, 10, 11, 12, 13 };

static const uint8_t signal_pattern_2[32] = { 6,  7,  8,  9,  8,  9,  10, 11,
                                              10, 11, 12, 13, 12, 13, 14, 15,
                                              6,  7,  8,  9,  8,  9,  10, 11,
                                              10, 11, 12, 13, 12, 13, 14, 15 };

static const uint32_t signal_index[8] = { 2, 3, 4, 5, 2, 3, 4, 5 };

// -----------------------------------------------------------------------------
// Horizontal Filtering

static INLINE void pack_pixels(const __m256i *s, __m256i *p /*p[4]*/) {
  const __m256i idx = _mm256_loadu_si256((const __m256i *)signal_index);
  const __m256i sf0 = _mm256_loadu_si256((const __m256i *)signal_pattern_0);
  const __m256i sf1 = _mm256_loadu_si256((const __m256i *)signal_pattern_1);
  const __m256i c = _mm256_permutevar8x32_epi32(*s, idx);

  p[0] = _mm256_shuffle_epi8(*s, sf0);  // x0x6
  p[1] = _mm256_shuffle_epi8(*s, sf1);  // x1x7
  p[2] = _mm256_shuffle_epi8(c, sf0);   // x2x4
  p[3] = _mm256_shuffle_epi8(c, sf1);   // x3x5
}

// Note:
//  Shared by 8x2 and 16x1 block
static INLINE void pack_16_pixels(const __m256i *s0, const __m256i *s1,
                                  __m256i *x /*x[8]*/) {
  __m256i pp[8];
  pack_pixels(s0, pp);
  pack_pixels(s1, &pp[4]);
  x[0] = _mm256_permute2x128_si256(pp[0], pp[4], 0x20);
  x[1] = _mm256_permute2x128_si256(pp[1], pp[5], 0x20);
  x[2] = _mm256_permute2x128_si256(pp[2], pp[6], 0x20);
  x[3] = _mm256_permute2x128_si256(pp[3], pp[7], 0x20);
  x[4] = x[2];
  x[5] = x[3];
  x[6] = _mm256_permute2x128_si256(pp[0], pp[4], 0x31);
  x[7] = _mm256_permute2x128_si256(pp[1], pp[5], 0x31);
}

static INLINE void pack_8x1_pixels(const uint16_t *src, __m256i *x) {
  __m256i pp[8];
  __m256i s0;
  s0 = _mm256_loadu_si256((const __m256i *)src);
  pack_pixels(&s0, pp);
  x[0] = _mm256_permute2x128_si256(pp[0], pp[2], 0x30);
  x[1] = _mm256_permute2x128_si256(pp[1], pp[3], 0x30);
  x[2] = _mm256_permute2x128_si256(pp[2], pp[0], 0x30);
  x[3] = _mm256_permute2x128_si256(pp[3], pp[1], 0x30);
}

static INLINE void pack_8x2_pixels(const uint16_t *src, ptrdiff_t stride,
                                   __m256i *x) {
  __m256i s0, s1;
  s0 = _mm256_loadu_si256((const __m256i *)src);
  s1 = _mm256_loadu_si256((const __m256i *)(src + stride));
  pack_16_pixels(&s0, &s1, x);
}

static INLINE void pack_8x2_pixels_6t(const uint16_t *src, ptrdiff_t stride,
                                      __m256i *x) {
  const __m256i s0 = _mm256_loadu_si256((const __m256i *)src);
  const __m256i s1 = _mm256_loadu_si256((const __m256i *)(src + stride));
  // a0 ... a7 b0 ... b7
  const __m256i r0 = _mm256_permute2x128_si256(s0, s1, 0x20);
  // a8 ... a15 b8 ... b15
  const __m256i r1 = _mm256_permute2x128_si256(s0, s1, 0x31);
  // a0... a7 b0... b7
  x[0] = r0;
  // a2 ... a9 b2 ... b9
  x[1] = _mm256_alignr_epi8(r1, r0, 4);
  // a4 ... a11 b4 ... b11
  x[2] = _mm256_alignr_epi8(r1, r0, 8);

  // a1 ... a8 b1 ... b8
  x[3] = _mm256_alignr_epi8(r1, r0, 2);
  // a3 ... a10 b3 ... b10
  x[4] = _mm256_alignr_epi8(r1, r0, 6);
  // a5 ... a12 b5 ... b12
  x[5] = _mm256_alignr_epi8(r1, r0, 10);
}

static INLINE void pack_16x1_pixels_8t(const uint16_t *src, __m256i *x) {
  // Even pixels
  x[0] = _mm256_loadu_si256((const __m256i *)(src + 0));
  x[1] = _mm256_loadu_si256((const __m256i *)(src + 2));
  x[2] = _mm256_loadu_si256((const __m256i *)(src + 4));
  x[3] = _mm256_loadu_si256((const __m256i *)(src + 6));
  // Odd pixels
  x[4] = _mm256_loadu_si256((const __m256i *)(src + 1));
  x[5] = _mm256_loadu_si256((const __m256i *)(src + 3));
  x[6] = _mm256_loadu_si256((const __m256i *)(src + 5));
  x[7] = _mm256_loadu_si256((const __m256i *)(src + 7));
}

static INLINE void pack_16x1_pixels_6t(const uint16_t *src, __m256i *x) {
  // Even pixels
  x[0] = _mm256_loadu_si256((const __m256i *)(src + 0));
  x[1] = _mm256_loadu_si256((const __m256i *)(src + 2));
  x[2] = _mm256_loadu_si256((const __m256i *)(src + 4));
  // Odd pixels
  x[3] = _mm256_loadu_si256((const __m256i *)(src + 1));
  x[4] = _mm256_loadu_si256((const __m256i *)(src + 3));
  x[5] = _mm256_loadu_si256((const __m256i *)(src + 5));
}

static INLINE void pack_16x1_pixels_4t(const uint16_t *src, __m256i *x) {
  // Even pixels
  x[0] = _mm256_loadu_si256((const __m256i *)(src + 0));
  x[1] = _mm256_loadu_si256((const __m256i *)(src + 2));
  // Odd pixels
  x[2] = _mm256_loadu_si256((const __m256i *)(src + 1));
  x[3] = _mm256_loadu_si256((const __m256i *)(src + 3));
}

// Note:
//  Shared by horizontal and vertical filtering
static INLINE void pack_filters(const int16_t *filter, __m256i *f /*f[4]*/) {
  const __m128i h = _mm_loadu_si128((const __m128i *)filter);
  const __m256i hh = _mm256_insertf128_si256(_mm256_castsi128_si256(h), h, 1);
  const __m256i p0 = _mm256_set1_epi32(0x03020100);
  const __m256i p1 = _mm256_set1_epi32(0x07060504);
  const __m256i p2 = _mm256_set1_epi32(0x0b0a0908);
  const __m256i p3 = _mm256_set1_epi32(0x0f0e0d0c);
  f[0] = _mm256_shuffle_epi8(hh, p0);
  f[1] = _mm256_shuffle_epi8(hh, p1);
  f[2] = _mm256_shuffle_epi8(hh, p2);
  f[3] = _mm256_shuffle_epi8(hh, p3);
}

static INLINE void pack_filters_8t(const int16_t *filter, __m256i *f /*f[4]*/) {
  const __m128i coeff_8 = _mm_loadu_si128((const __m128i *)filter);
  const __m256i coeff = _mm256_broadcastsi128_si256(coeff_8);
  f[0] = _mm256_shuffle_epi32(coeff, 0x00);
  f[1] = _mm256_shuffle_epi32(coeff, 0x55);
  f[2] = _mm256_shuffle_epi32(coeff, 0xaa);
  f[3] = _mm256_shuffle_epi32(coeff, 0xff);
}

static INLINE void pack_filters_6t(const int16_t *filter, __m256i *f /*f[4]*/) {
  const __m128i coeff_8 = _mm_loadu_si128((__m128i *)(filter + 1));
  const __m256i coeff = _mm256_broadcastsi128_si256(coeff_8);
  // coeffs 1 2 1 2 1 2 1 2
  f[0] = _mm256_shuffle_epi32(coeff, 0x00);
  // coeffs 3 4 3 4 3 4 3 4
  f[1] = _mm256_shuffle_epi32(coeff, 0x55);
  // coeffs 5 6 5 6 5 6 5 6
  f[2] = _mm256_shuffle_epi32(coeff, 0xaa);
}

static INLINE void pack_filters_4tap(const int16_t *filter,
                                     __m256i *f /*f[4]*/) {
  const __m128i h = _mm_loadu_si128((const __m128i *)filter);
  const __m256i coeff = _mm256_broadcastsi128_si256(h);

  // coeffs 2 3 2 3 2 3 2 3
  f[0] = _mm256_shuffle_epi32(coeff, 0x55);
  // coeffs 4 5 4 5 4 5 4 5
  f[1] = _mm256_shuffle_epi32(coeff, 0xaa);
}

static INLINE void filter_8x1_pixels(const __m256i *sig /*sig[4]*/,
                                     const __m256i *fil /*fil[4]*/,
                                     __m256i *y) {
  __m256i a, a0, a1;

  a0 = _mm256_madd_epi16(fil[0], sig[0]);
  a1 = _mm256_madd_epi16(fil[3], sig[3]);
  a = _mm256_add_epi32(a0, a1);

  a0 = _mm256_madd_epi16(fil[1], sig[1]);
  a1 = _mm256_madd_epi16(fil[2], sig[2]);

  {
    const __m256i min = _mm256_min_epi32(a0, a1);
    a = _mm256_add_epi32(a, min);
  }
  {
    const __m256i max = _mm256_max_epi32(a0, a1);
    a = _mm256_add_epi32(a, max);
  }
  {
    const __m256i rounding = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));
    a = _mm256_add_epi32(a, rounding);
    *y = _mm256_srai_epi32(a, CONV8_ROUNDING_BITS);
  }
}

static INLINE void filter_8x1_pixels_8t(const __m256i *sig /*sig[4]*/,
                                        const __m256i *filter /*filter[4]*/,
                                        __m256i *y, const __m256i rounding) {
  __m256i a = convolve(sig, filter);
  a = _mm256_add_epi32(a, rounding);
  *y = _mm256_srai_epi32(a, CONV8_ROUNDING_BITS);
}

static INLINE void filter_8x1_pixels_6t(const __m256i *sig /*sig[3]*/,
                                        const __m256i *filter /*filter[3]*/,
                                        __m256i *y, const __m256i rounding) {
  __m256i a = convolve_6tap(sig, filter);
  a = _mm256_add_epi32(a, rounding);
  *y = _mm256_srai_epi32(a, CONV8_ROUNDING_BITS);
}

static INLINE void filter_8x1_pixels_4t(const __m256i *sig /*sig[2]*/,
                                        const __m256i *filter /*filter[2]*/,
                                        __m256i *y, const __m256i rounding) {
  __m256i a = convolve_4tap(sig, filter);
  a = _mm256_add_epi32(a, rounding);
  *y = _mm256_srai_epi32(a, CONV8_ROUNDING_BITS);
}

static INLINE void store_8x1_pixels(const __m256i *y, const __m256i *mask,
                                    uint16_t *dst) {
  const __m128i a0 = _mm256_castsi256_si128(*y);
  const __m128i a1 = _mm256_extractf128_si256(*y, 1);
  __m128i res = _mm_packus_epi32(a0, a1);
  res = _mm_min_epi16(res, _mm256_castsi256_si128(*mask));
  _mm_storeu_si128((__m128i *)dst, res);
}

static INLINE void store_8x2_pixels(const __m256i *y0, const __m256i *y1,
                                    const __m256i *mask, uint16_t *dst,
                                    ptrdiff_t pitch) {
  __m256i a = _mm256_packus_epi32(*y0, *y1);
  a = _mm256_min_epi16(a, *mask);
  _mm_storeu_si128((__m128i *)dst, _mm256_castsi256_si128(a));
  _mm_storeu_si128((__m128i *)(dst + pitch), _mm256_extractf128_si256(a, 1));
}

static INLINE void unpack_and_store_8x2_pixels_6t(const __m256i *y0,
                                                  const __m256i *y1,
                                                  const __m256i *mask,
                                                  uint16_t *dst,
                                                  ptrdiff_t pitch) {
  const __m256i a = _mm256_packus_epi32(*y0, *y0);
  const __m256i b = _mm256_packus_epi32(*y1, *y1);
  __m256i res = _mm256_unpacklo_epi16(a, b);
  res = _mm256_min_epi16(res, *mask);
  _mm_storeu_si128((__m128i *)dst, _mm256_castsi256_si128(res));
  _mm_storeu_si128((__m128i *)(dst + pitch), _mm256_extractf128_si256(res, 1));
}

static INLINE void store_16x1_pixels(const __m256i y0, const __m256i y1,
                                     const __m256i mask, uint16_t *dst) {
  __m256i a = _mm256_packus_epi32(y0, y1);
  a = _mm256_min_epi16(a, mask);
  _mm256_storeu_si256((__m256i *)dst, a);
}

DECLARE_ALIGNED(32, static const uint8_t, even_odd_shuffle_16b[32]) = {
  0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15,
  0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15
};

static INLINE void unpack_and_store_16x1_pixels(const __m256i y0,
                                                const __m256i y1,
                                                const __m256i mask,
                                                const __m256i interleave_mask,
                                                uint16_t *dst) {
  __m256i res = _mm256_packus_epi32(y0, y1);
  res = _mm256_shuffle_epi8(res, interleave_mask);
  res = _mm256_min_epi16(res, mask);
  _mm256_storeu_si256((__m256i *)dst, res);
}

static void avm_highbd_filter_block1d8_h6_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  __m256i signal[6], res0, res1;
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);
  const __m256i round = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));

  __m256i ff[3];
  pack_filters_6t(filter, ff);

  src_ptr -= 2;
  do {
    pack_8x2_pixels_6t(src_ptr, src_pitch, signal);
    // even pixels
    filter_8x1_pixels_6t(signal, ff, &res0, round);
    // odd pixels
    filter_8x1_pixels_6t(&signal[3], ff, &res1, round);
    unpack_and_store_8x2_pixels_6t(&res0, &res1, &max, dst_ptr, dst_pitch);
    height -= 2;
    src_ptr += src_pitch << 1;
    dst_ptr += dst_pitch << 1;
  } while (height > 1);

  if (height > 0) {
    pack_8x1_pixels(src_ptr, signal);
    filter_8x1_pixels_6t(signal, ff, &res0, round);
    store_8x1_pixels(&res0, &max, dst_ptr);
  }
}

static void avm_highbd_filter_block1d8_h8_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  // Invoke 6-tap specialized horizontal convolve function
  const bool is_filter_6tap = ((filter[0] | filter[7]) == 0);
  if (is_filter_6tap) {
    avm_highbd_filter_block1d8_h6_avx2(src_ptr, src_pitch, dst_ptr, dst_pitch,
                                       height, filter, bd);
    return;
  }

  __m256i signal[8], res0, res1;
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);

  __m256i ff[4];
  pack_filters(filter, ff);

  src_ptr -= 3;
  do {
    pack_8x2_pixels(src_ptr, src_pitch, signal);
    filter_8x1_pixels(signal, ff, &res0);
    filter_8x1_pixels(&signal[4], ff, &res1);
    store_8x2_pixels(&res0, &res1, &max, dst_ptr, dst_pitch);
    height -= 2;
    src_ptr += src_pitch << 1;
    dst_ptr += dst_pitch << 1;
  } while (height > 1);

  if (height > 0) {
    pack_8x1_pixels(src_ptr, signal);
    filter_8x1_pixels(signal, ff, &res0);
    store_8x1_pixels(&res0, &max, dst_ptr);
  }
}

static void avm_highbd_filter_block1d16_h6_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  __m256i signal[6], res0, res1, ff[3];
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);
  const __m256i round = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));
  const __m256i interleave_mask =
      _mm256_loadu_si256((const __m256i *)even_odd_shuffle_16b);

  pack_filters_6t(filter, ff);

  src_ptr -= 2;
  do {
    pack_16x1_pixels_6t(src_ptr, signal);
    // even pixels
    filter_8x1_pixels_6t(signal, ff, &res0, round);
    // odd pixels
    filter_8x1_pixels_6t(&signal[3], ff, &res1, round);
    unpack_and_store_16x1_pixels(res0, res1, max, interleave_mask, dst_ptr);
    height -= 1;
    src_ptr += src_pitch;
    dst_ptr += dst_pitch;
  } while (height > 0);
}

static void avm_highbd_filter_block1d16_h8_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  // Invoke 6-tap specialized horizontal convolve function
  const bool is_filter_6tap = ((filter[0] | filter[7]) == 0);
  if (is_filter_6tap) {
    avm_highbd_filter_block1d16_h6_avx2(src_ptr, src_pitch, dst_ptr, dst_pitch,
                                        height, filter, bd);
    return;
  }

  __m256i signal[8], res0, res1, ff[4];
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);
  const __m256i round = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));
  const __m256i interleave_mask =
      _mm256_loadu_si256((const __m256i *)even_odd_shuffle_16b);

  pack_filters_8t(filter, ff);

  src_ptr -= 3;
  do {
    pack_16x1_pixels_8t(src_ptr, signal);
    // even pixels
    filter_8x1_pixels_8t(signal, ff, &res0, round);
    // odd pixels
    filter_8x1_pixels_8t(&signal[4], ff, &res1, round);
    unpack_and_store_16x1_pixels(res0, res1, max, interleave_mask, dst_ptr);
    height -= 1;
    src_ptr += src_pitch;
    dst_ptr += dst_pitch;
  } while (height > 0);
}

static void avm_highbd_filter_block1d4_h4_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  const __m256i rounding = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));
  __m256i ff[2], s[2];
  uint32_t i;
  const __m256i clip_pixel =
      _mm256_set1_epi16(bd == 10 ? 1023 : (bd == 12 ? 4095 : 255));
  const __m256i zero = _mm256_setzero_si256();

  static const uint8_t shuffle_mask[32] = { 0, 1, 2, 3, 2, 3, 4, 5, 4, 5, 6,
                                            7, 6, 7, 8, 9, 0, 1, 2, 3, 2, 3,
                                            4, 5, 4, 5, 6, 7, 6, 7, 8, 9 };

  __m256i mask = _mm256_loadu_si256((__m256i *)shuffle_mask);
  __m256i ip_mask_f2f3 = _mm256_loadu_si256((__m256i *)ip_shuffle_f2f3);
  __m256i ip_mask_f4f5 = _mm256_loadu_si256((__m256i *)ip_shuffle_f4f5);

  pack_filters_4tap(filter, ff);
  src_ptr -= 3;
  for (i = 0; i <= (height - 2); i += 2) {
    __m256i row0 = _mm256_castsi128_si256(
        _mm_loadu_si128((__m128i *)&src_ptr[i * src_pitch + 2]));
    __m256i row1 = _mm256_castsi128_si256(
        _mm_loadu_si128((__m128i *)&src_ptr[(i + 1) * src_pitch + 2]));

    s[0] = _mm256_inserti128_si256(row0, _mm256_castsi256_si128(row1), 1);
    s[1] = _mm256_alignr_epi8(s[0], s[0], 4);

    s[0] = _mm256_shuffle_epi8(s[0], mask);
    s[1] = _mm256_shuffle_epi8(s[1], mask);

    __m256i res = convolve_4tap(s, ff);
    res =
        _mm256_srai_epi32(_mm256_add_epi32(res, rounding), CONV8_ROUNDING_BITS);

    res = _mm256_packs_epi32(res, res);
    res = _mm256_min_epi16(res, clip_pixel);
    res = _mm256_max_epi16(res, zero);

    _mm_storel_epi64((__m128i *)&dst_ptr[i * dst_pitch],
                     _mm256_castsi256_si128(res));
    _mm_storel_epi64((__m128i *)&dst_ptr[(i + 1) * dst_pitch],
                     _mm256_extracti128_si256(res, 1));
  }
  if (height % 2 != 0) {
    i = height - 1;
    const __m256i row0_0 = _mm256_castsi128_si256(
        _mm_loadu_si128((__m128i *)&src_ptr[i * src_pitch + 2]));
    const __m256i row0_1 = _mm256_castsi128_si256(
        _mm_loadu_si128((__m128i *)&src_ptr[i * src_pitch + 6]));

    const __m256i r0 =
        _mm256_inserti128_si256(row0_0, _mm256_castsi256_si128(row0_1), 1);

    s[0] = _mm256_shuffle_epi8(r0, ip_mask_f2f3);
    s[1] = _mm256_shuffle_epi8(r0, ip_mask_f4f5);

    __m256i res = convolve_4tap(s, ff);
    res =
        _mm256_srai_epi32(_mm256_add_epi32(res, rounding), CONV8_ROUNDING_BITS);

    res = _mm256_packs_epi32(res, res);
    res = _mm256_min_epi16(res, clip_pixel);
    res = _mm256_max_epi16(res, zero);

    _mm_storel_epi64((__m128i *)&dst_ptr[i * dst_pitch],
                     _mm256_castsi256_si128(res));
  }
}

static void avm_highbd_filter_block1d8_h4_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  const __m256i rounding = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));
  __m256i ff[2], s[2];
  uint32_t i = 0;
  const __m256i clip_pixel =
      _mm256_set1_epi16(bd == 10 ? 1023 : (bd == 12 ? 4095 : 255));
  const __m256i zero = _mm256_setzero_si256();

  static const uint8_t shuffle_mask[32] = { 0, 1, 8,  9,  2, 3, 10, 11,
                                            4, 5, 12, 13, 6, 7, 14, 15,
                                            0, 1, 8,  9,  2, 3, 10, 11,
                                            4, 5, 12, 13, 6, 7, 14, 15 };

  __m256i mask = _mm256_loadu_si256((__m256i *)shuffle_mask);
  __m256i ip_mask_f2f3 = _mm256_loadu_si256((__m256i *)ip_shuffle_f2f3);
  __m256i ip_mask_f4f5 = _mm256_loadu_si256((__m256i *)ip_shuffle_f4f5);

  pack_filters_4tap(filter, ff);
  src_ptr -= 3;

  /* Horizontal filter */

  for (i = 0; i <= (height - 2); i += 2) {
    const __m256i row0 =
        _mm256_loadu_si256((__m256i *)&src_ptr[i * src_pitch + 2]);
    __m256i row1 =
        _mm256_loadu_si256((__m256i *)&src_ptr[(i + 1) * src_pitch + 2]);

    const __m256i r0 =
        _mm256_inserti128_si256(row0, _mm256_castsi256_si128(row1), 1);
    const __m256i r1 = _mm256_permute2x128_si256(row0, row1, 0x31);

    // even pixels
    s[0] = r0;
    s[1] = _mm256_alignr_epi8(r1, r0, 4);

    __m256i res_even = convolve_4tap(s, ff);
    res_even = _mm256_srai_epi32(_mm256_add_epi32(res_even, rounding),
                                 CONV8_ROUNDING_BITS);

    // odd pixels
    s[0] = _mm256_alignr_epi8(r1, r0, 2);
    s[1] = _mm256_alignr_epi8(r1, r0, 6);

    __m256i res_odd = convolve_4tap(s, ff);
    res_odd = _mm256_srai_epi32(_mm256_add_epi32(res_odd, rounding),
                                CONV8_ROUNDING_BITS);

    __m256i res = _mm256_packs_epi32(res_even, res_odd);
    res = _mm256_shuffle_epi8(res, mask);

    res = _mm256_min_epi16(res, clip_pixel);
    res = _mm256_max_epi16(res, zero);

    _mm_storeu_si128((__m128i *)&dst_ptr[i * dst_pitch],
                     _mm256_castsi256_si128(res));
    _mm_storeu_si128((__m128i *)&dst_ptr[i * dst_pitch + dst_pitch],
                     _mm256_extracti128_si256(res, 1));
  }

  if (height % 2 != 0) {
    i = height - 1;
    const __m256i row0_0 =
        _mm256_loadu_si256((__m256i *)&src_ptr[i * src_pitch + 2]);
    const __m256i row0_1 =
        _mm256_loadu_si256((__m256i *)&src_ptr[i * src_pitch + 6]);

    const __m256i r0 =
        _mm256_inserti128_si256(row0_0, _mm256_castsi256_si128(row0_1), 1);

    s[0] = _mm256_shuffle_epi8(r0, ip_mask_f2f3);
    s[1] = _mm256_shuffle_epi8(r0, ip_mask_f4f5);

    __m256i res = convolve_4tap(s, ff);
    res =
        _mm256_srai_epi32(_mm256_add_epi32(res, rounding), CONV8_ROUNDING_BITS);

    res = _mm256_packs_epi32(res, res);
    res = _mm256_min_epi16(res, clip_pixel);
    res = _mm256_max_epi16(res, zero);

    _mm_storel_epi64((__m128i *)&dst_ptr[i * dst_pitch],
                     _mm256_castsi256_si128(res));
    _mm_storel_epi64((__m128i *)&dst_ptr[i * dst_pitch + 4],
                     _mm256_extracti128_si256(res, 1));
  }
}

static void avm_highbd_filter_block1d16_h4_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  __m256i signal[4], res0, res1, ff[2];
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);
  const __m256i round = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));
  const __m256i interleave_mask =
      _mm256_loadu_si256((const __m256i *)even_odd_shuffle_16b);

  pack_filters_4tap(filter, ff);

  src_ptr -= 1;
  do {
    pack_16x1_pixels_4t(src_ptr, signal);
    // even pixels
    filter_8x1_pixels_4t(signal, ff, &res0, round);
    // odd pixels
    filter_8x1_pixels_4t(&signal[2], ff, &res1, round);
    unpack_and_store_16x1_pixels(res0, res1, max, interleave_mask, dst_ptr);
    height -= 1;
    src_ptr += src_pitch;
    dst_ptr += dst_pitch;
  } while (height > 0);
}

// -----------------------------------------------------------------------------
// 2-tap horizontal filtering

static INLINE void pack_2t_filter(const int16_t *filter, __m256i *f) {
  const __m128i h = _mm_loadu_si128((const __m128i *)filter);
  const __m256i hh = _mm256_insertf128_si256(_mm256_castsi128_si256(h), h, 1);
  const __m256i p = _mm256_set1_epi32(0x09080706);
  f[0] = _mm256_shuffle_epi8(hh, p);
}

// can be used by pack_8x2_2t_pixels() and pack_16x1_2t_pixels()
// the difference is s0/s1 specifies first and second rows or,
// first 16 samples and 8-sample shifted 16 samples
static INLINE void pack_16_2t_pixels(const __m256i *s0, const __m256i *s1,
                                     __m256i *sig) {
  const __m256i idx = _mm256_loadu_si256((const __m256i *)signal_index);
  const __m256i sf2 = _mm256_loadu_si256((const __m256i *)signal_pattern_2);
  __m256i x0 = _mm256_shuffle_epi8(*s0, sf2);
  __m256i x1 = _mm256_shuffle_epi8(*s1, sf2);
  __m256i r0 = _mm256_permutevar8x32_epi32(*s0, idx);
  __m256i r1 = _mm256_permutevar8x32_epi32(*s1, idx);
  r0 = _mm256_shuffle_epi8(r0, sf2);
  r1 = _mm256_shuffle_epi8(r1, sf2);
  sig[0] = _mm256_permute2x128_si256(x0, x1, 0x20);
  sig[1] = _mm256_permute2x128_si256(r0, r1, 0x20);
}

static INLINE void pack_8x2_2t_pixels(const uint16_t *src,
                                      const ptrdiff_t pitch, __m256i *sig) {
  const __m256i r0 = _mm256_loadu_si256((const __m256i *)src);
  const __m256i r1 = _mm256_loadu_si256((const __m256i *)(src + pitch));
  pack_16_2t_pixels(&r0, &r1, sig);
}

static INLINE void pack_16x1_2t_pixels(const uint16_t *src,
                                       __m256i *sig /*sig[2]*/) {
  const __m256i r0 = _mm256_loadu_si256((const __m256i *)src);
  const __m256i r1 = _mm256_loadu_si256((const __m256i *)(src + 8));
  pack_16_2t_pixels(&r0, &r1, sig);
}

static INLINE void pack_8x1_2t_pixels(const uint16_t *src,
                                      __m256i *sig /*sig[2]*/) {
  const __m256i idx = _mm256_loadu_si256((const __m256i *)signal_index);
  const __m256i sf2 = _mm256_loadu_si256((const __m256i *)signal_pattern_2);
  __m256i r0 = _mm256_loadu_si256((const __m256i *)src);
  __m256i x0 = _mm256_shuffle_epi8(r0, sf2);
  r0 = _mm256_permutevar8x32_epi32(r0, idx);
  r0 = _mm256_shuffle_epi8(r0, sf2);
  sig[0] = _mm256_permute2x128_si256(x0, r0, 0x20);
}

// can be used by filter_8x2_2t_pixels() and filter_16x1_2t_pixels()
static INLINE void filter_16_2t_pixels(const __m256i *sig, const __m256i *f,
                                       __m256i *y0, __m256i *y1) {
  const __m256i rounding = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));
  __m256i x0 = _mm256_madd_epi16(sig[0], *f);
  __m256i x1 = _mm256_madd_epi16(sig[1], *f);
  x0 = _mm256_add_epi32(x0, rounding);
  x1 = _mm256_add_epi32(x1, rounding);
  *y0 = _mm256_srai_epi32(x0, CONV8_ROUNDING_BITS);
  *y1 = _mm256_srai_epi32(x1, CONV8_ROUNDING_BITS);
}

static INLINE void filter_8x1_2t_pixels(const __m256i *sig, const __m256i *f,
                                        __m256i *y0) {
  const __m256i rounding = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));
  __m256i x0 = _mm256_madd_epi16(sig[0], *f);
  x0 = _mm256_add_epi32(x0, rounding);
  *y0 = _mm256_srai_epi32(x0, CONV8_ROUNDING_BITS);
}

static void avm_highbd_filter_block1d8_h2_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  __m256i signal[2], res0, res1;
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);

  __m256i ff;
  pack_2t_filter(filter, &ff);

  src_ptr -= 3;
  do {
    pack_8x2_2t_pixels(src_ptr, src_pitch, signal);
    filter_16_2t_pixels(signal, &ff, &res0, &res1);
    store_8x2_pixels(&res0, &res1, &max, dst_ptr, dst_pitch);
    height -= 2;
    src_ptr += src_pitch << 1;
    dst_ptr += dst_pitch << 1;
  } while (height > 1);

  if (height > 0) {
    pack_8x1_2t_pixels(src_ptr, signal);
    filter_8x1_2t_pixels(signal, &ff, &res0);
    store_8x1_pixels(&res0, &max, dst_ptr);
  }
}

static void avm_highbd_filter_block1d16_h2_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  __m256i signal[2], res0, res1;
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);

  __m256i ff;
  pack_2t_filter(filter, &ff);

  src_ptr -= 3;
  do {
    pack_16x1_2t_pixels(src_ptr, signal);
    filter_16_2t_pixels(signal, &ff, &res0, &res1);
    store_16x1_pixels(res0, res1, max, dst_ptr);
    height -= 1;
    src_ptr += src_pitch;
    dst_ptr += dst_pitch;
  } while (height > 0);
}

// -----------------------------------------------------------------------------
// Vertical Filtering

static void pack_8x9_init(const uint16_t *src, ptrdiff_t pitch, __m256i *sig) {
  __m256i s0 = _mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)src));
  __m256i s1 =
      _mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)(src + pitch)));
  __m256i s2 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 2 * pitch)));
  __m256i s3 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 3 * pitch)));
  __m256i s4 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 4 * pitch)));
  __m256i s5 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 5 * pitch)));
  __m256i s6 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 6 * pitch)));

  s0 = _mm256_inserti128_si256(s0, _mm256_castsi256_si128(s1), 1);
  s1 = _mm256_inserti128_si256(s1, _mm256_castsi256_si128(s2), 1);
  s2 = _mm256_inserti128_si256(s2, _mm256_castsi256_si128(s3), 1);
  s3 = _mm256_inserti128_si256(s3, _mm256_castsi256_si128(s4), 1);
  s4 = _mm256_inserti128_si256(s4, _mm256_castsi256_si128(s5), 1);
  s5 = _mm256_inserti128_si256(s5, _mm256_castsi256_si128(s6), 1);

  sig[0] = _mm256_unpacklo_epi16(s0, s1);
  sig[4] = _mm256_unpackhi_epi16(s0, s1);
  sig[1] = _mm256_unpacklo_epi16(s2, s3);
  sig[5] = _mm256_unpackhi_epi16(s2, s3);
  sig[2] = _mm256_unpacklo_epi16(s4, s5);
  sig[6] = _mm256_unpackhi_epi16(s4, s5);
  sig[8] = s6;
}

static INLINE void pack_8x7_init(const uint16_t *src, ptrdiff_t pitch,
                                 __m256i *sig) {
  __m256i s0 = _mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)src));
  __m256i s1 =
      _mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)(src + pitch)));
  __m256i s2 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 2 * pitch)));
  __m256i s3 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 3 * pitch)));
  __m256i s4 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 4 * pitch)));

  s0 = _mm256_inserti128_si256(s0, _mm256_castsi256_si128(s1), 1);
  s1 = _mm256_inserti128_si256(s1, _mm256_castsi256_si128(s2), 1);
  s2 = _mm256_inserti128_si256(s2, _mm256_castsi256_si128(s3), 1);
  s3 = _mm256_inserti128_si256(s3, _mm256_castsi256_si128(s4), 1);

  sig[0] = _mm256_unpacklo_epi16(s0, s1);
  sig[3] = _mm256_unpackhi_epi16(s0, s1);
  sig[1] = _mm256_unpacklo_epi16(s2, s3);
  sig[4] = _mm256_unpackhi_epi16(s2, s3);
  sig[6] = s4;
}

static INLINE void pack_8x9_pixels(const uint16_t *src, ptrdiff_t pitch,
                                   __m256i *sig) {
  // base + 7th row
  __m256i s0 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 7 * pitch)));
  // base + 8th row
  __m256i s1 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 8 * pitch)));
  __m256i s2 = _mm256_inserti128_si256(sig[8], _mm256_castsi256_si128(s0), 1);
  __m256i s3 = _mm256_inserti128_si256(s0, _mm256_castsi256_si128(s1), 1);
  sig[3] = _mm256_unpacklo_epi16(s2, s3);
  sig[7] = _mm256_unpackhi_epi16(s2, s3);
  sig[8] = s1;
}

static INLINE void pack_8x7_pixels(const uint16_t *src, ptrdiff_t pitch,
                                   __m256i *sig) {
  // base + 6th row
  const __m256i s0 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 6 * pitch)));
  // base + 7th row
  const __m256i s1 = _mm256_castsi128_si256(
      _mm_loadu_si128((const __m128i *)(src + 7 * pitch)));
  const __m256i s2 =
      _mm256_inserti128_si256(sig[6], _mm256_castsi256_si128(s0), 1);
  const __m256i s3 = _mm256_inserti128_si256(s0, _mm256_castsi256_si128(s1), 1);
  sig[2] = _mm256_unpacklo_epi16(s2, s3);
  sig[5] = _mm256_unpackhi_epi16(s2, s3);
  sig[6] = s1;
}

static INLINE void filter_8x9_pixels(const __m256i *sig, const __m256i *f,
                                     __m256i *y0, __m256i *y1) {
  filter_8x1_pixels(sig, f, y0);
  filter_8x1_pixels(&sig[4], f, y1);
}

static INLINE void filter_8x7_pixels(const __m256i *sig, const __m256i *f,
                                     __m256i *y0, __m256i *y1,
                                     const __m256i rounding) {
  filter_8x1_pixels_6t(sig, f, y0, rounding);
  filter_8x1_pixels_6t(&sig[3], f, y1, rounding);
}

static INLINE void update_pixels(__m256i *sig) {
  int i;
  for (i = 0; i < 3; ++i) {
    sig[i] = sig[i + 1];
    sig[i + 4] = sig[i + 5];
  }
}

static INLINE void update_pixels_6t(__m256i *sig) {
  for (int i = 0; i < 2; ++i) {
    sig[i] = sig[i + 1];
    sig[i + 3] = sig[i + 4];
  }
}

static void avm_highbd_filter_block1d8_v6_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  __m256i signal[9], res0, res1;
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);
  const __m256i round = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));

  __m256i ff[3];
  pack_filters_6t(filter, ff);

  pack_8x7_init(src_ptr + src_pitch, src_pitch, signal);

  do {
    pack_8x7_pixels(src_ptr, src_pitch, signal);

    filter_8x7_pixels(signal, ff, &res0, &res1, round);
    store_8x2_pixels(&res0, &res1, &max, dst_ptr, dst_pitch);
    update_pixels_6t(signal);

    src_ptr += src_pitch << 1;
    dst_ptr += dst_pitch << 1;
    height -= 2;
  } while (height > 0);
}

static void avm_highbd_filter_block1d8_v8_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  // Invoke 6-tap specialized vertical convolve function
  const bool is_filter_6tap = ((filter[0] | filter[7]) == 0);
  if (is_filter_6tap) {
    avm_highbd_filter_block1d8_v6_avx2(src_ptr, src_pitch, dst_ptr, dst_pitch,
                                       height, filter, bd);
    return;
  }

  __m256i signal[9], res0, res1;
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);

  __m256i ff[4];
  pack_filters(filter, ff);

  pack_8x9_init(src_ptr, src_pitch, signal);

  do {
    pack_8x9_pixels(src_ptr, src_pitch, signal);

    filter_8x9_pixels(signal, ff, &res0, &res1);
    store_8x2_pixels(&res0, &res1, &max, dst_ptr, dst_pitch);
    update_pixels(signal);

    src_ptr += src_pitch << 1;
    dst_ptr += dst_pitch << 1;
    height -= 2;
  } while (height > 0);
}

static void pack_16x9_init(const uint16_t *src, ptrdiff_t pitch, __m256i *sig) {
  __m256i u0, u1, u2, u3;
  // load 0-6 rows
  const __m256i s0 = _mm256_loadu_si256((const __m256i *)src);
  const __m256i s1 = _mm256_loadu_si256((const __m256i *)(src + pitch));
  const __m256i s2 = _mm256_loadu_si256((const __m256i *)(src + 2 * pitch));
  const __m256i s3 = _mm256_loadu_si256((const __m256i *)(src + 3 * pitch));
  const __m256i s4 = _mm256_loadu_si256((const __m256i *)(src + 4 * pitch));
  const __m256i s5 = _mm256_loadu_si256((const __m256i *)(src + 5 * pitch));
  const __m256i s6 = _mm256_loadu_si256((const __m256i *)(src + 6 * pitch));

  u0 = _mm256_permute2x128_si256(s0, s1, 0x20);  // 0, 1 low
  u1 = _mm256_permute2x128_si256(s0, s1, 0x31);  // 0, 1 high

  u2 = _mm256_permute2x128_si256(s1, s2, 0x20);  // 1, 2 low
  u3 = _mm256_permute2x128_si256(s1, s2, 0x31);  // 1, 2 high

  sig[0] = _mm256_unpacklo_epi16(u0, u2);
  sig[4] = _mm256_unpackhi_epi16(u0, u2);

  sig[8] = _mm256_unpacklo_epi16(u1, u3);
  sig[12] = _mm256_unpackhi_epi16(u1, u3);

  u0 = _mm256_permute2x128_si256(s2, s3, 0x20);
  u1 = _mm256_permute2x128_si256(s2, s3, 0x31);

  u2 = _mm256_permute2x128_si256(s3, s4, 0x20);
  u3 = _mm256_permute2x128_si256(s3, s4, 0x31);

  sig[1] = _mm256_unpacklo_epi16(u0, u2);
  sig[5] = _mm256_unpackhi_epi16(u0, u2);

  sig[9] = _mm256_unpacklo_epi16(u1, u3);
  sig[13] = _mm256_unpackhi_epi16(u1, u3);

  u0 = _mm256_permute2x128_si256(s4, s5, 0x20);
  u1 = _mm256_permute2x128_si256(s4, s5, 0x31);

  u2 = _mm256_permute2x128_si256(s5, s6, 0x20);
  u3 = _mm256_permute2x128_si256(s5, s6, 0x31);

  sig[2] = _mm256_unpacklo_epi16(u0, u2);
  sig[6] = _mm256_unpackhi_epi16(u0, u2);

  sig[10] = _mm256_unpacklo_epi16(u1, u3);
  sig[14] = _mm256_unpackhi_epi16(u1, u3);

  sig[16] = s6;
}

static INLINE void pack_16x7_init(const uint16_t *src, ptrdiff_t pitch,
                                  __m256i *sig) {
  // load 0-5 rows
  const __m256i s0 = _mm256_loadu_si256((const __m256i *)src);
  const __m256i s1 = _mm256_loadu_si256((const __m256i *)(src + pitch));
  const __m256i s2 = _mm256_loadu_si256((const __m256i *)(src + 2 * pitch));
  const __m256i s3 = _mm256_loadu_si256((const __m256i *)(src + 3 * pitch));
  const __m256i s4 = _mm256_loadu_si256((const __m256i *)(src + 4 * pitch));

  // a0 b0 .. a3 b3 | a8 b8 .. a11 b11
  sig[0] = _mm256_unpacklo_epi16(s0, s1);
  // a3 b3 .. a7 b7 | a11 b11 .. a15 b15
  sig[6] = _mm256_unpackhi_epi16(s0, s1);

  // bc
  sig[3] = _mm256_unpacklo_epi16(s1, s2);
  sig[9] = _mm256_unpackhi_epi16(s1, s2);

  // cd
  sig[1] = _mm256_unpacklo_epi16(s2, s3);
  sig[7] = _mm256_unpackhi_epi16(s2, s3);

  // de
  sig[4] = _mm256_unpacklo_epi16(s3, s4);
  sig[10] = _mm256_unpackhi_epi16(s3, s4);

  sig[12] = s4;
}

static void pack_16x9_pixels(const uint16_t *src, ptrdiff_t pitch,
                             __m256i *sig) {
  // base + 7th row
  const __m256i s7 = _mm256_loadu_si256((const __m256i *)(src + 7 * pitch));
  // base + 8th row
  const __m256i s8 = _mm256_loadu_si256((const __m256i *)(src + 8 * pitch));

  __m256i u0, u1, u2, u3;
  u0 = _mm256_permute2x128_si256(sig[16], s7, 0x20);
  u1 = _mm256_permute2x128_si256(sig[16], s7, 0x31);

  u2 = _mm256_permute2x128_si256(s7, s8, 0x20);
  u3 = _mm256_permute2x128_si256(s7, s8, 0x31);

  sig[3] = _mm256_unpacklo_epi16(u0, u2);
  sig[7] = _mm256_unpackhi_epi16(u0, u2);

  sig[11] = _mm256_unpacklo_epi16(u1, u3);
  sig[15] = _mm256_unpackhi_epi16(u1, u3);

  sig[16] = s8;
}

static INLINE void pack_16x7_pixels(const uint16_t *src, ptrdiff_t pitch,
                                    __m256i *sig) {
  // base + 5th row
  // f0 .. f15
  const __m256i s5 = _mm256_loadu_si256((const __m256i *)(src + 5 * pitch));
  // base + 6th row
  // g0 .. g15
  const __m256i s6 = _mm256_loadu_si256((const __m256i *)(src + 6 * pitch));

  // ef
  sig[2] = _mm256_unpacklo_epi16(sig[12], s5);
  sig[8] = _mm256_unpackhi_epi16(sig[12], s5);

  // fg
  sig[5] = _mm256_unpacklo_epi16(s5, s6);
  sig[11] = _mm256_unpackhi_epi16(s5, s6);

  sig[12] = s6;
}

static INLINE void filter_16x9_pixels(const __m256i *sig, const __m256i *f,
                                      __m256i *y0, __m256i *y1) {
  __m256i res[4];
  int i;
  for (i = 0; i < 4; ++i) {
    filter_8x1_pixels(&sig[i << 2], f, &res[i]);
  }

  {
    const __m256i l0l1 = _mm256_packus_epi32(res[0], res[1]);
    const __m256i h0h1 = _mm256_packus_epi32(res[2], res[3]);
    *y0 = _mm256_permute2x128_si256(l0l1, h0h1, 0x20);
    *y1 = _mm256_permute2x128_si256(l0l1, h0h1, 0x31);
  }
}

static INLINE void filter_16x7_pixels(const __m256i *sig, const __m256i *f,
                                      __m256i *y0, __m256i *y1,
                                      const __m256i rounding) {
  __m256i res[4];
  for (int i = 0; i < 4; ++i) {
    filter_8x1_pixels_6t(&sig[i * 3], f, &res[i], rounding);
  }
  *y0 = _mm256_packus_epi32(res[0], res[2]);
  *y1 = _mm256_packus_epi32(res[1], res[3]);
}

static INLINE void store_16x2_pixels(const __m256i y0, const __m256i y1,
                                     const __m256i mask, uint16_t *dst,
                                     ptrdiff_t pitch) {
  __m256i p = _mm256_min_epi16(y0, mask);
  _mm256_storeu_si256((__m256i *)dst, p);
  p = _mm256_min_epi16(y1, mask);
  _mm256_storeu_si256((__m256i *)(dst + pitch), p);
}

static void update_16x9_pixels(__m256i *sig) {
  update_pixels(&sig[0]);
  update_pixels(&sig[8]);
}

static INLINE void update_16x7_pixels(__m256i *sig) {
  update_pixels_6t(&sig[0]);
  update_pixels_6t(&sig[6]);
}

static void avm_highbd_filter_block1d16_v6_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  __m256i signal[13], res0, res1;
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);
  const __m256i round = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));

  __m256i ff[3];
  pack_filters_6t(filter, ff);
  src_ptr += src_pitch;
  pack_16x7_init(src_ptr, src_pitch, signal);

  do {
    pack_16x7_pixels(src_ptr, src_pitch, signal);
    filter_16x7_pixels(signal, ff, &res0, &res1, round);
    store_16x2_pixels(res0, res1, max, dst_ptr, dst_pitch);
    update_16x7_pixels(signal);

    src_ptr += src_pitch << 1;
    dst_ptr += dst_pitch << 1;
    height -= 2;
  } while (height > 0);
}

static void avm_highbd_filter_block1d16_v8_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  // Invoke 6-tap specialized vertical convolve function
  const bool is_filter_6tap = ((filter[0] | filter[7]) == 0);
  if (is_filter_6tap) {
    avm_highbd_filter_block1d16_v6_avx2(src_ptr, src_pitch, dst_ptr, dst_pitch,
                                        height, filter, bd);
    return;
  }

  __m256i signal[17], res0, res1;
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);

  __m256i ff[4];
  pack_filters(filter, ff);

  pack_16x9_init(src_ptr, src_pitch, signal);

  do {
    pack_16x9_pixels(src_ptr, src_pitch, signal);
    filter_16x9_pixels(signal, ff, &res0, &res1);
    store_16x2_pixels(res0, res1, max, dst_ptr, dst_pitch);
    update_16x9_pixels(signal);

    src_ptr += src_pitch << 1;
    dst_ptr += dst_pitch << 1;
    height -= 2;
  } while (height > 0);
}

static void avm_highbd_filter_block1d4_v4_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  const int bits = FILTER_BITS;

  const __m128i round_shift_bits = _mm_cvtsi32_si128(bits);
  const __m256i round_const_bits = _mm256_set1_epi32((1 << bits) >> 1);
  const __m256i clip_pixel =
      _mm256_set1_epi32(bd == 10 ? 1023 : (bd == 12 ? 4095 : 255));
  const __m256i zero = _mm256_setzero_si256();
  uint32_t i;
  __m256i s[2], ff[2];

  pack_filters_4tap(filter, ff);

  const uint16_t *data = src_ptr;
  /* Vertical filter */
  {
    __m128i s2 = _mm_loadl_epi64((__m128i *)(data + 2 * src_pitch));
    __m128i s3 = _mm_loadl_epi64((__m128i *)(data + 3 * src_pitch));

    __m256i s23 = _mm256_inserti128_si256(_mm256_castsi128_si256(s2), s3, 1);

    __m128i s4 = _mm_loadl_epi64((__m128i *)(data + 4 * src_pitch));

    __m256i s34 = _mm256_inserti128_si256(_mm256_castsi128_si256(s3), s4, 1);

    s[0] = _mm256_unpacklo_epi16(s23, s34);

    for (i = 0; i < height; i += 2) {
      data = &src_ptr[i * src_pitch];

      __m128i s5 = _mm_loadl_epi64((__m128i *)(data + 5 * src_pitch));
      __m128i s6 = _mm_loadl_epi64((__m128i *)(data + 6 * src_pitch));

      __m256i s45 = _mm256_inserti128_si256(_mm256_castsi128_si256(s4), s5, 1);
      __m256i s56 = _mm256_inserti128_si256(_mm256_castsi128_si256(s5), s6, 1);

      s[1] = _mm256_unpacklo_epi16(s45, s56);

      const __m256i res_a = convolve_4tap(s, ff);

      __m256i res_a_round = _mm256_sra_epi32(
          _mm256_add_epi32(res_a, round_const_bits), round_shift_bits);

      __m256i res_16bit = _mm256_min_epi32(res_a_round, clip_pixel);
      res_16bit = _mm256_max_epi32(res_16bit, zero);
      res_16bit = _mm256_packs_epi32(res_16bit, res_16bit);

      _mm_storel_epi64((__m128i *)&dst_ptr[i * dst_pitch],
                       _mm256_castsi256_si128(res_16bit));
      _mm_storel_epi64((__m128i *)&dst_ptr[i * dst_pitch + dst_pitch],
                       _mm256_extracti128_si256(res_16bit, 1));

      s[0] = s[1];
      s4 = s6;
    }
  }
}

static void avm_highbd_filter_block1d8_v4_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  const int bits = FILTER_BITS;

  const __m128i round_shift_bits = _mm_cvtsi32_si128(bits);
  const __m256i round_const_bits = _mm256_set1_epi32((1 << bits) >> 1);
  const __m256i clip_pixel =
      _mm256_set1_epi16(bd == 10 ? 1023 : (bd == 12 ? 4095 : 255));
  const __m256i zero = _mm256_setzero_si256();
  __m256i s[4], ff[2];
  uint32_t i;
  pack_filters_4tap(filter, ff);

  const uint16_t *data = src_ptr;
  /* Vertical filter */
  {
    __m128i s2 = _mm_loadu_si128((__m128i *)(data + 2 * src_pitch));
    __m128i s3 = _mm_loadu_si128((__m128i *)(data + 3 * src_pitch));

    __m256i s23 = _mm256_inserti128_si256(_mm256_castsi128_si256(s2), s3, 1);

    __m128i s4 = _mm_loadu_si128((__m128i *)(data + 4 * src_pitch));

    __m256i s34 = _mm256_inserti128_si256(_mm256_castsi128_si256(s3), s4, 1);

    s[0] = _mm256_unpacklo_epi16(s23, s34);
    s[2] = _mm256_unpackhi_epi16(s23, s34);

    for (i = 0; i < height; i += 2) {
      data = &src_ptr[i * src_pitch];

      __m128i s5 = _mm_loadu_si128((__m128i *)(data + 5 * src_pitch));
      __m128i s6 = _mm_loadu_si128((__m128i *)(data + 6 * src_pitch));

      __m256i s45 = _mm256_inserti128_si256(_mm256_castsi128_si256(s4), s5, 1);
      __m256i s56 = _mm256_inserti128_si256(_mm256_castsi128_si256(s5), s6, 1);

      s[1] = _mm256_unpacklo_epi16(s45, s56);
      s[3] = _mm256_unpackhi_epi16(s45, s56);

      const __m256i res_a = convolve_4tap(s, ff);

      __m256i res_a_round = _mm256_sra_epi32(
          _mm256_add_epi32(res_a, round_const_bits), round_shift_bits);

      const __m256i res_b = convolve_4tap(s + 2, ff);
      __m256i res_b_round = _mm256_sra_epi32(
          _mm256_add_epi32(res_b, round_const_bits), round_shift_bits);

      __m256i res_16bit = _mm256_packs_epi32(res_a_round, res_b_round);
      res_16bit = _mm256_min_epi16(res_16bit, clip_pixel);
      res_16bit = _mm256_max_epi16(res_16bit, zero);

      _mm_storeu_si128((__m128i *)&dst_ptr[i * dst_pitch],
                       _mm256_castsi256_si128(res_16bit));
      _mm_storeu_si128((__m128i *)&dst_ptr[i * dst_pitch + dst_pitch],
                       _mm256_extracti128_si256(res_16bit, 1));

      s[0] = s[1];
      s[2] = s[3];
      s4 = s6;
    }
  }
}

static INLINE void pack_16x5_init(const uint16_t *src, ptrdiff_t pitch,
                                  __m256i *sig) {
  const __m256i s0 = _mm256_loadu_si256((const __m256i *)src);
  const __m256i s1 = _mm256_loadu_si256((const __m256i *)(src + pitch));
  const __m256i s2 = _mm256_loadu_si256((const __m256i *)(src + 2 * pitch));

  sig[0] = _mm256_unpacklo_epi16(s0, s1);
  sig[4] = _mm256_unpackhi_epi16(s0, s1);

  sig[2] = _mm256_unpacklo_epi16(s1, s2);
  sig[6] = _mm256_unpackhi_epi16(s1, s2);

  sig[8] = s2;
}

static INLINE void pack_16x5_pixels(const uint16_t *src, ptrdiff_t pitch,
                                    __m256i *sig) {
  const __m256i s3 = _mm256_loadu_si256((const __m256i *)(src + 3 * pitch));
  const __m256i s4 = _mm256_loadu_si256((const __m256i *)(src + 4 * pitch));

  sig[1] = _mm256_unpacklo_epi16(sig[8], s3);
  sig[5] = _mm256_unpackhi_epi16(sig[8], s3);

  sig[3] = _mm256_unpacklo_epi16(s3, s4);
  sig[7] = _mm256_unpackhi_epi16(s3, s4);

  sig[8] = s4;
}

static INLINE void filter_16x5_pixels(const __m256i *sig, const __m256i *f,
                                      __m256i *y0, __m256i *y1,
                                      const __m256i rounding) {
  __m256i res[4];
  for (int i = 0; i < 4; ++i) {
    filter_8x1_pixels_4t(&sig[i * 2], f, &res[i], rounding);
  }
  *y0 = _mm256_packus_epi32(res[0], res[2]);
  *y1 = _mm256_packus_epi32(res[1], res[3]);
}

static INLINE void update_16x5_pixels(__m256i *sig) {
  sig[0] = sig[1];
  sig[2] = sig[3];
  sig[4] = sig[5];
  sig[6] = sig[7];
}

static void avm_highbd_filter_block1d16_v4_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  __m256i signal[9], res0, res1, ff[2];
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);
  const __m256i round = _mm256_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));

  pack_filters_4tap(filter, ff);
  src_ptr += 2 * src_pitch;
  pack_16x5_init(src_ptr, src_pitch, signal);

  do {
    pack_16x5_pixels(src_ptr, src_pitch, signal);
    filter_16x5_pixels(signal, ff, &res0, &res1, round);
    store_16x2_pixels(res0, res1, max, dst_ptr, dst_pitch);
    update_16x5_pixels(signal);

    src_ptr += src_pitch << 1;
    dst_ptr += dst_pitch << 1;
    height -= 2;
  } while (height > 0);
}

// -----------------------------------------------------------------------------
// 2-tap vertical filtering

static void pack_16x2_init(const uint16_t *src, __m256i *sig) {
  sig[2] = _mm256_loadu_si256((const __m256i *)src);
}

static INLINE void pack_16x2_2t_pixels(const uint16_t *src, ptrdiff_t pitch,
                                       __m256i *sig) {
  // load the next row
  const __m256i u = _mm256_loadu_si256((const __m256i *)(src + pitch));
  sig[0] = _mm256_unpacklo_epi16(sig[2], u);
  sig[1] = _mm256_unpackhi_epi16(sig[2], u);
  sig[2] = u;
}

static INLINE void filter_16x2_2t_pixels(const __m256i *sig, const __m256i *f,
                                         __m256i *y0, __m256i *y1) {
  filter_16_2t_pixels(sig, f, y0, y1);
}

static void avm_highbd_filter_block1d16_v2_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  __m256i signal[3], res0, res1;
  const __m256i max = _mm256_set1_epi16((1 << bd) - 1);
  __m256i ff;

  pack_2t_filter(filter, &ff);
  pack_16x2_init(src_ptr, signal);

  do {
    pack_16x2_2t_pixels(src_ptr, src_pitch, signal);
    filter_16x2_2t_pixels(signal, &ff, &res0, &res1);
    store_16x1_pixels(res0, res1, max, dst_ptr);

    src_ptr += src_pitch;
    dst_ptr += dst_pitch;
    height -= 1;
  } while (height > 0);
}

static INLINE void pack_8x1_2t_filter(const int16_t *filter, __m128i *f) {
  const __m128i h = _mm_loadu_si128((const __m128i *)filter);
  const __m128i p = _mm_set1_epi32(0x09080706);
  f[0] = _mm_shuffle_epi8(h, p);
}

static void pack_8x2_init(const uint16_t *src, __m128i *sig) {
  sig[2] = _mm_loadu_si128((const __m128i *)src);
}

static INLINE void pack_8x2_2t_pixels_ver(const uint16_t *src, ptrdiff_t pitch,
                                          __m128i *sig) {
  // load the next row
  const __m128i u = _mm_loadu_si128((const __m128i *)(src + pitch));
  sig[0] = _mm_unpacklo_epi16(sig[2], u);
  sig[1] = _mm_unpackhi_epi16(sig[2], u);
  sig[2] = u;
}

static INLINE void filter_8_2t_pixels(const __m128i *sig, const __m128i *f,
                                      __m128i *y0, __m128i *y1) {
  const __m128i rounding = _mm_set1_epi32(1 << (CONV8_ROUNDING_BITS - 1));
  __m128i x0 = _mm_madd_epi16(sig[0], *f);
  __m128i x1 = _mm_madd_epi16(sig[1], *f);
  x0 = _mm_add_epi32(x0, rounding);
  x1 = _mm_add_epi32(x1, rounding);
  *y0 = _mm_srai_epi32(x0, CONV8_ROUNDING_BITS);
  *y1 = _mm_srai_epi32(x1, CONV8_ROUNDING_BITS);
}

static INLINE void store_8x1_2t_pixels_ver(const __m128i *y0, const __m128i *y1,
                                           const __m128i *mask, uint16_t *dst) {
  __m128i res = _mm_packus_epi32(*y0, *y1);
  res = _mm_min_epi16(res, *mask);
  _mm_storeu_si128((__m128i *)dst, res);
}

static void avm_highbd_filter_block1d8_v2_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_pitch, uint16_t *dst_ptr,
    ptrdiff_t dst_pitch, uint32_t height, const int16_t *filter, int bd) {
  __m128i signal[3], res0, res1;
  const __m128i max = _mm_set1_epi16((1 << bd) - 1);
  __m128i ff;

  pack_8x1_2t_filter(filter, &ff);
  pack_8x2_init(src_ptr, signal);

  do {
    pack_8x2_2t_pixels_ver(src_ptr, src_pitch, signal);
    filter_8_2t_pixels(signal, &ff, &res0, &res1);
    store_8x1_2t_pixels_ver(&res0, &res1, &max, dst_ptr);

    src_ptr += src_pitch;
    dst_ptr += dst_pitch;
    height -= 1;
  } while (height > 0);
}

void avm_highbd_filter_block1d4_h8_sse2(const uint16_t *, ptrdiff_t, uint16_t *,
                                        ptrdiff_t, uint32_t, const int16_t *,
                                        int);
void avm_highbd_filter_block1d4_h2_sse2(const uint16_t *, ptrdiff_t, uint16_t *,
                                        ptrdiff_t, uint32_t, const int16_t *,
                                        int);
void avm_highbd_filter_block1d4_v8_sse2(const uint16_t *, ptrdiff_t, uint16_t *,
                                        ptrdiff_t, uint32_t, const int16_t *,
                                        int);
void avm_highbd_filter_block1d4_v2_sse2(const uint16_t *, ptrdiff_t, uint16_t *,
                                        ptrdiff_t, uint32_t, const int16_t *,
                                        int);
#define avm_highbd_filter_block1d4_h8_avx2 avm_highbd_filter_block1d4_h8_sse2
#define avm_highbd_filter_block1d4_h2_avx2 avm_highbd_filter_block1d4_h2_sse2
#define avm_highbd_filter_block1d4_v8_avx2 avm_highbd_filter_block1d4_v8_sse2
#define avm_highbd_filter_block1d4_v2_avx2 avm_highbd_filter_block1d4_v2_sse2

HIGH_FUN_CONV_1D(horiz, x_step_q4, filter_x, h, src, , avx2);
HIGH_FUN_CONV_1D(vert, y_step_q4, filter_y, v, src - src_stride * 3, , avx2);

#undef HIGHBD_FUNC
