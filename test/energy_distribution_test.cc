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

#include <cstring>
#include <tuple>

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "test/acm_random.h"
#include "test/register_state_check.h"
#include "test/util.h"

#include "config/avm_config.h"
#include "config/av2_rtcd.h"

#include "av2/common/common_data.h"
#include "avm/avm_integer.h"

using libavm_test::ACMRandom;

namespace {

typedef void (*EnergyDistFinerFunc)(const int16_t *diff, int stride, int bw,
                                    int bh, float *hordist, float *verdist);

class EnergyDistFinerTest
    : public ::testing::TestWithParam<EnergyDistFinerFunc> {
 public:
  void SetUp() override {
    data_buf_ = static_cast<int16_t *>(
        avm_memalign(32, MAX_SB_SQUARE * sizeof(int16_t)));
    ASSERT_NE(data_buf_, nullptr);
    target_func_ = GetParam();
  }

  void TearDown() override { avm_free(data_buf_); }

 protected:
  void CheckBitExact(int stride, int bw, int bh, const char *label) {
    const int esq_w = bw <= 8 ? bw : (bw >> 1);
    const int esq_h = bh <= 8 ? bh : (bh >> 1);
    float hor_ref[16], ver_ref[16];
    float hor_tst[16], ver_tst[16];
    for (int i = 0; i < 16; ++i) {
      hor_ref[i] = hor_tst[i] = -1.0f;
      ver_ref[i] = ver_tst[i] = -1.0f;
    }

    av2_get_energy_distribution_finer_c(data_buf_, stride, bw, bh, hor_ref,
                                        ver_ref);
    ASM_REGISTER_STATE_CHECK(
        target_func_(data_buf_, stride, bw, bh, hor_tst, ver_tst));

    for (int j = 0; j < esq_w - 1; ++j) {
      ASSERT_EQ(hor_ref[j], hor_tst[j])
          << label << " hordist[" << j << "] (" << bw << "x" << bh
          << " stride=" << stride << ")";
    }
    for (int i = 0; i < esq_h - 1; ++i) {
      ASSERT_EQ(ver_ref[i], ver_tst[i])
          << label << " verdist[" << i << "] (" << bw << "x" << bh
          << " stride=" << stride << ")";
    }
  }

  EnergyDistFinerFunc target_func_ = nullptr;
  ACMRandom rng_;
  int16_t *data_buf_ = nullptr;
};
GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(EnergyDistFinerTest);

TEST_P(EnergyDistFinerTest, RandomValues) {
  for (int tx_size = 0; tx_size < TX_SIZES_ALL; ++tx_size) {
    const int bw = tx_size_wide[tx_size];
    const int bh = tx_size_high[tx_size];
    if (bw > 32 || bh > 32) continue;
    for (int stride : { bw, MAX_SB_SIZE }) {
      for (int iter = 0; iter < 500 && !HasFatalFailure(); ++iter) {
        const int range = (iter % 3 == 0) ? 4095 : ((iter % 3 == 1) ? 255 : 15);
        for (int r = 0; r < bh; ++r) {
          for (int c = 0; c < bw; ++c) {
            data_buf_[r * stride + c] =
                static_cast<int16_t>(rng_(2 * range + 1) - range);
          }
        }
        CheckBitExact(stride, bw, bh, "random");
      }
    }
  }
}

TEST_P(EnergyDistFinerTest, ZeroAndExtremeValues) {
  for (int tx_size = 0; tx_size < TX_SIZES_ALL; ++tx_size) {
    const int bw = tx_size_wide[tx_size];
    const int bh = tx_size_high[tx_size];
    if (bw > 32 || bh > 32) continue;
    for (int stride : { bw, MAX_SB_SIZE }) {
      // All-zero block (total == 0 path).
      memset(data_buf_, 0, MAX_SB_SQUARE * sizeof(int16_t));
      CheckBitExact(stride, bw, bh, "zero");

      // Single non-zero pixel.
      data_buf_[0] = 4095;
      CheckBitExact(stride, bw, bh, "single_top_left");
      data_buf_[0] = 0;
      data_buf_[(bh - 1) * stride + (bw - 1)] = -4095;
      CheckBitExact(stride, bw, bh, "single_bottom_right");

      // Max 12-bit residual magnitude everywhere.
      for (int r = 0; r < bh; ++r) {
        for (int c = 0; c < bw; ++c) {
          data_buf_[r * stride + c] = ((r + c) & 1) ? 4095 : -4095;
        }
      }
      CheckBitExact(stride, bw, bh, "extreme");
    }
  }
}

#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(
    AVX2, EnergyDistFinerTest,
    ::testing::Values(av2_get_energy_distribution_finer_avx2));
#endif  // HAVE_AVX2

}  // namespace
