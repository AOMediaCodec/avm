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

#include <cstdint>
#include <cstring>

#include "config/avm_config.h"
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "av2/common/alloccommon.h"
#include "av2/common/av2_common_int.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/encoder_utils.h"
#include "test/codec_factory.h"
#include "test/encode_test_driver.h"
#include "test/util.h"
#include "test/video_source.h"

namespace {

void InitCommonForRtEncoder(AV2_COMMON *cm) {
  memset(cm, 0, sizeof(*cm));
  cm->seq_params.sb_size = BLOCK_128X128;
  cm->seq_params.mib_size = mi_size_wide[BLOCK_128X128];
  cm->seq_params.mib_size_log2 = mi_size_wide_log2[BLOCK_128X128];
  av2_set_frame_sb_size(cm, BLOCK_128X128);
  cm->mi_params.free_mi = enc_free_mi;
  cm->mi_params.setup_mi = enc_setup_mi;
  cm->mi_params.set_mb_mi = enc_set_mb_mi_rt;
  cm->mi_params.mi_alloc_bsize = BLOCK_4X4;
}

void ExpectEncSetupMiOnlyZeroesActiveEntries(CommonModeInfoParams *mi_params,
                                             int active_entries, int capacity) {
  ASSERT_GT(active_entries, 0);
  ASSERT_LT(active_entries, capacity);

  // Stamp both the active region and the unused tail with a non-zero sentinel.
  memset(mi_params->mi_alloc, 0x5A, capacity * sizeof(*mi_params->mi_alloc));

  enc_setup_mi(mi_params);

  // Active region must be zeroed.
  const auto *first_bytes =
      reinterpret_cast<const uint8_t *>(&mi_params->mi_alloc[0]);
  const auto *last_active_bytes = reinterpret_cast<const uint8_t *>(
      &mi_params->mi_alloc[active_entries - 1]);
  EXPECT_EQ(first_bytes[0], 0u);
  EXPECT_EQ(last_active_bytes[sizeof(MB_MODE_INFO) - 1], 0u);

  // Unused tail beyond the active frame must not be touched by enc_setup_mi().
  const auto *first_tail_bytes =
      reinterpret_cast<const uint8_t *>(&mi_params->mi_alloc[active_entries]);
  const auto *last_tail_bytes =
      reinterpret_cast<const uint8_t *>(&mi_params->mi_alloc[capacity - 1]);
  EXPECT_EQ(first_tail_bytes[0], 0x5Au);
  EXPECT_EQ(last_tail_bytes[sizeof(MB_MODE_INFO) - 1], 0x5Au);
}

TEST(MiAllocTest, EncSetupMiOnlyZeroesActiveEntriesAtRtSpeed7) {
  AV2_COMMON cm;
  InitCommonForRtEncoder(&cm);

  // Initial allocation at speed 0 (as done during avm_codec_enc_init_ver
  // before --cpu-used=7 is applied): 1920x1128 aligns to 512x320 4x4 MIs.
  ASSERT_EQ(av2_alloc_context_buffers(&cm, 1920, 1128, /*speed=*/0), 0);
  EXPECT_EQ(cm.mi_params.mi_alloc_bsize, BLOCK_4X4);
  const int capacity_4x4 = 512 * 320;
  EXPECT_EQ(cm.mi_params.mi_alloc_size, capacity_4x4);

  // Switching to RT speed 7 raises mi_alloc_bsize to BLOCK_8X8, which only
  // uses 256x160 active entries (4x smaller). enc_setup_mi() must zero only
  // the active 8x8 entries rather than the full 4x4 buffer capacity.
  ASSERT_EQ(av2_alloc_context_buffers(&cm, 1920, 1128, /*speed=*/7), 0);
  EXPECT_EQ(cm.mi_params.mi_alloc_bsize, BLOCK_8X8);
  EXPECT_EQ(cm.mi_params.mi_alloc_size, capacity_4x4);

  const int active_8x8 = 256 * 160;
  ExpectEncSetupMiOnlyZeroesActiveEntries(&cm.mi_params, active_8x8,
                                          capacity_4x4);

  av2_free_context_buffers(&cm);
  EXPECT_EQ(cm.mi_params.mi_alloc_size, 0);
  EXPECT_EQ(cm.mi_params.mi_grid_size, 0);
}

TEST(MiAllocTest, EncSetupMiOnlyZeroesActiveEntriesOnDownscaledFrame) {
  AV2_COMMON cm;
  InitCommonForRtEncoder(&cm);

  // Allocate at 1920x1128 speed 7 (BLOCK_8X8, 40960 entries), then downscale
  // to 960x540 at speed 7 (same BLOCK_8X8 floor, active entries = 128x96).
  ASSERT_EQ(av2_alloc_context_buffers(&cm, 1920, 1128, /*speed=*/7), 0);
  const int capacity = 256 * 160;
  ASSERT_EQ(cm.mi_params.mi_alloc_size, capacity);

  ASSERT_EQ(av2_alloc_context_buffers(&cm, 960, 540, /*speed=*/7), 0);
  EXPECT_EQ(cm.mi_params.mi_alloc_bsize, BLOCK_8X8);
  EXPECT_EQ(cm.mi_params.mi_alloc_size, capacity);

  const int aligned_mi_rows = calc_mi_size(cm.mi_params.mi_rows);
  const int alloc_size_1d = mi_size_wide[cm.mi_params.mi_alloc_bsize];
  const int active_entries =
      cm.mi_params.mi_alloc_stride * (aligned_mi_rows / alloc_size_1d);
  ExpectEncSetupMiOnlyZeroesActiveEntries(&cm.mi_params, active_entries,
                                          capacity);

  av2_free_context_buffers(&cm);
  EXPECT_EQ(cm.mi_params.mi_alloc_size, 0);
  EXPECT_EQ(cm.mi_params.mi_grid_size, 0);
}

#if CONFIG_AV2_DECODER
// End-to-end realtime speed-switch test (speed 0 -> 7 -> 6 -> 7) verifying
// encoding and decoding succeed cleanly with no mismatch or sanitizer errors.
class MiAllocSpeedSwitchTest : public ::libavm_test::CodecTestWithParam<int>,
                               public ::libavm_test::EncoderTest {
 protected:
  MiAllocSpeedSwitchTest()
      : EncoderTest(GET_PARAM(0)), threads_(GET_PARAM(1)) {}
  ~MiAllocSpeedSwitchTest() override = default;

  void SetUp() override {
    ASSERT_EQ(AVM_CODEC_OK,
              codec_->DefaultEncoderConfig(&cfg_, AVM_USAGE_REALTIME));
    passes_ = 1;
    cfg_.g_usage = AVM_USAGE_REALTIME;
    cfg_.g_lag_in_frames = 0;
    cfg_.g_threads = threads_;
    cfg_.rc_end_usage = AVM_CBR;
    cfg_.rc_target_bitrate = 500;
    cfg_.enable_tcq = 0;
  }

  void PreEncodeFrameHook(::libavm_test::VideoSource *video,
                          ::libavm_test::Encoder *encoder) override {
    if (video->frame() == 0) {
      encoder->Control(AVME_SET_CPUUSED, 7);
      encoder->Control(AV2E_SET_AQ_MODE, 3);
      encoder->Control(AV2E_SET_ROW_MT, 1);
    } else if (video->frame() == 3) {
      encoder->Control(AVME_SET_CPUUSED, 6);
    } else if (video->frame() == 6) {
      encoder->Control(AVME_SET_CPUUSED, 7);
    }
  }

  int threads_;
};

TEST_P(MiAllocSpeedSwitchTest, RealtimeSpeedSwitch7To6To7) {
  ::libavm_test::RandomVideoSource video;
  video.SetSize(352, 288);
  video.set_limit(9);
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
}

#if CONFIG_MULTITHREAD
AV2_INSTANTIATE_TEST_SUITE(MiAllocSpeedSwitchTest, ::testing::Values(1, 2));
#else
AV2_INSTANTIATE_TEST_SUITE(MiAllocSpeedSwitchTest, ::testing::Values(1));
#endif  // CONFIG_MULTITHREAD
#endif  // CONFIG_AV2_DECODER

}  // namespace
