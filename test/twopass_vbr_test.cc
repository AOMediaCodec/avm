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

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "config/avm_config.h"
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "av2/common/enums.h"
#include "avm/avm_encoder.h"
#include "avm/avm_image.h"
#include "avm/avmcx.h"
#include "test/codec_factory.h"
#include "test/encode_test_driver.h"
#include "test/i420_video_source.h"
#include "test/md5_helper.h"
#include "test/util.h"
#include "test/video_source.h"

namespace {

// Deterministic synthetic video source with structured motion and optional
// abrupt scene cut. Because FillFrame() is a pure function of (x, y, frame_),
// Pass 1 and Pass 2 always see bit-identical input frames.
class MovingPatternVideoSource : public ::libavm_test::DummyVideoSource {
 public:
  MovingPatternVideoSource(unsigned int width, unsigned int height,
                           unsigned int limit, int fps = 30,
                           avm_img_fmt_t format = AVM_IMG_FMT_I420,
                           unsigned int scene_cut_frame = 0)
      : fps_(fps), scene_cut_frame_(scene_cut_frame) {
    set_limit(limit);
    SetImageFormat(format);
    SetSize(width, height);
  }

  avm_rational_t timebase() const override {
    const avm_rational_t t = { 1, fps_ };
    return t;
  }

 protected:
  void FillFrame() override {
    if (!img_ || frame_ >= limit_) return;

    const bool highbd = (img_->fmt & AVM_IMG_FMT_HIGHBITDEPTH) != 0;
    const bool scene2 = (scene_cut_frame_ > 0 && frame_ >= scene_cut_frame_);
    const int f =
        static_cast<int>(scene2 ? (frame_ - scene_cut_frame_) : frame_);
    const int dx = scene2 ? (-f * 4) : (f * 3);
    const int dy = scene2 ? (f * 3) : (f * 2);

    const int y_w = avm_img_plane_width(img_, AVM_PLANE_Y);
    const int y_h = avm_img_plane_height(img_, AVM_PLANE_Y);
    const int box_x = ((f * 5) % std::max(1, y_w - 24));
    const int box_y = ((f * 3) % std::max(1, y_h - 24));

    for (int y = 0; y < y_h; ++y) {
      uint8_t *row8 = img_->planes[AVM_PLANE_Y] + y * img_->stride[AVM_PLANE_Y];
      uint16_t *row16 = reinterpret_cast<uint16_t *>(row8);
      for (int x = 0; x < y_w; ++x) {
        int val;
        if (!scene2) {
          const int sx = x + dx;
          const int sy = y + dy;
          const int grad = ((sx * 2 + sy) & 0x3f);
          const int checker = ((((sx >> 3) ^ (sy >> 3)) & 1) != 0) ? 20 : 0;
          const int detail = (((x * 13 + y * 7 + f * 3) & 0x07) - 4);
          val = 28 + grad + checker + detail;
          if (x >= box_x && x < box_x + 24 && y >= box_y && y < box_y + 24) {
            val = 128 - ((x - box_x) * 2);
          }
        } else {
          // High-luminance scene with slow coherent motion so frame
          // scene_cut_frame_ has near-zero inter prediction from Scene 1 while
          // subsequent Scene 2 frames predict cleanly from it.
          const int sx = x + f;
          const int sy = y + (f >> 1);
          const int stripes = ((sx / 12) & 1) ? 220 : 176;
          const int wave = ((sy * 2) & 0x0f);
          val = stripes + wave;
        }
        val = std::max(16, std::min(235, val));
        if (highbd) {
          row16[x] = static_cast<uint16_t>(val << 2);
        } else {
          row8[x] = static_cast<uint8_t>(val);
        }
      }
    }

    for (int plane = AVM_PLANE_U; plane <= AVM_PLANE_V; ++plane) {
      const int cw = avm_img_plane_width(img_, plane);
      const int ch = avm_img_plane_height(img_, plane);
      for (int y = 0; y < ch; ++y) {
        uint8_t *row8 = img_->planes[plane] + y * img_->stride[plane];
        uint16_t *row16 = reinterpret_cast<uint16_t *>(row8);
        for (int x = 0; x < cw; ++x) {
          int cval;
          if (!scene2) {
            cval = (plane == AVM_PLANE_U) ? (104 + ((x + y + f) & 0x1f))
                                          : (132 + ((x * 2 + f) & 0x1f));
          } else {
            cval = (plane == AVM_PLANE_U) ? (156 + ((y * 2 + f) & 0x1f))
                                          : (84 + ((x + f) & 0x1f));
          }
          if (highbd) {
            row16[x] = static_cast<uint16_t>(cval << 2);
          } else {
            row8[x] = static_cast<uint8_t>(cval);
          }
        }
      }
    }
  }

  int fps_;
  unsigned int scene_cut_frame_;
};

// Shared base harness for 2-pass VBR / CQ unit and end-to-end tests.
class TwoPassVbrTestBase : public ::libavm_test::EncoderTest {
 protected:
  explicit TwoPassVbrTestBase(const ::libavm_test::CodecFactory *codec)
      : EncoderTest(codec) {}

  void ResetRunState() {
    current_pass_ = 0;
    encoder_initialized_ = false;
    active_encoder_ = nullptr;
    pass1_stats_pkts_ = 0;
    pass1_frame_pkts_ = 0;
    pass1_stats_bytes_.clear();
    pass1_stats_pkt_sizes_.clear();
    pass2_visible_frames_ = 0;
    pass2_non_null_frame_pkts_ = 0;
    pass2_decoded_frames_ = 0;
    pass2_total_bytes_ = 0;
    pass2_psnr_sum_ = 0.0;
    pass2_psnr_frames_ = 0;
    pass2_keyframe_indices_.clear();
    pass2_frame_sizes_.clear();
    pass2_enc_md5s_.clear();
    pass2_dec_md5s_.clear();
    pass2_qindices_.clear();
  }

  void InitDefaultTwoPassVbrConfig() {
    InitializeConfig();
    SetMode(::libavm_test::kTwoPassGood);
    cfg_.rc_end_usage = AVM_VBR;
    cfg_.g_lag_in_frames = 19;
    cfg_.kf_mode = AVM_KF_AUTO;
    cfg_.kf_min_dist = 0;
    cfg_.kf_max_dist = 150;
    cfg_.g_threads = 1;
    init_flags_ = AVM_CODEC_USE_PSNR;
  }

  void BeginPassHook(unsigned int pass) override {
    current_pass_ = pass;
    encoder_initialized_ = false;
    active_encoder_ = nullptr;
    if (pass == 0) {
      pass1_stats_pkts_ = 0;
      pass1_frame_pkts_ = 0;
      pass1_stats_bytes_.clear();
      pass1_stats_pkt_sizes_.clear();
    } else {
      pass2_visible_frames_ = 0;
      pass2_non_null_frame_pkts_ = 0;
      pass2_decoded_frames_ = 0;
      pass2_total_bytes_ = 0;
      pass2_psnr_sum_ = 0.0;
      pass2_psnr_frames_ = 0;
      pass2_keyframe_indices_.clear();
      pass2_frame_sizes_.clear();
      pass2_enc_md5s_.clear();
      pass2_dec_md5s_.clear();
      pass2_qindices_.clear();
    }
  }

  void EndPassHook() override { active_encoder_ = nullptr; }

  void PreEncodeFrameHook(::libavm_test::VideoSource * /*video*/,
                          ::libavm_test::Encoder *encoder) override {
    active_encoder_ = encoder;
    if (!encoder_initialized_) {
      encoder->Control(AVME_SET_CPUUSED, cpu_used_);
      encoder->Control(AVME_SET_ENABLEAUTOALTREF, enable_auto_alt_ref_);
      encoder->Control(AV2E_SET_ENABLE_TPL_MODEL, enable_tpl_model_);
      encoder->Control(AV2E_SET_DELTAQ_MODE, deltaq_mode_);
      if (cfg_.rc_end_usage == AVM_CQ || cfg_.rc_end_usage == AVM_Q) {
        encoder->Control(AVME_SET_QP, qp_);
      }
      if (tile_columns_ >= 0) {
        encoder->Control(AV2E_SET_TILE_COLUMNS, tile_columns_);
      }
      if (row_mt_ >= 0) {
        encoder->Control(AV2E_SET_ROW_MT, row_mt_);
      }
      if (superblock_size_ >= 0) {
        encoder->Control(AV2E_SET_SUPERBLOCK_SIZE, superblock_size_);
      }
      if (enable_keyframe_filtering_ >= 0) {
        encoder->Control(AV2E_SET_ENABLE_KEYFRAME_FILTERING,
                         enable_keyframe_filtering_);
      }
      encoder_initialized_ = true;
    }
  }

  void StatsPktHook(const avm_codec_cx_pkt_t *pkt) override {
    ++pass1_stats_pkts_;
    const size_t sz = pkt->data.twopass_stats.sz;
    pass1_stats_pkt_sizes_.push_back(sz);
    if (record_md5_and_stats_ && pkt->data.twopass_stats.buf != nullptr &&
        sz > 0) {
      pass1_stats_bytes_.append(
          reinterpret_cast<const char *>(pkt->data.twopass_stats.buf), sz);
    }
  }

  void FramePktHook(const avm_codec_cx_pkt_t *pkt,
                    ::libavm_test::DxDataIterator * /*dec_iter*/) override {
    if (pkt->kind != AVM_CODEC_CX_FRAME_PKT &&
        pkt->kind != AVM_CODEC_CX_FRAME_NULL_PKT) {
      return;
    }
    if (current_pass_ == 0) {
      ++pass1_frame_pkts_;
      return;
    }

    if ((pkt->data.frame.flags & AVM_FRAME_IS_KEY) != 0) {
      pass2_keyframe_indices_.push_back(pass2_visible_frames_);
    }
    ++pass2_visible_frames_;

    const bool is_non_null = (pkt->kind == AVM_CODEC_CX_FRAME_PKT);
    const size_t pkt_sz = is_non_null ? pkt->data.frame.sz : 0u;
    if (is_non_null) {
      ++pass2_non_null_frame_pkts_;
      pass2_total_bytes_ += pkt_sz;
    }

    if (record_md5_and_stats_) {
      pass2_frame_sizes_.push_back(pkt_sz);
      if (is_non_null && pkt->data.frame.buf != nullptr && pkt_sz > 0) {
        ::libavm_test::MD5 md5;
        md5.Add(reinterpret_cast<const uint8_t *>(pkt->data.frame.buf), pkt_sz);
        pass2_enc_md5s_.emplace_back(md5.Get());
      } else {
        pass2_enc_md5s_.emplace_back("null");
      }
    }

    if (record_quantizers_ && active_encoder_ != nullptr) {
      int last_q = -1;
      active_encoder_->Control(AVME_GET_LAST_QUANTIZER, &last_q);
      pass2_qindices_.push_back(last_q);
    }
  }

  void PSNRPktHook(const avm_codec_cx_pkt_t *pkt) override {
    if (current_pass_ == 1) {
      pass2_psnr_sum_ += pkt->data.psnr.psnr[0];
      ++pass2_psnr_frames_;
    }
  }

  void DecompressedFrameHook(const avm_image_t &img,
                             avm_codec_pts_t /*pts*/) override {
    if (current_pass_ == 1) {
      ++pass2_decoded_frames_;
      if (record_md5_and_stats_) {
        ::libavm_test::MD5 md5;
        md5.Add(&img);
        pass2_dec_md5s_.emplace_back(md5.Get());
      }
    }
  }

  double EffectiveBitrateKbps(double fps) const {
    if (pass2_visible_frames_ == 0) return 0.0;
    return (static_cast<double>(pass2_total_bytes_) * 8.0 * fps) /
           (static_cast<double>(pass2_visible_frames_) * 1000.0);
  }

  double AveragePsnr() const {
    if (pass2_psnr_frames_ == 0) return 0.0;
    return pass2_psnr_sum_ / static_cast<double>(pass2_psnr_frames_);
  }

  void ExpectStandardTwoPassCounts(unsigned int expected_frames) const {
    EXPECT_EQ(pass1_frame_pkts_, 0u);
    EXPECT_EQ(pass1_stats_pkts_, expected_frames + 1);
    ASSERT_FALSE(pass1_stats_pkt_sizes_.empty());
    const size_t pkt_sz = pass1_stats_pkt_sizes_[0];
    EXPECT_GT(pkt_sz, 0u);
    for (size_t sz : pass1_stats_pkt_sizes_) {
      EXPECT_EQ(sz, pkt_sz);
    }
    EXPECT_EQ(pass2_visible_frames_, expected_frames);
    EXPECT_GT(pass2_non_null_frame_pkts_, 0u);
    EXPECT_GT(pass2_total_bytes_, 0u);
    EXPECT_EQ(pass2_psnr_frames_, expected_frames);
#if CONFIG_AV2_DECODER
    EXPECT_EQ(pass2_decoded_frames_, expected_frames);
#endif
  }

  int cpu_used_ = 6;
  int enable_auto_alt_ref_ = 1;
  int enable_tpl_model_ = 1;
  int deltaq_mode_ = 1;
  int qp_ = 150;
  int tile_columns_ = -1;
  int row_mt_ = -1;
  int superblock_size_ = -1;
  int enable_keyframe_filtering_ = -1;
  bool record_md5_and_stats_ = false;
  bool record_quantizers_ = false;

  unsigned int current_pass_ = 0;
  bool encoder_initialized_ = false;
  ::libavm_test::Encoder *active_encoder_ = nullptr;

  unsigned int pass1_stats_pkts_ = 0;
  unsigned int pass1_frame_pkts_ = 0;
  std::string pass1_stats_bytes_;
  std::vector<size_t> pass1_stats_pkt_sizes_;

  unsigned int pass2_visible_frames_ = 0;
  unsigned int pass2_non_null_frame_pkts_ = 0;
  unsigned int pass2_decoded_frames_ = 0;
  size_t pass2_total_bytes_ = 0;
  double pass2_psnr_sum_ = 0.0;
  unsigned int pass2_psnr_frames_ = 0;
  std::vector<unsigned int> pass2_keyframe_indices_;
  std::vector<size_t> pass2_frame_sizes_;
  std::vector<std::string> pass2_enc_md5s_;
  std::vector<std::string> pass2_dec_md5s_;
  std::vector<int> pass2_qindices_;
};

// Direct C API unit test verifying second-pass statistics validation in
// avm_codec_enc_init().
TEST(TwoPassVbrApiTest, RejectsInvalidSecondPassStats) {
  constexpr unsigned int kWidth = 64;
  constexpr unsigned int kHeight = 64;
  constexpr unsigned int kNumFrames = 4;

  avm_codec_iface_t *iface = avm_codec_av2_cx();
  ASSERT_NE(iface, nullptr);

  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_timebase.num = 1;
  cfg.g_timebase.den = 30;
  cfg.g_pass = AVM_RC_FIRST_PASS;
  cfg.rc_end_usage = AVM_VBR;
  cfg.rc_target_bitrate = 150;
  cfg.g_lag_in_frames = 4;

  // Run Pass 1 to collect valid statistics packets.
  avm_codec_ctx_t enc;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AVME_SET_CPUUSED, 6));

  MovingPatternVideoSource video(kWidth, kHeight, kNumFrames);
  std::vector<uint8_t> stats_buf;
  size_t stats_pkt_sz = 0;
  unsigned int stats_pkt_count = 0;
  unsigned int frame_pkt_count = 0;

  auto drain_pass1 = [&]() {
    avm_codec_iter_t iter = nullptr;
    while (const avm_codec_cx_pkt_t *pkt = avm_codec_get_cx_data(&enc, &iter)) {
      if (pkt->kind == AVM_CODEC_STATS_PKT) {
        ++stats_pkt_count;
        const size_t sz = pkt->data.twopass_stats.sz;
        ASSERT_GT(sz, 0u);
        if (stats_pkt_sz == 0) {
          stats_pkt_sz = sz;
        } else {
          EXPECT_EQ(sz, stats_pkt_sz);
        }
        const auto *bytes =
            reinterpret_cast<const uint8_t *>(pkt->data.twopass_stats.buf);
        stats_buf.insert(stats_buf.end(), bytes, bytes + sz);
      } else if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) {
        ++frame_pkt_count;
      }
    }
  };

  for (video.Begin(); video.img() != nullptr; video.Next()) {
    ASSERT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, video.img(), video.pts(),
                                             video.duration(), 0));
    ASSERT_NO_FATAL_FAILURE(drain_pass1());
  }
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, nullptr, 0, 0, 0));
  ASSERT_NO_FATAL_FAILURE(drain_pass1());
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));

  ASSERT_EQ(frame_pkt_count, 0u);
  ASSERT_EQ(stats_pkt_count, kNumFrames + 1);
  ASSERT_EQ(stats_buf.size(), (kNumFrames + 1) * stats_pkt_sz);

  cfg.g_pass = AVM_RC_LAST_PASS;

  // 1. NULL stats buffer.
  cfg.rc_twopass_stats_in.buf = nullptr;
  cfg.rc_twopass_stats_in.sz = 0;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, iface, &cfg, 0));

  // 2. Truncated stats buffer (size not a multiple of FIRSTPASS_STATS).
  cfg.rc_twopass_stats_in.buf = stats_buf.data();
  cfg.rc_twopass_stats_in.sz = stats_buf.size() - 1;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, iface, &cfg, 0));

  // 3. Fewer than two stats packets.
  cfg.rc_twopass_stats_in.buf = stats_buf.data();
  cfg.rc_twopass_stats_in.sz = stats_pkt_sz;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, iface, &cfg, 0));

  // 4. Missing EOS summary packet (only the per-frame packets).
  cfg.rc_twopass_stats_in.buf = stats_buf.data();
  cfg.rc_twopass_stats_in.sz = kNumFrames * stats_pkt_sz;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, iface, &cfg, 0));

  // 5. Complete valid stats buffer succeeds and produces all encoded frames.
  cfg.rc_twopass_stats_in.buf = stats_buf.data();
  cfg.rc_twopass_stats_in.sz = stats_buf.size();
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AVME_SET_CPUUSED, 6));

  unsigned int pass2_frames = 0;
  size_t pass2_bytes = 0;
  auto drain_pass2 = [&]() {
    avm_codec_iter_t iter = nullptr;
    while (const avm_codec_cx_pkt_t *pkt = avm_codec_get_cx_data(&enc, &iter)) {
      if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) {
        EXPECT_GT(pkt->data.frame.sz, 0u);
        pass2_bytes += pkt->data.frame.sz;
        ++pass2_frames;
      } else if (pkt->kind == AVM_CODEC_CX_FRAME_NULL_PKT) {
        ++pass2_frames;
      }
    }
  };

  for (video.Begin(); video.img() != nullptr; video.Next()) {
    ASSERT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, video.img(), video.pts(),
                                             video.duration(), 0));
    drain_pass2();
  }
  for (int flush = 0; flush < 64 && pass2_frames < kNumFrames; ++flush) {
    ASSERT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, nullptr, 0, 0, 0));
    drain_pass2();
  }
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
  EXPECT_EQ(pass2_frames, kNumFrames);
  EXPECT_GT(pass2_bytes, 0u);
}

class TwoPassVbrUnitTest
    : public ::libavm_test::CodecTestWithParam<::libavm_test::TestMode>,
      public TwoPassVbrTestBase {
 protected:
  TwoPassVbrUnitTest() : TwoPassVbrTestBase(GET_PARAM(0)) {}

  void SetUp() override {
    ResetRunState();
    InitDefaultTwoPassVbrConfig();
    SetMode(GET_PARAM(1));
  }
};

TEST_P(TwoPassVbrUnitTest, DeterministicBitExactOutput) {
  constexpr unsigned int kNumFrames = 12;
  MovingPatternVideoSource video(128, 96, kNumFrames);
  cfg_.rc_target_bitrate = 200;
  cfg_.g_lag_in_frames = 12;
  cpu_used_ = 6;
  record_md5_and_stats_ = true;

  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  const std::string ref_stats = pass1_stats_bytes_;
  const std::vector<size_t> ref_sizes = pass2_frame_sizes_;
  const std::vector<std::string> ref_enc_md5s = pass2_enc_md5s_;
  const std::vector<std::string> ref_dec_md5s = pass2_dec_md5s_;

  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  EXPECT_EQ(pass1_stats_bytes_, ref_stats);
  EXPECT_EQ(pass2_frame_sizes_, ref_sizes);
  EXPECT_EQ(pass2_enc_md5s_, ref_enc_md5s);
  EXPECT_EQ(pass2_dec_md5s_, ref_dec_md5s);
}

TEST_P(TwoPassVbrUnitTest, ZeroLagNoAltRef) {
  constexpr unsigned int kNumFrames = 25;
  constexpr int kFps = 30;
  MovingPatternVideoSource video(160, 120, kNumFrames, kFps);
  cfg_.rc_target_bitrate = 200;
  cfg_.g_lag_in_frames = 0;
  enable_auto_alt_ref_ = 0;
  cpu_used_ = 6;

  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  // With lag_in_frames == 0 and no alt-ref, every visible frame is a non-null
  // compressed frame packet and Frame 0 is a visible keyframe.
  EXPECT_EQ(pass2_non_null_frame_pkts_, kNumFrames);
  ASSERT_FALSE(pass2_keyframe_indices_.empty());
  EXPECT_EQ(pass2_keyframe_indices_[0], 0u);

  const double actual_kbps = EffectiveBitrateKbps(kFps);
  RecordProperty("actual_kbps", std::to_string(actual_kbps));
  RecordProperty("avg_psnr", std::to_string(AveragePsnr()));
  EXPECT_GE(actual_kbps, 200.0 * 0.55);
  EXPECT_LE(actual_kbps, 200.0 * 1.50);
  EXPECT_GT(AveragePsnr(), 28.0);
}

TEST_P(TwoPassVbrUnitTest, ShortClipAndLagEdgeCases) {
  cfg_.rc_target_bitrate = 200;
  cfg_.g_lag_in_frames = 19;
  cpu_used_ = 6;

  for (unsigned int num_frames : { 1u, 2u, 5u }) {
    SCOPED_TRACE(::testing::Message() << "num_frames=" << num_frames);
    MovingPatternVideoSource video(160, 120, num_frames);
    ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
    ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(num_frames));
    EXPECT_GT(pass2_total_bytes_, 0u);
    EXPECT_GT(AveragePsnr(), 25.0);
  }
}

TEST_P(TwoPassVbrUnitTest, QuantizerBoundsRespected) {
  constexpr unsigned int kNumFrames = 16;
  constexpr int kMinQ = 80;
  constexpr int kMaxQ = 140;
  MovingPatternVideoSource video(160, 120, kNumFrames);
  cfg_.g_lag_in_frames = 12;
  cfg_.rc_min_quantizer = kMinQ;
  cfg_.rc_max_quantizer = kMaxQ;
  cpu_used_ = 6;
  record_quantizers_ = true;

  // Low bitrate pushes quantizers toward rc_max_quantizer.
  cfg_.rc_target_bitrate = 20;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  ASSERT_EQ(pass2_qindices_.size(), kNumFrames);
  double low_rate_q_sum = 0.0;
  for (int q : pass2_qindices_) {
    EXPECT_GE(q, kMinQ);
    EXPECT_LE(q, kMaxQ);
    low_rate_q_sum += q;
  }
  const size_t low_rate_bytes = pass2_total_bytes_;

  // High bitrate pushes quantizers toward rc_min_quantizer.
  cfg_.rc_target_bitrate = 2000;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  ASSERT_EQ(pass2_qindices_.size(), kNumFrames);
  double high_rate_q_sum = 0.0;
  for (int q : pass2_qindices_) {
    EXPECT_GE(q, kMinQ);
    EXPECT_LE(q, kMaxQ);
    high_rate_q_sum += q;
  }
  const size_t high_rate_bytes = pass2_total_bytes_;

  RecordProperty("low_rate_avg_q", std::to_string(low_rate_q_sum / kNumFrames));
  RecordProperty("high_rate_avg_q",
                 std::to_string(high_rate_q_sum / kNumFrames));
  EXPECT_LT(high_rate_q_sum / kNumFrames, low_rate_q_sum / kNumFrames);
  EXPECT_GT(high_rate_bytes, low_rate_bytes);
}

AV2_INSTANTIATE_TEST_SUITE(TwoPassVbrUnitTest, TWO_PASS_TEST_MODES);

// Parameterized end-to-end 2-pass VBR rate targeting tests across speed
// settings and target bitrates.
class TwoPassVbrRateTargetingTest
    : public ::libavm_test::CodecTestWith2Params<int, unsigned int>,
      public TwoPassVbrTestBase {
 protected:
  TwoPassVbrRateTargetingTest()
      : TwoPassVbrTestBase(GET_PARAM(0)), target_bitrate_kbps_(GET_PARAM(2)) {
    cpu_used_ = GET_PARAM(1);
  }

  void SetUp() override {
    ResetRunState();
    InitDefaultTwoPassVbrConfig();
    cfg_.rc_target_bitrate = target_bitrate_kbps_;
  }

  unsigned int target_bitrate_kbps_;
};

TEST_P(TwoPassVbrRateTargetingTest, RateTargetingOnRealClip) {
  constexpr unsigned int kNumFrames = 25;
  constexpr int kFps = 30;
  ::libavm_test::I420VideoSource video("hantro_odd.yuv", 208, 144, kFps, 1, 0,
                                       kNumFrames);
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));

  const double actual_kbps = EffectiveBitrateKbps(kFps);
  const double target_kbps = static_cast<double>(target_bitrate_kbps_);
  RecordProperty("actual_kbps", std::to_string(actual_kbps));
  RecordProperty("ratio", std::to_string(actual_kbps / target_kbps));
  RecordProperty("avg_psnr", std::to_string(AveragePsnr()));
  EXPECT_GE(actual_kbps, target_kbps * 0.65)
      << "cpu_used=" << cpu_used_ << " target=" << target_kbps
      << " actual=" << actual_kbps;
  EXPECT_LE(actual_kbps, target_kbps * 1.35)
      << "cpu_used=" << cpu_used_ << " target=" << target_kbps
      << " actual=" << actual_kbps;
  EXPECT_GT(AveragePsnr(), 28.0)
      << "cpu_used=" << cpu_used_ << " target=" << target_kbps;
}

AV2_INSTANTIATE_TEST_SUITE(TwoPassVbrRateTargetingTest, ::testing::Values(5, 6),
                           ::testing::Values(150u, 400u));

// End-to-end 2-pass VBR & CQ scenario tests covering bitrate monotonicity,
// TPL/delta-Q toggles, multi-keyframe scene cuts, CQ mode, and 10-bit HBD.
class TwoPassVbrEndToEndTest
    : public ::libavm_test::CodecTestWithParam<::libavm_test::TestMode>,
      public TwoPassVbrTestBase {
 protected:
  TwoPassVbrEndToEndTest() : TwoPassVbrTestBase(GET_PARAM(0)) {}

  void SetUp() override {
    ResetRunState();
    InitDefaultTwoPassVbrConfig();
    SetMode(GET_PARAM(1));
    cpu_used_ = 6;
  }
};

TEST_P(TwoPassVbrEndToEndTest, BitrateMonotonicity) {
  constexpr unsigned int kNumFrames = 25;
  constexpr int kFps = 30;
  ::libavm_test::I420VideoSource video("hantro_odd.yuv", 208, 144, kFps, 1, 0,
                                       kNumFrames);

  cfg_.rc_target_bitrate = 150;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  const double low_kbps = EffectiveBitrateKbps(kFps);
  const double low_psnr = AveragePsnr();
  RecordProperty("low_kbps", std::to_string(low_kbps));
  RecordProperty("low_psnr", std::to_string(low_psnr));
  EXPECT_GE(low_kbps, 150.0 * 0.65);
  EXPECT_LE(low_kbps, 150.0 * 1.35);
  EXPECT_GT(low_psnr, 28.0);

  cfg_.rc_target_bitrate = 500;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  const double high_kbps = EffectiveBitrateKbps(kFps);
  const double high_psnr = AveragePsnr();
  RecordProperty("high_kbps", std::to_string(high_kbps));
  RecordProperty("high_psnr", std::to_string(high_psnr));
  EXPECT_GE(high_kbps, 500.0 * 0.65);
  EXPECT_LE(high_kbps, 500.0 * 1.35);
  EXPECT_GT(high_psnr, 30.0);

  EXPECT_GT(high_kbps, low_kbps * 1.8)
      << "low_kbps=" << low_kbps << " high_kbps=" << high_kbps;
  EXPECT_GT(high_psnr, low_psnr)
      << "low_psnr=" << low_psnr << " high_psnr=" << high_psnr;
}

TEST_P(TwoPassVbrEndToEndTest, TplAndDeltaQModes) {
  constexpr unsigned int kNumFrames = 22;
  constexpr int kFps = 30;
  cfg_.rc_target_bitrate = 250;
  ::libavm_test::I420VideoSource video("hantro_odd.yuv", 208, 144, kFps, 1, 0,
                                       kNumFrames);

  for (int enable : { 1, 0 }) {
    SCOPED_TRACE(::testing::Message() << "tpl_and_deltaq=" << enable);
    enable_tpl_model_ = enable;
    deltaq_mode_ = enable;
    ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
    ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));

    const double actual_kbps = EffectiveBitrateKbps(kFps);
    const std::string suffix = enable ? "on" : "off";
    RecordProperty("kbps_" + suffix, std::to_string(actual_kbps));
    RecordProperty("psnr_" + suffix, std::to_string(AveragePsnr()));
    EXPECT_GE(actual_kbps, 250.0 * 0.65);
    EXPECT_LE(actual_kbps, 250.0 * 1.35);
    EXPECT_GT(AveragePsnr(), 28.0);
  }
}

TEST_P(TwoPassVbrEndToEndTest, MultiKeyframeAndSceneCut) {
  constexpr unsigned int kNumFrames = 32;
  constexpr unsigned int kSceneCutFrame = 16;
  constexpr unsigned int kKfMaxDist = 24;
  constexpr int kFps = 30;

  MovingPatternVideoSource video(160, 120, kNumFrames, kFps, AVM_IMG_FMT_I420,
                                 kSceneCutFrame);
  cfg_.rc_target_bitrate = 200;
  cfg_.g_lag_in_frames = 16;
  cfg_.kf_min_dist = 0;
  cfg_.kf_max_dist = kKfMaxDist;
  // Use non-overlay keyframe filtering so each keyframe emits AVM_FRAME_IS_KEY
  // directly on its visible output packet.
  enable_keyframe_filtering_ = 1;

  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));

  std::ostringstream kf_oss;
  for (size_t i = 0; i < pass2_keyframe_indices_.size(); ++i) {
    if (i > 0) kf_oss << ",";
    kf_oss << pass2_keyframe_indices_[i];
  }
  RecordProperty("keyframe_indices", kf_oss.str());
  ASSERT_GE(pass2_keyframe_indices_.size(), 2u);
  EXPECT_EQ(pass2_keyframe_indices_[0], 0u);
  EXPECT_EQ(pass2_keyframe_indices_[1], kSceneCutFrame);
  for (size_t i = 1; i < pass2_keyframe_indices_.size(); ++i) {
    EXPECT_LE(pass2_keyframe_indices_[i] - pass2_keyframe_indices_[i - 1],
              kKfMaxDist);
  }
  EXPECT_LE(kNumFrames - pass2_keyframe_indices_.back(), kKfMaxDist);

  const double actual_kbps = EffectiveBitrateKbps(kFps);
  RecordProperty("actual_kbps", std::to_string(actual_kbps));
  RecordProperty("avg_psnr", std::to_string(AveragePsnr()));
  EXPECT_GE(actual_kbps, 200.0 * 0.60);
  EXPECT_LE(actual_kbps, 200.0 * 1.40);
  EXPECT_GT(AveragePsnr(), 28.0);
}

TEST_P(TwoPassVbrEndToEndTest, TwoPassCqMode) {
  constexpr unsigned int kNumFrames = 20;
  constexpr int kFps = 30;
  ::libavm_test::I420VideoSource video("hantro_collage_w352h288.yuv", 352, 288,
                                       kFps, 1, 0, kNumFrames);
  cfg_.rc_end_usage = AVM_CQ;

  // Quality-constrained regime: generous bitrate cap, moderate QP.
  qp_ = 170;
  cfg_.rc_target_bitrate = 1200;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  const double cq_quality_kbps = EffectiveBitrateKbps(kFps);
  const double cq_quality_psnr = AveragePsnr();
  RecordProperty("cq_quality_kbps", std::to_string(cq_quality_kbps));
  RecordProperty("cq_quality_psnr", std::to_string(cq_quality_psnr));
  EXPECT_LT(cq_quality_kbps, 1200.0 * 0.90)
      << "CQ quality-constrained run should stay under generous bitrate cap";
  EXPECT_GT(cq_quality_psnr, 28.0);

  // Bitrate-constrained regime: tight bitrate cap, aggressive low QP.
  qp_ = 80;
  cfg_.rc_target_bitrate = 200;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  const double cq_capped_kbps = EffectiveBitrateKbps(kFps);
  const double cq_capped_psnr = AveragePsnr();
  RecordProperty("cq_capped_kbps", std::to_string(cq_capped_kbps));
  RecordProperty("cq_capped_psnr", std::to_string(cq_capped_psnr));
  EXPECT_LE(cq_capped_kbps, 200.0 * 1.35)
      << "CQ bitrate-constrained run exceeded bitrate cap tolerance";
  EXPECT_GT(cq_capped_kbps, 200.0 * 0.50);
  EXPECT_GT(cq_capped_psnr, 26.0);
}

TEST_P(TwoPassVbrEndToEndTest, HighBitDepth10BitVbr) {
  constexpr unsigned int kNumFrames = 25;
  constexpr int kFps = 30;
  MovingPatternVideoSource video(160, 120, kNumFrames, kFps,
                                 AVM_IMG_FMT_I42016);
  cfg_.g_profile = MAIN_420_10_IP0;
  cfg_.g_bit_depth = AVM_BITS_10;
  cfg_.g_input_bit_depth = 10;
  cfg_.rc_target_bitrate = 250;

  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));

  const double actual_kbps = EffectiveBitrateKbps(kFps);
  RecordProperty("actual_kbps", std::to_string(actual_kbps));
  RecordProperty("avg_psnr", std::to_string(AveragePsnr()));
  EXPECT_GE(actual_kbps, 250.0 * 0.60);
  EXPECT_LE(actual_kbps, 250.0 * 1.40);
  EXPECT_GT(AveragePsnr(), 30.0);
}

AV2_INSTANTIATE_TEST_SUITE(TwoPassVbrEndToEndTest, TWO_PASS_TEST_MODES);

#if CONFIG_MULTITHREAD
// Multi-threaded 2-pass VBR and CQ bit-exactness test (also picked up by TSan
// CI via the "*Thread*" gtest filter).
class TwoPassVbrThreadTest
    : public ::libavm_test::CodecTestWith2Params<avm_rc_mode, int>,
      public TwoPassVbrTestBase {
 protected:
  TwoPassVbrThreadTest()
      : TwoPassVbrTestBase(GET_PARAM(0)), rc_mode_(GET_PARAM(1)) {
    row_mt_ = GET_PARAM(2);
    cpu_used_ = 6;
    tile_columns_ = 1;
    superblock_size_ = AVM_SUPERBLOCK_SIZE_64X64;
    record_md5_and_stats_ = true;
  }

  void SetUp() override {
    ResetRunState();
    InitDefaultTwoPassVbrConfig();
    cfg_.rc_end_usage = rc_mode_;
    cfg_.rc_target_bitrate = 250;
    cfg_.g_lag_in_frames = 16;
    qp_ = 150;
  }

  avm_rc_mode rc_mode_;
};

TEST_P(TwoPassVbrThreadTest, BitExactAcrossThreadCounts) {
  constexpr unsigned int kNumFrames = 18;
  ::libavm_test::I420VideoSource video("desktop1.320_180.yuv", 320, 180, 30, 1,
                                       0, kNumFrames);

  // row_mt=1 activates when threads > 1 and uses top-right CDF averaging, so
  // compare 2 vs 4 threads for row_mt=1 and 1 vs 2 threads for row_mt=0.
  const int ref_threads = row_mt_ ? 2 : 1;
  const int test_threads = row_mt_ ? 4 : 2;

  cfg_.g_threads = ref_threads;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  const std::string ref_stats = pass1_stats_bytes_;
  const std::vector<size_t> ref_sizes = pass2_frame_sizes_;
  const std::vector<std::string> ref_enc_md5s = pass2_enc_md5s_;
  const std::vector<std::string> ref_dec_md5s = pass2_dec_md5s_;

  cfg_.g_threads = test_threads;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
  ASSERT_NO_FATAL_FAILURE(ExpectStandardTwoPassCounts(kNumFrames));
  EXPECT_EQ(pass1_stats_bytes_, ref_stats)
      << "row_mt=" << row_mt_ << " ref_threads=" << ref_threads
      << " test_threads=" << test_threads;
  EXPECT_EQ(pass2_frame_sizes_, ref_sizes)
      << "row_mt=" << row_mt_ << " ref_threads=" << ref_threads
      << " test_threads=" << test_threads;
  EXPECT_EQ(pass2_enc_md5s_, ref_enc_md5s)
      << "row_mt=" << row_mt_ << " ref_threads=" << ref_threads
      << " test_threads=" << test_threads;
  EXPECT_EQ(pass2_dec_md5s_, ref_dec_md5s)
      << "row_mt=" << row_mt_ << " ref_threads=" << ref_threads
      << " test_threads=" << test_threads;
}

AV2_INSTANTIATE_TEST_SUITE(TwoPassVbrThreadTest,
                           ::testing::Values(AVM_VBR, AVM_CQ),
                           ::testing::Values(0, 1));
#endif  // CONFIG_MULTITHREAD

}  // namespace
