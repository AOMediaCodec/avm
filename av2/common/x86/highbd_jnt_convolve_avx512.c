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
#include "config/avm_dsp_rtcd.h"

#include "avm_dsp/avm_dsp_common.h"
#include "avm_dsp/x86/convolve_avx512.h"
#include "av2/common/convolve.h"
#include "av2/common/x86/highbd_jnt_convolve.h"

static INLINE __m512i highbd_cwp_do_average_avx512(
    const __m512i data, const __m512i f, const __m512i *weights,
    const __m512i *fused_c, const __m128i fused_shift,
    const __m512i clip_pixel_to_bd) {
  // madd_epi16 requires signed 16-bit lanes. D - 32768 maps unsigned D to a
  // signed lane. Hence the fused equation becomes
  // clip((w0*(D-32768) + (w1*2^b)*s + fused_c) >> (b+4)).
  // See highbd_cwp_madd_c() for fused_c.
  const __m512i bias = _mm512_set1_epi16((short)0x8000);
  const __m512i d_signed = _mm512_xor_si512(data, bias);
  const __m512i lo_pairs = _mm512_unpacklo_epi16(d_signed, f);
  const __m512i hi_pairs = _mm512_unpackhi_epi16(d_signed, f);
  const __m512i lo = _mm512_sra_epi32(
      _mm512_add_epi32(_mm512_madd_epi16(lo_pairs, *weights), *fused_c),
      fused_shift);
  const __m512i hi = _mm512_sra_epi32(
      _mm512_add_epi32(_mm512_madd_epi16(hi_pairs, *weights), *fused_c),
      fused_shift);
  return _mm512_min_epu16(_mm512_packus_epi32(lo, hi), clip_pixel_to_bd);
}

static INLINE __m512i highbd_cwp_copy_load_w32(const uint16_t *restrict base,
                                               int stride, int i, int j) {
  return _mm512_loadu_si512((const __m512i *)&base[i * stride + j]);
}

static INLINE void highbd_cwp_copy_store_w32(uint16_t *restrict base,
                                             int stride, int i, int j,
                                             const __m512i v) {
  _mm512_storeu_si512((__m512i *)&base[i * stride + j], v);
}

static INLINE __m512i highbd_cwp_copy_load_w16(const uint16_t *restrict base,
                                               int stride, int i, int j) {
  return _mm512_inserti64x4(
      _mm512_castsi256_si512(
          _mm256_loadu_si256((const __m256i *)&base[(i + 0) * stride + j])),
      _mm256_loadu_si256((const __m256i *)&base[(i + 1) * stride + j]), 1);
}

static INLINE void highbd_cwp_copy_store_w16(uint16_t *restrict base,
                                             int stride, int i, int j,
                                             const __m512i v) {
  _mm256_storeu_si256((__m256i *)&base[(i + 0) * stride + j],
                      _mm512_castsi512_si256(v));
  _mm256_storeu_si256((__m256i *)&base[(i + 1) * stride + j],
                      _mm512_extracti64x4_epi64(v, 1));
}

static INLINE __m512i highbd_cwp_copy_load_w8(const uint16_t *restrict base,
                                              int stride, int i, int j) {
  __m512i v = _mm512_castsi128_si512(
      _mm_loadu_si128((const __m128i *)&base[(i + 0) * stride + j]));
  v = _mm512_inserti32x4(
      v, _mm_loadu_si128((const __m128i *)&base[(i + 1) * stride + j]), 1);
  v = _mm512_inserti32x4(
      v, _mm_loadu_si128((const __m128i *)&base[(i + 2) * stride + j]), 2);
  return _mm512_inserti32x4(
      v, _mm_loadu_si128((const __m128i *)&base[(i + 3) * stride + j]), 3);
}

static INLINE void highbd_cwp_copy_store_w8(uint16_t *restrict base, int stride,
                                            int i, int j, const __m512i v) {
  _mm_storeu_si128((__m128i *)&base[(i + 0) * stride + j],
                   _mm512_castsi512_si128(v));
  _mm_storeu_si128((__m128i *)&base[(i + 1) * stride + j],
                   _mm512_extracti32x4_epi32(v, 1));
  _mm_storeu_si128((__m128i *)&base[(i + 2) * stride + j],
                   _mm512_extracti32x4_epi32(v, 2));
  _mm_storeu_si128((__m128i *)&base[(i + 3) * stride + j],
                   _mm512_extracti32x4_epi32(v, 3));
}

typedef __m512i (*HighbdCwpCopyLoadFn)(const uint16_t *restrict base,
                                       int stride, int i, int j);
typedef void (*HighbdCwpCopyStoreFn)(uint16_t *restrict base, int stride, int i,
                                     int j, const __m512i v);

static AVM_FORCE_INLINE void highbd_cwp_convolve_2d_copy_avx512_rows(
    const uint16_t *restrict src, int src_stride, uint16_t *restrict dst0,
    int dst_stride0, int w, int h, ConvolveParams *conv_params, int bd,
    int row_step, int col_step, HighbdCwpCopyLoadFn load,
    HighbdCwpCopyStoreFn store) {
  assert(h % row_step == 0);
  uint16_t *restrict dst = conv_params->dst;
  const int dst_stride = conv_params->dst_stride;
  const HighbdCwpConsts sc = highbd_cwp_consts(conv_params, bd);

  if (!conv_params->do_average) {
    const __m128i left_shift = _mm_cvtsi32_si128(sc.bits);
    const __m512i offset = _mm512_set1_epi16(sc.offset);
    for (int i = 0; i < h; i += row_step) {
      for (int j = 0; j < w; j += col_step) {
        const __m512i src_v = load(src, src_stride, i, j);
        const __m512i res =
            _mm512_adds_epu16(_mm512_sll_epi16(src_v, left_shift), offset);
        store(dst, dst_stride, i, j, res);
      }
    }
    return;
  }

  const int w0 = conv_params->fwd_offset;
  const __m128i fused_shift = _mm_cvtsi32_si128(sc.fused_shift);
  const __m512i weights = _mm512_set1_epi32(highbd_cwp_madd_weight_pair(
      w0, conv_params->bck_offset * (1 << sc.bits)));
  const __m512i fused_c = _mm512_set1_epi32(highbd_cwp_madd_c(&sc, w0));
  const __m512i clip = _mm512_set1_epi16(sc.clip_max);
  for (int i = 0; i < h; i += row_step) {
    for (int j = 0; j < w; j += col_step) {
      const __m512i src_v = load(src, src_stride, i, j);
      const __m512i data = load(dst, dst_stride, i, j);
      const __m512i res = highbd_cwp_do_average_avx512(
          data, src_v, &weights, &fused_c, fused_shift, clip);
      store(dst0, dst_stride0, i, j, res);
    }
  }
}

static AVM_NOINLINE void highbd_cwp_convolve_2d_copy_avx512_w32(
    const uint16_t *restrict src, int src_stride, uint16_t *restrict dst0,
    int dst_stride0, int w, int h, ConvolveParams *conv_params, int bd) {
  highbd_cwp_convolve_2d_copy_avx512_rows(
      src, src_stride, dst0, dst_stride0, w, h, conv_params, bd, 1, 32,
      highbd_cwp_copy_load_w32, highbd_cwp_copy_store_w32);
}

static INLINE void highbd_cwp_convolve_2d_copy_avx512_w16(
    const uint16_t *restrict src, int src_stride, uint16_t *restrict dst0,
    int dst_stride0, int w, int h, ConvolveParams *conv_params, int bd) {
  highbd_cwp_convolve_2d_copy_avx512_rows(
      src, src_stride, dst0, dst_stride0, w, h, conv_params, bd, 2, 16,
      highbd_cwp_copy_load_w16, highbd_cwp_copy_store_w16);
}

static INLINE void highbd_cwp_convolve_2d_copy_avx512_w8(
    const uint16_t *restrict src, int src_stride, uint16_t *restrict dst0,
    int dst_stride0, int w, int h, ConvolveParams *conv_params, int bd) {
  highbd_cwp_convolve_2d_copy_avx512_rows(
      src, src_stride, dst0, dst_stride0, w, h, conv_params, bd, 4, 8,
      highbd_cwp_copy_load_w8, highbd_cwp_copy_store_w8);
}

static INLINE __m256i highbd_cwp_copy_load_w4(const uint16_t *restrict base,
                                              int stride, int i, int j) {
  const __m128i r01 = _mm_unpacklo_epi64(
      _mm_loadl_epi64((const __m128i *)&base[(i + 0) * stride + j]),
      _mm_loadl_epi64((const __m128i *)&base[(i + 1) * stride + j]));
  const __m128i r23 = _mm_unpacklo_epi64(
      _mm_loadl_epi64((const __m128i *)&base[(i + 2) * stride + j]),
      _mm_loadl_epi64((const __m128i *)&base[(i + 3) * stride + j]));
  return _mm256_inserti128_si256(_mm256_castsi128_si256(r01), r23, 1);
}

static INLINE void highbd_cwp_copy_store_w4(uint16_t *restrict base, int stride,
                                            int i, int j, const __m256i v) {
  const __m128i r01 = _mm256_castsi256_si128(v);
  const __m128i r23 = _mm256_extracti128_si256(v, 1);
  _mm_storel_epi64((__m128i *)&base[(i + 0) * stride + j], r01);
  _mm_storel_epi64((__m128i *)&base[(i + 1) * stride + j],
                   _mm_srli_si128(r01, 8));
  _mm_storel_epi64((__m128i *)&base[(i + 2) * stride + j], r23);
  _mm_storel_epi64((__m128i *)&base[(i + 3) * stride + j],
                   _mm_srli_si128(r23, 8));
}

static INLINE void highbd_cwp_convolve_2d_copy_avx512_w4(
    const uint16_t *restrict src, int src_stride, uint16_t *restrict dst0,
    int dst_stride0, int w, int h, ConvolveParams *conv_params, int bd) {
  uint16_t *restrict dst = conv_params->dst;
  const int dst_stride = conv_params->dst_stride;
  const HighbdCwpConsts sc = highbd_cwp_consts(conv_params, bd);
  assert(h % 4 == 0);

  if (!conv_params->do_average) {
    const __m128i left_shift = _mm_cvtsi32_si128(sc.bits);
    const __m256i offset = _mm256_set1_epi16(sc.offset);
    for (int i = 0; i < h; i += 4) {
      for (int j = 0; j < w; j += 4) {
        const __m256i src_v = highbd_cwp_copy_load_w4(src, src_stride, i, j);
        const __m256i res =
            _mm256_adds_epu16(_mm256_sll_epi16(src_v, left_shift), offset);
        highbd_cwp_copy_store_w4(dst, dst_stride, i, j, res);
      }
    }
    return;
  }

  const int w0 = conv_params->fwd_offset;
  const __m256i weights = _mm256_set1_epi32(highbd_cwp_madd_weight_pair(
      w0, conv_params->bck_offset * (1 << sc.bits)));
  const __m256i fused_c = _mm256_set1_epi32(highbd_cwp_madd_c(&sc, w0));
  const __m256i clip = _mm256_set1_epi16(sc.clip_max);
  const __m128i fused_shift = _mm_cvtsi32_si128(sc.fused_shift);
  for (int i = 0; i < h; i += 4) {
    for (int j = 0; j < w; j += 4) {
      const __m256i src_v = highbd_cwp_copy_load_w4(src, src_stride, i, j);
      const __m256i data = highbd_cwp_copy_load_w4(dst, dst_stride, i, j);
      const __m256i res = highbd_cwp_do_average(data, src_v, &weights, &fused_c,
                                                fused_shift, clip);
      highbd_cwp_copy_store_w4(dst0, dst_stride0, i, j, res);
    }
  }
}

/* The 32-wide path is noinline to avoid op-cache misses. */
void av2_highbd_cwp_convolve_2d_copy_avx512(const uint16_t *src, int src_stride,
                                            uint16_t *dst0, int dst_stride0,
                                            int w, int h,
                                            ConvolveParams *conv_params,
                                            int bd) {
  if (w % 32 == 0) {
    highbd_cwp_convolve_2d_copy_avx512_w32(src, src_stride, dst0, dst_stride0,
                                           w, h, conv_params, bd);
  } else if (w % 16 == 0) {
    highbd_cwp_convolve_2d_copy_avx512_w16(src, src_stride, dst0, dst_stride0,
                                           w, h, conv_params, bd);
  } else if (w % 8 == 0) {
    highbd_cwp_convolve_2d_copy_avx512_w8(src, src_stride, dst0, dst_stride0, w,
                                          h, conv_params, bd);
  } else {
    highbd_cwp_convolve_2d_copy_avx512_w4(src, src_stride, dst0, dst_stride0, w,
                                          h, conv_params, bd);
  }
}

HIGHBD_CWP_DEFINE_X_SETUP(512, HighbdCwpXConstsAvx512,
                          highbd_cwp_x_setup_avx512)

static AVM_FORCE_INLINE __m512i highbd_cwp_x_pack_filter_result_avx512(
    const __m512i a, const __m512i b, const int do_average) {
  return do_average ? _mm512_packs_epi32(a, b) : _mm512_packus_epi32(a, b);
}

static AVM_FORCE_INLINE __m512i highbd_cwp_x_filter_loadonly_avx512(
    const uint16_t *p, int column_offset, const __m512i *coeffs,
    const HighbdCwpXConstsAvx512 *k) {
  __m512i s[4];
  s[0] = _mm512_loadu_si512((const __m512i *)(p + column_offset));
  s[1] = _mm512_loadu_si512((const __m512i *)(p + column_offset + 2));
  s[2] = _mm512_loadu_si512((const __m512i *)(p + column_offset + 4));
  s[3] = _mm512_loadu_si512((const __m512i *)(p + column_offset + 6));
  return _mm512_sra_epi32(
      _mm512_add_epi32(convolve_avx512(s, coeffs), k->round_const),
      k->round_shift);
}

static AVM_FORCE_INLINE void highbd_cwp_x_loadonly_avx512(
    const uint16_t *src_ptr, int src_stride, const CONV_BUF_TYPE *dst,
    int dst_stride, uint16_t *out_ptr, int out_stride, int w, int h,
    const __m512i *coeffs_x, const HighbdCwpXConstsAvx512 *k, int do_average) {
  assert(w >= 32);
  for (int i = 0; i < h; ++i) {
    for (int jc = 0; jc < w; jc += 32) {
      const int j = (jc + 32 <= w) ? jc : (w - 32);
      const uint16_t *const p = &src_ptr[i * src_stride + j];

      const __m512i res_even =
          highbd_cwp_x_filter_loadonly_avx512(p, 0, coeffs_x, k);
      const __m512i res_odd =
          highbd_cwp_x_filter_loadonly_avx512(p, 1, coeffs_x, k);

      const __m512i lo = _mm512_unpacklo_epi32(res_even, res_odd);
      const __m512i hi = _mm512_unpackhi_epi32(res_even, res_odd);
      __m512i res = highbd_cwp_x_pack_filter_result_avx512(lo, hi, do_average);
      if (do_average) {
        const __m512i data =
            _mm512_loadu_si512((const __m512i *)&dst[i * dst_stride + j]);
        res = highbd_cwp_do_average_avx512(data, res, &k->fused_weights,
                                           &k->fused_c, k->fused_shift,
                                           k->clip_pixel_to_bd);
      }
      _mm512_storeu_si512((__m512i *)&out_ptr[i * out_stride + j], res);
    }
  }
}

// Loads eight samples into each lane: four rows for n == 8, and both halves
// of two rows for n == 16.
static INLINE __m512i highbd_cwp_x_load_rows_avx512(const uint16_t *p,
                                                    int stride, const int n) {
  assert(n == 8 || n == 16);
  return (n == 8) ? highbd_cwp_copy_load_w8(p, stride, 0, 0)
                  : highbd_cwp_copy_load_w16(p, stride, 0, 0);
}

DECLARE_ALIGNED(16, static const uint8_t,
                highbd_cwp_x_pairs_a[16]) = { 0, 1, 2, 3, 2, 3, 4, 5,
                                              4, 5, 6, 7, 6, 7, 8, 9 };
DECLARE_ALIGNED(16, static const uint8_t,
                highbd_cwp_x_pairs_b[16]) = { 4, 5, 6,  7,  6,  7,  8,  9,
                                              8, 9, 10, 11, 10, 11, 12, 13 };

static INLINE __m512i highbd_cwp_x_filter_tile_avx512(
    const __m512i lo, const __m512i hi, const __m512i shuf_a,
    const __m512i shuf_b, const __m512i *coeffs,
    const HighbdCwpXConstsAvx512 *k) {
  __m512i s[4];
  s[0] = _mm512_shuffle_epi8(lo, shuf_a);
  s[1] = _mm512_shuffle_epi8(lo, shuf_b);
  s[2] = _mm512_shuffle_epi8(hi, shuf_a);
  s[3] = _mm512_shuffle_epi8(hi, shuf_b);
  const __m512i res = convolve_avx512(s, coeffs);
  return _mm512_sra_epi32(_mm512_add_epi32(res, k->round_const),
                          k->round_shift);
}

static AVM_FORCE_INLINE __m512i highbd_cwp_x_filter_rows_avx512(
    const uint16_t *p, int stride, const int n, const __m512i shuf_a,
    const __m512i shuf_b, const __m512i *coeffs,
    const HighbdCwpXConstsAvx512 *k, int do_average) {
  const __m512i v0 = highbd_cwp_x_load_rows_avx512(p, stride, n);
  const __m512i v1 = highbd_cwp_x_load_rows_avx512(p + 4, stride, n);
  const __m512i v2 = highbd_cwp_x_load_rows_avx512(p + 8, stride, n);
  const __m512i filter_0 =
      highbd_cwp_x_filter_tile_avx512(v0, v1, shuf_a, shuf_b, coeffs, k);
  const __m512i filter_1 =
      highbd_cwp_x_filter_tile_avx512(v1, v2, shuf_a, shuf_b, coeffs, k);
  return highbd_cwp_x_pack_filter_result_avx512(filter_0, filter_1, do_average);
}

static INLINE void highbd_cwp_x_store_rows_avx512(uint16_t *base, int stride,
                                                  const __m512i v,
                                                  const int n) {
  assert(n == 8 || n == 16);
  if (n == 8) {
    highbd_cwp_copy_store_w8(base, stride, 0, 0, v);
  } else {
    highbd_cwp_copy_store_w16(base, stride, 0, 0, v);
  }
}

static AVM_FORCE_INLINE void highbd_cwp_x_w8_w16(
    const uint16_t *src_ptr, int src_stride, const CONV_BUF_TYPE *dst,
    int dst_stride, uint16_t *out_ptr, int out_stride, const int w, int h,
    const __m512i *coeffs_x, const HighbdCwpXConstsAvx512 *k, int do_average) {
  assert(w == 8 || w == 16);
  // Each lane holds eight output pixels, so the second tile is always the
  // next four columns of the same lane.
  const int rows = (w == 8) ? 4 : 2;
  assert(h % rows == 0);

  const __m512i shuf_a = _mm512_broadcast_i32x4(
      _mm_load_si128((const __m128i *)highbd_cwp_x_pairs_a));
  const __m512i shuf_b = _mm512_broadcast_i32x4(
      _mm_load_si128((const __m128i *)highbd_cwp_x_pairs_b));

  for (int i = 0; i < h; i += rows) {
    const uint16_t *const p = &src_ptr[i * src_stride];
    __m512i res = highbd_cwp_x_filter_rows_avx512(
        p, src_stride, w, shuf_a, shuf_b, coeffs_x, k, do_average);
    if (do_average) {
      const __m512i data =
          highbd_cwp_x_load_rows_avx512(&dst[i * dst_stride], dst_stride, w);
      res = highbd_cwp_do_average_avx512(data, res, &k->fused_weights,
                                         &k->fused_c, k->fused_shift,
                                         k->clip_pixel_to_bd);
    }
    highbd_cwp_x_store_rows_avx512(&out_ptr[i * out_stride], out_stride, res,
                                   w);
  }
}

void av2_highbd_cwp_convolve_x_avx512(const uint16_t *src, int src_stride,
                                      uint16_t *dst0, int dst_stride0, int w,
                                      int h,
                                      const InterpFilterParams *filter_params_x,
                                      const int subpel_x_qn,
                                      ConvolveParams *conv_params, int bd) {
  if (w == 4) {
    // Width 4 has no AVX-512 kernel.
    av2_highbd_cwp_convolve_x_avx2(src, src_stride, dst0, dst_stride0, w, h,
                                   filter_params_x, subpel_x_qn, conv_params,
                                   bd);
    return;
  }
  assert(w == 8 || w == 16 || w >= 32);
  const CONV_BUF_TYPE *dst = conv_params->dst;
  const int dst_stride = conv_params->dst_stride;
  const int fo_horiz = filter_params_x->taps / 2 - 1;
  const uint16_t *const src_ptr = src - fo_horiz;
  const int do_average = conv_params->do_average;
  const HighbdCwpXConstsAvx512 k = highbd_cwp_x_setup_avx512(conv_params, bd);
  uint16_t *const out_ptr = do_average ? dst0 : conv_params->dst;
  const int out_stride = do_average ? dst_stride0 : dst_stride;

  __m512i coeffs_x[4];
  prepare_coeffs_avx512(filter_params_x, subpel_x_qn, coeffs_x);

  if (w == 8) {
    highbd_cwp_x_w8_w16(src_ptr, src_stride, dst, dst_stride, out_ptr,
                        out_stride, 8, h, coeffs_x, &k, do_average);
  } else if (w == 16) {
    highbd_cwp_x_w8_w16(src_ptr, src_stride, dst, dst_stride, out_ptr,
                        out_stride, 16, h, coeffs_x, &k, do_average);
  } else {
    highbd_cwp_x_loadonly_avx512(src_ptr, src_stride, dst, dst_stride, out_ptr,
                                 out_stride, w, h, coeffs_x, &k, do_average);
  }
}

static INLINE __m256i highbd_cwp_y_load_row_avx512(const uint16_t *p,
                                                   const int n) {
  return (n == 16)
             ? _mm256_loadu_si256((const __m256i *)p)
             : _mm256_zextsi128_si256(_mm_loadu_si128((const __m128i *)p));
}

static INLINE __m512i highbd_cwp_y_join_rows_avx512(const __m256i lo,
                                                    const __m256i hi) {
  return pack_rows256(lo, hi);
}

static INLINE __m512i highbd_cwp_y_load_dst_avx512(const CONV_BUF_TYPE *d,
                                                   int stride, const int n) {
  if (n == 16) return highbd_cwp_copy_load_w16(d, stride, 0, 0);
  return _mm512_inserti32x4(
      _mm512_zextsi128_si512(_mm_loadu_si128((const __m128i *)d)),
      _mm_loadu_si128((const __m128i *)(d + stride)), 2);
}

static INLINE void highbd_cwp_y_store_avx512(uint16_t *o, int stride,
                                             const __m512i v, const int n) {
  if (n == 16) {
    highbd_cwp_copy_store_w16(o, stride, 0, 0, v);
  } else {
    _mm_storeu_si128((__m128i *)o, _mm512_castsi512_si128(v));
    _mm_storeu_si128((__m128i *)(o + stride), _mm512_extracti32x4_epi32(v, 2));
  }
}

static AVM_FORCE_INLINE void highbd_cwp_y_strip_avx512(
    const uint16_t *src_ptr, int src_stride, const CONV_BUF_TYPE *dst,
    int dst_stride, uint16_t *out_ptr, int out_stride, const int n, int h,
    const __m512i *coeffs_y, const HighbdCwpXConstsAvx512 *k, int do_average,
    const int np) {
  assert(n == 8 || n == 16);
  assert(np >= 2 && np <= 4);
  __m512i s[8];
  __m256i row_prev = highbd_cwp_y_load_row_avx512(src_ptr, n);
  for (int t = 0; t < np - 1; ++t) {
    const __m256i a = row_prev;
    const __m256i b =
        highbd_cwp_y_load_row_avx512(src_ptr + (2 * t + 1) * src_stride, n);
    const __m256i c =
        highbd_cwp_y_load_row_avx512(src_ptr + (2 * t + 2) * src_stride, n);
    const __m512i ab = highbd_cwp_y_join_rows_avx512(a, b);
    const __m512i bc = highbd_cwp_y_join_rows_avx512(b, c);
    s[t] = _mm512_unpacklo_epi16(ab, bc);
    s[4 + t] = _mm512_unpackhi_epi16(ab, bc);
    row_prev = c;
  }
  s[np - 1] = s[3] = s[4 + np - 1] = s[7] = _mm512_setzero_si512();
  __m256i row_last = row_prev;

  for (int i = 0; i < h; i += 2) {
    const uint16_t *const data = &src_ptr[i * src_stride];
    const __m256i row_a =
        highbd_cwp_y_load_row_avx512(data + (2 * np - 1) * src_stride, n);
    const __m256i row_b =
        highbd_cwp_y_load_row_avx512(data + (2 * np) * src_stride, n);
    const __m512i s_ab = highbd_cwp_y_join_rows_avx512(row_last, row_a);
    const __m512i s_bc = highbd_cwp_y_join_rows_avx512(row_a, row_b);
    row_last = row_b;

    s[np - 1] = _mm512_unpacklo_epi16(s_ab, s_bc);
    __m512i res_a = (np == 4)   ? convolve_avx512(s, coeffs_y)
                    : (np == 3) ? convolve_6tap_avx512(s, coeffs_y)
                                : convolve_4tap_avx512(s, coeffs_y);
    res_a = _mm512_sra_epi32(_mm512_add_epi32(res_a, k->round_const),
                             k->round_shift);
    s[4 + np - 1] = _mm512_unpackhi_epi16(s_ab, s_bc);
    __m512i res_b = (np == 4)   ? convolve_avx512(s + 4, coeffs_y)
                    : (np == 3) ? convolve_6tap_avx512(s + 4, coeffs_y)
                                : convolve_4tap_avx512(s + 4, coeffs_y);
    res_b = _mm512_sra_epi32(_mm512_add_epi32(res_b, k->round_const),
                             k->round_shift);
    __m512i res =
        highbd_cwp_x_pack_filter_result_avx512(res_a, res_b, do_average);

    if (do_average) {
      const __m512i data_01 =
          highbd_cwp_y_load_dst_avx512(&dst[i * dst_stride], dst_stride, n);
      res = highbd_cwp_do_average_avx512(data_01, res, &k->fused_weights,
                                         &k->fused_c, k->fused_shift,
                                         k->clip_pixel_to_bd);
    }

    highbd_cwp_y_store_avx512(&out_ptr[i * out_stride], out_stride, res, n);

    for (int t = 0; t < np - 1; ++t) {
      s[t] = s[t + 1];
      s[4 + t] = s[4 + t + 1];
    }
  }
}

static AVM_FORCE_INLINE void highbd_cwp_y_block_avx512(
    const uint16_t *src_ptr, int src_stride, const CONV_BUF_TYPE *dst,
    int dst_stride, uint16_t *out_ptr, int out_stride, int w, int h,
    const __m512i *coeffs_y, const HighbdCwpXConstsAvx512 *k, int do_average,
    const int np) {
  if (w == 8) {
    highbd_cwp_y_strip_avx512(src_ptr, src_stride, dst, dst_stride, out_ptr,
                              out_stride, 8, h, coeffs_y, k, do_average, np);
    return;
  }
  assert(w >= 16);
  assert((w % 16) == 0);
  for (int j = 0; j < w; j += 16) {
    highbd_cwp_y_strip_avx512(src_ptr + j, src_stride, dst + j, dst_stride,
                              out_ptr + j, out_stride, 16, h, coeffs_y, k,
                              do_average, np);
  }
}

static AVM_NOINLINE void highbd_cwp_convolve_y_avx512(
    const uint16_t *src, int src_stride, uint16_t *dst0, int dst_stride0, int w,
    int h, const InterpFilterParams *filter_params_y, const int subpel_y_qn,
    ConvolveParams *conv_params, int bd) {
  assert(w == 8 || (w >= 16 && (w % 16) == 0));
  assert(h % 2 == 0);
  assert(filter_params_y->taps == SUBPEL_TAPS);
  const CONV_BUF_TYPE *dst = conv_params->dst;
  const int dst_stride = conv_params->dst_stride;
  const int fo_vert = filter_params_y->taps / 2 - 1;
  const uint16_t *const src_ptr = src - fo_vert * src_stride;
  const int do_average = conv_params->do_average;
  const HighbdCwpXConstsAvx512 k = highbd_cwp_x_setup_avx512(conv_params, bd);
  uint16_t *const out_ptr = do_average ? dst0 : conv_params->dst;
  const int out_stride = do_average ? dst_stride0 : dst_stride;

  const int16_t *const filter = av2_get_interp_filter_subpel_kernel(
      filter_params_y, subpel_y_qn & SUBPEL_MASK);
  __m512i coeffs_y[4];

#define CWP_Y_RUN_AVX512(prepare, np)                                        \
  do {                                                                       \
    prepare(filter_params_y, subpel_y_qn, coeffs_y);                         \
    highbd_cwp_y_block_avx512(src_ptr + (4 - (np)) * src_stride, src_stride, \
                              dst, dst_stride, out_ptr, out_stride, w, h,    \
                              coeffs_y, &k, do_average, (np));               \
  } while (0)

  if (filter_params_y->taps == SUBPEL_TAPS &&
      !(filter[0] | filter[1] | filter[6] | filter[7])) {
    CWP_Y_RUN_AVX512(prepare_coeffs_4t_avx512, 2);
  } else if (filter_params_y->taps == SUBPEL_TAPS && !(filter[0] | filter[7])) {
    CWP_Y_RUN_AVX512(prepare_coeffs_6t_avx512, 3);
  } else {
    CWP_Y_RUN_AVX512(prepare_coeffs_avx512, 4);
  }
#undef CWP_Y_RUN_AVX512
}

void av2_highbd_cwp_convolve_y_avx512(const uint16_t *src, int src_stride,
                                      uint16_t *dst0, int dst_stride0, int w,
                                      int h,
                                      const InterpFilterParams *filter_params_y,
                                      const int subpel_y_qn,
                                      ConvolveParams *conv_params, int bd) {
  // w == 4 has no AVX-512 kernel; one call site stops clang re-pushing args.
  (w == 4 ? av2_highbd_cwp_convolve_y_avx2 : highbd_cwp_convolve_y_avx512)(
      src, src_stride, dst0, dst_stride0, w, h, filter_params_y, subpel_y_qn,
      conv_params, bd);
}
