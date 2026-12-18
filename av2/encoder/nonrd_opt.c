/*
 * Copyright (c) 2026, Alliance for Open Media. All rights reserved
 *
 * This source code is subject to the terms of the BSD 3-Clause Clear License
 * and the Alliance for Open Media Patent License 1.0. If the BSD 3-Clause Clear
 * License was not distributed with this source code in the LICENSE file, you
 * can obtain it at aomedia.org/license/software-license/bsd-3-clause-clear/. If
 * the Alliance for Open Media Patent License 1.0 was not distributed with this
 * source code in the PATENTS file, you can obtain it at
 * aomedia.org/license/patent-license/.
 */

#include <assert.h>
#include <limits.h>

#include "config/av2_rtcd.h"
#include "config/avm_dsp_rtcd.h"

#include "av2/common/blockd.h"
#include "av2/common/convolve.h"
#include "av2/common/idct.h"
#include "av2/common/mvref_common.h"
#include "av2/common/reconinter.h"
#include "av2/common/scan.h"
#include "av2/common/txb_common.h"
#include "av2/encoder/av2_quantize.h"
#include "av2/encoder/encodemb.h"
#include "av2/encoder/encodemv.h"
#include "av2/encoder/model_rd.h"
#include "av2/encoder/nonrd_opt.h"
#include "av2/encoder/rdopt.h"
#include "av2/encoder/rdopt_utils.h"

void av2_populate_ref_mv_stack_nonrd(const AV2_COMMON *cm, MACROBLOCK *x,
                                     MB_MODE_INFO *mbmi,
                                     MV_REFERENCE_FRAME ref_frame) {
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO_EXT *const mbmi_ext = x->mbmi_ext;
  mbmi->mode = NEARMV;
  mbmi->skip_mode = 0;
  mbmi->use_intrabc[xd->tree_type == CHROMA_PART] = 0;
  mbmi->ref_frame[0] = ref_frame;
  mbmi->ref_frame[1] = NONE_FRAME;
  mbmi_ext->mode_context[ref_frame] = 0;
  mbmi_ext->ref_mv_count[ref_frame] = UINT8_MAX;

  av2_find_mv_refs(cm, xd, mbmi, ref_frame, mbmi_ext->ref_mv_count,
                   xd->ref_mv_stack, xd->weight, NULL, mbmi_ext->global_mvs,
                   NULL, 0, NULL);
  av2_find_mode_ctx(cm, xd, mbmi_ext->mode_context, ref_frame);
  av2_copy_usable_ref_mv_stack_and_weight(xd, mbmi_ext, ref_frame);
}

void av2_find_best_ref_mvs_from_stack(
    MACROBLOCK *x, const AV2_COMMON *cm, const AV2_COMP *cpi,
    MB_MODE_INFO *mbmi, MV_REFERENCE_FRAME ref_frame,
    int_mv frame_mv[MB_MODE_COUNT][INTER_REFS_PER_FRAME],
    struct buf_2d yv12_mb[SINGLE_REF_FRAMES][MAX_MB_PLANE], BLOCK_SIZE bsize,
    FULLPEL_MV *deferred_pred_sad_fmv) {
  assert(ref_frame >= 0 && ref_frame < INTER_REFS_PER_FRAME);
  const int num_planes = av2_num_planes(cm);
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO_EXT *const mbmi_ext = x->mbmi_ext;
  const YV12_BUFFER_CONFIG *scaled_ref_frame =
      av2_get_scaled_ref_frame(cpi, ref_frame);
  const struct scale_factors *const sf =
      get_ref_scale_factors_const(cm, ref_frame);
  const YV12_BUFFER_CONFIG *yv12 = get_ref_frame_yv12_buf(cm, ref_frame);
  assert(yv12 != NULL);

  if (scaled_ref_frame) {
    av2_setup_pred_block(xd, yv12_mb[ref_frame], scaled_ref_frame, NULL, NULL,
                         num_planes);
  } else {
    av2_setup_pred_block(xd, yv12_mb[ref_frame], yv12, sf, sf, num_planes);
  }

  av2_populate_ref_mv_stack_nonrd(cm, x, mbmi, ref_frame);

  const uint8_t ref_frame_type = av2_ref_frame_type(mbmi->ref_frame);
  const int ref_mv_count = mbmi_ext->ref_mv_count[ref_frame_type];

  frame_mv[GLOBALMV][ref_frame] = mbmi_ext->global_mvs[ref_frame];

  if (ref_mv_count > 0) {
    frame_mv[NEARMV][ref_frame] =
        mbmi_ext->ref_mv_stack[ref_frame_type][0].this_mv;
  } else {
    frame_mv[NEARMV][ref_frame] = frame_mv[GLOBALMV][ref_frame];
  }

  // Select the lowest-SAD starting MV for NEWMV across stack[0], stack[1],
  // global MV, and VBP superblock motion estimate (sb_me_mv), while computing
  // x->pred_mv_sad[ref_frame] and x->max_mv_context[ref_frame] in the same
  // deduplicated SAD pass to avoid duplicate av2_mv_pred() SAD scans.
  int_mv best_pred_mv = frame_mv[NEARMV][ref_frame];
  clamp_mv_for_nonrd(&best_pred_mv.as_mv, xd);
  bool pred_mv_stats_set = false;
  if (!is_tip_ref_frame(ref_frame) &&
      (!av2_is_scaled(sf) || scaled_ref_frame != NULL)) {
    const MV_REFERENCE_FRAME ref_frames[2] = { ref_frame, NONE_FRAME };
    const int_mv ref_mv0 =
        av2_get_ref_mv_from_stack(0, ref_frames, 0, mbmi_ext, mbmi);
    const int_mv ref_mv1 =
        av2_get_ref_mv_from_stack(0, ref_frames, 1, mbmi_ext, mbmi);
    int max_mv = AVMMAX(abs(ref_mv0.as_mv.row), abs(ref_mv0.as_mv.col)) >> 3;
    if (ref_mv0.as_int != ref_mv1.as_int) {
      max_mv = AVMMAX(
          max_mv, AVMMAX(abs(ref_mv1.as_mv.row), abs(ref_mv1.as_mv.col)) >> 3);
    }

    int_mv cand_mvs[4];
    bool cand_is_pred[4];
    int num_cands = 0;
    cand_mvs[num_cands] = best_pred_mv;
    cand_is_pred[num_cands++] = (best_pred_mv.as_int == ref_mv0.as_int);
    if (ref_mv_count > 1) {
      int_mv near1 = mbmi_ext->ref_mv_stack[ref_frame_type][1].this_mv;
      clamp_mv_for_nonrd(&near1.as_mv, xd);
      cand_mvs[num_cands] = near1;
      cand_is_pred[num_cands++] = (near1.as_int == ref_mv1.as_int);
    }
    int_mv gmv = frame_mv[GLOBALMV][ref_frame];
    clamp_mv_for_nonrd(&gmv.as_mv, xd);
    cand_mvs[num_cands] = gmv;
    cand_is_pred[num_cands++] =
        (ref_mv_count <= 1 && gmv.as_int == ref_mv1.as_int);
    if (cpi->sf.rt_sf.estimate_motion_for_var_based_partition &&
        x->sb_me_partition && ref_frame == x->vbp_ref_frame) {
      int_mv sb_mv = x->sb_me_mv;
      clamp_mv_for_nonrd(&sb_mv.as_mv, xd);
      cand_mvs[num_cands] = sb_mv;
      cand_is_pred[num_cands++] = false;
    }

    FULLPEL_MV tested_fmvs[4];
    int cand_indices[4];
    bool tested_is_pred[4];
    int num_tested = 0;
    bool pred0_in_tested = false;
    bool pred1_in_tested = (ref_mv0.as_int == ref_mv1.as_int);
    for (int i = 0; i < num_cands; ++i) {
      const FULLPEL_MV fmv = get_fullmv_from_mv(&cand_mvs[i].as_mv);
      if (!av2_is_fullmv_in_range(&x->mv_limits, fmv,
                                  cm->features.fr_mv_precision)) {
        continue;
      }
      if (cand_is_pred[i]) {
        if (i == 0) pred0_in_tested = true;
        if (i == 1) pred1_in_tested = true;
      }
      bool dup = false;
      for (int j = 0; j < num_tested; ++j) {
        if (tested_fmvs[j].row == fmv.row && tested_fmvs[j].col == fmv.col) {
          tested_is_pred[j] = tested_is_pred[j] || cand_is_pred[i];
          dup = true;
          break;
        }
      }
      if (dup) continue;
      tested_fmvs[num_tested] = fmv;
      cand_indices[num_tested] = i;
      tested_is_pred[num_tested] = cand_is_pred[i];
      ++num_tested;
    }
    const uint16_t *const src_y_ptr = x->plane[0].src.buf;
    const int src_y_stride = x->plane[0].src.stride;
    const uint16_t *const ref_y_buf = yv12_mb[ref_frame][0].buf;
    const int ref_y_stride = yv12_mb[ref_frame][0].stride;
    if (num_tested == 1) {
      best_pred_mv = cand_mvs[cand_indices[0]];
      if (pred0_in_tested && pred1_in_tested) {
        const int ref_frame_idx = COMPACT_INDEX0_NRS(ref_frame);
        x->max_mv_context[ref_frame_idx] = max_mv;
        if (deferred_pred_sad_fmv != NULL && scaled_ref_frame == NULL) {
          *deferred_pred_sad_fmv = tested_fmvs[0];
          x->pred_mv_sad[ref_frame_idx] = -1;
        } else {
          const FULLPEL_MV fmv = tested_fmvs[0];
          const uint16_t *const ref_y_ptr =
              &ref_y_buf[ref_y_stride * fmv.row + fmv.col];
          x->pred_mv_sad[ref_frame_idx] = (int)cpi->fn_ptr[bsize].sdf(
              src_y_ptr, src_y_stride, ref_y_ptr, ref_y_stride);
        }
        pred_mv_stats_set = true;
      }
    } else if (num_tested > 1) {
      unsigned int best_sad = UINT_MAX;
      int best_pred_sad = INT_MAX;
      for (int j = 0; j < num_tested; ++j) {
        const FULLPEL_MV fmv = tested_fmvs[j];
        const uint16_t *const ref_y_ptr =
            &ref_y_buf[ref_y_stride * fmv.row + fmv.col];
        const unsigned int this_sad = cpi->fn_ptr[bsize].sdf(
            src_y_ptr, src_y_stride, ref_y_ptr, ref_y_stride);
        if (this_sad < best_sad) {
          best_sad = this_sad;
          best_pred_mv = cand_mvs[cand_indices[j]];
        }
        if (tested_is_pred[j] && (int)this_sad < best_pred_sad) {
          best_pred_sad = (int)this_sad;
        }
      }
      if (pred0_in_tested && pred1_in_tested) {
        const int ref_frame_idx = COMPACT_INDEX0_NRS(ref_frame);
        x->max_mv_context[ref_frame_idx] = max_mv;
        x->pred_mv_sad[ref_frame_idx] = best_pred_sad;
        pred_mv_stats_set = true;
      }
    }
  }
  if (!pred_mv_stats_set) {
    av2_mv_pred(cpi, x, yv12_mb[ref_frame][0].buf, yv12_mb[ref_frame][0].stride,
                ref_frame, bsize);
  }
  frame_mv[NEWMV][ref_frame] = best_pred_mv;

  if (scaled_ref_frame) {
    av2_setup_pred_block(xd, yv12_mb[ref_frame], yv12, sf, sf, num_planes);
  }
}

// Returns true when the fused AVX2 YRD quantization kernels are active at
// runtime; otherwise callers keep the separate av2_highbd_quantize_fp +
// av2_highbd_block_error + avm_satd path so SSE4.1 and NEON targets retain
// full SIMD acceleration.
static INLINE bool use_fused_yrd_simd(void) {
#if HAVE_AVX2
#if !defined(av2_highbd_quantize_fp_yrd)
  return av2_highbd_quantize_fp_yrd != av2_highbd_quantize_fp_yrd_c;
#else
  return true;
#endif
#else
  return false;
#endif
}

static void block_yrd_tu_unfused(const struct macroblock_plane *p,
                                 const tran_low_t *coeff_buf, int pix_num,
                                 const SCAN_ORDER *scan_order, int log_scale,
                                 int bd, bool use_8x8_parseval,
                                 bool use_known_sse_skip, uint16_t *eob_ptr,
                                 int *satd_ptr, int64_t *dist_ptr,
                                 int64_t *sse_ptr) {
  DECLARE_ALIGNED(32, tran_low_t, qcoeff_buf[32 * 32]);
  DECLARE_ALIGNED(32, tran_low_t, dqcoeff_buf[32 * 32]);
  uint16_t eob = 0;
  av2_highbd_quantize_fp(0, coeff_buf, pix_num, p->zbin_QTX, p->round_fp_QTX,
                         p->quant_fp_QTX, p->quant_shift_QTX, qcoeff_buf,
                         dqcoeff_buf, p->dequant_QTX, &eob, scan_order->scan,
                         scan_order->iscan, log_scale);
  *eob_ptr = eob;
  *satd_ptr = 0;
  *dist_ptr = 0;
  *sse_ptr = 0;
  if (use_8x8_parseval) {
    if (eob > 0) {
      const int16_t *const scan = scan_order->scan;
      int64_t diff_sq_delta = 0;
      int sub_satd = 0;
      for (int k = 0; k < eob; ++k) {
        const int pos = scan[k];
        const int64_t dq = dqcoeff_buf[pos];
        if (dq) {
          diff_sq_delta += dq * (dq - 2 * (int64_t)coeff_buf[pos]);
          sub_satd += abs(qcoeff_buf[pos]);
        }
      }
      *dist_ptr = diff_sq_delta;
      *satd_ptr = sub_satd;
    }
    return;
  }
  if (eob == 0 && use_known_sse_skip) return;
  int64_t this_sse = 0;
  *dist_ptr =
      av2_highbd_block_error(coeff_buf, dqcoeff_buf, pix_num, &this_sse, bd);
  *sse_ptr = this_sse;
  if (eob == 1) {
    *satd_ptr = abs(qcoeff_buf[0]);
  } else if (eob > 1 && eob <= 16) {
    const int16_t *const scan = scan_order->scan;
    int sub_satd = 0;
    for (int k = 0; k < eob; ++k) {
      sub_satd += abs(qcoeff_buf[scan[k]]);
    }
    *satd_ptr = sub_satd;
  } else if (eob > 16) {
    *satd_ptr = avm_satd(qcoeff_buf, pix_num);
  }
}

// Fast Hadamard transform + quantization RD estimation for a single 8x8,
// 16x16, or 32x32 transform sub-block when primary_tx_type == DCT_DCT, or
// pixel-domain deadzone quantization when primary_tx_type == IDTX.
void av2_block_yrd_nonrd(const AV2_COMP *cpi, MACROBLOCK *x, RD_STATS *rd_stats,
                         int *skippable, BLOCK_SIZE bsize, TX_SIZE tx_size,
                         PRIMARY_TX_TYPE primary_tx_type, int base_rate,
                         int64_t rd_thresh, int64_t known_sse,
                         bool reuse_src_diff) {
  MACROBLOCKD *const xd = &x->e_mbd;
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  struct macroblock_plane *const p = &x->plane[AVM_PLANE_Y];
  struct macroblockd_plane *const pd = &xd->plane[AVM_PLANE_Y];
  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  const int b_width_mi = mi_size_wide[bsize];
  const int b_height_mi = mi_size_high[bsize];
  const int num_4x4_blk = b_width_mi * b_height_mi;

  av2_init_rd_stats(rd_stats);
  *skippable = 0;

  if (xd->lossless[mbmi->segment_id]) {
    const int64_t raw_sse = av2_exact_plane_sse_nonrd(x, AVM_PLANE_Y, bsize);
    if (raw_sse == 0) {
      rd_stats->rate = 0;
      rd_stats->dist = 0;
      rd_stats->sse = 0;
      rd_stats->skip_txfm = 1;
    } else {
      const int64_t sse_8bit =
          AVMMAX((int64_t)1, ROUND_POWER_OF_TWO(raw_sse, 2 * (xd->bd - 8)));
      int rate = 0;
      int64_t dist_unused = 0;
      model_rd_from_sse(cpi, x, bsize, AVM_PLANE_Y, sse_8bit, bw * bh, &rate,
                        &dist_unused);
      const int min_lossless_rate =
          get_msb((unsigned int)AVMMIN(raw_sse, (int64_t)INT_MAX) + 1)
          << AV2_PROB_COST_SHIFT;
      rd_stats->rate = AVMMAX(rate, min_lossless_rate);
      rd_stats->dist = 0;
      rd_stats->sse = sse_8bit << 4;
      rd_stats->skip_txfm = 0;
    }
    rd_stats->rdcost = RDCOST(x->rdmult, rd_stats->rate, rd_stats->dist);
    *skippable = rd_stats->skip_txfm;
    if (primary_tx_type == IDTX) {
      for (int i = 0; i < num_4x4_blk; ++i) {
        set_blk_skip(x->txfm_search_info.blk_skip[AVM_PLANE_Y], i,
                     rd_stats->skip_txfm);
      }
    }
    return;
  }

  // Fall back to model RD for 4x4/rectangular/64x64 transform sizes, or when
  // the block dimensions are not non-zero multiples of the transform size.
  const bool is_hadamard_tx =
      (tx_size == TX_8X8 || tx_size == TX_16X16 || tx_size == TX_32X32);
  const int max_tx_w = is_hadamard_tx ? tx_size_wide[tx_size] : 0;
  const int max_tx_h = is_hadamard_tx ? tx_size_high[tx_size] : 0;
  const bool use_hadamard = is_hadamard_tx && bw >= max_tx_w &&
                            bh >= max_tx_h && (bw & (max_tx_w - 1)) == 0 &&
                            (bh & (max_tx_h - 1)) == 0;

  if (!use_hadamard) {
    int64_t sse;
    if (known_sse >= 0) {
      sse = known_sse;
    } else {
      unsigned int sse_u = 0;
      cpi->fn_ptr[bsize].vf(p->src.buf, p->src.stride, pd->dst.buf,
                            pd->dst.stride, &sse_u);
      sse = (int64_t)sse_u;
    }
    int rate = 0;
    int64_t dist = 0;
    model_rd_from_sse(cpi, x, bsize, AVM_PLANE_Y, sse, bw * bh, &rate, &dist);
    rd_stats->rate = rate;
    rd_stats->dist = dist;
    rd_stats->sse = sse << 4;
    rd_stats->rdcost = RDCOST(x->rdmult, rate, dist);
    rd_stats->skip_txfm = (rate == 0);
    *skippable = rd_stats->skip_txfm;
    if (primary_tx_type == IDTX) {
      for (int i = 0; i < num_4x4_blk; ++i) {
        set_blk_skip(x->txfm_search_info.blk_skip[AVM_PLANE_Y], i,
                     rd_stats->skip_txfm);
      }
    }
    return;
  }

  int16_t *const src_diff = p->src_diff;
  if (!reuse_src_diff) {
    avm_highbd_subtract_block(bh, bw, src_diff, bw, p->src.buf, p->src.stride,
                              pd->dst.buf, pd->dst.stride, xd->bd);
  }

  const int step_w = max_tx_w;
  const int step_h = max_tx_h;
  const int step_w_mi = step_w >> MI_SIZE_LOG2;
  const int step_h_mi = step_h >> MI_SIZE_LOG2;
  const int log_scale = av2_get_tx_scale(tx_size);
  const int pix_num = max_tx_w * max_tx_h;
  const SCAN_ORDER *const scan_order = &av2_default_scan_orders[tx_size];
  const int tx_shift = 2 * (MAX_TX_SCALE - log_scale);
  const bool single_tu = (bw == step_w && bh == step_h);
  // Hadamard 8x8 satisfies sum(c^2) == 64 * pixel_sse exactly (no right shifts
  // in hadamard_8x8). When per-TU early exit cannot trigger (either single TU
  // or the full block's skip RD is below rd_thresh), compute only the
  // distortion delta and SATD (skipping per-TU SSE accumulation).
  const bool use_8x8_parseval =
      (tx_size == TX_8X8 && primary_tx_type == DCT_DCT && xd->bd == 8 &&
       known_sse >= 0 &&
       (single_tu || rd_thresh == INT64_MAX ||
        RDCOST(x->rdmult, base_rate, known_sse << 4) < rd_thresh));
  const bool use_fused = use_fused_yrd_simd();
  const bool use_fused_8bit_hadamard =
      (use_fused && primary_tx_type == DCT_DCT && xd->bd == 8);
  const bool use_known_sse_skip = (single_tu && xd->bd == 8 && known_sse >= 0);
  // Camera content with DCT + trellis coding has lower bits-per-SATD than the
  // Hadamard 4x estimate; keep 4x for screen content.
  const int64_t satd_rate_mult =
      (cpi->oxcf.tune_cfg.content != AVM_CONTENT_SCREEN &&
       !cpi->common.features.allow_screen_content_tools)
          ? 3
          : 4;

  DECLARE_ALIGNED(32, tran_low_t, coeff_buf[32 * 32]);

  int64_t total_dist = 0;
  int64_t total_dist_delta = 0;
  int64_t total_sse = 0;
  int total_satd = 0;
  int eob_cost = 0;
  int all_skip = 1;

  for (int r = 0; r < bh; r += step_h) {
    const int blk_r = r >> MI_SIZE_LOG2;
    for (int c = 0; c < bw; c += step_w) {
      const int blk_c = c >> MI_SIZE_LOG2;
      const int16_t *const block_diff = src_diff + r * bw + c;
      uint16_t eob = 0;
      int sub_satd = 0;
      int64_t this_sse = 0;
      int64_t this_dist = 0;

      if (use_fused_8bit_hadamard && tx_size == TX_8X8) {
        av2_highbd_hadamard_8x8_quantize_fp_yrd(
            block_diff, bw, p->round_fp_QTX, p->quant_fp_QTX, p->dequant_QTX,
            scan_order->iscan, !use_8x8_parseval, &eob, &sub_satd, &this_dist,
            &this_sse);
      } else if (use_fused_8bit_hadamard && tx_size == TX_16X16) {
        av2_highbd_hadamard_16x16_quantize_fp_yrd(
            block_diff, bw, p->round_fp_QTX, p->quant_fp_QTX, p->dequant_QTX,
            scan_order->iscan, &eob, &sub_satd, &this_dist, &this_sse);
      } else {
        if (primary_tx_type == IDTX) {
          const int idtx_scale = 1 << (3 - log_scale);
          for (int idx_r = 0; idx_r < step_h; ++idx_r) {
            for (int idx_c = 0; idx_c < step_w; ++idx_c) {
              coeff_buf[idx_r * step_w + idx_c] =
                  (tran_low_t)block_diff[idx_r * bw + idx_c] * idtx_scale;
            }
          }
        } else if (tx_size == TX_8X8) {
          avm_highbd_hadamard_8x8(block_diff, bw, coeff_buf);
        } else if (tx_size == TX_16X16) {
          avm_highbd_hadamard_16x16(block_diff, bw, coeff_buf);
        } else {
          assert(tx_size == TX_32X32);
          avm_highbd_hadamard_32x32(block_diff, bw, coeff_buf);
        }

        if (use_fused) {
          av2_highbd_quantize_fp_yrd(coeff_buf, pix_num, p->round_fp_QTX,
                                     p->quant_fp_QTX, p->dequant_QTX,
                                     scan_order->iscan, log_scale, xd->bd, &eob,
                                     &sub_satd, &this_dist, &this_sse);
        } else {
          block_yrd_tu_unfused(p, coeff_buf, pix_num, scan_order, log_scale,
                               xd->bd, use_8x8_parseval, use_known_sse_skip,
                               &eob, &sub_satd, &this_dist, &this_sse);
        }
      }

      eob_cost += get_msb(eob + 1);
      int sub_skip = 1;
      if (use_8x8_parseval) {
        if (eob > 0) {
          total_dist_delta +=
              (this_dist >= 0) ? (this_dist >> 2) : -((3 - this_dist) >> 2);
          total_satd += sub_satd;
          all_skip = 0;
          sub_skip = 0;
        }
      } else if (eob == 0 && use_known_sse_skip) {
        total_dist = known_sse << 4;
        total_sse = known_sse << 4;
      } else {
        if (eob == 0) {
          this_dist = this_sse;
        } else {
          total_satd += sub_satd;
          all_skip = 0;
          sub_skip = 0;
        }
        if (tx_shift > 0) {
          this_dist >>= tx_shift;
          this_sse >>= tx_shift;
        }
        total_dist += this_dist;
        total_sse += this_sse;
      }

      if (primary_tx_type == IDTX) {
        for (int dr = 0; dr < step_h_mi; ++dr) {
          for (int dc = 0; dc < step_w_mi; ++dc) {
            set_blk_skip(x->txfm_search_info.blk_skip[AVM_PLANE_Y],
                         (blk_r + dr) * b_width_mi + (blk_c + dc), sub_skip);
          }
        }
      }

      // Exact monotonic lower-bound early exit across multi-TU blocks.
      if (!single_tu && !use_8x8_parseval && rd_thresh < INT64_MAX &&
          (r + step_h < bh || c + step_w < bw)) {
        const int64_t min_skip_rd = RDCOST(x->rdmult, base_rate, total_sse);
        if (min_skip_rd >= rd_thresh) {
          if (all_skip) {
            rd_stats->rdcost = INT64_MAX;
            return;
          }
          const int64_t partial_rate64 =
              (((int64_t)total_satd * satd_rate_mult) << AV2_PROB_COST_SHIFT) +
              ((int64_t)eob_cost << AV2_PROB_COST_SHIFT);
          const int partial_rate =
              (int)AVMMIN(partial_rate64, (int64_t)INT_MAX >> 2);
          if (RDCOST(x->rdmult, base_rate + partial_rate, total_dist) >=
              rd_thresh) {
            rd_stats->rdcost = INT64_MAX;
            return;
          }
        }
      }
    }
  }

  if (use_8x8_parseval) {
    total_sse = known_sse << 4;
    total_dist = AVMMAX((int64_t)0, total_sse + total_dist_delta);
  }
  rd_stats->sse = total_sse;
  if (all_skip) {
    rd_stats->dist = total_sse;
    rd_stats->rate = 0;
    rd_stats->skip_txfm = 1;
    *skippable = 1;
  } else {
    const int64_t block_rate =
        (((int64_t)total_satd * satd_rate_mult) << AV2_PROB_COST_SHIFT) +
        ((int64_t)eob_cost << AV2_PROB_COST_SHIFT);
    const int coeff_rate = (int)AVMMIN(block_rate, (int64_t)INT_MAX >> 2);
    // On camera frames, keep 3x SATD for ranking coded candidates, but use a
    // stricter 3.5x skip check so marginal blocks stay skipped instead of
    // activating trellis and CDEF across large regions.
    int skip_rate = coeff_rate;
    if (satd_rate_mult < 4) {
      const int64_t skip_satd = ((int64_t)total_satd * 7) >> 1;
      const int64_t skip_block_rate = (skip_satd + eob_cost)
                                      << AV2_PROB_COST_SHIFT;
      skip_rate = (int)AVMMIN(skip_block_rate, (int64_t)INT_MAX >> 2);
    }
    if (RDCOST(x->rdmult, skip_rate, total_dist) >=
        RDCOST(x->rdmult, 0, total_sse)) {
      rd_stats->dist = total_sse;
      rd_stats->rate = 0;
      rd_stats->skip_txfm = 1;
      *skippable = 1;
    } else {
      rd_stats->dist = total_dist;
      rd_stats->rate = coeff_rate;
      rd_stats->skip_txfm = 0;
      *skippable = 0;
    }
  }
  if (*skippable && primary_tx_type == IDTX) {
    for (int i = 0; i < num_4x4_blk; ++i) {
      set_blk_skip(x->txfm_search_info.blk_skip[AVM_PLANE_Y], i, 1);
    }
  }
  rd_stats->rdcost = RDCOST(x->rdmult, rd_stats->rate, rd_stats->dist);
}

bool av2_build_direct_comp_pred_nonrd(const AV2_COMMON *cm,
                                      const MACROBLOCKD *xd, int plane) {
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  if (!has_second_ref(mbmi) || mbmi->mode == GLOBAL_GLOBALMV ||
      mbmi->motion_mode != SIMPLE_TRANSLATION || mbmi->use_intrabc[0] ||
      mbmi->interinter_comp.type != COMPOUND_AVERAGE ||
      mbmi->cwp_idx != CWP_EQUAL || mbmi->refinemv_flag || mbmi->bawp_flag[0] ||
      mbmi->bawp_flag[1] || cm->features.opfl_refine_type != REFINE_NONE ||
      cm->features.enable_imp_msk_bld || mbmi->ref_frame[0] < 0 ||
      mbmi->ref_frame[1] < 0 || is_tip_ref_frame(mbmi->ref_frame[0]) ||
      is_tip_ref_frame(mbmi->ref_frame[1]) || plane < 0 ||
      plane >= MAX_MB_PLANE || av2_is_scaled(xd->block_ref_scale_factors[0]) ||
      av2_is_scaled(xd->block_ref_scale_factors[1])) {
    return false;
  }
  const struct macroblockd_plane *const pd = &xd->plane[plane];
  const int width = pd->width;
  const int height = pd->height;
  if (width < 8 || height < 8 || (width & 7) != 0) {
    return false;
  }
  if (plane > 0 &&
      (!xd->is_chroma_ref || mbmi->chroma_ref_info.offset_started ||
       mbmi->sb_type[PLANE_TYPE_UV] != mbmi->chroma_ref_info.bsize_base ||
       mbmi->chroma_ref_info.mi_row_chroma_base != xd->mi_row ||
       mbmi->chroma_ref_info.mi_col_chroma_base != xd->mi_col)) {
    return false;
  }
  const int m0c = mbmi->mv[0].as_mv.col;
  const int m0r = mbmi->mv[0].as_mv.row;
  const int m1c = mbmi->mv[1].as_mv.col;
  const int m1r = mbmi->mv[1].as_mv.row;
  // Require 1/8-pel components in [-65536, 65535] so convert_mv_to_1_16th_pel()
  // does not saturate and shifting by (1 - subsampling) matches
  // clamp_mv_to_umv_border_sb(..., use_optflow_refinement=1) exactly.
  const uint32_t mv_oob = ((uint32_t)(m0c + 65536) | (uint32_t)(m0r + 65536) |
                           (uint32_t)(m1c + 65536) | (uint32_t)(m1r + 65536)) >>
                          17;
  if (mv_oob != 0) {
    return false;
  }
  const int sx_shift = 1 - pd->subsampling_x;
  const int sy_shift = 1 - pd->subsampling_y;
  const int spel_left = (AVM_INTERP_EXTEND + width) << SUBPEL_BITS;
  const int spel_top = (AVM_INTERP_EXTEND + height) << SUBPEL_BITS;
  const int min_c = xd->mb_to_left_edge * (1 << sx_shift) - spel_left;
  const int max_c =
      xd->mb_to_right_edge * (1 << sx_shift) + spel_left - SUBPEL_SHIFTS;
  const int min_r = xd->mb_to_top_edge * (1 << sy_shift) - spel_top;
  const int max_r =
      xd->mb_to_bottom_edge * (1 << sy_shift) + spel_top - SUBPEL_SHIFTS;
  const int c0 = clamp(m0c * (1 << sx_shift), min_c, max_c);
  const int r0 = clamp(m0r * (1 << sy_shift), min_r, max_r);
  const int c1 = clamp(m1c * (1 << sx_shift), min_c, max_c);
  const int r1 = clamp(m1r * (1 << sy_shift), min_r, max_r);
  const int s0 = pd->pre[0].stride;
  const int s1 = pd->pre[1].stride;
  const uint16_t *const src0 =
      pd->pre[0].buf + (r0 >> SUBPEL_BITS) * s0 + (c0 >> SUBPEL_BITS);
  const uint16_t *const src1 =
      pd->pre[1].buf + (r1 >> SUBPEL_BITS) * s1 + (c1 >> SUBPEL_BITS);
  uint16_t *const dst_buf = pd->dst.buf;
  const int dst_stride = pd->dst.stride;
  if (((c0 | r0 | c1 | r1) & SUBPEL_MASK) == 0) {
    uint16_t *d = dst_buf;
    const uint16_t *p0 = src0;
    const uint16_t *p1 = src1;
    for (int r = 0; r < height; ++r) {
      for (int c = 0; c < width; ++c) {
        d[c] = (uint16_t)(((uint32_t)p0[c] + p1[c] + 1) >> 1);
      }
      p0 += s0;
      p1 += s1;
      d += dst_stride;
    }
    return true;
  }
  if (xd->tmp_conv_dst == NULL || width > MAX_SB_SIZE || height > MAX_SB_SIZE) {
    return false;
  }
  const int sub_x[2] = { c0 & SUBPEL_MASK, c1 & SUBPEL_MASK };
  const int sub_y[2] = { r0 & SUBPEL_MASK, r1 & SUBPEL_MASK };
  const InterpFilterParams *const fx =
      (sub_x[0] != 0 || sub_x[1] != 0)
          ? av2_get_interp_filter_params_with_block_size(mbmi->interp_fltr,
                                                         width)
          : NULL;
  const InterpFilterParams *const fy =
      (sub_y[0] != 0 || sub_y[1] != 0)
          ? av2_get_interp_filter_params_with_block_size(mbmi->interp_fltr,
                                                         height)
          : NULL;
  const uint16_t *const ref_ptrs[2] = { src0, src1 };
  for (int r = 0; r < 2; ++r) {
    ConvolveParams cp = get_conv_params_no_round(r, plane, xd->tmp_conv_dst,
                                                 MAX_SB_SIZE, 1, xd->bd);
    const int s = pd->pre[r].stride;
    if (sub_x[r] == 0 && sub_y[r] == 0) {
      av2_highbd_cwp_convolve_2d_copy(ref_ptrs[r], s, dst_buf, dst_stride,
                                      width, height, &cp, xd->bd);
    } else if (sub_y[r] == 0) {
      av2_highbd_cwp_convolve_x(ref_ptrs[r], s, dst_buf, dst_stride, width,
                                height, fx, sub_x[r], &cp, xd->bd);
    } else if (sub_x[r] == 0) {
      av2_highbd_cwp_convolve_y(ref_ptrs[r], s, dst_buf, dst_stride, width,
                                height, fy, sub_y[r], &cp, xd->bd);
    } else {
      av2_highbd_cwp_convolve_2d(ref_ptrs[r], s, dst_buf, dst_stride, width,
                                 height, fx, fy, sub_x[r], sub_y[r], &cp,
                                 xd->bd);
    }
  }
  return true;
}

void av2_block_yrd(const AV2_COMP *cpi, MACROBLOCK *x, RD_STATS *rd_stats,
                   int *skippable, BLOCK_SIZE bsize, TX_SIZE tx_size,
                   PRIMARY_TX_TYPE primary_tx_type) {
  av2_block_yrd_nonrd(cpi, x, rd_stats, skippable, bsize, tx_size,
                      primary_tx_type, /*base_rate=*/0, /*rd_thresh=*/INT64_MAX,
                      /*known_sse=*/-1, /*reuse_src_diff=*/false);
}
