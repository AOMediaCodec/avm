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
#include <emmintrin.h>  // SSE2
#include <smmintrin.h>  /* SSE4.1 */
#include <immintrin.h>  /* AVX2 */

#include "config/av2_rtcd.h"

#include "avm/avm_integer.h"
#include "avm_dsp/x86/mem_sse2.h"
#include "av2/common/av2_common_int.h"
#include "av2/common/txb_common.h"
#include "av2/encoder/x86/encodetxb_avx2.h"
#include "avm_dsp/x86/synonyms.h"
#include "avm_dsp/x86/synonyms_avx2.h"

static INLINE void _yy256_fill_buffer(__m256i *buff, __m256i *end,
                                      __m256i zeros) {
  do {
    _mm256_storeu_si256(buff, zeros);
    buff++;
  } while (buff < end);
}

void av2_txb_init_levels_skip_avx2(const tran_low_t *const coeff,
                                   const int width, const int height,
                                   uint8_t *const levels) {
  const int stride = width + TX_PAD_LEFT;
  const __m256i y_zeros = _mm256_setzero_si256();
  const __m128i x_zeros = _mm_setzero_si128();
  uint8_t *lvl_top_buf = levels;
  uint8_t *lvl_top_buf_end =
      lvl_top_buf + sizeof(*levels) * (TX_PAD_TOP * stride);
  _yy256_fill_buffer((__m256i *)lvl_top_buf, (__m256i *)lvl_top_buf_end,
                     y_zeros);
  int i = 0;
  uint8_t *ls = levels;
  const tran_low_t *cf = coeff;
  ls += TX_PAD_TOP * stride;
  if (width == 4) {
    do {
      const __m256i c0 = yy_loadu_256(cf);
      const __m256i c1 = yy_loadu_256(cf + 8);
      const __m256i abs01 = _mm256_abs_epi16(_mm256_packs_epi32(c0, c1));
      const __m256i abs01_8 = _mm256_packs_epi16(y_zeros, abs01);
      const __m256i res_ = _mm256_shuffle_epi32(abs01_8, 0xd8);
      const __m256i res = _mm256_permute4x64_epi64(res_, 0xd8);
      yy_storeu_256(ls, res);
      ls += 32;
      cf += 16;
      i += 4;
    } while (i < height);
  } else if (width == 8) {
    do {
      const __m256i coeffA = yy_loadu_256(cf);
      const __m256i coeffB = yy_loadu_256(cf + 8);
      const __m256i coeffC = yy_loadu_256(cf + 16);
      const __m256i coeffD = yy_loadu_256(cf + 24);
      const __m256i coeffAB = _mm256_packs_epi32(coeffA, coeffB);
      const __m256i coeffCD = _mm256_packs_epi32(coeffC, coeffD);
      const __m256i absAB = _mm256_abs_epi16(coeffAB);
      const __m256i absCD = _mm256_abs_epi16(coeffCD);
      const __m256i absABCD = _mm256_packs_epi16(absAB, absCD);
      const __m256i res_ = _mm256_permute4x64_epi64(absABCD, 0xd8);
      const __m256i res = _mm256_shuffle_epi32(res_, 0xd8);
      const __m128i res0 = _mm256_castsi256_si128(res);
      const __m128i res1 = _mm256_extracti128_si256(res, 1);
      xx_storel_32(ls, x_zeros);
      xx_storel_64(ls + TX_PAD_LEFT, res0);
      xx_storel_32(ls + stride, x_zeros);
      xx_storel_64(ls + stride + TX_PAD_LEFT, _mm_srli_si128(res0, 8));
      xx_storel_32(ls + stride * 2, x_zeros);
      xx_storel_64(ls + stride * 2 + TX_PAD_LEFT, res1);
      xx_storel_32(ls + stride * 3, x_zeros);
      xx_storel_64(ls + stride * 3 + TX_PAD_LEFT, _mm_srli_si128(res1, 8));
      cf += 32;
      ls += stride << 2;
      i += 4;
    } while (i < height);
  } else if (width == 16) {
    do {
      const __m256i coeffA = yy_loadu_256(cf);
      const __m256i coeffB = yy_loadu_256(cf + 8);
      const __m256i coeffC = yy_loadu_256(cf + 16);
      const __m256i coeffD = yy_loadu_256(cf + 24);
      const __m256i coeffAB = _mm256_packs_epi32(coeffA, coeffB);
      const __m256i coeffCD = _mm256_packs_epi32(coeffC, coeffD);
      const __m256i absAB = _mm256_abs_epi16(coeffAB);
      const __m256i absCD = _mm256_abs_epi16(coeffCD);
      const __m256i absABCD = _mm256_packs_epi16(absAB, absCD);
      const __m256i res_ = _mm256_permute4x64_epi64(absABCD, 0xd8);
      const __m256i res = _mm256_shuffle_epi32(res_, 0xd8);
      xx_storel_32(ls, x_zeros);
      xx_storeu_128(ls + TX_PAD_LEFT, _mm256_castsi256_si128(res));
      xx_storel_32(ls + stride, x_zeros);
      xx_storeu_128(ls + stride + TX_PAD_LEFT,
                    _mm256_extracti128_si256(res, 1));
      cf += 32;
      ls += stride << 1;
      i += 2;
    } while (i < height);
  } else {
    do {
      const __m256i coeffA = yy_loadu_256(cf);
      const __m256i coeffB = yy_loadu_256(cf + 8);
      const __m256i coeffC = yy_loadu_256(cf + 16);
      const __m256i coeffD = yy_loadu_256(cf + 24);
      const __m256i coeffAB = _mm256_packs_epi32(coeffA, coeffB);
      const __m256i coeffCD = _mm256_packs_epi32(coeffC, coeffD);
      const __m256i absAB = _mm256_abs_epi16(coeffAB);
      const __m256i absCD = _mm256_abs_epi16(coeffCD);
      const __m256i absABCD = _mm256_packs_epi16(absAB, absCD);
      const __m256i res_ = _mm256_permute4x64_epi64(absABCD, 0xd8);
      const __m256i res = _mm256_shuffle_epi32(res_, 0xd8);
      xx_storel_32(ls, x_zeros);
      yy_storeu_256(ls + TX_PAD_LEFT, res);
      cf += 32;
      ls += stride;
      i += 1;
    } while (i < height);
  }
}

void av2_txb_init_levels_signs_avx2(const tran_low_t *const coeff,
                                    const int width, const int height,
                                    uint8_t *const levels,
                                    int8_t *const signs) {
  const int stride = width + TX_PAD_HOR;
  const __m256i y_zeros = _mm256_setzero_si256();
  const __m128i x_zeros = _mm_setzero_si128();
  const __m256i one16 = _mm256_set1_epi16(1);
  uint8_t *lvl_top_buf = levels;
  uint8_t *lvl_top_buf_end =
      lvl_top_buf + sizeof(*levels) * (TX_PAD_TOP * stride);
  _yy256_fill_buffer((__m256i *)lvl_top_buf, (__m256i *)lvl_top_buf_end,
                     y_zeros);
  int8_t *si_bot_buf =
      signs + stride * height + sizeof(*signs) * (TX_PAD_TOP * stride);
  int8_t *si_bot_buf_end =
      si_bot_buf + sizeof(*signs) * (TX_PAD_BOTTOM * stride);
  _yy256_fill_buffer((__m256i *)si_bot_buf, (__m256i *)si_bot_buf_end, y_zeros);

  const int32_t lvl_bot_len = sizeof(*levels) * (TX_PAD_BOTTOM * stride);
  uint8_t *lvl_bot_buf_end = levels + (height + TX_PAD_VER) * stride;
  uint8_t *lvl_bot_buf = lvl_bot_buf_end - ((lvl_bot_len + 31) & (~31));
  do {
    yy_storeu_256(lvl_bot_buf, y_zeros);
    lvl_bot_buf += 32;
  } while (lvl_bot_buf < lvl_bot_buf_end);

  int i = 0;
  uint8_t *ls = levels;
  int8_t *si = signs;
  const tran_low_t *cf = coeff;

  ls += TX_PAD_TOP * stride;
  si += TX_PAD_TOP * stride;

  if (width == 4) {
    do {
      const __m256i c0 = yy_loadu_256(cf);
      const __m256i c1 = yy_loadu_256(cf + 8);
      const __m256i c0c1 = _mm256_packs_epi32(c0, c1);
      const __m256i abs01 = _mm256_abs_epi16(c0c1);
      const __m256i abs01_8 = _mm256_packs_epi16(y_zeros, abs01);
      const __m256i sig01 = _mm256_sign_epi16(one16, c0c1);
      const __m256i sig01_8 = _mm256_packs_epi16(y_zeros, sig01);
      const __m256i res_ = _mm256_shuffle_epi32(abs01_8, 0xd8);
      const __m256i res = _mm256_permute4x64_epi64(res_, 0xd8);
      const __m256i res_sig_ = _mm256_shuffle_epi32(sig01_8, 0xd8);
      const __m256i res_sig = _mm256_permute4x64_epi64(res_sig_, 0xd8);
      yy_storeu_256(ls, res);
      yy_storeu_256(si, res_sig);
      ls += 32;
      si += 32;
      cf += 16;
      i += 4;
    } while (i < height);
  } else if (width == 8) {
    do {
      const __m256i coeffA = yy_loadu_256(cf);
      const __m256i coeffB = yy_loadu_256(cf + 8);
      const __m256i coeffC = yy_loadu_256(cf + 16);
      const __m256i coeffD = yy_loadu_256(cf + 24);
      const __m256i coeffAB = _mm256_packs_epi32(coeffA, coeffB);
      const __m256i coeffCD = _mm256_packs_epi32(coeffC, coeffD);
      const __m256i absAB = _mm256_abs_epi16(coeffAB);
      const __m256i absCD = _mm256_abs_epi16(coeffCD);
      const __m256i absABCD = _mm256_packs_epi16(absAB, absCD);
      const __m256i res_ = _mm256_permute4x64_epi64(absABCD, 0xd8);
      const __m256i res = _mm256_shuffle_epi32(res_, 0xd8);
      const __m128i res0 = _mm256_castsi256_si128(res);
      const __m128i res1 = _mm256_extracti128_si256(res, 1);
      const __m256i sigAB = _mm256_sign_epi16(one16, coeffAB);
      const __m256i sigCD = _mm256_sign_epi16(one16, coeffCD);
      const __m256i sigABCD = _mm256_packs_epi16(sigAB, sigCD);
      const __m256i sig_ = _mm256_permute4x64_epi64(sigABCD, 0xd8);
      const __m256i sig = _mm256_shuffle_epi32(sig_, 0xd8);
      const __m128i sig0 = _mm256_castsi256_si128(sig);
      const __m128i sig1 = _mm256_extracti128_si256(sig, 1);
      xx_storel_32(ls, x_zeros);
      xx_storel_64(ls + TX_PAD_LEFT, res0);
      xx_storel_32(ls + stride, x_zeros);
      xx_storel_64(ls + stride + TX_PAD_LEFT, _mm_srli_si128(res0, 8));
      xx_storel_32(ls + stride * 2, x_zeros);
      xx_storel_64(ls + stride * 2 + TX_PAD_LEFT, res1);
      xx_storel_32(ls + stride * 3, x_zeros);
      xx_storel_64(ls + stride * 3 + TX_PAD_LEFT, _mm_srli_si128(res1, 8));
      xx_storel_32(si, x_zeros);
      xx_storel_64(si + TX_PAD_LEFT, sig0);
      xx_storel_32(si + stride, x_zeros);
      xx_storel_64(si + stride + TX_PAD_LEFT, _mm_srli_si128(sig0, 8));
      xx_storel_32(si + stride * 2, x_zeros);
      xx_storel_64(si + stride * 2 + TX_PAD_LEFT, sig1);
      xx_storel_32(si + stride * 3, x_zeros);
      xx_storel_64(si + stride * 3 + TX_PAD_LEFT, _mm_srli_si128(sig1, 8));
      cf += 32;
      ls += stride << 2;
      si += stride << 2;
      i += 4;
    } while (i < height);
  } else if (width == 16) {
    do {
      const __m256i coeffA = yy_loadu_256(cf);
      const __m256i coeffB = yy_loadu_256(cf + 8);
      const __m256i coeffC = yy_loadu_256(cf + 16);
      const __m256i coeffD = yy_loadu_256(cf + 24);
      const __m256i coeffAB = _mm256_packs_epi32(coeffA, coeffB);
      const __m256i coeffCD = _mm256_packs_epi32(coeffC, coeffD);
      const __m256i absAB = _mm256_abs_epi16(coeffAB);
      const __m256i absCD = _mm256_abs_epi16(coeffCD);
      const __m256i absABCD = _mm256_packs_epi16(absAB, absCD);
      const __m256i res_ = _mm256_permute4x64_epi64(absABCD, 0xd8);
      const __m256i res = _mm256_shuffle_epi32(res_, 0xd8);
      const __m256i sigAB = _mm256_sign_epi16(one16, coeffAB);
      const __m256i sigCD = _mm256_sign_epi16(one16, coeffCD);
      const __m256i sigABCD = _mm256_packs_epi16(sigAB, sigCD);
      const __m256i sig_ = _mm256_permute4x64_epi64(sigABCD, 0xd8);
      const __m256i sig = _mm256_shuffle_epi32(sig_, 0xd8);
      xx_storel_32(ls, x_zeros);
      xx_storeu_128(ls + TX_PAD_LEFT, _mm256_castsi256_si128(res));
      xx_storel_32(ls + stride, x_zeros);
      xx_storeu_128(ls + stride + TX_PAD_LEFT,
                    _mm256_extracti128_si256(res, 1));
      xx_storel_32(si, x_zeros);
      xx_storeu_128(si + TX_PAD_LEFT, _mm256_castsi256_si128(sig));
      xx_storel_32(si + stride, x_zeros);
      xx_storeu_128(si + stride + TX_PAD_LEFT,
                    _mm256_extracti128_si256(sig, 1));
      cf += 32;
      ls += stride << 1;
      si += stride << 1;
      i += 2;
    } while (i < height);
  } else {
    do {
      const __m256i coeffA = yy_loadu_256(cf);
      const __m256i coeffB = yy_loadu_256(cf + 8);
      const __m256i coeffC = yy_loadu_256(cf + 16);
      const __m256i coeffD = yy_loadu_256(cf + 24);
      const __m256i coeffAB = _mm256_packs_epi32(coeffA, coeffB);
      const __m256i coeffCD = _mm256_packs_epi32(coeffC, coeffD);
      const __m256i absAB = _mm256_abs_epi16(coeffAB);
      const __m256i absCD = _mm256_abs_epi16(coeffCD);
      const __m256i absABCD = _mm256_packs_epi16(absAB, absCD);
      const __m256i res_ = _mm256_permute4x64_epi64(absABCD, 0xd8);
      const __m256i res = _mm256_shuffle_epi32(res_, 0xd8);
      const __m256i sigAB = _mm256_sign_epi16(one16, coeffAB);
      const __m256i sigCD = _mm256_sign_epi16(one16, coeffCD);
      const __m256i sigABCD = _mm256_packs_epi16(sigAB, sigCD);
      const __m256i sig_ = _mm256_permute4x64_epi64(sigABCD, 0xd8);
      const __m256i sig = _mm256_shuffle_epi32(sig_, 0xd8);
      xx_storel_32(ls, x_zeros);
      yy_storeu_256(ls + TX_PAD_LEFT, res);
      xx_storel_32(si, x_zeros);
      yy_storeu_256(si + TX_PAD_LEFT, sig);
      cf += 32;
      ls += stride;
      si += stride;
      i += 1;
    } while (i < height);
  }
}

void av2_txb_init_levels_avx2(const tran_low_t *const coeff, const int width,
                              const int height, uint8_t *const levels) {
  const int stride = width + TX_PAD_HOR;
  const __m256i y_zeros = _mm256_setzero_si256();

  const int32_t bottom_len = sizeof(*levels) * (TX_PAD_BOTTOM * stride);
  uint8_t *bottom_buf_end = levels + (height + TX_PAD_BOTTOM) * stride;
  uint8_t *bottom_buf = bottom_buf_end - ((bottom_len + 31) & (~31));

  do {
    yy_storeu_256(bottom_buf, y_zeros);
    bottom_buf += 32;
  } while (bottom_buf < bottom_buf_end);

  int i = 0;
  uint8_t *ls = levels;
  const tran_low_t *cf = coeff;
  if (width == 4) {
    do {
      const __m256i c0 = yy_loadu_256(cf);
      const __m256i c1 = yy_loadu_256(cf + 8);
      const __m256i abs01 = _mm256_abs_epi16(_mm256_packs_epi32(c0, c1));
      const __m256i abs01_8 = _mm256_packs_epi16(abs01, y_zeros);
      const __m256i res_ = _mm256_shuffle_epi32(abs01_8, 0xd8);
      const __m256i res = _mm256_permute4x64_epi64(res_, 0xd8);
      yy_storeu_256(ls, res);
      ls += 32;
      cf += 16;
      i += 4;
    } while (i < height);
  } else if (width == 8) {
    do {
      const __m256i coeffA = yy_loadu_256(cf);
      const __m256i coeffB = yy_loadu_256(cf + 8);
      const __m256i coeffC = yy_loadu_256(cf + 16);
      const __m256i coeffD = yy_loadu_256(cf + 24);
      const __m256i coeffAB = _mm256_packs_epi32(coeffA, coeffB);
      const __m256i coeffCD = _mm256_packs_epi32(coeffC, coeffD);
      const __m256i absAB = _mm256_abs_epi16(coeffAB);
      const __m256i absCD = _mm256_abs_epi16(coeffCD);
      const __m256i absABCD = _mm256_packs_epi16(absAB, absCD);
      const __m256i res_ = _mm256_permute4x64_epi64(absABCD, 0xd8);
      const __m256i res = _mm256_shuffle_epi32(res_, 0xd8);
      const __m128i res0 = _mm256_castsi256_si128(res);
      const __m128i res1 = _mm256_extracti128_si256(res, 1);
      xx_storel_64(ls, res0);
      *(int32_t *)(ls + width) = 0;
      xx_storel_64(ls + stride, _mm_srli_si128(res0, 8));
      *(int32_t *)(ls + width + stride) = 0;
      xx_storel_64(ls + stride * 2, res1);
      *(int32_t *)(ls + width + stride * 2) = 0;
      xx_storel_64(ls + stride * 3, _mm_srli_si128(res1, 8));
      *(int32_t *)(ls + width + stride * 3) = 0;
      cf += 32;
      ls += stride << 2;
      i += 4;
    } while (i < height);
  } else if (width == 16) {
    do {
      const __m256i coeffA = yy_loadu_256(cf);
      const __m256i coeffB = yy_loadu_256(cf + 8);
      const __m256i coeffC = yy_loadu_256(cf + 16);
      const __m256i coeffD = yy_loadu_256(cf + 24);
      const __m256i coeffAB = _mm256_packs_epi32(coeffA, coeffB);
      const __m256i coeffCD = _mm256_packs_epi32(coeffC, coeffD);
      const __m256i absAB = _mm256_abs_epi16(coeffAB);
      const __m256i absCD = _mm256_abs_epi16(coeffCD);
      const __m256i absABCD = _mm256_packs_epi16(absAB, absCD);
      const __m256i res_ = _mm256_permute4x64_epi64(absABCD, 0xd8);
      const __m256i res = _mm256_shuffle_epi32(res_, 0xd8);
      xx_storeu_128(ls, _mm256_castsi256_si128(res));
      xx_storeu_128(ls + stride, _mm256_extracti128_si256(res, 1));
      cf += 32;
      *(int32_t *)(ls + width) = 0;
      *(int32_t *)(ls + stride + width) = 0;
      ls += stride << 1;
      i += 2;
    } while (i < height);
  } else {
    do {
      const __m256i coeffA = yy_loadu_256(cf);
      const __m256i coeffB = yy_loadu_256(cf + 8);
      const __m256i coeffC = yy_loadu_256(cf + 16);
      const __m256i coeffD = yy_loadu_256(cf + 24);
      const __m256i coeffAB = _mm256_packs_epi32(coeffA, coeffB);
      const __m256i coeffCD = _mm256_packs_epi32(coeffC, coeffD);
      const __m256i absAB = _mm256_abs_epi16(coeffAB);
      const __m256i absCD = _mm256_abs_epi16(coeffCD);
      const __m256i absABCD = _mm256_packs_epi16(absAB, absCD);
      const __m256i res_ = _mm256_permute4x64_epi64(absABCD, 0xd8);
      const __m256i res = _mm256_shuffle_epi32(res_, 0xd8);
      yy_storeu_256(ls, res);
      cf += 32;
      *(int32_t *)(ls + width) = 0;
      ls += stride;
      i += 1;
    } while (i < height);
  }
}

static INLINE __m256i load_16x2_packed_avx2(const uint8_t *const src,
                                            const int stride) {
  const __m128i r0 = _mm_loadu_si128((const __m128i *)src);
  const __m128i r1 = _mm_loadu_si128((const __m128i *)(src + stride));
  return pack_2x128_avx2(r0, r1);
}

static INLINE void store_16x2_stride32_avx2(int8_t *cc, __m256i cnt) {
  _mm_storeu_si128((__m128i *)cc, _mm256_castsi256_si128(cnt));
  _mm_storeu_si128((__m128i *)(cc + 32), _mm256_extracti128_si256(cnt, 1));
}

static INLINE __m256i get_coeff_contexts_2d_kernel_avx2(
    const __m256i *const level, __m256i clip1, __m256i clip2) {
  const __m256i zero = _mm256_setzero_si256();
  __m256i count = _mm256_min_epu8(level[0], clip1);
  count = _mm256_add_epi8(count, _mm256_min_epu8(level[1], clip1));
  count = _mm256_add_epi8(count, _mm256_min_epu8(level[2], clip1));
  count = _mm256_add_epi8(count, _mm256_min_epu8(level[3], clip1));
  count = _mm256_add_epi8(count, _mm256_min_epu8(level[4], clip1));
  count = _mm256_avg_epu8(count, zero);
  return _mm256_min_epu8(count, clip2);
}

static INLINE __m256i get_coeff_contexts_1d_kernel_avx2(
    const __m256i *const level, __m256i clip1, __m256i clip2) {
  const __m256i const_3 = _mm256_set1_epi8(3);
  const __m256i zero = _mm256_setzero_si256();
  __m256i count = _mm256_min_epu8(level[0], clip1);
  count = _mm256_add_epi8(count, _mm256_min_epu8(level[1], clip1));
  count = _mm256_add_epi8(count, _mm256_min_epu8(level[2], const_3));
  count = _mm256_add_epi8(count, _mm256_min_epu8(level[3], const_3));
  count = _mm256_add_epi8(count, _mm256_min_epu8(level[4], const_3));
  count = _mm256_avg_epu8(count, zero);
  return _mm256_min_epu8(count, clip2);
}

static INLINE void store_16x2_head_2d_avx2(__m256i cur, __m256i nxt,
                                           int row_pair, int8_t *cc) {
  __m256i level[5];
  level[0] = _mm256_srli_si256(cur, 1);
  level[2] = _mm256_srli_si256(cur, 2);
  level[1] = _mm256_permute2x128_si256(cur, nxt, 0x21);
  level[3] = _mm256_srli_si256(level[1], 1);
  level[4] = nxt;
  const int r0 = row_pair * 2;
  const __m256i c1 =
      _mm256_load_si256((const __m256i *)av2_nz_map_clip1_2d_row16[r0]);
  const __m256i c2 =
      (row_pair == 0)
          ? _mm256_load_si256((const __m256i *)av2_nz_map_clip2_2d_row16[0])
          : _mm256_set1_epi8(4);
  const __m256i off =
      _mm256_load_si256((const __m256i *)av2_nz_map_offset_2d_row16[r0]);
  const __m256i cnt = get_coeff_contexts_2d_kernel_avx2(level, c1, c2);
  _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, off));
}

static INLINE void get_8_coeff_contexts_2d_avx2(const uint8_t *levels,
                                                const int height,
                                                const int active_h4,
                                                int8_t *coeff_contexts) {
  const int stride = 8 + TX_PAD_HOR;
  const __m256i zero = _mm256_setzero_si256();
  const __m256i const_3 = _mm256_set1_epi8(3);
  const __m256i const_4 = _mm256_set1_epi8(4);

  assert(active_h4 >= 8 && !(active_h4 % 4));
  const __m256i cur = load_8x4_packed_avx2(levels);
  const __m256i nxt = load_8x4_packed_avx2(levels + 4 * stride);
  __m256i level[5];
  level[0] = _mm256_srli_epi64(cur, 8);
  level[4] = _mm256_permute2x128_si256(cur, nxt, 0x21);
  level[1] = _mm256_alignr_epi8(level[4], cur, 8);
  level[2] = _mm256_srli_epi64(cur, 16);
  level[3] = _mm256_srli_epi64(level[1], 8);
  __m256i cnt = get_coeff_contexts_2d_kernel_avx2(
      level, _mm256_load_si256((const __m256i *)av2_nz_map_clip1_2d_row8),
      _mm256_load_si256((const __m256i *)av2_nz_map_clip2_2d_row8));
  _mm256_storeu_si256(
      (__m256i *)coeff_contexts,
      _mm256_add_epi8(
          cnt, _mm256_load_si256((const __m256i *)av2_nz_map_offset_2d_row8)));

  __m256i offset =
      _mm256_load_si256((const __m256i *)(av2_nz_map_offset_2d_row8 + 32));
  const __m256i offset_large = _mm256_set1_epi8(10);
  __m256i c_cur = _mm256_min_epu8(nxt, const_3);
  __m256i p_cur = _mm256_add_epi8(c_cur, _mm256_srli_epi64(c_cur, 8));
  int8_t *cc = coeff_contexts + 32;
  const uint8_t *lv = levels + 8 * stride;
  int row = active_h4 - 4;
  do {
    const __m256i c_nxt =
        (row > 4 || active_h4 < height)
            ? _mm256_min_epu8(load_8x4_packed_avx2(lv), const_3)
            : zero;
    const __m256i p_nxt = _mm256_add_epi8(c_nxt, _mm256_srli_epi64(c_nxt, 8));
    const __m256i l4 = _mm256_permute2x128_si256(c_cur, c_nxt, 0x21);
    const __m256i p_mid = _mm256_permute2x128_si256(p_cur, p_nxt, 0x21);
    const __m256i p_l1 = _mm256_alignr_epi8(p_mid, p_cur, 8);
    __m256i sum = _mm256_add_epi8(_mm256_srli_epi64(p_cur, 8), p_l1);
    sum = _mm256_add_epi8(sum, l4);
    cnt = _mm256_min_epu8(_mm256_avg_epu8(sum, zero), const_4);
    _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, offset));
    offset = offset_large;
    c_cur = c_nxt;
    p_cur = p_nxt;
    lv += 4 * stride;
    cc += 32;
    row -= 4;
  } while (row);
}

static INLINE void get_16_coeff_contexts_2d_avx2(const uint8_t *levels,
                                                 const int active_h2,
                                                 int8_t *coeff_contexts) {
  const int stride = 16 + TX_PAD_HOR;
  const __m256i zero = _mm256_setzero_si256();
  const __m256i const_3 = _mm256_set1_epi8(3);
  const __m256i const_4 = _mm256_set1_epi8(4);

  assert(!(active_h2 % 2));
  __m256i cur = load_16x2_packed_avx2(levels, stride);
  __m256i nxt = load_16x2_packed_avx2(levels + 2 * stride, stride);
  store_16x2_head_2d_avx2(cur, nxt, 0, coeff_contexts);
  if (active_h2 <= 2) return;

  cur = nxt;
  nxt = load_16x2_packed_avx2(levels + 4 * stride, stride);
  store_16x2_head_2d_avx2(cur, nxt, 1, coeff_contexts + 32);
  if (active_h2 <= 4) return;

  __m256i offset0 =
      _mm256_load_si256((const __m256i *)av2_nz_map_offset_2d_row16[4]);
  __m256i offset1 =
      _mm256_load_si256((const __m256i *)av2_nz_map_offset_2d_row16[6]);
  const __m256i offset_large = _mm256_set1_epi8(10);
  const __m256i c_cur = _mm256_min_epu8(nxt, const_3);
  __m256i p_cur = _mm256_add_epi8(c_cur, _mm256_srli_si256(c_cur, 1));
  const uint8_t *lv = levels + 6 * stride;
  int8_t *cc = coeff_contexts + 64;
  int row = active_h2 - 4;
  do {
    const __m256i c_nxt =
        _mm256_min_epu8(load_16x2_packed_avx2(lv, stride), const_3);
    const __m256i p_nxt = _mm256_add_epi8(c_nxt, _mm256_srli_si256(c_nxt, 1));
    const __m256i p_l1 = _mm256_permute2x128_si256(p_cur, p_nxt, 0x21);
    __m256i sum = _mm256_add_epi8(_mm256_srli_si256(p_cur, 1), p_l1);
    sum = _mm256_add_epi8(sum, c_nxt);
    const __m256i cnt = _mm256_min_epu8(_mm256_avg_epu8(sum, zero), const_4);
    _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, offset0));
    offset0 = offset1;
    offset1 = offset_large;
    p_cur = p_nxt;
    lv += 2 * stride;
    cc += 32;
    row -= 2;
  } while (row);
}

static INLINE void get_32_coeff_contexts_2d_avx2(const uint8_t *levels,
                                                 const int active_h,
                                                 const int active_w,
                                                 int8_t *coeff_contexts) {
  const int stride = 32 + TX_PAD_HOR;
  const __m256i zero = _mm256_setzero_si256();
  const __m256i const_3 = _mm256_set1_epi8(3);
  const __m256i const_4 = _mm256_set1_epi8(4);
  const __m256i offset_large = _mm256_set1_epi8(10);

  if (active_w <= 16) {
    // Only cols 0..15 are active; pack 2 rows per YMM and load neighbor
    // offsets directly so cols 16..17 are read accurately.
    const int active_h2 = (active_h + 1) & ~1;
    int8_t *cc = coeff_contexts;
    const uint8_t *lv = levels;
    int row = active_h2;
    int r_idx = 0;
    do {
      __m256i level[5];
      level[0] = load_16x2_packed_avx2(lv + 1, stride);
      level[1] = load_16x2_packed_avx2(lv + stride, stride);
      level[2] = load_16x2_packed_avx2(lv + 2, stride);
      level[3] = load_16x2_packed_avx2(lv + stride + 1, stride);
      level[4] = load_16x2_packed_avx2(lv + 2 * stride, stride);
      const __m256i c1 =
          (r_idx < 4) ? _mm256_load_si256(
                            (const __m256i *)av2_nz_map_clip1_2d_row16[r_idx])
                      : const_3;
      const __m256i c2 =
          (r_idx == 0)
              ? _mm256_load_si256((const __m256i *)av2_nz_map_clip2_2d_row16[0])
              : const_4;
      const __m256i off =
          (r_idx < 8) ? _mm256_load_si256(
                            (const __m256i *)av2_nz_map_offset_2d_row16[r_idx])
                      : offset_large;
      store_16x2_stride32_avx2(
          cc, _mm256_add_epi8(get_coeff_contexts_2d_kernel_avx2(level, c1, c2),
                              off));
      lv += 2 * stride;
      cc += 64;
      r_idx += 2;
      row -= 2;
    } while (row);
    return;
  }

  const __m128i off10_128 = _mm_set1_epi8(10);
  const __m128i c1_3_128 = _mm_set1_epi8(3);
  const __m128i c2_4_128 = _mm_set1_epi8(4);
  const int head_rows = AVMMIN(active_h, 4);
  int8_t *cc = coeff_contexts;
  const uint8_t *lv = levels;
  for (int r = 0; r < head_rows; ++r) {
    __m256i level[5];
    level[0] = _mm256_loadu_si256((const __m256i *)(lv + 1));
    level[1] = _mm256_loadu_si256((const __m256i *)(lv + stride));
    level[2] = _mm256_loadu_si256((const __m256i *)(lv + 2));
    level[3] = _mm256_loadu_si256((const __m256i *)(lv + stride + 1));
    level[4] = _mm256_loadu_si256((const __m256i *)(lv + 2 * stride));
    const __m256i c1 = pack_2x128_avx2(
        _mm_load_si128((const __m128i *)av2_nz_map_clip1_2d_row16[r]),
        c1_3_128);
    const __m256i c2 =
        (r < 2)
            ? pack_2x128_avx2(
                  _mm_load_si128((const __m128i *)av2_nz_map_clip2_2d_row16[r]),
                  c2_4_128)
            : const_4;
    const __m256i off = pack_2x128_avx2(
        _mm_load_si128((const __m128i *)av2_nz_map_offset_2d_row16[r]),
        off10_128);
    __m256i cnt = get_coeff_contexts_2d_kernel_avx2(level, c1, c2);
    _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, off));
    lv += stride;
    cc += 32;
  }
  if (active_h <= 4) return;

  // Rows 4..active_h-1 have uniform clip1 = 3, clip2 = 4; reuse sliding pair
  // sums across rows.
  const __m256i c0_s1 =
      _mm256_min_epu8(_mm256_loadu_si256((const __m256i *)(lv + 1)), const_3);
  const __m256i c0_s2 =
      _mm256_min_epu8(_mm256_loadu_si256((const __m256i *)(lv + 2)), const_3);
  __m256i p0_s1 = _mm256_add_epi8(c0_s1, c0_s2);
  const __m256i c1 = _mm256_min_epu8(
      _mm256_loadu_si256((const __m256i *)(lv + stride)), const_3);
  const __m256i c1_s1 = _mm256_min_epu8(
      _mm256_loadu_si256((const __m256i *)(lv + stride + 1)), const_3);
  const __m256i c1_s2 = _mm256_min_epu8(
      _mm256_loadu_si256((const __m256i *)(lv + stride + 2)), const_3);
  __m256i p1 = _mm256_add_epi8(c1, c1_s1);
  __m256i p1_s1 = _mm256_add_epi8(c1_s1, c1_s2);
  lv += 2 * stride;

  for (int r = 4; r < active_h; ++r) {
    const __m256i c2 =
        _mm256_min_epu8(_mm256_loadu_si256((const __m256i *)lv), const_3);
    __m256i sum = _mm256_add_epi8(_mm256_add_epi8(p0_s1, p1), c2);
    __m256i cnt = _mm256_min_epu8(_mm256_avg_epu8(sum, zero), const_4);
    const __m256i off =
        (r < 8) ? pack_2x128_avx2(
                      _mm_load_si128(
                          (const __m128i *)av2_nz_map_offset_2d_row16[r]),
                      off10_128)
                : offset_large;
    _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, off));

    const __m256i c2_s1 =
        _mm256_min_epu8(_mm256_loadu_si256((const __m256i *)(lv + 1)), const_3);
    const __m256i c2_s2 =
        _mm256_min_epu8(_mm256_loadu_si256((const __m256i *)(lv + 2)), const_3);
    p0_s1 = p1_s1;
    p1 = _mm256_add_epi8(c2, c2_s1);
    p1_s1 = _mm256_add_epi8(c2_s1, c2_s2);
    lv += stride;
    cc += 32;
  }
}

static INLINE void get_coeff_contexts_2d_chroma_avx2(
    const uint8_t *levels, const int width, const int height,
    const int active_h, const int active_w, int8_t *coeff_contexts,
    const int plane) {
  const int stride = width + TX_PAD_HOR;
  const __m256i zero = _mm256_setzero_si256();
  const __m256i const_3 = _mm256_set1_epi8(3);
  const __m256i offset = (plane == AVM_PLANE_U) ? zero : _mm256_set1_epi8(4);
  const uint8_t *const lv_base = levels;
  int8_t *cc = coeff_contexts;

  if (width == 8) {
    const int active_h4 = (active_h + 3) & ~3;
    __m256i cur = _mm256_min_epu8(load_8x4_packed_avx2(levels), const_3);
    const uint8_t *lv = levels + 4 * stride;
    int row = active_h4;
    do {
      const __m256i nxt =
          (row > 4 || active_h4 < height)
              ? _mm256_min_epu8(load_8x4_packed_avx2(lv), const_3)
              : zero;
      const __m256i mid = _mm256_permute2x128_si256(cur, nxt, 0x21);
      const __m256i l1 = _mm256_alignr_epi8(mid, cur, 8);
      __m256i sum = _mm256_add_epi8(_mm256_srli_epi64(cur, 8), l1);
      sum = _mm256_add_epi8(sum, _mm256_srli_epi64(l1, 8));
      __m256i cnt = _mm256_min_epu8(_mm256_avg_epu8(sum, zero), const_3);
      _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, offset));
      cur = nxt;
      lv += 4 * stride;
      cc += 32;
      row -= 4;
    } while (row);
  } else if (width == 16) {
    const int active_h2 = (active_h + 1) & ~1;
    __m256i cur =
        _mm256_min_epu8(load_16x2_packed_avx2(levels, stride), const_3);
    const uint8_t *lv = levels + 2 * stride;
    int row = active_h2;
    do {
      const __m256i nxt =
          _mm256_min_epu8(load_16x2_packed_avx2(lv, stride), const_3);
      const __m256i l1 = _mm256_permute2x128_si256(cur, nxt, 0x21);
      __m256i sum = _mm256_add_epi8(_mm256_srli_si256(cur, 1), l1);
      sum = _mm256_add_epi8(sum, _mm256_srli_si256(l1, 1));
      __m256i cnt = _mm256_min_epu8(_mm256_avg_epu8(sum, zero), const_3);
      _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, offset));
      cur = nxt;
      lv += 2 * stride;
      cc += 32;
      row -= 2;
    } while (row);
  } else if (active_w <= 16) {
    const int active_h2 = (active_h + 1) & ~1;
    const uint8_t *lv = levels;
    int row = active_h2;
    do {
      const __m256i l0 =
          _mm256_min_epu8(load_16x2_packed_avx2(lv + 1, stride), const_3);
      const __m256i l1 =
          _mm256_min_epu8(load_16x2_packed_avx2(lv + stride, stride), const_3);
      const __m256i l2 = _mm256_min_epu8(
          load_16x2_packed_avx2(lv + stride + 1, stride), const_3);
      const __m256i sum = _mm256_add_epi8(_mm256_add_epi8(l0, l1), l2);
      store_16x2_stride32_avx2(
          cc,
          _mm256_add_epi8(_mm256_min_epu8(_mm256_avg_epu8(sum, zero), const_3),
                          offset));
      lv += 2 * stride;
      cc += 64;
      row -= 2;
    } while (row);
  } else {
    const uint8_t *lv = levels;
    __m256i c0_s1 =
        _mm256_min_epu8(_mm256_loadu_si256((const __m256i *)(lv + 1)), const_3);
    lv += stride;
    int row = active_h;
    do {
      const __m256i c1 =
          _mm256_min_epu8(_mm256_loadu_si256((const __m256i *)lv), const_3);
      const __m256i c1_s1 = _mm256_min_epu8(
          _mm256_loadu_si256((const __m256i *)(lv + 1)), const_3);
      const __m256i sum = _mm256_add_epi8(c0_s1, _mm256_add_epi8(c1, c1_s1));
      const __m256i cnt = _mm256_min_epu8(_mm256_avg_epu8(sum, zero), const_3);
      _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, offset));
      c0_s1 = c1_s1;
      lv += stride;
      cc += 32;
    } while (--row);
  }

  fixup_dc_chroma_2d(lv_base, stride, plane, coeff_contexts);
}

static AVM_NOINLINE void get_coeff_contexts_1d_avx2(
    const uint8_t *levels, const int width, const int height,
    const int active_h, const int active_w, const TX_CLASS tx_class,
    int8_t *coeff_contexts, const int plane) {
  const int stride = width + TX_PAD_HOR;
  const int is_hor = (tx_class == TX_CLASS_HORIZ);
  const __m256i zero = _mm256_setzero_si256();
  const __m256i const_3 = _mm256_set1_epi8(3);
  int8_t *cc = coeff_contexts;

  if (plane == 0) {
    const __m256i const_4 = _mm256_set1_epi8(4);
    const __m256i off_large = _mm256_set1_epi8(15);
    const __m128i c1_hor16 = _mm_insert_epi16(_mm_set1_epi8(3), 0x0505, 0);
    const __m128i c2_hor16 = _mm_insert_epi8(_mm_set1_epi8(4), 6, 0);
    const __m128i off_hor16 = _mm_insert_epi16(
        _mm_set1_epi8(15),
        LF_SIG_COEF_CONTEXTS_2D | ((LF_SIG_COEF_CONTEXTS_2D + 7) << 8), 0);
    const ptrdiff_t offsets[3] = {
      is_hor ? 2 : 2 * stride,
      is_hor ? 3 : 3 * stride,
      is_hor ? 4 : 4 * stride,
    };

    if (width == 8) {
      const int active_h4 = (active_h + 3) & ~3;
      const uint64_t off_hor8 = 0x0F0F0F0F0F0F0000ULL |
                                ((uint64_t)(LF_SIG_COEF_CONTEXTS_2D + 7) << 8) |
                                (uint64_t)LF_SIG_COEF_CONTEXTS_2D;
      __m256i clip1 = is_hor
                          ? _mm256_set1_epi64x(0x0303030303030505LL)
                          : pack_2x128_avx2(_mm_set1_epi8(5), _mm_set1_epi8(3));
      __m256i clip2 =
          is_hor ? _mm256_set1_epi64x(0x0404040404040406LL)
                 : pack_2x128_avx2(
                       _mm_unpacklo_epi64(_mm_set1_epi8(6), _mm_set1_epi8(4)),
                       _mm_set1_epi8(4));
      __m256i off =
          is_hor
              ? _mm256_set1_epi64x((int64_t)off_hor8)
              : pack_2x128_avx2(_mm_unpacklo_epi64(
                                    _mm_set1_epi8(LF_SIG_COEF_CONTEXTS_2D),
                                    _mm_set1_epi8(LF_SIG_COEF_CONTEXTS_2D + 7)),
                                _mm_set1_epi8(15));
      const __m256i clip1_next = is_hor ? clip1 : const_3;
      const __m256i clip2_next = is_hor ? clip2 : const_4;
      const __m256i off_next = is_hor ? off : off_large;
      __m256i cur = load_8x4_packed_avx2(levels);
      const uint8_t *lv = levels + 4 * stride;
      int row = active_h4;
      do {
        const __m256i nxt =
            (row > 4 || active_h4 < height) ? load_8x4_packed_avx2(lv) : zero;
        const __m256i mid = _mm256_permute2x128_si256(cur, nxt, 0x21);
        __m256i level[5];
        level[0] = _mm256_srli_epi64(cur, 8);
        level[1] = _mm256_alignr_epi8(mid, cur, 8);
        if (is_hor) {
          level[2] = _mm256_srli_epi64(cur, 16);
          level[3] = _mm256_srli_epi64(cur, 24);
          level[4] = _mm256_srli_epi64(cur, 32);
        } else {
          level[2] = mid;
          level[3] = _mm256_alignr_epi8(nxt, mid, 8);
          level[4] = nxt;
        }
        const __m256i cnt =
            get_coeff_contexts_1d_kernel_avx2(level, clip1, clip2);
        _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, off));
        clip1 = clip1_next;
        clip2 = clip2_next;
        off = off_next;
        cur = nxt;
        lv += 4 * stride;
        cc += 32;
        row -= 4;
      } while (row);
    } else if (width == 16 || active_w <= 16) {
      const int active_h2 = (active_h + 1) & ~1;
      __m256i clip1 =
          is_hor ? _mm256_broadcastsi128_si256(c1_hor16) : _mm256_set1_epi8(5);
      __m256i clip2 = is_hor
                          ? _mm256_broadcastsi128_si256(c2_hor16)
                          : pack_2x128_avx2(_mm_set1_epi8(6), _mm_set1_epi8(4));
      __m256i off =
          is_hor ? _mm256_broadcastsi128_si256(off_hor16)
                 : pack_2x128_avx2(_mm_set1_epi8(LF_SIG_COEF_CONTEXTS_2D),
                                   _mm_set1_epi8(LF_SIG_COEF_CONTEXTS_2D + 7));
      const __m256i clip1_next = is_hor ? clip1 : const_3;
      const __m256i clip2_next = is_hor ? clip2 : const_4;
      const __m256i off_next = is_hor ? off : off_large;
      const uint8_t *lv = levels;
      int row = active_h2;
      do {
        __m256i level[5];
        level[0] = load_16x2_packed_avx2(lv + 1, stride);
        level[1] = load_16x2_packed_avx2(lv + stride, stride);
        level[2] = load_16x2_packed_avx2(lv + offsets[0], stride);
        level[3] = load_16x2_packed_avx2(lv + offsets[1], stride);
        level[4] = load_16x2_packed_avx2(lv + offsets[2], stride);
        const __m256i cnt = _mm256_add_epi8(
            get_coeff_contexts_1d_kernel_avx2(level, clip1, clip2), off);
        if (width == 16) {
          _mm256_storeu_si256((__m256i *)cc, cnt);
        } else {
          store_16x2_stride32_avx2(cc, cnt);
        }
        clip1 = clip1_next;
        clip2 = clip2_next;
        off = off_next;
        lv += 2 * stride;
        cc += 2 * width;
        row -= 2;
      } while (row);
    } else {
      const __m256i c1_h = pack_2x128_avx2(c1_hor16, _mm_set1_epi8(3));
      const __m256i c2_h = pack_2x128_avx2(c2_hor16, _mm_set1_epi8(4));
      const __m256i off_h = pack_2x128_avx2(off_hor16, _mm_set1_epi8(15));
      __m256i pos_to_offset[3] = {
        is_hor ? off_h : _mm256_set1_epi8(LF_SIG_COEF_CONTEXTS_2D),
        is_hor ? off_h : _mm256_set1_epi8(LF_SIG_COEF_CONTEXTS_2D + 7),
        is_hor ? off_h : off_large,
      };
      __m256i pos_to_clip1[3] = {
        is_hor ? c1_h : _mm256_set1_epi8(5),
        is_hor ? c1_h : _mm256_set1_epi8(5),
        is_hor ? c1_h : const_3,
      };
      __m256i pos_to_clip2[2] = {
        is_hor ? c2_h : _mm256_set1_epi8(6),
        is_hor ? c2_h : const_4,
      };
      const uint8_t *lv = levels;
      int row = active_h;
      do {
        __m256i level[5];
        level[0] = _mm256_loadu_si256((const __m256i *)(lv + 1));
        level[1] = _mm256_loadu_si256((const __m256i *)(lv + stride));
        level[2] = _mm256_loadu_si256((const __m256i *)(lv + offsets[0]));
        level[3] = _mm256_loadu_si256((const __m256i *)(lv + offsets[1]));
        level[4] = _mm256_loadu_si256((const __m256i *)(lv + offsets[2]));
        const __m256i cnt = get_coeff_contexts_1d_kernel_avx2(
            level, pos_to_clip1[0], pos_to_clip2[0]);
        _mm256_storeu_si256((__m256i *)cc,
                            _mm256_add_epi8(cnt, pos_to_offset[0]));
        pos_to_offset[0] = pos_to_offset[1];
        pos_to_offset[1] = pos_to_offset[2];
        pos_to_clip1[0] = pos_to_clip1[1];
        pos_to_clip1[1] = pos_to_clip1[2];
        pos_to_clip2[0] = pos_to_clip2[1];
        lv += stride;
        cc += 32;
      } while (--row);
    }
    return;
  }

  const __m256i off = _mm256_set1_epi8(LF_SIG_COEF_CONTEXTS_2D_UV);
  const __m128i clip_hor16 = _mm_insert_epi8(_mm_set1_epi8(3), 5, 0);
  if (width == 8) {
    const int active_h4 = (active_h + 3) & ~3;
    __m256i clip =
        is_hor ? _mm256_set1_epi64x(0x0303030303030305LL)
               : pack_2x128_avx2(
                     _mm_unpacklo_epi64(_mm_set1_epi8(5), _mm_set1_epi8(3)),
                     _mm_set1_epi8(3));
    const __m256i clip_next = is_hor ? clip : const_3;
    __m256i cur = load_8x4_packed_avx2(levels);
    const uint8_t *lv = levels + 4 * stride;
    int row = active_h4;
    do {
      const __m256i nxt =
          (row > 4 || active_h4 < height) ? load_8x4_packed_avx2(lv) : zero;
      const __m256i mid = _mm256_permute2x128_si256(cur, nxt, 0x21);
      const __m256i l0 = _mm256_min_epu8(_mm256_srli_epi64(cur, 8), clip);
      const __m256i l1 = _mm256_min_epu8(_mm256_alignr_epi8(mid, cur, 8), clip);
      const __m256i cnt = _mm256_min_epu8(
          _mm256_avg_epu8(_mm256_add_epi8(l0, l1), zero), const_3);
      _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, off));
      clip = clip_next;
      cur = nxt;
      lv += 4 * stride;
      cc += 32;
      row -= 4;
    } while (row);
  } else if (width == 16 || active_w <= 16) {
    const int active_h2 = (active_h + 1) & ~1;
    __m256i clip = is_hor ? _mm256_broadcastsi128_si256(clip_hor16)
                          : pack_2x128_avx2(_mm_set1_epi8(5), _mm_set1_epi8(3));
    const __m256i clip_next = is_hor ? clip : const_3;
    const uint8_t *lv = levels;
    int row = active_h2;
    do {
      const __m256i l0 =
          _mm256_min_epu8(load_16x2_packed_avx2(lv + 1, stride), clip);
      const __m256i l1 =
          _mm256_min_epu8(load_16x2_packed_avx2(lv + stride, stride), clip);
      const __m256i cnt = _mm256_add_epi8(
          _mm256_min_epu8(_mm256_avg_epu8(_mm256_add_epi8(l0, l1), zero),
                          const_3),
          off);
      if (width == 16) {
        _mm256_storeu_si256((__m256i *)cc, cnt);
      } else {
        store_16x2_stride32_avx2(cc, cnt);
      }
      clip = clip_next;
      lv += 2 * stride;
      cc += 2 * width;
      row -= 2;
    } while (row);
  } else {
    __m256i clip = is_hor ? pack_2x128_avx2(clip_hor16, _mm_set1_epi8(3))
                          : _mm256_set1_epi8(5);
    const __m256i clip_next = is_hor ? clip : const_3;
    const uint8_t *lv = levels;
    int row = active_h;
    do {
      const __m256i l0 =
          _mm256_min_epu8(_mm256_loadu_si256((const __m256i *)(lv + 1)), clip);
      const __m256i l1 = _mm256_min_epu8(
          _mm256_loadu_si256((const __m256i *)(lv + stride)), clip);
      const __m256i cnt = _mm256_min_epu8(
          _mm256_avg_epu8(_mm256_add_epi8(l0, l1), zero), const_3);
      _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(cnt, off));
      clip = clip_next;
      lv += stride;
      cc += 32;
    } while (--row);
  }
}

void av2_get_nz_map_contexts_avx2(const uint8_t *const levels,
                                  const int16_t *const scan, const uint16_t eob,
                                  const TX_SIZE tx_size,
                                  const TX_CLASS tx_class,
                                  int8_t *const coeff_contexts,
                                  const int plane) {
  assert(eob > 0);
  const int last_idx = eob - 1;
  if (!last_idx) {
    coeff_contexts[0] = 0;
    return;
  }
  const TX_SIZE adj_tx_size = av2_get_adjusted_tx_size(tx_size);
  const int width = tx_size_wide[adj_tx_size];
  const int height = tx_size_high[adj_tx_size];
  const int bwl = tx_size_wide_log2[adj_tx_size];
  const int bhl = tx_size_high_log2[adj_tx_size];
  assert(!((intptr_t)coeff_contexts & 0xf));

  if (width == 4 && tx_class != TX_CLASS_2D) {
    av2_get_nz_map_contexts_sse2(levels, scan, eob, tx_size, tx_class,
                                 coeff_contexts, plane);
    return;
  }

  int active_h, active_w;
  get_nz_map_active_bounds(scan, last_idx, width, height, bwl, bhl, tx_class,
                           &active_h, &active_w);

  if (tx_class == TX_CLASS_2D) {
    if (width == 4) {
      if (plane == 0) {
        get_4_nz_map_contexts_2d_sse2(levels, height, (active_h + 3) & ~3,
                                      coeff_contexts);
      } else {
        get_4_nz_map_contexts_2d_chroma_sse2(
            levels, height, (active_h + 3) & ~3, coeff_contexts, plane);
      }
    } else if (width == 8 && active_h <= 4) {
      get_8x4_nz_map_contexts_2d_avx2(levels, height, coeff_contexts, plane);
    } else if (plane == 0) {
      if (width == 8) {
        get_8_coeff_contexts_2d_avx2(levels, height, (active_h + 3) & ~3,
                                     coeff_contexts);
      } else if (width == 16) {
        get_16_coeff_contexts_2d_avx2(levels, (active_h + 1) & ~1,
                                      coeff_contexts);
      } else {
        get_32_coeff_contexts_2d_avx2(levels, active_h, active_w,
                                      coeff_contexts);
      }
    } else {
      get_coeff_contexts_2d_chroma_avx2(levels, width, height, active_h,
                                        active_w, coeff_contexts, plane);
    }
  } else {
    get_coeff_contexts_1d_avx2(levels, width, height, active_h, active_w,
                               tx_class, coeff_contexts, plane);
  }

  set_eob_nz_map_ctx(scan, last_idx, height, bwl, coeff_contexts);
}

void av2_get_nz_map_contexts_skip_avx2(const uint8_t *const levels,
                                       const int16_t *const scan,
                                       const uint16_t bob, const uint16_t eob,
                                       const TX_SIZE tx_size,
                                       int8_t *const coeff_contexts) {
  if (bob >= eob) return;
  const TX_SIZE adj_tx_size = av2_get_adjusted_tx_size(tx_size);
  const int width = tx_size_wide[adj_tx_size];
  const int height = tx_size_high[adj_tx_size];
  const int bwl = tx_size_wide_log2[adj_tx_size];
  if (bob + 1 == eob) {
    coeff_contexts[scan[bob]] = get_lower_levels_ctx_bob(bwl, height, bob);
    return;
  }

  const int stride = width + TX_PAD_LEFT;
  const uint8_t *lv = levels + TX_PAD_LEFT;
  int8_t *cc = coeff_contexts;
  if (width == 4) {
    get_4_nz_map_contexts_skip_sse2(levels, height, coeff_contexts);
    coeff_contexts[scan[bob]] = get_lower_levels_ctx_bob(bwl, height, bob);
    return;
  }
  if (width == 8 && height == 4) {
    get_8x4_nz_map_contexts_skip_avx2(lv, cc);
    coeff_contexts[scan[bob]] = get_lower_levels_ctx_bob(bwl, height, bob);
    return;
  }

  const __m256i const_3 = _mm256_set1_epi8(3);
  const __m256i zero = _mm256_setzero_si256();
  __m256i prev = zero;
  int row = height;

  if (width == 8) {
    do {
      const __m256i cur = _mm256_min_epu8(load_8x4_packed_avx2(lv), const_3);
      const __m256i left = _mm256_slli_epi64(cur, 8);
      const __m256i prev_cur = _mm256_permute2x128_si256(prev, cur, 0x21);
      const __m256i above = _mm256_alignr_epi8(cur, prev_cur, 8);
      _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(left, above));
      prev = cur;
      lv += 4 * stride;
      cc += 32;
      row -= 4;
    } while (row);
  } else if (width == 16) {
    do {
      const __m256i cur =
          _mm256_min_epu8(load_16x2_packed_avx2(lv, stride), const_3);
      const __m256i left = _mm256_slli_si256(cur, 1);
      const __m256i above = _mm256_permute2x128_si256(prev, cur, 0x21);
      _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(left, above));
      prev = cur;
      lv += 2 * stride;
      cc += 32;
      row -= 2;
    } while (row);
  } else {
    assert(width == 32);
    do {
      const __m256i cur =
          _mm256_min_epu8(_mm256_loadu_si256((const __m256i *)lv), const_3);
      const __m256i lo = _mm256_permute2x128_si256(zero, cur, 0x20);
      const __m256i left = _mm256_alignr_epi8(cur, lo, 15);
      _mm256_storeu_si256((__m256i *)cc, _mm256_add_epi8(left, prev));
      prev = cur;
      lv += stride;
      cc += 32;
    } while (--row);
  }

  coeff_contexts[scan[bob]] = get_lower_levels_ctx_bob(bwl, height, bob);
}
