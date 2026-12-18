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

#include "avm/internal/avm_image_internal.h"

void avm_lowbd_img_upshift_plane_avx2(uint8_t *dst, ptrdiff_t dst_stride,
                                      const uint8_t *src, ptrdiff_t src_stride,
                                      int width, int height, int input_shift) {
  if (width <= 0 || height <= 0) return;
  if (input_shift >= 16) {
    avm_img_zero_plane_u16(dst, dst_stride, width, height);
    return;
  }

  if (input_shift == 0) {
    for (int y = 0; y < height; ++y) {
      int x = 0;
      for (; x + 32 <= width; x += 32) {
        const __m128i s0 = _mm_loadu_si128((const __m128i *)(src + x));
        const __m128i s1 = _mm_loadu_si128((const __m128i *)(src + x + 16));
        _mm256_storeu_si256((__m256i *)(dst + (size_t)x * 2),
                            _mm256_cvtepu8_epi16(s0));
        _mm256_storeu_si256((__m256i *)(dst + (size_t)(x + 16) * 2),
                            _mm256_cvtepu8_epi16(s1));
      }
      if (x + 16 <= width) {
        const __m128i s0 = _mm_loadu_si128((const __m128i *)(src + x));
        _mm256_storeu_si256((__m256i *)(dst + (size_t)x * 2),
                            _mm256_cvtepu8_epi16(s0));
        x += 16;
      }
      if (x + 8 <= width) {
        const __m128i s0 = _mm_loadl_epi64((const __m128i *)(src + x));
        _mm_storeu_si128((__m128i *)(dst + (size_t)x * 2),
                         _mm_cvtepu8_epi16(s0));
        x += 8;
      }
      avm_lowbd_upshift_tail(dst, src, x, width, 0);
      src += src_stride;
      dst += dst_stride;
    }
    return;
  }

  const __m128i shift = _mm_cvtsi32_si128(input_shift);
  for (int y = 0; y < height; ++y) {
    int x = 0;
    for (; x + 32 <= width; x += 32) {
      const __m128i s0 = _mm_loadu_si128((const __m128i *)(src + x));
      const __m128i s1 = _mm_loadu_si128((const __m128i *)(src + x + 16));
      _mm256_storeu_si256((__m256i *)(dst + (size_t)x * 2),
                          _mm256_sll_epi16(_mm256_cvtepu8_epi16(s0), shift));
      _mm256_storeu_si256((__m256i *)(dst + (size_t)(x + 16) * 2),
                          _mm256_sll_epi16(_mm256_cvtepu8_epi16(s1), shift));
    }
    if (x + 16 <= width) {
      const __m128i s0 = _mm_loadu_si128((const __m128i *)(src + x));
      _mm256_storeu_si256((__m256i *)(dst + (size_t)x * 2),
                          _mm256_sll_epi16(_mm256_cvtepu8_epi16(s0), shift));
      x += 16;
    }
    if (x + 8 <= width) {
      const __m128i s0 = _mm_loadl_epi64((const __m128i *)(src + x));
      _mm_storeu_si128((__m128i *)(dst + (size_t)x * 2),
                       _mm_sll_epi16(_mm_cvtepu8_epi16(s0), shift));
      x += 8;
    }
    avm_lowbd_upshift_tail(dst, src, x, width, input_shift);
    src += src_stride;
    dst += dst_stride;
  }
}

void avm_highbd_img_upshift_plane_avx2(uint8_t *dst, ptrdiff_t dst_stride,
                                       const uint8_t *src, ptrdiff_t src_stride,
                                       int width, int height, int input_shift) {
  if (width <= 0 || height <= 0) return;
  if (input_shift == 0) {
    avm_img_copy_plane_u16(dst, dst_stride, src, src_stride, width, height);
    return;
  }
  if (input_shift >= 16) {
    avm_img_zero_plane_u16(dst, dst_stride, width, height);
    return;
  }

  const __m128i shift = _mm_cvtsi32_si128(input_shift);
  for (int y = 0; y < height; ++y) {
    int x = 0;
    for (; x + 32 <= width; x += 32) {
      const __m256i s0 =
          _mm256_loadu_si256((const __m256i *)(src + (size_t)x * 2));
      const __m256i s1 =
          _mm256_loadu_si256((const __m256i *)(src + (size_t)(x + 16) * 2));
      _mm256_storeu_si256((__m256i *)(dst + (size_t)x * 2),
                          _mm256_sll_epi16(s0, shift));
      _mm256_storeu_si256((__m256i *)(dst + (size_t)(x + 16) * 2),
                          _mm256_sll_epi16(s1, shift));
    }
    if (x + 16 <= width) {
      const __m256i s0 =
          _mm256_loadu_si256((const __m256i *)(src + (size_t)x * 2));
      _mm256_storeu_si256((__m256i *)(dst + (size_t)x * 2),
                          _mm256_sll_epi16(s0, shift));
      x += 16;
    }
    if (x + 8 <= width) {
      const __m128i s0 =
          _mm_loadu_si128((const __m128i *)(src + (size_t)x * 2));
      _mm_storeu_si128((__m128i *)(dst + (size_t)x * 2),
                       _mm_sll_epi16(s0, shift));
      x += 8;
    }
    avm_highbd_upshift_tail(dst, src, x, width, input_shift);
    src += src_stride;
    dst += dst_stride;
  }
}
