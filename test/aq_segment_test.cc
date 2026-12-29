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

#include <string>

#include "config/avm_config.h"

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"
#include "test/codec_factory.h"
#include "test/encode_test_driver.h"
#include "test/i420_video_source.h"
#include "test/util.h"

namespace {

class AqSegmentTest
    : public ::libavm_test::CodecTestWith3Params<libavm_test::TestMode, int,
                                                 int>,
      public ::libavm_test::EncoderTest {
 protected:
  AqSegmentTest() : EncoderTest(GET_PARAM(0)) {}
  virtual ~AqSegmentTest() {}

  virtual void SetUp() {
    InitializeConfig();
    SetMode(GET_PARAM(1));
    set_cpu_used_ = GET_PARAM(2);
    aq_mode_ = 0;
  }

  virtual void PreEncodeFrameHook(::libavm_test::VideoSource *video,
                                  ::libavm_test::Encoder *encoder) {
    if (video->frame() == 0) {
      encoder->Control(AVME_SET_CPUUSED, set_cpu_used_);
      encoder->Control(AV2E_SET_AQ_MODE, aq_mode_);
      encoder->Control(AV2E_SET_DELTAQ_MODE, deltaq_mode_);
      encoder->Control(AVME_SET_MAX_INTRA_BITRATE_PCT, 100);
      if (sb_size_ != AVM_SUPERBLOCK_SIZE_DYNAMIC) {
        encoder->Control(AV2E_SET_SUPERBLOCK_SIZE, sb_size_);
      }
      if (tune_content_ != AVM_CONTENT_DEFAULT) {
        encoder->Control(AV2E_SET_TUNE_CONTENT, tune_content_);
      }
      if (row_mt_) {
        encoder->Control(AV2E_SET_ROW_MT, 1);
        encoder->Control(AV2E_SET_TILE_COLUMNS, 1);
      }
    }
  }

  void DoTest(int aq_mode) {
    aq_mode_ = aq_mode;
    deltaq_mode_ = 0;
    sb_size_ = AVM_SUPERBLOCK_SIZE_DYNAMIC;
    tune_content_ = AVM_CONTENT_DEFAULT;
    row_mt_ = 0;
    cfg_.kf_max_dist = 12;
    cfg_.rc_min_quantizer = 60;
    cfg_.rc_max_quantizer = 224;
    cfg_.rc_end_usage = AVM_CBR;
    cfg_.g_lag_in_frames = 6;
    cfg_.rc_buf_initial_sz = 500;
    cfg_.rc_buf_optimal_sz = 500;
    cfg_.rc_buf_sz = 1000;
    cfg_.rc_target_bitrate = 300;
    ::libavm_test::I420VideoSource video("hantro_collage_w352h288.yuv", 352,
                                         288, 30, 1, 0, 15);
    ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  }

  void DoTestRt(int aq_mode) {
    const avm_codec_err_t res =
        codec_->DefaultEncoderConfig(&cfg_, AVM_USAGE_REALTIME);
    ASSERT_EQ(AVM_CODEC_OK, res);
    passes_ = 1;
    cfg_.g_usage = AVM_USAGE_REALTIME;
    aq_mode_ = aq_mode;
    deltaq_mode_ = 0;
    sb_size_ = AVM_SUPERBLOCK_SIZE_DYNAMIC;
    tune_content_ = AVM_CONTENT_DEFAULT;
    row_mt_ = 0;
    cfg_.kf_max_dist = 12;
    cfg_.rc_min_quantizer = 20;
    cfg_.rc_max_quantizer = 224;
    cfg_.rc_end_usage = AVM_CBR;
    cfg_.g_lag_in_frames = 0;
    cfg_.rc_buf_initial_sz = 500;
    cfg_.rc_buf_optimal_sz = 500;
    cfg_.rc_buf_sz = 1000;
    cfg_.rc_target_bitrate = 300;
    cfg_.enable_tcq = 0;
    ::libavm_test::I420VideoSource video("hantro_collage_w352h288.yuv", 352,
                                         288, 30, 1, 0, 15);
    ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  }

  int set_cpu_used_;
  int aq_mode_;
  int deltaq_mode_;
  avm_superblock_size_t sb_size_ = AVM_SUPERBLOCK_SIZE_DYNAMIC;
  avm_tune_content tune_content_ = AVM_CONTENT_DEFAULT;
  int row_mt_ = 0;
};

// Validate that this AQ segmentation mode (1-variance_aq, 2-complexity_aq,
// 3-cyclic_refresh_aq) encodes and decodes without a mismatch.
TEST_P(AqSegmentTest, TestNoMisMatch) { DoTest(GET_PARAM(3)); }

class AqSegmentTestLarge : public AqSegmentTest {};

TEST_P(AqSegmentTestLarge, TestNoMisMatch) { DoTest(GET_PARAM(3)); }

class AqSegmentTestRt : public AqSegmentTest {};

TEST_P(AqSegmentTestRt, TestNoMisMatch) { DoTestRt(GET_PARAM(3)); }

// Validate that cyclic refresh (aq_mode=3) in realtime mode works across
// superblock sizes (64x64, 128x128, 256x256, dynamic), screen content, and
// multi-threaded row-MT encoding without mismatch.
class CyclicRefreshRtTest
    : public ::libavm_test::CodecTestWith3Params<int, avm_superblock_size_t,
                                                 avm_tune_content>,
      public ::libavm_test::EncoderTest {
 protected:
  CyclicRefreshRtTest()
      : EncoderTest(GET_PARAM(0)), cpu_used_(GET_PARAM(1)),
        sb_size_(GET_PARAM(2)), tune_content_(GET_PARAM(3)) {}
  virtual ~CyclicRefreshRtTest() {}

  virtual void SetUp() {
    const avm_codec_err_t res =
        codec_->DefaultEncoderConfig(&cfg_, AVM_USAGE_REALTIME);
    ASSERT_EQ(AVM_CODEC_OK, res);
    passes_ = 1;
    cfg_.g_usage = AVM_USAGE_REALTIME;
    cfg_.rc_end_usage = AVM_CBR;
    cfg_.g_lag_in_frames = 0;
    cfg_.kf_max_dist = 45;
    cfg_.rc_min_quantizer = 20;
    cfg_.rc_max_quantizer = 224;
    cfg_.rc_buf_initial_sz = 500;
    cfg_.rc_buf_optimal_sz = 600;
    cfg_.rc_buf_sz = 1000;
    cfg_.rc_target_bitrate = 250;
    cfg_.g_threads = 2;
    cfg_.enable_tcq = 0;
  }

  virtual void PreEncodeFrameHook(::libavm_test::VideoSource *video,
                                  ::libavm_test::Encoder *encoder) {
    if (video->frame() == 0) {
      encoder->Control(AVME_SET_CPUUSED, cpu_used_);
      encoder->Control(AV2E_SET_AQ_MODE, 3);
      encoder->Control(AV2E_SET_SUPERBLOCK_SIZE, sb_size_);
      encoder->Control(AV2E_SET_TUNE_CONTENT, tune_content_);
      encoder->Control(AV2E_SET_ROW_MT, 1);
      encoder->Control(AV2E_SET_TILE_COLUMNS, 1);
      if (dpb_size_ > 0) {
        encoder->SetOption("dpb-size", std::to_string(dpb_size_).c_str());
      }
      encoder->Control(AV2E_SET_MAX_REFERENCE_FRAMES, max_reference_frames_);
      encoder->Control(AV2E_SET_ENABLE_EXPLICIT_REF_FRAME_MAP,
                       explicit_ref_frame_map_);
    }
  }

  int cpu_used_;
  avm_superblock_size_t sb_size_;
  avm_tune_content tune_content_;
  int max_reference_frames_ = 1;
  int dpb_size_ = 0;
  int explicit_ref_frame_map_ = 1;
};

TEST_P(CyclicRefreshRtTest, TestSuperblockSizesAndContent) {
  ::libavm_test::I420VideoSource video("hantro_collage_w352h288.yuv", 352, 288,
                                       30, 1, 0, 40);
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
}

TEST_P(CyclicRefreshRtTest, TestSuperblockSizesAndContentMultiRef) {
  max_reference_frames_ = 3;
  dpb_size_ = 3;
  for (int explicit_ref_frame_map : { 0, 1 }) {
    explicit_ref_frame_map_ = explicit_ref_frame_map;
    ::libavm_test::I420VideoSource video("hantro_collage_w352h288.yuv", 352,
                                         288, 30, 1, 0, 25);
    ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  }
}

// Validate that this delta q mode
// encodes and decodes without a mismatch.
TEST_P(AqSegmentTest, TestNoMisMatchExtDeltaQ) {
  if (aq_mode_ != 0) {
    return;  // Combination not valid.
  }
  cfg_.rc_end_usage = AVM_CQ;
  deltaq_mode_ = 2;
  cfg_.rc_min_quantizer = 200;
  cfg_.rc_max_quantizer = 224;
  ::libavm_test::I420VideoSource video("hantro_collage_w352h288.yuv", 352, 288,
                                       30, 1, 0, 15);

  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
}

// A small textured clip that pans at a constant speed, so that many frames are
// coded as TIP direct output.
class PanningVideoSource : public ::libavm_test::DummyVideoSource {
 public:
  PanningVideoSource(unsigned int size, unsigned int limit) {
    SetSize(size, size);
    set_limit(limit);
  }

 protected:
  static int Triangle(int x, int period) {
    const int phase = x % (2 * period);
    return phase < period ? phase : 2 * period - phase;
  }

  virtual void FillFrame() {
    for (int plane = 0; plane < 3; ++plane) {
      const int w = plane ? (img_->d_w + 1) >> 1 : img_->d_w;
      const int h = plane ? (img_->d_h + 1) >> 1 : img_->d_h;
      for (int y = 0; y < h; ++y) {
        uint8_t *const row = img_->planes[plane] + y * img_->stride[plane];
        for (int x = 0; x < w; ++x) {
          const int tx = x + 2 * frame_;
          const int ty = y + frame_;
          row[x] = plane ? 128
                         : 40 + 7 * Triangle(tx, 13) + 5 * Triangle(ty, 11) +
                               ((tx * 37 + ty * 101 + tx * ty * 13) & 15);
        }
      }
    }
  }
};

// Segmentation information is not coded for TIP direct output frames. Validate
// that such frames do not cause a mismatch in the frames that follow them.
class AqSegmentTipOutputTest
    : public ::libavm_test::CodecTestWith3Params<int, int, int>,
      public ::libavm_test::EncoderTest {
 protected:
  AqSegmentTipOutputTest()
      : EncoderTest(GET_PARAM(0)), aq_mode_(GET_PARAM(1)), size_(GET_PARAM(2)),
        qp_(GET_PARAM(3)) {}
  virtual ~AqSegmentTipOutputTest() {}

  virtual void SetUp() {
    InitializeConfig();
    SetMode(::libavm_test::kOnePassGood);
    cfg_.rc_end_usage = AVM_Q;
    cfg_.g_lag_in_frames = aq_mode_ == 3 ? 0 : 19;
  }

  virtual void PreEncodeFrameHook(::libavm_test::VideoSource *video,
                                  ::libavm_test::Encoder *encoder) {
    if (video->frame() == 0) {
      encoder->Control(AVME_SET_CPUUSED, 6);
      encoder->Control(AVME_SET_QP, qp_);
      encoder->Control(AV2E_SET_AQ_MODE, aq_mode_);
    }
  }

  int aq_mode_;
  int size_;
  int qp_;
};

TEST_P(AqSegmentTipOutputTest, TestNoMisMatch) {
  PanningVideoSource video(size_, 20);
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
}

AV2_INSTANTIATE_TEST_SUITE(AqSegmentTipOutputTest, ::testing::Values(1, 3),
                           ::testing::Values(16, 32),
                           ::testing::Values(120, 161, 220));

AV2_INSTANTIATE_TEST_SUITE(AqSegmentTest,
                           ::testing::Values(::libavm_test::kOnePassGood),
                           ::testing::Values(6), ::testing::Range(0, 4));
AV2_INSTANTIATE_TEST_SUITE(AqSegmentTestLarge,
                           ::testing::Values(::libavm_test::kOnePassGood),
                           ::testing::Values(4), ::testing::Range(0, 4));
AV2_INSTANTIATE_TEST_SUITE(AqSegmentTestRt,
                           ::testing::Values(::libavm_test::kOnePassGood),
                           ::testing::Range(7, 11), ::testing::Range(0, 4));
AV2_INSTANTIATE_TEST_SUITE(
    CyclicRefreshRtTest, ::testing::Values(7, 9),
    ::testing::Values(AVM_SUPERBLOCK_SIZE_64X64, AVM_SUPERBLOCK_SIZE_128X128,
                      AVM_SUPERBLOCK_SIZE_256X256, AVM_SUPERBLOCK_SIZE_DYNAMIC),
    ::testing::Values(AVM_CONTENT_DEFAULT, AVM_CONTENT_SCREEN));
}  // namespace
