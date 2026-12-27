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

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tuple>
#include <vector>

#include "config/av2_rtcd.h"

#include "test/acm_random.h"
#include "test/util.h"
#include "test/av2_txfm_test.h"
#include "test/function_equivalence_test.h"
#include "test/register_state_check.h"
#include "av2/common/av2_txfm.h"
#include "av2/encoder/hybrid_fwd_txfm.h"

using libavm_test::ACMRandom;
using libavm_test::FuncParam;
using libavm_test::FunctionEquivalenceTest;

using std::vector;

namespace {
///////////////////////////////////////////////////////////////
//       unit-test for 'fwd_stxfm'                           //
///////////////////////////////////////////////////////////////

typedef void (*FwdSTxfmFunc)(tran_low_t *src, tran_low_t *dst,
                             const PREDICTION_MODE mode, const uint8_t stx_idx,
                             const int size, const int bd);
typedef FuncParam<FwdSTxfmFunc> FwdSTxfmFuncParam;

class AV2FwdSecTxfmTest : public FunctionEquivalenceTest<FwdSTxfmFunc> {
 public:
  void AV2FwdSecTxfmMatchTest() {
    av2_init_stxfm_kernels();
    const int bd = params_.bit_depth;
    // sb_size 0: 4x4 kernels; 1: 8x8 DCT_DCT reduced; 2: 8x8 DCT; 3: 8x8 ADST.
    // The ADST_ADST kernels live in the sets after the first IST_SET_SIZE.
    for (int sb_size = 0; sb_size < 4; ++sb_size) {
      const int num_sets = (sb_size == 0) ? IST_4x4_SET_SIZE : IST_8x8_SET_SIZE;
      for (int set_id = 0; set_id < num_sets; ++set_id) {
        for (uint8_t stx = 0; stx < STX_TYPES - 1; ++stx) {
          DECLARE_ALIGNED(32, tran_low_t, input[IST_8x8_WIDTH]) = { 0 };
          DECLARE_ALIGNED(32, tran_low_t, output[IST_8x8_HEIGHT]) = { 0 };
          DECLARE_ALIGNED(32, tran_low_t, ref_output[IST_8x8_HEIGHT]) = { 0 };
          const int coeff_range = (1 << (bd + 7)) - 1;
          for (int cnt = 0; cnt < 3; ++cnt) {
            // Fill outputs with non-zero sentinels to verify kernels overwrite
            // dst rather than assuming zero-initialized output buffers.
            for (int r = 0; r < IST_8x8_HEIGHT; ++r) {
              output[r] = ref_output[r] = (r & 1) ? 0x5a5a5a5a : -0x3c3c3c3c;
            }
            if (cnt == 0) {
              for (int r = 0; r < IST_8x8_WIDTH; ++r) {
                input[r] = coeff_range;
              }
            } else if (cnt == 1) {
              for (int r = 0; r < IST_8x8_WIDTH; ++r) {
                input[r] = -coeff_range;
              }
            } else {
              for (int r = 0; r < IST_8x8_WIDTH; ++r) {
                input[r] = rng_(2) ? rng_(coeff_range) : -rng_(coeff_range);
              }
            }
            params_.ref_func(input, ref_output, set_id, stx, sb_size, bd);
            ASM_REGISTER_STATE_CHECK(
                params_.tst_func(input, output, set_id, stx, sb_size, bd));
            int check_rows = (sb_size == 0)   ? IST_4x4_HEIGHT
                             : (sb_size == 1) ? IST_8x8_HEIGHT_RED
                             : (sb_size == 3) ? IST_ADST_NZ_CNT
                                              : IST_8x8_HEIGHT;
            for (int r = 0; r < check_rows; ++r) {
              ASSERT_EQ(ref_output[r], output[r])
                  << "[" << r << "] cnt:" << cnt << " set_id:" << set_id
                  << " stx:" << static_cast<int>(stx) << " sb_size:" << sb_size
                  << " ref_output: " << ref_output[r]
                  << " mod_output: " << output[r];
            }
          }
        }
      }
    }
  }

  void AV2FwdSecTxfmSpeedTest() {
    av2_init_stxfm_kernels();
    const int bd = params_.bit_depth;
    for (int sb_size = 0; sb_size < 4; ++sb_size) {
      DECLARE_ALIGNED(32, tran_low_t, input[IST_8x8_WIDTH]) = { 0 };
      DECLARE_ALIGNED(32, tran_low_t, output[IST_8x8_HEIGHT]) = { 0 };
      const int coeff_range = (1 << (bd + 7)) - 1;
      for (int r = 0; r < IST_8x8_WIDTH; ++r) {
        input[r] = rng_(2) ? rng_(coeff_range) : -rng_(coeff_range);
      }
      avm_usec_timer ref_timer, test_timer;
      const int knum_loops = 100000000;
      avm_usec_timer_start(&ref_timer);
      for (int i = 0; i < knum_loops; ++i) {
        params_.ref_func(input, output, 0, 0, sb_size, bd);
      }
      avm_usec_timer_mark(&ref_timer);
      const int elapsed_time_c =
          static_cast<int>(avm_usec_timer_elapsed(&ref_timer));

      avm_usec_timer_start(&test_timer);
      for (int i = 0; i < knum_loops; ++i) {
        params_.tst_func(input, output, 0, 0, sb_size, bd);
      }
      avm_usec_timer_mark(&test_timer);
      const int elapsed_time_simd =
          static_cast<int>(avm_usec_timer_elapsed(&test_timer));

      printf(
          "sb_size[%d] \t c_time=%d \t simd_time=%d \t "
          "gain=%f \n",
          sb_size, elapsed_time_c, elapsed_time_simd,
          ((1.0 * elapsed_time_c) / elapsed_time_simd));
    }
  }
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(AV2FwdSecTxfmTest);

TEST_P(AV2FwdSecTxfmTest, match) { AV2FwdSecTxfmMatchTest(); }
TEST_P(AV2FwdSecTxfmTest, DISABLED_Speed) { AV2FwdSecTxfmSpeedTest(); }

#if HAVE_SSE4_1
INSTANTIATE_TEST_SUITE_P(
    SSE4_1, AV2FwdSecTxfmTest,
    ::testing::Values(FwdSTxfmFuncParam(fwd_stxfm_c, fwd_stxfm_sse4_1, 8),
                      FwdSTxfmFuncParam(fwd_stxfm_c, fwd_stxfm_sse4_1, 10),
                      FwdSTxfmFuncParam(fwd_stxfm_c, fwd_stxfm_sse4_1, 12)));
#endif  // HAVE_SSE4_1

#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(
    AVX2, AV2FwdSecTxfmTest,
    ::testing::Values(FwdSTxfmFuncParam(fwd_stxfm_c, fwd_stxfm_avx2, 8),
                      FwdSTxfmFuncParam(fwd_stxfm_c, fwd_stxfm_avx2, 10),
                      FwdSTxfmFuncParam(fwd_stxfm_c, fwd_stxfm_avx2, 12)));
#endif  // HAVE_AVX2

#if HAVE_NEON
INSTANTIATE_TEST_SUITE_P(
    NEON, AV2FwdSecTxfmTest,
    ::testing::Values(FwdSTxfmFuncParam(fwd_stxfm_c, fwd_stxfm_neon, 8),
                      FwdSTxfmFuncParam(fwd_stxfm_c, fwd_stxfm_neon, 10),
                      FwdSTxfmFuncParam(fwd_stxfm_c, fwd_stxfm_neon, 12)));
#endif  // HAVE_NEON

///////////////////////////////////////////////////////////////
//       unit-test for 'inv_stxfm'                           //
///////////////////////////////////////////////////////////////

typedef void (*InvSTxfmFunc)(tran_low_t *src, tran_low_t *dst,
                             const PREDICTION_MODE mode, const uint8_t stx_idx,
                             const int size, const int bd);
typedef FuncParam<InvSTxfmFunc> InvSTxfmFuncParam;

class AV2InvSecTxfmTest : public FunctionEquivalenceTest<InvSTxfmFunc> {
 public:
  void AV2InvSecTxfmMatchTest() {
    av2_init_stxfm_kernels();
    const int bd = params_.bit_depth;
    for (int set_id = 0; set_id < IST_SET_SIZE; ++set_id) {
      for (uint8_t stx = 0; stx < STX_TYPES - 1; ++stx) {
        for (int sb_size = 0; sb_size < 4; ++sb_size) {
          DECLARE_ALIGNED(32, tran_low_t, input[IST_8x8_HEIGHT]) = { 0 };
          DECLARE_ALIGNED(32, tran_low_t, output[IST_8x8_WIDTH]) = { 0 };
          DECLARE_ALIGNED(32, tran_low_t, ref_output[IST_8x8_WIDTH]) = { 0 };
          const int coeff_range = ((1 << (bd + 7)) - 1);
          for (int cnt = 0; cnt < 4; ++cnt) {
            // Fill outputs with non-zero sentinels to verify kernels overwrite
            // dst rather than accumulating into a pre-zeroed output buffer.
            for (int r = 0; r < IST_8x8_WIDTH; ++r) {
              output[r] = ref_output[r] = (r & 1) ? 0x5a5a5a5a : -0x3c3c3c3c;
            }
            if (cnt == 0) {
              for (int r = 0; r < IST_8x8_HEIGHT; ++r) {
                input[r] = coeff_range;
              }
            } else if (cnt == 1) {
              for (int r = 0; r < IST_8x8_HEIGHT; ++r) {
                input[r] = -coeff_range;
              }
            } else if (cnt == 2) {
              for (int r = 0; r < IST_8x8_HEIGHT; ++r) {
                input[r] = rng_(2) ? rng_(coeff_range) : -rng_(coeff_range);
              }
            } else {
              // Sparse input with zeros to exercise zero-input skip paths.
              for (int r = 0; r < IST_8x8_HEIGHT; ++r) {
                input[r] = (rng_(4) == 0) ? (rng_(2) ? rng_(coeff_range)
                                                     : -rng_(coeff_range))
                                          : 0;
              }
            }
            params_.ref_func(input, ref_output, set_id, stx, sb_size, bd);
            ASM_REGISTER_STATE_CHECK(
                params_.tst_func(input, output, set_id, stx, sb_size, bd));
            int check_rows = (sb_size == 0) ? IST_4x4_WIDTH : IST_8x8_WIDTH;
            for (int r = 0; r < check_rows; ++r) {
              ASSERT_EQ(ref_output[r], output[r])
                  << "[" << r << "] cnt:" << cnt << " set_id:" << set_id
                  << " stx:" << static_cast<int>(stx) << " sb_size:" << sb_size
                  << " ref_output: " << ref_output[r]
                  << " mod_output: " << output[r];
            }
          }
        }
      }
    }
  }

  void AV2InvSecTxfmSpeedTest() {
    av2_init_stxfm_kernels();
    const int bd = params_.bit_depth;
    for (int sb_size = 0; sb_size < 4; ++sb_size) {
      DECLARE_ALIGNED(32, tran_low_t, input[IST_8x8_HEIGHT]) = { 0 };
      DECLARE_ALIGNED(32, tran_low_t, output[IST_8x8_WIDTH]) = { 0 };
      const int coeff_range = ((1 << (bd + 7)) - 1);
      for (int r = 0; r < IST_8x8_HEIGHT; ++r) {
        input[r] = rng_(2) ? rng_(coeff_range) : -rng_(coeff_range);
      }
      avm_usec_timer ref_timer, test_timer;
      const int knum_loops = 100000000;
      avm_usec_timer_start(&ref_timer);
      for (int i = 0; i < knum_loops; ++i) {
        params_.ref_func(input, output, 0, 0, sb_size, bd);
      }
      avm_usec_timer_mark(&ref_timer);
      const int elapsed_time_c =
          static_cast<int>(avm_usec_timer_elapsed(&ref_timer));

      avm_usec_timer_start(&test_timer);
      for (int i = 0; i < knum_loops; ++i) {
        params_.tst_func(input, output, 0, 0, sb_size, bd);
      }
      avm_usec_timer_mark(&test_timer);
      const int elapsed_time_simd =
          static_cast<int>(avm_usec_timer_elapsed(&test_timer));

      printf(
          "sb_size[%d] \t c_time=%d \t simd_time=%d \t "
          "gain=%f \n",
          sb_size, elapsed_time_c, elapsed_time_simd,
          ((1.0 * elapsed_time_c) / elapsed_time_simd));
    }
  }
};

GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(AV2InvSecTxfmTest);

TEST_P(AV2InvSecTxfmTest, match) { AV2InvSecTxfmMatchTest(); }
TEST_P(AV2InvSecTxfmTest, DISABLED_Speed) { AV2InvSecTxfmSpeedTest(); }

#if HAVE_SSE4_1
INSTANTIATE_TEST_SUITE_P(
    SSE4_1, AV2InvSecTxfmTest,
    ::testing::Values(InvSTxfmFuncParam(inv_stxfm_c, inv_stxfm_sse4_1, 8),
                      InvSTxfmFuncParam(inv_stxfm_c, inv_stxfm_sse4_1, 10),
                      InvSTxfmFuncParam(inv_stxfm_c, inv_stxfm_sse4_1, 12)));
#endif  // HAVE_SSE4_1

#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(
    AVX2, AV2InvSecTxfmTest,
    ::testing::Values(InvSTxfmFuncParam(inv_stxfm_c, inv_stxfm_avx2, 8),
                      InvSTxfmFuncParam(inv_stxfm_c, inv_stxfm_avx2, 10),
                      InvSTxfmFuncParam(inv_stxfm_c, inv_stxfm_avx2, 12)));
#endif  // HAVE_AVX2

#if HAVE_NEON
INSTANTIATE_TEST_SUITE_P(
    NEON, AV2InvSecTxfmTest,
    ::testing::Values(InvSTxfmFuncParam(inv_stxfm_c, inv_stxfm_neon, 8),
                      InvSTxfmFuncParam(inv_stxfm_c, inv_stxfm_neon, 10),
                      InvSTxfmFuncParam(inv_stxfm_c, inv_stxfm_neon, 12)));
#endif  // HAVE_NEON
}  // namespace
