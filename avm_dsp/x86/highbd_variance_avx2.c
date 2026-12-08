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
#include <immintrin.h>  // AVX2

#include "avm_ports/mem.h"
#include "config/avm_dsp_rtcd.h"
#include "avm_dsp/avm_filter.h"
#include "avm_dsp/x86/synonyms.h"

typedef void (*high_variance_fn_t)(const uint16_t *src, int src_stride,
                                   const uint16_t *ref, int ref_stride,
                                   uint32_t *sse, int *sum, int n);

static AVM_FORCE_INLINE __m256i highbd_add_sse32_to_sse64_avx2(
    __m256i v_sse_64, __m256i v_sse_32, __m256i v_zeros) {
  return _mm256_add_epi64(
      v_sse_64, _mm256_add_epi64(_mm256_unpacklo_epi32(v_sse_32, v_zeros),
                                 _mm256_unpackhi_epi32(v_sse_32, v_zeros)));
}

static AVM_FORCE_INLINE uint64_t highbd_reduce_sum32_sse64_avx2(
    const __m256i v_sum_32, const __m256i v_sse_64, int64_t *sum_out) {
  __m128i v_sum_128 = _mm_add_epi32(_mm256_castsi256_si128(v_sum_32),
                                    _mm256_extracti128_si256(v_sum_32, 1));
  v_sum_128 = _mm_add_epi32(v_sum_128, _mm_srli_si128(v_sum_128, 8));
  v_sum_128 = _mm_add_epi32(v_sum_128, _mm_srli_si128(v_sum_128, 4));

  __m128i v_sse_128 = _mm_add_epi64(_mm256_castsi256_si128(v_sse_64),
                                    _mm256_extracti128_si256(v_sse_64, 1));
  v_sse_128 = _mm_add_epi64(v_sse_128, _mm_srli_si128(v_sse_128, 8));

  *sum_out = (int64_t)_mm_cvtsi128_si32(v_sum_128);
#if ARCH_X86_64
  return (uint64_t)_mm_cvtsi128_si64(v_sse_128);
#else
  uint64_t sse;
  xx_storel_64(&sse, v_sse_128);
  return sse;
#endif
}

static AVM_FORCE_INLINE uint32_t get_variance(uint64_t sse_long, int64_t sum,
                                              int bd, int rshift,
                                              uint32_t *sse) {
  if (bd > 8) {
    const int shift = bd - 8;
    *sse = (uint32_t)ROUND_POWER_OF_TWO(sse_long, 2 * shift);
    sum = ROUND_POWER_OF_TWO(sum, shift);
  } else {
    *sse = (uint32_t)sse_long;
  }
  const int64_t var = (int64_t)(*sse) - ((sum * sum) >> rshift);
  return (var >= 0) ? (uint32_t)var : 0;
}

void avm_highbd_calc8xNvar_avx2(const uint16_t *src, int src_stride,
                                const uint16_t *ref, int ref_stride,
                                uint32_t *sse, int *sum, int n) {
  __m256i v_sum_d = _mm256_setzero_si256();
  __m256i v_sse_d = _mm256_setzero_si256();
  for (int i = 0; i < n; i += 2) {
    const __m128i v_p_a0 = _mm_loadu_si128((const __m128i *)src);
    const __m128i v_p_a1 = _mm_loadu_si128((const __m128i *)(src + src_stride));
    const __m128i v_p_b0 = _mm_loadu_si128((const __m128i *)ref);
    const __m128i v_p_b1 = _mm_loadu_si128((const __m128i *)(ref + ref_stride));
    __m256i v_p_a = _mm256_castsi128_si256(v_p_a0);
    __m256i v_p_b = _mm256_castsi128_si256(v_p_b0);
    v_p_a = _mm256_inserti128_si256(v_p_a, v_p_a1, 1);
    v_p_b = _mm256_inserti128_si256(v_p_b, v_p_b1, 1);
    const __m256i v_diff = _mm256_sub_epi16(v_p_a, v_p_b);
    const __m256i v_sqrdiff = _mm256_madd_epi16(v_diff, v_diff);
    v_sum_d = _mm256_add_epi16(v_sum_d, v_diff);
    v_sse_d = _mm256_add_epi32(v_sse_d, v_sqrdiff);
    src += src_stride * 2;
    ref += ref_stride * 2;
  }
  __m256i v_sum00 = _mm256_cvtepi16_epi32(_mm256_castsi256_si128(v_sum_d));
  __m256i v_sum01 = _mm256_cvtepi16_epi32(_mm256_extracti128_si256(v_sum_d, 1));
  __m256i v_sum0 = _mm256_add_epi32(v_sum00, v_sum01);
  __m256i v_d_l = _mm256_unpacklo_epi32(v_sum0, v_sse_d);
  __m256i v_d_h = _mm256_unpackhi_epi32(v_sum0, v_sse_d);
  __m256i v_d_lh = _mm256_add_epi32(v_d_l, v_d_h);
  const __m128i v_d0_d = _mm256_castsi256_si128(v_d_lh);
  const __m128i v_d1_d = _mm256_extracti128_si256(v_d_lh, 1);
  __m128i v_d = _mm_add_epi32(v_d0_d, v_d1_d);
  v_d = _mm_add_epi32(v_d, _mm_srli_si128(v_d, 8));
  *sum = _mm_extract_epi32(v_d, 0);
  *sse = _mm_extract_epi32(v_d, 1);
}

// TODO(any): Rewrite this function to make it work for 12-bit input
// Overflows for 12-bit inputs
void avm_highbd_calc16xNvar_avx2(const uint16_t *src, int src_stride,
                                 const uint16_t *ref, int ref_stride,
                                 uint32_t *sse, int *sum, int n) {
  __m256i v_sum_d = _mm256_setzero_si256();
  __m256i v_sse_d = _mm256_setzero_si256();
  const __m256i one = _mm256_set1_epi16(1);
  for (int i = 0; i < n; ++i) {
    const __m256i v_p_a = _mm256_loadu_si256((const __m256i *)src);
    const __m256i v_p_b = _mm256_loadu_si256((const __m256i *)ref);
    const __m256i v_diff = _mm256_sub_epi16(v_p_a, v_p_b);
    const __m256i v_sqrdiff = _mm256_madd_epi16(v_diff, v_diff);
    v_sum_d = _mm256_add_epi16(v_sum_d, v_diff);
    v_sse_d = _mm256_add_epi32(v_sse_d, v_sqrdiff);
    src += src_stride;
    ref += ref_stride;
  }
  __m256i v_sum0 = _mm256_madd_epi16(v_sum_d, one);
  __m256i v_d_l = _mm256_unpacklo_epi32(v_sum0, v_sse_d);
  __m256i v_d_h = _mm256_unpackhi_epi32(v_sum0, v_sse_d);
  __m256i v_d_lh = _mm256_add_epi32(v_d_l, v_d_h);
  const __m128i v_d0_d = _mm256_castsi256_si128(v_d_lh);
  const __m128i v_d1_d = _mm256_extracti128_si256(v_d_lh, 1);
  __m128i v_d = _mm_add_epi32(v_d0_d, v_d1_d);
  v_d = _mm_add_epi32(v_d, _mm_srli_si128(v_d, 8));
  *sum = _mm_extract_epi32(v_d, 0);
  *sse = _mm_extract_epi32(v_d, 1);
}

static AVM_INLINE void avm_highbd_calc4xNvar_avx2(const uint16_t *src,
                                                  int src_stride,
                                                  const uint16_t *ref,
                                                  int ref_stride, int h,
                                                  uint32_t *sse, int *sum) {
  __m256i v_sum_d = _mm256_setzero_si256();
  __m256i v_sse_d = _mm256_setzero_si256();
  const __m256i one = _mm256_set1_epi16(1);
  for (int j = 0; j < h; j += 8) {
    const __m128i a0 = _mm_loadl_epi64((__m128i const *)(src + 0 * src_stride));
    const __m128i a1 = _mm_loadl_epi64((__m128i const *)(src + 1 * src_stride));
    const __m128i a2 = _mm_loadl_epi64((__m128i const *)(src + 2 * src_stride));
    const __m128i a3 = _mm_loadl_epi64((__m128i const *)(src + 3 * src_stride));
    const __m128i a4 = _mm_loadl_epi64((__m128i const *)(src + 4 * src_stride));
    const __m128i a5 = _mm_loadl_epi64((__m128i const *)(src + 5 * src_stride));
    const __m128i a6 = _mm_loadl_epi64((__m128i const *)(src + 6 * src_stride));
    const __m128i a7 = _mm_loadl_epi64((__m128i const *)(src + 7 * src_stride));

    const __m128i b0 = _mm_loadl_epi64((__m128i const *)(ref + 0 * ref_stride));
    const __m128i b1 = _mm_loadl_epi64((__m128i const *)(ref + 1 * ref_stride));
    const __m128i b2 = _mm_loadl_epi64((__m128i const *)(ref + 2 * ref_stride));
    const __m128i b3 = _mm_loadl_epi64((__m128i const *)(ref + 3 * ref_stride));
    const __m128i b4 = _mm_loadl_epi64((__m128i const *)(ref + 4 * ref_stride));
    const __m128i b5 = _mm_loadl_epi64((__m128i const *)(ref + 5 * ref_stride));
    const __m128i b6 = _mm_loadl_epi64((__m128i const *)(ref + 6 * ref_stride));
    const __m128i b7 = _mm_loadl_epi64((__m128i const *)(ref + 7 * ref_stride));

    // a00 a10 a01 a11 a02 a12 a03 a13
    const __m128i u0 = _mm_unpacklo_epi16(a0, a1);
    // a20 a30 a21 a31 a22 a32 a23 a33
    const __m128i u1 = _mm_unpacklo_epi16(a2, a3);
    // a00 a10 a01 a11 a02 a12 a03 a13
    const __m128i u2 = _mm_unpacklo_epi16(a4, a5);
    // a20 a30 a21 a31 a22 a32 a23 a33
    const __m128i u3 = _mm_unpacklo_epi16(a6, a7);

    // b00 b10 b01 b11 b02 b12 b03 b13
    const __m128i u4 = _mm_unpacklo_epi16(b0, b1);
    // b20 b30 b21 b31 b22 b32 b23 b33
    const __m128i u5 = _mm_unpacklo_epi16(b2, b3);
    // b00 b10 b01 b11 b02 b12 b03 b13
    const __m128i u6 = _mm_unpacklo_epi16(b4, b5);
    // b20 b30 b21 b31 b22 b32 b23 b33
    const __m128i u7 = _mm_unpacklo_epi16(b6, b7);

    const __m256i x1 =
        _mm256_insertf128_si256(_mm256_castsi128_si256(u0), u1, 0x1);
    const __m256i x2 =
        _mm256_insertf128_si256(_mm256_castsi128_si256(u2), u3, 0x1);
    const __m256i y1 =
        _mm256_insertf128_si256(_mm256_castsi128_si256(u4), u5, 0x1);
    const __m256i y2 =
        _mm256_insertf128_si256(_mm256_castsi128_si256(u6), u7, 0x1);

    const __m256i v_diff1 = _mm256_sub_epi16(x1, y1);
    const __m256i v_diff2 = _mm256_sub_epi16(x2, y2);

    const __m256i v_sqrdiff1 = _mm256_madd_epi16(v_diff1, v_diff1);
    const __m256i v_sqrdiff2 = _mm256_madd_epi16(v_diff2, v_diff2);

    v_sum_d = _mm256_add_epi16(v_sum_d, _mm256_add_epi16(v_diff1, v_diff2));

    v_sse_d =
        _mm256_add_epi32(v_sse_d, _mm256_add_epi32(v_sqrdiff1, v_sqrdiff2));

    src += 8 * src_stride;
    ref += 8 * ref_stride;
  }
  const __m256i v_sum0 = _mm256_madd_epi16(v_sum_d, one);
  const __m256i v_d_l = _mm256_unpacklo_epi32(v_sum0, v_sse_d);
  const __m256i v_d_h = _mm256_unpackhi_epi32(v_sum0, v_sse_d);
  const __m256i v_d_lh = _mm256_add_epi32(v_d_l, v_d_h);
  const __m128i v_d0_d = _mm256_castsi256_si128(v_d_lh);
  const __m128i v_d1_d = _mm256_extracti128_si256(v_d_lh, 1);
  __m128i v_d = _mm_add_epi32(v_d0_d, v_d1_d);
  v_d = _mm_add_epi32(v_d, _mm_srli_si128(v_d, 8));
  *sum = _mm_extract_epi32(v_d, 0);
  *sse = _mm_extract_epi32(v_d, 1);
}

static AVM_FORCE_INLINE void highbd_variance_avx2(
    const uint16_t *src, int src_stride, const uint16_t *ref, int ref_stride,
    int w, int h, uint64_t *sse, int64_t *sum, high_variance_fn_t var_fn,
    int block_size) {
  int i, j;
  uint64_t sse_long = 0;
  int64_t sum_long = 0;
  const int tmp_h = h < block_size ? h : block_size;
  for (i = 0; i < h; i += tmp_h) {
    for (j = 0; j < w; j += block_size) {
      unsigned int sse0;
      int sum0;
      var_fn(src + src_stride * i + j, src_stride, ref + ref_stride * i + j,
             ref_stride, &sse0, &sum0, tmp_h);
      sse_long += sse0;
      sum_long += sum0;
    }
  }
  *sum = sum_long;
  *sse = sse_long;
}

static AVM_INLINE void highbd_12_variance_avx2(
    const uint16_t *src, int src_stride, const uint16_t *ref, int ref_stride,
    int w, int h, uint32_t *sse, int *sum, high_variance_fn_t var_fn,
    int block_size) {
  uint64_t sse_long = 0;
  int64_t sum_long = 0;

  highbd_variance_avx2(src, src_stride, ref, ref_stride, w, h, &sse_long,
                       &sum_long, var_fn, block_size);

  *sum = (int)ROUND_POWER_OF_TWO(sum_long, 4);
  *sse = (uint32_t)ROUND_POWER_OF_TWO(sse_long, 8);
}

static AVM_INLINE void highbd_10_variance_avx2(
    const uint16_t *src, int src_stride, const uint16_t *ref, int ref_stride,
    int w, int h, uint32_t *sse, int *sum, high_variance_fn_t var_fn,
    int block_size) {
  uint64_t sse_long = 0;
  int64_t sum_long = 0;

  highbd_variance_avx2(src, src_stride, ref, ref_stride, w, h, &sse_long,
                       &sum_long, var_fn, block_size);

  *sum = (int)ROUND_POWER_OF_TWO(sum_long, 2);
  *sse = (uint32_t)ROUND_POWER_OF_TWO(sse_long, 4);
}

static AVM_INLINE void highbd_8_variance_avx2(
    const uint16_t *src, int src_stride, const uint16_t *ref, int ref_stride,
    int w, int h, uint32_t *sse, int *sum, high_variance_fn_t var_fn,
    int block_size) {
  uint64_t sse_long = 0;
  int64_t sum_long = 0;

  highbd_variance_avx2(src, src_stride, ref, ref_stride, w, h, &sse_long,
                       &sum_long, var_fn, block_size);

  *sum = (int)sum_long;
  *sse = (uint32_t)sse_long;
}
// Specialized functions to handle width equal to 4 case.
#define VAR_FN_WD4(h, shift)                                               \
  uint32_t avm_highbd_10_variance4x##h##_avx2(                             \
      const uint16_t *src, int src_stride, const uint16_t *ref,            \
      int ref_stride, uint32_t *sse) {                                     \
    int sum;                                                               \
    avm_highbd_calc4xNvar_avx2(src, src_stride, ref, ref_stride, h, sse,   \
                               &sum);                                      \
    sum = (int)ROUND_POWER_OF_TWO(sum, 2);                                 \
    *sse = (uint32_t)ROUND_POWER_OF_TWO(*sse, 4);                          \
    const int64_t var = (int64_t)(*sse) - (((int64_t)sum * sum) >> shift); \
    return (var >= 0) ? (uint32_t)var : 0;                                 \
  }                                                                        \
  uint32_t avm_highbd_8_variance4x##h##_avx2(                              \
      const uint16_t *src, int src_stride, const uint16_t *ref,            \
      int ref_stride, uint32_t *sse) {                                     \
    int sum;                                                               \
    int64_t var;                                                           \
    avm_highbd_calc4xNvar_avx2(src, src_stride, ref, ref_stride, h, sse,   \
                               &sum);                                      \
    var = (int64_t)(*sse) - (((int64_t)sum * sum) >> shift);               \
    return (var >= 0) ? (uint32_t)var : 0;                                 \
  }

// The 12-bit function is separated out because avm_highbd_calc16x16var_avx2
// currently cannot handle 12-bit inputs
#define VAR_FN_BD12(w, h, block_size, shift)                                   \
  uint32_t avm_highbd_12_variance##w##x##h##_avx2(                             \
      const uint16_t *src, int src_stride, const uint16_t *ref,                \
      int ref_stride, uint32_t *sse) {                                         \
    int sum;                                                                   \
    int64_t var;                                                               \
    highbd_12_variance_avx2(src, src_stride, ref, ref_stride, w, h, sse, &sum, \
                            avm_highbd_calc##block_size##xNvar_avx2,           \
                            block_size);                                       \
    var = (int64_t)(*sse) - (((int64_t)sum * sum) >> shift);                   \
    return (var >= 0) ? (uint32_t)var : 0;                                     \
  }

#define VAR_FN(w, h, block_size, shift)                                        \
  uint32_t avm_highbd_10_variance##w##x##h##_avx2(                             \
      const uint16_t *src, int src_stride, const uint16_t *ref,                \
      int ref_stride, uint32_t *sse) {                                         \
    int sum;                                                                   \
    int64_t var;                                                               \
    highbd_10_variance_avx2(src, src_stride, ref, ref_stride, w, h, sse, &sum, \
                            avm_highbd_calc##block_size##xNvar_avx2,           \
                            block_size);                                       \
    var = (int64_t)(*sse) - (((int64_t)sum * sum) >> shift);                   \
    return (var >= 0) ? (uint32_t)var : 0;                                     \
  }                                                                            \
  uint32_t avm_highbd_8_variance##w##x##h##_avx2(                              \
      const uint16_t *src, int src_stride, const uint16_t *ref,                \
      int ref_stride, uint32_t *sse) {                                         \
    int sum;                                                                   \
    int64_t var;                                                               \
    highbd_8_variance_avx2(src, src_stride, ref, ref_stride, w, h, sse, &sum,  \
                           avm_highbd_calc##block_size##xNvar_avx2,            \
                           block_size);                                        \
    var = (int64_t)(*sse) - (((int64_t)sum * sum) >> shift);                   \
    return (var >= 0) ? (uint32_t)var : 0;                                     \
  }

VAR_FN(256, 256, 16, 16);
VAR_FN(256, 128, 16, 15);
VAR_FN(128, 256, 16, 15);
VAR_FN(128, 128, 16, 14);
VAR_FN(128, 64, 16, 13);
VAR_FN(64, 128, 16, 13);
VAR_FN(64, 64, 16, 12);
VAR_FN(64, 32, 16, 11);
VAR_FN(32, 64, 16, 11);
VAR_FN(32, 32, 16, 10);
VAR_FN(32, 16, 16, 9);
VAR_FN(16, 32, 16, 9);
VAR_FN(16, 16, 16, 8);
VAR_FN(16, 8, 16, 7);
VAR_FN(8, 8, 8, 6);

VAR_FN(8, 32, 8, 8);
VAR_FN(32, 8, 16, 8);
VAR_FN(16, 64, 16, 10);
VAR_FN(64, 16, 16, 10);
VAR_FN(8, 16, 8, 7);
VAR_FN(16, 4, 16, 6);
VAR_FN(8, 4, 8, 5);
VAR_FN_WD4(16, 6);
VAR_FN_WD4(8, 5);
VAR_FN(64, 8, 16, 9);
VAR_FN(8, 64, 8, 9);
VAR_FN(64, 4, 16, 8);
VAR_FN(32, 4, 16, 7);
VAR_FN_WD4(64, 8);
VAR_FN_WD4(32, 7);

VAR_FN_BD12(256, 256, 8, 16);
VAR_FN_BD12(256, 128, 8, 15);
VAR_FN_BD12(128, 256, 8, 15);
VAR_FN_BD12(128, 128, 8, 14);
VAR_FN_BD12(128, 64, 8, 13);
VAR_FN_BD12(64, 128, 8, 13);
VAR_FN_BD12(64, 64, 8, 12);
VAR_FN_BD12(64, 32, 8, 11);
VAR_FN_BD12(32, 64, 8, 11);
VAR_FN_BD12(32, 32, 8, 10);
VAR_FN_BD12(32, 16, 8, 9);
VAR_FN_BD12(16, 32, 8, 9);
VAR_FN_BD12(16, 16, 8, 8);
VAR_FN_BD12(16, 8, 8, 7);
VAR_FN_BD12(8, 8, 8, 6);

VAR_FN_BD12(8, 32, 8, 8);
VAR_FN_BD12(32, 8, 8, 8);
VAR_FN_BD12(16, 64, 8, 10);
VAR_FN_BD12(64, 16, 8, 10);
VAR_FN_BD12(8, 16, 8, 7);
VAR_FN_BD12(64, 8, 8, 9);
VAR_FN_BD12(8, 64, 8, 9);
#undef VAR_FN
#undef VAR_FN_BD12

// Reference 2-tap bilinear interpolation for offset (k) in [1, 7], where
// bilinear_filters_2t[k] = {128 - 16 * k, 16 * k} (FILTER_BITS = 7), for two
// adjacent pixels 'a' and 'b' is as follows:
//   pred = ((128 - 16 * k) * a + 16 * k * b + 64) >> 7
//        = ((8 - k) * a + k * b + 4) >> 3          [divide by 16]
//        = (8 * a + (b - a) * k + 4) >> 3          [group by a]
//        = a + (((b - a) * k + 4) >> 3)
static AVM_FORCE_INLINE __m256i highbd_bil_avx2(__m256i v_a, __m256i v_b,
                                                __m256i v_off,
                                                __m256i v_round_const,
                                                int offset) {
  if (offset == 4) {
    return _mm256_avg_epu16(v_a, v_b);
  } else {
    return _mm256_add_epi16(
        v_a, _mm256_srai_epi16(
                 _mm256_add_epi16(
                     _mm256_mullo_epi16(_mm256_sub_epi16(v_b, v_a), v_off),
                     v_round_const),
                 3));
  }
}

static AVM_FORCE_INLINE void highbd_filter_row_bil_avx2(
    const uint16_t *src_next_ptr, const uint16_t *dst_ptr,
    const uint16_t *sec_ptr, __m256i v_x_off, __m256i v_y_off,
    __m256i v_round_const, int xoffset, int yoffset, int has_sec,
    __m256i *v_cur, __m256i *v_sum_16, __m256i *v_sse_32) {
  const __m256i v_src_next_0 =
      _mm256_loadu_si256((const __m256i *)src_next_ptr);
  const __m256i v_next =
      xoffset ? highbd_bil_avx2(
                    v_src_next_0,
                    _mm256_loadu_si256((const __m256i *)(src_next_ptr + 1)),
                    v_x_off, v_round_const, xoffset)
              : v_src_next_0;
  __m256i v_pred =
      yoffset ? highbd_bil_avx2(*v_cur, v_next, v_y_off, v_round_const, yoffset)
              : v_next;
  *v_cur = v_next;
  if (has_sec) {
    v_pred =
        _mm256_avg_epu16(v_pred, _mm256_loadu_si256((const __m256i *)sec_ptr));
  }
  const __m256i v_diff =
      _mm256_sub_epi16(v_pred, _mm256_loadu_si256((const __m256i *)dst_ptr));
  *v_sum_16 = _mm256_add_epi16(*v_sum_16, v_diff);
  *v_sse_32 = _mm256_add_epi32(*v_sse_32, _mm256_madd_epi16(v_diff, v_diff));
}

static AVM_FORCE_INLINE void highbd_filter_block2d_bil_core_avx2(
    const uint16_t *src, int src_stride, int w, int h, int xoffset, int yoffset,
    const uint16_t *dst, int dst_stride, const uint16_t *sec, int has_sec,
    int bd, uint64_t *sse_out, int64_t *sum_out) {
  // Number of pixels that can be summed without overflow for bd = 8, 10, 12:
  // - 16-bit signed sum: floor(INT16_MAX / (2^bd - 1)) -> 128, 32, 8
  // - 32-bit unsigned SSE: floor(UINT32_MAX / (2 * (2^bd - 1)^2)) ->
  //   32768, 2048, 128
  static const int max_rows_to_sum_in_16bit_lut[3] = { 128, 32, 8 };
  static const int max_rows_to_sum_in_32bit_lut[3] = { 32768, 2048, 128 };
  assert(w >= 16 && (w & 15) == 0);
  assert((h & 3) == 0);
  assert(bd == 8 || bd == 10 || bd == 12);
  const int bd_idx = (bd - 8) >> 1;
  const int max_rows_to_sum_in_16bit = max_rows_to_sum_in_16bit_lut[bd_idx];
  const int max_rows_to_sum_in_32bit = max_rows_to_sum_in_32bit_lut[bd_idx];

  const __m256i v_x_off = _mm256_set1_epi16((int16_t)xoffset);
  const __m256i v_y_off = _mm256_set1_epi16((int16_t)yoffset);
  const __m256i v_round_const = _mm256_set1_epi16(4);
  const __m256i v_ones = _mm256_set1_epi16(1);
  const __m256i v_zeros = _mm256_setzero_si256();
  __m256i v_sum_16 = _mm256_setzero_si256();
  __m256i v_sum_32 = _mm256_setzero_si256();
  __m256i v_sse_32 = _mm256_setzero_si256();
  __m256i v_sse_64 = _mm256_setzero_si256();
  int num_rows_in_16bit = 0;
  int num_rows_in_32bit = 0;

  for (int c = 0; c < w; c += 16) {
    const uint16_t *src_ptr = src + c;
    const uint16_t *dst_ptr = dst + c;
    const uint16_t *sec_ptr = has_sec ? sec + c : NULL;
    __m256i v_cur = _mm256_setzero_si256();
    if (yoffset) {
      const __m256i v_src_0 = _mm256_loadu_si256((const __m256i *)src_ptr);
      v_cur = xoffset ? highbd_bil_avx2(
                            v_src_0,
                            _mm256_loadu_si256((const __m256i *)(src_ptr + 1)),
                            v_x_off, v_round_const, xoffset)
                      : v_src_0;
    }
    const uint16_t *src_next_ptr = yoffset ? src_ptr + src_stride : src_ptr;
    for (int r = 0; r < h; r += 4) {
      highbd_filter_row_bil_avx2(src_next_ptr, dst_ptr, sec_ptr, v_x_off,
                                 v_y_off, v_round_const, xoffset, yoffset,
                                 has_sec, &v_cur, &v_sum_16, &v_sse_32);
      highbd_filter_row_bil_avx2(
          src_next_ptr + src_stride, dst_ptr + dst_stride,
          has_sec ? sec_ptr + w : NULL, v_x_off, v_y_off, v_round_const,
          xoffset, yoffset, has_sec, &v_cur, &v_sum_16, &v_sse_32);
      highbd_filter_row_bil_avx2(
          src_next_ptr + 2 * src_stride, dst_ptr + 2 * dst_stride,
          has_sec ? sec_ptr + 2 * w : NULL, v_x_off, v_y_off, v_round_const,
          xoffset, yoffset, has_sec, &v_cur, &v_sum_16, &v_sse_32);
      highbd_filter_row_bil_avx2(
          src_next_ptr + 3 * src_stride, dst_ptr + 3 * dst_stride,
          has_sec ? sec_ptr + 3 * w : NULL, v_x_off, v_y_off, v_round_const,
          xoffset, yoffset, has_sec, &v_cur, &v_sum_16, &v_sse_32);
      src_next_ptr += 4 * src_stride;
      dst_ptr += 4 * dst_stride;
      if (has_sec) sec_ptr += 4 * w;
      num_rows_in_16bit += 4;
      if (num_rows_in_16bit == max_rows_to_sum_in_16bit) {
        num_rows_in_16bit = 0;
        // Upscale 16-bit sum lanes to 32-bit before 16-bit overflow.
        v_sum_32 =
            _mm256_add_epi32(v_sum_32, _mm256_madd_epi16(v_sum_16, v_ones));
        v_sum_16 = _mm256_setzero_si256();
        num_rows_in_32bit += max_rows_to_sum_in_16bit;
        if (num_rows_in_32bit == max_rows_to_sum_in_32bit) {
          num_rows_in_32bit = 0;
          // Upscale 32-bit SSE lanes to 64-bit before 32-bit overflow.
          v_sse_64 =
              highbd_add_sse32_to_sse64_avx2(v_sse_64, v_sse_32, v_zeros);
          v_sse_32 = _mm256_setzero_si256();
        }
      }
    }
  }

  // Upscale remaining 16-bit sum and 32-bit SSE lanes and do one final
  // horizontal reduction (signed 32-bit sum holds up to 256x256 across
  // 8/10/12-bit).
  v_sum_32 = _mm256_add_epi32(v_sum_32, _mm256_madd_epi16(v_sum_16, v_ones));
  v_sse_64 = highbd_add_sse32_to_sse64_avx2(v_sse_64, v_sse_32, v_zeros);
  *sse_out = highbd_reduce_sum32_sse64_avx2(v_sum_32, v_sse_64, sum_out);
}

static AVM_FORCE_INLINE void highbd_filter_block2d_bil_xy_avx2(
    const uint16_t *src, int src_stride, int w, int h, int xoffset, int yoffset,
    const uint16_t *dst, int dst_stride, const uint16_t *sec, int has_sec,
    int bd, uint64_t *sse_out, int64_t *sum_out) {
  if (yoffset == 0) {
    highbd_filter_block2d_bil_core_avx2(src, src_stride, w, h, xoffset, 0, dst,
                                        dst_stride, sec, has_sec, bd, sse_out,
                                        sum_out);
  } else if (yoffset == 4) {
    highbd_filter_block2d_bil_core_avx2(src, src_stride, w, h, xoffset, 4, dst,
                                        dst_stride, sec, has_sec, bd, sse_out,
                                        sum_out);
  } else {
    highbd_filter_block2d_bil_core_avx2(src, src_stride, w, h, xoffset, yoffset,
                                        dst, dst_stride, sec, has_sec, bd,
                                        sse_out, sum_out);
  }
}

static AVM_FORCE_INLINE void highbd_filter_block2d_bil_avx2(
    const uint16_t *src, int src_stride, int w, int h, int xoffset, int yoffset,
    const uint16_t *dst, int dst_stride, const uint16_t *sec, int has_sec,
    int bd, uint64_t *sse_out, int64_t *sum_out) {
  switch (xoffset) {
    case 0:
      highbd_filter_block2d_bil_xy_avx2(src, src_stride, w, h, 0, yoffset, dst,
                                        dst_stride, sec, has_sec, bd, sse_out,
                                        sum_out);
      break;
    case 4:
      highbd_filter_block2d_bil_xy_avx2(src, src_stride, w, h, 4, yoffset, dst,
                                        dst_stride, sec, has_sec, bd, sse_out,
                                        sum_out);
      break;
    default:
      highbd_filter_block2d_bil_xy_avx2(src, src_stride, w, h, xoffset, yoffset,
                                        dst, dst_stride, sec, has_sec, bd,
                                        sse_out, sum_out);
      break;
  }
}

static void highbd_var_filter_block2d_bil_avx2(
    const uint16_t *src, int src_stride, int w, int h, int xoffset, int yoffset,
    const uint16_t *dst, int dst_stride, const uint16_t *sec, int bd,
    uint64_t *sse_out, int64_t *sum_out) {
  if (sec != NULL) {
    highbd_filter_block2d_bil_avx2(src, src_stride, w, h, xoffset, yoffset, dst,
                                   dst_stride, sec, 1, bd, sse_out, sum_out);
  } else {
    highbd_filter_block2d_bil_avx2(src, src_stride, w, h, xoffset, yoffset, dst,
                                   dst_stride, NULL, 0, bd, sse_out, sum_out);
  }
}

#define HIGHBD_SUBPIX_VAR_BD(BD, W, H, rshift)                             \
  uint32_t avm_highbd_##BD##_sub_pixel_variance##W##x##H##_avx2(           \
      const uint16_t *src, int src_stride, int xoffset, int yoffset,       \
      const uint16_t *dst, int dst_stride, uint32_t *sse) {                \
    uint64_t sse_long;                                                     \
    int64_t sum;                                                           \
    highbd_var_filter_block2d_bil_avx2(src, src_stride, W, H, xoffset,     \
                                       yoffset, dst, dst_stride, NULL, BD, \
                                       &sse_long, &sum);                   \
    return get_variance(sse_long, sum, BD, rshift, sse);                   \
  }                                                                        \
  uint32_t avm_highbd_##BD##_sub_pixel_avg_variance##W##x##H##_avx2(       \
      const uint16_t *src, int src_stride, int xoffset, int yoffset,       \
      const uint16_t *dst, int dst_stride, uint32_t *sse,                  \
      const uint16_t *sec) {                                               \
    uint64_t sse_long;                                                     \
    int64_t sum;                                                           \
    highbd_var_filter_block2d_bil_avx2(src, src_stride, W, H, xoffset,     \
                                       yoffset, dst, dst_stride, sec, BD,  \
                                       &sse_long, &sum);                   \
    return get_variance(sse_long, sum, BD, rshift, sse);                   \
  }

#define HIGHBD_SUBPIX_VAR(W, H, rshift)  \
  HIGHBD_SUBPIX_VAR_BD(12, W, H, rshift) \
  HIGHBD_SUBPIX_VAR_BD(10, W, H, rshift) \
  HIGHBD_SUBPIX_VAR_BD(8, W, H, rshift)

HIGHBD_SUBPIX_VAR(256, 256, 16)
HIGHBD_SUBPIX_VAR(256, 128, 15)
HIGHBD_SUBPIX_VAR(128, 256, 15)
HIGHBD_SUBPIX_VAR(128, 128, 14)
HIGHBD_SUBPIX_VAR(128, 64, 13)
HIGHBD_SUBPIX_VAR(64, 128, 13)
HIGHBD_SUBPIX_VAR(64, 64, 12)
HIGHBD_SUBPIX_VAR(64, 32, 11)
HIGHBD_SUBPIX_VAR(32, 64, 11)
HIGHBD_SUBPIX_VAR(32, 32, 10)
HIGHBD_SUBPIX_VAR(32, 16, 9)
HIGHBD_SUBPIX_VAR(16, 32, 9)
HIGHBD_SUBPIX_VAR(16, 16, 8)
HIGHBD_SUBPIX_VAR(16, 8, 7)
HIGHBD_SUBPIX_VAR(64, 16, 10)
HIGHBD_SUBPIX_VAR(16, 64, 10)
HIGHBD_SUBPIX_VAR(32, 8, 8)
HIGHBD_SUBPIX_VAR(16, 4, 6)
HIGHBD_SUBPIX_VAR(32, 4, 7)
HIGHBD_SUBPIX_VAR(64, 8, 9)
HIGHBD_SUBPIX_VAR(64, 4, 8)
#undef HIGHBD_SUBPIX_VAR
#undef HIGHBD_SUBPIX_VAR_BD

uint64_t avm_mse_4xh_16bit_highbd_avx2(uint16_t *dst, int dstride,
                                       uint16_t *src, int sstride, int h) {
  uint64_t sum = 0;
  __m128i reg0_4x16, reg1_4x16, reg2_4x16, reg3_4x16;
  __m256i src0_8x16, src1_8x16, src_16x16;
  __m256i dst0_8x16, dst1_8x16, dst_16x16;
  __m256i res0_4x64, res1_4x64, res2_4x64, res3_4x64;
  __m256i sub_result;
  const __m256i zeros = _mm256_broadcastsi128_si256(_mm_setzero_si128());
  __m256i square_result = _mm256_broadcastsi128_si256(_mm_setzero_si128());
  for (int i = 0; i < h; i += 4) {
    reg0_4x16 = _mm_loadl_epi64((__m128i const *)(&dst[(i + 0) * dstride]));
    reg1_4x16 = _mm_loadl_epi64((__m128i const *)(&dst[(i + 1) * dstride]));
    reg2_4x16 = _mm_loadl_epi64((__m128i const *)(&dst[(i + 2) * dstride]));
    reg3_4x16 = _mm_loadl_epi64((__m128i const *)(&dst[(i + 3) * dstride]));
    dst0_8x16 =
        _mm256_castsi128_si256(_mm_unpacklo_epi64(reg0_4x16, reg1_4x16));
    dst1_8x16 =
        _mm256_castsi128_si256(_mm_unpacklo_epi64(reg2_4x16, reg3_4x16));
    dst_16x16 = _mm256_permute2x128_si256(dst0_8x16, dst1_8x16, 0x20);

    reg0_4x16 = _mm_loadl_epi64((__m128i const *)(&src[(i + 0) * sstride]));
    reg1_4x16 = _mm_loadl_epi64((__m128i const *)(&src[(i + 1) * sstride]));
    reg2_4x16 = _mm_loadl_epi64((__m128i const *)(&src[(i + 2) * sstride]));
    reg3_4x16 = _mm_loadl_epi64((__m128i const *)(&src[(i + 3) * sstride]));
    src0_8x16 =
        _mm256_castsi128_si256(_mm_unpacklo_epi64(reg0_4x16, reg1_4x16));
    src1_8x16 =
        _mm256_castsi128_si256(_mm_unpacklo_epi64(reg2_4x16, reg3_4x16));
    src_16x16 = _mm256_permute2x128_si256(src0_8x16, src1_8x16, 0x20);

    sub_result = _mm256_abs_epi16(_mm256_sub_epi16(src_16x16, dst_16x16));

    src_16x16 = _mm256_unpacklo_epi16(sub_result, zeros);
    dst_16x16 = _mm256_unpackhi_epi16(sub_result, zeros);

    src_16x16 = _mm256_madd_epi16(src_16x16, src_16x16);
    dst_16x16 = _mm256_madd_epi16(dst_16x16, dst_16x16);

    res0_4x64 = _mm256_unpacklo_epi32(src_16x16, zeros);
    res1_4x64 = _mm256_unpackhi_epi32(src_16x16, zeros);
    res2_4x64 = _mm256_unpacklo_epi32(dst_16x16, zeros);
    res3_4x64 = _mm256_unpackhi_epi32(dst_16x16, zeros);

    square_result = _mm256_add_epi64(
        square_result,
        _mm256_add_epi64(
            _mm256_add_epi64(_mm256_add_epi64(res0_4x64, res1_4x64), res2_4x64),
            res3_4x64));
  }
  const __m128i sum_2x64 =
      _mm_add_epi64(_mm256_castsi256_si128(square_result),
                    _mm256_extracti128_si256(square_result, 1));
  const __m128i sum_1x64 = _mm_add_epi64(sum_2x64, _mm_srli_si128(sum_2x64, 8));
  xx_storel_64(&sum, sum_1x64);
  return sum;
}

uint64_t avm_mse_8xh_16bit_highbd_avx2(uint16_t *dst, int dstride,
                                       uint16_t *src, int sstride, int h) {
  uint64_t sum = 0;
  __m256i src0_8x16, src1_8x16, src_16x16;
  __m256i dst0_8x16, dst1_8x16, dst_16x16;
  __m256i res0_4x64, res1_4x64, res2_4x64, res3_4x64;
  __m256i sub_result;
  const __m256i zeros = _mm256_broadcastsi128_si256(_mm_setzero_si128());
  __m256i square_result = _mm256_broadcastsi128_si256(_mm_setzero_si128());

  for (int i = 0; i < h; i += 2) {
    dst0_8x16 =
        _mm256_castsi128_si256(_mm_loadu_si128((__m128i *)&dst[i * dstride]));
    dst1_8x16 = _mm256_castsi128_si256(
        _mm_loadu_si128((__m128i *)&dst[(i + 1) * dstride]));
    dst_16x16 = _mm256_permute2x128_si256(dst0_8x16, dst1_8x16, 0x20);

    src0_8x16 =
        _mm256_castsi128_si256(_mm_loadu_si128((__m128i *)&src[i * sstride]));
    src1_8x16 = _mm256_castsi128_si256(
        _mm_loadu_si128((__m128i *)&src[(i + 1) * sstride]));
    src_16x16 = _mm256_permute2x128_si256(src0_8x16, src1_8x16, 0x20);

    sub_result = _mm256_abs_epi16(_mm256_sub_epi16(src_16x16, dst_16x16));

    src_16x16 = _mm256_unpacklo_epi16(sub_result, zeros);
    dst_16x16 = _mm256_unpackhi_epi16(sub_result, zeros);

    src_16x16 = _mm256_madd_epi16(src_16x16, src_16x16);
    dst_16x16 = _mm256_madd_epi16(dst_16x16, dst_16x16);

    res0_4x64 = _mm256_unpacklo_epi32(src_16x16, zeros);
    res1_4x64 = _mm256_unpackhi_epi32(src_16x16, zeros);
    res2_4x64 = _mm256_unpacklo_epi32(dst_16x16, zeros);
    res3_4x64 = _mm256_unpackhi_epi32(dst_16x16, zeros);

    square_result = _mm256_add_epi64(
        square_result,
        _mm256_add_epi64(
            _mm256_add_epi64(_mm256_add_epi64(res0_4x64, res1_4x64), res2_4x64),
            res3_4x64));
  }

  const __m128i sum_2x64 =
      _mm_add_epi64(_mm256_castsi256_si128(square_result),
                    _mm256_extracti128_si256(square_result, 1));
  const __m128i sum_1x64 = _mm_add_epi64(sum_2x64, _mm_srli_si128(sum_2x64, 8));
  xx_storel_64(&sum, sum_1x64);
  return sum;
}

uint64_t avm_mse_wxh_16bit_highbd_avx2(uint16_t *dst, int dstride,
                                       uint16_t *src, int sstride, int w,
                                       int h) {
  assert((w == 8 || w == 4) && (h == 8 || h == 4) &&
         "w=8/4 and h=8/4 must satisfy");
  switch (w) {
    case 4: return avm_mse_4xh_16bit_highbd_avx2(dst, dstride, src, sstride, h);
    case 8: return avm_mse_8xh_16bit_highbd_avx2(dst, dstride, src, sstride, h);
    default: assert(0 && "unsupported width"); return -1;
  }
}

static AVM_FORCE_INLINE void highbd_comp_avg_pred_64(const uint16_t *src,
                                                     uint16_t *dst) {
  __m256i pred0[4], pred1[4];
  pred0[0] = _mm256_loadu_si256((const __m256i *)(src + 0 * 16));
  pred0[1] = _mm256_loadu_si256((const __m256i *)(src + 1 * 16));
  pred0[2] = _mm256_loadu_si256((const __m256i *)(src + 2 * 16));
  pred0[3] = _mm256_loadu_si256((const __m256i *)(src + 3 * 16));

  pred1[0] = _mm256_loadu_si256((const __m256i *)(dst + 0 * 16));
  pred1[1] = _mm256_loadu_si256((const __m256i *)(dst + 1 * 16));
  pred1[2] = _mm256_loadu_si256((const __m256i *)(dst + 2 * 16));
  pred1[3] = _mm256_loadu_si256((const __m256i *)(dst + 3 * 16));

  _mm256_storeu_si256((__m256i *)(dst + 0 * 16),
                      _mm256_avg_epu16(pred0[0], pred1[0]));
  _mm256_storeu_si256((__m256i *)(dst + 1 * 16),
                      _mm256_avg_epu16(pred0[1], pred1[1]));
  _mm256_storeu_si256((__m256i *)(dst + 2 * 16),
                      _mm256_avg_epu16(pred0[2], pred1[2]));
  _mm256_storeu_si256((__m256i *)(dst + 3 * 16),
                      _mm256_avg_epu16(pred0[3], pred1[3]));
}

static AVM_FORCE_INLINE void highbd_comp_avg_pred_128(const uint16_t *src,
                                                      uint16_t *dst) {
  __m256i pred0[8], pred1[8];
  pred0[0] = _mm256_loadu_si256((const __m256i *)(src + 0 * 16));
  pred0[1] = _mm256_loadu_si256((const __m256i *)(src + 1 * 16));
  pred0[2] = _mm256_loadu_si256((const __m256i *)(src + 2 * 16));
  pred0[3] = _mm256_loadu_si256((const __m256i *)(src + 3 * 16));
  pred0[4] = _mm256_loadu_si256((const __m256i *)(src + 4 * 16));
  pred0[5] = _mm256_loadu_si256((const __m256i *)(src + 5 * 16));
  pred0[6] = _mm256_loadu_si256((const __m256i *)(src + 6 * 16));
  pred0[7] = _mm256_loadu_si256((const __m256i *)(src + 7 * 16));

  pred1[0] = _mm256_loadu_si256((const __m256i *)(dst + 0 * 16));
  pred1[1] = _mm256_loadu_si256((const __m256i *)(dst + 1 * 16));
  pred1[2] = _mm256_loadu_si256((const __m256i *)(dst + 2 * 16));
  pred1[3] = _mm256_loadu_si256((const __m256i *)(dst + 3 * 16));
  pred1[4] = _mm256_loadu_si256((const __m256i *)(dst + 4 * 16));
  pred1[5] = _mm256_loadu_si256((const __m256i *)(dst + 5 * 16));
  pred1[6] = _mm256_loadu_si256((const __m256i *)(dst + 6 * 16));
  pred1[7] = _mm256_loadu_si256((const __m256i *)(dst + 7 * 16));

  _mm256_storeu_si256((__m256i *)(dst + 0 * 16),
                      _mm256_avg_epu16(pred0[0], pred1[0]));
  _mm256_storeu_si256((__m256i *)(dst + 1 * 16),
                      _mm256_avg_epu16(pred0[1], pred1[1]));
  _mm256_storeu_si256((__m256i *)(dst + 2 * 16),
                      _mm256_avg_epu16(pred0[2], pred1[2]));
  _mm256_storeu_si256((__m256i *)(dst + 3 * 16),
                      _mm256_avg_epu16(pred0[3], pred1[3]));
  _mm256_storeu_si256((__m256i *)(dst + 4 * 16),
                      _mm256_avg_epu16(pred0[4], pred1[4]));
  _mm256_storeu_si256((__m256i *)(dst + 5 * 16),
                      _mm256_avg_epu16(pred0[5], pred1[5]));
  _mm256_storeu_si256((__m256i *)(dst + 6 * 16),
                      _mm256_avg_epu16(pred0[6], pred1[6]));
  _mm256_storeu_si256((__m256i *)(dst + 7 * 16),
                      _mm256_avg_epu16(pred0[7], pred1[7]));
}

static AVM_FORCE_INLINE void highbd_comp_avg_pred_avx2(uint16_t *comp_pred,
                                                       const uint16_t *pred,
                                                       int width, int height) {
  assert(!(width * height & 15));
  int h = height;
  if (width == 4) {
    do {
      const __m256i pred0 = _mm256_loadu_si256((const __m256i *)comp_pred);
      const __m256i pred1 = _mm256_loadu_si256((const __m256i *)pred);
      _mm256_storeu_si256((__m256i *)comp_pred, _mm256_avg_epu16(pred0, pred1));
      comp_pred += 16;
      pred += 16;
      h -= 4;
    } while (h);
  } else if (width == 8) {
    do {
      __m256i pred0[2], pred1[2];
      pred0[0] = _mm256_loadu_si256((const __m256i *)comp_pred);
      pred0[1] = _mm256_loadu_si256((const __m256i *)(comp_pred + 16));
      pred1[0] = _mm256_loadu_si256((const __m256i *)pred);
      pred1[1] = _mm256_loadu_si256((const __m256i *)(pred + 16));
      _mm256_storeu_si256((__m256i *)comp_pred,
                          _mm256_avg_epu16(pred0[0], pred1[0]));
      _mm256_storeu_si256((__m256i *)(comp_pred + 16),
                          _mm256_avg_epu16(pred0[1], pred1[1]));
      comp_pred += 32;
      pred += 32;
      h -= 4;
    } while (h);
  } else if (width == 16) {
    do {
      __m256i pred0[2], pred1[2];
      pred0[0] = _mm256_loadu_si256((const __m256i *)comp_pred);
      pred0[1] = _mm256_loadu_si256((const __m256i *)(comp_pred + 16));
      pred1[0] = _mm256_loadu_si256((const __m256i *)pred);
      pred1[1] = _mm256_loadu_si256((const __m256i *)(pred + 16));
      _mm256_storeu_si256((__m256i *)comp_pred,
                          _mm256_avg_epu16(pred0[0], pred1[0]));
      _mm256_storeu_si256((__m256i *)(comp_pred + 16),
                          _mm256_avg_epu16(pred0[1], pred1[1]));
      comp_pred += 32;
      pred += 32;
      h -= 2;
    } while (h);
  } else if (width == 32) {
    do {
      __m256i pred0[4], pred1[4];
      pred0[0] = _mm256_loadu_si256((const __m256i *)comp_pred);
      pred0[1] = _mm256_loadu_si256((const __m256i *)(comp_pred + 16));
      pred0[2] = _mm256_loadu_si256((const __m256i *)(comp_pred + 32));
      pred0[3] = _mm256_loadu_si256((const __m256i *)(comp_pred + 48));
      pred1[0] = _mm256_loadu_si256((const __m256i *)pred);
      pred1[1] = _mm256_loadu_si256((const __m256i *)(pred + 16));
      pred1[2] = _mm256_loadu_si256((const __m256i *)(pred + 32));
      pred1[3] = _mm256_loadu_si256((const __m256i *)(pred + 48));
      _mm256_storeu_si256((__m256i *)comp_pred,
                          _mm256_avg_epu16(pred0[0], pred1[0]));
      _mm256_storeu_si256((__m256i *)(comp_pred + 16),
                          _mm256_avg_epu16(pred0[1], pred1[1]));
      _mm256_storeu_si256((__m256i *)(comp_pred + 32),
                          _mm256_avg_epu16(pred0[2], pred1[2]));
      _mm256_storeu_si256((__m256i *)(comp_pred + 48),
                          _mm256_avg_epu16(pred0[3], pred1[3]));
      comp_pred += 64;
      pred += 64;
      h -= 2;
    } while (h);
  } else if (width == 64) {
    do {
      highbd_comp_avg_pred_64(pred, comp_pred);
      comp_pred += 64;
      pred += 64;
      highbd_comp_avg_pred_64(pred, comp_pred);
      comp_pred += 64;
      pred += 64;
      h -= 2;
    } while (h);
  } else if (width == 128) {
    do {
      highbd_comp_avg_pred_128(pred, comp_pred);
      comp_pred += 128;
      pred += 128;
      highbd_comp_avg_pred_128(pred, comp_pred);
      comp_pred += 128;
      pred += 128;
      h -= 2;
    } while (h);
  } else if (width == 256) {
    do {
      highbd_comp_avg_pred_128(pred, comp_pred);
      highbd_comp_avg_pred_128(pred + 128, comp_pred + 128);
      comp_pred += 256;
      pred += 256;
      highbd_comp_avg_pred_128(pred, comp_pred);
      highbd_comp_avg_pred_128(pred + 128, comp_pred + 128);
      comp_pred += 256;
      pred += 256;
      h -= 2;
    } while (h);
  }
}

void avm_highbd_comp_avg_upsampled_pred_avx2(
    MACROBLOCKD *xd, const struct AV2Common *const cm, int mi_row, int mi_col,
    const MV *const mv, uint16_t *comp_pred16, const uint16_t *pred, int width,
    int height, int subpel_x_q3, int subpel_y_q3, const uint16_t *ref,
    int ref_stride, int bd, int subpel_search, int is_scaled_ref) {
  avm_highbd_upsampled_pred(xd, cm, mi_row, mi_col, mv, comp_pred16, width,
                            height, subpel_x_q3, subpel_y_q3, ref, ref_stride,
                            bd, subpel_search, is_scaled_ref);
  highbd_comp_avg_pred_avx2(comp_pred16, pred, width, height);
}
