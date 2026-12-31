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

#include <limits.h>
#include <math.h>

#include "av2/common/reconintra.h"

#include "av2/encoder/encodeframe_utils.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/encoder_utils.h"
#include "av2/encoder/speed_features.h"
#include "av2/encoder/rdopt.h"

#include "avm_dsp/avm_dsp_common.h"

#define MAX_MESH_SPEED 6  // Max speed setting for mesh motion method
// Max speed setting for tx domain evaluation
static MESH_PATTERN
    good_quality_mesh_patterns[MAX_MESH_SPEED + 1][MAX_MESH_STEP] = {
      { { 64, 8 }, { 28, 4 }, { 15, 1 }, { 7, 1 } },
      { { 64, 8 }, { 28, 4 }, { 15, 1 }, { 7, 1 } },
      { { 64, 8 }, { 28, 4 }, { 15, 1 }, { 7, 1 } },
      { { 64, 8 }, { 28, 4 }, { 15, 1 }, { 7, 1 } },
      { { 64, 16 }, { 24, 8 }, { 12, 4 }, { 7, 1 } },
      { { 64, 16 }, { 24, 8 }, { 12, 4 }, { 7, 1 } },
      { { 64, 16 }, { 24, 8 }, { 12, 4 }, { 7, 1 } },
    };

// TODO(huisu@google.com): These settings are pretty relaxed, tune them for
// each speed setting
static MESH_PATTERN intrabc_mesh_patterns[MAX_MESH_SPEED + 1][MAX_MESH_STEP] = {
  { { 256, 1 }, { 256, 1 }, { 0, 0 }, { 0, 0 } },
  { { 256, 1 }, { 256, 1 }, { 0, 0 }, { 0, 0 } },
  { { 256, 1 }, { 256, 1 }, { 0, 0 }, { 0, 0 } },
  { { 256, 1 }, { 256, 1 }, { 0, 0 }, { 0, 0 } },
  { { 64, 1 }, { 64, 1 }, { 0, 0 }, { 0, 0 } },
  { { 64, 4 }, { 16, 1 }, { 0, 0 }, { 0, 0 } },
  { { 64, 4 }, { 16, 1 }, { 0, 0 }, { 0, 0 } },
};

// Threshold values to be used for pruning the txfm_domain_distortion
// based on block MSE
// Index 0: Default mode evaluation, Winner mode processing is not
// applicable (Eg : IntraBc). Index 1: Mode evaluation.
// Index 2: Winner mode evaluation. Index 1 and 2 are applicable when
// enable_winner_mode_for_use_tx_domain_dist speed feature is ON
// TODO(any): Experiment the threshold logic based on variance metric
static unsigned int tx_domain_dist_thresholds[3][MODE_EVAL_TYPES] = {
  { UINT_MAX, UINT_MAX, UINT_MAX }, { 22026, 22026, 22026 }, { 0, 0, 0 }
};

// Transform domain distortion type to be used for default, mode and winner mode
// evaluation Index 0: Default mode evaluation, Winner mode processing is not
// applicable (Eg : IntraBc). Index 1: Mode evaluation. Index 2: Winner mode
// evaluation. Index 1 and 2 are applicable when
// enable_winner_mode_for_use_tx_domain_dist speed feature is ON
static unsigned int tx_domain_dist_types[3][MODE_EVAL_TYPES] = { { 0, 2, 0 },
                                                                 { 1, 2, 0 },
                                                                 { 2, 2, 0 } };

// Threshold values to be used for disabling coeff RD-optimization
// based on block MSE / qstep^2.
// There are 6 levels with increasing speed, mapping to indices 0..5.
static const unsigned int coeff_opt_dist_thresholds[6] = {
  UINT_MAX, 3200, 1728, 864, 432, 216
};

// Threshold values to be used for disabling coeff RD-optimization
// based on SATD. There are 3 levels mapping to indices 0..2.
static const unsigned int coeff_opt_satd_thresholds[3] = { UINT_MAX, 97, 25 };

// Predict transform skip levels to be used for default, mode and winner mode
// evaluation. Index 0: Default mode evaluation, Winner mode processing is not
// applicable. Index 1: Mode evaluation, Index 2: Winner mode evaluation
// Values indicate the aggressiveness of skip flag prediction.
// 0 : no early skip prediction
// 1 : conservative early skip prediction using DCT_DCT
// 2 : early skip prediction based on SSE
static unsigned int predict_skip_levels[3][MODE_EVAL_TYPES] = { { 0, 0, 0 },
                                                                { 1, 1, 1 },
                                                                { 1, 2, 1 } };

// Predict DC block levels to be used for default, mode and winner mode
// evaluation. Index 0: Default mode evaluation, Winner mode processing is not
// applicable. Index 1: Mode evaluation, Index 2: Winner mode evaluation
// Values indicate the aggressiveness of skip flag prediction.
// 0 : no early DC block prediction
// 1 : Early DC block prediction based on error variance
// 2 : Same as 1, but disable skip prediction
static unsigned int predict_dc_levels[4][MODE_EVAL_TYPES] = {
  { 0, 0, 0 }, { 1, 1, 0 }, { 1, 1, 1 }, { 2, 2, 0 }
};

// Pyramid level from which the dry pass skips the warp inter modes.
#define DRY_PASS_SKIP_WARP_MIN_PYR_LEVEL 3

// Intra only frames, golden frames (except alt ref overlays) and
// alt ref frames tend to be coded at a higher than ambient quality
static int frame_is_boosted(const AV2_COMP *cpi) {
  return frame_is_kf_gf_arf(cpi);
}

// Speed 5 caps sub-mode pruning at level 1 to limit coding loss while
// retaining stage-2 checks; Speed 6 < 2160p keeps level 0 (off).
static int prune_warp_delta_modes_level(int speed, int is_4k_or_larger) {
  static const uint8_t kLevels[2][8] = {
    { 0, 1, 1, 2, 3, 1, 0, 4 },  // < 2160p
    { 0, 1, 1, 2, 3, 1, 3, 3 },  // >= 2160p
  };
  return kLevels[is_4k_or_larger != 0][clamp(speed, 0, 7)];
}

// Returns the frame's effective short side for speed-feature tiering. On
// anisotropically downscaled RESIZE_DYNAMIC frames (dh != dv), uses the
// area-equivalent short side orig_min / sqrt((dh * dv) / 64) capped by the
// coded short side so long-side-downscaled frames (e.g. 1396x1080) use the
// same speed-feature tier as equal-area short-side or isotropic frames.
static AVM_INLINE int get_sf_min_side(const AV2_COMP *cpi) {
  const AV2_COMMON *const cm = &cpi->common;
  const int raw_min = AVMMIN(cm->width, cm->height);
  if (is_dynamic_resize_mode(cpi->oxcf.resize_cfg.resize_mode) &&
      cpi->resize_scale_denom != cpi->resize_scale_denom_v &&
      (cm->width < cpi->oxcf.frm_dim_cfg.width ||
       cm->height < cpi->oxcf.frm_dim_cfg.height)) {
    const int orig_min =
        AVMMIN(cpi->oxcf.frm_dim_cfg.width, cpi->oxcf.frm_dim_cfg.height);
    const double area_ratio =
        ((double)cpi->resize_scale_denom * (double)cpi->resize_scale_denom_v) /
        (double)(SCALE_NUMERATOR * SCALE_NUMERATOR);
    if (area_ratio > 1.0) {
      const int eff_min = (int)rint((double)orig_min / sqrt(area_ratio));
      return AVMMIN(raw_min, eff_min);
    }
  }
  return raw_min;
}

// Speed 1 keeps the speed-0 search of some speed features at 1080p and above,
// and below 1080p on the frames that other frames predict from: intra-only and
// boosted frames, and inter frames below the top pyramid level. Below 1080p,
// most of the quality comes back from those frames alone at much less time; at
// 1080p it does not (on a 1080p test, -0.15% BD-rate on those frames against
// -0.68% on every frame). Uses the frame size, so call it only once the frame
// size is set: not from the framesize-independent pass, which runs before it.
static int speed1_keeps_speed0_search(const AV2_COMP *cpi, int speed) {
  const AV2_COMMON *const cm = &cpi->common;
  return speed == 1 &&
         (get_sf_min_side(cpi) >= 1080 || frame_is_intra_only(cm) ||
          frame_is_boosted(cpi) || cm->current_frame.pyramid_level < 4);
}

static void set_good_speed_feature_framesize_dependent(
    const AV2_COMP *const cpi, SPEED_FEATURES *const sf, int speed) {
  const AV2_COMMON *const cm = &cpi->common;
  const int eff_min = get_sf_min_side(cpi);
  const int is_270p_or_lesser = eff_min <= 270;
  const int is_480p_or_larger = eff_min >= 480;
  const int is_720p_or_larger = eff_min >= 720;
  const int is_1080p_or_larger = eff_min >= 1080;
  const int is_4k_or_larger = eff_min >= 2160;
  if (cm->seq_params.enable_flex_mvres) {
    if (is_4k_or_larger ||
        (is_1080p_or_larger && cpi->is_screen_content_type)) {
      sf->hl_sf.high_precision_mv_usage = QTR_ONLY;
    }

    if (!is_1080p_or_larger) {
      sf->flexmv_sf.do_not_search_8_pel_precision = 1;
    }
    if (!is_480p_or_larger) sf->flexmv_sf.do_not_search_4_pel_precision = 1;
  }

  // Learned budget for the inter mode candidates (inter_cand_gate.h), per
  // speed. Enabled only for >= 1080p non-screen content: below 1080p and on
  // screen content (B2) it loses coding efficiency for little saved time.
  // Speeds 1 to 3 use level 1 (never skips single-reference NEWMV and uses a
  // conservative WARP threshold) to protect coding efficiency on A2 and B1 and
  // avoid breaking downstream compound/warp NEWMV reuse. Off at speed 5 and at
  // 4K speeds 3-4 where the time/quality ratio is below the speed bar.
  static const int inter_cand_gate_level[2][8] = {
    { 0, 1, 1, 1, 2, 0, 2, 2 },  // 1080p to below 4K.
    { 0, 1, 1, 0, 0, 0, 2, 2 },  // 4K and larger.
  };
  sf->inter_sf.inter_cand_gate_level =
      (cpi->oxcf.mode == GOOD && speed >= 8 && is_720p_or_larger &&
       !av2_is_strong_scc(cpi))
          ? (frame_is_boosted(cpi) ? 4 : 5)
          : ((is_1080p_or_larger && !cpi->is_screen_content_type)
                 ? inter_cand_gate_level[is_4k_or_larger][AVMMIN(speed, 7)]
                 : 0);

  if (is_480p_or_larger) {
    if (is_720p_or_larger)
      sf->part_sf.auto_max_partition_based_on_simple_motion = ADAPT_PRED;
    else
      sf->part_sf.auto_max_partition_based_on_simple_motion = RELAXED_PRED;
  } else {
    sf->part_sf.auto_max_partition_based_on_simple_motion = DIRECT_PRED;
  }

  // 8x8 partition floor at 4k, and at 1080p from speed 2 on non-screen content;
  // 4x4 otherwise (see av2_enc_partition_floor()). Use eff_min on resized
  // anisotropic frames, clamped to the allocated mode-info grid granularity.
  BLOCK_SIZE floor_bs = av2_enc_partition_floor(
      speed, eff_min, eff_min, av2_is_strong_scc(cpi), /*is_realtime=*/false);
  if (floor_bs < cm->mi_params.mi_alloc_bsize) {
    floor_bs = cm->mi_params.mi_alloc_bsize;
  }
  sf->part_sf.default_min_partition_size = floor_bs;

  // TODO(huisu@google.com): train models for 720P and above.
  if (!is_720p_or_larger) {
    sf->part_sf.ml_early_term_after_part_split_level = 1;
  }

  if (is_720p_or_larger) {
    // TODO(chiyotsai@google.com): make this speed feature adaptive based on
    // current block's vertical texture instead of hardcoded with resolution
    sf->mv_sf.use_downsampled_sad = 1;
  }

  if (speed >= 1) {
    if (!is_4k_or_larger) {
      sf->mv_sf.prune_mesh_search = 1;
    }
    if (!is_270p_or_lesser && !cpi->is_screen_content_type) {
      sf->part_sf.disable_uneven_4way_partitions = true;
    }
    if (is_1080p_or_larger && !is_4k_or_larger) {
      sf->part_sf.intra_two_pass_max_qindex = 75;
    } else if (is_720p_or_larger && !is_1080p_or_larger) {
      sf->part_sf.intra_two_pass_max_qindex = 150;
    } else if (is_480p_or_larger && !is_720p_or_larger) {
      sf->part_sf.intra_two_pass_max_qindex = 255;
    } else {
      sf->part_sf.intra_two_pass_max_qindex = 95;
    }
  }

  // Speed 1 keeps the speed-0 value; the pruning starts at speed 2.
  if (speed >= 2) {
    sf->inter_sf.prune_ref_mv_idx_search = 1;
  }

  if (speed >= 3) {
    if (!is_720p_or_larger) {
    }
    sf->part_sf.ml_early_term_after_part_split_level = 2;
    if (is_4k_or_larger) {
      sf->part_sf.intra_two_pass_max_qindex = 95;
    } else if ((is_720p_or_larger && !is_1080p_or_larger) ||
               is_270p_or_lesser) {
      sf->part_sf.intra_two_pass_max_qindex = 125;
    } else {
      sf->part_sf.intra_two_pass_max_qindex = 75;
    }
  }

  if (speed >= 4) {
    sf->part_sf.ml_early_term_after_part_split_level = 0;

    if (is_720p_or_larger) {
      sf->part_sf.partition_search_breakout_dist_thr = (1 << 25);
      sf->part_sf.partition_search_breakout_rate_thr = 200;
    } else {
      sf->part_sf.partition_search_breakout_dist_thr = (1 << 23);
      sf->part_sf.partition_search_breakout_rate_thr = 120;
    }

    if (is_1080p_or_larger) {
      sf->tx_sf.tx_type_search.prune_tx_type_using_stats = 1;
    }

    if (is_4k_or_larger) {
      sf->part_sf.intra_two_pass_max_qindex = 95;
    } else if (is_720p_or_larger && !is_1080p_or_larger) {
      sf->part_sf.intra_two_pass_max_qindex = 150;
    } else if (is_480p_or_larger && !is_720p_or_larger) {
      sf->part_sf.intra_two_pass_max_qindex = 255;
    } else if (is_270p_or_lesser) {
      sf->part_sf.intra_two_pass_max_qindex = 125;
    } else {
      sf->part_sf.intra_two_pass_max_qindex = 75;
    }
  }

  if (speed >= 5) {
    if (is_480p_or_larger) {
      sf->tx_sf.tx_type_search.prune_tx_type_using_stats = 1;
    }
    if (is_720p_or_larger) {
      sf->part_sf.partition_search_breakout_dist_thr = (1 << 26);
    } else {
      sf->part_sf.partition_search_breakout_dist_thr = (1 << 24);
    }

    // On small resolutions (<=360p), keep the smallest RU size available at
    // deep pyramid levels by disabling drop_low.
    if (AVMMIN(cm->width, cm->height) <= 360) {
      sf->lpf_sf.reduce_lr_unit_size_by_pyr_drop_low = 0;
    }

    sf->part_sf.intra_two_pass_max_qindex = is_4k_or_larger ? 95 : 255;
  }

  if (speed >= 6) {
    if (is_720p_or_larger) {
      sf->inter_sf.prune_warped_prob_thresh = 16;
    } else if (is_480p_or_larger) {
      sf->inter_sf.prune_warped_prob_thresh = 8;
    }
    if (is_4k_or_larger) {
      sf->part_sf.prune_by_struct_orient = 1;
      sf->part_sf.dry_pass_simple_motion_search_split = 1;
    }
    sf->part_sf.intra_two_pass_max_qindex = is_4k_or_larger ? 95 : 255;
    // Keep non-skip modes on 32xN/Nx32 blocks below 4K at speeds 6 and above.
    sf->part_sf.wet_pass_keep_skip_none_min_side = is_4k_or_larger ? 128 : 64;
  }

  if (speed >= 7) {
    if (is_720p_or_larger) {
      sf->part_sf.auto_max_partition_based_on_simple_motion = NOT_IN_USE;
    } else if (is_480p_or_larger) {
      sf->part_sf.auto_max_partition_based_on_simple_motion = DIRECT_PRED;
    }

    if (is_720p_or_larger) {
      sf->inter_sf.prune_ref_mv_idx_search = 2;
    }

    sf->part_sf.intra_two_pass_max_qindex =
        (is_270p_or_lesser || is_4k_or_larger) ? 95 : 255;
    if (is_720p_or_larger && !is_1080p_or_larger &&
        !(cpi->oxcf.mode == GOOD && !cpi->oxcf.enable_low_complexity_decode &&
          speed >= 8) &&
        (frame_is_boosted(cpi) || cm->current_frame.pyramid_level <= 2)) {
      sf->tx_sf.tx_type_search.prune_tx_type_using_stats = 0;
    }
  }
  if (cpi->oxcf.mode == GOOD && speed >= 8 && is_720p_or_larger) {
    if (!av2_is_strong_scc(cpi)) {
      const BLOCK_SIZE max_part_bsize =
          dim_to_size(cpi->oxcf.part_cfg.max_partition_size);
      sf->part_sf.default_min_partition_size =
          AVMMAX(sf->part_sf.default_min_partition_size,
                 AVMMIN(BLOCK_8X8, max_part_bsize));
      sf->part_sf.dry_pass_simple_motion_search_split = 1;
      sf->part_sf.prune_by_struct_orient =
          (is_1080p_or_larger && !frame_is_boosted(cpi)) ? 2 : 1;
      sf->part_sf.wet_pass_keep_skip_none_min_side = is_4k_or_larger ? 128 : 8;
    }
  }
  // Restrict WARP_DELTA sub-mode pruning to >= 1080p non-screen content:
  // below 1080p (especially A4/A5) and on screen content (B2), pruning
  // WARPMV+MVD and fine-precision WARP_NEWMV costs large BD-rate loss for
  // negligible speedup.
  sf->inter_sf.prune_warp_delta_modes =
      ((cpi->oxcf.mode == GOOD && speed >= 8 && is_720p_or_larger &&
        !av2_is_strong_scc(cpi)) ||
       (is_1080p_or_larger && !cpi->is_screen_content_type))
          ? prune_warp_delta_modes_level(speed, is_4k_or_larger)
          : 0;
  // Speeds 1-8 override this in av2_set_speed_features_qindex_dependent().
  sf->part_sf.use_square_partition_only_threshold = BLOCK_LARGEST;

  // The speed-0 tx partition search on the frames where speed 1 keeps it. Set
  // here rather than in the framesize-independent pass because the decision
  // depends on the frame size. With rough mode off, winner-mode processing
  // never runs (is_winner_mode_processing_enabled()), so the multi-winner
  // stats would only be collected and discarded. The two settings that were
  // introduced to go with rough mode also return to their speed-0 values.
  if (speed1_keeps_speed0_search(cpi, speed)) {
    sf->tx_sf.adaptive_tx_partition_type_search_idx = 1;
    sf->tx_sf.prune_tx_part_stationarity = false;
    sf->winner_mode_sf.disable_multiway_tx_part_in_rough_mode = 0;
    sf->winner_mode_sf.multi_winner_mode_type = MULTI_WINNER_MODE_OFF;
    sf->inter_sf.prune_warpmv_prob_thresh = 32;
    sf->rd_sf.perform_coeff_opt = 1;
  }
}

static void set_good_speed_features_lowdelay_framesize_independent(
    AV2_COMP *const cpi, SPEED_FEATURES *const sf, int speed) {
  // TODO: implement low-delay speed features
  (void)cpi;

  // These two-pass speedups do not pay off in low delay.
  sf->part_sf.wet_pass_reuse_dry_refs_on_skip = 0;
  sf->part_sf.dry_pass_lite_below_trust = 0;

  // speed 6
  if (speed >= 6) {
    sf->inter_sf.enable_skip_mode_wet_pass_ld = true;
  }

  // speed 7
  if (speed >= 7) {
    sf->inter_sf.enable_skip_mode_wet_pass_ld = true;
    sf->inter_sf.disable_bawp = 1;
    sf->tx_sf.enable_trellis_deadzone_boost = true;
    sf->rd_sf.enable_tcq_coeff_opt_threshold = true;
    // Above pyramid level 1, on a frame that the screen content detector
    // flags, do not search the loop filters when almost the whole frame is
    // coded without a residual: there is very little for them to improve.
    const int skip_lf_on_scc =
        av2_is_strong_scc(cpi) && cpi->common.current_frame.pyramid_level >= 2;
    sf->lpf_sf.skip_cdef_min_skip_area_pct = skip_lf_on_scc ? 99 : 0;
    sf->lpf_sf.skip_ccso_lr_min_skip_area_pct = skip_lf_on_scc ? 99 : 0;
    // No TIP (kept for screen content and below 720p). The flag goes into
    // the sequence header, so the configured frame dimensions are used
    // here and not the coded size of the current frame.
    const int min_side =
        AVMMIN(cpi->oxcf.frm_dim_cfg.width, cpi->oxcf.frm_dim_cfg.height);
    sf->inter_sf.disable_tip =
        min_side >= 720 && cpi->oxcf.tune_cfg.content != AVM_CONTENT_SCREEN &&
        !av2_is_strong_scc(cpi);
  }
}

static void set_good_speed_features_framesize_independent(
    AV2_COMP *const cpi, SPEED_FEATURES *const sf, int speed) {
  const AV2_COMMON *const cm = &cpi->common;
  const int is_480p_or_larger = AVMMIN(cm->width, cm->height) >= 480;
  const int is_720p_or_larger = AVMMIN(cm->width, cm->height) >= 720;
  const int is_1080p_or_larger = AVMMIN(cm->width, cm->height) >= 1080;
  const int is_4k_or_larger = AVMMIN(cm->width, cm->height) >= 2160;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int boosted = frame_is_boosted(cpi);
  const int is_boosted_arf2_bwd_type =
      boosted || gf_group->update_type[gf_group->index] == INTNL_ARF_UPDATE;
  // is_scc_strong (strict detector / screen tune) is a subset of is_scc_any
  // (weak or strong screen content) and gates more expensive exemptions.
  const bool is_scc_any = cpi->is_screen_content_type != SCC_FRAME_NONE;
  const bool is_scc_strong = av2_is_strong_scc(cpi);

  sf->hl_sf.high_precision_mv_usage = LAST_MV_DATA;

  // Wherever the fast two-pass partition search runs: speed >= 4, and speed 3
  // at 4K and up.
  if (speed >= 4 || (speed == 3 && is_4k_or_larger)) {
    sf->part_sf.dry_pass_lite_below_trust = 2;
  }

  if (cm->seq_params.enable_flex_mvres) {
    sf->flexmv_sf.terminate_early_4_pel_precision = 1;
    sf->flexmv_sf.skip_similar_ref_mv = 1;
    sf->flexmv_sf.skip_repeated_newmv_low_prec = 1;
    sf->flexmv_sf.fast_mv_refinement = 1;
    sf->flexmv_sf.fast_motion_search_low_precision = 1;
  }

  sf->inter_sf.early_terminate_jmvd_scale_factor = 1;

  // Speed 0 for all speed features that give neutral coding performance change.
  sf->gm_sf.max_ref_frames = 2;
  sf->gm_sf.prune_ref_frame_for_gm_search = boosted ? 0 : 1;
  sf->gm_sf.disable_gm_search_based_on_stats = 1;

  sf->inter_sf.disable_wedge_search_var_thresh = 0;
  // TODO(debargha): Test, tweak and turn on either 1 or 2

  sf->inter_sf.inter_mode_rd_model_estimation = 0;

  sf->inter_sf.model_based_post_interp_filter_breakout = 1;
  sf->inter_sf.prune_mode_search_simple_translation = 1;
  sf->inter_sf.prune_motion_mode_level = 1;
  sf->inter_sf.prune_ref_frames = 0;
  sf->inter_sf.prune_wedge_pred_diff_based = 1;
  sf->inter_sf.fast_wedge_sign_estimate = 1;
  sf->inter_sf.selective_ref_frame = 1;
  sf->inter_sf.skip_mode_eval_based_on_rate_cost = 1;
  sf->inter_sf.skip_eval_intrabc_in_inter_frame =
      is_scc_any                            ? 0
      : cm->current_frame.pyramid_level < 3 ? 0
                                            : 1;

  sf->intra_sf.intra_pruning_with_hog = 1;
  sf->intra_sf.intra_pruning_with_hog_thresh = -1.2f;
  sf->intra_sf.reuse_uv_mode_rd_info = true;

  sf->tx_sf.adaptive_tx_type_search_idx = 1;
  sf->tx_sf.adaptive_tx_partition_type_search_idx = 1;
  sf->tx_sf.model_based_prune_tx_search_level = 1;
  sf->tx_sf.prune_tx_rd_eval_sec_tx_sse = true;
  sf->tx_sf.tx_type_search.use_reduced_intra_txset = 1;
  sf->tx_sf.enable_tcq_deadzone_boost = false;
  sf->tx_sf.adaptive_tcq_threshold_qidx = 185;

  if (cpi->twopass.fr_content_type == FC_HIGHMOTION || is_scc_any) {
    sf->mv_sf.exhaustive_searches_thresh = (1 << 20);
  } else {
    sf->mv_sf.exhaustive_searches_thresh = (1 << 25);
  }
  sf->mv_sf.fast_motion_estimation_on_block_256 = 1;

  sf->rd_sf.perform_coeff_opt = 1;

  if (cpi->oxcf.mode == GOOD && speed == 0) {
    sf->lpf_sf.wienerns_fast_frame_filter_opt = 1;
    sf->lpf_sf.wienerns_switchable_opt = 1;
  }

  if (speed >= 1) {
    sf->hl_sf.early_term_tip_direct_output_search = true;
    sf->hl_sf.tip_direct_output_rank_band_period = 8;

    sf->lpf_sf.wienerns_refine_iters = 0;
    sf->lpf_sf.wienerns_fast_frame_filter_opt = 1;
    // Trim the RU-size candidate set by pyramid level (policy in pickrst.c).
    // drop_low is disabled later for small resolutions.
    sf->lpf_sf.reduce_lr_unit_size_by_pyr = 1;
    sf->lpf_sf.reduce_lr_unit_size_by_pyr_drop_low = 1;

    sf->flexmv_sf.prune_non_one_pel_mv_using_best_mv_prec = 1;
    sf->inter_sf.selective_ref_frame = 2;
    sf->inter_sf.prune_compound_using_single_ref = 1;
    sf->inter_sf.skip_amvd_new_near_near_new_modes = 1;
    // TODO (Yeqing Wu): need to be tuned for speed >= 3.
    sf->inter_sf.skip_compound_prune_top_refs_num_ref0 = 1;
    sf->inter_sf.skip_compound_prune_top_refs_num_ref1 = 2;
    sf->inter_sf.reduce_comp_refs = 2;
    sf->inter_sf.prune_refinemv_by_ref_idx = 1;
    sf->inter_sf.prune_interintra_by_ref_idx = 1;
    sf->intra_sf.intra_pruning_with_mlp = 1;
    if (cpi->oxcf.mode == GOOD) sf->intra_sf.skip_intra_in_interframe = 2;
    sf->intra_sf.intra_mode_prune_top = 4;
    sf->inter_sf.prune_comp_mode_eval_using_est_rd = true;
    sf->inter_sf.prune_warp_newmv_ref_mv_idx = true;
    sf->inter_sf.limit_max_ref_mv_idx_lvl = boosted ? 0 : 1;
    sf->inter_sf.ref_mv_idx_mask_use_best_rd = true;

    sf->intra_sf.include_dip_for_top_n_model_rd_pruning = true;
    sf->intra_sf.reuse_intra_mode_cache_on_revisit = true;

    sf->tx_sf.adaptive_tx_type_search_idx = 4;
    sf->tx_sf.skip_pixel_dist_calc_using_tx_dist = true;
    sf->tx_sf.adaptive_tx_partition_type_search_idx = 4;

    sf->tx_sf.prune_intra_ist_stx_by_zero_eob = true;

    // Levels of disable_multiway_tx_part_in_rough_mode:
    // - Speeds 1-5: level 3 on frames at pyramid level >= 3, level 2 on the
    //   other frames. set_good_speed_feature_framesize_dependent() sets level
    //   0 on the frames where speed 1 keeps the speed-0 search.
    // - Speed >= 6: level 1. Multi-winner mode is off for inter frames, so
    //   deferred intra splits are rarely searched, and other speed features
    //   already leave little intra tx partition search time to save.
    // - Screen content: level 0.
    // av2_set_speed_features_qindex_dependent() then adjusts 2160p frames:
    // - Level 1 on boosted frames (levels 2 and 3 only).
    // - Level 0 when base_qindex >= qindex_thresh3.
    int rough_mode_tx_part_level = 1;
    if (speed <= 5) {
      rough_mode_tx_part_level = cm->current_frame.pyramid_level >= 3 ? 3 : 2;
    }
    sf->winner_mode_sf.disable_multiway_tx_part_in_rough_mode =
        is_scc_any ? 0 : rough_mode_tx_part_level;
    if (!frame_is_intra_only(cm) && !is_scc_any) {
      sf->winner_mode_sf.multi_winner_mode_type = MULTI_WINNER_MODE_DEFAULT;

      sf->tx_sf.tx_type_search.winner_mode_tx_type_pruning = 0;

      sf->inter_sf.prune_warpmv_prob_thresh = 0;
      sf->rd_sf.perform_coeff_opt = 0;
    }

    if (!is_scc_any && cpi->twopass.fr_content_type == FC_HIGHMOTION) {
      sf->mv_sf.exhaustive_searches_thresh = (1 << 26);
    }
    // Skip the second-best full-pel candidate's subpel refinement in the
    // single-ref NEWMV search.
    sf->mv_sf.skip_second_best_subpel = 1;

    // Predictive single-ref NEWMV reuse across the DRL.
    sf->mv_sf.predict_repeated_newmv = 1;
    sf->inter_sf.enable_interintra_in_winner_mode = 1;

    // Cap the DRL depth for a fresh single-ref NEWMV search; reuse the
    // nearest searched result beyond the cap.
    sf->mv_sf.newmv_drl_search_limit = 2;
    sf->inter_sf.prune_amvd_newmv = 1;

    sf->tx_sf.tx_type_search.skip_tx_search = 1;
    sf->tx_sf.tx_type_search.eob_adapt_skip_tx_search = true;
    sf->tx_sf.tx_type_search.skip_tx_search_max_eob = 256;

    sf->tx_sf.enable_tcq_deadzone_boost = true;
    sf->tx_sf.adaptive_tcq_threshold_qidx = 185;
    sf->tx_sf.prune_tx_part_stationarity = true;
    sf->inter_sf.enable_enhanced_inter_mode_cache_reuse = 1;
    sf->inter_sf.skip_temporary_pred_for_opfl = 1;
    sf->inter_sf.enable_warp_inter_intra_in_winner = 1;

    sf->interp_sf.skip_model_rd_uv = 1;

    // Enable the optimized inter-SDP fast method (requires >=1 intra coded
    // block, prunes when inter-mode ratio exceeds 50%, and early skips when
    // the current best partitioning is PARTITION_NONE).
    sf->part_sf.inter_sdp_fast_method_level = 1;

    sf->part_sf.skip_revisit_by_rd_bound = 1;
    sf->lpf_sf.enable_deblock_for_partition_search = 1;
    if (!is_scc_any) {
      sf->mv_sf.newmv_drl_search_limit = boosted ? 2 : 1;
    }
    sf->mv_sf.reduce_search_range = 1;
    sf->mv_sf.subpel_search_type = boosted ? USE_8_TAPS : USE_4_TAPS;
    sf->mv_sf.warp_mv_refine_early_term =
        (cm->current_frame.pyramid_level >= 3);

    sf->lpf_sf.cdef_pick_method = CDEF_FAST_SEARCH_LVL1;
    sf->lpf_sf.ccso_terminate_search_luma_pass_count = 16;
    sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 32;
    sf->part_sf.intra_two_pass_partition_search = TWO_PASS_PART_FAST;
    sf->part_sf.intra_two_pass_max_qindex = 95;
    sf->inter_sf.prune_ref_setup_and_warpmv = true;
    sf->inter_sf.prune_subblock_ref_frames = 1;
  }

  // Speed 1 keeps the speed-0 values of these six fields and of
  // prune_ref_mv_idx_search (see set_good_speed_feature_framesize_dependent()).
  // On a 270x480 RA test, all of them except
  // enable_six_param_warp_in_winner_mode cost speed 1 about 1.3% BD-rate for
  // 11% fewer instructions.
  if (speed >= 2) {
    sf->part_sf.prune_rect_split_by_rd = 1;
    sf->inter_sf.early_term_warp_delta_refine = true;
    sf->inter_sf.prune_comp_search_by_single_result = boosted ? 2 : 1;
    // Only useful together with the _by_tid level: without it no six-param
    // warp delta search is deferred, and WARP_NEWMV would only take a winner
    // slot (see handle_warp_delta_mode()).
    sf->inter_sf.enable_six_param_warp_in_winner_mode = 1;
    sf->inter_sf.enable_six_param_warp_in_winner_mode_by_tid =
        cm->current_frame.pyramid_level >= 3 ? 1 : 0;
    sf->mv_sf.subpel_iters_per_step = boosted ? 2 : 1;
  }

  if (speed >= 3) {
    sf->inter_sf.prune_newmv_modes_using_prior_rd = 1;
    sf->inter_sf.share_motion_mode_prune_pool = 1;
    sf->inter_sf.prune_warp_delta_by_ref_idx = 1;
    sf->tx_sf.enable_adaptive_tx_search_level = true;
    sf->mv_sf.warp_search_method_sec_ref = WARP_SEARCH_DIAMOND;
    sf->mv_sf.warp_mv_refine_early_term = boosted ? false : true;
    sf->part_sf.prune_rect_split_by_rd = 2;

    sf->part_sf.disable_uneven_4way_partitions = true;
    sf->part_sf.disable_extended_sdp = true;

    if (is_scc_any) {
      sf->mv_sf.exhaustive_searches_thresh = (1 << 21);
    }
    if (!is_4k_or_larger) {
      sf->mv_sf.subpel_search_type = USE_4_TAPS;
      sf->inter_sf.prune_comp_type_by_model_rd = boosted ? 0 : 1;
      sf->inter_sf.reuse_inter_intra_mode = 1;
      sf->inter_sf.skip_repeated_newmv = 1;
      sf->tx_sf.tx_type_search.prune_2d_txfm_mode = TX_TYPE_PRUNE_2;
      // Inter IST is disabled from speed 6, and at speed 5 on 4K and strong
      // screen content.
      sf->tx_sf.prune_inter_ist_by_dct_rd = true;
    }

    sf->inter_sf.disable_switchable_refinemv = 1;
    sf->inter_sf.disable_interinter_wedge_newmv_search = boosted ? 0 : 1;
    sf->inter_sf.prune_motion_mode_level = 2;
    sf->inter_sf.enable_four_param_warp_in_winner_mode =
        cm->current_frame.pyramid_level >= 4;
    sf->inter_sf.prune_ref_frames =
        (frame_is_intra_only(&cpi->common) || is_scc_any) ? 0
                                                          : (boosted ? 1 : 2);
    // Disabled at speeds 3 and 4 to preserve coding efficiency; re-enabled at
    // speed >= 5.
    sf->inter_sf.prune_ref_setup_and_warpmv = false;
    sf->inter_sf.prune_subblock_ref_frames = 0;
    sf->inter_sf.selective_ref_frame = 2;
    sf->inter_sf.prune_amvd_newmv = 2;
    if (is_4k_or_larger) {
      sf->lpf_sf.ccso_terminate_search_luma_pass_count = 10;
      sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 20;
      // Empirically, it is seen that in EO pass, bands 1 and 8 are preferred.
      sf->lpf_sf.ccso_eo_band_mask = 9;
      sf->inter_sf.skip_eval_intrabc_in_inter_frame = is_scc_any ? 0 : 1;
    }
    sf->inter_sf.reduce_max_drl_refmvs = 1;
    if (!is_scc_any) {
      // When reduce_max_drl_refmvs is enabled, keep newmv_drl_search_limit at 2
      // to search both ref_mv_idx 0 and 1 before reusing results, preserving
      // motion vector predictor diversity and mitigating coding loss.
      sf->mv_sf.newmv_drl_search_limit = 2;
    }
    sf->inter_sf.enable_fast_bawp = 1;

    if (!is_scc_strong) {
      sf->intra_sf.prune_palette_search_level = 1;
    }
    if (cpi->oxcf.mode == GOOD) {
      sf->intra_sf.skip_intra_in_interframe = boosted ? 2 : 3;
    }

    sf->tx_sf.adaptive_tx_type_search_idx = 4;
    sf->tx_sf.adaptive_tx_partition_type_search_idx = 4;
    sf->tx_sf.model_based_prune_tx_search_level = 0;

    sf->rd_sf.perform_coeff_opt = boosted ? 2 : 3;
    sf->rd_sf.tx_domain_dist_level = boosted ? 1 : 2;
    sf->rd_sf.tx_domain_dist_thres_level = 1;

    // TODO(any, yunqing): move this feature to speed 0.
    sf->tpl_sf.skip_alike_starting_mv = 1;
  }

  if (speed >= 4) {
    sf->lpf_sf.ccso_terminate_search_luma_pass_count = 8;
    sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 16;

    // These features are moved down from speed 3
    // --- Start ---
    sf->interp_sf.use_interp_filter = 1;
    sf->tx_sf.tx_type_search.skip_tx_search = 1;
    sf->rd_sf.disable_tcq = 0;
    sf->part_sf.disable_ext_partitions =
        !is_scc_any || !cpi->oxcf.part_cfg.enable_ext_partitions;
    // Empirically, it is seen that in EO pass, bands 1 and 8 are preferred.
    if (is_720p_or_larger) {
      sf->lpf_sf.ccso_eo_band_mask = 9;
    }
    sf->mv_sf.subpel_search_type = USE_4_TAPS;
    sf->inter_sf.prune_comp_type_by_model_rd = boosted ? 0 : 1;
    sf->inter_sf.reuse_inter_intra_mode = 1;
    sf->inter_sf.skip_repeated_newmv = 1;
    if (!is_720p_or_larger || is_4k_or_larger ||
        cm->current_frame.pyramid_level >= 2) {
      sf->inter_sf.skip_eval_intrabc_in_inter_frame = is_scc_any ? 0 : 1;
    }
    sf->tx_sf.tx_type_search.prune_2d_txfm_mode = TX_TYPE_PRUNE_2;
    // Inter IST is disabled from speed 6, and at speed 5 on 4K and strong
    // screen content.
    if (!is_4k_or_larger) {
      sf->tx_sf.prune_inter_ist_by_dct_rd = true;
    }
    // --- End ---

    sf->hl_sf.recode_loop = ALLOW_RECODE_KFARFGF;

    if (cm->current_frame.pyramid_level >= 3) {
      sf->lpf_sf.cdef_pick_method = CDEF_FAST_SEARCH_LVL2;
    }

    sf->part_sf.allow_partition_search_skip = 0;
    sf->part_sf.simple_motion_search_prune_agg = 1;
    sf->part_sf.simple_motion_search_early_term_none = 1;
    sf->part_sf.partition_search_breakout_prune_split = 1;
    // TODO(Venkat): Clean-up frame type dependency for
    // simple_motion_search_split in partition search function and set the
    // speed feature accordingly
    sf->part_sf.simple_motion_search_split = is_scc_any ? 1 : 2;

    sf->rd_sf.perform_coeff_opt = is_boosted_arf2_bwd_type ? 3 : 4;

    sf->mv_sf.auto_mv_step_size = 1;
    sf->mv_sf.subpel_iters_per_step = 1;
    // adaptive_motion_search breaks encoder multi-thread tests.
    // The values in x->pred_mv[] differ for single and multi-thread cases.
    // See aomedia:1778.
    // sf->mv_sf.adaptive_motion_search = 1;
    sf->mv_sf.full_pixel_search_level = 1;
    sf->mv_sf.simple_motion_subpel_force_stop = QUARTER_PEL;
    if (!is_4k_or_larger) {
      sf->mv_sf.subpel_search_method = SUBPEL_TREE_PRUNED;
    }
    sf->mv_sf.warp_mv_refine_early_term = true;

    sf->gm_sf.num_refinement_steps = 0;

    // TODO(chiyotsai@google.com): We can get 10% speed up if we move
    // adaptive_rd_thresh to speed 3. But currently it performs poorly on some
    // clips (e.g. 5% loss on dinner_1080p). We need to examine the sequence a
    // bit more closely to figure out why.
    if (!is_1080p_or_larger) {
      sf->inter_sf.adaptive_rd_thresh = 1;
    }
    sf->inter_sf.comp_inter_joint_search_thresh = BLOCK_SIZES_ALL;
    sf->inter_sf.disable_wedge_search_var_thresh = 100;
    sf->inter_sf.prune_inter_modes_based_on_tpl = boosted ? 0 : 1;
    sf->inter_sf.prune_comp_search_by_single_result = boosted ? 4 : 2;
    sf->inter_sf.skip_repeated_full_newmv = 1;
    if (!is_4k_or_larger) {
      sf->inter_sf.txfm_rd_gate_level =
          boosted ? 0 : (is_boosted_arf2_bwd_type ? 1 : 2);
    }
    sf->inter_sf.enable_four_param_warp_in_winner_mode = 1;
    if (!is_4k_or_larger) {
      sf->inter_sf.prune_opfl = 1;
    }
    sf->inter_sf.skip_amvd_search_in_dry_pass = true;

    // TODO(any): disable_smooth_intra does not have speed up while introducing
    // coding loss. Disable  it before it is improved.
    // sf->intra_sf.disable_smooth_intra =
    //    !frame_is_intra_only(&cpi->common) || (cpi->rc.frames_to_key != 1);
    if (!is_scc_strong) {
      sf->intra_sf.prune_palette_search_level = 2;
    }
    if (!is_720p_or_larger || is_4k_or_larger || !is_scc_strong) {
      sf->intra_sf.intra_mode_prune_top = 3;
    }

    sf->tpl_sf.prune_ref_frames_in_tpl = 1;
    sf->tpl_sf.skip_alike_starting_mv = 2;
    sf->tpl_sf.prune_intra_modes = 1;
    sf->tpl_sf.prune_starting_mv = 1;
    sf->tpl_sf.reduce_first_step_size = 6;
    sf->tpl_sf.subpel_force_stop = QUARTER_PEL;
    sf->tpl_sf.search_method = DIAMOND;

    sf->tx_sf.adaptive_tx_type_search_idx = boosted ? 4 : 5;
    sf->tx_sf.adaptive_tx_partition_type_search_idx = boosted ? 4 : 5;
    sf->tx_sf.tx_type_search.use_skip_flag_prediction = 2;

    sf->winner_mode_sf.enable_winner_mode_for_use_tx_domain_dist = 1;
    sf->winner_mode_sf.motion_mode_for_winner_cand =
        boosted                                                      ? 0
        : gf_group->update_type[gf_group->index] == INTNL_ARF_UPDATE ? 1
                                                                     : 2;

    // TODO(any): evaluate if these lpf features can be moved to speed 3.
    // For screen content, "prune_sgr_based_on_wiener = 2" cause large quality
    // loss.
    if (is_4k_or_larger) {
      sf->winner_mode_sf.dc_blk_pred_level = 2;
    }
  }

  if (speed >= 5) {
    // These features are moved down from speed 4
    // --- Start ---
    if (is_720p_or_larger) {
      sf->lpf_sf.ccso_eo_band_mask = 9;
    }
    sf->part_sf.partition_pruning_with_mlp = 1;
    sf->part_sf.partition_pruning_with_mlp_none_thresh = 2.5f;
    sf->inter_sf.skip_eval_intrabc_in_inter_frame =
        (is_scc_any ||
         (!is_4k_or_larger && (!is_720p_or_larger || is_1080p_or_larger) &&
          cm->current_frame.pyramid_level < 2))
            ? 0
            : 1;
    sf->tx_sf.prune_inter_ist_by_dct_rd = true;
    if (is_4k_or_larger) {
      sf->inter_sf.disable_interintra = true;
    }
    sf->inter_sf.adaptive_rd_thresh = 1;
    if (is_4k_or_larger || (is_720p_or_larger && !boosted &&
                            cm->current_frame.pyramid_level > 2)) {
      sf->inter_sf.prune_comp_type_by_comp_avg = 2;
    }
    sf->inter_sf.disable_sb_level_mv_cost_upd = 1;
    // TODO(any): Experiment with the early exit mechanism for speeds 0 to 3
    // and clean-up the speed feature
    sf->inter_sf.perform_best_rd_based_gating_for_chroma = 1;
    sf->inter_sf.skip_repeated_ref_mv = 1;
    if (!is_4k_or_larger) {
      sf->inter_sf.prune_opfl = 1;
    }
    sf->intra_sf.intra_mode_prune_top = 3;
    sf->tx_sf.prune_tx_search_by_pre_rd = boosted ? 2 : 1;
    // --- End ---

    // The run cap is not reached with key frames at most 100 frames apart.
    sf->hl_sf.tip_first_max_run = 99;
    sf->hl_sf.tip_first_margin_pct = -5;
    sf->hl_sf.tip_first_follow_parent = 1;
    sf->lpf_sf.ccso_terminate_search_luma_pass_count = 4;
    sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 8;
    sf->lpf_sf.skip_wienerns_frame_filter_rounding = 1;
    if (cm->current_frame.pyramid_level >= 4)
      sf->lpf_sf.cdef_pick_method = CDEF_FAST_SEARCH_LVL3;

    sf->part_sf.intra_two_pass_partition_search = TWO_PASS_PART_FAST;
    sf->part_sf.intra_two_pass_max_qindex = 255;

    sf->part_sf.sms_unified_prune_horz = is_480p_or_larger ? 1 : 0;
    sf->part_sf.sms_unified_prune_vert = is_1080p_or_larger ? 1 : 0;

    sf->mv_sf.subpel_search_method = SUBPEL_TREE_PRUNED_MORE;

    sf->gm_sf.downsample_level = 1;

    sf->part_sf.simple_motion_search_prune_agg = 2;
    sf->part_sf.simple_motion_search_reduce_search_steps = 4;

    sf->inter_sf.alt_ref_search_fp = 1;
    // Speeds 5 and above share conservative level-1 transform-RD gating on
    // internal ARF frames to protect hierarchical reference quality.
    sf->inter_sf.txfm_rd_gate_level =
        boosted ? 0 : (is_boosted_arf2_bwd_type ? 1 : 4);
    sf->inter_sf.prune_bawp_by_gop_usage = 1;
    sf->inter_sf.fast_warp_delta_decoupled_search = 1;

    sf->inter_sf.prune_comp_search_by_single_result = boosted ? 4 : 3;
    sf->inter_sf.prune_comp_mode_eval_using_est_rd = 2;
    sf->inter_sf.prune_warp_delta_by_ref_idx = 2;
    sf->inter_sf.enable_six_param_warp_in_winner_mode_by_tid =
        cm->current_frame.pyramid_level >= 2 ? 1 : 0;
    sf->inter_sf.prune_motion_mode_level = boosted ? 2 : 3;
    sf->inter_sf.prune_inter_modes_if_skippable = 1;
    sf->inter_sf.prune_ref_setup_and_warpmv = true;
    sf->inter_sf.prune_subblock_ref_frames = 2;
    sf->inter_sf.wedge_error_bound_thresh = 80;
    sf->inter_sf.wedge_mask_thresh = 25;
    sf->inter_sf.wedge_num_candidates = 6;

    sf->inter_sf.prune_inter_modes_based_on_tpl = boosted ? 0 : 3;
    // TODO(any): prune_comp_using_best_single_mode_ref introduces a large
    // coding loss (> 1%) without enough encoding speed up (5% - 11%).
    // Disabling it until it is fixed.
    // sf->inter_sf.prune_comp_using_best_single_mode_ref = 2;

    // Exclude boosted frames from level-5 intra skipping at speed 5 to protect
    // reference quality; speed >= 6 keeps level 5 for all frames.
    sf->intra_sf.skip_intra_in_interframe =
        (cpi->oxcf.mode == GOOD && !boosted) ? 5 : 2;

    sf->tpl_sf.prune_starting_mv = 2;
    sf->tpl_sf.subpel_force_stop = HALF_PEL;
    sf->tpl_sf.search_method = FAST_BIGDIA;

    // Restrict winner-mode transform pruning to deep non-boosted frames to
    // protect reference-frame quality.
    sf->tx_sf.tx_type_search.winner_mode_tx_type_pruning =
        (!boosted && cm->current_frame.pyramid_level >= 4) ? 1 : 0;
    sf->tx_sf.tx_type_search.prune_2d_txfm_mode = TX_TYPE_PRUNE_2;
    if (is_4k_or_larger || is_scc_strong) {
      sf->tx_sf.tx_type_search.disable_inter_ist = true;
    }
    sf->tx_sf.delay_trellis_start = true;

    sf->rd_sf.perform_coeff_opt = is_boosted_arf2_bwd_type ? 3 : 5;
    sf->rd_sf.tx_domain_dist_thres_level = 1;

    sf->lpf_sf.gdf_prune_qp_cands =
        cm->current_frame.pyramid_level >= 4 ? 1 : 0;
    sf->lpf_sf.ccso_reuse_bo_class_stats = 1;

    sf->mv_sf.reduce_search_range = 1;
    sf->mv_sf.warp_search_method = WARP_SEARCH_DIAMOND;
    sf->mv_sf.newmv_drl_search_limit =
        (boosted || (!is_4k_or_larger && cm->current_frame.pyramid_level <= 3))
            ? 2
            : 1;
    sf->winner_mode_sf.dc_blk_pred_level = 2;

    sf->intra_sf.intrabc_max_rd_cands = 1;
    sf->intra_sf.intrabc_skip_int_qtr_rd = true;

    // TODO(any): Disable these speed features because they do not have a good
    // tradeoff. Fix and evaluate them before turning them on.
    // sf->rd_sf.perform_coeff_opt_based_on_satd =
    //     is_boosted_arf2_bwd_type ? 1 : 2;
    // sf->winner_mode_sf.multi_winner_mode_type =
    //     frame_is_intra_only(&cpi->common) ? MULTI_WINNER_MODE_DEFAULT
    //                                       : MULTI_WINNER_MODE_OFF;
    // sf->lpf_sf.cdef_pick_method = CDEF_FAST_SEARCH_LVL3;
  }

  if (speed >= 6) {
    sf->lpf_sf.ccso_eo_band_mask = 9;
    if (!is_scc_strong) {
      sf->lpf_sf.ccso_terminate_search_luma_pass_count = 3;
      sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 6;
    }
    sf->intra_sf.intra_mode_prune_top = 2;
    sf->intra_sf.disable_palette = true;
    if (cpi->oxcf.mode == GOOD) sf->intra_sf.skip_intra_in_interframe = 5;
    sf->part_sf.simple_motion_search_prune_agg = 3;
    sf->inter_sf.skip_eval_intrabc_in_inter_frame =
        (is_scc_any ||
         (is_1080p_or_larger && !is_4k_or_larger && frame_is_intra_only(cm)))
            ? 0
            : 1;
    sf->inter_sf.disable_interintra = true;
    sf->inter_sf.prune_comp_type_by_comp_avg = 2;
    sf->inter_sf.prune_opfl = 1;
    sf->inter_sf.disable_interinter_wedge = 1;
    sf->inter_sf.disable_onesided_comp = true;
    sf->hl_sf.tip_direct_output_early_term_margin_pct = 0;
    sf->inter_sf.prune_inter_modes_if_skippable = 1;
    sf->inter_sf.prune_cwp_search =
        (is_720p_or_larger && !is_scc_strong &&
         (boosted || cm->current_frame.pyramid_level <= 2))
            ? 0
            : 1;
    sf->inter_sf.enable_six_param_warp_in_winner_mode_by_tid =
        boosted ? (cm->current_frame.pyramid_level >= 2 ? 1 : 0) : 1;
    sf->inter_sf.prune_motion_mode_level = 3;
    sf->inter_sf.limit_max_ref_mv_idx_lvl = boosted ? 0 : 2;
    // Propagating picked_ref_frames_mask to 1:2 rectangular sub-blocks is only
    // beneficial at speed 5; keep bsize > BLOCK_LARGEST pruning at speed >= 6.
    sf->inter_sf.prune_subblock_ref_frames = 1;
    if (!is_4k_or_larger) {
      sf->inter_sf.dry_pass_mv_prec_from_top =
          (!boosted && !is_scc_any && cm->current_frame.pyramid_level >= 3) ? 1
                                                                            : 0;
    }
    sf->tx_sf.tx_type_search.disable_inter_ist = true;
    // Unconditionally enable the pre-RD gate at speed >= 6: apply to all
    // frame types including boosted (KF/GF/ARF) frames.
    sf->tx_sf.prune_tx_search_by_pre_rd = 1;

    // TODO(any): Extend multi-winner mode processing support for inter frames
    sf->winner_mode_sf.multi_winner_mode_type =
        frame_is_intra_only(&cpi->common) ? MULTI_WINNER_MODE_FAST
                                          : MULTI_WINNER_MODE_OFF;

    sf->mv_sf.prune_mesh_search = 1;
    sf->mv_sf.newmv_drl_search_limit =
        (!is_4k_or_larger &&
         (boosted || (is_scc_strong && cm->current_frame.pyramid_level <= 3)))
            ? 2
            : 1;

    sf->tpl_sf.prune_starting_mv = !is_720p_or_larger ? 2 : 3;
  }

  if (speed >= 5) {
    sf->intra_sf.uv_search_luma_bound = true;
    sf->intra_sf.uv_search_rd_bound_alpha16 = 12;
    sf->intra_sf.reuse_uv_cfl_search = 2;
    // Rank the chroma intra modes without the CCTX search in all frames; the
    // winner is re-evaluated with CCTX.
    sf->intra_sf.uv_mode_rank_skip_cctx = true;
    if (is_4k_or_larger) {
      sf->inter_sf.dry_pass_prune_tip = 1;
    } else {
      sf->inter_sf.dry_pass_prune_tip =
          speed >= 6 && !is_scc_any && cm->current_frame.pyramid_level >= 4;
      sf->tx_sf.disable_cctx_dry_pass = true;
      sf->inter_sf.dry_pass_skip_warp_min_pyr_level =
          DRY_PASS_SKIP_WARP_MIN_PYR_LEVEL;
    }

    // Statistics-domain WIENER_NONSEP merge and class-count evaluation.
    sf->lpf_sf.wienerns_stat_class_search = 1;
    sf->lpf_sf.wienerns_stat_merge_eval = 1;
    // Drop the largest LR unit size one pyramid level earlier (level >= 2).
    sf->lpf_sf.reduce_lr_unit_size_drop_high_level = 2;

    sf->inter_sf.mvd_sign_derive_prune_level = 2;
  }

  if (speed == 6) {
    // WARP_EXTEND early out.
    sf->inter_sf.prune_warp_extend_sse_pct = is_scc_any ? 0 : 60;
  }

  if (speed >= 7) {
    sf->part_sf.wet_pass_reuse_dry_refs_on_skip = 1;
    sf->part_sf.wet_static_256_nearmv_only = 1;
    sf->inter_sf.disable_skip_mode_in_dry_pass = true;
    sf->inter_sf.dry_pass_prune_tip = 1;
    sf->inter_sf.dry_pass_skip_warp_min_pyr_level =
        DRY_PASS_SKIP_WARP_MIN_PYR_LEVEL;
    sf->part_sf.prune_inter_modes_by_none_part = 1;
    // Dry pass MV precision cap; ranks partitions only.
    sf->inter_sf.dry_pass_mv_prec_from_top =
        (!boosted && !is_scc_any && cm->current_frame.pyramid_level >= 2) ? 1
                                                                          : 0;
    // Deeper pyramid levels: search at most 2 ref_mv_idx for single-reference
    // modes.
    sf->inter_sf.limit_single_ref_mv_idx =
        cm->current_frame.pyramid_level >= 4 ? 2 : 0;
    // Off for screen content, where it costs more than it saves.
    sf->inter_sf.prune_drl_candidates = !is_scc_strong;

    sf->inter_sf.skip_near_new_mv_modes = 1;
    sf->inter_sf.reuse_mv_for_warp_newmv = 1;

    sf->hl_sf.disable_unequal_scale_refs = true;

    sf->gm_sf.downsample_level = 2;

    if (!is_scc_strong) {
      sf->mv_sf.simple_motion_subpel_force_stop = FULL_PEL;
    }
    sf->mv_sf.use_bsize_dependent_search_method = 1;
    sf->mv_sf.fast_mv_search = is_scc_strong ? 0 : 1;
    sf->mv_sf.newmv_drl_search_limit = 1;

    sf->tpl_sf.subpel_force_stop = FULL_PEL;
    sf->tpl_sf.disable_filtered_key_tpl = 1;

    sf->tx_sf.tx_type_search.winner_mode_tx_type_pruning =
        (!boosted && cm->current_frame.pyramid_level >= 4) ? 2 : 0;
    sf->tx_sf.disable_cctx_dry_pass = true;
    if (is_scc_strong) {
      sf->tx_sf.restrict_tx_partition_type_search = 3;
    } else {
      sf->tx_sf.enable_tx_partition = false;
    }

    sf->rd_sf.perform_coeff_opt = is_boosted_arf2_bwd_type ? 4 : 5;

    sf->winner_mode_sf.multi_winner_mode_type = MULTI_WINNER_MODE_OFF;

    sf->inter_sf.enable_six_param_warp_in_winner_mode_by_tid = 1;

    sf->inter_sf.skip_eval_intrabc_in_inter_frame = is_scc_any ? 0 : 1;
    sf->inter_sf.prune_cwp_search = 1;
    sf->inter_sf.prune_amvd = true;
    sf->inter_sf.prune_opfl = 2;

    sf->lpf_sf.ccso_terminate_search_luma_pass_count = 1;
    sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 4;
  }

  if (cpi->oxcf.mode == GOOD && speed >= 7) {
    const int pyr = cm->current_frame.pyramid_level;
    const int boost_or_pyr2 = frame_is_intra_only(cm) || boosted || pyr <= 2;

    if (!is_scc_any) {
      sf->inter_sf.prune_warp_extend_sse_pct = 80;
    }
    if (is_scc_strong) {
      sf->lpf_sf.ccso_terminate_search_luma_pass_count = 4;
      sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 8;
    } else if (boost_or_pyr2) {
      sf->lpf_sf.ccso_terminate_search_luma_pass_count = 3;
      sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 6;
    }
    if (is_720p_or_larger && !is_scc_strong && (boosted || pyr <= 2)) {
      sf->inter_sf.prune_cwp_search = 0;
    }
    if (!is_4k_or_larger &&
        (boosted || ((is_720p_or_larger || !is_scc_strong) && pyr <= 2))) {
      sf->mv_sf.newmv_drl_search_limit = 2;
    }
    sf->tpl_sf.disable_filtered_key_tpl = 0;
    if (!is_4k_or_larger && !is_scc_strong && boosted &&
        !frame_is_intra_only(cm)) {
      sf->tx_sf.restrict_tx_partition_type_search = 3;
      sf->tx_sf.enable_tx_partition = true;
      sf->winner_mode_sf.disable_multiway_tx_part_in_rough_mode = 4;
    }
    if (is_1080p_or_larger && !is_4k_or_larger && frame_is_intra_only(cm)) {
      sf->inter_sf.skip_eval_intrabc_in_inter_frame = 0;
    }
    sf->inter_sf.dry_pass_mv_prec_from_top =
        is_4k_or_larger ? 0 : ((!boosted && !is_scc_any && pyr >= 3) ? 1 : 0);
  }

  // GOOD-mode speed 8 preset (bit-exact for speed <= 7).
  if (cpi->oxcf.mode == GOOD && speed >= 8) {
    const int is_leaf = (gf_group->update_type[gf_group->index] == LF_UPDATE);
    const int is_kf = frame_is_intra_only(cm);
    const int is_scc_strict = av2_is_strong_scc(cpi);
    const int is_scc = is_scc_strict || is_scc_any;
    sf->inter_sf.disable_bawp_non_boosted = 1;
    sf->lpf_sf.disable_lf_sub_pu = 1;
    // Keep filtered keyframe TPL enabled (unlike speed 7, left unchanged here
    // for bit-exactness) so keyframe-GOP dependency propagation stays active
    // when TPL is enabled; it runs only on keyframes and avoids large quality
    // losses on static and screen-content GOPs.
    sf->tpl_sf.disable_filtered_key_tpl = 0;
    sf->tpl_sf.reduce_first_step_size = is_720p_or_larger ? 9 : 7;
    if (is_720p_or_larger) {
      sf->part_sf.sms_unified_prune_vert = 1;
    }
    if (!is_scc_strict) {
      if (is_720p_or_larger) {
        sf->part_sf.partition_pruning_with_mlp_none_thresh =
            is_1080p_or_larger ? 1.15f : 1.25f;
        if (!boosted) {
          sf->mv_sf.subpel_search_method =
              (is_leaf || cm->current_frame.pyramid_level >= 4)
                  ? SUBPEL_TREE_PRUNED_EVENMORE
                  : SUBPEL_TREE_PRUNED_MORE;
        }
      }
      sf->inter_sf.prune_opfl = cpi->oxcf.enable_low_complexity_decode
                                    ? (boosted ? 2 : 3)
                                    : ((boosted || !is_leaf) ? 2 : 3);
      if (!boosted) {
        sf->inter_sf.prune_cwp_search = 1;
        sf->lpf_sf.gdf_prune_qp_cands = 2;
      }
    }
    if (!is_kf && !is_scc) {
      sf->tx_sf.tx_size_search_method = USE_LARGESTALL;
    }
    // Enable winner-mode transform pruning on all frames at speed 8 (unlike
    // speed 7, which limits it to non-boosted frames at pyramid level >= 4).
    sf->tx_sf.tx_type_search.winner_mode_tx_type_pruning = 2;
    sf->inter_sf.limit_single_ref_mv_idx =
        (boosted || is_scc_strict) ? 2 : (is_leaf ? 1 : 2);
    sf->inter_sf.prune_warped_prob_thresh = boosted ? 32 : 96;
    if (!is_scc_strict) {
      sf->inter_sf.prune_warp_extend_sse_pct = 60;
    }
    if (!boosted && (!cpi->oxcf.enable_low_complexity_decode ||
                     (is_720p_or_larger && !is_scc_strict))) {
      sf->inter_sf.dry_pass_skip_warp_min_pyr_level = 1;
    }
    // Without low-complexity decode, also cap dry-pass MV precision on boosted
    // and SCC frames (integer-MV SCC frames are guarded by is_pb_mv_prec_active
    // in handle_inter_mode()) and tighten dry/wet-pass candidate caps.
    sf->inter_sf.dry_pass_mv_prec_from_top =
        (!cpi->oxcf.enable_low_complexity_decode || (!boosted && !is_scc_any))
            ? 1
            : 0;
    if (!cpi->oxcf.enable_low_complexity_decode) {
      sf->inter_sf.dry_pass_ref_mv_set_cap = 1;
      if (!is_kf) {
        sf->inter_sf.dry_pass_inter_mode_prune_top = 1;
        sf->inter_sf.wet_pass_inter_mode_prune_top =
            boosted ? 3 : (is_leaf ? 1 : 2);
        sf->intra_sf.wet_pass_intra_mode_prune_top = 1;
      }
    }
    sf->inter_sf.skip_eval_intrabc_in_inter_frame =
        is_scc_any ? ((!cpi->oxcf.enable_low_complexity_decode && !is_kf)
                          ? (boosted ? 2 : 1)
                          : 0)
                   : 1;
    if (!is_kf && !is_scc_strict) {
      sf->inter_sf.selective_ref_frame = 3;
      sf->inter_sf.reduce_comp_refs = boosted ? 2 : 1;
      if (!boosted) {
        sf->rd_sf.perform_coeff_opt = 5;
        sf->rd_sf.perform_coeff_opt_based_on_satd = 2;
        if (!cpi->oxcf.enable_low_complexity_decode) {
          sf->inter_sf.prune_subblock_ref_frames = 2;
        }
      }
    }
    if (!is_scc_strict) {
      sf->mv_sf.search_method = FAST_DIAMOND;
    }
    sf->hl_sf.high_precision_mv_usage = QTR_ONLY;
    sf->flexmv_sf.do_not_search_8_pel_precision = 1;
    sf->flexmv_sf.do_not_search_4_pel_precision = 1;
    if (!is_kf && !is_scc) {
      sf->intra_sf.intra_mode_prune_top = 1;
    }
    if (!cpi->oxcf.enable_low_complexity_decode || !is_leaf) {
      sf->lpf_sf.lpf_pick = LPF_PICK_FROM_Q;
    }
    sf->lpf_sf.cdef_pick_method = CDEF_FAST_SEARCH_LVL3;
    // Skip chroma loop restoration on non-boosted leaf frames at speed 8 to
    // limit runtime cost while preserving reference-frame quality.
    sf->lpf_sf.disable_loop_restoration_chroma = (!boosted && is_leaf) ? 1 : 0;
    if (!is_scc_strict) {
      sf->lpf_sf.ccso_terminate_search_luma_pass_count = 1;
      sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 2;
      if (cpi->oxcf.enable_low_complexity_decode && is_leaf && !boosted) {
        sf->lpf_sf.disable_lr_frame = 1;
        sf->lpf_sf.disable_ccso_frame = 1;
      }
    }
    if (!cpi->oxcf.enable_low_complexity_decode && !is_720p_or_larger &&
        !boosted && !is_scc_strict) {
      sf->mv_sf.subpel_search_method =
          (is_leaf || cm->current_frame.pyramid_level >= 3)
              ? SUBPEL_TREE_PRUNED_EVENMORE
              : SUBPEL_TREE_PRUNED_MORE;
    }
    sf->gm_sf.max_ref_frames = 0;
  }

  if (enable_motion_mode_search_in_winner_mode(&sf->inter_sf)) {
    sf->winner_mode_sf.motion_mode_for_winner_cand = 2;
    if (speed >= 7) sf->winner_mode_sf.motion_mode_for_winner_cand = 3;
  }

  if (sf->mv_sf.fast_mv_search && speed <= 7) {
    sf->mv_sf.search_method = DIAMOND;
  }

  if (is_scc_any && cpi->oxcf.mode == GOOD) {
    // Intentionally skipped at speed >= 8 (including strong SCC) to avoid
    // falling back to full sub-pel, inter-intra, and unpruned compound/joint
    // search; strong SCC retains its targeted speed-7/8 guards above.
    if (speed >= 4 && speed <= 7) {
      // Sub-pel refinement is critical for sharp synthetic edges and text.
      sf->mv_sf.subpel_search_method = SUBPEL_TREE;
      sf->mv_sf.skip_second_best_subpel = 0;

      // Compound and inter-intra modes provide substantial coding gains on
      // screen content sequences with high efficiency.
      sf->inter_sf.disable_interintra = false;
      sf->inter_sf.comp_inter_joint_search_thresh = BLOCK_4X4;
      sf->inter_sf.prune_comp_type_by_comp_avg = 0;
      sf->inter_sf.prune_comp_search_by_single_result = 0;
    }
  }
  // Rank inter candidates by a cheap luma model RD and run the costly
  // stages only for the competitive ones. Disabled at speed >= 8 where
  // inter_cand_gate (levels 4-5), OPFL off, and dry/wet caps already prune
  // similar candidates.
  if (cpi->oxcf.mode == GOOD && speed >= 1 && speed <= 7) {
    static const INTER_CAND_FUNNEL kFunnelCfgs[3] = {
      { 20, 40, 60, 20 },  // speeds 1-3
      { 15, 30, 45, 15 },  // speeds 4-5
      { 10, 20, 30, 10 },  // speeds 6-7
    };
    sf->inter_sf.inter_cand_funnel =
        kFunnelCfgs[speed >= 6 ? 2 : (speed >= 4 ? 1 : 0)];
  }
}

// Define frame size independent speed features for low complexity decoding
// mode.
static void set_good_speed_features_lc_dec_framesize_independent(
    AV2_COMP *cpi, SPEED_FEATURES *const sf) {
  const AV2_COMMON *const cm = &cpi->common;

  // Standard low-complexity level
  cpi->oxcf.tool_cfg.enable_mv_traj = 0;
  cpi->oxcf.tool_cfg.enable_gdf = 0;
  cpi->oxcf.tool_cfg.enable_pc_wiener = 0;
  cpi->oxcf.tool_cfg.enable_tip_refinemv = 0;
  cpi->oxcf.tool_cfg.reduced_ref_frame_mvs_mode = 1;

  const int is_4k_or_larger = AVMMIN(cm->width, cm->height) >= 2160;
  const int qindex_offset = MAXQ_OFFSET * (cm->seq_params.bit_depth - 8);
  const int qindex_thresh = 112 + qindex_offset;
  sf->lc_sf.enable_partition_size_bias =
      (is_4k_or_larger && cm->quant_params.base_qindex >= qindex_thresh) ? 1
                                                                         : 0;

  // Aggressive low-complexity level
  if (cpi->oxcf.enable_low_complexity_decode > 1) {
    cpi->oxcf.tool_cfg.enable_opfl_refine = 0;
    cpi->oxcf.intra_mode_cfg.enable_mhccp = 0;
    cpi->oxcf.tool_cfg.enable_lf_sub_pu = 0;
    cpi->oxcf.tool_cfg.enable_cdef_on_skip_txfm = 0;

    sf->lc_sf.bias_against_cdef = cm->current_frame.pyramid_level > 1;
    sf->lc_sf.use_less_lr = cm->current_frame.pyramid_level > 1;

    const GF_GROUP *const gf_group = &cpi->gf_group;
    const FRAME_UPDATE_TYPE update_type =
        gf_group->update_type[gf_group->index];
    // TODO(yunqing): adjust condition/threshold for 4k videos.
    sf->lc_sf.skip_loop_filter_based_on_error =
        (update_type != OVERLAY_UPDATE && update_type != INTNL_OVERLAY_UPDATE &&
         update_type != KFFLT_OVERLAY_UPDATE &&
         cm->current_frame.pyramid_level > 1 && !is_4k_or_larger)
            ? 1
            : 0;

    sf->lc_sf.enable_partition_size_bias =
        (cm->quant_params.base_qindex >= qindex_thresh) ? 1 : 0;

    sf->lc_sf.skip_plane_ccso = cm->current_frame.pyramid_level > 2;
  }
}

static bool can_enable_cbr_bru(const AV2_COMP *const cpi, int speed) {
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  const AV2_COMMON *const cm = &cpi->common;
  const SequenceHeader *const seq_params = &cm->seq_params;
  if (oxcf->tool_cfg.enable_bru == 0) return false;
  if (speed < 7 || oxcf->mode != REALTIME) return false;
  if (oxcf->pass != AVM_RC_ONE_PASS || !has_no_stats_stage(cpi)) return false;
  if (oxcf->rc_cfg.mode != AVM_CBR) return false;
  if (oxcf->tune_cfg.content != AVM_CONTENT_SCREEN) return false;
  if (oxcf->gf_cfg.lag_in_frames != 0 || oxcf->kf_cfg.key_freq_max <= 0)
    return false;
  if (seq_params->still_picture || seq_params->single_picture_header_flag)
    return false;
  if (oxcf->resize_cfg.resize_mode != RESIZE_NONE) return false;
  // Disable RTC BRU when tools that conflict with in-place BRU reference
  // swapping are enabled: bru_swap_common() swaps cm->cur_frame with the BRU
  // reference buffer without updating per-reference MFMV motion field buffers
  // (ref_frame_mvs), global motion parameters, film grain, or frame hash
  // metadata across the swapped buffer, and error-resilient / S-frames restrict
  // or reset DPB reference slots needed by BRU.
  // TODO(jianj): Support ref_frame_mvs and global_motion with RTC BRU by
  // updating motion field and global motion state in bru_swap_common().
  if (oxcf->tool_cfg.g_error_resilient_mode || oxcf->kf_cfg.enable_sframe ||
      oxcf->tool_cfg.enable_ref_frame_mvs ||
      oxcf->tool_cfg.ref_frame_mvs_present ||
      oxcf->tool_cfg.enable_global_motion ||
      oxcf->tool_cfg.frame_hash_metadata != 0 ||
      oxcf->tune_cfg.film_grain_test_vector != 0 ||
      oxcf->tune_cfg.film_grain_table_filename != NULL) {
    return false;
  }
  if (cm->number_mlayers > 1 || cm->number_tlayers > 1) return false;
  if (is_lossless_requested(&oxcf->rc_cfg)) return false;
  // Note: BRU cannot work when dpb_size < 3 because the BRU reference frame is
  // at distance 2 (cur_frame_disp - 2, since BRU_ENC_LOOKAHEAD_DIST_MINUS_1 =
  // 1) and get_refresh_idx() preserves the 2 closest past frames in output
  // order (frame_order > cur_frame_disp - 3), requiring at least 3 DPB slots
  // so a slot with frame_order <= cur_frame_disp - 3 is available to refresh
  // on non-BRU frames. BRU also cannot work when max_reference_frames < 3
  // because bru_is_valid_inter() forbids BRU_ACTIVE_SB blocks from using
  // update_ref_idx as an inter reference, so >= 3 reference frames are needed
  // to keep update_ref_idx in the active reference list while leaving coding
  // references for BRU_ACTIVE_SB blocks.
  if (seq_params->ref_frames < 3 || oxcf->ref_frm_cfg.max_reference_frames < 3)
    return false;
  if (cpi->seq_params_locked && !seq_params->enable_bru) return false;
  if (cpi->lookahead != NULL &&
      cpi->lookahead->extra_sz < BRU_ENC_LOOKAHEAD_DIST_MINUS_1) {
    return false;
  }
  return true;
}

static void sync_rt_bru_seq_params(AV2_COMP *cpi) {
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  SequenceHeader *const seq_params = &cpi->common.seq_params;
  if (cpi->seq_params_locked || oxcf->mode != REALTIME) return;
  if (cpi->sf.rt_sf.rtc_enable_bru) {
    seq_params->enable_bru = oxcf->tool_cfg.enable_bru;
    if (seq_params->seq_tile_info_present_flag) {
      seq_params->tile_params.allow_tile_info_change = 1;
    }
  } else if (oxcf->tool_cfg.enable_bru > 0) {
    // av2_init_seq_coding_tools() initializes seq_params->enable_bru from
    // oxcf->tool_cfg.enable_bru before speed features are set. If
    // can_enable_cbr_bru() disallowed BRU in REALTIME mode (e.g., non-screen
    // content or < 3 reference frames), clear seq_params->enable_bru so BRU is
    // not signaled in the sequence or frame headers.
    seq_params->enable_bru = 0;
    if (seq_params->seq_tile_info_present_flag) {
      seq_params->tile_params.allow_tile_info_change =
          !(oxcf->resize_cfg.resize_mode == RESIZE_NONE ||
            oxcf->tile_cfg.tile_width_count == 0 ||
            oxcf->tile_cfg.tile_height_count == 0) ||
          (is_dynamic_resize_mode(oxcf->resize_cfg.resize_mode) &&
           oxcf->tile_cfg.tile_columns > 0);
    }
  }
}

static void set_rt_speed_features_framesize_independent(
    AV2_COMP *const cpi, SPEED_FEATURES *const sf, int speed) {
  // Set this good features as default for now.
  set_good_speed_features_framesize_independent(cpi, sf, speed);
  sf->part_sf.intra_two_pass_partition_search = TWO_PASS_PART_OFF;
  if (speed >= 7) {
    sf->inter_sf.prune_ref_frames = 3;
    sf->inter_sf.limit_max_ref_mv_idx_lvl = 0;
    sf->intra_sf.intra_pruning_with_mlp = 0;
    sf->intra_sf.prune_palette_search_level = 2;
    sf->hl_sf.frame_parameter_update = 0;
    sf->hl_sf.recode_loop = DISALLOW_RECODE;
    sf->lpf_sf.lpf_pick = LPF_PICK_FROM_Q;
    sf->lpf_sf.cdef_pick_method = CDEF_FAST_SEARCH_LVL3;
    sf->mv_sf.search_method = DIAMOND;
    sf->part_sf.partition_pruning_with_mlp = 0;
    sf->part_sf.partition_search_type = VAR_BASED_PARTITION;
    // Clear all SMS partition-pruning flags (including those inherited from
    // set_good_speed_features_framesize_independent()). VAR_BASED_PARTITION
    // never runs recursive RD partition search, so clearing them is bit-exact.
    sf->part_sf.simple_motion_search_split = 0;
    sf->part_sf.simple_motion_search_early_term_none = 0;
    sf->part_sf.ml_early_term_after_part_split_level = 0;
    sf->part_sf.dry_pass_simple_motion_search_split = 0;
    sf->part_sf.sms_unified_prune_horz = 0;
    sf->part_sf.sms_unified_prune_vert = 0;
    sf->part_sf.wet_pass_reuse_dry_refs_on_skip = 0;
    sf->part_sf.dry_pass_lite_below_trust = 0;
    sf->rd_sf.disable_tcq = true;
    sf->rd_sf.tx_domain_dist_thres_level = 1;
    sf->rt_sf.use_nonrd_partition = 1;
    sf->rt_sf.source_metrics_sb = 1;
    sf->rt_sf.disable_primary_ref_frame_search = 1;
    sf->rt_sf.estimate_motion_for_var_based_partition = 1;
    sf->tx_sf.tx_size_search_method = USE_FAST_RD;
    sf->tx_sf.restrict_tx_partition_type_search = 3;
    sf->tx_sf.enable_tx_partition = true;
    if (cpi->oxcf.rc_cfg.mode == AVM_CBR) {
      sf->rt_sf.check_scene_detection = 1;
      if (cpi->common.current_frame.frame_type != KEY_FRAME) {
        sf->rt_sf.overshoot_detection_cbr = FAST_DETECTION_MAXQ;
      }
    }
    sf->intra_sf.skip_intra_in_interframe = 2;
    sf->rt_sf.prune_intra_mode_in_interframe = 2;
    sf->rt_sf.rtc_use_lt_ref =
        cpi->common.number_tlayers == 1 && cpi->common.number_mlayers == 1 &&
        cpi->common.seq_params.max_mlayer_id == 0 &&
        !cpi->common.seq_params.enable_explicit_ref_frame_map &&
        !cpi->oxcf.unit_test_cfg.multi_layers_lag_test &&
        !cpi->oxcf.kf_cfg.enable_sframe &&
        cpi->oxcf.gf_cfg.lag_in_frames == 0 &&
        cpi->oxcf.rc_cfg.drop_frames_water_mark == 0 &&
        cpi->oxcf.ref_frm_cfg.max_reference_frames >= 3 &&
        cpi->common.seq_params.ref_frames >= 3 &&
        cpi->common.seq_params.ref_frames <=
            (int)cpi->oxcf.ref_frm_cfg.max_reference_frames;
    if (cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN) {
      sf->intra_sf.skip_intra_in_interframe = 1;
      sf->rt_sf.prune_intra_mode_in_interframe = 1;
      sf->rt_sf.prune_intrabc_on_keyframe = 1;
      // For screen content with --enable-intrabc-ext, selectively enable
      // pruned IntraBC evaluation on high-SAD delta frames (scene/slide
      // changes) when scene detection is active, or on all delta frames when
      // scene detection is disabled.
      if (cpi->oxcf.kf_cfg.enable_intrabc_ext) {
        sf->inter_sf.skip_eval_intrabc_in_inter_frame =
            (!sf->rt_sf.check_scene_detection || cpi->rc.high_source_sad) ? 2
                                                                          : 1;
      }
    }
    if (can_enable_cbr_bru(cpi, speed)) {
      sf->rt_sf.rtc_enable_bru = 1;
    }
  }

  if (speed >= 8) {
    // Keep speed 7 motion search settings on intra-only frames (used by
    // IntraBC).
    if (!frame_is_intra_only(&cpi->common)) {
      if (cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN ||
          cpi->common.features.allow_screen_content_tools) {
        // FAST_DIAMOND skips the multi-scale initial search and misses large
        // displacements such as scrolling, so screen content keeps DIAMOND
        // for all block sizes.
        sf->mv_sf.search_method = DIAMOND;
        sf->mv_sf.use_bsize_dependent_search_method = 0;
      } else {
        sf->mv_sf.search_method = DIAMOND;
      }
      sf->mv_sf.subpel_force_stop = QUARTER_PEL;
      sf->mv_sf.subpel_search_method = SUBPEL_TREE_PRUNED_MORE;
    }
    sf->intra_sf.skip_intra_dip_search = true;
    sf->intra_sf.intra_mode_prune_top = TOP_INTRA_MODEL_COUNT;
    sf->part_sf.default_min_partition_size = BLOCK_8X8;
    sf->tx_sf.tx_type_search.use_reduced_intra_txset = 1;
    sf->rt_sf.use_nonrd_pickmode = 1;
    sf->rt_sf.hybrid_intra_pickmode_nonrd = true;
    sf->rt_sf.use_color_sensitivity_nonrd = 1;
    if (cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN) {
      sf->intra_sf.intra_mode_prune_top = 3;
      sf->rt_sf.skip_newmv_flat_blocks_screen_nonrd = 1;
      sf->rt_sf.split_for_chroma_detail = true;
    }
  }
}

static void set_speed_feature_params(AV2_COMP *cpi);

static void set_rt_speed_features_framesize_dependent(AV2_COMP *const cpi,
                                                      SPEED_FEATURES *const sf,
                                                      int speed) {
  const AV2_COMMON *const cm = &cpi->common;
  const bool is_screen_content =
      cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN;
  if (speed >= 7) {
    const int64_t frame_pels = (int64_t)cm->width * cm->height;
    const bool is_lowres = frame_pels < 640 * 360;
    const bool is_le_720p = frame_pels <= 1280 * 720;
    const AQ_MODE aq_mode = cpi->oxcf.q_cfg.aq_mode;
    sf->rd_sf.optimize_coefficients = NO_TRELLIS_OPT;
    if (cpi->oxcf.algo_cfg.enable_trellis_quant &&
        !is_lossless_requested(&cpi->oxcf.rc_cfg) &&
        ((!is_screen_content &&
          (aq_mode == NO_AQ || aq_mode == CYCLIC_REFRESH_AQ)) ||
         (is_lowres && aq_mode == NO_AQ))) {
      sf->rd_sf.optimize_coefficients = FINAL_PASS_TRELLIS_OPT;
    }
    sf->tx_sf.prune_tx_part_stationarity = true;
    sf->mv_sf.use_downsampled_sad = 0;
    sf->mv_sf.subpel_iters_per_step = 1;
    sf->mv_sf.newmv_drl_search_limit = 1;
    sf->mv_sf.subpel_search_method = SUBPEL_TREE_PRUNED_MORE;
    if (is_lowres) {
      const uint64_t frame_sad = cpi->rc.frame_source_sad;
      sf->tx_sf.prune_tx_part_stationarity = false;
      if (frame_sad > 10000) {
        sf->mv_sf.subpel_iters_per_step = 2;
        sf->mv_sf.newmv_drl_search_limit = 2;
        if (frame_sad >= 15000) {
          sf->mv_sf.subpel_search_method = SUBPEL_TREE;
        }
      }
    } else if (!is_screen_content) {
      sf->mv_sf.use_downsampled_sad = 1;
    }
    const bool is_scr =
        is_screen_content || cm->features.allow_screen_content_tools;
    const bool is_cam = !is_scr;
    if (speed == 7 && is_cam) {
      sf->rt_sf.use_comp_ref_rd = 1;
      sf->inter_sf.disable_onesided_comp = false;
      sf->inter_sf.prune_comp_search_by_single_result = 0;
    } else {
      sf->rt_sf.use_comp_ref_rd = 0;
    }
    if (speed >= 8) {
      if (!frame_is_intra_only(cm)) {
        sf->mv_sf.subpel_force_stop = is_cam ? EIGHTH_PEL : QUARTER_PEL;
      }
      // Keep uniform chroma evaluation on <= 720p camera so inter mode and
      // reference selection always score real U/V distortion/rate.
      sf->rt_sf.use_color_sensitivity_nonrd = is_cam ? (is_le_720p ? 0 : 2) : 1;
      sf->rt_sf.nonrd_preserve_sec_ref_zeromv = is_cam ? 1 : 0;
      sf->rt_sf.nonrd_winner_inter_tx_search = is_cam ? 1 : 0;
      sf->rt_sf.nonrd_reduced_inter_tx_set = is_cam ? 3 : 0;
      sf->rt_sf.nonrd_prune_inter_ac_var = is_cam ? 1 : 0;
      sf->rt_sf.use_comp_ref_nonrd = is_cam ? 1 : 0;
      sf->rt_sf.motion_part_refine_nonrd = is_cam && !frame_is_intra_only(cm);
    }
    set_speed_feature_params(cpi);
  }
}

static AVM_INLINE void init_hl_sf(HIGH_LEVEL_SPEED_FEATURES *hl_sf) {
  // best quality defaults
  hl_sf->frame_parameter_update = 1;
  hl_sf->recode_loop = ALLOW_RECODE;
  hl_sf->disable_unequal_scale_refs = false;
  // Recode loop tolerance %.
  hl_sf->recode_tolerance = 25;
  hl_sf->high_precision_mv_usage = LAST_MV_DATA;
  hl_sf->early_term_tip_direct_output_search = false;
  hl_sf->tip_direct_output_early_term_margin_pct = 20;
  hl_sf->tip_direct_output_rank_band_period = 0;
  hl_sf->enable_tip_mt = 1;
  hl_sf->tip_first_max_run = 0;
  hl_sf->tip_first_margin_pct = 0;
  hl_sf->tip_first_follow_parent = 0;
}

static AVM_INLINE void init_tpl_sf(TPL_SPEED_FEATURES *tpl_sf) {
  tpl_sf->prune_intra_modes = 0;
  tpl_sf->prune_starting_mv = 0;
  tpl_sf->reduce_first_step_size = 0;
  tpl_sf->skip_alike_starting_mv = 0;
  tpl_sf->subpel_force_stop = EIGHTH_PEL;
  tpl_sf->search_method = NSTEP;
  tpl_sf->disable_filtered_key_tpl = 0;
  tpl_sf->prune_ref_frames_in_tpl = 0;
}

static AVM_INLINE void init_gm_sf(GLOBAL_MOTION_SPEED_FEATURES *gm_sf) {
  gm_sf->max_ref_frames = INTER_REFS_PER_FRAME;
  gm_sf->prune_ref_frame_for_gm_search = 0;
  gm_sf->downsample_level = 0;
  gm_sf->num_refinement_steps = GM_MAX_REFINEMENT_STEPS;
  gm_sf->disable_gm_search_based_on_stats = 0;
}

static AVM_INLINE void init_part_sf(PARTITION_SPEED_FEATURES *part_sf) {
  part_sf->partition_search_type = SEARCH_PARTITION;
  part_sf->use_square_partition_only_threshold = BLOCK_128X128;
  part_sf->auto_max_partition_based_on_simple_motion = NOT_IN_USE;
  part_sf->default_max_partition_size = BLOCK_LARGEST;
  part_sf->default_min_partition_size = BLOCK_4X4;
  part_sf->allow_partition_search_skip = 0;
  // This setting only takes effect when partition_search_type is set
  // to FIXED_PARTITION.
  part_sf->fixed_partition_size = BLOCK_16X16;
  // Recode loop tolerance %.
  part_sf->partition_search_breakout_dist_thr = 0;
  part_sf->partition_search_breakout_rate_thr = 0;
  part_sf->partition_search_breakout_prune_split = 0;
  part_sf->ml_early_term_after_part_split_level = 0;
  part_sf->simple_motion_search_prune_agg = 0;
  part_sf->simple_motion_search_split = 0;
  part_sf->simple_motion_search_early_term_none = 0;
  part_sf->simple_motion_search_reduce_search_steps = 0;
  part_sf->dry_pass_simple_motion_search_split = 0;
  part_sf->prune_rect_with_none_rd = 0;
  part_sf->prune_ext_part_with_part_none = 0;
  part_sf->prune_ext_part_with_part_rect = 0;
  part_sf->prune_part_4_horz_or_vert = 0;
  part_sf->prune_part_4_with_part_3 = 0;
  part_sf->prune_part_4b_with_part_4a = 0;
  part_sf->two_pass_partition_search = TWO_PASS_PART_OFF;
  part_sf->wet_pass_keep_skip_none_min_side = 0;
  part_sf->inter_two_pass_resplit_max_side = -1;
  part_sf->wet_pass_reuse_dry_refs_on_skip = 0;
  part_sf->dry_pass_lite_below_trust = 0;
  part_sf->intra_two_pass_partition_search = TWO_PASS_PART_OFF;
  part_sf->intra_two_pass_max_qindex = 0;
  part_sf->partition_pruning_with_mlp = 0;
  part_sf->partition_pruning_with_mlp_none_thresh = 0.0f;
  part_sf->sms_unified_prune_horz = 0;
  part_sf->sms_unified_prune_vert = 0;
  part_sf->end_part_search_after_consec_failures = 0;
  part_sf->ext_recur_depth_level = 0;
  part_sf->uneven_4way_recur_depth_level = 0;
  part_sf->prune_rect_with_split_depth = 0;
  part_sf->wet_static_256_nearmv_only = 0;
  part_sf->prune_part_h_with_partition_boundary = 0;
  part_sf->ext_part_h_subblock_rd_early_term = 0;
  part_sf->inter_sdp_fast_method_level = 0;
  part_sf->prune_part_with_neighbor_boundaries = 0;
  part_sf->skip_revisit_by_rd_bound = 0;
  part_sf->prune_inter_modes_by_none_part = 0;
#if CONFIG_ML_PART_SPLIT
  part_sf->prune_split_with_ml = 0;
  part_sf->prune_none_with_ml = 0;
  part_sf->prune_split_ml_level = -2;  // default pruning
  part_sf->prune_split_ml_level_inter = -1;
  part_sf->remove_qp_restriction_with_ml = 0;
#endif  // CONFIG_ML_PART_SPLIT
  part_sf->disable_ext_partitions = false;
  part_sf->disable_uneven_4way_partitions = false;

  part_sf->disable_extended_sdp = false;
  part_sf->prune_by_struct_orient = 0;
  part_sf->ml_post_none_early_term_thresh = 0;
  part_sf->prune_rect_split_by_rd = 0;
}

static AVM_INLINE void init_mv_sf(MV_SPEED_FEATURES *mv_sf) {
  mv_sf->full_pixel_search_level = 0;
  mv_sf->auto_mv_step_size = 0;
  mv_sf->exhaustive_searches_thresh = 0;
  mv_sf->prune_mesh_search = 0;
  mv_sf->reduce_search_range = 0;
  mv_sf->skip_second_best_subpel = 0;
  mv_sf->predict_repeated_newmv = 0;
  mv_sf->newmv_drl_search_limit = 0;
  mv_sf->search_method = NSTEP;
  mv_sf->simple_motion_subpel_force_stop = EIGHTH_PEL;
  mv_sf->subpel_force_stop = EIGHTH_PEL;
  mv_sf->subpel_iters_per_step = 2;
  mv_sf->subpel_search_method = SUBPEL_TREE;
  mv_sf->subpel_search_type = USE_8_TAPS;
  mv_sf->use_bsize_dependent_search_method = 0;
  mv_sf->use_fullpel_costlist = 0;
  mv_sf->use_downsampled_sad = 0;
  mv_sf->warp_search_method = WARP_SEARCH_SQUARE;
  mv_sf->warp_search_method_sec_ref = WARP_SEARCH_SQUARE;
  mv_sf->warp_search_iters = 8;
  mv_sf->warp_mv_refine_early_term = false;
  mv_sf->fast_motion_estimation_on_block_256 = 0;
  mv_sf->fast_mv_search = 0;
}

static AVM_INLINE void init_flexmv_sf(
    FLEXMV_PRECISION_SPEED_FEATURES *flexmv_sf) {
  flexmv_sf->do_not_search_4_pel_precision = 0;
  flexmv_sf->do_not_search_8_pel_precision = 0;
  flexmv_sf->terminate_early_4_pel_precision = 0;
  flexmv_sf->skip_similar_ref_mv = 0;
  flexmv_sf->skip_repeated_newmv_low_prec = 0;
  flexmv_sf->fast_mv_refinement = 0;
  flexmv_sf->fast_motion_search_low_precision = 0;
  flexmv_sf->prune_mv_prec_using_best_mv_prec_so_far = 0;
  flexmv_sf->prune_non_one_pel_mv_using_best_mv_prec = 0;
}

static AVM_INLINE void init_inter_sf(INTER_MODE_SPEED_FEATURES *inter_sf) {
  av2_zero(inter_sf->inter_cand_funnel);
  inter_sf->disable_tip = 0;
  inter_sf->enable_six_param_warp_in_winner_mode = 0;
  inter_sf->enable_six_param_warp_in_winner_mode_by_tid = 0;
  inter_sf->enable_four_param_warp_in_winner_mode = 0;
  inter_sf->enable_interintra_in_winner_mode = 0;
  inter_sf->fast_warp_delta_decoupled_search = 0;
  inter_sf->early_term_warp_delta_refine = false;
  inter_sf->comp_inter_joint_search_thresh = BLOCK_4X4;
  inter_sf->adaptive_rd_thresh = 0;
  inter_sf->model_based_post_interp_filter_breakout = 0;
  inter_sf->skip_temporary_pred_for_opfl = 0;
  inter_sf->prune_opfl = 0;
  inter_sf->enable_warp_inter_intra_in_winner = 0;
  inter_sf->prune_cwp_search = 0;
  inter_sf->alt_ref_search_fp = 0;
  inter_sf->disable_switchable_refinemv = 0;
  inter_sf->reduce_comp_refs = 0;
  inter_sf->reduce_max_drl_refmvs = 0;
  inter_sf->dry_pass_mv_prec_from_top = 0;
  inter_sf->dry_pass_ref_mv_set_cap = 0;
  inter_sf->disable_skip_mode_in_dry_pass = false;
  inter_sf->selective_ref_frame = 0;
  inter_sf->prune_newmv_modes_using_prior_rd = 0;
  inter_sf->share_motion_mode_prune_pool = 0;
  inter_sf->full_pool_inter_mode_prune_top = 0;
  inter_sf->dry_pass_inter_mode_prune_top = 0;
  inter_sf->wet_pass_inter_mode_prune_top = 0;
  inter_sf->prune_ref_frames = 0;
  inter_sf->prune_ref_setup_and_warpmv = false;
  inter_sf->prune_subblock_ref_frames = 0;
  inter_sf->disable_wedge_search_var_thresh = 0;
  inter_sf->fast_wedge_sign_estimate = 0;
  inter_sf->prune_wedge_pred_diff_based = 0;
  inter_sf->wedge_error_bound_thresh = 0;
  inter_sf->wedge_mask_thresh = 0;
  inter_sf->wedge_num_candidates = 0;
  inter_sf->reuse_inter_intra_mode = 0;
  inter_sf->disable_sb_level_coeff_cost_upd = 0;
  inter_sf->disable_sb_level_mv_cost_upd = 0;
  inter_sf->prune_inter_modes_based_on_tpl = 0;
  inter_sf->prune_comp_search_by_single_result = 0;
  inter_sf->skip_repeated_ref_mv = 0;
  inter_sf->skip_repeated_newmv = 0;
  inter_sf->skip_eval_intrabc_in_inter_frame = 0;
  inter_sf->skip_repeated_full_newmv = 0;
  inter_sf->inter_mode_rd_model_estimation = 0;
  inter_sf->prune_compound_using_single_ref = 0;
  inter_sf->skip_amvd_new_near_near_new_modes = 0;
  inter_sf->skip_near_new_mv_modes = 0;
  inter_sf->skip_compound_prune_top_refs_num_ref0 = 0;
  inter_sf->skip_compound_prune_top_refs_num_ref1 = 0;
  inter_sf->prune_refinemv_by_ref_idx = 0;
  inter_sf->prune_interintra_by_ref_idx = 0;
  inter_sf->disable_interintra = false;
  inter_sf->prune_warp_delta_by_ref_idx = 0;
  inter_sf->prune_warp_delta_modes = 0;
  inter_sf->prune_warp_extend_sse_pct = 0;
  inter_sf->prune_comp_using_best_single_mode_ref = 0;
  inter_sf->prune_mode_search_simple_translation = 0;
  inter_sf->prune_comp_type_by_comp_avg = 0;
  inter_sf->disable_interinter_wedge_newmv_search = 0;
  inter_sf->prune_motion_mode_level = 0;
  inter_sf->mvd_sign_derive_prune_level = 0;
  inter_sf->prune_comp_type_by_model_rd = 0;
  inter_sf->perform_best_rd_based_gating_for_chroma = 0;
  inter_sf->disable_interinter_wedge = 0;
  inter_sf->disable_onesided_comp = false;
  inter_sf->enable_skip_mode_wet_pass_ld = false;
  inter_sf->prune_ref_mv_idx_search = 0;
  inter_sf->ref_mv_idx_mask_use_best_rd = false;
  inter_sf->prune_warped_prob_thresh = 0;
  inter_sf->txfm_rd_gate_level = 0;
  inter_sf->prune_inter_modes_if_skippable = 0;
  inter_sf->disable_masked_comp = 0;
  inter_sf->skip_mode_eval_based_on_rate_cost = 0;
  inter_sf->reuse_erp_mode_flag = 0;
  inter_sf->prune_warpmv_prob_thresh = 32;
  inter_sf->dry_pass_skip_warp_min_pyr_level = 0;
  inter_sf->dry_pass_prune_tip = 0;
  inter_sf->prune_amvd_newmv = 0;
  inter_sf->prune_amvd = false;
  inter_sf->enable_enhanced_inter_mode_cache_reuse = 0;
  inter_sf->prune_comp_mode_eval_using_est_rd = false;
  inter_sf->prune_warp_newmv_ref_mv_idx = false;
  inter_sf->enable_fast_bawp = 0;
  inter_sf->prune_bawp_by_gop_usage = 0;
  inter_sf->disable_bawp = 0;
  inter_sf->disable_bawp_non_boosted = 0;
  inter_sf->limit_max_ref_mv_idx_lvl = 0;
  inter_sf->prune_drl_candidates = 0;
  inter_sf->limit_single_ref_mv_idx = 0;
  inter_sf->reuse_mv_for_warp_newmv = 0;
  inter_sf->skip_amvd_search_in_dry_pass = false;
  inter_sf->inter_cand_gate_level = 0;
}

static AVM_INLINE void init_interp_sf(INTERP_FILTER_SPEED_FEATURES *interp_sf) {
  interp_sf->use_interp_filter = 0;
  interp_sf->skip_model_rd_uv = 0;
}

static AVM_INLINE void init_intra_sf(INTRA_MODE_SPEED_FEATURES *intra_sf) {
  intra_sf->skip_intra_in_interframe = 1;
  intra_sf->intra_pruning_with_hog = 0;
  intra_sf->intra_pruning_with_mlp = 0;
  intra_sf->intra_mode_prune_top = TOP_INTRA_MODEL_COUNT;
  intra_sf->wet_pass_intra_mode_prune_top = 0;
  intra_sf->src_var_thresh_intra_skip = 1;
  intra_sf->prune_palette_search_level = 0;
  intra_sf->disable_palette = false;
  intra_sf->allow_palette_luma = false;
  intra_sf->reuse_uv_mode_rd_info = false;
  intra_sf->uv_mode_rank_skip_cctx = false;
  intra_sf->uv_search_luma_bound = false;
  intra_sf->uv_search_rd_bound_alpha16 = 0;
  intra_sf->reuse_uv_cfl_search = 0;
  intra_sf->include_dip_for_top_n_model_rd_pruning = false;
  intra_sf->skip_intra_dip_search = false;
  intra_sf->intrabc_max_rd_cands = -1;
  intra_sf->intrabc_skip_int_qtr_rd = false;
  intra_sf->reuse_intra_mode_cache_on_revisit = false;

  intra_sf->disable_smooth_intra = 0;
}

static AVM_INLINE void init_tx_sf(TX_SPEED_FEATURES *tx_sf) {
  tx_sf->model_based_prune_tx_search_level = 0;
  tx_sf->tx_type_search.prune_2d_txfm_mode = TX_TYPE_PRUNE_1;
  tx_sf->tx_type_search.use_skip_flag_prediction = 1;
  tx_sf->tx_type_search.use_reduced_intra_txset = 0;
  tx_sf->use_tx_result_cache = 0;
  tx_sf->tx_type_search.skip_tx_search = 0;
  tx_sf->tx_type_search.eob_adapt_skip_tx_search = false;
  tx_sf->tx_type_search.skip_tx_search_max_eob = 1024;
  tx_sf->tx_type_search.disable_inter_ist = false;
  tx_sf->tx_type_search.prune_tx_type_using_stats = 0;
  tx_sf->tx_type_search.winner_mode_tx_type_pruning = 0;
  tx_sf->tx_size_search_method = USE_FULL_RD;
  tx_sf->skip_pixel_dist_calc_using_tx_dist = false;
  tx_sf->adaptive_tx_type_search_idx = 0;
  tx_sf->adaptive_tx_partition_type_search_idx = 0;
  tx_sf->prune_tx_rd_eval_sec_tx_sse = false;
  tx_sf->use_largest_tx_size_for_small_bsize = false;
  tx_sf->restrict_tx_partition_type_search = 0;
  tx_sf->prune_inter_tx_part_rd_eval = false;
  tx_sf->enable_tx_partition = true;
  tx_sf->enable_adaptive_tx_search_level = false;
  tx_sf->enable_trellis_deadzone_boost = false;
  tx_sf->delay_trellis_start = false;
  tx_sf->prune_intra_ist_stx_by_zero_eob = false;
  tx_sf->prune_tx_part_stationarity = false;
  tx_sf->disable_cctx_dry_pass = false;
  tx_sf->prune_tx_search_by_pre_rd = 0;
  tx_sf->prune_inter_ist_by_dct_rd = false;
}

static AVM_INLINE void init_rd_sf(RD_CALC_SPEED_FEATURES *rd_sf,
                                  const AV2EncoderConfig *oxcf) {
  const int enable_trellis_quant = oxcf->algo_cfg.enable_trellis_quant;
  if (enable_trellis_quant == 3) {
    rd_sf->optimize_coefficients = !is_lossless_requested(&oxcf->rc_cfg)
                                       ? NO_ESTIMATE_YRD_TRELLIS_OPT
                                       : NO_TRELLIS_OPT;
  } else if (enable_trellis_quant == 2) {
    rd_sf->optimize_coefficients = !is_lossless_requested(&oxcf->rc_cfg)
                                       ? FINAL_PASS_TRELLIS_OPT
                                       : NO_TRELLIS_OPT;
  } else if (enable_trellis_quant == 1) {
    if (is_lossless_requested(&oxcf->rc_cfg)) {
      rd_sf->optimize_coefficients = NO_TRELLIS_OPT;
    } else {
      rd_sf->optimize_coefficients = FULL_TRELLIS_OPT;
    }
  } else if (enable_trellis_quant == 0) {
    rd_sf->optimize_coefficients = NO_TRELLIS_OPT;
  } else {
    assert(0 && "Invalid enable_trellis_quant value");
  }
  rd_sf->use_mb_rd_hash = 1;
  rd_sf->disable_tcq = 0;
  rd_sf->tx_domain_dist_level = 0;
  rd_sf->tx_domain_dist_thres_level = 0;
  rd_sf->perform_coeff_opt = 0;
  rd_sf->perform_coeff_opt_based_on_satd = 0;
  rd_sf->enable_tcq_coeff_opt_threshold = false;
}

static AVM_INLINE void init_winner_mode_sf(
    WINNER_MODE_SPEED_FEATURES *winner_mode_sf) {
  winner_mode_sf->motion_mode_for_winner_cand = 0;
  winner_mode_sf->disable_multiway_tx_part_in_rough_mode = 0;
  winner_mode_sf->enable_winner_mode_for_use_tx_domain_dist = 0;
  winner_mode_sf->multi_winner_mode_type = 0;
  winner_mode_sf->dc_blk_pred_level = 0;
}

static AVM_INLINE void init_lpf_sf(LOOP_FILTER_SPEED_FEATURES *lpf_sf) {
  lpf_sf->disable_loop_restoration_chroma = 0;
  lpf_sf->lpf_pick = LPF_PICK_FROM_FULL_IMAGE;
  lpf_sf->cdef_pick_method = CDEF_FULL_SEARCH;
  lpf_sf->disable_lr_frame = 0;
  lpf_sf->disable_ccso_frame = 0;
  lpf_sf->disable_lf_sub_pu = 0;
  lpf_sf->wienerns_refine_iters = 2;
  lpf_sf->enable_deblock_for_partition_search = 0;
  // Off by default: keep full RU-size search for all pyramid levels.
  lpf_sf->reduce_lr_unit_size_by_pyr = 0;
  lpf_sf->reduce_lr_unit_size_by_pyr_drop_low = 0;
  lpf_sf->skip_wienerns_frame_filter_rounding = 0;
  lpf_sf->wienerns_fast_frame_filter_opt = 0;
  lpf_sf->wienerns_switchable_opt = 0;
  lpf_sf->wienerns_stat_class_search = 0;
  lpf_sf->wienerns_stat_merge_eval = 0;
  lpf_sf->reduce_lr_unit_size_drop_high_level = 3;
  lpf_sf->enable_cdef_mt = 1;
  lpf_sf->enable_ccso_mt = 1;
  lpf_sf->gdf_prune_qp_cands = 0;
  lpf_sf->ccso_reuse_bo_class_stats = 0;
  lpf_sf->enable_lr_mt = 1;
  lpf_sf->enable_gdf_mt = 1;
  lpf_sf->ccso_terminate_search_luma_pass_count = 0;
  lpf_sf->ccso_terminate_search_chroma_pass_count = 0;
  lpf_sf->ccso_eo_band_mask = 15;
  lpf_sf->ccso_dist_from_stats = 1;
  lpf_sf->skip_cdef_min_skip_area_pct = 0;
  lpf_sf->skip_ccso_lr_min_skip_area_pct = 0;
}

static void av2_disable_ml_based_transform_sf(TX_SPEED_FEATURES *const tx_sf) {
  tx_sf->tx_type_search.prune_2d_txfm_mode = TX_TYPE_PRUNE_0;
}

static void av2_disable_ml_based_partition_sf(
    PARTITION_SPEED_FEATURES *const part_sf) {
  part_sf->ml_early_term_after_part_split_level = 0;
  part_sf->auto_max_partition_based_on_simple_motion = NOT_IN_USE;
  part_sf->simple_motion_search_split = 0;
  part_sf->simple_motion_search_early_term_none = 0;
#if CONFIG_ML_PART_SPLIT
  part_sf->prune_split_with_ml = 0;
  part_sf->prune_none_with_ml = 0;
  part_sf->prune_split_ml_level = -1;
  part_sf->prune_split_ml_level_inter = -1;
#endif
}

static AVM_INLINE void init_lc_sf(LC_DEC_SPEED_FEATURES *lc_sf) {
  lc_sf->enable_partition_size_bias = 0;
  lc_sf->bias_against_cdef = 0;
  lc_sf->use_less_lr = 0;
  lc_sf->skip_loop_filter_based_on_error = 0;
  lc_sf->skip_plane_ccso = 0;
}

static AVM_INLINE void init_rt_sf(REALTIME_SPEED_FEATURES *rt_sf) {
  rt_sf->use_nonrd_partition = 0;
  rt_sf->prune_intra_mode_in_interframe = 0;
  rt_sf->source_metrics_sb = 0;
  rt_sf->disable_primary_ref_frame_search = 0;
  rt_sf->check_scene_detection = 0;
  rt_sf->overshoot_detection_cbr = NO_DETECTION;
  rt_sf->estimate_motion_for_var_based_partition = 0;
  rt_sf->prune_intrabc_on_keyframe = 0;
  rt_sf->rtc_enable_bru = 0;
  rt_sf->rtc_use_lt_ref = 0;
  rt_sf->use_nonrd_pickmode = 0;
  rt_sf->hybrid_intra_pickmode_nonrd = false;
  rt_sf->nonrd_preserve_sec_ref_zeromv = 0;
  rt_sf->use_color_sensitivity_nonrd = 0;
  rt_sf->skip_newmv_flat_blocks_screen_nonrd = 0;
  rt_sf->split_for_chroma_detail = false;
  rt_sf->motion_part_refine_nonrd = false;
  rt_sf->nonrd_winner_inter_tx_search = 0;
  rt_sf->nonrd_reduced_inter_tx_set = 0;
  rt_sf->nonrd_prune_inter_ac_var = 0;
  rt_sf->use_comp_ref_nonrd = 0;
  rt_sf->use_comp_ref_rd = 0;
}

static AVM_INLINE void set_erp_speed_features_framesize_dependent(
    AV2_COMP *cpi) {
  SPEED_FEATURES *const sf = &cpi->sf;
  const AV2_COMMON *const cm = &cpi->common;
  const int eff_min = get_sf_min_side(cpi);
#if CONFIG_ML_PART_SPLIT
  const int is_4k_or_larger = eff_min >= 2160;
#endif  // CONFIG_ML_PART_SPLIT
  const int is_1080p_or_larger = eff_min >= 1080;
  const int is_720p_or_lesser = eff_min <= 720;
  const int is_270p_or_lesser = eff_min <= 270;

  if (is_1080p_or_larger) {
    sf->part_sf.partition_search_breakout_dist_thr = (1 << 22) + (1 << 21);
  } else {
    sf->part_sf.partition_search_breakout_dist_thr = (1 << 22);
  }
  const int is_720p_or_larger = eff_min >= 720;
  if (is_720p_or_larger) {
    sf->part_sf.prune_rect_with_split_depth = 1;
  }
  sf->part_sf.partition_search_breakout_rate_thr = 100;
#if CONFIG_ML_PART_SPLIT
  if (is_4k_or_larger) {
    sf->part_sf.prune_split_ml_level = 1;
  } else if (is_1080p_or_larger) {
    sf->part_sf.prune_split_ml_level = 1;
  } else if (is_720p_or_larger) {
    sf->part_sf.prune_split_ml_level = 0;
    sf->part_sf.prune_none_with_ml = 0;
  } else {
    sf->part_sf.prune_none_with_ml = 0;
  }
  // The harsh 1080p level was tuned together with
  // remove_qp_restriction_with_ml, so speed 1 drops it where it keeps the
  // speed-0 QP band (every 1080p frame).
  const bool use_harsh_inter_ml =
      (is_4k_or_larger && (cpi->speed == 3 || cpi->speed == 5)) ||
      (is_1080p_or_larger && !is_4k_or_larger &&
       (cpi->speed >= 1 && cpi->speed <= 4) &&
       !speed1_keeps_speed0_search(cpi, cpi->speed));
  sf->part_sf.prune_split_ml_level_inter =
      sf->part_sf.prune_none_with_ml ? -1 : (use_harsh_inter_ml ? 1 : 0);
#endif  // CONFIG_ML_PART_SPLIT

  const int is_2160p_or_larger = eff_min >= 2160;
  if (cpi->speed >= 1) {
    if (is_720p_or_lesser && !cpi->is_screen_content_type) {
      sf->part_sf.simple_motion_search_early_term_none =
          cm->current_frame.pyramid_level > 4 ? 1 : 0;
    }
#if CONFIG_ML_PART_SPLIT
    sf->part_sf.remove_qp_restriction_with_ml =
        !speed1_keeps_speed0_search(cpi, cpi->speed);
#endif  // CONFIG_ML_PART_SPLIT
  }

  if (cpi->speed >= 3) {
    if (is_270p_or_lesser) {
      // For small resolutions, this speed feature has a large coding loss.
      sf->part_sf.prune_part_with_neighbor_boundaries = 0;
    }
  }

  if (cpi->speed == 3 || (cpi->speed == 4 && !is_2160p_or_larger)) {
    if (is_1080p_or_larger) {
      sf->part_sf.prune_rect_with_split_depth = 2;
    }
  }

  if (cpi->speed >= 4) {
    sf->part_sf.simple_motion_search_early_term_none = 1;
  }

  if (cpi->speed >= 5) {
    if (is_1080p_or_larger) {
      sf->part_sf.prune_rect_with_split_depth = 3;
    }
  }
}

void av2_set_speed_features_framesize_dependent(AV2_COMP *cpi, int speed) {
  SPEED_FEATURES *const sf = &cpi->sf;
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  const int is_270p_or_lesser =
      AVMMIN(cpi->common.width, cpi->common.height) <= 270;

  if (oxcf->mode == GOOD) {
    set_good_speed_feature_framesize_dependent(cpi, sf, speed);
    // perform_coeff_opt only takes effect through
    // winner_mode_params.coeff_opt_dist_threshold, which
    // set_speed_feature_params() filled at the end of the framesize-independent
    // pass. Refresh it where the setter above changed perform_coeff_opt.
    if (speed1_keeps_speed0_search(cpi, speed)) {
      cpi->winner_mode_params.coeff_opt_dist_threshold =
          coeff_opt_dist_thresholds[sf->rd_sf.perform_coeff_opt];
    }
  } else if (oxcf->mode == REALTIME) {
    set_rt_speed_features_framesize_dependent(cpi, sf, speed);
  }

  // This is only used in motion vector unit test.
  if (cpi->oxcf.unit_test_cfg.motion_vector_unit_test == 1)
    cpi->mv_search_params.find_fractional_mv_step = av2_return_max_sub_pixel_mv;
  else if (cpi->oxcf.unit_test_cfg.motion_vector_unit_test == 2)
    cpi->mv_search_params.find_fractional_mv_step = av2_return_min_sub_pixel_mv;

  if (oxcf->part_cfg.disable_ml_partition_speed_features)
    av2_disable_ml_based_partition_sf(&sf->part_sf);

  if (oxcf->txfm_cfg.disable_ml_transform_speed_features)
    av2_disable_ml_based_transform_sf(&sf->tx_sf);

  if (oxcf->txfm_cfg.enable_tx_partition == 0) {
    sf->tx_sf.enable_tx_partition = false;
  }

  if (!cpi->seq_params_locked) {
    unsigned int max_ratio = oxcf->part_cfg.max_partition_aspect_ratio;
    if (speed >= 5 && !cpi->is_screen_content_type && !is_270p_or_lesser) {
      max_ratio = AVMMIN(max_ratio, 4U);
    }
    cpi->common.seq_params.max_pb_aspect_ratio_log2_m1 =
        max_ratio == 2 ? 0 : (max_ratio == 4 ? 1 : 2);
    cpi->common.seq_params.enable_uneven_4way_partitions =
        oxcf->part_cfg.enable_uneven_4way_partitions &&
        !sf->part_sf.disable_uneven_4way_partitions;
    cpi->common.seq_params.enable_masked_compound &=
        !sf->inter_sf.disable_masked_comp;
  }
}

static AVM_INLINE void set_erp_speed_features(AV2_COMP *cpi) {
  SPEED_FEATURES *const sf = &cpi->sf;
  const AV2_COMMON *const cm = &cpi->common;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int boosted = frame_is_boosted(cpi);
  const int is_boosted_arf2_bwd_type =
      boosted || gf_group->update_type[gf_group->index] == INTNL_ARF_UPDATE;
  const size_t num_pixels = cm->width * cm->height;
  // TODO(jinzhaoipc@google.com): Make sure this is aligned with the new size
  // categories post-v6
  const bool is_1080p_or_larger = num_pixels > (1366 * 768);

  sf->part_sf.prune_part_h_with_partition_boundary = true;
  sf->part_sf.adaptive_partition_search_order = true;
  // Skip tx partition search for block_sizes smaller than or equal to
  // BLOCK_16X16 on inter frames for 1080p or larger resolution
  sf->tx_sf.use_largest_tx_size_for_small_bsize = is_1080p_or_larger;
  // TODO(chiyotsai@google.com): This speed feature causes large regression
  // on b2 testset. Disable this for now until we figure out how to avoid
  // the loss.
  // sf->part_sf.end_part_search_after_consec_failures = 1;
  sf->part_sf.prune_part_4b_with_part_4a = 1;
  sf->part_sf.prune_ext_part_with_part_rect = 1;
  sf->part_sf.prune_part_4_horz_or_vert = 1;
  sf->part_sf.prune_part_4_with_part_3 = 1;
  sf->part_sf.prune_ext_part_with_part_none = 1;
  sf->inter_sf.prune_ref_frames = (boosted || cpi->is_screen_content_type)
                                      ? 0
                                      : (is_boosted_arf2_bwd_type ? 1 : 2);
  sf->inter_sf.reuse_erp_mode_flag =
      (REUSE_PARTITION_MODE_FLAG | REUSE_INTERFRAME_FLAG);
  sf->part_sf.prune_rect_with_none_rd = 1;

  if (cpi->speed >= 1) {
    sf->part_sf.ml_early_term_after_part_split_level = 2;
  }

  if (cpi->speed >= 3) {
    sf->part_sf.prune_part_with_neighbor_boundaries = 1;
    sf->part_sf.ext_recur_depth_level =
        cm->current_frame.pyramid_level > 3 ? 1 : 0;
    if (frame_is_intra_only(cm) || av2_wants_two_pass_partition(&cpi->oxcf)) {
      sf->part_sf.ext_recur_depth_level = 2;
    }
    sf->part_sf.prune_ext_part_with_part_none = 2;
    sf->part_sf.prune_ext_part_with_part_rect = 2;
    sf->part_sf.prune_part_h_with_partition_boundary = 2;
    sf->part_sf.ext_part_h_subblock_rd_early_term = 1;
  }

  if (cpi->speed >= 4) {
    sf->part_sf.simple_motion_search_split = 1;
    sf->part_sf.simple_motion_search_early_term_none = 1;
  }
#if CONFIG_ML_PART_SPLIT
  // Don't work for the screen content
  if (!cpi->is_screen_content_type) {
    sf->part_sf.prune_split_with_ml =
        !!(cpi->oxcf.part_cfg.use_ml_erp_pruning & 2);
    // Only using NONE-pruning in RA
    sf->part_sf.prune_none_with_ml =
        !!(cpi->oxcf.part_cfg.use_ml_erp_pruning & 4) &&
        cpi->oxcf.gf_cfg.lag_in_frames > 0;
    if (!sf->part_sf.prune_none_with_ml)
      sf->part_sf.prune_split_ml_level_inter = 0;
  }
#endif  // CONFIG_ML_PART_SPLIT
}

// Set the mesh patterns of the exhaustive motion search for the speed.
static void set_mesh_patterns(SPEED_FEATURES *sf, int speed) {
  const int mesh_speed = AVMMIN(speed, MAX_MESH_SPEED);
  for (int i = 0; i < MAX_MESH_STEP; ++i) {
    sf->mv_sf.mesh_patterns[i].range =
        good_quality_mesh_patterns[mesh_speed][i].range;
    sf->mv_sf.mesh_patterns[i].interval =
        good_quality_mesh_patterns[mesh_speed][i].interval;
  }

  // Update the mesh pattern of exhaustive motion search for intraBC
  // Though intraBC mesh pattern is populated for all frame types, it is used
  // only for intra frames of screen contents
  for (int i = 0; i < MAX_MESH_STEP; ++i) {
    sf->mv_sf.intrabc_mesh_patterns[i].range =
        intrabc_mesh_patterns[mesh_speed][i].range;
    sf->mv_sf.intrabc_mesh_patterns[i].interval =
        intrabc_mesh_patterns[mesh_speed][i].interval;
  }
}

// Set the subpel search function and the winner mode parameters from the
// speed features.
static void set_speed_feature_params(AV2_COMP *cpi) {
  WinnerModeParams *const winner_mode_params = &cpi->winner_mode_params;
  const SPEED_FEATURES *const sf = &cpi->sf;
  MotionVectorSearchParams *const mv_search_params = &cpi->mv_search_params;
  if (sf->mv_sf.subpel_search_method == SUBPEL_TREE) {
    mv_search_params->find_fractional_mv_step = av2_find_best_sub_pixel_tree;
  } else if (sf->mv_sf.subpel_search_method == SUBPEL_TREE_PRUNED) {
    mv_search_params->find_fractional_mv_step =
        av2_find_best_sub_pixel_tree_pruned;
  } else if (sf->mv_sf.subpel_search_method == SUBPEL_TREE_PRUNED_MORE) {
    mv_search_params->find_fractional_mv_step =
        av2_find_best_sub_pixel_tree_pruned_more;
  } else if (sf->mv_sf.subpel_search_method == SUBPEL_TREE_PRUNED_EVENMORE) {
    mv_search_params->find_fractional_mv_step =
        av2_find_best_sub_pixel_tree_pruned_evenmore;
  }

  // This is only used in motion vector unit test.
  if (cpi->oxcf.unit_test_cfg.motion_vector_unit_test == 1)
    mv_search_params->find_fractional_mv_step = av2_return_max_sub_pixel_mv;
  else if (cpi->oxcf.unit_test_cfg.motion_vector_unit_test == 2)
    mv_search_params->find_fractional_mv_step = av2_return_min_sub_pixel_mv;

  // assert ensures that tx_domain_dist_level is accessed correctly
  assert(cpi->sf.rd_sf.tx_domain_dist_thres_level >= 0 &&
         cpi->sf.rd_sf.tx_domain_dist_thres_level < 3);
  memcpy(winner_mode_params->tx_domain_dist_threshold,
         tx_domain_dist_thresholds[cpi->sf.rd_sf.tx_domain_dist_thres_level],
         sizeof(winner_mode_params->tx_domain_dist_threshold));

  assert(cpi->sf.rd_sf.tx_domain_dist_level >= 0 &&
         cpi->sf.rd_sf.tx_domain_dist_level < 3);
  memcpy(winner_mode_params->use_transform_domain_distortion,
         tx_domain_dist_types[cpi->sf.rd_sf.tx_domain_dist_level],
         sizeof(winner_mode_params->use_transform_domain_distortion));

  // assert ensures that coeff_opt_dist_thresholds is accessed correctly
  assert(cpi->sf.rd_sf.perform_coeff_opt >= 0 &&
         cpi->sf.rd_sf.perform_coeff_opt < 6);
  winner_mode_params->coeff_opt_dist_threshold =
      coeff_opt_dist_thresholds[cpi->sf.rd_sf.perform_coeff_opt];

  // assert ensures that coeff_opt_satd_thresholds is accessed correctly
  assert(cpi->sf.rd_sf.perform_coeff_opt_based_on_satd >= 0 &&
         cpi->sf.rd_sf.perform_coeff_opt_based_on_satd < 3);
  winner_mode_params->coeff_opt_satd_threshold =
      coeff_opt_satd_thresholds[cpi->sf.rd_sf.perform_coeff_opt_based_on_satd];

  // assert ensures that predict_skip_levels is accessed correctly
  assert(cpi->sf.tx_sf.tx_type_search.use_skip_flag_prediction >= 0 &&
         cpi->sf.tx_sf.tx_type_search.use_skip_flag_prediction < 3);
  memcpy(winner_mode_params->skip_txfm_level,
         predict_skip_levels[cpi->sf.tx_sf.tx_type_search
                                 .use_skip_flag_prediction],
         sizeof(winner_mode_params->skip_txfm_level));

  memcpy(winner_mode_params->predict_dc_level,
         predict_dc_levels[cpi->sf.winner_mode_sf.dc_blk_pred_level],
         sizeof(winner_mode_params->predict_dc_level));
}

void av2_set_speed_features_framesize_independent(AV2_COMP *cpi, int speed) {
  SPEED_FEATURES *const sf = &cpi->sf;
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;

  init_hl_sf(&sf->hl_sf);
  init_tpl_sf(&sf->tpl_sf);
  init_gm_sf(&sf->gm_sf);
  init_part_sf(&sf->part_sf);
  init_mv_sf(&sf->mv_sf);
  init_inter_sf(&sf->inter_sf);
  init_interp_sf(&sf->interp_sf);
  init_intra_sf(&sf->intra_sf);
  init_tx_sf(&sf->tx_sf);
  init_rd_sf(&sf->rd_sf, oxcf);
  init_winner_mode_sf(&sf->winner_mode_sf);
  init_lpf_sf(&sf->lpf_sf);
  init_flexmv_sf(&sf->flexmv_sf);
  init_lc_sf(&sf->lc_sf);
  init_rt_sf(&sf->rt_sf);

  if (oxcf->mode == GOOD) {
    set_good_speed_features_framesize_independent(cpi, sf, speed);
    if (cpi->oxcf.gf_cfg.lag_in_frames == 0) {
      set_good_speed_features_lowdelay_framesize_independent(cpi, sf, speed);
    }
  } else if (oxcf->mode == REALTIME) {
    set_rt_speed_features_framesize_independent(cpi, sf, speed);
  }

  if (oxcf->mode == GOOD && cpi->oxcf.enable_low_complexity_decode) {
    // TODO (yunqingwang): LC speed features are added below.
    set_good_speed_features_lc_dec_framesize_independent(cpi, sf);

    // Adjust sequence flags for LC decode mode.
    if (!cpi->seq_params_locked) {
      SequenceHeader *const seq = &cpi->common.seq_params;
      seq->enable_mv_traj = seq->single_picture_header_flag
                                ? 0
                                : cpi->oxcf.tool_cfg.enable_mv_traj;
      seq->enable_gdf = cpi->oxcf.tool_cfg.enable_gdf;
      seq->enable_tip_refinemv = cpi->oxcf.tool_cfg.enable_tip_refinemv;
      seq->order_hint_info.reduced_ref_frame_mvs_mode =
          seq->single_picture_header_flag
              ? 0
              : cpi->oxcf.tool_cfg.reduced_ref_frame_mvs_mode;

      seq->enable_opfl_refine = seq->single_picture_header_flag
                                    ? AVM_OPFL_REFINE_NONE
                                    : cpi->oxcf.tool_cfg.enable_opfl_refine;
      seq->enable_mhccp = cpi->oxcf.intra_mode_cfg.enable_mhccp;
      seq->enable_lf_sub_pu = seq->single_picture_header_flag
                                  ? 0
                                  : cpi->oxcf.tool_cfg.enable_lf_sub_pu;
      seq->enable_cdef_on_skip_txfm =
          seq->single_picture_header_flag
              ? CDEF_ON_SKIP_TXFM_ADAPTIVE
              : cpi->oxcf.tool_cfg.enable_cdef_on_skip_txfm;
    }
  }

  if (!cpi->seq_params_locked) {
    cpi->common.seq_params.enable_tip_refinemv =
        cpi->oxcf.tool_cfg.enable_tip_refinemv;
    // Put the TIP flags back to their configured values (the formula is
    // the one in init_seq_coding_tools()) when disable_tip is off: the
    // speed features are first set in av2_create_compressor(), before the
    // screen content detector has run, so the flags may already have been
    // cleared when the detector later clears disable_tip.
    if (sf->inter_sf.disable_tip) {
      cpi->common.seq_params.enable_tip = 0;
      cpi->common.seq_params.enable_tip_hole_fill = 0;
      cpi->common.seq_params.enable_tip_refinemv = 0;
    } else {
      cpi->common.seq_params.enable_tip =
          cpi->common.seq_params.single_picture_header_flag
              ? 0
              : oxcf->tool_cfg.enable_tip;
      cpi->common.seq_params.enable_tip_hole_fill =
          cpi->common.seq_params.enable_tip != 0;
    }

    if (sf->part_sf.disable_extended_sdp) {
      cpi->common.seq_params.enable_extended_sdp = 0;
    }
    const bool is_scc = cpi->is_screen_content_type ||
                        cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN ||
                        cpi->common.seq_params.force_screen_content_tools == 1;
    if (is_scc) {
      cpi->common.seq_params.enable_ext_partitions =
          oxcf->part_cfg.enable_ext_partitions;
      sf->part_sf.disable_ext_partitions =
          !oxcf->part_cfg.enable_ext_partitions;
    } else {
      cpi->common.seq_params.enable_ext_partitions &=
          !sf->part_sf.disable_ext_partitions;
    }

    cpi->common.seq_params.enable_uneven_4way_partitions &=
        !sf->part_sf.disable_uneven_4way_partitions;

    if (oxcf->mode == REALTIME) {
      const int default_same_ref_compound =
          cpi->common.seq_params.single_picture_header_flag
              ? 0
              : NUM_SAME_REF_COMPOUND;
      if (speed == 7 && !is_scc) {
        cpi->common.seq_params.num_same_ref_compound = 0;
      } else {
        cpi->common.seq_params.num_same_ref_compound =
            sf->inter_sf.reduce_comp_refs ? AVMMIN(default_same_ref_compound, 1)
                                          : default_same_ref_compound;
      }
    } else if (sf->inter_sf.reduce_comp_refs) {
      cpi->common.seq_params.num_same_ref_compound =
          AVMMIN(cpi->common.seq_params.num_same_ref_compound, 1);
    }

    if (sf->intra_sf.skip_intra_dip_search) {
      cpi->common.seq_params.enable_intra_dip = 0;
    }

    if (!is_scc && sf->inter_sf.disable_bawp)
      cpi->common.seq_params.enable_bawp = 0;

    if (oxcf->tool_cfg.max_drl_refmvs == 0 &&
        !cpi->common.seq_params.single_picture_header_flag &&
        sf->inter_sf.reduce_max_drl_refmvs) {
      cpi->common.seq_params.allow_frame_max_drl_bits = 1;
    }

    if (sf->tx_sf.tx_type_search.disable_inter_ist) {
      cpi->common.seq_params.enable_inter_ist = 0;
    } else if (speed == 5) {
      cpi->common.seq_params.enable_inter_ist = oxcf->txfm_cfg.enable_inter_ist;
    }

    sync_rt_bru_seq_params(cpi);

    if (sf->inter_sf.disable_interintra) {
      cpi->common.seq_params.seq_enabled_motion_modes &= ~(1 << INTERINTRA);
    } else if (oxcf->motion_mode_cfg.seq_enabled_motion_modes &
               (1 << INTERINTRA)) {
      cpi->common.seq_params.seq_enabled_motion_modes |= (1 << INTERINTRA);
    }

    // Disable tcq modes in the sequence header when a speed feature asked
    // for it, which only realtime speed 7 and above does.
    if (sf->rd_sf.disable_tcq) {
      cpi->common.seq_params.enable_tcq = TCQ_DISABLE;
      cpi->common.features.tcq_mode = TCQ_DISABLE;
    }

    if (cpi->common.seq_params.enable_restoration)
      av2_set_seq_lr_tools_mask(&cpi->common.seq_params, oxcf);
  }

  // sf->part_sf.partition_search_breakout_dist_thr is set assuming max 64x64
  // blocks. Normalise this if the blocks are bigger.
  if (MAX_SB_SIZE_LOG2 > 6) {
    sf->part_sf.partition_search_breakout_dist_thr <<=
        2 * (MAX_SB_SIZE_LOG2 - 6);
  }

  set_mesh_patterns(sf, speed);

  // Slow quant, dct and trellis not worthwhile for first pass
  // so make sure they are always turned off.
  if (is_stat_generation_stage(cpi))
    sf->rd_sf.optimize_coefficients = NO_TRELLIS_OPT;

  // No recode or trellis for 1 pass.
  if (oxcf->pass == 0 && has_no_stats_stage(cpi))
    sf->hl_sf.recode_loop = DISALLOW_RECODE;

  set_speed_feature_params(cpi);

  if (cpi->oxcf.row_mt == 1 && (cpi->oxcf.max_threads > 1)) {
    if (sf->inter_sf.inter_mode_rd_model_estimation == 1) {
      // Revert to type 2
      sf->inter_sf.inter_mode_rd_model_estimation = 2;
    }

    // Disable the speed feature 'prune_ref_frame_for_gm_search' to achieve
    // better parallelism when number of threads available are greater than or
    // equal to maximum number of reference frames allowed for global motion.
    if (sf->gm_sf.max_ref_frames > 0 &&
        cpi->oxcf.max_threads >= sf->gm_sf.max_ref_frames)
      sf->gm_sf.prune_ref_frame_for_gm_search = 0;
  }

  // With BRU the LR and GDF filters can call avm_internal_error(), which is
  // only safe on the main thread.
  if (oxcf->max_threads <= 1 || oxcf->tool_cfg.enable_bru) {
    sf->lpf_sf.enable_lr_mt = 0;
    sf->lpf_sf.enable_gdf_mt = 0;
  }
}

static AVM_INLINE void set_erp_speed_features_qindex_dependent(AV2_COMP *cpi) {
  SPEED_FEATURES *const sf = &cpi->sf;
  const AV2_COMMON *const cm = &cpi->common;

  const int qindex_offset = MAXQ_OFFSET * (cm->seq_params.bit_depth - 8);
  const int qindex_thresh3 = 135 + qindex_offset;

  if (cpi->speed >= 1 && cpi->speed <= 2) {
    // Speed 1 skips the split search on the frames where it keeps the speed-0
    // search; speed 2 skips it on boosted frames.
    const int skip_sms_split = cpi->speed == 1
                                   ? speed1_keeps_speed0_search(cpi, cpi->speed)
                                   : frame_is_boosted(cpi);
    if (!skip_sms_split && cm->quant_params.base_qindex < qindex_thresh3) {
      sf->part_sf.simple_motion_search_split = 1;
    }
    sf->part_sf.uneven_4way_recur_depth_level = 1;
    if (frame_is_intra_only(cm) &&
        cm->quant_params.base_qindex >= qindex_thresh3)
      sf->part_sf.uneven_4way_recur_depth_level = 0;
  }
}

// Pick the two-pass superblock partition search level for this frame. This is
// the main decision point for the feature: it runs at the end of
// av2_set_speed_features_qindex_dependent(), which is the last speed-feature
// pass before av2_encode_frame(), so it sees the final frame type and qindex.
// No later speed-feature pass changes the level.
static AVM_INLINE void set_two_pass_partition_level(AV2_COMP *cpi) {
  const AV2_COMMON *const cm = &cpi->common;
  int *const level = &cpi->sf.part_sf.two_pass_partition_search;

  *level = TWO_PASS_PART_OFF;
  if (frame_is_intra_only(cm)) {
    const int qindex_8b = get_qindex_8bit_equiv(cm->quant_params.base_qindex,
                                                cm->seq_params.bit_depth);
    if (qindex_8b <= cpi->sf.part_sf.intra_two_pass_max_qindex) {
      *level = cpi->sf.part_sf.intra_two_pass_partition_search;
    }
    return;
  }

  if (av2_wants_two_pass_partition(&cpi->oxcf)) {
    *level = TWO_PASS_PART_FAST;
    return;
  }

  // The conservative level applies to GOOD mode only (REALTIME mode does not
  // use two-pass partition search).
  const int qindex_thresh = 113 + MAXQ_OFFSET * (cm->seq_params.bit_depth - 8);
  if (cpi->oxcf.mode == GOOD && AVMMIN(cm->width, cm->height) >= 1080 &&
      cm->quant_params.base_qindex <= qindex_thresh) {
    *level = TWO_PASS_PART_CONSERVATIVE;
  }
}

// Learned partition early termination after PARTITION_NONE. Set after the
// ERP overrides so that the per-speed thresholds (P x 1000) are kept.
static AVM_INLINE void set_post_none_early_term_level(AV2_COMP *cpi,
                                                      int speed) {
  static const int thresh_by_speed[8] = { 0, 2, 2, 3, 4, 5, 10, 14 };
  const AV2_COMMON *const cm = &cpi->common;
  const int min_side = AVMMIN(cm->width, cm->height);
  const int qindex_offset = MAXQ_OFFSET * (cm->seq_params.bit_depth - 8);
  const int use_sp3_thresh = speed == 4 && min_side < 2160 &&
                             cm->quant_params.base_qindex > 113 + qindex_offset;
  const int eff_speed = use_sp3_thresh ? 3 : AVMMIN(speed, 7);
  cpi->sf.part_sf.ml_post_none_early_term_thresh =
      cpi->oxcf.mode == GOOD ? thresh_by_speed[eff_speed] : 0;
  // Off on the frames where speed 1 keeps the speed-0 search, above 270p. At
  // 270p and below, turning it off cost quality on the local tests. Measured
  // on the effective short side, as speed1_keeps_speed0_search() is.
  if (speed1_keeps_speed0_search(cpi, speed) && get_sf_min_side(cpi) > 270) {
    cpi->sf.part_sf.ml_post_none_early_term_thresh = 0;
  }
  if (speed == 5) {
    const int low_q = cm->quant_params.base_qindex <= 113 + qindex_offset;
    cpi->sf.part_sf.ml_post_none_early_term_thresh =
        (!frame_is_intra_only(cm) && !frame_is_boosted(cpi) && low_q)
            ? 8
            : ((frame_is_intra_only(cm) || frame_is_boosted(cpi) ||
                cm->current_frame.pyramid_level <= 3)
                   ? 5
                   : 7);
  } else if (speed == 6) {
    cpi->sf.part_sf.ml_post_none_early_term_thresh =
        (cm->quant_params.base_qindex <= 113 + qindex_offset)
            ? 10
            : ((frame_is_intra_only(cm) || frame_is_boosted(cpi) ||
                cm->current_frame.pyramid_level <= 2)
                   ? 5
                   : 8);
  } else if (cpi->oxcf.mode == GOOD && speed == 7) {
    const int low_q = cm->quant_params.base_qindex <= 113 + qindex_offset;
    const int key_boost_p2 = frame_is_intra_only(cm) || frame_is_boosted(cpi) ||
                             cm->current_frame.pyramid_level <= 2;
    cpi->sf.part_sf.ml_post_none_early_term_thresh =
        low_q ? 14 : (key_boost_p2 ? 6 : 10);
  } else if (cpi->oxcf.mode == GOOD && speed >= 8) {
    const int low_q = cm->quant_params.base_qindex <= 113 + qindex_offset;
    const int key_boost_p2 = frame_is_intra_only(cm) || frame_is_boosted(cpi) ||
                             cm->current_frame.pyramid_level <= 2;
    if (AVMMIN(cm->width, cm->height) >= 720) {
      cpi->sf.part_sf.ml_post_none_early_term_thresh =
          av2_is_strong_scc(cpi) ? (low_q ? 20 : (key_boost_p2 ? 8 : 17))
                                 : (low_q ? 28 : (key_boost_p2 ? 10 : 25));
    } else {
      cpi->sf.part_sf.ml_post_none_early_term_thresh =
          low_q ? 14 : (key_boost_p2 ? 6 : 13);
    }
  }
}

// The SMS-based split decision (simple_motion_search_split) runs a simple
// motion search and a model before PARTITION_NONE, and can remove NONE from
// the search of the node. At speed 4 and higher it costs BD-rate and saves
// little or no time, so it is off there in GOOD mode. This also turns off its
// use in the dry pass (dry_pass_simple_motion_search_split). Set after the ERP
// and qindex overrides, which can enable it again.
static AVM_INLINE void set_sms_split_level(AV2_COMP *cpi, int speed) {
  if (cpi->oxcf.mode == GOOD && speed >= 4) {
    cpi->sf.part_sf.simple_motion_search_split = 0;
  }
}

// The SMS-based early termination after PARTITION_NONE does not have
// a good tradeoff at 1080p and above, at speed 5 and higher.
static AVM_INLINE void set_sms_term_none_level(AV2_COMP *cpi, int speed) {
  const AV2_COMMON *const cm = &cpi->common;
  if (cpi->oxcf.mode == GOOD && speed >= 5 &&
      AVMMIN(cm->width, cm->height) >= 1080) {
    cpi->sf.part_sf.simple_motion_search_early_term_none = 0;
  }
}

// Faster inter-frame mode search at speed >= 7. Set after all other
// qindex-dependent speed features. Key frames and intra-only frames do not
// change.
static AVM_INLINE void set_inter_frame_speed_features(AV2_COMP *cpi,
                                                      int speed) {
  const AV2_COMMON *const cm = &cpi->common;
  SPEED_FEATURES *const sf = &cpi->sf;
  if (cpi->oxcf.mode != GOOD || speed < 7 || frame_is_intra_only(cm)) return;

  // Let the adaptive RD thresholds grow to 4 times the level-1 cap, and give
  // the full transform search to the best 6 of the 11 candidates of the full
  // mode pool.
  sf->inter_sf.adaptive_rd_thresh = 4;
  sf->inter_sf.full_pool_inter_mode_prune_top = 6;

  // Double the post-NONE early termination threshold on frames that are not
  // boosted and have a low qindex. At a higher qindex, it costs too much
  // quality for its time saving.
  const int qindex_offset = MAXQ_OFFSET * (cm->seq_params.bit_depth - 8);
  if (!frame_is_boosted(cpi) &&
      cm->quant_params.base_qindex <= 113 + qindex_offset) {
    sf->part_sf.ml_post_none_early_term_thresh *= 2;
  }
}

// Faster inter-frame mode search. Let the adaptive RD thresholds grow to 4
// times the level-1 cap, and give the full transform search to the best 6 of
// the 11 candidates of the full mode pool.
static AVM_INLINE void set_fast_inter_mode_search(SPEED_FEATURES *sf) {
  sf->inter_sf.adaptive_rd_thresh = 4;
  sf->inter_sf.full_pool_inter_mode_prune_top = 6;
}

// Returns 1 if the frame uses the values of the next speed for some speed
// features. The frame must be an inter frame that is not boosted, and it
// must be on the top pyramid levels or have a low qindex:
// - Few frames use the frames on the top pyramid levels as references, or no
//   frames do. So a faster search on these frames costs less quality.
// - Frames that have a low qindex are slow to encode. So a faster search on
//   these frames saves more time.
// The qindex conditions change with the speed. Tests on the CTC show that
// outside these conditions, the next-speed values cost too much quality for
// their time saving. Speed 1 does not use the speed-2 values on any frame: on
// a 270x480 RA test they cost it 0.4% BD-rate for 12% fewer instructions.
static int use_faster_speed_features(const AV2_COMP *cpi, int speed) {
  // The lowest of the top pyramid levels, for speeds 2 to 6.
  static const unsigned int min_pyramid_level[7] = { 0, 0, 4, 4, 4, 4, 5 };
  const AV2_COMMON *const cm = &cpi->common;
  if (cpi->oxcf.mode != GOOD || speed <= 1 || speed >= 7 ||
      frame_is_intra_only(cm) || frame_is_boosted(cpi))
    return 0;

  const int top_level =
      cm->current_frame.pyramid_level >= min_pyramid_level[speed];
  const int qindex_offset = MAXQ_OFFSET * (cm->seq_params.bit_depth - 8);
  const int qindex = cm->quant_params.base_qindex;
  const int low_qindex = qindex <= 113 + qindex_offset;
  const int high_qindex = qindex > 135 + qindex_offset;
  switch (speed) {
    case 2: return top_level || low_qindex;
    case 4: return low_qindex || (top_level && high_qindex);
    case 6: return low_qindex || top_level;
    default: return low_qindex;  // Speeds 3 and 5.
  }
}

// Set speed features to be like speed 4.
// These speed features keep their speed-3 values,
// because their speed-4 values cost too much quality for their time
// saving: use_interp_filter, comp_inter_joint_search_thresh,
// prune_comp_search_by_single_result, adaptive_tx_type_search_idx,
// adaptive_tx_partition_type_search_idx and
// disable_loop_restoration_chroma.
static AVM_INLINE void set_speed4_like_features(AV2_COMP *cpi) {
  SPEED_FEATURES *const sf = &cpi->sf;
  const AV2_COMMON *const cm = &cpi->common;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int is_arf2 =
      gf_group->update_type[gf_group->index] == INTNL_ARF_UPDATE;
  const int min_side = AVMMIN(cm->width, cm->height);

  if (cpi->oxcf.pass != 0 || !has_no_stats_stage(cpi))
    sf->hl_sf.recode_loop = ALLOW_RECODE_KFARFGF;

  sf->gm_sf.num_refinement_steps = 0;

  sf->mv_sf.auto_mv_step_size = 1;
  sf->mv_sf.full_pixel_search_level = 1;
  sf->mv_sf.simple_motion_subpel_force_stop = QUARTER_PEL;
  sf->mv_sf.subpel_search_method = SUBPEL_TREE_PRUNED;
  set_mesh_patterns(sf, 4);

  sf->inter_sf.disable_interintra = true;
  sf->inter_sf.disable_wedge_search_var_thresh = 100;
  if (cpi->speed == 2) sf->inter_sf.prune_comp_type_by_comp_avg = 2;
  sf->inter_sf.disable_sb_level_mv_cost_upd = 1;
  sf->inter_sf.perform_best_rd_based_gating_for_chroma = 1;
  sf->inter_sf.prune_inter_modes_based_on_tpl = 1;
  sf->inter_sf.skip_repeated_ref_mv = 1;
  sf->inter_sf.skip_repeated_full_newmv = 1;
  sf->inter_sf.txfm_rd_gate_level = is_arf2 ? 1 : 2;
  sf->inter_sf.prune_opfl = 1;

  if (!av2_is_strong_scc(cpi)) sf->intra_sf.prune_palette_search_level = 2;
  sf->intra_sf.intra_mode_prune_top = 3;

  sf->tx_sf.tx_type_search.use_skip_flag_prediction = 2;
  // This helper also runs at speed 2, on the frames the faster pass selects,
  // and prune_tx_type_using_stats first applies at speed 3.
  if (cpi->oxcf.speed >= 3 && min_side >= 480)
    sf->tx_sf.tx_type_search.prune_tx_type_using_stats = 1;
  sf->tx_sf.prune_tx_search_by_pre_rd = 1;

  sf->rd_sf.perform_coeff_opt = is_arf2 ? 3 : 4;

  sf->winner_mode_sf.enable_winner_mode_for_use_tx_domain_dist = 1;
  sf->winner_mode_sf.dc_blk_pred_level = 2;

  sf->lpf_sf.cdef_pick_method = CDEF_FAST_SEARCH_LVL2;

  // Not a speed-4 value: let the adaptive RD thresholds grow to 4 times the
  // level-1 cap, as set_fast_inter_mode_search() does. Its other value,
  // full_pool_inter_mode_prune_top = 6, is not used, because tests show
  // that it costs too much quality for its time saving at speed 3.
  sf->inter_sf.adaptive_rd_thresh = 4;
}

// Use the values of the next speed for some speed features, on the frames
// that use_faster_speed_features() selects.
static void set_faster_speed_features(AV2_COMP *cpi, int speed) {
  if (!use_faster_speed_features(cpi, speed)) return;

  const AV2_COMMON *const cm = &cpi->common;
  SPEED_FEATURES *const sf = &cpi->sf;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int is_arf2 =
      gf_group->update_type[gf_group->index] == INTNL_ARF_UPDATE;
  // is_scc_strong (strict detector / screen tune) is a subset of is_scc_any
  // (weak or strong screen content) and gates more expensive exemptions.
  const bool is_scc_any = cpi->is_screen_content_type != SCC_FRAME_NONE;
  const bool is_scc_strong = av2_is_strong_scc(cpi);
  const int min_side = AVMMIN(cm->width, cm->height);
  const int qindex_offset = MAXQ_OFFSET * (cm->seq_params.bit_depth - 8);
  const int low_qindex = cm->quant_params.base_qindex <= 113 + qindex_offset;

  if (speed == 2) {
    // Speed-3 values.
    sf->mv_sf.warp_search_method_sec_ref = WARP_SEARCH_DIAMOND;
    if (is_scc_any) sf->mv_sf.exhaustive_searches_thresh = (1 << 21);
    if (!is_scc_any) sf->mv_sf.newmv_drl_search_limit = 2;

    sf->inter_sf.disable_interinter_wedge_newmv_search = 1;
    sf->inter_sf.prune_comp_type_by_model_rd = 1;
    if (min_side >= 1080 && !is_scc_any) {
      sf->inter_sf.prune_warp_delta_modes =
          prune_warp_delta_modes_level(3, min_side >= 2160);
    }
    sf->inter_sf.enable_four_param_warp_in_winner_mode = 1;
    sf->inter_sf.reuse_inter_intra_mode = 1;
    sf->inter_sf.skip_repeated_newmv = 1;
    sf->inter_sf.prune_amvd_newmv = 2;
    sf->inter_sf.reduce_max_drl_refmvs = 1;
    sf->inter_sf.enable_fast_bawp = 1;

    sf->tx_sf.model_based_prune_tx_search_level = 0;
    if (!cpi->oxcf.txfm_cfg.disable_ml_transform_speed_features)
      sf->tx_sf.tx_type_search.prune_2d_txfm_mode = TX_TYPE_PRUNE_2;

    sf->rd_sf.tx_domain_dist_level = 2;
    sf->rd_sf.tx_domain_dist_thres_level = 1;

    sf->lpf_sf.ccso_terminate_search_luma_pass_count = 10;
    sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 20;
    sf->lpf_sf.ccso_eo_band_mask = 9;

    // On the frames that have a low qindex, also use the partition values of
    // speed 3 and the speed-4 values that speed 3 uses on these frames. These
    // frames are slow to encode, so a faster search saves more time on them.
    if (low_qindex) {
      // Partition values of speed 3.
      sf->part_sf.prune_rect_split_by_rd = 2;
      sf->part_sf.partition_pruning_with_mlp_none_thresh = 2.5f;
      sf->part_sf.prune_ext_part_with_part_none = 2;
      sf->part_sf.prune_ext_part_with_part_rect = 2;
      if (min_side >= 1080) sf->part_sf.prune_rect_with_split_depth = 2;
      sf->part_sf.ml_post_none_early_term_thresh = 3;
#if CONFIG_ML_PART_SPLIT
      if (min_side >= 2160 && sf->part_sf.prune_split_ml_level_inter == 0)
        sf->part_sf.prune_split_ml_level_inter = 1;
#endif  // CONFIG_ML_PART_SPLIT
      // The speed does not change, so the sequence-level choices of speed 2
      // stay (see av2_select_sb_size() and av2_wants_two_pass_partition()).
      // Thus set the partition search that the choices of speed 3 give:
      // speed 3 uses the fast two-pass partition search at 2160p and up.
      // Below 2160p, speed 3 uses 128x128 superblocks if the encoder selects
      // the superblock size and does not resize the frames.
      if (min_side >= 2160) {
        sf->part_sf.ext_recur_depth_level = 2;
      } else if (cm->seq_params.sb_size == BLOCK_256X256 &&
                 cpi->oxcf.tool_cfg.superblock_size ==
                     AVM_SUPERBLOCK_SIZE_DYNAMIC &&
                 cpi->oxcf.resize_cfg.resize_mode == RESIZE_NONE) {
        sf->part_sf.default_max_partition_size = BLOCK_128X128;
      }

      // Speed-4 values: the values of the speed-3 list below.
      set_speed4_like_features(cpi);
    }
  } else if (speed == 3) {
    set_speed4_like_features(cpi);
  } else if (speed == 4) {
    // Speed-4 values on low-qindex frames across all resolutions (matching
    // speed 3 faster features while leaving <1080p TX type stats intact).
    if (low_qindex) {
      if (!is_scc_any) {
        sf->inter_sf.disable_interintra = true;
        sf->inter_sf.prune_comp_type_by_comp_avg = 2;
      }
      sf->inter_sf.adaptive_rd_thresh = 4;
      sf->inter_sf.disable_sb_level_mv_cost_upd = 1;
      sf->inter_sf.perform_best_rd_based_gating_for_chroma = 1;
      sf->inter_sf.skip_repeated_ref_mv = 1;
      sf->inter_sf.prune_opfl = 1;
      sf->inter_sf.skip_eval_intrabc_in_inter_frame = is_scc_any ? 0 : 1;
      sf->intra_sf.intra_mode_prune_top = 3;
      sf->tx_sf.prune_tx_search_by_pre_rd = 1;
      sf->winner_mode_sf.dc_blk_pred_level = 2;
      sf->mv_sf.warp_search_method = WARP_SEARCH_DIAMOND;
      sf->tx_sf.tx_type_search.winner_mode_tx_type_pruning = 1;
    }

    // Speed-5 values.
    sf->gm_sf.downsample_level = 1;

    if (!is_scc_any && (min_side < 2160 || low_qindex)) {
      sf->mv_sf.subpel_search_method = SUBPEL_TREE_PRUNED_MORE;
    }
    sf->mv_sf.newmv_drl_search_limit = 1;
    set_mesh_patterns(sf, 5);

    sf->inter_sf.alt_ref_search_fp = 1;
    if (min_side < 2160 || low_qindex) {
      sf->inter_sf.txfm_rd_gate_level = 4;
    }
    sf->inter_sf.prune_bawp_by_gop_usage = 1;
    sf->inter_sf.fast_warp_delta_decoupled_search = 1;
    if (min_side >= 1080 && !is_scc_any) {
      sf->inter_sf.prune_warp_delta_modes = (min_side >= 2160) ? 4 : 3;
    }
    sf->inter_sf.prune_inter_modes_based_on_tpl = 3;

    sf->intra_sf.skip_intra_in_interframe = 4;
    sf->intra_sf.uv_mode_rank_skip_cctx = true;
    sf->intra_sf.intrabc_max_rd_cands = 1;
    sf->intra_sf.intrabc_skip_int_qtr_rd = true;

    sf->rd_sf.perform_coeff_opt = is_arf2 ? 3 : 5;

    sf->lpf_sf.skip_wienerns_frame_filter_rounding = 1;
    sf->lpf_sf.cdef_pick_method = CDEF_FAST_SEARCH_LVL3;
    sf->lpf_sf.gdf_prune_qp_cands = 1;
    if (min_side >= 720 || low_qindex) {
      sf->lpf_sf.ccso_terminate_search_luma_pass_count = 4;
      sf->lpf_sf.ccso_terminate_search_chroma_pass_count = 8;
    }
    sf->lpf_sf.ccso_reuse_bo_class_stats = 1;
  } else if (speed == 5) {
    // Speed-6 values. These speed features keep their speed-5 values,
    // because their speed-6 values cost too much quality for their time
    // saving: multi_winner_mode_type, disable_multiway_tx_part_in_rough_mode,
    // disable_interinter_wedge and prune_cwp_search.
    sf->hl_sf.tip_direct_output_early_term_margin_pct = 0;

    sf->mv_sf.prune_mesh_search = 1;

    sf->inter_sf.disable_onesided_comp = true;
    sf->inter_sf.prune_inter_modes_if_skippable = 1;
    if (min_side >= 720) {
      sf->inter_sf.prune_warped_prob_thresh = 16;
    } else if (min_side >= 480) {
      sf->inter_sf.prune_warped_prob_thresh = 8;
    }
    // Speed 6 uses the faster inter-frame mode search on all inter frames.
    set_fast_inter_mode_search(sf);

    sf->intra_sf.intra_mode_prune_top = 2;
    sf->intra_sf.disable_palette = true;

    if (!is_scc_any) {
      sf->inter_sf.disable_interintra = true;
      sf->inter_sf.prune_comp_type_by_comp_avg = 2;
    }
    sf->inter_sf.prune_opfl = 1;
    sf->inter_sf.skip_eval_intrabc_in_inter_frame = is_scc_any ? 0 : 1;
    sf->mv_sf.newmv_drl_search_limit = 1;
  } else if (speed == 6) {
    // Speed-7 values.
    sf->gm_sf.downsample_level = 2;

    if (!is_scc_strong) {
      sf->mv_sf.simple_motion_subpel_force_stop = FULL_PEL;
    }
    sf->mv_sf.use_bsize_dependent_search_method = 1;

    sf->inter_sf.dry_pass_skip_warp_min_pyr_level =
        DRY_PASS_SKIP_WARP_MIN_PYR_LEVEL;
    sf->inter_sf.dry_pass_mv_prec_from_top = !is_scc_any;
    sf->inter_sf.limit_single_ref_mv_idx =
        cm->current_frame.pyramid_level >= 4 ? 2 : 0;
    sf->inter_sf.prune_amvd = true;
    sf->inter_sf.prune_opfl = 2;
    if (min_side >= 720) sf->inter_sf.prune_ref_mv_idx_search = 2;

    sf->tx_sf.tx_type_search.winner_mode_tx_type_pruning =
        (cm->current_frame.pyramid_level >= 4) ? 2 : 0;
    sf->tx_sf.disable_cctx_dry_pass = true;
    if (is_scc_strong) {
      sf->tx_sf.restrict_tx_partition_type_search = 3;
    } else {
      sf->tx_sf.enable_tx_partition = false;
    }

    sf->rd_sf.perform_coeff_opt = is_arf2 ? 4 : 5;

    if (enable_motion_mode_search_in_winner_mode(&sf->inter_sf))
      sf->winner_mode_sf.motion_mode_for_winner_cand = 3;
  }

  set_speed_feature_params(cpi);
}

// Override some speed features based on qindex
void av2_set_speed_features_qindex_dependent(AV2_COMP *cpi, int speed) {
  AV2_COMMON *const cm = &cpi->common;
  SPEED_FEATURES *const sf = &cpi->sf;
  WinnerModeParams *const winner_mode_params = &cpi->winner_mode_params;
  const int boosted = frame_is_boosted(cpi);
  // is_scc_strong (strict detector / screen tune) is a subset of is_scc_any
  // (weak or strong screen content) and gates more expensive exemptions.
  const bool is_scc_any = cpi->is_screen_content_type != SCC_FRAME_NONE;
  const bool is_scc_strong = av2_is_strong_scc(cpi);
  const int eff_min = get_sf_min_side(cpi);
  const int is_720p_or_larger = eff_min >= 720;
  const int is_1080p_or_larger = eff_min >= 1080;
  const int is_2160p_or_larger = eff_min >= 2160;

  const int qindex_offset = MAXQ_OFFSET * (cm->seq_params.bit_depth - 8);
  const int qindex_thresh3 = 195 + qindex_offset;

  // Good quality from speed 0 up.
  sf->tx_sf.use_tx_result_cache = cpi->oxcf.mode == GOOD && speed >= 0;

  if (cpi->oxcf.mode == GOOD && speed >= 4) {
    sf->part_sf.disable_ext_partitions =
        !is_scc_any || !cpi->oxcf.part_cfg.enable_ext_partitions;
  }

  // Speed 1 keeps the speed-0 tx partition search on the frames
  // speed1_keeps_speed0_search() selects, including this qindex override of
  // it; its tx type search does not change here.
  const int keep_speed0_tx_part = speed1_keeps_speed0_search(cpi, speed);
  if (cpi->oxcf.mode == GOOD && (speed == 0 || keep_speed0_tx_part)) {
    const int qindex_thresh = 124 + qindex_offset;
    const int qindex_thresh2 = 135 + qindex_offset;
    if (cm->quant_params.base_qindex <= qindex_thresh) {
      if (speed == 0)
        sf->tx_sf.adaptive_tx_type_search_idx = (boosted || is_scc_any) ? 1 : 2;
      sf->tx_sf.adaptive_tx_partition_type_search_idx =
          (boosted || is_scc_any) ? 1 : 2;
    } else if (cm->quant_params.base_qindex <= qindex_thresh2) {
      sf->tx_sf.adaptive_tx_partition_type_search_idx =
          (boosted || is_scc_any) ? 1 : 3;
      if (speed == 0)
        sf->tx_sf.adaptive_tx_type_search_idx = (boosted || is_scc_any) ? 1 : 3;
    }
  }

  if (is_720p_or_larger && cpi->oxcf.mode == GOOD && speed <= 2) {
    // At speeds 1 and 2, extend the qindex band and use a boost-aware
    // coeff-opt level (keeps full optimization on KF/ARF/GF references while
    // pruning more on the non-reference leaves). Speed 0 keeps its original
    // behavior.
    const int qindex_thresh =
        ((speed >= 1 && speed <= 2) ? 200 : 124) + qindex_offset;
    const int qindex_thresh2 = 113 + qindex_offset;

    if (cm->quant_params.base_qindex <= qindex_thresh) {
      sf->rd_sf.perform_coeff_opt = ((speed >= 1 && speed <= 2))
                                        ? (boosted ? 2 : 3)
                                        : (2 + is_1080p_or_larger);
      winner_mode_params->coeff_opt_dist_threshold =
          coeff_opt_dist_thresholds[sf->rd_sf.perform_coeff_opt];
      sf->inter_sf.skip_repeated_newmv = 1;
      sf->tx_sf.model_based_prune_tx_search_level = 0;

      if (is_1080p_or_larger &&
          cm->quant_params.base_qindex <= qindex_thresh2) {
        sf->inter_sf.selective_ref_frame = 2;
        sf->rd_sf.tx_domain_dist_level = boosted ? 1 : 2;
        sf->rd_sf.tx_domain_dist_thres_level = 1;
        sf->tx_sf.tx_type_search.prune_2d_txfm_mode = TX_TYPE_PRUNE_2;
        sf->tx_sf.tx_type_search.skip_tx_search = 1;
      }
    }
  }

  if (cpi->oxcf.mode == GOOD && speed >= 0) {
    const int qindex_thresh = 135 + qindex_offset;
    const int qindex_thresh2 = 113 + qindex_offset;
    const int qindex_thresh4 = 160 + qindex_offset;
    // Speed 1 uses the speed-0 tx partition thresholds below where it keeps
    // the speed-0 tx partition search.
    const int speed0_tx_part =
        speed <= 0 || speed1_keeps_speed0_search(cpi, speed);
    if (cpi->oxcf.gf_cfg.lag_in_frames == 0) {
      if (cm->quant_params.base_qindex <= (frame_is_intra_only(&cpi->common)
                                               ? qindex_thresh2
                                               : qindex_thresh)) {
        sf->tx_sf.restrict_tx_partition_type_search =
            AVMMAX(sf->tx_sf.restrict_tx_partition_type_search, 2);
      }
    } else {
      if (cm->quant_params.base_qindex <=
          (speed0_tx_part ? qindex_thresh2 : qindex_thresh4)) {
        sf->tx_sf.restrict_tx_partition_type_search =
            AVMMAX(sf->tx_sf.restrict_tx_partition_type_search, 1);
      }

      if (speed >= 1 && cm->quant_params.base_qindex <= qindex_thresh2) {
        sf->tx_sf.adaptive_tx_type_search_idx = 5;
        if (!speed1_keeps_speed0_search(cpi, speed))
          sf->tx_sf.adaptive_tx_partition_type_search_idx = 5;
      }
    }

    // Speeds 6-7 (and 1080p at speed 5) and deep pyramid levels, except for
    // 4K: prune MV precisions by the best precision so far regardless of
    // qindex.
    if ((speed >= 6 || (speed == 5 && is_1080p_or_larger)) && !is_scc_any &&
        !is_2160p_or_larger && !frame_is_kf_gf_arf(cpi) &&
        cm->current_frame.pyramid_level >= 3) {
      sf->flexmv_sf.prune_mv_prec_using_best_mv_prec_so_far = 1;
      sf->flexmv_sf.prune_non_one_pel_mv_using_best_mv_prec = 0;
    }

    // For speed >= 1, raise the threshold for non-4K content so more frames
    // use this pruning; 4K (A1-like, where extended TX partitions matter) and
    // speed 0 keep the baseline threshold.
    const int qindex_thresh_tx =
        (speed >= 1 && !is_2160p_or_larger ? 170 : 135) + qindex_offset;
    if (cm->quant_params.base_qindex <= qindex_thresh_tx && !is_scc_any) {
      sf->flexmv_sf.prune_mv_prec_using_best_mv_prec_so_far = boosted ? 0 : 1;
      if (!boosted) {
        sf->flexmv_sf.prune_non_one_pel_mv_using_best_mv_prec = 0;
      }
    }
    const int qindex_thresh_tx_part =
        speed0_tx_part ? 135 + qindex_offset : qindex_thresh_tx;
    if (cm->quant_params.base_qindex <= qindex_thresh_tx_part && !is_scc_any) {
      sf->tx_sf.prune_inter_tx_part_rd_eval = true;
    }
  }

  // On 4K, boosted frames do not defer intra tx partition splits.
  if (is_2160p_or_larger && boosted && !frame_is_intra_only(cm) &&
      sf->winner_mode_sf.disable_multiway_tx_part_in_rough_mode >= 2) {
    sf->winner_mode_sf.disable_multiway_tx_part_in_rough_mode = 1;
  }

  if (is_2160p_or_larger && cm->quant_params.base_qindex >= qindex_thresh3 &&
      speed >= 1) {
    sf->winner_mode_sf.disable_multiway_tx_part_in_rough_mode = 0;
    if (!frame_is_intra_only(cm))
      sf->winner_mode_sf.multi_winner_mode_type = MULTI_WINNER_MODE_OFF;
  }

  if (is_2160p_or_larger && cm->current_frame.pyramid_level < 3)
    sf->mv_sf.fast_mv_search = 0;

  if (cpi->oxcf.mode == GOOD) {
    set_erp_speed_features(cpi);
    set_erp_speed_features_framesize_dependent(cpi);
    set_erp_speed_features_qindex_dependent(cpi);
  }

  set_two_pass_partition_level(cpi);
  set_post_none_early_term_level(cpi, speed);
  set_sms_split_level(cpi, speed);
  set_sms_term_none_level(cpi, speed);

  // Set the predict_dc level to { 2, 2, 0 } at speeds 3-5 (and >=720p at speed
  // >= 7) for high qindex frames.
  if (((speed == 3 || (cpi->oxcf.mode == GOOD && speed == 4)) &&
       sf->winner_mode_sf.dc_blk_pred_level == 0) ||
      speed == 5 ||
      (cpi->oxcf.mode == GOOD && speed >= 7 && is_720p_or_larger)) {
    const int dc_blk_pred_qmin = 113 + qindex_offset;
    if (cm->quant_params.base_qindex > dc_blk_pred_qmin) {
      sf->winner_mode_sf.dc_blk_pred_level = 3;
      memcpy(winner_mode_params->predict_dc_level, predict_dc_levels[3],
             sizeof(winner_mode_params->predict_dc_level));
    }
  }

  // Configure use_square_partition_only_threshold across Speeds 1+ (A1..A5)
  // retaining only the (Resolution, Speed) cells that pass per-speed
  // qualification bars.
  const int is_360p_or_larger = AVMMIN(cm->width, cm->height) >= 360;
  const int qindex_le_185 = cm->quant_params.base_qindex <= 185 + qindex_offset;
  const int qindex_ge_160 = cm->quant_params.base_qindex >= 160 + qindex_offset;

  if (speed >= 1 && (speed <= 8 || cpi->oxcf.mode == REALTIME)) {
    sf->part_sf.use_square_partition_only_threshold = BLOCK_LARGEST;
    if ((speed >= 1 && speed <= 2)) {
      if (is_2160p_or_larger && !boosted && qindex_le_185) {
        sf->part_sf.use_square_partition_only_threshold = BLOCK_128X128;
      }
    } else if (speed == 4) {
      if (is_2160p_or_larger) {
        sf->part_sf.use_square_partition_only_threshold = BLOCK_128X128;
      } else if (!is_720p_or_larger && !boosted) {
        sf->part_sf.use_square_partition_only_threshold = BLOCK_64X64;
      }
    } else if (speed == 5) {
      if (!is_1080p_or_larger && is_720p_or_larger) {
        if (!boosted && qindex_ge_160) {
          sf->part_sf.use_square_partition_only_threshold = BLOCK_128X128;
        }
      } else if (!is_720p_or_larger && !boosted) {
        sf->part_sf.use_square_partition_only_threshold = BLOCK_64X64;
      }
    } else if (speed == 6) {
      if (!is_720p_or_larger && (is_360p_or_larger || !boosted)) {
        sf->part_sf.use_square_partition_only_threshold = BLOCK_64X64;
      }
    } else if (speed >= 7) {
      if (cpi->oxcf.mode == GOOD && speed >= 8 && is_720p_or_larger &&
          !av2_is_strong_scc(cpi)) {
        sf->part_sf.use_square_partition_only_threshold =
            boosted ? BLOCK_128X128 : BLOCK_64X64;
      } else if (!is_1080p_or_larger && is_720p_or_larger &&
                 !(cpi->oxcf.mode == GOOD &&
                   (boosted || cm->current_frame.pyramid_level <= 2))) {
        sf->part_sf.use_square_partition_only_threshold =
            boosted ? BLOCK_128X128 : BLOCK_64X64;
      } else if (!is_720p_or_larger && !boosted) {
        sf->part_sf.use_square_partition_only_threshold = BLOCK_64X64;
      }
    }
  }

  if (speed == 5) {
    const int high_qindex = cm->quant_params.base_qindex > 113 + qindex_offset;
    if (is_2160p_or_larger) {
      const int dis =
          (boosted || cm->current_frame.pyramid_level <= 2) && high_qindex;
      sf->part_sf.sms_unified_prune_horz = dis ? 0 : 1;
      sf->part_sf.sms_unified_prune_vert = dis ? 0 : 1;
    } else {
      if (is_720p_or_larger && !is_1080p_or_larger) {
        sf->tx_sf.tx_type_search.prune_tx_type_using_stats =
            ((frame_is_intra_only(cm) || boosted) &&
             cm->quant_params.base_qindex > 85 + qindex_offset)
                ? 0
                : 1;
      }
      if (cm->quant_params.base_qindex <= 85 + qindex_offset &&
          !frame_is_intra_only(cm) && boosted) {
        if (!is_scc_any) {
          sf->inter_sf.disable_interintra = true;
          sf->inter_sf.prune_comp_type_by_comp_avg = 2;
          sf->mv_sf.newmv_drl_search_limit = 1;
        }
        sf->inter_sf.skip_eval_intrabc_in_inter_frame = is_scc_any ? 0 : 1;
      }
    }
  }

  set_inter_frame_speed_features(cpi, speed);
  set_faster_speed_features(cpi, speed);

  if (cpi->oxcf.mode == GOOD && speed >= 8 && !frame_is_intra_only(cm)) {
    const int is_leaf =
        (cpi->gf_group.update_type[cpi->gf_group.index] == LF_UPDATE);
    const int is_scc_strict = av2_is_strong_scc(cpi);
    const int scc_s8_keep =
        is_scc_strict && cpi->oxcf.enable_low_complexity_decode;
    sf->inter_sf.prune_ref_frames = 2;
    sf->inter_sf.full_pool_inter_mode_prune_top =
        (boosted || scc_s8_keep) ? 3 : 2;
    if (is_720p_or_larger) {
      sf->part_sf.inter_two_pass_resplit_max_side =
          (boosted || scc_s8_keep) ? 32 : 0;
      if (!is_2160p_or_larger) {
        sf->part_sf.prune_rect_with_split_depth = 4;
      }
      if (!boosted && !is_scc_strict) {
        sf->part_sf.simple_motion_search_split = 2;
        sf->part_sf.simple_motion_search_early_term_none = 1;
      }
      if (is_1080p_or_larger &&
          (is_leaf || cm->current_frame.pyramid_level >= 4) && !boosted &&
          !is_scc_strict) {
        const BLOCK_SIZE max_part_bsize =
            dim_to_size(cpi->oxcf.part_cfg.max_partition_size);
        sf->part_sf.default_min_partition_size =
            AVMMAX(sf->part_sf.default_min_partition_size,
                   AVMMIN(BLOCK_16X16, max_part_bsize));
      }
    } else if (!boosted &&
               (!cpi->oxcf.enable_low_complexity_decode ||
                (!is_scc_any && !cm->features.allow_screen_content_tools))) {
      sf->part_sf.inter_two_pass_resplit_max_side = 0;
    } else {
      sf->part_sf.inter_two_pass_resplit_max_side = -1;
    }
  }

  if (cpi->oxcf.mode == GOOD && speed >= 7) {
    const int pyr = cm->current_frame.pyramid_level;
    const int low_qindex = !frame_is_intra_only(cm) && !boosted &&
                           cm->quant_params.base_qindex <= 113 + qindex_offset;
    const int in_faster5_equiv =
        !frame_is_intra_only(cm) && !boosted && (low_qindex || pyr >= 5);
    const int boost_or_pyr2_no_lowq =
        (frame_is_intra_only(cm) || boosted || pyr <= 2) && !low_qindex;

    if (speed == 7 && is_2160p_or_larger && in_faster5_equiv) {
      sf->inter_sf.dry_pass_mv_prec_from_top = !is_scc_any;
    }
    if (speed == 7 && is_1080p_or_larger && !is_2160p_or_larger &&
        !is_scc_strong && boost_or_pyr2_no_lowq) {
      sf->mv_sf.fast_mv_search = 0;
      sf->mv_sf.search_method = NSTEP;
    }
    if (!is_2160p_or_larger && is_scc_strong && (boosted || pyr <= 3)) {
      sf->mv_sf.newmv_drl_search_limit = 2;
    }
    if (is_2160p_or_larger &&
        cm->quant_params.base_qindex > 113 + qindex_offset &&
        (boosted || pyr <= 2)) {
      sf->part_sf.sms_unified_prune_horz = 0;
      sf->part_sf.sms_unified_prune_vert = 0;
    }
    if (boost_or_pyr2_no_lowq &&
        !(speed >= 8 &&
          (is_720p_or_larger || !cpi->oxcf.enable_low_complexity_decode))) {
      sf->part_sf.prune_inter_modes_by_none_part = 0;
    }
    if (is_scc_strong && (frame_is_intra_only(cm) || boosted)) {
      sf->mv_sf.intrabc_mesh_patterns[0] = (MESH_PATTERN){ 32, 1 };
      sf->mv_sf.intrabc_mesh_patterns[1] = (MESH_PATTERN){ 32, 1 };
      sf->mv_sf.intrabc_mesh_patterns[2] = (MESH_PATTERN){ 0, 0 };
      sf->mv_sf.intrabc_mesh_patterns[3] = (MESH_PATTERN){ 0, 0 };
      sf->intra_sf.intrabc_max_rd_cands = 2;
    }
  }

  if ((speed == 5 || speed == 6) && is_scc_strong &&
      (frame_is_intra_only(cm) || boosted)) {
    sf->mv_sf.intrabc_mesh_patterns[0] = (MESH_PATTERN){ 32, 1 };
    sf->mv_sf.intrabc_mesh_patterns[1] = (MESH_PATTERN){ 32, 1 };
    sf->mv_sf.intrabc_mesh_patterns[2] = (MESH_PATTERN){ 0, 0 };
    sf->mv_sf.intrabc_mesh_patterns[3] = (MESH_PATTERN){ 0, 0 };
    if (speed == 5) {
      sf->intra_sf.intrabc_skip_int_qtr_rd = false;
    }
  }

  if (cpi->oxcf.mode == GOOD && speed <= 7 && !frame_is_intra_only(cm) &&
      (((is_720p_or_larger || !av2_is_strong_scc(cpi)) &&
        cm->current_frame.pyramid_level <= 2) ||
       (!av2_is_strong_scc(cpi) && AVMMIN(cm->width, cm->height) < 360))) {
    sf->inter_sf.prune_inter_modes_based_on_tpl = 0;
  }

  // At speed 6, use the faster inter-frame mode search on all inter frames,
  // not only on the frames that use the speed-7 values. Key frames and
  // intra-only frames do not change.
  if (speed == 6 && !frame_is_intra_only(cm)) {
    set_fast_inter_mode_search(sf);
    if (!is_scc_strong) {
      const int low_q = cm->quant_params.base_qindex <= 113 + qindex_offset;
      if (is_2160p_or_larger && !low_q) {
        sf->inter_sf.full_pool_inter_mode_prune_top = 0;
      } else if (!use_faster_speed_features(cpi, 6)) {
        sf->inter_sf.full_pool_inter_mode_prune_top = 8;
      }
    }
  }
  // Non-boosted inter frames deep in the coding pyramid already reference
  // reconstructed intra and lower-pyramid frames, so inter-frame IntraBC
  // hash construction and mode evaluation can be skipped on screen-content
  // frames. Indexed by speed 0..7 (clamped above 7); 0 means never skip.
  static const unsigned int min_ibc_skip_pyramid_level[8] = { 0, 4, 4, 4,
                                                              3, 3, 3, 3 };
  const unsigned int min_ibc_skip_pyr =
      min_ibc_skip_pyramid_level[AVMMIN(speed, 7)];
  if (cpi->oxcf.mode == GOOD && is_scc_any && min_ibc_skip_pyr > 0 &&
      !frame_is_intra_only(cm) && !boosted &&
      cm->current_frame.pyramid_level >= min_ibc_skip_pyr) {
    sf->inter_sf.skip_eval_intrabc_in_inter_frame = 1;
  }
  const bool gate_by_kf_trial =
      av2_gate_palette_by_kf_trial(cpi, cm->quant_params.base_qindex);
  const bool allow_palette_sf =
      (!sf->intra_sf.disable_palette && !gate_by_kf_trial) || is_scc_strong ||
      (gate_by_kf_trial && cpi->kf_scc_level >= GOP_SCC_TRIAL_PASSED);
  sf->intra_sf.allow_palette_luma = cpi->oxcf.tool_cfg.enable_palette &&
                                    cm->features.allow_screen_content_tools &&
                                    allow_palette_sf;

  // GOOD speed 0 pyramid-gated speed features: keep RA/LD keyframes untouched,
  // apply conservative non-SCC pruning on true AI/Still frames, expand
  // reference search on high-impact pyr <= 2 anchor frames, progressively ramp
  // inter pruning across the RA coding pyramid (pyr >= 3..5), and keep LD
  // conservative along its sequential reference chain.
  if (cpi->oxcf.mode == GOOD && speed == 0) {
    const bool is_ai =
        cm->seq_params.still_picture || cpi->oxcf.kf_cfg.key_freq_max == 0;
    const bool is_inter_frame = !frame_is_intra_only(cm);
    const bool is_ld = is_inter_frame && (cpi->oxcf.gf_cfg.lag_in_frames == 0);
    const int pyr = cm->current_frame.pyramid_level;

    if (is_ai) {
      if (!is_scc_any) {
        sf->tx_sf.prune_tx_part_stationarity = true;
        sf->part_sf.prune_ext_part_with_part_none = 2;
      }
    } else if (is_inter_frame && !is_ld) {
      if (pyr <= 2) {
        sf->inter_sf.prune_ref_frames = 0;
        sf->inter_sf.selective_ref_frame = 0;
      }
      if (pyr >= 3 && !is_scc_any) {
        sf->inter_sf.skip_temporary_pred_for_opfl = 1;
        if (!sf->flexmv_sf.prune_mv_prec_using_best_mv_prec_so_far) {
          sf->flexmv_sf.prune_non_one_pel_mv_using_best_mv_prec = 1;
        }
        sf->inter_sf.prune_refinemv_by_ref_idx = 1;
        sf->inter_sf.prune_interintra_by_ref_idx = 1;
        sf->part_sf.inter_sdp_fast_method_level = 1;
        sf->mv_sf.warp_mv_refine_early_term = true;
        sf->interp_sf.skip_model_rd_uv = 1;
        sf->part_sf.prune_ext_part_with_part_none = 2;
      }
      if (pyr >= 4 && !is_scc_any) {
        sf->tx_sf.prune_tx_part_stationarity = true;
      }
      if (pyr >= 5) {
        if (!is_scc_any) {
          sf->winner_mode_sf.multi_winner_mode_type = MULTI_WINNER_MODE_DEFAULT;
          sf->winner_mode_sf.disable_multiway_tx_part_in_rough_mode = 3;
          sf->inter_sf.enable_six_param_warp_in_winner_mode = 1;
          sf->inter_sf.enable_six_param_warp_in_winner_mode_by_tid = 1;
          sf->inter_sf.enable_interintra_in_winner_mode = 1;
          sf->inter_sf.enable_warp_inter_intra_in_winner = 1;
          sf->intra_sf.reuse_intra_mode_cache_on_revisit = true;
          sf->intra_sf.intra_pruning_with_mlp = 1;
          sf->intra_sf.include_dip_for_top_n_model_rd_pruning = true;
          sf->tx_sf.tx_type_search.prune_2d_txfm_mode = TX_TYPE_PRUNE_2;
          sf->inter_sf.prune_comp_type_by_model_rd = 1;
          sf->inter_sf.reuse_inter_intra_mode = 1;
          sf->inter_sf.skip_repeated_newmv = 1;
          sf->inter_sf.prune_motion_mode_level = 2;
          sf->inter_sf.disable_interinter_wedge_newmv_search = 1;
          sf->tx_sf.tx_type_search.use_skip_flag_prediction = 2;
          memcpy(winner_mode_params->skip_txfm_level, predict_skip_levels[2],
                 sizeof(winner_mode_params->skip_txfm_level));
          sf->part_sf.ext_recur_depth_level = 1;
          sf->part_sf.uneven_4way_recur_depth_level = 1;
          sf->part_sf.prune_part_with_neighbor_boundaries = 1;
          sf->inter_sf.prune_comp_mode_eval_using_est_rd = true;
          sf->mv_sf.newmv_drl_search_limit = 2;
          sf->inter_sf.limit_max_ref_mv_idx_lvl = 1;
        }
        sf->mv_sf.subpel_search_type = USE_4_TAPS;
        if (!is_scc_strong) {
          if (!sf->tx_sf.tx_type_search.skip_tx_search) {
            sf->tx_sf.tx_type_search.skip_tx_search = 1;
            sf->tx_sf.tx_type_search.eob_adapt_skip_tx_search = true;
            sf->tx_sf.tx_type_search.skip_tx_search_max_eob = 256;
          }
          sf->tx_sf.prune_intra_ist_stx_by_zero_eob = true;
          sf->tx_sf.prune_inter_ist_by_dct_rd = true;
        }
      }
    } else if (is_ld) {
      if (pyr <= 2) {
        sf->inter_sf.prune_ref_frames = 0;
        sf->inter_sf.selective_ref_frame = 0;
      }
      if (pyr >= 3 && !is_scc_any) {
        sf->inter_sf.skip_temporary_pred_for_opfl = 1;
        if (!sf->flexmv_sf.prune_mv_prec_using_best_mv_prec_so_far) {
          sf->flexmv_sf.prune_non_one_pel_mv_using_best_mv_prec = 1;
        }
        sf->inter_sf.prune_refinemv_by_ref_idx = 1;
        sf->inter_sf.prune_interintra_by_ref_idx = 1;
        sf->part_sf.inter_sdp_fast_method_level = 1;
        sf->mv_sf.warp_mv_refine_early_term = true;
        sf->interp_sf.skip_model_rd_uv = 1;
        sf->part_sf.prune_ext_part_with_part_none = 2;
      }
      if (pyr >= 4 && !is_scc_any) {
        sf->tx_sf.prune_tx_part_stationarity = true;
      }
      if (pyr >= 5) {
        if (!is_scc_any) {
          sf->intra_sf.reuse_intra_mode_cache_on_revisit = true;
          sf->intra_sf.intra_pruning_with_mlp = 1;
          sf->intra_sf.include_dip_for_top_n_model_rd_pruning = true;
          sf->inter_sf.prune_comp_mode_eval_using_est_rd = true;
          sf->mv_sf.newmv_drl_search_limit = 2;
          sf->inter_sf.limit_max_ref_mv_idx_lvl = 1;
        }
        sf->mv_sf.subpel_search_type = USE_4_TAPS;
        if (!is_scc_strong) {
          if (!sf->tx_sf.tx_type_search.skip_tx_search) {
            sf->tx_sf.tx_type_search.skip_tx_search = 1;
            sf->tx_sf.tx_type_search.eob_adapt_skip_tx_search = true;
            sf->tx_sf.tx_type_search.skip_tx_search_max_eob = 256;
          }
          sf->tx_sf.prune_intra_ist_stx_by_zero_eob = true;
          sf->tx_sf.prune_inter_ist_by_dct_rd = true;
        }
      }
    }
  }
}
