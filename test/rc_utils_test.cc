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

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

extern "C" {
#include "av2/common/enums.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/ratectrl.h"
#include "av2/encoder/rc_utils.h"
#include "avm_mem/avm_mem.h"
}

namespace {

class RcUtilsCqDeficitTest : public ::testing::Test {
 protected:
  void SetUp() override {
    av2_rc_init_minq_luts();
    cpi_ = static_cast<AV2_COMP *>(avm_memalign(32, sizeof(*cpi_)));
    ASSERT_NE(cpi_, nullptr);
    memset(cpi_, 0, sizeof(*cpi_));

    AV2_COMMON *const cm = &cpi_->common;
    AV2EncoderConfig *const oxcf = &cpi_->oxcf;
    RATE_CONTROL *const rc = &cpi_->rc;

    cm->width = 640;
    cm->height = 360;
    cm->seq_params.bit_depth = AVM_BITS_8;
    cm->current_frame.frame_type = INTER_FRAME;

    oxcf->mode = GOOD;
    oxcf->pass = AVM_RC_LAST_PASS;
    oxcf->tool_cfg.bit_depth = AVM_BITS_8;
    oxcf->frm_dim_cfg.width = cm->width;
    oxcf->frm_dim_cfg.height = cm->height;
    oxcf->rc_cfg.mode = AVM_CQ;
    oxcf->rc_cfg.qp = 110;
    oxcf->rc_cfg.best_allowed_q = 0;
    oxcf->rc_cfg.worst_allowed_q = 255;
    oxcf->rc_cfg.target_bandwidth = 150000;
    oxcf->rc_cfg.starting_buffer_level_ms = 6000;
    oxcf->rc_cfg.optimal_buffer_level_ms = 6000;
    oxcf->rc_cfg.maximum_buffer_size_ms = 6000;

    cpi_->compressor_stage = ENCODE_STAGE;
    cpi_->lap_enabled = 0;
    cpi_->sf.hl_sf.recode_loop = ALLOW_RECODE;
    cpi_->sf.hl_sf.recode_tolerance = 25;

    cpi_->gf_group.size = 1;
    cpi_->gf_group.index = 0;
    cpi_->gf_group.update_type[0] = ARF_UPDATE;
    cpi_->gf_group.layer_depth[0] = 1;

    av2_rc_init(oxcf, rc);
    rc->best_quality = oxcf->rc_cfg.best_allowed_q;
    rc->worst_quality = oxcf->rc_cfg.worst_allowed_q;
    rc->avg_frame_bandwidth = 5000;
    rc->max_frame_bandwidth = 100000;

    // Configure an AVM_CQ deficit so eff_max_bw < this_frame_target:
    //   rem_cap_bits = 100000 + (-28000) = 72000
    //   future_bits  = 100000 - 20000    = 80000
    //   safe_cap     = 72000 - 60000     = 12000 (< this_frame_target = 20000)
    cpi_->twopass.bits_left = 100000;
    rc->this_frame_target = 20000;
    rc->vbr_bits_off_target = -28000;
  }

  void TearDown() override { avm_free(cpi_); }

  AV2_COMP *cpi_ = nullptr;
};

TEST_F(RcUtilsCqDeficitTest, EffectiveMaxFrameBandwidthTightensUnderDeficit) {
  EXPECT_EQ(av2_cq_effective_max_frame_bandwidth(cpi_), 12000);

  // Non-CQ modes must keep rc->max_frame_bandwidth unchanged.
  cpi_->oxcf.rc_cfg.mode = AVM_VBR;
  EXPECT_EQ(av2_cq_effective_max_frame_bandwidth(cpi_),
            cpi_->rc.max_frame_bandwidth);
}

TEST_F(RcUtilsCqDeficitTest, RecodeLoopTestEnforcesTighterEffMaxBw) {
  const int eff_max_bw = av2_cq_effective_max_frame_bandwidth(cpi_);
  ASSERT_EQ(eff_max_bw, 12000);
  // Raw frame-target bounds: eff_max_bw (12000) < low_limit (15000) <
  // this_frame_target (20000) < high_limit (25000).
  const int high_limit = 25000;
  const int low_limit = 15000;

  // Across [eff_max_bw, high_limit], recode must trigger even when
  // projected_frame_size <= high_limit and q == maxq < rc->worst_quality.
  for (int proj : { eff_max_bw, 16000, 20000, high_limit }) {
    cpi_->rc.projected_frame_size = proj;
    EXPECT_EQ(recode_loop_test(cpi_, high_limit, low_limit, /*q=*/150,
                               /*maxq=*/150, /*minq=*/0),
              1)
        << "projected_frame_size=" << proj;
  }

  // Just below eff_max_bw (>= 7/8 * eff_max_bw = 10500), the AVM_CQ undershoot
  // check must use eff_target rather than raw this_frame_target (20000).
  cpi_->rc.projected_frame_size = 11500;
  EXPECT_EQ(recode_loop_test(cpi_, /*high_limit=*/15000, /*low_limit=*/9000,
                             /*q=*/150, /*maxq=*/200, /*minq=*/0),
            0);
}

TEST_F(RcUtilsCqDeficitTest, RecodeLoopTestSuppressesUndershootAtWorstQ) {
  const int eff_max_bw = av2_cq_effective_max_frame_bandwidth(cpi_);
  ASSERT_EQ(eff_max_bw, 12000);
  const int high_limit = 25000;
  const int low_limit = 15000;

  // projected_frame_size >= eff_max_bw while simultaneously below low_limit and
  // below (7/8) * this_frame_target. At q == worst_quality, recode must NOT
  // enter undershoot branches and recode downward.
  cpi_->rc.projected_frame_size = 13000;
  EXPECT_EQ(recode_loop_test(cpi_, high_limit, low_limit,
                             /*q=*/cpi_->rc.worst_quality,
                             /*maxq=*/cpi_->rc.worst_quality, /*minq=*/0),
            0);
}

TEST_F(RcUtilsCqDeficitTest, RecodeLoopUpdateQRaisesQUnderDeficit) {
  const int eff_max_bw = av2_cq_effective_max_frame_bandwidth(cpi_);
  ASSERT_EQ(eff_max_bw, 12000);

  // eff_max_bw (12000) <= projected_frame_size (16000) <= this_frame_target
  // (20000): must enter the overshoot path and raise q / q_low rather than
  // lowering q / q_high.
  int loop = 0;
  int q = 120;
  int q_low = 80;
  int q_high = 200;
  const int top_index = 200;
  const int bottom_index = 80;
  int undershoot_seen = 0;
  int overshoot_seen = 0;
  int low_cr_seen = 0;

  cpi_->common.quant_params.base_qindex = q;
  cpi_->rc.projected_frame_size = 16000;

  recode_loop_update_q(cpi_, &loop, &q, &q_low, &q_high, top_index,
                       bottom_index, &undershoot_seen, &overshoot_seen,
                       &low_cr_seen, /*loop_count=*/0);

  EXPECT_EQ(loop, 1);
  EXPECT_EQ(overshoot_seen, 1);
  EXPECT_EQ(undershoot_seen, 0);
  EXPECT_EQ(q_low, 121);
  EXPECT_EQ(q_high, 200);
  EXPECT_GT(q, 120);

  // Calibrate projected_frame_size to the model's estimate at q=120 while
  // eff_max_bw < projected_frame_size < this_frame_target. Regulating against
  // raw this_frame_target would return q < 120, spin retries, and clamp to
  // q_low (121); regulating against eff_target (= eff_max_bw) must jump
  // strictly above q_low in a single step.
  const int est_bits = av2_estimate_bits_at_q(
      INTER_FRAME, /*q=*/120,
      av2_get_MBs(cpi_->common.width, cpi_->common.height),
      /*correction_factor=*/1.0, AVM_BITS_8, /*is_screen_content_type=*/0);
  ASSERT_GT(est_bits, 400);
  const int target_eff_max = (est_bits * 3) / 4;
  av2_rc_init(&cpi_->oxcf, &cpi_->rc);
  cpi_->rc.best_quality = 0;
  cpi_->rc.worst_quality = 255;
  cpi_->rc.avg_frame_bandwidth = target_eff_max / 4;
  cpi_->rc.max_frame_bandwidth = est_bits * 10;
  cpi_->rc.this_frame_target = (est_bits * 5) / 4;
  // Choose bits_left and deficit so safe_cap == target_eff_max:
  //   future_bits = 4 * est_bits, safe_cap = bits_left + deficit - 3 * est_bits
  cpi_->twopass.bits_left = cpi_->rc.this_frame_target + 4 * est_bits;
  cpi_->rc.vbr_bits_off_target =
      target_eff_max + 3 * est_bits - cpi_->twopass.bits_left;
  ASSERT_EQ(av2_cq_effective_max_frame_bandwidth(cpi_), target_eff_max);
  cpi_->rc.projected_frame_size = est_bits;

  loop = 0;
  q = 120;
  q_low = 80;
  q_high = 200;
  undershoot_seen = 0;
  overshoot_seen = 0;
  low_cr_seen = 0;
  cpi_->common.quant_params.base_qindex = q;

  recode_loop_update_q(cpi_, &loop, &q, &q_low, &q_high, top_index,
                       bottom_index, &undershoot_seen, &overshoot_seen,
                       &low_cr_seen, /*loop_count=*/0);

  EXPECT_EQ(loop, 1);
  EXPECT_EQ(overshoot_seen, 1);
  EXPECT_EQ(undershoot_seen, 0);
  EXPECT_EQ(q_low, 121);
  EXPECT_GT(q, q_low)
      << "Overshoot regulation should target eff_max_bw instead of inching +1";

  // Restore original deficit parameters for the remaining assertions.
  cpi_->rc.avg_frame_bandwidth = 5000;
  cpi_->rc.max_frame_bandwidth = 100000;
  cpi_->twopass.bits_left = 100000;
  cpi_->rc.this_frame_target = 20000;
  cpi_->rc.vbr_bits_off_target = -28000;
  ASSERT_EQ(av2_cq_effective_max_frame_bandwidth(cpi_), eff_max_bw);

  // When q == q_high < worst_quality under deficit overshoot, q_high must
  // expand toward worst_quality so the frame can still recode upward.
  loop = 0;
  q = 150;
  q_low = 80;
  q_high = 150;
  undershoot_seen = 0;
  overshoot_seen = 0;
  low_cr_seen = 0;
  cpi_->common.quant_params.base_qindex = q;
  cpi_->rc.projected_frame_size = 18000;

  recode_loop_update_q(cpi_, &loop, &q, &q_low, &q_high, /*top_index=*/150,
                       bottom_index, &undershoot_seen, &overshoot_seen,
                       &low_cr_seen, /*loop_count=*/0);

  EXPECT_EQ(loop, 1);
  EXPECT_EQ(overshoot_seen, 1);
  EXPECT_EQ(undershoot_seen, 0);
  EXPECT_GT(q_high, 150);
  EXPECT_GT(q, 150);

  // At q == worst_quality with projected_frame_size >= eff_max_bw, no recode
  // may be triggered in either direction.
  loop = 0;
  q = cpi_->rc.worst_quality;
  q_low = 80;
  q_high = cpi_->rc.worst_quality;
  undershoot_seen = 0;
  overshoot_seen = 0;
  low_cr_seen = 0;
  cpi_->common.quant_params.base_qindex = q;
  cpi_->rc.projected_frame_size = 13000;

  recode_loop_update_q(cpi_, &loop, &q, &q_low, &q_high,
                       /*top_index=*/cpi_->rc.worst_quality, bottom_index,
                       &undershoot_seen, &overshoot_seen, &low_cr_seen,
                       /*loop_count=*/0);

  EXPECT_EQ(loop, 0);
  EXPECT_EQ(q, cpi_->rc.worst_quality);
  EXPECT_EQ(overshoot_seen, 0);
  EXPECT_EQ(undershoot_seen, 0);
}

TEST_F(RcUtilsCqDeficitTest, RecodeLoopUpdateQOverlayRespectsEffMaxBw) {
  cpi_->rc.is_src_frame_alt_ref = 1;

  // Below eff_max_bw: overlay skips recode immediately.
  int loop = 1;
  int q = 120;
  int q_low = 80;
  int q_high = 200;
  int undershoot_seen = 0;
  int overshoot_seen = 0;
  int low_cr_seen = 0;
  cpi_->common.quant_params.base_qindex = q;
  cpi_->rc.projected_frame_size = 11000;

  recode_loop_update_q(cpi_, &loop, &q, &q_low, &q_high, /*top_index=*/200,
                       /*bottom_index=*/80, &undershoot_seen, &overshoot_seen,
                       &low_cr_seen, /*loop_count=*/0);

  EXPECT_EQ(loop, 0);
  EXPECT_EQ(q, 120);

  // At or above eff_max_bw: overlay must still recode upward.
  cpi_->rc.projected_frame_size = 16000;
  recode_loop_update_q(cpi_, &loop, &q, &q_low, &q_high, /*top_index=*/200,
                       /*bottom_index=*/80, &undershoot_seen, &overshoot_seen,
                       &low_cr_seen, /*loop_count=*/0);

  EXPECT_EQ(loop, 1);
  EXPECT_EQ(overshoot_seen, 1);
  EXPECT_EQ(undershoot_seen, 0);
  EXPECT_GT(q, 120);
}

#ifndef STRICT_RC
using RcKeyframeQDeltaTest = RcUtilsCqDeficitTest;

TEST_F(RcKeyframeQDeltaTest, TwoPassCbrKeyframeUsesPriorRateFactor) {
  constexpr int kWidth = 352;
  constexpr int kHeight = 288;
  constexpr int kMinQ = 8;
  constexpr int kMaxQ = 164;

  AV2_COMMON *const cm = &cpi_->common;
  AV2EncoderConfig *const oxcf = &cpi_->oxcf;
  RATE_CONTROL *const rc = &cpi_->rc;

  cm->width = kWidth;
  cm->height = kHeight;
  cm->current_frame.frame_type = KEY_FRAME;
  cm->immediate_output_picture = 1;

  oxcf->frm_dim_cfg.width = kWidth;
  oxcf->frm_dim_cfg.height = kHeight;
  oxcf->rc_cfg.best_allowed_q = kMinQ;
  oxcf->rc_cfg.worst_allowed_q = kMaxQ;
  oxcf->rc_cfg.qp = kMaxQ;

  cpi_->gf_group.layer_depth[0] = 0;
  cpi_->twopass.bits_left = 100000;
  cpi_->twopass.extend_minq = 0;
  cpi_->twopass.extend_maxq = 0;

  rc->best_quality = kMinQ;
  rc->worst_quality = kMaxQ;
  rc->active_worst_quality = kMaxQ;
  rc->kf_boost = 2400;
  rc->frames_to_key = 5;
  rc->this_frame_target = 3999;
  rc->vbr_bits_off_target = 0;

  const int expected_cbr_top =
      kMaxQ + av2_compute_qdelta_by_rate(rc, KEY_FRAME, kMaxQ, 2.00,
                                         /*is_screen_content_type=*/0,
                                         AVM_BITS_8);
  const int expected_vbr_top =
      kMaxQ + av2_compute_qdelta_by_rate(rc, KEY_FRAME, kMaxQ, 2.50,
                                         /*is_screen_content_type=*/0,
                                         AVM_BITS_8);
  ASSERT_GT(expected_cbr_top, expected_vbr_top);

  for (FRAME_UPDATE_TYPE update_type : { KF_UPDATE, KFFLT_UPDATE }) {
    cpi_->gf_group.update_type[0] = update_type;
    for (enum avm_rc_mode mode : { AVM_CBR, AVM_VBR, AVM_CQ }) {
      oxcf->rc_cfg.mode = mode;
      int bottom_index = 0;
      int top_index = 0;
      av2_rc_pick_q_and_bounds(cpi_, rc, kWidth, kHeight, /*gf_index=*/0,
                               &bottom_index, &top_index);
      ASSERT_LT(bottom_index, expected_vbr_top)
          << "update_type=" << update_type << " mode=" << mode;
      const int expected_top =
          (mode == AVM_CBR) ? expected_cbr_top : expected_vbr_top;
      EXPECT_EQ(top_index, expected_top)
          << "update_type=" << update_type << " mode=" << mode;
    }
  }

  // Layer-1 forward keyframes use 2.00 across CBR/VBR/CQ.
  cm->immediate_output_picture = 0;
  cpi_->no_show_fwd_kf = 1;
  cpi_->gf_group.update_type[0] = ARF_UPDATE;
  cpi_->gf_group.layer_depth[0] = 1;
  rc->last_boosted_qindex = 140;
  const int expected_fwd_kf_top =
      kMaxQ + av2_compute_qdelta_by_rate(rc, INTER_FRAME, kMaxQ, 2.00,
                                         /*is_screen_content_type=*/0,
                                         AVM_BITS_8);
  for (enum avm_rc_mode mode : { AVM_CBR, AVM_VBR, AVM_CQ }) {
    oxcf->rc_cfg.mode = mode;
    int bottom_index = 0;
    int top_index = 0;
    av2_rc_pick_q_and_bounds(cpi_, rc, kWidth, kHeight, /*gf_index=*/0,
                             &bottom_index, &top_index);
    ASSERT_LT(bottom_index, expected_fwd_kf_top) << "fwd_kf mode=" << mode;
    EXPECT_EQ(top_index, expected_fwd_kf_top) << "fwd_kf mode=" << mode;
  }
}
#endif  // !STRICT_RC

}  // namespace
