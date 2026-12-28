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
#include <vector>
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "config/avm_config.h"

#include "test/codec_factory.h"
#include "test/encode_test_driver.h"
#include "test/md5_helper.h"
#include "test/util.h"
#include "test/y4m_video_source.h"
#include "test/yuv_video_source.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/ethread.h"
#include "av2/encoder/firstpass.h"
#include "avm_util/avm_thread.h"

namespace {
const size_t kFirstPassStatsSz = sizeof(FIRSTPASS_STATS);
class AVxFirstPassEncoderThreadTest
    : public ::libavm_test::CodecTestWith4Params<libavm_test::TestMode, int,
                                                 int, int>,
      public ::libavm_test::EncoderTest {
 protected:
  AVxFirstPassEncoderThreadTest()
      : EncoderTest(GET_PARAM(0)), encoder_initialized_(false),
        encoding_mode_(GET_PARAM(1)), set_cpu_used_(GET_PARAM(2)),
        tile_rows_(GET_PARAM(3)), tile_cols_(GET_PARAM(4)) {
    init_flags_ = AVM_CODEC_USE_PSNR;

    row_mt_ = 1;
    firstpass_stats_.buf = NULL;
    firstpass_stats_.sz = 0;
  }
  virtual ~AVxFirstPassEncoderThreadTest() { free(firstpass_stats_.buf); }

  virtual void SetUp() {
    InitializeConfig();
    SetMode(encoding_mode_);

    cfg_.g_lag_in_frames = 35;
    cfg_.rc_end_usage = AVM_Q;
    cfg_.rc_2pass_vbr_minsection_pct = 5;
    cfg_.rc_2pass_vbr_maxsection_pct = 2000;
  }

  virtual void BeginPassHook(unsigned int /*pass*/) {
    encoder_initialized_ = false;
    abort_ = false;
  }

  virtual void EndPassHook() {
    // For first pass stats test, only run first pass encoder.
    if (cfg_.g_pass == AVM_RC_FIRST_PASS) abort_ = true;
  }

  virtual void PreEncodeFrameHook(::libavm_test::VideoSource * /*video*/,
                                  ::libavm_test::Encoder *encoder) {
    if (!encoder_initialized_) {
      // Encode in 2-pass mode.
      SetTileSize(encoder);
      encoder->Control(AV2E_SET_ROW_MT, row_mt_);
      encoder->Control(AVME_SET_CPUUSED, set_cpu_used_);
      encoder->Control(AVME_SET_ENABLEAUTOALTREF, 1);
      encoder->Control(AVME_SET_ARNR_MAXFRAMES, 7);
      encoder->Control(AVME_SET_ARNR_STRENGTH, 5);
      encoder->Control(AVME_SET_QP, 210);

      encoder_initialized_ = true;
    }
  }

  virtual void SetTileSize(libavm_test::Encoder *encoder) {
    encoder->Control(AV2E_SET_TILE_COLUMNS, tile_cols_);
    encoder->Control(AV2E_SET_TILE_ROWS, tile_rows_);
  }

  virtual void StatsPktHook(const avm_codec_cx_pkt_t *pkt) {
    const uint8_t *const pkt_buf =
        reinterpret_cast<uint8_t *>(pkt->data.twopass_stats.buf);
    const size_t pkt_size = pkt->data.twopass_stats.sz;

    // First pass stats size equals sizeof(FIRSTPASS_STATS)
    EXPECT_EQ(pkt_size, kFirstPassStatsSz)
        << "Error: First pass stats size doesn't equal kFirstPassStatsSz";

    firstpass_stats_.buf =
        realloc(firstpass_stats_.buf, firstpass_stats_.sz + pkt_size);
    memcpy((uint8_t *)firstpass_stats_.buf + firstpass_stats_.sz, pkt_buf,
           pkt_size);
    firstpass_stats_.sz += pkt_size;
  }

  bool encoder_initialized_;
  ::libavm_test::TestMode encoding_mode_;
  int set_cpu_used_;
  int tile_rows_;
  int tile_cols_;
  int row_mt_;
  avm_fixed_buf_t firstpass_stats_;
};

static void compare_fp_stats_md5(avm_fixed_buf_t *fp_stats) {
  // fp_stats consists of 2 set of first pass encoding stats. These 2 set of
  // stats are compared to check if the stats match.
  uint8_t *stats1 = reinterpret_cast<uint8_t *>(fp_stats->buf);
  uint8_t *stats2 = stats1 + fp_stats->sz / 2;
  ::libavm_test::MD5 md5_row_mt_0, md5_row_mt_1;

  md5_row_mt_0.Add(stats1, fp_stats->sz / 2);
  const char *md5_row_mt_0_str = md5_row_mt_0.Get();

  md5_row_mt_1.Add(stats2, fp_stats->sz / 2);
  const char *md5_row_mt_1_str = md5_row_mt_1.Get();

  // Check md5 match.
  ASSERT_STREQ(md5_row_mt_0_str, md5_row_mt_1_str)
      << "MD5 checksums don't match";
}

TEST_P(AVxFirstPassEncoderThreadTest, FirstPassStatsTest) {
  ::libavm_test::Y4mVideoSource video("niklas_1280_720_30.y4m", 0, 60);
  avm_fixed_buf_t firstpass_stats;
  size_t single_run_sz;

  // 5 encodes will be run:
  // 1. row_mt_=0 and threads=1
  // 2. row_mt_=1 and threads=1
  // 3. row_mt_=1 and threads=2
  // 4. row_mt_=1 and threads=4
  // 5. row_mt_=1 and threads=8

  // 4 comparisons will be made:
  // 1. Between run 1 and run 2.
  // 2. Between run 2 and run 3.
  // 3. Between run 3 and run 4.
  // 4. Between run 4 and run 5.

  // Test row_mt_: 0 vs 1 at single thread case(threads = 1)
  cfg_.g_threads = 1;

  row_mt_ = 0;
  init_flags_ = AVM_CODEC_USE_PSNR;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));

  row_mt_ = 1;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));

  firstpass_stats.buf = firstpass_stats_.buf;
  firstpass_stats.sz = firstpass_stats_.sz;
  single_run_sz = firstpass_stats_.sz / 2;

  // Compare to check if using or not using row-mt are bit exact.
  // Comparison 1 (between row_mt_=0 and row_mt_=1).
  ASSERT_NO_FATAL_FAILURE(compare_fp_stats_md5(&firstpass_stats));

  // Test single thread vs multiple threads
  row_mt_ = 1;

  cfg_.g_threads = 2;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));

  // offset to the 2nd and 3rd run.
  firstpass_stats.buf = reinterpret_cast<void *>(
      reinterpret_cast<uint8_t *>(firstpass_stats_.buf) + single_run_sz);

  // Compare to check if single-thread and multi-thread stats are bit exact.
  // Comparison 2 (between threads=1 and threads=2).
  ASSERT_NO_FATAL_FAILURE(compare_fp_stats_md5(&firstpass_stats));

  cfg_.g_threads = 4;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));

  // offset to the 3rd and 4th run
  firstpass_stats.buf = reinterpret_cast<void *>(
      reinterpret_cast<uint8_t *>(firstpass_stats_.buf) + single_run_sz * 2);

  // Comparison 3 (between threads=2 and threads=4).
  ASSERT_NO_FATAL_FAILURE(compare_fp_stats_md5(&firstpass_stats));

  cfg_.g_threads = 8;
  ASSERT_NO_FATAL_FAILURE(RunLoop(&video));

  // offset to the 4th and 5th run.
  firstpass_stats.buf = reinterpret_cast<void *>(
      reinterpret_cast<uint8_t *>(firstpass_stats_.buf) + single_run_sz * 3);

  // Comparison 4 (between threads=4 and threads=8).
  compare_fp_stats_md5(&firstpass_stats);
}

class AVxEncoderThreadTest
    : public ::libavm_test::CodecTestWith5Params<libavm_test::TestMode, int,
                                                 int, int, int>,
      public ::libavm_test::EncoderTest {
 protected:
  AVxEncoderThreadTest()
      : EncoderTest(GET_PARAM(0)), encoder_initialized_(false),
        encoding_mode_(GET_PARAM(1)), set_cpu_used_(GET_PARAM(2)),
        tile_cols_(GET_PARAM(3)), tile_rows_(GET_PARAM(4)),
        row_mt_(GET_PARAM(5)) {
    init_flags_ = AVM_CODEC_USE_PSNR;
    avm_codec_dec_cfg_t cfg = avm_codec_dec_cfg_t();
    cfg.w = 1280;
    cfg.h = 720;
    decoder_ = codec_->CreateDecoder(cfg, 0);

    size_enc_.clear();
    md5_dec_.clear();
    md5_enc_.clear();
  }
  virtual ~AVxEncoderThreadTest() { delete decoder_; }

  virtual void SetUp() {
    InitializeConfig();
    SetMode(encoding_mode_);

    cfg_.g_lag_in_frames = 5;
    cfg_.rc_end_usage = AVM_Q;
    cfg_.rc_2pass_vbr_minsection_pct = 5;
    cfg_.rc_2pass_vbr_maxsection_pct = 2000;
  }

  virtual void BeginPassHook(unsigned int /*pass*/) {
    encoder_initialized_ = false;
  }

  virtual void PreEncodeFrameHook(::libavm_test::VideoSource * /*video*/,
                                  ::libavm_test::Encoder *encoder) {
    if (!encoder_initialized_) {
      SetTileSize(encoder);
      encoder->Control(AVME_SET_CPUUSED, set_cpu_used_);
      encoder->Control(AV2E_SET_ROW_MT, row_mt_);
      encoder->Control(AVME_SET_ENABLEAUTOALTREF, 1);
      encoder->Control(AVME_SET_ARNR_MAXFRAMES, 7);
      encoder->Control(AVME_SET_ARNR_STRENGTH, 5);
      encoder->Control(AVME_SET_QP, 210);
      encoder_initialized_ = true;
    }
  }

  virtual void SetTileSize(libavm_test::Encoder *encoder) {
    encoder->Control(AV2E_SET_TILE_COLUMNS, tile_cols_);
    encoder->Control(AV2E_SET_TILE_ROWS, tile_rows_);
  }

  virtual void FramePktHook(const avm_codec_cx_pkt_t *pkt,
                            ::libavm_test::DxDataIterator *dec_iter) {
    size_enc_.push_back(pkt->data.frame.sz);

    ::libavm_test::MD5 md5_enc;
    md5_enc.Add(reinterpret_cast<uint8_t *>(pkt->data.frame.buf),
                pkt->data.frame.sz);
    md5_enc_.push_back(md5_enc.Get());

    const avm_image_t *img;
    if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) {
      const avm_codec_err_t res = decoder_->DecodeFrame(
          reinterpret_cast<uint8_t *>(pkt->data.frame.buf), pkt->data.frame.sz);
      if (res != AVM_CODEC_OK) {
        abort_ = true;
        ASSERT_EQ(AVM_CODEC_OK, res);
      }
      img = decoder_->GetDxData().Next();
    } else {
      assert(dec_iter != NULL);
      img = dec_iter->Peek();
    }

    if (img) {
      ::libavm_test::MD5 md5_res;
      md5_res.Add(img);
      md5_dec_.push_back(md5_res.Get());
    }
  }

  void DoTest() {
    ::libavm_test::YUVVideoSource video(
        "niklas_640_480_30.yuv", AVM_IMG_FMT_I420, 640, 480, 30, 1, 15, 21);

    if (row_mt_ == 0) {
      // Encode using single thread.
      cfg_.g_threads = 1;
      init_flags_ = AVM_CODEC_USE_PSNR;
      ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
      std::vector<size_t> single_thr_size_enc;
      std::vector<std::string> single_thr_md5_enc;
      std::vector<std::string> single_thr_md5_dec;
      single_thr_size_enc = size_enc_;
      single_thr_md5_enc = md5_enc_;
      single_thr_md5_dec = md5_dec_;
      size_enc_.clear();
      md5_enc_.clear();
      md5_dec_.clear();

      // Encode using multiple threads.
      cfg_.g_threads = 4;
      ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
      std::vector<size_t> multi_thr_size_enc;
      std::vector<std::string> multi_thr_md5_enc;
      std::vector<std::string> multi_thr_md5_dec;
      multi_thr_size_enc = size_enc_;
      multi_thr_md5_enc = md5_enc_;
      multi_thr_md5_dec = md5_dec_;
      size_enc_.clear();
      md5_enc_.clear();
      md5_dec_.clear();

      // Check that the vectors are equal.
      ASSERT_EQ(single_thr_size_enc, multi_thr_size_enc);
      ASSERT_EQ(single_thr_md5_enc, multi_thr_md5_enc);
      ASSERT_EQ(single_thr_md5_dec, multi_thr_md5_dec);

      DoTestMaxThreads(&video, single_thr_size_enc, single_thr_md5_enc,
                       single_thr_md5_dec);
    } else if (row_mt_ == 1) {
      // Encode using multiple threads row-mt enabled.
      cfg_.g_threads = 2;
      ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
      std::vector<size_t> multi_thr2_row_mt_size_enc;
      std::vector<std::string> multi_thr2_row_mt_md5_enc;
      std::vector<std::string> multi_thr2_row_mt_md5_dec;
      multi_thr2_row_mt_size_enc = size_enc_;
      multi_thr2_row_mt_md5_enc = md5_enc_;
      multi_thr2_row_mt_md5_dec = md5_dec_;
      size_enc_.clear();
      md5_enc_.clear();
      md5_dec_.clear();

      // Disable threads=3 test for now to reduce the time so that the nightly
      // test would not time out.
      // cfg_.g_threads = 3;
      // ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
      // std::vector<size_t> multi_thr3_row_mt_size_enc;
      // std::vector<std::string> multi_thr3_row_mt_md5_enc;
      // std::vector<std::string> multi_thr3_row_mt_md5_dec;
      // multi_thr3_row_mt_size_enc = size_enc_;
      // multi_thr3_row_mt_md5_enc = md5_enc_;
      // multi_thr3_row_mt_md5_dec = md5_dec_;
      // size_enc_.clear();
      // md5_enc_.clear();
      // md5_dec_.clear();
      // Check that the vectors are equal.
      // ASSERT_EQ(multi_thr3_row_mt_size_enc, multi_thr2_row_mt_size_enc);
      // ASSERT_EQ(multi_thr3_row_mt_md5_enc, multi_thr2_row_mt_md5_enc);
      // ASSERT_EQ(multi_thr3_row_mt_md5_dec, multi_thr2_row_mt_md5_dec);

      cfg_.g_threads = 4;
      ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
      std::vector<size_t> multi_thr4_row_mt_size_enc;
      std::vector<std::string> multi_thr4_row_mt_md5_enc;
      std::vector<std::string> multi_thr4_row_mt_md5_dec;
      multi_thr4_row_mt_size_enc = size_enc_;
      multi_thr4_row_mt_md5_enc = md5_enc_;
      multi_thr4_row_mt_md5_dec = md5_dec_;
      size_enc_.clear();
      md5_enc_.clear();
      md5_dec_.clear();

      // Check that the vectors are equal.
      ASSERT_EQ(multi_thr4_row_mt_size_enc, multi_thr2_row_mt_size_enc);
      ASSERT_EQ(multi_thr4_row_mt_md5_enc, multi_thr2_row_mt_md5_enc);
      ASSERT_EQ(multi_thr4_row_mt_md5_dec, multi_thr2_row_mt_md5_dec);

      DoTestMaxThreads(&video, multi_thr2_row_mt_size_enc,
                       multi_thr2_row_mt_md5_enc, multi_thr2_row_mt_md5_dec);
    }
  }

  virtual void DoTestMaxThreads(::libavm_test::YUVVideoSource *video,
                                const std::vector<size_t> ref_size_enc,
                                const std::vector<std::string> ref_md5_enc,
                                const std::vector<std::string> ref_md5_dec) {
    // This value should be kept the same as MAX_NUM_THREADS
    // in avm_thread.h
    cfg_.g_threads = 64;
    ASSERT_NO_FATAL_FAILURE(RunLoop(video));
    std::vector<size_t> multi_thr_max_row_mt_size_enc;
    std::vector<std::string> multi_thr_max_row_mt_md5_enc;
    std::vector<std::string> multi_thr_max_row_mt_md5_dec;
    multi_thr_max_row_mt_size_enc = size_enc_;
    multi_thr_max_row_mt_md5_enc = md5_enc_;
    multi_thr_max_row_mt_md5_dec = md5_dec_;
    size_enc_.clear();
    md5_enc_.clear();
    md5_dec_.clear();

    // Check that the vectors are equal.
    ASSERT_EQ(ref_size_enc, multi_thr_max_row_mt_size_enc);
    ASSERT_EQ(ref_md5_enc, multi_thr_max_row_mt_md5_enc);
    ASSERT_EQ(ref_md5_dec, multi_thr_max_row_mt_md5_dec);
  }

  bool encoder_initialized_;
  ::libavm_test::TestMode encoding_mode_;
  int set_cpu_used_;
  int tile_cols_;
  int tile_rows_;
  int row_mt_;
  ::libavm_test::Decoder *decoder_;
  std::vector<size_t> size_enc_;
  std::vector<std::string> md5_enc_;
  std::vector<std::string> md5_dec_;
};

TEST_P(AVxEncoderThreadTest, EncoderResultTest) { DoTest(); }

class AVxEncoderThreadTestLarge : public AVxEncoderThreadTest {};

TEST_P(AVxEncoderThreadTestLarge, EncoderResultTest) { DoTest(); }

AV2_INSTANTIATE_TEST_SUITE(AVxFirstPassEncoderThreadTest, TWO_PASS_TEST_MODES,
                           ::testing::Range(2, 5, 2), ::testing::Range(0, 2),
                           ::testing::Range(0, 2));

AV2_INSTANTIATE_TEST_SUITE(AVxEncoderThreadTest, GOODQUALITY_TEST_MODES,
                           ::testing::Values(3), ::testing::Values(0, 2),
                           ::testing::Values(0, 2), ::testing::Values(0, 1));

// Checks that the LR and GDF searches give the same output on 1 to 4 threads
// (2x2 tiles, row-mt off).
class AVxEncoderLrGdfThreadTest : public AVxEncoderThreadTest {
 protected:
  void EncodeWithThreads(::libavm_test::VideoSource *video, int threads,
                         std::vector<size_t> *size_enc,
                         std::vector<std::string> *md5_enc,
                         std::vector<std::string> *md5_dec) {
    cfg_.g_threads = threads;
    ASSERT_NO_FATAL_FAILURE(RunLoop(video));
    *size_enc = size_enc_;
    *md5_enc = md5_enc_;
    *md5_dec = md5_dec_;
    size_enc_.clear();
    md5_enc_.clear();
    md5_dec_.clear();
  }

  void DoLrGdfTest() {
    ::libavm_test::YUVVideoSource video(
        "hantro_collage_w352h288.yuv", AVM_IMG_FMT_I420, 352, 288, 30, 1, 0, 3);
    std::vector<size_t> size_enc_1, size_enc_n;
    std::vector<std::string> md5_enc_1, md5_enc_n;
    std::vector<std::string> md5_dec_1, md5_dec_n;
    ASSERT_NO_FATAL_FAILURE(
        EncodeWithThreads(&video, 1, &size_enc_1, &md5_enc_1, &md5_dec_1));
    ASSERT_FALSE(md5_enc_1.empty());
    for (int threads = 2; threads <= 4; ++threads) {
      ASSERT_NO_FATAL_FAILURE(EncodeWithThreads(&video, threads, &size_enc_n,
                                                &md5_enc_n, &md5_dec_n));
      ASSERT_EQ(size_enc_1, size_enc_n) << "threads " << threads;
      ASSERT_EQ(md5_enc_1, md5_enc_n) << "threads " << threads;
      ASSERT_EQ(md5_dec_1, md5_dec_n) << "threads " << threads;
    }
  }
};

TEST_P(AVxEncoderLrGdfThreadTest, EncoderResultTest) { DoLrGdfTest(); }

AV2_INSTANTIATE_TEST_SUITE(AVxEncoderLrGdfThreadTest,
                           ::testing::Values(::libavm_test::kOnePassGood),
                           ::testing::Values(5, 6, 7), ::testing::Values(1),
                           ::testing::Values(1), ::testing::Values(0));

// Checks that COST_UPD_TILE MV/IntraBC cost table copying in
// prepare_enc_workers() gives bit-exact output across thread counts for both
// tile-MT (1 vs 2 vs 4 threads) and row-MT (2 vs 4 threads).
class AVxEncoderMvCostUpdTileThreadTest : public AVxEncoderLrGdfThreadTest {
 protected:
  void PreEncodeFrameHook(::libavm_test::VideoSource *video,
                          ::libavm_test::Encoder *encoder) override {
    if (!encoder_initialized_) {
      encoder->Control(AV2E_SET_MV_COST_UPD_FREQ,
                       static_cast<unsigned int>(COST_UPD_TILE));
      encoder->Control(AV2E_SET_SUPERBLOCK_SIZE,
                       static_cast<int>(AVM_SUPERBLOCK_SIZE_64X64));
    }
    AVxEncoderLrGdfThreadTest::PreEncodeFrameHook(video, encoder);
  }

  void DoMvCostUpdTileTest() {
    ::libavm_test::YUVVideoSource video(
        "desktop1.320_180.yuv", AVM_IMG_FMT_I420, 320, 180, 30, 1, 0, 4);
    std::vector<size_t> ref_size_enc, size_enc_n;
    std::vector<std::string> ref_md5_enc, md5_enc_n;
    std::vector<std::string> ref_md5_dec, md5_dec_n;
    const int ref_threads = row_mt_ ? 2 : 1;
    ASSERT_NO_FATAL_FAILURE(EncodeWithThreads(
        &video, ref_threads, &ref_size_enc, &ref_md5_enc, &ref_md5_dec));
    ASSERT_FALSE(ref_md5_enc.empty());
    for (int threads : { 2, 4 }) {
      if (threads == ref_threads) continue;
      ASSERT_NO_FATAL_FAILURE(EncodeWithThreads(&video, threads, &size_enc_n,
                                                &md5_enc_n, &md5_dec_n));
      ASSERT_EQ(ref_size_enc, size_enc_n) << "threads " << threads;
      ASSERT_EQ(ref_md5_enc, md5_enc_n) << "threads " << threads;
      ASSERT_EQ(ref_md5_dec, md5_dec_n) << "threads " << threads;
    }
  }
};

TEST_P(AVxEncoderMvCostUpdTileThreadTest, EncoderResultTest) {
  DoMvCostUpdTileTest();
}

AV2_INSTANTIATE_TEST_SUITE(AVxEncoderMvCostUpdTileThreadTest,
                           ::testing::Values(::libavm_test::kOnePassGood),
                           ::testing::Values(7), ::testing::Values(1),
                           ::testing::Values(0), ::testing::Values(0, 1));

// Exercises the COST_UPD_TILE IntraBC dv_joint_shell_cost copy path in
// prepare_enc_workers() in real-time screen-content mode.
class AVxEncoderMvCostUpdTileRtThreadTest
    : public AVxEncoderMvCostUpdTileThreadTest {
 protected:
  void SetUp() override {
    ASSERT_EQ(AVM_CODEC_OK,
              codec_->DefaultEncoderConfig(&cfg_, AVM_USAGE_REALTIME));
    SetMode(encoding_mode_);
    cfg_.g_usage = AVM_USAGE_REALTIME;
    cfg_.g_lag_in_frames = 0;
    cfg_.rc_end_usage = AVM_Q;
    cfg_.enable_tcq = 0;
  }

  void PreEncodeFrameHook(::libavm_test::VideoSource * /*video*/,
                          ::libavm_test::Encoder *encoder) override {
    if (!encoder_initialized_) {
      SetTileSize(encoder);
      encoder->Control(AVME_SET_CPUUSED, set_cpu_used_);
      encoder->Control(AV2E_SET_ROW_MT, row_mt_);
      encoder->Control(AVME_SET_QP, 210);
      encoder->Control(AV2E_SET_MV_COST_UPD_FREQ,
                       static_cast<unsigned int>(COST_UPD_TILE));
      encoder->Control(AV2E_SET_SUPERBLOCK_SIZE,
                       static_cast<int>(AVM_SUPERBLOCK_SIZE_64X64));
      encoder->Control(AV2E_SET_TUNE_CONTENT, AVM_CONTENT_SCREEN);
      encoder->Control(AV2E_SET_ENABLE_INTRABC, 1);
      encoder_initialized_ = true;
    }
  }
};

TEST_P(AVxEncoderMvCostUpdTileRtThreadTest, EncoderResultTest) {
  DoMvCostUpdTileTest();
}

AV2_INSTANTIATE_TEST_SUITE(AVxEncoderMvCostUpdTileRtThreadTest,
                           ::testing::Values(::libavm_test::kOnePassGood),
                           ::testing::Values(8), ::testing::Values(1),
                           ::testing::Values(0), ::testing::Values(0));

// Verifies that real-time row-MT (--row-mt=1) produces bit-exact output vs
// single-threaded encoding under both default COST_UPD_OFF and explicit
// COST_UPD_TILE coeff/mode cost update settings.
class AVxEncoderRtRowMtCostInitThreadTest : public AVxEncoderLrGdfThreadTest {
 protected:
  void SetUp() override {
    ASSERT_EQ(AVM_CODEC_OK,
              codec_->DefaultEncoderConfig(&cfg_, AVM_USAGE_REALTIME));
    SetMode(encoding_mode_);
    cfg_.g_usage = AVM_USAGE_REALTIME;
    cfg_.g_lag_in_frames = 0;
    cfg_.rc_end_usage = AVM_CBR;
    cfg_.rc_target_bitrate = 500;
    cfg_.kf_max_dist = 90000;
    cfg_.enable_tcq = 0;
  }

  void PreEncodeFrameHook(::libavm_test::VideoSource * /*video*/,
                          ::libavm_test::Encoder *encoder) override {
    if (!encoder_initialized_) {
      SetTileSize(encoder);
      encoder->Control(AVME_SET_CPUUSED, set_cpu_used_);
      encoder->Control(AV2E_SET_ROW_MT, row_mt_);
      encoder->Control(AV2E_SET_AQ_MODE, 3);
      encoder->Control(AV2E_SET_MAX_REFERENCE_FRAMES, 3);
      encoder->Control(AV2E_SET_ENABLE_EXPLICIT_REF_FRAME_MAP, 0);
      encoder->SetOption("dpb-size", "3");
      if (override_cost_upd_freq_) {
        encoder->Control(AV2E_SET_COEFF_COST_UPD_FREQ, cost_upd_freq_);
        encoder->Control(AV2E_SET_MODE_COST_UPD_FREQ, cost_upd_freq_);
      }
      encoder_initialized_ = true;
    }
  }

  void FramePktHook(const avm_codec_cx_pkt_t *pkt,
                    ::libavm_test::DxDataIterator *dec_iter) override {
    if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) {
      const auto *const buf =
          reinterpret_cast<const uint8_t *>(pkt->data.frame.buf);
      bitstream_.insert(bitstream_.end(), buf, buf + pkt->data.frame.sz);
    }
    AVxEncoderLrGdfThreadTest::FramePktHook(pkt, dec_iter);
  }

  void DoRtRowMtCostInitTest(bool override_freq, unsigned int freq) {
    override_cost_upd_freq_ = override_freq;
    cost_upd_freq_ = freq;
    ::libavm_test::YUVVideoSource video(
        "niklas_640_480_30.yuv", AVM_IMG_FMT_I420, 640, 480, 30, 1, 0, 10);
    std::vector<size_t> size_enc_1, size_enc_4;
    std::vector<std::string> md5_enc_1, md5_enc_4;
    std::vector<std::string> md5_dec_1, md5_dec_4;
    bitstream_.clear();
    ASSERT_NO_FATAL_FAILURE(
        EncodeWithThreads(&video, 1, &size_enc_1, &md5_enc_1, &md5_dec_1));
    const std::vector<uint8_t> bitstream_1 = bitstream_;
    ASSERT_EQ(size_enc_1.size(), 10u);
    bitstream_.clear();
    ASSERT_NO_FATAL_FAILURE(
        EncodeWithThreads(&video, 4, &size_enc_4, &md5_enc_4, &md5_dec_4));
    ASSERT_EQ(size_enc_1, size_enc_4);
    ASSERT_EQ(md5_enc_1, md5_enc_4);
    ASSERT_EQ(md5_dec_1, md5_dec_4);
    ASSERT_EQ(bitstream_1, bitstream_);
  }

  bool override_cost_upd_freq_ = false;
  unsigned int cost_upd_freq_ = 0;
  std::vector<uint8_t> bitstream_;
};

TEST_P(AVxEncoderRtRowMtCostInitThreadTest, EncoderResultTest) {
  DoRtRowMtCostInitTest(/*override_freq=*/false, 0);
}

TEST_P(AVxEncoderRtRowMtCostInitThreadTest, CostUpdTileTest) {
  DoRtRowMtCostInitTest(/*override_freq=*/true,
                        static_cast<unsigned int>(COST_UPD_TILE));
}

AV2_INSTANTIATE_TEST_SUITE(AVxEncoderRtRowMtCostInitThreadTest,
                           ::testing::Values(::libavm_test::kOnePassGood),
                           ::testing::Values(7, 8), ::testing::Values(0),
                           ::testing::Values(0), ::testing::Values(1));

// Synthetic 1088x1088 natural-like moving pattern for testing
// SIMPLE_MOTION_DATA_TREE state isolation across superblocks and into
// subsequent keyframes at speed >= 5 without external test vectors.
class Synthetic1080pSmsVideoSource : public ::libavm_test::DummyVideoSource {
 public:
  static constexpr unsigned int kWidth = 1088;
  static constexpr unsigned int kHeight = 1088;
  static constexpr unsigned int kFrames = 4;

  Synthetic1080pSmsVideoSource() {
    SetSize(kWidth, kHeight);
    set_limit(kFrames);
  }

  ~Synthetic1080pSmsVideoSource() override {}

 protected:
  void FillFrame() override {
    if (img_ == nullptr) return;
    uint8_t *const y_plane = img_->planes[AVM_PLANE_Y];
    const int y_stride = img_->stride[AVM_PLANE_Y];
    // Vary spatial complexity across tiles so different worker threads leave
    // distinct SMS probabilities in their per-thread trees if not reset.
    for (unsigned int r = 0; r < height_; ++r) {
      for (unsigned int c = 0; c < width_; ++c) {
        const unsigned int x = c + frame_ * 11u;
        const unsigned int y = r + frame_ * 7u;
        unsigned int v;
        if (c < width_ / 2) {
          // Smooth slowly-varying gradient on the left tiles.
          v = 96u + ((x + y) >> 4) % 48u;
        } else {
          // High-contrast moving geometric edges on the right tiles so inter
          // frames populate SMS and keyframes split into rectangular blocks.
          const unsigned int band_h = ((y / 24u) & 1u) ? 180u : 52u;
          const unsigned int band_v = ((x / 32u) & 1u) ? 28u : 0u;
          const unsigned int noise = ((x * 37u + y * 53u) >> 3) & 31u;
          v = band_h + band_v + noise;
        }
        y_plane[r * y_stride + c] = static_cast<uint8_t>(v & 0xffu);
      }
    }
    for (int plane = AVM_PLANE_U; plane <= AVM_PLANE_V; ++plane) {
      uint8_t *const p = img_->planes[plane];
      const int stride = img_->stride[plane];
      const unsigned int ch = (height_ + 1) >> 1;
      const unsigned int cw = (width_ + 1) >> 1;
      for (unsigned int r = 0; r < ch; ++r) {
        memset(p + r * stride, 128, cw);
      }
    }
  }
};

// Verifies thread-count invariance (1 vs 4 threads) at speed >= 5 on >= 1080p
// frames spanning an inter-to-keyframe transition, where stale per-thread
// SIMPLE_MOTION_DATA_TREE valid flags would otherwise leak across superblocks
// and into the second keyframe.
class AVxEncoderSmsResetThreadTest : public AVxEncoderLrGdfThreadTest {
 protected:
  void SetUp() override {
    AVxEncoderLrGdfThreadTest::SetUp();
    cfg_.g_lag_in_frames = 0;
    cfg_.kf_mode = AVM_KF_AUTO;
    cfg_.kf_min_dist = 3;
    cfg_.kf_max_dist = 3;
  }

  void PreEncodeFrameHook(::libavm_test::VideoSource *video,
                          ::libavm_test::Encoder *encoder) override {
    const bool first = !encoder_initialized_;
    AVxEncoderLrGdfThreadTest::PreEncodeFrameHook(video, encoder);
    if (first) {
      encoder->Control(AV2E_SET_TUNE_CONTENT, AVM_CONTENT_DEFAULT);
      encoder->Control(AV2E_SET_FORCE_VIDEO_MODE, 1);
      encoder->Control(AVME_SET_QP, 150);
    }
  }

  void DoSmsResetTest() {
    Synthetic1080pSmsVideoSource video;
    std::vector<size_t> size_enc_1, size_enc_4;
    std::vector<std::string> md5_enc_1, md5_enc_4;
    std::vector<std::string> md5_dec_1, md5_dec_4;
    ASSERT_NO_FATAL_FAILURE(
        EncodeWithThreads(&video, 1, &size_enc_1, &md5_enc_1, &md5_dec_1));
    ASSERT_EQ(size_enc_1.size(), Synthetic1080pSmsVideoSource::kFrames);
    ASSERT_NO_FATAL_FAILURE(
        EncodeWithThreads(&video, 4, &size_enc_4, &md5_enc_4, &md5_dec_4));
    ASSERT_EQ(size_enc_1, size_enc_4);
    ASSERT_EQ(md5_enc_1, md5_enc_4);
    ASSERT_EQ(md5_dec_1, md5_dec_4);
  }
};

TEST_P(AVxEncoderSmsResetThreadTest, EncoderResultTest) { DoSmsResetTest(); }

AV2_INSTANTIATE_TEST_SUITE(AVxEncoderSmsResetThreadTest,
                           ::testing::Values(::libavm_test::kOnePassGood),
                           ::testing::Values(6), ::testing::Values(2),
                           ::testing::Values(0), ::testing::Values(0));

// Checks multi-threaded bit-exactness across thread counts for 2-pass VBR and
// CQ modes (both tile-MT and row-MT) with full ARF/TPL lookahead.
class AVxEncoderTwoPassRcThreadTest
    : public ::libavm_test::CodecTestWith2Params<avm_rc_mode, int>,
      public ::libavm_test::EncoderTest {
 protected:
  AVxEncoderTwoPassRcThreadTest()
      : EncoderTest(GET_PARAM(0)), rc_mode_(GET_PARAM(1)),
        row_mt_(GET_PARAM(2)), encoder_initialized_(false) {}

  void SetUp() override {
    InitializeConfig();
    SetMode(::libavm_test::kTwoPassGood);
    cfg_.rc_end_usage = rc_mode_;
    cfg_.rc_target_bitrate = 250;
    cfg_.g_lag_in_frames = 16;
    cfg_.kf_mode = AVM_KF_AUTO;
  }

  void BeginPassHook(unsigned int pass) override {
    encoder_initialized_ = false;
    if (pass == 0) {
      stats_bytes_.clear();
    } else {
      size_enc_.clear();
      md5_enc_.clear();
      md5_dec_.clear();
    }
  }

  void PreEncodeFrameHook(::libavm_test::VideoSource * /*video*/,
                          ::libavm_test::Encoder *encoder) override {
    if (!encoder_initialized_) {
      encoder->Control(AVME_SET_CPUUSED, 7);
      encoder->Control(AV2E_SET_TILE_COLUMNS, 1);
      encoder->Control(AV2E_SET_ROW_MT, row_mt_);
      encoder->Control(AV2E_SET_SUPERBLOCK_SIZE,
                       static_cast<int>(AVM_SUPERBLOCK_SIZE_64X64));
      encoder->Control(AVME_SET_ENABLEAUTOALTREF, 1);
      encoder->Control(AV2E_SET_ENABLE_TPL_MODEL, 1);
      encoder->Control(AV2E_SET_DELTAQ_MODE, 1);
      if (rc_mode_ == AVM_CQ) {
        encoder->Control(AVME_SET_QP, 150);
      }
      encoder_initialized_ = true;
    }
  }

  void StatsPktHook(const avm_codec_cx_pkt_t *pkt) override {
    if (pkt->data.twopass_stats.buf != nullptr &&
        pkt->data.twopass_stats.sz > 0) {
      stats_bytes_.append(
          reinterpret_cast<const char *>(pkt->data.twopass_stats.buf),
          pkt->data.twopass_stats.sz);
    }
  }

  void FramePktHook(const avm_codec_cx_pkt_t *pkt,
                    ::libavm_test::DxDataIterator * /*dec_iter*/) override {
    if (pkt->kind != AVM_CODEC_CX_FRAME_PKT &&
        pkt->kind != AVM_CODEC_CX_FRAME_NULL_PKT) {
      return;
    }
    const bool is_non_null = (pkt->kind == AVM_CODEC_CX_FRAME_PKT);
    const size_t sz = is_non_null ? pkt->data.frame.sz : 0u;
    size_enc_.push_back(sz);
    if (is_non_null && pkt->data.frame.buf != nullptr && sz > 0) {
      ::libavm_test::MD5 md5;
      md5.Add(reinterpret_cast<const uint8_t *>(pkt->data.frame.buf), sz);
      md5_enc_.emplace_back(md5.Get());
    } else {
      md5_enc_.emplace_back("null");
    }
  }

  void DecompressedFrameHook(const avm_image_t &img,
                             avm_codec_pts_t /*pts*/) override {
    ::libavm_test::MD5 md5;
    md5.Add(&img);
    md5_dec_.emplace_back(md5.Get());
  }

  void DoTwoPassRcThreadTest() {
    ::libavm_test::YUVVideoSource video(
        "desktop1.320_180.yuv", AVM_IMG_FMT_I420, 320, 180, 30, 1, 0, 18);
    // row_mt=1 activates when threads > 1, so compare 2 vs 4 threads for
    // row_mt=1 and 1 vs 2 threads for row_mt=0.
    const int ref_threads = row_mt_ ? 2 : 1;
    const int test_threads = row_mt_ ? 4 : 2;

    cfg_.g_threads = ref_threads;
    ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
    ASSERT_FALSE(stats_bytes_.empty());
    ASSERT_EQ(md5_enc_.size(), 18u);
    const std::string ref_stats = stats_bytes_;
    const std::vector<size_t> ref_size_enc = size_enc_;
    const std::vector<std::string> ref_md5_enc = md5_enc_;
    const std::vector<std::string> ref_md5_dec = md5_dec_;

    cfg_.g_threads = test_threads;
    ASSERT_NO_FATAL_FAILURE(RunLoop(&video));
    EXPECT_EQ(ref_stats, stats_bytes_);
    EXPECT_EQ(ref_size_enc, size_enc_);
    EXPECT_EQ(ref_md5_enc, md5_enc_);
    EXPECT_EQ(ref_md5_dec, md5_dec_);
  }

  avm_rc_mode rc_mode_;
  int row_mt_;
  bool encoder_initialized_;
  std::string stats_bytes_;
  std::vector<size_t> size_enc_;
  std::vector<std::string> md5_enc_;
  std::vector<std::string> md5_dec_;
};

TEST_P(AVxEncoderTwoPassRcThreadTest, EncoderResultTest) {
  DoTwoPassRcThreadTest();
}

AV2_INSTANTIATE_TEST_SUITE(AVxEncoderTwoPassRcThreadTest,
                           ::testing::Values(AVM_VBR, AVM_CQ),
                           ::testing::Values(0, 1));

// Test cpu_used 0, 1, 2, 4 and 6.
AV2_INSTANTIATE_TEST_SUITE(AVxEncoderThreadTestLarge,
                           ::testing::Values(::libavm_test::kTwoPassGood,
                                             ::libavm_test::kOnePassGood),
                           ::testing::Values(0, 1, 2, 4, 6),
                           ::testing::Values(1, 6), ::testing::Values(1, 6),
                           ::testing::Values(0, 1));

// Counts the calls in the int that arg2 points to.
int CountCallsHook(void *arg1, void *arg2) {
  (void)arg1;
  ++*static_cast<int *>(arg2);
  return 1;
}

int FailHook(void *arg1, void *arg2) {
  (void)arg1;
  (void)arg2;
  return 0;
}

// av2_run_workers() must run the hook once on every worker. As in
// av2_create_workers(), every worker but the first has a thread.
TEST(AV2RunWorkersTest, RunsEveryWorker) {
  const AVxWorkerInterface *const winterface = avm_get_worker_interface();
  for (int num_workers : { 1, 2, 3, 8 }) {
    std::vector<AVxWorker> workers(num_workers);
    for (AVxWorker &worker : workers) winterface->init(&worker);
    for (int i = 1; i < num_workers; ++i) {
      ASSERT_TRUE(winterface->reset(&workers[i]));
    }
    std::vector<int> calls(num_workers, 0);
    for (int iter = 0; iter < 3; ++iter) {
      EXPECT_EQ(1, av2_run_workers(workers.data(), num_workers, CountCallsHook,
                                   nullptr, calls.data(), sizeof(calls[0])));
    }
    for (int i = 0; i < num_workers; ++i) {
      EXPECT_EQ(3, calls[i])
          << "num_workers " << num_workers << " worker " << i;
    }
    EXPECT_EQ(0, av2_run_workers(workers.data(), num_workers, FailHook, nullptr,
                                 nullptr, 0));
    // The failure must not be left on the workers for a later sync to see.
    for (int i = 0; i < num_workers; ++i) {
      EXPECT_EQ(0, workers[i].had_error)
          << "num_workers " << num_workers << " worker " << i;
    }
    for (AVxWorker &worker : workers) winterface->end(&worker);
  }
}
}  // namespace
