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

#include "av2/common/seg_common.h"
#include "av2/encoder/aq_cyclicrefresh.h"
#include "av2/encoder/ratectrl.h"
#include "av2/encoder/segmentation.h"
#include "avm_dsp/avm_dsp_common.h"
#include "avm_ports/system_state.h"

CYCLIC_REFRESH *av2_cyclic_refresh_alloc(int mi_rows, int mi_cols) {
  CYCLIC_REFRESH *const cr = avm_calloc(1, sizeof(*cr));
  if (cr == NULL) return NULL;

  cr->map = avm_calloc(mi_rows * mi_cols, sizeof(*cr->map));
  if (cr->map == NULL) {
    av2_cyclic_refresh_free(cr);
    return NULL;
  }

  cr->avg_frame_low_motion = 0.0;
  cr->percent_refresh_adjustment = 5;
  cr->rate_ratio_qdelta_adjustment = 0.25;
  cr->counter_encode_maxq_scene_change = 0;
  return cr;
}

void av2_cyclic_refresh_free(CYCLIC_REFRESH *cr) {
  if (cr != NULL) {
    avm_free(cr->map);
    avm_free(cr);
  }
}

// Check if this coding block, of size bsize, should be considered for refresh
// (lower-qp coding). Decision can be based on various factors, such as
// size of the coding block (i.e., below min_block size rejected), coding
// mode, and rate/distortion.
static int candidate_refresh_aq(const CYCLIC_REFRESH *cr,
                                const MB_MODE_INFO *mbmi, int64_t rate,
                                int64_t dist, BLOCK_SIZE bsize,
                                TREE_TYPE tree_type) {
  MV mv = mbmi->mv[0].as_mv;
  const int is_compound = has_second_ref(mbmi);
  const int bsize_scale =
      num_pels_log2_lookup[bsize] - num_pels_log2_lookup[BLOCK_64X64];
  if (bsize_scale > 0) {
    rate >>= bsize_scale;
    dist >>= bsize_scale;
  }
  // Reject the block for lower-qp coding for non-compound mode if
  // projected distortion is above the threshold, and any of the following
  // is true:
  // 1) mode uses large mv
  // 2) mode is an intra-mode
  // Otherwise accept for refresh.
  if (!is_compound && dist > cr->thresh_dist_sb &&
      (mv.row > cr->motion_thresh || mv.row < -cr->motion_thresh ||
       mv.col > cr->motion_thresh || mv.col < -cr->motion_thresh ||
       !is_inter_block(mbmi, tree_type)))
    return CR_SEGMENT_ID_BASE;
  else if ((is_compound ||
            (bsize >= BLOCK_16X16 && rate < cr->thresh_rate_sb &&
             is_inter_block(mbmi, tree_type) && mbmi->mv[0].as_int == 0)) &&
           cr->rate_boost_fac > 10)
    // More aggressive delta-q for bigger blocks with zero motion.
    return CR_SEGMENT_ID_BOOST2;
  else
    return CR_SEGMENT_ID_BOOST1;
}

// Compute delta-q for the segment.
static int compute_deltaq(const AV2_COMP *cpi, int q, double rate_factor) {
  const CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  const RATE_CONTROL *const rc = &cpi->rc;
  const avm_bit_depth_t bit_depth = cpi->common.seq_params.bit_depth;
  const int bd_offset = MAXQ_FOR_GIVEN_BIT_DEPTH(bit_depth) - MAXQ_8_BITS;
  const int q_base = AVMMAX(0, q - bd_offset);
  int deltaq = av2_compute_qdelta_by_rate(
      rc, cpi->common.current_frame.frame_type, q, rate_factor,
      cpi->is_screen_content_type, bit_depth);
  // In AV2's logarithmic qindex scale (step size doubles every +24 qindex),
  // taper deltaq by max_qdelta_perc at low q_base and cap the maximum boost
  // in fixed qindex units at mid/high q_base.
  const int cap_q = (cpi->oxcf.tune_cfg.content != AVM_CONTENT_SCREEN)
                        ? 24
                        : ((cr->max_qdelta_perc * 3) >> 2);
  const int max_deltaq = AVMMIN(cr->max_qdelta_perc * q_base / 100, cap_q);
  if ((-deltaq) > max_deltaq) {
    deltaq = -max_deltaq;
  }
  return deltaq;
}

int av2_cyclic_refresh_estimate_bits_at_q(const AV2_COMP *cpi,
                                          double correction_factor) {
  const AV2_COMMON *const cm = &cpi->common;
  const FRAME_TYPE frame_type = cm->current_frame.frame_type;
  const int base_qindex = cm->quant_params.base_qindex;
  const int bit_depth = cm->seq_params.bit_depth;
  const CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  const int mbs = cm->mi_params.MBs;
  const int num4x4bl = mbs << 4;
  // Weight for non-base segments: use actual number of blocks refreshed in
  // previous/just encoded frame. Note number of blocks here is in 4x4 units.
  const double weight_segment1 = (double)cr->actual_num_seg1_blocks / num4x4bl;
  const double weight_segment2 = (double)cr->actual_num_seg2_blocks / num4x4bl;
  // Take segment weighted average for estimated bits.
  const int estimated_bits = (int)round(
      (1.0 - weight_segment1 - weight_segment2) *
          av2_estimate_bits_at_q(frame_type, base_qindex, mbs,
                                 correction_factor, bit_depth,
                                 cpi->is_screen_content_type) +
      weight_segment1 *
          av2_estimate_bits_at_q(frame_type, base_qindex + cr->qindex_delta[1],
                                 mbs, correction_factor, bit_depth,
                                 cpi->is_screen_content_type) +
      weight_segment2 *
          av2_estimate_bits_at_q(frame_type, base_qindex + cr->qindex_delta[2],
                                 mbs, correction_factor, bit_depth,
                                 cpi->is_screen_content_type));
  return estimated_bits;
}

int av2_cyclic_refresh_rc_bits_per_mb(const AV2_COMP *cpi, int i,
                                      double correction_factor) {
  const AV2_COMMON *const cm = &cpi->common;
  CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  int bits_per_mb;
  int num4x4bl = cm->mi_params.MBs << 4;
  // Weight for segment prior to encoding: take the average of the target
  // number for the frame to be encoded and the actual from the previous frame.
  double weight_segment =
      (double)((cr->target_num_seg_blocks + cr->actual_num_seg1_blocks +
                cr->actual_num_seg2_blocks) >>
               1) /
      num4x4bl;
  // Compute delta-q corresponding to qindex i.
  int deltaq = compute_deltaq(cpi, i, cr->rate_ratio_qdelta);
  // Take segment weighted average for bits per mb.
  bits_per_mb = (int)round(
      (1.0 - weight_segment) * av2_rc_bits_per_mb(cm->current_frame.frame_type,
                                                  i, correction_factor,
                                                  cm->seq_params.bit_depth,
                                                  cpi->is_screen_content_type) +
      weight_segment * av2_rc_bits_per_mb(cm->current_frame.frame_type,
                                          i + deltaq, correction_factor,
                                          cm->seq_params.bit_depth,
                                          cpi->is_screen_content_type));
  return bits_per_mb;
}

void av2_cyclic_reset_segment_skip(const AV2_COMP *cpi, MACROBLOCK *const x,
                                   int mi_row, int mi_col, BLOCK_SIZE bsize,
                                   RUN_TYPE dry_run) {
  int cdf_num;
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const int prev_segment_id = mbmi->segment_id;
  CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  const int bw = mi_size_wide[bsize];
  const int bh = mi_size_high[bsize];
  const int xmis = AVMMIN(cm->mi_params.mi_cols - mi_col, bw);
  const int ymis = AVMMIN(cm->mi_params.mi_rows - mi_row, bh);

  assert(cm->seg.enabled);

  if (!cm->features.has_lossless_segment && cm->seg.update_map &&
      !cm->seg.segid_preskip) {
    mbmi->segment_id = av2_get_spatial_seg_pred(cm, xd, &cdf_num, 1);
    mbmi->seg_id_predicted = 0;
  }
  if (!dry_run) {
    const int block_index = mi_row * cm->mi_params.mi_cols + mi_col;
    for (int y = 0; y < ymis; y++) {
      for (int x_idx = 0; x_idx < xmis; x_idx++) {
        const int map_offset = block_index + y * cm->mi_params.mi_cols + x_idx;
        cr->map[map_offset] = 0;
        cpi->enc_seg.map[map_offset] = mbmi->segment_id;
        cm->cur_frame->seg_map[map_offset] = mbmi->segment_id;
      }
    }
    if (cyclic_refresh_segment_id(prev_segment_id) == CR_SEGMENT_ID_BOOST1) {
      x->actual_num_seg1_blocks -= xmis * ymis;
    } else if (cyclic_refresh_segment_id(prev_segment_id) ==
               CR_SEGMENT_ID_BOOST2) {
      x->actual_num_seg2_blocks -= xmis * ymis;
    }
  }
  av2_init_plane_quantizers(cpi, x, mbmi->segment_id);
  if (xd->tree_type == LUMA_PART) {
    const int mis = cm->mi_params.mi_stride;
    for (int y = 0; y < bh; y++) {
      for (int x_idx = 0; x_idx < bw; x_idx++) {
        if ((xd->mb_to_right_edge >> (3 + MI_SIZE_LOG2)) + bw > x_idx &&
            (xd->mb_to_bottom_edge >> (3 + MI_SIZE_LOG2)) + bh > y) {
          xd->mi[x_idx + y * mis]->segment_id = mbmi->segment_id;
          xd->mi[x_idx + y * mis]->seg_id_predicted = mbmi->seg_id_predicted;
          for (int p = 0; p < 3; ++p) {
            xd->mi[x_idx + y * mis]->final_qindex_dc[p] =
                mbmi->final_qindex_dc[p];
            xd->mi[x_idx + y * mis]->final_qindex_ac[p] =
                mbmi->final_qindex_ac[p];
          }
        }
      }
    }
  }
}

void av2_cyclic_refresh_update_segment(const AV2_COMP *cpi, MACROBLOCK *const x,
                                       MB_MODE_INFO *const mbmi, int mi_row,
                                       int mi_col, BLOCK_SIZE bsize,
                                       int64_t rate, int64_t dist, int skip,
                                       const uint8_t *lossless,
                                       RUN_TYPE dry_run) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCKD *const xd = &x->e_mbd;
  CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  const int bw = mi_size_wide[bsize];
  const int bh = mi_size_high[bsize];
  const int xmis = AVMMIN(cm->mi_params.mi_cols - mi_col, bw);
  const int ymis = AVMMIN(cm->mi_params.mi_rows - mi_row, bh);
  const int block_index = mi_row * cm->mi_params.mi_cols + mi_col;
  const int refresh_this_block =
      candidate_refresh_aq(cr, mbmi, rate, dist, bsize, xd->tree_type);
  // Default is to not update the refresh map.
  int new_map_value = cr->map[block_index];

  // If this block is labeled for refresh, check if we should reset the
  // segment_id.
  if (cyclic_refresh_segment_id_boosted(mbmi->segment_id)) {
    if (lossless[refresh_this_block] == lossless[mbmi->segment_id])
      mbmi->segment_id = refresh_this_block;
    // Reset segment_id if will be skipped.
    if (skip && lossless[CR_SEGMENT_ID_BASE] == lossless[mbmi->segment_id])
      mbmi->segment_id = CR_SEGMENT_ID_BASE;
  }

  // Update the cyclic refresh map, to be used for setting segmentation map
  // for the next frame. If the block will be refreshed this frame, mark it
  // as clean. The magnitude of the -ve influences how long before we consider
  // it for refresh again.
  if (cyclic_refresh_segment_id_boosted(mbmi->segment_id)) {
    new_map_value = -cr->time_for_refresh;
  } else if (refresh_this_block) {
    // Else if it is accepted as candidate for refresh, and has not already
    // been refreshed (marked as 1) then mark it as a candidate for cleanup
    // for future time (marked as 0), otherwise don't update it.
    if (cr->map[block_index] == 1) new_map_value = 0;
  } else {
    // Leave it marked as block that is not candidate for refresh.
    new_map_value = 1;
  }

  if (!dry_run) {
    if (cyclic_refresh_segment_id(mbmi->segment_id) == CR_SEGMENT_ID_BOOST1) {
      x->actual_num_seg1_blocks += xmis * ymis;
    } else if (cyclic_refresh_segment_id(mbmi->segment_id) ==
               CR_SEGMENT_ID_BOOST2) {
      x->actual_num_seg2_blocks += xmis * ymis;
    }
  }

  if (!cm->seg.segid_preskip && cm->seg.update_map && skip &&
      !cm->features.has_lossless_segment) {
    int cdf_num;
    mbmi->segment_id = av2_get_spatial_seg_pred(cm, xd, &cdf_num, 1);
    mbmi->seg_id_predicted = 0;
    if (mbmi->segment_id != CR_SEGMENT_ID_BASE) {
      new_map_value = 0;
    }
  }

  if (!dry_run) {
    // Update entries in the cyclic refresh map with new_map_value, and
    // copy mbmi->segment_id into global segmentation map.
    for (int y = 0; y < ymis; y++) {
      for (int x_idx = 0; x_idx < xmis; x_idx++) {
        int map_offset = block_index + y * cm->mi_params.mi_cols + x_idx;
        cr->map[map_offset] = new_map_value;
        cpi->enc_seg.map[map_offset] = mbmi->segment_id;
        cm->cur_frame->seg_map[map_offset] = mbmi->segment_id;
      }
    }
  }

  av2_init_plane_quantizers(cpi, x, mbmi->segment_id);
  if (cpi->oxcf.tune_cfg.content != AVM_CONTENT_SCREEN &&
      cyclic_refresh_segment_id_boosted(mbmi->segment_id)) {
    const int q_rd = clamp(x->qindex + cm->quant_params.y_dc_delta_q, 0,
                           MAXQ_FOR_GIVEN_BIT_DEPTH(cm->seq_params.bit_depth));
    x->rdmult = av2_compute_rd_mult(cpi, q_rd);
  }
}

void av2_cyclic_refresh_postencode(AV2_COMP *const cpi) {
  AV2_COMMON *const cm = &cpi->common;
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  const MACROBLOCK *const x = &cpi->td.mb;
  CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  RATE_CONTROL *const rc = &cpi->rc;
  const int avg_qp = rc->avg_frame_qindex[INTER_FRAME];

  int tot_cnt_zeromv = x->cnt_zeromv;
  if (cpi->sf.rt_sf.rtc_enable_bru && cm->bru.enabled &&
      !cm->bru.frame_inactive_flag && cm->bru.active_mode_map != NULL) {
    const int sb_cols = (mi_params->mi_cols + cm->mib_size - 1) / cm->mib_size;
    const int sb_rows = (mi_params->mi_rows + cm->mib_size - 1) / cm->mib_size;
    const int sbs_in_frame =
        AVMMIN(sb_cols * sb_rows, (int)cm->bru.total_units);
    for (int i = 0; i < sbs_in_frame; ++i) {
      if (cm->bru.active_mode_map[i] != BRU_ACTIVE_SB) {
        const int sb_row = i / sb_cols;
        const int sb_col = i - sb_row * sb_cols;
        const int mi_row = sb_row * cm->mib_size;
        const int mi_col = sb_col * cm->mib_size;
        const int xmis = AVMMIN(mi_params->mi_cols - mi_col, cm->mib_size);
        const int ymis = AVMMIN(mi_params->mi_rows - mi_row, cm->mib_size);
        tot_cnt_zeromv += xmis * ymis;
      }
    }
  }
  cr->cnt_zeromv =
      100 * tot_cnt_zeromv / (mi_params->mi_rows * mi_params->mi_cols);

  const int bd_shift = cm->seq_params.bit_depth - 8;
  // In 10-15fps screen captures padded to 30fps, duplicate frames
  // (frame_source_sad == 0) interleaved with active scrolling should not
  // inflate avg_frame_low_motion while rolling source SAD remains elevated.
  const bool is_dup_screen_motion_frame =
      cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN &&
      rc->frames_since_key > 30 && rc->frame_source_sad == 0 &&
      rc->avg_source_sad > ((uint64_t)(64 * 64) << bd_shift);
  if (!is_dup_screen_motion_frame) {
    cr->avg_frame_low_motion =
        (cm->current_frame.frame_number == 0 || rc->frames_since_key < 4)
            ? (double)cr->cnt_zeromv
            : (3 * cr->avg_frame_low_motion + (double)cr->cnt_zeromv) / 4;
  }

  if (frame_is_intra_only(cm) || !cr->apply_cyclic_refresh) {
    cr->actual_num_seg1_blocks = 0;
    cr->actual_num_seg2_blocks = 0;
    return;
  }
  cr->actual_num_seg1_blocks = x->actual_num_seg1_blocks;
  cr->actual_num_seg2_blocks = x->actual_num_seg2_blocks;

  // Adjust percent_refresh_adjustment and rate_ratio_qdelta_adjustment
  // based on bitrate/overshoot/undershoot and QP. For non-screen content,
  // cap steady-state percent_refresh_adjustment at 0 (10% refresh) so
  // consecutive undershoots do not inflate refresh fraction up to 20% and
  // raise base Q on the rest of the frame.
  const int max_refresh_adj =
      (cpi->oxcf.tune_cfg.content != AVM_CONTENT_SCREEN) ? 0 : 10;
  if (rc->rc_1_frame == 1 && rc->rc_2_frame == 1) {
    if (cr->percent_refresh_adjustment < max_refresh_adj) {
      cr->percent_refresh_adjustment =
          AVMMIN(cr->percent_refresh_adjustment + 1, max_refresh_adj);
    }
  } else if (rc->rc_1_frame == -1) {
    cr->percent_refresh_adjustment =
        AVMMAX(cr->percent_refresh_adjustment - 1, -5);
  }
  if (avg_qp > rc->worst_quality - 32) {
    cr->rate_ratio_qdelta_adjustment = 0.0;
  } else if (rc->rc_1_frame == 1) {
    cr->rate_ratio_qdelta_adjustment =
        AVMMIN(cr->rate_ratio_qdelta_adjustment + 0.05, 0.25);
  } else if (rc->rc_1_frame == -1) {
    cr->rate_ratio_qdelta_adjustment =
        AVMMAX(cr->rate_ratio_qdelta_adjustment - 0.1, -0.25);
  }
}

void av2_cyclic_refresh_set_golden_update(AV2_COMP *const cpi) {
  RATE_CONTROL *const rc = &cpi->rc;
  CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  // Set minimum gf_interval for GF update to a multiple of the refresh period,
  // with some max limit. Depending on past encoding stats, GF flag may be
  // reset and update may not occur until next baseline_gf_interval.
  if (cr->percent_refresh > 0)
    rc->baseline_gf_interval = AVMMIN(4 * (100 / cr->percent_refresh), 40);
  else
    rc->baseline_gf_interval = 20;
  if (cr->avg_frame_low_motion > 0.0 && cr->avg_frame_low_motion < 40.0)
    rc->baseline_gf_interval = 16;
}

// Update the segmentation map, and related quantities: cyclic refresh map,
// refresh sb_index, and target number of blocks to be refreshed.
// The map is set to either 0/CR_SEGMENT_ID_BASE (no refresh) or to
// 1/CR_SEGMENT_ID_BOOST1 (refresh) for each superblock.
// Blocks labeled as BOOST1 may later get set to BOOST2 (during the
// encoding of the superblock).
static void cyclic_refresh_update_map(AV2_COMP *const cpi) {
  AV2_COMMON *const cm = &cpi->common;
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  unsigned char *const seg_map = cpi->enc_seg.map;
  int i, block_count, bl_index, sb_rows, sb_cols, sbs_in_frame;
  int xmis, ymis, x, y;
  memset(seg_map, CR_SEGMENT_ID_BASE, mi_params->mi_rows * mi_params->mi_cols);
  sb_cols = (mi_params->mi_cols + cm->mib_size - 1) / cm->mib_size;
  sb_rows = (mi_params->mi_rows + cm->mib_size - 1) / cm->mib_size;
  sbs_in_frame = sb_cols * sb_rows;
  // Number of target blocks to get the q delta (segment 1).
  block_count =
      cr->percent_refresh * mi_params->mi_rows * mi_params->mi_cols / 100;
  // Set the segmentation map: cycle through the superblocks, starting at
  // cr->sb_index, and stopping when either block_count blocks have been found
  // to be refreshed, or we have passed through whole frame.
  if (cr->sb_index >= sbs_in_frame) cr->sb_index = 0;
  assert(cr->sb_index < sbs_in_frame);
  i = cr->sb_index;
  cr->last_sb_index = cr->sb_index;
  cr->target_num_seg_blocks = 0;
  int candidate_block_count = 0;
  const bool is_partial_bru = cpi->sf.rt_sf.rtc_enable_bru && cm->bru.enabled &&
                              !cm->bru.frame_inactive_flag &&
                              cm->bru.active_mode_map != NULL;
  do {
    int sum_map = 0;
    uint64_t sb_sad = 0;
    uint64_t thresh_sad_low = 0;
    uint64_t thresh_sad = UINT64_MAX;
    // Get the mi_row/mi_col corresponding to superblock index i.
    int sb_row_index = (i / sb_cols);
    int sb_col_index = i - sb_row_index * sb_cols;
    int mi_row = sb_row_index * cm->mib_size;
    int mi_col = sb_col_index * cm->mib_size;
    assert(mi_row >= 0 && mi_row < mi_params->mi_rows);
    assert(mi_col >= 0 && mi_col < mi_params->mi_cols);
    bl_index = mi_row * mi_params->mi_cols + mi_col;
    // Loop through all MI blocks in superblock and update map.
    xmis = AVMMIN(mi_params->mi_cols - mi_col, cm->mib_size);
    ymis = AVMMIN(mi_params->mi_rows - mi_row, cm->mib_size);
    const int is_screen_content =
        (cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN);
    const int min_sc_frames = 0;
    const int min_kf_frames = 1;
    if (cr->use_block_sad_scene_det &&
        cpi->rc.frames_since_key > min_kf_frames &&
        cr->counter_encode_maxq_scene_change > min_sc_frames &&
        cpi->src_sad_blk_64x64 != NULL && cpi->unscaled_source != NULL &&
        cm->width == cpi->unscaled_source->y_crop_width &&
        cm->height == cpi->unscaled_source->y_crop_height) {
      const int num_64x64_cols = cm->width >> 6;
      const int num_64x64_rows = cm->height >> 6;
      if (num_64x64_cols * num_64x64_rows == cpi->src_sad_blk_alloc_size) {
        const int blk_step = mi_size_wide[cm->sb_size] >> 4;
        const int blk_row_start = sb_row_index * blk_step;
        const int blk_col_start = sb_col_index * blk_step;
        uint64_t sum_sad = 0;
        int num_blks = 0;
        for (int r = 0; r < blk_step && blk_row_start + r < num_64x64_rows;
             ++r) {
          for (int c = 0; c < blk_step && blk_col_start + c < num_64x64_cols;
               ++c) {
            sum_sad +=
                cpi->src_sad_blk_64x64[(blk_row_start + r) * num_64x64_cols +
                                       (blk_col_start + c)];
            num_blks++;
          }
        }
        if (num_blks > 0) {
          sb_sad = sum_sad / num_blks;
          const int bd_shift = cm->seq_params.bit_depth - 8;
          const uint64_t scale = (cm->width * cm->height < 640 * 360) ? 6 : 8;
          const uint64_t scale_low = 2;
          thresh_sad = (scale * 64 * 64) << bd_shift;
          thresh_sad_low =
              is_screen_content ? 0 : ((scale_low * 64 * 64) << bd_shift);
        }
      }
    }
    // cr_map only needed at 8x8 blocks.
    for (y = 0; y < ymis; y += 2) {
      for (x = 0; x < xmis; x += 2) {
        const int bl_index2 = bl_index + y * mi_params->mi_cols + x;
        // If the block is as a candidate for clean up then mark it
        // for possible boost/refresh (segment 1). The segment id may get
        // reset to 0 later if block gets coded anything other than low motion.
        // If the block_sad (sb_sad) is very low label it for refresh anyway.
        if (cr->map[bl_index2] == 0 || sb_sad < thresh_sad_low) {
          sum_map += 4;
        } else if (cr->map[bl_index2] < 0) {
          cr->map[bl_index2]++;
        }
      }
    }
    // Enforce constant segment over superblock.
    // If segment is at least half of superblock, set to 1.
    // Enforce that block sad (sb_sad) is not too high.
    if (sum_map >= (xmis * ymis) >> 1 && sb_sad < thresh_sad) {
      candidate_block_count += xmis * ymis;
      if (!is_partial_bru || (i < (int)cm->bru.total_units &&
                              cm->bru.active_mode_map[i] == BRU_ACTIVE_SB)) {
        for (y = 0; y < ymis; y++)
          for (x = 0; x < xmis; x++) {
            seg_map[bl_index + y * mi_params->mi_cols + x] =
                CR_SEGMENT_ID_BOOST1;
          }
        cr->target_num_seg_blocks += xmis * ymis;
      }
    }
    i++;
    if (i == sbs_in_frame) {
      i = 0;
    }
  } while (candidate_block_count < block_count && i != cr->sb_index);
  cr->sb_index = i;
  if (cr->target_num_seg_blocks == 0) {
    av2_disable_segmentation(&cm->seg);
  }
}

static int is_scene_change_detected(const AV2_COMP *const cpi) {
  if (cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN) {
    return cpi->rc.high_source_sad;
  }
  const uint64_t sad_thresh = 50000ULL
                              << (cpi->common.seq_params.bit_depth - 8);
  return cpi->rc.high_source_sad ||
         (cpi->oxcf.mode == REALTIME && cpi->rc.frame_source_sad > sad_thresh &&
          cpi->rc.frame_source_sad > 3 * cpi->rc.prev_avg_source_sad);
}

// Set cyclic refresh parameters.
void av2_cyclic_refresh_update_parameters(AV2_COMP *const cpi,
                                          const FRAME_TYPE frame_type) {
  // TODO(marpan): Parameters need to be tuned.
  const RATE_CONTROL *const rc = &cpi->rc;
  const AV2_COMMON *const cm = &cpi->common;
  CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  int num4x4bl = cm->mi_params.MBs << 4;
  int target_refresh = 0;
  double weight_segment_target = 0;
  double weight_segment = 0;
  const int bd_offset =
      MAXQ_FOR_GIVEN_BIT_DEPTH(cm->seq_params.bit_depth) - MAXQ_8_BITS;
  const int is_screen_content =
      (cpi->oxcf.tune_cfg.content == AVM_CONTENT_SCREEN);
  int qp_thresh = AVMMAX(63 + bd_offset, rc->best_quality + 4);
  if (is_screen_content)
    qp_thresh = AVMMAX(84 + bd_offset, rc->best_quality + 4);
  const int qp_max_thresh = (is_screen_content ? 211 : 240) + bd_offset;
  const int scene_change_detected = is_scene_change_detected(cpi);

  // Cases to reset the cyclic refresh adjustment parameters.
  if (frame_is_intra_only(cm) || scene_change_detected) {
    cr->percent_refresh_adjustment = 5;
    cr->rate_ratio_qdelta_adjustment = 0.25;
    cr->counter_encode_maxq_scene_change = 0;
  }

  // A scene change or key frame marks the start of a cyclic refresh cycle.
  const int frames_since_scene_change =
      !is_screen_content
          ? rc->frames_since_key
          : AVMMIN(rc->frames_since_key, cr->counter_encode_maxq_scene_change);

  const int bd_shift = cm->seq_params.bit_depth - 8;
  const bool high_motion_screen_off =
      is_screen_content && rc->frames_since_key > 30 &&
      (cr->avg_frame_low_motion < 25 ||
       (cr->avg_frame_low_motion < 35 && frames_since_scene_change > 3) ||
       (rc->frame_source_sad > ((uint64_t)(18 * 64 * 64) << bd_shift) &&
        cr->avg_frame_low_motion < 70));

  // Cases to turn off cyclic refresh:
  // 1) Frame is intra-only or lossless
  // 2) Preceding frames have low average qindex (< qp_thresh)
  // 3) Scene change is detected
  // 4) Preceding frames have high average qindex (> qp_max_thresh)
  // 5) Content with sustained motion (low zero-MV block percentage).
  if (frame_is_intra_only(cm) || is_lossless_requested(&cpi->oxcf.rc_cfg) ||
      scene_change_detected || rc->avg_frame_qindex[INTER_FRAME] < qp_thresh ||
      high_motion_screen_off ||
      (frames_since_scene_change > 20 &&
       rc->avg_frame_qindex[INTER_FRAME] > qp_max_thresh) ||
      (cr->avg_frame_low_motion < (is_screen_content ? 30 : 45) &&
       frames_since_scene_change > 40)) {
    cr->apply_cyclic_refresh = 0;
    return;
  }
  // Also turn off if actual_num_seg1_blocks & actual_num_seg2_blocks were both
  // 0 for several frames and low motion is small.
  if (cr->actual_num_seg1_blocks == 0 && cr->actual_num_seg2_blocks == 0 &&
      cr->avg_frame_low_motion < (is_screen_content ? 45 : 70) &&
      frames_since_scene_change > 40 && cr->percent_refresh_adjustment <= 0) {
    cr->apply_cyclic_refresh = 0;
    return;
  }

  cr->apply_cyclic_refresh = 1;
  cr->percent_refresh = 10 + cr->percent_refresh_adjustment;
  const bool is_le_720p_sc =
      is_screen_content && (cm->width * cm->height <= 1280 * 720);
  cr->max_qdelta_perc = is_le_720p_sc ? 40 : 60;
  cr->time_for_refresh = 0;
  cr->use_block_sad_scene_det =
      (cm->sb_size == BLOCK_64X64 || cm->sb_size == BLOCK_128X128 ||
       cm->sb_size == BLOCK_256X256)
          ? 1
          : 0;
  cr->motion_thresh = 32;
  cr->rate_boost_fac = 10;

  // Use larger delta-qp (increase rate_ratio_qdelta) for first few (~4)
  // periods of the refresh cycle after a key frame or scene change.
  // For screen content, after a scene change gradually reduce this boost
  // and suppress it further if either of the previous two frames overshot.
  if (cr->percent_refresh > 0) {
    if (!is_screen_content) {
      if (frames_since_scene_change < 4 * (100 / cr->percent_refresh)) {
        cr->rate_ratio_qdelta = 3.0 + cr->rate_ratio_qdelta_adjustment;
      } else {
        cr->rate_ratio_qdelta = 2.25 + cr->rate_ratio_qdelta_adjustment;
      }
    } else {
      // Screen content (is_screen_content is true).
      const double ratio_base = is_le_720p_sc ? 1.85 : 3.0;
      const double max_dist_factor = cpi->sf.rt_sf.rtc_use_lt_ref ? 1.25 : 0.75;
      const double distance_from_sc_factor =
          AVMMIN(max_dist_factor, (int)(frames_since_scene_change / 10) * 0.1);
      cr->rate_ratio_qdelta =
          AVMMAX(1.25, ratio_base + cr->rate_ratio_qdelta_adjustment -
                           distance_from_sc_factor);
      if (frames_since_scene_change < 10 &&
          (rc->rc_1_frame < 0 || rc->rc_2_frame < 0)) {
        cr->rate_ratio_qdelta = AVMMAX(1.25, cr->rate_ratio_qdelta - 0.25);
      }
    }
  } else {
    cr->rate_ratio_qdelta = 2.25 + cr->rate_ratio_qdelta_adjustment;
  }
  // Adjust some parameters for low resolutions.
  if (cm->width * cm->height <= 352 * 288) {
    if (rc->avg_frame_bandwidth < 3000) {
      cr->motion_thresh = 16;
      cr->rate_boost_fac = is_screen_content ? 13 : 10;
    } else {
      cr->max_qdelta_perc = 50;
      cr->rate_ratio_qdelta = AVMMAX(cr->rate_ratio_qdelta, 2.0);
    }
  }
  if (cpi->oxcf.rc_cfg.mode == AVM_VBR) {
    // To be adjusted for VBR mode, e.g., based on gf period and boost.
    // For now use smaller qp-delta (than CBR), no second boosted seg, and
    // turn-off (no refresh) on golden refresh (since it's already boosted).
    cr->percent_refresh = 10;
    cr->rate_ratio_qdelta = 1.5;
    cr->rate_boost_fac = 10;
    if (cpi->gf_group.update_type[cpi->gf_group.index] == GF_UPDATE) {
      cr->percent_refresh = 0;
      cr->rate_ratio_qdelta = 1.0;
    }
  }
  cr->percent_refresh = clamp(cr->percent_refresh, 0, 100);
  // Weight for segment prior to encoding: take the average of the target
  // number for the frame to be encoded and the actual from the previous frame.
  // Use the target if its less. To be used for setting the base qp for the
  // frame in av2_rc_regulate_q.
  target_refresh =
      cr->percent_refresh * cm->mi_params.mi_rows * cm->mi_params.mi_cols / 100;
  weight_segment_target = (double)(target_refresh) / num4x4bl;
  weight_segment = (double)((target_refresh + cr->actual_num_seg1_blocks +
                             cr->actual_num_seg2_blocks) >>
                            1) /
                   num4x4bl;
  if (weight_segment_target < 7 * weight_segment / 8)
    weight_segment = weight_segment_target;
  cr->weight_segment = weight_segment;
  (void)frame_type;
}

// Setup cyclic background refresh: set delta q and segmentation map.
void av2_cyclic_refresh_setup(AV2_COMP *const cpi) {
  AV2_COMMON *const cm = &cpi->common;
  const RATE_CONTROL *const rc = &cpi->rc;
  CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  struct segmentation *const seg = &cm->seg;
  const int scene_change_detected = is_scene_change_detected(cpi);
  int resolution_change =
      cm->prev_frame && (cm->width != cm->prev_frame->width ||
                         cm->height != cm->prev_frame->height);
  if (resolution_change) av2_cyclic_refresh_reset_resize(cpi);

  if (frame_is_intra_only(cm) || scene_change_detected) {
    cr->counter_encode_maxq_scene_change = 0;
  } else {
    cr->counter_encode_maxq_scene_change++;
  }

  // Don't apply refresh on key frame.
  if (!cr->apply_cyclic_refresh || frame_is_intra_only(cm)) {
    // Set segmentation map to 0 and disable.
    unsigned char *const seg_map = cpi->enc_seg.map;
    memset(seg_map, 0, cm->mi_params.mi_rows * cm->mi_params.mi_cols);
    av2_disable_segmentation(&cm->seg);
    if (frame_is_intra_only(cm) || scene_change_detected) {
      memset(cr->map, 0, cm->mi_params.mi_rows * cm->mi_params.mi_cols);
      cr->sb_index = 0;
      cr->last_sb_index = 0;
      cr->actual_num_seg1_blocks = 0;
      cr->actual_num_seg2_blocks = 0;
      cr->percent_refresh_adjustment = 5;
      cr->rate_ratio_qdelta_adjustment = 0.25;
    }
    return;
  } else {
    const double q = av2_convert_qindex_to_q(cm->quant_params.base_qindex,
                                             cm->seq_params.bit_depth);
    // Set rate threshold to some multiple (set to 2 for now) of the target
    // rate (target is given by sb64_target_rate and scaled by 256).
    cr->thresh_rate_sb = ((int64_t)(rc->sb64_target_rate) << 8) << 2;
    // Distortion threshold, quadratic in Q, scale factor to be adjusted.
    // In AV2, normalized q ranges from 0.625 to 960.0.
    cr->thresh_dist_sb = (int64_t)(q * q * 4.0);
    avm_clear_system_state();
    // For low-resoln or lower speeds, rate/dist thresholds need to be Tracked
    // differently.
    if (cpi->oxcf.speed <= 8 || (cm->width * cm->height < 640 * 360)) {
      cr->thresh_dist_sb = 0;
      cr->thresh_rate_sb = INT64_MAX;
    }

    // Set up segmentation.
    // Clear down the segment map.
    av2_enable_segmentation(&cm->seg);
    av2_clearall_segfeatures(seg);

    // Segment BASE "Q" feature is disabled so it defaults to the baseline Q.
    av2_disable_segfeature(seg, CR_SEGMENT_ID_BASE, SEG_LVL_ALT_Q);
    // Use segment BOOST1 for in-frame Q adjustment.
    av2_enable_segfeature(seg, CR_SEGMENT_ID_BOOST1, SEG_LVL_ALT_Q);
    // Use segment BOOST2 for more aggressive in-frame Q adjustment when active.
    if (cr->rate_boost_fac > 10) {
      av2_enable_segfeature(seg, CR_SEGMENT_ID_BOOST2, SEG_LVL_ALT_Q);
    }

    // Set the q delta for segment BOOST1.
    const CommonQuantParams *const quant_params = &cm->quant_params;
    int qindex_delta =
        compute_deltaq(cpi, quant_params->base_qindex, cr->rate_ratio_qdelta);
    cr->qindex_delta[1] = qindex_delta;

    // Compute rd-mult for segment BOOST1.
    const int qindex2 = clamp(
        quant_params->base_qindex + quant_params->y_dc_delta_q + qindex_delta,
        0, MAXQ_FOR_GIVEN_BIT_DEPTH(cm->seq_params.bit_depth));

    cr->rdmult = av2_compute_rd_mult(cpi, qindex2);

    av2_set_segdata(seg, CR_SEGMENT_ID_BOOST1, SEG_LVL_ALT_Q, qindex_delta);

    if (cr->rate_boost_fac > 10) {
      // Set a more aggressive (higher) q delta for segment BOOST2.
      qindex_delta = compute_deltaq(
          cpi, quant_params->base_qindex,
          AVMMIN(CR_MAX_RATE_TARGET_RATIO,
                 0.1 * cr->rate_boost_fac * cr->rate_ratio_qdelta));
      cr->qindex_delta[2] = qindex_delta;
      av2_set_segdata(seg, CR_SEGMENT_ID_BOOST2, SEG_LVL_ALT_Q, qindex_delta);
    } else {
      cr->qindex_delta[2] = 0;
    }

    // Update the segmentation and refresh map.
    cyclic_refresh_update_map(cpi);
  }
}

int av2_cyclic_refresh_get_rdmult(const CYCLIC_REFRESH *cr) {
  return cr->rdmult;
}

void av2_cyclic_refresh_reset_resize(AV2_COMP *const cpi) {
  const AV2_COMMON *const cm = &cpi->common;
  CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
  memset(cr->map, 0, cm->mi_params.mi_rows * cm->mi_params.mi_cols);
  cr->sb_index = 0;
  cr->last_sb_index = 0;
  cr->actual_num_seg1_blocks = 0;
  cr->actual_num_seg2_blocks = 0;
  cr->apply_cyclic_refresh = 0;
  cr->counter_encode_maxq_scene_change = 0;
  cr->percent_refresh_adjustment = 5;
  cr->rate_ratio_qdelta_adjustment = 0.25;
  avm_free(cpi->src_sad_blk_64x64);
  cpi->src_sad_blk_64x64 = NULL;
  cpi->src_sad_blk_alloc_size = 0;
}
