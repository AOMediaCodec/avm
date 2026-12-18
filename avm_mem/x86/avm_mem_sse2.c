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

#include <emmintrin.h>

#include "avm_mem/include/avm_mem_intrnl.h"

void *avm_memset16_sse2(void *dest, int val, size_t length) {
  uint8_t *dst = (uint8_t *)dest;
  const uint16_t v = (uint16_t)val;

  if (length >= 8) {
    const __m128i v128 = _mm_set1_epi16((short)v);
    uint8_t *const end = dst + length * sizeof(uint16_t);

    if (length >= 32 && (((uintptr_t)dst & 1) == 0)) {
      const size_t align_off = (uintptr_t)dst & 15;
      if (align_off != 0) {
        _mm_storeu_si128((__m128i *)dst, v128);
        const size_t advance = 16 - align_off;
        dst += advance;
        length -= advance >> 1;
      }
      while (length >= 32) {
        _mm_store_si128((__m128i *)(dst + 0), v128);
        _mm_store_si128((__m128i *)(dst + 16), v128);
        _mm_store_si128((__m128i *)(dst + 32), v128);
        _mm_store_si128((__m128i *)(dst + 48), v128);
        dst += 64;
        length -= 32;
      }
    } else {
      while (length >= 32) {
        _mm_storeu_si128((__m128i *)(dst + 0), v128);
        _mm_storeu_si128((__m128i *)(dst + 16), v128);
        _mm_storeu_si128((__m128i *)(dst + 32), v128);
        _mm_storeu_si128((__m128i *)(dst + 48), v128);
        dst += 64;
        length -= 32;
      }
    }
    if (length >= 16) {
      _mm_storeu_si128((__m128i *)(dst + 0), v128);
      _mm_storeu_si128((__m128i *)(dst + 16), v128);
      dst += 32;
      length -= 16;
    }
    if (length >= 8) {
      _mm_storeu_si128((__m128i *)dst, v128);
      length -= 8;
    }
    if (length > 0) {
      _mm_storeu_si128((__m128i *)(end - 16), v128);
    }
    return dest;
  }

  avm_memset16_small(dst, v, length);
  return dest;
}
