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

#include <cstdio>
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "config/avm_config.h"
#include "config/avm_dsp_rtcd.h"
#include "config/av2_rtcd.h"

#include "avm_dsp/avm_dsp_common.h"
#include "avm_mem/avm_mem.h"
#include "avm_ports/avm_timer.h"

#include "av2/common/enums.h"
#include "av2/common/reconinter.h"

#include "test/acm_random.h"
#include "test/function_equivalence_test.h"
#include "test/register_state_check.h"

#define WEDGE_WEIGHT_BITS 6
#define MAX_MASK_VALUE (1 << (WEDGE_WEIGHT_BITS))

using libavm_test::ACMRandom;
using libavm_test::FunctionEquivalenceTest;

namespace {

static const int16_t kInt13Max = (1 << 12) - 1;

//////////////////////////////////////////////////////////////////////////////
// av2_wedge_sse_from_residuals - functionality
//////////////////////////////////////////////////////////////////////////////

class WedgeUtilsSSEFuncTest : public testing::Test {
 protected:
  WedgeUtilsSSEFuncTest() : rng_(ACMRandom::DeterministicSeed()) {}

  static const int kIterations = 1000;

  ACMRandom rng_;
};

static uint64_t sse_from_residuals(const int16_t *r0, const int16_t *r1,
                                   const uint8_t *m, int N) {
  uint64_t acc = 0;
  for (int i = 0; i < N; i++) {
    const int32_t m0 = m[i];
    const int32_t m1 = MAX_MASK_VALUE - m0;
    const int32_t r = m0 * r0[i] + m1 * r1[i];
    acc += r * r;
  }
  return ROUND_POWER_OF_TWO(acc, 2 * WEDGE_WEIGHT_BITS);
}

TEST_F(WedgeUtilsSSEFuncTest, ResidualBlendingMethod) {
  DECLARE_ALIGNED(32, int16_t, r0[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m[MAX_SB_SQUARE]);

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    for (int i = 0; i < MAX_SB_SQUARE; ++i) {
      r1[i] = rng_(2 * INT8_MAX - 2 * INT8_MIN + 1) + 2 * INT8_MIN;
      d[i] = rng_(2 * INT8_MAX - 2 * INT8_MIN + 1) + 2 * INT8_MIN;
      m[i] = rng_(MAX_MASK_VALUE + 1);
    }

    const int N = 64 * (rng_(MAX_SB_SQUARE / 64) + 1);

    for (int i = 0; i < N; i++) r0[i] = r1[i] + d[i];

    const uint64_t ref_res = sse_from_residuals(r0, r1, m, N);
    const uint64_t tst_res = av2_wedge_sse_from_residuals(r1, d, m, N);

    ASSERT_EQ(ref_res, tst_res);
  }
}

//////////////////////////////////////////////////////////////////////////////
// av2_wedge_sse_from_residuals - optimizations
//////////////////////////////////////////////////////////////////////////////

typedef uint64_t (*FSSE)(const int16_t *r1, const int16_t *d, const uint8_t *m,
                         int N);
typedef libavm_test::FuncParam<FSSE> TestFuncsFSSE;

class WedgeUtilsSSEOptTest : public FunctionEquivalenceTest<FSSE> {
 protected:
  static const int kIterations = 10000;
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WedgeUtilsSSEOptTest);

TEST_P(WedgeUtilsSSEOptTest, RandomValues) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m[MAX_SB_SQUARE]);

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    for (int i = 0; i < MAX_SB_SQUARE; ++i) {
      r1[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
      d[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
      m[i] = rng_(MAX_MASK_VALUE + 1);
    }

    const int N = 64 * (rng_(MAX_SB_SQUARE / 64) + 1);

    const uint64_t ref_res = params_.ref_func(r1, d, m, N);
    uint64_t tst_res;
    ASM_REGISTER_STATE_CHECK(tst_res = params_.tst_func(r1, d, m, N));

    ASSERT_EQ(ref_res, tst_res);
  }
}

TEST_P(WedgeUtilsSSEOptTest, ExtremeValues) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m[MAX_SB_SQUARE]);

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    if (rng_(2)) {
      for (int i = 0; i < MAX_SB_SQUARE; ++i) r1[i] = kInt13Max;
    } else {
      for (int i = 0; i < MAX_SB_SQUARE; ++i) r1[i] = -kInt13Max;
    }

    if (rng_(2)) {
      for (int i = 0; i < MAX_SB_SQUARE; ++i) d[i] = kInt13Max;
    } else {
      for (int i = 0; i < MAX_SB_SQUARE; ++i) d[i] = -kInt13Max;
    }

    for (int i = 0; i < MAX_SB_SQUARE; ++i) m[i] = MAX_MASK_VALUE;

    const int N = 64 * (rng_(MAX_SB_SQUARE / 64) + 1);

    const uint64_t ref_res = params_.ref_func(r1, d, m, N);
    uint64_t tst_res;
    ASM_REGISTER_STATE_CHECK(tst_res = params_.tst_func(r1, d, m, N));

    ASSERT_EQ(ref_res, tst_res);
  }
}

TEST_P(WedgeUtilsSSEOptTest, DISABLED_Speed) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m[MAX_SB_SQUARE]);
  constexpr int kNumIters = 100000000;

  for (int i = 0; i < MAX_SB_SQUARE; ++i) {
    r1[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
    d[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
    m[i] = rng_(MAX_MASK_VALUE + 1);
  }

  const int N = 64 * (rng_(MAX_SB_SQUARE / 64) + 1);

  avm_usec_timer ref_timer, test_timer;
  avm_usec_timer_start(&ref_timer);
  for (int iter = 0; iter < kNumIters; ++iter) {
    params_.ref_func(r1, d, m, N);
  }
  avm_usec_timer_mark(&ref_timer);
  const int elapsed_time_c =
      static_cast<int>(avm_usec_timer_elapsed(&ref_timer));

  avm_usec_timer_start(&test_timer);
  for (int iter = 0; iter < kNumIters; ++iter) {
    params_.tst_func(r1, d, m, N);
  }
  avm_usec_timer_mark(&test_timer);
  const int elapsed_time_simd =
      static_cast<int>(avm_usec_timer_elapsed(&test_timer));
  printf(
      "c_time=%d \t simd_time=%d \t "
      "Scaling=%lf \n",
      elapsed_time_c, elapsed_time_simd,
      (static_cast<double>(elapsed_time_c) / elapsed_time_simd));
}

//////////////////////////////////////////////////////////////////////////////
// av2_wedge_sign_from_residuals
//////////////////////////////////////////////////////////////////////////////

typedef int8_t (*FSign)(const int16_t *ds, const uint8_t *m, int N,
                        int64_t limit);
typedef libavm_test::FuncParam<FSign> TestFuncsFSign;

class WedgeUtilsSignOptTest : public FunctionEquivalenceTest<FSign> {
 protected:
  static const int kIterations = 600;
  static const int kMaxSize = 8196;  // Size limited by SIMD implementation.
  // Largest N RandomValues draws.
  static const int kMaxN = 64 * (kMaxSize / 64 - 1);  // 8128

  void SetUp() override {
    FunctionEquivalenceTest<FSign>::SetUp();
    ds_ = static_cast<int16_t *>(avm_memalign(32, kMaxN * sizeof(*ds_)));
    m_ = static_cast<uint8_t *>(avm_memalign(32, kMaxN * sizeof(*m_)));
    r1_ = static_cast<int16_t *>(avm_memalign(32, kMaxN * sizeof(*r1_)));
    d_ = static_cast<int16_t *>(avm_memalign(32, kMaxN * sizeof(*d_)));
    ASSERT_NE(ds_, nullptr);
    ASSERT_NE(m_, nullptr);
    ASSERT_NE(r1_, nullptr);
    ASSERT_NE(d_, nullptr);
  }

  void TearDown() override {
    avm_free(ds_);
    avm_free(m_);
    avm_free(r1_);
    avm_free(d_);
    FunctionEquivalenceTest<FSign>::TearDown();
  }

  int16_t *ds_ = nullptr;
  uint8_t *m_ = nullptr;
  int16_t *r1_ = nullptr;
  int16_t *d_ = nullptr;
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WedgeUtilsSignOptTest);

TEST_P(WedgeUtilsSignOptTest, RandomValues) {
  DECLARE_ALIGNED(32, int16_t, r0[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, ds[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m[MAX_SB_SQUARE]);

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    const int maxN = AVMMIN(kMaxSize, MAX_SB_SQUARE);
    const int N = 64 * (rng_(maxN / 64 - 1) + 1);

    for (int i = 0; i < N; ++i) {
      r0[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
      r1[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
      m[i] = rng_(MAX_MASK_VALUE + 1);
    }

    int64_t limit;
    limit = (int64_t)avm_sum_squares_i16(r0, N);
    limit -= (int64_t)avm_sum_squares_i16(r1, N);
    limit *= (1 << WEDGE_WEIGHT_BITS) / 2;

    for (int i = 0; i < N; i++)
      ds[i] = clamp(r0[i] * r0[i] - r1[i] * r1[i], INT16_MIN, INT16_MAX);

    // Odd iterations put limit at acc - 1, acc or acc + 1, where acc is the
    // exact sum(ds[i] * m[i]), so the result depends on every ds and m read.
    if (iter & 1) {
      int64_t acc = 0;
      for (int i = 0; i < N; ++i) acc += ds[i] * m[i];
      const int j = rng_(3);
      limit = acc - 1 + j;
      ASSERT_EQ(j == 0, params_.ref_func(ds, m, N, limit))
          << "ref: N=" << N << " limit=" << limit;
    }

    const int ref_res = params_.ref_func(ds, m, N, limit);
    int tst_res;
    ASM_REGISTER_STATE_CHECK(tst_res = params_.tst_func(ds, m, N, limit));

    ASSERT_EQ(ref_res, tst_res);
  }
}

TEST_P(WedgeUtilsSignOptTest, ExtremeValues) {
  DECLARE_ALIGNED(32, int16_t, r0[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, ds[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m[MAX_SB_SQUARE]);

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    switch (rng_(4)) {
      case 0:
        for (int i = 0; i < MAX_SB_SQUARE; ++i) {
          r0[i] = 0;
          r1[i] = kInt13Max;
        }
        break;
      case 1:
        for (int i = 0; i < MAX_SB_SQUARE; ++i) {
          r0[i] = kInt13Max;
          r1[i] = 0;
        }
        break;
      case 2:
        for (int i = 0; i < MAX_SB_SQUARE; ++i) {
          r0[i] = 0;
          r1[i] = -kInt13Max;
        }
        break;
      default:
        for (int i = 0; i < MAX_SB_SQUARE; ++i) {
          r0[i] = -kInt13Max;
          r1[i] = 0;
        }
        break;
    }

    for (int i = 0; i < MAX_SB_SQUARE; ++i) m[i] = MAX_MASK_VALUE;

    const int maxN = AVMMIN(kMaxSize, MAX_SB_SQUARE);
    const int N = 64 * (rng_(maxN / 64 - 1) + 1);

    int64_t limit;
    limit = (int64_t)avm_sum_squares_i16(r0, N);
    limit -= (int64_t)avm_sum_squares_i16(r1, N);
    limit *= (1 << WEDGE_WEIGHT_BITS) / 2;

    for (int i = 0; i < N; i++)
      ds[i] = clamp(r0[i] * r0[i] - r1[i] * r1[i], INT16_MIN, INT16_MAX);

    const int ref_res = params_.ref_func(ds, m, N, limit);
    int tst_res;
    ASM_REGISTER_STATE_CHECK(tst_res = params_.tst_func(ds, m, N, limit));

    ASSERT_EQ(ref_res, tst_res);
  }
}

// Extremes at the exact limit: ds all 0 / INT16_MAX / INT16_MIN against m all
// 0 / 64, each call at limit = acc - 1, acc and acc + 1, where acc is the
// exact sum(ds[i] * m[i]). An accumulation error of any size flips one of the
// three results, and the expected 1, 0, 0 pins the strict '>' (the sign is 0
// at equality). N is every wedge block size, 8x8 (64) to 64x64
// (MAX_WEDGE_SQUARE), plus kMaxN (8128), the largest N RandomValues reaches.
// At kMaxN with ds = INT16_MIN and m = 64, each 32-bit lane accumulator of the
// NEON kernel (16 lanes) reaches 508 * -2^21, within int32, but four of them
// summed in 32 bits overflow: the reduction must widen before merging.
TEST_P(WedgeUtilsSignOptTest, ExtremeValuesExactLimit) {
  static const int kN[] = { 64, 128, 256, 512, 1024, 2048, 4096, kMaxN };
  static const int16_t kDs[] = { 0, INT16_MAX, INT16_MIN };
  static const uint8_t kM[] = { 0, MAX_MASK_VALUE };
  static const int kExpected[3] = { 1, 0, 0 };
  for (int N : kN) {
    for (int16_t dv : kDs) {
      for (uint8_t mv : kM) {
        for (int i = 0; i < N; ++i) {
          ds_[i] = dv;
          m_[i] = mv;
        }
        const int64_t acc = static_cast<int64_t>(dv) * mv * N;
        for (int j = 0; j < 3; ++j) {
          const int64_t limit = acc - 1 + j;
          const int ref_res = params_.ref_func(ds_, m_, N, limit);
          int tst_res;
          ASM_REGISTER_STATE_CHECK(tst_res =
                                       params_.tst_func(ds_, m_, N, limit));
          ASSERT_EQ(kExpected[j], ref_res)
              << "ref: N=" << N << " ds=" << dv << " m=" << int{ mv }
              << " limit=" << limit;
          ASSERT_EQ(ref_res, tst_res)
              << "N=" << N << " ds=" << dv << " m=" << int{ mv }
              << " limit=" << limit;
        }
      }
    }
  }
}

TEST_P(WedgeUtilsSignOptTest, DISABLED_Speed) {
  av2_init_wedge_masks();
  // Elements per function and size: about 2^31.
  static const int64_t kElements = int64_t{ 1 } << 31;
  static const BLOCK_SIZE kSizes[] = { BLOCK_8X8, BLOCK_16X16, BLOCK_32X32,
                                       BLOCK_64X64 };
  for (BLOCK_SIZE bsize : kSizes) {
    const int N = block_size_wide[bsize] * block_size_high[bsize];
    for (int i = 0; i < N; ++i) {
      r1_[i] = static_cast<int16_t>(static_cast<int>(rng_(511)) - 255);
      d_[i] = static_cast<int16_t>(static_cast<int>(rng_(511)) - 255);
    }
    const int64_t limit = av2_wedge_init_delta_squares_c(ds_, r1_, d_, N, 8) *
                          (1 << (WEDGE_WEIGHT_BITS - 1));
    const uint8_t *m = av2_get_all_contiguous_soft_mask(
        0, 0, bsize, get_wedge_boundary_type(bsize));
    const int num_iters = static_cast<int>(kElements / N);
    avm_usec_timer ref_timer, test_timer;
    avm_usec_timer_start(&ref_timer);
    for (int iter = 0; iter < num_iters; ++iter) {
      params_.ref_func(ds_, m, N, limit);
    }
    avm_usec_timer_mark(&ref_timer);
    const int elapsed_time_c =
        static_cast<int>(avm_usec_timer_elapsed(&ref_timer));
    avm_usec_timer_start(&test_timer);
    for (int iter = 0; iter < num_iters; ++iter) {
      params_.tst_func(ds_, m, N, limit);
    }
    avm_usec_timer_mark(&test_timer);
    const int elapsed_time_simd =
        static_cast<int>(avm_usec_timer_elapsed(&test_timer));
    printf("N=%4d c_time=%d \t simd_time=%d \t Scaling=%lf \n", N,
           elapsed_time_c, elapsed_time_simd,
           static_cast<double>(elapsed_time_c) / elapsed_time_simd);
  }
}

//////////////////////////////////////////////////////////////////////////////
// av2_wedge_compute_delta_squares
//////////////////////////////////////////////////////////////////////////////

typedef void (*FDS)(int16_t *d, const int16_t *a, const int16_t *b, int N);
typedef libavm_test::FuncParam<FDS> TestFuncsFDS;

class WedgeUtilsDeltaSquaresOptTest : public FunctionEquivalenceTest<FDS> {
 protected:
  static const int kIterations = 10000;
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WedgeUtilsDeltaSquaresOptTest);

TEST_P(WedgeUtilsDeltaSquaresOptTest, RandomValues) {
  DECLARE_ALIGNED(32, int16_t, a[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, b[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d_ref[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d_tst[MAX_SB_SQUARE]);

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    for (int i = 0; i < MAX_SB_SQUARE; ++i) {
      a[i] = rng_.Rand16();
      b[i] = rng_(2 * INT16_MAX + 1) - INT16_MAX;
    }

    const int N = 64 * (rng_(MAX_SB_SQUARE / 64) + 1);

    memset(&d_ref, INT16_MAX, sizeof(d_ref));
    memset(&d_tst, INT16_MAX, sizeof(d_tst));

    params_.ref_func(d_ref, a, b, N);
    ASM_REGISTER_STATE_CHECK(params_.tst_func(d_tst, a, b, N));

    for (int i = 0; i < MAX_SB_SQUARE; ++i) ASSERT_EQ(d_ref[i], d_tst[i]);
  }
}

#if HAVE_SSE2
INSTANTIATE_TEST_SUITE_P(
    SSE2, WedgeUtilsSSEOptTest,
    ::testing::Values(TestFuncsFSSE(av2_wedge_sse_from_residuals_c,
                                    av2_wedge_sse_from_residuals_sse2)));

INSTANTIATE_TEST_SUITE_P(
    SSE2, WedgeUtilsSignOptTest,
    ::testing::Values(TestFuncsFSign(av2_wedge_sign_from_residuals_c,
                                     av2_wedge_sign_from_residuals_sse2)));

INSTANTIATE_TEST_SUITE_P(
    SSE2, WedgeUtilsDeltaSquaresOptTest,
    ::testing::Values(TestFuncsFDS(av2_wedge_compute_delta_squares_c,
                                   av2_wedge_compute_delta_squares_sse2)));
#endif  // HAVE_SSE2

#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(
    AVX2, WedgeUtilsSSEOptTest,
    ::testing::Values(TestFuncsFSSE(av2_wedge_sse_from_residuals_c,
                                    av2_wedge_sse_from_residuals_avx2)));

INSTANTIATE_TEST_SUITE_P(
    AVX2, WedgeUtilsSignOptTest,
    ::testing::Values(TestFuncsFSign(av2_wedge_sign_from_residuals_sse2,
                                     av2_wedge_sign_from_residuals_avx2),
                      TestFuncsFSign(av2_wedge_sign_from_residuals_c,
                                     av2_wedge_sign_from_residuals_avx2)));

INSTANTIATE_TEST_SUITE_P(
    AVX2, WedgeUtilsDeltaSquaresOptTest,
    ::testing::Values(TestFuncsFDS(av2_wedge_compute_delta_squares_sse2,
                                   av2_wedge_compute_delta_squares_avx2)));

typedef int64_t (*FInitDS)(int16_t *ds, const int16_t *r1, const int16_t *d,
                           int N, int bd);

class WedgeUtilsInitDeltaSquaresTest
    : public testing::TestWithParam<libavm_test::FuncParam<FInitDS>> {
 protected:
  ACMRandom rng_{ ACMRandom::DeterministicSeed() };
};

TEST_P(WedgeUtilsInitDeltaSquaresTest, RandomAndExtremeValues) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, ds_ref[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, ds_tst[MAX_SB_SQUARE]);
  const int bds[3] = { 8, 10, 12 };
  const auto params = GetParam();
  for (int bd : bds) {
    const int max_res = (1 << bd) - 1;
    for (int iter = 0; iter < 500; ++iter) {
      for (int i = 0; i < MAX_SB_SQUARE; ++i) {
        int r0v, r1v;
        if (iter == 0) {
          r0v = max_res;
          r1v = -max_res;
        } else if (iter == 1) {
          r0v = -max_res;
          r1v = max_res;
        } else {
          r0v = rng_(2 * max_res + 1) - max_res;
          r1v = rng_(2 * max_res + 1) - max_res;
        }
        r1[i] = static_cast<int16_t>(r1v);
        d[i] = static_cast<int16_t>(r0v - r1v);
      }
      const int N = 64 * (rng_(MAX_SB_SQUARE / 64) + 1);
      const int64_t sum_ref = params.ref_func(ds_ref, r1, d, N, bd);
      int64_t sum_tst;
      ASM_REGISTER_STATE_CHECK(sum_tst = params.tst_func(ds_tst, r1, d, N, bd));
      ASSERT_EQ(sum_ref, sum_tst) << "bd=" << bd << " N=" << N;
      for (int i = 0; i < N; ++i) ASSERT_EQ(ds_ref[i], ds_tst[i]);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(AVX2, WedgeUtilsInitDeltaSquaresTest,
                         ::testing::Values(libavm_test::FuncParam<FInitDS>(
                             av2_wedge_init_delta_squares_c,
                             av2_wedge_init_delta_squares_avx2)));
#endif  // HAVE_AVX2

//////////////////////////////////////////////////////////////////////////////
// av2_wedge_pixel_weights
//////////////////////////////////////////////////////////////////////////////

typedef int64_t (*FPixelWeights)(const int16_t *r1, const int16_t *d, int N,
                                 int shift, int16_t *s, int64_t *sum_p0);
typedef libavm_test::FuncParam<FPixelWeights> TestFuncsFPixelWeights;

static const int kFdaSizes[][2] = {
  { 8, 8 },   { 8, 16 },  { 16, 8 },  { 16, 16 }, { 16, 32 },
  { 32, 16 }, { 32, 32 }, { 32, 64 }, { 64, 32 }, { 64, 64 },
  { 8, 32 },  { 32, 8 },  { 16, 64 }, { 64, 16 },
};
static const int kNumFdaSizes =
    static_cast<int>(sizeof(kFdaSizes) / sizeof(kFdaSizes[0]));
static const int kFdaBitDepths[] = { 8, 10, 12 };
static const int kNumFdaBitDepths =
    static_cast<int>(sizeof(kFdaBitDepths) / sizeof(kFdaBitDepths[0]));
static int FdaShift(int bd) { return 2 * (bd - 8); }
static int FdaMaxRes(int bd) { return (1 << bd) - 1; }

class WedgeUtilsPixelWeightsOptTest
    : public FunctionEquivalenceTest<FPixelWeights> {
 protected:
  static const int kIterations = 10000;

  void CheckEquivalent(const int16_t *r1, const int16_t *d, int N, int shift) {
    DECLARE_ALIGNED(32, int16_t, s_ref[MAX_SB_SQUARE]);
    DECLARE_ALIGNED(32, int16_t, s_tst[MAX_SB_SQUARE]);

    memset(s_ref, 0x55, sizeof(s_ref));
    memset(s_tst, 0x55, sizeof(s_tst));
    int64_t p0_ref, p0_tst;
    const int64_t sum_ref = params_.ref_func(r1, d, N, shift, s_ref, &p0_ref);
    int64_t sum_tst;
    ASM_REGISTER_STATE_CHECK(
        sum_tst = params_.tst_func(r1, d, N, shift, s_tst, &p0_tst));

    ASSERT_EQ(sum_ref, sum_tst) << "N " << N << " shift " << shift;
    ASSERT_EQ(p0_ref, p0_tst) << "N " << N << " shift " << shift;
    int64_t sum_pos = 0, sum_abs = 0;
    for (int i = 0; i < N; ++i) {
      ASSERT_EQ(s_ref[i], s_tst[i]) << "pixel " << i << " shift " << shift;
      sum_pos += AVMMAX(s_ref[i], 0);
      sum_abs += abs(s_ref[i]);
    }
    ASSERT_EQ(sum_ref, sum_abs) << "N " << N << " shift " << shift;
    ASSERT_EQ(p0_ref, sum_pos) << "N " << N << " shift " << shift;
  }
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WedgeUtilsPixelWeightsOptTest);

TEST_P(WedgeUtilsPixelWeightsOptTest, RandomValues) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    const int *sz = kFdaSizes[rng_(kNumFdaSizes)];
    const int bd = kFdaBitDepths[rng_(kNumFdaBitDepths)];
    const int shift = FdaShift(bd);
    const int range = (iter & 1) ? FdaMaxRes(bd) : AVMMIN(40, FdaMaxRes(bd));
    for (int i = 0; i < sz[0] * sz[1]; ++i) {
      r1[i] = rng_(2 * range + 1) - range;
      d[i] = rng_(2 * range + 1) - range;
    }
    CheckEquivalent(r1, d, sz[0] * sz[1], shift);
  }
}

TEST_P(WedgeUtilsPixelWeightsOptTest, ExtremeValues) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);

  for (int k = 0; k < kNumFdaSizes && !HasFatalFailure(); ++k) {
    const int N = kFdaSizes[k][0] * kFdaSizes[k][1];
    for (int b = 0; b < kNumFdaBitDepths; ++b) {
      const int bd = kFdaBitDepths[b];
      const int shift = FdaShift(bd);
      const int mx = FdaMaxRes(bd);
      for (int sign = 0; sign < 2; ++sign) {
        for (int i = 0; i < N; ++i) {
          r1[i] = sign ? -mx : mx;
          d[i] = -r1[i];
        }
        CheckEquivalent(r1, d, N, shift);
        for (int i = 0; i < N; ++i) {
          r1[i] = 0;
          d[i] = sign ? -mx : mx;
        }
        CheckEquivalent(r1, d, N, shift);
        for (int i = 0; i < N; ++i) {
          r1[i] = sign ? -mx : mx;
          d[i] = r1[i];
        }
        CheckEquivalent(r1, d, N, shift);
      }
    }
  }
}

#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(
    AVX2, WedgeUtilsPixelWeightsOptTest,
    ::testing::Values(TestFuncsFPixelWeights(av2_wedge_pixel_weights_c,
                                             av2_wedge_pixel_weights_avx2)));
#endif  // HAVE_AVX2

//////////////////////////////////////////////////////////////////////////////
// av2_wedge_mask_dot
//////////////////////////////////////////////////////////////////////////////

typedef void (*FMaskDot)(const int16_t *s, const uint8_t *const *m, int pels,
                         int64_t *sum_p0_masks);
typedef libavm_test::FuncParam<FMaskDot> TestFuncsFMaskDot;

class WedgeUtilsMaskDotOptTest : public FunctionEquivalenceTest<FMaskDot> {
 protected:
  static const int kIterations = 20000;
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WedgeUtilsMaskDotOptTest);

TEST_P(WedgeUtilsMaskDotOptTest, RandomValues) {
  DECLARE_ALIGNED(32, int16_t, s[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m[4][MAX_SB_SQUARE]);
  const uint8_t *masks[4] = { m[0], m[1], m[2], m[3] };
  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    const int *sz = kFdaSizes[rng_(kNumFdaSizes)];
    const int pels = sz[0] * sz[1];
    // Weights of different spread, from a few large values to all small.
    const int mode = rng_(3);
    const int range = mode == 0 ? 3 : mode == 1 ? 200 : INT16_MAX;
    for (int i = 0; i < pels; ++i) {
      s[i] = rng_(2 * range + 1) - range;
      for (int k = 0; k < 4; ++k) {
        // Mask values from 0 to 64, often next to the p0 threshold of 32.
        m[k][i] = rng_(4) == 0 ? 32 + rng_(2) : rng_(65);
      }
    }
    int64_t ref[4], tst[4];
    params_.ref_func(s, masks, pels, ref);
    ASM_REGISTER_STATE_CHECK(params_.tst_func(s, masks, pels, tst));
    for (int k = 0; k < 4; ++k) {
      ASSERT_EQ(ref[k], tst[k]) << "pels " << pels << " mask " << k;
    }
  }
}

TEST_P(WedgeUtilsMaskDotOptTest, ExtremeValues) {
  DECLARE_ALIGNED(32, int16_t, s[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m[4][MAX_SB_SQUARE]);
  const uint8_t *masks[4] = { m[0], m[1], m[2], m[3] };
  const int kMaskValues[] = { 0, 32, 33, 64 };
  for (int k = 0; k < kNumFdaSizes && !HasFatalFailure(); ++k) {
    const int pels = kFdaSizes[k][0] * kFdaSizes[k][1];
    for (int sign = 0; sign < 2; ++sign) {
      const int sv = sign ? -INT16_MAX : INT16_MAX;
      for (int i = 0; i < pels; ++i) {
        s[i] = sv;
        // Each of the 4 masks has a different constant value.
        for (int q = 0; q < 4; ++q) m[q][i] = kMaskValues[q];
      }
      int64_t ref[4], tst[4];
      params_.ref_func(s, masks, pels, ref);
      ASM_REGISTER_STATE_CHECK(params_.tst_func(s, masks, pels, tst));
      for (int q = 0; q < 4; ++q) {
        // Only mask values above 32 are on the p0 side.
        const int64_t expected = kMaskValues[q] > 32 ? (int64_t)sv * pels : 0;
        ASSERT_EQ(expected, ref[q]) << "pels " << pels << " mask " << q;
        ASSERT_EQ(expected, tst[q]) << "pels " << pels << " mask " << q;
      }
    }
  }
}

TEST_P(WedgeUtilsMaskDotOptTest, DISABLED_Speed) {
  DECLARE_ALIGNED(32, int16_t, s[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m[4][MAX_SB_SQUARE]);
  const uint8_t *masks[4] = { m[0], m[1], m[2], m[3] };
  constexpr int64_t kPixelsPerRun = 200000000;
  constexpr int kMasks = 4;  // Masks per call.

  for (int k = 0; k < kNumFdaSizes; ++k) {
    const int pels = kFdaSizes[k][0] * kFdaSizes[k][1];
    for (int i = 0; i < pels; ++i) {
      s[i] = rng_(401) - 200;
      for (int q = 0; q < 4; ++q) m[q][i] = rng_(65);
    }
    const int num_iters = static_cast<int>(kPixelsPerRun / pels / kMasks);
    int64_t sink = 0;
    int64_t sum_p0_masks[4];

    avm_usec_timer ref_timer, test_timer;
    avm_usec_timer_start(&ref_timer);
    for (int iter = 0; iter < num_iters; ++iter) {
      params_.ref_func(s, masks, pels, sum_p0_masks);
      sink += sum_p0_masks[0];
    }
    avm_usec_timer_mark(&ref_timer);
    const int64_t elapsed_c = avm_usec_timer_elapsed(&ref_timer);

    avm_usec_timer_start(&test_timer);
    for (int iter = 0; iter < num_iters; ++iter) {
      params_.tst_func(s, masks, pels, sum_p0_masks);
      sink += sum_p0_masks[0];
    }
    avm_usec_timer_mark(&test_timer);
    const int64_t elapsed_simd = avm_usec_timer_elapsed(&test_timer);

    printf("%4d pels  c=%7.1f ns/mask  simd=%7.1f ns/mask  Scaling=%.2f\n",
           pels, 1000.0 * elapsed_c / num_iters / kMasks,
           1000.0 * elapsed_simd / num_iters / kMasks,
           static_cast<double>(elapsed_c) / elapsed_simd);
    ASSERT_NE(sink, 1);  // Keeps the calls from being optimised away.
  }
}

#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(AVX2, WedgeUtilsMaskDotOptTest,
                         ::testing::Values(TestFuncsFMaskDot(
                             av2_wedge_mask_dot_c, av2_wedge_mask_dot_avx2)));
#endif  // HAVE_AVX2

//////////////////////////////////////////////////////////////////////////////
// av2_wedge_headroom_sse
//////////////////////////////////////////////////////////////////////////////

typedef void (*FHeadroomSse)(const int16_t *r1, const int16_t *d, int pels,
                             int64_t *sse);
typedef libavm_test::FuncParam<FHeadroomSse> TestFuncsFHeadroomSse;

static int HeadroomPels(int k) { return kFdaSizes[k][0] * kFdaSizes[k][1]; }

class WedgeUtilsHeadroomSseOptTest
    : public FunctionEquivalenceTest<FHeadroomSse> {
 protected:
  static const int kIterations = 10000;

  void CheckEquivalent(const int16_t *r1, const int16_t *d, int pels) {
    int64_t sse_ref[3], sse_tst[3];
    memset(sse_ref, 0x55, sizeof(sse_ref));
    memset(sse_tst, 0x55, sizeof(sse_tst));
    params_.ref_func(r1, d, pels, sse_ref);
    ASM_REGISTER_STATE_CHECK(params_.tst_func(r1, d, pels, sse_tst));
    for (int i = 0; i < 3; ++i) {
      ASSERT_EQ(sse_ref[i], sse_tst[i]) << "sse " << i << " pels " << pels;
    }
  }
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WedgeUtilsHeadroomSseOptTest);

TEST_P(WedgeUtilsHeadroomSseOptTest, RandomValues) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    const int pels = HeadroomPels(rng_(kNumFdaSizes));
    const int bd = kFdaBitDepths[rng_(kNumFdaBitDepths)];
    const int range = (iter & 1) ? FdaMaxRes(bd) : AVMMIN(40, FdaMaxRes(bd));
    for (int i = 0; i < pels; ++i) {
      const int e1 = rng_(2 * range + 1) - range;
      const int e0 = rng_(2 * range + 1) - range;
      r1[i] = e1;
      d[i] = e0 - e1;
    }
    CheckEquivalent(r1, d, pels);
  }
}

TEST_P(WedgeUtilsHeadroomSseOptTest, ExtremeValues) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);

  for (int k = 0; k < kNumFdaSizes && !HasFatalFailure(); ++k) {
    const int pels = HeadroomPels(k);
    for (int b = 0; b < kNumFdaBitDepths; ++b) {
      const int mx = FdaMaxRes(kFdaBitDepths[b]);
      for (int s1 = 0; s1 < 2; ++s1) {
        for (int s0 = 0; s0 < 2; ++s0) {
          const int e1 = s1 ? -mx : mx;
          const int e0 = s0 ? -mx : mx;
          for (int i = 0; i < pels; ++i) {
            r1[i] = e1;
            d[i] = e0 - e1;
          }
          CheckEquivalent(r1, d, pels);
        }
      }
    }
  }
}

TEST_P(WedgeUtilsHeadroomSseOptTest, DISABLED_Speed) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);
  int64_t sse[3];
  constexpr int64_t kPixelsPerRun = 200000000;

  for (int k = 0; k < kNumFdaSizes; ++k) {
    const int pels = HeadroomPels(k);
    for (int i = 0; i < pels; ++i) {
      r1[i] = rng_(81) - 40;
      d[i] = rng_(81) - 40;
    }
    const int num_iters = static_cast<int>(kPixelsPerRun / pels);

    avm_usec_timer ref_timer, test_timer;
    avm_usec_timer_start(&ref_timer);
    for (int iter = 0; iter < num_iters; ++iter) {
      params_.ref_func(r1, d, pels, sse);
    }
    avm_usec_timer_mark(&ref_timer);
    const int64_t elapsed_c = avm_usec_timer_elapsed(&ref_timer);

    avm_usec_timer_start(&test_timer);
    for (int iter = 0; iter < num_iters; ++iter) {
      params_.tst_func(r1, d, pels, sse);
    }
    avm_usec_timer_mark(&test_timer);
    const int64_t elapsed_simd = avm_usec_timer_elapsed(&test_timer);

    printf("%4d pels  c=%7.1f ns/call  simd=%7.1f ns/call  Scaling=%.2f\n",
           pels, 1000.0 * elapsed_c / num_iters,
           1000.0 * elapsed_simd / num_iters,
           static_cast<double>(elapsed_c) / elapsed_simd);
  }
}

#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(
    AVX2, WedgeUtilsHeadroomSseOptTest,
    ::testing::Values(TestFuncsFHeadroomSse(av2_wedge_headroom_sse_c,
                                            av2_wedge_headroom_sse_avx2)));
#endif  // HAVE_AVX2

//////////////////////////////////////////////////////////////////////////////
// av2_wedge_sse_from_residuals_x4
//////////////////////////////////////////////////////////////////////////////

typedef void (*FSseX4)(const int16_t *r1, const int16_t *d,
                       const uint8_t *const *masks, int N, uint64_t *sse_out);
typedef libavm_test::FuncParam<FSseX4> TestFuncsFSseX4;

class WedgeUtilsSseX4OptTest : public FunctionEquivalenceTest<FSseX4> {
 protected:
  static const int kIterations = 1000;
  static const int kMaxN = 4096;
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WedgeUtilsSseX4OptTest);

TEST_P(WedgeUtilsSseX4OptTest, RandomValues) {
  DECLARE_ALIGNED(32, int16_t, r1[kMaxN]);
  DECLARE_ALIGNED(32, int16_t, d[kMaxN]);
  DECLARE_ALIGNED(32, uint8_t, m[4][kMaxN]);
  const uint8_t *masks[4] = { m[0], m[1], m[2], m[3] };

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    const int N = 64 * (rng_(kMaxN / 64) + 1);
    for (int i = 0; i < N; ++i) {
      r1[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
      d[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
      for (int k = 0; k < 4; ++k) m[k][i] = rng_(MAX_MASK_VALUE + 1);
    }
    uint64_t ref[4], tst[4];
    params_.ref_func(r1, d, masks, N, ref);
    ASM_REGISTER_STATE_CHECK(params_.tst_func(r1, d, masks, N, tst));
    for (int k = 0; k < 4; ++k) {
      ASSERT_EQ(ref[k], tst[k]) << "N=" << N << " mask=" << k;
    }
  }
}

TEST_P(WedgeUtilsSseX4OptTest, ExtremeValues) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m[4][MAX_SB_SQUARE]);
  const uint8_t *masks[4] = { m[0], m[1], m[2], m[3] };
  const uint8_t kMaskVals[4] = { 0, 1, MAX_MASK_VALUE / 2, MAX_MASK_VALUE };

  for (int k = 0; k < kNumFdaSizes && !HasFatalFailure(); ++k) {
    const int N = kFdaSizes[k][0] * kFdaSizes[k][1];
    for (int s1 = 0; s1 < 2; ++s1) {
      for (int sd = 0; sd < 2; ++sd) {
        const int16_t rv = s1 ? -kInt13Max : kInt13Max;
        const int16_t dv = sd ? -kInt13Max : kInt13Max;
        for (int i = 0; i < N; ++i) {
          r1[i] = rv;
          d[i] = dv;
          for (int q = 0; q < 4; ++q) m[q][i] = kMaskVals[q];
        }
        uint64_t ref[4], tst[4];
        params_.ref_func(r1, d, masks, N, ref);
        ASM_REGISTER_STATE_CHECK(params_.tst_func(r1, d, masks, N, tst));
        for (int q = 0; q < 4; ++q) {
          ASSERT_EQ(ref[q], tst[q]) << "N=" << N << " mask=" << q;
        }
      }
    }
  }
}

#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(
    AVX2, WedgeUtilsSseX4OptTest,
    ::testing::Values(TestFuncsFSseX4(av2_wedge_sse_from_residuals_x4_c,
                                      av2_wedge_sse_from_residuals_x4_avx2)));
#endif  // HAVE_AVX2

//////////////////////////////////////////////////////////////////////////////
// av2_wedge_sse_from_residuals_x2_both_signs
//////////////////////////////////////////////////////////////////////////////

typedef void (*FSseX2BothSigns)(const int16_t *r1, const int16_t *d,
                                const uint8_t *m0, const uint8_t *m1, int N,
                                uint64_t *sse_out);
typedef libavm_test::FuncParam<FSseX2BothSigns> TestFuncsFSseX2BothSigns;

class WedgeUtilsSseX2BothSignsOptTest
    : public FunctionEquivalenceTest<FSseX2BothSigns> {
 protected:
  static const int kIterations = 1000;
  static const int kMaxN = 4096;
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WedgeUtilsSseX2BothSignsOptTest);

TEST_P(WedgeUtilsSseX2BothSignsOptTest, RandomValues) {
  DECLARE_ALIGNED(32, int16_t, r1[kMaxN]);
  DECLARE_ALIGNED(32, int16_t, d[kMaxN]);
  DECLARE_ALIGNED(32, uint8_t, m0[kMaxN]);
  DECLARE_ALIGNED(32, uint8_t, m1[kMaxN]);

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    const int N = 64 * (rng_(kMaxN / 64) + 1);
    for (int i = 0; i < N; ++i) {
      r1[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
      d[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
      m0[i] = rng_(MAX_MASK_VALUE + 1);
      m1[i] = rng_(MAX_MASK_VALUE + 1);
    }
    uint64_t ref[4], tst[4];
    params_.ref_func(r1, d, m0, m1, N, ref);
    ASM_REGISTER_STATE_CHECK(params_.tst_func(r1, d, m0, m1, N, tst));
    for (int k = 0; k < 4; ++k) {
      ASSERT_EQ(ref[k], tst[k]) << "N=" << N << " out=" << k;
    }
  }
}

TEST_P(WedgeUtilsSseX2BothSignsOptTest, ExtremeValues) {
  DECLARE_ALIGNED(32, int16_t, r1[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, int16_t, d[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m0[MAX_SB_SQUARE]);
  DECLARE_ALIGNED(32, uint8_t, m1[MAX_SB_SQUARE]);

  for (int k = 0; k < kNumFdaSizes && !HasFatalFailure(); ++k) {
    const int N = kFdaSizes[k][0] * kFdaSizes[k][1];
    for (int s1 = 0; s1 < 2; ++s1) {
      for (int sd = 0; sd < 2; ++sd) {
        const int16_t rv = s1 ? -kInt13Max : kInt13Max;
        const int16_t dv = sd ? -kInt13Max : kInt13Max;
        for (int i = 0; i < N; ++i) {
          r1[i] = rv;
          d[i] = dv;
          m0[i] = (i & 1) ? 0 : MAX_MASK_VALUE;
          m1[i] = MAX_MASK_VALUE / 2;
        }
        uint64_t ref[4], tst[4];
        params_.ref_func(r1, d, m0, m1, N, ref);
        ASM_REGISTER_STATE_CHECK(params_.tst_func(r1, d, m0, m1, N, tst));
        for (int q = 0; q < 4; ++q) {
          ASSERT_EQ(ref[q], tst[q]) << "N=" << N << " out=" << q;
        }
      }
    }
  }
}

#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(AVX2, WedgeUtilsSseX2BothSignsOptTest,
                         ::testing::Values(TestFuncsFSseX2BothSigns(
                             av2_wedge_sse_from_residuals_x2_both_signs_c,
                             av2_wedge_sse_from_residuals_x2_both_signs_avx2)));
#endif  // HAVE_AVX2

//////////////////////////////////////////////////////////////////////////////
// av2_wedge_sign_from_residuals_x4
//////////////////////////////////////////////////////////////////////////////

typedef void (*FSignX4)(const int16_t *ds, const uint8_t *const *masks, int N,
                        int64_t limit, int8_t *signs);
typedef libavm_test::FuncParam<FSignX4> TestFuncsFSignX4;

class WedgeUtilsSignX4OptTest : public FunctionEquivalenceTest<FSignX4> {
 protected:
  static const int kIterations = 600;
  static const int kMaxN = 8128;  // Largest multiple of 64 < 8192.
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(WedgeUtilsSignX4OptTest);

TEST_P(WedgeUtilsSignX4OptTest, RandomValues) {
  DECLARE_ALIGNED(32, int16_t, r0[kMaxN]);
  DECLARE_ALIGNED(32, int16_t, r1[kMaxN]);
  DECLARE_ALIGNED(32, int16_t, ds[kMaxN]);
  DECLARE_ALIGNED(32, uint8_t, m[4][kMaxN]);
  const uint8_t *masks[4] = { m[0], m[1], m[2], m[3] };

  for (int iter = 0; iter < kIterations && !HasFatalFailure(); ++iter) {
    const int N = 64 * (rng_(kMaxN / 64) + 1);
    for (int i = 0; i < N; ++i) {
      r0[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
      r1[i] = rng_(2 * kInt13Max + 1) - kInt13Max;
      for (int k = 0; k < 4; ++k) m[k][i] = rng_(MAX_MASK_VALUE + 1);
    }
    for (int i = 0; i < N; ++i) {
      ds[i] = clamp(r0[i] * r0[i] - r1[i] * r1[i], INT16_MIN, INT16_MAX);
    }

    int64_t limit;
    if (iter & 1) {
      // Pin limit to acc - 1, acc, or acc + 1 for one of the 4 masks.
      const int target = rng_(4);
      int64_t acc = 0;
      for (int i = 0; i < N; ++i) acc += ds[i] * m[target][i];
      limit = acc - 1 + rng_(3);
    } else {
      limit = (int64_t)avm_sum_squares_i16(r0, N) -
              (int64_t)avm_sum_squares_i16(r1, N);
      limit *= (1 << WEDGE_WEIGHT_BITS) / 2;
    }

    int8_t ref[4], tst[4];
    params_.ref_func(ds, masks, N, limit, ref);
    ASM_REGISTER_STATE_CHECK(params_.tst_func(ds, masks, N, limit, tst));
    for (int k = 0; k < 4; ++k) {
      ASSERT_EQ(ref[k], tst[k])
          << "N=" << N << " mask=" << k << " limit=" << limit;
    }
  }
}

TEST_P(WedgeUtilsSignX4OptTest, ExtremeValues) {
  DECLARE_ALIGNED(32, int16_t, ds[kMaxN]);
  DECLARE_ALIGNED(32, uint8_t, m[4][kMaxN]);
  const uint8_t *masks[4] = { m[0], m[1], m[2], m[3] };
  const uint8_t kMaskVals[4] = { 0, 1, MAX_MASK_VALUE / 2, MAX_MASK_VALUE };
  const int kTestNs[] = { 64, 256, 1024, 4096, kMaxN };

  for (int N : kTestNs) {
    for (int s = 0; s < 2; ++s) {
      const int16_t dv = s ? INT16_MIN : INT16_MAX;
      for (int i = 0; i < N; ++i) {
        ds[i] = dv;
        for (int k = 0; k < 4; ++k) m[k][i] = kMaskVals[k];
      }
      for (int k = 0; k < 4; ++k) {
        const int64_t acc = (int64_t)dv * kMaskVals[k] * N;
        for (int delta = -1; delta <= 1; ++delta) {
          int8_t ref[4], tst[4];
          params_.ref_func(ds, masks, N, acc + delta, ref);
          ASM_REGISTER_STATE_CHECK(
              params_.tst_func(ds, masks, N, acc + delta, tst));
          for (int q = 0; q < 4; ++q) {
            ASSERT_EQ(ref[q], tst[q]) << "N=" << N << " mask=" << q;
          }
        }
      }
    }
  }
}

#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(
    AVX2, WedgeUtilsSignX4OptTest,
    ::testing::Values(TestFuncsFSignX4(av2_wedge_sign_from_residuals_x4_c,
                                       av2_wedge_sign_from_residuals_x4_avx2)));
#endif  // HAVE_AVX2

#if HAVE_NEON
INSTANTIATE_TEST_SUITE_P(
    NEON, WedgeUtilsSSEOptTest,
    ::testing::Values(TestFuncsFSSE(av2_wedge_sse_from_residuals_c,
                                    av2_wedge_sse_from_residuals_neon)));

INSTANTIATE_TEST_SUITE_P(
    NEON, WedgeUtilsSignOptTest,
    ::testing::Values(TestFuncsFSign(av2_wedge_sign_from_residuals_c,
                                     av2_wedge_sign_from_residuals_neon)));
#endif  // HAVE_NEON

}  // namespace
