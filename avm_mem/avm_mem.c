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

#include "avm_mem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "include/avm_mem_intrnl.h"
#include "avm/avm_integer.h"

#if CONFIG_RUNTIME_CPU_DETECT && (HAVE_SSE2 || HAVE_AVX2)
#include "avm_ports/avm_once.h"
#include "avm_ports/x86.h"
#endif

#if defined(AVM_MAX_ALLOCABLE_MEMORY)
// Returns 0 in case of overflow of nmemb * size.
static int check_size_argument_overflow(uint64_t nmemb, uint64_t size) {
  const uint64_t total_size = nmemb * size;
  if (nmemb == 0) return 1;
  if (size > AVM_MAX_ALLOCABLE_MEMORY / nmemb) return 0;
  if (total_size != (size_t)total_size) return 0;
  return 1;
}
#endif

static size_t GetAlignedMallocSize(size_t size, size_t align) {
  return size + align - 1 + ADDRESS_STORAGE_SIZE;
}

static size_t *GetMallocAddressLocation(void *const mem) {
  return ((size_t *)mem) - 1;
}

static void SetActualMallocAddress(void *const mem,
                                   const void *const malloc_addr) {
  size_t *const malloc_addr_location = GetMallocAddressLocation(mem);
  *malloc_addr_location = (size_t)malloc_addr;
}

static void *GetActualMallocAddress(void *const mem) {
  const size_t *const malloc_addr_location = GetMallocAddressLocation(mem);
  return (void *)(*malloc_addr_location);
}

void *avm_memalign(size_t align, size_t size) {
  void *x = NULL;
  const size_t aligned_size = GetAlignedMallocSize(size, align);
#if defined(AVM_MAX_ALLOCABLE_MEMORY)
  if (!check_size_argument_overflow(1, aligned_size)) return NULL;
#endif
  void *const addr = malloc(aligned_size);
  if (addr) {
    x = avm_align_addr((unsigned char *)addr + ADDRESS_STORAGE_SIZE, align);
    SetActualMallocAddress(x, addr);
  }
  return x;
}

void *avm_malloc(size_t size) { return avm_memalign(DEFAULT_ALIGNMENT, size); }

void *avm_calloc(size_t num, size_t size) {
  const size_t total_size = num * size;
  void *const x = avm_malloc(total_size);
  if (x) memset(x, 0, total_size);
  return x;
}

void avm_free(void *memblk) {
  if (memblk) {
    void *addr = GetActualMallocAddress(memblk);
    free(addr);
  }
}

void *avm_memset16_c(void *dest, int val, size_t length) {
  uint8_t *dst = (uint8_t *)dest;
  const uint16_t v = (uint16_t)val;
  for (size_t i = 0; i < length; i++) {
    memcpy(dst + i * sizeof(v), &v, sizeof(v));
  }
  return dest;
}

#if CONFIG_RUNTIME_CPU_DETECT && (HAVE_SSE2 || HAVE_AVX2)
typedef void *(*avm_memset16_fn_t)(void *dest, int val, size_t length);

static avm_memset16_fn_t g_memset16_fn = NULL;

static void init_memset16_fn(void) {
  const int caps = x86_simd_caps();
  avm_memset16_fn_t fn = avm_memset16_c;
#if HAVE_SSE2
  if (caps & HAS_SSE2) fn = avm_memset16_sse2;
#endif
#if HAVE_AVX2
  if (caps & HAS_AVX2) fn = avm_memset16_avx2;
#endif
#if defined(__GNUC__) || defined(__clang__)
  __atomic_store_n(&g_memset16_fn, fn, __ATOMIC_RELEASE);
#else
  g_memset16_fn = fn;
#endif
}

static AVM_INLINE avm_memset16_fn_t get_memset16_fn(void) {
#if defined(__GNUC__) || defined(__clang__)
  avm_memset16_fn_t fn = __atomic_load_n(&g_memset16_fn, __ATOMIC_ACQUIRE);
  if (!fn) {
    avm_once(init_memset16_fn);
    fn = __atomic_load_n(&g_memset16_fn, __ATOMIC_ACQUIRE);
  }
  return fn;
#else
  avm_once(init_memset16_fn);
  return g_memset16_fn;
#endif
}
#endif  // CONFIG_RUNTIME_CPU_DETECT && (HAVE_SSE2 || HAVE_AVX2)

void *avm_memset16(void *dest, int val, size_t length) {
#if CONFIG_RUNTIME_CPU_DETECT && (HAVE_SSE2 || HAVE_AVX2)
  return get_memset16_fn()(dest, val, length);
#elif HAVE_AVX2
  return avm_memset16_avx2(dest, val, length);
#elif HAVE_SSE2
  return avm_memset16_sse2(dest, val, length);
#else
  return avm_memset16_c(dest, val, length);
#endif
}

void *avm_memset_int16(void *dest, int16_t val, size_t length) {
  return avm_memset16(dest, (uint16_t)val, length);
}
