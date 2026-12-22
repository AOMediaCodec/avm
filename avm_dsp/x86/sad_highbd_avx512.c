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
#include <stddef.h>

#include "config/avm_config.h"
#include "config/avm_dsp_rtcd.h"

#include "avm/avm_integer.h"

#if defined(__GNUC__) && !defined(__clang__)
#define SAD_AVX512_NOINLINE AVM_NOINLINE __attribute__((noclone))
#else
#define SAD_AVX512_NOINLINE AVM_NOINLINE
#endif

static AVM_FORCE_INLINE unsigned int hsum_zmm_epi32(const __m512i *v) {
  const __m256i v256 = _mm256_add_epi32(_mm512_castsi512_si256(*v),
                                        _mm512_extracti64x4_epi64(*v, 1));
  const __m128i v128 = _mm_add_epi32(_mm256_castsi256_si128(v256),
                                     _mm256_extracti128_si256(v256, 1));
  const __m128i s64 = _mm_add_epi32(v128, _mm_srli_si128(v128, 8));
  const __m128i s32 = _mm_add_epi32(s64, _mm_srli_si128(s64, 4));
  return (unsigned int)_mm_cvtsi128_si32(s32);
}

// Horizontally reduces 4 __m256i 32-bit accumulators into res[0..3].
static AVM_FORCE_INLINE void hsum_4d_ymm_epi32(const __m256i y[4],
                                               uint32_t *res) {
  const __m256i t0 = _mm256_unpacklo_epi32(y[0], y[1]);
  const __m256i t1 = _mm256_unpackhi_epi32(y[0], y[1]);
  const __m256i t2 = _mm256_unpacklo_epi32(y[2], y[3]);
  const __m256i t3 = _mm256_unpackhi_epi32(y[2], y[3]);
  const __m256i s01 = _mm256_add_epi32(t0, t1);
  const __m256i s23 = _mm256_add_epi32(t2, t3);
  const __m256i lo = _mm256_unpacklo_epi64(s01, s23);
  const __m256i hi = _mm256_unpackhi_epi64(s01, s23);
  const __m256i sum256 = _mm256_add_epi32(lo, hi);
  const __m128i sum128 = _mm_add_epi32(_mm256_castsi256_si128(sum256),
                                       _mm256_extracti128_si256(sum256, 1));
  _mm_storeu_si128((__m128i *)res, sum128);
}

static AVM_FORCE_INLINE __m512i load_2rows_16_avx512(const uint16_t *p,
                                                     ptrdiff_t stride) {
  const __m256i r0 = _mm256_loadu_si256((const __m256i *)p);
  const __m256i r1 = _mm256_loadu_si256((const __m256i *)(p + stride));
  return _mm512_inserti64x4(_mm512_castsi256_si512(r0), r1, 1);
}

static AVM_FORCE_INLINE __m512i abs_diff_32_avx512(const uint16_t *src,
                                                   const uint16_t *ref,
                                                   const uint16_t *sec,
                                                   ptrdiff_t off, int is_avg) {
  const __m512i s = _mm512_loadu_si512((const __m512i *)(src + off));
  __m512i r = _mm512_loadu_si512((const __m512i *)(ref + off));
  if (is_avg) {
    r = _mm512_avg_epu16(r, _mm512_loadu_si512((const __m512i *)(sec + off)));
  }
  return _mm512_abs_epi16(_mm512_sub_epi16(s, r));
}

// Widens 32 unsigned 16-bit partial sums (each <= 16 * 4095 = 65520 <=
// UINT16_MAX) to 16 32-bit lanes and accumulates into *sad. Uses only L1-light
// 512-bit integer ops (vpandd + vpsrld + vpaddd), avoiding 512-bit vpmaddwd
// turbo-frequency throttling on Intel Xeon processors.
static AVM_FORCE_INLINE void widen_add_zmm_avx512(const __m512i *sum16,
                                                  const __m512i *mask16,
                                                  __m512i *sad) {
  const __m512i lo = _mm512_and_si512(*sum16, *mask16);
  const __m512i hi = _mm512_srli_epi32(*sum16, 16);
  *sad = _mm512_add_epi32(*sad, _mm512_add_epi32(lo, hi));
}

// -----------------------------------------------------------------------------
// Single-reference SAD, SAD-skip, and SAD-avg kernels.
// Unsigned 16-bit ZMM lanes safely sum up to 16 abs-diff vectors
// (16 * 4095 = 65520 <= UINT16_MAX) before widening to 32-bit.
// -----------------------------------------------------------------------------

static AVM_FORCE_INLINE __m512i sad64_row_avx512(const uint16_t *src,
                                                 const uint16_t *ref,
                                                 const uint16_t *sec,
                                                 ptrdiff_t off, int is_avg) {
  const __m512i a0 = abs_diff_32_avx512(src, ref, sec, off, is_avg);
  const __m512i a1 = abs_diff_32_avx512(src, ref, sec, off + 32, is_avg);
  return _mm512_add_epi16(a0, a1);
}

static AVM_FORCE_INLINE __m512i sad128_row_avx512(const uint16_t *src,
                                                  const uint16_t *ref,
                                                  const uint16_t *sec,
                                                  ptrdiff_t off, int is_avg) {
  const __m512i a0 = sad64_row_avx512(src, ref, sec, off, is_avg);
  const __m512i a1 = sad64_row_avx512(src, ref, sec, off + 64, is_avg);
  return _mm512_add_epi16(a0, a1);
}

static AVM_FORCE_INLINE __m512i sad_row_avx512(int w, const uint16_t *src,
                                               const uint16_t *ref,
                                               const uint16_t *sec,
                                               int is_avg) {
  if (w == 32) return abs_diff_32_avx512(src, ref, sec, 0, is_avg);
  if (w == 64) return sad64_row_avx512(src, ref, sec, 0, is_avg);
  if (w == 128) return sad128_row_avx512(src, ref, sec, 0, is_avg);
  return _mm512_add_epi16(sad128_row_avx512(src, ref, sec, 0, is_avg),
                          sad128_row_avx512(src, ref, sec, 128, is_avg));
}

static AVM_FORCE_INLINE unsigned int highbd_sad_core_avx512(
    int w, int h, const uint16_t *src, int src_stride, const uint16_t *ref,
    int ref_stride, const uint16_t *sec, int is_avg) {
  const ptrdiff_t ss = src_stride;
  const ptrdiff_t rs = ref_stride;
  const __m512i mask16 = _mm512_set1_epi32(0x0000FFFF);
  const int step = (w == 256) ? 2 : 4;
  assert(h % step == 0);
  __m512i sad = _mm512_setzero_si512();
  for (int y = 0; y < h; y += step) {
    const __m512i r0 = sad_row_avx512(w, src, ref, sec, is_avg);
    src += ss;
    ref += rs;
    if (is_avg) sec += w;
    const __m512i r1 = sad_row_avx512(w, src, ref, sec, is_avg);
    src += ss;
    ref += rs;
    if (is_avg) sec += w;
    __m512i sum16 = _mm512_add_epi16(r0, r1);
    if (step == 4) {
      const __m512i r2 = sad_row_avx512(w, src, ref, sec, is_avg);
      src += ss;
      ref += rs;
      if (is_avg) sec += w;
      const __m512i r3 = sad_row_avx512(w, src, ref, sec, is_avg);
      src += ss;
      ref += rs;
      if (is_avg) sec += w;
      sum16 = _mm512_add_epi16(sum16, _mm512_add_epi16(r2, r3));
    }
    widen_add_zmm_avx512(&sum16, &mask16, &sad);
  }
  return hsum_zmm_epi32(&sad);
}

static SAD_AVX512_NOINLINE unsigned int highbd_sad16xN_avg_avx512(
    int h, const uint16_t *src, int src_stride, const uint16_t *ref,
    int ref_stride, const uint16_t *sec) {
  const ptrdiff_t ss = src_stride;
  const ptrdiff_t rs = ref_stride;
  const __m512i mask16 = _mm512_set1_epi32(0x0000FFFF);
  assert(h % 8 == 0);
  __m512i sad = _mm512_setzero_si512();
  for (int y = 0; y < h; y += 8) {
    __m512i sum16 = _mm512_setzero_si512();
    for (int k = 0; k < 4; ++k) {
      const __m512i s = load_2rows_16_avx512(src, ss);
      const __m512i r =
          _mm512_avg_epu16(load_2rows_16_avx512(ref, rs),
                           _mm512_loadu_si512((const __m512i *)sec));
      sum16 = _mm512_add_epi16(sum16, _mm512_abs_epi16(_mm512_sub_epi16(s, r)));
      src += 2 * ss;
      ref += 2 * rs;
      sec += 32;
    }
    widen_add_zmm_avx512(&sum16, &mask16, &sad);
  }
  return hsum_zmm_epi32(&sad);
}

#define MAKE_SAD_WRAPPERS(w)                                              \
  static SAD_AVX512_NOINLINE unsigned int highbd_sad##w##xN_avx512(       \
      int h, const uint16_t *src, int src_stride, const uint16_t *ref,    \
      int ref_stride) {                                                   \
    return highbd_sad_core_avx512(w, h, src, src_stride, ref, ref_stride, \
                                  NULL, 0);                               \
  }                                                                       \
  static SAD_AVX512_NOINLINE unsigned int highbd_sad##w##xN_avg_avx512(   \
      int h, const uint16_t *src, int src_stride, const uint16_t *ref,    \
      int ref_stride, const uint16_t *second_pred) {                      \
    return highbd_sad_core_avx512(w, h, src, src_stride, ref, ref_stride, \
                                  second_pred, 1);                        \
  }

MAKE_SAD_WRAPPERS(32)
MAKE_SAD_WRAPPERS(64)
MAKE_SAD_WRAPPERS(128)
MAKE_SAD_WRAPPERS(256)

// -----------------------------------------------------------------------------
// 4-reference SADx4D and SAD-skip-x4D kernels.
// 32xNx4d uses L1-light 512-bit ZMM ops. Wide kernels (w >= 64) use 32-register
// 256-bit EVEX (AVX-512VL) to eliminate AVX2 stack spills on sad_vec[0..3]
// while avoiding 64-byte unaligned split-load / L1-DTLB stalls and turbo
// downclocking on Intel Xeon.
// -----------------------------------------------------------------------------

static SAD_AVX512_NOINLINE void highbd_sad32xNx4d_avx512(
    int h, const uint16_t *src, int src_stride,
    const uint16_t *const ref_array[], int ref_stride, uint32_t *sad_array) {
  const ptrdiff_t ss = src_stride;
  const ptrdiff_t rs = ref_stride;
  const __m512i mask16 = _mm512_set1_epi32(0x0000FFFF);
  const uint16_t *r0 = ref_array[0];
  const uint16_t *r1 = ref_array[1];
  const uint16_t *r2 = ref_array[2];
  const uint16_t *r3 = ref_array[3];
  __m512i sad0 = _mm512_setzero_si512();
  __m512i sad1 = _mm512_setzero_si512();
  __m512i sad2 = _mm512_setzero_si512();
  __m512i sad3 = _mm512_setzero_si512();
  assert(h % 4 == 0);
  for (int y = 0; y < h; y += 4) {
    __m512i s0 = _mm512_setzero_si512();
    __m512i s1 = _mm512_setzero_si512();
    __m512i s2 = _mm512_setzero_si512();
    __m512i s3 = _mm512_setzero_si512();
    for (int k = 0; k < 4; ++k) {
      const __m512i vs = _mm512_loadu_si512((const __m512i *)src);
      s0 = _mm512_add_epi16(s0,
                            _mm512_abs_epi16(_mm512_sub_epi16(
                                vs, _mm512_loadu_si512((const __m512i *)r0))));
      s1 = _mm512_add_epi16(s1,
                            _mm512_abs_epi16(_mm512_sub_epi16(
                                vs, _mm512_loadu_si512((const __m512i *)r1))));
      s2 = _mm512_add_epi16(s2,
                            _mm512_abs_epi16(_mm512_sub_epi16(
                                vs, _mm512_loadu_si512((const __m512i *)r2))));
      s3 = _mm512_add_epi16(s3,
                            _mm512_abs_epi16(_mm512_sub_epi16(
                                vs, _mm512_loadu_si512((const __m512i *)r3))));
      src += ss;
      r0 += rs;
      r1 += rs;
      r2 += rs;
      r3 += rs;
    }
    widen_add_zmm_avx512(&s0, &mask16, &sad0);
    widen_add_zmm_avx512(&s1, &mask16, &sad1);
    widen_add_zmm_avx512(&s2, &mask16, &sad2);
    widen_add_zmm_avx512(&s3, &mask16, &sad3);
  }
  const __m256i y[4] = {
    _mm256_add_epi32(_mm512_castsi512_si256(sad0),
                     _mm512_extracti64x4_epi64(sad0, 1)),
    _mm256_add_epi32(_mm512_castsi512_si256(sad1),
                     _mm512_extracti64x4_epi64(sad1, 1)),
    _mm256_add_epi32(_mm512_castsi512_si256(sad2),
                     _mm512_extracti64x4_epi64(sad2, 1)),
    _mm256_add_epi32(_mm512_castsi512_si256(sad3),
                     _mm512_extracti64x4_epi64(sad3, 1)),
  };
  hsum_4d_ymm_epi32(y, sad_array);
}

static AVM_FORCE_INLINE void load_64_ymm_avx512(const uint16_t *p,
                                                __m256i s[4]) {
  s[0] = _mm256_loadu_si256((const __m256i *)(p));
  s[1] = _mm256_loadu_si256((const __m256i *)(p + 16));
  s[2] = _mm256_loadu_si256((const __m256i *)(p + 32));
  s[3] = _mm256_loadu_si256((const __m256i *)(p + 48));
}

static AVM_FORCE_INLINE __m256i diff64_ref_ymm_avx512(const __m256i s[4],
                                                      const uint16_t *r) {
  const __m256i d0 = _mm256_abs_epi16(
      _mm256_sub_epi16(s[0], _mm256_loadu_si256((const __m256i *)(r))));
  const __m256i d1 = _mm256_abs_epi16(
      _mm256_sub_epi16(s[1], _mm256_loadu_si256((const __m256i *)(r + 16))));
  const __m256i d2 = _mm256_abs_epi16(
      _mm256_sub_epi16(s[2], _mm256_loadu_si256((const __m256i *)(r + 32))));
  const __m256i d3 = _mm256_abs_epi16(
      _mm256_sub_epi16(s[3], _mm256_loadu_si256((const __m256i *)(r + 48))));
  return _mm256_add_epi16(_mm256_add_epi16(d0, d1), _mm256_add_epi16(d2, d3));
}

static AVM_FORCE_INLINE __m256i diff_2x64_ref_ymm_avx512(const __m256i s0[4],
                                                         const __m256i s1[4],
                                                         const uint16_t *r,
                                                         ptrdiff_t step2) {
  return _mm256_add_epi16(diff64_ref_ymm_avx512(s0, r),
                          diff64_ref_ymm_avx512(s1, r + step2));
}

// Processes 8 16-bit vectors per madd (8 * 4095 = 32760 <= INT16_MAX):
// 2 rows x 64 for w == 64, 1 row x 128 for w == 128, and 2 halves for w == 256.
static AVM_FORCE_INLINE void highbd_sad_wide_x4d_core_avx512(
    int w, int h, const uint16_t *src, int src_stride,
    const uint16_t *const ref_array[], int ref_stride, uint32_t *sad_array) {
  const ptrdiff_t ss = src_stride;
  const ptrdiff_t rs = ref_stride;
  const __m256i ones = _mm256_set1_epi16(1);
  const uint16_t *r0 = ref_array[0];
  const uint16_t *r1 = ref_array[1];
  const uint16_t *r2 = ref_array[2];
  const uint16_t *r3 = ref_array[3];
  __m256i sad0 = _mm256_setzero_si256();
  __m256i sad1 = _mm256_setzero_si256();
  __m256i sad2 = _mm256_setzero_si256();
  __m256i sad3 = _mm256_setzero_si256();
  const int y_step = (w == 64) ? 2 : 1;
  const ptrdiff_t s_step2 = (w == 64) ? ss : 64;
  const ptrdiff_t r_step2 = (w == 64) ? rs : 64;
  assert(h % y_step == 0);
  for (int y = h; y > 0; y -= y_step) {
    for (int half = 0; half < w; half += 128) {
      __m256i s0[4], s1[4];
      load_64_ymm_avx512(src + half, s0);
      load_64_ymm_avx512(src + half + s_step2, s1);
      sad0 = _mm256_add_epi32(
          sad0,
          _mm256_madd_epi16(
              diff_2x64_ref_ymm_avx512(s0, s1, r0 + half, r_step2), ones));
      sad1 = _mm256_add_epi32(
          sad1,
          _mm256_madd_epi16(
              diff_2x64_ref_ymm_avx512(s0, s1, r1 + half, r_step2), ones));
      sad2 = _mm256_add_epi32(
          sad2,
          _mm256_madd_epi16(
              diff_2x64_ref_ymm_avx512(s0, s1, r2 + half, r_step2), ones));
      sad3 = _mm256_add_epi32(
          sad3,
          _mm256_madd_epi16(
              diff_2x64_ref_ymm_avx512(s0, s1, r3 + half, r_step2), ones));
    }
    src += y_step * ss;
    r0 += y_step * rs;
    r1 += y_step * rs;
    r2 += y_step * rs;
    r3 += y_step * rs;
  }
  const __m256i sad[4] = { sad0, sad1, sad2, sad3 };
  hsum_4d_ymm_epi32(sad, sad_array);
}

#define MAKE_SAD_WIDE_X4D(w)                                          \
  static SAD_AVX512_NOINLINE void highbd_sad##w##xNx4d_avx512(        \
      int h, const uint16_t *src, int src_stride,                     \
      const uint16_t *const ref_array[], int ref_stride,              \
      uint32_t *sad_array) {                                          \
    highbd_sad_wide_x4d_core_avx512(w, h, src, src_stride, ref_array, \
                                    ref_stride, sad_array);           \
  }

MAKE_SAD_WIDE_X4D(64)
MAKE_SAD_WIDE_X4D(128)
MAKE_SAD_WIDE_X4D(256)

// -----------------------------------------------------------------------------
// Exported RTCD wrappers.
// -----------------------------------------------------------------------------

#define HIGHBD_SAD_AVX512(m, n)                                           \
  unsigned int avm_highbd_sad##m##x##n##_avx512(                          \
      const uint16_t *src, int src_stride, const uint16_t *ref,           \
      int ref_stride) {                                                   \
    return highbd_sad##m##xN_avx512(n, src, src_stride, ref, ref_stride); \
  }

#define HIGHBD_SAD_SKIP_AVX512(m, n)                                        \
  unsigned int avm_highbd_sad_skip_##m##x##n##_avx512(                      \
      const uint16_t *src, int src_stride, const uint16_t *ref,             \
      int ref_stride) {                                                     \
    return 2U * highbd_sad##m##xN_avx512((n) / 2, src, 2 * src_stride, ref, \
                                         2 * ref_stride);                   \
  }

#define HIGHBD_SAD_AVG_AVX512(m, n)                                          \
  unsigned int avm_highbd_sad##m##x##n##_avg_avx512(                         \
      const uint16_t *src, int src_stride, const uint16_t *ref,              \
      int ref_stride, const uint16_t *second_pred) {                         \
    return highbd_sad##m##xN_avg_avx512(n, src, src_stride, ref, ref_stride, \
                                        second_pred);                        \
  }

#define HIGHBD_SAD_X4D_AVX512(m, n)                                           \
  void avm_highbd_sad##m##x##n##x4d_avx512(                                   \
      const uint16_t *src, int src_stride, const uint16_t *const ref_array[], \
      int ref_stride, uint32_t *sad_array) {                                  \
    highbd_sad##m##xNx4d_avx512(n, src, src_stride, ref_array, ref_stride,    \
                                sad_array);                                   \
  }

#define HIGHBD_SAD_SKIP_X4D_AVX512(m, n)                                      \
  void avm_highbd_sad_skip_##m##x##n##x4d_avx512(                             \
      const uint16_t *src, int src_stride, const uint16_t *const ref_array[], \
      int ref_stride, uint32_t *sad_array) {                                  \
    highbd_sad##m##xNx4d_avx512((n) / 2, src, 2 * src_stride, ref_array,      \
                                2 * ref_stride, sad_array);                   \
    const __m128i v = _mm_loadu_si128((const __m128i *)sad_array);            \
    _mm_storeu_si128((__m128i *)sad_array, _mm_slli_epi32(v, 1));             \
  }

#define HIGHBD_SAD_ALL_AVX512(m, n) \
  HIGHBD_SAD_AVX512(m, n)           \
  HIGHBD_SAD_SKIP_AVX512(m, n)      \
  HIGHBD_SAD_AVG_AVX512(m, n)       \
  HIGHBD_SAD_X4D_AVX512(m, n)       \
  HIGHBD_SAD_SKIP_X4D_AVX512(m, n)

HIGHBD_SAD_ALL_AVX512(256, 256)
HIGHBD_SAD_ALL_AVX512(256, 128)
HIGHBD_SAD_ALL_AVX512(128, 256)
HIGHBD_SAD_ALL_AVX512(128, 128)
HIGHBD_SAD_ALL_AVX512(128, 64)
HIGHBD_SAD_ALL_AVX512(64, 128)
HIGHBD_SAD_ALL_AVX512(64, 64)
HIGHBD_SAD_ALL_AVX512(64, 32)
HIGHBD_SAD_ALL_AVX512(64, 16)
HIGHBD_SAD_ALL_AVX512(32, 64)
HIGHBD_SAD_ALL_AVX512(32, 32)
HIGHBD_SAD_ALL_AVX512(32, 16)

HIGHBD_SAD_AVX512(64, 8)
HIGHBD_SAD_AVG_AVX512(64, 8)
HIGHBD_SAD_X4D_AVX512(64, 8)
HIGHBD_SAD_SKIP_X4D_AVX512(64, 8)
HIGHBD_SAD_AVG_AVX512(64, 4)
HIGHBD_SAD_X4D_AVX512(64, 4)
HIGHBD_SAD_SKIP_X4D_AVX512(64, 4)

HIGHBD_SAD_AVX512(32, 8)
HIGHBD_SAD_AVG_AVX512(32, 8)
HIGHBD_SAD_X4D_AVX512(32, 8)
HIGHBD_SAD_SKIP_X4D_AVX512(32, 8)
HIGHBD_SAD_AVG_AVX512(32, 4)
HIGHBD_SAD_X4D_AVX512(32, 4)

HIGHBD_SAD_AVG_AVX512(16, 64)
HIGHBD_SAD_AVG_AVX512(16, 32)
HIGHBD_SAD_AVG_AVX512(16, 16)
HIGHBD_SAD_AVG_AVX512(16, 8)
