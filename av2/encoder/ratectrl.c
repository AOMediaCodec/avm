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

#include <assert.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "avm_dsp/avm_dsp_common.h"
#include "avm_mem/avm_mem.h"
#include "avm_ports/mem.h"
#include "avm_ports/system_state.h"

#include "av2/common/alloccommon.h"
#include "av2/encoder/aq_cyclicrefresh.h"
#include "av2/common/common.h"
#include "av2/common/entropymode.h"
#include "av2/common/quant_common.h"
#include "av2/common/seg_common.h"

#include "av2/encoder/encodemv.h"
#include "av2/encoder/encode_strategy.h"
#include "av2/encoder/gop_structure.h"
#include "av2/encoder/random.h"
#include "av2/encoder/ratectrl.h"
#include "av2/encoder/scale.h"

#define USE_UNRESTRICTED_Q_IN_CQ_MODE 0

// Max rate target for 1080P and below encodes under normal circumstances
// (1920 * 1080 / (16 * 16)) * MAX_MB_RATE bits per MB
#define MAX_MB_RATE 250
#define MAXRATE_1080P 2025000

#define MIN_BPB_FACTOR 0.005
#define MAX_BPB_FACTOR 50

#define FRAME_OVERHEAD_BITS 200
#define ASSIGN_MINQ_TABLE(bit_depth, name)                   \
  do {                                                       \
    switch (bit_depth) {                                     \
      case AVM_BITS_8: name = name##_8; break;               \
      case AVM_BITS_10: name = name##_10; break;             \
      case AVM_BITS_12: name = name##_12; break;             \
      default:                                               \
        assert(0 &&                                          \
               "bit_depth should be AVM_BITS_8, AVM_BITS_10" \
               " or AVM_BITS_12");                           \
        name = NULL;                                         \
    }                                                        \
  } while (0)

// Tables relating active max Q to active min Q
static int kf_low_motion_minq_8[QINDEX_RANGE];
static int kf_high_motion_minq_8[QINDEX_RANGE];
static int arfgf_low_motion_minq_8[QINDEX_RANGE];
static int arfgf_high_motion_minq_8[QINDEX_RANGE];
static int arfgf_ld_low_motion_minq_8[QINDEX_RANGE];
static int arfgf_ld_high_motion_minq_8[QINDEX_RANGE];
static int inter_minq_8[QINDEX_RANGE];
static int rtc_minq_8[QINDEX_RANGE];

static int kf_low_motion_minq_10[QINDEX_RANGE];
static int kf_high_motion_minq_10[QINDEX_RANGE];
static int arfgf_low_motion_minq_10[QINDEX_RANGE];
static int arfgf_high_motion_minq_10[QINDEX_RANGE];
static int arfgf_ld_low_motion_minq_10[QINDEX_RANGE];
static int arfgf_ld_high_motion_minq_10[QINDEX_RANGE];
static int inter_minq_10[QINDEX_RANGE];
static int rtc_minq_10[QINDEX_RANGE];
static int kf_low_motion_minq_12[QINDEX_RANGE];
static int kf_high_motion_minq_12[QINDEX_RANGE];
static int arfgf_low_motion_minq_12[QINDEX_RANGE];
static int arfgf_high_motion_minq_12[QINDEX_RANGE];
static int arfgf_ld_low_motion_minq_12[QINDEX_RANGE];
static int arfgf_ld_high_motion_minq_12[QINDEX_RANGE];
static int inter_minq_12[QINDEX_RANGE];
static int rtc_minq_12[QINDEX_RANGE];

static int gf_high = 4000;
static int gf_low = 300;
#ifdef STRICT_RC
static int kf_high = 3200;
#else
static int kf_high = 7000;
#endif
static int kf_low = 400;

// Resolution-aware cap-constrained AVM_CQ high-motion ARF minq LUTs.
static int cq_cap_arfgf_hm_minq_8[2][QINDEX_RANGE];
static int cq_cap_arfgf_hm_minq_10[2][QINDEX_RANGE];
static int cq_cap_arfgf_hm_minq_12[2][QINDEX_RANGE];

#define ASSIGN_CQ_CAP_ARF_HM_TABLE(bit_depth, out_ptr, res_gt1)            \
  do {                                                                     \
    switch (bit_depth) {                                                   \
      case AVM_BITS_8: out_ptr = cq_cap_arfgf_hm_minq_8[res_gt1]; break;   \
      case AVM_BITS_10: out_ptr = cq_cap_arfgf_hm_minq_10[res_gt1]; break; \
      case AVM_BITS_12: out_ptr = cq_cap_arfgf_hm_minq_12[res_gt1]; break; \
      default: assert(0); out_ptr = NULL;                                  \
    }                                                                      \
  } while (0)

// How many times less pixels there are to encode given the current scaling.
// Temporary replacement for rcf_mult and rate_thresh_mult.
static double resize_rate_factor(const FrameDimensionCfg *const frm_dim_cfg,
                                 int width, int height) {
  return (double)(frm_dim_cfg->width * frm_dim_cfg->height) / (width * height);
}

// Functions to compute the active minq lookup table entries based on a
// formulaic approach to facilitate easier adjustment of the Q tables.
// The formulae were derived from computing a 3rd order polynomial best
// fit to the original data (after plotting real maxq vs minq (not q index))
static int get_minq_index(int qi, double maxq, double x3, double x2, double x1,
                          avm_bit_depth_t bit_depth) {
  if (qi == 0) return 0;
  // Clamp polynomial evaluation domain to AV1's max unitary Q (228.5) so the
  // cubic fit does not diverge to ratio >= 1.0 across AV2's extended Q range
  // (up to 960.0), which would otherwise collapse KF/ARF boost at high Q.
  const double eval_q = AVMMIN(maxq, 228.5);
  const double ratio = AVMMIN((x3 * eval_q + x2) * eval_q + x1, 1.0);
  const double minqtarget = ratio * maxq;
  const int max_qindex = bit_depth == AVM_BITS_8    ? QINDEX_RANGE_8_BITS - 1
                         : bit_depth == AVM_BITS_10 ? QINDEX_RANGE_10_BITS - 1
                                                    : QINDEX_RANGE - 1;
  // Search strictly monotonic lossy range [1, max_qindex] so lossy frames do
  // not snap to lossless qi=0 (whose q(0)=1.0 is non-monotonic vs q(1..16)).
  return av2_find_qindex(minqtarget, bit_depth, 1, max_qindex);
}

static void init_minq_luts(int *kf_low_m, int *kf_high_m, int *arfgf_low,
                           int *arfgf_high, int *arfgf_ld_low,
                           int *arfgf_ld_high, int *inter, int *rtc,
                           avm_bit_depth_t bit_depth) {
  int i;

  for (i = 0; i < (bit_depth == AVM_BITS_8    ? QINDEX_RANGE_8_BITS
                   : bit_depth == AVM_BITS_10 ? QINDEX_RANGE_10_BITS
                                              : QINDEX_RANGE);
       i++) {
    const double maxq = av2_convert_qindex_to_q(i, bit_depth);
    kf_low_m[i] =
        get_minq_index(i, maxq, 0.000001 * 4, -0.0004 * 2, 0.15, bit_depth);
    kf_high_m[i] =
        get_minq_index(i, maxq, 0.0000021 * 4, -0.00125 * 2, 0.45, bit_depth);
    arfgf_low[i] =
        get_minq_index(i, maxq, 0.0000015 * 4, -0.0009 * 2, 0.30, bit_depth);
    arfgf_high[i] =
        get_minq_index(i, maxq, 0.0000021 * 4, -0.00125 * 2, 0.55, bit_depth);
    arfgf_ld_low[i] =
        get_minq_index(i, maxq, 0.0000015 * 4, -0.0009 * 2, 0.35, bit_depth);
    arfgf_ld_high[i] =
        get_minq_index(i, maxq, 0.0000021 * 4, -0.00125 * 2, 0.65, bit_depth);
    inter[i] =
        get_minq_index(i, maxq, 0.00000271 * 4, -0.00113 * 2, 0.90, bit_depth);
    rtc[i] =
        get_minq_index(i, maxq, 0.00000271 * 4, -0.00113 * 2, 0.70, bit_depth);
  }
}

static void init_cq_cap_arf_hm_minq_luts(int tbl[2][QINDEX_RANGE],
                                         avm_bit_depth_t bit_depth) {
  static const double hm_x1[2] = { 0.6050, 0.6250 };
  const int nq = bit_depth == AVM_BITS_8    ? QINDEX_RANGE_8_BITS
                 : bit_depth == AVM_BITS_10 ? QINDEX_RANGE_10_BITS
                                            : QINDEX_RANGE;
  for (int res = 0; res < 2; ++res) {
    for (int i = 0; i < nq; ++i) {
      const double maxq = av2_convert_qindex_to_q(i, bit_depth);
      tbl[res][i] = get_minq_index(i, maxq, 0.0000021 * 4, -0.00125 * 2,
                                   hm_x1[res], bit_depth);
    }
  }
}

void av2_rc_init_minq_luts(void) {
  init_minq_luts(kf_low_motion_minq_8, kf_high_motion_minq_8,
                 arfgf_low_motion_minq_8, arfgf_high_motion_minq_8,
                 arfgf_ld_low_motion_minq_8, arfgf_ld_high_motion_minq_8,
                 inter_minq_8, rtc_minq_8, AVM_BITS_8);
  init_minq_luts(kf_low_motion_minq_10, kf_high_motion_minq_10,
                 arfgf_low_motion_minq_10, arfgf_high_motion_minq_10,
                 arfgf_ld_low_motion_minq_10, arfgf_ld_high_motion_minq_10,
                 inter_minq_10, rtc_minq_10, AVM_BITS_10);
  init_minq_luts(kf_low_motion_minq_12, kf_high_motion_minq_12,
                 arfgf_low_motion_minq_12, arfgf_high_motion_minq_12,
                 arfgf_ld_low_motion_minq_12, arfgf_ld_high_motion_minq_12,
                 inter_minq_12, rtc_minq_12, AVM_BITS_12);
  init_cq_cap_arf_hm_minq_luts(cq_cap_arfgf_hm_minq_8, AVM_BITS_8);
  init_cq_cap_arf_hm_minq_luts(cq_cap_arfgf_hm_minq_10, AVM_BITS_10);
  init_cq_cap_arf_hm_minq_luts(cq_cap_arfgf_hm_minq_12, AVM_BITS_12);
}

// These functions use formulaic calculations to make playing with the
// quantizer tables easier. If necessary they can be replaced by lookup
// tables if and when things settle down in the experimental bitstream

double av2_convert_qindex_to_q(int qindex, avm_bit_depth_t bit_depth) {
  // Please ensure restoration.c:get_qstep() is in sync with changes here.
  // Convert the index to a real Q value normalized for unitary transforms.
  switch (bit_depth) {
    case AVM_BITS_8:
      return av2_ac_quant_QTX(qindex, 0, 0, bit_depth) /
             (8.0 * (1 << QUANT_TABLE_BITS));
    case AVM_BITS_10:
      return av2_ac_quant_QTX(qindex, 0, 0, bit_depth) /
             (32.0 * (1 << QUANT_TABLE_BITS));
    case AVM_BITS_12:
      return av2_ac_quant_QTX(qindex, 0, 0, bit_depth) /
             (128.0 * (1 << QUANT_TABLE_BITS));

    default:
      assert(0 && "bit_depth should be AVM_BITS_8, AVM_BITS_10 or AVM_BITS_12");
      return -1.0;
  }
}

int av2_rc_bits_per_mb(FRAME_TYPE frame_type, int qindex,
                       double correction_factor, avm_bit_depth_t bit_depth,
                       const int is_screen_content_type) {
  const double q = av2_convert_qindex_to_q(qindex, bit_depth);
  int enumerator = frame_type == KEY_FRAME ? 1000000 : 750000;
  if (is_screen_content_type) {
    enumerator = frame_type == KEY_FRAME ? 500000 : 375000;
  }

  assert(correction_factor <= MAX_BPB_FACTOR &&
         correction_factor >= MIN_BPB_FACTOR);

  // q based adjustment to baseline enumerator
  return (int)(enumerator * correction_factor / q);
}

int av2_estimate_bits_at_q(FRAME_TYPE frame_type, int q, int mbs,
                           double correction_factor, avm_bit_depth_t bit_depth,
                           const int is_screen_content_type) {
  const int bpm = (int)(av2_rc_bits_per_mb(frame_type, q, correction_factor,
                                           bit_depth, is_screen_content_type));
  const uint64_t est_bits = ((uint64_t)bpm * mbs) >> BPER_MB_NORMBITS;
  return AVMMAX(FRAME_OVERHEAD_BITS, (int)AVMMIN(est_bits, (uint64_t)INT_MAX));
}

int av2_rc_clamp_pframe_target_size(const AV2_COMP *const cpi, int target,
                                    FRAME_UPDATE_TYPE frame_update_type) {
  const RATE_CONTROL *rc = &cpi->rc;
  const AV2EncoderConfig *oxcf = &cpi->oxcf;
  const int min_frame_target =
      AVMMAX(rc->min_frame_bandwidth, rc->avg_frame_bandwidth >> 5);
  // Clip the frame target to the minimum setup value.
  if (frame_update_type == OVERLAY_UPDATE ||
      frame_update_type == KFFLT_OVERLAY_UPDATE ||
      frame_update_type == INTNL_OVERLAY_UPDATE) {
    // If there is an active ARF at this location use the minimum
    // bits on this frame even if it is a constructed arf.
    // The active maximum quantizer insures that an appropriate
    // number of bits will be spent if needed for constructed ARFs.
    target = min_frame_target;
  } else if (target < min_frame_target) {
    target = min_frame_target;
  }

  // Clip the frame target to the maximum allowed value.
  if (target > rc->max_frame_bandwidth) target = rc->max_frame_bandwidth;
  if (oxcf->rc_cfg.max_inter_bitrate_pct) {
    const int max_rate =
        rc->avg_frame_bandwidth * oxcf->rc_cfg.max_inter_bitrate_pct / 100;
    target = AVMMIN(target, max_rate);
  }

  return target;
}

int av2_rc_clamp_iframe_target_size(const AV2_COMP *const cpi, int target) {
  const RATE_CONTROL *rc = &cpi->rc;
  const RateControlCfg *const rc_cfg = &cpi->oxcf.rc_cfg;
  if (rc_cfg->max_intra_bitrate_pct) {
    const int max_rate =
        rc->avg_frame_bandwidth * rc_cfg->max_intra_bitrate_pct / 100;
    target = AVMMIN(target, max_rate);
  }
  if (target > rc->max_frame_bandwidth) target = rc->max_frame_bandwidth;
  return target;
}

// Update the buffer level: leaky bucket model.
static void update_buffer_level(AV2_COMP *cpi, int encoded_frame_size) {
  const AV2_COMMON *const cm = &cpi->common;
  RATE_CONTROL *const rc = &cpi->rc;

  // Non-viewable frames are a special case and are treated as pure overhead.
  if (!cm->immediate_output_picture)
    rc->bits_off_target -= encoded_frame_size;
  else
    rc->bits_off_target += rc->avg_frame_bandwidth - encoded_frame_size;

  // Clip the buffer level to the maximum specified buffer size.
  rc->bits_off_target = AVMMIN(rc->bits_off_target, rc->maximum_buffer_size);
  rc->buffer_level = rc->bits_off_target;
}

int av2_rc_get_default_min_gf_interval(int width, int height,
                                       double framerate) {
  // Assume we do not need any constraint lower than 4K 20 fps
  static const double factor_safe = 3840 * 2160 * 20.0;
  const double factor = width * height * framerate;
  const int default_interval =
      clamp((int)(framerate * 0.125), MIN_GF_INTERVAL, MAX_GF_INTERVAL);

  if (factor <= factor_safe)
    return default_interval;
  else
    return AVMMAX(default_interval,
                  (int)(MIN_GF_INTERVAL * factor / factor_safe + 0.5));
  // Note this logic makes:
  // 4K24: 5
  // 4K30: 6
  // 4K60: 12
}

int av2_rc_get_default_max_gf_interval(double framerate, int min_gf_interval) {
  int interval = AVMMIN(MAX_GF_INTERVAL, (int)(framerate * 0.75));
  interval += (interval & 0x01);  // Round to even value
  interval = AVMMAX(MAX_GF_INTERVAL, interval);
  return AVMMAX(interval, min_gf_interval);
}

void av2_rc_init(const AV2EncoderConfig *oxcf, RATE_CONTROL *rc) {
  const RateControlCfg *const rc_cfg = &oxcf->rc_cfg;
  int i;

  rc->avg_frame_qindex[KEY_FRAME] =
      (rc_cfg->worst_allowed_q + rc_cfg->best_allowed_q) / 2;
  rc->avg_frame_qindex[INTER_FRAME] =
      (rc_cfg->worst_allowed_q + rc_cfg->best_allowed_q) / 2;

  rc->last_q[KEY_FRAME] = rc_cfg->best_allowed_q;
  rc->last_q[INTER_FRAME] = rc_cfg->worst_allowed_q;

  rc->buffer_level = rc->starting_buffer_level;
  rc->bits_off_target = rc->starting_buffer_level;

  rc->rolling_target_bits = rc->avg_frame_bandwidth;
  rc->rolling_actual_bits = rc->avg_frame_bandwidth;

  rc->total_actual_bits = 0;
  rc->total_target_bits = 0;

  rc->frames_since_key = 8;  // Sensible default for first frame.
  rc->this_key_frame_forced = 0;
  rc->next_key_frame_forced = 0;

  rc->high_source_sad = 0;
  rc->lt_ref_disp_order = -1;
  rc->avg_source_sad = 0;
  rc->prev_avg_source_sad = 0;
  rc->frame_source_sad = 0;
  rc->rc_1_frame = 0;
  rc->rc_2_frame = 0;
  rc->q_1_frame = 0;
  rc->q_2_frame = 0;

  rc->frames_till_gf_update_due = 0;
  rc->ni_frames = 0;

  rc->tot_q = 0.0;
  rc->avg_q = av2_convert_qindex_to_q(rc_cfg->worst_allowed_q,
                                      oxcf->tool_cfg.bit_depth);

  for (i = 0; i < RATE_FACTOR_LEVELS; ++i) {
    rc->rate_correction_factors[i] = 0.7;
  }
  rc->rate_correction_factors[KF_STD] = 1.0;
  for (i = 0; i <= MAX_ARF_LAYERS; ++i) {
    rc->pyr_rate_correction_factors[i] = (i == 0) ? 1.0 : 0.7;
    rc->pyr_rcf_initialized[i] = 0;
    rc->scene_layer_bits_avg[i] = 0.0;
    rc->scene_layer_count[i] = 0;
  }
  rc->min_gf_interval = oxcf->gf_cfg.min_gf_interval;
  rc->max_gf_interval = oxcf->gf_cfg.max_gf_interval;
  if (rc->min_gf_interval == 0)
    rc->min_gf_interval = av2_rc_get_default_min_gf_interval(
        oxcf->frm_dim_cfg.width, oxcf->frm_dim_cfg.height,
        oxcf->input_cfg.init_framerate);
  if (rc->max_gf_interval == 0) {
    rc->max_gf_interval = av2_rc_get_default_max_gf_interval(
        oxcf->input_cfg.init_framerate, rc->min_gf_interval);
    if (rc_cfg->mode == AVM_VBR || rc_cfg->mode == AVM_CQ) {
      rc->max_gf_interval =
          AVMMIN(rc->max_gf_interval, AVMMAX(16, rc->min_gf_interval));
    }
  }
  rc->baseline_gf_interval = (rc->min_gf_interval + rc->max_gf_interval) / 2;
  rc->avg_frame_low_motion = 0;

  rc->resize_state = ORIG;
  rc->resize_avg_qp = 0;
  rc->resize_buffer_underflow = 0;
  rc->resize_count = 0;
  rc->unresized_base_qindex = 0;
}

int av2_rc_drop_frame(AV2_COMP *cpi) {
  const AV2EncoderConfig *oxcf = &cpi->oxcf;
  RATE_CONTROL *const rc = &cpi->rc;

  if (!oxcf->rc_cfg.drop_frames_water_mark) {
    return 0;
  } else {
    if (rc->buffer_level < 0) {
      // Always drop if buffer is below 0.
      return 1;
    } else {
      // If buffer is below drop_mark, for now just drop every other frame
      // (starting with the next frame) until it increases back over drop_mark.
      int drop_mark = (int)(oxcf->rc_cfg.drop_frames_water_mark *
                            rc->optimal_buffer_level / 100);
      if ((rc->buffer_level > drop_mark) && (rc->decimation_factor > 0)) {
        --rc->decimation_factor;
      } else if (rc->buffer_level <= drop_mark && rc->decimation_factor == 0) {
        rc->decimation_factor = 1;
      }
      if (rc->decimation_factor > 0) {
        if (rc->decimation_count > 0) {
          --rc->decimation_count;
          return 1;
        } else {
          rc->decimation_count = rc->decimation_factor;
          return 0;
        }
      } else {
        rc->decimation_count = 0;
        return 0;
      }
    }
  }
}

static int adjust_q_cbr(const AV2_COMP *cpi, int q, int active_worst_quality) {
  const RATE_CONTROL *const rc = &cpi->rc;
  const AV2_COMMON *const cm = &cpi->common;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int level = gf_group->layer_depth[gf_group->index];
  // Flag to indicate previous frame has overshoot, and buffer level for
  // current frame is low (less than half of optimal). For such inter frames,
  // if frame_source_sad is non-trivial, relax max_delta_up and bypass the
  // oscillation clamp below so Q can increase rapidly.
  const bool is_cbr_bru_frame = cpi->sf.rt_sf.rtc_enable_bru && cm->bru.enabled;
  // Suppress the +120 low-buffer overshoot jump on screen aq-mode=3 scene cuts
  // (where av2_encodedframe_overshoot_cbr() already blends Q toward 160) and
  // on whole-frame skips or positive-buffer >=75%-skip BRU frames.
  const bool suppress_bru_overshoot =
      (cpi->sf.rt_sf.rtc_enable_bru && cpi->is_screen_content_type &&
       cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ &&
       cpi->sf.rt_sf.overshoot_detection_cbr == FAST_DETECTION_MAXQ &&
       rc->high_source_sad) ||
      (is_cbr_bru_frame && cpi->is_screen_content_type &&
       cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ &&
       (cm->bru.frame_inactive_flag ||
        (rc->buffer_level > 0 && cm->bru.total_units > 0 &&
         cm->bru.blocks_skipped * 4 >= cm->bru.total_units * 3)));
  const bool overshoot_buffer_low =
      !suppress_bru_overshoot &&
      (rc->rc_1_frame == -1 && rc->frame_source_sad > 1000 &&
       rc->buffer_level < (rc->optimal_buffer_level >> 1) &&
       rc->frames_since_key > 4);
  // Scale maximum Q decrease with previous frame Q so Q drops more gradually
  // at low Q indices, avoiding sudden bit spikes. For non-screen content,
  // allow a larger max_delta_down and a moderate max_delta_up on low-buffer
  // overshoot so Q can adapt faster after the keyframe without over-clamping.
  int max_delta_down;
  int max_delta_up;
  if (cpi->is_screen_content_type) {
    max_delta_up = overshoot_buffer_low ? 120 : 16;
    // Keep whole-frame BRU skips on the gentler mid-cycle Q clamp, while
    // routing >720p partial-BRU frames to the faster else-branch Q step-down.
    const bool bru_keep_cr_adj =
        is_cbr_bru_frame && cm->bru.frame_inactive_flag && !rc->high_source_sad;
    const bool bru_partial_gt_720p =
        is_cbr_bru_frame && !cm->bru.frame_inactive_flag &&
        cm->bru.blocks_skipped > 0 && cm->width * cm->height > 1280 * 720 &&
        !rc->high_source_sad;
    if (cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ && !bru_partial_gt_720p &&
        (cpi->cyclic_refresh->apply_cyclic_refresh || bru_keep_cr_adj)) {
      const int bd_q_offset = ((int)cm->seq_params.bit_depth - 8) * 24;
      // For static screen type content limit the Q drop till the start of the
      // next refresh cycle (including the first frame after a scene change,
      // where sb_index == last_sb_index == 0 starts the initial cycle).
      // On high-Q whole-frame BRU skips (frame_inactive_flag), allow the normal
      // step-down rate so Q can recover after post-scene-cut spikes without
      // overshooting low-Q static slides.
      const bool high_q_bru_skip = is_cbr_bru_frame &&
                                   cm->bru.frame_inactive_flag &&
                                   rc->q_1_frame >= 140 + bd_q_offset;
      if (!high_q_bru_skip &&
          ((is_cbr_bru_frame && cm->bru.frame_inactive_flag) ||
           cpi->cyclic_refresh->sb_index > cpi->cyclic_refresh->last_sb_index ||
           (rc->frames_since_key > 1 &&
            cpi->cyclic_refresh->counter_encode_maxq_scene_change == 0))) {
        max_delta_down = (rc->q_1_frame > 120 + bd_q_offset)
                             ? clamp(rc->q_1_frame / 16, 1, 12)
                             : clamp(rc->q_1_frame / 32, 1, 8);
      } else {
        max_delta_down = clamp(rc->q_1_frame / 8, 1, 16);
      }
      // Link max_delta_up to max_delta_down and buffer status.
      if (rc->buffer_level > rc->optimal_buffer_level) {
        max_delta_up = AVMMAX(4, max_delta_down);
      } else if (!overshoot_buffer_low) {
        max_delta_up = AVMMAX(8, max_delta_down);
      }
    } else {
      max_delta_down = cm->width * cm->height <= 1280 * 720
                           ? clamp(rc->q_1_frame / 32, 1, 4)
                           : clamp(rc->q_1_frame / 8, 1, 16);
    }
  } else {
    max_delta_down = clamp(rc->q_1_frame / 4, 1, 32);
    max_delta_up = overshoot_buffer_low ? 48 : 16;
  }
  const int change_avg_frame_bandwidth =
      abs(rc->avg_frame_bandwidth - rc->prev_avg_frame_bandwidth) >
      0.1 * (rc->avg_frame_bandwidth);
  // If resolution changes or avg_frame_bandwidth significantly changed,
  // then set this flag to indicate change in target bits per macroblock.
  const int change_target_bits_mb =
      cm->prev_frame &&
      (cm->width != cm->prev_frame->width ||
       cm->height != cm->prev_frame->height || change_avg_frame_bandwidth);
  if (cpi->is_screen_content_type && q < 8) {
    const int mbs = av2_get_MBs(cm->width, cm->height);
    const int target_bits_per_mb =
        (int)(((uint64_t)rc->this_frame_target << BPER_MB_NORMBITS) / mbs);
    const int q_min = 8 - AVMMAX(0, target_bits_per_mb - 2400) / 600;
    q = AVMMAX(q, q_min);
  }
  // Apply some control/clamp to QP under certain conditions.
  if (cm->current_frame.frame_type != KEY_FRAME && rc->frames_since_key > 1 &&
      rc->q_1_frame > 0 && rc->q_2_frame > 0 && !change_target_bits_mb &&
      (!cpi->oxcf.rc_cfg.gf_cbr_boost_pct || (level > 1))) {
    const bool bypass_lowres_qclamp =
        cpi->oxcf.mode == REALTIME && !cpi->is_screen_content_type &&
        cm->width * cm->height < 640 * 360 &&
        rc->buffer_level > (rc->optimal_buffer_level >> 2);
    // If in the previous two frames we have seen both overshoot and undershoot
    // clamp Q between the two.
    if (!bypass_lowres_qclamp && rc->rc_1_frame * rc->rc_2_frame == -1 &&
        rc->q_1_frame != rc->q_2_frame && !overshoot_buffer_low) {
      int qclamp = clamp(q, AVMMIN(rc->q_1_frame, rc->q_2_frame),
                         AVMMAX(rc->q_1_frame, rc->q_2_frame));
      // If the previous frame had overshoot and the current q needs to
      // increase above the clamped value, reduce the clamp for faster reaction
      // to overshoot.
      if (rc->rc_1_frame == -1 && q > qclamp && rc->frames_since_key > 10)
        q = (q + qclamp) >> 1;
      else
        q = qclamp;
    }
    // Adjust Q based on source content change from scene detection.
    if (cpi->sf.rt_sf.check_scene_detection && rc->prev_avg_source_sad > 0 &&
        rc->frames_since_key > 10 && rc->frame_source_sad > 0) {
      const int bit_depth = cm->seq_params.bit_depth;
      const double delta =
          (double)rc->avg_source_sad / (double)rc->prev_avg_source_sad - 1.0;
      // Push Q downwards if content change is decreasing and buffer level
      // is stable (at least 1/4-optimal level), so not overshooting. Do so
      // only for high Q to avoid excess overshoot.
      // Else reduce decrease in Q from previous frame if content change is
      // increasing and buffer is below max (so not undershooting).
      if (delta < 0.0 && rc->buffer_level > (rc->optimal_buffer_level >> 2) &&
          q > (rc->worst_quality >> 1)) {
        const double q_adj_factor = 1.0 + 0.5 * tanh(4.0 * delta);
        const double q_val = av2_convert_qindex_to_q(q, bit_depth);
        q += av2_compute_qdelta(rc, q_val, q_val * q_adj_factor, bit_depth);
      } else if (rc->q_1_frame - q > 0 && delta > 0.1 &&
                 rc->buffer_level < AVMMIN(rc->maximum_buffer_size,
                                           rc->optimal_buffer_level << 1)) {
        q = (3 * q + rc->q_1_frame) >> 2;
      }
    }
    // For non-screen content in the early frames after a keyframe, allow Q to
    // step down faster after an overshoot when motion is low and non-zero, and
    // not recovering from a high-SAD scene cut.
    if (rc->avg_source_sad > 0 && rc->frame_source_sad < 10000 &&
        rc->avg_source_sad < 15000 && rc->rc_1_frame == -1 &&
        rc->frames_since_key < 60 && !cpi->is_screen_content_type) {
      q -= 16;
    }
    // Gentle adjustment to Q when cyclic refresh was active on previous frame
    // and blocks were refreshed, and no scene cut or high motion, and buffer
    // level is healthy.
    if (cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ &&
        !cpi->is_screen_content_type && rc->frames_since_key > 10 &&
        (cpi->cyclic_refresh->actual_num_seg1_blocks > 0 ||
         cpi->cyclic_refresh->actual_num_seg2_blocks > 0) &&
        rc->buffer_level > (rc->optimal_buffer_level >> 1) &&
        rc->rc_1_frame != -1 && q < rc->q_1_frame) {
      q = (3 * q + rc->q_1_frame) >> 2;
    }
    // Limit the decrease in Q from previous frame.
    if (rc->q_1_frame - q > max_delta_down) q = rc->q_1_frame - max_delta_down;
    // Limit the increase in Q from previous frame.
    else if (q - rc->q_1_frame > max_delta_up)
      q = rc->q_1_frame + max_delta_up;
  }
  // For single spatial layer: if resolution has increased push q closer
  // to the active_worst to avoid excess overshoot.
  if (cm->prev_frame && (cm->width * cm->height >
                         1.5 * cm->prev_frame->width * cm->prev_frame->height))
    q = (q + active_worst_quality) >> 1;
  return AVMMAX(AVMMIN(q, cpi->rc.worst_quality), cpi->rc.best_quality);
}

static const RATE_FACTOR_LEVEL rate_factor_levels[FRAME_UPDATE_TYPES] = {
  KF_STD,        // KF_UPDATE
  INTER_NORMAL,  // LF_UPDATE
  GF_ARF_STD,    // GF_UPDATE
  GF_ARF_STD,    // ARF_UPDATE
  INTER_NORMAL,  // OVERLAY_UPDATE
  INTER_NORMAL,  // INTNL_OVERLAY_UPDATE
  GF_ARF_LOW,    // INTNL_ARF_UPDATE
  KF_STD,        // KFFLT_UPDATE
  INTER_NORMAL,  // KFFLT_OVERLAY_UPDATE
  INTER_NORMAL,  // FWD_KF_OVERLAY_UPDATE
  INTER_NORMAL,  // FWD_KF_SUCCESSOR_UPDATE
};

static RATE_FACTOR_LEVEL get_rate_factor_level_idx(
    const GF_GROUP *const gf_group, int gf_index) {
  const FRAME_UPDATE_TYPE update_type = gf_group->update_type[gf_index];
  assert(update_type < FRAME_UPDATE_TYPES);
  return rate_factor_levels[update_type];
}

static RATE_FACTOR_LEVEL get_rate_factor_level(const GF_GROUP *const gf_group) {
  return get_rate_factor_level_idx(gf_group, gf_group->index);
}

static double get_rate_correction_factor_idx(const AV2_COMP *cpi, int width,
                                             int height, int gf_index) {
  const RATE_CONTROL *const rc = &cpi->rc;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int level = gf_group->layer_depth[gf_index];
  double rcf;

  if (cpi->common.current_frame.frame_type == KEY_FRAME) {
    rcf = rc->rate_correction_factors[KF_STD];
  } else if (is_stat_consumption_stage(cpi)) {
    const RATE_FACTOR_LEVEL rf_lvl =
        get_rate_factor_level_idx(&cpi->gf_group, gf_index);
    const int arf_layer = AVMMIN(level, MAX_ARF_LAYERS);
    if (rf_lvl != KF_STD && arf_layer >= 1 && arf_layer <= MAX_ARF_LAYERS) {
      if (rc->pyr_rcf_initialized[arf_layer]) {
        rcf = rc->pyr_rate_correction_factors[arf_layer];
      } else {
        // Conservative hierarchical cold-start prior from nearest initialized
        // parent layer so deeper layers do not severely under-predict on
        // frame 1.
        int parent = -1;
        for (int p = arf_layer - 1; p >= 1; --p) {
          if (rc->pyr_rcf_initialized[p]) {
            parent = p;
            break;
          }
        }
        if (parent >= 1) {
          rcf = AVMMAX(0.35, rc->pyr_rate_correction_factors[parent] *
                                 pow(0.85, (double)(arf_layer - parent)));
        } else {
          rcf = rc->rate_correction_factors[rf_lvl];
        }
      }
    } else {
      rcf = rc->rate_correction_factors[rf_lvl];
    }
  } else {
    if (level <= 1 && (cpi->oxcf.rc_cfg.mode != AVM_CBR ||
                       cpi->oxcf.rc_cfg.gf_cbr_boost_pct > 20))
      rcf = rc->rate_correction_factors[GF_ARF_STD];
    else
      rcf = rc->rate_correction_factors[INTER_NORMAL];
  }
  rcf *= resize_rate_factor(&cpi->oxcf.frm_dim_cfg, width, height);
  return fclamp(rcf, MIN_BPB_FACTOR, MAX_BPB_FACTOR);
}

/*!\brief Gets a rate vs Q correction factor
 *
 * This function returns the current value of a correction factor used to
 * dynamilcally adjust the relationship between Q and the expected number
 * of bits for the frame.
 *
 * \ingroup rate_control
 * \param[in]   cpi                   Top level encoder instance structure
 * \param[in]   width                 Frame width
 * \param[in]   height                Frame height
 *
 * \return Returns a correction factor for the current frame
 */
static double get_rate_correction_factor(const AV2_COMP *cpi, int width,
                                         int height) {
  return get_rate_correction_factor_idx(cpi, width, height,
                                        cpi->gf_group.index);
}

/*!\brief Sets a rate vs Q correction factor
 *
 * This function updates the current value of a correction factor used to
 * dynamilcally adjust the relationship between Q and the expected number
 * of bits for the frame.
 *
 * \ingroup rate_control
 * \param[in]   cpi                   Top level encoder instance structure
 * \param[in]   factor                New correction factor
 * \param[in]   width                 Frame width
 * \param[in]   height                Frame height
 *
 * No return value but updates the rate correction factor for the
 * current frame type in cpi->rc.
 */
static void set_rate_correction_factor(AV2_COMP *cpi, double factor, int width,
                                       int height) {
  RATE_CONTROL *const rc = &cpi->rc;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int level = gf_group->layer_depth[gf_group->index];

  // Normalize RCF to account for the size-dependent scaling factor.
  factor /= resize_rate_factor(&cpi->oxcf.frm_dim_cfg, width, height);

  factor = fclamp(factor, MIN_BPB_FACTOR, MAX_BPB_FACTOR);

  if (cpi->common.current_frame.frame_type == KEY_FRAME) {
    rc->rate_correction_factors[KF_STD] = factor;
    rc->pyr_rate_correction_factors[0] = factor;
    rc->pyr_rcf_initialized[0] = 1;
  } else if (is_stat_consumption_stage(cpi)) {
    const RATE_FACTOR_LEVEL rf_lvl = get_rate_factor_level(&cpi->gf_group);
    rc->rate_correction_factors[rf_lvl] = factor;
    const int arf_layer = AVMMIN(level, MAX_ARF_LAYERS);
    if (rf_lvl != KF_STD && arf_layer >= 1 && arf_layer <= MAX_ARF_LAYERS) {
      rc->pyr_rate_correction_factors[arf_layer] = factor;
      rc->pyr_rcf_initialized[arf_layer] = 1;
    }
  } else {
    if (level <= 1 && (cpi->oxcf.rc_cfg.mode != AVM_CBR ||
                       cpi->oxcf.rc_cfg.gf_cbr_boost_pct > 20))
      rc->rate_correction_factors[GF_ARF_STD] = factor;
    else
      rc->rate_correction_factors[INTER_NORMAL] = factor;
  }
}

// On BRU frames, at least half (or all) of the superblocks are skipped via
// BRU_INACTIVE_SB. Allow elevated post-scene-change rate_correction_factor
// values to relax down to half of the single-frame equilibrium at rc_qindex
// so Q can step down normally, without collapsing to MIN_BPB_FACTOR and
// triggering large bit spikes when full-frame refinement resumes.
static double get_cbr_bru_min_bpb_factor(const AV2_COMP *cpi, int rc_qindex,
                                         int mbs) {
  const int target_bits_per_mb =
      (int)(((uint64_t)cpi->rc.this_frame_target << BPER_MB_NORMBITS) /
            AVMMAX(mbs, 1));
  const double q_val =
      av2_convert_qindex_to_q(rc_qindex, cpi->common.seq_params.bit_depth);
  const int enumerator = cpi->is_screen_content_type ? 375000 : 750000;
  return AVMMAX(MIN_BPB_FACTOR, 0.50 * target_bits_per_mb * q_val / enumerator);
}

void av2_rc_update_rate_correction_factors(AV2_COMP *cpi, int width,
                                           int height) {
  const AV2_COMMON *const cm = &cpi->common;
  double correction_factor = 1.0;
  double rate_correction_factor =
      get_rate_correction_factor(cpi, width, height);
  double adjustment_limit;
  const int MBs = av2_get_MBs(width, height);

  int projected_size_based_on_q = 0;

  // Do not update the rate factors for arf overlay frames.
  if (cpi->rc.is_src_frame_alt_ref) return;

  // Don't update rate correction factors here on scene changes as
  // it is already reset in av2_encodedframe_overshoot_cbr(),
  // but reset variables related to previous frame q and size.
  if (cpi->sf.rt_sf.overshoot_detection_cbr == FAST_DETECTION_MAXQ &&
      cpi->rc.high_source_sad && !frame_is_intra_only(cm)) {
    cpi->rc.q_2_frame = cm->quant_params.base_qindex;
    cpi->rc.q_1_frame = cm->quant_params.base_qindex;
    cpi->rc.rc_2_frame = 0;
    cpi->rc.rc_1_frame = 0;
    return;
  }

  // Clear down mmx registers to allow floating point in what follows
  avm_clear_system_state();

  const bool is_cbr_bru_frame = cpi->sf.rt_sf.rtc_enable_bru && cm->bru.enabled;
  const int rc_qindex = (is_cbr_bru_frame && cm->bru.frame_inactive_flag)
                            ? cpi->rc.unresized_base_qindex
                            : cm->quant_params.base_qindex;

  // Work out how big we would have expected the frame to be at this Q given
  // the current correction factor.
  if (cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ && cpi->common.seg.enabled) {
    projected_size_based_on_q =
        av2_cyclic_refresh_estimate_bits_at_q(cpi, rate_correction_factor);
  } else {
    projected_size_based_on_q = av2_estimate_bits_at_q(
        cm->current_frame.frame_type, rc_qindex, MBs, rate_correction_factor,
        cm->seq_params.bit_depth, cpi->is_screen_content_type);
  }
  // Work out a size correction factor in floating point (avoiding integer
  // truncation bias) and clamp lower bound to 0.25 like libaom.
  if (projected_size_based_on_q > FRAME_OVERHEAD_BITS)
    correction_factor = (double)cpi->rc.projected_frame_size /
                        (double)projected_size_based_on_q;
  correction_factor = AVMMAX(correction_factor, 0.25);

  double min_bpb_factor = MIN_BPB_FACTOR;
  if (is_cbr_bru_frame && correction_factor < 1.0) {
    min_bpb_factor = get_cbr_bru_min_bpb_factor(cpi, rc_qindex, MBs);
    if (rate_correction_factor <= min_bpb_factor) {
      correction_factor = 1.0;
    }
  }

  cpi->rc.q_2_frame = cpi->rc.q_1_frame;
  cpi->rc.q_1_frame = rc_qindex;
  cpi->rc.rc_2_frame = cpi->rc.rc_1_frame;
  if (correction_factor > 1.1)
    cpi->rc.rc_1_frame = -1;
  else if (correction_factor < 0.9 && !is_cbr_bru_frame)
    cpi->rc.rc_1_frame = 1;
  else
    cpi->rc.rc_1_frame = 0;

  // Decide how heavily to dampen the adjustment (libaom symmetric formula).
  if (correction_factor > 0.0) {
    if (cpi->is_screen_content_type) {
      adjustment_limit =
          0.25 + 0.5 * AVMMIN(0.5, fabs(log10(correction_factor)));
    } else {
      adjustment_limit =
          0.25 + 0.75 * AVMMIN(0.5, fabs(log10(correction_factor)));
    }
  } else {
    adjustment_limit = 0.75;
  }

  if (correction_factor > 1.01) {
    // We are not already at the worst allowable quality.
    // Dampen upward rate-correction jumps during cyclic-refresh bursts on
    // non-screen content so base Q does not overreact and hoard buffer.
    if (cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ &&
        cpi->cyclic_refresh->apply_cyclic_refresh &&
        !cpi->is_screen_content_type && cpi->rc.frames_since_key > 1) {
      adjustment_limit = AVMMIN(0.25, adjustment_limit);
    }
    correction_factor = 1.0 + ((correction_factor - 1.0) * adjustment_limit);
    rate_correction_factor *= correction_factor;
    if (rate_correction_factor > MAX_BPB_FACTOR)
      rate_correction_factor = MAX_BPB_FACTOR;
  } else if (correction_factor < 0.99) {
    // Symmetric reciprocal damping matching libaom.
    correction_factor = 1.0 / correction_factor;
    correction_factor = 1.0 + ((correction_factor - 1.0) * adjustment_limit);
    correction_factor = 1.0 / correction_factor;
    rate_correction_factor *= correction_factor;
    if (rate_correction_factor < min_bpb_factor)
      rate_correction_factor = min_bpb_factor;
  }

  set_rate_correction_factor(cpi, rate_correction_factor, width, height);
}

// Calculate rate for the given 'q'.
static int get_bits_per_mb(const AV2_COMP *cpi, int use_cyclic_refresh,
                           double correction_factor, int q) {
  const AV2_COMMON *const cm = &cpi->common;
  return use_cyclic_refresh
             ? av2_cyclic_refresh_rc_bits_per_mb(cpi, q, correction_factor)
             : av2_rc_bits_per_mb(cm->current_frame.frame_type, q,
                                  correction_factor, cm->seq_params.bit_depth,
                                  cpi->is_screen_content_type);
}

/*!\brief Searches for a Q index value predicted to give an average macro
 * block rate closest to the target value.
 *
 * Similar to find_qindex_by_rate() function, but returns a q index with a
 * rate just above or below the desired rate, depending on which of the two
 * rates is closer to the desired rate.
 * Also, respects the selected aq_mode when computing the rate.
 *
 * \ingroup rate_control
 * \param[in]   desired_bits_per_mb   Target bits per mb
 * \param[in]   cpi                   Top level encoder instance structure
 * \param[in]   correction_factor     Current Q to rate correction factor
 * \param[in]   best_qindex           Min allowed Q value.
 * \param[in]   worst_qindex          Max allowed Q value.
 *
 * \return Returns a correction factor for the current frame
 */
static int find_closest_qindex_by_rate(int desired_bits_per_mb,
                                       const AV2_COMP *cpi,
                                       double correction_factor,
                                       int best_qindex, int worst_qindex) {
  const int use_cyclic_refresh = cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ &&
                                 cpi->cyclic_refresh->apply_cyclic_refresh;

  // Find 'qindex' based on 'desired_bits_per_mb'.
  assert(best_qindex <= worst_qindex);
  // Handle non-monotonic qindex=0 (lossless) separately before binary search.
  if (best_qindex == 0 && worst_qindex > 0) {
    const int q1_bpm =
        get_bits_per_mb(cpi, use_cyclic_refresh, correction_factor, 1);
    if (desired_bits_per_mb > q1_bpm) return 0;
    best_qindex = 1;
  }
  int low = best_qindex;
  int high = worst_qindex;
  while (low < high) {
    const int mid = (low + high) >> 1;
    const int mid_bits_per_mb =
        get_bits_per_mb(cpi, use_cyclic_refresh, correction_factor, mid);
    if (mid_bits_per_mb > desired_bits_per_mb) {
      low = mid + 1;
    } else {
      high = mid;
    }
  }
  assert(low == high);

  // Calculate rate difference of this q index from the desired rate.
  const int curr_q = low;
  const int curr_bits_per_mb =
      get_bits_per_mb(cpi, use_cyclic_refresh, correction_factor, curr_q);
  const int curr_bit_diff = (curr_bits_per_mb <= desired_bits_per_mb)
                                ? desired_bits_per_mb - curr_bits_per_mb
                                : INT_MAX;
  assert((curr_bit_diff != INT_MAX && curr_bit_diff >= 0) ||
         curr_q == worst_qindex);

  // Calculate rate difference for previous q index too.
  const int prev_q = curr_q - 1;
  int prev_bit_diff;
  if (curr_bit_diff == INT_MAX || curr_q == best_qindex) {
    prev_bit_diff = INT_MAX;
  } else {
    const int prev_bits_per_mb =
        get_bits_per_mb(cpi, use_cyclic_refresh, correction_factor, prev_q);
    assert(prev_bits_per_mb > desired_bits_per_mb);
    prev_bit_diff = prev_bits_per_mb - desired_bits_per_mb;
  }

  // Pick one of the two q indices, depending on which one has rate closer to
  // the desired rate.
  return (curr_bit_diff <= prev_bit_diff) ? curr_q : prev_q;
}

static int rc_regulate_q_for_idx(const AV2_COMP *cpi, int target_bits_per_frame,
                                 int active_best_quality,
                                 int active_worst_quality, int width,
                                 int height, int gf_index) {
  const int MBs = av2_get_MBs(width, height);
  const double correction_factor =
      get_rate_correction_factor_idx(cpi, width, height, gf_index);
  const int target_bits_per_mb =
      (int)(((uint64_t)target_bits_per_frame << BPER_MB_NORMBITS) / MBs);

  int q =
      find_closest_qindex_by_rate(target_bits_per_mb, cpi, correction_factor,
                                  active_best_quality, active_worst_quality);
  if (cpi->oxcf.rc_cfg.mode == AVM_CBR && has_no_stats_stage(cpi))
    return adjust_q_cbr(cpi, q, active_worst_quality);

  return q;
}

int av2_rc_regulate_q(const AV2_COMP *cpi, int target_bits_per_frame,
                      int active_best_quality, int active_worst_quality,
                      int width, int height) {
  return rc_regulate_q_for_idx(cpi, target_bits_per_frame, active_best_quality,
                               active_worst_quality, width, height,
                               cpi->gf_group.index);
}

static int get_active_quality(int q, int gfu_boost, int low, int high,
                              int *low_motion_minq, int *high_motion_minq) {
  if (gfu_boost > high) {
    return low_motion_minq[q];
  } else if (gfu_boost < low) {
    return high_motion_minq[q];
  } else {
    const int gap = high - low;
    const int offset = high - gfu_boost;
    const int qdiff = high_motion_minq[q] - low_motion_minq[q];
    const int adjustment = ((offset * qdiff) + (gap >> 1)) / gap;
    return low_motion_minq[q] + adjustment;
  }
}

static int get_kf_active_quality(const RATE_CONTROL *const rc, int q,
                                 avm_bit_depth_t bit_depth) {
  int *kf_low_motion_minq;
  int *kf_high_motion_minq;
  ASSIGN_MINQ_TABLE(bit_depth, kf_low_motion_minq);
  ASSIGN_MINQ_TABLE(bit_depth, kf_high_motion_minq);
  return get_active_quality(q, rc->kf_boost, kf_low, kf_high,
                            kf_low_motion_minq, kf_high_motion_minq);
}

static int get_gf_active_quality(const RATE_CONTROL *const rc, int q,
                                 int is_lowdelay, avm_bit_depth_t bit_depth) {
  if (is_lowdelay) {
    int *arfgf_ld_low_motion_minq;
    int *arfgf_ld_high_motion_minq;
    ASSIGN_MINQ_TABLE(bit_depth, arfgf_ld_low_motion_minq);
    ASSIGN_MINQ_TABLE(bit_depth, arfgf_ld_high_motion_minq);
    return get_active_quality(q, rc->gfu_boost, gf_low, gf_high,
                              arfgf_ld_low_motion_minq,
                              arfgf_ld_high_motion_minq);
  } else {
    int *arfgf_low_motion_minq;
    int *arfgf_high_motion_minq;
    ASSIGN_MINQ_TABLE(bit_depth, arfgf_low_motion_minq);
    ASSIGN_MINQ_TABLE(bit_depth, arfgf_high_motion_minq);
    return get_active_quality(q, rc->gfu_boost, gf_low, gf_high,
                              arfgf_low_motion_minq, arfgf_high_motion_minq);
  }
}

static int get_gf_high_motion_quality(int q, int is_lowdelay,
                                      avm_bit_depth_t bit_depth) {
  if (is_lowdelay) {
    int *arfgf_ld_high_motion_minq;
    ASSIGN_MINQ_TABLE(bit_depth, arfgf_ld_high_motion_minq);
    return arfgf_ld_high_motion_minq[q];
  } else {
    int *arfgf_high_motion_minq;
    ASSIGN_MINQ_TABLE(bit_depth, arfgf_high_motion_minq);
    return arfgf_high_motion_minq[q];
  }
}

static int calc_active_worst_quality_no_stats_vbr(const AV2_COMP *cpi) {
  const RATE_CONTROL *const rc = &cpi->rc;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int level = gf_group->layer_depth[gf_group->index];
  const unsigned int curr_frame = cpi->common.current_frame.frame_number;
  int active_worst_quality;

  if (cpi->common.current_frame.frame_type == KEY_FRAME) {
    active_worst_quality =
        curr_frame == 0 ? rc->worst_quality : rc->last_q[KEY_FRAME] * 2;
  } else {
    if (!rc->is_src_frame_alt_ref && level <= 1) {
      active_worst_quality = curr_frame == 1 ? rc->last_q[KEY_FRAME] * 5 / 4
                                             : rc->last_q[INTER_FRAME];
    } else {
      active_worst_quality = curr_frame == 1 ? rc->last_q[KEY_FRAME] * 2
                                             : rc->last_q[INTER_FRAME] * 2;
    }
  }
  return AVMMIN(active_worst_quality, rc->worst_quality);
}

// Adjust active_worst_quality level based on buffer level.
static int calc_active_worst_quality_no_stats_cbr(const AV2_COMP *cpi) {
  // Adjust active_worst_quality: If buffer is above the optimal/target level,
  // bring active_worst_quality down depending on fullness of buffer.
  // If buffer is below the optimal level, let the active_worst_quality go from
  // ambient Q (at buffer = optimal level) to worst_quality level
  // (at buffer = critical level).
  const AV2_COMMON *const cm = &cpi->common;
  const RATE_CONTROL *rc = &cpi->rc;
  // Buffer level below which we push active_worst to worst_quality.
  int64_t critical_level = rc->optimal_buffer_level >> 3;
  int64_t buff_lvl_step = 0;
  int adjustment = 0;
  int active_worst_quality;
  int ambient_qp;
  if (cm->current_frame.frame_type == KEY_FRAME) return rc->worst_quality;
  // For ambient_qp we use minimum of avg_frame_qindex[KEY_FRAME/INTER_FRAME]
  // for the first few frames following key frame. These are both initialized
  // to worst_quality and updated with (3/4, 1/4) average in postencode_update.
  // So for first few frames following key, the qp of that key frame is weighted
  // into the active_worst_quality setting.
  ambient_qp = (cm->current_frame.frame_number < 5)
                   ? AVMMIN(rc->avg_frame_qindex[INTER_FRAME],
                            rc->avg_frame_qindex[KEY_FRAME])
                   : rc->avg_frame_qindex[INTER_FRAME];
  ambient_qp = AVMMIN(rc->worst_quality, ambient_qp);

  if (rc->buffer_level > rc->optimal_buffer_level) {
    // Adjust down.
    int max_adjustment_down;
    if (cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ &&
        cpi->is_screen_content_type) {
      active_worst_quality = AVMMIN(rc->worst_quality, ambient_qp);
      max_adjustment_down = AVMMIN(4, active_worst_quality / 16);
    } else {
      active_worst_quality = AVMMIN(rc->worst_quality, ambient_qp * 5 / 4);
      max_adjustment_down = active_worst_quality / 3;
    }
    if (max_adjustment_down) {
      buff_lvl_step = ((rc->maximum_buffer_size - rc->optimal_buffer_level) /
                       max_adjustment_down);
      if (buff_lvl_step)
        adjustment = (int)((rc->buffer_level - rc->optimal_buffer_level) /
                           buff_lvl_step);
      active_worst_quality -= adjustment;
    }
  } else if (rc->buffer_level > critical_level) {
    // Adjust up from ambient Q towards worst_quality as buffer drains from
    // optimal_buffer_level to critical_level.
    if (critical_level) {
      buff_lvl_step = (rc->optimal_buffer_level - critical_level);
      if (buff_lvl_step) {
        adjustment = (int)((rc->worst_quality - ambient_qp) *
                           (rc->optimal_buffer_level - rc->buffer_level) /
                           buff_lvl_step);
      }
      if (cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ &&
          cpi->cyclic_refresh->apply_cyclic_refresh &&
          (cpi->cyclic_refresh->actual_num_seg1_blocks > 0 ||
           cpi->cyclic_refresh->actual_num_seg2_blocks > 0) &&
          rc->frames_since_key > 4 &&
          rc->buffer_level > (rc->optimal_buffer_level >> 1)) {
        adjustment >>= 1;
      }
      active_worst_quality = ambient_qp + adjustment;
    } else {
      active_worst_quality = rc->worst_quality;
    }
  } else {
    // Set to worst_quality if buffer is below critical level.
    active_worst_quality = rc->worst_quality;
  }
  return active_worst_quality;
}

// Calculate the active_best_quality level.
static int calc_active_best_quality_no_stats_cbr(const AV2_COMP *cpi,
                                                 int active_worst_quality,
                                                 int width, int height) {
  const AV2_COMMON *const cm = &cpi->common;
  const RATE_CONTROL *const rc = &cpi->rc;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int level = gf_group->layer_depth[gf_group->index];
  const CurrentFrame *const current_frame = &cm->current_frame;
  int *rtc_minq;
  const int bit_depth = cm->seq_params.bit_depth;
  int active_best_quality = rc->best_quality;
  ASSIGN_MINQ_TABLE(bit_depth, rtc_minq);

  if (frame_is_intra_only(cm)) {
    // Handle the special case for key frames forced when we have reached
    // the maximum key frame interval. Here force the Q to a range
    // based on the ambient Q to reduce the risk of popping.
    if (rc->this_key_frame_forced) {
      int qindex = rc->last_boosted_qindex;
      double last_boosted_q = av2_convert_qindex_to_q(qindex, bit_depth);
      int delta_qindex = av2_compute_qdelta(rc, last_boosted_q,
                                            (last_boosted_q * 0.75), bit_depth);
      active_best_quality = AVMMAX(qindex + delta_qindex, rc->best_quality);
    } else if (current_frame->frame_number > 0) {
      // not first frame of one pass and kf_boost is set
      double q_adj_factor = 1.0;
      double q_val;
      active_best_quality =
          get_kf_active_quality(rc, rc->avg_frame_qindex[KEY_FRAME], bit_depth);
      // Allow somewhat lower kf minq with small image formats.
      if ((width * height) <= (352 * 288)) {
        q_adj_factor -= 0.25;
      }
      // Convert the adjustment factor to a qindex delta
      // on active_best_quality.
      q_val = av2_convert_qindex_to_q(active_best_quality, bit_depth);
      active_best_quality +=
          av2_compute_qdelta(rc, q_val, q_val * q_adj_factor, bit_depth);
    }
  } else if (!rc->is_src_frame_alt_ref && cpi->oxcf.rc_cfg.gf_cbr_boost_pct &&
             level <= 1) {
    // Use the lower of active_worst_quality and recent
    // average Q as basis for GF/ARF best Q limit unless last frame was
    // a key frame.
    int q = active_worst_quality;
    if (rc->frames_since_key > 1 &&
        rc->avg_frame_qindex[INTER_FRAME] < active_worst_quality) {
      q = rc->avg_frame_qindex[INTER_FRAME];
    }
    active_best_quality = get_gf_active_quality(
        rc, q, cpi->oxcf.gf_cfg.lag_in_frames == 0, bit_depth);
  } else {
    // Use the lower of active_worst_quality and recent/average Q.
    FRAME_TYPE frame_type =
        (current_frame->frame_number > 1) ? INTER_FRAME : KEY_FRAME;
    if (rc->avg_frame_qindex[frame_type] < active_worst_quality)
      active_best_quality = rtc_minq[rc->avg_frame_qindex[frame_type]];
    else
      active_best_quality = rtc_minq[active_worst_quality];
  }
  if (rc->buffer_level > rc->optimal_buffer_level) {
    int max_adjustment_down = (active_best_quality - rc->best_quality) / 2;
    if (max_adjustment_down) {
      int64_t buff_lvl_step =
          ((rc->maximum_buffer_size - rc->optimal_buffer_level) /
           max_adjustment_down);
      if (buff_lvl_step) {
        int adjustment = (int)((rc->buffer_level - rc->optimal_buffer_level) /
                               buff_lvl_step);
        active_best_quality -= adjustment;
      }
    }
  }
  return active_best_quality;
}

/*!\brief Picks q and q bounds given CBR rate control parameters in \c cpi->rc.
 *
 * Handles the special case when using:
 * - Constant bit-rate mode: \c cpi->oxcf.rc_cfg.mode == \ref AVM_CBR, and
 * - 1-pass encoding without LAP (look-ahead processing), so 1st pass stats are
 * NOT available.
 *
 * \ingroup rate_control
 * \param[in]       cpi          Top level encoder structure
 * \param[in]       width        Coded frame width
 * \param[in]       height       Coded frame height
 * \param[out]      bottom_index Bottom bound for q index (best quality)
 * \param[out]      top_index    Top bound for q index (worst quality)
 * \return Returns selected q index to be used for encoding this frame.
 */
static int rc_pick_q_and_bounds_no_stats_cbr(const AV2_COMP *cpi, int width,
                                             int height, int *bottom_index,
                                             int *top_index) {
  const AV2_COMMON *const cm = &cpi->common;
  const RATE_CONTROL *const rc = &cpi->rc;
  const CurrentFrame *const current_frame = &cm->current_frame;
  int q;
  const int bit_depth = cm->seq_params.bit_depth;
  int active_worst_quality = calc_active_worst_quality_no_stats_cbr(cpi);
  int active_best_quality = calc_active_best_quality_no_stats_cbr(
      cpi, active_worst_quality, width, height);
  assert(has_no_stats_stage(cpi));
  assert(cpi->oxcf.rc_cfg.mode == AVM_CBR);

  // AV2 BRU disallows coded_lossless/all_lossless (base_qindex == 0). Keep the
  // CBR quantizer floor at 1 whenever non-lossless CBR BRU is active.
  int best_quality = rc->best_quality;
  if (cpi->sf.rt_sf.rtc_enable_bru &&
      !is_lossless_requested(&cpi->oxcf.rc_cfg) && rc->worst_quality >= 1) {
    best_quality = AVMMAX(best_quality, 1);
  }

  // Clip the active best and worst quality values to limits
  active_best_quality =
      clamp(active_best_quality, best_quality, rc->worst_quality);
  active_worst_quality =
      clamp(active_worst_quality, active_best_quality, rc->worst_quality);

  *top_index = active_worst_quality;
  *bottom_index = active_best_quality;

  // Limit Q range for the adaptive loop.
  if (current_frame->frame_type == KEY_FRAME && !rc->this_key_frame_forced &&
      current_frame->frame_number != 0) {
    int qdelta = 0;
    avm_clear_system_state();
    qdelta = av2_compute_qdelta_by_rate(&cpi->rc, current_frame->frame_type,
                                        active_worst_quality, 2.0,
                                        cpi->is_screen_content_type, bit_depth);
    *top_index = active_worst_quality + qdelta;
    *top_index = AVMMAX(*top_index, *bottom_index);
  }

  // Special case code to try and match quality with forced key frames
  if (current_frame->frame_type == KEY_FRAME && rc->this_key_frame_forced) {
    q = rc->last_boosted_qindex;
    if (cpi->sf.rt_sf.rtc_enable_bru) {
      q = clamp(q, best_quality, rc->worst_quality);
    }
  } else {
    q = av2_rc_regulate_q(cpi, rc->this_frame_target, active_best_quality,
                          active_worst_quality, width, height);
    if (q > *top_index) {
      // Special case when we are targeting the max allowed rate
      if (rc->this_frame_target >= rc->max_frame_bandwidth)
        *top_index = q;
      else
        q = *top_index;
    }
  }

  assert(*top_index <= rc->worst_quality && *top_index >= best_quality);
  assert(*bottom_index <= rc->worst_quality && *bottom_index >= best_quality);
  assert(q <= rc->worst_quality && q >= best_quality);
  return q;
}

int av2_rc_estimate_cbr_q(const AV2_COMP *cpi) {
  int bottom_index = 0;
  int top_index = 0;
  return rc_pick_q_and_bounds_no_stats_cbr(
      cpi, cpi->common.width, cpi->common.height, &bottom_index, &top_index);
}

void av2_rc_free_rtc_bru(RATE_CONTROL *rc) {
  for (int i = 0; i < REF_FRAMES; ++i) {
    avm_free(rc->rtc_bru.sb_q[i]);
    rc->rtc_bru.sb_q[i] = NULL;
  }
  avm_free(rc->rtc_bru.cur_sb_q);
  rc->rtc_bru.cur_sb_q = NULL;
  rc->rtc_bru.sb_units = 0;
  rc->rtc_bru.last_sc_base_q = 0;
  rc->rtc_bru.dpb_sync_min_q = 0;
  rc->rtc_bru.last_coded_disp = -1;
}

static int gf_group_pyramid_level(const GF_GROUP *gf_group, int gf_index) {
  return gf_group->layer_depth[gf_index];
}

static int get_active_qp(const RATE_CONTROL *rc,
                         const AV2EncoderConfig *const oxcf, int intra_only) {
  const RateControlCfg *const rc_cfg = &oxcf->rc_cfg;
  static const double cq_adjust_threshold = 0.1;
  int active_qp = rc_cfg->qp;
  (void)intra_only;
  if (rc_cfg->mode == AVM_CQ && rc->total_target_bits > 0) {
    const double x = (double)rc->total_actual_bits / rc->total_target_bits;
    if (x < cq_adjust_threshold) {
      const int offset_qp =
          ((int)oxcf->tool_cfg.bit_depth - AVM_BITS_8) * MAXQ_OFFSET;
      const int qp_8b = AVMMAX(0, active_qp - offset_qp);
      active_qp =
          offset_qp + (int)(qp_8b * (0.5 + 0.5 * x / cq_adjust_threshold));
      active_qp = clamp(active_qp, rc->best_quality, rc->worst_quality);
    }
  }
  return active_qp;
}

/*! \brief Pick q index for this frame using fixed q index offsets.
 *
 * The q index offsets are fixed in the sense that they are independent of the
 * video content. The offsets for each pyramid level are taken from
 * \c oxcf->q_cfg.fixed_qp_offsets array.
 *
 * \ingroup rate_control
 * \param[in]   oxcf        Top level encoder configuration
 * \param[in]   rc          Top level rate control structure
 * \param[in]   gf_group    Configuration of current golden frame group
 * \param[in]   gf_index    Index of this frame in the golden frame group
 * \param[in]   qp          Upper bound for q index (this may be same as
 *                          \c oxcf->qp, or slightly modified for some
 *                          special cases)
 * \param[in]   bit_depth   Bit depth of the codec (same as
 *                          \c cm->seq_params.bit_depth)
 * \return Returns selected q index to be used for encoding this frame.
 */
static int get_q_using_fixed_offsets(const AV2EncoderConfig *const oxcf,
                                     const RATE_CONTROL *const rc,
                                     const GF_GROUP *const gf_group,
                                     int gf_index, int qp, int bit_depth) {
  assert(oxcf->q_cfg.use_fixed_qp_offsets == 1 ||
         oxcf->q_cfg.use_fixed_qp_offsets == 2);
  assert(oxcf->rc_cfg.mode == AVM_Q);
  const FRAME_UPDATE_TYPE update_type = gf_group->update_type[gf_index];

  int offset_idx = -1;
  if (update_type == KF_UPDATE) {
    if (rc->frames_to_key <= 1) {
      // Image / intra-only coding: ignore offsets.
      return qp;
    }
    offset_idx = 0;
  } else if (update_type == ARF_UPDATE || update_type == GF_UPDATE ||
             update_type == INTNL_ARF_UPDATE || update_type == LF_UPDATE ||
             update_type == KFFLT_UPDATE) {
    if (gf_group->layer_depth[gf_index] >=
        oxcf->gf_cfg.gf_max_pyr_height + 1) {  // Leaf.
      return qp;  // Directly Return worst quality allowed.
    }
    offset_idx =
        AVMMIN(gf_group->layer_depth[gf_index], oxcf->gf_cfg.gf_max_pyr_height);
  } else {  // Overlay frame.
    assert(update_type == OVERLAY_UPDATE ||
           update_type == KFFLT_OVERLAY_UPDATE ||
           update_type == INTNL_OVERLAY_UPDATE ||
           update_type == FWD_KF_OVERLAY_UPDATE ||
           update_type == FWD_KF_SUCCESSOR_UPDATE);
    return qp;  // Directly Return worst quality allowed.
  }
  assert(offset_idx >= 0 && offset_idx < FIXED_QP_OFFSET_COUNT);
  assert(oxcf->q_cfg.fixed_qp_offsets[offset_idx] >= 0);

  // Get qindex offset, by first converting to 'q' and then back.
  const double q_val_orig = av2_convert_qindex_to_q(qp, bit_depth);
  const double q_val_target =
      AVMMAX(q_val_orig - oxcf->q_cfg.fixed_qp_offsets[offset_idx], 0.0);
  const int delta_qindex =
      av2_compute_qdelta(rc, q_val_orig, q_val_target, bit_depth);
  return AVMMAX(qp + delta_qindex, 0);
}

// Adjust qindex for better RDO since tcq is always on.
// This is an encoder-only adjustment. No implicit offset at the decoder side.
static int apply_tcq_qp_offset(const AV2_COMP *cpi, int qp_tcq) {
  // No qindex adjustment for lossless encoding
  if (qp_tcq == 0) return qp_tcq;
  int tcq_qp_offset_shift = 0;
  const int bit_depth = cpi->common.seq_params.bit_depth;
  if (frame_is_intra_only(&cpi->common)) {
    tcq_qp_offset_shift = bit_depth == AVM_BITS_8 ? 2
                          : AVM_BITS_10           ? 4
                                                  : QINDEX_INCR;
  } else if (cpi->common.current_frame.pyramid_level <= 1) {
    if (cpi->oxcf.q_cfg.is_ra) {
      tcq_qp_offset_shift = bit_depth == AVM_BITS_8 ? 1
                            : AVM_BITS_10           ? 2
                                                    : QINDEX_INCR;
    } else {
      tcq_qp_offset_shift = bit_depth == AVM_BITS_8 ? 2
                            : AVM_BITS_10           ? 4
                                                    : QINDEX_INCR;
    }
  } else {
    tcq_qp_offset_shift = 0;
  }
  int max_qp = MAXQ_FOR_GIVEN_BIT_DEPTH(bit_depth);
  return clamp(qp_tcq + tcq_qp_offset_shift, 0, max_qp);
}

// Logarithmic base_qindex offsets for resize denominators d = 8..16:
// round(-24 * log2(d / 8)), matching AV2's 24-steps-per-octave quantizer table
// so Qstep(d) scales with 8 / d (matching full-resolution pixel area (d /
// 8)^2).
static const int kResizeQpOffset[SCALE_NUMERATOR + 1] = { 0,   -4,  -8,
                                                          -11, -14, -17,
                                                          -19, -22, -24 };

// Q12 RDMULT scaling factors (4096 == 1.0) for resize denominators d = 8..16:
// round(4096 * sqrt(8 / d) * 2^(-(kResizeQpOffset[d - 8] - dq_exact) / 12)),
// cancelling integer qindex rounding residual in Qstep^2 while scaling RDMULT
// by sqrt(8 / d) on spatially decimated frames to account for lower inter-pixel
// correlation and avoid over-skipping detail covering (d / 8)^2 output pixels.
static const int kResizeRdmultQ12[SCALE_NUMERATOR + 1] = { 4096, 3844, 3722,
                                                           3488, 3337, 3249,
                                                           3030, 3032, 2896 };

int av2_get_resize_qp_offset(int resize_scale_denom) {
  if (resize_scale_denom <= SCALE_NUMERATOR) return 0;
  if (resize_scale_denom <= 2 * SCALE_NUMERATOR) {
    return kResizeQpOffset[resize_scale_denom - SCALE_NUMERATOR];
  }
  const int d = AVMMIN(resize_scale_denom, RESIZE_DYN_MAX_DENOM);
  const double area_ratio =
      ((double)d * (double)d) / (double)(SCALE_NUMERATOR * SCALE_NUMERATOR);
  return (int)rint(-12.0 * log2(area_ratio));
}

int av2_get_resize_qp_offset_hv(int resize_scale_denom_h,
                                int resize_scale_denom_v) {
  const int dh =
      clamp(resize_scale_denom_h, SCALE_NUMERATOR, RESIZE_DYN_MAX_DENOM);
  const int dv =
      clamp(resize_scale_denom_v, SCALE_NUMERATOR, RESIZE_DYN_MAX_DENOM);
  if (dh == dv) return av2_get_resize_qp_offset(dh);
  const double area_ratio =
      ((double)dh * (double)dv) / (double)(SCALE_NUMERATOR * SCALE_NUMERATOR);
  return (int)rint(-12.0 * log2(area_ratio));
}

int av2_get_resize_rdmult_q12(int resize_scale_denom) {
  if (resize_scale_denom <= SCALE_NUMERATOR) return 4096;
  if (resize_scale_denom <= 2 * SCALE_NUMERATOR) {
    return kResizeRdmultQ12[resize_scale_denom - SCALE_NUMERATOR];
  }
  const int d = AVMMIN(resize_scale_denom, RESIZE_DYN_MAX_DENOM);
  const double area_ratio =
      ((double)d * (double)d) / (double)(SCALE_NUMERATOR * SCALE_NUMERATOR);
  const double dq_exact = -12.0 * log2(area_ratio);
  const int dq_int = (int)rint(dq_exact);
  const double s = pow(1.0 / area_ratio, 0.25) *
                   pow(2.0, -((double)dq_int - dq_exact) / 12.0);
  return clamp((int)rint(4096.0 * s), 2048, 4096);
}

int av2_get_resize_rdmult_q12_hv(int resize_scale_denom_h,
                                 int resize_scale_denom_v) {
  const int dh =
      clamp(resize_scale_denom_h, SCALE_NUMERATOR, RESIZE_DYN_MAX_DENOM);
  const int dv =
      clamp(resize_scale_denom_v, SCALE_NUMERATOR, RESIZE_DYN_MAX_DENOM);
  if (dh == dv) return av2_get_resize_rdmult_q12(dh);
  const double area_ratio =
      ((double)dh * (double)dv) / (double)(SCALE_NUMERATOR * SCALE_NUMERATOR);
  const double dq_exact = -12.0 * log2(area_ratio);
  const int dq_int = (int)rint(dq_exact);
  const double s = pow(1.0 / area_ratio, 0.25) *
                   pow(2.0, -((double)dq_int - dq_exact) / 12.0);
  return clamp((int)rint(4096.0 * s), 2048, 4096);
}

// Adjust the coded frame's base_qindex when downscaled by
// (SCALE_NUMERATOR / dh, SCALE_NUMERATOR / dv). Clamps lossy frames to >= 1 so
// a negative offset never inadvertently triggers lossless coding (qindex == 0).
static int apply_resize_qp_offset(const AV2_COMP *cpi, int q, int *bottom_index,
                                  int *top_index) {
  if (q == 0 || is_lossless_requested(&cpi->oxcf.rc_cfg)) return q;
  const int dh = cpi->resize_scale_denom;
  const int dv = cpi->resize_scale_denom_v;
  if (dh <= SCALE_NUMERATOR && dv <= SCALE_NUMERATOR) return q;
  int offset = av2_get_resize_qp_offset_hv(dh, dv);
  if (is_dynamic_resize_mode(cpi->oxcf.resize_cfg.resize_mode) &&
      cpi->resize_dyn.base_qindex > 0) {
    const int q8_base =
        cpi->resize_dyn.base_qindex -
        ((int)cpi->common.seq_params.bit_depth - AVM_BITS_8) * MAXQ_OFFSET;
    // On anisotropic downscales (dh != dv), area-only QP scaling leaves the
    // finer-resolution axis under-allocated relative to isotropic/native GOPs.
    // On HD+ sources (matching the full-resolution axis quantizer step via
    // -12 * log2(area_ratio) - 12 * log2(ar) = -24 * log2(max(dh, dv) / 8)),
    // apply -12 * log2(ar); keep a gentler -6 * log2(ar) below HD. Taper
    // linearly to 0 over q8_base in [210, 235] to prevent low-rate tail
    // overshoots at coarse QPs.
    if (dh != dv && q8_base < 235) {
      const int dh_c = clamp(dh, SCALE_NUMERATOR, RESIZE_DYN_MAX_DENOM);
      const int dv_c = clamp(dv, SCALE_NUMERATOR, RESIZE_DYN_MAX_DENOM);
      const double ar = (double)AVMMAX(dh_c, dv_c) / (double)AVMMIN(dh_c, dv_c);
      const double taper =
          (q8_base > 210) ? 1.0 - AVMMIN((double)(q8_base - 210) / 25.0, 1.0)
                          : 1.0;
      const int orig_w = cpi->oxcf.frm_dim_cfg.width;
      const int orig_h = cpi->oxcf.frm_dim_cfg.height;
      const double ar_coeff =
          ((size_t)orig_w * (size_t)orig_h >= 1920u * 1080u ||
           AVMMAX(orig_w, orig_h) >= 1920)
              ? 12.0
              : 6.0;
      offset += (int)rint(-ar_coeff * log2(ar) * taper);
    }
    if ((dh == dv ||
         (int)dh * (int)dv >= (SCALE_NUMERATOR + 3) * (SCALE_NUMERATOR + 3)) &&
        q8_base > 210) {
      const double ramp = AVMMIN((double)(q8_base - 210) / 25.0, 1.0);
      const double mod_weight =
          (cpi->oxcf.gf_cfg.lag_in_frames == 0) ? 0.18 : 0.30;
      offset = (int)rint((double)offset * (1.0 - mod_weight * ramp));
    }
    // On frame-wide high-motion downscaled subgops (mc_acr > 0.30, area
    // reduction >= (10/8)^2), inter-prediction gain from reference frames is
    // weak, so fixed pyramid QP offsets over-boost ARFs relative to leaf
    // frames. Smoothly flatten the resize QP offset across pyramid layers
    // while keeping keyframes largely protected.
    if (cpi->resize_dyn.gf_mc_acr > 0.30 && (int)dh * (int)dv >= 100) {
      const double tilt =
          0.45 * AVMMIN((cpi->resize_dyn.gf_mc_acr - 0.30) / 0.30, 1.0);
      const int is_kf = (cpi->common.current_frame.frame_type == KEY_FRAME);
      const int ld = is_kf ? 0 : cpi->gf_group.layer_depth[cpi->gf_group.index];
      const double w = (ld == 0)   ? -0.30
                       : (ld == 1) ? -0.80
                       : (ld == 2) ? -0.20
                       : (ld == 3) ? 0.0
                                   : 0.30;
      offset = (int)rint((double)offset * (1.0 + w * tilt));
    }
  }
  const int max_qp = MAXQ_FOR_GIVEN_BIT_DEPTH(cpi->common.seq_params.bit_depth);
  q = clamp(q + offset, 1, max_qp);
  if (bottom_index != NULL && *bottom_index > q) *bottom_index = q;
  if (top_index != NULL && *top_index < q) *top_index = q;
  return q;
}

/*!\brief Picks q and q bounds given non-CBR rate control params in \c cpi->rc.
 *
 * Handles the special case when using:
 * - Any rate control other than constant bit-rate mode:
 * \c cpi->oxcf.rc_cfg.mode != \ref AVM_CBR, and
 * - 1-pass encoding without LAP (look-ahead processing), so 1st pass stats are
 * NOT available.
 *
 * \ingroup rate_control
 * \param[in]       cpi          Top level encoder structure
 * \param[in]       width        Coded frame width
 * \param[in]       height       Coded frame height
 * \param[in]       gf_index     Index of this frame in the golden frame group
 * \param[out]      bottom_index Bottom bound for q index (best quality)
 * \param[out]      top_index    Top bound for q index (worst quality)
 * \return Returns selected q index to be used for encoding this frame.
 */
static int rc_pick_q_and_bounds_no_stats(const AV2_COMP *cpi, int width,
                                         int height, int gf_index,
                                         int *bottom_index, int *top_index) {
  const AV2_COMMON *const cm = &cpi->common;
  const RATE_CONTROL *const rc = &cpi->rc;
  const CurrentFrame *const current_frame = &cm->current_frame;
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int level = gf_group->layer_depth[gf_group->index];
  const enum avm_rc_mode rc_mode = oxcf->rc_cfg.mode;

  assert(has_no_stats_stage(cpi));
  assert(rc_mode == AVM_VBR ||
         (!USE_UNRESTRICTED_Q_IN_CQ_MODE && rc_mode == AVM_CQ) ||
         rc_mode == AVM_Q);
  assert(IMPLIES(rc_mode == AVM_Q,
                 gf_group->update_type[gf_index] == ARF_UPDATE ||
                     gf_group->update_type[gf_index] == KFFLT_UPDATE));

  const int qp = get_active_qp(rc, oxcf, frame_is_intra_only(cm));
  const int bit_depth = cm->seq_params.bit_depth;

  if (oxcf->q_cfg.use_fixed_qp_offsets) {
    int qp_tcq =
        get_q_using_fixed_offsets(oxcf, rc, gf_group, gf_index, qp, bit_depth);
    qp_tcq = apply_tcq_qp_offset(cpi, qp_tcq);
    return qp_tcq;
  }

  int active_best_quality;
  int active_worst_quality = calc_active_worst_quality_no_stats_vbr(cpi);
  int q;
  int *inter_minq;
  ASSIGN_MINQ_TABLE(bit_depth, inter_minq);

  if (frame_is_intra_only(cm)) {
    if (rc_mode == AVM_Q) {
      const int qindex = qp;
      const double q_val = av2_convert_qindex_to_q(qindex, bit_depth);
      const int delta_qindex =
          av2_compute_qdelta(rc, q_val, q_val * 0.25, bit_depth);
      active_best_quality = AVMMAX(qindex + delta_qindex, rc->best_quality);
    } else if (rc->this_key_frame_forced) {
      const int qindex = rc->last_boosted_qindex;
      const double last_boosted_q = av2_convert_qindex_to_q(qindex, bit_depth);
      const int delta_qindex = av2_compute_qdelta(
          rc, last_boosted_q, last_boosted_q * 0.75, bit_depth);
      active_best_quality = AVMMAX(qindex + delta_qindex, rc->best_quality);
    } else {  // not first frame of one pass and kf_boost is set
      double q_adj_factor = 1.0;

      active_best_quality =
          get_kf_active_quality(rc, rc->avg_frame_qindex[KEY_FRAME], bit_depth);

      // Allow somewhat lower kf minq with small image formats.
      if ((width * height) <= (352 * 288)) {
        q_adj_factor -= 0.25;
      }

      // Convert the adjustment factor to a qindex delta on active_best_quality.
      {
        const double q_val =
            av2_convert_qindex_to_q(active_best_quality, bit_depth);
        active_best_quality +=
            av2_compute_qdelta(rc, q_val, q_val * q_adj_factor, bit_depth);
      }
    }
  } else if (!rc->is_src_frame_alt_ref && level <= 1) {
    // Use the lower of active_worst_quality and recent
    // average Q as basis for GF/ARF best Q limit unless last frame was
    // a key frame.
    q = (rc->frames_since_key > 1 &&
         rc->avg_frame_qindex[INTER_FRAME] < active_worst_quality)
            ? rc->avg_frame_qindex[INTER_FRAME]
            : rc->avg_frame_qindex[KEY_FRAME];
    // For constrained quality dont allow Q less than the cq level
    if (rc_mode == AVM_CQ) {
      if (q < qp) q = qp;
      active_best_quality = get_gf_active_quality(
          rc, q, cpi->oxcf.gf_cfg.lag_in_frames == 0, bit_depth);
      // Constrained quality use slightly lower active best (linear-Q scale).
      const double gf_q =
          av2_convert_qindex_to_q(active_best_quality, bit_depth);
      active_best_quality =
          AVMMAX(rc->best_quality,
                 active_best_quality +
                     av2_compute_qdelta(rc, gf_q, gf_q * 0.90, bit_depth));
    } else if (rc_mode == AVM_Q) {
      const int qindex = qp;
      const double q_val = av2_convert_qindex_to_q(qindex, bit_depth);
      const int delta_qindex =
          (level <= 1) ? av2_compute_qdelta(rc, q_val, q_val * 0.40, bit_depth)
                       : av2_compute_qdelta(rc, q_val, q_val * 0.50, bit_depth);
      active_best_quality = AVMMAX(qindex + delta_qindex, rc->best_quality);
    } else {
      active_best_quality = get_gf_active_quality(
          rc, q, cpi->oxcf.gf_cfg.lag_in_frames == 0, bit_depth);
    }
  } else {
    assert(rc_mode != AVM_Q);
    // Use the lower of active_worst_quality and recent/average Q.
    active_best_quality = (current_frame->frame_number > 1)
                              ? inter_minq[rc->avg_frame_qindex[INTER_FRAME]]
                              : inter_minq[rc->avg_frame_qindex[KEY_FRAME]];
    // For the constrained quality mode we don't want
    // q to fall below the cq level.
    if ((rc_mode == AVM_CQ) && (active_best_quality < qp)) {
      active_best_quality = qp;
    }
  }

  // Clip the active best and worst quality values to limits
  active_best_quality =
      clamp(active_best_quality, rc->best_quality, rc->worst_quality);
  active_worst_quality =
      clamp(active_worst_quality, active_best_quality, rc->worst_quality);

  *top_index = active_worst_quality;
  *bottom_index = active_best_quality;

  // Limit Q range for the adaptive loop.
  {
    int qdelta = 0;
    avm_clear_system_state();
    if (current_frame->frame_type == KEY_FRAME && !rc->this_key_frame_forced &&
        current_frame->frame_number != 0) {
      qdelta = av2_compute_qdelta_by_rate(
          &cpi->rc, current_frame->frame_type, active_worst_quality, 2.0,
          cpi->is_screen_content_type, bit_depth);
    } else if (!rc->is_src_frame_alt_ref && (level <= 1)) {
      qdelta = av2_compute_qdelta_by_rate(
          &cpi->rc, current_frame->frame_type, active_worst_quality, 1.75,
          cpi->is_screen_content_type, bit_depth);
    }
    *top_index = active_worst_quality + qdelta;
    *top_index = AVMMAX(*top_index, *bottom_index);
  }

  if (rc_mode == AVM_Q) {
    q = active_best_quality;
    // Special case code to try and match quality with forced key frames
  } else if ((current_frame->frame_type == KEY_FRAME) &&
             rc->this_key_frame_forced) {
    q = rc->last_boosted_qindex;
  } else {
    q = av2_rc_regulate_q(cpi, rc->this_frame_target, active_best_quality,
                          active_worst_quality, width, height);
    if (q > *top_index) {
      // Special case when we are targeting the max allowed rate
      if (rc->this_frame_target >= rc->max_frame_bandwidth)
        *top_index = q;
      else
        q = *top_index;
    }
  }

  assert(*top_index <= rc->worst_quality && *top_index >= rc->best_quality);
  assert(*bottom_index <= rc->worst_quality &&
         *bottom_index >= rc->best_quality);
  assert(q <= rc->worst_quality && q >= rc->best_quality);
  return q;
}

static const double arf_layer_deltas[MAX_ARF_LAYERS + 1] = { 2.50, 2.00, 1.75,
                                                             1.50, 1.25, 1.15,
                                                             1.00 };

static int frame_type_qdelta_for_idx(const AV2_COMP *cpi, int q, int gf_index) {
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const RATE_FACTOR_LEVEL rf_lvl =
      get_rate_factor_level_idx(gf_group, gf_index);
  const FRAME_TYPE frame_type = (rf_lvl == KF_STD) ? KEY_FRAME : INTER_FRAME;
  const int arf_layer = AVMMIN(gf_group->layer_depth[gf_index], MAX_ARF_LAYERS);
  const double rate_factor =
      (rf_lvl == INTER_NORMAL) ? 1.0 : arf_layer_deltas[arf_layer];
  return av2_compute_qdelta_by_rate(&cpi->rc, frame_type, q, rate_factor,
                                    cpi->is_screen_content_type,
                                    cpi->common.seq_params.bit_depth);
}

int av2_frame_type_qdelta(const AV2_COMP *cpi, int q) {
  return frame_type_qdelta_for_idx(cpi, q, cpi->gf_group.index);
}

// This unrestricted Q selection on CQ mode is useful when testing new features,
// but may lead to Q being out of range on current RC restrictions
#if USE_UNRESTRICTED_Q_IN_CQ_MODE
static int rc_pick_q_and_bounds_no_stats_cq(const AV2_COMP *cpi, int width,
                                            int height, int *bottom_index,
                                            int *top_index) {
  const AV2_COMMON *const cm = &cpi->common;
  const RATE_CONTROL *const rc = &cpi->rc;
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  const int qp = get_active_qp(rc, oxcf, frame_is_intra_only(cm));
  const int bit_depth = cm->seq_params.bit_depth;
  const int q = (int)av2_convert_qindex_to_q(qp, bit_depth);
  (void)width;
  (void)height;
  assert(has_no_stats_stage(cpi));
  assert(cpi->oxcf.rc_cfg.mode == AVM_CQ);

  *top_index = q;
  *bottom_index = q;

  return q;
}
#endif  // USE_UNRESTRICTED_Q_IN_CQ_MODE

#define STATIC_MOTION_THRESH 95
static void get_intra_q_and_bounds(const AV2_COMP *cpi, int width, int height,
                                   int *active_best, int *active_worst, int qp,
                                   int is_fwd_kf) {
  const AV2_COMMON *const cm = &cpi->common;
  const RATE_CONTROL *const rc = &cpi->rc;
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  int active_best_quality;
  int active_worst_quality = *active_worst;
  const int bit_depth = cm->seq_params.bit_depth;

  if (rc->frames_to_key <= 1 && oxcf->rc_cfg.mode == AVM_Q) {
    // If the next frame is also a key frame or the current frame is the
    // only frame in the sequence in AVM_Q mode, just use the qp as q.
    active_best_quality = qp;
    active_worst_quality = qp;
  } else if (is_fwd_kf) {
    // Handle the special case for forward reference key frames.
    // Increase the boost because this keyframe is used as a forward and
    // backward reference.
    const int qindex = rc->last_boosted_qindex;
    const double last_boosted_q = av2_convert_qindex_to_q(qindex, bit_depth);
    const int delta_qindex = av2_compute_qdelta(
        rc, last_boosted_q, last_boosted_q * 0.25, bit_depth);
    active_best_quality = AVMMAX(qindex + delta_qindex, rc->best_quality);
  } else if (rc->this_key_frame_forced) {
    // Handle the special case for key frames forced when we have reached
    // the maximum key frame interval. Here force the Q to a range
    // based on the ambient Q to reduce the risk of popping.
    double last_boosted_q;
    int delta_qindex;
    int qindex;

    if (is_stat_consumption_stage_twopass(cpi) &&
        cpi->twopass.last_kfgroup_zeromotion_pct >= STATIC_MOTION_THRESH) {
      qindex = AVMMIN(rc->last_kf_qindex, rc->last_boosted_qindex);
      active_best_quality = qindex;
      last_boosted_q = av2_convert_qindex_to_q(qindex, bit_depth);
      delta_qindex = av2_compute_qdelta(rc, last_boosted_q,
                                        last_boosted_q * 1.25, bit_depth);
      active_worst_quality =
          AVMMIN(qindex + delta_qindex, active_worst_quality);
    } else {
      qindex = rc->last_boosted_qindex;
      last_boosted_q = av2_convert_qindex_to_q(qindex, bit_depth);
      delta_qindex = av2_compute_qdelta(rc, last_boosted_q,
                                        last_boosted_q * 0.50, bit_depth);
      active_best_quality = AVMMAX(qindex + delta_qindex, rc->best_quality);
    }
  } else {
    // Not forced keyframe.
    double q_adj_factor = 1.0;
    double q_val;

    // Baseline value derived from cpi->active_worst_quality and kf boost.
    active_best_quality =
        get_kf_active_quality(rc, active_worst_quality, bit_depth);
    // In two-pass mode, apply screen-content and static-KF boost in linear
    // Q-step space rather than dividing AV2's exponential+offset qindex
    // directly.
    if (cpi->is_screen_content_type) {
      if (is_stat_consumption_stage_twopass(cpi)) {
        if (rc->frames_to_key >= 16) {
          q_adj_factor *= (oxcf->rc_cfg.mode == AVM_CQ) ? 0.90 : 0.80;
        }
      } else {
        active_best_quality /= 2;
      }
    }

    if (is_stat_consumption_stage_twopass(cpi) && rc->frames_to_key > 8 &&
        cpi->twopass.kf_zeromotion_pct >= STATIC_KF_GROUP_THRESH) {
      q_adj_factor *= 0.45;
    } else if (is_stat_consumption_stage_twopass(cpi) &&
               cpi->twopass.kf_leading_static_frames >= 8 &&
               rc->kf_boost > kf_high) {
      // Sustained static slide intro copied by >=8 consecutive zero-motion
      // frames: extend KF Q-step reduction smoothly past kf_high via
      // Lagrange sqrt(kf_high / kf_boost) scaling.
      const double boost_scale = sqrt((double)kf_high / (double)rc->kf_boost);
      q_adj_factor *= AVMMAX(0.45, boost_scale);
    }

    // Allow somewhat lower kf minq with small image formats.
    if ((width * height) <= (352 * 288)) {
      q_adj_factor -= 0.25;
    }

    // Make a further adjustment based on the kf zero motion measure.
    if (is_stat_consumption_stage_twopass(cpi)) {
      q_adj_factor += 0.05 - (0.001 * (double)cpi->twopass.kf_zeromotion_pct);
    }

    // Convert the adjustment factor to a qindex delta
    // on active_best_quality.
    q_val = av2_convert_qindex_to_q(active_best_quality, bit_depth);
    active_best_quality +=
        av2_compute_qdelta(rc, q_val, q_val * q_adj_factor, bit_depth);
  }
  *active_best = active_best_quality;
  *active_worst = active_worst_quality;
}

static INLINE int cq_leaf_smooth_allowed(const AV2_COMP *cpi) {
  const RATE_CONTROL *const rc = &cpi->rc;
  if (cpi->oxcf.rc_cfg.mode != AVM_CQ || cpi->is_screen_content_type ||
      av2_is_strong_scc(cpi) ||
      cpi->twopass.kf_zeromotion_pct >= STATIC_KF_GROUP_THRESH) {
    return 0;
  }
  // Admit moderate-decay GOPs (tr_ce >= 1.30) when propagation is not
  // anchor-dominated (gfu_boost < 1800) and either active motion (>= 0.60) or
  // weak ARF hold (gfu_boost < 1000) shows leaves still need smoothing.
  return (rc->cur_gop_av_motion >= 0.10 && rc->cur_gop_tr_ce_ratio >= 1.98) ||
         (rc->cur_gop_av_motion >= 0.12 && rc->cur_gop_tr_ce_ratio >= 1.30 &&
          rc->gfu_boost < 1800 &&
          (rc->cur_gop_av_motion >= 0.60 || rc->gfu_boost < 1000));
}

static void adjust_active_best_and_worst_quality(const AV2_COMP *cpi,
                                                 const int is_intrl_arf_boost,
                                                 int gf_index,
                                                 int *active_worst,
                                                 int *active_best) {
  const AV2_COMMON *const cm = &cpi->common;
  const RATE_CONTROL *const rc = &cpi->rc;
  const int bit_depth = cpi->common.seq_params.bit_depth;
  int active_best_quality = *active_best;
  int active_worst_quality = *active_worst;
  (void)is_intrl_arf_boost;
  // Extension to max or min Q if undershoot or overshoot is outside
  // the permitted range (matching libaom damped minQ + full maxQ extension).
  if (cpi->oxcf.rc_cfg.mode != AVM_Q) {
    const int arf_lvl =
        frame_is_intra_only(cm)
            ? 0
            : AVMMIN(cpi->gf_group.layer_depth[gf_index], MAX_ARF_LAYERS);
    const int extend = cpi->twopass.extend_minq;
    const int cq_below_cap =
        (cpi->oxcf.rc_cfg.mode == AVM_CQ && rc->vbr_bits_off_target >= 0 &&
         !cq_leaf_smooth_allowed(cpi));
    // In VBR (and capped CQBB), do not subtract positive extend_minq from
    // unreferenced bottom leaf frames (L6); doing so drags L6 QP below its own
    // L5/L4 reference frame (Q-pyramid inversion) during undershoot recovery.
    if (!cq_below_cap && arf_lvl == MAX_ARF_LAYERS && extend > 0) {
      // Leave L6 active_best_quality unlowered so referenced anchors absorb
      // slack.
    } else {
      active_best_quality -= extend / 4;
    }
    active_worst_quality += cpi->twopass.extend_maxq;
    if (!cq_below_cap && !frame_is_intra_only(cm) &&
        arf_lvl == MAX_ARF_LAYERS && !rc->is_src_frame_alt_ref) {
      const int parent_q = rc->active_best_quality[MAX_ARF_LAYERS - 1];
      const int pq_cap =
          (cpi->oxcf.rc_cfg.mode == AVM_CQ && rc->vbr_bits_off_target >= 0)
              ? AVMMIN(active_worst_quality, rc->active_worst_quality)
              : active_worst_quality;
      if (parent_q > 0 && active_best_quality < parent_q) {
        active_best_quality = AVMMIN(parent_q, pq_cap);
      }
    }
    // Tail deficit cap-defense ramp scoped strictly to constrained-quality
    // (AVM_CQ) where hard max-bitrate cap compliance requires early QP lift.
    if (rc->vbr_bits_off_target < 0 && cpi->twopass.bits_left > 0 &&
        cpi->oxcf.rc_cfg.mode == AVM_CQ) {
      avm_clear_system_state();
      const double def_ratio =
          (double)(-rc->vbr_bits_off_target) /
          (double)AVMMAX(cpi->twopass.bits_left, rc->avg_frame_bandwidth);
      if (def_ratio > 0.02) {
        const int awq_base =
            clamp(active_worst_quality, rc->best_quality, rc->worst_quality);
        const double mult = fclamp(
            1.0 / AVMMAX(0.28, 1.0 - AVMMIN(0.72, 1.5 * def_ratio)), 1.0, 3.0);
        const int extra_q =
            av2_compute_qdelta_by_rate(rc, INTER_FRAME, awq_base, 1.0 / mult,
                                       cpi->is_screen_content_type, bit_depth);
        if (extra_q > 0) {
          active_worst_quality = AVMMIN(awq_base + extra_q, rc->worst_quality);
        }
      }
    }
  }

  avm_clear_system_state();
#ifndef STRICT_RC
  // Static forced key frames Q restrictions dealt with elsewhere.
  if (frame_is_intra_only(cm)) {
    if (!rc->this_key_frame_forced ||
        (cpi->twopass.last_kfgroup_zeromotion_pct < STATIC_MOTION_THRESH)) {
      const int qp_intra = get_active_qp(rc, &cpi->oxcf, 1);
      const int cq_intra_cap_tight =
          (cpi->oxcf.rc_cfg.mode == AVM_CQ &&
           (active_worst_quality > qp_intra || rc->vbr_bits_off_target < 0 ||
            cpi->twopass.extend_maxq > 0 ||
            (is_stat_consumption_stage_twopass(cpi) &&
             cpi->twopass.bits_left > 0 && rc->this_frame_target > 0 &&
             (cpi->twopass.bits_left + rc->vbr_bits_off_target) <
                 (int64_t)rc->this_frame_target * 4)));
      if (!cq_intra_cap_tight) {
        const int qdelta =
            frame_type_qdelta_for_idx(cpi, active_worst_quality, gf_index);
        active_worst_quality =
            AVMMAX(active_worst_quality + qdelta, active_best_quality);
      }
    }
  } else {
    const GF_GROUP *const gf_group = &cpi->gf_group;
    const FRAME_UPDATE_TYPE ut = gf_group->update_type[gf_index];
    const int is_overlay =
        (gf_index == gf_group->index)
            ? rc->is_src_frame_alt_ref
            : (ut == OVERLAY_UPDATE || ut == INTNL_OVERLAY_UPDATE ||
               ut == KFFLT_OVERLAY_UPDATE);
    const int arf_layer =
        AVMMIN(gf_group->layer_depth[gf_index], MAX_ARF_LAYERS);
    if (!is_overlay && arf_layer >= 1 && arf_layer < MAX_ARF_LAYERS) {
      // Adaptive AV2 pyramid upper-bound margin:
      // - When on-budget or undershooting, preserve strong R-D-optimal pyramid
      //   Q separation on L1-L5 while still guaranteeing >= 1/3 of (w - b) as
      //   RC headroom (never collapsing to q_bot == q_top).
      // - When overshooting (vbr_bits_off_target < 0 or extend_maxq > 0),
      //   relax margins so rc_regulate_q and recode have full upward headroom.
      static const int av2_arf_top_margin_nom[MAX_ARF_LAYERS + 1] = { 0, 16, 10,
                                                                      6, 3,  1,
                                                                      0 };
      static const int av2_arf_top_margin_ov[MAX_ARF_LAYERS + 1] = { 0, 8, 5, 3,
                                                                     2, 1, 0 };
      const int overshooting =
          (rc->vbr_bits_off_target < 0) || (cpi->twopass.extend_maxq > 0);
      const int base_margin = overshooting ? av2_arf_top_margin_ov[arf_layer]
                                           : av2_arf_top_margin_nom[arf_layer];
      const int gap = AVMMAX(0, active_worst_quality - active_best_quality);
      const int max_margin = overshooting ? (gap / 2) : ((gap * 2) / 3);
      const int margin = AVMMIN(base_margin, max_margin);
      active_worst_quality =
          AVMMAX(active_worst_quality - margin, active_best_quality);
    }
  }
#endif

  // Modify active_best_quality for downscaled normal frames in rate-regulated
  // modes. Skip in AVM_Q mode so apply_resize_qp_offset() applies a consistent
  // per-step offset directly to the unresized baseline qindex.
  if (cpi->oxcf.rc_cfg.mode != AVM_Q && av2_frame_scaled(cm) &&
      !frame_is_kf_gf_arf(cpi)) {
    int qdelta = av2_compute_qdelta_by_rate(
        rc, cm->current_frame.frame_type, active_best_quality, 2.0,
        cpi->is_screen_content_type, bit_depth);
    active_best_quality =
        AVMMAX(active_best_quality + qdelta, rc->best_quality);
  }

  active_best_quality =
      clamp(active_best_quality, rc->best_quality, rc->worst_quality);
  active_worst_quality =
      clamp(active_worst_quality, active_best_quality, rc->worst_quality);

  *active_best = active_best_quality;
  *active_worst = active_worst_quality;
}

/*!\brief Gets a Q value to use  for the current frame
 *
 *
 * Selects a Q value from a permitted range that we estimate
 * will result in approximately the target number of bits.
 *
 * \ingroup rate_control
 * \param[in]   cpi                   Top level encoder instance structure
 * \param[in]   width                 Width of frame
 * \param[in]   height                Height of frame
 * \param[in]   gf_index              Index into the GF group
 * \param[in]   active_worst_quality  Max Q allowed
 * \param[in]   active_best_quality   Min Q allowed
 *
 * \return The suggested Q for this frame.
 */
static int get_q(const AV2_COMP *cpi, const int width, const int height,
                 int gf_index, const int active_worst_quality,
                 const int active_best_quality) {
  const AV2_COMMON *const cm = &cpi->common;
  const RATE_CONTROL *const rc = &cpi->rc;
  int q;

  if (cpi->oxcf.rc_cfg.mode == AVM_Q ||
      (frame_is_intra_only(cm) && !rc->this_key_frame_forced &&
       cpi->twopass.kf_zeromotion_pct >= STATIC_KF_GROUP_THRESH &&
       rc->frames_to_key > 1)) {
    q = active_best_quality;
    // Special case code to try and match quality with forced key frames.
  } else if (frame_is_intra_only(cm) && rc->this_key_frame_forced) {
    // If static since last kf use better of last boosted and last kf q.
    if (cpi->twopass.last_kfgroup_zeromotion_pct >= STATIC_MOTION_THRESH) {
      q = AVMMIN(rc->last_kf_qindex, rc->last_boosted_qindex);
    } else {
      q = AVMMIN(rc->last_boosted_qindex,
                 (active_best_quality + active_worst_quality) / 2);
    }
    q = clamp(q, active_best_quality, active_worst_quality);
  } else {
    const int frame_target = (gf_index == cpi->gf_group.index)
                                 ? rc->this_frame_target
                                 : cpi->gf_group.bit_allocation[gf_index];
    q = rc_regulate_q_for_idx(cpi, frame_target, active_best_quality,
                              active_worst_quality, width, height, gf_index);
    if (q > active_worst_quality) {
      // Special case when we are targeting the max allowed rate.
      if (frame_target < rc->max_frame_bandwidth) {
        q = active_worst_quality;
      }
    }
    q = AVMMAX(q, active_best_quality);
  }
  return q;
}

// Returns |active_best_quality| for an inter frame.
// The |active_best_quality| depends on different rate control modes:
// VBR, Q, CQ, CBR.
// The returning active_best_quality could further be adjusted in
// adjust_active_best_and_worst_quality().
static int get_active_best_quality(const AV2_COMP *const cpi,
                                   const int active_worst_quality, const int qp,
                                   const int gf_index, int *const level1_qp) {
  const AV2_COMMON *const cm = &cpi->common;
  const int bit_depth = cm->seq_params.bit_depth;
  const RATE_CONTROL *const rc = &cpi->rc;
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  const GF_GROUP *gf_group = &cpi->gf_group;
  const enum avm_rc_mode rc_mode = oxcf->rc_cfg.mode;
  int *inter_minq;
  ASSIGN_MINQ_TABLE(bit_depth, inter_minq);
  int active_best_quality = 0;
  const int is_level1_frame = (gf_group->layer_depth[gf_index] <= 1);
  const int is_bottom_leaf_frame =
      (gf_group->layer_depth[gf_index] == MAX_ARF_LAYERS);
  assert(IMPLIES(is_bottom_leaf_frame, !is_level1_frame));
  const int is_overlay_frame = rc->is_src_frame_alt_ref;

  if (is_bottom_leaf_frame || is_overlay_frame) {
    if (rc_mode == AVM_Q) return qp;

    active_best_quality = inter_minq[active_worst_quality];
    // For the constrained quality mode we don't want
    // q to fall below the cq level.
    if ((rc_mode == AVM_CQ) && (active_best_quality < qp)) {
      active_best_quality = qp;
    }
    return active_best_quality;
  }

  // Determine active_best_quality for frames that are not leaf or overlay.
  int q = active_worst_quality;
  // Use the lower of active_worst_quality and recent
  // average Q as basis for GF/ARF best Q limit unless last frame was
  // a key frame.
  if (rc->frames_since_key > 1 &&
      rc->avg_frame_qindex[INTER_FRAME] < active_worst_quality) {
    q = rc->avg_frame_qindex[INTER_FRAME];
  }
  if (rc_mode == AVM_CQ && q < qp) q = qp;
  active_best_quality = get_gf_active_quality(
      rc, q, cpi->oxcf.gf_cfg.lag_in_frames == 0, bit_depth);
  // Constrained quality uses slightly lower active best (linear-Q scale)
  // when unconstrained below the bitrate cap; when cap-constrained on non-SCC
  // video, skip the extra 0.90x boost and de-overboost low-propagation ARFs.
  if (rc_mode == AVM_CQ) {
    const int64_t cap_slack =
        cpi->is_screen_content_type ? 0 : (int64_t)rc->avg_frame_bandwidth * 8;
    const int cq_cap_guard =
        !av2_is_strong_scc(cpi) &&
        (active_worst_quality > oxcf->rc_cfg.qp ||
         cpi->twopass.extend_maxq > 0 || rc->vbr_bits_off_target < cap_slack);
    if (!cq_cap_guard && !cpi->is_screen_content_type) {
      const double gf_q =
          av2_convert_qindex_to_q(active_best_quality, bit_depth);
      active_best_quality =
          AVMMAX(rc->best_quality,
                 active_best_quality +
                     av2_compute_qdelta(rc, gf_q, gf_q * 0.90, bit_depth));
    } else if (oxcf->mode == GOOD && oxcf->gf_cfg.lag_in_frames != 0 &&
               !has_no_stats_stage(cpi)) {
      const int res_gt1 = AVMMIN(cm->width, cm->height) >= 608;
      int *arfgf_low_motion_minq;
      int *arfgf_hm_minq;
      ASSIGN_MINQ_TABLE(bit_depth, arfgf_low_motion_minq);
      ASSIGN_CQ_CAP_ARF_HM_TABLE(bit_depth, arfgf_hm_minq, res_gt1);
      const int hm_abq =
          get_active_quality(q, rc->gfu_boost, gf_low, gf_high,
                             arfgf_low_motion_minq, arfgf_hm_minq);
      if (hm_abq > active_best_quality) active_best_quality = hm_abq;
    }
  }
  const int min_boost = get_gf_high_motion_quality(
      q, cpi->oxcf.gf_cfg.lag_in_frames == 0, bit_depth);
  const int boost = min_boost - active_best_quality;
  active_best_quality = min_boost - (int)(boost * rc->arf_boost_factor);
  if (is_level1_frame) return active_best_quality;

  if (rc_mode == AVM_Q || rc_mode == AVM_CQ) {
    if (rc->level1_qp == -1) {  // Uninitialized
      // We are coding frames in display order, but potentially with different
      // 'pyramid' levels. In this case, there is no ARF_UPDATE frame, and
      // rc->level1_qp may not be set yet. So, we set that now, to be used for
      // the subsequent frames in this GF group.
      assert(!is_level1_frame && !is_bottom_leaf_frame);
      *level1_qp = active_best_quality;
    } else {
      // rc->level1_qp was set from:
      // - ARF_UPDATE frame earlier, in case of out-of-order coding, OR
      // - by a previous leaf frame through the 'if' above, in case of coding
      // frames in display order. So, we use that as a base and then tweak it
      // below, based on the pyramid level of this frame.
      active_best_quality = rc->level1_qp;
    }
  }
  int this_height = gf_group_pyramid_level(gf_group, gf_index);
  while (this_height > 1) {
    active_best_quality = (active_best_quality + active_worst_quality + 1) / 2;
    --this_height;
  }
  return active_best_quality;
}

/*!\brief Picks q and q bounds given rate control parameters in \c cpi->rc.
 *
 * Handles the the general cases not covered by
 * \ref rc_pick_q_and_bounds_no_stats_cbr() and
 * \ref rc_pick_q_and_bounds_no_stats()
 *
 * \ingroup rate_control
 * \param[in]       cpi          Top level encoder structure
 * \param[in]       width        Coded frame width
 * \param[in]       height       Coded frame height
 * \param[in]       gf_index     Index of this frame in the golden frame group
 * \param[out]      bottom_index Bottom bound for q index (best quality)
 * \param[out]      top_index    Top bound for q index (worst quality)
 * \param[out]      level1_qp     Quality for frame(s) at pyramid level 1
 * \return Returns selected q index to be used for encoding this frame.
 */
static int rc_pick_q_and_bounds(const AV2_COMP *cpi, int width, int height,
                                int gf_index, int *bottom_index, int *top_index,
                                int *level1_qp) {
  const AV2_COMMON *const cm = &cpi->common;
  const RATE_CONTROL *const rc = &cpi->rc;
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  const GF_GROUP *gf_group = &cpi->gf_group;
  assert(IMPLIES(has_no_stats_stage(cpi),
                 cpi->oxcf.rc_cfg.mode == AVM_Q &&
                     gf_group->update_type[gf_index] != ARF_UPDATE &&
                     gf_group->update_type[gf_index] != KFFLT_UPDATE));
  const int qp = get_active_qp(rc, oxcf, frame_is_intra_only(cm));
  const int bit_depth = cm->seq_params.bit_depth;

  if (oxcf->q_cfg.use_fixed_qp_offsets) {
    int qp_tcq =
        get_q_using_fixed_offsets(oxcf, rc, gf_group, gf_index, qp, bit_depth);
    qp_tcq = apply_tcq_qp_offset(cpi, qp_tcq);
    return qp_tcq;
  }

  int active_best_quality = 0;
  int active_worst_quality = rc->active_worst_quality;
  int q;

  const FRAME_UPDATE_TYPE update_type = gf_group->update_type[gf_index];
  const int is_intrl_arf_boost = update_type == INTNL_ARF_UPDATE;

  if (frame_is_intra_only(cm)) {
    const int is_fwd_kf = cm->current_frame.frame_type == KEY_FRAME &&
                          cm->immediate_output_picture == 0 &&
                          cpi->no_show_fwd_kf;
    get_intra_q_and_bounds(cpi, width, height, &active_best_quality,
                           &active_worst_quality, qp, is_fwd_kf);
#ifdef STRICT_RC
    active_best_quality = 0;
#endif
  } else {
    //  Active best quality limited by previous layer.
    const int pyramid_level = gf_group_pyramid_level(gf_group, gf_index);

    if ((pyramid_level <= 1) || (pyramid_level > MAX_ARF_LAYERS) ||
        (oxcf->rc_cfg.mode == AVM_Q)) {
      active_best_quality = get_active_best_quality(cpi, active_worst_quality,
                                                    qp, gf_index, level1_qp);
    } else {
      const int parent_floor = AVMMIN(
          rc->active_best_quality[pyramid_level - 1] + 1, active_worst_quality);
      active_best_quality = parent_floor;
#ifdef STRICT_RC
      active_best_quality += (active_worst_quality - active_best_quality) / 16;
#else
      active_best_quality += (active_worst_quality - active_best_quality) / 2;
      // TPL-guided Q-step modulation on internal ARFs (L2..L5) in active
      // AVM_VBR/AVM_CQ path using freshly computed cpi->rd.r0, with CQBB
      // cap-overshoot guard.
      if (oxcf->rc_cfg.mode != AVM_Q && oxcf->algo_cfg.enable_tpl_model &&
          gf_index == gf_group->index && gf_index < MAX_TPL_FRAME_IDX &&
          update_type == INTNL_ARF_UPDATE &&
          cpi->tpl_data.tpl_frame[gf_index].is_valid && cpi->rd.r0 > 1e-6 &&
          cpi->rd.r0 < 1.0 && active_worst_quality > parent_floor) {
        avm_clear_system_state();
        const int ref_q = (oxcf->rc_cfg.mode == AVM_CQ)
                              ? AVMMAX(active_worst_quality, qp)
                              : active_worst_quality;
        const double ref_q_val = av2_convert_qindex_to_q(ref_q, bit_depth);
        const double target_q = ref_q_val * pow(cpi->rd.r0, 0.45);
        const int dq = av2_compute_qdelta(rc, ref_q_val, target_q, bit_depth);
        int tpl_q = clamp(ref_q + dq, parent_floor, active_worst_quality);
        const int64_t cap_slack = cpi->is_screen_content_type
                                      ? 0
                                      : (int64_t)rc->avg_frame_bandwidth * 8;
        const int cq_cap_guard = (oxcf->rc_cfg.mode == AVM_CQ &&
                                  (active_worst_quality > oxcf->rc_cfg.qp ||
                                   rc->vbr_bits_off_target < cap_slack ||
                                   cpi->twopass.extend_maxq > 0));
        if (tpl_q >= active_best_quality) {
          active_best_quality = tpl_q;
        } else if (!cq_cap_guard) {
          active_best_quality = (active_best_quality + tpl_q + 1) / 2;
        }
        avm_clear_system_state();
      }
#endif
      // Enforce CQ floor on bottom leaf frames in AVM_CQ mode unless the GOP
      // shows sustained non-SCC temporal-decaying motion (smooth L4->L6
      // transition helps video without wasting leaf bits on static/SCC clips).
      if (oxcf->rc_cfg.mode == AVM_CQ && pyramid_level == MAX_ARF_LAYERS &&
          !cq_leaf_smooth_allowed(cpi) && active_best_quality < qp) {
        active_best_quality = qp;
      }
    }

    // Pyramid upper-bound ordering for ARF / INTNL_ARF frames is applied in
    // adjust_active_best_and_worst_quality() after extend_maxq so hard scenes
    // retain recode headroom without collapsing q_top onto q_bot.
  }

  adjust_active_best_and_worst_quality(cpi, is_intrl_arf_boost, gf_index,
                                       &active_worst_quality,
                                       &active_best_quality);
  if (oxcf->rc_cfg.mode == AVM_CQ && !frame_is_intra_only(cm) &&
      gf_group_pyramid_level(gf_group, gf_index) == MAX_ARF_LAYERS &&
      (!cq_leaf_smooth_allowed(cpi) || active_worst_quality > qp ||
       cpi->twopass.extend_maxq > 0 || rc->vbr_bits_off_target < 0) &&
      active_best_quality < qp) {
    active_best_quality = AVMMIN(qp, active_worst_quality);
  }
  q = get_q(cpi, width, height, gf_index, active_worst_quality,
            active_best_quality);

  // Special case when we are targeting the max allowed rate.
  if (rc->this_frame_target >= rc->max_frame_bandwidth &&
      q > active_worst_quality) {
    active_worst_quality = q;
  }

  *top_index = active_worst_quality;
  *bottom_index = active_best_quality;

  assert(*top_index <= rc->worst_quality && *top_index >= rc->best_quality);
  assert(*bottom_index <= rc->worst_quality &&
         *bottom_index >= rc->best_quality);
  assert(q <= rc->worst_quality && q >= rc->best_quality);

  return q;
}

int av2_rc_pick_q_and_bounds(const AV2_COMP *cpi, RATE_CONTROL *rc, int width,
                             int height, int gf_index, int *bottom_index,
                             int *top_index) {
  int q;
  // TODO(sarahparker) merge no-stats vbr and altref q computation
  // with rc_pick_q_and_bounds().
  const GF_GROUP *gf_group = &cpi->gf_group;
  // In AVM_Q mode, evaluate the baseline qindex using the unresized sequence
  // dimensions so the base QP matches no-resize coding before applying the
  // per-step resize QP offset below.
  const int rc_width =
      cpi->oxcf.rc_cfg.mode == AVM_Q ? cpi->oxcf.frm_dim_cfg.width : width;
  const int rc_height =
      cpi->oxcf.rc_cfg.mode == AVM_Q ? cpi->oxcf.frm_dim_cfg.height : height;
  if ((cpi->oxcf.rc_cfg.mode != AVM_Q ||
       gf_group->update_type[gf_index] == ARF_UPDATE ||
       gf_group->update_type[gf_index] == KFFLT_UPDATE) &&
      has_no_stats_stage(cpi)) {
    if (cpi->oxcf.rc_cfg.mode == AVM_CBR) {
      q = rc_pick_q_and_bounds_no_stats_cbr(cpi, rc_width, rc_height,
                                            bottom_index, top_index);
#if USE_UNRESTRICTED_Q_IN_CQ_MODE
    } else if (cpi->oxcf.rc_cfg.mode == AVM_CQ) {
      q = rc_pick_q_and_bounds_no_stats_cq(cpi, rc_width, rc_height,
                                           bottom_index, top_index);
#endif  // USE_UNRESTRICTED_Q_IN_CQ_MODE
    } else {
      q = rc_pick_q_and_bounds_no_stats(cpi, rc_width, rc_height, gf_index,
                                        bottom_index, top_index);
    }
  } else {
    q = rc_pick_q_and_bounds(cpi, rc_width, rc_height, gf_index, bottom_index,
                             top_index, &rc->level1_qp);
  }

  // Save the unresized qindex for pyramid reference (level1_qp) and AVM_Q
  // post-encode history before applying the current frame's resize QP offset.
  if (gf_group->update_type[gf_index] == ARF_UPDATE ||
      gf_group->update_type[gf_index] == KFFLT_UPDATE)
    rc->level1_qp = q;
  rc->unresized_base_qindex = q;
  if ((cpi->common.bru.enabled && cpi->common.bru.frame_inactive_flag) ||
      cpi->common.bridge_frame_info.is_bridge_frame) {
    q = cpi->common.quant_params.base_qindex;
  } else if (cpi->sf.rt_sf.rtc_enable_bru && cpi->common.bru.enabled &&
             !cpi->common.bru.frame_inactive_flag &&
             cpi->rc.rtc_bru.dpb_sync_min_q > 0) {
    // Floor base_qindex on static DPB-slot sync frames to prev_slot's base_q
    // so synced SBs copy via 0-MV skip without triggering extra Q re-refines.
    const int sync_q = AVMMIN(cpi->rc.rtc_bru.dpb_sync_min_q,
                              AVMMAX(cpi->rc.worst_quality, 1));
    q = AVMMAX(q, sync_q);
  } else if (width != cpi->oxcf.frm_dim_cfg.width ||
             height != cpi->oxcf.frm_dim_cfg.height) {
    // Only apply the resize QP offset when picking q for a downscaled frame
    // (full-resolution queries such as temporal filtering or dynamic-resize
    // scale selection pass frm_dim_cfg dimensions and receive unresized q).
    q = apply_resize_qp_offset(cpi, q, bottom_index, top_index);
  }
  return q;
}

void av2_rc_compute_frame_size_bounds(const AV2_COMP *cpi, int frame_target,
                                      int *frame_under_shoot_limit,
                                      int *frame_over_shoot_limit) {
  if (cpi->oxcf.rc_cfg.mode == AVM_Q) {
    *frame_under_shoot_limit = 0;
    *frame_over_shoot_limit = INT_MAX;
  } else {
    // For very small rate targets where the fractional adjustment
    // may be tiny make sure there is at least a minimum range.
    assert(cpi->sf.hl_sf.recode_tolerance <= 100);
    const int tolerance = (int)AVMMAX(
        100, ((int64_t)cpi->sf.hl_sf.recode_tolerance * frame_target) / 100);
    *frame_under_shoot_limit = AVMMAX(frame_target - tolerance, 0);
    *frame_over_shoot_limit = (int)AVMMIN((int64_t)frame_target + tolerance,
                                          (int64_t)cpi->rc.max_frame_bandwidth);
  }
}

void av2_rc_set_frame_target(AV2_COMP *cpi, int target, int width, int height) {
  const AV2_COMMON *const cm = &cpi->common;
  RATE_CONTROL *const rc = &cpi->rc;

  rc->this_frame_target = target;

  // Modify frame size target when down-scaled.
  if (av2_frame_scaled(cm) && cpi->oxcf.rc_cfg.mode != AVM_CBR) {
    rc->this_frame_target =
        (int)(rc->this_frame_target *
              resize_rate_factor(&cpi->oxcf.frm_dim_cfg, width, height));
  }

  // Target rate per SB64 (including partial SB64s.
  rc->sb64_target_rate =
      (int)(((int64_t)rc->this_frame_target << 12) / (width * height));
}

static void update_alt_ref_frame_stats(AV2_COMP *cpi) {
  // this frame refreshes means next frames don't unless specified by user
  RATE_CONTROL *const rc = &cpi->rc;
  rc->frames_since_golden = 0;
}

static void update_golden_frame_stats(AV2_COMP *cpi) {
  RATE_CONTROL *const rc = &cpi->rc;

  const GF_GROUP *const gf_group = &cpi->gf_group;
  // Update the Golden frame usage counts.
  if (gf_group->update_type[gf_group->index] == GF_UPDATE ||
      rc->is_src_frame_alt_ref) {
    rc->frames_since_golden = 0;
  } else if (cpi->common.immediate_output_picture) {
    rc->frames_since_golden++;
  }
}

void av2_rc_postencode_update(AV2_COMP *cpi, uint64_t bytes_used) {
  const AV2_COMMON *const cm = &cpi->common;
  const CurrentFrame *const current_frame = &cm->current_frame;
  RATE_CONTROL *const rc = &cpi->rc;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int level = gf_group->layer_depth[gf_group->index];

  const int is_intrnl_arf =
      gf_group->update_type[gf_group->index] == INTNL_ARF_UPDATE;

  const int qindex = cm->quant_params.base_qindex;
  // In AVM_Q mode, update ambient Q history with the unresized baseline qindex
  // so downscaling the current frame does not shift future frames' base QPs.
  // On 1-pass CBR BRU whole-frame inactive frames, base_qindex inherits the
  // BRU reference's qindex, so advance RC history with the CBR-picked qindex.
  const int rc_qindex =
      (cpi->sf.rt_sf.rtc_enable_bru && cm->bru.enabled &&
       cm->bru.frame_inactive_flag)
          ? rc->unresized_base_qindex
          : ((cpi->oxcf.rc_cfg.mode == AVM_Q && av2_frame_scaled(cm) &&
              rc->unresized_base_qindex > 0)
                 ? rc->unresized_base_qindex
                 : qindex);
  // Reset per-frame resize denominator so pre-frame queries on the next frame
  // default to no resize (SCALE_NUMERATOR).
  cpi->resize_scale_denom = SCALE_NUMERATOR;
  cpi->resize_scale_denom_v = SCALE_NUMERATOR;

  // Update rate control heuristics
  rc->projected_frame_size = (int)(bytes_used << 3);

  // Post encode loop adjustment of Q prediction.
  av2_rc_update_rate_correction_factors(cpi, cm->width, cm->height);

  // Keep a record of last Q and ambient average Q.
  if (current_frame->frame_type == KEY_FRAME) {
    rc->last_q[KEY_FRAME] = rc_qindex;
    rc->avg_frame_qindex[KEY_FRAME] =
        ROUND_POWER_OF_TWO(3 * rc->avg_frame_qindex[KEY_FRAME] + rc_qindex, 2);
  } else {
    if (!rc->is_src_frame_alt_ref &&
        (((cpi->oxcf.mode == REALTIME && cpi->oxcf.gf_cfg.lag_in_frames == 0) ||
          !(level <= 1 || is_intrnl_arf)))) {
      rc->last_q[INTER_FRAME] = rc_qindex;
      rc->avg_frame_qindex[INTER_FRAME] = ROUND_POWER_OF_TWO(
          3 * rc->avg_frame_qindex[INTER_FRAME] + rc_qindex, 2);
      rc->ni_frames++;
      rc->tot_q += av2_convert_qindex_to_q(rc_qindex, cm->seq_params.bit_depth);
      rc->avg_q = rc->tot_q / rc->ni_frames;
    }
  }

  // Keep record of last boosted (KF/GF/ARF) Q value.
  // If the current frame is coded at a lower Q then we also update it.
  // If all mbs in this group are skipped only update if the Q value is
  // better than that already stored.
  // This is used to help set quality in forced key frames to reduce popping
  if ((current_frame->frame_type == KEY_FRAME) ||
      (!rc->is_src_frame_alt_ref &&
       ((rc_qindex < rc->last_boosted_qindex) ||
        (!rc->constrained_gf_group && (level <= 1 || is_intrnl_arf))))) {
    rc->last_boosted_qindex = rc_qindex;
  }
  if (current_frame->frame_type == KEY_FRAME) rc->last_kf_qindex = rc_qindex;

  update_buffer_level(cpi, rc->projected_frame_size);
  rc->prev_avg_frame_bandwidth = rc->avg_frame_bandwidth;

  // Rolling monitors of whether we are over or underspending used to help
  // regulate min and Max Q in two pass.
  if (av2_frame_scaled(cm))
    rc->this_frame_target = (int)(rc->this_frame_target /
                                  resize_rate_factor(&cpi->oxcf.frm_dim_cfg,
                                                     cm->width, cm->height));
  if (current_frame->frame_type != KEY_FRAME && !rc->is_src_frame_alt_ref) {
    rc->rolling_target_bits = (int)ROUND_POWER_OF_TWO_64(
        (int64_t)rc->rolling_target_bits * 3 + rc->this_frame_target, 2);
    rc->rolling_actual_bits = (int)ROUND_POWER_OF_TWO_64(
        (int64_t)rc->rolling_actual_bits * 3 + rc->projected_frame_size, 2);
  }

  // Track empirical per-layer actual coded bits within the current keyframe
  // group (reset cleanly on every KEY_FRAME so scene cuts do not cross-leak).
  if (current_frame->frame_type == KEY_FRAME && !cpi->no_show_fwd_kf) {
    for (int l = 0; l <= MAX_ARF_LAYERS; ++l) {
      rc->scene_layer_bits_avg[l] = 0.0;
      rc->scene_layer_count[l] = 0;
    }
    rc->prev_gop_av_err = 0.0;
  } else if (!rc->is_src_frame_alt_ref &&
             current_frame->frame_type != KEY_FRAME &&
             rc->projected_frame_size > 0) {
    const int l = AVMMIN(level, MAX_ARF_LAYERS);
    if (l >= 1) {
      const double b = (double)rc->projected_frame_size;
      if (rc->scene_layer_count[l] == 0) {
        rc->scene_layer_bits_avg[l] = b;
      } else {
        const double decay = (l <= 2) ? 0.45 : 0.70;
        rc->scene_layer_bits_avg[l] =
            decay * rc->scene_layer_bits_avg[l] + (1.0 - decay) * b;
      }
      rc->scene_layer_count[l]++;
    }
  }

  // Actual bits spent
  rc->total_actual_bits += rc->projected_frame_size;
  rc->total_target_bits +=
      cm->immediate_output_picture ? rc->avg_frame_bandwidth : 0;

  if (is_altref_enabled(cpi->oxcf.gf_cfg.lag_in_frames,
                        cpi->oxcf.gf_cfg.enable_auto_arf) &&
      gf_group->update_type[gf_group->index] == ARF_UPDATE &&
      (current_frame->frame_type != KEY_FRAME && !frame_is_sframe(cm)))
    // Update the alternate reference frame stats as appropriate.
    update_alt_ref_frame_stats(cpi);
  else
    // Update the Golden frame stats as appropriate.
    update_golden_frame_stats(cpi);

  if (current_frame->frame_type == KEY_FRAME && !cpi->no_show_fwd_kf)
    rc->frames_since_key = 0;
  // if (current_frame->frame_number == 1 && cm->immediate_output_picture)
  /*
  rc->this_frame_target =
      (int)(rc->this_frame_target / resize_rate_factor(&cpi->oxcf.frm_dim_cfg,
  cm->width, cm->height));
      */
}

void av2_rc_postencode_update_drop_frame(AV2_COMP *cpi) {
  // Update buffer level with zero size, update frame counters, and return.
  update_buffer_level(cpi, 0);
  cpi->rc.frames_since_key++;
  cpi->rc.frames_to_key--;
  cpi->rc.rc_2_frame = 0;
  cpi->rc.rc_1_frame = 0;
}

int av2_find_qindex(double desired_q, avm_bit_depth_t bit_depth,
                    int best_qindex, int worst_qindex) {
  assert(best_qindex <= worst_qindex);
  // Handle non-monotonic qindex=0 (lossless) separately before binary search.
  if (best_qindex == 0 && worst_qindex > 0) {
    if (desired_q < av2_convert_qindex_to_q(1, bit_depth)) return 0;
    best_qindex = 1;
  }
  int low = best_qindex;
  int high = worst_qindex;
  while (low < high) {
    const int mid = (low + high) >> 1;
    const double mid_q = av2_convert_qindex_to_q(mid, bit_depth);
    if (mid_q < desired_q) {
      low = mid + 1;
    } else {
      high = mid;
    }
  }
  assert(low == high);
  assert(av2_convert_qindex_to_q(low, bit_depth) >= desired_q ||
         low == worst_qindex);
  return low;
}

int av2_compute_qdelta(const RATE_CONTROL *rc, double qstart, double qtarget,
                       avm_bit_depth_t bit_depth) {
  const int start_index =
      av2_find_qindex(qstart, bit_depth, rc->best_quality, rc->worst_quality);
  const int target_index =
      av2_find_qindex(qtarget, bit_depth, rc->best_quality, rc->worst_quality);
  return target_index - start_index;
}

// Find q_index for the desired_bits_per_mb, within [best_qindex, worst_qindex],
// assuming 'correction_factor' is 1.0.
// To be precise, 'q_index' is the smallest integer, for which the corresponding
// bits per mb <= desired_bits_per_mb.
// If no such q index is found, returns 'worst_qindex'.
static int find_qindex_by_rate(int desired_bits_per_mb,
                               avm_bit_depth_t bit_depth, FRAME_TYPE frame_type,
                               const int is_screen_content_type,
                               int best_qindex, int worst_qindex) {
  assert(best_qindex <= worst_qindex);
  // Handle non-monotonic qindex=0 (lossless) separately before binary search.
  if (best_qindex == 0 && worst_qindex > 0) {
    const int q1_bpm = av2_rc_bits_per_mb(frame_type, 1, 1.0, bit_depth,
                                          is_screen_content_type);
    if (desired_bits_per_mb > q1_bpm) return 0;
    best_qindex = 1;
  }
  int low = best_qindex;
  int high = worst_qindex;
  while (low < high) {
    const int mid = (low + high) >> 1;
    const int mid_bits_per_mb = av2_rc_bits_per_mb(
        frame_type, mid, 1.0, bit_depth, is_screen_content_type);
    if (mid_bits_per_mb > desired_bits_per_mb) {
      low = mid + 1;
    } else {
      high = mid;
    }
  }
  assert(low == high);
  assert(av2_rc_bits_per_mb(frame_type, low, 1.0, bit_depth,
                            is_screen_content_type) <= desired_bits_per_mb ||
         low == worst_qindex);
  return low;
}

int av2_compute_qdelta_by_rate(const RATE_CONTROL *rc, FRAME_TYPE frame_type,
                               int qindex, double rate_target_ratio,
                               const int is_screen_content_type,
                               avm_bit_depth_t bit_depth) {
  // Look up the current projected bits per block for the base index
  const int base_bits_per_mb = av2_rc_bits_per_mb(
      frame_type, qindex, 1.0, bit_depth, is_screen_content_type);

  // Find the target bits per mb based on the base value and given ratio.
  const int target_bits_per_mb = (int)(rate_target_ratio * base_bits_per_mb);

  const int target_index = find_qindex_by_rate(
      target_bits_per_mb, bit_depth, frame_type, is_screen_content_type,
      rc->best_quality, rc->worst_quality);
  return target_index - qindex;
}

void av2_rc_set_gf_interval_range(const AV2_COMP *const cpi,
                                  RATE_CONTROL *const rc) {
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  rc->max_gf_interval = oxcf->gf_cfg.max_gf_interval;
  rc->min_gf_interval = oxcf->gf_cfg.min_gf_interval;
  if (rc->min_gf_interval == 0)
    rc->min_gf_interval = av2_rc_get_default_min_gf_interval(
        oxcf->frm_dim_cfg.width, oxcf->frm_dim_cfg.height, cpi->framerate);
  if (rc->max_gf_interval == 0) {
    rc->max_gf_interval =
        av2_rc_get_default_max_gf_interval(cpi->framerate, rc->min_gf_interval);
    // In 2-pass VBR and CQBB (AVM_CQ), default to a 16-frame 4-layer
    // dyadic pyramid unless caller specifies --max-gf-interval.
    // Fixed-QP / CTC (AVM_Q) mode stays at MAX_GF_INTERVAL (32).
    if (oxcf->rc_cfg.mode == AVM_VBR || oxcf->rc_cfg.mode == AVM_CQ) {
      rc->max_gf_interval =
          AVMMIN(rc->max_gf_interval, AVMMAX(16, rc->min_gf_interval));
    }
  }
  /*
   * Extended max interval for genuinely static scenes like slide shows.
   * The no.of.stats available in the case of LAP is limited,
   * hence setting to max_gf_interval.
   */
  if (cpi->lap_enabled)
    rc->static_scene_max_gf_interval = rc->max_gf_interval + 1;
  else
    rc->static_scene_max_gf_interval = MAX_STATIC_GF_GROUP_LENGTH;

  if (rc->max_gf_interval > rc->static_scene_max_gf_interval)
    rc->max_gf_interval = rc->static_scene_max_gf_interval;

  // Clamp min to max
  rc->min_gf_interval = AVMMIN(rc->min_gf_interval, rc->max_gf_interval);
}

void av2_rc_update_framerate(AV2_COMP *cpi, int width, int height) {
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  RATE_CONTROL *const rc = &cpi->rc;
  int vbr_max_bits;
  const int MBs = av2_get_MBs(width, height);

  rc->avg_frame_bandwidth =
      (int)(oxcf->rc_cfg.target_bandwidth / cpi->framerate);
  rc->min_frame_bandwidth =
      (int)(rc->avg_frame_bandwidth * oxcf->rc_cfg.vbrmin_section / 100);

  rc->min_frame_bandwidth =
      AVMMAX(rc->min_frame_bandwidth, FRAME_OVERHEAD_BITS);

  // A maximum bitrate for a frame is defined.
  // The baseline for this aligns with HW implementations that
  // can support decode of 1080P content up to a bitrate of MAX_MB_RATE bits
  // per 16x16 MB (averaged over a frame). However this limit is extended if
  // a very high rate is given on the command line or the the rate cannnot
  // be acheived because of a user specificed max q (e.g. when the user
  // specifies lossless encode.
  vbr_max_bits =
      (int)(((int64_t)rc->avg_frame_bandwidth * oxcf->rc_cfg.vbrmax_section) /
            100);
  rc->max_frame_bandwidth =
      AVMMAX(AVMMAX((MBs * MAX_MB_RATE), MAXRATE_1080P), vbr_max_bits);

  av2_rc_set_gf_interval_range(cpi, rc);
}

#define VBR_PCT_ADJUSTMENT_LIMIT 50
// For VBR...adjustment to the frame target based on error from previous frames
static void vbr_rate_correction(AV2_COMP *cpi, int *this_frame_target) {
  RATE_CONTROL *const rc = &cpi->rc;
  int64_t vbr_bits_off_target = rc->vbr_bits_off_target;
  // Compute true remaining display frames across scene-cut keyframes
  // (cm->current_frame.frame_number resets to 0 on every KEY_FRAME).
  int rem_frames = 0;
  if (!cpi->lap_enabled && cpi->twopass.stats_buf_ctx->stats_in_end != NULL &&
      cpi->twopass.stats_in != NULL) {
    rem_frames = AVMMAX(1, (int)(cpi->twopass.stats_buf_ctx->stats_in_end -
                                 cpi->twopass.stats_in) +
                               1);
  } else if (cpi->twopass.stats_buf_ctx->total_stats != NULL) {
    rem_frames = AVMMAX(0, (int)cpi->twopass.stats_buf_ctx->total_stats->count -
                               (int)cpi->common.current_frame.frame_number);
  }
  // Keep >=4-frame damping window on VBR undershoot tail so final leaf frames
  // do not spike in quality; tighten down to exact rem_frames on overshoot.
  const int frame_window =
      (vbr_bits_off_target < 0)
          ? AVMMIN(16, rem_frames)
          : ((rem_frames > 0) ? AVMMIN(16, AVMMAX(4, rem_frames)) : 0);
  assert(VBR_PCT_ADJUSTMENT_LIMIT <= 100);
  if (frame_window > 0 && (*this_frame_target) > 0) {
    const int64_t cap_delta =
        ((int64_t)(*this_frame_target) * VBR_PCT_ADJUSTMENT_LIMIT) / 100;
    int64_t raw_delta;
    if (cpi->oxcf.rc_cfg.mode == AVM_CQ && vbr_bits_off_target >= 0) {
      // In CQBB (AVM_CQ), positive vbr_bits_off_target is normal whenever the
      // QP floor sits comfortably below the bitrate cap; do not inflate L1 ARF
      // targets upward on unconstrained chunks.
      raw_delta = llabs(vbr_bits_off_target / frame_window);
    } else {
      // Distribute cumulative rate error proportionally to each frame's share
      // of the window budget rather than a flat 1/frame_window (which starves
      // high-leverage KF/L1 ARF frames on undershoot and under-curbs them on
      // overshoot / CQBB cap exceedance).
      const int64_t window_bits =
          AVMMAX((int64_t)(*this_frame_target),
                 (int64_t)frame_window * AVMMAX(1, rc->avg_frame_bandwidth));
      double share = (double)(*this_frame_target) / (double)window_bits;
      // Dampen positive surplus fed into a natural scene-cut keyframe so an
      // easy prior scene cannot overshoot the next scene. frame_number is
      // already reset to 0 on shown keyframes, so use total_actual_bits to
      // exclude only the first keyframe of the sequence.
      const int is_scenecut_kf =
          (cpi->common.current_frame.frame_type == KEY_FRAME &&
           !rc->this_key_frame_forced && rc->total_actual_bits > 0);
      if (is_scenecut_kf && vbr_bits_off_target > 0) share *= 0.25;
      // Avoid dumping accumulated VBR surplus into weak end-of-scene tail ARFs
      // that have low forward propagation leverage.
      if (vbr_bits_off_target > 0 && rc->constrained_gf_group &&
          cpi->gf_group.update_type[cpi->gf_group.index] == ARF_UPDATE &&
          rc->gfu_boost < 1800) {
        share *= fclamp((double)rc->gfu_boost / 1800.0, 0.25, 1.0);
      }
      raw_delta = (int64_t)(fabs((double)vbr_bits_off_target) * share);
    }
    const int max_delta = (int)AVMMIN(raw_delta, cap_delta);

    // vbr_bits_off_target > 0 means we have extra bits to spend
    // vbr_bits_off_target < 0 we are currently overshooting
    if (vbr_bits_off_target >= 0) {
      *this_frame_target += AVMMIN(max_delta, INT_MAX - *this_frame_target);
    } else {
      *this_frame_target -= max_delta;
    }
  }

  // Fast redistribution of bits arising from massive local undershoot.
  // Dont do it for kf,arf,gf or overlay frames, and never inflate
  // INTNL_ARF_UPDATE reference frames in capped-CQ mode.
  rc->frame_level_fast_extra_bits = 0;
  if (!frame_is_kf_gf_arf(cpi) && !rc->is_src_frame_alt_ref &&
      (cpi->oxcf.rc_cfg.mode != AVM_CQ ||
       cpi->gf_group.update_type[cpi->gf_group.index] != INTNL_ARF_UPDATE) &&
      rc->vbr_bits_off_target_fast > 0) {
    int one_frame_bits = AVMMAX(rc->avg_frame_bandwidth, *this_frame_target);
    int fast_extra_bits;
    fast_extra_bits = (int)AVMMIN(rc->vbr_bits_off_target_fast, one_frame_bits);
    fast_extra_bits = (int)AVMMIN(
        fast_extra_bits,
        AVMMAX(one_frame_bits / 8, rc->vbr_bits_off_target_fast / 8));
    // Never pump local fast-extra undershoot bits into the target when
    // already over the total budget, but still drain them (in post-encode)
    // so extend_minq_fast unwinds instead of staying latched.
    if (rc->vbr_bits_off_target > 0) {
      fast_extra_bits =
          (int)AVMMIN(fast_extra_bits, (int64_t)INT_MAX - *this_frame_target);
      *this_frame_target += fast_extra_bits;
    }
    rc->frame_level_fast_extra_bits = fast_extra_bits;
  }
}

void av2_set_target_rate(AV2_COMP *cpi, int width, int height) {
  RATE_CONTROL *const rc = &cpi->rc;
  int target_rate = rc->base_frame_target;

  // Correction to rate target based on prior over or under shoot.
  if (cpi->oxcf.rc_cfg.mode == AVM_VBR || cpi->oxcf.rc_cfg.mode == AVM_CQ)
    vbr_rate_correction(cpi, &target_rate);
  av2_rc_set_frame_target(cpi, target_rate, width, height);
}

int av2_calc_pframe_target_size_one_pass_vbr(
    const AV2_COMP *const cpi, FRAME_UPDATE_TYPE frame_update_type) {
  static const int af_ratio = 10;
  const RATE_CONTROL *const rc = &cpi->rc;
  int64_t target;
#if USE_ALTREF_FOR_ONE_PASS
  if (frame_update_type == KF_UPDATE || frame_update_type == GF_UPDATE ||
      frame_update_type == ARF_UPDATE || frame_update_type == KFFLT_UPDATE) {
    target = ((int64_t)rc->avg_frame_bandwidth * rc->baseline_gf_interval *
              af_ratio) /
             (rc->baseline_gf_interval + af_ratio - 1);
  } else {
    target = ((int64_t)rc->avg_frame_bandwidth * rc->baseline_gf_interval) /
             (rc->baseline_gf_interval + af_ratio - 1);
  }
  if (target > INT_MAX) target = INT_MAX;
#else
  target = rc->avg_frame_bandwidth;
#endif
  return av2_rc_clamp_pframe_target_size(cpi, (int)target, frame_update_type);
}

int av2_calc_iframe_target_size_one_pass_vbr(const AV2_COMP *const cpi) {
  static const int kf_ratio = 25;
  const RATE_CONTROL *rc = &cpi->rc;
  const int target = rc->avg_frame_bandwidth * kf_ratio;
  return av2_rc_clamp_iframe_target_size(cpi, target);
}

int av2_calc_pframe_target_size_one_pass_cbr(
    const AV2_COMP *cpi, FRAME_UPDATE_TYPE frame_update_type) {
  const AV2EncoderConfig *oxcf = &cpi->oxcf;
  const RATE_CONTROL *rc = &cpi->rc;
  const RateControlCfg *rc_cfg = &oxcf->rc_cfg;
  const int64_t diff = rc->optimal_buffer_level - rc->buffer_level;
  const int64_t one_pct_bits = 1 + rc->optimal_buffer_level / 100;
  int min_frame_target =
      AVMMAX(rc->avg_frame_bandwidth >> 4, FRAME_OVERHEAD_BITS);
  int target;

  if (rc_cfg->gf_cbr_boost_pct) {
    const int af_ratio_pct = rc_cfg->gf_cbr_boost_pct + 100;
    if (frame_update_type == GF_UPDATE || frame_update_type == OVERLAY_UPDATE ||
        frame_update_type == KFFLT_OVERLAY_UPDATE) {
      target =
          (rc->avg_frame_bandwidth * rc->baseline_gf_interval * af_ratio_pct) /
          (rc->baseline_gf_interval * 100 + af_ratio_pct - 100);
    } else {
      target = (rc->avg_frame_bandwidth * rc->baseline_gf_interval * 100) /
               (rc->baseline_gf_interval * 100 + af_ratio_pct - 100);
    }
  } else {
    target = rc->avg_frame_bandwidth;
  }
  if (diff > 0) {
    // Lower the target bandwidth for this frame.
    const int pct_low =
        (int)AVMMIN(diff / one_pct_bits, rc_cfg->under_shoot_pct);
    target -= (target * pct_low) / 200;
  } else if (diff < 0) {
    // Increase the target bandwidth for this frame.
    const int pct_high =
        (int)AVMMIN(-diff / one_pct_bits, rc_cfg->over_shoot_pct);
    target += (target * pct_high) / 100;
  }
  if (rc_cfg->max_inter_bitrate_pct) {
    const int max_rate =
        rc->avg_frame_bandwidth * rc_cfg->max_inter_bitrate_pct / 100;
    target = AVMMIN(target, max_rate);
  }
  return AVMMAX(min_frame_target, target);
}

int av2_calc_iframe_target_size_one_pass_cbr(const AV2_COMP *cpi) {
  const RATE_CONTROL *rc = &cpi->rc;
  int target;
  if (cpi->common.current_frame.frame_number == 0) {
    // In realtime mode, use a smaller initial keyframe target for non-screen
    // content so less buffer budget is consumed on the first frame.
    const int factor =
        (cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN) ? 7 : 3;
    const int64_t initial_target = (cpi->oxcf.mode == REALTIME)
                                       ? rc->starting_buffer_level * factor / 2
                                       : rc->starting_buffer_level / 2;
    target = (initial_target > INT_MAX) ? INT_MAX : (int)initial_target;
  } else {
    int kf_boost = 32;
    double framerate = cpi->framerate;

    kf_boost = AVMMAX(kf_boost, (int)(2 * framerate - 16));
    if (rc->frames_since_key < framerate / 2) {
      kf_boost = (int)(kf_boost * rc->frames_since_key / (framerate / 2));
    }
    target = ((16 + kf_boost) * rc->avg_frame_bandwidth) >> 4;
  }
  return av2_rc_clamp_iframe_target_size(cpi, target);
}

#define DEFAULT_KF_BOOST_RT 2000

static inline int set_key_frame(AV2_COMP *cpi, unsigned int frame_flags) {
  RATE_CONTROL *const rc = &cpi->rc;
  AV2_COMMON *const cm = &cpi->common;
  // Very first frame has to be key frame.
  if (cm->current_frame.frame_number == 0) return 1;
  // Set key frame if forced by frame flags.
  if (frame_flags & FRAMEFLAGS_KEY) return 1;
  if (cpi->oxcf.kf_cfg.auto_key && rc->frames_to_key == 0) return 1;
  return 0;
}

// Compute 64x64 SB source SAD between current and previous unscaled frames
// to detect scene/slide changes (high_source_sad) and track moving-average
// source SAD (avg_source_sad, prev_avg_source_sad, frame_source_sad) for 1-pass
// real-time CBR rate control.
void av2_rc_scene_detection_onepass_rt(AV2_COMP *cpi,
                                       const EncodeFrameInput *frame_input) {
  AV2_COMMON *const cm = &cpi->common;
  RATE_CONTROL *const rc = &cpi->rc;
  rc->high_source_sad = 0;
  rc->frame_source_sad = 0;
  const YV12_BUFFER_CONFIG *const unscaled_src = frame_input->source;
  const YV12_BUFFER_CONFIG *const unscaled_last_src = frame_input->last_source;
  if (unscaled_src == NULL || unscaled_last_src == NULL) {
    avm_free(cpi->src_sad_blk_64x64);
    cpi->src_sad_blk_64x64 = NULL;
    cpi->src_sad_blk_alloc_size = 0;
    return;
  }
  const int src_width = unscaled_src->y_crop_width;
  const int src_height = unscaled_src->y_crop_height;
  const int last_src_width = unscaled_last_src->y_crop_width;
  const int last_src_height = unscaled_last_src->y_crop_height;
  if (src_width != last_src_width || src_height != last_src_height ||
      src_width != cm->width || src_height != cm->height) {
    avm_free(cpi->src_sad_blk_64x64);
    cpi->src_sad_blk_64x64 = NULL;
    cpi->src_sad_blk_alloc_size = 0;
    return;
  }
  const uint16_t *src_y = unscaled_src->y_buffer;
  const int src_ystride = unscaled_src->y_stride;
  const uint16_t *last_src_y = unscaled_last_src->y_buffer;
  const int last_src_stride = unscaled_last_src->y_stride;

  int num_zero_temp_sad = 0;
  const bool is_screen = (cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN);
  const int bd_shift = cm->seq_params.bit_depth - 8;
  uint64_t min_thresh = is_screen ? 8000 : 30000;
  min_thresh <<= bd_shift;
  const int thresh =
      ((cm->width * cm->height <= 320 * 240 && cpi->framerate < 10.0) ||
       is_screen)
          ? 5
          : 6;
  const BLOCK_SIZE bsize = BLOCK_64X64;
  uint64_t avg_sad = 0;
  uint64_t tmp_sad = 0;
  int num_samples = 0;

  const int sb_cols = cm->width >> 6;
  const int sb_rows = cm->height >> 6;
  if (sb_cols == 0 || sb_rows == 0) {
    avm_free(cpi->src_sad_blk_64x64);
    cpi->src_sad_blk_64x64 = NULL;
    cpi->src_sad_blk_alloc_size = 0;
    return;
  }

  if (cpi->src_sad_blk_alloc_size != sb_cols * sb_rows) {
    avm_free(cpi->src_sad_blk_64x64);
    cpi->src_sad_blk_64x64 = NULL;
    cpi->src_sad_blk_alloc_size = 0;
    CHECK_MEM_ERROR(cm, cpi->src_sad_blk_64x64,
                    (uint64_t *)avm_calloc(sb_cols * sb_rows,
                                           sizeof(*cpi->src_sad_blk_64x64)));
    cpi->src_sad_blk_alloc_size = sb_cols * sb_rows;
  }

  for (int sbi_row = 0; sbi_row < sb_rows; ++sbi_row) {
    for (int sbi_col = 0; sbi_col < sb_cols; ++sbi_col) {
      tmp_sad = cpi->fn_ptr[bsize].sdf(src_y, src_ystride, last_src_y,
                                       last_src_stride);
      if (cpi->src_sad_blk_64x64 != NULL) {
        cpi->src_sad_blk_64x64[sbi_col + sbi_row * sb_cols] = tmp_sad;
      }
      avg_sad += tmp_sad;
      num_samples++;
      if (tmp_sad == 0) num_zero_temp_sad++;

      src_y += 64;
      last_src_y += 64;
    }
    src_y += (src_ystride << 6) - (sb_cols << 6);
    last_src_y += (last_src_stride << 6) - (sb_cols << 6);
  }

  if (num_samples > 0) avg_sad = avg_sad / num_samples;
  // Flag high_source_sad if frame-average SAD exceeds both min_thresh and a
  // multiple of the running average SAD, and the frame is not mostly static.
  const int thresh_zero_sad_samples =
      avg_sad > 8 * min_thresh ? 3 * (num_samples >> 2) : num_samples >> 1;
  if (avg_sad > AVMMAX(min_thresh, rc->avg_source_sad * thresh) &&
      rc->frames_since_key > 10 &&
      num_zero_temp_sad < thresh_zero_sad_samples) {
    rc->high_source_sad = 1;
  } else {
    rc->high_source_sad = 0;
  }
  rc->prev_avg_source_sad = rc->avg_source_sad;
  rc->avg_source_sad = (3 * rc->avg_source_sad + avg_sad) >> 2;
  rc->frame_source_sad = avg_sad;
}

void av2_get_one_pass_rt_params(AV2_COMP *cpi, FRAME_TYPE *const frame_type,
                                const EncodeFrameInput *frame_input,
                                unsigned int frame_flags) {
  RATE_CONTROL *const rc = &cpi->rc;
  AV2_COMMON *const cm = &cpi->common;
  cpi->gf_group.index = 0;
  cpi->gf_group.size = 1;
  GF_GROUP *const gf_group = &cpi->gf_group;
  int target;
  rc->high_source_sad = 0;
  rc->frame_source_sad = 0;
  // Set frame type.
  if (set_key_frame(cpi, frame_flags)) {
    *frame_type = KEY_FRAME;
    rc->this_key_frame_forced =
        cm->current_frame.frame_number != 0 && rc->frames_to_key == 0;
    rc->frames_to_key = cpi->oxcf.kf_cfg.key_freq_max;
    rc->kf_boost = DEFAULT_KF_BOOST_RT;
    gf_group->update_type[gf_group->index] = KF_UPDATE;
    avm_free(cpi->src_sad_blk_64x64);
    cpi->src_sad_blk_64x64 = NULL;
    cpi->src_sad_blk_alloc_size = 0;
  } else {
    *frame_type = INTER_FRAME;
    gf_group->update_type[gf_group->index] = LF_UPDATE;
    if (cpi->oxcf.rc_cfg.mode == AVM_CBR &&
        cpi->sf.rt_sf.check_scene_detection) {
      av2_rc_scene_detection_onepass_rt(cpi, frame_input);
    } else {
      avm_free(cpi->src_sad_blk_64x64);
      cpi->src_sad_blk_64x64 = NULL;
      cpi->src_sad_blk_alloc_size = 0;
    }
  }
  // Set target size.
  if (cpi->oxcf.rc_cfg.mode == AVM_CBR) {
    if (*frame_type == KEY_FRAME || *frame_type == INTRA_ONLY_FRAME) {
      target = av2_calc_iframe_target_size_one_pass_cbr(cpi);
    } else {
      target = av2_calc_pframe_target_size_one_pass_cbr(
          cpi, gf_group->update_type[gf_group->index]);
    }
  } else {
    if (*frame_type == KEY_FRAME || *frame_type == INTRA_ONLY_FRAME) {
      target = av2_calc_iframe_target_size_one_pass_vbr(cpi);
    } else {
      target = av2_calc_pframe_target_size_one_pass_vbr(
          cpi, gf_group->update_type[gf_group->index]);
    }
  }
  av2_rc_set_frame_target(cpi, target, cm->width, cm->height);
  rc->base_frame_target = target;
  cm->current_frame.frame_type = *frame_type;
}

// On a detected scene/slide change (high_source_sad) in 1-pass CBR mode,
// increase q to prevent severe frame overshoot and reset the
// buffer/rate-correction state for subsequent frames of the new scene.
int av2_encodedframe_overshoot_cbr(AV2_COMP *cpi, int *q) {
  AV2_COMMON *const cm = &cpi->common;
  RATE_CONTROL *const rc = &cpi->rc;
  const int max_qp = AVMMIN(rc->worst_quality, 160);
  if (*q >= max_qp) return 0;
  // Blend current q with max_qp: use a milder 50/50 blend on >= 720p when
  // prior scene motion was low, otherwise weight max_qp by 3/4.
  const int bd_shift = cm->seq_params.bit_depth - 8;
  const uint64_t sad_thr = (uint64_t)(64 * 64 * 32) << bd_shift;
  if (cm->width * cm->height >= 1280 * 720 && rc->avg_source_sad < sad_thr) {
    *q = (*q + max_qp) >> 1;
  } else {
    *q = (3 * max_qp + *q) >> 2;
  }
  // Adjust avg_frame_qindex, buffer_level, and rate correction factors, as
  // these parameters will affect QP selection for subsequent frames.
  rc->avg_frame_qindex[INTER_FRAME] = *q;
  rc->buffer_level = rc->optimal_buffer_level;
  rc->bits_off_target = rc->optimal_buffer_level;
  rc->rc_1_frame = 0;
  rc->rc_2_frame = 0;
  // Adjust rate correction factor.
  if (cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ) {
    av2_cyclic_refresh_set_golden_update(cpi);
    cpi->cyclic_refresh->apply_cyclic_refresh = 0;
    cpi->cyclic_refresh->counter_encode_maxq_scene_change = 0;
    cpi->cyclic_refresh->percent_refresh_adjustment = 5;
    cpi->cyclic_refresh->rate_ratio_qdelta_adjustment = 0.25;
  }
  const int MBs = av2_get_MBs(cm->width, cm->height);
  const int target_bits_per_mb =
      (int)(((uint64_t)rc->this_frame_target << BPER_MB_NORMBITS) / MBs);
  // Reset rate correction factor: for now base it on target_bits_per_mb
  // and qp (==max_QP). This comes from the inverse computation of
  // av2_rc_bits_per_mb().
  const double q2 = av2_convert_qindex_to_q(*q, cm->seq_params.bit_depth);
  const int enumerator = cpi->is_screen_content_type ? 375000 : 750000;
  const double new_correction_factor =
      (double)target_bits_per_mb * q2 / enumerator;
  double rate_correction_factor = rc->rate_correction_factors[INTER_NORMAL];
  if (new_correction_factor > rate_correction_factor) {
    rate_correction_factor =
        (new_correction_factor + rate_correction_factor) / 2.0;
    if (rate_correction_factor > MAX_BPB_FACTOR)
      rate_correction_factor = MAX_BPB_FACTOR;
    rc->rate_correction_factors[INTER_NORMAL] = rate_correction_factor;
  }
  return 1;
}
