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
#include <memory>
#include <vector>

#include "config/avm_config.h"
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "av2/common/alloccommon.h"
#include "av2/common/av2_common_int.h"
#include "av2/common/mvref_common.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/encoder_utils.h"
#include "av2/encoder/lookahead.h"
#include "avm/avm_codec.h"
#include "avm/avm_encoder.h"
#include "avm/avm_image.h"
#include "avm/avmcx.h"
#include "avm_mem/avm_mem.h"
#include "avm_scale/yv12config.h"
#include "avm_util/avm_thread.h"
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
  cm->mi_params.use_lazy_mi_alloc = true;
  cm->mi_params.mi_alloc_bsize = BLOCK_4X4;
}

void ExpectEncSetupMiLazyZeroesOnDemand(CommonModeInfoParams *mi_params,
                                        int active_entries, int capacity) {
  ASSERT_GT(active_entries, 1);
  ASSERT_LT(active_entries, capacity);

  // Stamp both the active region and the unused tail with a non-zero sentinel.
  memset(mi_params->mi_alloc, 0x5A, capacity * sizeof(*mi_params->mi_alloc));

  enc_setup_mi(mi_params);

  auto slot_bytes = [&](int idx) {
    return reinterpret_cast<const uint8_t *>(&mi_params->mi_alloc[idx]);
  };
  constexpr size_t kLastByte = sizeof(MB_MODE_INFO) - 1;

  // enc_setup_mi() is O(1) and must not eagerly touch mi_alloc.
  EXPECT_EQ(slot_bytes(0)[0], 0x5Au);
  EXPECT_EQ(slot_bytes(active_entries - 1)[kLastByte], 0x5Au);
  EXPECT_EQ(slot_bytes(active_entries)[0], 0x5Au);
  EXPECT_EQ(slot_bytes(capacity - 1)[kLastByte], 0x5Au);

  // Accessing slot 0 lazily zeroes only slot 0.
  MB_MODE_INFO *const mi0 = get_mi_alloc_entry(mi_params, 0);
  EXPECT_EQ(slot_bytes(0)[0], 0u);
  EXPECT_EQ(slot_bytes(0)[kLastByte], 0u);
  EXPECT_EQ(slot_bytes(1)[0], 0x5Au);

  // Subsequent accesses in the same frame preserve written state.
  mi0->segment_id = 3;
  EXPECT_EQ(get_mi_alloc_entry(mi_params, 0)->segment_id, 3);

  // Accessing the last active slot zeroes only that slot; tail stays untouched.
  (void)get_mi_alloc_entry(mi_params, active_entries - 1);
  EXPECT_EQ(slot_bytes(active_entries - 1)[0], 0u);
  EXPECT_EQ(slot_bytes(active_entries - 1)[kLastByte], 0u);
  EXPECT_EQ(slot_bytes(active_entries)[0], 0x5Au);
  EXPECT_EQ(slot_bytes(capacity - 1)[kLastByte], 0x5Au);

  // Advancing to the next frame invalidates slot 0 so it is re-zeroed on read.
  enc_setup_mi(mi_params);
  EXPECT_EQ(get_mi_alloc_entry(mi_params, 0)->segment_id, 0);
}

AV2EncoderConfig MakeMinimalRtConfig(int width, int height, int speed) {
  AV2EncoderConfig oxcf;
  memset(&oxcf, 0, sizeof(oxcf));
  oxcf.profile = MAIN_420_10_IP1;
  oxcf.mode = REALTIME;
  oxcf.speed = speed;
  oxcf.max_threads = 1;
  oxcf.border_in_pixels = AVM_BORDER_IN_PIXELS;
  oxcf.frm_dim_cfg.width = width;
  oxcf.frm_dim_cfg.height = height;
  oxcf.input_cfg.init_framerate = 30.0;
  oxcf.input_cfg.input_bit_depth = 8;
  oxcf.tool_cfg.bit_depth = AVM_BITS_10;
  oxcf.tool_cfg.dpb_size = 3;
  oxcf.tool_cfg.superblock_size = AVM_SUPERBLOCK_SIZE_128X128;
  oxcf.tool_cfg.operating_points_count = 1;
  oxcf.rc_cfg.mode = AVM_CBR;
  oxcf.rc_cfg.target_bandwidth = 500000;
  oxcf.rc_cfg.worst_allowed_q = 200;
  oxcf.rc_cfg.best_allowed_q = 2;
  oxcf.rc_cfg.starting_buffer_level_ms = 600;
  oxcf.rc_cfg.optimal_buffer_level_ms = 600;
  oxcf.rc_cfg.maximum_buffer_size_ms = 1000;
  oxcf.rc_cfg.under_shoot_pct = 50;
  oxcf.rc_cfg.over_shoot_pct = 50;
  oxcf.kf_cfg.key_freq_max = 90000;
  oxcf.kf_cfg.auto_key = 1;
  oxcf.ref_frm_cfg.max_reference_frames = 3;
  oxcf.gf_cfg.lag_in_frames = 0;
  oxcf.gf_cfg.min_gf_interval = 4;
  oxcf.gf_cfg.max_gf_interval = 16;
  oxcf.q_cfg.qm_minlevel = 5;
  oxcf.q_cfg.qm_maxlevel = 9;
  oxcf.part_cfg.min_partition_size = 4;
  oxcf.part_cfg.max_partition_size = 128;
  oxcf.part_cfg.max_partition_aspect_ratio = 4;
  oxcf.motion_mode_cfg.seq_enabled_motion_modes = (1 << SIMPLE_TRANSLATION);
  oxcf.cost_upd_freq.coeff = COST_UPD_TILE;
  oxcf.cost_upd_freq.mode = COST_UPD_TILE;
  oxcf.cost_upd_freq.mv = COST_UPD_OFF;
  oxcf.resize_cfg.resize_scale_denominator = SCALE_NUMERATOR;
  oxcf.resize_cfg.resize_kf_scale_denominator = SCALE_NUMERATOR;
  oxcf.algo_cfg.cdf_update_mode = 1;
  oxcf.algo_cfg.cross_frame_cdf_init_mode = 1;
  oxcf.tile_cfg.num_tile_groups = 1;
  for (int i = 0; i < FIXED_QP_OFFSET_COUNT; ++i) {
    oxcf.q_cfg.fixed_qp_offsets[i] = -1.0;
  }
  for (int i = 0; i < MAX_NUM_OPERATING_POINTS; ++i) {
    oxcf.target_seq_level_idx[i] = SEQ_LEVEL_MAX;
  }
  return oxcf;
}

TEST(MiAllocTest, DefersMiAllocationUntilFirstEncode) {
  av2_initialize_enc();

  const int kWidth = 640;
  const int kHeight = 360;
  AV2EncoderConfig oxcf = MakeMinimalRtConfig(kWidth, kHeight, /*speed=*/0);

  struct BufferPoolGuard {
    BufferPool *pool = nullptr;
#if CONFIG_MULTITHREAD
    bool mutex_inited = false;
#endif
    ~BufferPoolGuard() {
      if (!pool) return;
#if CONFIG_MULTITHREAD
      if (mutex_inited) pthread_mutex_destroy(&pool->pool_mutex);
#endif
      avm_free(pool);
    }
  } pool_guard;
  pool_guard.pool =
      static_cast<BufferPool *>(avm_calloc(1, sizeof(BufferPool)));
  ASSERT_NE(pool_guard.pool, nullptr);
#if CONFIG_MULTITHREAD
  ASSERT_EQ(pthread_mutex_init(&pool_guard.pool->pool_mutex, nullptr), 0);
  pool_guard.mutex_inited = true;
#endif

  std::vector<FIRSTPASS_STATS> frame_stats_buf(
      get_stats_buf_size(/*num_lap_buffer=*/0, MAX_LAG_BUFFERS));
  FIRSTPASS_STATS total_left_stats;
  FIRSTPASS_STATS total_stats;
  memset(&total_left_stats, 0, sizeof(total_left_stats));
  memset(&total_stats, 0, sizeof(total_stats));
  STATS_BUFFER_CTX stats_ctx;
  memset(&stats_ctx, 0, sizeof(stats_ctx));
  stats_ctx.stats_in_start = frame_stats_buf.data();
  stats_ctx.stats_in_end = frame_stats_buf.data();
  stats_ctx.stats_in_buf_end = frame_stats_buf.data() + frame_stats_buf.size();
  stats_ctx.total_left_stats = &total_left_stats;
  stats_ctx.total_stats = &total_stats;

  struct CompressorDeleter {
    void operator()(AV2_COMP *c) const {
      if (c) av2_remove_compressor(c);
    }
  };
  std::unique_ptr<AV2_COMP, CompressorDeleter> cpi_owner(
      av2_create_compressor(&oxcf, pool_guard.pool, frame_stats_buf.data(),
                            ENCODE_STAGE, 0, -1, &stats_ctx));
  AV2_COMP *const cpi = cpi_owner.get();
  ASSERT_NE(cpi, nullptr);

  // Immediately after init at speed 0 (before AVME_SET_CPUUSED is applied),
  // MI/SBI/mbmi_ext_info buffers must not yet be allocated.
  EXPECT_EQ(cpi->common.mi_params.mi_alloc, nullptr);
  EXPECT_EQ(cpi->common.mi_params.mi_alloc_size, 0);
  EXPECT_EQ(cpi->common.mi_params.mi_grid_base, nullptr);
  EXPECT_EQ(cpi->common.mi_params.mi_grid_size, 0);
  EXPECT_EQ(cpi->common.sbi_params.sbi_grid_base, nullptr);
  EXPECT_EQ(cpi->common.sbi_params.sbi_alloc_size, 0);
  EXPECT_EQ(cpi->mbmi_ext_info.frame_base, nullptr);
  EXPECT_EQ(cpi->mbmi_ext_info.alloc_size, 0);

  // Switching to RT speed 8 via av2_change_config() updates mi_alloc_bsize to
  // BLOCK_8X8 while keeping buffer allocation deferred until encode time.
  oxcf.speed = 8;
  av2_change_config(cpi, &oxcf);
  EXPECT_EQ(cpi->common.mi_params.mi_alloc_bsize, BLOCK_8X8);
  EXPECT_EQ(cpi->common.mi_params.mi_alloc, nullptr);
  EXPECT_EQ(cpi->common.mi_params.mi_alloc_size, 0);
  EXPECT_EQ(cpi->mbmi_ext_info.frame_base, nullptr);
  EXPECT_EQ(cpi->mbmi_ext_info.alloc_size, 0);

  // Encoding the first frame at RT speed 8 allocates MI and mbmi_ext_info
  // directly at BLOCK_8X8 granularity (4x smaller than BLOCK_4X4).
  cpi->lookahead = av2_lookahead_init(
      cpi->oxcf.frm_dim_cfg.width, cpi->oxcf.frm_dim_cfg.height, 1, 1,
      cpi->oxcf.gf_cfg.lag_in_frames, cpi->oxcf.border_in_pixels,
      cpi->common.features.byte_alignment, 0, 0,
      cpi->oxcf.tool_cfg.enable_global_motion);
  ASSERT_NE(cpi->lookahead, nullptr);
  av2_check_initial_width(cpi, 1, 1);

  struct FrameBufferGuard {
    YV12_BUFFER_CONFIG buf;
    FrameBufferGuard() { memset(&buf, 0, sizeof(buf)); }
    ~FrameBufferGuard() { avm_free_frame_buffer(&buf); }
  } src_guard;
  YV12_BUFFER_CONFIG &src = src_guard.buf;
  ASSERT_EQ(avm_alloc_frame_buffer(&src, kWidth, kHeight, 1, 1,
                                   AVM_BORDER_IN_PIXELS, 0, false),
            0);
  src.bit_depth = 10;
  constexpr uint16_t kMidGray10Bit = 512;
  for (int r = 0; r < src.y_crop_height; ++r) {
    std::fill_n(src.y_buffer + r * src.y_stride, src.y_crop_width,
                kMidGray10Bit);
  }
  for (int r = 0; r < src.uv_crop_height; ++r) {
    std::fill_n(src.u_buffer + r * src.uv_stride, src.uv_crop_width,
                kMidGray10Bit);
    std::fill_n(src.v_buffer + r * src.uv_stride, src.uv_crop_width,
                kMidGray10Bit);
  }

  std::vector<uint8_t> cx_buf(1 << 20);
  const avm_rational64_t ts_ratio = { 1, 1 };
  unsigned int frame_flags = 0;
  size_t size = 0;
  int64_t ts_start = 0;
  int64_t ts_end = 1;

  ASSERT_EQ(av2_receive_raw_frame(cpi, 0, &src, 0, 1), 0);
  ASSERT_EQ(av2_get_compressed_data(cpi, &frame_flags, &size, cx_buf.data(),
                                    &ts_start, &ts_end, /*flush=*/0, &ts_ratio,
                                    /*dm_starts_temporal_unit=*/false),
            AVM_CODEC_OK);
  EXPECT_GT(size, 0u);

  // 640x360 -> mi_cols=160, mi_rows=90, mi_stride=192, aligned_mi_rows=128.
  // BLOCK_8X8 -> mi_alloc_size = 96*64, ext_mi_size = 80*45.
  EXPECT_NE(cpi->common.mi_params.mi_alloc, nullptr);
  EXPECT_EQ(cpi->common.mi_params.mi_alloc_bsize, BLOCK_8X8);
  EXPECT_EQ(cpi->common.mi_params.mi_alloc_size, 96 * 64);
  EXPECT_NE(cpi->common.mi_params.mi_grid_base, nullptr);
  EXPECT_NE(cpi->common.sbi_params.sbi_grid_base, nullptr);
  EXPECT_NE(cpi->mbmi_ext_info.frame_base, nullptr);
  EXPECT_EQ(cpi->mbmi_ext_info.alloc_size, 80 * 45);

  // Switching mid-stream to speed 7 (BLOCK_4X4) and encoding another frame
  // grows MI and mbmi_ext_info buffers cleanly to 4x4 capacity.
  oxcf.speed = 7;
  av2_change_config(cpi, &oxcf);
  ASSERT_EQ(av2_receive_raw_frame(cpi, 0, &src, 1, 2), 0);
  ASSERT_EQ(av2_get_compressed_data(cpi, &frame_flags, &size, cx_buf.data(),
                                    &ts_start, &ts_end, /*flush=*/0, &ts_ratio,
                                    /*dm_starts_temporal_unit=*/false),
            AVM_CODEC_OK);
  EXPECT_EQ(cpi->common.mi_params.mi_alloc_bsize, BLOCK_4X4);
  EXPECT_EQ(cpi->common.mi_params.mi_alloc_size, 192 * 128);
  EXPECT_EQ(cpi->mbmi_ext_info.alloc_size, 160 * 90);
}

TEST(MiAllocTest, InitAndDestroyWithoutEncoding) {
  struct ConfigCase {
    unsigned int usage;
    enum avm_enc_pass pass;
    unsigned int lag_in_frames;
  };
  const ConfigCase cases[] = {
    { AVM_USAGE_REALTIME, AVM_RC_ONE_PASS, 0 },
    { AVM_USAGE_GOOD_QUALITY, AVM_RC_ONE_PASS, 19 },
    { AVM_USAGE_GOOD_QUALITY, AVM_RC_FIRST_PASS, 19 },
  };
  for (const auto &c : cases) {
    avm_codec_enc_cfg_t cfg;
    ASSERT_EQ(AVM_CODEC_OK,
              avm_codec_enc_config_default(avm_codec_av2_cx(), &cfg, c.usage));
    cfg.g_w = 352;
    cfg.g_h = 288;
    cfg.g_pass = c.pass;
    cfg.g_lag_in_frames = c.lag_in_frames;
    cfg.enable_tcq = 0;

    avm_codec_ctx_t enc;
    ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, avm_codec_av2_cx(), &cfg,
                                               /*flags=*/0));
    if (c.usage == AVM_USAGE_REALTIME) {
      ASSERT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AVME_SET_CPUUSED, 8));
    }
    // Flushing without encoding any frames must succeed cleanly while MI
    // buffers remain deferred (including av2_end_first_pass on pass 1).
    ASSERT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, nullptr, -1, 0, 0));
    ASSERT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
  }
}

TEST(MiAllocTest, EncSetupMiOnlyZeroesActiveEntriesAtRtSpeed8) {
  AV2_COMMON cm;
  InitCommonForRtEncoder(&cm);

  // Initial allocation at speed 0 (as done during avm_codec_enc_init_ver
  // before --cpu-used=8 is applied): 1920x1128 aligns to 512x320 4x4 MIs.
  ASSERT_EQ(av2_alloc_context_buffers(&cm, 1920, 1128, /*speed=*/0), 0);
  EXPECT_EQ(cm.mi_params.mi_alloc_bsize, BLOCK_4X4);
  const int capacity_4x4 = 512 * 320;
  EXPECT_EQ(cm.mi_params.mi_alloc_size, capacity_4x4);

  // Switching to RT speed 8 raises mi_alloc_bsize to BLOCK_8X8, which only
  // uses 256x160 active entries (4x smaller). enc_setup_mi() must zero only
  // the active 8x8 entries rather than the full 4x4 buffer capacity.
  ASSERT_EQ(av2_alloc_context_buffers(&cm, 1920, 1128, /*speed=*/8), 0);
  EXPECT_EQ(cm.mi_params.mi_alloc_bsize, BLOCK_8X8);
  EXPECT_EQ(cm.mi_params.mi_alloc_size, capacity_4x4);

  const int active_8x8 = 256 * 160;
  ExpectEncSetupMiLazyZeroesOnDemand(&cm.mi_params, active_8x8, capacity_4x4);

  av2_free_context_buffers(&cm);
  EXPECT_EQ(cm.mi_params.mi_alloc_size, 0);
  EXPECT_EQ(cm.mi_params.mi_grid_size, 0);
}

TEST(MiAllocTest, EncSetupMiOnlyZeroesActiveEntriesOnDownscaledFrame) {
  AV2_COMMON cm;
  InitCommonForRtEncoder(&cm);

  // Allocate at 1920x1128 speed 8 (BLOCK_8X8, 40960 entries), then downscale
  // to 960x540 at speed 8 (same BLOCK_8X8 floor, active entries = 128x96).
  ASSERT_EQ(av2_alloc_context_buffers(&cm, 1920, 1128, /*speed=*/8), 0);
  const int capacity = 256 * 160;
  ASSERT_EQ(cm.mi_params.mi_alloc_size, capacity);

  ASSERT_EQ(av2_alloc_context_buffers(&cm, 960, 540, /*speed=*/8), 0);
  EXPECT_EQ(cm.mi_params.mi_alloc_bsize, BLOCK_8X8);
  EXPECT_EQ(cm.mi_params.mi_alloc_size, capacity);

  const int aligned_mi_rows = calc_mi_size(cm.mi_params.mi_rows);
  const int alloc_size_1d = mi_size_wide[cm.mi_params.mi_alloc_bsize];
  const int active_entries =
      cm.mi_params.mi_alloc_stride * (aligned_mi_rows / alloc_size_1d);
  ExpectEncSetupMiLazyZeroesOnDemand(&cm.mi_params, active_entries, capacity);

  av2_free_context_buffers(&cm);
  EXPECT_EQ(cm.mi_params.mi_alloc_size, 0);
  EXPECT_EQ(cm.mi_params.mi_grid_size, 0);
}

TEST(MiAllocTest, EncSetupMiGenIdWrapAround) {
  AV2_COMMON cm;
  InitCommonForRtEncoder(&cm);
  ASSERT_EQ(av2_alloc_context_buffers(&cm, 320, 240, /*speed=*/8), 0);

  CommonModeInfoParams *const mi_params = &cm.mi_params;
  mi_params->mi_alloc_gen_id = UINT16_MAX - 1;

  // First call advances to UINT16_MAX.
  enc_setup_mi(mi_params);
  EXPECT_EQ(mi_params->mi_alloc_gen_id, UINT16_MAX);
  MB_MODE_INFO *const mi0 = get_mi_alloc_entry(mi_params, 0);
  mi0->segment_id = 5;
  EXPECT_EQ(mi_params->mi_alloc_gen[0], UINT16_MAX);

  // Next call wraps past UINT16_MAX -> clears generation stamps and resets
  // to 1.
  enc_setup_mi(mi_params);
  EXPECT_EQ(mi_params->mi_alloc_gen_id, 1);
  EXPECT_EQ(mi_params->mi_alloc_gen[0], 0);
  EXPECT_EQ(get_mi_alloc_entry(mi_params, 0)->segment_id, 0);
  EXPECT_EQ(mi_params->mi_alloc_gen[0], 1);

  av2_free_context_buffers(&cm);
}

TEST(MiAllocTest, SubMiDirectIndexingAssignAndReset) {
  for (int speed : { 0, 8 }) {
    AV2_COMMON cm;
    InitCommonForRtEncoder(&cm);
    // Odd-ish dimensions (136x104 -> 34x26 4x4 MIs) to exercise boundary clamp.
    ASSERT_EQ(av2_alloc_context_buffers(&cm, 136, 104, speed), 0);
    const CommonModeInfoParams *const mi_params = &cm.mi_params;

    WarpedMotionParams wm = {};
    wm.wmtype = TRANSLATION;
    // Constant translation: col=+16 (2 full-pels -> 16 1/8-pels), row=-24.
    wm.wmmat[0] = 16 << (WARPEDMODEL_PREC_BITS - 3);
    wm.wmmat[1] = -(24 << (WARPEDMODEL_PREC_BITS - 3));
    wm.wmmat[2] = 1 << WARPEDMODEL_PREC_BITS;
    wm.wmmat[5] = 1 << WARPEDMODEL_PREC_BITS;

    // Assign a 32x32 block overlapping the bottom-right frame boundary.
    const int mi_row = 24;
    const int mi_col = 32;
    auto expect_block_mv = [&](int16_t row, int16_t col) {
      for (int r = mi_row; r < mi_params->mi_rows; ++r) {
        for (int c = mi_col; c < mi_params->mi_cols; ++c) {
          const SUBMB_INFO &sub =
              mi_params->mi_alloc_sub[get_alloc_mi_idx(mi_params, r, c)];
          EXPECT_EQ(sub.mv[0].as_mv.row, row);
          EXPECT_EQ(sub.mv[0].as_mv.col, col);
          EXPECT_EQ(sub.mv[1].as_int, 0u);
        }
      }
    };

    assign_warpmv(&cm, BLOCK_32X32, &wm, mi_row, mi_col, /*ref=*/0);
    expect_block_mv(-24, 16);

    // Untouched slot at (0, 0) must remain zero.
    EXPECT_EQ(mi_params->mi_alloc_sub[0].mv[0].as_int, 0u);

    // reset_submv() must zero all entries inside the block cleanly.
    reset_submv(&cm, mi_row, mi_col, BLOCK_32X32);
    expect_block_mv(0, 0);

    av2_free_context_buffers(&cm);
  }
}

#if CONFIG_AV2_DECODER
// End-to-end realtime speed-switch test (speed 0 -> 8 -> 7 -> 8) verifying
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
      encoder->Control(AVME_SET_CPUUSED, 8);
      encoder->Control(AV2E_SET_AQ_MODE, 3);
      encoder->Control(AV2E_SET_ROW_MT, 1);
    } else if (video->frame() == 3) {
      encoder->Control(AVME_SET_CPUUSED, 7);
    } else if (video->frame() == 6) {
      encoder->Control(AVME_SET_CPUUSED, 8);
    }
  }

  int threads_;
};

TEST_P(MiAllocSpeedSwitchTest, RealtimeSpeedSwitch8To7To8) {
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
