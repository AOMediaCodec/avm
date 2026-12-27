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
#include <smmintrin.h> /* SSE4.1 */

#include "config/avm_config.h"
#include "config/av2_rtcd.h"
#include "av2/common/idct.h"

void av2_highbd_inv_txfm_add_sse4_1(const tran_low_t *input, uint16_t *dest,
                                    int stride, const TxfmParam *txfm_param) {
  assert(av2_ext_tx_used[txfm_param->tx_set_type][txfm_param->primary_tx_type]);
  inv_txfm_c(input, dest, stride, txfm_param);
}

// 128bit intrinsic implementation of ROUND_POWER_OF_TWO_SIGNED.
static INLINE __m128i round_power_of_two_signed_epi32(__m128i val, int bits) {
  const __m128i v_bias_d = _mm_set1_epi32((1 << bits) >> 1);
  const __m128i v_sign_d = _mm_srai_epi32(val, 31);
  const __m128i v_tmp_d = _mm_add_epi32(_mm_add_epi32(val, v_bias_d), v_sign_d);
  return _mm_srai_epi32(v_tmp_d, bits);
}

// Inverse secondary transform: keeps accumulators in registers (overwriting
// dst directly without requiring zero-init) and skips zero inputs.
void inv_stxfm_sse4_1(tran_low_t *src, tran_low_t *dst,
                      const PREDICTION_MODE mode, const uint8_t stx_idx,
                      const int size, const int bd) {
  assert(stx_idx < STX_TYPES - 1);
  const __m128i max_value = _mm_set1_epi32((1 << (7 + bd)) - 1);
  const __m128i min_value = _mm_set1_epi32(-(1 << (7 + bd)));
  if (size == 0) {
    const int32_t *kernel = ist_4x4_kernel_int32[mode][stx_idx][0];
    __m128i acc[4] = { _mm_setzero_si128(), _mm_setzero_si128(),
                       _mm_setzero_si128(), _mm_setzero_si128() };
    for (int j = 0; j < IST_4x4_HEIGHT; j++, kernel += IST_4x4_WIDTH) {
      const int32_t s = src[j];
      if (s == 0) continue;
      const __m128i vc = _mm_set1_epi32(s);
      for (int k = 0; k < 4; ++k) {
        acc[k] = _mm_add_epi32(
            acc[k],
            _mm_mullo_epi32(
                vc, _mm_loadu_si128((const __m128i *)(kernel + k * 4))));
      }
    }
    for (int k = 0; k < 4; ++k) {
      __m128i tmp = round_power_of_two_signed_epi32(acc[k], 7);
      tmp = _mm_min_epi32(_mm_max_epi32(tmp, min_value), max_value);
      _mm_storeu_si128((__m128i *)(dst + k * 4), tmp);
    }
  } else {
    const int32_t *kernel = ist_8x8_kernel_int32[mode][stx_idx][0];
    const int reduced_height =
        (size == 1) ? IST_8x8_HEIGHT_RED
                    : ((size == 3) ? IST_ADST_NZ_CNT : IST_8x8_HEIGHT);
    __m128i acc[12];
    for (int k = 0; k < 12; ++k) acc[k] = _mm_setzero_si128();
    for (int j = 0; j < reduced_height; j++, kernel += IST_8x8_WIDTH) {
      const int32_t s = src[j];
      if (s == 0) continue;
      const __m128i vc = _mm_set1_epi32(s);
      for (int k = 0; k < 12; ++k) {
        acc[k] = _mm_add_epi32(
            acc[k],
            _mm_mullo_epi32(
                vc, _mm_loadu_si128((const __m128i *)(kernel + k * 4))));
      }
    }
    for (int k = 0; k < 12; ++k) {
      __m128i tmp = round_power_of_two_signed_epi32(acc[k], 7);
      tmp = _mm_min_epi32(_mm_max_epi32(tmp, min_value), max_value);
      _mm_storeu_si128((__m128i *)(dst + k * 4), tmp);
    }
  }
}
