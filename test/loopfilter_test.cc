/*
 * Copyright (c) 2025, Alliance for Open Media. All rights reserved
 *
 * This source code is subject to the terms of the BSD 3-Clause Clear License
 * and the Alliance for Open Media Patent License 1.0. If the BSD 3-Clause Clear
 * License was not distributed with this source code in the LICENSE file, you
 * can obtain it at aomedia.org/license/software-license/bsd-3-c-c/.  If the
 * Alliance for Open Media Patent License 1.0 was not distributed with this
 * source code in the PATENTS file, you can obtain it at
 * aomedia.org/license/patent-license/.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <tuple>
#include <vector>

#include "config/avm_config.h"
#include "config/avm_dsp_rtcd.h"

#include "test/acm_random.h"
#include "test/register_state_check.h"
#include "test/util.h"
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

namespace {
using libavm_test::ACMRandom;
using std::make_tuple;
using std::tuple;

typedef void (*LoopFilterFunc)(uint16_t *s, int pitch, int filt_width_neg,
                               int filt_width_pos, const uint16_t *q_thresh,
                               const uint16_t *side_thresh, int bd,
                               int is_lossless_neg, int is_lossless_pos);

// <test_func, ref_func, bit_depth, filt_len_neg, filt_len_pos>
typedef tuple<LoopFilterFunc, LoopFilterFunc, int, int, int> Params;

const int kNumCoeffs = 1024;

const int number_of_iterations = 10000;

class LoopFilterTest : public ::testing::TestWithParam<Params> {
 public:
  virtual void SetUp() {
    func_test_ = GET_PARAM(0);
    func_ref_ = GET_PARAM(1);
    bit_depth_ = static_cast<avm_bit_depth_t>(GET_PARAM(2));
    mask_ = (1 << bit_depth_) - 1;
    filt_width_neg_ = GET_PARAM(3);
    filt_width_pos_ = GET_PARAM(4);
    pitch_ = kNumCoeffs / 32;
  }

  uint8_t GetQpThresh(ACMRandom *rnd) {
    return static_cast<uint8_t>(rnd->PseudoUniform(120));
  }

  uint8_t GetSideThresh(ACMRandom *rnd) {
    return static_cast<uint8_t>(rnd->PseudoUniform(210));
  }

  void InitInput(uint16_t *s, uint16_t *ref_s, ACMRandom *rnd,
                 const uint8_t limit, const int mask, const int32_t p,
                 const int i, const uint16_t prob) {
    uint16_t tmp_s[kNumCoeffs];

    for (int j = 0; j < kNumCoeffs;) {
      const uint8_t val = rnd->Rand8();
      if ((val & prob) == prob) {
        tmp_s[j] = rnd->Rand16();
        j++;
      } else {
        int k = 0;
        while (k++ < ((val & 0x1f) + 1) && j < kNumCoeffs) {
          if (j < 1) {
            tmp_s[j] = rnd->Rand16();
          } else if (val & 0x20) {  // Increment by a value within the limit.
            tmp_s[j] = static_cast<uint16_t>(tmp_s[j - 1] + (limit - 1));
          } else {  // Decrement by a value within the limit.
            tmp_s[j] = static_cast<uint16_t>(tmp_s[j - 1] - (limit - 1));
          }
          j++;
        }
      }
    }

    for (int j = 0; j < kNumCoeffs;) {
      const uint8_t val = rnd->Rand8();
      if ((val & prob) == prob) {
        j++;
      } else {
        int k = 0;
        while (k++ < ((val & 0x1f) + 1) && j < kNumCoeffs) {
          if (j < 1) {
            tmp_s[j] = rnd->Rand16();
          } else if (val & 0x20) {  // Increment by a value within the limit.
            tmp_s[(j % 32) * 32 + j / 32] = static_cast<uint16_t>(
                tmp_s[((j - 1) % 32) * 32 + (j - 1) / 32] + (limit - 1));
          } else {  // Decrement by a value within the limit.
            tmp_s[(j % 32) * 32 + j / 32] = static_cast<uint16_t>(
                tmp_s[((j - 1) % 32) * 32 + (j - 1) / 32] - (limit - 1));
          }
          j++;
        }
      }
    }

    for (int j = 0; j < kNumCoeffs; j++) {
      if (i % 2) {
        s[j] = tmp_s[j] & mask;
      } else {
        s[j] = tmp_s[p * (j % p) + j / p] & mask;
      }
      ref_s[j] = s[j];
    }
  }

 protected:
  void CheckResult();
  void CheckExtremeValues();
  void RunSpeedTest();

 private:
  avm_bit_depth_t bit_depth_;
  LoopFilterFunc func_ref_;
  LoopFilterFunc func_test_;
  int filt_width_neg_;
  int filt_width_pos_;
  int pitch_;
  int mask_;
};

void LoopFilterTest::CheckResult() {
  ACMRandom rnd(ACMRandom::DeterministicSeed());
  const int count_test_block = number_of_iterations;
  DECLARE_ALIGNED(16, uint16_t, s[kNumCoeffs]);
  DECLARE_ALIGNED(16, uint16_t, ref_s[kNumCoeffs]);
  int err_count_total = 0;
  int first_failure = -1;
  for (int i = 0; i < count_test_block; ++i) {
    int err_count = 0;

    const uint16_t q_thr = GetQpThresh(&rnd);
    const uint16_t side_thr = GetSideThresh(&rnd);

    InitInput(s, ref_s, &rnd, 16, mask_, pitch_, i, 0xc0);

    func_ref_(ref_s + 8 + pitch_ * 8, pitch_, filt_width_neg_, filt_width_pos_,
              &q_thr, &side_thr, bit_depth_, 0, 0);
    ASM_REGISTER_STATE_CHECK(func_test_(s + 8 + pitch_ * 8, pitch_,
                                        filt_width_neg_, filt_width_pos_,
                                        &q_thr, &side_thr, bit_depth_, 0, 0));
    for (int j = 0; j < kNumCoeffs; ++j) {
      err_count += ref_s[j] != s[j];
    }
    if (err_count && !err_count_total) {
      first_failure = i;
    }
    err_count_total += err_count;
  }
  EXPECT_EQ(0, err_count_total)
      << "Error: C output doesn't match SIMD loopfilter output. "
      << "First failed at test case " << first_failure;
}
TEST_P(LoopFilterTest, CheckResult) { CheckResult(); }

void LoopFilterTest::CheckExtremeValues() {
  ACMRandom rnd(ACMRandom::DeterministicSeed());
  DECLARE_ALIGNED(32, uint16_t, s[kNumCoeffs]);
  DECLARE_ALIGNED(32, uint16_t, ref_s[kNumCoeffs]);

  const uint16_t kQThreshs[] = { 0, 1, 15, 64, 120, 1024, 2048, 65535 };
  const uint16_t kSideThreshs[] = { 0, 1, 16, 128, 210, 4095, 65535 };
  const int kNumQ = sizeof(kQThreshs) / sizeof(kQThreshs[0]);
  const int kNumSide = sizeof(kSideThreshs) / sizeof(kSideThreshs[0]);

  for (int pattern = 0; pattern < 8; ++pattern) {
    for (int qi = 0; qi < kNumQ; ++qi) {
      for (int si = 0; si < kNumSide; ++si) {
        const uint16_t q_thr = kQThreshs[qi];
        const uint16_t side_thr = kSideThreshs[si];
        for (int j = 0; j < kNumCoeffs; ++j) {
          const int row = j / pitch_;
          const int col = j % pitch_;
          uint16_t val = 0;
          switch (pattern) {
            case 0: val = 0; break;
            case 1: val = static_cast<uint16_t>(mask_); break;
            case 2:
              val = static_cast<uint16_t>(((row + col) & 1) ? mask_ : 0);
              break;
            case 3:
              // Sharp vertical step at col == 8.
              val = static_cast<uint16_t>(col < 8 ? 0 : mask_);
              break;
            case 4:
              // Sharp horizontal step at row == 8.
              val = static_cast<uint16_t>(row < 8 ? mask_ : 0);
              break;
            case 5:
              // Mild step across both boundaries (triggers long filters with
              // non-zero delta_m2).
              val = static_cast<uint16_t>((mask_ / 2) + (col < 8 ? -4 : 4) +
                                          (row < 8 ? -3 : 3));
              break;
            case 6:
              // Near-extremes with small random jitter.
              val = static_cast<uint16_t>(
                  (col < 8 ? (rnd.Rand8() & 7) : (mask_ - (rnd.Rand8() & 7))) &
                  mask_);
              break;
            default: val = static_cast<uint16_t>(rnd.Rand16() & mask_); break;
          }
          s[j] = val;
          ref_s[j] = val;
        }

        func_ref_(ref_s + 8 + pitch_ * 8, pitch_, filt_width_neg_,
                  filt_width_pos_, &q_thr, &side_thr, bit_depth_, 0, 0);
        ASM_REGISTER_STATE_CHECK(
            func_test_(s + 8 + pitch_ * 8, pitch_, filt_width_neg_,
                       filt_width_pos_, &q_thr, &side_thr, bit_depth_, 0, 0));

        for (int j = 0; j < kNumCoeffs; ++j) {
          ASSERT_EQ(ref_s[j], s[j])
              << "Mismatch at pattern=" << pattern << " q_thr=" << q_thr
              << " side_thr=" << side_thr << " idx=" << j
              << " bd=" << bit_depth_ << " neg=" << filt_width_neg_
              << " pos=" << filt_width_pos_;
        }
      }
    }
  }
}
TEST_P(LoopFilterTest, CheckExtremeValues) { CheckExtremeValues(); }

void LoopFilterTest::RunSpeedTest() {
  const int kStride = 16;
  const int kBufElems = kStride * kStride;
  const int kBatch = 128;
  const int kOuter = 20000;
  std::vector<uint16_t> init_bufs(kBatch * kBufElems);
  std::vector<uint16_t> bufs(kBatch * kBufElems);

  const uint16_t q_thr = 120;
  const uint16_t side_thr = 210;
  const int mid = mask_ / 2;
  // Construct a clean step across row == 8 and col == 8 so that filt_choice
  // selects the full filter width while delta_m2 != 0 (no early exit).
  for (int b = 0; b < kBatch; ++b) {
    uint16_t *dst = &init_bufs[b * kBufElems];
    for (int r = 0; r < kStride; ++r) {
      for (int c = 0; c < kStride; ++c) {
        dst[r * kStride + c] =
            static_cast<uint16_t>(mid + (c < 8 ? -4 : 4) + (r < 8 ? -4 : 4));
      }
    }
  }

  int64_t elapsed_c_us = 0;
  int64_t elapsed_opt_us = 0;
  avm_usec_timer timer;
  for (int iter = 0; iter < kOuter; ++iter) {
    memcpy(bufs.data(), init_bufs.data(), bufs.size() * sizeof(uint16_t));
    avm_usec_timer_start(&timer);
    for (int b = 0; b < kBatch; ++b) {
      func_ref_(&bufs[b * kBufElems + 8 + kStride * 8], kStride,
                filt_width_neg_, filt_width_pos_, &q_thr, &side_thr, bit_depth_,
                0, 0);
    }
    avm_usec_timer_mark(&timer);
    elapsed_c_us += avm_usec_timer_elapsed(&timer);

    memcpy(bufs.data(), init_bufs.data(), bufs.size() * sizeof(uint16_t));
    avm_usec_timer_start(&timer);
    for (int b = 0; b < kBatch; ++b) {
      func_test_(&bufs[b * kBufElems + 8 + kStride * 8], kStride,
                 filt_width_neg_, filt_width_pos_, &q_thr, &side_thr,
                 bit_depth_, 0, 0);
    }
    avm_usec_timer_mark(&timer);
    elapsed_opt_us += avm_usec_timer_elapsed(&timer);
  }

  const double total_calls = static_cast<double>(kOuter) * kBatch;
  const double c_ns = (1000.0 * elapsed_c_us) / total_calls;
  const double opt_ns = (1000.0 * elapsed_opt_us) / total_calls;
  printf(
      "\nfilt_width_neg=%d, filt_width_pos=%d, bit_depth=%d: "
      "c=%.2f ns, opt=%.2f ns, speedup=%.2fx\n",
      filt_width_neg_, filt_width_pos_, bit_depth_, c_ns, opt_ns,
      c_ns / opt_ns);
}
TEST_P(LoopFilterTest, DISABLED_RunSpeedTest) { RunSpeedTest(); }

#if HAVE_SSE4_1
const Params kLoopFilterTest[] = {
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 8, 4, 4),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 8, 6, 8),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 8, 8, 8),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 8, 6, 10),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 8, 10, 10),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 8, 14, 14),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 8, 14, 18),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 8, 18, 18),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 10, 4, 4),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 10, 6, 8),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 10, 8, 8),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 10, 6, 10),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 10, 10, 10),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 10, 14, 14),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 10, 14, 18),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 10, 18, 18),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 12, 4, 4),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 12, 6, 8),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 12, 8, 8),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 12, 6, 10),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 12, 10, 10),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 12, 14, 14),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 12, 14, 18),
  make_tuple(&avm_highbd_lpf_horizontal_generic_sse4_1,
             &avm_highbd_lpf_horizontal_generic_c, 12, 18, 18),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 8, 4, 4),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 8, 6, 8),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 8, 8, 8),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 8, 6, 10),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 8, 10, 10),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 8, 14, 14),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 8, 14, 18),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 8, 18, 18),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 10, 4, 4),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 10, 6, 8),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 10, 8, 8),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 10, 6, 10),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 10, 10, 10),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 10, 14, 14),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 10, 14, 18),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 10, 18, 18),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 12, 4, 4),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 12, 6, 8),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 12, 8, 8),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 12, 6, 10),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 12, 10, 10),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 12, 14, 14),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 12, 14, 18),
  make_tuple(&avm_highbd_lpf_vertical_generic_sse4_1,
             &avm_highbd_lpf_vertical_generic_c, 12, 18, 18),
};

INSTANTIATE_TEST_SUITE_P(SSE4_1, LoopFilterTest,
                         ::testing::ValuesIn(kLoopFilterTest));
#endif  // HAVE_SSE4_1

#if HAVE_AVX2
std::vector<Params> MakeLpfTestParams(LoopFilterFunc horz,
                                      LoopFilterFunc vert) {
  static const int kBitDepths[] = { 8, 10, 12 };
  static const int kWidths[][2] = { { 4, 4 },   { 6, 8 },   { 8, 8 },
                                    { 6, 10 },  { 10, 10 }, { 14, 14 },
                                    { 14, 18 }, { 18, 18 } };
  const struct {
    LoopFilterFunc opt;
    LoopFilterFunc ref;
  } kFuncs[] = { { horz, &avm_highbd_lpf_horizontal_generic_c },
                 { vert, &avm_highbd_lpf_vertical_generic_c } };
  std::vector<Params> params;
  for (const auto &fn : kFuncs) {
    for (int bd : kBitDepths) {
      for (const auto &w : kWidths) {
        params.push_back(make_tuple(fn.opt, fn.ref, bd, w[0], w[1]));
      }
    }
  }
  return params;
}

INSTANTIATE_TEST_SUITE_P(AVX2, LoopFilterTest,
                         ::testing::ValuesIn(MakeLpfTestParams(
                             &avm_highbd_lpf_horizontal_generic_avx2,
                             &avm_highbd_lpf_vertical_generic_avx2)));
#endif  // HAVE_AVX2

GTEST_ALLOW_UNINSTANTIATED_PARAMETERIZED_TEST(LoopFilterTest);
}  // namespace
