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

#include "avm_mem/include/avm_mem_intrnl.h"

void *avm_memset16_avx2(void *dest, int val, size_t length) {
  uint8_t *dst = (uint8_t *)dest;
  const uint16_t v = (uint16_t)val;

  if (length >= 16) {
    const __m256i v256 = _mm256_set1_epi16((short)v);
    uint8_t *const end = dst + length * sizeof(uint16_t);

    if (length >= 64 && (((uintptr_t)dst & 1) == 0)) {
      const size_t align_off = (uintptr_t)dst & 31;
      if (align_off != 0) {
        _mm256_storeu_si256((__m256i *)dst, v256);
        const size_t advance = 32 - align_off;
        dst += advance;
        length -= advance >> 1;
      }
      while (length >= 64) {
        _mm256_store_si256((__m256i *)(dst + 0), v256);
        _mm256_store_si256((__m256i *)(dst + 32), v256);
        _mm256_store_si256((__m256i *)(dst + 64), v256);
        _mm256_store_si256((__m256i *)(dst + 96), v256);
        dst += 128;
        length -= 64;
      }
    } else {
      while (length >= 64) {
        _mm256_storeu_si256((__m256i *)(dst + 0), v256);
        _mm256_storeu_si256((__m256i *)(dst + 32), v256);
        _mm256_storeu_si256((__m256i *)(dst + 64), v256);
        _mm256_storeu_si256((__m256i *)(dst + 96), v256);
        dst += 128;
        length -= 64;
      }
    }
    if (length >= 32) {
      _mm256_storeu_si256((__m256i *)(dst + 0), v256);
      _mm256_storeu_si256((__m256i *)(dst + 32), v256);
      dst += 64;
      length -= 32;
    }
    if (length >= 16) {
      _mm256_storeu_si256((__m256i *)dst, v256);
      length -= 16;
    }
    if (length > 0) {
      _mm256_storeu_si256((__m256i *)(end - 32), v256);
    }
    return dest;
  }

  if (length >= 8) {
    const __m128i v128 = _mm_set1_epi16((short)v);
    _mm_storeu_si128((__m128i *)dst, v128);
    if (length > 8) {
      _mm_storeu_si128((__m128i *)(dst + (length - 8) * sizeof(uint16_t)),
                       v128);
    }
    return dest;
  }

  avm_memset16_small(dst, v, length);
  return dest;
}
