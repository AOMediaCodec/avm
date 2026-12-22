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

#include <stdint.h>
#include <float.h>

#include "config/avm_config.h"
#include "config/avm_dsp_rtcd.h"
#include "config/avm_scale_rtcd.h"

#include "avm/avm_codec.h"
#include "avm_ports/system_state.h"

#include "av2/common/av2_common_int.h"
#include "av2/common/enums.h"
#include "av2/common/idct.h"
#include "av2/common/reconintra.h"

#include "av2/encoder/encoder.h"
#include "av2/encoder/ethread.h"
#include "av2/encoder/encode_strategy.h"
#include "av2/encoder/hybrid_fwd_txfm.h"
#include "av2/encoder/rd.h"
#include "av2/encoder/rdopt.h"
#include "av2/encoder/reconinter_enc.h"
#include "av2/encoder/tpl_model.h"

static AVM_INLINE void get_quantize_error(const MACROBLOCK *x, int plane,
                                          const tran_low_t *coeff,
                                          tran_low_t *qcoeff,
                                          tran_low_t *dqcoeff, TX_SIZE tx_size,
                                          uint16_t *eob, int64_t *recon_error,
                                          int64_t *sse) {
  const struct macroblock_plane *const p = &x->plane[plane];
  const MACROBLOCKD *xd = &x->e_mbd;
  const SCAN_ORDER *const scan_order = &av2_default_scan_orders[tx_size];
  const int pix_num = tx_size_2d[tx_size];
  const int shift = tx_size == TX_32X32 ? 0 : 2;

  QUANT_PARAM quant_param;
  av2_setup_quant(tx_size, 0, AV2_XFORM_QUANT_FP, 0, &quant_param);
  av2_highbd_quantize_fp_facade(0, coeff, pix_num, p, qcoeff, dqcoeff, eob,
                                scan_order, &quant_param);
  *recon_error =
      av2_highbd_block_error(coeff, dqcoeff, pix_num, sse, xd->bd) >> shift;

  *recon_error = AVMMAX(*recon_error, 1);

  *sse = (*sse) >> shift;
  *sse = AVMMAX(*sse, 1);
}

static AVM_INLINE void set_tpl_stats_block_size(uint8_t *block_mis_log2,
                                                uint8_t *tpl_bsize_1d) {
  // tpl stats bsize: 2 means 16x16
  *block_mis_log2 = 2;
  // Block size used in tpl motion estimation
  *tpl_bsize_1d = 16;
  // MIN_TPL_BSIZE_1D = 16;
  assert(*tpl_bsize_1d >= 16);
}

void setup_tpl_buffers(AV2_COMMON *const cm, TplParams *const tpl_data,
                       int enable_tpl_model, int lag_in_frames) {
  CommonModeInfoParams *const mi_params = &cm->mi_params;
  set_tpl_stats_block_size(&tpl_data->tpl_stats_block_mis_log2,
                           &tpl_data->tpl_bsize_1d);
  const uint8_t block_mis_log2 = tpl_data->tpl_stats_block_mis_log2;
  tpl_data->border_in_pixels =
      ALIGN_POWER_OF_TWO(tpl_data->tpl_bsize_1d + 2 * AVM_INTERP_EXTEND, 5);

  for (int frame = 0; frame < MAX_LENGTH_TPL_FRAME_STATS; ++frame) {
    const int mi_cols =
        ALIGN_POWER_OF_TWO(mi_params->mi_cols, MAX_MIB_SIZE_LOG2);
    const int mi_rows =
        ALIGN_POWER_OF_TWO(mi_params->mi_rows, MAX_MIB_SIZE_LOG2);

    tpl_data->tpl_stats_buffer[frame].is_valid = 0;
    tpl_data->tpl_stats_buffer[frame].width = mi_cols >> block_mis_log2;
    tpl_data->tpl_stats_buffer[frame].height = mi_rows >> block_mis_log2;
    tpl_data->tpl_stats_buffer[frame].stride =
        tpl_data->tpl_stats_buffer[frame].width;
    tpl_data->tpl_stats_buffer[frame].mi_rows = mi_params->mi_rows;
    tpl_data->tpl_stats_buffer[frame].mi_cols = mi_params->mi_cols;
  }
  tpl_data->tpl_frame = &tpl_data->tpl_stats_buffer[REF_FRAMES + 1];

  // The TPL module is not invoked for the following cases
  // 1. enable_tpl_model is equal to 0.
  // 2. lag_in_frames is less than or equal to 1.
  // Hence, dynamic memory allocations of TPL buffers are avoided for the above
  // mentioned cases.
  if (!enable_tpl_model || lag_in_frames <= 1) return;

  for (int frame = 0; frame < MAX_LAG_BUFFERS; ++frame) {
    CHECK_MEM_ERROR(
        cm, tpl_data->tpl_stats_pool[frame],
        avm_calloc(tpl_data->tpl_stats_buffer[frame].width *
                       tpl_data->tpl_stats_buffer[frame].height,
                   sizeof(*tpl_data->tpl_stats_buffer[frame].tpl_stats_ptr)));
    if (avm_alloc_frame_buffer(
            &tpl_data->tpl_rec_pool[frame], cm->width, cm->height,
            cm->seq_params.subsampling_x, cm->seq_params.subsampling_y,
            tpl_data->border_in_pixels, cm->features.byte_alignment, false))
      avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                         "Failed to allocate frame buffer");
  }
}

static AVM_INLINE void tpl_fwd_txfm(const int16_t *src_diff, int bw,
                                    tran_low_t *coeff, TX_SIZE tx_size,
                                    int bit_depth) {
  TxfmParam txfm_param;
  txfm_param.primary_tx_type = DCT_DCT;
  txfm_param.sec_tx_type = 0;
  txfm_param.tx_size = tx_size;
  txfm_param.lossless = 0;
  txfm_param.tx_set_type = EXT_TX_SET_ALL16;
  txfm_param.use_ddt = 0;

  txfm_param.bd = bit_depth;
  av2_fwd_txfm(src_diff, coeff, bw, &txfm_param);
}

// Inverse of tpl_fwd_txfm(): always a lossy DCT_DCT with no secondary
// transform. This intentionally does not go through
// av2_inverse_transform_block(), because that derives lossless / DPCM behavior
// from xd->lossless[] and xd->mi[0], which are not set up for TPL (they hold
// stale state left over from encoding a previous frame). E.g. if the previous
// frame was lossless, it would wrongly apply a 4x4 WHT (or a DPCM inverse) to
// the TPL block.
static AVM_INLINE void tpl_inv_txfm(const tran_low_t *dqcoeff, uint16_t *dst,
                                    int dst_stride, TX_SIZE tx_size, int eob,
                                    int bit_depth) {
  if (!eob) return;
  TxfmParam txfm_param;
  memset(&txfm_param, 0, sizeof(txfm_param));
  txfm_param.primary_tx_type = DCT_DCT;
  txfm_param.sec_tx_type = 0;
  txfm_param.intra_mode = DC_PRED;
  txfm_param.tx_size = tx_size;
  txfm_param.lossless = 0;
  txfm_param.tx_set_type = EXT_TX_SET_ALL16;
  txfm_param.use_ddt = 0;
  txfm_param.eob = eob;
  txfm_param.bd = bit_depth;
  av2_highbd_inv_txfm_add(dqcoeff, dst, dst_stride, &txfm_param);
}

static AVM_INLINE void tpl_subtract_block(
    const MACROBLOCKD *xd, int rows, int cols, int16_t *diff,
    ptrdiff_t diff_stride, const uint16_t *src, ptrdiff_t src_stride,
    const uint16_t *pred, ptrdiff_t pred_stride) {
  assert(rows >= 4 && cols >= 4);
  avm_highbd_subtract_block(rows, cols, diff, diff_stride, src, src_stride,
                            pred, pred_stride, xd->bd);
}

static AVM_INLINE int64_t tpl_get_satd_cost(const MACROBLOCK *x,
                                            int16_t *src_diff, int diff_stride,
                                            const uint16_t *src, int src_stride,
                                            const uint16_t *dst, int dst_stride,
                                            tran_low_t *coeff, int bw, int bh,
                                            TX_SIZE tx_size) {
  const MACROBLOCKD *xd = &x->e_mbd;
  const int pix_num = bw * bh;

  tpl_subtract_block(xd, bh, bw, src_diff, diff_stride, src, src_stride, dst,
                     dst_stride);
  tpl_fwd_txfm(src_diff, bw, coeff, tx_size, xd->bd);
  return avm_satd(coeff, pix_num);
}

static int rate_estimator(const tran_low_t *qcoeff, int eob, TX_SIZE tx_size) {
  const SCAN_ORDER *const scan_order = &av2_default_scan_orders[tx_size];

  assert(tx_size_2d[tx_size] >= eob);
  avm_clear_system_state();
  int rate_cost = 1;

  for (int idx = 0; idx < eob; ++idx) {
    int abs_level = abs(qcoeff[scan_order->scan[idx]]);
    rate_cost += (int)(log(abs_level + 1.0) / log(2.0)) + 1;
  }

  return (rate_cost << AV2_PROB_COST_SHIFT);
}

static AVM_INLINE void txfm_quant_rdcost(
    const MACROBLOCK *x, int16_t *src_diff, int diff_stride, uint16_t *src,
    int src_stride, uint16_t *dst, int dst_stride, tran_low_t *coeff,
    tran_low_t *qcoeff, tran_low_t *dqcoeff, int bw, int bh, TX_SIZE tx_size,
    int *rate_cost, int64_t *recon_error, int64_t *sse) {
  const MACROBLOCKD *xd = &x->e_mbd;
  uint16_t eob;
  tpl_subtract_block(xd, bh, bw, src_diff, diff_stride, src, src_stride, dst,
                     dst_stride);
  tpl_fwd_txfm(src_diff, diff_stride, coeff, tx_size, xd->bd);

  get_quantize_error(x, 0, coeff, qcoeff, dqcoeff, tx_size, &eob, recon_error,
                     sse);

  *rate_cost = rate_estimator(qcoeff, eob, tx_size);

  tpl_inv_txfm(dqcoeff, dst, dst_stride, tx_size, eob, xd->bd);
}

static uint32_t motion_estimation(AV2_COMP *cpi, MACROBLOCK *x,
                                  uint16_t *cur_frame_buf,
                                  uint16_t *ref_frame_buf, int stride,
                                  int stride_ref, BLOCK_SIZE bsize,
                                  MV center_mv, int_mv *best_mv) {
  AV2_COMMON *cm = &cpi->common;
  MACROBLOCKD *const xd = &x->e_mbd;
  TPL_SPEED_FEATURES *tpl_sf = &cpi->sf.tpl_sf;
  int step_param;
  uint32_t bestsme = UINT_MAX;
  int distortion;
  uint32_t sse;
  int cost_list[5];
  FULLPEL_MV start_mv = get_fullmv_from_mv(&center_mv);

  // Setup frame pointers
  x->plane[0].src.buf = cur_frame_buf;
  x->plane[0].src.stride = stride;
  xd->plane[0].pre[0].buf = ref_frame_buf;
  xd->plane[0].pre[0].stride = stride_ref;
  xd->mi[0]->use_amvd = 0;

  step_param = tpl_sf->reduce_first_step_size;
  const int max_search_steps = cpi->oxcf.tool_cfg.enable_high_motion
                                   ? MAX_MVSEARCH_STEPS - 2
                                   : MAX_MVSEARCH_STEPS - 4;
  step_param = AVMMIN(step_param, max_search_steps);

  const search_site_config *search_site_cfg =
      cpi->mv_search_params.search_site_cfg[SS_CFG_SRC];
  if (search_site_cfg->stride != stride_ref)
    search_site_cfg = cpi->mv_search_params.search_site_cfg[SS_CFG_LOOKAHEAD];
  assert(search_site_cfg->stride == stride_ref);

  const MvSubpelPrecision pb_mv_precision = cm->features.fr_mv_precision;
  full_pel_lower_mv_precision(&start_mv, pb_mv_precision);
  const int is_ibc_cost = 0;

  // motion search parameter depends on the prediction mode
  // Set the mode to NEWMV to make sure AMVD mvcost is not used.
  xd->mi[0]->mode = NEWMV;
  FULLPEL_MOTION_SEARCH_PARAMS full_ms_params;
  av2_make_default_fullpel_ms_params(&full_ms_params, cpi, x, bsize, &center_mv,
                                     pb_mv_precision, is_ibc_cost,

                                     search_site_cfg,
                                     /*fine_search_interval=*/0);
  SEARCH_METHODS search_method = tpl_sf->search_method;
  // MV search of flex MV precision is supported only for NSTEP or DIAMOND
  // search
  if (cpi->common.seq_params.enable_flex_mvres &&
      (search_method != NSTEP && search_method != DIAMOND))
    search_method = NSTEP;

  av2_set_mv_search_method(&full_ms_params, search_site_cfg, search_method);

  av2_full_pixel_search(start_mv, &full_ms_params, step_param,
                        cond_cost_list(cpi, cost_list), &best_mv->as_fullmv,
                        NULL);

  SUBPEL_MOTION_SEARCH_PARAMS ms_params;
  av2_make_default_subpel_ms_params(&ms_params, cpi, x, bsize, &center_mv,
                                    pb_mv_precision, 0, cost_list);
  ms_params.forced_stop = tpl_sf->subpel_force_stop;
  ms_params.var_params.subpel_search_type = USE_2_TAPS;
  ms_params.mv_cost_params.mv_cost_type = MV_COST_NONE;
  MV subpel_start_mv = get_mv_from_fullmv(&best_mv->as_fullmv);
  assert(av2_is_subpelmv_in_range(&ms_params.mv_limits, subpel_start_mv));
  bestsme = cpi->mv_search_params.find_fractional_mv_step(
      xd, cm, &ms_params, subpel_start_mv, &best_mv->as_mv, &distortion, &sse,
      NULL);

  return bestsme;
}

typedef struct {
  int_mv mv;
  int sad;
} center_mv_t;

static int compare_sad(const void *a, const void *b) {
  const int diff = ((center_mv_t *)a)->sad - ((center_mv_t *)b)->sad;
  if (diff < 0)
    return -1;
  else if (diff > 0)
    return 1;
  return 0;
}

static int is_alike_mv(int_mv candidate_mv, center_mv_t *center_mvs,
                       int center_mvs_count, int skip_alike_starting_mv) {
  // MV difference threshold is in 1/8 precision.
  const int mv_diff_thr[3] = { 1, (8 << 3), (16 << 3) };
  int thr = mv_diff_thr[skip_alike_starting_mv];
  int i;

  for (i = 0; i < center_mvs_count; i++) {
    if (abs(center_mvs[i].mv.as_mv.col - candidate_mv.as_mv.col) < thr &&
        abs(center_mvs[i].mv.as_mv.row - candidate_mv.as_mv.row) < thr)
      return 1;
  }

  return 0;
}

static AVM_INLINE void mode_estimation(AV2_COMP *cpi, MACROBLOCK *x, int mi_row,
                                       int mi_col, BLOCK_SIZE bsize,
                                       TX_SIZE tx_size,
                                       TplDepStats *tpl_stats) {
  AV2_COMMON *cm = &cpi->common;
  const GF_GROUP *gf_group = &cpi->gf_group;

  (void)gf_group;

  MACROBLOCKD *xd = &x->e_mbd;
  TplParams *tpl_data = &cpi->tpl_data;
  TplDepFrame *tpl_frame = &tpl_data->tpl_frame[tpl_data->frame_idx];
  const uint8_t block_mis_log2 = tpl_data->tpl_stats_block_mis_log2;

  const int bw = 4 << mi_size_wide_log2[bsize];
  const int bh = 4 << mi_size_high_log2[bsize];

  const InterpFilter kernel = EIGHTTAP_REGULAR;

  int64_t best_intra_cost = INT64_MAX;
  int64_t intra_cost;
  PREDICTION_MODE best_mode = DC_PRED;

  int mb_y_offset = mi_row * MI_SIZE * xd->cur_buf->y_stride + mi_col * MI_SIZE;
  uint16_t *src_mb_buffer = xd->cur_buf->y_buffer + mb_y_offset;
  const int src_stride = xd->cur_buf->y_stride;

  const int dst_mb_offset =
      mi_row * MI_SIZE * tpl_frame->rec_picture->y_stride + mi_col * MI_SIZE;
  uint16_t *dst_buffer = tpl_frame->rec_picture->y_buffer + dst_mb_offset;
  const int dst_buffer_stride = tpl_frame->rec_picture->y_stride;

  // Number of pixels in a tpl block
  const int tpl_block_pels = tpl_data->tpl_bsize_1d * tpl_data->tpl_bsize_1d;
  // Use stack-aligned buffers for standard <=32x32 TPL blocks to avoid
  // multi-threaded heap lock contention on every TPL block.
  DECLARE_ALIGNED(32, uint16_t, predictor_stk[1024]);
  DECLARE_ALIGNED(32, int16_t, src_diff_stk[1024]);
  DECLARE_ALIGNED(32, tran_low_t, coeff_stk[1024]);
  DECLARE_ALIGNED(32, tran_low_t, qcoeff_stk[1024]);
  DECLARE_ALIGNED(32, tran_low_t, dqcoeff_stk[1024]);
  DECLARE_ALIGNED(32, tran_low_t, best_coeff_stk[1024]);
  const int use_heap = (tpl_block_pels > 1024);
  uint16_t *predictor =
      use_heap ? avm_memalign(32, tpl_block_pels * sizeof(uint16_t))
               : predictor_stk;
  int16_t *src_diff = use_heap
                          ? avm_memalign(32, tpl_block_pels * sizeof(int16_t))
                          : src_diff_stk;
  tran_low_t *coeff =
      use_heap ? avm_memalign(32, tpl_block_pels * sizeof(tran_low_t))
               : coeff_stk;
  tran_low_t *qcoeff =
      use_heap ? avm_memalign(32, tpl_block_pels * sizeof(tran_low_t))
               : qcoeff_stk;
  tran_low_t *dqcoeff =
      use_heap ? avm_memalign(32, tpl_block_pels * sizeof(tran_low_t))
               : dqcoeff_stk;
  tran_low_t *best_coeff =
      use_heap ? avm_memalign(32, tpl_block_pels * sizeof(tran_low_t))
               : best_coeff_stk;
  int64_t recon_error = 1, sse = 1;

  memset(tpl_stats, 0, sizeof(*tpl_stats));
  tpl_stats->ref_frame_index[0] = -1;
  tpl_stats->ref_frame_index[1] = -1;

  const int mi_width = mi_size_wide[bsize];
  const int mi_height = mi_size_high[bsize];
  set_mode_info_offsets(&cpi->common.mi_params, &cpi->mbmi_ext_info, x, xd,
                        mi_row, mi_col);
  set_mi_row_col(cm, xd, &xd->tile, mi_row, mi_height, mi_col, mi_width,
                 cm->mi_params.mi_rows, cm->mi_params.mi_cols, NULL);
  set_plane_n4(xd, mi_size_wide[bsize], mi_size_high[bsize], av2_num_planes(cm),
               NULL);
  xd->mi[0]->sb_type[xd->tree_type == CHROMA_PART] = bsize;
  xd->mi[0]->motion_mode = SIMPLE_TRANSLATION;

  // Intra prediction search
  xd->mi[0]->ref_frame[0] = INTRA_FRAME;

  // Pre-load the bottom left line.
  if (xd->left_available &&
      mi_row + tx_size_high_unit[tx_size] < xd->tile.mi_row_end) {
    for (int i = 0; i < bw; ++i)
      dst_buffer[(bw + i) * dst_buffer_stride - 1] =
          dst_buffer[(bw - 1) * dst_buffer_stride - 1];
  }

  // if cpi->sf.tpl_sf.prune_intra_modes is on, then search only DC_PRED,
  // H_PRED, and V_PRED
  const PREDICTION_MODE last_intra_mode =
      cpi->sf.tpl_sf.prune_intra_modes ? D45_PRED : INTRA_MODE_END;
  for (PREDICTION_MODE mode = INTRA_MODE_START; mode < last_intra_mode;
       ++mode) {
    av2_predict_intra_block(
        cm, xd, block_size_wide[bsize], block_size_high[bsize], tx_size, mode,
        0, 0, dst_buffer, dst_buffer_stride, predictor, bw, 0, 0, 0);

    intra_cost = tpl_get_satd_cost(x, src_diff, bw, src_mb_buffer, src_stride,
                                   predictor, bw, coeff, bw, bh, tx_size);
    if (intra_cost < best_intra_cost) {
      best_intra_cost = intra_cost;
      best_mode = mode;
    }
  }

  // Motion compensated prediction
  xd->mi[0]->ref_frame[0] = INTRA_FRAME;

  int best_rf_idx = -1;
  int best_past_rf = -1, best_fut_rf = -1;
  int64_t best_past_cost = INT64_MAX, best_fut_cost = INT64_MAX;
  int_mv best_mv, best_past_mv, best_fut_mv;
  int64_t inter_cost;
  int64_t best_inter_cost = INT64_MAX;
  int rf_idx;
  const int allow_cmp_tpl = (tpl_block_pels <= 1024);
  DECLARE_ALIGNED(32, uint16_t, src_pred0[1024]);
  DECLARE_ALIGNED(32, uint16_t, src_pred1[1024]);

  best_mv.as_int = INVALID_MV;
  best_past_mv.as_int = INVALID_MV;
  best_fut_mv.as_int = INVALID_MV;

  for (rf_idx = 0; rf_idx < INTER_REFS_PER_FRAME; ++rf_idx) {
    if (tpl_data->ref_frame[rf_idx] == NULL ||
        tpl_data->src_ref_frame[rf_idx] == NULL) {
      tpl_stats->mv[rf_idx].as_int = INVALID_MV;
      continue;
    }

    const YV12_BUFFER_CONFIG *ref_frame_ptr = tpl_data->src_ref_frame[rf_idx];
    int ref_mb_offset =
        mi_row * MI_SIZE * ref_frame_ptr->y_stride + mi_col * MI_SIZE;
    uint16_t *ref_mb = ref_frame_ptr->y_buffer + ref_mb_offset;
    int ref_stride = ref_frame_ptr->y_stride;

    int_mv best_rfidx_mv = { 0 };
    uint32_t bestsme = UINT32_MAX;

    center_mv_t center_mvs[4] = { { { 0 }, INT_MAX },
                                  { { 0 }, INT_MAX },
                                  { { 0 }, INT_MAX },
                                  { { 0 }, INT_MAX } };
    int refmv_count = 1;
    int idx;

    if (xd->up_available) {
      TplDepStats *ref_tpl_stats = &tpl_frame->tpl_stats_ptr[av2_tpl_ptr_pos(
          mi_row - mi_height, mi_col, tpl_frame->stride, block_mis_log2)];
      if (!is_alike_mv(ref_tpl_stats->mv[rf_idx], center_mvs, refmv_count,
                       cpi->sf.tpl_sf.skip_alike_starting_mv)) {
        center_mvs[refmv_count].mv.as_int = ref_tpl_stats->mv[rf_idx].as_int;
        ++refmv_count;
      }
    }

    if (xd->left_available) {
      TplDepStats *ref_tpl_stats = &tpl_frame->tpl_stats_ptr[av2_tpl_ptr_pos(
          mi_row, mi_col - mi_width, tpl_frame->stride, block_mis_log2)];
      if (!is_alike_mv(ref_tpl_stats->mv[rf_idx], center_mvs, refmv_count,
                       cpi->sf.tpl_sf.skip_alike_starting_mv)) {
        center_mvs[refmv_count].mv.as_int = ref_tpl_stats->mv[rf_idx].as_int;
        ++refmv_count;
      }
    }

    if (xd->up_available && mi_col + mi_width < xd->tile.mi_col_end) {
      TplDepStats *ref_tpl_stats = &tpl_frame->tpl_stats_ptr[av2_tpl_ptr_pos(
          mi_row - mi_height, mi_col + mi_width, tpl_frame->stride,
          block_mis_log2)];
      if (!is_alike_mv(ref_tpl_stats->mv[rf_idx], center_mvs, refmv_count,
                       cpi->sf.tpl_sf.skip_alike_starting_mv)) {
        center_mvs[refmv_count].mv.as_int = ref_tpl_stats->mv[rf_idx].as_int;
        ++refmv_count;
      }
    }

    // Prune starting mvs
    if (cpi->sf.tpl_sf.prune_starting_mv) {
      // Get each center mv's sad.
      for (idx = 0; idx < refmv_count; ++idx) {
        FULLPEL_MV mv = get_fullmv_from_mv(&center_mvs[idx].mv.as_mv);
        clamp_fullmv(&mv, &x->mv_limits);
        center_mvs[idx].sad = (int)cpi->fn_ptr[bsize].sdf(
            src_mb_buffer, src_stride, &ref_mb[mv.row * ref_stride + mv.col],
            ref_stride);
      }

      // Rank center_mv using sad.
      if (refmv_count > 1) {
        qsort(center_mvs, refmv_count, sizeof(center_mvs[0]), compare_sad);
      }
      refmv_count = AVMMIN(4 - cpi->sf.tpl_sf.prune_starting_mv, refmv_count);
      // Further reduce number of refmv based on sad difference.
      if (refmv_count > 1) {
        int last_sad = center_mvs[refmv_count - 1].sad;
        int second_to_last_sad = center_mvs[refmv_count - 2].sad;
        if ((last_sad - second_to_last_sad) * 5 > second_to_last_sad)
          refmv_count--;
      }
    }

    for (idx = 0; idx < refmv_count; ++idx) {
      int_mv this_mv;
      uint32_t thissme = motion_estimation(cpi, x, src_mb_buffer, ref_mb,
                                           src_stride, ref_stride, bsize,
                                           center_mvs[idx].mv.as_mv, &this_mv);

      if (thissme < bestsme) {
        bestsme = thissme;
        best_rfidx_mv = this_mv;
      }
    }

    tpl_stats->mv[rf_idx].as_int = best_rfidx_mv.as_int;

    struct buf_2d ref_buf = { NULL,
                              ref_frame_ptr->y_buffer,
                              ref_frame_ptr->y_width,
                              ref_frame_ptr->y_height,
                              ref_frame_ptr->y_crop_width,
                              ref_frame_ptr->y_crop_height,
                              ref_frame_ptr->y_stride };
    InterPredParams inter_pred_params;
    av2_init_inter_params(&inter_pred_params, bw, bh, mi_row * MI_SIZE,
                          mi_col * MI_SIZE, 0, 0, xd->bd, 0, &tpl_data->sf,
                          &ref_buf, kernel);
    inter_pred_params.conv_params = get_conv_params(0, 0, xd->bd);

    av2_enc_build_one_inter_predictor(predictor, bw, &best_rfidx_mv.as_mv,
                                      &inter_pred_params);

    inter_cost = tpl_get_satd_cost(x, src_diff, bw, src_mb_buffer, src_stride,
                                   predictor, bw, coeff, bw, bh, tx_size);
    // Store inter cost for each ref frame
    tpl_stats->pred_error[rf_idx] = AVMMAX(1, inter_cost);

    if (allow_cmp_tpl) {
      const uint32_t ref_disp =
          tpl_data->tpl_frame[tpl_frame->ref_map_index[rf_idx]]
              .frame_display_index;
      if (ref_disp < tpl_frame->frame_display_index) {
        if (inter_cost < best_past_cost) {
          best_past_cost = inter_cost;
          best_past_rf = rf_idx;
          best_past_mv.as_int = best_rfidx_mv.as_int;
          memcpy(src_pred0, predictor, tpl_block_pels * sizeof(uint16_t));
        }
      } else if (ref_disp > tpl_frame->frame_display_index) {
        if (inter_cost < best_fut_cost) {
          best_fut_cost = inter_cost;
          best_fut_rf = rf_idx;
          best_fut_mv.as_int = best_rfidx_mv.as_int;
          memcpy(src_pred1, predictor, tpl_block_pels * sizeof(uint16_t));
        }
      }
    }

    if (inter_cost < best_inter_cost) {
      memcpy(best_coeff, coeff, tpl_block_pels * sizeof(best_coeff[0]));
      best_rf_idx = rf_idx;

      best_inter_cost = inter_cost;
      best_mv.as_int = best_rfidx_mv.as_int;
      if (best_inter_cost < best_intra_cost) {
        best_mode = NEWMV;
        xd->mi[0]->ref_frame[0] = best_rf_idx;
        xd->mi[0]->mv[0].as_int = best_mv.as_int;
      }
    }
  }

  int use_compound = 0;
  if (allow_cmp_tpl && best_past_rf >= 0 && best_fut_rf >= 0) {
    for (int i = 0; i < tpl_block_pels; ++i) {
      predictor[i] = (uint16_t)((src_pred0[i] + src_pred1[i] + 1) >> 1);
    }
    const int64_t cmp_cost =
        tpl_get_satd_cost(x, src_diff, bw, src_mb_buffer, src_stride, predictor,
                          bw, coeff, bw, bh, tx_size);
    if (cmp_cost < best_inter_cost && cmp_cost < best_intra_cost) {
      memcpy(best_coeff, coeff, tpl_block_pels * sizeof(best_coeff[0]));
      best_inter_cost = cmp_cost;
      best_mode = NEWMV;
      use_compound = 1;
    }
  }

  if (best_inter_cost < INT64_MAX) {
    uint16_t eob;
    get_quantize_error(x, 0, best_coeff, qcoeff, dqcoeff, tx_size, &eob,
                       &recon_error, &sse);

    const int rate_cost = rate_estimator(qcoeff, eob, tx_size);
    tpl_stats->srcrf_rate = rate_cost << TPL_DEP_COST_SCALE_LOG2;
  }

  best_intra_cost = AVMMAX(best_intra_cost, 1);
  best_inter_cost = AVMMIN(best_intra_cost, best_inter_cost);
  tpl_stats->inter_cost = best_inter_cost << TPL_DEP_COST_SCALE_LOG2;
  tpl_stats->intra_cost = best_intra_cost << TPL_DEP_COST_SCALE_LOG2;

  tpl_stats->srcrf_dist = recon_error << (TPL_DEP_COST_SCALE_LOG2);

  // Final encode
  int cmp_r0_is_src = 0;
  if (use_compound) {
    // Build each reconstructed reference predictor ONCE (reused for both
    // half-noisy marginal evaluations and the final compound recon).
    DECLARE_ALIGNED(32, uint16_t, rec_pred0_buf[1024]);
    DECLARE_ALIGNED(32, uint16_t, rec_pred1[1024]);
    const YV12_BUFFER_CONFIG *r0 = tpl_data->ref_frame[best_past_rf];
    const YV12_BUFFER_CONFIG *r1 = tpl_data->ref_frame[best_fut_rf];
    // Pre-GOP references alias gf_picture and rec_picture, so rec_pred0 equals
    // src_pred0; k = 0 then matches the clean compound predictor (srcrf_*) and
    // k = 1 matches the final compound encode (recrf_*) below.
    cmp_r0_is_src = (r0 == tpl_data->src_ref_frame[best_past_rf]);
    const uint16_t *rec_pred0 = src_pred0;
    InterPredParams ip1;
    struct buf_2d rb1 = { NULL,         r1->y_buffer,     r1->y_width,
                          r1->y_height, r1->y_crop_width, r1->y_crop_height,
                          r1->y_stride };
    av2_init_inter_params(&ip1, bw, bh, mi_row * MI_SIZE, mi_col * MI_SIZE, 0,
                          0, xd->bd, 0, &tpl_data->sf, &rb1, kernel);
    ip1.conv_params = get_conv_params(0, 0, xd->bd);
    av2_enc_build_one_inter_predictor(rec_pred1, bw, &best_fut_mv.as_mv, &ip1);

    if (!cmp_r0_is_src) {
      InterPredParams ip0;
      struct buf_2d rb0 = { NULL,         r0->y_buffer,     r0->y_width,
                            r0->y_height, r0->y_crop_width, r0->y_crop_height,
                            r0->y_stride };
      av2_init_inter_params(&ip0, bw, bh, mi_row * MI_SIZE, mi_col * MI_SIZE, 0,
                            0, xd->bd, 0, &tpl_data->sf, &rb0, kernel);
      ip0.conv_params = get_conv_params(0, 0, xd->bd);
      av2_enc_build_one_inter_predictor(rec_pred0_buf, bw, &best_past_mv.as_mv,
                                        &ip0);
      rec_pred0 = rec_pred0_buf;

      const uint16_t *pair_a[2] = { rec_pred0, src_pred0 };
      const uint16_t *pair_b[2] = { src_pred1, rec_pred1 };
      for (int k = 0; k < 2; ++k) {
        for (int i = 0; i < tpl_block_pels; ++i) {
          predictor[i] = (uint16_t)((pair_a[k][i] + pair_b[k][i] + 1) >> 1);
        }
        uint16_t eob_k;
        int64_t rec_err_k = 1, sse_k = 1;
        tpl_subtract_block(xd, bh, bw, src_diff, bw, src_mb_buffer, src_stride,
                           predictor, bw);
        tpl_fwd_txfm(src_diff, bw, coeff, tx_size, xd->bd);
        get_quantize_error(x, 0, coeff, qcoeff, dqcoeff, tx_size, &eob_k,
                           &rec_err_k, &sse_k);
        const int rc_k = rate_estimator(qcoeff, eob_k, tx_size);
        tpl_stats->cmp_recrf_dist[k] = rec_err_k << TPL_DEP_COST_SCALE_LOG2;
        tpl_stats->cmp_recrf_rate[k] = rc_k << TPL_DEP_COST_SCALE_LOG2;
      }
    }
    for (int r = 0; r < bh; ++r) {
      for (int c = 0; c < bw; ++c) {
        dst_buffer[r * dst_buffer_stride + c] =
            (uint16_t)((rec_pred0[r * bw + c] + rec_pred1[r * bw + c] + 1) >>
                       1);
      }
    }
  } else if (is_inter_mode(best_mode)) {
    const YV12_BUFFER_CONFIG *ref_frame_ptr = tpl_data->ref_frame[best_rf_idx];

    InterPredParams inter_pred_params;
    struct buf_2d ref_buf = { NULL,
                              ref_frame_ptr->y_buffer,
                              ref_frame_ptr->y_width,
                              ref_frame_ptr->y_height,
                              ref_frame_ptr->y_crop_width,
                              ref_frame_ptr->y_crop_height,
                              ref_frame_ptr->y_stride };
    av2_init_inter_params(&inter_pred_params, bw, bh, mi_row * MI_SIZE,
                          mi_col * MI_SIZE, 0, 0, xd->bd, 0, &tpl_data->sf,
                          &ref_buf, kernel);
    inter_pred_params.conv_params = get_conv_params(0, 0, xd->bd);

    av2_enc_build_one_inter_predictor(dst_buffer, dst_buffer_stride,
                                      &best_mv.as_mv, &inter_pred_params);
  } else {
    av2_predict_intra_block(cm, xd, block_size_wide[bsize],
                            block_size_high[bsize], tx_size, best_mode, 0, 0,
                            dst_buffer, dst_buffer_stride, dst_buffer,
                            dst_buffer_stride, 0, 0, 0);
  }

  int rate_cost;
  txfm_quant_rdcost(x, src_diff, bw, src_mb_buffer, src_stride, dst_buffer,
                    dst_buffer_stride, coeff, qcoeff, dqcoeff, bw, bh, tx_size,
                    &rate_cost, &recon_error, &sse);

  tpl_stats->recrf_dist = recon_error << (TPL_DEP_COST_SCALE_LOG2);
  tpl_stats->recrf_rate = rate_cost << TPL_DEP_COST_SCALE_LOG2;
  if (!is_inter_mode(best_mode)) {
    tpl_stats->srcrf_dist = recon_error << (TPL_DEP_COST_SCALE_LOG2);
    tpl_stats->srcrf_rate = rate_cost << TPL_DEP_COST_SCALE_LOG2;
  }
  tpl_stats->recrf_dist = AVMMAX(tpl_stats->srcrf_dist, tpl_stats->recrf_dist);
  tpl_stats->recrf_rate = AVMMAX(tpl_stats->srcrf_rate, tpl_stats->recrf_rate);

  if (use_compound) {
    if (cmp_r0_is_src) {
      tpl_stats->cmp_recrf_dist[0] = tpl_stats->srcrf_dist;
      tpl_stats->cmp_recrf_rate[0] = tpl_stats->srcrf_rate;
      tpl_stats->cmp_recrf_dist[1] = tpl_stats->recrf_dist;
      tpl_stats->cmp_recrf_rate[1] = tpl_stats->recrf_rate;
    } else {
      for (int k = 0; k < 2; ++k) {
        tpl_stats->cmp_recrf_dist[k] =
            AVMMIN(tpl_stats->recrf_dist,
                   AVMMAX(tpl_stats->srcrf_dist, tpl_stats->cmp_recrf_dist[k]));
        tpl_stats->cmp_recrf_rate[k] =
            AVMMIN(tpl_stats->recrf_rate,
                   AVMMAX(tpl_stats->srcrf_rate, tpl_stats->cmp_recrf_rate[k]));
      }
    }
    tpl_stats->mv[best_past_rf].as_int = best_past_mv.as_int;
    tpl_stats->mv[best_fut_rf].as_int = best_fut_mv.as_int;
    tpl_stats->ref_frame_index[0] = (int8_t)best_past_rf;
    tpl_stats->ref_frame_index[1] = (int8_t)best_fut_rf;
  } else if (is_inter_mode(best_mode) && best_rf_idx >= 0) {
    tpl_stats->mv[best_rf_idx].as_int = best_mv.as_int;
    tpl_stats->ref_frame_index[0] = (int8_t)best_rf_idx;
  }

  for (int idy = 0; idy < mi_height; ++idy) {
    for (int idx = 0; idx < mi_width; ++idx) {
      if ((xd->mb_to_right_edge >> (3 + MI_SIZE_LOG2)) + mi_width > idx &&
          (xd->mb_to_bottom_edge >> (3 + MI_SIZE_LOG2)) + mi_height > idy) {
        xd->mi[idx + idy * cm->mi_params.mi_stride] = xd->mi[0];
      }
    }
  }

  // Free temporary buffers if heap-allocated.
  if (use_heap) {
    avm_free(predictor);
    avm_free(src_diff);
    avm_free(coeff);
    avm_free(qcoeff);
    avm_free(dqcoeff);
    avm_free(best_coeff);
  }
}

static int round_floor(int ref_pos, int bsize_pix) {
  int round;
  if (ref_pos < 0)
    round = -(1 + (-ref_pos - 1) / bsize_pix);
  else
    round = ref_pos / bsize_pix;

  return round;
}

static int get_overlap_area(int grid_pos_row, int grid_pos_col, int ref_pos_row,
                            int ref_pos_col, int block, BLOCK_SIZE bsize) {
  int width = 0, height = 0;
  int bw = 4 << mi_size_wide_log2[bsize];
  int bh = 4 << mi_size_high_log2[bsize];

  switch (block) {
    case 0:
      width = grid_pos_col + bw - ref_pos_col;
      height = grid_pos_row + bh - ref_pos_row;
      break;
    case 1:
      width = ref_pos_col + bw - grid_pos_col;
      height = grid_pos_row + bh - ref_pos_row;
      break;
    case 2:
      width = grid_pos_col + bw - ref_pos_col;
      height = ref_pos_row + bh - grid_pos_row;
      break;
    case 3:
      width = ref_pos_col + bw - grid_pos_col;
      height = ref_pos_row + bh - grid_pos_row;
      break;
    default: assert(0);
  }

  return width * height;
}

int av2_tpl_ptr_pos(int mi_row, int mi_col, int stride, uint8_t right_shift) {
  return (mi_row >> right_shift) * stride + (mi_col >> right_shift);
}

static int64_t delta_rate_cost(int64_t delta_rate, int64_t recrf_dist,
                               int64_t srcrf_dist, int pix_num) {
  double beta = (double)srcrf_dist / recrf_dist;
  int64_t rate_cost = delta_rate;

  if (srcrf_dist <= 128) return rate_cost;

  double dr =
      (double)(delta_rate >> (TPL_DEP_COST_SCALE_LOG2 + AV2_PROB_COST_SHIFT)) /
      pix_num;

  double log_den = log(beta) / log(2.0) + 2.0 * dr;

  if (log_den > log(10.0) / log(2.0)) {
    rate_cost = (int64_t)((log(1.0 / beta) * pix_num) / log(2.0) / 2.0);
    rate_cost <<= (TPL_DEP_COST_SCALE_LOG2 + AV2_PROB_COST_SHIFT);
    return rate_cost;
  }

  double num = pow(2.0, log_den);
  double den = num * beta + (1 - beta) * beta;

  rate_cost = (int64_t)((pix_num * log(num / den)) / log(2.0) / 2.0);

  rate_cost <<= (TPL_DEP_COST_SCALE_LOG2 + AV2_PROB_COST_SHIFT);

  return rate_cost;
}

static AVM_INLINE void tpl_model_update_b_ref(TplParams *const tpl_data,
                                              int mi_row, int mi_col,
                                              const BLOCK_SIZE bsize,
                                              int frame_idx, int ref_slot) {
  TplDepFrame *tpl_frame_ptr = &tpl_data->tpl_frame[frame_idx];
  TplDepStats *tpl_ptr = tpl_frame_ptr->tpl_stats_ptr;
  TplDepFrame *tpl_frame = tpl_data->tpl_frame;
  const uint8_t block_mis_log2 = tpl_data->tpl_stats_block_mis_log2;
  TplDepStats *tpl_stats_ptr = &tpl_ptr[av2_tpl_ptr_pos(
      mi_row, mi_col, tpl_frame->stride, block_mis_log2)];

  const int is_compound = (tpl_stats_ptr->ref_frame_index[1] >= 0);
  const int ref_frame_index = tpl_stats_ptr->ref_frame_index[ref_slot];
  if (ref_frame_index < 0) return;
  TplDepFrame *ref_tpl_frame =
      &tpl_frame[tpl_frame[frame_idx].ref_map_index[ref_frame_index]];
  TplDepStats *ref_stats_ptr = ref_tpl_frame->tpl_stats_ptr;

  if (tpl_frame[frame_idx].ref_map_index[ref_frame_index] < 0) return;

  const FULLPEL_MV full_mv =
      get_fullmv_from_mv(&tpl_stats_ptr->mv[ref_frame_index].as_mv);
  const int ref_pos_row = mi_row * MI_SIZE + full_mv.row;
  const int ref_pos_col = mi_col * MI_SIZE + full_mv.col;

  const int bw = 4 << mi_size_wide_log2[bsize];
  const int bh = 4 << mi_size_high_log2[bsize];
  const int mi_height = mi_size_high[bsize];
  const int mi_width = mi_size_wide[bsize];
  const int pix_num = bw * bh;

  // top-left on grid block location in pixel
  int grid_pos_row_base = round_floor(ref_pos_row, bh) * bh;
  int grid_pos_col_base = round_floor(ref_pos_col, bw) * bw;
  int block;

  const int64_t srcrf_dist = is_compound
                                 ? tpl_stats_ptr->cmp_recrf_dist[!ref_slot]
                                 : tpl_stats_ptr->srcrf_dist;
  const int64_t srcrf_rate = is_compound
                                 ? tpl_stats_ptr->cmp_recrf_rate[!ref_slot]
                                 : tpl_stats_ptr->srcrf_rate;
  int64_t cur_dep_dist = AVMMAX(0, tpl_stats_ptr->recrf_dist - srcrf_dist);
  int64_t mc_dep_dist =
      (int64_t)(tpl_stats_ptr->mc_dep_dist *
                ((double)cur_dep_dist / tpl_stats_ptr->recrf_dist));
  int64_t delta_rate = AVMMAX(0, tpl_stats_ptr->recrf_rate - srcrf_rate);
  int64_t mc_dep_rate = 0;
  if (cur_dep_dist > 0 && tpl_stats_ptr->mc_dep_rate > 0) {
    const int64_t rate_cap =
        (int64_t)(tpl_stats_ptr->mc_dep_rate *
                  ((double)cur_dep_dist / tpl_stats_ptr->recrf_dist));
    if (is_compound && srcrf_dist <= 128) {
      mc_dep_rate = rate_cap;
    } else {
      mc_dep_rate =
          delta_rate_cost(tpl_stats_ptr->mc_dep_rate, tpl_stats_ptr->recrf_dist,
                          srcrf_dist, pix_num);
      if (is_compound) mc_dep_rate = AVMMIN(mc_dep_rate, rate_cap);
    }
  }

  for (block = 0; block < 4; ++block) {
    int grid_pos_row = grid_pos_row_base + bh * (block >> 1);
    int grid_pos_col = grid_pos_col_base + bw * (block & 0x01);

    if (grid_pos_row >= 0 && grid_pos_row < ref_tpl_frame->mi_rows * MI_SIZE &&
        grid_pos_col >= 0 && grid_pos_col < ref_tpl_frame->mi_cols * MI_SIZE) {
      int overlap_area = get_overlap_area(
          grid_pos_row, grid_pos_col, ref_pos_row, ref_pos_col, block, bsize);
      int ref_mi_row = round_floor(grid_pos_row, bh) * mi_height;
      int ref_mi_col = round_floor(grid_pos_col, bw) * mi_width;
      const int step = 1 << block_mis_log2;

      for (int idy = 0; idy < mi_height; idy += step) {
        for (int idx = 0; idx < mi_width; idx += step) {
          TplDepStats *des_stats = &ref_stats_ptr[av2_tpl_ptr_pos(
              ref_mi_row + idy, ref_mi_col + idx, ref_tpl_frame->stride,
              block_mis_log2)];
          des_stats->mc_dep_dist +=
              ((cur_dep_dist + mc_dep_dist) * overlap_area) / pix_num;
          des_stats->mc_dep_rate +=
              ((delta_rate + mc_dep_rate) * overlap_area) / pix_num;

          assert(overlap_area >= 0);
        }
      }
    }
  }
}

static AVM_INLINE void tpl_model_update(TplParams *const tpl_data, int mi_row,
                                        int mi_col, const BLOCK_SIZE bsize,
                                        int frame_idx) {
  const int mi_height = mi_size_high[bsize];
  const int mi_width = mi_size_wide[bsize];
  const int step = 1 << tpl_data->tpl_stats_block_mis_log2;
  const BLOCK_SIZE tpl_stats_block_size =
      convert_length_to_bsize(MI_SIZE << tpl_data->tpl_stats_block_mis_log2);

  for (int idy = 0; idy < mi_height; idy += step) {
    for (int idx = 0; idx < mi_width; idx += step) {
      tpl_model_update_b_ref(tpl_data, mi_row + idy, mi_col + idx,
                             tpl_stats_block_size, frame_idx, 0);
      tpl_model_update_b_ref(tpl_data, mi_row + idy, mi_col + idx,
                             tpl_stats_block_size, frame_idx, 1);
    }
  }
}

static AVM_INLINE void tpl_model_store(TplDepStats *tpl_stats_ptr, int mi_row,
                                       int mi_col, BLOCK_SIZE bsize, int stride,
                                       const TplDepStats *src_stats,
                                       uint8_t block_mis_log2) {
  const int mi_height = mi_size_high[bsize];
  const int mi_width = mi_size_wide[bsize];
  const int step = 1 << block_mis_log2;

  int64_t intra_cost = src_stats->intra_cost / (mi_height * mi_width);
  int64_t inter_cost = src_stats->inter_cost / (mi_height * mi_width);
  int64_t srcrf_dist = src_stats->srcrf_dist / (mi_height * mi_width);
  int64_t recrf_dist = src_stats->recrf_dist / (mi_height * mi_width);
  int64_t srcrf_rate = src_stats->srcrf_rate / (mi_height * mi_width);
  int64_t recrf_rate = src_stats->recrf_rate / (mi_height * mi_width);
  int64_t cmp_dist[2] = {
    AVMMAX(1, src_stats->cmp_recrf_dist[0] / (mi_height * mi_width)),
    AVMMAX(1, src_stats->cmp_recrf_dist[1] / (mi_height * mi_width)),
  };
  int64_t cmp_rate[2] = {
    AVMMAX(1, src_stats->cmp_recrf_rate[0] / (mi_height * mi_width)),
    AVMMAX(1, src_stats->cmp_recrf_rate[1] / (mi_height * mi_width)),
  };

  intra_cost = AVMMAX(1, intra_cost);
  inter_cost = AVMMAX(1, inter_cost);
  srcrf_dist = AVMMAX(1, srcrf_dist);
  recrf_dist = AVMMAX(1, recrf_dist);
  srcrf_rate = AVMMAX(1, srcrf_rate);
  recrf_rate = AVMMAX(1, recrf_rate);

  for (int idy = 0; idy < mi_height; idy += step) {
    TplDepStats *tpl_ptr = &tpl_stats_ptr[av2_tpl_ptr_pos(
        mi_row + idy, mi_col, stride, block_mis_log2)];
    for (int idx = 0; idx < mi_width; idx += step) {
      tpl_ptr->intra_cost = intra_cost;
      tpl_ptr->inter_cost = inter_cost;
      tpl_ptr->srcrf_dist = srcrf_dist;
      tpl_ptr->recrf_dist = recrf_dist;
      tpl_ptr->srcrf_rate = srcrf_rate;
      tpl_ptr->recrf_rate = recrf_rate;
      tpl_ptr->cmp_recrf_dist[0] = cmp_dist[0];
      tpl_ptr->cmp_recrf_dist[1] = cmp_dist[1];
      tpl_ptr->cmp_recrf_rate[0] = cmp_rate[0];
      tpl_ptr->cmp_recrf_rate[1] = cmp_rate[1];
      memcpy(tpl_ptr->mv, src_stats->mv, sizeof(tpl_ptr->mv));
      memcpy(tpl_ptr->pred_error, src_stats->pred_error,
             sizeof(tpl_ptr->pred_error));
      tpl_ptr->ref_frame_index[0] = src_stats->ref_frame_index[0];
      tpl_ptr->ref_frame_index[1] = src_stats->ref_frame_index[1];
      ++tpl_ptr;
    }
  }
}

// Reset the ref and source frame pointers of tpl_data.
static AVM_INLINE void tpl_reset_src_ref_frames(TplParams *tpl_data) {
  for (int i = 0; i < INTER_REFS_PER_FRAME; ++i) {
    tpl_data->ref_frame[i] = NULL;
    tpl_data->src_ref_frame[i] = NULL;
  }
}

static AVM_INLINE int get_gop_length(const GF_GROUP *gf_group) {
  int gop_length = AVMMIN(gf_group->size, MAX_TPL_FRAME_IDX - 1);
  return gop_length;
}

// Initialize the mc_flow parameters used in computing tpl data.
static AVM_INLINE void init_mc_flow_dispenser(AV2_COMP *cpi, int frame_idx,
                                              int pframe_qindex) {
  TplParams *const tpl_data = &cpi->tpl_data;
  TplDepFrame *tpl_frame = &tpl_data->tpl_frame[frame_idx];
  const YV12_BUFFER_CONFIG *this_frame = tpl_frame->gf_picture;
  GF_GROUP *gf_group = &cpi->gf_group;
  int ref_pruning_enabled = is_frame_eligible_for_ref_pruning(
      gf_group, cpi->sf.inter_sf.selective_ref_frame,
      cpi->sf.tpl_sf.prune_ref_frames_in_tpl, frame_idx);
  int gop_length = get_gop_length(gf_group);
  AV2_COMMON *cm = &cpi->common;
  int rdmult, idx;
  ThreadData *td = &cpi->td;
  MACROBLOCK *x = &td->mb;
  MACROBLOCKD *xd = &x->e_mbd;
  tpl_data->frame_idx = frame_idx;
  tpl_reset_src_ref_frames(tpl_data);
  av2_tile_init(&xd->tile, cm, 0, 0);

  // TODO(any): The tiles are not being set correctly by av2_tile_init above as
  // it always assumes the first tile is used. We set the tile size here as a
  // hack.
  xd->tile.mi_row_end = cm->mi_params.mi_rows;
  xd->tile.mi_col_end = cm->mi_params.mi_cols;

  // Setup scaling factor
  av2_setup_scale_factors_for_frame(
      &tpl_data->sf, this_frame->y_crop_width, this_frame->y_crop_height,
      this_frame->y_crop_width, this_frame->y_crop_height);

  xd->cur_buf = this_frame;

  for (idx = 0; idx < INTER_REFS_PER_FRAME; ++idx) {
    TplDepFrame *tpl_ref_frame =
        &tpl_data->tpl_frame[tpl_frame->ref_map_index[idx]];
    tpl_data->ref_frame[idx] = tpl_ref_frame->rec_picture;
    tpl_data->src_ref_frame[idx] = tpl_ref_frame->gf_picture;
  }

  // TODO(debargha,kslu) Apply ref_frame_flags and prune references here.
  // See example of how this is done in init_mc_flow_dispenser().
  // aomedia:3159

  // Skip motion estimation w.r.t. reference frames which are not
  // considered in RD search, using "selective_ref_frame" speed feature.
  // The reference frame pruning is not enabled for frames beyond the gop
  // length, as there are fewer reference frames and the reference frames
  // differ from the frames considered during RD search.
  if (ref_pruning_enabled && (frame_idx < gop_length)) {
    for (idx = 0; idx < cm->ref_frames_info.num_total_refs; ++idx) {
      const MV_REFERENCE_FRAME refs[2] = { idx, NONE_FRAME };
      if (prune_ref_by_selective_ref_frame(cpi, NULL, refs)) {
        tpl_data->ref_frame[idx] = NULL;
      }
    }
  }

  // Make a temporary mbmi for tpl model
  MB_MODE_INFO mbmi;
  memset(&mbmi, 0, sizeof(mbmi));
  MB_MODE_INFO *mbmi_ptr = &mbmi;
  xd->mi = &mbmi_ptr;

  xd->block_ref_scale_factors[0] = &tpl_data->sf;

  const int base_qindex = pframe_qindex;
  // Get rd multiplier set up.
  rdmult = (int)av2_compute_rd_mult(cpi, base_qindex);
  if (rdmult < 1) rdmult = 1;
  MvCosts *mv_costs = &x->mv_costs;
  av2_set_error_per_bit(mv_costs, rdmult);
  av2_set_sad_per_bit(cpi, mv_costs, base_qindex);
  av2_fill_mv_costs(cpi->common.fc,
                    cpi->common.features.cur_frame_force_integer_mv,
                    cpi->common.features.fr_mv_precision, mv_costs);

  tpl_frame->is_valid = 1;

  cm->quant_params.base_qindex = base_qindex;
  av2_frame_init_quantizer(cpi);

  tpl_frame->base_rdmult =
      av2_compute_rd_mult_based_on_qindex(cpi, pframe_qindex) / 6;
}

// This function stores the motion estimation dependencies of all the blocks in
// a row
void av2_mc_flow_dispenser_row(AV2_COMP *cpi, MACROBLOCK *x, int mi_row,
                               BLOCK_SIZE bsize, TX_SIZE tx_size) {
  AV2_COMMON *const cm = &cpi->common;
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  AV2TplRowMultiThreadInfo *const tpl_row_mt = &mt_info->tpl_row_mt;
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  const int mi_width = mi_size_wide[bsize];
  TplParams *const tpl_data = &cpi->tpl_data;
  TplDepFrame *tpl_frame = &tpl_data->tpl_frame[tpl_data->frame_idx];
  MACROBLOCKD *xd = &x->e_mbd;

  const int tplb_cols_in_tile =
      ROUND_POWER_OF_TWO(mi_params->mi_cols, mi_size_wide_log2[bsize]);
  const int tplb_row = ROUND_POWER_OF_TWO(mi_row, mi_size_high_log2[bsize]);

  for (int mi_col = 0, tplb_col_in_tile = 0; mi_col < mi_params->mi_cols;
       mi_col += mi_width, tplb_col_in_tile++) {
    (*tpl_row_mt->sync_read_ptr)(&tpl_data->tpl_mt_sync, tplb_row,
                                 tplb_col_in_tile);
    TplDepStats tpl_stats;

    // Motion estimation column boundary
    av2_set_mv_col_limits(mi_params, &x->mv_limits, mi_col, mi_width,
                          tpl_data->border_in_pixels);
    xd->mb_to_left_edge = -GET_MV_SUBPEL(mi_col * MI_SIZE);
    xd->mb_to_right_edge =
        GET_MV_SUBPEL((mi_params->mi_cols - mi_width - mi_col) * MI_SIZE);
    mode_estimation(cpi, x, mi_row, mi_col, bsize, tx_size, &tpl_stats);

    // Motion flow dependency dispenser.
    tpl_model_store(tpl_frame->tpl_stats_ptr, mi_row, mi_col, bsize,
                    tpl_frame->stride, &tpl_stats,
                    tpl_data->tpl_stats_block_mis_log2);
    (*tpl_row_mt->sync_write_ptr)(&tpl_data->tpl_mt_sync, tplb_row,
                                  tplb_col_in_tile, tplb_cols_in_tile);
  }
}

static AVM_INLINE void mc_flow_dispenser(AV2_COMP *cpi) {
  AV2_COMMON *cm = &cpi->common;
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  ThreadData *td = &cpi->td;
  MACROBLOCK *x = &td->mb;
  MACROBLOCKD *xd = &x->e_mbd;
  const BLOCK_SIZE bsize = convert_length_to_bsize(cpi->tpl_data.tpl_bsize_1d);
  const TX_SIZE tx_size = max_txsize_lookup[bsize];
  const int mi_height = mi_size_high[bsize];
  for (int mi_row = 0; mi_row < mi_params->mi_rows; mi_row += mi_height) {
    // Motion estimation row boundary
    av2_set_mv_row_limits(mi_params, &x->mv_limits, mi_row, mi_height,
                          cpi->tpl_data.border_in_pixels);
    xd->mb_to_top_edge = -GET_MV_SUBPEL(mi_row * MI_SIZE);
    xd->mb_to_bottom_edge =
        GET_MV_SUBPEL((mi_params->mi_rows - mi_height - mi_row) * MI_SIZE);
    av2_mc_flow_dispenser_row(cpi, x, mi_row, bsize, tx_size);
  }
}

static void mc_flow_synthesizer(AV2_COMP *cpi, int frame_idx) {
  AV2_COMMON *cm = &cpi->common;

  TplParams *const tpl_data = &cpi->tpl_data;

  const BLOCK_SIZE bsize = convert_length_to_bsize(tpl_data->tpl_bsize_1d);
  const int mi_height = mi_size_high[bsize];
  const int mi_width = mi_size_wide[bsize];

  for (int mi_row = 0; mi_row < cm->mi_params.mi_rows; mi_row += mi_height) {
    for (int mi_col = 0; mi_col < cm->mi_params.mi_cols; mi_col += mi_width) {
      if (frame_idx) {
        tpl_model_update(tpl_data, mi_row, mi_col, bsize, frame_idx);
      }
    }
  }
}

static AVM_INLINE void update_tpl_ref_map_entry(
    const AV2_COMMON *const cm, RefFrameMapPair *const ref_frame_map_pairs,
    int refresh_mask, int refresh_frame_map_index, int true_disp, int pyr_level,
    FRAME_TYPE frame_type, int base_qindex) {
  const int num_ref_frames = cm->seq_params.ref_frames;
  if (!refresh_mask || refresh_frame_map_index >= num_ref_frames) return;
  const int clamped_disp = AVMMAX(0, true_disp);
  RefFrameMapPair *const primary =
      &ref_frame_map_pairs[refresh_frame_map_index];
  primary->frame_type = frame_type;
  primary->ref_frame_for_inference = 1;
  primary->ref_frame_restricted = 0;
  primary->pyr_level = pyr_level;
  primary->tlayer_id = cm->current_frame.tlayer_id;
  primary->mlayer_id = cm->current_frame.mlayer_id;
  primary->disp_order = clamped_disp;
  primary->disp_order_removed = clamped_disp;
  primary->base_qindex = base_qindex;
  primary->width = cm->width;
  primary->height = cm->height;
  // A shown keyframe refreshes multiple slots pointing to the same buffer;
  // match init_ref_map_pair() by keeping the first slot active (1) and marking
  // duplicate slots free (-1) so subsequent GOP frames populate them cleanly.
  for (int idx = refresh_frame_map_index + 1; idx < num_ref_frames; ++idx) {
    if ((refresh_mask >> idx) & 1) {
      ref_frame_map_pairs[idx] = *primary;
      ref_frame_map_pairs[idx].ref_frame_for_inference = -1;
    }
  }
}

static AVM_INLINE void init_gop_frames_for_tpl(
    AV2_COMP *cpi, const EncodeFrameParams *const init_frame_params,
    GF_GROUP *gf_group, int gop_eval, int *tpl_group_frames,
    const EncodeFrameInput *const frame_input, int *pframe_qindex) {
  AV2_COMMON *cm = &cpi->common;
  int cur_frame_idx = gf_group->index;
  *pframe_qindex = 0;
  const int saved_lt_ref_disp_order = cpi->rc.lt_ref_disp_order;
  const int saved_num_ref_key_frames = cm->num_ref_key_frames;
  RefFrameMapPair ref_frame_map_pairs[REF_FRAMES];
  init_ref_map_pair(cm, ref_frame_map_pairs,
                    init_frame_params->frame_type == KEY_FRAME,
                    cpi->is_ras_frame == 1, /*use_olk_tu_ref_only=*/0);

  EncodeFrameParams frame_params = *init_frame_params;
  TplParams *const tpl_data = &cpi->tpl_data;

  int ref_picture_map[REF_FRAMES];
  assert(cm->seq_params.ref_frames > 0);
  for (int i = 0; i < cm->seq_params.ref_frames; ++i) {
    if (frame_params.frame_type == KEY_FRAME || gop_eval ||
        cm->ref_frame_map[i] == NULL) {
      tpl_data->tpl_frame[-i - 1].gf_picture = NULL;
      tpl_data->tpl_frame[-i - 1].rec_picture = NULL;
      tpl_data->tpl_frame[-i - 1].frame_display_index = 0;
    } else {
      tpl_data->tpl_frame[-i - 1].gf_picture = &cm->ref_frame_map[i]->buf;
      tpl_data->tpl_frame[-i - 1].rec_picture = &cm->ref_frame_map[i]->buf;
      tpl_data->tpl_frame[-i - 1].frame_display_index =
          cm->ref_frame_map[i]->display_order_hint;
    }

    ref_picture_map[i] = -i - 1;
  }

  *tpl_group_frames = cur_frame_idx;

  int gf_index;
  int anc_frame_offset = gf_group->cur_frame_idx[cur_frame_idx];
  int process_frame_count = 0;
  const int gop_length = get_gop_length(gf_group);

  for (gf_index = cur_frame_idx; gf_index < gop_length; ++gf_index) {
    TplDepFrame *tpl_frame = &tpl_data->tpl_frame[gf_index];
    FRAME_UPDATE_TYPE frame_update_type = gf_group->update_type[gf_index];
    int frame_display_index = gf_index == gf_group->size
                                  ? cpi->rc.baseline_gf_interval
                                  : gf_group->cur_frame_idx[gf_index] +
                                        gf_group->arf_src_offset[gf_index];
    int lookahead_index = frame_display_index - anc_frame_offset;
    frame_params.immediate_output_picture =
        frame_update_type != ARF_UPDATE && frame_update_type != KFFLT_UPDATE &&
        frame_update_type != INTNL_ARF_UPDATE;
    frame_params.frame_type =
        (frame_update_type == KF_UPDATE ||
         av2_check_keyframe_arf(gf_index, gf_group, cpi->rc.frames_since_key))
            ? KEY_FRAME
            : INTER_FRAME;

    if (frame_update_type == LF_UPDATE)
      *pframe_qindex = gf_group->q_val[gf_index];

    if (gf_index == cur_frame_idx) {
      struct lookahead_entry *buf = av2_lookahead_peek(
          cpi->lookahead, lookahead_index, cpi->compressor_stage);
      tpl_frame->gf_picture = gop_eval ? &buf->img : frame_input->source;
    } else {
      struct lookahead_entry *buf = av2_lookahead_peek(
          cpi->lookahead, lookahead_index, cpi->compressor_stage);
      if (buf == NULL) break;
      tpl_frame->gf_picture = &buf->img;
    }
    // 'cm->current_frame.frame_number' is the display number
    // of the current frame.
    // 'anc_frame_offset' is the number of frames displayed so
    // far within the gf group. 'cm->current_frame.frame_number -
    // anc_frame_offset' is the offset of the first frame in the gf group.
    // 'frame display index' is frame offset within the gf group.
    // 'frame_display_index + cm->current_frame.frame_number - anc_frame_offset'
    // is the display index of the frame.
    tpl_frame->frame_display_index =
        frame_display_index + cm->current_frame.frame_number - anc_frame_offset;

    if (frame_update_type != OVERLAY_UPDATE &&
        frame_update_type != KFFLT_OVERLAY_UPDATE &&
        frame_update_type != INTNL_OVERLAY_UPDATE) {
      tpl_frame->rec_picture = &tpl_data->tpl_rec_pool[process_frame_count];
      tpl_frame->tpl_stats_ptr = tpl_data->tpl_stats_pool[process_frame_count];
      ++process_frame_count;
    }

    const int true_disp = (int)tpl_frame->frame_display_index;
    if (cm->seq_params.enable_explicit_ref_frame_map || frame_is_sframe(cm))
      av2_get_ref_frames_enc(cpi, true_disp, ref_frame_map_pairs);
    else
      av2_get_ref_frames(cm, true_disp, 1, 0, ref_frame_map_pairs);
    int refresh_mask =
        av2_get_refresh_frame_flags(cpi, &frame_params, frame_update_type,
                                    gf_index, true_disp, ref_frame_map_pairs);

    int refresh_frame_map_index =
        av2_get_refresh_ref_frame_map(cm, refresh_mask);
    update_tpl_ref_map_entry(
        cm, ref_frame_map_pairs, refresh_mask, refresh_frame_map_index,
        true_disp,
        get_true_pyr_level(gf_group->layer_depth[gf_index],
                           frame_params.frame_type == KEY_FRAME,
                           cpi->gf_group.max_layer_depth, 0),
        frame_params.frame_type, gf_group->q_val[gf_index]);

    for (int i = 0; i < INTER_REFS_PER_FRAME; ++i) {
      if (cm->remapped_ref_idx[i] != -1) {
        tpl_frame->ref_map_index[i] = ref_picture_map[cm->remapped_ref_idx[i]];
      } else {
        tpl_frame->ref_map_index[i] = ref_picture_map[0];
      }
    }

    if (refresh_mask) {
      for (int i = 0; i < cm->seq_params.ref_frames; ++i) {
        if ((refresh_mask >> i) & 1) ref_picture_map[i] = gf_index;
      }
    }

    ++*tpl_group_frames;
  }

  if (cpi->rc.frames_since_key == 0) {
    TplDepFrame *tpl_frame = &tpl_data->tpl_frame[cur_frame_idx];
    const int true_disp = (int)tpl_frame->frame_display_index;
    cpi->rc.lt_ref_disp_order = saved_lt_ref_disp_order;
    cm->num_ref_key_frames = saved_num_ref_key_frames;
    init_ref_map_pair(cm, ref_frame_map_pairs,
                      init_frame_params->frame_type == KEY_FRAME,
                      cpi->is_ras_frame == 1, /*use_olk_tu_ref_only=*/0);
    if (cm->seq_params.enable_explicit_ref_frame_map || frame_is_sframe(cm) ||
        cpi->is_ras_frame == 1)
      av2_get_ref_frames_enc(cpi, true_disp, ref_frame_map_pairs);
    else
      av2_get_ref_frames(cm, true_disp, 1, 0, ref_frame_map_pairs);
    return;
  }

  int extend_frame_count = 0;
  int extend_frame_length = AVMMIN(
      MAX_TPL_EXTEND, cpi->rc.frames_to_key - cpi->rc.baseline_gf_interval);
  int frame_display_index = gf_group->cur_frame_idx[gop_length - 1] +
                            gf_group->arf_src_offset[gop_length - 1] + 1;

  for (;
       gf_index < MAX_TPL_FRAME_IDX && extend_frame_count < extend_frame_length;
       ++gf_index) {
    TplDepFrame *tpl_frame = &tpl_data->tpl_frame[gf_index];
    FRAME_UPDATE_TYPE frame_update_type = LF_UPDATE;
    frame_params.immediate_output_picture =
        frame_update_type != ARF_UPDATE && frame_update_type != KFFLT_UPDATE &&
        frame_update_type != INTNL_ARF_UPDATE;
    frame_params.frame_type = INTER_FRAME;
    int lookahead_index = frame_display_index - anc_frame_offset;

    struct lookahead_entry *buf = av2_lookahead_peek(
        cpi->lookahead, lookahead_index, cpi->compressor_stage);

    if (buf == NULL) break;

    tpl_frame->gf_picture = &buf->img;
    tpl_frame->rec_picture = &tpl_data->tpl_rec_pool[process_frame_count];
    tpl_frame->tpl_stats_ptr = tpl_data->tpl_stats_pool[process_frame_count];
    // 'cm->current_frame.frame_number' is the display number
    // of the current frame.
    // 'anc_frame_offset' is the number of frames displayed so
    // far within the gf group. 'cm->current_frame.frame_number -
    // anc_frame_offset' is the offset of the first frame in the gf group.
    // 'frame display index' is frame offset within the gf group.
    // 'frame_display_index + cm->current_frame.frame_number - anc_frame_offset'
    // is the display index of the frame.
    tpl_frame->frame_display_index =
        frame_display_index + cm->current_frame.frame_number - anc_frame_offset;

    ++process_frame_count;

    gf_group->update_type[gf_index] = LF_UPDATE;
    gf_group->q_val[gf_index] = *pframe_qindex;

    const int true_disp = (int)tpl_frame->frame_display_index;
    if (cm->seq_params.enable_explicit_ref_frame_map || frame_is_sframe(cm) ||
        cpi->is_ras_frame == 1)
      av2_get_ref_frames_enc(cpi, true_disp, ref_frame_map_pairs);
    else
      av2_get_ref_frames(cm, true_disp, 1, 0, ref_frame_map_pairs);
    // TODO(kslu) av2_get_refresh_frame_flags()
    // will execute default behavior even when
    // subgop cfg is enabled. This should be addressed if we ever remove the
    // frame_update_type.
    int refresh_mask =
        av2_get_refresh_frame_flags(cpi, &frame_params, frame_update_type, -1,
                                    true_disp, ref_frame_map_pairs);
    int refresh_frame_map_index =
        av2_get_refresh_ref_frame_map(cm, refresh_mask);
    update_tpl_ref_map_entry(
        cm, ref_frame_map_pairs, refresh_mask, refresh_frame_map_index,
        true_disp,
        get_true_pyr_level(cpi->gf_group.max_layer_depth, 0,
                           cpi->gf_group.max_layer_depth, 0),
        frame_params.frame_type, gf_group->q_val[gf_index]);

    for (int i = 0; i < INTER_REFS_PER_FRAME; ++i) {
      if (cm->remapped_ref_idx[i] != -1) {
        tpl_frame->ref_map_index[i] = ref_picture_map[cm->remapped_ref_idx[i]];
      } else {
        tpl_frame->ref_map_index[i] = ref_picture_map[0];
      }
    }

    if (refresh_mask) {
      for (int i = 0; i < cm->seq_params.ref_frames; ++i) {
        if ((refresh_mask >> i) & 1) ref_picture_map[i] = gf_index;
      }
    }

    ++*tpl_group_frames;
    ++extend_frame_count;
    ++frame_display_index;
  }

  TplDepFrame *tpl_frame = &tpl_data->tpl_frame[cur_frame_idx];
  const int true_disp = (int)tpl_frame->frame_display_index;
  cpi->rc.lt_ref_disp_order = saved_lt_ref_disp_order;
  cm->num_ref_key_frames = saved_num_ref_key_frames;
  init_ref_map_pair(cm, ref_frame_map_pairs,
                    init_frame_params->frame_type == KEY_FRAME,
                    cpi->is_ras_frame == 1, /*use_olk_tu_ref_only=*/0);
  if (cm->seq_params.enable_explicit_ref_frame_map || frame_is_sframe(cm) ||
      cpi->is_ras_frame == 1)
    av2_get_ref_frames_enc(cpi, true_disp, ref_frame_map_pairs);
  else
    av2_get_ref_frames(cm, true_disp, 1, 0, ref_frame_map_pairs);
}

void av2_init_tpl_stats(TplParams *const tpl_data) {
  for (int frame_idx = 0; frame_idx < MAX_LENGTH_TPL_FRAME_STATS; ++frame_idx) {
    tpl_data->tpl_stats_buffer[frame_idx].is_valid = 0;
  }
  for (int frame_idx = 0; frame_idx < MAX_LAG_BUFFERS; ++frame_idx) {
    TplDepFrame *tpl_frame = &tpl_data->tpl_stats_buffer[frame_idx];
    if (tpl_data->tpl_stats_pool[frame_idx] == NULL) continue;
    memset(tpl_data->tpl_stats_pool[frame_idx], 0,
           tpl_frame->height * tpl_frame->width *
               sizeof(*tpl_frame->tpl_stats_ptr));
  }
}

void av2_tpl_setup_stats(AV2_COMP *cpi, int gop_eval,
                         const EncodeFrameParams *const frame_params,
                         const EncodeFrameInput *const frame_input) {
  AV2_COMMON *cm = &cpi->common;
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  AV2TplRowMultiThreadInfo *const tpl_row_mt = &mt_info->tpl_row_mt;
  GF_GROUP *gf_group = &cpi->gf_group;
  int bottom_index, top_index;
  EncodeFrameParams this_frame_params = *frame_params;
  TplParams *const tpl_data = &cpi->tpl_data;

  int saved_active_best_quality[MAX_ARF_LAYERS + 1];
  memcpy(saved_active_best_quality, cpi->rc.active_best_quality,
         sizeof(saved_active_best_quality));
  const int saved_level1_qp = cpi->rc.level1_qp;
  const int saved_unresized_base_qindex = cpi->rc.unresized_base_qindex;

  cm->current_frame.frame_type = frame_params->frame_type;
  for (int gf_index = gf_group->index; gf_index < gf_group->size; ++gf_index) {
    (void)this_frame_params;
    av2_configure_buffer_updates(cpi, gf_group->update_type[gf_index]);

    cm->immediate_output_picture =
        gf_group->update_type[gf_index] != ARF_UPDATE &&
        gf_group->update_type[gf_index] != KFFLT_UPDATE &&
        gf_group->update_type[gf_index] != INTNL_ARF_UPDATE;

    const int q_pick =
        av2_rc_pick_q_and_bounds(cpi, &cpi->rc, cm->width, cm->height, gf_index,
                                 &bottom_index, &top_index);
    gf_group->q_val[gf_index] = q_pick;

    // Propagate active_best_quality across deeper pyramid layers during the
    // GOP pre-scan so L2-L6 frames see the true pyramid Q hierarchy rather
    // than stale values from the previous GOP (or KF q on GOP 0).
    const FRAME_UPDATE_TYPE ut = gf_group->update_type[gf_index];
    if (ut != OVERLAY_UPDATE && ut != INTNL_OVERLAY_UPDATE &&
        ut != KFFLT_OVERLAY_UPDATE) {
      const int pyr_lvl = gf_group->layer_depth[gf_index];
      for (int i = pyr_lvl; i <= MAX_ARF_LAYERS; ++i) {
        cpi->rc.active_best_quality[i] = q_pick;
      }
    }

    cm->current_frame.frame_type = INTER_FRAME;
  }
  memcpy(cpi->rc.active_best_quality, saved_active_best_quality,
         sizeof(saved_active_best_quality));
  cpi->rc.level1_qp = saved_level1_qp;
  cpi->rc.unresized_base_qindex = saved_unresized_base_qindex;
  realloc_bru_info(cm);
  int pframe_qindex;
  int tpl_gf_group_frames;
  init_gop_frames_for_tpl(cpi, frame_params, gf_group, gop_eval,
                          &tpl_gf_group_frames, frame_input, &pframe_qindex);

  av2_init_tpl_stats(tpl_data);

  tpl_row_mt->sync_read_ptr = av2_tpl_row_mt_sync_read_dummy;
  tpl_row_mt->sync_write_ptr = av2_tpl_row_mt_sync_write_dummy;

  if (frame_params->frame_type == KEY_FRAME) {
    av2_init_mv_probs(cm);
  }
  av2_fill_mv_costs(cm->fc, cm->features.cur_frame_force_integer_mv,
                    cm->features.fr_mv_precision, &cpi->td.mb.mv_costs);

  // Backward propagation from tpl_group_frames to 1.
  for (int frame_idx = gf_group->index; frame_idx < tpl_gf_group_frames;
       ++frame_idx) {
    if (gf_group->update_type[frame_idx] == INTNL_OVERLAY_UPDATE ||
        gf_group->update_type[frame_idx] == KFFLT_OVERLAY_UPDATE ||
        gf_group->update_type[frame_idx] == OVERLAY_UPDATE)
      continue;

    init_mc_flow_dispenser(cpi, frame_idx, pframe_qindex);
    if (av2_compute_num_enc_workers(cpi, mt_info->num_workers) > 1) {
      tpl_row_mt->sync_read_ptr = av2_tpl_row_mt_sync_read;
      tpl_row_mt->sync_write_ptr = av2_tpl_row_mt_sync_write;
      av2_mc_flow_dispenser_mt(cpi);
    } else {
      tpl_row_mt->sync_read_ptr = av2_tpl_row_mt_sync_read_dummy;
      tpl_row_mt->sync_write_ptr = av2_tpl_row_mt_sync_write_dummy;
      mc_flow_dispenser(cpi);
    }

    avm_extend_frame_borders(tpl_data->tpl_frame[frame_idx].rec_picture,
                             av2_num_planes(cm), 0);
  }

  for (int frame_idx = tpl_gf_group_frames - 1; frame_idx >= gf_group->index;
       --frame_idx) {
    if (gf_group->update_type[frame_idx] == INTNL_OVERLAY_UPDATE ||
        gf_group->update_type[frame_idx] == KFFLT_OVERLAY_UPDATE ||
        gf_group->update_type[frame_idx] == OVERLAY_UPDATE)
      continue;

    mc_flow_synthesizer(cpi, frame_idx);
  }

  av2_configure_buffer_updates(cpi, gf_group->update_type[gf_group->index]);
  cm->current_frame.frame_type = frame_params->frame_type;
  cm->immediate_output_picture = frame_params->immediate_output_picture;
}

void av2_tpl_rdmult_setup(AV2_COMP *cpi) {
  const AV2_COMMON *const cm = &cpi->common;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int tpl_idx = gf_group->index;

  assert(IMPLIES(gf_group->size > 0, tpl_idx < gf_group->size));

  if (tpl_idx >= MAX_TPL_FRAME_IDX) return;
  TplParams *const tpl_data = &cpi->tpl_data;
  const TplDepFrame *const tpl_frame = &tpl_data->tpl_frame[tpl_idx];

  if (!tpl_frame->is_valid) return;

  const TplDepStats *const tpl_stats = tpl_frame->tpl_stats_ptr;
  const int tpl_stride = tpl_frame->stride;
  const int mi_cols_sr = av2_pixels_to_mi(cm->width);

  const int block_size = BLOCK_16X16;
  const int num_mi_w = mi_size_wide[block_size];
  const int num_mi_h = mi_size_high[block_size];
  const int num_cols = (mi_cols_sr + num_mi_w - 1) / num_mi_w;
  const int num_rows = (cm->mi_params.mi_rows + num_mi_h - 1) / num_mi_h;
  const double c = 1.2;
  const int step = 1 << tpl_data->tpl_stats_block_mis_log2;

  avm_clear_system_state();

  // Loop through each 'block_size' X 'block_size' block.
  for (int row = 0; row < num_rows; row++) {
    for (int col = 0; col < num_cols; col++) {
      double intra_cost = 0.0, mc_dep_cost = 0.0;
      // Loop through each mi block.
      for (int mi_row = row * num_mi_h; mi_row < (row + 1) * num_mi_h;
           mi_row += step) {
        for (int mi_col = col * num_mi_w; mi_col < (col + 1) * num_mi_w;
             mi_col += step) {
          if (mi_row >= cm->mi_params.mi_rows || mi_col >= mi_cols_sr) continue;
          const TplDepStats *this_stats = &tpl_stats[av2_tpl_ptr_pos(
              mi_row, mi_col, tpl_stride, tpl_data->tpl_stats_block_mis_log2)];
          const int64_t mc_dep_delta =
              RDCOST(tpl_frame->base_rdmult, this_stats->mc_dep_rate,
                     this_stats->mc_dep_dist);
          intra_cost += (double)(this_stats->recrf_dist << RDDIV_BITS);
          mc_dep_cost +=
              (double)(this_stats->recrf_dist << RDDIV_BITS) + mc_dep_delta;
        }
      }
      const double rk = (intra_cost > 0.0 && mc_dep_cost > 0.0)
                            ? (intra_cost / mc_dep_cost)
                            : 1.0;
      const double r0 = (cpi->rd.r0 > 1e-6) ? cpi->rd.r0 : 1.0;
      const int index = row * num_cols + col;
      cpi->tpl_rdmult_scaling_factors[index] = rk / r0 + c;
    }
  }
  avm_clear_system_state();
}

void av2_tpl_rdmult_setup_sb(AV2_COMP *cpi, MACROBLOCK *const x,
                             BLOCK_SIZE sb_size, int mi_row, int mi_col) {
  AV2_COMMON *const cm = &cpi->common;
  GF_GROUP *gf_group = &cpi->gf_group;
  assert(IMPLIES(cpi->gf_group.size > 0,
                 cpi->gf_group.index < cpi->gf_group.size));
  const int tpl_idx = cpi->gf_group.index;
  if (tpl_idx >= MAX_TPL_FRAME_IDX) return;
  TplDepFrame *tpl_frame = &cpi->tpl_data.tpl_frame[tpl_idx];

  if (tpl_frame->is_valid == 0) return;
  if (!is_frame_tpl_eligible(gf_group, tpl_idx)) return;
  if (cpi->oxcf.q_cfg.aq_mode != NO_AQ) return;

  const int mi_col_sr = mi_col;
  const int mi_cols_sr = av2_pixels_to_mi(cm->width);
  const int sb_mi_width_sr = mi_size_wide[sb_size];

  const int bsize_base = BLOCK_16X16;
  const int num_mi_w = mi_size_wide[bsize_base];
  const int num_mi_h = mi_size_high[bsize_base];
  const int num_cols = (mi_cols_sr + num_mi_w - 1) / num_mi_w;
  const int num_rows = (cm->mi_params.mi_rows + num_mi_h - 1) / num_mi_h;
  const int num_bcols = (sb_mi_width_sr + num_mi_w - 1) / num_mi_w;
  const int num_brows = (mi_size_high[sb_size] + num_mi_h - 1) / num_mi_h;
  int row, col;

  double base_block_count = 0.0;
  double log_sum = 0.0;

  avm_clear_system_state();
  for (row = mi_row / num_mi_w;
       row < num_rows && row < mi_row / num_mi_w + num_brows; ++row) {
    for (col = mi_col_sr / num_mi_h;
         col < num_cols && col < mi_col_sr / num_mi_h + num_bcols; ++col) {
      const int index = row * num_cols + col;
      log_sum += log(cpi->tpl_rdmult_scaling_factors[index]);
      base_block_count += 1.0;
    }
  }

  const CommonQuantParams *quant_params = &cm->quant_params;
  const int orig_rdmult = av2_compute_rd_mult(
      cpi, quant_params->base_qindex + quant_params->y_dc_delta_q);
  const int new_rdmult =
      av2_compute_rd_mult(cpi, quant_params->base_qindex + x->delta_qindex +
                                   quant_params->y_dc_delta_q);
  const double scaling_factor = (double)new_rdmult / (double)orig_rdmult;

  double scale_adj = log(scaling_factor) - log_sum / base_block_count;
  scale_adj = exp(scale_adj);

  for (row = mi_row / num_mi_w;
       row < num_rows && row < mi_row / num_mi_w + num_brows; ++row) {
    for (col = mi_col_sr / num_mi_h;
         col < num_cols && col < mi_col_sr / num_mi_h + num_bcols; ++col) {
      const int index = row * num_cols + col;
      cpi->tpl_sb_rdmult_scaling_factors[index] =
          scale_adj * cpi->tpl_rdmult_scaling_factors[index];
    }
  }
  avm_clear_system_state();
}
