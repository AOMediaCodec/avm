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
#include <float.h>
#include <limits.h>
#include <math.h>

#include "config/avm_scale_rtcd.h"
#include "config/av2_rtcd.h"

#include "avm_dsp/avm_dsp_common.h"
#include "avm_dsp/binary_codes_writer.h"
#include "avm_dsp/mathutils.h"
#include "avm_dsp/psnr.h"
#include "avm_mem/avm_mem.h"
#include "avm_ports/mem.h"
#include "avm_ports/system_state.h"
#include "av2/common/av2_common_int.h"
#include "av2/common/bru.h"
#include "av2/common/quant_common.h"
#include "av2/common/restoration.h"

#include "av2/encoder/av2_quantize.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/ethread.h"
#include "av2/encoder/picklpf.h"
#include "av2/encoder/pickrst.h"

#include "third_party/vector/vector.h"

// Search level 0 - search all drl candidates
// Search level 1 - search drl candidates 0 and the best one for the current RU
// Search level 2 - search only the best drl candidate for the current RU
#define MERGE_DRL_SEARCH_LEVEL 1

static int64_t count_frame_filter_hdr_bits_exact(
    int plane, const WienerNonsepInfo *filter, const WienerNonsepInfoBank *bank,
    const WienernsFilterParameters *nsfilter_params, int wiener_class_id,
    int nopcw, int include_match_idx);

// Number of elements needed in the temporary buffer for
// compute_wienerns_filter* functions.
#define WIENERNS_A_SIZE (WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX)
#define WIENERNS_b_SIZE (WIENERNS_TAPS_MAX)
#define WIENERNS_R_SIZE \
  (WIENERNS_MAX_CLASSES * WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX)
#define WIENERNS_B_SIZE (WIENERNS_MAX_CLASSES * WIENERNS_TAPS_MAX)
#define WIENERNS_TMPBUF_SIZE (WIENERNS_R_SIZE + WIENERNS_B_SIZE + 1)

typedef int64_t (*sse_part_extractor_type)(const YV12_BUFFER_CONFIG *a,
                                           const YV12_BUFFER_CONFIG *b,
                                           int hstart, int width, int vstart,
                                           int height);
#define NUM_EXTRACTORS 3

static const sse_part_extractor_type sse_part_extractors[NUM_EXTRACTORS] = {
  avm_highbd_get_y_sse_part,
  avm_highbd_get_u_sse_part,
  avm_highbd_get_v_sse_part,
};

static int64_t sse_restoration_unit(const RestorationTileLimits *limits,
                                    const YV12_BUFFER_CONFIG *src,
                                    const YV12_BUFFER_CONFIG *dst, int plane) {
  return sse_part_extractors[plane](
      src, dst, limits->h_start, limits->h_end - limits->h_start,
      limits->v_start, limits->v_end - limits->v_start);
}

typedef struct {
  // The best coefficients for Non-sep Wiener restoration.
  WienerNonsepInfo wienerns_info;

  // The sum of squared errors for this rtype.
  int64_t sse[RESTORE_SWITCHABLE_TYPES];

  // The rtype to use for this unit given a frame rtype as
  // index. Indices: PC_WIENER, WIENER_NONSEP, SWITCHABLE.
  RestorationType best_rtype[RESTORE_TYPES - 1];

  // indicate the unit is skipped due to BRU (so no signaling)
  int bru_unit_skipped;
} RestUnitSearchInfo;

typedef struct {
  const YV12_BUFFER_CONFIG *src;
  YV12_BUFFER_CONFIG *dst;

  const AV2_COMMON *cm;
  const MACROBLOCK *x;
  int plane;
  int plane_width;
  int plane_height;
  RestUnitSearchInfo *rusi;
  RestUnitSearchInfo *rusi_bak;

  // Switchable-aware frame-level filter search state.
  WienerNonsepInfo sw_frame_filters;
  WienerNonsepInfoBank sw_frame_filter_bank;
  double sw_frame_filter_cost;
  int sw_best_num_filter_classes;
  uint8_t sw_temporal_pred_flag;
  int8_t sw_rst_ref_pic_idx;
  int sw_frame_filters_valid;

  // Speed features
  const LOOP_FILTER_SPEED_FEATURES *lpf_sf;
  const LC_DEC_SPEED_FEATURES *lc_sf;

  uint16_t *dgd_buffer;
  int dgd_stride;
  const uint16_t *src_buffer;
  int src_stride;
  // Indicates whether classification has been computed and buffered.
  int classification_is_buffered;
  // Helps prevent search_switchable from punishing frame level filters
  int adjust_switchable_for_frame_filters;

  // sse and bits are initialised by reset_rsc in search_rest_type
  int64_t sse;
  int64_t bits;
  int tile_stripe0;
  // Helps convert tile-localized RU indices to frame RU indices.
  int ru_idx_base;

  WienerNonsepInfoBank wienerns_bank;

  // Vector storing statistics for all RUs.
  Vector *wienerns_stats;

  // Number of classes in the initial wienerns stat calculation.
  int num_stats_classes;
  // Number of classes in the wienerns filtering calculation.
  int num_filter_classes;
  // Best number of classes for frame filters.
  int best_num_filter_classes;
  // Whether frame-level filters are on or off.
  int frame_filters_on;

  WienerNonsepInfoBank frame_filter_bank;
  double frame_filter_cost;
  double frame_filters_total_cost;
  int num_wiener_nonsep;  // debug: number of RESTORE_WIENER_NONSEP RUs.

  const uint16_t *luma;
  uint16_t *luma_buf;
  const uint16_t *luma_stat;
  uint16_t *luma_stat_buf;
  int luma_stride;

  RestorationLineBuffers *rlbs;
  // Temporary storage used by *wienerns_filter* functions.
  double *wienerns_tmpbuf;

  bool tskip_zero_flag;

  // This vector holds the most recent list of units with merged coefficients.
  Vector *unit_stack;
  // This vector holds a list of rest_unit indices to be considered for merging
  // for a given drl candidate to be examined. Note that the unit_stack above
  // includes all previous RUs covering all entries in the drl list, but only
  // a subset needs to be considered for merging for a given drl candidate.
  Vector *unit_indices;
  // whether frame filter is predicted from a reference picture
  uint8_t temporal_pred_flag;
  // reference picture index for frame level filter prediction
  int8_t rst_ref_pic_idx;
  WienerNonsepInfo frame_filters;
  AV2PixelRect tile_rect;

  // Scratch buffer for av2_loop_restoration_filter_unit(), shared with the LR
  // apply, which never runs at the same time.
  uint16_t *stripe_buf;
  // One scratch buffer per worker, LR_STRIPE_BUF_STRIDE apart. NULL with one
  // worker.
  uint16_t *worker_stripe_bufs;
  // Error of each RU in wienerns_stats with the frame filters being tried.
  int64_t *unit_errors;
  // Scratch memory for the RU stats, one per worker.
  struct WienernsStatsScratch *stats_scratch;

  // Encoder workers used to compute RU stats in parallel.
  AVxWorker *workers;
  int num_workers;
  // Worker contexts and per-tile results of the multi-thread RD search. NULL
  // with one thread.
  struct RdTileWorker *tile_workers;
  int num_tile_workers;
  struct RdTileResult *tile_results;
} RestSearchCtxt;

// Runs hook on the LR search workers. The hooks never fail and must not raise
// errors.
static void lr_run_workers(const RestSearchCtxt *rsc, int num_workers,
                           AVxWorkerHook hook, void *data1, void *data2,
                           size_t data2_size) {
  const int ok = av2_run_workers(rsc->workers, num_workers, hook, data1, data2,
                                 data2_size);
  assert(ok);
  (void)ok;
}

// RU statistics for solving Wiener filters.
typedef struct RstUnitStats {
  double A[WIENERNS_R_SIZE];
  double b[WIENERNS_B_SIZE];
  double weight;  // Importance of this stat in the frame.
  int64_t real_sse;
  int num_stats_classes;
  RestorationTileLimits limits;
  int num_pixels_in_class[WIENERNS_MAX_CLASSES];  // debug.
  int ru_idx;                                     // debug.
  int ru_idx_in_tile;                             // debug.
  int plane;                                      // debug.
} RstUnitStats;

typedef struct RstUnitSnapshot {
  RestorationTileLimits limits;
  int rest_unit_idx;  // update filter value and sse as needed
  int64_t current_sse;
  int64_t current_bits;
  int64_t merge_sse;
  int64_t merge_bits;
  int64_t merge_sse_cand;
  int64_t merge_bits_cand;
  // Difference between the SSE obtained by filtering this RU with its own
  // filter and the SSE predicted for that filter from the RU statistics. Used
  // to calibrate statistics-domain merge evaluations.
  double stat_sse_offset;
  // Pointers to respective stats in RstUnitStats.
  const double *A;
  const double *b;
  // Nonseparable Wiener filter info.
  WienerNonsepInfoBank ref_wienerns_bank;
} RstUnitSnapshot;

static AVM_INLINE void reset_all_banks(RestSearchCtxt *rsc) {
  av2_reset_wienerns_bank(&rsc->wienerns_bank,
                          rsc->cm->quant_params.base_qindex,
                          rsc->num_filter_classes, rsc->plane != AVM_PLANE_Y);
}

static void get_ru_limits_in_tile(const AV2_COMMON *cm, int plane, int tile_row,
                                  int tile_col, int *ru_row_start,
                                  int *ru_row_end, int *ru_col_start,
                                  int *ru_col_end) {
  TileInfo tile_info;
  av2_tile_set_row(&tile_info, cm, tile_row);
  av2_tile_set_col(&tile_info, cm, tile_col);
  assert(tile_info.mi_row_start < tile_info.mi_row_end);
  assert(tile_info.mi_col_start < tile_info.mi_col_end);

  *ru_row_start = 0;
  *ru_col_start = 0;
  *ru_row_end = 0;
  *ru_col_end = 0;
  int rrow0, rrow1, rcol0, rcol1;
  // Scan SBs row by row, left to right to find first SB that has RU info in it.
  int found = 0;
  for (int mi_row = tile_info.mi_row_start;
       mi_row < tile_info.mi_row_end && !found; mi_row += cm->mib_size) {
    for (int mi_col = tile_info.mi_col_start; mi_col < tile_info.mi_col_end;
         mi_col += cm->mib_size) {
      if (av2_loop_restoration_corners_in_sb(cm, plane, mi_row, mi_col,
                                             cm->sb_size, &rcol0, &rcol1,
                                             &rrow0, &rrow1)) {
        *ru_row_start = rrow0;  // this is the RU row start limit in RU terms.
        *ru_col_start = rcol0;  // this is the RU col start limit in RU terms.
        found = 1;
        break;
      }
    }
  }
  // Scan SBs in reverse row by row, right to left to find first SB that has RU
  // info in it.
  found = 0;
  const int sb_mi_row_end =
      tile_info.mi_row_end - 1 - (tile_info.mi_row_end - 1) % cm->mib_size;
  const int sb_mi_col_end =
      tile_info.mi_col_end - 1 - (tile_info.mi_col_end - 1) % cm->mib_size;
  for (int mi_row = sb_mi_row_end; mi_row >= tile_info.mi_row_start && !found;
       mi_row -= cm->mib_size) {
    for (int mi_col = sb_mi_col_end; mi_col >= tile_info.mi_col_start;
         mi_col -= cm->mib_size) {
      if (av2_loop_restoration_corners_in_sb(cm, plane, mi_row, mi_col,
                                             cm->sb_size, &rcol0, &rcol1,
                                             &rrow0, &rrow1)) {
        *ru_row_end = rrow1;  // this is the RU row end limit in RU terms.
        *ru_col_end = rcol1;  // this is the RU col end limit in RU terms.
        found = 1;
        break;
      }
    }
  }
}

static AVM_INLINE void rsc_on_tile(void *priv, int idx_base, int tile_row,
                                   int tile_col) {
  RestSearchCtxt *rsc = (RestSearchCtxt *)priv;
  reset_all_banks(rsc);
  const int is_uv = rsc->plane != AVM_PLANE_Y;
  TileInfo tile_info;
  av2_tile_init(&tile_info, rsc->cm, tile_row, tile_col);
  rsc->tile_rect = av2_get_tile_rect(&tile_info, rsc->cm, is_uv);
  rsc->tile_stripe0 = get_top_stripe_idx_in_tile(tile_row, tile_col, rsc->cm,
                                                 RESTORATION_PROC_UNIT_SIZE,
                                                 RESTORATION_UNIT_OFFSET);
  rsc->ru_idx_base = idx_base;
  int ru_row_start, ru_row_end;
  int ru_col_start, ru_col_end;
  get_ru_limits_in_tile(rsc->cm, rsc->plane, tile_row, tile_col, &ru_row_start,
                        &ru_row_end, &ru_col_start, &ru_col_end);
}

static AVM_INLINE void reset_rsc(RestSearchCtxt *rsc) {
  rsc->sse = 0;
  rsc->bits = 0;
  avm_vector_clear(rsc->unit_stack);
  avm_vector_clear(rsc->unit_indices);
}

static AVM_INLINE void init_rsc(RestSearchCtxt *rsc, int plane) {
  const AV2_COMMON *cm = rsc->cm;
  const YV12_BUFFER_CONFIG *src = rsc->src;
  const YV12_BUFFER_CONFIG *dgd = &cm->cur_frame->buf;
  const int is_uv = plane != AVM_PLANE_Y;

  rsc->plane = plane;
  rsc->plane_width = src->widths[is_uv];
  rsc->plane_height = src->heights[is_uv];
  rsc->dgd_buffer = dgd->buffers[plane];
  rsc->dgd_stride = dgd->strides[is_uv];
  rsc->src_buffer = src->buffers[plane];
  rsc->src_stride = src->strides[is_uv];
  assert(src->widths[is_uv] == dgd->widths[is_uv]);
  assert(src->heights[is_uv] == dgd->heights[is_uv]);
  rsc->classification_is_buffered = 0;
  rsc->adjust_switchable_for_frame_filters = 0;
  rsc->num_stats_classes = default_num_classes(plane);
  rsc->num_filter_classes = rsc->num_stats_classes;
  rsc->best_num_filter_classes = rsc->num_filter_classes;
  rsc->frame_filters_on = 0;
  rsc->num_wiener_nonsep = 0;
  rsc->tskip_zero_flag = 0;
  rsc->temporal_pred_flag = 0;
  rsc->rst_ref_pic_idx = -1;
  rsc->tile_rect = av2_whole_frame_rect(cm, is_uv);
  reset_all_banks(rsc);
}

static int64_t try_restoration_unit_with_buf(
    const RestSearchCtxt *rsc, const RestorationTileLimits *limits,
    const AV2PixelRect *tile_rect, const RestorationUnitInfo *rui,
    uint16_t *stripe_buf) {
  const AV2_COMMON *const cm = rsc->cm;
  const int plane = rsc->plane;
  const int is_uv = plane > 0;
  const RestorationInfo *rsi = &cm->rst_info[plane];
  RestorationLineBuffers *rlbs = rsc->rlbs;
  const int bit_depth = cm->seq_params.bit_depth;

  const YV12_BUFFER_CONFIG *fts = &cm->cur_frame->buf;
  // TODO(yunqing): For now, only use optimized LR filter in decoder. Can be
  // also used in encoder.
  const int optimized_lr = 0;
  av2_loop_restoration_filter_unit(
      limits, rui, &rsi->boundaries, rlbs, tile_rect, rsc->tile_stripe0,
      is_uv && cm->seq_params.subsampling_x,
      is_uv && cm->seq_params.subsampling_y, bit_depth, fts->buffers[plane],
      fts->strides[is_uv], rsc->dst->buffers[plane], rsc->dst->strides[is_uv],
      rsc->plane_width, cm->seq_params.disable_loopfilters_across_tiles,
      optimized_lr, stripe_buf);

  return sse_restoration_unit(limits, rsc->src, rsc->dst, plane);
}

static int64_t try_restoration_unit(const RestSearchCtxt *rsc,
                                    const RestorationTileLimits *limits,
                                    const AV2PixelRect *tile_rect,
                                    const RestorationUnitInfo *rui) {
  return try_restoration_unit_with_buf(rsc, limits, tile_rect, rui,
                                       rsc->stripe_buf);
}

static void initialize_rui_for_nonsep_search(const RestSearchCtxt *rsc,
                                             RestorationUnitInfo *rui) {
  memset(rui, 0, sizeof(*rui));
  rui->wiener_class_id_restrict = -1;
  rui->wiener_class_id = rsc->cm->mi_params.wiener_class_id[rsc->plane];
  rui->wiener_class_id_stride =
      rsc->cm->mi_params.wiener_class_id_stride[rsc->plane];
  rui->tskip = rsc->cm->mi_params.tx_skip[rsc->plane];
  rui->tskip_stride = rsc->cm->mi_params.tx_skip_stride[rsc->plane];
  rui->base_qindex = rsc->cm->quant_params.base_qindex;
  if (rsc->plane != AVM_PLANE_Y)
    rui->qindex_offset = rsc->plane == AVM_PLANE_U
                             ? rsc->cm->quant_params.u_ac_delta_q
                             : rsc->cm->quant_params.v_ac_delta_q;
  else
    rui->qindex_offset = 0;
  rui->luma = rsc->luma;
  rui->luma_stride = rsc->luma_stride;
  rui->plane = rsc->plane;
  rui->wienerns_info.num_classes = rsc->num_filter_classes;
  rui->tskip_zero_flag = rsc->tskip_zero_flag;
  rui->skip_pcwiener_filtering = 0;
}

// Populates the mode-info of rui
static AVM_INLINE void set_rui_mbmi_index(const RestSearchCtxt *rsc,
                                          const RestorationTileLimits *limits,
                                          RestorationUnitInfo *rui) {
  const int ss_x = (rsc->plane > 0) && rsc->cm->seq_params.subsampling_x;
  const int ss_y = (rsc->plane > 0) && rsc->cm->seq_params.subsampling_y;
  const int start_mi_x = limits->h_start >> (MI_SIZE_LOG2 - ss_x);
  const int start_mi_y = limits->v_start >> (MI_SIZE_LOG2 - ss_y);
  const int mbmi_idx =
      get_mi_grid_idx(&rsc->cm->mi_params, start_mi_y, start_mi_x);
  rui->mbmi_ptr = rsc->cm->mi_params.mi_grid_base + mbmi_idx;
  rui->ss_x = ss_x;
  rui->ss_y = ss_y;
  rui->mi_stride = rsc->cm->mi_params.mi_stride;
  rui->lossless_segment = rsc->cm->features.lossless_segment;
  rui->cm = rsc->cm;
}

static int count_pc_wiener_bits() {
  // No side-information for now.
  return 0;
}

static AVM_INLINE void search_pc_wiener_visitor(
    const RestorationTileLimits *limits, const AV2PixelRect *tile_rect,
    int rest_unit_idx, int rest_unit_idx_seq, void *priv,
    RestorationLineBuffers *rlbs) {
  (void)tile_rect;
  (void)rlbs;
  (void)rest_unit_idx_seq;

  RestSearchCtxt *rsc = (RestSearchCtxt *)priv;
  RestUnitSearchInfo *rusi = &rsc->rusi[rest_unit_idx];

  const int bit_depth = rsc->cm->seq_params.bit_depth;
  const MACROBLOCK *const x = rsc->x;
  const int64_t bits_none = x->mode_costs.pc_wiener_restore_cost[0];

  const int pcwiener_disabled =
      rsc->plane > 0 ||
      (rsc->cm->seq_params.lr_tools_disable_mask[AVM_PLANE_Y] &
       (1 << RESTORE_PC_WIENER));

  // This routine is called (i) when the rtype = RESTORE_PC_WIENER or (ii) when
  // handling frame filters with rtype = RESTORE_WIENER_NONSEP.
  // (i) Run the full pc-wiener, i.e., don't skip, if pc-wiener is not disabled.
  // (Disabling can be accomplished by config or the plane being chroma.)
  // (ii) If disabled, skip only if the number of filter classes for frame
  // filters is one.
  bool skip_search = pcwiener_disabled && rsc->num_filter_classes == 1;
  if (rusi->bru_unit_skipped) {
    skip_search = true;
  }
  if (skip_search) {
    rsc->bits += bits_none;
    rsc->sse += rusi->sse[RESTORE_NONE];
    rusi->best_rtype[RESTORE_PC_WIENER - 1] = RESTORE_NONE;
    rusi->sse[RESTORE_PC_WIENER] = INT64_MAX;
    return;
  }

  RestorationUnitInfo rui;
  initialize_rui_for_nonsep_search(rsc, &rui);
  set_rui_mbmi_index(rsc, limits, &rui);
  // Only need the classification if running for frame filters.
  rui.skip_pcwiener_filtering = pcwiener_disabled ? 1 : 0;

  rui.restoration_type = RESTORE_PC_WIENER;
  rusi->sse[RESTORE_PC_WIENER] =
      try_restoration_unit(rsc, limits, &rsc->tile_rect, &rui);

  double cost_none = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      x->rdmult, bits_none >> 4, rusi->sse[RESTORE_NONE], bit_depth);

  if (pcwiener_disabled) {
    rusi->best_rtype[RESTORE_PC_WIENER - 1] = RESTORE_NONE;
    rsc->sse += rusi->sse[RESTORE_NONE];
    rsc->bits += bits_none;
    return;
  }
  const int64_t bits_pc_wiener =
      x->mode_costs.pc_wiener_restore_cost[1] +
      (count_pc_wiener_bits() << AV2_PROB_COST_SHIFT);
  double cost_pc_wiener = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      x->rdmult, bits_pc_wiener >> 4, rusi->sse[RESTORE_PC_WIENER], bit_depth);

  RestorationType rtype =
      (cost_pc_wiener < cost_none) ? RESTORE_PC_WIENER : RESTORE_NONE;
  rusi->best_rtype[RESTORE_PC_WIENER - 1] = rtype;

  rsc->sse += rusi->sse[rtype];
  rsc->bits += (cost_pc_wiener < cost_none) ? bits_pc_wiener : bits_none;
  // No side-information for now to copy to info.
}

// If limits != NULL, calculates error for current restoration unit.
// Otherwise, calculates error for all units in the stack using stored limits.
static int64_t calc_finer_tile_search_error(const RestSearchCtxt *rsc,
                                            const RestorationTileLimits *limits,
                                            const AV2PixelRect *tile,
                                            RestorationUnitInfo *rui) {
  int64_t err = 0;
  if (limits != NULL) {
    set_rui_mbmi_index(rsc, limits, rui);
    err = try_restoration_unit(rsc, limits, tile, rui);
  } else {
    Vector *current_unit_stack = rsc->unit_stack;
    Vector *current_unit_indices = rsc->unit_indices;
    int n = 0;
    int idx = *(int *)avm_vector_const_get(current_unit_indices, n);
    VECTOR_FOR_EACH(current_unit_stack, listed_unit) {
      RstUnitSnapshot *old_unit = (RstUnitSnapshot *)(listed_unit.pointer);
      if (old_unit->rest_unit_idx == idx && !rsc->rusi[idx].bru_unit_skipped) {
        set_rui_mbmi_index(rsc, &old_unit->limits, rui);
        err += try_restoration_unit(rsc, &old_unit->limits, tile, rui);
        n++;
        if (n >= (int)current_unit_indices->size) break;
        idx = *(int *)avm_vector_const_get(current_unit_indices, n);
      }
    }
  }
  return err;
}

// This function resets the dst buffers using the correct filters.
static int64_t reset_unit_stack_dst_buffers(const RestSearchCtxt *rsc,
                                            const RestorationTileLimits *limits,
                                            const AV2PixelRect *tile,
                                            RestorationUnitInfo *rui) {
  int64_t err = 0;
  if (limits != NULL) {
    err = try_restoration_unit(rsc, limits, tile, rui);
  } else {
    Vector *current_unit_stack = rsc->unit_stack;
    Vector *current_unit_indices = rsc->unit_indices;
    const int last_idx =
        ((RstUnitSnapshot *)avm_vector_back(current_unit_stack))->rest_unit_idx;

    // Will update filters in rui as we go along. Buffer the rui filters here.
    WienerNonsepInfo last_unit_filters = rui->wienerns_info;
    int n = 0;
    int idx = *(int *)avm_vector_const_get(current_unit_indices, n);
    VECTOR_FOR_EACH(current_unit_stack, listed_unit) {
      RstUnitSnapshot *old_unit = (RstUnitSnapshot *)(listed_unit.pointer);
      RestUnitSearchInfo *old_rusi = &rsc->rusi[old_unit->rest_unit_idx];

      if (old_unit->rest_unit_idx == idx) {
        if (idx == last_idx) {
          // Use the input filters on the last unit.
          copy_nsfilter_taps(&rui->wienerns_info, &last_unit_filters);
        } else {
          // Revert to old unit's filters.
          copy_nsfilter_taps(&rui->wienerns_info, &old_rusi->wienerns_info);
        }
        set_rui_mbmi_index(rsc, &old_unit->limits, rui);
        err += try_restoration_unit(rsc, &old_unit->limits, tile, rui);
        n++;
        if (n >= (int)current_unit_indices->size) break;
        idx = *(int *)avm_vector_const_get(current_unit_indices, n);
      }
    }
#ifndef NDEBUG
    {
      const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
          rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);
      assert(check_wienerns_eq(&rui->wienerns_info, &last_unit_filters,
                               nsfilter_params->ncoeffs, ALL_WIENERNS_CLASSES));
    }
#endif  // NDEBUG
  }
  return err;
}

static AVM_INLINE void search_norestore_visitor(
    const RestorationTileLimits *limits, const AV2PixelRect *tile_rect,
    int rest_unit_idx, int rest_unit_idx_seq, void *priv,
    RestorationLineBuffers *rlbs) {
  (void)tile_rect;
  (void)rlbs;
  (void)rest_unit_idx_seq;

  RestSearchCtxt *rsc = (RestSearchCtxt *)priv;
  RestUnitSearchInfo *rusi = &rsc->rusi[rest_unit_idx];
  if (rusi->bru_unit_skipped) {
    rusi->sse[RESTORE_NONE] = 0;
    return;
  }
  rusi->sse[RESTORE_NONE] = sse_restoration_unit(
      limits, rsc->src, &rsc->cm->cur_frame->buf, rsc->plane);

  rsc->sse += rusi->sse[RESTORE_NONE];
}

static int64_t count_wienerns_bits(
    int plane, const ModeCosts *mode_costs,
    const WienerNonsepInfo *wienerns_info, const WienerNonsepInfoBank *bank,
    const WienernsFilterParameters *nsfilter_params, int wiener_class_id) {
  (void)mode_costs;
  int is_uv = (plane != AVM_PLANE_Y);
  int64_t bits = 0;
  int skip_filter_write_for_class[WIENERNS_MAX_CLASSES] = { 0 };
  int ref_for_class[WIENERNS_MAX_CLASSES] = { 0 };

  int c_id_begin = 0;
  int c_id_end = wienerns_info->num_classes;
  if (wiener_class_id != ALL_WIENERNS_CLASSES) {
    c_id_begin = wiener_class_id;
    c_id_end = wiener_class_id + 1;
  }
  for (int c_id = c_id_begin; bank && c_id < c_id_end; ++c_id) {
    const int ref = wienerns_info->bank_ref_for_class[c_id];
    const WienerNonsepInfo *ref_wienerns_info =
        av2_constref_from_wienerns_bank(bank, ref, c_id);
    const int equal_ref = check_wienerns_eq(wienerns_info, ref_wienerns_info,
                                            nsfilter_params->ncoeffs, c_id);
    for (int k = 0; k < bank->bank_size_for_class[c_id] - 1; ++k) {
      const int match = (k == ref);
      bits += (1 << AV2_PROB_COST_SHIFT);
      if (match) break;
    }
    bits += mode_costs->merged_param_cost[equal_ref];
    skip_filter_write_for_class[c_id] = equal_ref;
    ref_for_class[c_id] = ref;
  }
  const int (*length_cost)[2] = mode_costs->wienerns_length_cost;
  const int *uv_sym_cost = mode_costs->wienerns_uv_sym_cost;
  const int (*cost_4part)[4] = mode_costs->wienerns_4part_cost;
  const int (*wienerns_coeffs)[WIENERNS_COEFCFG_LEN] = nsfilter_params->coeffs;

  assert(c_id_begin >= 0);
  assert(c_id_end <= WIENERNS_MAX_CLASSES);
  WienerNonsepInfo def_wienerns_info;
  if (!bank)
    set_default_wienerns_fromparams(&def_wienerns_info, c_id_end,
                                    nsfilter_params);
  for (int c_id = c_id_begin; c_id < c_id_end; ++c_id) {
    if (skip_filter_write_for_class[c_id]) continue;
    const WienerNonsepInfo *ref_wienerns_info;
    if (bank) {
      ref_wienerns_info =
          av2_constref_from_wienerns_bank(bank, ref_for_class[c_id], c_id);
    } else {
      ref_wienerns_info = &def_wienerns_info;
    }

    const int16_t *wienerns_info_nsfilter =
        const_nsfilter_taps(wienerns_info, c_id);
    const int16_t *ref_wienerns_info_nsfilter =
        const_nsfilter_taps(ref_wienerns_info, c_id);

    const int beg_feat = 0;
    int end_feat = nsfilter_params->ncoeffs;
    int ncoeffs1, ncoeffs2;
    int ncoeffs =
        config2ncoeffs(&nsfilter_params->nsfilter_config, &ncoeffs1, &ncoeffs2);
    assert(nsfilter_params->ncoeffs == ncoeffs);
    (void)ncoeffs;
    int s;
    for (s = 0; s < nsfilter_params->nsubsets; ++s) {
      int i;
      for (i = 0; i < end_feat; ++i) {
        if (nsfilter_params->subset_config[s][i] == 0 &&
            wienerns_info_nsfilter[i] != 0)
          break;
      }
      if (i == end_feat) break;
    }
    assert(s < nsfilter_params->nsubsets);
    int s_ = s;
    for (int i = 0; i < nsfilter_params->nsubsets - 1; ++i) {
      const int filter_length_bit = (s_ > 0);
      bits += length_cost[is_uv][filter_length_bit];
      if (!filter_length_bit) break;
      s_--;
    }
    assert((end_feat & 1) == 0);

    int sym = 1;
    if (!skip_sym_bit(nsfilter_params, s)) {
      for (int i = beg_feat; i < end_feat; i++) {
        if (!nsfilter_params->subset_config[s][i]) continue;
        const int is_asym_coeff =
            (i < nsfilter_params->nsfilter_config.asymmetric ||
             (i >= ncoeffs1 &&
              i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
        if (!is_asym_coeff) continue;
        if (wienerns_info_nsfilter[i + 1] != wienerns_info_nsfilter[i]) {
          sym = 0;
          break;
        }
        i++;
      }
      assert(is_uv);
      bits += uv_sym_cost[sym];
    }

    for (int i = beg_feat; i < end_feat; ++i) {
      if (!nsfilter_params->subset_config[s][i]) continue;
      const int is_asym_coeff =
          (i < nsfilter_params->nsfilter_config.asymmetric ||
           (i >= ncoeffs1 &&
            i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
      bits += avm_count_4part_wref(
          ref_wienerns_info_nsfilter[i] -
              wienerns_coeffs[i - beg_feat][WIENERNS_MIN_ID],
          wienerns_info_nsfilter[i] -
              wienerns_coeffs[i - beg_feat][WIENERNS_MIN_ID],
          cost_4part[wienerns_coeffs[i - beg_feat][WIENERNS_PAR_ID]],
          wienerns_coeffs[i - beg_feat][WIENERNS_BIT_ID], AV2_PROB_COST_SHIFT);
      if (sym && is_asym_coeff) {
        // Don't code symmetrical taps
        assert(wienerns_info_nsfilter[i + 1] == wienerns_info_nsfilter[i]);
        i += 1;
      }
    }
  }
  return bits;
}

static int64_t count_wienerns_bits_set(
    int plane, const ModeCosts *mode_costs, WienerNonsepInfo *info,
    const WienerNonsepInfoBank *bank,
    const WienernsFilterParameters *nsfilter_params, int wiener_class_id) {
  // TODO: Add match_indices bits when needed.
  int64_t total_bits = 0;
  int c_id_begin = 0;
  int c_id_end = info->num_classes;
  if (wiener_class_id != ALL_WIENERNS_CLASSES) {
    c_id_begin = wiener_class_id;
    c_id_end = wiener_class_id + 1;
  }
  for (int c_id = c_id_begin; c_id < c_id_end; ++c_id) {
    int64_t best_bits = INT64_MAX;
    int best_ref = -1;
    for (int ref = 0;
         ref < AVMMAX(1, bank ? bank->bank_size_for_class[c_id] : 0); ++ref) {
      info->bank_ref_for_class[c_id] = ref;
      const int64_t bits = count_wienerns_bits(plane, mode_costs, info, bank,
                                               nsfilter_params, c_id);
      if (bits < best_bits) {
        best_bits = bits;
        best_ref = ref;
      }
    }
    total_bits += best_bits;
    info->bank_ref_for_class[c_id] = AVMMAX(0, best_ref);
  }
  return total_bits;
}

#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define MIN(a, b) ((a) > (b) ? (b) : (a))

#define FINER_UPDATE_BANK 1
static void initialize_bank_with_best_frame_filter_match(
    const RestSearchCtxt *rsc, WienerNonsepInfo *filter,
    WienerNonsepInfoBank *bank, int reset_dict);

static int get_subset_from_nsfilter(
    const WienernsFilterParameters *nsfilter_params, int16_t *nsfilter) {
  const int beg_feat = 0;
  const int end_feat = nsfilter_params->ncoeffs;
  for (int s = 0; s < nsfilter_params->nsubsets; ++s) {
    int i;
    for (i = beg_feat; i < end_feat; ++i) {
      if (!nsfilter_params->subset_config[s][i] && nsfilter[i]) break;
    }
    if (i == end_feat) return s;
  }
  return -1;
}

typedef struct {
  int64_t *best_err;
  double *best_cost;
  WienerNonsepInfo *best;
  WienerNonsepInfoBank **ref_bank_ptr;
  WienerNonsepInfoBank **cur_bank_ptr;
  int *reset_dict;
} FinerSearchState;

static int eval_wienerns_candidate(
    const RestSearchCtxt *rsc, const RestorationTileLimits *limits,
    const AV2PixelRect *tile_rect, RestorationUnitInfo *rui,
    const WienernsFilterParameters *nsfilter_params, int wiener_class_id,
    int c_id, FinerSearchState *st) {
  const MACROBLOCK *const x = rsc->x;
  const int64_t err = calc_finer_tile_search_error(rsc, limits, tile_rect, rui);
  if (rsc->frame_filters_on) {
    initialize_bank_with_best_frame_filter_match(
        rsc, &rui->wienerns_info, *st->cur_bank_ptr, *st->reset_dict);
    *st->reset_dict = 0;
  }
  const int c_id_for_bits =
      wiener_class_id == ALL_WIENERNS_CLASSES ? ALL_WIENERNS_CLASSES : c_id;
  int64_t bits;
  if (rsc->frame_filters_on && rsc->lpf_sf->wienerns_switchable_opt) {
    const int nopcw =
        disable_pcwiener_filters_in_framefilters(&rsc->cm->seq_params);
    bits = count_frame_filter_hdr_bits_exact(rsc->plane, &rui->wienerns_info,
                                             *st->cur_bank_ptr, nsfilter_params,
                                             c_id_for_bits, nopcw, 1);
  } else {
    bits = count_wienerns_bits_set(rsc->plane, &x->mode_costs,
                                   &rui->wienerns_info, *st->cur_bank_ptr,
                                   nsfilter_params, c_id_for_bits);
  }
  const double cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      x->rdmult, bits >> 4, err, rsc->cm->seq_params.bit_depth);
  if (cost >= *st->best_cost) return 0;
  *st->best_err = err;
  *st->best_cost = cost;
  copy_nsfilter_taps_for_class(st->best, &rui->wienerns_info, c_id);
  if (rsc->frame_filters_on) {
    WienerNonsepInfoBank *tmp_ptr = *st->ref_bank_ptr;
    *st->ref_bank_ptr = *st->cur_bank_ptr;
    *st->cur_bank_ptr = tmp_ptr;
  }
  return 1;
}

// After a per-class refinement pass, restore class c_id's taps to the best
// found and recompute dst so it reflects the winning filter. No-op unless more
// than one class is in play and a class restriction is active.
static void finer_reestablish_dst(const RestSearchCtxt *rsc,
                                  const RestorationTileLimits *limits,
                                  const AV2PixelRect *tile_rect,
                                  RestorationUnitInfo *rui,
                                  const WienerNonsepInfo *best, int c_id,
                                  int c_id_begin, int c_id_end) {
  if (c_id_end - c_id_begin > 1 && rui->wiener_class_id_restrict != -1) {
    copy_nsfilter_taps_for_class(&rui->wienerns_info, best, c_id);
    calc_finer_tile_search_error(rsc, limits, tile_rect, rui);
  }
}

static int64_t finer_tile_search_wienerns(
    const RestSearchCtxt *rsc, const RestorationTileLimits *limits,
    const AV2PixelRect *tile_rect, RestorationUnitInfo *rui,
    const WienernsFilterParameters *nsfilter_params, int ext_search,
    const WienerNonsepInfoBank *reference_wienerns_bank, int wiener_class_id) {
  assert(rsc->plane == rui->plane);
  const MACROBLOCK *const x = rsc->x;
  // WienerNonsepInfo curr = rui->wienerns_info;
  WienerNonsepInfo best = rui->wienerns_info;
  WienerNonsepInfoBank tmp_bank = *reference_wienerns_bank;
  WienerNonsepInfoBank *ref_bank_ptr = &tmp_bank;
  WienerNonsepInfoBank *cur_bank_ptr = ref_bank_ptr;
  // If frame filters are on ref_bank_ptr points to the bank matched to the
  // best filters. work_bank is used in trials and gets swapped with
  // ref_bank_ptr as needed.
  WienerNonsepInfoBank work_bank = *reference_wienerns_bank;
  if (rsc->frame_filters_on) {
    cur_bank_ptr = &work_bank;
    *cur_bank_ptr = *ref_bank_ptr;
  }

  const int num_feat = nsfilter_params->ncoeffs;
  const int beg_feat = 0;
  const int end_feat = nsfilter_params->ncoeffs;
  int c_id_begin = wiener_class_id;
  int c_id_end = wiener_class_id + 1;
  rui->wiener_class_id_restrict = wiener_class_id;
  if (wiener_class_id == ALL_WIENERNS_CLASSES) {
    c_id_begin = 0;
    c_id_end = rui->wienerns_info.num_classes;
    rui->wiener_class_id_restrict = -1;
  }
  int64_t best_err = calc_finer_tile_search_error(rsc, limits, tile_rect, rui);
  // When wiener_class_id != ALL_WIENERNS_CLASSES we are calculating bits for
  // wiener_class_id only since that is the filter we are changing. Should be OK
  // since bits for classes outside wiener_class_id are not needed for decisions
  // in this fn.
  int64_t best_bits;
  if (rsc->frame_filters_on && rsc->lpf_sf->wienerns_switchable_opt) {
    const int nopcw =
        disable_pcwiener_filters_in_framefilters(&rsc->cm->seq_params);
    best_bits = count_frame_filter_hdr_bits_exact(
        rsc->plane, &rui->wienerns_info, cur_bank_ptr, nsfilter_params,
        wiener_class_id, nopcw, 1);
  } else {
    best_bits =
        count_wienerns_bits_set(rsc->plane, &x->mode_costs, &rui->wienerns_info,
                                cur_bank_ptr, nsfilter_params, wiener_class_id);
  }
  double best_cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      x->rdmult, best_bits >> 4, best_err, rsc->cm->seq_params.bit_depth);

  const int (*wienerns_coeffs)[WIENERNS_COEFCFG_LEN] = nsfilter_params->coeffs;
  int ncoeffs1, ncoeffs2;
  int ncoeffs =
      config2ncoeffs(&nsfilter_params->nsfilter_config, &ncoeffs1, &ncoeffs2);
  assert(nsfilter_params->ncoeffs == ncoeffs);
  (void)ncoeffs;

  int reset_dict = 1;
  FinerSearchState st = { &best_err,     &best_cost,    &best,
                          &ref_bank_ptr, &cur_bank_ptr, &reset_dict };
  if (rsc->frame_filters_on) {
    assert(wiener_class_id == ALL_WIENERNS_CLASSES);
    copy_nsfilter_taps(&rui->wienerns_info, &best);
    cur_bank_ptr = &work_bank;
    for (int c_id = c_id_begin; c_id < c_id_end; ++c_id) {
      const int bank_ref = 0;
      copy_nsfilter_taps_for_class(
          &rui->wienerns_info,
          av2_constref_from_wienerns_bank(ref_bank_ptr, bank_ref, c_id), c_id);
      rui->wiener_class_id_restrict = c_id;

      if (!eval_wienerns_candidate(rsc, limits, tile_rect, rui, nsfilter_params,
                                   wiener_class_id, c_id, &st)) {
        copy_nsfilter_taps_for_class(&rui->wienerns_info, &best, c_id);
        // Re-establish dst.
        if (c_id_end - c_id_begin > 1 && rui->wiener_class_id_restrict != -1) {
          calc_finer_tile_search_error(rsc, limits, tile_rect, rui);
        }
      }
    }
    copy_nsfilter_taps(&rui->wienerns_info, &best);
    *cur_bank_ptr = *ref_bank_ptr;
  }

  const int refine_iters = rsc->lpf_sf->wienerns_refine_iters;
  for (int c_id = c_id_begin; c_id < c_id_end; ++c_id) {
    int16_t *best_nsfilter = nsfilter_taps(&best, c_id);
    // int16_t *curr_nsfilter = nsfilter_taps(&curr, c_id);
    int16_t *rui_wienerns_info_nsfilter =
        nsfilter_taps(&rui->wienerns_info, c_id);

    const int subset =
        get_subset_from_nsfilter(nsfilter_params, rui_wienerns_info_nsfilter);
    assert(subset != -1);

    // calc_finer_tile_search_error() above sets dst. Update only parts of dst
    // relevant to c_id.
    rui->wiener_class_id_restrict = c_id;
    int src_range = 2;

    int sym = 1;
    int skip_sym = skip_sym_bit(nsfilter_params, subset);
    if (!skip_sym) {
      for (int i = beg_feat; i < end_feat; i++) {
        if (!nsfilter_params->subset_config[subset][i]) continue;
        const int is_asym_coeff =
            (i < nsfilter_params->nsfilter_config.asymmetric ||
             (i >= ncoeffs1 &&
              i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
        if (!is_asym_coeff) continue;
        if (is_asym_coeff && rui_wienerns_info_nsfilter[i + 1] !=
                                 rui_wienerns_info_nsfilter[i]) {
          sym = 0;
          break;
        }
        i++;
      }
    }
    if (skip_sym != 1 && sym) {  // Forced symmetry taps search
      int no_improv = 1;
      for (int s = 0; s < refine_iters; ++s) {
        for (int i = beg_feat; i < end_feat; i++) {
          if (!nsfilter_params->subset_config[subset][i]) continue;
          const int is_asym_coeff =
              (i < nsfilter_params->nsfilter_config.asymmetric ||
               (i >= ncoeffs1 &&
                i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
          if (!is_asym_coeff) continue;
          int cval = (rui_wienerns_info_nsfilter[i] +
                      rui_wienerns_info_nsfilter[i + 1]) /
                     2;
          int cmin = MAX(cval - src_range,
                         wienerns_coeffs[i - beg_feat][WIENERNS_MIN_ID]);
          int cmax =
              MIN(cval + src_range,
                  wienerns_coeffs[i - beg_feat][WIENERNS_MIN_ID] +
                      (1 << wienerns_coeffs[i - beg_feat][WIENERNS_BIT_ID]));
          for (int ci = cmin; ci < cmax; ++ci) {
            rui_wienerns_info_nsfilter[i] = ci;
            rui_wienerns_info_nsfilter[i + 1] = ci;
            if (eval_wienerns_candidate(rsc, limits, tile_rect, rui,
                                        nsfilter_params, wiener_class_id, c_id,
                                        &st))
              no_improv = 0;
          }
          rui_wienerns_info_nsfilter[i] = best_nsfilter[i];
          rui_wienerns_info_nsfilter[i + 1] = best_nsfilter[i + 1];
          i++;
        }
        if (no_improv) {
          break;
        }
        copy_nsfilter_taps_for_class(&rui->wienerns_info, &best, c_id);
      }
    }

    for (int s = 0; s < refine_iters; ++s) {
      int no_improv = 1;
      for (int i = beg_feat; i < end_feat; ++i) {
        if (!nsfilter_params->subset_config[subset][i]) continue;
        const int is_asym_coeff =
            (i < nsfilter_params->nsfilter_config.asymmetric ||
             (i >= ncoeffs1 &&
              i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
        if (is_asym_coeff && skip_sym == 2) continue;
        int cval = rui_wienerns_info_nsfilter[i];
        int cmin = MAX(rui_wienerns_info_nsfilter[i] - src_range,
                       wienerns_coeffs[i - beg_feat][WIENERNS_MIN_ID]);
        int cmax =
            MIN(rui_wienerns_info_nsfilter[i] + src_range,
                wienerns_coeffs[i - beg_feat][WIENERNS_MIN_ID] +
                    (1 << wienerns_coeffs[i - beg_feat][WIENERNS_BIT_ID]));

        for (int ci = cmin; ci < cmax; ++ci) {
          if (ci == cval) {
            continue;
          }
          rui_wienerns_info_nsfilter[i] = ci;
          if (eval_wienerns_candidate(rsc, limits, tile_rect, rui,
                                      nsfilter_params, wiener_class_id, c_id,
                                      &st))
            no_improv = 0;
        }
        rui_wienerns_info_nsfilter[i] = best_nsfilter[i];
      }
      if (no_improv) {
        break;
      }
      copy_nsfilter_taps_for_class(&rui->wienerns_info, &best, c_id);
      // copy_nsfilter_taps_for_class(&curr, &rui->wienerns_info, c_id);
    }
    if (refine_iters)
      finer_reestablish_dst(rsc, limits, tile_rect, rui, &best, c_id,
                            c_id_begin, c_id_end);
  }
  copy_nsfilter_taps(&rui->wienerns_info, &best);
  if (rsc->frame_filters_on) {
    *cur_bank_ptr = *ref_bank_ptr;
  }

  if (!ext_search) return best_err;

  // Try reducing filter complexity by forcing asymmetrical parts
  // to be symmetrical
  if (nsfilter_params->nsfilter_config.asymmetric +
          nsfilter_params->nsfilter_config.asymmetric2 >
      0) {
    for (int c_id = c_id_begin; c_id < c_id_end; ++c_id) {
      int16_t *rui_wienerns_info_nsfilter =
          nsfilter_taps(&rui->wienerns_info, c_id);
      const int subset =
          get_subset_from_nsfilter(nsfilter_params, rui_wienerns_info_nsfilter);
      assert(subset != -1);
      rui->wiener_class_id_restrict = c_id;
      for (int i = beg_feat; i < end_feat; i++) {
        if (!nsfilter_params->subset_config[subset][i]) continue;
        const int is_asym_coeff =
            (i < nsfilter_params->nsfilter_config.asymmetric ||
             (i >= ncoeffs1 &&
              i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
        if (!is_asym_coeff) continue;
        int avg = ROUND_POWER_OF_TWO(
            rui_wienerns_info_nsfilter[i] + rui_wienerns_info_nsfilter[i + 1],
            1);
        rui_wienerns_info_nsfilter[i] = avg;
        rui_wienerns_info_nsfilter[i + 1] = avg;
        i++;
      }
      if (!eval_wienerns_candidate(rsc, limits, tile_rect, rui, nsfilter_params,
                                   wiener_class_id, c_id, &st)) {
        copy_nsfilter_taps_for_class(&rui->wienerns_info, &best, c_id);
      }
      finer_reestablish_dst(rsc, limits, tile_rect, rui, &best, c_id,
                            c_id_begin, c_id_end);
    }
    copy_nsfilter_taps(&rui->wienerns_info, &best);
    if (rsc->frame_filters_on) {
#if FINER_UPDATE_BANK
      *cur_bank_ptr = *ref_bank_ptr;
#endif  // FINER_UPDATE_BANK
    }
  }

  // Try reduced filters by forcing trailing coeffs to 0
  assert((end_feat & 1) == 0);
  for (int c_id = c_id_begin; c_id < c_id_end; ++c_id) {
    int16_t *rui_wienerns_info_nsfilter =
        nsfilter_taps(&rui->wienerns_info, c_id);
    const int subset =
        get_subset_from_nsfilter(nsfilter_params, rui_wienerns_info_nsfilter);
    assert(subset != -1);
    rui->wiener_class_id_restrict = c_id;

    for (int s = 0; s < subset; ++s) {
      for (int i = beg_feat; i < end_feat; ++i) {
        if (!nsfilter_params->subset_config[s][i])
          rui_wienerns_info_nsfilter[i] = 0;
      }
      if (!eval_wienerns_candidate(rsc, limits, tile_rect, rui, nsfilter_params,
                                   wiener_class_id, c_id, &st)) {
        copy_nsfilter_taps_for_class(&rui->wienerns_info, &best, c_id);
      }
    }
    finer_reestablish_dst(rsc, limits, tile_rect, rui, &best, c_id, c_id_begin,
                          c_id_end);
  }
  copy_nsfilter_taps(&rui->wienerns_info, &best);
  if (rsc->frame_filters_on) {
    *cur_bank_ptr = *ref_bank_ptr;
  }

  if (ext_search == 1) return best_err;

  const int src_steps[][2] = {
    { 1, -1 }, { -1, 1 }, { 1, 1 },  { -1, -1 }, { 2, 1 },   { 1, 2 },
    { -2, 1 }, { 1, -2 }, { 2, -1 }, { -1, 2 },  { -2, -1 }, { -1, -2 },
  };
  const int nsrc_steps = sizeof(src_steps) / (2 * sizeof(src_steps[0][0]));
  for (int c_id = c_id_begin; c_id < c_id_end; ++c_id) {
    int16_t *rui_wienerns_info_nsfilter =
        nsfilter_taps(&rui->wienerns_info, c_id);
    // int16_t *curr_nsfilter = nsfilter_taps(&curr, c_id);
    int16_t *best_nsfilter = nsfilter_taps(&best, c_id);
    rui->wiener_class_id_restrict = c_id;
    for (int s = 0; s < refine_iters; ++s) {
      int no_improv = 1;
      for (int i = beg_feat + (num_feat & 1); i < end_feat; i += 2) {
        int cmin[2] = { wienerns_coeffs[i - beg_feat][WIENERNS_MIN_ID],
                        wienerns_coeffs[i + 1 - beg_feat][WIENERNS_MIN_ID] };
        int cmax[2] = {
          wienerns_coeffs[i - beg_feat][WIENERNS_MIN_ID] +
              (1 << wienerns_coeffs[i - beg_feat][WIENERNS_BIT_ID]),
          wienerns_coeffs[i + 1 - beg_feat][WIENERNS_MIN_ID] +
              (1 << wienerns_coeffs[i + 1 - beg_feat][WIENERNS_BIT_ID])
        };

        for (int ci = 0; ci < nsrc_steps; ++ci) {
          rui_wienerns_info_nsfilter[i] = best_nsfilter[i] + src_steps[ci][0];
          rui_wienerns_info_nsfilter[i + 1] =
              best_nsfilter[i + 1] + src_steps[ci][1];
          if (rui_wienerns_info_nsfilter[i] < cmin[0] ||
              rui_wienerns_info_nsfilter[i] >= cmax[0] ||
              rui_wienerns_info_nsfilter[i + 1] < cmin[1] ||
              rui_wienerns_info_nsfilter[i + 1] >= cmax[1]) {
            copy_nsfilter_taps_for_class(&rui->wienerns_info, &best, c_id);
            continue;
          }
          if (eval_wienerns_candidate(rsc, limits, tile_rect, rui,
                                      nsfilter_params, wiener_class_id, c_id,
                                      &st))
            no_improv = 0;
        }
        rui_wienerns_info_nsfilter[i] = best_nsfilter[i];
        rui_wienerns_info_nsfilter[i + 1] = best_nsfilter[i + 1];
      }
      if (no_improv) {
        break;
      }
      copy_nsfilter_taps_for_class(&rui->wienerns_info, &best, c_id);
    }
    finer_reestablish_dst(rsc, limits, tile_rect, rui, &best, c_id, c_id_begin,
                          c_id_end);
  }

  copy_nsfilter_taps(&rui->wienerns_info, &best);
  (void)count_wienerns_bits_set(rsc->plane, &x->mode_costs, &rui->wienerns_info,
                                ref_bank_ptr, nsfilter_params, wiener_class_id);
  return best_err;
}

typedef struct BestMatchResults {
  int use_one_match_index;  // Index of the best matching dictionary-filter.
#ifndef NDEBUG
  int64_t use_one_taps_score;  // debug: Bits to encode the filter with match.
#endif                         // NDEBUG
} BestMatchResults;

// Returns the index of the dictionary-filter in frame_filter_bank that
// best matches WienerNonsepInfo *filter. This is useful when encoding filter
// where the match index is first encoded and then the filter is encoded
// conditioned on the relevant dictionary-filter.
static BestMatchResults find_best_match_for_class(
    const RestSearchCtxt *rsc, WienerNonsepInfo *filter, int class_id,
    const int16_t *frame_filter_dictionary, int dict_stride,
    const WienernsFilterParameters *nsfilter_params,
    WienerNonsepInfoBank *bank) {
  BestMatchResults best_match_results = { 0 };
  const int bank_ref = 0;
  assert(bank->bank_size_for_class[class_id] == 0);
  WienerNonsepInfo tmp_filter;
  tmp_filter.num_classes = filter->num_classes;

  int64_t best_scr = INT_MAX;
  int best_filter_index = ILLEGAL_MATCH;
  const int nopcw =
      disable_pcwiener_filters_in_framefilters(&rsc->cm->seq_params);
  const int max_filter_index = num_dictionary_slots(filter->num_classes, nopcw);
  for (int filter_index = 0; filter_index < max_filter_index; ++filter_index) {
    if (!is_match_allowed(filter_index, class_id, filter->num_classes))
      continue;
    filter->match_indices[class_id] = filter_index;
    fill_filter_with_match(&tmp_filter, frame_filter_dictionary, dict_stride,
                           filter->match_indices, nsfilter_params, class_id,
                           nopcw);
    av2_upd_to_wienerns_bank(bank, bank_ref, &tmp_filter, class_id);
    bank->bank_size_for_class[class_id] = 1;
    const int64_t score =
        rsc->lpf_sf->wienerns_switchable_opt
            ? count_frame_filter_hdr_bits_exact(
                  rsc->plane, filter, bank, nsfilter_params, class_id, nopcw, 1)
            : count_wienerns_bits_set(rsc->plane, &rsc->x->mode_costs, filter,
                                      bank, nsfilter_params, class_id);
    if (score < best_scr) {
      best_scr = score;
      best_filter_index = filter_index;
    }
  }
  assert(best_filter_index != ILLEGAL_MATCH);
  filter->match_indices[class_id] = best_filter_index;
  best_match_results.use_one_match_index = best_filter_index;
#ifndef NDEBUG
  best_match_results.use_one_taps_score = best_scr;
#endif  // NDEBUG
  return best_match_results;
}

// Filter will be encoded differentially wrto a matching filter. Finds the
// matching-filter that minimizes the side-information bits for filter. Fills
// filter->match_indices with the found match.
static void find_best_match_for_filter(const RestSearchCtxt *rsc,
                                       WienerNonsepInfo *filter,
                                       int base_qindex,
                                       int16_t *frame_filter_dictionary,
                                       int dict_stride) {
  const int is_uv = rsc->plane > 0;
  const int nopcw =
      disable_pcwiener_filters_in_framefilters(&rsc->cm->seq_params);
  const WienernsFilterParameters *nsfilter_params =
      get_wienerns_parameters(base_qindex, is_uv);
  WienerNonsepInfoBank tmp_bank;
  av2_reset_wienerns_bank(&tmp_bank, base_qindex, filter->num_classes, 0);
  BestMatchResults best_match_results[WIENERNS_MAX_CLASSES] = { 0 };
  for (int c_id = 0; c_id < filter->num_classes; ++c_id) {
    best_match_results[c_id] =
        find_best_match_for_class(rsc, filter, c_id, frame_filter_dictionary,
                                  dict_stride, nsfilter_params, &tmp_bank);
    add_filter_to_dictionary(filter, c_id, nsfilter_params,
                             frame_filter_dictionary, dict_stride, nopcw);
  }

  int use_one_match_indices[WIENERNS_MAX_CLASSES] = { 0 };
  for (int c_id = 0; c_id < filter->num_classes; ++c_id) {
    use_one_match_indices[c_id] = best_match_results[c_id].use_one_match_index;
    assert(best_match_results[c_id].use_one_match_index ==
           get_first_match_index(use_one_match_indices[c_id],
                                 filter->num_classes, nopcw));
  }
  int *best_match_indices = use_one_match_indices;

  WienerNonsepInfo tmp_filter = *filter;
  for (int c_id = 0; c_id < filter->num_classes; ++c_id) {
    filter->match_indices[c_id] = best_match_indices[c_id];
    // Debug.
    fill_filter_with_match(&tmp_filter, frame_filter_dictionary, dict_stride,
                           filter->match_indices, nsfilter_params, c_id, nopcw);
    av2_upd_to_wienerns_bank(&tmp_bank, /*bank_ref=*/0, &tmp_filter, c_id);
    tmp_bank.bank_size_for_class[c_id] = 1;
#ifndef NDEBUG
    const int64_t taps_score =
        rsc->lpf_sf->wienerns_switchable_opt
            ? count_frame_filter_hdr_bits_exact(rsc->plane, filter, &tmp_bank,
                                                nsfilter_params, c_id, nopcw, 1)
            : count_wienerns_bits_set(rsc->plane, &rsc->x->mode_costs, filter,
                                      &tmp_bank, nsfilter_params, c_id);
    assert(taps_score == best_match_results[c_id].use_one_taps_score);
#endif  // NDEBUG
  }
}

static void initialize_bank_with_best_frame_filter_match(
    const RestSearchCtxt *rsc, WienerNonsepInfo *filter,
    WienerNonsepInfoBank *bank, int reset_dict) {
  const int nopcw =
      disable_pcwiener_filters_in_framefilters(&rsc->cm->seq_params);
  const int base_qindex = rsc->cm->quant_params.base_qindex;
  int dict_stride = rsc->cm->frame_filter_dictionary_stride;
  assert(rsc->cm->frame_filter_dictionary != NULL);
  assert(rsc->cm->translated_pcwiener_filters != NULL);
  assert(rsc->cm->translation_done);
  int16_t *frame_filter_dictionary = rsc->cm->frame_filter_dictionary;
  if (reset_dict) {
    *rsc->cm->num_ref_filters =
        set_frame_filter_dictionary(rsc->plane, rsc->cm, filter->num_classes,
                                    frame_filter_dictionary, dict_stride);
  }
  filter->num_ref_filters = *rsc->cm->num_ref_filters;
  find_best_match_for_filter(rsc, filter, base_qindex, frame_filter_dictionary,
                             dict_stride);
  av2_reset_wienerns_bank(bank, base_qindex, filter->num_classes,
                          rsc->plane != AVM_PLANE_Y);
  fill_first_slot_of_bank_with_filter_match(
      rsc->plane, bank, filter, filter->match_indices, base_qindex,
      ALL_WIENERNS_CLASSES, frame_filter_dictionary, dict_stride, nopcw);
}

static int compute_wienerns_filter_select_sym(
    int n, const int *select, const double *A, int stride, const double *b,
    double *tmpbuf, int16_t *nsfilter,
    const WienernsFilterParameters *nsfilter_params) {
  int ncoeffs1, ncoeffs2;
  int ncoeffs =
      config2ncoeffs(&nsfilter_params->nsfilter_config, &ncoeffs1, &ncoeffs2);
  (void)ncoeffs;
  if (nsfilter_params->nsfilter_config.asymmetric +
          nsfilter_params->nsfilter_config.asymmetric2 ==
      0)
    return 0;
  double sym_A[WIENERNS_A_SIZE] = { 0 };
  double sym_b[WIENERNS_b_SIZE] = { 0 };
  int stridep = n;
  int ip = 0;
  for (int i = 0; i < n; ++i) {
    if (!select[i]) continue;
    const int is_asym_coeff_i =
        (i < nsfilter_params->nsfilter_config.asymmetric ||
         (i >= ncoeffs1 &&
          i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
    if (is_asym_coeff_i && (i & 1) == 1) continue;
    const int is_merge_i = (is_asym_coeff_i && (i & 1) == 0);
    for (int j = i, jp = ip; j < n; ++j) {
      if (!select[j]) continue;
      const int is_asym_coeff_j =
          (j < nsfilter_params->nsfilter_config.asymmetric ||
           (j >= ncoeffs1 &&
            j - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
      if (is_asym_coeff_j && (j & 1) == 1) continue;
      const int is_merge_j = is_asym_coeff_j && (j & 1) == 0;
      if (is_merge_i && is_merge_j)
        sym_A[ip * stridep + jp] = A[i * stride + j] + A[i * stride + j + 1] +
                                   A[(i + 1) * stride + j] +
                                   A[(i + 1) * stride + j + 1];
      else if (is_merge_i)
        sym_A[ip * stridep + jp] = A[i * stride + j] + A[(i + 1) * stride + j];
      else if (is_merge_j)
        sym_A[ip * stridep + jp] = A[i * stride + j] + A[i * stride + j + 1];
      else
        sym_A[ip * stridep + jp] = A[i * stride + j];
      if (ip != jp) sym_A[jp * stridep + ip] = sym_A[ip * stridep + jp];
      jp++;
    }
    if (is_merge_i)
      sym_b[ip] = b[i] + b[i + 1];
    else
      sym_b[ip] = b[i];
    ip++;
  }
  int np = ip;
  assert(np > 0);
  assert(stridep > 0);

  // Use temporary storage to avoid modifying A and b
  double *R = tmpbuf;
  double *tmp = tmpbuf + WIENERNS_R_SIZE;

  // Set up quantization data
  double prec[WIENERNS_TAPS_MAX] = { 0 };
  int32_t min[WIENERNS_TAPS_MAX] = { 0 };
  int32_t max[WIENERNS_TAPS_MAX] = { 0 };
  int32_t scale[WIENERNS_TAPS_MAX] = { 0 };

  assert(np <= nsfilter_params->ncoeffs);

  ip = 0;
  for (int i = 0; i < n; i++) {
    if (!select[i]) continue;
    const int is_asym_coeff_i =
        (i < nsfilter_params->nsfilter_config.asymmetric ||
         (i >= ncoeffs1 &&
          i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
    if (is_asym_coeff_i && (i & 1) == 1) continue;
    int min_val = nsfilter_params->coeffs[i][WIENERNS_MIN_ID];
    int range = 1 << nsfilter_params->coeffs[i][WIENERNS_BIT_ID];

    prec[ip] = (double)(1 << nsfilter_params->nsfilter_config.prec_bits);
    min[ip] = min_val;
    max[ip] = min_val + range - 1;
    scale[ip] = 1;
    ip++;
  }
  // Solve problem
  int32_t sym_x[WIENERNS_TAPS_MAX] = { 0 };
  int ret = linsolve_spd_quantize(np, sym_A, R, stridep, sym_b, tmp, sym_x,
                                  prec, min, max, scale);
  if (!ret) goto finished;

  // Convert results from 32-bit to 16-bit storage
  ip = 0;
  for (int i = 0; i < n; i++) {
    if (!select[i]) {
      nsfilter[i] = 0;
      continue;
    }
    const int is_asym_coeff_i =
        (i < nsfilter_params->nsfilter_config.asymmetric ||
         (i >= ncoeffs1 &&
          i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
    if (is_asym_coeff_i && (i & 1) == 1)
      nsfilter[i] = nsfilter[i - 1];
    else
      nsfilter[i] = sym_x[ip++];
  }

finished:
  return ret;
}

static int compute_wienerns_filter_select(
    int n, const int *select, const double *A, int stride, const double *b,
    double *tmpbuf, int16_t *nsfilter,
    const WienernsFilterParameters *nsfilter_params) {
  double sel_A[WIENERNS_A_SIZE] = { 0 };
  double sel_b[WIENERNS_b_SIZE] = { 0 };
  int stridep = n;
  int ip = 0;
  for (int i = 0; i < n; ++i) {
    if (!select[i]) continue;
    int jp = 0;
    for (int j = 0; j < n; ++j) {
      if (!select[j]) continue;
      sel_A[ip * stridep + jp] = A[i * stride + j];
      jp++;
    }
    sel_b[ip] = b[i];
    ip++;
  }
  int np = ip;

  // Use temporary storage to avoid modifying A and b
  double *R = tmpbuf;
  double *tmp = tmpbuf + WIENERNS_R_SIZE;

  // Set up quantization data
  double prec[WIENERNS_TAPS_MAX] = { 0 };
  int32_t min[WIENERNS_TAPS_MAX] = { 0 };
  int32_t max[WIENERNS_TAPS_MAX] = { 0 };
  int32_t scale[WIENERNS_TAPS_MAX] = { 0 };

  assert(np <= nsfilter_params->ncoeffs);

  ip = 0;
  for (int i = 0; i < n; ++i) {
    if (!select[i]) continue;
    int min_val = nsfilter_params->coeffs[i][WIENERNS_MIN_ID];
    int range = 1 << nsfilter_params->coeffs[i][WIENERNS_BIT_ID];
    prec[ip] = (double)(1 << nsfilter_params->nsfilter_config.prec_bits);
    min[ip] = min_val;
    max[ip] = min_val + range - 1;
    scale[ip] = 1;
    ip++;
  }
  // Solve problem
  int32_t sel_x[WIENERNS_TAPS_MAX] = { 0 };
  int ret = linsolve_spd_quantize(np, sel_A, R, stridep, sel_b, tmp, sel_x,
                                  prec, min, max, scale);
  if (!ret) return ret;
  ip = 0;
  for (int i = 0; i < n; i++) {
    nsfilter[i] = select[i] ? sel_x[ip++] : 0;
  }
  return ret;
}

static int compute_wienerns_filter_select_master_basic(
    const RestSearchCtxt *rsc, WienerNonsepInfo *filter, int c_id, int n, int s,
    const double *A, int stride, const double *b, double *tmpbuf,
    const WienernsFilterParameters *nsfilter_params, int do_sym_search) {
  double cost = DBL_MAX, cost_sym = DBL_MAX;
  int16_t *nsfilter = nsfilter_taps(filter, c_id);
  int16_t nsfilter_bak[WIENERNS_TAPS_MAX];
  const int num_feat = nsfilter_params->ncoeffs;

  memset(nsfilter, 0, num_feat * sizeof(*nsfilter));
  int linsolve_successful = 0;
  if (skip_sym_bit(nsfilter_params, s) != 2) {  // If #taps > max allowed 18,
                                                // skip and go to sym search
    linsolve_successful = compute_wienerns_filter_select(
        n, nsfilter_params->subset_config[s], A, stride, b, tmpbuf, nsfilter,
        nsfilter_params);
    if (!do_sym_search) return linsolve_successful;
    if (nsfilter_params->nsfilter_config.asymmetric +
            nsfilter_params->nsfilter_config.asymmetric2 ==
        0)
      return linsolve_successful;
    if (linsolve_successful) {
      double err = 0;
      for (int i = 0; i < num_feat; ++i) err -= nsfilter[i] * b[i];
      const int64_t bits = count_wienerns_bits_set(
          rsc->plane, &rsc->x->mode_costs, filter, NULL, nsfilter_params, c_id);
      cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(rsc->x->rdmult, bits >> 4,
                                            (int64_t)err,
                                            rsc->cm->seq_params.bit_depth);
      memcpy(nsfilter_bak, nsfilter, num_feat * sizeof(*nsfilter));
    }
    memset(nsfilter, 0, num_feat * sizeof(*nsfilter));
  }
  int linsolve_successful_sym = compute_wienerns_filter_select_sym(
      n, nsfilter_params->subset_config[s], A, stride, b, tmpbuf, nsfilter,
      nsfilter_params);
  if (linsolve_successful_sym) {
    double err = 0;
    for (int i = 0; i < num_feat; ++i) err -= nsfilter[i] * b[i];
    const int64_t bits = count_wienerns_bits_set(
        rsc->plane, &rsc->x->mode_costs, filter, NULL, nsfilter_params, c_id);
    cost_sym = RDCOST_DBL_WITH_NATIVE_BD_DIST(
        rsc->x->rdmult, bits >> 4, (int64_t)err, rsc->cm->seq_params.bit_depth);
  }
  if (!linsolve_successful && !linsolve_successful_sym) return 0;
  if (cost < cost_sym || (linsolve_successful && !linsolve_successful_sym)) {
    memcpy(nsfilter, nsfilter_bak, num_feat * sizeof(*nsfilter));
  }
  return 1;
}

static int compute_wienerns_filter_select_master(
    const RestSearchCtxt *rsc, const RestorationTileLimits *limits,
    const AV2PixelRect *tile_rect, RestorationUnitInfo *rui, int c_id, int n,
    int s, const double *A, int stride, const double *b, double *tmpbuf,
    const WienernsFilterParameters *nsfilter_params, int do_sym_search) {
  double cost = DBL_MAX, cost_sym = DBL_MAX;
  int16_t *nsfilter = nsfilter_taps(&rui->wienerns_info, c_id);
  int16_t nsfilter_bak[WIENERNS_TAPS_MAX];
  const int num_feat = nsfilter_params->ncoeffs;
  // const int ru_size = rsc->cm->rst_info[rsc->plane].restoration_unit_size;

  memset(nsfilter, 0, num_feat * sizeof(*nsfilter));
  int linsolve_successful = 0;
  if (skip_sym_bit(nsfilter_params, s) != 2) {
    linsolve_successful = compute_wienerns_filter_select(
        n, nsfilter_params->subset_config[s], A, stride, b, tmpbuf, nsfilter,
        nsfilter_params);
    if (!do_sym_search) return linsolve_successful;
    if (nsfilter_params->nsfilter_config.asymmetric +
            nsfilter_params->nsfilter_config.asymmetric2 ==
        0)
      return linsolve_successful;
    if (linsolve_successful) {
      const int64_t err =
          calc_finer_tile_search_error(rsc, limits, tile_rect, rui);
      const int64_t bits = count_wienerns_bits_set(
          rsc->plane, &rsc->x->mode_costs, &rui->wienerns_info,
          &rsc->wienerns_bank, nsfilter_params, c_id);
      cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(rsc->x->rdmult, bits >> 4, err,
                                            rsc->cm->seq_params.bit_depth);
      // printf("[%d] Asym: e %" PRId64 " b %" PRId64 " cost %f\n", ru_size,
      // err,
      //        bits, cost);
      memcpy(nsfilter_bak, nsfilter, num_feat * sizeof(*nsfilter));
    }
    memset(nsfilter, 0, num_feat * sizeof(*nsfilter));
  }
  int linsolve_successful_sym = compute_wienerns_filter_select_sym(
      n, nsfilter_params->subset_config[s], A, stride, b, tmpbuf, nsfilter,
      nsfilter_params);
  if (linsolve_successful_sym) {
    const int64_t err =
        calc_finer_tile_search_error(rsc, limits, tile_rect, rui);
    const int64_t bits = count_wienerns_bits_set(
        rsc->plane, &rsc->x->mode_costs, &rui->wienerns_info,
        &rsc->wienerns_bank, nsfilter_params, c_id);
    cost_sym = RDCOST_DBL_WITH_NATIVE_BD_DIST(rsc->x->rdmult, bits >> 4, err,
                                              rsc->cm->seq_params.bit_depth);
    // printf("[%d] Sym:  e %" PRId64 " b %" PRId64 " cost %f\n", ru_size, err,
    //        bits, cost_sym);
  }
  if (!linsolve_successful && !linsolve_successful_sym) return 0;
  if (cost < cost_sym || (linsolve_successful && !linsolve_successful_sym)) {
    memcpy(nsfilter, nsfilter_bak, num_feat * sizeof(*nsfilter));
  }
  return 1;
}

void av2_wienerns_stats_batch_c(int64_t *A, const int16_t *feat,
                                int feat_stride, int n, int dim) {
  for (int k = 0; k < dim; ++k) {
    const int16_t *feat_k = feat + k * feat_stride;
    for (int l = 0; l <= k; ++l) {
      const int16_t *feat_l = feat + l * feat_stride;
      int64_t sum = 0;
      for (int x = 0; x < n; ++x) sum += (int32_t)feat_k[x] * feat_l[x];
      A[k * dim + l] += sum;
    }
  }
}

// Size of the per-class matrices in WienernsStatsScratch.
#define WIENERNS_STATS_DIM (WIENERNS_TAPS_MAX + 1)

// Per-worker scratch memory for compute_stats_for_wienerns_filter().
typedef struct WienernsStatsScratch {
  // feat[c][k][x] is feature k of the x-th pending pixel of class c. The row
  // after the last feature holds the source minus degraded value of the pixel.
  // Aligned so that each scratch in an array is 32-byte aligned.
  DECLARE_ALIGNED(
      32, int16_t,
      feat[WIENERNS_MAX_CLASSES][WIENERNS_STATS_DIM][WIENERNS_STATS_BATCH]);
  // Lower triangle of the correlation matrix of the feat rows of each class.
  int64_t corr[WIENERNS_MAX_CLASSES][WIENERNS_STATS_DIM * WIENERNS_STATS_DIM];
  // Number of pending pixels of each class.
  int count[WIENERNS_MAX_CLASSES];
  // Bitwise OR of the absolute source minus degraded values of each class, an
  // upper bound of the largest one.
  int y_max_abs[WIENERNS_MAX_CLASSES];
  // Wiener prediction variable for all features over a block of MI_SIZE x
  // WIENERNS_STATS_ROW pixels, block[k][row * WIENERNS_STATS_ROW + x], laid out
  // as a batch. The row after the last feature holds the error signal.
  DECLARE_ALIGNED(32, int16_t, block[WIENERNS_STATS_DIM][WIENERNS_STATS_BATCH]);
} WienernsStatsScratch;

// Adds the pending pixels of class c_id to its correlation matrix.
static void flush_wienerns_stats(WienernsStatsScratch *s, int c_id, int dim,
                                 int feat_fits) {
  const int n = s->count[c_id];
  if (n == 0) return;
  // The SIMD versions work on 8 pixels at a time, so pad with zeros.
  const int n8 = (n + 7) & ~7;
  for (int k = 0; n8 != n && k < dim; ++k) {
    memset(&s->feat[c_id][k][n], 0, (n8 - n) * sizeof(s->feat[0][0][0]));
  }
  if (feat_fits && s->y_max_abs[c_id] < WIENERNS_STATS_MAX_ABS) {
    av2_wienerns_stats_batch(s->corr[c_id], s->feat[c_id][0],
                             WIENERNS_STATS_BATCH, n8, dim);
  } else {
    av2_wienerns_stats_batch_c(s->corr[c_id], s->feat[c_id][0],
                               WIENERNS_STATS_BATCH, n8, dim);
  }
  s->count[c_id] = 0;
  s->y_max_abs[c_id] = 0;
}

// Fill wiener predictor variable at all positions for a batch of contiguous
// pixels.
static void wienerns_gather_features_1xn(int16_t *feat, int feat_stride,
                                         const uint16_t *dgd,
                                         const uint16_t *luma,
                                         const WienernsGatherTaps *g, int len) {
  const int *offset = g->offsets;
  for (int k = 0; k < g->num_feat; ++k) {
    int16_t *feat_k = feat + k * feat_stride;
    for (int x = 0; x < len; ++x) feat_k[x] = g->num_center[k];
    for (int t = 0; t < g->num_dgd[k]; ++t, ++offset) {
      for (int x = 0; x < len; ++x) {
        feat_k[x] += (int16_t)dgd[*offset + x] - (int16_t)dgd[x];
      }
    }
    assert(g->num_luma[k] == 0 || luma != NULL);
    for (int t = 0; t < g->num_luma[k]; ++t, ++offset) {
      for (int x = 0; x < len; ++x) {
        feat_k[x] += (int16_t)luma[*offset + x] - (int16_t)luma[x];
      }
    }
  }
}

void av2_wienerns_gather_features_1x16_c(int16_t *feat, int feat_stride,
                                         const uint16_t *dgd,
                                         const uint16_t *luma,
                                         const WienernsGatherTaps *g) {
  wienerns_gather_features_1xn(feat, feat_stride, dgd, luma, g,
                               WIENERNS_STATS_ROW);
}

// All pixels of a 4x4 block of luma are of one class. Copies the 4x4 block at
// feat, in raster scan order, to dst as 16 contiguous pixels per feature, to
// append to the pending pixels of its class for the correlation.
static void wienerns_pack_block_4x4(int16_t *dst, int dst_stride,
                                    const int16_t *feat, int feat_stride,
                                    int dim) {
  for (int k = 0; k < dim; ++k) {
    for (int r = 0; r < MI_SIZE; ++r) {
      memcpy(dst + k * dst_stride + r * MI_SIZE,
             feat + k * feat_stride + r * WIENERNS_STATS_ROW,
             MI_SIZE * sizeof(*dst));
    }
  }
}

// Group the taps contributing to a feature.
static void init_wienerns_gather_taps(WienernsGatherTaps *g,
                                      const NonsepFilterConfig *config,
                                      int is_uv, int num_feat, int dgd_stride,
                                      int luma_stride) {
  assert(num_feat <= WIENERNS_TAPS_MAX);
  memset(g, 0, sizeof(*g));
  g->num_feat = num_feat;
  const int (*taps[2])[3] = { config->config, config->config2 };
  const int num_taps[2] = { config->num_pixels,
                            is_uv ? config->num_pixels2 : 0 };
  const int stride[2] = { dgd_stride, luma_stride };
  uint8_t *count[2] = { g->num_dgd, g->num_luma };
  for (int s = 0; s < 2; ++s) {
    for (int t = 0; t < num_taps[s]; ++t) {
      const int pos = taps[s][t][WIENERNS_BUF_POS];
      if (pos >= num_feat) continue;
      if (taps[s][t][WIENERNS_ROW_ID] == 0 &&
          taps[s][t][WIENERNS_COL_ID] == 0) {
        g->num_center[pos] += (s == 0);
      } else {
        ++count[s][pos];
      }
    }
  }
  int next[2][WIENERNS_TAPS_MAX];
  int total = 0;
  for (int k = 0; k < num_feat; ++k) {
    next[0][k] = total;
    next[1][k] = total + g->num_dgd[k];
    total += g->num_dgd[k] + g->num_luma[k];
  }
  assert(total <= WIENERNS_GATHER_MAX_TAPS);
  for (int s = 0; s < 2; ++s) {
    for (int t = 0; t < num_taps[s]; ++t) {
      const int pos = taps[s][t][WIENERNS_BUF_POS];
      const int r = taps[s][t][WIENERNS_ROW_ID];
      const int c = taps[s][t][WIENERNS_COL_ID];
      if (pos >= num_feat || (r == 0 && c == 0)) continue;
      g->offsets[next[s][pos]++] = r * stride[s] + c;
    }
  }
}

// Adds len pixels of row r of the block, from column col, to the pending pixels
// of class c_id.
static void append_wienerns_block_pixels(WienernsStatsScratch *s, int c_id,
                                         int dim, int feat_fits, int r, int col,
                                         int len, int *num_pixels_in_class) {
  num_pixels_in_class[c_id] += len;
  int done = 0;
  while (done < len) {
    const int x0 = s->count[c_id];
    const int n = AVMMIN(len - done, WIENERNS_STATS_BATCH - x0);
    for (int k = 0; k < dim; ++k) {
      memcpy(&s->feat[c_id][k][x0],
             &s->block[k][r * WIENERNS_STATS_ROW + col + done],
             n * sizeof(s->block[0][0]));
    }
    s->count[c_id] += n;
    done += n;
    if (s->count[c_id] == WIENERNS_STATS_BATCH) {
      flush_wienerns_stats(s, c_id, dim, feat_fits);
    }
  }
}

// A and b are sums of products of int16_t features, which are exact in int64_t
// and give the same values as summing in double, so pixels are done in batches.
static int64_t compute_stats_for_wienerns_filter(
    const uint16_t *dgd_hbd, const uint16_t *src_hbd,
    const RestorationTileLimits *limits, int dgd_stride, int src_stride,
    const RestorationUnitInfo *rui, int bit_depth, double *A, double *b,
    int *num_pixels_in_class, const WienernsFilterParameters *nsfilter_params,
    int num_classes, WienernsStatsScratch *s) {
  const uint16_t *luma_hbd = rui->luma;

  const int stride_A = WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX;
  const int stride_b = WIENERNS_TAPS_MAX;

  const int set_index =
      get_filter_set_index(rui->base_qindex, rui->qindex_offset);
  const uint8_t *pc_wiener_sub_classify =
      get_pc_wiener_sub_classifier(num_classes, set_index);

  memset(num_pixels_in_class, 0, sizeof(*num_pixels_in_class) * num_classes);

  const int is_uv = (rui->plane != AVM_PLANE_Y);
  const int num_feat = nsfilter_params->ncoeffs;
  const int dim = num_feat + 1;
  assert(dim <= WIENERNS_STATS_DIM);
  assert(MI_SIZE * WIENERNS_STATS_ROW == WIENERNS_STATS_BATCH);
  assert(!is_uv || num_classes == 1);
  assert(((limits->v_start | limits->h_start) & (MI_SIZE - 1)) == 0);

  WienernsGatherTaps taps;
  init_wienerns_gather_taps(&taps, &nsfilter_params->nsfilter_config, is_uv,
                            num_feat, dgd_stride, rui->luma_stride);

  // Check from the taps whether every feature fits the SIMD limit. The source
  // minus degraded values are checked as they are gathered.
  const int max_px = (1 << bit_depth) - 1;
  int feat_fits = 1;
  for (int k = 0; k < num_feat; ++k) {
    feat_fits &=
        taps.num_center[k] + (taps.num_dgd[k] + taps.num_luma[k]) * max_px <
        WIENERNS_STATS_MAX_ABS;
  }

  for (int c_id = 0; c_id < num_classes; ++c_id) {
    memset(s->corr[c_id], 0, dim * dim * sizeof(s->corr[0][0]));
    s->count[c_id] = 0;
    s->y_max_abs[c_id] = 0;
  }

  for (int i = limits->v_start; i < limits->v_end; i += MI_SIZE) {
    const int num_rows = AVMMIN(MI_SIZE, limits->v_end - i);
    const uint8_t *class_row =
        num_classes > 1 ? rui->wiener_class_id +
                              (i >> MI_SIZE_LOG2) * rui->wiener_class_id_stride
                        : NULL;
    for (int j = limits->h_start; j < limits->h_end; j += WIENERNS_STATS_ROW) {
      const int len = AVMMIN(WIENERNS_STATS_ROW, limits->h_end - j);
      int y_max_abs = 0;
      for (int r = 0; r < num_rows; ++r) {
        const uint16_t *dgd = &dgd_hbd[(i + r) * dgd_stride + j];
        const uint16_t *src = &src_hbd[(i + r) * src_stride + j];
        const uint16_t *luma =
            is_uv ? &luma_hbd[(i + r) * rui->luma_stride + j] : NULL;
        int16_t *feat = &s->block[0][r * WIENERNS_STATS_ROW];
        if (len == WIENERNS_STATS_ROW) {
          av2_wienerns_gather_features_1x16(feat, WIENERNS_STATS_BATCH, dgd,
                                            luma, &taps);
        } else {
          wienerns_gather_features_1xn(feat, WIENERNS_STATS_BATCH, dgd, luma,
                                       &taps, len);
        }
        int16_t *y = &s->block[num_feat][r * WIENERNS_STATS_ROW];
        for (int x = 0; x < len; ++x) {
          y[x] = (int16_t)((int)src[x] - (int)dgd[x]);
          y_max_abs |= abs(y[x]);
        }
      }

      int block_class[WIENERNS_STATS_ROW / MI_SIZE] = { 0 };
      if (num_classes > 1) {
        for (int m = 0; m * MI_SIZE < len; ++m) {
          block_class[m] =
              pc_wiener_sub_classify[class_row[(j >> MI_SIZE_LOG2) + m]];
        }
      }
      const int is_full_block =
          num_rows == MI_SIZE && len == WIENERNS_STATS_ROW;
      const int c0 = block_class[0];
      if (is_full_block && c0 < num_classes && s->count[c0] == 0 &&
          block_class[1] == c0 && block_class[2] == c0 &&
          block_class[3] == c0) {
        if (feat_fits && y_max_abs < WIENERNS_STATS_MAX_ABS) {
          av2_wienerns_stats_batch(s->corr[c0], s->block[0],
                                   WIENERNS_STATS_BATCH, WIENERNS_STATS_BATCH,
                                   dim);
        } else {
          av2_wienerns_stats_batch_c(s->corr[c0], s->block[0],
                                     WIENERNS_STATS_BATCH, WIENERNS_STATS_BATCH,
                                     dim);
        }
        num_pixels_in_class[c0] += WIENERNS_STATS_BATCH;
        continue;
      }
      for (int m = 0; m * MI_SIZE < len; ++m) {
        const int c_id = block_class[m];
        // Skip pixels not belonging to any of the classes.
        if (c_id >= num_classes) continue;
        const int col = m * MI_SIZE;
        s->y_max_abs[c_id] |= y_max_abs;
        const int x0 = s->count[c_id];
        if (is_full_block && x0 + MI_SIZE * MI_SIZE <= WIENERNS_STATS_BATCH) {
          wienerns_pack_block_4x4(&s->feat[c_id][0][x0], WIENERNS_STATS_BATCH,
                                  &s->block[0][col], WIENERNS_STATS_BATCH, dim);
          s->count[c_id] += MI_SIZE * MI_SIZE;
          num_pixels_in_class[c_id] += MI_SIZE * MI_SIZE;
          if (s->count[c_id] == WIENERNS_STATS_BATCH) {
            flush_wienerns_stats(s, c_id, dim, feat_fits);
          }
        } else {
          const int n = AVMMIN(MI_SIZE, len - col);
          for (int r = 0; r < num_rows; ++r) {
            append_wienerns_block_pixels(s, c_id, dim, feat_fits, r, col, n,
                                         num_pixels_in_class);
          }
        }
      }
    }
  }

  int64_t real_sse = 0;  // for debugging purposes
  for (int c_id = 0; c_id < num_classes; ++c_id) {
    flush_wienerns_stats(s, c_id, dim, feat_fits);
    const int64_t *corr = s->corr[c_id];
    double *A_c = A + c_id * stride_A;
    double *b_c = b + c_id * stride_b;
    for (int k = 0; k < num_feat; ++k) {
      for (int l = 0; l <= k; ++l) {
        A_c[k * num_feat + l] = (double)corr[k * dim + l];
      }
      b_c[k] = (double)corr[num_feat * dim + k];
    }
    real_sse += corr[num_feat * dim + num_feat];
  }
  for (int c_id = 0; c_id < num_classes; ++c_id) {
    for (int k = 0; k < num_feat; ++k) {
      for (int l = k + 1; l < num_feat; ++l) {
        A[k * num_feat + l + c_id * stride_A] =
            A[l * num_feat + k + c_id * stride_A];
      }
    }
  }
  return real_sse;
}

static int compute_quantized_wienerns_filter(
    RestSearchCtxt *rsc, const RestorationTileLimits *limits,
    const AV2PixelRect *tile_rect, RestorationUnitInfo *rui, const double *A,
    const double *b, int64_t real_sse,
    const WienernsFilterParameters *nsfilter_params) {
  const int num_classes = rsc->num_filter_classes;
  assert(num_classes == rsc->wienerns_bank.filter[0].num_classes);
  const int stride_A = WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX;
  const int total_dim_b = num_classes * WIENERNS_TAPS_MAX;
  const int stride_b = WIENERNS_TAPS_MAX;

  double solver_x[WIENERNS_MAX_CLASSES * WIENERNS_TAPS_MAX];
  const int num_feat = nsfilter_params->ncoeffs;

  int ret = 0;
  WienerNonsepInfo best = { 0 };
  best.num_classes = num_classes;
  double best_cost = DBL_MAX;

  assert((num_feat & 1) == 0);
  for (int s = nsfilter_params->nsubsets - 1; s >= 0; --s) {
    memset(solver_x, 0, sizeof(*solver_x) * total_dim_b);
    config2ncoeffs_select(&nsfilter_params->nsfilter_config,
                          nsfilter_params->subset_config[s], NULL, NULL);
    int linsolve_successful = 0;
    for (int c_id = 0; c_id < num_classes; ++c_id) {
      int16_t *nsfilter = nsfilter_taps(&rui->wienerns_info, c_id);
      memset(nsfilter, 0, num_feat * sizeof(*nsfilter));
      linsolve_successful = compute_wienerns_filter_select_master(
          rsc, limits, tile_rect, rui, c_id, num_feat, s, A + c_id * stride_A,
          num_feat, b + c_id * stride_b, rsc->wienerns_tmpbuf, nsfilter_params,
          0);
    }
    if (linsolve_successful) {
      do {
        assert(rui->wiener_class_id_restrict == -1);
        int64_t real_errq =
            calc_finer_tile_search_error(rsc, limits, tile_rect, rui);
        int64_t bits = count_wienerns_bits_set(
            rui->plane, &rsc->x->mode_costs, &rui->wienerns_info,
            &rsc->wienerns_bank, nsfilter_params, ALL_WIENERNS_CLASSES);
        double cost =
            RDCOST_DBL_WITH_NATIVE_BD_DIST(rsc->x->rdmult, bits >> 4, real_errq,
                                           rsc->cm->seq_params.bit_depth);
        // Check if found filter is worse than no filtering.
        if (real_errq <= real_sse && cost < best_cost) {
          best_cost = cost;
          copy_nsfilter_taps(&best, &rui->wienerns_info);
          ret = 1;
        } else {
          copy_nsfilter_taps(&rui->wienerns_info, &best);
        }
      } while (0);
    }
  }
  if (ret) {
    copy_nsfilter_taps(&rui->wienerns_info, &best);
  }
  return ret;
}

int get_merge_begin_index(const RestSearchCtxt *rsc,
                          const WienernsFilterParameters *nsfilter_params,
                          const WienerNonsepInfo *token_wienerns_info,
                          Vector *current_unit_stack,
                          WienerNonsepInfoBank **begin_bank,
                          int wiener_class_id) {
  int begin_idx = -1;
  const int last_idx =
      ((RstUnitSnapshot *)avm_vector_back(current_unit_stack))->rest_unit_idx;
  int equal_ref_for_class[WIENERNS_MAX_CLASSES] = { 0 };
  VECTOR_FOR_EACH(current_unit_stack, listed_unit) {
    RstUnitSnapshot *old_unit = (RstUnitSnapshot *)(listed_unit.pointer);
    RestUnitSearchInfo *old_rusi = &rsc->rusi[old_unit->rest_unit_idx];
    if (old_unit->rest_unit_idx == last_idx) continue;
    if (old_rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] ==
            RESTORE_WIENER_NONSEP &&
        check_wienerns_eq(&old_rusi->wienerns_info, token_wienerns_info,
                          nsfilter_params->ncoeffs, wiener_class_id)) {
      // Same filter as before.
      if (check_wienerns_bank_eq(&old_unit->ref_wienerns_bank,
                                 token_wienerns_info, nsfilter_params->ncoeffs,
                                 wiener_class_id, equal_ref_for_class) == -1) {
        // Head merge point for this filter.
        begin_idx = old_unit->rest_unit_idx;
        // Set merge-leader's bank.
        *begin_bank = &old_unit->ref_wienerns_bank;
      }
    }
  }
  return begin_idx;
}

void populate_current_unit_indices(
    const RestSearchCtxt *rsc, const WienernsFilterParameters *nsfilter_params,
    const WienerNonsepInfo *token_wienerns_info, int begin_idx_cand,
    Vector *current_unit_stack, Vector *current_unit_indices,
    int wiener_class_id) {
  const int last_idx =
      ((RstUnitSnapshot *)avm_vector_back(current_unit_stack))->rest_unit_idx;
  bool has_begun = false;
  VECTOR_FOR_EACH(current_unit_stack, listed_unit) {
    RstUnitSnapshot *old_unit = (RstUnitSnapshot *)(listed_unit.pointer);
    RestUnitSearchInfo *old_rusi = &rsc->rusi[old_unit->rest_unit_idx];
    if (old_unit->rest_unit_idx == begin_idx_cand) has_begun = true;
    if (!has_begun) continue;
    if (old_rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] ==
            RESTORE_WIENER_NONSEP &&
        old_unit->rest_unit_idx != last_idx &&
        !check_wienerns_eq(&old_rusi->wienerns_info, token_wienerns_info,
                           nsfilter_params->ncoeffs, wiener_class_id))
      continue;
    int index = old_unit->rest_unit_idx;
    avm_vector_push_back(current_unit_indices, &index);
  }
}

static double calculate_distortion_improvement(const double *A, int stride,
                                               const double *b, int num_feat,
                                               const int16_t *filter_taps,
                                               int tap_qstep);

// Predicts the SSE of filtering an RU with the taps of one class from the RU
// statistics (single-class statistics only). d = sse - 2 * b^T f + f^T A f.
static double predict_sse_from_stats(
    const double *A, const double *b, int64_t sse_none, const int16_t *taps,
    const WienernsFilterParameters *nsfilter_params) {
  const int tap_shift = nsfilter_params->nsfilter_config.prec_bits;
  const int tap_qstep = 1 << tap_shift;
  const int num_feat = nsfilter_params->ncoeffs;
  const double del_d = calculate_distortion_improvement(
      A, num_feat, b, num_feat, taps, tap_qstep);
  return (double)sse_none + del_d / ((double)tap_qstep * (double)tap_qstep);
}

double set_cand_merge_sse_and_bits(
    RestSearchCtxt *rsc, const WienernsFilterParameters *nsfilter_params,
    const AV2PixelRect *tile_rect, int begin_idx_cand,
    Vector *current_unit_stack, WienerNonsepInfo *token_wienerns_info_cand,
    RestorationUnitInfo *rui_merge_cand, int wiener_class_id,
    int use_stat_sse) {
  const int last_idx =
      ((RstUnitSnapshot *)avm_vector_back(current_unit_stack))->rest_unit_idx;
  const int is_uv = (rsc->plane != AVM_PLANE_Y);
  const MACROBLOCK *const x = rsc->x;
  const int bit_depth = rsc->cm->seq_params.bit_depth;

  double cost_merge_cand = 0;
  int equal_ref_for_class[WIENERNS_MAX_CLASSES] = { 0 };
  rui_merge_cand->wiener_class_id_restrict = wiener_class_id;
  bool has_begun = false;
  VECTOR_FOR_EACH(current_unit_stack, listed_unit) {
    RstUnitSnapshot *old_unit = (RstUnitSnapshot *)(listed_unit.pointer);
    RestUnitSearchInfo *old_rusi = &rsc->rusi[old_unit->rest_unit_idx];
    if (old_unit->rest_unit_idx == begin_idx_cand) has_begun = true;
    if (!has_begun) continue;
    if (old_rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] ==
            RESTORE_WIENER_NONSEP &&
        old_unit->rest_unit_idx != last_idx &&
        !check_wienerns_eq(&old_rusi->wienerns_info, token_wienerns_info_cand,
                           nsfilter_params->ncoeffs, wiener_class_id))
      continue;

    if (old_rusi->bru_unit_skipped) {
      old_unit->merge_sse_cand = 0;
    } else if (use_stat_sse) {
      // Single-class statistics: class wiener_class_id is class 0.
      assert(wiener_class_id == 0);
      const double sse =
          predict_sse_from_stats(
              old_unit->A, old_unit->b, old_rusi->sse[RESTORE_NONE],
              const_nsfilter_taps(&rui_merge_cand->wienerns_info,
                                  wiener_class_id),
              nsfilter_params) +
          old_unit->stat_sse_offset;
      old_unit->merge_sse_cand = (int64_t)AVMMAX(0.0, sse + 0.5);
    } else {
      const int ss_x = (rsc->plane > 0) && rsc->cm->seq_params.subsampling_x;
      const int ss_y = (rsc->plane > 0) && rsc->cm->seq_params.subsampling_y;
      const int old_start_mi_x =
          old_unit->limits.h_start >> (MI_SIZE_LOG2 - ss_x);
      const int old_start_mi_y =
          old_unit->limits.v_start >> (MI_SIZE_LOG2 - ss_y);
      const int old_mbmi_idx =
          get_mi_grid_idx(&rsc->cm->mi_params, old_start_mi_y, old_start_mi_x);
      rui_merge_cand->mbmi_ptr = rsc->cm->mi_params.mi_grid_base + old_mbmi_idx;
      old_unit->merge_sse_cand = try_restoration_unit(
          rsc, &old_unit->limits, tile_rect, rui_merge_cand);
    }
    // First unit in stack has larger unit_bits because the
    // merged coeffs are linked to it.
    if (old_unit->rest_unit_idx == begin_idx_cand) {
      // The first unit will have a different filter
      // (rui_merge_cand->wienerns_info) to signal at wiener_class_id, same
      // filters elsewhere.
      WienerNonsepInfo tmp_filters = old_rusi->wienerns_info;
      copy_nsfilter_taps_for_class(&tmp_filters, &rui_merge_cand->wienerns_info,
                                   wiener_class_id);
      const int new_bits = (int)count_wienerns_bits_set(
          is_uv, &x->mode_costs, &tmp_filters, &old_unit->ref_wienerns_bank,
          nsfilter_params, ALL_WIENERNS_CLASSES);
      old_unit->merge_bits_cand =
          x->mode_costs.wienerns_restore_cost[1] + new_bits;
    } else if (old_unit->rest_unit_idx != last_idx) {
      const int is_equal = check_wienerns_bank_eq(
          &old_unit->ref_wienerns_bank, token_wienerns_info_cand,
          nsfilter_params->ncoeffs, wiener_class_id, equal_ref_for_class);
      (void)is_equal;
      assert(is_equal >= 0);  // Must exist in bank
      const int merge_bits = (int)count_wienerns_bits(
          is_uv, &x->mode_costs, &old_rusi->wienerns_info,
          &old_unit->ref_wienerns_bank, nsfilter_params, ALL_WIENERNS_CLASSES);
      assert(merge_bits == count_wienerns_bits_set(
                               is_uv, &x->mode_costs, &old_rusi->wienerns_info,
                               &old_unit->ref_wienerns_bank, nsfilter_params,
                               ALL_WIENERNS_CLASSES));
      old_unit->merge_bits_cand =
          x->mode_costs.wienerns_restore_cost[1] + merge_bits;
    } else {
      // This should be the last RU in the chain we are optimizing.
      // Old bank is not updated. Use the old value in token_wienerns_info_cand
      // to calculate the merge-ref.
      const int is_equal = check_wienerns_bank_eq(
          &old_unit->ref_wienerns_bank, token_wienerns_info_cand,
          nsfilter_params->ncoeffs, wiener_class_id, equal_ref_for_class);
      (void)is_equal;
      assert(is_equal >= 0);  // Must exist in bank

      // token_wienerns_info_cand has the best filters for classes <
      // wiener_class_id and the token filter at wiener_class_id. Remaining
      // filters are the computed RU filters that have not entered the merge
      // trial.
      token_wienerns_info_cand->bank_ref_for_class[wiener_class_id] =
          equal_ref_for_class[wiener_class_id];

      // Using count_wienerns_bits_set just in case.
      const int merge_bits = (int)count_wienerns_bits_set(
          is_uv, &x->mode_costs, token_wienerns_info_cand,
          &old_unit->ref_wienerns_bank, nsfilter_params, ALL_WIENERNS_CLASSES);
      old_unit->merge_bits_cand =
          x->mode_costs.wienerns_restore_cost[1] + merge_bits;
    }
    cost_merge_cand += RDCOST_DBL_WITH_NATIVE_BD_DIST(
        x->rdmult, old_unit->merge_bits_cand >> 4, old_unit->merge_sse_cand,
        bit_depth);
  }
  return cost_merge_cand;
}

double accumulate_merge_stats(const RestSearchCtxt *rsc,
                              const WienernsFilterParameters *nsfilter_params,
                              const WienerNonsepInfo *ref_wienerns_info_cand,
                              int begin_idx_cand, Vector *current_unit_stack,
                              Vector *current_unit_indices,
                              double *solver_A_AVG, double *solver_b_AVG,
                              int dim_A, int dim_b, int offset_A, int offset_b,
                              int wiener_class_id) {
  (void)current_unit_indices;
  const int last_idx =
      ((RstUnitSnapshot *)avm_vector_back(current_unit_stack))->rest_unit_idx;
  const MACROBLOCK *const x = rsc->x;
  const int bit_depth = rsc->cm->seq_params.bit_depth;
  double cost_nomerge_cand = 0;
  bool has_begun = false;
  int num_units = 0;
  VECTOR_FOR_EACH(current_unit_stack, listed_unit) {
    RstUnitSnapshot *old_unit = (RstUnitSnapshot *)(listed_unit.pointer);
    RestUnitSearchInfo *old_rusi = &rsc->rusi[old_unit->rest_unit_idx];
    if (old_unit->rest_unit_idx == begin_idx_cand) has_begun = true;
    if (!has_begun) continue;
    if (old_unit->rest_unit_idx == last_idx) continue;
    if (old_rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] ==
            RESTORE_WIENER_NONSEP &&
        !check_wienerns_eq(&old_rusi->wienerns_info, ref_wienerns_info_cand,
                           nsfilter_params->ncoeffs, wiener_class_id))
      continue;

    cost_nomerge_cand +=
        RDCOST_DBL_WITH_NATIVE_BD_DIST(x->rdmult, old_unit->current_bits >> 4,
                                       old_unit->current_sse, bit_depth);

    for (int index = 0; index < dim_A; ++index) {
      solver_A_AVG[index] += old_unit->A[index + offset_A];
    }
    for (int index = 0; index < dim_b; ++index) {
      solver_b_AVG[index] += old_unit->b[index + offset_b];
    }
    num_units++;
  }
  assert(num_units + 1 == (int)current_unit_indices->size);
  // Divide A and b by vector size + 1 to get average.
  for (int index = 0; index < dim_A; ++index) {
    solver_A_AVG[index] = DIVIDE_AND_ROUND(solver_A_AVG[index], num_units + 1);
  }
  for (int index = 0; index < dim_b; ++index) {
    solver_b_AVG[index] = DIVIDE_AND_ROUND(solver_b_AVG[index], num_units + 1);
  }

  return cost_nomerge_cand;
}

#define RU_ON_WEIGHT 1
#define RU_OFF_WEIGHT 1e-10

// Records the RU in rsc->wienerns_stats. The stats themselves are computed
// later by compute_wienerns_stats_mt().
static void gather_stats_wienerns(const RestorationTileLimits *limits,
                                  const AV2PixelRect *tile_rect,
                                  int rest_unit_idx,
                                  int rest_unit_idx_in_rutile, void *priv,
                                  RestorationLineBuffers *rlbs) {
  (void)rlbs;
  (void)tile_rect;

  RestSearchCtxt *rsc = (RestSearchCtxt *)priv;
  assert(rsc->num_filter_classes == rsc->wienerns_bank.filter[0].num_classes);

  if (avm_vector_resize(rsc->wienerns_stats, rsc->wienerns_stats->size + 1) ==
      VECTOR_ERROR)
    return;
  RstUnitStats *unit_stats =
      (RstUnitStats *)avm_vector_back(rsc->wienerns_stats);
  if (rsc->rusi[rest_unit_idx].bru_unit_skipped) {
    memset(unit_stats, 0, sizeof(*unit_stats));
  }
  unit_stats->weight = RU_ON_WEIGHT;
  unit_stats->ru_idx = rest_unit_idx;
  unit_stats->ru_idx_in_tile = rest_unit_idx_in_rutile - rsc->ru_idx_base;
  unit_stats->limits = *limits;
  unit_stats->plane = rsc->plane;
  unit_stats->num_stats_classes = rsc->num_stats_classes;
}

// Computes the stats of one RU recorded by gather_stats_wienerns(). Only reads
// rsc, so several RUs can be done at the same time.
static void compute_unit_stats_wienerns(const RestSearchCtxt *rsc,
                                        RstUnitStats *unit_stats,
                                        WienernsStatsScratch *scratch) {
  if (rsc->rusi[unit_stats->ru_idx].bru_unit_skipped) return;

  RestorationUnitInfo rui;
  initialize_rui_for_nonsep_search(rsc, &rui);
  rui.luma = rsc->luma_stat;
  rui.restoration_type = RESTORE_WIENER_NONSEP;
  set_rui_mbmi_index(rsc, &unit_stats->limits, &rui);
  const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
      rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);
  unit_stats->real_sse = compute_stats_for_wienerns_filter(
      rsc->dgd_buffer, rsc->src_buffer, &unit_stats->limits, rsc->dgd_stride,
      rsc->src_stride, &rui, rsc->cm->seq_params.bit_depth, unit_stats->A,
      unit_stats->b, unit_stats->num_pixels_in_class, nsfilter_params,
      unit_stats->num_stats_classes, scratch);
}

typedef struct {
  const RestSearchCtxt *rsc;
  RstUnitStats *stats;
  int num_units;
  int next_unit;
#if CONFIG_MULTITHREAD
  pthread_mutex_t mutex;
#endif
} WienernsStatsJobs;

// Computes the Wiener stats of RUs until none are left.
static int wienerns_stats_worker(void *arg1, void *arg2) {
  WienernsStatsJobs *jobs = (WienernsStatsJobs *)arg1;
  WienernsStatsScratch *scratch = (WienernsStatsScratch *)arg2;
  while (1) {
#if CONFIG_MULTITHREAD
    pthread_mutex_lock(&jobs->mutex);
#endif
    const int unit = jobs->next_unit++;
#if CONFIG_MULTITHREAD
    pthread_mutex_unlock(&jobs->mutex);
#endif
    if (unit >= jobs->num_units) break;
    compute_unit_stats_wienerns(jobs->rsc, &jobs->stats[unit], scratch);
  }
  return 1;
}

// Fills in the stats of all RUs in rsc->wienerns_stats. Each RU writes only its
// own slot, so the result does not depend on the number of workers.
static void compute_wienerns_stats_mt(RestSearchCtxt *rsc) {
  WienernsStatsJobs jobs;
  jobs.rsc = rsc;
  jobs.stats = (RstUnitStats *)rsc->wienerns_stats->data;
  jobs.num_units = (int)rsc->wienerns_stats->size;
  jobs.next_unit = 0;

  // The worker always locks the mutex, so it is set up even for one worker.
#if CONFIG_MULTITHREAD
  pthread_mutex_init(&jobs.mutex, NULL);
#endif
  const int num_workers = AVMMIN(rsc->num_workers, jobs.num_units);
  if (num_workers > 1) {
    lr_run_workers(rsc, num_workers, wienerns_stats_worker, &jobs,
                   rsc->stats_scratch, sizeof(*rsc->stats_scratch));
  } else {
    for (int unit = 0; unit < jobs.num_units; ++unit) {
      compute_unit_stats_wienerns(rsc, &jobs.stats[unit], rsc->stats_scratch);
    }
  }
#if CONFIG_MULTITHREAD
  pthread_mutex_destroy(&jobs.mutex);
#endif
}

// Returns the sse of using the frame filters on the RU specified with limits.
static int64_t evaluate_frame_filter(RestSearchCtxt *rsc,
                                     const RestorationTileLimits *limits,
                                     RestorationUnitInfo *rui) {
  int num_classes = rsc->num_filter_classes;
  assert(rui->wienerns_info.num_classes == num_classes);

  // Assume one set of filters for now.
  const int num_frame_filters = rsc->frame_filter_bank.bank_size_for_class[0];
  (void)num_frame_filters;
  assert(num_frame_filters == 1);
  for (int c_id = 1; c_id < num_classes; ++c_id) {
    assert(rsc->frame_filter_bank.bank_size_for_class[c_id] ==
           num_frame_filters);
  }

  // Copy from bank to rui, all classes are at the same ref in the dictionary.
  const int frame_filter_ref = 0;
  for (int c_id = 0; c_id < num_classes; ++c_id) {
    const WienerNonsepInfo *bank_info = av2_constref_from_wienerns_bank(
        &rsc->frame_filter_bank, frame_filter_ref, c_id);
    copy_nsfilter_taps_for_class(&rui->wienerns_info, bank_info, c_id);
    rui->wienerns_info.match_indices[c_id] = bank_info->match_indices[c_id];
    rui->wienerns_info.bank_ref_for_class[c_id] = 0;
  }

  // Evaluate on RU using all classes.
  rui->wiener_class_id_restrict = -1;
  const int64_t sse =
      calc_finer_tile_search_error(rsc, limits, &rsc->tile_rect, rui);
  return sse;
}

// Determines the cost of using the frame filters on an RU
// (RESTORE_WIENER_NONSEP mode), compares the cost to none (RESTORE_NONE), and
// updates the RU mode, sse, bits accordingly.
static int64_t decide_wienerns_on_off(RestSearchCtxt *rsc, int rest_unit_idx,
                                      double cost_none, int64_t bits_none) {
  RestUnitSearchInfo *rusi = &rsc->rusi[rest_unit_idx];
  const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
      rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);
  const MACROBLOCK *const x = rsc->x;
  const int bit_depth = rsc->cm->seq_params.bit_depth;

  const WienerNonsepInfoBank *bank_to_use = &rsc->frame_filter_bank;

  int equal_ref_for_class[WIENERNS_MAX_CLASSES] = { 0 };
  const int is_equal = check_wienerns_bank_eq(
      bank_to_use, &rusi->wienerns_info, nsfilter_params->ncoeffs,
      ALL_WIENERNS_CLASSES, equal_ref_for_class);
  (void)is_equal;
  assert(is_equal == 0);

  const int num_frame_filters = rsc->frame_filter_bank.bank_size_for_class[0];
  (void)num_frame_filters;
  for (int c_id = 1; c_id < rsc->num_filter_classes; ++c_id) {
    assert(rsc->frame_filter_bank.bank_size_for_class[c_id] ==
           num_frame_filters);
  }
  // Assume one set of filters for now.
  assert(num_frame_filters == 1);
  const int64_t filter_tap_bits = 0;
  const int64_t bits_wienerns =
      x->mode_costs.wienerns_restore_cost[1] + filter_tap_bits;
  double cost_wienerns = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      x->rdmult, bits_wienerns >> 4, rusi->sse[RESTORE_WIENER_NONSEP],
      bit_depth);

  const RestorationType rtype =
      (cost_wienerns < cost_none) ? RESTORE_WIENER_NONSEP : RESTORE_NONE;
  rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] = rtype;
  rsc->sse += rusi->sse[rtype];
  const int64_t bits = (cost_wienerns < cost_none) ? bits_wienerns : bits_none;
  rsc->bits += bits;

  if (cost_wienerns < cost_none)
    av2_add_to_wienerns_bank(&rsc->wienerns_bank, &rusi->wienerns_info,
                             ALL_WIENERNS_CLASSES);
  return bits;
}

static void search_wienerns_visitor(const RestorationTileLimits *limits,
                                    const AV2PixelRect *tile_rect,
                                    int rest_unit_idx,
                                    int rest_unit_idx_in_rutile, void *priv,
                                    RestorationLineBuffers *rlbs) {
  (void)tile_rect;
  (void)rlbs;
  (void)rest_unit_idx_in_rutile;

  RestSearchCtxt *rsc = (RestSearchCtxt *)priv;
  RestUnitSearchInfo *rusi = &rsc->rusi[rest_unit_idx];

  if (rusi->bru_unit_skipped) {
    for (RestorationType r = 0; r < RESTORE_SWITCHABLE_TYPES; ++r) {
      rusi->best_rtype[r] = RESTORE_NONE;
    }
  }

  const MACROBLOCK *const x = rsc->x;
  const int64_t bits_none = x->mode_costs.wienerns_restore_cost[0];
  const int bit_depth = rsc->cm->seq_params.bit_depth;
  double cost_none = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      x->rdmult, bits_none >> 4, rusi->sse[RESTORE_NONE], bit_depth);

  RestorationUnitInfo rui;
  initialize_rui_for_nonsep_search(rsc, &rui);
  set_rui_mbmi_index(rsc, limits, &rui);

  // Classification has already been calculated by search_pc_wiener_visitor().
  rui.compute_classification = 0;
  // Ensure search_pc_wiener_visitor was done and classification was computed.
  assert(rsc->classification_is_buffered);

  rui.restoration_type = RESTORE_WIENER_NONSEP;
  const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
      rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);

  const RstUnitStats *unit_stats = (const RstUnitStats *)avm_vector_const_get(
      rsc->wienerns_stats, rest_unit_idx_in_rutile);
  assert(unit_stats->ru_idx == rest_unit_idx);
  assert(unit_stats->ru_idx_in_tile + rsc->ru_idx_base ==
         rest_unit_idx_in_rutile);
  assert(unit_stats->plane == rsc->plane);
  assert(rusi->sse[RESTORE_NONE] == unit_stats->real_sse);

  if (rsc->frame_filters_on && !rusi->bru_unit_skipped) {
    // Pick the best filter for this RU.
    rusi->sse[RESTORE_WIENER_NONSEP] = evaluate_frame_filter(rsc, limits, &rui);

    assert(rusi->sse[RESTORE_WIENER_NONSEP] != INT64_MAX);
    rusi->wienerns_info = rui.wienerns_info;
    // Pick among filtering or RESTORE_NONE.
    decide_wienerns_on_off(rsc, rest_unit_idx, cost_none, bits_none);
    if (rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] == RESTORE_WIENER_NONSEP)
      rsc->num_wiener_nonsep++;
    return;
  }

  if (rusi->bru_unit_skipped ||
      !compute_quantized_wienerns_filter(
          rsc, limits, &rsc->tile_rect, &rui, unit_stats->A, unit_stats->b,
          unit_stats->real_sse, nsfilter_params)) {
    rsc->bits += bits_none;
    rsc->sse += rusi->sse[RESTORE_NONE];
    rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] = RESTORE_NONE;
    rusi->sse[RESTORE_WIENER_NONSEP] = INT64_MAX;
    return;
  }
  avm_clear_system_state();
  rusi->sse[RESTORE_WIENER_NONSEP] = finer_tile_search_wienerns(
      rsc, limits, &rsc->tile_rect, &rui, nsfilter_params, 1,
      &rsc->wienerns_bank, ALL_WIENERNS_CLASSES);

  rusi->wienerns_info = rui.wienerns_info;
  assert(rusi->sse[RESTORE_WIENER_NONSEP] != INT64_MAX);

  const int num_classes = rsc->num_filter_classes;
  assert(num_classes == rsc->wienerns_bank.filter[0].num_classes);
  // Merge candidates are evaluated in the statistics domain only with
  // single-class statistics.
  const int use_stat_merge = rsc->lpf_sf->wienerns_stat_merge_eval &&
                             num_classes == 1 &&
                             unit_stats->num_stats_classes == 1;
  if (num_classes > 1) {
    rui.wiener_class_id_restrict = -1;
    calc_finer_tile_search_error(rsc, limits, &rsc->tile_rect, &rui);
  }
  double solver_A_AVG[WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX];
  const int class_dim_A = WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX;
  double solver_b_AVG[WIENERNS_TAPS_MAX];
  const int class_dim_b = WIENERNS_TAPS_MAX;
  const int coeffs_dim_A = nsfilter_params->ncoeffs * nsfilter_params->ncoeffs;
  const int coeffs_dim_b = nsfilter_params->ncoeffs;

  int is_uv = (rsc->plane != AVM_PLANE_Y);
  Vector *current_unit_stack = rsc->unit_stack;
  int64_t bits_nomerge_base =
      x->mode_costs.wienerns_restore_cost[1] +
      count_wienerns_bits_set(rsc->plane, &x->mode_costs, &rusi->wienerns_info,
                              &rsc->wienerns_bank, nsfilter_params,
                              ALL_WIENERNS_CLASSES);

  // Only test the reference in rusi->wienerns_info.bank_ref, generated from
  // the count call above.
  int ns_bank_ref_base[WIENERNS_MAX_CLASSES];
  memcpy(ns_bank_ref_base, rusi->wienerns_info.bank_ref_for_class,
         num_classes * sizeof(*ns_bank_ref_base));

  // Copy the bank_refs to rui.
  memcpy(rui.wienerns_info.bank_ref_for_class,
         rusi->wienerns_info.bank_ref_for_class,
         num_classes * sizeof(*ns_bank_ref_base));
  double cost_nomerge_base = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      x->rdmult, bits_nomerge_base >> 4, rusi->sse[RESTORE_WIENER_NONSEP],
      bit_depth);
  const int bits_min = x->mode_costs.wienerns_restore_cost[1] +
                       x->mode_costs.merged_param_cost[1] +
                       (1 << AV2_PROB_COST_SHIFT);
  const double cost_min = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      x->rdmult, bits_min >> 4, rusi->sse[RESTORE_WIENER_NONSEP], bit_depth);
  const double cost_nomerge_thr = (cost_nomerge_base + 3 * cost_min) / 4;
  const RestorationType rtype =
      (cost_none <= cost_nomerge_thr) ? RESTORE_NONE : RESTORE_WIENER_NONSEP;
  if (cost_none <= cost_nomerge_thr) {
    bits_nomerge_base = bits_none;
    cost_nomerge_base = cost_none;
  }

  RstUnitSnapshot unit_snapshot;
  memset(&unit_snapshot, 0, sizeof(unit_snapshot));
  unit_snapshot.limits = *limits;
  unit_snapshot.rest_unit_idx = rest_unit_idx;
  unit_snapshot.A = unit_stats->A;
  unit_snapshot.b = unit_stats->b;
  unit_snapshot.stat_sse_offset = 0;
  if (use_stat_merge) {
    unit_snapshot.stat_sse_offset =
        (double)rusi->sse[RESTORE_WIENER_NONSEP] -
        predict_sse_from_stats(
            unit_stats->A, unit_stats->b, rusi->sse[RESTORE_NONE],
            const_nsfilter_taps(&rusi->wienerns_info, 0), nsfilter_params);
  }
  rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] = rtype;
  rsc->sse += rusi->sse[rtype];
  rsc->bits += bits_nomerge_base;
  unit_snapshot.current_sse = rusi->sse[rtype];
  unit_snapshot.current_bits = bits_nomerge_base;
  // Only matters for first unit in stack.
  unit_snapshot.ref_wienerns_bank = rsc->wienerns_bank;
  // If current_unit_stack is empty, we can leave early.
  if (avm_vector_is_empty(current_unit_stack)) {
    if (rtype == RESTORE_WIENER_NONSEP)
      av2_add_to_wienerns_bank(&rsc->wienerns_bank, &rusi->wienerns_info,
                               ALL_WIENERNS_CLASSES);
    avm_vector_push_back(current_unit_stack, &unit_snapshot);
    if (rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] == RESTORE_WIENER_NONSEP)
      rsc->num_wiener_nonsep++;
    return;
  }
  // Handles special case where no-merge filter is equal to merged
  // filter for the stack - we don't want to perform another merge and
  // get a less optimal filter, but we want to continue building the stack.
  int equal_ref_for_class[WIENERNS_MAX_CLASSES] = { 0 };
  if (rtype == RESTORE_WIENER_NONSEP &&
      check_wienerns_bank_eq(&rsc->wienerns_bank, &rusi->wienerns_info,
                             nsfilter_params->ncoeffs, ALL_WIENERNS_CLASSES,
                             equal_ref_for_class) >= 0) {
    rsc->bits -= bits_nomerge_base;
    memcpy(rusi->wienerns_info.bank_ref_for_class, equal_ref_for_class,
           rusi->wienerns_info.num_classes * (*equal_ref_for_class));
    unit_snapshot.current_bits =
        x->mode_costs.wienerns_restore_cost[1] +
        count_wienerns_bits_set(is_uv, &x->mode_costs, &rusi->wienerns_info,
                                &rsc->wienerns_bank, nsfilter_params,
                                ALL_WIENERNS_CLASSES);
    rsc->bits += unit_snapshot.current_bits;
    avm_vector_push_back(current_unit_stack, &unit_snapshot);
    if (rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] == RESTORE_WIENER_NONSEP)
      rsc->num_wiener_nonsep++;
    return;
  }
  // Push current unit onto stack.
  avm_vector_push_back(current_unit_stack, &unit_snapshot);
  const int last_idx =
      ((RstUnitSnapshot *)avm_vector_back(current_unit_stack))->rest_unit_idx;

  double cost_merge = DBL_MAX;
  double cost_nomerge = 0;
  int begin_idx[WIENERNS_MAX_CLASSES];
  int bank_ref[WIENERNS_MAX_CLASSES];

  // Set rui_merge_best as the current best filters with the best refs.
  RestorationUnitInfo rui_merge_best = rui;

  // Trial start
  int merged_class_count = 0;
  for (int c_id = 0; c_id < num_classes; ++c_id) {
    bank_ref[c_id] = -1;
    begin_idx[c_id] = -1;
    for (int bank_ref_cand = 0;
         bank_ref_cand <
         AVMMAX(1, rsc->wienerns_bank.bank_size_for_class[c_id]);
         bank_ref_cand++) {
#if MERGE_DRL_SEARCH_LEVEL == 1
      // Only check the best and zero references for the solved filter.
      if (bank_ref_cand != 0 && bank_ref_cand != ns_bank_ref_base[c_id])
        continue;
#elif MERGE_DRL_SEARCH_LEVEL == 2
      // Only check the best reference for the solved filter.
      if (bank_ref_cand != ns_bank_ref_base[c_id]) continue;
#else
      (void)ns_bank_ref_base;
#endif

      // Needed to track the set of merge candidate RUs.
      // set_merge_sse_and_bits() uses ALL_WIENERNS_CLASSES to calculate bits.
      // Hence initialize with the best filters we have from rui_merge_best but
      // use the c_id filter from the bank. The latter is needed to calculate
      // merge bits for c_id, the former all other bits.
      WienerNonsepInfo token_wienerns_info_cand = rui_merge_best.wienerns_info;
      copy_nsfilter_taps_for_class(
          &token_wienerns_info_cand,
          av2_constref_from_wienerns_bank(&rsc->wienerns_bank, bank_ref_cand,
                                          c_id),
          c_id);
      token_wienerns_info_cand.bank_ref_for_class[c_id] = bank_ref_cand;

      // Keep track of would be merge leader's bank.
      WienerNonsepInfoBank *begin_wienerns_bank = NULL;
      // Get the begin unit of the run using the candidate taps.
      int begin_idx_cand =
          get_merge_begin_index(rsc, nsfilter_params, &token_wienerns_info_cand,
                                current_unit_stack, &begin_wienerns_bank, c_id);
      if (begin_idx_cand == -1) continue;
      assert(begin_wienerns_bank != NULL);
      begin_wienerns_bank = begin_wienerns_bank != NULL ? &rsc->wienerns_bank
                                                        : begin_wienerns_bank;

      // Populate current_unit_indices with the indices of RUs using this
      // filter.
      Vector *current_unit_indices = rsc->unit_indices;
      avm_vector_clear(current_unit_indices);
      populate_current_unit_indices(
          rsc, nsfilter_params, &token_wienerns_info_cand, begin_idx_cand,
          current_unit_stack, current_unit_indices, c_id);

      // Initialize stats.
      double cost_nomerge_cand = cost_nomerge_base;
      const int offset_A = c_id * class_dim_A;
      memcpy(solver_A_AVG, unit_stats->A + offset_A,
             coeffs_dim_A * sizeof(*unit_stats->A));

      const int offset_b = c_id * class_dim_b;
      memcpy(solver_b_AVG, unit_stats->b + offset_b,
             coeffs_dim_b * sizeof(*unit_stats->b));

      // Get current cost and the average of A and b.
      cost_nomerge_cand += accumulate_merge_stats(
          rsc, nsfilter_params, &token_wienerns_info_cand, begin_idx_cand,
          current_unit_stack, current_unit_indices, solver_A_AVG, solver_b_AVG,
          coeffs_dim_A, coeffs_dim_b, offset_A, offset_b, c_id);

      // Generate new filter.
      RestorationUnitInfo rui_merge_cand = rui_merge_best;
      rui_merge_cand.restoration_type = RESTORE_WIENER_NONSEP;

      const int num_feat = nsfilter_params->ncoeffs;
      int linsolve_successful = compute_wienerns_filter_select_master(
          rsc, limits, &rsc->tile_rect, &rui_merge_cand, c_id, num_feat,
          nsfilter_params->nsubsets - 1, solver_A_AVG, num_feat, solver_b_AVG,
          rsc->wienerns_tmpbuf, nsfilter_params, 0);
      if (!linsolve_successful) continue;

      avm_clear_system_state();

      // After this call rsc will have updated buffers. We will reset below if
      // not merging.
      if (!use_stat_merge) {
        finer_tile_search_wienerns(rsc, NULL, &rsc->tile_rect, &rui_merge_cand,
                                   nsfilter_params, 1, begin_wienerns_bank,
                                   c_id);
      }

      // Iterate through vector to set candidate merge sse and bits on
      // current_unit_stack.
      const double cost_merge_cand = set_cand_merge_sse_and_bits(
          rsc, nsfilter_params, &rsc->tile_rect, begin_idx_cand,
          current_unit_stack, &token_wienerns_info_cand, &rui_merge_cand, c_id,
          use_stat_merge);

      // Find the candidate that brings the largest improvement over touched
      // RUs. The best such candidate can still be worse than nomerge.
      if (cost_merge_cand - cost_nomerge_cand < cost_merge - cost_nomerge) {
        begin_idx[c_id] = begin_idx_cand;
        bank_ref[c_id] = bank_ref_cand;
        cost_merge = cost_merge_cand;
        cost_nomerge = cost_nomerge_cand;
        bool has_begun = false;
        VECTOR_FOR_EACH(current_unit_stack, listed_unit) {
          RstUnitSnapshot *old_unit = (RstUnitSnapshot *)(listed_unit.pointer);
          RestUnitSearchInfo *old_rusi = &rsc->rusi[old_unit->rest_unit_idx];
          if (old_unit->rest_unit_idx == begin_idx_cand) has_begun = true;
          if (!has_begun) continue;
          if (old_rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] ==
                  RESTORE_WIENER_NONSEP &&
              old_unit->rest_unit_idx != last_idx &&
              !check_wienerns_eq(&old_rusi->wienerns_info,
                                 &token_wienerns_info_cand,
                                 nsfilter_params->ncoeffs, c_id))
            continue;
          old_unit->merge_sse = old_unit->merge_sse_cand;
          old_unit->merge_bits = old_unit->merge_bits_cand;
        }

        if (cost_merge < cost_nomerge) {
          // We found a better merge candidate that will be merged. Update best
          // filters.
          // Keep track of bank_ref_for_class as we will assign rui_merge_best
          // to token_wienerns_info_cand which in turn will be used to calculate
          // bits in set_cand_merge_sse_and_bits().
          rui_merge_cand.wienerns_info.bank_ref_for_class[c_id] = bank_ref_cand;
          copy_nsfilter_taps_for_class(&rui_merge_best.wienerns_info,
                                       &rui_merge_cand.wienerns_info, c_id);
        }
      }
      if (num_classes > 1 &&
          (begin_idx[c_id] != begin_idx_cand || cost_merge >= cost_nomerge)) {
        // We will not be merging this trial even if it is the best cand. Reset
        // rsc buffers to the best solution so far. Re-establish dst.
        rui_merge_best.wiener_class_id_restrict = c_id;
        reset_unit_stack_dst_buffers(rsc, NULL, &rsc->tile_rect,
                                     &rui_merge_best);
      }
      avm_vector_clear(current_unit_indices);
    }
    // Trial end

    RstUnitSnapshot *last_unit = avm_vector_back(current_unit_stack);
    RestUnitSearchInfo *last_rusi = &rsc->rusi[last_unit->rest_unit_idx];
    (void)last_rusi;
    if (cost_merge < cost_nomerge && begin_idx[c_id] != -1) {
      ++merged_class_count;
      const WienerNonsepInfo *token_wienerns_info =
          av2_constref_from_wienerns_bank(&rsc->wienerns_bank, bank_ref[c_id],
                                          c_id);
      // Update data within the stack.
      bool has_begun = false;
      VECTOR_FOR_EACH(current_unit_stack, listed_unit) {
        RstUnitSnapshot *old_unit = (RstUnitSnapshot *)(listed_unit.pointer);
        RestUnitSearchInfo *old_rusi = &rsc->rusi[old_unit->rest_unit_idx];
        if (old_unit->rest_unit_idx == begin_idx[c_id]) has_begun = true;
        if (!has_begun) continue;
        if (old_rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] ==
                RESTORE_WIENER_NONSEP &&
            old_unit->rest_unit_idx != last_idx &&
            !check_wienerns_eq(&old_rusi->wienerns_info, token_wienerns_info,
                               nsfilter_params->ncoeffs, c_id))
          continue;

        if (old_unit->rest_unit_idx != begin_idx[c_id]) {
          const int is_equal = check_wienerns_bank_eq(
              &old_unit->ref_wienerns_bank, token_wienerns_info,
              nsfilter_params->ncoeffs, c_id, equal_ref_for_class);
          (void)is_equal;
          assert(is_equal >= 0);  // Must exist in bank
          // Update bank.
          av2_upd_to_wienerns_bank(&old_unit->ref_wienerns_bank,
                                   equal_ref_for_class[c_id],
                                   &rui_merge_best.wienerns_info, c_id);
          // Copy filter taps.
          copy_nsfilter_taps_for_class(&old_rusi->wienerns_info,
                                       &rui_merge_best.wienerns_info, c_id);
          // Keep track of bank_ref as copy_nsfilter_taps_for_class updates it.
          old_rusi->wienerns_info.bank_ref_for_class[c_id] =
              equal_ref_for_class[c_id];
        } else {
          // Merge leader. Copy filter taps.
          copy_nsfilter_taps_for_class(&old_rusi->wienerns_info,
                                       &rui_merge_best.wienerns_info, c_id);
          // Keep track of bank_ref as copy_nsfilter_taps_for_class updates it.
          count_wienerns_bits_set(
              is_uv, &x->mode_costs, &old_rusi->wienerns_info,
              &old_unit->ref_wienerns_bank, nsfilter_params, c_id);
        }
        old_rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] = RESTORE_WIENER_NONSEP;
        old_rusi->sse[RESTORE_WIENER_NONSEP] = old_unit->merge_sse;
        rsc->sse -= old_unit->current_sse;
        rsc->sse += old_unit->merge_sse;
        rsc->bits -= old_unit->current_bits;
        rsc->bits += old_unit->merge_bits;
        old_unit->current_sse = old_unit->merge_sse;
        old_unit->current_bits = old_unit->merge_bits;
      }
      // Above we updated the entire stack. Here we update rsc->wienerns_bank.
      const int is_equal = check_wienerns_bank_eq(
          &last_unit->ref_wienerns_bank, &rui_merge_best.wienerns_info,
          nsfilter_params->ncoeffs, c_id, equal_ref_for_class);
      (void)is_equal;
      assert(is_equal >= 0);  // Must exist in bank
      assert(check_wienerns_eq(
          &rui_merge_best.wienerns_info,
          av2_constref_from_wienerns_bank(
              &last_unit->ref_wienerns_bank,
              rui_merge_best.wienerns_info.bank_ref_for_class[c_id], c_id),
          nsfilter_params->ncoeffs, c_id));
      av2_upd_to_wienerns_bank(&rsc->wienerns_bank, equal_ref_for_class[c_id],
                               &rui_merge_best.wienerns_info, c_id);
    } else {
      assert(check_wienerns_eq(&last_rusi->wienerns_info,
                               &rui_merge_best.wienerns_info,
                               nsfilter_params->ncoeffs, c_id));
      // Copy current unit from the top of the stack.
      // memset(&unit_snapshot, 0, sizeof(unit_snapshot));
      // unit_snapshot = *(RstUnitSnapshot
      // *)avm_vector_back(current_unit_stack); RESTORE_WIENER_NONSEP units
      // become start of new stack, and RESTORE_NONE units are discarded.
      if (rtype == RESTORE_WIENER_NONSEP) {
        // We may be merging some c_ids but not this one.
        av2_add_to_wienerns_bank(&rsc->wienerns_bank, &rusi->wienerns_info,
                                 c_id);
        // avm_vector_clear(current_unit_stack);
        // avm_vector_push_back(current_unit_stack, &unit_snapshot);
      }
    }
  }
  if (merged_class_count == 0 && rtype != RESTORE_WIENER_NONSEP) {
    avm_vector_pop_back(current_unit_stack);
  }
  if (rusi->best_rtype[RESTORE_WIENER_NONSEP - 1] == RESTORE_WIENER_NONSEP)
    rsc->num_wiener_nonsep++;
}

static int get_switchable_restore_cost(const AV2_COMMON *const cm,
                                       const MACROBLOCK *const x, int plane,
                                       int rest_type) {
  (void)cm;
  int cost = 0;
  if (plane) return 0;
  for (int re = 0; re <= RESTORE_SWITCHABLE - 2; re++) {
    if (cm->features.lr_tools_disable_mask[plane] & (1 << re)) continue;
    const int found = (re == rest_type);
    cost += x->mode_costs.switchable_flex_restore_cost[re][plane][found];
    if (found) break;
  }
  return cost;
}

static int64_t count_switchable_bits(int rest_type, RestSearchCtxt *rsc,
                                     RestUnitSearchInfo *rusi) {
  const MACROBLOCK *const x = rsc->x;
  const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
      rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);

  // Ensure search_switchable does not punish frame level filters.
  const WienerNonsepInfoBank *bank_to_use =
      rsc->adjust_switchable_for_frame_filters ? &rsc->frame_filter_bank
                                               : &rsc->wienerns_bank;

  if (rest_type > RESTORE_NONE) {
    if (rsc->lpf_sf->wienerns_switchable_opt) {
      if (rusi->sse[rest_type] == INT64_MAX) rest_type = RESTORE_NONE;
    } else {
      if (rusi->best_rtype[rest_type - 1] == RESTORE_NONE)
        rest_type = RESTORE_NONE;
    }
  }
  int64_t coeff_bits = 0;
  switch (rest_type) {
    case RESTORE_NONE: coeff_bits = 0; break;
    case RESTORE_PC_WIENER:
      // No side-information for now.
      coeff_bits = 0;
      break;
    case RESTORE_WIENER_NONSEP:
      coeff_bits = count_wienerns_bits_set(
          rsc->plane, &x->mode_costs, &rusi->wienerns_info, bank_to_use,
          nsfilter_params, ALL_WIENERNS_CLASSES);
      break;
    default: assert(0); break;
  }

  if (rsc->adjust_switchable_for_frame_filters &&
      rest_type == RESTORE_WIENER_NONSEP &&
      rsc->frame_filter_bank.bank_size_for_class[0] == 1) {
    coeff_bits = 0;
  }

  const int64_t bits =
      get_switchable_restore_cost(rsc->cm, x, rsc->plane, rest_type) +
      coeff_bits;
  return bits;
}

static void search_switchable_visitor(const RestorationTileLimits *limits,
                                      const AV2PixelRect *tile_rect,
                                      int rest_unit_idx, int rest_unit_idx_seq,
                                      void *priv,
                                      RestorationLineBuffers *rlbs) {
  (void)limits;
  (void)tile_rect;
  (void)rlbs;
  (void)rest_unit_idx_seq;
  RestSearchCtxt *rsc = (RestSearchCtxt *)priv;
  RestUnitSearchInfo *rusi = &rsc->rusi[rest_unit_idx];

  const MACROBLOCK *const x = rsc->x;

  bool skip_search = rsc->plane > 0;
  if (rusi->bru_unit_skipped) {
    skip_search = true;
  }
  if (skip_search) {
    rsc->sse += rusi->sse[RESTORE_NONE];
    rusi->best_rtype[RESTORE_SWITCHABLE - 1] = RESTORE_NONE;
    return;
  }

  if (!rsc->adjust_switchable_for_frame_filters && rsc->frame_filters_on &&
      rsc->wienerns_bank.bank_size_for_class[0] == 1) {
    assert(rsc->cm->frame_filter_dictionary != NULL);
    assert(rsc->cm->translated_pcwiener_filters != NULL);
    assert(rsc->cm->translation_done);
    int dict_stride = rsc->cm->frame_filter_dictionary_stride;
    int16_t *frame_filter_dictionary = rsc->cm->frame_filter_dictionary;
    *rsc->cm->num_ref_filters = set_frame_filter_dictionary(
        rsc->plane, rsc->cm, rsc->frame_filter_bank.filter->num_classes,
        frame_filter_dictionary, dict_stride);
    rsc->frame_filter_bank.filter->num_ref_filters = *rsc->cm->num_ref_filters;

    // Initialize bank for first call.
    const int nopcw =
        disable_pcwiener_filters_in_framefilters(&rsc->cm->seq_params);
    const int base_qindex = rsc->cm->quant_params.base_qindex;
    fill_first_slot_of_bank_with_filter_match(
        rsc->plane, &rsc->wienerns_bank, rsc->frame_filter_bank.filter,
        rsc->frame_filter_bank.filter->match_indices, base_qindex,
        ALL_WIENERNS_CLASSES, frame_filter_dictionary, dict_stride, nopcw);
  }

  double best_cost = 0;
  int64_t best_bits = 0;
  RestorationType best_rtype = RESTORE_NONE;

  for (RestorationType r = 0; r < RESTORE_SWITCHABLE_TYPES; ++r) {
    if (rusi->bru_unit_skipped) {
      assert(r == 0);
      // only none case exists in RU skip
      break;
    }
    // Check for the condition that non-sep wiener search could not
    // find a solution or the solution was worse than RESTORE_NONE.
    // In either case the best_rtype will be set as RESTORE_NONE. These
    // should be skipped from the test below.
    if (r > RESTORE_NONE) {
      if (rsc->lpf_sf->wienerns_switchable_opt) {
        if (rusi->sse[r] == INT64_MAX) continue;
      } else {
        if (rusi->best_rtype[r - 1] == RESTORE_NONE) continue;
      }
    }
    if (rsc->cm->features.lr_tools_disable_mask[rsc->plane] & (1 << r))
      continue;
    if (rsc->plane != AVM_PLANE_Y && r == RESTORE_PC_WIENER) continue;

    const int64_t sse = rusi->sse[r];
    int64_t bits = count_switchable_bits(r, rsc, rusi);
    double cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(x->rdmult, bits >> 4, sse,
                                                 rsc->cm->seq_params.bit_depth);
    if (r == 0 || cost < best_cost) {
      best_cost = cost;
      best_bits = bits;
      best_rtype = r;
    }
  }

  rusi->best_rtype[RESTORE_SWITCHABLE - 1] = best_rtype;
  rsc->sse += rusi->sse[best_rtype];
  rsc->bits += best_bits;

  if (best_rtype == RESTORE_PC_WIENER) {
    // No side-information for now.
  } else if (best_rtype == RESTORE_WIENER_NONSEP) {
    rsc->num_wiener_nonsep++;
    const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
        rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);
    int equal_ref_for_class[WIENERNS_MAX_CLASSES] = { 0 };
    for (int c_id = 0; c_id < rusi->wienerns_info.num_classes; ++c_id) {
      const int is_equal = check_wienerns_bank_eq(
          &rsc->wienerns_bank, &rusi->wienerns_info, nsfilter_params->ncoeffs,
          c_id, equal_ref_for_class);
      if (is_equal == -1) {
        av2_add_to_wienerns_bank(&rsc->wienerns_bank, &rusi->wienerns_info,
                                 c_id);
      }
    }
  }
  if (rsc->frame_filters_on) {
    for (int c_id = 0; c_id < rsc->num_filter_classes; ++c_id)
      assert(rsc->wienerns_bank.bank_size_for_class[c_id] <= 2);
  }
}

static void adjust_frame_rtype(RestorationInfo *rsi, int plane_ntiles,
                               RestSearchCtxt *rsc, const ToolCfg *tool_cfg) {
  (void)rsc;
  (void)tool_cfg;
  if (rsi->frame_restoration_type == RESTORE_NONE) return;
  int tool_count[RESTORE_SWITCHABLE_TYPES] = { 0 };
  for (int u = 0; u < plane_ntiles; ++u) {
    RestorationType rt = rsi->unit_info[u].restoration_type;
    tool_count[rt]++;
  }
  int ntools = 0;
  RestorationType rused = RESTORE_NONE;
  for (int j = 1; j < RESTORE_SWITCHABLE_TYPES; ++j) {
    if (tool_count[j] > 0) {
      ntools++;
      rused = j;
      assert((rsc->cm->features.lr_tools_disable_mask[rsc->plane] & (1 << j)) ==
             0);
    }
  }
  rsi->frame_restoration_type = ntools < 2 ? rused : RESTORE_SWITCHABLE;
  if (rsi->frame_restoration_type != RESTORE_WIENER_NONSEP &&
      rsi->frame_restoration_type != RESTORE_SWITCHABLE) {
    rsi->frame_filters_on = 0;
    rsi->temporal_pred_flag = 0;
    rsi->rst_ref_pic_idx = -1;
  }

  return;
}

static AVM_INLINE void copy_unit_info(RestorationType frame_rtype,
                                      const RestUnitSearchInfo *rusi,
                                      RestorationUnitInfo *rui,
                                      RestSearchCtxt *rsc) {
  const ModeCosts *mode_costs = &rsc->x->mode_costs;
  assert(frame_rtype > 0);
  rui->restoration_type = frame_rtype == RESTORE_NONE
                              ? RESTORE_NONE
                              : rusi->best_rtype[frame_rtype - 1];
  if (rusi->bru_unit_skipped) {
    rui->restoration_type = RESTORE_NONE;
    return;
  }
  if (rui->restoration_type == RESTORE_PC_WIENER) {
    // No side-information for now.
  } else if (rui->restoration_type == RESTORE_WIENER_NONSEP) {
    rui->wienerns_info = rusi->wienerns_info;
    const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
        rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);
    int equal_ref_for_class[WIENERNS_MAX_CLASSES] = { 0 };
    count_wienerns_bits_set(rsc->plane, mode_costs, &rui->wienerns_info,
                            &rsc->wienerns_bank, nsfilter_params,
                            ALL_WIENERNS_CLASSES);
    for (int c_id = 0; c_id < rui->wienerns_info.num_classes; ++c_id) {
      const int is_equal = check_wienerns_bank_eq(
          &rsc->wienerns_bank, &rui->wienerns_info, nsfilter_params->ncoeffs,
          c_id, equal_ref_for_class);
      if (is_equal == -1) {
        av2_add_to_wienerns_bank(&rsc->wienerns_bank, &rui->wienerns_info,
                                 c_id);
      }
    }
  }
}

static AVM_INLINE void bru_set_sru_skip(RestSearchCtxt *rsc, int rrow0,
                                        int rrow1, int rcol0, int rcol1) {
  const RestorationInfo *rsi = &rsc->cm->rst_info[rsc->plane];
  const int ru_size = rsi->restoration_unit_size;
  const int is_uv = rsc->plane > 0;
  const int ss_x = is_uv && rsc->cm->seq_params.subsampling_x;
  const int ss_y = is_uv && rsc->cm->seq_params.subsampling_y;
  const int rstride = rsi->horz_units_per_frame;
  for (int rrow = rrow0; rrow < rrow1; ++rrow) {
    for (int rcol = rcol0; rcol < rcol1; ++rcol) {
      const int runit_idx = rcol + rrow * rstride;
      RestUnitSearchInfo *rusi = &rsc->rusi[runit_idx];
      if (rsc->cm->bru.enabled) {
        AV2PixelRect ru_sb_rect = av2_get_rutile_rect(
            rsc->cm, is_uv, rrow, rrow + 1, rcol, rcol + 1, ru_size, ru_size);
        ru_sb_rect.top <<= (is_uv && ss_y);
        ru_sb_rect.bottom <<= (is_uv && ss_y);
        ru_sb_rect.left <<= (is_uv && ss_x);
        ru_sb_rect.right <<= (is_uv && ss_x);
        // very similar to bru_is_fu_skipped_mbmi(), but this one uses rect
        if (is_ru_bru_skip(rsc->cm, &ru_sb_rect)) {
          rusi->bru_unit_skipped = 1;
        } else {
          rusi->bru_unit_skipped = 0;
        }
      } else {
        rusi->bru_unit_skipped = 0;
      }
    }
  }
}

// Calls visitor function fun() for every RU in one RU-tile, in the order in
// which they are signaled in the bit-stream. Sets the BRU skip flag of each RU
// first when set_skip is 1.
static void visit_rutile(RestSearchCtxt *rsc, int tile_row, int tile_col,
                         int *processed, rest_unit_visitor_t fun,
                         int set_skip) {
  const int is_uv = rsc->plane > 0;
  const int ss_y = is_uv && rsc->cm->seq_params.subsampling_y;
  const RestorationInfo *rsi = &rsc->cm->rst_info[rsc->plane];
  const int ru_size = rsi->restoration_unit_size;
  TileInfo tile_info;
  av2_tile_set_row(&tile_info, rsc->cm, tile_row);
  av2_tile_set_col(&tile_info, rsc->cm, tile_col);
  assert(tile_info.mi_row_start < tile_info.mi_row_end);
  assert(tile_info.mi_col_start < tile_info.mi_col_end);
  AV2PixelRect indep_tile_rect;
  indep_tile_rect = av2_get_tile_rect(&tile_info, rsc->cm, is_uv);

  for (int mi_row = tile_info.mi_row_start; mi_row < tile_info.mi_row_end;
       mi_row += rsc->cm->mib_size) {
    for (int mi_col = tile_info.mi_col_start; mi_col < tile_info.mi_col_end;
         mi_col += rsc->cm->mib_size) {
      int rrow0, rrow1, rcol0, rcol1;
      if (av2_loop_restoration_corners_in_sb(rsc->cm, rsc->plane, mi_row,
                                             mi_col, rsc->cm->sb_size, &rcol0,
                                             &rcol1, &rrow0, &rrow1)) {
        if (set_skip && rsc->cm->bru.enabled) {
          bru_set_sru_skip(rsc, rrow0, rrow1, rcol0, rcol1);
        }
        // RU domain rectangle for the coded SB
        AV2PixelRect ru_sb_rect = av2_get_rutile_rect(
            rsc->cm, is_uv, rrow0, rrow1, rcol0, rcol1, ru_size, ru_size);
        const int unit_idx0 = rrow0 * rsi->horz_units_per_frame + rcol0;
        av2_foreach_rest_unit_in_sb(&indep_tile_rect, &ru_sb_rect, unit_idx0,
                                    rcol1 - rcol0, rrow1 - rrow0,
                                    rsi->horz_units_per_frame, ru_size, ss_y,
                                    rsc->plane, fun, rsc, NULL, processed);
      }
    }
  }
}

// Calls visitor function fun() for one specific RU in frame
// Note that RU-tiles are different from coded tiles since the RU sizes can be
// different from Sb sizes and also because there could be super-resolution.
// A RU-tile is a rectangle in the upsampled domain that includes all RUs
// that are signaled for the SBs in a given tile in the coded domain.
// This function processes the vistor function fun() for all RUs within
// the Ru-tile in the order in which they are signaled in the bit-stream.
static void process_one_rutile(RestSearchCtxt *rsc, int tile_row, int tile_col,
                               int *processed, rest_unit_visitor_t fun) {
  reset_rsc(rsc);
  rsc_on_tile(rsc, *processed, tile_row, tile_col);
  visit_rutile(rsc, tile_row, tile_col, processed, fun, 1);
}

// Calls visitor function fun() for all RUs in frame in RUtile-by-RUtile order
static void process_by_rutile(RestSearchCtxt *rsc, rest_unit_visitor_t fun) {
  int processed = 0;
  for (int tile_row = 0; tile_row < rsc->cm->tiles.rows; tile_row++) {
    for (int tile_col = 0; tile_col < rsc->cm->tiles.cols; tile_col++) {
      process_one_rutile(rsc, tile_row, tile_col, &processed, fun);
    }
  }
}

// Private state of one worker in the per-tile RD search. Holds the buffers
// that the RD visitors write while they search one RU-tile.
typedef struct RdTileWorker {
  RestSearchCtxt rsc;
  Vector unit_stack;
  Vector unit_indices;
  double *wienerns_tmpbuf;
  uint16_t *stripe_buf;  // Owned by LrSearchBufs.worker_stripe_bufs.
} RdTileWorker;

// Result of the RD search on one RU-tile.
typedef struct RdTileResult {
  int ru_start;  // Sequential index of the first RU of the RU-tile.
  int64_t bits;
  int64_t sse;
  int num_wiener_nonsep;
} RdTileResult;

// Distance between the stripe buffers of two workers. Rounded up to 32 bytes so
// that, with the 32-byte aligned allocation, every buffer is 32-byte aligned.
#define LR_STRIPE_BUF_STRIDE ALIGN_POWER_OF_TWO(MAX_LRU_STRIPE_BUF_SIZE, 4)

// Scratch buffers of the LR search threads, kept in cpi from frame to frame.
typedef struct LrSearchBufs {
  WienernsStatsScratch *stats_scratch;
  int num_stats_scratch;
  uint16_t *worker_stripe_bufs;  // LR_STRIPE_BUF_STRIDE apart.
  int num_worker_stripe_bufs;
  RdTileWorker *tile_workers;
  int num_tile_workers;
  RdTileResult *tile_results;
  int num_tile_results;
  // Set when the last get_lr_search_bufs() call made all its buffers.
  int complete;
} LrSearchBufs;

typedef struct {
  const RestSearchCtxt *rsc;
  rest_unit_visitor_t fun;
  int num_tiles;
  int next_tile;
  // Worker that searched the last RU-tile.
  RdTileWorker *last_tile_worker;
#if CONFIG_MULTITHREAD
  pthread_mutex_t mutex;
#endif
} RdTileJobs;

static void count_ru_visitor(const RestorationTileLimits *limits,
                             const AV2PixelRect *tile_rect, int rest_unit_idx,
                             int rest_unit_idx_seq, void *priv,
                             RestorationLineBuffers *rlbs) {
  (void)limits;
  (void)tile_rect;
  (void)rest_unit_idx;
  (void)rest_unit_idx_seq;
  (void)priv;
  (void)rlbs;
}

// Searches whole RU-tiles until none are left, each from a copy of the main
// context. This matches the serial search as long as rsc_on_tile() and
// reset_rsc() reset all the per-tile state.
static int rd_tile_worker(void *arg1, void *arg2) {
  RdTileJobs *jobs = (RdTileJobs *)arg1;
  RdTileWorker *tw = (RdTileWorker *)arg2;
  const RestSearchCtxt *rsc = jobs->rsc;
  RestSearchCtxt *trsc = &tw->rsc;
  const int tile_cols = rsc->cm->tiles.cols;
  while (1) {
#if CONFIG_MULTITHREAD
    pthread_mutex_lock(&jobs->mutex);
#endif
    const int tile = jobs->next_tile++;
#if CONFIG_MULTITHREAD
    pthread_mutex_unlock(&jobs->mutex);
#endif
    if (tile >= jobs->num_tiles) break;

    *trsc = *rsc;
    trsc->unit_stack = &tw->unit_stack;
    trsc->unit_indices = &tw->unit_indices;
    trsc->wienerns_tmpbuf = tw->wienerns_tmpbuf;
    trsc->stripe_buf = tw->stripe_buf;
    trsc->num_wiener_nonsep = 0;

    RdTileResult *res = &rsc->tile_results[tile];
    int processed = res->ru_start;
    process_one_rutile(trsc, tile / tile_cols, tile % tile_cols, &processed,
                       jobs->fun);
    res->bits = trsc->bits;
    res->sse = trsc->sse;
    res->num_wiener_nonsep = trsc->num_wiener_nonsep;
    // The last tile is taken last, so this worker searches no other tile.
    if (tile == jobs->num_tiles - 1) jobs->last_tile_worker = tw;
  }
  return 1;
}

// Runs the RD search of all RU-tiles on several threads, with the same result
// as the serial loop in process_rd_by_rutile().
static void process_rd_by_rutile_mt(RestSearchCtxt *rsc,
                                    rest_unit_visitor_t fun,
                                    int64_t *total_bits, int64_t *total_sse) {
  const int tile_cols = rsc->cm->tiles.cols;
  RdTileJobs jobs;
  jobs.rsc = rsc;
  jobs.fun = fun;
  jobs.num_tiles = rsc->cm->tiles.rows * tile_cols;
  jobs.next_tile = 0;
  jobs.last_tile_worker = NULL;

  // The RU index the serial loop would pass to the first RU of each RU-tile.
  int processed = 0;
  for (int tile = 0; tile < jobs.num_tiles; ++tile) {
    rsc->tile_results[tile].ru_start = processed;
    visit_rutile(rsc, tile / tile_cols, tile % tile_cols, &processed,
                 count_ru_visitor, 0);
  }

  const int num_workers = AVMMIN(rsc->num_tile_workers, jobs.num_tiles);
#if CONFIG_MULTITHREAD
  pthread_mutex_init(&jobs.mutex, NULL);
#endif
  lr_run_workers(rsc, num_workers, rd_tile_worker, &jobs, rsc->tile_workers,
                 sizeof(*rsc->tile_workers));
#if CONFIG_MULTITHREAD
  pthread_mutex_destroy(&jobs.mutex);
#endif

  int num_wiener_nonsep = rsc->num_wiener_nonsep;
  for (int tile = 0; tile < jobs.num_tiles; ++tile) {
    const RdTileResult *res = &rsc->tile_results[tile];
    *total_bits += res->bits;
    *total_sse += res->sse;
    num_wiener_nonsep += res->num_wiener_nonsep;
  }

  // Take over the state of the last RU-tile, but keep this context's buffers.
  RdTileWorker *tw = jobs.last_tile_worker;
  assert(tw != NULL);
  avm_vector_swap(rsc->unit_stack, &tw->unit_stack);
  avm_vector_swap(rsc->unit_indices, &tw->unit_indices);
  Vector *unit_stack = rsc->unit_stack;
  Vector *unit_indices = rsc->unit_indices;
  double *wienerns_tmpbuf = rsc->wienerns_tmpbuf;
  uint16_t *stripe_buf = rsc->stripe_buf;
  *rsc = tw->rsc;
  rsc->unit_stack = unit_stack;
  rsc->unit_indices = unit_indices;
  rsc->wienerns_tmpbuf = wienerns_tmpbuf;
  rsc->stripe_buf = stripe_buf;
  rsc->num_wiener_nonsep = num_wiener_nonsep;
}

// Calls visitor function fun() for all RUs in frame in RUtile-by-RUtile order,
// aggregates the bits and sse returned in rsc for each RUtile, and returns
// the overall RD cost for the frame over all RUs in all RUtiles.
static double process_rd_by_rutile(RestSearchCtxt *rsc,
                                   rest_unit_visitor_t fun) {
  int64_t total_bits = 0;
  int64_t total_sse = 0;
  // This case rewrites the shared frame filter dictionary, so it stays serial.
  const int writes_dictionary = fun == search_switchable_visitor &&
                                rsc->frame_filters_on &&
                                !rsc->adjust_switchable_for_frame_filters;
  if (rsc->num_tile_workers > 1 && !writes_dictionary) {
    process_rd_by_rutile_mt(rsc, fun, &total_bits, &total_sse);
  } else {
    int processed = 0;
    for (int tile_row = 0; tile_row < rsc->cm->tiles.rows; tile_row++) {
      for (int tile_col = 0; tile_col < rsc->cm->tiles.cols; tile_col++) {
        process_one_rutile(rsc, tile_row, tile_col, &processed, fun);
        total_bits += rsc->bits;
        total_sse += rsc->sse;
      }
    }
  }
  return RDCOST_DBL_WITH_NATIVE_BD_DIST(rsc->x->rdmult, total_bits >> 4,
                                        total_sse,
                                        rsc->cm->seq_params.bit_depth);
}

static void gather_stats_rest_type(RestSearchCtxt *rsc, RestorationType rtype) {
  static const rest_unit_visitor_t funs[RESTORE_TYPES] = {
    NULL, NULL, gather_stats_wienerns, NULL
  };
  if (rtype == RESTORE_WIENER_NONSEP) {
    const RestorationInfo *rsi = &rsc->cm->rst_info[rsc->plane];
    avm_vector_clear(rsc->wienerns_stats);
    avm_vector_reserve(rsc->wienerns_stats,
                       rsi->horz_units_per_frame * rsi->vert_units_per_frame);
  }

  if (funs[rtype]) process_by_rutile(rsc, funs[rtype]);
  if (rtype == RESTORE_WIENER_NONSEP) compute_wienerns_stats_mt(rsc);
}

static double search_rest_type(RestSearchCtxt *rsc, RestorationType rtype) {
  static const rest_unit_visitor_t funs[RESTORE_TYPES] = {
    search_norestore_visitor, search_pc_wiener_visitor, search_wienerns_visitor,
    search_switchable_visitor
  };

  if (funs[rtype])
    return process_rd_by_rutile(rsc, funs[rtype]);
  else
    return DBL_MAX;
}

static void copy_unit_info_visitor(const RestorationTileLimits *limits,
                                   const AV2PixelRect *tile_rect,
                                   int rest_unit_idx, int rest_unit_idx_seq,
                                   void *priv, RestorationLineBuffers *rlbs) {
  (void)limits;
  (void)tile_rect;
  (void)rest_unit_idx_seq;
  (void)rlbs;

  RestSearchCtxt *rsc = (RestSearchCtxt *)priv;
  const RestUnitSearchInfo *rusi = &rsc->rusi[rest_unit_idx];
  const RestorationInfo *rsi = &rsc->cm->rst_info[rsc->plane];
  assert(rest_unit_idx < rsi->vert_units_per_frame * rsi->horz_units_per_frame);
  copy_unit_info(rsi->frame_restoration_type, rusi,
                 &rsi->unit_info[rest_unit_idx], rsc);
  assert(rsi->temporal_pred_flag == rsc->temporal_pred_flag);
}

static void finalize_frame_and_unit_info(RestorationType frame_rtype,
                                         RestorationInfo *rsi,
                                         RestSearchCtxt *rsc) {
  rsi->frame_restoration_type = frame_rtype;
  rsi->frame_filters_on = rsc->frame_filters_on;
  rsi->frame_filters_initialized = 0;
  rsi->num_filter_classes = rsc->num_filter_classes;
  rsi->frame_filters = rsc->frame_filters;
  rsi->temporal_pred_flag = rsc->temporal_pred_flag;
  rsi->rst_ref_pic_idx = rsc->rst_ref_pic_idx;
  if (frame_rtype != RESTORE_NONE) {
    process_by_rutile(rsc, copy_unit_info_visitor);
  }
}

const uint8_t *get_class_converter(const RestSearchCtxt *rsc,
                                   int num_stats_classes,
                                   int num_target_classes) {
  int qindex_offset = 0;
  if (rsc->plane != AVM_PLANE_Y)
    qindex_offset =
        (rsc->plane == AVM_PLANE_U ? rsc->cm->quant_params.u_ac_delta_q
                                   : rsc->cm->quant_params.v_ac_delta_q) +
        rsc->cm->seq_params.base_uv_ac_delta_q;
  else
    qindex_offset = 0;
  const int set_index =
      get_filter_set_index(rsc->cm->quant_params.base_qindex, qindex_offset);
  return get_converter(set_index, num_stats_classes, num_target_classes);
}

// Reduces the class granularity of the stats to target_classes. Stats are
// initially calculated for WIENERNS_MAX_CLASSES. Frame-level filters are then
// derived for num_classes <= WIENERNS_MAX_CLASSES. Once stats are used at a
// particular num_classes they are used to calculate the stats for the next
// target_classes < num_classes (without recalculating stats from data). This is
// possible since the classification design resuls in class labels over a tree
// having WIENERNS_MAX_CLASSES leaves reduced to the single-class root.
static void collapse_stats_to_target_classes(int target_classes, int num_feat,
                                             const uint8_t *class_converter,
                                             RstUnitStats *unit_stats) {
  const int num_classes = unit_stats->num_stats_classes;
  assert(num_classes >= target_classes);
  if (num_classes == target_classes) return;

  const int stride_A = WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX;
  const int stride_b = WIENERNS_TAPS_MAX;
  const int dim_A = num_feat * num_feat;
  double A[WIENERNS_R_SIZE];
  double b[WIENERNS_B_SIZE];
  int num_pixels[WIENERNS_MAX_CLASSES];
  av2_zero_array(A, target_classes * dim_A);
  av2_zero_array(b, target_classes * num_feat);
  av2_zero_array(num_pixels, target_classes);
  for (int c_id = 0; c_id < num_classes; ++c_id) {
    const int tc_id = class_converter[c_id];
    assert(tc_id < target_classes);
    for (int i = 0; i < dim_A; ++i) {
      A[tc_id * dim_A + i] += unit_stats->A[c_id * stride_A + i];
    }
    for (int i = 0; i < num_feat; ++i) {
      b[tc_id * num_feat + i] += unit_stats->b[c_id * stride_b + i];
    }
    num_pixels[tc_id] += unit_stats->num_pixels_in_class[c_id];
  }

  for (int c_id = 0; c_id < target_classes; ++c_id) {
    memcpy(&unit_stats->A[c_id * stride_A], &A[c_id * dim_A],
           dim_A * sizeof(*A));
    memcpy(&unit_stats->b[c_id * stride_b], &b[c_id * num_feat],
           num_feat * sizeof(*b));
    unit_stats->num_pixels_in_class[c_id] = num_pixels[c_id];
  }
  for (int c_id = target_classes; c_id < num_classes; ++c_id) {
    av2_zero_array(&unit_stats->A[c_id * stride_A], dim_A);
    av2_zero_array(&unit_stats->b[c_id * stride_b], num_feat);
    unit_stats->num_pixels_in_class[c_id] = 0;
  }
  unit_stats->num_stats_classes = target_classes;
}

// Initial set of stats are determined using num_stats_classes classes. This
// routine collapses the initial set of stats to num_target_classes for
// downstream use.
static void collapse_all_stats(RestSearchCtxt *rsc, int num_stats_classes,
                               int num_target_classes) {
  const uint8_t *class_converter =
      get_class_converter(rsc, num_stats_classes, num_target_classes);
  const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
      rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);
  const int num_feat = nsfilter_params->ncoeffs;
  VECTOR_FOR_EACH(rsc->wienerns_stats, unit_stats) {
    RstUnitStats *unit_stats_ptr = (RstUnitStats *)unit_stats.pointer;
    assert(unit_stats_ptr->num_stats_classes == num_stats_classes);
    collapse_stats_to_target_classes(num_target_classes, num_feat,
                                     class_converter, unit_stats_ptr);
  }
}

// Returns the number of classes that are not active on a given picture. While
// all class labels tend to be active at high rates at lower rates some class
// labels are no longer active as the picture loses detail. Useful in debugging.
static int count_classes_with_no_pixels(const RestSearchCtxt *rsc) {
  int pixel_count[WIENERNS_MAX_CLASSES] = { 0 };
  int num_classes = -1;
  VECTOR_FOR_EACH(rsc->wienerns_stats, unit_stats) {
    RstUnitStats *unit_stats_ptr = (RstUnitStats *)unit_stats.pointer;
    num_classes =
        num_classes == -1 ? unit_stats_ptr->num_stats_classes : num_classes;
    assert(unit_stats_ptr->num_stats_classes == num_classes);
    for (int c_id = 0; c_id < unit_stats_ptr->num_stats_classes; ++c_id) {
      pixel_count[c_id] += unit_stats_ptr->num_pixels_in_class[c_id];
    }
  }
  int unoccupied = num_classes;
  for (int c_id = 0; c_id < num_classes; ++c_id)
    if (pixel_count[c_id]) --unoccupied;
  return unoccupied;
}

// Calculates the weighted sum of all frame-level statistics. Useful in deriving
// frame-level Wiener filters.
static void weighted_sum_all_stats(const RestSearchCtxt *rsc,
                                   RstUnitStats *sum_stats, int num_feat) {
  // Get a sample to fill the basic fields of sum_stats;
  const RstUnitStats *sample_stat =
      avm_vector_begin(rsc->wienerns_stats).pointer;
  sum_stats->ru_idx = sample_stat->ru_idx;
  sum_stats->plane = sample_stat->plane;
  sum_stats->num_stats_classes = sample_stat->num_stats_classes;
  sum_stats->ru_idx_in_tile = 0;
  sum_stats->limits = sample_stat->limits;
  sum_stats->real_sse = 0;
  sum_stats->weight = 0;

  const int stride_A = WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX;
  const int stride_b = WIENERNS_TAPS_MAX;
  for (int c_id = 0; c_id < sum_stats->num_stats_classes; ++c_id) {
    av2_zero_array(sum_stats->A + c_id * stride_A, num_feat * num_feat);
    av2_zero_array(sum_stats->b + c_id * stride_b, num_feat);
  }
  av2_zero_array(sum_stats->num_pixels_in_class, WIENERNS_MAX_CLASSES);
  VECTOR_FOR_EACH(rsc->wienerns_stats, unit_stats) {
    const RstUnitStats *unit_stat = (const RstUnitStats *)unit_stats.pointer;
    const double weight = unit_stat->weight;

    // Begin: not really needed.
    sum_stats->real_sse += (int64_t)(weight * unit_stat->real_sse);
    sum_stats->weight += weight;
    // End: not really needed.

    for (int c_id = 0; c_id < sum_stats->num_stats_classes; ++c_id) {
      for (int i = 0; i < num_feat * num_feat; ++i) {
        sum_stats->A[c_id * stride_A + i] +=
            weight * unit_stat->A[c_id * stride_A + i];
      }
      for (int i = 0; i < num_feat; ++i) {
        sum_stats->b[c_id * stride_b + i] +=
            weight * unit_stat->b[c_id * stride_b + i];
      }
      sum_stats->num_pixels_in_class[c_id] +=
          (int)(weight * unit_stat->num_pixels_in_class[c_id]);
    }
  }
}

static int count_match_index_bits_for_class(int plane, int num_classes,
                                            int num_ref_frames,
                                            const int *match_indices, int c_id,
                                            int nopcw) {
  assert(NUM_MATCH_GROUPS == 3);
  int group_counts[NUM_MATCH_GROUPS];
  set_group_counts(plane, num_classes, num_ref_frames, group_counts, nopcw);
  int bits = 0;
  int only;
  const int pred_group =
      predict_group(c_id, match_indices, group_counts, &only);
  const int group = index_to_group(match_indices[c_id], group_counts);
  if (!only) ++bits;
  if (group != pred_group) {
    const int other_group = 3 - (group + pred_group);
    if (group_counts[other_group]) ++bits;
  }
  const int ref =
      predict_within_group(group, c_id, match_indices, group_counts);
  const int base = get_group_base(group, group_counts);
  const int n = group == 0 ? c_id + 1 : group_counts[group];
  if (n > 1) {
    bits += avm_wb_count_primitive_refsubexpfin(n, 4, ref - base,
                                                match_indices[c_id] - base);
  }
  return bits;
}

static int64_t count_frame_filter_hdr_bits_exact(
    int plane, const WienerNonsepInfo *filter, const WienerNonsepInfoBank *bank,
    const WienernsFilterParameters *nsfilter_params, int wiener_class_id,
    int nopcw, int include_match_idx) {
  int c_id_begin = 0;
  int c_id_end = filter->num_classes;
  if (wiener_class_id != ALL_WIENERNS_CLASSES) {
    c_id_begin = wiener_class_id;
    c_id_end = wiener_class_id + 1;
  }
  const int (*wienerns_coeffs)[WIENERNS_COEFCFG_LEN] = nsfilter_params->coeffs;
  const int end_feat = nsfilter_params->ncoeffs;
  int ncoeffs1 = 0, ncoeffs2 = 0;
  config2ncoeffs(&nsfilter_params->nsfilter_config, &ncoeffs1, &ncoeffs2);
  int total_raw_bits = 0;
  for (int c_id = c_id_begin; c_id < c_id_end; ++c_id) {
    if (include_match_idx) {
      total_raw_bits += count_match_index_bits_for_class(
          plane, filter->num_classes, filter->num_ref_filters,
          filter->match_indices, c_id, nopcw);
    }
    const WienerNonsepInfo *ref_info =
        av2_constref_from_wienerns_bank(bank, 0, c_id);
    const int exact_match = check_wienerns_eq(filter, ref_info, end_feat, c_id);
    total_raw_bits += 1;  // exact_match bit
    if (exact_match) continue;
    const int16_t *taps = const_nsfilter_taps(filter, c_id);
    const int16_t *ref_taps = const_nsfilter_taps(ref_info, c_id);
    int s;
    for (s = 0; s < nsfilter_params->nsubsets - 1; ++s) {
      int i;
      for (i = 0; i < end_feat; ++i) {
        if (nsfilter_params->subset_config[s][i] == 0 && taps[i] != 0) break;
      }
      if (i == end_feat) break;
    }
    assert(s < nsfilter_params->nsubsets);
    total_raw_bits += AVMMIN(s + 1, nsfilter_params->nsubsets - 1);
    int sym = 1;
    if (!skip_sym_bit(nsfilter_params, s)) {
      for (int i = 0; i < end_feat; ++i) {
        if (!nsfilter_params->subset_config[s][i]) continue;
        const int is_asym_coeff =
            (i < nsfilter_params->nsfilter_config.asymmetric ||
             (i >= ncoeffs1 &&
              i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
        if (!is_asym_coeff) continue;
        if (taps[i + 1] != taps[i]) {
          sym = 0;
          break;
        }
        ++i;
      }
      total_raw_bits += 1;  // sym bit
    }
    for (int i = 0; i < end_feat; ++i) {
      if (!nsfilter_params->subset_config[s][i]) continue;
      const int is_asym_coeff =
          (i < nsfilter_params->nsfilter_config.asymmetric ||
           (i >= ncoeffs1 &&
            i - ncoeffs1 < nsfilter_params->nsfilter_config.asymmetric2));
      const int b = wienerns_coeffs[i][WIENERNS_BIT_ID];
      const int minv = wienerns_coeffs[i][WIENERNS_MIN_ID];
      total_raw_bits += avm_wb_count_primitive_refsubexpfin(
          1 << b, b - 3, ref_taps[i] - minv, taps[i] - minv);
      if (sym && is_asym_coeff) ++i;
    }
  }
  return (int64_t)total_raw_bits * (1 << AV2_PROB_COST_SHIFT);
}

int count_match_indices_bits(int plane, int num_classes, int num_ref_frames,
                             const int *match_indices, int nopcw) {
  assert(NUM_MATCH_GROUPS == 3);
  int group_counts[NUM_MATCH_GROUPS];
  set_group_counts(plane, num_classes, num_ref_frames, group_counts, nopcw);
  int total_bits = 0;
  for (int c_id = 0; c_id < num_classes; ++c_id) {
    int only;
    const int pred_group =
        predict_group(c_id, match_indices, group_counts, &only);
    const int group = index_to_group(match_indices[c_id], group_counts);
    if (!only) ++total_bits;
    if (group != pred_group) {
      const int other_group = 3 - (group + pred_group);
      if (group_counts[other_group]) ++total_bits;
    }
    const int ref =
        predict_within_group(group, c_id, match_indices, group_counts);
    const int base = get_group_base(group, group_counts);
    const int n = group == 0 ? c_id + 1 : group_counts[group];
    if (n > 1) {
      total_bits += avm_wb_count_primitive_refsubexpfin(
          n, 4, ref - base, match_indices[c_id] - base);
    }
  }
  return total_bits;
}

static double calculate_frame_filters_cost(const RestSearchCtxt *rsc,
                                           const WienerNonsepInfoBank *bank,
                                           WienerNonsepInfo *filter,
                                           int64_t *filter_bits) {
  const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
      rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);
  assert(filter->num_ref_filters == *rsc->cm->num_ref_filters);
  const int nopcw =
      disable_pcwiener_filters_in_framefilters(&rsc->cm->seq_params);
  int64_t bits;
  if (rsc->lpf_sf->wienerns_switchable_opt) {
    bits = count_frame_filter_hdr_bits_exact(rsc->plane, filter, bank,
                                             nsfilter_params,
                                             ALL_WIENERNS_CLASSES, nopcw, 1);
  } else {
    bits = count_wienerns_bits_set(rsc->plane, &rsc->x->mode_costs, filter,
                                   bank, nsfilter_params, ALL_WIENERNS_CLASSES);
    bits += count_match_indices_bits(rsc->plane, filter->num_classes,
                                     filter->num_ref_filters,
                                     filter->match_indices, nopcw) *
            (1 << AV2_PROB_COST_SHIFT);
  }

  *filter_bits = bits;
  double cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(rsc->x->rdmult, bits >> 4, 0,
                                               rsc->cm->seq_params.bit_depth);
  return cost;
}

static int cost_compar(const void *left, const void *right) {
  return *((double *)left) <= *((double *)right) ? -1 : 1;
}

typedef struct RdResults {
  int utilization;
  int64_t total_distortion;
  int64_t total_bits;
  int64_t total_stat_distortion;
  int64_t total_sse;
  double total_cost;
} RdResults;

// Distortion is given by, d = sse - 2 * b^T f + f^T A f. For an optimized
// filter the distortion improvement del_d = - 2 * b^T f + f^T A f, should be
// negative. This routine calculates del_d giving the caller the opportunity to
// (i) calculate d, (ii) detect a suboptimal filter and set it to zero.
// (Suboptimal filters can result during discretization of filter-taps.)
// Returned result is scaled up by tap_qstep * tap_qstep.
static double calculate_distortion_improvement(const double *A, int stride,
                                               const double *b, int num_feat,
                                               const int16_t *filter_taps,
                                               int tap_qstep) {
  double del_d = 0;
  for (int i = 0; i < num_feat; ++i) {
    // f^T A f.
    double tmp_sum = 0;
    for (int j = 0; j < num_feat; ++j) {
      tmp_sum += A[i * stride + j] * filter_taps[j];
    }
    // f^T A f - 2 * b^T f.
    del_d += (tmp_sum - 2 * b[i] * tap_qstep) * filter_taps[i];
  }
  return del_d;
}

// Distortion is given by, d = sse - 2 * b^T f + f^T A f. Returned result is
// scaled up by tap_qstep * tap_qstep.
static double get_scaled_filter_distortion(const RstUnitStats *stats,
                                           WienerNonsepInfo *filter,
                                           int num_feat, int tap_qstep) {
  assert(filter->num_classes == stats->num_stats_classes);
  const int stride_A = WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX;
  const int stride_b = WIENERNS_TAPS_MAX;

  double distortion = (double)(stats->real_sse * tap_qstep * tap_qstep);
  for (int c_id = 0; c_id < stats->num_stats_classes; ++c_id) {
    const int16_t *filter_taps = const_nsfilter_taps(filter, c_id);

    // - 2 * b^T f + f^T A f
    double del_d_for_class = calculate_distortion_improvement(
        stats->A + c_id * stride_A, num_feat, stats->b + c_id * stride_b,
        num_feat, filter_taps, tap_qstep);

    distortion += del_d_for_class;
  }
  return distortion;
}

// Solves frame-filters with the help of sum_stats using least-squares and basic
// integerization. Solution is returned in WienerNonsepInfo *filter. If no
// solution is found for a particular class, correspondinf filter is set to
// zeros.
static void solve_filters_from_stats_wienerns(const RestSearchCtxt *rsc,
                                              const RstUnitStats *sum_stats,
                                              WienerNonsepInfo *filter) {
  const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
      rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);
  const int num_feat = nsfilter_params->ncoeffs;
  const int stride_A = WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX;
  const int stride_b = WIENERNS_TAPS_MAX;
  const int num_target_classes = filter->num_classes;
  int linsolve_successful = 0;
  for (int c_id = 0; c_id < num_target_classes; ++c_id) {
    linsolve_successful = compute_wienerns_filter_select_master_basic(
        rsc, filter, c_id, num_feat, nsfilter_params->nsubsets - 1,
        sum_stats->A + c_id * stride_A, num_feat,
        sum_stats->b + c_id * stride_b, rsc->wienerns_tmpbuf, nsfilter_params,
        0);
    if (!linsolve_successful) {
      memset(nsfilter_taps(filter, c_id), 0,
             num_feat * sizeof(*filter->allfiltertaps));
    }
  }
}

typedef struct {
  const RestSearchCtxt *rsc;
  const RestorationUnitInfo *rui;
  const RstUnitStats *stats;
  int num_units;
  int next_unit;
#if CONFIG_MULTITHREAD
  pthread_mutex_t mutex;
#endif
} UnitErrorJobs;

// Filters RUs with jobs->rui until none are left, and writes each error to its
// own slot of rsc->unit_errors.
static int unit_error_worker(void *arg1, void *arg2) {
  UnitErrorJobs *jobs = (UnitErrorJobs *)arg1;
  uint16_t *stripe_buf = (uint16_t *)arg2;
  const RestSearchCtxt *rsc = jobs->rsc;
  RestorationUnitInfo rui = *jobs->rui;
  while (1) {
#if CONFIG_MULTITHREAD
    pthread_mutex_lock(&jobs->mutex);
#endif
    const int unit = jobs->next_unit++;
#if CONFIG_MULTITHREAD
    pthread_mutex_unlock(&jobs->mutex);
#endif
    if (unit >= jobs->num_units) break;
    const RstUnitStats *unit_stats = &jobs->stats[unit];
    if (rsc->rusi[unit_stats->ru_idx].bru_unit_skipped) continue;
    set_rui_mbmi_index(rsc, &unit_stats->limits, &rui);
    // Uses the last tile's rect for every RU, as the serial search did.
    rsc->unit_errors[unit] = try_restoration_unit_with_buf(
        rsc, &unit_stats->limits, &rsc->tile_rect, &rui, stripe_buf);
  }
  return 1;
}

// Fills rsc->unit_errors with the error of each RU filtered with rui, on
// several threads.
static void compute_unit_errors_mt(const RestSearchCtxt *rsc,
                                   const RestorationUnitInfo *rui) {
  UnitErrorJobs jobs;
  jobs.rsc = rsc;
  jobs.rui = rui;
  jobs.stats = (const RstUnitStats *)rsc->wienerns_stats->data;
  jobs.num_units = (int)rsc->wienerns_stats->size;
  jobs.next_unit = 0;

  // The worker always locks the mutex, so it is set up even for one worker.
#if CONFIG_MULTITHREAD
  pthread_mutex_init(&jobs.mutex, NULL);
#endif
  const int num_workers =
      rsc->worker_stripe_bufs ? AVMMIN(rsc->num_workers, jobs.num_units) : 1;
  if (num_workers > 1) {
    lr_run_workers(rsc, num_workers, unit_error_worker, &jobs,
                   rsc->worker_stripe_bufs,
                   LR_STRIPE_BUF_STRIDE * sizeof(*rsc->worker_stripe_bufs));
  } else {
    RestorationUnitInfo local_rui = *rui;
    for (int unit = 0; unit < jobs.num_units; ++unit) {
      const RstUnitStats *unit_stats = &jobs.stats[unit];
      if (rsc->rusi[unit_stats->ru_idx].bru_unit_skipped) continue;
      set_rui_mbmi_index(rsc, &unit_stats->limits, &local_rui);
      // Uses the last tile's rect for every RU, as the serial search did.
      rsc->unit_errors[unit] = try_restoration_unit_with_buf(
          rsc, &unit_stats->limits, &rsc->tile_rect, &local_rui,
          rsc->stripe_buf);
    }
  }
#if CONFIG_MULTITHREAD
  pthread_mutex_destroy(&jobs.mutex);
#endif
}

// Calculates the cost of using frame-level filters on a picture by
//   (i) determining per RU on-off mode based on R-D,
//  (ii) calculating resulting per RU cost.
// Results are returned in the RdResults struct. RUs with on-mode are assigned
// the weight RU_ON_WEIGHT, off-mode RU_OFF_WEIGHT. Useful in optimizing
// frame-level filters in conjunction with on-off mode-decisions.
static RdResults update_cost_and_weights_wienerns(
    RestSearchCtxt *rsc, RestorationUnitInfo *rui, double *work_cost_array,
    int fill_stat_distortion, int use_stat_distortion, int switchable_mode) {
  const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
      rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);
  const int num_feat = nsfilter_params->ncoeffs;
  const int tap_shift = nsfilter_params->nsfilter_config.prec_bits;
  const int tap_qstep = 1 << tap_shift;
  const int use_rate = 1;

  const int64_t bits_none =
      use_rate
          ? (switchable_mode ? get_switchable_restore_cost(
                                   rsc->cm, rsc->x, rsc->plane, RESTORE_NONE)
                             : rsc->x->mode_costs.wienerns_restore_cost[0])
          : 0;
  const int64_t bits_wienerns =
      use_rate ? (switchable_mode
                      ? get_switchable_restore_cost(rsc->cm, rsc->x, rsc->plane,
                                                    RESTORE_WIENER_NONSEP)
                      : rsc->x->mode_costs.wienerns_restore_cost[1])
               : 0;
  const int64_t bits_pc_wiener =
      (use_rate && switchable_mode)
          ? get_switchable_restore_cost(rsc->cm, rsc->x, rsc->plane,
                                        RESTORE_PC_WIENER)
          : 0;
  const int allow_pcw = switchable_mode && rsc->plane == AVM_PLANE_Y &&
                        !(rsc->cm->features.lr_tools_disable_mask[AVM_PLANE_Y] &
                          (1 << RESTORE_PC_WIENER));

  RdResults results = { 0 };
  // The statistics-based distortion does not filter the units.
  if (!use_stat_distortion) compute_unit_errors_mt(rsc, rui);
  int stat_slot = -1;
  VECTOR_FOR_EACH(rsc->wienerns_stats, unit_stats) {
    stat_slot++;
    RstUnitStats *unit_stats_ptr = (RstUnitStats *)(unit_stats.pointer);
    const RestUnitSearchInfo *rusi = &rsc->rusi[unit_stats_ptr->ru_idx];
    int64_t distortion = INT64_MAX;
    int64_t distortion_none = 0;
    if (!rusi->bru_unit_skipped) {
      if (use_stat_distortion) {
        // Predict the filtered SSE from the statistics instead of filtering.
        const double scaled_distortion = get_scaled_filter_distortion(
            unit_stats_ptr, &rui->wienerns_info, num_feat, tap_qstep);
        distortion = AVMMAX(
            0, ROUND_POWER_OF_TWO((int64_t)scaled_distortion, 2 * tap_shift));
      } else {
        distortion = rsc->unit_errors[stat_slot];
      }
      distortion_none = unit_stats_ptr->real_sse;
    }

    const double cost_wienerns = RDCOST_DBL_WITH_NATIVE_BD_DIST(
        rsc->x->rdmult, bits_wienerns >> 4, distortion,
        rsc->cm->seq_params.bit_depth);
    double cost_other = RDCOST_DBL_WITH_NATIVE_BD_DIST(
        rsc->x->rdmult, bits_none >> 4, distortion_none,
        rsc->cm->seq_params.bit_depth);
    int64_t dist_other = distortion_none;
    int64_t bits_other = bits_none;

    if (allow_pcw && !rusi->bru_unit_skipped &&
        rusi->sse[RESTORE_PC_WIENER] != INT64_MAX) {
      const double cost_pcw = RDCOST_DBL_WITH_NATIVE_BD_DIST(
          rsc->x->rdmult, bits_pc_wiener >> 4, rusi->sse[RESTORE_PC_WIENER],
          rsc->cm->seq_params.bit_depth);
      if (cost_pcw < cost_other) {
        cost_other = cost_pcw;
        dist_other = rusi->sse[RESTORE_PC_WIENER];
        bits_other = bits_pc_wiener;
      }
    }

    const double cost_diff = cost_wienerns - cost_other;
    work_cost_array[stat_slot] = cost_diff;
    const int condn = !rusi->bru_unit_skipped && (cost_wienerns < cost_other);

    if (condn) {
      results.total_distortion += distortion;
      results.total_bits += bits_wienerns;
      results.utilization++;
      results.total_cost += cost_wienerns;
      unit_stats_ptr->weight = RU_ON_WEIGHT;

      if (fill_stat_distortion) {
        const double scaled_distortion = get_scaled_filter_distortion(
            unit_stats_ptr, &rui->wienerns_info, num_feat, tap_qstep);
        results.total_stat_distortion +=
            ROUND_POWER_OF_TWO((int64_t)scaled_distortion, 2 * tap_shift);
      }
    } else {
      results.total_distortion += dist_other;
      results.total_bits += bits_other;
      results.total_cost += cost_other;
      unit_stats_ptr->weight = RU_OFF_WEIGHT;

      if (fill_stat_distortion) {
        results.total_stat_distortion += dist_other;
      }
    }
    results.total_sse += distortion_none;
  }
  return results;
}

// Returns the cost of using frame-level filters directly obtained from
// reference frames.
static double obtain_temp_pred_frame_filters_cost(RestSearchCtxt *rsc,
                                                  WienerNonsepInfo *filter,
                                                  int switchable_mode) {
  assert(rsc->temporal_pred_flag);

  const int work_array_dim = (int)rsc->wienerns_stats->size;
  double *work_cost_array =
      (double *)(avm_malloc(work_array_dim * sizeof(*work_cost_array)));
  RestorationUnitInfo rui;
  initialize_rui_for_nonsep_search(rsc, &rui);
  rui.restoration_type = RESTORE_WIENER_NONSEP;

  rui.wienerns_info = *filter;
  RdResults rd_results = update_cost_and_weights_wienerns(
      rsc, &rui, work_cost_array, 0, 0, switchable_mode);

  double cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      rsc->x->rdmult, rd_results.total_bits >> 4, rd_results.total_distortion,
      rsc->cm->seq_params.bit_depth);
  // cost += frame level infor cos, to be added;
  avm_free(work_cost_array);
  return cost;
}

// Optimizes frame-level filters for a given num_target_classes. Optimization
// progresses by weighting the stats of all RUs with RU_ON_WEIGHT and including
// all RUs when solving for the filters. Then fewer and fewer RUs are included
// to solve for filters more specialized on the included RUs. Once the reduction
// process is completed the overall best is determined and the relevant cost
// returned.
static double optimize_frame_filters_for_target_classes(
    RestSearchCtxt *rsc, WienerNonsepInfo *filter, int *best_utilization,
    double *best_cost_array, int use_stat_distortion, int switchable_mode) {
  const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
      rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);
  const int num_feat = nsfilter_params->ncoeffs;
  const int num_target_classes = filter->num_classes;
  WienerNonsepInfoBank bank = { 0 };
  WienerNonsepInfo tmp_filter = { 0 };
  tmp_filter.num_classes = num_target_classes;

  double fraction_rus_to_include[][2] = { { .9, .0 }, { .8, .0 }, { .7, .0 },
                                          { .6, .0 }, { .5, .0 }, { .4, .0 },
                                          { .3, .0 }, { .2, .0 }, { .1, 0 } };
  int num_ru_perc_to_try =
      (int)(sizeof(fraction_rus_to_include) / sizeof(*fraction_rus_to_include));
  int max_iterations = num_ru_perc_to_try + 2;
  if (rsc->lpf_sf->wienerns_fast_frame_filter_opt) {
    num_ru_perc_to_try = 0;
    max_iterations = 1;
  }
  const int solve_iterations = switchable_mode ? 3 : 1;
  double best_cost = DBL_MAX;

  RstUnitStats sum_stats;
  RestorationUnitInfo rui;
  initialize_rui_for_nonsep_search(rsc, &rui);
  rui.restoration_type = RESTORE_WIENER_NONSEP;

  const int work_array_dim = (int)rsc->wienerns_stats->size;
  double *work_cost_array =
      (double *)(avm_malloc(work_array_dim * sizeof(*work_cost_array)));

  // First run is with the initial stats. Then we try to refine
  // num_ru_perc_to_try times. Then a final round to better optimize the best
  // filter.
  int cnt = 0;
  while (cnt < max_iterations) {
    ++cnt;
    RdResults rd_results = { 0 };
    for (int n = 0; n < solve_iterations; ++n) {
      weighted_sum_all_stats(rsc, &sum_stats, num_feat);
      assert(sum_stats.num_stats_classes == num_target_classes);
      solve_filters_from_stats_wienerns(rsc, &sum_stats, &tmp_filter);
      rui.wienerns_info = tmp_filter;
      RdResults iter_rd_results = update_cost_and_weights_wienerns(
          rsc, &rui, work_cost_array, 1, use_stat_distortion, switchable_mode);
      if (iter_rd_results.total_distortion == rd_results.total_distortion &&
          iter_rd_results.total_bits == rd_results.total_bits)
        break;
      rd_results = iter_rd_results;
    }

    double cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(
        rsc->x->rdmult, rd_results.total_bits >> 4, rd_results.total_distortion,
        rsc->cm->seq_params.bit_depth);
    initialize_bank_with_best_frame_filter_match(rsc, &tmp_filter, &bank, 1);
    int64_t filter_bits = 0;
    if (rd_results.utilization > 0 || !switchable_mode) {
      cost +=
          calculate_frame_filters_cost(rsc, &bank, &tmp_filter, &filter_bits);
    }

    if (cost < best_cost) {
      best_cost = cost;
      *best_utilization = rd_results.utilization;
      *filter = tmp_filter;
      for (int i = 0; i < work_array_dim; ++i)
        best_cost_array[i] = work_cost_array[i];
    } else {
      tmp_filter = *filter;
    }
    if (cnt <= num_ru_perc_to_try) {
      // Sorting will change the order in the arrays. Preserve data and ordering
      // in best_cost_array.
      for (int i = 0; i < work_array_dim; ++i)
        work_cost_array[i] = best_cost_array[i];
      qsort(work_cost_array, work_array_dim, sizeof(*work_cost_array),
            cost_compar);

      const int pnt = (int)round(fraction_rus_to_include[cnt - 1][0] *
                                 (work_array_dim - 1));
      const double max_cost_allowed = work_cost_array[pnt];

      int stat_slot = -1;
      VECTOR_FOR_EACH(rsc->wienerns_stats, unit_stats) {
        stat_slot++;
        RstUnitStats *unit_stats_ptr = (RstUnitStats *)(unit_stats.pointer);
        if (best_cost_array[stat_slot] < max_cost_allowed) {
          unit_stats_ptr->weight = RU_ON_WEIGHT;
        } else {
          unit_stats_ptr->weight = RU_OFF_WEIGHT;
        }
      }
    } else {
      // Recover the weights for the best filter.
      int stat_slot = -1;
      VECTOR_FOR_EACH(rsc->wienerns_stats, unit_stats) {
        stat_slot++;
        RstUnitStats *unit_stats_ptr = (RstUnitStats *)(unit_stats.pointer);
        unit_stats_ptr->weight =
            best_cost_array[stat_slot] < 0 ? RU_ON_WEIGHT : RU_OFF_WEIGHT;
      }
    }
  }
  avm_free(work_cost_array);

  if (*best_utilization == 0) {
    for (int c_id = 0; c_id < num_target_classes; ++c_id) {
      memset(nsfilter_taps(filter, c_id), 0,
             WIENERNS_TAPS_MAX * sizeof(*filter->allfiltertaps));
    }
  }
  return best_cost;
}

#define USE_FINER_TILE 1

#if USE_FINER_TILE

// Uses finer_tile_search_wienerns() to fine-tune the frame-level filters over
// the RUs using them. Without this routine the frame-level filters are
// optimized with aggregate stats which do not incorporate rounding. This
// routine establishes fine-grain optimization that also accounts for rounding
// that follows the filtering process, i.e., the actual final distortion after
// rounding is used to guide the optimization.
static double optimize_frame_filters_with_rounding(
    RestSearchCtxt *rsc, WienerNonsepInfo *best_filter, double *cost_array,
    int switchable_mode) {
  const WienernsFilterParameters *nsfilter_params = get_wienerns_parameters(
      rsc->cm->quant_params.base_qindex, rsc->plane != AVM_PLANE_Y);

  Vector *current_unit_stack = rsc->unit_stack;
  Vector *current_unit_indices = rsc->unit_indices;
  avm_vector_clear(current_unit_indices);
  avm_vector_clear(current_unit_stack);

  WienerNonsepInfoBank tmp_bank = { 0 };
  initialize_bank_with_best_frame_filter_match(rsc, best_filter, &tmp_bank, 1);

  int cnt = 0;
  int stat_slot = -1;
  VECTOR_FOR_EACH(rsc->wienerns_stats, unit_stats) {
    stat_slot++;
    if (cost_array[stat_slot] >= 0) continue;

    cnt++;
    const RstUnitStats *unit_stat = (const RstUnitStats *)unit_stats.pointer;

    RstUnitSnapshot unit_snapshot;
    memset(&unit_snapshot, 0, sizeof(unit_snapshot));
    unit_snapshot.limits = unit_stat->limits;

    unit_snapshot.rest_unit_idx = stat_slot;
    unit_snapshot.ref_wienerns_bank = tmp_bank;
    avm_vector_push_back(current_unit_stack, &unit_snapshot);
    avm_vector_push_back(current_unit_indices, &stat_slot);
  }
  if (cnt == 0) return -1;

  RestorationUnitInfo rui;
  initialize_rui_for_nonsep_search(rsc, &rui);
  rui.restoration_type = RESTORE_WIENER_NONSEP;
  rui.wienerns_info = *best_filter;
  rui.wiener_class_id_restrict = -1;
  finer_tile_search_wienerns(rsc, NULL, &rsc->tile_rect, &rui, nsfilter_params,
                             1, &tmp_bank, ALL_WIENERNS_CLASSES);
  *best_filter = rui.wienerns_info;
  RdResults rd_results = update_cost_and_weights_wienerns(
      rsc, &rui, cost_array, 0, 0, switchable_mode);
  initialize_bank_with_best_frame_filter_match(rsc, best_filter, &tmp_bank, 1);
  double cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      rsc->x->rdmult, rd_results.total_bits >> 4, rd_results.total_distortion,
      rsc->cm->seq_params.bit_depth);
  int64_t filter_bits = 0;
  if (rd_results.utilization > 0 || !switchable_mode) {
    const double filter_cost =
        calculate_frame_filters_cost(rsc, &tmp_bank, best_filter, &filter_bits);
    cost += filter_cost;
  }

  return cost;
}
#endif  // USE_FINER_TILE

static void copy_unit_stats(RstUnitStats *dst, const RstUnitStats *src,
                            int num_feat) {
  const int stride_A = WIENERNS_TAPS_MAX * WIENERNS_TAPS_MAX;
  const int stride_b = WIENERNS_TAPS_MAX;
  for (int c_id = 0; c_id < src->num_stats_classes; ++c_id) {
    memcpy(&dst->A[c_id * stride_A], &src->A[c_id * stride_A],
           num_feat * num_feat * sizeof(*src->A));
    memcpy(&dst->b[c_id * stride_b], &src->b[c_id * stride_b],
           num_feat * sizeof(*src->b));
  }
  dst->weight = src->weight;
  dst->real_sse = src->real_sse;
  dst->num_stats_classes = src->num_stats_classes;
  dst->limits = src->limits;
  memcpy(dst->num_pixels_in_class, src->num_pixels_in_class,
         sizeof(src->num_pixels_in_class));
  dst->ru_idx = src->ru_idx;
  dst->ru_idx_in_tile = src->ru_idx_in_tile;
  dst->plane = src->plane;
}

// At the end of this routine all stats will be collapsed to one.
static void find_optimal_num_classes_and_frame_filters(RestSearchCtxt *rsc) {
  const int max_num_classes_allowed = max_num_classes(rsc->plane);
  const int num_classes_to_try[] = { 16, 12, 8, 6, 4, 3, 2, 1 };
  const int num_try = sizeof(num_classes_to_try) / sizeof(*num_classes_to_try);

  WienerNonsepInfoBank tmp_bank = { 0 };  // Needed for filter rate calculation.
  WienerNonsepInfo tmp_filter = { 0 };    // Set all including bank ref to 0.
  WienerNonsepInfo best_filter;

  const int work_array_dim = (int)rsc->wienerns_stats->size;
  double *best_cost_array =
      (double *)(avm_malloc(work_array_dim * sizeof(*best_cost_array)));
  double *work_cost_array =
      (double *)(avm_malloc(work_array_dim * sizeof(*work_cost_array)));
  double best_cost = DBL_MAX;
  int best_utilization = 0;
  int best_num_classes = -1;
  int num_stats_classes = rsc->num_stats_classes;
  rsc->temporal_pred_flag = 0;
  rsc->sw_frame_filters_valid = 0;

  int do_sw_ff_opt = rsc->lpf_sf->wienerns_switchable_opt &&
                     rsc->plane == AVM_PLANE_Y && work_array_dim > 1 &&
                     !(rsc->cm->features.lr_tools_disable_mask[AVM_PLANE_Y] &
                       (1 << RESTORE_PC_WIENER));
  double *sw_best_cost_array =
      do_sw_ff_opt
          ? (double *)avm_malloc(work_array_dim * sizeof(*sw_best_cost_array))
          : NULL;
  if (sw_best_cost_array == NULL) do_sw_ff_opt = 0;
  WienerNonsepInfo sw_best_filter = { 0 };
  double sw_best_cost = DBL_MAX;
  int sw_best_utilization = 0;
  int sw_best_num_classes = -1;

  // Optionally pick the class count in the statistics domain: all candidates
  // are evaluated without filtering the frame, then the stats are restored and
  // only the winning class count goes through the regular (filtering based)
  // evaluation below.
  int stat_best_num_classes = -1;
  const size_t num_stat_units = rsc->wienerns_stats->size;
  RstUnitStats *saved_stats = NULL;
  if (rsc->lpf_sf->wienerns_stat_class_search && max_num_classes_allowed > 1 &&
      num_stat_units > 0) {
    const int num_feat =
        get_wienerns_parameters(rsc->cm->quant_params.base_qindex,
                                rsc->plane != AVM_PLANE_Y)
            ->ncoeffs;
    RstUnitStats *stats = (RstUnitStats *)avm_vector_front(rsc->wienerns_stats);
    saved_stats =
        (RstUnitStats *)avm_malloc(num_stat_units * sizeof(*saved_stats));
    if (saved_stats != NULL) {
      for (size_t u = 0; u < num_stat_units; ++u) {
        copy_unit_stats(&saved_stats[u], &stats[u], num_feat);
      }
      double stat_best_cost = DBL_MAX;
      WienerNonsepInfo stat_filter = { 0 };
      for (int i = 0; i < num_try; ++i) {
        const int num_target_classes = num_classes_to_try[i];
        if (num_target_classes > max_num_classes_allowed) continue;
        if (num_stats_classes > num_target_classes)
          collapse_all_stats(rsc, num_stats_classes, num_target_classes);
        num_stats_classes = num_target_classes;
        stat_filter.num_classes = num_target_classes;
        stat_filter.num_ref_filters = *rsc->cm->num_ref_filters;
        int stat_utilization = 0;
        const double stat_cost = optimize_frame_filters_for_target_classes(
            rsc, &stat_filter, &stat_utilization, work_cost_array, 1, 0);
        if (stat_cost < stat_best_cost) {
          stat_best_cost = stat_cost;
          stat_best_num_classes = num_target_classes;
        }
      }
      // Restore the original stats and weights and the starting class count.
      stats = (RstUnitStats *)avm_vector_front(rsc->wienerns_stats);
      for (size_t u = 0; u < num_stat_units; ++u) {
        copy_unit_stats(&stats[u], &saved_stats[u], num_feat);
      }
      num_stats_classes = rsc->num_stats_classes;
      avm_free(saved_stats);
      saved_stats = NULL;
    }
  }

  for (int i = 0; i < num_try; ++i) {
    const int num_target_classes = num_classes_to_try[i];
    assert(decode_num_filter_classes(encode_num_filter_classes(
               num_target_classes)) == num_target_classes);
    if (num_target_classes > max_num_classes_allowed) continue;

    if (num_stats_classes > num_target_classes)
      collapse_all_stats(rsc, num_stats_classes, num_target_classes);
    const int unoccupied = count_classes_with_no_pixels(rsc);
    (void)unoccupied;
    num_stats_classes = num_target_classes;
    // Candidates other than the statistics-domain winner are not evaluated,
    // but the stats still need to be collapsed all the way down to one class.
    if (stat_best_num_classes == -1 ||
        num_target_classes == stat_best_num_classes) {
      if (rsc->lpf_sf->wienerns_switchable_opt) {
        VECTOR_FOR_EACH(rsc->wienerns_stats, us) {
          ((RstUnitStats *)us.pointer)->weight = RU_ON_WEIGHT;
        }
      }
      tmp_filter.num_classes = num_target_classes;
      tmp_filter.num_ref_filters = *rsc->cm->num_ref_filters;
      int utilization = 0;
      const double cost = optimize_frame_filters_for_target_classes(
          rsc, &tmp_filter, &utilization, work_cost_array, 0, 0);

      if (cost < best_cost) {
        best_cost = cost;
        best_utilization = utilization;
        best_num_classes = num_target_classes;
        best_filter = tmp_filter;
        for (int n = 0; n < work_array_dim; ++n) {
          best_cost_array[n] = work_cost_array[n];
        }
      }
    }

    if (do_sw_ff_opt) {
      VECTOR_FOR_EACH(rsc->wienerns_stats, us) {
        ((RstUnitStats *)us.pointer)->weight = RU_ON_WEIGHT;
      }
      WienerNonsepInfo sw_tmp_filter = { 0 };
      sw_tmp_filter.num_classes = num_target_classes;
      sw_tmp_filter.num_ref_filters = *rsc->cm->num_ref_filters;
      int sw_util = 0;
      const double sw_cost = optimize_frame_filters_for_target_classes(
          rsc, &sw_tmp_filter, &sw_util, work_cost_array, 0, 1);
      if (sw_cost < sw_best_cost) {
        sw_best_cost = sw_cost;
        sw_best_utilization = sw_util;
        sw_best_num_classes = num_target_classes;
        sw_best_filter = sw_tmp_filter;
        for (int n = 0; n < work_array_dim; ++n) {
          sw_best_cost_array[n] = work_cost_array[n];
        }
      }
    }
  }

  assert(best_num_classes != -1);
  (void)best_utilization;

  rsc->num_filter_classes = best_num_classes;
  rsc->best_num_filter_classes = best_num_classes;

#if USE_FINER_TILE
  if (!rsc->lpf_sf->skip_wienerns_frame_filter_rounding) {
    tmp_filter = best_filter;
    const double tmp_cost = optimize_frame_filters_with_rounding(
        rsc, &best_filter, best_cost_array, 0);
    if (tmp_cost >= 0 && tmp_cost < best_cost) {
      best_cost = tmp_cost;
    } else {
      best_filter = tmp_filter;
    }
  }
#endif  // USE_FINER_TILE
  assert(best_filter.num_classes == best_num_classes);
  initialize_bank_with_best_frame_filter_match(rsc, &best_filter, &tmp_bank, 1);

  int64_t filter_bits = 0;
  rsc->frame_filter_cost =
      calculate_frame_filters_cost(rsc, &tmp_bank, &best_filter, &filter_bits);

  int8_t best_ref_idx = -1;
  const int num_ref_frames =
      (frame_is_intra_only(rsc->cm) || frame_is_sframe(rsc->cm))
          ? 0
          : rsc->cm->ref_frames_info.num_total_refs;
  for (int ref_idx = 0; ref_idx < num_ref_frames; ref_idx++) {
    RestorationInfo rsi =
        get_ref_frame_buf(rsc->cm, ref_idx)->rst_info[rsc->plane];
    if (get_ref_frame_buf(rsc->cm, ref_idx)->is_restricted) continue;
    if (!rsi.frame_filters_on) {
      const int alternate_plane = alternate_ref_plane(rsc->plane);
      if (alternate_plane != -1) {
        rsi = get_ref_frame_buf(rsc->cm, ref_idx)->rst_info[alternate_plane];
      }
      if (!rsi.frame_filters_on) continue;
    }
    // cannot use BRU frame as bank, theoratically OK, but disable for now
    if (ref_idx == rsc->cm->bru.update_ref_idx) {
      continue;
    }
    rsc->temporal_pred_flag = 1;
    tmp_filter = rsi.frame_filters;
    rsc->num_filter_classes = tmp_filter.num_classes;

    double cost = obtain_temp_pred_frame_filters_cost(rsc, &tmp_filter, 0);

    // Reset this bank to account for bits that signal the frame level filters.
    initialize_bank_with_best_frame_filter_match(rsc, &tmp_filter, &tmp_bank,
                                                 1);

    if (cost < best_cost) {
      best_cost = cost;
      best_ref_idx = ref_idx;
      best_filter = tmp_filter;
    }
  }

  best_num_classes = best_filter.num_classes;
  rsc->num_filter_classes = best_filter.num_classes;
  rsc->best_num_filter_classes = best_filter.num_classes;

  if (best_ref_idx >= 0) {
    rsc->temporal_pred_flag = 1;
    rsc->rst_ref_pic_idx = best_ref_idx;
    rsc->frame_filter_cost = 0;
    if (get_ref_frame_buf(rsc->cm, best_ref_idx) != NULL)
      assert(!get_ref_frame_buf(rsc->cm, best_ref_idx)->is_restricted);
  } else {
    rsc->temporal_pred_flag = 0;
  }

  rsc->frame_filters_total_cost = best_cost;
  av2_reset_wienerns_bank(&rsc->frame_filter_bank,
                          rsc->cm->quant_params.base_qindex, best_num_classes,
                          rsc->plane != AVM_PLANE_Y);

  for (int c_id = 0; c_id < best_num_classes; ++c_id) {
    // Park best filter in the bank, first slot.
    av2_add_to_wienerns_bank(&rsc->frame_filter_bank, &best_filter, c_id);
    rsc->frame_filter_bank.filter->match_indices[c_id] =
        best_filter.match_indices[c_id];
    assert(rsc->frame_filter_bank.bank_size_for_class[c_id] == 1);
  }

  rsc->frame_filters = best_filter;

  if (do_sw_ff_opt && sw_best_num_classes != -1) {
    const uint8_t saved_tpf = rsc->temporal_pred_flag;
    const int saved_nfc = rsc->num_filter_classes;
    rsc->temporal_pred_flag = 0;
    rsc->num_filter_classes = sw_best_num_classes;
#if USE_FINER_TILE
    if (!rsc->lpf_sf->skip_wienerns_frame_filter_rounding &&
        sw_best_utilization > 0) {
      WienerNonsepInfo sw_bak = sw_best_filter;
      const double sw_tmp_cost = optimize_frame_filters_with_rounding(
          rsc, &sw_best_filter, sw_best_cost_array, 1);
      if (sw_tmp_cost >= 0 && sw_tmp_cost < sw_best_cost) {
        sw_best_cost = sw_tmp_cost;
      } else {
        sw_best_filter = sw_bak;
      }
    }
#endif  // USE_FINER_TILE
    initialize_bank_with_best_frame_filter_match(rsc, &sw_best_filter,
                                                 &tmp_bank, 1);
    int64_t sw_filter_bits = 0;
    rsc->sw_frame_filter_cost = calculate_frame_filters_cost(
        rsc, &tmp_bank, &sw_best_filter, &sw_filter_bits);

    int8_t sw_best_ref_idx = -1;
    for (int ref_idx = 0; ref_idx < num_ref_frames; ref_idx++) {
      RestorationInfo rsi =
          get_ref_frame_buf(rsc->cm, ref_idx)->rst_info[rsc->plane];
      if (get_ref_frame_buf(rsc->cm, ref_idx)->is_restricted) continue;
      if (!rsi.frame_filters_on) continue;
      if (ref_idx == rsc->cm->bru.update_ref_idx) continue;
      rsc->temporal_pred_flag = 1;
      WienerNonsepInfo ref_filter = rsi.frame_filters;
      rsc->num_filter_classes = ref_filter.num_classes;
      double ref_cost =
          obtain_temp_pred_frame_filters_cost(rsc, &ref_filter, 1);
      initialize_bank_with_best_frame_filter_match(rsc, &ref_filter, &tmp_bank,
                                                   1);
      if (ref_cost < sw_best_cost) {
        sw_best_cost = ref_cost;
        sw_best_ref_idx = ref_idx;
        sw_best_filter = ref_filter;
      }
    }
    sw_best_num_classes = sw_best_filter.num_classes;
    rsc->sw_best_num_filter_classes = sw_best_num_classes;
    if (sw_best_ref_idx >= 0) {
      rsc->sw_temporal_pred_flag = 1;
      rsc->sw_rst_ref_pic_idx = sw_best_ref_idx;
      rsc->sw_frame_filter_cost = 0;
    } else {
      rsc->sw_temporal_pred_flag = 0;
      rsc->sw_rst_ref_pic_idx = -1;
    }
    av2_reset_wienerns_bank(&rsc->sw_frame_filter_bank,
                            rsc->cm->quant_params.base_qindex,
                            sw_best_num_classes, rsc->plane != AVM_PLANE_Y);
    for (int c_id = 0; c_id < sw_best_num_classes; ++c_id) {
      av2_add_to_wienerns_bank(&rsc->sw_frame_filter_bank, &sw_best_filter,
                               c_id);
      rsc->sw_frame_filter_bank.filter->match_indices[c_id] =
          sw_best_filter.match_indices[c_id];
      assert(rsc->sw_frame_filter_bank.bank_size_for_class[c_id] == 1);
    }
    rsc->sw_frame_filters = sw_best_filter;
    rsc->sw_frame_filters_valid = 1;
    rsc->temporal_pred_flag = saved_tpf;
    rsc->num_filter_classes = saved_nfc;
  }

  avm_free(sw_best_cost_array);
  avm_free(best_cost_array);
  avm_free(work_cost_array);
}

static int rest_tiles_in_plane(const AV2_COMMON *cm, int plane) {
  const RestorationInfo *rsi = &cm->rst_info[plane];
  return rsi->horz_units_per_frame * rsi->vert_units_per_frame;
}

// Set the value of number of units, for a given unit size.
void av2_reset_restoration_struct(AV2_COMMON *cm, RestorationInfo *rsi,
                                  int is_uv) {
  const int unit_size = rsi->restoration_unit_size;
  const int ss_y = is_uv && cm->seq_params.subsampling_y;
  AV2PixelRect tile_rect;
  TileInfo tile_info;
  rsi->vert_units_per_frame = 0;
  rsi->vert_stripes_per_frame = 0;
  for (int tr = 0; tr < cm->tiles.rows; ++tr) {
    av2_tile_init(&tile_info, cm, tr, 0);
    tile_rect = av2_get_tile_rect(&tile_info, cm, is_uv);
    const int tile_h = tile_rect.bottom - tile_rect.top;
    rsi->vert_units_per_tile[tr] =
        av2_lr_count_units_in_tile(unit_size, tile_h);
    rsi->vert_units_per_frame += rsi->vert_units_per_tile[tr];
    rsi->vert_stripes_per_frame += av2_lr_count_stripes_in_tile(tile_h, ss_y);
  }
  rsi->horz_units_per_frame = 0;
  for (int tc = 0; tc < cm->tiles.cols; ++tc) {
    av2_tile_init(&tile_info, cm, 0, tc);
    tile_rect = av2_get_tile_rect(&tile_info, cm, is_uv);
    const int tile_w = tile_rect.right - tile_rect.left;
    rsi->horz_units_per_tile[tc] =
        av2_lr_count_units_in_tile(unit_size, tile_w);
    rsi->horz_units_per_frame += rsi->horz_units_per_tile[tc];
  }
  const int nunits = rsi->horz_units_per_frame * rsi->vert_units_per_frame;
  if (nunits > rsi->nunits_alloc) {
    avm_free(rsi->unit_info);
    CHECK_MEM_ERROR(cm, rsi->unit_info,
                    (RestorationUnitInfo *)avm_memalign(
                        16, sizeof(*rsi->unit_info) * nunits));
    rsi->nunits_alloc = nunits;
  }
}

// Incorporates frame-level filters into the decision flow that compares
// RESTORE_WIENER_NONSEP and RESTORE_SWITCHABLE by replacing
// per-RU-specified filters (regular-RESTORE_WIENER_NONSEP) with
// frame-level-specified filters (frame-level-RESTORE_WIENER_NONSEP.)
//
// av2_pick_filter_restoration() proceeds by evaluating the cost of frame-level
// filters followed by regular-RESTORE_WIENER_NONSEP and RESTORE_SWITCHABLE with
// regular-RESTORE_WIENER_NONSEP. This routine decides whether the final mode
// should be frame-level-RESTORE_WIENER_NONSEP or RESTORE_SWITCHABLE with
// frame-level-RESTORE_WIENER_NONSEP.
static int replace_with_frame_filters(RestSearchCtxt *rsc, double *best_cost) {
  rsc->frame_filters_on = 1;
  rsc->num_filter_classes = rsc->best_num_filter_classes;

  // Update RESTORE_WIENER_NONSEP to use frame-level filters.
  rsc->num_wiener_nonsep = 0;
  double cost_again = search_rest_type(rsc, RESTORE_WIENER_NONSEP);
  if (rsc->num_wiener_nonsep) cost_again += rsc->frame_filter_cost;
  if (!rsc->lpf_sf->wienerns_switchable_opt) {
    cost_again = rsc->frame_filters_total_cost;
  }
  const int num_wiener_nonsep = rsc->num_wiener_nonsep;

  // Update RESTORE_SWITCHABLE to use frame-level filters.
  rsc->adjust_switchable_for_frame_filters = 1;
  rsc->num_wiener_nonsep = 0;
  double cost = search_rest_type(rsc, RESTORE_SWITCHABLE);
  if (rsc->num_wiener_nonsep) cost += rsc->frame_filter_cost;
  rsc->adjust_switchable_for_frame_filters = 0;

  int final_r = RESTORE_SWITCHABLE;
  if (cost > cost_again) {
    final_r = RESTORE_WIENER_NONSEP;
    rsc->num_wiener_nonsep = num_wiener_nonsep;
    cost = cost_again;
  }

  // Also test switchable-aware frame-level filters (optimized specifically
  // against min(NONE, PC_WIENER)) and keep if strictly better.
  if (rsc->sw_frame_filters_valid && rsc->plane == AVM_PLANE_Y) {
    const int ru_count = rest_tiles_in_plane(rsc->cm, rsc->plane);
    RestUnitSearchInfo *rusi_std_ff =
        (RestUnitSearchInfo *)avm_malloc(ru_count * sizeof(*rusi_std_ff));
    if (rusi_std_ff != NULL) {
      memcpy(rusi_std_ff, rsc->rusi, ru_count * sizeof(*rusi_std_ff));
      const WienerNonsepInfoBank std_bank = rsc->frame_filter_bank;
      const WienerNonsepInfo std_filters = rsc->frame_filters;
      const double std_cost = rsc->frame_filter_cost;
      const int std_ncls = rsc->num_filter_classes;
      const uint8_t std_tpf = rsc->temporal_pred_flag;
      const int8_t std_ref = rsc->rst_ref_pic_idx;
      const int std_nw = rsc->num_wiener_nonsep;

      rsc->frame_filter_bank = rsc->sw_frame_filter_bank;
      rsc->frame_filters = rsc->sw_frame_filters;
      rsc->frame_filter_cost = rsc->sw_frame_filter_cost;
      rsc->num_filter_classes = rsc->sw_best_num_filter_classes;
      rsc->temporal_pred_flag = rsc->sw_temporal_pred_flag;
      rsc->rst_ref_pic_idx = rsc->sw_rst_ref_pic_idx;

      rsc->num_wiener_nonsep = 0;
      double sw_wns_cost = search_rest_type(rsc, RESTORE_WIENER_NONSEP);
      if (rsc->num_wiener_nonsep) sw_wns_cost += rsc->frame_filter_cost;
      const int sw_nw_wns = rsc->num_wiener_nonsep;

      rsc->adjust_switchable_for_frame_filters = 1;
      rsc->num_wiener_nonsep = 0;
      double sw_cost = search_rest_type(rsc, RESTORE_SWITCHABLE);
      if (rsc->num_wiener_nonsep) sw_cost += rsc->frame_filter_cost;
      rsc->adjust_switchable_for_frame_filters = 0;

      int sw_r = RESTORE_SWITCHABLE;
      if (sw_cost > sw_wns_cost) {
        sw_r = RESTORE_WIENER_NONSEP;
        rsc->num_wiener_nonsep = sw_nw_wns;
        sw_cost = sw_wns_cost;
      }

      if (sw_cost < cost) {
        final_r = sw_r;
        cost = sw_cost;
      } else {
        memcpy(rsc->rusi, rusi_std_ff, ru_count * sizeof(*rusi_std_ff));
        rsc->frame_filter_bank = std_bank;
        rsc->frame_filters = std_filters;
        rsc->frame_filter_cost = std_cost;
        rsc->num_filter_classes = std_ncls;
        rsc->temporal_pred_flag = std_tpf;
        rsc->rst_ref_pic_idx = std_ref;
        rsc->num_wiener_nonsep = std_nw;
      }
      avm_free(rusi_std_ff);
    }
  }

  *best_cost = cost;
  return final_r;
}

typedef struct {
  RestorationType r_type;
  double cost;
  int ru_size;
  int num_filter_classes;
  WienerNonsepInfo frame_filters;
  int8_t frame_filters_on;
  int8_t temp_pred_flag;
  int8_t temp_ref_idx;
} PlaneSearchBest;

static void search_restoration_type(AV2_COMMON *const cm, RestSearchCtxt *rsc,
                                    PlaneSearchBest *best,
                                    RestorationType r_type,
                                    WienerNonsepInfoBank *frame_filter_dict,
                                    double *frame_filter_cost) {
  const int ru_count = rest_tiles_in_plane(cm, rsc->plane);
  const uint8_t lr_disable_mask =
      rsc->cm->features.lr_tools_disable_mask[rsc->plane != AVM_PLANE_Y];
  const bool frame_filters_configured =
      (lr_disable_mask & (1 << RESTORE_WIENER_NONSEP)) ? 0 : 1;

  gather_stats_rest_type(rsc, r_type);

  if (r_type == RESTORE_WIENER_NONSEP) {
    rsc->num_filter_classes = default_num_classes(rsc->plane);
  }

  if (r_type == RESTORE_WIENER_NONSEP && !rsc->cm->bru.enabled &&
      frame_filters_configured) {
    // Find RDO-num_classes and frame-level filters. After this call
    // multiclass stats collapse to a single class. If that is not
    // desired make a copy of stats.
    rsc->frame_filters_on = 1;

    find_optimal_num_classes_and_frame_filters(rsc);

    // Store for later copy into SWITCHABLE.
    *frame_filter_dict = rsc->frame_filter_bank;
    *frame_filter_cost = rsc->frame_filter_cost;
  }

  if (r_type == RESTORE_SWITCHABLE && !rsc->cm->bru.enabled &&
      frame_filters_configured) {
    assert(RESTORE_WIENER_NONSEP < RESTORE_SWITCHABLE);
    rsc->frame_filter_bank = *frame_filter_dict;
    rsc->frame_filter_cost = *frame_filter_cost;
  }

  rsc->frame_filters_on = 0;
  rsc->num_filter_classes = 1;
  if (r_type == RESTORE_WIENER_NONSEP || r_type == RESTORE_SWITCHABLE) {
    rsc->num_wiener_nonsep = 0;
  }

  double cost = search_rest_type(rsc, r_type);
  if (rsc->lc_sf->use_less_lr && r_type == RESTORE_NONE && cost < DBL_MAX) {
    cost *= 0.97;
  }
  int real_r_type = r_type;

  // When ru_count == 1, RESTORE_SWITCHABLE is skipped, so also evaluate
  // frame-level multi-class / temporally-predicted RESTORE_WIENER_NONSEP here.
  if (rsc->lpf_sf->wienerns_switchable_opt && r_type == RESTORE_WIENER_NONSEP &&
      ru_count == 1 && !rsc->cm->bru.enabled && frame_filters_configured) {
    memcpy(rsc->rusi_bak, rsc->rusi, ru_count * sizeof(*rsc->rusi));
    rsc->frame_filters_on = 1;
    rsc->num_filter_classes = rsc->best_num_filter_classes;
    rsc->num_wiener_nonsep = 0;
    double ff_cost = search_rest_type(rsc, RESTORE_WIENER_NONSEP);
    if (rsc->num_wiener_nonsep) ff_cost += rsc->frame_filter_cost;
    if (rsc->num_wiener_nonsep > 0 && ff_cost < cost && ff_cost < best->cost) {
      cost = ff_cost;
    } else {
      memcpy(rsc->rusi, rsc->rusi_bak, ru_count * sizeof(*rsc->rusi));
      rsc->frame_filters_on = 0;
      rsc->num_filter_classes = 1;
    }
  }

  if (r_type == RESTORE_SWITCHABLE && !rsc->cm->bru.enabled &&
      frame_filters_configured) {
    if (rsc->lpf_sf->wienerns_switchable_opt) {
      memcpy(rsc->rusi_bak, rsc->rusi, ru_count * sizeof(*rsc->rusi));
      const WienerNonsepInfo prev_filters = rsc->frame_filters;
      const uint8_t prev_tpf = rsc->temporal_pred_flag;
      const int8_t prev_ref = rsc->rst_ref_pic_idx;
      double ff_cost = DBL_MAX;
      const int ff_r_type = replace_with_frame_filters(rsc, &ff_cost);
      if (ff_cost < cost && ff_cost < best->cost) {
        real_r_type = ff_r_type;
        cost = ff_cost;
      } else {
        memcpy(rsc->rusi, rsc->rusi_bak, ru_count * sizeof(*rsc->rusi));
        rsc->frame_filters_on = 0;
        rsc->num_filter_classes = 1;
        rsc->frame_filters = prev_filters;
        rsc->temporal_pred_flag = prev_tpf;
        rsc->rst_ref_pic_idx = prev_ref;
      }
    } else if (cost > rsc->frame_filters_total_cost &&
               best->cost > rsc->frame_filters_total_cost) {
      real_r_type = replace_with_frame_filters(rsc, &cost);
    }
  }
  assert(RESTORE_PC_WIENER < RESTORE_WIENER_NONSEP);
  if (r_type == RESTORE_PC_WIENER && frame_filters_configured) {
    rsc->classification_is_buffered = 1;  // Buffer is set.
  }
  int invalid_result = 0;
  if (r_type == RESTORE_PC_WIENER && rsc->plane != AVM_PLANE_Y) {
    invalid_result = 1;
    assert(cost >= best->cost);
  }
  const int found_best = cost < best->cost && !invalid_result;
  if (found_best) {
    RestorationInfo *rsi = &cm->rst_info[rsc->plane];

    best->cost = cost;
    best->r_type = real_r_type;
    best->ru_size = rsi->restoration_unit_size;
    best->num_filter_classes = rsc->num_filter_classes;
    if (frame_filters_configured) {
      best->frame_filters_on = rsc->frame_filters_on;
      if (rsc->frame_filters_on) {
        best->frame_filters = rsc->frame_filters;
        best->temp_pred_flag = rsc->temporal_pred_flag;
        best->temp_ref_idx = rsc->rst_ref_pic_idx;
      } else {
        best->temp_pred_flag = 0;
        best->temp_ref_idx = -1;
      }
    }
  }
  if (!frame_filters_configured) {
    assert(best->temp_ref_idx == -1);
    assert(best->temp_pred_flag == 0);
    assert(best->frame_filters_on == 0);
  }
}

static void search_unit_size(AV2_COMMON *const cm, RestSearchCtxt *rsc,
                             PlaneSearchBest *best, int ru_size) {
  RestorationInfo *rsi = &cm->rst_info[rsc->plane];

  assert(rsc->adjust_switchable_for_frame_filters == 0);
  avm_vector_clear(rsc->wienerns_stats);
  rsi->restoration_unit_size = ru_size;
  av2_reset_restoration_struct(cm, rsi, rsc->plane != AVM_PLANE_Y);

  const int ru_count = rest_tiles_in_plane(cm, rsc->plane);
  const RestorationType r_types =
      (ru_count > 1) ? RESTORE_TYPES : RESTORE_SWITCHABLE_TYPES;
  const uint8_t lr_disable_mask =
      rsc->cm->features.lr_tools_disable_mask[rsc->plane != AVM_PLANE_Y];
  WienerNonsepInfoBank frame_filter_dict;
  double frame_filter_cost = DBL_MAX;
  for (RestorationType r_type = 0; r_type < r_types; ++r_type) {
    // Need classification and related stats. Run search_pc_wiener_visitor
    // without any filtering. (Follow pcwiener_disabled.)
    if ((r_type != RESTORE_PC_WIENER) && (lr_disable_mask & (1 << r_type))) {
      continue;
    }
    search_restoration_type(cm, rsc, best, r_type, &frame_filter_dict,
                            &frame_filter_cost);
  }
  rsc->classification_is_buffered = 0;  // Buffer is consumed.
  rsc->frame_filters_on = best->frame_filters_on;
  rsc->num_filter_classes =
      best->frame_filters_on ? best->num_filter_classes : 1;
  if (best->frame_filters_on) rsc->frame_filters = best->frame_filters;
  rsc->temporal_pred_flag = best->temp_pred_flag;
  rsc->rst_ref_pic_idx = best->temp_ref_idx;
}

static void search_plane_restoration(AV2_COMP *const cpi, RestSearchCtxt *rsc,
                                     int plane) {
  AV2_COMMON *const cm = &cpi->common;
  RestorationInfo *rsi = &cm->rst_info[plane];
  const LOOP_FILTER_SPEED_FEATURES *const sf = rsc->lpf_sf;

  init_rsc(rsc, plane);

  // disable search
  const bool frame_inactive =
      cm->current_frame.frame_type != KEY_FRAME && cm->bru.frame_inactive_flag;
  if (frame_inactive || (sf->disable_loop_restoration_chroma &&
                         (plane == AVM_PLANE_U || plane == AVM_PLANE_V))) {
    finalize_frame_and_unit_info(RESTORE_NONE, rsi, rsc);
    return;
  }

  avm_extend_plane_high(rsc->dgd_buffer, rsc->dgd_stride, rsc->plane_width,
                        rsc->plane_height, RESTORATION_BORDER_VERT,
                        RESTORATION_BORDER_HORZ, RESTORATION_BORDER_VERT,
                        RESTORATION_BORDER_HORZ);

  int min_ru_size = rsi->min_restoration_unit_size;
  int max_ru_size = rsi->max_restoration_unit_size;
  // Trim the RU-size search window by pyramid level: drop the largest at
  // level >= reduce_lr_unit_size_drop_high_level, and also drop the smallest
  // at level >= 5 when drop_low is set.
  if (sf->reduce_lr_unit_size_by_pyr) {
    int level = rsc->cm->current_frame.pyramid_level;
    int drop_high = level >= sf->reduce_lr_unit_size_drop_high_level;
    int drop_low = (sf->reduce_lr_unit_size_by_pyr_drop_low && level >= 5);
    int hi_unit_size = max_ru_size >> drop_high;
    int lo_unit_size = min_ru_size << drop_low;
    hi_unit_size = AVMMAX(hi_unit_size, min_ru_size);
    if (lo_unit_size > hi_unit_size) lo_unit_size = min_ru_size;
    min_ru_size = lo_unit_size;
    max_ru_size = hi_unit_size;
  }

  PlaneSearchBest best = { .r_type = RESTORE_NONE,
                           .cost = DBL_MAX,
                           .ru_size = min_ru_size,
                           .num_filter_classes = 1,
                           .frame_filters_on = 0,
                           .temp_pred_flag = 0,
                           .temp_ref_idx = -1 };
  for (int ru_size = min_ru_size; ru_size <= max_ru_size; ru_size <<= 1) {
    // ru_size can be not smaller than stripe size, this process could only be
    // triggered for 422 coding.
    if (plane != AVM_PLANE_Y &&
        ru_size < (64 >> rsc->cm->seq_params.subsampling_y)) {
      continue;
    }
    // chroma planes share ru size
    if (plane == AVM_PLANE_V &&
        ru_size != rsc->cm->rst_info[AVM_PLANE_U].restoration_unit_size) {
      continue;
    }

    search_unit_size(cm, rsc, &best, ru_size);

    if (rsi->restoration_unit_size == min_ru_size ||
        rsi->restoration_unit_size == best.ru_size) {
      finalize_frame_and_unit_info(best.r_type, rsi, rsc);
    }
  }
  assert(IMPLIES(cm->features.lr_tools_count[plane] < 2,
                 rsi->frame_restoration_type != RESTORE_SWITCHABLE));
  rsi->restoration_unit_size = best.ru_size;
  av2_reset_restoration_struct(cm, rsi, plane != AVM_PLANE_Y);
  int ru_num = rest_tiles_in_plane(cm, plane != AVM_PLANE_Y);
  adjust_frame_rtype(rsi, ru_num, rsc, &cpi->oxcf.tool_cfg);
}

static void free_stats_scratch(LrSearchBufs *bufs) {
  avm_free(bufs->stats_scratch);
  bufs->stats_scratch = NULL;
  bufs->num_stats_scratch = 0;
}

static void free_worker_stripe_bufs(LrSearchBufs *bufs) {
  avm_free(bufs->worker_stripe_bufs);
  bufs->worker_stripe_bufs = NULL;
  bufs->num_worker_stripe_bufs = 0;
}

static void free_tile_workers(LrSearchBufs *bufs) {
  for (int i = 0; i < bufs->num_tile_workers; ++i) {
    RdTileWorker *tw = &bufs->tile_workers[i];
    avm_vector_destroy(&tw->unit_stack);
    avm_vector_destroy(&tw->unit_indices);
    avm_free(tw->wienerns_tmpbuf);
  }
  avm_free(bufs->tile_workers);
  bufs->tile_workers = NULL;
  bufs->num_tile_workers = 0;
}

static void free_tile_results(LrSearchBufs *bufs) {
  avm_free(bufs->tile_results);
  bufs->tile_results = NULL;
  bufs->num_tile_results = 0;
}

static void free_lr_search_buf_contents(LrSearchBufs *bufs) {
  free_stats_scratch(bufs);
  free_worker_stripe_bufs(bufs);
  free_tile_workers(bufs);
  free_tile_results(bufs);
}

void av2_free_lr_search_bufs(AV2_COMP *cpi) {
  if (cpi->lr_search_bufs == NULL) return;
  free_lr_search_buf_contents(cpi->lr_search_bufs);
  avm_free(cpi->lr_search_bufs);
  cpi->lr_search_bufs = NULL;
}

// Returns the scratch buffers kept in cpi, made larger if needed for
// num_workers threads and num_tiles RU-tiles.
static const LrSearchBufs *get_lr_search_bufs(AV2_COMP *cpi, int num_workers,
                                              int num_tile_workers,
                                              int num_tiles) {
  AV2_COMMON *const cm = &cpi->common;
  if (cpi->lr_search_bufs == NULL) {
    CHECK_MEM_ERROR(cm, cpi->lr_search_bufs,
                    avm_calloc(1, sizeof(*cpi->lr_search_bufs)));
  }
  LrSearchBufs *bufs = cpi->lr_search_bufs;
  if (!bufs->complete) free_lr_search_buf_contents(bufs);
  bufs->complete = 0;

  const int num_stats_scratch = AVMMAX(num_workers, 1);
  if (bufs->num_stats_scratch < num_stats_scratch) {
    free_stats_scratch(bufs);
    CHECK_MEM_ERROR(
        cm, bufs->stats_scratch,
        avm_memalign(32, num_stats_scratch * sizeof(*bufs->stats_scratch)));
    bufs->num_stats_scratch = num_stats_scratch;
  }

  if (num_workers > 1 && bufs->num_worker_stripe_bufs < num_workers) {
    free_worker_stripe_bufs(bufs);
    CHECK_MEM_ERROR(
        cm, bufs->worker_stripe_bufs,
        avm_memalign(32, (size_t)num_workers * LR_STRIPE_BUF_STRIDE *
                             sizeof(*bufs->worker_stripe_bufs)));
    bufs->num_worker_stripe_bufs = num_workers;
  }

  if (num_tile_workers <= 1) {
    bufs->complete = 1;
    return bufs;
  }

  if (bufs->num_tile_results < num_tiles) {
    free_tile_results(bufs);
    CHECK_MEM_ERROR(cm, bufs->tile_results,
                    avm_calloc(num_tiles, sizeof(*bufs->tile_results)));
    bufs->num_tile_results = num_tiles;
  }

  if (bufs->num_tile_workers < num_tile_workers) {
    free_tile_workers(bufs);
    CHECK_MEM_ERROR(cm, bufs->tile_workers,
                    avm_calloc(num_tile_workers, sizeof(*bufs->tile_workers)));
    bufs->num_tile_workers = num_tile_workers;
    for (int i = 0; i < num_tile_workers; ++i) {
      RdTileWorker *tw = &bufs->tile_workers[i];
      if (avm_vector_setup(&tw->unit_stack, /*capacity=*/1,
                           /*element_size=*/sizeof(struct RstUnitSnapshot)) !=
              VECTOR_SUCCESS ||
          avm_vector_setup(&tw->unit_indices, /*capacity=*/1,
                           /*element_size=*/sizeof(int)) != VECTOR_SUCCESS) {
        avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                           "Failed to set up the LR tile worker vectors");
      }
      CHECK_MEM_ERROR(
          cm, tw->wienerns_tmpbuf,
          avm_malloc(WIENERNS_TMPBUF_SIZE * sizeof(*tw->wienerns_tmpbuf)));
    }
  }
  // The stripe buffers may have been made again, so point at them each time.
  for (int i = 0; i < num_tile_workers; ++i)
    bufs->tile_workers[i].stripe_buf =
        bufs->worker_stripe_bufs + (size_t)i * LR_STRIPE_BUF_STRIDE;
  bufs->complete = 1;
  return bufs;
}

static RestSearchCtxt *alloc_rst_search_context(AV2_COMP *const cpi,
                                                const YV12_BUFFER_CONFIG *src,
                                                int max_ru_count) {
  AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &cpi->td.mb;
  const bool is_mono = cm->seq_params.monochrome;

  RestUnitSearchInfo *rusi;
  RestUnitSearchInfo *rusi_bak;
  // If the restoration unit dimensions are not multiples of
  // rsi->restoration_unit_size then some elements of the rusi array may be
  // left uninitialised when we reach copy_unit_info(...). This is not a
  // problem, as these elements are ignored later, but in order to quiet
  // Valgrind's warnings we initialise the array below.
  CHECK_MEM_ERROR(cm, rusi, avm_calloc(max_ru_count, sizeof(*rusi)));
  CHECK_MEM_ERROR(cm, rusi_bak, avm_calloc(max_ru_count, sizeof(*rusi_bak)));

  Vector *unit_stack;
  CHECK_MEM_ERROR(cm, unit_stack, avm_memalign(16, sizeof(*unit_stack)));
  avm_vector_setup(unit_stack, /*capacity=*/1,
                   /*element_size=*/sizeof(struct RstUnitSnapshot));

  Vector *unit_indices;
  CHECK_MEM_ERROR(cm, unit_indices, avm_memalign(16, sizeof(*unit_indices)));
  avm_vector_setup(unit_indices, /*capacity=*/1, /*element_size=*/sizeof(int));

  Vector *wienerns_stats;
  CHECK_MEM_ERROR(cm, wienerns_stats,
                  avm_memalign(16, sizeof(*wienerns_stats)));
  avm_vector_setup(wienerns_stats, /*capacity=*/1,
                   /*element_size=*/sizeof(struct RstUnitStats));

  uint16_t *luma = NULL;
  uint16_t *luma_buf = NULL;
  uint16_t *luma_virtual = NULL;
  uint16_t *luma_virtual_buf = NULL;
  int ns_luma_stride = 0;
  if (!is_mono) {
    const YV12_BUFFER_CONFIG *dgd = &cm->cur_frame->buf;

    ns_luma_stride = dgd->widths[AVM_PLANE_U] + 2 * WIENERNS_UV_BRD;
    luma_buf = wienerns_copy_luma_highbd(
        cm, dgd->buffers[AVM_PLANE_Y], dgd->strides[AVM_PLANE_Y], &luma,
        dgd->heights[AVM_PLANE_U], dgd->widths[AVM_PLANE_U], WIENERNS_UV_BRD,
        ns_luma_stride);

    luma_virtual_buf = wienerns_copy_luma_with_virtual_lines(cm, &luma_virtual);
  }

  RestorationLineBuffers *rlbs = NULL;
  av2_alloc_restoration_line_buffers(cm, &rlbs);

  double *wienerns_tmpbuf;
  CHECK_MEM_ERROR(cm, wienerns_tmpbuf,
                  avm_malloc(WIENERNS_TMPBUF_SIZE * sizeof(*wienerns_tmpbuf)));

  RestSearchCtxt *rsc;
  CHECK_MEM_ERROR(cm, rsc, avm_malloc(sizeof(*rsc)));
  rsc->src = src;
  rsc->dst = &cpi->trial_frame_rst;
  rsc->cm = cm;
  rsc->x = x;
  rsc->rusi = rusi;
  rsc->rusi_bak = rusi_bak;
  rsc->sw_frame_filters_valid = 0;
  rsc->lpf_sf = &cpi->sf.lpf_sf;
  rsc->lc_sf = &cpi->sf.lc_sf;
  rsc->wienerns_stats = wienerns_stats;
  rsc->luma = luma_virtual;
  rsc->luma_buf = luma_virtual_buf;
  rsc->luma_stat = luma;
  rsc->luma_stat_buf = luma_buf;
  rsc->luma_stride = ns_luma_stride;
  rsc->rlbs = rlbs;
  rsc->wienerns_tmpbuf = wienerns_tmpbuf;
  rsc->unit_stack = unit_stack;
  rsc->unit_indices = unit_indices;
  rsc->stripe_buf = cm->lru_stripe_buf;
  rsc->workers = cpi->mt_info.workers;
  rsc->num_workers =
      cpi->sf.lpf_sf.enable_lr_mt ? AVMMAX(cpi->mt_info.num_workers, 1) : 1;
  // With BRU the search can raise errors, so it must run on one thread.
  assert(rsc->num_workers <= 1 || !cpi->oxcf.tool_cfg.enable_bru);
  CHECK_MEM_ERROR(cm, rsc->unit_errors,
                  avm_malloc(max_ru_count * sizeof(*rsc->unit_errors)));

  const int num_tiles = cm->tiles.rows * cm->tiles.cols;
  const int num_tile_workers = AVMMIN(rsc->num_workers, num_tiles);
  const LrSearchBufs *bufs =
      get_lr_search_bufs(cpi, rsc->num_workers, num_tile_workers, num_tiles);
  rsc->stats_scratch = bufs->stats_scratch;
  rsc->worker_stripe_bufs =
      rsc->num_workers > 1 ? bufs->worker_stripe_bufs : NULL;
  rsc->tile_workers = num_tile_workers > 1 ? bufs->tile_workers : NULL;
  rsc->num_tile_workers = num_tile_workers > 1 ? num_tile_workers : 0;
  rsc->tile_results = num_tile_workers > 1 ? bufs->tile_results : NULL;

  return rsc;
}

static void free_rst_search_context(RestSearchCtxt *rsc) {
  avm_free(rsc->unit_errors);
  avm_free(rsc->rusi);
  avm_free(rsc->rusi_bak);
  avm_free(rsc->luma_stat_buf);
  avm_free(rsc->luma_buf);
  av2_free_restoration_line_buffers(rsc->rlbs);
  avm_free(rsc->wienerns_tmpbuf);
  avm_vector_destroy(rsc->wienerns_stats);
  avm_free(rsc->wienerns_stats);
  avm_vector_destroy(rsc->unit_stack);
  avm_free(rsc->unit_stack);
  avm_vector_destroy(rsc->unit_indices);
  avm_free(rsc->unit_indices);
  avm_free(rsc);
}

void av2_pick_filter_restoration(const YV12_BUFFER_CONFIG *src, AV2_COMP *cpi) {
  AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &cpi->td.mb;
  const int is_mono = cm->seq_params.monochrome;

  assert(!cm->features.all_lossless);

  av2_fill_lr_rates(&x->mode_costs, x->e_mbd.tile_ctx);
  x->rdmult = cpi->rd.RDMULT;

  int ntiles[2];
  int max_ntile = 0;
  for (int is_uv = 0; is_uv <= (is_mono ? 0 : 1); ++is_uv) {
    cm->rst_info[is_uv].restoration_unit_size =
        cm->rst_info[is_uv].min_restoration_unit_size;
    av2_reset_restoration_struct(cm, &cm->rst_info[is_uv], is_uv);
    ntiles[is_uv] = rest_tiles_in_plane(cm, is_uv);
    max_ntile = AVMMAX(max_ntile, ntiles[is_uv]);
  }

  RestSearchCtxt *rsc = alloc_rst_search_context(cpi, src, max_ntile);
  // Scale x->rdmult for chroma Loop Restoration search on downscaled frames
  // while keeping luma restoration at base_rdmult and restoring x->rdmult.
  const int base_rdmult = cpi->rd.RDMULT;
  for (int plane = AVM_PLANE_Y; plane <= (is_mono ? AVM_PLANE_Y : AVM_PLANE_V);
       ++plane) {
    x->rdmult =
        av2_scale_resized_lpf_rdmult(cpi, base_rdmult, plane != AVM_PLANE_Y);
    search_plane_restoration(cpi, rsc, plane);
  }
  x->rdmult = base_rdmult;
  free_rst_search_context(rsc);
}
