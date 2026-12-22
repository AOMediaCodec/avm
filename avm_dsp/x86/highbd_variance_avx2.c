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
#include <stddef.h>

#include "avm_ports/mem.h"
#include "config/avm_dsp_rtcd.h"
#include "avm_dsp/avm_filter.h"
#include "avm_dsp/x86/synonyms.h"

static AVM_FORCE_INLINE __m256i highbd_add_sse32_to_sse64_avx2(
    __m256i v_sse_64, __m256i v_sse_32, __m256i v_zeros) {
  return _mm256_add_epi64(
      v_sse_64, _mm256_add_epi64(_mm256_unpacklo_epi32(v_sse_32, v_zeros),
                                 _mm256_unpackhi_epi32(v_sse_32, v_zeros)));
}

// Number of SIMD registers that can be summed without overflow for
// bd = 8, 10, 12:
// - 16-bit signed sum: floor(INT16_MAX / (2^bd - 1)) -> 128, 32, 8
// - 32-bit unsigned SSE: floor(UINT32_MAX / (2 * (2^bd - 1)^2)) ->
//   33025, 2052, 128 (rounded down to powers of two: 32768, 2048, 128,
//   matching multiples of the 16-bit limits)
static AVM_FORCE_INLINE int highbd_max_regs_in_16bit(int bd) {
  static const int max_regs_to_sum_in_16bit_lut[3] = { 128, 32, 8 };
  assert(bd == 8 || bd == 10 || bd == 12);
  return max_regs_to_sum_in_16bit_lut[(bd - 8) >> 1];
}

static AVM_FORCE_INLINE int highbd_max_regs_in_32bit(int bd) {
  static const int max_regs_to_sum_in_32bit_lut[3] = { 32768, 2048, 128 };
  assert(bd == 8 || bd == 10 || bd == 12);
  return max_regs_to_sum_in_32bit_lut[(bd - 8) >> 1];
}

static AVM_FORCE_INLINE int highbd_add_sum16_to_sum32_avx2(
    int *num_summed_regs_in_16bit, int bd, __m256i v_ones, __m256i *v_sum_16,
    __m256i *v_sum_32) {
  const int max_regs_to_sum_in_16bit = highbd_max_regs_in_16bit(bd);
  assert(*num_summed_regs_in_16bit <= max_regs_to_sum_in_16bit);
  if (*num_summed_regs_in_16bit == max_regs_to_sum_in_16bit) {
    *num_summed_regs_in_16bit = 0;
    // Upscale 16-bit sum lanes to 32-bit before 16-bit overflow.
    *v_sum_32 =
        _mm256_add_epi32(*v_sum_32, _mm256_madd_epi16(*v_sum_16, v_ones));
    *v_sum_16 = _mm256_setzero_si256();
    return max_regs_to_sum_in_16bit;
  }
  return 0;
}

static AVM_FORCE_INLINE void highbd_add_sum16_sse32_to_sum32_sse64_avx2(
    int *num_summed_regs_in_16bit, int *num_summed_regs_in_32bit, int bd,
    __m256i v_ones, __m256i v_zeros, __m256i *v_sum_16, __m256i *v_sum_32,
    __m256i *v_sse_32, __m256i *v_sse_64) {
  const int max_regs_to_sum_in_32bit = highbd_max_regs_in_32bit(bd);
  const int added_regs = highbd_add_sum16_to_sum32_avx2(
      num_summed_regs_in_16bit, bd, v_ones, v_sum_16, v_sum_32);
  if (added_regs) {
    *num_summed_regs_in_32bit += added_regs;
    assert(*num_summed_regs_in_32bit <= max_regs_to_sum_in_32bit);
    if (*num_summed_regs_in_32bit == max_regs_to_sum_in_32bit) {
      *num_summed_regs_in_32bit = 0;
      // Upscale 32-bit SSE lanes to 64-bit before 32-bit overflow.
      *v_sse_64 = highbd_add_sse32_to_sse64_avx2(*v_sse_64, *v_sse_32, v_zeros);
      *v_sse_32 = _mm256_setzero_si256();
    }
  }
}

static AVM_FORCE_INLINE uint64_t highbd_reduce_sum32_sse32_avx2(
    __m256i v_sum_32, __m256i v_sse_32, int64_t *sum_out) {
  const __m256i v_d_l = _mm256_unpacklo_epi32(v_sum_32, v_sse_32);
  const __m256i v_d_h = _mm256_unpackhi_epi32(v_sum_32, v_sse_32);
  const __m256i v_d_lh = _mm256_add_epi32(v_d_l, v_d_h);
  __m128i v_d = _mm_add_epi32(_mm256_castsi256_si128(v_d_lh),
                              _mm256_extracti128_si256(v_d_lh, 1));
  v_d = _mm_add_epi32(v_d, _mm_srli_si128(v_d, 8));
  *sum_out = (int64_t)_mm_cvtsi128_si32(v_d);
  return (uint32_t)_mm_extract_epi32(v_d, 1);
}

static AVM_FORCE_INLINE uint64_t highbd_reduce_sum32_sse64_avx2(
    __m256i v_sum_32, __m256i v_sse_64, int64_t *sum_out) {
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

static AVM_FORCE_INLINE uint64_t highbd_reduce_sum_sse_avx2(
    __m256i v_sum_16, __m256i v_sum_32, __m256i v_sse_32,
    const __m256i *v_sse_64, int w, int h, int bd, int64_t *sum_out) {
  const __m256i v_ones = _mm256_set1_epi16(1);
  v_sum_32 = _mm256_add_epi32(v_sum_32, _mm256_madd_epi16(v_sum_16, v_ones));
  // Total SSE fits in uint32_t when w * h * (2^bd - 1)^2 <= UINT32_MAX,
  // conservatively w * h <= (65536 >> (2 * (bd - 8))) (all 8-bit, 10-bit
  // <= 64x64, 12-bit <= 16x16).
  if (w * h <= (65536 >> (2 * (bd - 8)))) {
    return highbd_reduce_sum32_sse32_avx2(v_sum_32, v_sse_32, sum_out);
  }
  const __m256i v_zeros = _mm256_setzero_si256();
  const __m256i sse_64 =
      v_sse_64 ? highbd_add_sse32_to_sse64_avx2(*v_sse_64, v_sse_32, v_zeros)
               : _mm256_add_epi64(_mm256_unpacklo_epi32(v_sse_32, v_zeros),
                                  _mm256_unpackhi_epi32(v_sse_32, v_zeros));
  return highbd_reduce_sum32_sse64_avx2(v_sum_32, sse_64, sum_out);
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

static AVM_FORCE_INLINE void highbd_var_row_avx2(__m256i v_src, __m256i v_ref,
                                                 __m256i *v_sum_16,
                                                 __m256i *v_sse_32) {
  const __m256i v_diff = _mm256_sub_epi16(v_src, v_ref);
  *v_sum_16 = _mm256_add_epi16(*v_sum_16, v_diff);
  *v_sse_32 = _mm256_add_epi32(*v_sse_32, _mm256_madd_epi16(v_diff, v_diff));
}

static AVM_FORCE_INLINE void highbd_var_2rows_w8_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_stride, const uint16_t *ref_ptr,
    ptrdiff_t ref_stride, __m256i *v_sum_16, __m256i *v_sse_32) {
  const __m256i v_src = _mm256_inserti128_si256(
      _mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)src_ptr)),
      _mm_loadu_si128((const __m128i *)(src_ptr + src_stride)), 1);
  const __m256i v_ref = _mm256_inserti128_si256(
      _mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)ref_ptr)),
      _mm_loadu_si128((const __m128i *)(ref_ptr + ref_stride)), 1);
  highbd_var_row_avx2(v_src, v_ref, v_sum_16, v_sse_32);
}

static AVM_FORCE_INLINE void highbd_var_4rows_w4_avx2(
    const uint16_t *src_ptr, ptrdiff_t src_stride, const uint16_t *ref_ptr,
    ptrdiff_t ref_stride, __m256i *v_sum_16, __m256i *v_sse_32) {
  const __m128i v_src_0 = _mm_loadl_epi64((const __m128i *)src_ptr);
  const __m128i v_src_1 =
      _mm_loadl_epi64((const __m128i *)(src_ptr + src_stride));
  const __m128i v_src_2 =
      _mm_loadl_epi64((const __m128i *)(src_ptr + 2 * src_stride));
  const __m128i v_src_3 =
      _mm_loadl_epi64((const __m128i *)(src_ptr + 3 * src_stride));
  const __m128i v_ref_0 = _mm_loadl_epi64((const __m128i *)ref_ptr);
  const __m128i v_ref_1 =
      _mm_loadl_epi64((const __m128i *)(ref_ptr + ref_stride));
  const __m128i v_ref_2 =
      _mm_loadl_epi64((const __m128i *)(ref_ptr + 2 * ref_stride));
  const __m128i v_ref_3 =
      _mm_loadl_epi64((const __m128i *)(ref_ptr + 3 * ref_stride));

  const __m256i v_src = _mm256_inserti128_si256(
      _mm256_castsi128_si256(_mm_unpacklo_epi64(v_src_0, v_src_1)),
      _mm_unpacklo_epi64(v_src_2, v_src_3), 1);
  const __m256i v_ref = _mm256_inserti128_si256(
      _mm256_castsi128_si256(_mm_unpacklo_epi64(v_ref_0, v_ref_1)),
      _mm_unpacklo_epi64(v_ref_2, v_ref_3), 1);
  highbd_var_row_avx2(v_src, v_ref, v_sum_16, v_sse_32);
}

static AVM_FORCE_INLINE void highbd_var_block_w4_avx2(
    const uint16_t *src, ptrdiff_t src_stride, const uint16_t *ref,
    ptrdiff_t ref_stride, int h, int bd, uint64_t *sse_out, int64_t *sum_out) {
  assert(h >= 8 && h <= 64 && (h & 7) == 0);

  // Max height is 64 (16 SIMD regs <= 128), so 32-bit SSE never overflows per
  // lane (and total SSE fits in uint32_t for all 8/10/12-bit).
  const int max_regs_16 = highbd_max_regs_in_16bit(bd);
  const int total_regs = (4 * h) >> 4;
  const __m256i v_ones = _mm256_set1_epi16(1);
  __m256i v_sum_16 = _mm256_setzero_si256();
  __m256i v_sum_32 = _mm256_setzero_si256();
  __m256i v_sse_32 = _mm256_setzero_si256();
  int num_summed_regs_in_16bit = 0;

  const uint16_t *src_ptr = src;
  const uint16_t *ref_ptr = ref;
  for (int r = 0; r < h; r += 4) {
    highbd_var_4rows_w4_avx2(src_ptr, src_stride, ref_ptr, ref_stride,
                             &v_sum_16, &v_sse_32);
    src_ptr += 4 * src_stride;
    ref_ptr += 4 * ref_stride;
    if (total_regs > max_regs_16) {
      num_summed_regs_in_16bit += 1;
      highbd_add_sum16_to_sum32_avx2(&num_summed_regs_in_16bit, bd, v_ones,
                                     &v_sum_16, &v_sum_32);
    }
  }

  *sse_out = highbd_reduce_sum_sse_avx2(v_sum_16, v_sum_32, v_sse_32, NULL, 4,
                                        h, bd, sum_out);
}

static AVM_FORCE_INLINE void highbd_var_block_w8_avx2(
    const uint16_t *src, ptrdiff_t src_stride, const uint16_t *ref,
    ptrdiff_t ref_stride, int h, int bd, uint64_t *sse_out, int64_t *sum_out) {
  assert(h >= 4 && h <= 64 && (h & 3) == 0);

  // Max height is 64 (32 SIMD regs <= 128), so 32-bit SSE never overflows per
  // lane during accumulation (12-bit 8x64 widens during final reduction).
  const int max_regs_16 = highbd_max_regs_in_16bit(bd);
  const int total_regs = (8 * h) >> 4;
  const __m256i v_ones = _mm256_set1_epi16(1);
  __m256i v_sum_16 = _mm256_setzero_si256();
  __m256i v_sum_32 = _mm256_setzero_si256();
  __m256i v_sse_32 = _mm256_setzero_si256();
  int num_summed_regs_in_16bit = 0;

  const uint16_t *src_ptr = src;
  const uint16_t *ref_ptr = ref;
  for (int r = 0; r < h; r += 4) {
    highbd_var_2rows_w8_avx2(src_ptr, src_stride, ref_ptr, ref_stride,
                             &v_sum_16, &v_sse_32);
    src_ptr += 2 * src_stride;
    ref_ptr += 2 * ref_stride;
    highbd_var_2rows_w8_avx2(src_ptr, src_stride, ref_ptr, ref_stride,
                             &v_sum_16, &v_sse_32);
    src_ptr += 2 * src_stride;
    ref_ptr += 2 * ref_stride;
    if (total_regs > max_regs_16) {
      num_summed_regs_in_16bit += 2;
      highbd_add_sum16_to_sum32_avx2(&num_summed_regs_in_16bit, bd, v_ones,
                                     &v_sum_16, &v_sum_32);
    }
  }

  *sse_out = highbd_reduce_sum_sse_avx2(v_sum_16, v_sum_32, v_sse_32, NULL, 8,
                                        h, bd, sum_out);
}

static AVM_FORCE_INLINE void highbd_var_block_w_gteq_16_avx2(
    const uint16_t *src, ptrdiff_t src_stride, const uint16_t *ref,
    ptrdiff_t ref_stride, int w, int h, int bd, uint64_t *sse_out,
    int64_t *sum_out) {
  assert(w >= 16 && (w & 15) == 0);
  assert(h >= 4 && (h & 3) == 0);

  const int max_regs_16 = highbd_max_regs_in_16bit(bd);
  const int max_regs_32 = highbd_max_regs_in_32bit(bd);
  const int total_regs = (w * h) >> 4;
  // For w <= 64, process 2 rows per iteration (<= 8 SIMD regs). For w >= 128,
  // process 1 row per iteration in 128-pixel strips (8 SIMD regs) so each
  // iteration stays within max_regs_16 (8 for 12-bit) and AVX2 register
  // capacity without spilling.
  const int row_step = (w > 64) ? 1 : 2;
  const int chunk_w = (w > 128) ? 128 : w;
  const int regs_per_iter = (chunk_w * row_step) >> 4;

  const __m256i v_ones = _mm256_set1_epi16(1);
  const __m256i v_zeros = _mm256_setzero_si256();
  __m256i v_sum_16 = _mm256_setzero_si256();
  __m256i v_sum_32 = _mm256_setzero_si256();
  __m256i v_sse_32 = _mm256_setzero_si256();
  __m256i v_sse_64 = _mm256_setzero_si256();
  int num_summed_regs_in_16bit = 0;
  int num_summed_regs_in_32bit = 0;

  for (int c0 = 0; c0 < w; c0 += chunk_w) {
    const uint16_t *src_ptr = src + c0;
    const uint16_t *ref_ptr = ref + c0;
    for (int r = 0; r < h; r += row_step) {
      for (int c = 0; c < chunk_w; c += 16) {
        highbd_var_row_avx2(_mm256_loadu_si256((const __m256i *)(src_ptr + c)),
                            _mm256_loadu_si256((const __m256i *)(ref_ptr + c)),
                            &v_sum_16, &v_sse_32);
        if (row_step == 2) {
          highbd_var_row_avx2(
              _mm256_loadu_si256((const __m256i *)(src_ptr + src_stride + c)),
              _mm256_loadu_si256((const __m256i *)(ref_ptr + ref_stride + c)),
              &v_sum_16, &v_sse_32);
        }
      }
      if (total_regs > max_regs_16) {
        num_summed_regs_in_16bit += regs_per_iter;
        if (total_regs > max_regs_32) {
          highbd_add_sum16_sse32_to_sum32_sse64_avx2(
              &num_summed_regs_in_16bit, &num_summed_regs_in_32bit, bd, v_ones,
              v_zeros, &v_sum_16, &v_sum_32, &v_sse_32, &v_sse_64);
        } else {
          highbd_add_sum16_to_sum32_avx2(&num_summed_regs_in_16bit, bd, v_ones,
                                         &v_sum_16, &v_sum_32);
        }
      }
      src_ptr += row_step * src_stride;
      ref_ptr += row_step * ref_stride;
    }
  }

  *sse_out = highbd_reduce_sum_sse_avx2(
      v_sum_16, v_sum_32, v_sse_32,
      (total_regs > max_regs_32) ? &v_sse_64 : NULL, w, h, bd, sum_out);
}

static AVM_FORCE_INLINE void highbd_variance_avx2(
    const uint16_t *src, ptrdiff_t src_stride, const uint16_t *ref,
    ptrdiff_t ref_stride, int w, int h, int bd, uint64_t *sse_out,
    int64_t *sum_out) {
  switch (w) {
    case 4:
      highbd_var_block_w4_avx2(src, src_stride, ref, ref_stride, h, bd, sse_out,
                               sum_out);
      break;
    case 8:
      highbd_var_block_w8_avx2(src, src_stride, ref, ref_stride, h, bd, sse_out,
                               sum_out);
      break;
    default:
      highbd_var_block_w_gteq_16_avx2(src, src_stride, ref, ref_stride, w, h,
                                      bd, sse_out, sum_out);
      break;
  }
}

#define HIGHBD_VAR_BD(BD, W, H, rshift)                              \
  uint32_t avm_highbd_##BD##_variance##W##x##H##_avx2(               \
      const uint16_t *src, int src_stride, const uint16_t *ref,      \
      int ref_stride, uint32_t *sse) {                               \
    uint64_t sse_long;                                               \
    int64_t sum;                                                     \
    highbd_variance_avx2(src, src_stride, ref, ref_stride, W, H, BD, \
                         &sse_long, &sum);                           \
    return get_variance(sse_long, sum, BD, rshift, sse);             \
  }

#define HIGHBD_VAR(W, H, rshift)  \
  HIGHBD_VAR_BD(12, W, H, rshift) \
  HIGHBD_VAR_BD(10, W, H, rshift) \
  HIGHBD_VAR_BD(8, W, H, rshift)

HIGHBD_VAR(256, 256, 16)
HIGHBD_VAR(256, 128, 15)
HIGHBD_VAR(128, 256, 15)
HIGHBD_VAR(128, 128, 14)
HIGHBD_VAR(128, 64, 13)
HIGHBD_VAR(64, 128, 13)
HIGHBD_VAR(64, 64, 12)
HIGHBD_VAR(64, 32, 11)
HIGHBD_VAR(32, 64, 11)
HIGHBD_VAR(32, 32, 10)
HIGHBD_VAR(32, 16, 9)
HIGHBD_VAR(16, 32, 9)
HIGHBD_VAR(16, 16, 8)
HIGHBD_VAR(16, 8, 7)
HIGHBD_VAR(8, 16, 7)
HIGHBD_VAR(8, 8, 6)
HIGHBD_VAR(8, 32, 8)
HIGHBD_VAR(32, 8, 8)
HIGHBD_VAR(16, 64, 10)
HIGHBD_VAR(64, 16, 10)
HIGHBD_VAR(64, 8, 9)
HIGHBD_VAR(8, 64, 9)
HIGHBD_VAR(16, 4, 6)
HIGHBD_VAR(8, 4, 5)
HIGHBD_VAR(4, 16, 6)
HIGHBD_VAR(4, 8, 5)
HIGHBD_VAR(64, 4, 8)
HIGHBD_VAR(32, 4, 7)
HIGHBD_VAR(4, 64, 8)
HIGHBD_VAR(4, 32, 7)
#undef HIGHBD_VAR
#undef HIGHBD_VAR_BD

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
  highbd_var_row_avx2(v_pred, _mm256_loadu_si256((const __m256i *)dst_ptr),
                      v_sum_16, v_sse_32);
}

static AVM_FORCE_INLINE void highbd_filter_block2d_bil_core_avx2(
    const uint16_t *src, int src_stride, int w, int h, int xoffset, int yoffset,
    const uint16_t *dst, int dst_stride, const uint16_t *sec, int has_sec,
    int bd, uint64_t *sse_out, int64_t *sum_out) {
  assert(w >= 16 && (w & 15) == 0);
  assert((h & 3) == 0);

  const __m256i v_x_off = _mm256_set1_epi16((int16_t)xoffset);
  const __m256i v_y_off = _mm256_set1_epi16((int16_t)yoffset);
  const __m256i v_round_const = _mm256_set1_epi16(4);
  const __m256i v_ones = _mm256_set1_epi16(1);
  const __m256i v_zeros = _mm256_setzero_si256();
  __m256i v_sum_16 = _mm256_setzero_si256();
  __m256i v_sum_32 = _mm256_setzero_si256();
  __m256i v_sse_32 = _mm256_setzero_si256();
  __m256i v_sse_64 = _mm256_setzero_si256();
  int num_summed_regs_in_16bit = 0;
  int num_summed_regs_in_32bit = 0;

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
      num_summed_regs_in_16bit += 4;
      highbd_add_sum16_sse32_to_sum32_sse64_avx2(
          &num_summed_regs_in_16bit, &num_summed_regs_in_32bit, bd, v_ones,
          v_zeros, &v_sum_16, &v_sum_32, &v_sse_32, &v_sse_64);
    }
  }

  *sse_out = highbd_reduce_sum_sse_avx2(v_sum_16, v_sum_32, v_sse_32, &v_sse_64,
                                        w, h, bd, sum_out);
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

// Computes MSE for 4xh (h in {4, 8}) 16-bit highbd blocks using 128-bit VEX
// ops (avoids YMM/vzeroupper overhead). Exact for |dst - src| <= 32767 (all
// 8/10/12-bit video; madd <= 2*32767^2 <= INT32_MAX, sum <= 4*32767^2 <=
// UINT32_MAX).
static AVM_INLINE uint64_t avm_mse_4xh_16bit_highbd_avx2(uint16_t *dst,
                                                         int dstride,
                                                         uint16_t *src,
                                                         int sstride, int h) {
  const __m128i zeros = _mm_setzero_si128();
  __m128i sum64 = zeros;
  for (int i = 0; i < h; i += 4) {
    const __m128i d0 = _mm_unpacklo_epi64(
        _mm_loadl_epi64((const __m128i *)(&dst[(i + 0) * dstride])),
        _mm_loadl_epi64((const __m128i *)(&dst[(i + 1) * dstride])));
    const __m128i d1 = _mm_unpacklo_epi64(
        _mm_loadl_epi64((const __m128i *)(&dst[(i + 2) * dstride])),
        _mm_loadl_epi64((const __m128i *)(&dst[(i + 3) * dstride])));
    __m128i s0, s1;
    if (sstride == 4) {
      s0 = _mm_loadu_si128((const __m128i *)(&src[i * 4]));
      s1 = _mm_loadu_si128((const __m128i *)(&src[i * 4 + 8]));
    } else {
      s0 = _mm_unpacklo_epi64(
          _mm_loadl_epi64((const __m128i *)(&src[(i + 0) * sstride])),
          _mm_loadl_epi64((const __m128i *)(&src[(i + 1) * sstride])));
      s1 = _mm_unpacklo_epi64(
          _mm_loadl_epi64((const __m128i *)(&src[(i + 2) * sstride])),
          _mm_loadl_epi64((const __m128i *)(&src[(i + 3) * sstride])));
    }
    const __m128i diff0 = _mm_sub_epi16(s0, d0);
    const __m128i diff1 = _mm_sub_epi16(s1, d1);
    const __m128i sq0 = _mm_madd_epi16(diff0, diff0);
    const __m128i sq1 = _mm_madd_epi16(diff1, diff1);
    const __m128i sum32 = _mm_add_epi32(sq0, sq1);
    sum64 =
        _mm_add_epi64(sum64, _mm_add_epi64(_mm_unpacklo_epi32(sum32, zeros),
                                           _mm_unpackhi_epi32(sum32, zeros)));
  }
  const __m128i sum_1x64 = _mm_add_epi64(sum64, _mm_srli_si128(sum64, 8));
  uint64_t sum = 0;
  xx_storel_64(&sum, sum_1x64);
  return sum;
}

static AVM_INLINE uint64_t avm_mse_8xh_16bit_highbd_avx2(uint16_t *dst,
                                                         int dstride,
                                                         uint16_t *src,
                                                         int sstride, int h) {
  const __m256i zeros = _mm256_setzero_si256();
  __m256i square_result = zeros;
  for (int i = 0; i < h; i += 4) {
    const __m256i d01 = _mm256_inserti128_si256(
        _mm256_castsi128_si256(
            _mm_loadu_si128((const __m128i *)(&dst[(i + 0) * dstride]))),
        _mm_loadu_si128((const __m128i *)(&dst[(i + 1) * dstride])), 1);
    const __m256i d23 = _mm256_inserti128_si256(
        _mm256_castsi128_si256(
            _mm_loadu_si128((const __m128i *)(&dst[(i + 2) * dstride]))),
        _mm_loadu_si128((const __m128i *)(&dst[(i + 3) * dstride])), 1);
    __m256i s01, s23;
    if (sstride == 8) {
      s01 = _mm256_loadu_si256((const __m256i *)(&src[i * 8]));
      s23 = _mm256_loadu_si256((const __m256i *)(&src[i * 8 + 16]));
    } else {
      s01 = _mm256_inserti128_si256(
          _mm256_castsi128_si256(
              _mm_loadu_si128((const __m128i *)(&src[(i + 0) * sstride]))),
          _mm_loadu_si128((const __m128i *)(&src[(i + 1) * sstride])), 1);
      s23 = _mm256_inserti128_si256(
          _mm256_castsi128_si256(
              _mm_loadu_si128((const __m128i *)(&src[(i + 2) * sstride]))),
          _mm_loadu_si128((const __m128i *)(&src[(i + 3) * sstride])), 1);
    }
    const __m256i diff01 = _mm256_sub_epi16(s01, d01);
    const __m256i diff23 = _mm256_sub_epi16(s23, d23);
    const __m256i sq01 = _mm256_madd_epi16(diff01, diff01);
    const __m256i sq23 = _mm256_madd_epi16(diff23, diff23);
    const __m256i sum32 = _mm256_add_epi32(sq01, sq23);
    square_result = highbd_add_sse32_to_sse64_avx2(square_result, sum32, zeros);
  }
  const __m128i sum_2x64 =
      _mm_add_epi64(_mm256_castsi256_si128(square_result),
                    _mm256_extracti128_si256(square_result, 1));
  const __m128i sum_1x64 = _mm_add_epi64(sum_2x64, _mm_srli_si128(sum_2x64, 8));
  uint64_t sum = 0;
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
