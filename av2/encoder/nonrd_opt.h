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

#ifndef AVM_AV2_ENCODER_NONRD_OPT_H_
#define AVM_AV2_ENCODER_NONRD_OPT_H_

#include <assert.h>

#include "av2/common/blockd.h"
#include "av2/common/enums.h"
#include "av2/common/mvref_common.h"
#include "av2/encoder/block.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/rdopt_utils.h"

#ifdef __cplusplus
extern "C" {
#endif

static AVM_INLINE void clamp_mv_for_nonrd(MV *mv, const MACROBLOCKD *xd) {
  const int left_top_margin = (AVM_BORDER_IN_PIXELS - AVM_INTERP_EXTEND) << 3;
  const int right_bottom_margin = (AVM_BORDER_IN_PIXELS - AVM_INTERP_EXTEND)
                                  << 3;
  const SubpelMvLimits mv_limits = { xd->mb_to_left_edge - left_top_margin,
                                     xd->mb_to_right_edge + right_bottom_margin,
                                     xd->mb_to_top_edge - left_top_margin,
                                     xd->mb_to_bottom_edge +
                                         right_bottom_margin };
  clamp_mv(mv, &mv_limits);
}

// Caps square transform sizes for av2_block_yrd() while preserving rectangular
// transform sizes (which have enum values >= TX_SIZES) so they fall back to
// model RD instead of being mapped to a square transform size.
static AVM_INLINE TX_SIZE av2_clamp_yrd_tx_size_nonrd(TX_SIZE tx_size,
                                                      TX_SIZE max_sq_tx_size) {
  assert(max_sq_tx_size < TX_SIZES);
  return tx_size < TX_SIZES ? AVMMIN(max_sq_tx_size, tx_size) : tx_size;
}

// Computes exact full-bit-depth sum of squared errors over the visible samples
// of a plane block (without shifting down to 8-bit), used in lossless mode so
// 1-LSB residuals are never rounded to zero or skipped.
static AVM_INLINE int64_t av2_exact_plane_sse_nonrd(const MACROBLOCK *x,
                                                    int plane,
                                                    BLOCK_SIZE plane_bsize) {
  const MACROBLOCKD *const xd = &x->e_mbd;
  const struct macroblock_plane *const p = &x->plane[plane];
  const struct macroblockd_plane *const pd = &xd->plane[plane];
  const int vis_w =
      AVMMIN(block_size_wide[plane_bsize],
             max_block_wide(xd, plane_bsize, plane) << MI_SIZE_LOG2);
  const int vis_h =
      AVMMIN(block_size_high[plane_bsize],
             max_block_high(xd, plane_bsize, plane) << MI_SIZE_LOG2);
  int64_t sse = 0;
  for (int r = 0; r < vis_h; ++r) {
    const uint16_t *const src_row = p->src.buf + r * p->src.stride;
    const uint16_t *const dst_row = pd->dst.buf + r * pd->dst.stride;
    for (int c = 0; c < vis_w; ++c) {
      const int64_t diff = (int64_t)src_row[c] - (int64_t)dst_row[c];
      sse += diff * diff;
    }
  }
  return sse;
}

// Returns true when mbmi is a single-reference translational inter block with
// an integer-pel MV on the given plane (so all interpolation filters produce
// identical output).
static AVM_INLINE bool av2_is_single_ref_int_mv_nonrd(const MACROBLOCKD *xd,
                                                      const MB_MODE_INFO *mbmi,
                                                      int plane) {
  if (has_second_ref(mbmi) || mbmi->motion_mode != SIMPLE_TRANSLATION ||
      mbmi->ref_frame[0] < 0 || is_tip_ref_frame(mbmi->ref_frame[0]) ||
      av2_is_scaled(xd->block_ref_scale_factors[0]) ||
      is_global_mv_block(mbmi, xd->global_motion[mbmi->ref_frame[0]].wmtype) ||
      mbmi->bawp_flag[0] || mbmi->refinemv_flag ||
      (plane > 0 && mbmi->chroma_ref_info.offset_started)) {
    return false;
  }
  const struct macroblockd_plane *const pd = &xd->plane[plane];
  return (mbmi->mv[0].as_mv.row & ((1 << (3 + pd->subsampling_y)) - 1)) == 0 &&
         (mbmi->mv[0].as_mv.col & ((1 << (3 + pd->subsampling_x)) - 1)) == 0;
}

// Returns true and points *pred_buf/*pred_stride directly into the reference
// plane when an integer-pel single-ref inter prediction matches the reference
// buffer verbatim over width x height samples without interpolation.
static AVM_INLINE bool av2_get_direct_int_mv_pred_nonrd(
    const AV2_COMMON *cm, const MACROBLOCKD *xd, const MB_MODE_INFO *mbmi,
    int plane, int width, int height, uint16_t **pred_buf, int *pred_stride) {
  if (!av2_is_single_ref_int_mv_nonrd(xd, mbmi, plane)) {
    return false;
  }
  const struct macroblockd_plane *const pd = &xd->plane[plane];
  const int sx = pd->subsampling_x;
  const int sy = pd->subsampling_y;
  const YV12_BUFFER_CONFIG *const ref_buf =
      get_ref_frame_yv12_buf(cm, mbmi->ref_frame[0]);
  if (ref_buf == NULL) return false;
  const int mv_r = mbmi->mv[0].as_mv.row >> (3 + sy);
  const int mv_c = mbmi->mv[0].as_mv.col >> (3 + sx);
  const int ref_y = ((xd->mi_row * MI_SIZE) >> sy) + mv_r;
  const int ref_x = ((xd->mi_col * MI_SIZE) >> sx) + mv_c;
  const int crop_h = plane ? ref_buf->uv_crop_height : ref_buf->y_crop_height;
  const int crop_w = plane ? ref_buf->uv_crop_width : ref_buf->y_crop_width;
  if (ref_y < 0 || ref_y + height > crop_h || ref_x < 0 ||
      ref_x + width > crop_w) {
    return false;
  }
  *pred_buf = pd->pre[0].buf + mv_r * pd->pre[0].stride + mv_c;
  *pred_stride = pd->pre[0].stride;
  return true;
}

typedef struct {
  PREDICTION_MODE best_mode;
  MV_REFERENCE_FRAME best_ref_frame;
  MV_REFERENCE_FRAME best_second_ref_frame;
  TX_SIZE best_tx_size;
  TX_SIZE best_intra_tx_size;
  InterpFilter best_interp_filter;
  uint8_t best_mode_skip_txfm;
  uint8_t best_mode_initial_skip_flag;
  unsigned int best_pred_sse;
} BEST_PICKMODE;

/*!\brief Populates the single-reference MV stack and mode context for a block
 * in non-RD pickmode.
 *
 * \ingroup nonrd_mode_search
 */
void av2_populate_ref_mv_stack_nonrd(const AV2_COMMON *cm, MACROBLOCK *x,
                                     MB_MODE_INFO *mbmi,
                                     MV_REFERENCE_FRAME ref_frame);

/*!\brief Finds predicted motion vectors for a block in non-RD pickmode.
 *
 * \ingroup nonrd_mode_search
 */
void av2_find_best_ref_mvs_from_stack(
    MACROBLOCK *x, const AV2_COMMON *cm, const AV2_COMP *cpi,
    MB_MODE_INFO *mbmi, MV_REFERENCE_FRAME ref_frame,
    int_mv frame_mv[MB_MODE_COUNT][INTER_REFS_PER_FRAME],
    struct buf_2d yv12_mb[SINGLE_REF_FRAMES][MAX_MB_PLANE], BLOCK_SIZE bsize);

/*!\brief Fast Hadamard / model-RD luma transform block RD estimation.
 *
 * Populates x->txfm_search_info.blk_skip[AVM_PLANE_Y] only when
 * primary_tx_type == IDTX; blk_skip is left untouched for DCT_DCT.
 *
 * \ingroup nonrd_mode_search
 */
void av2_block_yrd(const AV2_COMP *cpi, MACROBLOCK *x, RD_STATS *this_rdc,
                   int *skippable, BLOCK_SIZE bsize, TX_SIZE tx_size,
                   PRIMARY_TX_TYPE primary_tx_type);

/*!\brief Non-RD mode decision for a coding block when SEG_LVL_SKIP is active.
 *
 * \ingroup nonrd_mode_search
 */
void av2_nonrd_pick_inter_mode_sb_seg_skip(AV2_COMP *cpi,
                                           struct TileDataEnc *tile_data,
                                           MACROBLOCK *x, RD_STATS *rd_cost,
                                           BLOCK_SIZE bsize,
                                           PICK_MODE_CONTEXT *ctx);

/*!\brief Non-RD intra mode decision for a coding block at RTC speed >= 7.
 *
 * \ingroup nonrd_mode_search
 */
void av2_nonrd_pick_intra_mode(AV2_COMP *cpi, MACROBLOCK *x, RD_STATS *rd_cost,
                               BLOCK_SIZE bsize, PICK_MODE_CONTEXT *ctx);

/*!\brief Non-RD inter mode decision for a coding block at RTC speed >= 7.
 *
 * \ingroup nonrd_mode_search
 */
void av2_nonrd_pick_inter_mode_sb(AV2_COMP *cpi, struct TileDataEnc *tile_data,
                                  MACROBLOCK *x, RD_STATS *rd_cost,
                                  BLOCK_SIZE bsize, PICK_MODE_CONTEXT *ctx);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_ENCODER_NONRD_OPT_H_
