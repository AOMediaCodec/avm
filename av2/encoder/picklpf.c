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

#include "config/avm_scale_rtcd.h"

#include "avm_dsp/avm_dsp_common.h"
#include "avm_dsp/psnr.h"
#include "avm_mem/avm_mem.h"
#include "avm_ports/mem.h"

#include "av2/common/av2_common_int.h"
#include "av2/common/av2_loopfilter.h"
#include "av2/common/quant_common.h"

#include "av2/encoder/aq_cyclicrefresh.h"
#include "av2/encoder/av2_quantize.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/ethread.h"
#include "av2/encoder/picklpf.h"

static void yv12_copy_plane(const YV12_BUFFER_CONFIG *src_bc,
                            YV12_BUFFER_CONFIG *dst_bc, int plane) {
  switch (plane) {
    case AVM_PLANE_Y: avm_yv12_copy_y(src_bc, dst_bc); break;
    case AVM_PLANE_U: avm_yv12_copy_u(src_bc, dst_bc); break;
    case AVM_PLANE_V: avm_yv12_copy_v(src_bc, dst_bc); break;
    default: assert(plane >= AVM_PLANE_Y && plane <= AVM_PLANE_V); break;
  }
}

// Get sse between frames of a plane over active regions.
static AVM_INLINE int64_t
get_sse_plane_active_region(AV2_COMMON *const cm, const YV12_BUFFER_CONFIG *a,
                            const YV12_BUFFER_CONFIG *b, int plane) {
  int64_t err;

  if (cm->bru.enabled) {
    err = avm_get_sse_plane_available(
        a, b, plane, cm->bru.active_mode_map, cm->bru.unit_cols,
        cm->bru.unit_cols, cm->bru.unit_rows,
        1 << (cm->bru.unit_mi_size_log2 + MI_SIZE_LOG2 -
              (plane != AVM_PLANE_Y ? a->subsampling_x : 0)),
        1 << (cm->bru.unit_mi_size_log2 + MI_SIZE_LOG2 -
              (plane != AVM_PLANE_Y ? a->subsampling_y : 0)));
  } else {
    err = avm_get_sse_plane(a, b, plane);
  }
  return err;
}

static int64_t try_filter_frame(const YV12_BUFFER_CONFIG *sd,
                                AV2_COMP *const cpi, int q_offset,
                                int side_offset, int partial_frame, int plane,
                                int dir) {
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  int num_workers = mt_info->num_workers;
  AV2_COMMON *const cm = &cpi->common;
  int64_t filt_err;

  // set base filters for use of av2_get_filter_level when searching for delta_q
  // and delta_side
  switch (plane) {
    case AVM_PLANE_Y:
      switch (dir) {
        case 2:  // BOTH_EDGES
          cm->lf.delta_q_luma[VERT_EDGE] = q_offset;
          cm->lf.delta_q_luma[HORZ_EDGE] = q_offset;
          cm->lf.delta_side_luma[VERT_EDGE] = side_offset;
          cm->lf.delta_side_luma[HORZ_EDGE] = side_offset;
          break;
        case HORZ_EDGE:
        case VERT_EDGE:
          cm->lf.delta_q_luma[dir] = q_offset;
          cm->lf.delta_side_luma[dir] = side_offset;
          break;
      }
      break;
    case AVM_PLANE_U:
      cm->lf.delta_q_u = q_offset;
      cm->lf.delta_side_u = side_offset;
      break;
    case AVM_PLANE_V:
      cm->lf.delta_q_v = q_offset;
      cm->lf.delta_side_v = side_offset;
      break;
    default: assert(plane >= AVM_PLANE_Y && plane <= AVM_PLANE_V); return -1;
  }

  if (num_workers > 1)
    av2_loop_filter_frame_mt(&cm->cur_frame->buf, cm, &cpi->td.mb.e_mbd, plane,
                             plane + 1, partial_frame, mt_info->workers,
                             num_workers, &mt_info->lf_row_sync);
  else
    av2_loop_filter_frame(&cm->cur_frame->buf, cm, &cpi->td.mb.e_mbd, plane,
                          plane + 1, partial_frame);

  filt_err = get_sse_plane_active_region(cm, sd, &cm->cur_frame->buf, plane);

  // Re-instate the unfiltered frame
  yv12_copy_plane(&cpi->last_frame_uf, &cm->cur_frame->buf, plane);

  return filt_err;
}

// Bits for one deblocking offset, as written by encode_loopfilter(): a flag,
// and the offset itself when it differs from the reference value.
static INLINE int get_df_offset_bits(const int offset, const int ref,
                                     const int df_par_bits) {
  return 1 + (offset != ref ? df_par_bits : 0);
}

// Bits for the luma offsets. The vertical offset is coded against 0 and the
// horizontal offset against the vertical one. Assumes both directions are on.
static INLINE int get_df_luma_offset_bits(const int vert_offset,
                                          const int horz_offset,
                                          const int df_par_bits) {
  return get_df_offset_bits(vert_offset, 0, df_par_bits) +
         get_df_offset_bits(horz_offset, vert_offset, df_par_bits);
}

static int search_filter_offsets(
    const YV12_BUFFER_CONFIG *sd, AV2_COMP *cpi, int partial_frame,
    const int last_frame_q_offsets[MAX_MB_PLANE][NUM_EDGE_DIRS],
    const int last_frame_side_offsets[MAX_MB_PLANE][NUM_EDGE_DIRS],
    double *best_cost_ret, int plane, int search_side_offset, int dir,
    int64_t *best_filter_sse, int64_t known_start_err) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *x = &cpi->td.mb;
  const uint8_t df_par_bits = cm->seq_params.df_par_bits_minus2 + 2;
  const int df_par_min_val = (-(1 << (df_par_bits - 1)));
  const int df_par_max_val = ((1 << (df_par_bits - 1)) - 1);
  const int min_filter_offset = df_par_min_val;
  const int max_filter_offset = df_par_max_val;
  int filt_direction = 0;
  int64_t best_err, start_err;
  int offset_best;
  int offsets[2];

  // Start the search at the previous frame filter level unless it is now out of
  // range.
  if (plane == AVM_PLANE_U || plane == AVM_PLANE_V) {
    offsets[0] = last_frame_q_offsets[plane][0];
    offsets[1] = last_frame_side_offsets[plane][0];
  } else {
    assert(plane == AVM_PLANE_Y);
    if (dir == 2) {  // BOTH_EDGES
      offsets[0] = (last_frame_q_offsets[plane][VERT_EDGE] +
                    last_frame_q_offsets[plane][HORZ_EDGE] + 1) >>
                   1;
      offsets[1] = (last_frame_side_offsets[plane][VERT_EDGE] +
                    last_frame_side_offsets[plane][HORZ_EDGE] + 1) >>
                   1;
    } else {
      assert(dir == VERT_EDGE || dir == HORZ_EDGE);
      offsets[0] = last_frame_q_offsets[plane][dir];
      offsets[1] = last_frame_side_offsets[plane][dir];
    }
  }

  int offset_mid =
      clamp(offsets[search_side_offset], min_filter_offset, max_filter_offset);
  int filter_step = DF_SEARCH_STEP_SIZE;

  // Sum squared error at each filter level
  int64_t ss_err[MAX_DF_OFFSETS + 1];
  memset(ss_err, 0xFF, sizeof(ss_err));  // Set each entry to -1

  if (known_start_err >= 0) {
    // The caller already evaluated this exact filter configuration, and
    // cpi->last_frame_uf already holds the unfiltered plane (every
    // try_filter_frame() call restores the plane from it).
    start_err = best_err = known_start_err;
  } else {
    yv12_copy_plane(&cm->cur_frame->buf, &cpi->last_frame_uf, plane);
    start_err = best_err = try_filter_frame(sd, cpi, offset_mid, offset_mid,
                                            partial_frame, plane, dir);
  }
  ss_err[offset_mid + ZERO_DF_OFFSET] = best_err;
  offset_best = offset_mid;

  while (filter_step > 0) {
    const int offset_high = AVMMIN(offset_mid + filter_step, max_filter_offset);
    const int offset_low = AVMMAX(offset_mid - filter_step, min_filter_offset);

    int64_t bias = 0;

    // yx, bias less for large block size
    if (cm->features.tx_mode != ONLY_4X4) bias >>= 1;

    if (filt_direction <= 0 && offset_low != offset_mid) {
      // Get Low filter error score
      if (ss_err[offset_low + ZERO_DF_OFFSET] < 0) {
        ss_err[offset_low + ZERO_DF_OFFSET] = try_filter_frame(
            sd, cpi, offset_low, offset_low, partial_frame, plane, dir);
      }
      // If value is close to the best so far then bias towards a lower loop
      // filter value.
      if (ss_err[offset_low + ZERO_DF_OFFSET] < (best_err + bias)) {
        // Was it actually better than the previous best?
        if (ss_err[offset_low + ZERO_DF_OFFSET] < best_err) {
          best_err = ss_err[offset_low + ZERO_DF_OFFSET];
        }
        offset_best = offset_low;
      }
    }

    // Now look at filt_high
    if (filt_direction >= 0 && offset_high != offset_mid) {
      if (ss_err[offset_high + ZERO_DF_OFFSET] < 0) {
        ss_err[offset_high + ZERO_DF_OFFSET] = try_filter_frame(
            sd, cpi, offset_high, offset_high, partial_frame, plane, dir);
      }
      // If value is significantly better than previous best, bias added against
      // raising filter value
      if (ss_err[offset_high + ZERO_DF_OFFSET] < (best_err - bias)) {
        best_err = ss_err[offset_high + ZERO_DF_OFFSET];
        offset_best = offset_high;
      }
    }

    // Half the step distance if the best filter value was the same as last time
    if (offset_best == offset_mid) {
      filter_step /= 2;
      filt_direction = 0;
    } else {
      filt_direction = (offset_best < offset_mid) ? -1 : 1;
      offset_mid = offset_best;
    }
  }

  // Update best error
  best_err = ss_err[offset_best + ZERO_DF_OFFSET];

  int best_bits = 0;
  int start_bits = 0;
  if (plane != AVM_PLANE_Y) {
    start_bits =
        get_df_offset_bits(offsets[search_side_offset], 0, df_par_bits);
    best_bits = get_df_offset_bits(offset_best, 0, df_par_bits);
  } else if (dir == 2) {
    // Both directions use the same offset.
    start_bits = get_df_luma_offset_bits(
        offsets[search_side_offset], offsets[search_side_offset], df_par_bits);
    best_bits = get_df_luma_offset_bits(offset_best, offset_best, df_par_bits);
  } else {
    // The other direction keeps its offset from the previous search.
    const int other = search_side_offset
                          ? last_frame_side_offsets[plane][1 - dir]
                          : last_frame_q_offsets[plane][1 - dir];
    if (dir == VERT_EDGE) {
      start_bits = get_df_luma_offset_bits(offsets[search_side_offset], other,
                                           df_par_bits);
      best_bits = get_df_luma_offset_bits(offset_best, other, df_par_bits);
    } else {
      start_bits = get_df_luma_offset_bits(other, offsets[search_side_offset],
                                           df_par_bits);
      best_bits = get_df_luma_offset_bits(other, offset_best, df_par_bits);
    }
  }

  // The distortion here is the plain SSE, not SSE << 4 as RDCOST expects, so
  // the rate is scaled down by 16 to keep the same balance.
  const int best_rate = av2_cost_literal(best_bits) >> 4;
  const int start_rate = av2_cost_literal(start_bits) >> 4;
  double best_cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      x->rdmult, best_rate, best_err, cm->seq_params.bit_depth);
  double start_cost = RDCOST_DBL_WITH_NATIVE_BD_DIST(
      x->rdmult, start_rate, start_err, cm->seq_params.bit_depth);

  if (best_cost_ret) *best_cost_ret = AVMMIN(best_cost, start_cost);
  if (best_filter_sse) {
    *best_filter_sse = best_cost < start_cost ? best_err : start_err;
  }

  return best_cost < start_cost ? offset_best : offsets[search_side_offset];
}

static AVM_INLINE int is_filter_valid(int qindex, int delta_q, int delta_side,
                                      int bit_depth) {
  return df_quant_from_qindex(qindex + delta_q * DF_DELTA_SCALE, bit_depth) &&
         df_side_from_qindex(qindex + delta_side * DF_DELTA_SCALE, bit_depth);
}

void av2_pick_filter_level(const YV12_BUFFER_CONFIG *sd, AV2_COMP *cpi,
                           LPF_PICK_METHOD method) {
  AV2_COMMON *const cm = &cpi->common;
  const int num_planes = av2_num_planes(cm);
  struct loopfilter *const lf = &cm->lf;

  cpi->td.mb.rdmult = cpi->rd.RDMULT;

  if (cpi->sf.lpf_sf.skip_lpf_on_low_sad_screen && !frame_is_intra_only(cm) &&
      cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ &&
      cpi->cyclic_refresh != NULL && cpi->sf.rt_sf.check_scene_detection &&
      cpi->src_sad_blk_64x64 != NULL) {
    const CYCLIC_REFRESH *const cr = cpi->cyclic_refresh;
    const int qindex = cm->quant_params.base_qindex;
    // cpi->rc.frame_source_sad is already normalized to the 8-bit domain by
    // cpi->fn_ptr[BLOCK_64X64].sdf (MAKE_BFP_SAD_WRAPPER).
    if ((cpi->rc.frames_since_key > 30 && cr->percent_refresh > 0 &&
         cr->counter_encode_maxq_scene_change > 300 / cr->percent_refresh &&
         cpi->rc.frame_source_sad < 1000 &&
         qindex < 7 * (cpi->rc.worst_quality >> 3)) ||
        (!cpi->rc.high_source_sad && cpi->rc.frame_source_sad < 50000 &&
         qindex < cpi->rc.worst_quality)) {
      method = LPF_PICK_MINIMAL_LPF;
    }
  }

  if (method == LPF_PICK_MINIMAL_LPF) {
    lf->apply_deblocking_filter[VERT_EDGE] = 0;
    lf->apply_deblocking_filter[HORZ_EDGE] = 0;
    lf->apply_deblocking_filter_u = lf->apply_deblocking_filter_v = 0;
  } else if (method >= LPF_PICK_FROM_Q) {
    // TODO(chengchen): retrain the model for Y, U, V filter levels
    lf->apply_deblocking_filter[VERT_EDGE] = 1;
    lf->apply_deblocking_filter[HORZ_EDGE] = 1;
    if (num_planes > 1) {
      lf->apply_deblocking_filter_u = lf->apply_deblocking_filter_v = 1;
    } else {
      lf->apply_deblocking_filter_u = lf->apply_deblocking_filter_v = 0;
    }
    lf->delta_q_luma[VERT_EDGE] = 0;
    lf->delta_q_luma[HORZ_EDGE] = 0;
    lf->delta_q_u = 0;
    lf->delta_q_v = 0;
    lf->delta_side_luma[VERT_EDGE] = 0;
    lf->delta_side_luma[HORZ_EDGE] = 0;
    lf->delta_side_u = 0;
    lf->delta_side_v = 0;
  } else {
    const int bit_depth = cm->seq_params.bit_depth;
    const int base_qindex = cm->quant_params.base_qindex;
    double no_deblocking_cost[MAX_MB_PLANE] = { DBL_MAX, DBL_MAX, DBL_MAX };
    int64_t zero_filter_sse[MAX_MB_PLANE] = { 0 };
    int64_t best_filter_sse[MAX_MB_PLANE] = { 0 };

    int64_t no_deblocking_sse =
        get_sse_plane_active_region(cm, sd, &cm->cur_frame->buf, AVM_PLANE_Y);
    zero_filter_sse[AVM_PLANE_Y] = no_deblocking_sse;
    no_deblocking_cost[AVM_PLANE_Y] = RDCOST_DBL_WITH_NATIVE_BD_DIST(
        cpi->td.mb.rdmult, 0, no_deblocking_sse, bit_depth);

    // To make sure the df filters are run
    lf->apply_deblocking_filter[VERT_EDGE] = 1;
    lf->apply_deblocking_filter[HORZ_EDGE] = 1;
    if (num_planes > 1) {
      lf->apply_deblocking_filter_u = lf->apply_deblocking_filter_v = 1;
    } else {
      lf->apply_deblocking_filter_u = lf->apply_deblocking_filter_v = 0;
    }
    // TODO(anyone): What are good initial levels for keyframes?
    lf->delta_q_luma[VERT_EDGE] = 0;
    lf->delta_q_luma[HORZ_EDGE] = 0;
    lf->delta_q_u = 0;
    lf->delta_q_v = 0;
    lf->delta_side_luma[VERT_EDGE] = 0;
    lf->delta_side_luma[HORZ_EDGE] = 0;
    lf->delta_side_u = 0;
    lf->delta_side_v = 0;

    const int search_side_offset = 1;
    int best_single_delta_q[NUM_EDGE_DIRS] = { 0 };
    int best_single_delta_side[NUM_EDGE_DIRS] = { 0 };
    int last_frame_delta_q[MAX_MB_PLANE][NUM_EDGE_DIRS] = { { 0 } };
    int last_frame_delta_side[MAX_MB_PLANE][NUM_EDGE_DIRS] = { { 0 } };
    double best_single_cost = DBL_MAX;
    double best_dual_cost = DBL_MAX;
    int64_t best_single_sse = 0;
    int64_t best_dual_sse = 0;

    // luma
    // both directions same offset
    int offset = search_filter_offsets(
        sd, cpi, method == LPF_PICK_FROM_SUBIMAGE, last_frame_delta_q,
        last_frame_delta_side, &best_single_cost, AVM_PLANE_Y,
        search_side_offset, /*dir=*/2, &best_single_sse,
        /*known_start_err=*/-1);
    for (EDGE_DIR dir = VERT_EDGE; dir < NUM_EDGE_DIRS; ++dir) {
      last_frame_delta_side[AVM_PLANE_Y][dir] = offset;
      lf->delta_side_luma[dir] = offset;

      last_frame_delta_q[AVM_PLANE_Y][dir] = offset;
      lf->delta_q_luma[dir] = offset;

      best_single_delta_side[dir] = offset;
      best_single_delta_q[dir] = offset;
    }
    // both directions different offset
    for (EDGE_DIR dir = VERT_EDGE; dir < NUM_EDGE_DIRS; ++dir) {
      // The starting state of this search (this direction at the offset
      // chosen so far for it, and the other direction at its current
      // offset) is the final state of the previous search, whose SSE is
      // known: best_single_sse for VERT_EDGE, best_dual_sse for HORZ_EDGE.
      const int64_t known_start_err =
          (dir == VERT_EDGE) ? best_single_sse : best_dual_sse;
      offset = search_filter_offsets(
          sd, cpi, method == LPF_PICK_FROM_SUBIMAGE, last_frame_delta_q,
          last_frame_delta_side, &best_dual_cost, AVM_PLANE_Y,
          search_side_offset, dir, &best_dual_sse, known_start_err);
      last_frame_delta_side[AVM_PLANE_Y][dir] = offset;
      lf->delta_side_luma[dir] = offset;

      last_frame_delta_q[AVM_PLANE_Y][dir] = offset;
      lf->delta_q_luma[dir] = offset;
    }
    if (no_deblocking_cost[AVM_PLANE_Y] <
        AVMMIN(best_single_cost, best_dual_cost)) {
      for (EDGE_DIR dir = VERT_EDGE; dir < NUM_EDGE_DIRS; ++dir) {
        lf->apply_deblocking_filter[dir] = 0;
        lf->delta_q_luma[dir] = 0;
        lf->delta_side_luma[dir] = 0;
      }
      best_filter_sse[AVM_PLANE_Y] = zero_filter_sse[AVM_PLANE_Y];
    } else if (best_single_cost < best_dual_cost) {
      for (EDGE_DIR dir = VERT_EDGE; dir < NUM_EDGE_DIRS; ++dir) {
        last_frame_delta_q[AVM_PLANE_Y][dir] = best_single_delta_q[dir];
        lf->delta_q_luma[dir] = best_single_delta_q[dir];
        last_frame_delta_side[AVM_PLANE_Y][dir] = best_single_delta_side[dir];
        lf->delta_side_luma[dir] = best_single_delta_side[dir];
      }
      best_filter_sse[AVM_PLANE_Y] = best_single_sse;
    } else {
      best_filter_sse[AVM_PLANE_Y] = best_dual_sse;
    }
    // Switch off filters if offsets are zero.
    for (EDGE_DIR dir = VERT_EDGE; dir < NUM_EDGE_DIRS; ++dir) {
      if (!is_filter_valid(base_qindex, cm->lf.delta_q_luma[dir],
                           cm->lf.delta_side_luma[dir], bit_depth)) {
        lf->apply_deblocking_filter[dir] = 0;
        cm->lf.delta_q_luma[dir] = 0;
        cm->lf.delta_side_luma[dir] = 0;
      }
    }
    if (lf->apply_deblocking_filter[VERT_EDGE] == 0 &&
        lf->apply_deblocking_filter[HORZ_EDGE] == 0) {
      best_filter_sse[AVM_PLANE_Y] = zero_filter_sse[AVM_PLANE_Y];
    }

    // chroma
    if (num_planes > 1 && (lf->apply_deblocking_filter[VERT_EDGE] != 0 ||
                           lf->apply_deblocking_filter[HORZ_EDGE] != 0)) {
      const int dir = 2;
      double best_cost[MAX_MB_PLANE] = { DBL_MAX, DBL_MAX, DBL_MAX };
      int *apply_filter[MAX_MB_PLANE] = { NULL, &lf->apply_deblocking_filter_u,
                                          &lf->apply_deblocking_filter_v };
      int *delta_q[MAX_MB_PLANE] = { NULL, &lf->delta_q_u, &lf->delta_q_v };
      int *delta_side[MAX_MB_PLANE] = { NULL, &lf->delta_side_u,
                                        &lf->delta_side_v };

      // Scale chroma deblocking RD multiplier by resized pixel-area ratio and
      // restore shared td.mb.rdmult afterward so subsequent stages stay intact.
      const int saved_rdmult = cpi->td.mb.rdmult;
      cpi->td.mb.rdmult =
          av2_scale_resized_lpf_rdmult(cpi, saved_rdmult, /*is_uv=*/1);
      for (int plane = AVM_PLANE_U; plane < num_planes; ++plane) {
        no_deblocking_sse =
            get_sse_plane_active_region(cm, sd, &cm->cur_frame->buf, plane);
        zero_filter_sse[plane] = no_deblocking_sse;
        no_deblocking_cost[plane] = RDCOST_DBL_WITH_NATIVE_BD_DIST(
            cpi->td.mb.rdmult, 0, no_deblocking_sse, bit_depth);
        for (int pass = 0; pass < 2; ++pass) {
          // Pass 1 starts from the offset returned by pass 0, whose SSE is
          // already in best_filter_sse[plane].
          const int64_t known_start_err =
              (pass == 0) ? -1 : best_filter_sse[plane];
          offset = search_filter_offsets(
              sd, cpi, method == LPF_PICK_FROM_SUBIMAGE, last_frame_delta_q,
              last_frame_delta_side, &best_cost[plane], plane,
              search_side_offset, dir, &best_filter_sse[plane],
              known_start_err);
          last_frame_delta_side[plane][0] = offset;
          *delta_side[plane] = offset;
          last_frame_delta_q[plane][0] = offset;
          *delta_q[plane] = offset;
        }
        int chroma_offset =
            (plane == AVM_PLANE_U ? cm->quant_params.u_ac_delta_q
                                  : cm->quant_params.v_ac_delta_q) +
            cm->seq_params.base_uv_ac_delta_q;
        if ((no_deblocking_cost[plane] < best_cost[plane]) ||
            !is_filter_valid(base_qindex + chroma_offset, *delta_q[plane],
                             *delta_side[plane], bit_depth)) {
          *apply_filter[plane] = 0;
          *delta_q[plane] = 0;
          *delta_side[plane] = 0;
          best_filter_sse[plane] = zero_filter_sse[plane];
        }
      }
      cpi->td.mb.rdmult = saved_rdmult;
    } else {
      lf->apply_deblocking_filter_u = 0;
      lf->apply_deblocking_filter_v = 0;
      cm->lf.delta_q_u = 0;
      cm->lf.delta_side_u = 0;
      cm->lf.delta_q_v = 0;
      cm->lf.delta_side_v = 0;
    }

    if ((lf->apply_deblocking_filter[VERT_EDGE] != 0 ||
         lf->apply_deblocking_filter[HORZ_EDGE] != 0) &&
        cpi->sf.lc_sf.skip_loop_filter_based_on_error > 0) {
      const double pct_improvement_thresh = 2.0;
      bool reset_filter_level = true;

      // Calculate the percentage improvement in SSE for each plane. This
      // measures the relative reduction in error when applying the filter
      // compared to no filtering.
      for (int plane = 0; plane < num_planes; plane++) {
        if (zero_filter_sse[plane] > 0) {
          const double pct_improvement_sse =
              ((zero_filter_sse[plane] - best_filter_sse[plane]) * 100.0) /
              zero_filter_sse[plane];
          reset_filter_level &= pct_improvement_sse < pct_improvement_thresh;
        }
      }

      if (reset_filter_level) {
        for (EDGE_DIR dir = VERT_EDGE; dir < NUM_EDGE_DIRS; ++dir) {
          lf->apply_deblocking_filter[dir] = 0;
          cm->lf.delta_q_luma[dir] = 0;
          cm->lf.delta_side_luma[dir] = 0;
        }
        lf->apply_deblocking_filter_u = 0;
        lf->apply_deblocking_filter_v = 0;
        cm->lf.delta_q_u = 0;
        cm->lf.delta_side_u = 0;
        cm->lf.delta_q_v = 0;
        cm->lf.delta_side_v = 0;
      }
    }
  }
}

static AVM_INLINE double get_tip_frame_filter_cost(
    AV2_COMP *const cpi, const YV12_BUFFER_CONFIG *sd,
    const YV12_BUFFER_CONFIG *tip, int bits, int rdmult, int bit_depth,
    int num_planes) {
  // The SSE of the luma plane, as avm_get_sse_plane().
  int64_t filter_sse = av2_enc_tip_sse(cpi, sd, tip, 0 /* include_chroma */);

  for (int plane = AVM_PLANE_U; plane < num_planes; ++plane) {
    filter_sse += avm_get_sse_plane(sd, tip, plane);
  }
  const int rate = av2_cost_literal(bits) >> 4;
  double filter_cost =
      RDCOST_DBL_WITH_NATIVE_BD_DIST(rdmult, rate, filter_sse, bit_depth);
  return filter_cost;
}

// Try deblocking filter on TIP frame with a given filter strength.
static double try_filter_tip_frame(AV2_COMP *const cpi, int tip_delta,
                                   int num_planes) {
  AV2_COMMON *const cm = &cpi->common;
  ThreadData *const td = &cpi->td;
  YV12_BUFFER_CONFIG *tip_frame_buf = &cm->tip_ref.tip_frame->buf;

  cm->lf.apply_deblocking_filter_tip = 1;
  cm->lf.tip_delta = tip_delta;
  init_tip_lf_parameter(cm, AVM_PLANE_Y, num_planes);
  av2_enc_loop_filter_tip_frame(cpi, AVM_PLANE_Y, num_planes);

  double filter_cost = get_tip_frame_filter_cost(
      cpi, cpi->source, tip_frame_buf, /*bits=*/3, td->mb.rdmult,
      cm->seq_params.bit_depth, num_planes);

  // Re-instate the unfiltered frame
  for (int plane = AVM_PLANE_Y; plane < num_planes; ++plane) {
    yv12_copy_plane(&cpi->last_frame_uf, tip_frame_buf, plane);
  }
  return filter_cost;
}

// Search deblocking filter strength for TIP frame
void search_tip_filter_level(AV2_COMP *cpi, struct AV2Common *cm) {
  YV12_BUFFER_CONFIG *tip_frame_buf = &cm->tip_ref.tip_frame->buf;
  const int num_planes = av2_num_planes(cm);

  cpi->td.mb.rdmult = cpi->rd.RDMULT;

  for (int plane = AVM_PLANE_Y; plane < num_planes; ++plane) {
    yv12_copy_plane(tip_frame_buf, &cpi->last_frame_uf, plane);
  }

  // unfiltered cost
  double unfilter_cost = get_tip_frame_filter_cost(
      cpi, cpi->source, tip_frame_buf, /*bits=*/1, cpi->td.mb.rdmult,
      cm->seq_params.bit_depth, num_planes);

  // filtered cost
  double best_filter_cost =
      try_filter_tip_frame(cpi, /*tip_delta=*/0, num_planes);

  cm->lf.apply_deblocking_filter_tip = best_filter_cost < unfilter_cost;
}
