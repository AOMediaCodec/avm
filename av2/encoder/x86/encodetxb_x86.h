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

#ifndef AVM_AV2_ENCODER_X86_ENCODETXB_X86_H_
#define AVM_AV2_ENCODER_X86_ENCODETXB_X86_H_

#include <assert.h>
#include <emmintrin.h>  // SSE2

#include "avm_ports/mem.h"
#include "av2/common/av2_common_int.h"
#include "av2/common/txb_common.h"

// Shared 64-byte aligned 2D nz_map context LUTs defined in encodetxb_sse2.c.
DECLARE_ALIGNED(64, extern const uint8_t, av2_nz_map_offset_2d_row16[12][16]);
DECLARE_ALIGNED(64, extern const uint8_t, av2_nz_map_clip1_2d_row16[4][16]);
DECLARE_ALIGNED(64, extern const uint8_t, av2_nz_map_clip2_2d_row16[4][16]);
DECLARE_ALIGNED(64, extern const uint8_t, av2_nz_map_offset_2d_row8[64]);
DECLARE_ALIGNED(64, extern const uint8_t, av2_nz_map_clip1_2d_row8[64]);
DECLARE_ALIGNED(64, extern const uint8_t, av2_nz_map_clip2_2d_row8[64]);

// Compute active height/width up to scan[last_idx - 1], since
// coeff_contexts[scan[last_idx]] is set explicitly by set_eob_nz_map_ctx().
static INLINE void get_nz_map_active_bounds(
    const int16_t *const scan, const int last_idx, const int width,
    const int height, const int bwl, const int bhl, const TX_CLASS tx_class,
    int *const active_h, int *const active_w) {
  if (tx_class == TX_CLASS_2D) {
    const int prev_pos = scan[last_idx - 1];
    const int diag = (prev_pos >> bwl) + (prev_pos & (width - 1));
    *active_h = AVMMIN(height, diag + 1);
    *active_w = AVMMIN(width, diag + 1);
  } else if (tx_class == TX_CLASS_VERT) {
    *active_h = ((last_idx - 1) >> bwl) + 1;
    *active_w = width;
  } else {
    *active_h = AVMMIN(height, last_idx);
    *active_w = ((last_idx - 1) >> bhl) + 1;
  }
  assert(*active_h >= 1 && *active_h <= height);
}

static INLINE void set_eob_nz_map_ctx(const int16_t *const scan,
                                      const int last_idx, const int height,
                                      const int bwl,
                                      int8_t *const coeff_contexts) {
  const int pos = scan[last_idx];
  if (last_idx <= (height << bwl) / 8)
    coeff_contexts[pos] = 1;
  else if (last_idx <= (height << bwl) / 4)
    coeff_contexts[pos] = 2;
  else
    coeff_contexts[pos] = 3;
}

// Pack 4 rows of 4 bytes (stride = 4 + TX_PAD_HOR = 8, rows at offsets
// 0, 8, 16, 24) into one XMM register without reading past row +3.
static INLINE __m128i load_4x4_packed_sse2(const uint8_t *const src) {
  const __m128i r01 = _mm_loadu_si128((const __m128i *)src);
  const __m128i r23 = _mm_loadu_si128((const __m128i *)(src + 16));
  return _mm_castps_si128(
      _mm_shuffle_ps(_mm_castsi128_ps(r01), _mm_castsi128_ps(r23), 0x88));
}

// Pack 4 rows of 4 bytes from a left-padded buffer (stride = 4 + TX_PAD_LEFT
// = 8, rows at offsets 4, 12, 20, 28) without reading past row +3.
static INLINE __m128i load_4x4_packed_left_sse2(const uint8_t *const src) {
  const __m128i r01 = _mm_loadu_si128((const __m128i *)src);
  const __m128i r23 = _mm_loadu_si128((const __m128i *)(src + 16));
  return _mm_castps_si128(
      _mm_shuffle_ps(_mm_castsi128_ps(r01), _mm_castsi128_ps(r23), 0xDD));
}

static INLINE __m128i get_coeff_contexts_2d_kernel_sse2(
    const __m128i *const level, __m128i clip1, __m128i clip2) {
  __m128i count = _mm_min_epu8(level[0], clip1);
  count = _mm_add_epi8(count, _mm_min_epu8(level[1], clip1));
  count = _mm_add_epi8(count, _mm_min_epu8(level[2], clip1));
  count = _mm_add_epi8(count, _mm_min_epu8(level[3], clip1));
  count = _mm_add_epi8(count, _mm_min_epu8(level[4], clip1));
  count = _mm_avg_epu8(count, _mm_setzero_si128());
  return _mm_min_epu8(count, clip2);
}

static INLINE void fixup_dc_chroma_2d(const uint8_t *const levels,
                                      const int stride, const int plane,
                                      int8_t *const coeff_contexts) {
  const int m0 = AVMMIN(levels[1], 5) + AVMMIN(levels[stride], 5) +
                 AVMMIN(levels[stride + 1], 5);
  const int offset = (plane == AVM_PLANE_U) ? 0 : 4;
  coeff_contexts[0] = (int8_t)(AVMMIN((m0 + 1) >> 1, 3) + offset);
}

static INLINE void get_4_nz_map_contexts_2d_sse2(const uint8_t *levels,
                                                 const int height,
                                                 const int active_h4,
                                                 int8_t *const coeff_contexts) {
  const int stride = 4 + TX_PAD_HOR;
  const __m128i zero = _mm_setzero_si128();
  __m128i pos_to_offset[3], pos_to_clip1[2], pos_to_clip2[2];
  pos_to_offset[0] =
      _mm_setr_epi8(0, 9, 16, 16, 9, 16, 16, 0, 16, 16, 0, 0, 16, 0, 0, 5);
  pos_to_offset[1] =
      _mm_setr_epi8(0, 0, 5, 5, 0, 5, 5, 10, 5, 5, 10, 10, 5, 10, 10, 10);
  pos_to_offset[2] = _mm_set1_epi8(10);
  pos_to_clip1[0] =
      _mm_setr_epi8(5, 5, 5, 5, 5, 5, 5, 3, 5, 5, 3, 3, 5, 3, 3, 3);
  pos_to_clip1[1] = _mm_set1_epi8(3);
  pos_to_clip2[0] =
      _mm_setr_epi8(8, 6, 4, 4, 6, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4);
  pos_to_clip2[1] = _mm_set1_epi8(4);

  assert(!(active_h4 % 4));
  __m128i cur = load_4x4_packed_sse2(levels);
  if (height == 4) {
    __m128i level[5];
    level[0] = _mm_srli_epi32(cur, 8);
    level[1] = _mm_srli_si128(cur, 4);
    level[2] = _mm_srli_epi32(cur, 16);
    level[3] = _mm_srli_epi32(level[1], 8);
    level[4] = _mm_srli_si128(cur, 8);
    __m128i count = get_coeff_contexts_2d_kernel_sse2(level, pos_to_clip1[0],
                                                      pos_to_clip2[0]);
    _mm_store_si128((__m128i *)coeff_contexts,
                    _mm_add_epi8(count, pos_to_offset[0]));
    return;
  }

  int8_t *cc = coeff_contexts;
  int row = active_h4;
  levels += 4 * stride;
  do {
    const __m128i nxt =
        (row > 4 || active_h4 < height) ? load_4x4_packed_sse2(levels) : zero;
    __m128i level[5];
    level[0] = _mm_srli_epi32(cur, 8);
    level[1] = _mm_or_si128(_mm_srli_si128(cur, 4), _mm_slli_si128(nxt, 12));
    level[2] = _mm_srli_epi32(cur, 16);
    level[3] = _mm_srli_epi32(level[1], 8);
    level[4] = _mm_or_si128(_mm_srli_si128(cur, 8), _mm_slli_si128(nxt, 8));
    __m128i count = get_coeff_contexts_2d_kernel_sse2(level, pos_to_clip1[0],
                                                      pos_to_clip2[0]);
    _mm_store_si128((__m128i *)cc, _mm_add_epi8(count, pos_to_offset[0]));
    cur = nxt;
    levels += 4 * stride;
    pos_to_offset[0] = pos_to_offset[1];
    pos_to_offset[1] = pos_to_offset[2];
    pos_to_clip1[0] = pos_to_clip1[1];
    pos_to_clip2[0] = pos_to_clip2[1];
    cc += 16;
    row -= 4;
  } while (row);
}

static INLINE void get_4_nz_map_contexts_2d_chroma_sse2(
    const uint8_t *levels, const int height, const int active_h4,
    int8_t *const coeff_contexts, const int plane) {
  const int stride = 4 + TX_PAD_HOR;
  const __m128i zero = _mm_setzero_si128();
  const __m128i const_3 = _mm_set1_epi8(3);
  const __m128i pos_to_offset =
      (plane == AVM_PLANE_U) ? zero : _mm_set1_epi8(4);

  assert(!(active_h4 % 4));
  const uint8_t *const lv_base = levels;
  __m128i cur = _mm_min_epu8(load_4x4_packed_sse2(levels), const_3);
  int8_t *cc = coeff_contexts;
  int row = active_h4;
  levels += 4 * stride;

  do {
    const __m128i nxt =
        (row > 4 || active_h4 < height)
            ? _mm_min_epu8(load_4x4_packed_sse2(levels), const_3)
            : zero;
    const __m128i sh1 =
        _mm_or_si128(_mm_srli_si128(cur, 4), _mm_slli_si128(nxt, 12));
    __m128i sum = _mm_add_epi8(_mm_srli_epi32(cur, 8), sh1);
    sum = _mm_add_epi8(sum, _mm_srli_epi32(sh1, 8));
    __m128i count = _mm_min_epu8(_mm_avg_epu8(sum, zero), const_3);
    _mm_store_si128((__m128i *)cc, _mm_add_epi8(count, pos_to_offset));
    cur = nxt;
    levels += 4 * stride;
    cc += 16;
    row -= 4;
  } while (row);

  fixup_dc_chroma_2d(lv_base, stride, plane, coeff_contexts);
}

static INLINE void get_4_nz_map_contexts_skip_sse2(
    const uint8_t *levels, const int height, int8_t *const coeff_contexts) {
  const int stride = 4 + TX_PAD_LEFT;
  const __m128i const_3 = _mm_set1_epi8(3);
  __m128i prev = _mm_setzero_si128();
  const uint8_t *lv = levels;
  int8_t *cc = coeff_contexts;
  int row = height;
  do {
    const __m128i cur = _mm_min_epu8(load_4x4_packed_left_sse2(lv), const_3);
    const __m128i left = _mm_slli_epi32(cur, 8);
    const __m128i above =
        _mm_or_si128(_mm_slli_si128(cur, 4), _mm_srli_si128(prev, 12));
    _mm_storeu_si128((__m128i *)cc, _mm_add_epi8(left, above));
    prev = cur;
    lv += 4 * stride;
    cc += 16;
    row -= 4;
  } while (row);
}

#endif  // AVM_AV2_ENCODER_X86_ENCODETXB_X86_H_
