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

#ifndef AVM_AVM_MEM_INCLUDE_AVM_MEM_INTRNL_H_
#define AVM_AVM_MEM_INCLUDE_AVM_MEM_INTRNL_H_

#include <string.h>

#include "avm/avm_integer.h"
#include "config/avm_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ADDRESS_STORAGE_SIZE sizeof(size_t)

#ifndef DEFAULT_ALIGNMENT
#if defined(VXWORKS)
/*default addr alignment to use in calls to avm_* functions other than
  avm_memalign*/
#define DEFAULT_ALIGNMENT 32
#else
#define DEFAULT_ALIGNMENT (2 * sizeof(void *)) /* NOLINT */
#endif
#endif

static AVM_INLINE void avm_memset16_small(uint8_t *dst, uint16_t v,
                                          size_t length) {
  if (length >= 4) {
    const uint32_t v32 = (uint32_t)v | ((uint32_t)v << 16);
    const uint64_t v64 = (uint64_t)v32 | ((uint64_t)v32 << 32);
    memcpy(dst, &v64, sizeof(v64));
    if (length > 4) {
      memcpy(dst + (length - 4) * sizeof(uint16_t), &v64, sizeof(v64));
    }
    return;
  }
  if (length >= 2) {
    const uint32_t v32 = (uint32_t)v | ((uint32_t)v << 16);
    memcpy(dst, &v32, sizeof(v32));
    if (length == 3) {
      memcpy(dst + 2 * sizeof(uint16_t), &v, sizeof(v));
    }
    return;
  }
  if (length == 1) {
    memcpy(dst, &v, sizeof(v));
  }
}

void *avm_memset16_c(void *dest, int val, size_t length);
#if HAVE_SSE2
void *avm_memset16_sse2(void *dest, int val, size_t length);
#endif
#if HAVE_AVX2
void *avm_memset16_avx2(void *dest, int val, size_t length);
#endif

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AVM_MEM_INCLUDE_AVM_MEM_INTRNL_H_
