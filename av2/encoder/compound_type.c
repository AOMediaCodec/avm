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

#include "avm_ports/mem.h"

#include "av2/common/pred_common.h"
#include "av2/encoder/compound_type.h"
#include "av2/encoder/encoder_alloc.h"
#include "av2/encoder/model_rd.h"
#include "av2/encoder/motion_search_facade.h"
#include "av2/encoder/rdopt_utils.h"
#include "av2/encoder/reconinter_enc.h"
#include "av2/encoder/tx_search.h"

typedef int64_t (*pick_interinter_mask_type)(
    const AV2_COMP *const cpi, MACROBLOCK *x, const BLOCK_SIZE bsize,
    const uint16_t *const p0, const uint16_t *const p1,
    const int16_t *const residual1, const int16_t *const diff10,
    const WedgeCandidates *const cands, uint64_t *best_sse);

static AVM_INLINE bool enable_wedge_search(MACROBLOCK *const x,
                                           const AV2_COMP *const cpi) {
  // Enable wedge search if source variance is above the threshold.
  return x->source_variance > cpi->sf.inter_sf.disable_wedge_search_var_thresh;
}

static AVM_INLINE bool enable_wedge_interinter_search(
    MACROBLOCK *const x, const AV2_COMP *const cpi) {
  return enable_wedge_search(x, cpi) &&
         cpi->oxcf.comp_type_cfg.enable_interinter_wedge &&
         !cpi->sf.inter_sf.disable_interinter_wedge;
}

static AVM_INLINE bool enable_wedge_interintra_search(
    MACROBLOCK *const x, const AV2_COMP *const cpi) {
  return enable_wedge_search(x, cpi) &&
         cpi->oxcf.comp_type_cfg.enable_interintra_wedge;
}

static int get_wedge_cost(const int8_t wedge_index, const MACROBLOCK *const x) {
  assert(wedge_index >= 0 && wedge_index < MAX_WEDGE_TYPES);
  const int wedge_angle = wedge_index_2_angle[wedge_index];
  const int wedge_dist = wedge_index_2_dist[wedge_index];
  const int wedge_quad = (wedge_angle / QUAD_WEDGE_ANGLES);
  const int wedge_angle_in_quad = (wedge_angle % QUAD_WEDGE_ANGLES);
  int wedge_cost = x->mode_costs.wedge_quad_cost[wedge_quad];
  wedge_cost += x->mode_costs.wedge_angle_cost[wedge_quad][wedge_angle_in_quad];
  if ((wedge_angle >= H_WEDGE_ANGLES) ||
      (wedge_angle == WEDGE_90 || wedge_angle == WEDGE_0)) {
    assert(wedge_dist != 0);
    wedge_cost += x->mode_costs.wedge_dist_cost2[wedge_dist - 1];
  } else {
    wedge_cost += x->mode_costs.wedge_dist_cost[wedge_dist];
  }
  return wedge_cost;
}

enum {
  WEDGE_SIGN_SEARCH_BOTH = 0,
  WEDGE_SIGN_FIXED = 1,
  // Per-mask SIMD delta-squares dot product sign selection.
  WEDGE_SIGN_DELTA_SQUARES = 2,
};

// Choose the best wedge index and sign.
// - sign_mode controls whether both signs, a fixed caller sign, or per-mask
// SIMD delta-squares sign selection are evaluated.
// - With candidates (cands->num > 0) and no fixed sign, only cand->cand masks
// are evaluated.
static int64_t pick_wedge(const AV2_COMP *const cpi, const MACROBLOCK *const x,
                          BLOCK_SIZE bsize, const int16_t *const residual1,
                          const int16_t *const diff10, int sign_mode,
                          const WedgeCandidates *const cands,
                          int8_t *const best_wedge_sign,
                          int8_t *const best_wedge_index,
                          int8_t *const best_boundary_index,
                          uint64_t *best_sse) {
  const MACROBLOCKD *const xd = &x->e_mbd;
  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  const int N = bw * bh;
  assert(N >= 64);
  assert(IMPLIES(sign_mode == WEDGE_SIGN_FIXED, *best_wedge_sign >= 0));
  const int8_t wedge_types = get_wedge_types_lookup(bsize);
  assert(wedge_types > 0);
  const int bd_round = (xd->bd - 8) * 2;
  const int k = get_wedge_boundary_type(bsize);
  const int use_cand =
      cands != NULL && cands->num > 0 && sign_mode != WEDGE_SIGN_FIXED;
  const uint8_t *const cand = use_cand ? cands->cand : NULL;

  uint64_t eval_sse[2 * MAX_WEDGE_TYPES];
  int8_t eval_idx[2 * MAX_WEDGE_TYPES];
  int8_t eval_sign[2 * MAX_WEDGE_TYPES];
  eval_sse[0] = 0;
  eval_idx[0] = 0;
  eval_sign[0] = 0;
  int num_eval = 0;
  uint64_t min_sse = UINT64_MAX;
  int min_sse_ord = 0;

  if (use_cand) {
    const int num_iter = cands->num;
    for (int base = 0; base < num_iter; base += 4) {
      const int cnt = AVMMIN(4, num_iter - base);
      const uint8_t *masks[4];
      uint64_t sse4[4];
      for (int j = 0; j < cnt; ++j) {
        const int8_t idx = (int8_t)(cand[base + j] >> 1);
        const int8_t sign = (int8_t)(cand[base + j] & 1);
        eval_idx[base + j] = idx;
        eval_sign[base + j] = sign;
        masks[j] = av2_get_all_contiguous_soft_mask(idx, sign, bsize, k);
      }
      for (int j = cnt; j < 4; ++j) masks[j] = masks[0];
      av2_wedge_sse_from_residuals_x4(residual1, diff10, masks, N, sse4);
      for (int j = 0; j < cnt; ++j) {
        const uint64_t sse = ROUND_POWER_OF_TWO(sse4[j], bd_round);
        const int ord = base + j;
        eval_sse[ord] = sse;
        if (sse < min_sse) {
          min_sse = sse;
          min_sse_ord = ord;
        }
      }
    }
    num_eval = num_iter;
  } else if (sign_mode == WEDGE_SIGN_FIXED) {
    const int8_t fixed_sign = *best_wedge_sign;
    for (int base = 0; base < wedge_types; base += 4) {
      const int cnt = AVMMIN(4, wedge_types - base);
      const uint8_t *masks[4];
      uint64_t sse4[4];
      for (int j = 0; j < cnt; ++j) {
        const int8_t idx = (int8_t)(base + j);
        eval_idx[base + j] = idx;
        eval_sign[base + j] = fixed_sign;
        masks[j] = av2_get_all_contiguous_soft_mask(idx, fixed_sign, bsize, k);
      }
      for (int j = cnt; j < 4; ++j) masks[j] = masks[0];
      av2_wedge_sse_from_residuals_x4(residual1, diff10, masks, N, sse4);
      for (int j = 0; j < cnt; ++j) {
        const uint64_t sse = ROUND_POWER_OF_TWO(sse4[j], bd_round);
        const int ord = base + j;
        eval_sse[ord] = sse;
        if (sse < min_sse) {
          min_sse = sse;
          min_sse_ord = ord;
        }
      }
    }
    num_eval = wedge_types;
  } else if (sign_mode == WEDGE_SIGN_DELTA_SQUARES) {
    // Both mask polarities (m vs 64 - m) carry the same signaling rate, so the
    // lower-SSE sign always wins: sum(m * (r0^2 - r1^2)) > 32 * sum(r0^2 -
    // r1^2).
    DECLARE_ALIGNED(32, int16_t, ds[MAX_SB_SQUARE]);
    const int64_t ds_sum =
        av2_wedge_init_delta_squares(ds, residual1, diff10, N, xd->bd);
    const int64_t ds_limit = ds_sum * (1 << (WEDGE_WEIGHT_BITS - 1));
    for (int base = 0; base < wedge_types; base += 4) {
      const int cnt = AVMMIN(4, wedge_types - base);
      const uint8_t *masks0[4];
      const uint8_t *chosen[4];
      int8_t signs4[4];
      uint64_t sse4[4];
      for (int j = 0; j < cnt; ++j) {
        masks0[j] =
            av2_get_all_contiguous_soft_mask((int8_t)(base + j), 0, bsize, k);
      }
      for (int j = cnt; j < 4; ++j) masks0[j] = masks0[0];
      av2_wedge_sign_from_residuals_x4(ds, masks0, N, ds_limit, signs4);
      for (int j = 0; j < cnt; ++j) {
        const int8_t idx = (int8_t)(base + j);
        const int8_t sign = signs4[j];
        eval_idx[base + j] = idx;
        eval_sign[base + j] = sign;
        chosen[j] = sign ? av2_get_all_contiguous_soft_mask(idx, 1, bsize, k)
                         : masks0[j];
      }
      for (int j = cnt; j < 4; ++j) chosen[j] = chosen[0];
      av2_wedge_sse_from_residuals_x4(residual1, diff10, chosen, N, sse4);
      for (int j = 0; j < cnt; ++j) {
        const uint64_t sse = ROUND_POWER_OF_TWO(sse4[j], bd_round);
        const int ord = base + j;
        eval_sse[ord] = sse;
        if (sse < min_sse) {
          min_sse = sse;
          min_sse_ord = ord;
        }
      }
    }
    num_eval = wedge_types;
  } else {
    // WEDGE_SIGN_SEARCH_BOTH: evaluate 2 base masks and both polarities per
    // pass.
    for (int base = 0; base < wedge_types; base += 2) {
      const uint8_t *const m0 =
          av2_get_all_contiguous_soft_mask((int8_t)base, 0, bsize, k);
      const int has_m1 = (base + 1 < wedge_types);
      const uint8_t *const m1 = has_m1 ? av2_get_all_contiguous_soft_mask(
                                             (int8_t)(base + 1), 0, bsize, k)
                                       : m0;
      uint64_t sse4[4];
      av2_wedge_sse_from_residuals_x2_both_signs(residual1, diff10, m0, m1, N,
                                                 sse4);
      const int pairs = has_m1 ? 4 : 2;
      for (int j = 0; j < pairs; ++j) {
        const uint64_t sse = ROUND_POWER_OF_TWO(sse4[j], bd_round);
        const int ord = 2 * base + j;
        eval_idx[ord] = (int8_t)(base + (j >> 1));
        eval_sign[ord] = (int8_t)(j & 1);
        eval_sse[ord] = sse;
        if (sse < min_sse) {
          min_sse = sse;
          min_sse_ord = ord;
        }
      }
    }
    num_eval = 2 * wedge_types;
  }

  assert(num_eval > 0);
  // Evaluate min-SSE candidate first to establish a tight best_rd upper bound
  // for exact per-interval curvfit lower-bound pruning of remaining masks.
  int rate;
  int64_t dist;
  const int rdmult = x->rdmult;
  model_rd_sse_fn[MODELRD_TYPE_MASKED_COMPOUND](
      cpi, x, bsize, 0, eval_sse[min_sse_ord], N, &rate, &dist);
  int best_wedge_cost = get_wedge_cost(eval_idx[min_sse_ord], x);
  int64_t best_rd = RDCOST(rdmult, rate + best_wedge_cost, dist);
  int best_ord = min_sse_ord;
  *best_wedge_index = eval_idx[min_sse_ord];
  *best_wedge_sign = eval_sign[min_sse_ord];
  *best_boundary_index = (int8_t)k;
  *best_sse = eval_sse[min_sse_ord];

  uint64_t last_sse = eval_sse[min_sse_ord];
  int last_rate = rate;
  int64_t last_dist = dist;

  const int dequant_shift = xd->bd - 5;
  const int qstep =
      AVMMAX(ROUND_POWER_OF_TWO(x->plane[0].dequant_QTX[1], QUANT_TABLE_BITS) >>
                 dequant_shift,
             1);
  const double N_qstepsqr = (double)N * (double)qstep * (double)qstep;
  const uint64_t sse_dcat_thresh = (uint64_t)N << 4;
  const int rcat = av2_model_rd_curvfit_rcat(bsize);
  const uint64_t kSqrt2Mant = 0x6A09E667F3BCDULL;

  for (int ord = 0; ord < num_eval; ++ord) {
    if (ord == min_sse_ord) continue;
    const uint64_t sse = eval_sse[ord];
    const int wedge_cost = get_wedge_cost(eval_idx[ord], x);

    if (sse == 0) {
      rate = 0;
      dist = 0;
    } else if (sse == last_sse) {
      rate = last_rate;
      dist = last_dist;
    } else if (MODELRD_TYPE_MASKED_COMPOUND == MODELRD_CURVFIT) {
      const double ratio = (double)sse / N_qstepsqr;
      uint64_t bits;
      memcpy(&bits, &ratio, sizeof(bits));
      const int exp2 = (int)((bits >> 52) & 0x7FF) - 1023;
      const uint64_t mant = bits & ((1ULL << 52) - 1);
      const int near_boundary =
          (mant <= 64) || (mant >= ((1ULL << 52) - 64)) ||
          (mant >= kSqrt2Mant - 64 && mant <= kSqrt2Mant + 64);
      const int xi_raw = 2 * exp2 + (mant >= kSqrt2Mant) + 31;

      if (xi_raw <= 7 || (xi_raw == 8 && !near_boundary)) {
        // interp_rgrid_curv[rcat][0..10] == 0.0 identically -> rate_i == 0.
        rate = 0;
        dist = (int64_t)(sse << 4);
      } else {
        if (!near_boundary) {
          const int xi = xi_raw < 1 ? 1 : (xi_raw > 62 ? 62 : xi_raw);
          const int dcat = (sse > sse_dcat_thresh);
          const int rate_lb = (int)(av2_curvfit_rate_min[rcat][xi] * (double)N);
          const int64_t dist_lb =
              (int64_t)(av2_curvfit_dist_min[dcat][xi] * (double)sse);
          const int64_t rd_nonskip_lb =
              RDCOST(rdmult, rate_lb + wedge_cost, dist_lb);
          const int64_t rd_skip =
              RDCOST(rdmult, wedge_cost, (int64_t)(sse << 4));
          const int64_t rd_lb = AVMMIN(rd_nonskip_lb, rd_skip);
          if (rd_lb > best_rd || (rd_lb == best_rd && ord > best_ord)) {
            continue;
          }
        }
        model_rd_sse_fn[MODELRD_TYPE_MASKED_COMPOUND](cpi, x, bsize, 0, sse, N,
                                                      &rate, &dist);
        last_sse = sse;
        last_rate = rate;
        last_dist = dist;
      }
    } else {
      model_rd_sse_fn[MODELRD_TYPE_MASKED_COMPOUND](cpi, x, bsize, 0, sse, N,
                                                    &rate, &dist);
      last_sse = sse;
      last_rate = rate;
      last_dist = dist;
    }

    const int64_t rd = RDCOST(rdmult, rate + wedge_cost, dist);
    if (rd < best_rd || (rd == best_rd && ord < best_ord)) {
      *best_wedge_index = eval_idx[ord];
      *best_wedge_sign = eval_sign[ord];
      *best_boundary_index = (int8_t)k;
      best_rd = rd;
      best_ord = ord;
      best_wedge_cost = wedge_cost;
      *best_sse = sse;
    }
  }

  return best_rd - RDCOST(rdmult, best_wedge_cost, 0);
}

static int64_t pick_interinter_wedge(
    const AV2_COMP *const cpi, MACROBLOCK *const x, const BLOCK_SIZE bsize,
    const uint16_t *const p0, const uint16_t *const p1,
    const int16_t *const residual1, const int16_t *const diff10,
    const WedgeCandidates *const cands, uint64_t *best_sse) {
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  (void)p0;
  (void)p1;

  int8_t wedge_index = -1;
  int8_t boundary_index = -1;
  int8_t wedge_sign = -1;

  assert(is_interinter_compound_used(COMPOUND_WEDGE, bsize));
  assert(cpi->common.seq_params.enable_masked_compound);

  const int sign_mode = cpi->sf.inter_sf.fast_wedge_sign_estimate
                            ? WEDGE_SIGN_DELTA_SQUARES
                            : WEDGE_SIGN_SEARCH_BOTH;

  const int64_t rd =
      pick_wedge(cpi, x, bsize, residual1, diff10, sign_mode, cands,
                 &wedge_sign, &wedge_index, &boundary_index, best_sse);

  mbmi->interinter_comp.wedge_sign = wedge_sign;
  mbmi->interinter_comp.wedge_index = wedge_index;
  mbmi->interinter_comp.wedge_boundary_index = boundary_index;
  return rd;
}

static int64_t pick_interinter_seg(
    const AV2_COMP *const cpi, MACROBLOCK *const x, const BLOCK_SIZE bsize,
    const uint16_t *const p0, const uint16_t *const p1,
    const int16_t *const residual1, const int16_t *const diff10,
    const WedgeCandidates *const cands, uint64_t *best_sse) {
  (void)cands;
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  const int N = 1 << num_pels_log2_lookup[bsize];
  int rate;
  int64_t dist;
  DIFFWTD_MASK_TYPE cur_mask_type;
  int64_t best_rd = INT64_MAX;
  DIFFWTD_MASK_TYPE best_mask_type = 0;
  const int bd_round = (xd->bd - 8) * 2;
  DECLARE_ALIGNED(16, uint8_t, seg_mask[MAX_SB_SQUARE]);
  uint8_t *tmp_mask[2] = { xd->seg_mask, seg_mask };
  // Try each mask type and its inverse.
  for (cur_mask_type = 0; cur_mask_type < DIFFWTD_MASK_TYPES; ++cur_mask_type) {
    av2_build_compound_diffwtd_mask_highbd(
        tmp_mask[cur_mask_type], cur_mask_type, p0, bw, p1, bw, bh, bw, xd->bd);

    // Compute rd cost.
    uint64_t sse = av2_wedge_sse_from_residuals(residual1, diff10,
                                                tmp_mask[cur_mask_type], N);
    sse = ROUND_POWER_OF_TWO(sse, bd_round);

    model_rd_sse_fn[MODELRD_TYPE_MASKED_COMPOUND](cpi, x, bsize, 0, sse, N,
                                                  &rate, &dist);
    const int64_t rd0 = RDCOST(x->rdmult, rate, dist);

    if (rd0 < best_rd) {
      best_mask_type = cur_mask_type;
      best_rd = rd0;
      *best_sse = sse;
    }
  }
  mbmi->interinter_comp.mask_type = best_mask_type;
  if (best_mask_type == DIFFWTD_38_INV) {
    memcpy(xd->seg_mask, seg_mask, N);
  }
  return best_rd;
}

static int64_t pick_interintra_wedge(const AV2_COMP *const cpi,
                                     const MACROBLOCK *const x,
                                     const BLOCK_SIZE bsize,
                                     const uint16_t *const p0,
                                     const uint16_t *const p1,
                                     const int16_t *const residual1) {
  const MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  assert(av2_is_wedge_used(bsize));
  assert(mbmi->warp_inter_intra ||
         (cpi->common.features.enabled_motion_modes & (1 << INTERINTRA)));

  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  DECLARE_ALIGNED(32, int16_t, diff10[MAX_SB_SQUARE]);  // pred1 - pred0

  avm_highbd_subtract_block(bh, bw, diff10, bw, p1, bw, p0, bw, xd->bd);

  if (cpi->sf.inter_sf.wedge_error_bound_thresh) {
    int64_t sse[3];
    av2_wedge_headroom_sse(residual1, diff10, 1 << num_pels_log2_lookup[bsize],
                           sse);
    const int64_t sse_better = AVMMIN(sse[0], sse[1]);
    if (100 * sse[2] > cpi->sf.inter_sf.wedge_error_bound_thresh * sse_better) {
      return INT64_MAX;
    }
  }

  int8_t wedge_index = -1;
  int8_t wedge_sign = 0;
  int8_t boundary_index = -1;
  uint64_t sse;
  const int64_t rd =
      pick_wedge(cpi, x, bsize, residual1, diff10, WEDGE_SIGN_FIXED, NULL,
                 &wedge_sign, &wedge_index, &boundary_index, &sse);

  mbmi->interintra_wedge_index = wedge_index;
  mbmi->wedge_boundary_index = boundary_index;
  return rd;
}

static AVM_INLINE void get_inter_predictor_masked_compound_y(
    MACROBLOCK *x, const BLOCK_SIZE bsize, uint16_t *pred0, uint16_t *pred1,
    int16_t *residual1, int16_t *diff10, int stride) {
  MACROBLOCKD *xd = &x->e_mbd;
  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  // Get inter predictors to use for masked compound modes.
  av2_build_inter_predictor_single_buf_y(xd, bsize, 0, pred0, stride);
  av2_build_inter_predictor_single_buf_y(xd, bsize, 1, pred1, stride);
  const struct buf_2d *const src = &x->plane[0].src;

  avm_highbd_subtract_block(bh, bw, residual1, bw, src->buf, src->stride, pred1,
                            bw, xd->bd);
  avm_highbd_subtract_block(bh, bw, diff10, bw, pred1, bw, pred0, bw, xd->bd);
}

// Computes the rd cost for the given interintra mode and updates the best.
static AVM_INLINE void compute_best_interintra_mode(
    const AV2_COMP *const cpi, MB_MODE_INFO *mbmi, MACROBLOCKD *xd,
    MACROBLOCK *const x, const int *const interintra_mode_cost,
    const BUFFER_SET *orig_dst, uint16_t *intrapred, const uint16_t *tmp_buf,
    INTERINTRA_MODE *best_interintra_mode, int64_t *best_interintra_rd,
    INTERINTRA_MODE interintra_mode, BLOCK_SIZE bsize) {
  const AV2_COMMON *const cm = &cpi->common;
  int rate, skip_txfm_sb;
  int64_t dist, skip_sse_sb;
  const int bw = block_size_wide[bsize];
  mbmi->interintra_mode = interintra_mode;

  assert(is_interintra_mode(mbmi));
  assert(mbmi->ref_frame[1] == NONE_FRAME);

  const int rmode = interintra_mode_cost[interintra_mode];
  av2_build_intra_predictors_for_interintra(cm, xd, 0, orig_dst, intrapred, bw);
  av2_combine_interintra(xd, bsize, 0, tmp_buf, bw, intrapred, bw);
  model_rd_sb_fn[MODELRD_TYPE_INTERINTRA](cpi, bsize, x, xd, 0, 0, &rate, &dist,
                                          &skip_txfm_sb, &skip_sse_sb, NULL,
                                          NULL, NULL);
  int64_t rd = RDCOST(x->rdmult, rate + rmode, dist);
  if (rd < *best_interintra_rd) {
    *best_interintra_rd = rd;
    *best_interintra_mode = mbmi->interintra_mode;
  }
}

static int64_t estimate_yrd_for_sb(const AV2_COMP *const cpi, BLOCK_SIZE bs,
                                   MACROBLOCK *x, int64_t ref_best_rd,
                                   RD_STATS *rd_stats) {
  MACROBLOCKD *const xd = &x->e_mbd;

  if (ref_best_rd < 0) return INT64_MAX;
  x->rd_model = LOW_TXFM_RD;
  const int skip_trellis = (cpi->optimize_seg_arr[xd->mi[0]->segment_id] ==
                            NO_ESTIMATE_YRD_TRELLIS_OPT);
  MB_MODE_INFO *mbmi = xd->mi[0];
  memset(mbmi->tx_partition_type, TX_PARTITION_NONE,
         sizeof(mbmi->tx_partition_type));
  const int64_t rd =
      av2_uniform_txfm_yrd(cpi, x, rd_stats, ref_best_rd, bs,
                           max_txsize_rect_lookup[bs], FTXS_NONE, skip_trellis);
  x->rd_model = FULL_TXFM_RD;
  if (rd != INT64_MAX) {
    const int skip_ctx = av2_get_skip_txfm_context(xd);
    if (rd_stats->skip_txfm) {
      const int s1 = x->mode_costs.skip_txfm_cost[skip_ctx][1];
      rd_stats->rate = s1;
    } else {
      const int s0 = x->mode_costs.skip_txfm_cost[skip_ctx][0];
      rd_stats->rate += s0;
    }
  }
  return rd;
}

// Computes the rd_threshold for smooth interintra rd search.
static AVM_INLINE int64_t compute_rd_thresh(MACROBLOCK *const x,
                                            int total_mode_rate,
                                            int64_t ref_best_rd) {
  const int64_t rd_thresh = get_rd_thresh_from_best_rd(
      ref_best_rd, (1 << INTER_INTRA_RD_THRESH_SHIFT),
      INTER_INTRA_RD_THRESH_SCALE);
  const int64_t mode_rd = RDCOST(x->rdmult, total_mode_rate, 0);
  return (rd_thresh - mode_rd);
}

// Computes the best wedge interintra mode.
static AVM_INLINE int64_t compute_best_wedge_interintra(
    const AV2_COMP *const cpi, MB_MODE_INFO *mbmi, MACROBLOCKD *xd,
    MACROBLOCK *const x, const int *const interintra_mode_cost,
    const BUFFER_SET *orig_dst, uint16_t *intrapred, uint16_t *tmp_buf_,
    int *best_mode, int *best_wedge_index, int *best_boundary_index,
    BLOCK_SIZE bsize) {
  const AV2_COMMON *const cm = &cpi->common;
  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  const struct buf_2d *const src = &x->plane[0].src;
  DECLARE_ALIGNED(32, int16_t, residual1[MAX_SB_SQUARE]);  // src - tmp_buf_
  avm_highbd_subtract_block(bh, bw, residual1, bw, src->buf, src->stride,
                            tmp_buf_, bw, xd->bd);
  int64_t best_interintra_rd_wedge = INT64_MAX;
  int64_t best_total_rd = INT64_MAX;
  for (INTERINTRA_MODE mode = 0; mode < INTERINTRA_MODES; ++mode) {
    mbmi->interintra_mode = mode;
    assert(IMPLIES(!mbmi->warp_inter_intra, mbmi->motion_mode == INTERINTRA));
    assert(IMPLIES(mbmi->warp_inter_intra, mbmi->motion_mode >= WARP_CAUSAL));
    assert(mbmi->ref_frame[1] == NONE_FRAME);
    av2_build_intra_predictors_for_interintra(cm, xd, 0, orig_dst, intrapred,
                                              bw);
    int64_t rd =
        pick_interintra_wedge(cpi, x, bsize, intrapred, tmp_buf_, residual1);
    if (rd == INT64_MAX) continue;
    const int rate_overhead = interintra_mode_cost[mode] +
                              get_wedge_cost(mbmi->interintra_wedge_index, x);
    const int64_t total_rd = rd + RDCOST(x->rdmult, rate_overhead, 0);
    if (total_rd < best_total_rd) {
      best_total_rd = total_rd;
      best_interintra_rd_wedge = rd;
      *best_mode = mbmi->interintra_mode;
      *best_wedge_index = mbmi->interintra_wedge_index;
      *best_boundary_index = mbmi->wedge_boundary_index;
    }
  }
  return best_interintra_rd_wedge;
}

static int handle_smooth_inter_intra_mode(
    const AV2_COMP *const cpi, MACROBLOCK *const x, BLOCK_SIZE bsize,
    MB_MODE_INFO *mbmi, int64_t ref_best_rd, int *rate_mv,
    INTERINTRA_MODE *best_interintra_mode, int64_t *best_rd,
    int *best_mode_rate, const BUFFER_SET *orig_dst, uint16_t *tmp_buf,
    uint16_t *intrapred, HandleInterModeArgs *args) {
  MACROBLOCKD *xd = &x->e_mbd;
  const ModeCosts *mode_costs = &x->mode_costs;
  const int *const interintra_mode_cost =
      mode_costs->interintra_mode_cost[size_group_lookup[bsize]];
  const AV2_COMMON *const cm = &cpi->common;
  const int bw = block_size_wide[bsize];

  mbmi->use_wedge_interintra = 0;

  // Interintra mode whose prediction is currently in 'intrapred' and in the
  // dst buffer (INTERINTRA_MODES if none).
  INTERINTRA_MODE last_built_mode = INTERINTRA_MODES;
  if (cpi->sf.inter_sf.reuse_inter_intra_mode == 0 ||
      *best_interintra_mode == INTERINTRA_MODES) {
    int64_t best_interintra_rd = INT64_MAX;
    for (INTERINTRA_MODE cur_mode = 0; cur_mode < INTERINTRA_MODES;
         ++cur_mode) {
      if ((!cpi->oxcf.intra_mode_cfg.enable_smooth_intra ||
           cpi->sf.intra_sf.disable_smooth_intra) &&
          cur_mode == II_SMOOTH_PRED)
        continue;
      compute_best_interintra_mode(
          cpi, mbmi, xd, x, interintra_mode_cost, orig_dst, intrapred, tmp_buf,
          best_interintra_mode, &best_interintra_rd, cur_mode, bsize);
      last_built_mode = cur_mode;
    }
    args->inter_intra_mode[mbmi->ref_frame[0]] = *best_interintra_mode;
  }
  assert(IMPLIES(!cpi->oxcf.comp_type_cfg.enable_smooth_interintra,
                 *best_interintra_mode != II_SMOOTH_PRED));
  // Recompute prediction if required, i.e. unless the best mode was the last
  // one built in the search above.
  if (*best_interintra_mode != last_built_mode) {
    mbmi->interintra_mode = *best_interintra_mode;
    av2_build_intra_predictors_for_interintra(cm, xd, 0, orig_dst, intrapred,
                                              bw);
    av2_combine_interintra(xd, bsize, 0, tmp_buf, bw, intrapred, bw);
  }

  // Compute rd cost for best smooth_interintra.
  RD_STATS rd_stats;
  const int is_wedge_used = av2_is_wedge_used(bsize);
  int rmode = interintra_mode_cost[*best_interintra_mode] +
              (is_wedge_used ? mode_costs->wedge_interintra_cost[0] : 0);

  const int total_mode_rate = rmode + *rate_mv;
  const int64_t rd_thresh = compute_rd_thresh(x, total_mode_rate, ref_best_rd);
  int64_t rd = estimate_yrd_for_sb(cpi, bsize, x, rd_thresh, &rd_stats);
  if (rd != INT64_MAX) {
    rd = RDCOST(x->rdmult, total_mode_rate + rd_stats.rate, rd_stats.dist);
  } else {
    return IGNORE_MODE;
  }
  *best_rd = rd;
  *best_mode_rate = rmode;
  // Return early if best rd not good enough.
  if (ref_best_rd < INT64_MAX &&
      (*best_rd >> INTER_INTRA_RD_THRESH_SHIFT) * INTER_INTRA_RD_THRESH_SCALE >
          ref_best_rd) {
    return IGNORE_MODE;
  }
  return 0;
}

static int handle_wedge_inter_intra_mode(
    const AV2_COMP *const cpi, MACROBLOCK *const x, BLOCK_SIZE bsize,
    MB_MODE_INFO *mbmi, int *rate_mv, int64_t *best_rd,
    const BUFFER_SET *orig_dst, uint16_t *tmp_buf, uint16_t *intrapred,
    int *tmp_rate_mv, int *rate_overhead, int_mv *tmp_mv,
    int64_t best_rd_no_wedge) {
  MACROBLOCKD *xd = &x->e_mbd;
  const ModeCosts *mode_costs = &x->mode_costs;
  const int *const interintra_mode_cost =
      mode_costs->interintra_mode_cost[size_group_lookup[bsize]];
  const AV2_COMMON *const cm = &cpi->common;
  const int bw = block_size_wide[bsize];

  mbmi->use_wedge_interintra = 1;
  assert(IMPLIES(!mbmi->warp_inter_intra, mbmi->motion_mode == INTERINTRA));
  assert(IMPLIES(mbmi->warp_inter_intra, mbmi->motion_mode >= WARP_CAUSAL));
  assert(mbmi->ref_frame[1] == NONE_FRAME);

  // Exhaustive search of all wedge and mode combinations.
  int best_mode = 0;
  int best_wedge_index = 0;
  int best_boundary_index = 0;
  *best_rd = compute_best_wedge_interintra(
      cpi, mbmi, xd, x, interintra_mode_cost, orig_dst, intrapred, tmp_buf,
      &best_mode, &best_wedge_index, &best_boundary_index, bsize);
  if (*best_rd == INT64_MAX) return 0;
  mbmi->interintra_mode = best_mode;
  mbmi->interintra_wedge_index = best_wedge_index;
  mbmi->wedge_boundary_index = best_boundary_index;
  if (best_mode != INTERINTRA_MODES - 1) {
    av2_build_intra_predictors_for_interintra(cm, xd, 0, orig_dst, intrapred,
                                              bw);
  }

  *rate_overhead = interintra_mode_cost[mbmi->interintra_mode] +
                   get_wedge_cost(mbmi->interintra_wedge_index, x) +
                   mode_costs->wedge_interintra_cost[1];
  *best_rd += RDCOST(x->rdmult, *rate_overhead + *rate_mv, 0);

  int64_t rd = INT64_MAX;
  const int_mv mv0 = mbmi->mv[0];
  // Refine motion vector for NEWMV case.
  if (have_newmv_in_inter_mode(mbmi->mode) && !mbmi->warp_inter_intra) {
    int rate_sum, skip_txfm_sb;
    int64_t dist_sum, skip_sse_sb;
    // Get negative of mask.
    const uint8_t *mask = av2_get_all_contiguous_soft_mask(
        mbmi->interintra_wedge_index, 1, bsize, mbmi->wedge_boundary_index);
    av2_compound_single_motion_search(cpi, x, bsize, &tmp_mv->as_mv,
                                      &tmp_mv->as_mv, intrapred, mask, bw,
                                      tmp_rate_mv, 0);
    if (mbmi->mv[0].as_int != tmp_mv->as_int) {
      mbmi->mv[0].as_int = tmp_mv->as_int;
      mbmi->motion_mode = SIMPLE_TRANSLATION;
      const int mi_row = xd->mi_row;
      const int mi_col = xd->mi_col;
      av2_enc_build_inter_predictor(cm, xd, mi_row, mi_col, orig_dst, bsize,
                                    AVM_PLANE_Y, AVM_PLANE_Y,
                                    x->tip_unit_hooks);
      mbmi->motion_mode = INTERINTRA;
      av2_combine_interintra(xd, bsize, 0, xd->plane[AVM_PLANE_Y].dst.buf,
                             xd->plane[AVM_PLANE_Y].dst.stride, intrapred, bw);
      model_rd_sb_fn[MODELRD_TYPE_MASKED_COMPOUND](
          cpi, bsize, x, xd, 0, 0, &rate_sum, &dist_sum, &skip_txfm_sb,
          &skip_sse_sb, NULL, NULL, NULL);
      rd =
          RDCOST(x->rdmult, *tmp_rate_mv + *rate_overhead + rate_sum, dist_sum);
    }
  }
  if (rd >= *best_rd) {
    tmp_mv->as_int = mv0.as_int;
    *tmp_rate_mv = *rate_mv;
    av2_combine_interintra(xd, bsize, 0, tmp_buf, bw, intrapred, bw);
  }
  // Evaluate closer to true rd.
  RD_STATS rd_stats;
  const int64_t mode_rd = RDCOST(x->rdmult, *rate_overhead + *tmp_rate_mv, 0);
  const int64_t tmp_rd_thresh = best_rd_no_wedge - mode_rd;
  rd = estimate_yrd_for_sb(cpi, bsize, x, tmp_rd_thresh, &rd_stats);
  if (rd != INT64_MAX) {
    rd = RDCOST(x->rdmult, *rate_overhead + *tmp_rate_mv + rd_stats.rate,
                rd_stats.dist);
  } else {
    if (*best_rd == INT64_MAX) return IGNORE_MODE;
  }
  *best_rd = rd;
  return 0;
}

int av2_handle_inter_intra_mode(const AV2_COMP *const cpi, MACROBLOCK *const x,
                                BLOCK_SIZE bsize, MB_MODE_INFO *mbmi,
                                HandleInterModeArgs *args, int64_t ref_best_rd,
                                int *rate_mv, int *tmp_rate2,
                                const BUFFER_SET *orig_dst) {
  const MOTION_MODE org_motion_mode = mbmi->motion_mode;
  const MOTION_MODE org_warp_inter_intra = mbmi->warp_inter_intra;
  const int try_smooth_interintra =
      cpi->oxcf.comp_type_cfg.enable_smooth_interintra;

  const int is_wedge_used = av2_is_wedge_used(bsize);
  const int try_wedge_interintra =
      is_wedge_used && enable_wedge_interintra_search(x, cpi);

  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCKD *xd = &x->e_mbd;
  const int bw = block_size_wide[bsize];
  DECLARE_ALIGNED(16, uint16_t, tmp_buf[MAX_INTERINTRA_SB_SQUARE]);
  DECLARE_ALIGNED(16, uint16_t, intrapred[MAX_INTERINTRA_SB_SQUARE]);
  const int mi_row = xd->mi_row;
  const int mi_col = xd->mi_col;

  // Single reference inter prediction - only generate inter part of
  // inter-intra.
  mbmi->motion_mode =
      org_warp_inter_intra ? org_motion_mode : SIMPLE_TRANSLATION;

  mbmi->warp_inter_intra = 0;
  xd->plane[AVM_PLANE_Y].dst.buf = tmp_buf;
  xd->plane[AVM_PLANE_Y].dst.stride = bw;
  av2_enc_build_inter_predictor(cm, xd, mi_row, mi_col, orig_dst, bsize,
                                AVM_PLANE_Y, AVM_PLANE_Y, x->tip_unit_hooks);
  const int num_planes = av2_num_planes(cm);

  // Restore the buffers for intra prediction.
  restore_dst_buf(xd, *orig_dst, num_planes);

  mbmi->warp_inter_intra = org_warp_inter_intra;

  mbmi->motion_mode = org_motion_mode;
  assert(mbmi->ref_frame[1] == NONE_FRAME);

  INTERINTRA_MODE best_interintra_mode =
      args->inter_intra_mode[mbmi->ref_frame[0]];

  if (mbmi->warp_inter_intra) {
    best_interintra_mode = INTERINTRA_MODES;
  }

  // Compute smooth_interintra.
  int64_t best_interintra_rd_nowedge = INT64_MAX;
  int best_mode_rate = INT_MAX;
  if (try_smooth_interintra) {
    int ret = handle_smooth_inter_intra_mode(
        cpi, x, bsize, mbmi, ref_best_rd, rate_mv, &best_interintra_mode,
        &best_interintra_rd_nowedge, &best_mode_rate, orig_dst, tmp_buf,
        intrapred, args);
    if (ret == IGNORE_MODE) {
      return IGNORE_MODE;
    }
  }

  assert(IMPLIES(!mbmi->warp_inter_intra, mbmi->motion_mode == INTERINTRA));
  assert(IMPLIES(mbmi->warp_inter_intra, mbmi->motion_mode >= WARP_CAUSAL));
  assert(mbmi->ref_frame[1] == NONE_FRAME);

  // Compute wedge interintra.
  int64_t best_interintra_rd_wedge = INT64_MAX;
  const int_mv mv0 = mbmi->mv[0];
  int_mv tmp_mv = mv0;
  int tmp_rate_mv = 0;
  int rate_overhead = 0;
  if (try_wedge_interintra) {
    int ret = handle_wedge_inter_intra_mode(
        cpi, x, bsize, mbmi, rate_mv, &best_interintra_rd_wedge, orig_dst,
        tmp_buf, intrapred, &tmp_rate_mv, &rate_overhead, &tmp_mv,
        best_interintra_rd_nowedge);
    if (ret == IGNORE_MODE) {
      return IGNORE_MODE;
    }
  }

  if (best_interintra_rd_nowedge == INT64_MAX &&
      best_interintra_rd_wedge == INT64_MAX) {
    return IGNORE_MODE;
  }

  assert(org_motion_mode == mbmi->motion_mode);
  assert(org_warp_inter_intra == mbmi->warp_inter_intra);

  if (best_interintra_rd_wedge < best_interintra_rd_nowedge) {
    mbmi->mv[0].as_int = tmp_mv.as_int;
    *tmp_rate2 += tmp_rate_mv - *rate_mv;
    *rate_mv = tmp_rate_mv;
    best_mode_rate = rate_overhead;
  } else if (try_smooth_interintra && try_wedge_interintra) {
    // If smooth was best, but we over-wrote the values when evaluating the
    // wedge mode, we need to recompute the smooth values.
    mbmi->use_wedge_interintra = 0;
    mbmi->interintra_mode = best_interintra_mode;
    mbmi->mv[0].as_int = mv0.as_int;
    if (!mbmi->warp_inter_intra) {
      av2_enc_build_inter_predictor(cm, xd, mi_row, mi_col, orig_dst, bsize,
                                    AVM_PLANE_Y, AVM_PLANE_Y,
                                    x->tip_unit_hooks);
    }
  }
  *tmp_rate2 += best_mode_rate;

  if (num_planes > 1 && !mbmi->warp_inter_intra) {
    av2_enc_build_inter_predictor(cm, xd, mi_row, mi_col, orig_dst, bsize,
                                  AVM_PLANE_U, num_planes - 1,
                                  x->tip_unit_hooks);
  }
  return 0;
}

// Computes the valid compound_types to be evaluated.
static AVM_INLINE int compute_valid_comp_types(
    MACROBLOCK *x, const AV2_COMP *const cpi, BLOCK_SIZE bsize,
    int masked_compound_used, int mode_search_mask,
    COMPOUND_TYPE *valid_comp_types) {
  int valid_type_count = 0;
  MACROBLOCKD *xd = &x->e_mbd;
  MB_MODE_INFO *mbmi = xd->mi[0];
  const PREDICTION_MODE this_mode = mbmi->mode;
  if (this_mode >= NEAR_NEARMV_OPTFLOW ||
      (mbmi->refinemv_flag && switchable_refinemv_flag(&cpi->common, mbmi))) {
    valid_comp_types[valid_type_count++] = COMPOUND_AVERAGE;
    return valid_type_count;
  }

  // Check if COMPOUND_AVERAGE is valid.
  if ((mode_search_mask & (1 << COMPOUND_AVERAGE)) &&
      is_interinter_compound_used(COMPOUND_AVERAGE, bsize)) {
    valid_comp_types[valid_type_count++] = COMPOUND_AVERAGE;
  }

  // Check if COMPOUND_WEDGE and COMPOUND_DIFFWTD are valid.
  if (masked_compound_used) {
    // enable_masked_type[0] corresponds to COMPOUND_WEDGE
    // enable_masked_type[1] corresponds to COMPOUND_DIFFWTD
    int8_t enable_masked_type[MASKED_COMPOUND_TYPES] = { 0 };

    enable_masked_type[0] = enable_wedge_interinter_search(x, cpi);
    enable_masked_type[1] = !is_thin_4xn_nx4_block(bsize) &&
                            cpi->oxcf.comp_type_cfg.enable_diff_wtd_comp;

    for (COMPOUND_TYPE comp_type = COMPOUND_WEDGE;
         comp_type <= COMPOUND_DIFFWTD; ++comp_type) {
      if ((mode_search_mask & (1 << comp_type)) &&
          is_interinter_compound_used(comp_type, bsize) &&
          enable_masked_type[comp_type - COMPOUND_WEDGE]) {
        valid_comp_types[valid_type_count++] = comp_type;
      }
    }
  }
  assert(valid_type_count <= COMPOUND_TYPES);
  return valid_type_count;
}

// Calculates the cost for each compound type, including group index, mask type,
// and CWP signaling costs. When refine mv is enabled, only CWP cost for
// COMPOUND_AVERAGE is initialized as masked types are not searched in that
// case.
static AVM_INLINE void calc_comp_type_cost(
    const AV2_COMP *cpi, const MACROBLOCK *x, BLOCK_SIZE bsize,
    int masked_compound_used, bool is_refinemv_mode, int *comp_type_cost) {
  const AV2_COMMON *const cm = &cpi->common;
  const MACROBLOCKD *const xd = &x->e_mbd;
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  const ModeCosts *const mode_costs = &x->mode_costs;

  if (!is_refinemv_mode) {
    // Account for group index cost when wedge and/or diffwtd prediction are
    // enabled.
    if (masked_compound_used) {
      const int ctx = get_comp_group_idx_context(cm, xd);
      // Compound group index of average is 0, wedge and diffwtd is 1.
      comp_type_cost[COMPOUND_AVERAGE] =
          mode_costs->comp_group_idx_cost[ctx][0];
      comp_type_cost[COMPOUND_WEDGE] = mode_costs->comp_group_idx_cost[ctx][1];
      comp_type_cost[COMPOUND_DIFFWTD] = comp_type_cost[COMPOUND_WEDGE];
    }

    // Compound type (WEDGE vs DIFFWTD) is only signalled when wedge is allowed
    // for this block size; otherwise DIFFWTD is implied and costs no bits.
    if (is_interinter_compound_used(COMPOUND_WEDGE, bsize)) {
      comp_type_cost[COMPOUND_WEDGE] += mode_costs->compound_type_cost[0];
      comp_type_cost[COMPOUND_DIFFWTD] += mode_costs->compound_type_cost[1];
    }
  }

  // Add CWP index signaling cost for compound average.
  if (cm->features.enable_cwp && is_cwp_allowed(mbmi) && !mbmi->skip_mode) {
    comp_type_cost[COMPOUND_AVERAGE] +=
        av2_get_cwp_idx_cost(mbmi->cwp_idx, cm, x);
  }
}

// Updates mbmi structure with the relevant compound type info.
static AVM_INLINE void update_mbmi_for_compound_type(MB_MODE_INFO *mbmi,
                                                     COMPOUND_TYPE cur_type) {
  mbmi->interinter_comp.type = cur_type;
  mbmi->comp_group_idx = (cur_type >= COMPOUND_WEDGE);
  mbmi->cwp_idx = (cur_type == COMPOUND_AVERAGE) ? mbmi->cwp_idx : CWP_EQUAL;
}

// Updates rd cost and relevant compound type data for the best compound type.
static AVM_INLINE void update_best_info(const MB_MODE_INFO *const mbmi,
                                        int64_t *rd,
                                        BEST_COMP_TYPE_STATS *best_type_stats,
                                        int64_t best_rd_cur,
                                        int64_t comp_model_rd_cur,
                                        int comp_type_rate) {
  *rd = best_rd_cur;
  best_type_stats->comp_best_model_rd = comp_model_rd_cur;
  best_type_stats->best_compound_data = mbmi->interinter_comp;
  best_type_stats->best_compmode_interinter_cost = comp_type_rate;
  best_type_stats->cwp_idx = mbmi->cwp_idx;
}

static AVM_INLINE int get_interinter_compound_mask_rate(
    const MB_MODE_INFO *const mbmi, MACROBLOCK *x) {
  const COMPOUND_TYPE compound_type = mbmi->interinter_comp.type;
  // This function will be called only for COMPOUND_WEDGE and COMPOUND_DIFFWTD.
  if (compound_type == COMPOUND_WEDGE) {
    return av2_is_wedge_used(mbmi->sb_type[PLANE_TYPE_Y])
               ? av2_cost_literal(1) +
                     get_wedge_cost(mbmi->interinter_comp.wedge_index, x)
               : 0;
  } else {
    assert(compound_type == COMPOUND_DIFFWTD);
    return av2_cost_literal(1);
  }
}

static int64_t masked_compound_type_rd(
    const AV2_COMP *const cpi, MACROBLOCK *x, const int_mv *const cur_mv,
    const BLOCK_SIZE bsize, int *comp_type_rate, int rate_mv,
    const BUFFER_SET *ctx, int *out_rate_mv,
    const CompoundTypeRdBuffers *buffers, int mode_rate, int64_t rd_thresh,
    int *calc_pred_masked_compound, const int64_t comp_best_model_rd,
    int64_t *const comp_model_rd_cur, int64_t ref_skip_rd,
    bool *is_newmv_searched) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCKD *xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  uint16_t *const pred0 = buffers->pred0;
  uint16_t *const pred1 = buffers->pred1;
  int16_t *const residual1 = buffers->residual1;
  int16_t *const diff10 = buffers->diff10;
  const int stride = block_size_wide[bsize];
  const PREDICTION_MODE this_mode = mbmi->mode;
  int64_t best_rd_cur = INT64_MAX;
  int64_t rd = INT64_MAX;
  const COMPOUND_TYPE compound_type = mbmi->interinter_comp.type;
  // This function will be called only for COMPOUND_WEDGE and COMPOUND_DIFFWTD.
  assert(compound_type == COMPOUND_WEDGE || compound_type == COMPOUND_DIFFWTD);
  int rate_sum, tmp_skip_txfm_sb;
  int64_t dist_sum, tmp_skip_sse_sb;
  pick_interinter_mask_type pick_interinter_mask[2] = { pick_interinter_wedge,
                                                        pick_interinter_seg };

  // TODO(any): Save pred and mask calculation as well into records. However
  // this may increase memory requirements as compound segment mask needs to be
  // stored in each record.
  if (*calc_pred_masked_compound) {
    get_inter_predictor_masked_compound_y(x, bsize, pred0, pred1, residual1,
                                          diff10, stride);
    *calc_pred_masked_compound = 0;
  }
  if (cpi->sf.inter_sf.prune_wedge_pred_diff_based &&
      compound_type == COMPOUND_WEDGE) {
    unsigned int sse;
    (void)cpi->fn_ptr[bsize].vf(pred0, stride, pred1, stride, &sse);
    const unsigned int mse =
        ROUND_POWER_OF_TWO(sse, num_pels_log2_lookup[bsize]);
    // If two predictors are very similar, skip wedge compound mode search.
    if (mse < 8 || (!have_newmv_in_inter_mode(this_mode) && mse < 64)) {
      *comp_model_rd_cur = INT64_MAX;
      return INT64_MAX;
    }
  }
  if (cpi->sf.inter_sf.wedge_error_bound_thresh &&
      compound_type == COMPOUND_WEDGE) {
    int64_t sse[3];
    av2_wedge_headroom_sse(residual1, diff10, 1 << num_pels_log2_lookup[bsize],
                           sse);
    const int64_t sse_better = AVMMIN(sse[0], sse[1]);
    if (100 * sse[2] > cpi->sf.inter_sf.wedge_error_bound_thresh * sse_better) {
      *comp_model_rd_cur = INT64_MAX;
      return INT64_MAX;
    }
  }
  WedgeCandidates cands;
  cands.num = 0;
  if ((cpi->sf.inter_sf.wedge_mask_thresh ||
       cpi->sf.inter_sf.wedge_num_candidates) &&
      compound_type == COMPOUND_WEDGE) {
    const int num_cand = cpi->sf.inter_sf.wedge_num_candidates;
    int16_t s_buf[64 * 64];
    int64_t sum_p0;
    const int64_t sum_w = av2_wedge_pixel_weights(
        residual1, diff10, block_size_wide[bsize] * block_size_high[bsize],
        2 * (xd->bd - 8), s_buf, &sum_p0);
    int mask_err = 0;
    if (sum_w > 0) {
      const int n = av2_wedge_select_candidates(
          s_buf, sum_w, sum_p0, bsize,
          num_cand > 0 ? num_cand : 2 * MAX_WEDGE_TYPES, cands.cand, &mask_err);
      cands.num = num_cand > 0 ? n : 0;
    }
    if (sum_w == 0 || (cpi->sf.inter_sf.wedge_mask_thresh &&
                       mask_err > cpi->sf.inter_sf.wedge_mask_thresh)) {
      *comp_model_rd_cur = INT64_MAX;
      return INT64_MAX;
    }
  }
  // Function pointer to pick the appropriate mask.
  // compound_type == COMPOUND_WEDGE, calls pick_interinter_wedge()
  // compound_type == COMPOUND_DIFFWTD, calls pick_interinter_seg()
  uint64_t cur_sse = UINT64_MAX;
  best_rd_cur = pick_interinter_mask[compound_type - COMPOUND_WEDGE](
      cpi, x, bsize, pred0, pred1, residual1, diff10, &cands, &cur_sse);
  *comp_type_rate += get_interinter_compound_mask_rate(mbmi, x);
  best_rd_cur += RDCOST(x->rdmult, *comp_type_rate + rate_mv, 0);
  assert(cur_sse != UINT64_MAX);
  int64_t skip_rd_cur =
      RDCOST(x->rdmult, *comp_type_rate + rate_mv, (cur_sse << 4));

  // Although the true rate_mv might be different after motion search, but it
  // is unlikely to be the best mode considering the transform rd cost and other
  // mode overhead cost.
  int64_t mode_rd = RDCOST(x->rdmult, *comp_type_rate + mode_rate, 0);
  if (mode_rd > rd_thresh) {
    *comp_model_rd_cur = INT64_MAX;
    return INT64_MAX;
  }

  // Check if the mode is good enough based on skip rd.
  // TODO(nithya): Handle wedge_newmv_search if extending for lower speed
  // setting.
  if (cpi->sf.inter_sf.txfm_rd_gate_level) {
    int eval_txfm = check_txfm_eval(x, bsize, ref_skip_rd, skip_rd_cur,
                                    cpi->sf.inter_sf.txfm_rd_gate_level, 1);
    if (!eval_txfm) {
      *comp_model_rd_cur = INT64_MAX;
      return INT64_MAX;
    }
  }

  // Check whether new MV search for wedge is to be done
  int wedge_newmv_search =
      have_newmv_in_inter_mode(this_mode) &&
      (compound_type == COMPOUND_WEDGE) &&
      (!cpi->sf.inter_sf.disable_interinter_wedge_newmv_search);

  // Search for new MV if needed and build predictor.
  if (wedge_newmv_search) {
    *out_rate_mv =
        av2_interinter_compound_motion_search(cpi, x, cur_mv, bsize, this_mode);
    const int mi_row = xd->mi_row;
    const int mi_col = xd->mi_col;
    av2_enc_build_inter_predictor(cm, xd, mi_row, mi_col, ctx, bsize,
                                  AVM_PLANE_Y, AVM_PLANE_Y, x->tip_unit_hooks);
  } else {
    *out_rate_mv = rate_mv;
    av2_build_wedge_inter_predictor_from_buf_y(xd, bsize, pred0, stride, pred1,
                                               stride);
  }
  // Get the RD cost from model RD.
  model_rd_sb_fn[MODELRD_TYPE_MASKED_COMPOUND](
      cpi, bsize, x, xd, 0, 0, &rate_sum, &dist_sum, &tmp_skip_txfm_sb,
      &tmp_skip_sse_sb, NULL, NULL, NULL);
  rd = RDCOST(x->rdmult, *comp_type_rate + *out_rate_mv + rate_sum, dist_sum);
  *comp_model_rd_cur = rd;
  // Override with best if current is worse than best for new MV.
  if (wedge_newmv_search) {
    if (rd >= best_rd_cur) {
      mbmi->mv[0].as_int = cur_mv[0].as_int;
      mbmi->mv[1].as_int = cur_mv[1].as_int;
      *out_rate_mv = rate_mv;
      av2_build_wedge_inter_predictor_from_buf_y(xd, bsize, pred0, stride,
                                                 pred1, stride);
      *comp_model_rd_cur = best_rd_cur;
    } else {
      *is_newmv_searched = true;
    }
  }
  if (cpi->sf.inter_sf.prune_comp_type_by_model_rd &&
      (*comp_model_rd_cur > comp_best_model_rd) &&
      comp_best_model_rd != INT64_MAX) {
    *comp_model_rd_cur = INT64_MAX;
    return INT64_MAX;
  }
  // Compute RD cost for the current type.
  RD_STATS rd_stats;
  const int64_t tmp_mode_rd =
      RDCOST(x->rdmult, *comp_type_rate + *out_rate_mv, 0);
  const int64_t tmp_rd_thresh = rd_thresh - tmp_mode_rd;
  rd = estimate_yrd_for_sb(cpi, bsize, x, tmp_rd_thresh, &rd_stats);
  if (rd != INT64_MAX) {
    rd = RDCOST(x->rdmult, *comp_type_rate + *out_rate_mv + rd_stats.rate,
                rd_stats.dist);
  }
  return rd;
}

// Scaling values to be used for gating wedge/compound segment based on best
// approximate rd.
static int masked_rd_threshold_mul[3] = { 1, 11, 12 };
static int masked_rd_threshold_div[3] = { 3, 16, 16 };

int av2_compound_type_rd(const AV2_COMP *const cpi, MACROBLOCK *x,
                         BLOCK_SIZE bsize, int_mv *cur_mv, int mode_search_mask,
                         int masked_compound_used, const BUFFER_SET *orig_dst,
                         const BUFFER_SET *tmp_dst,
                         const CompoundTypeRdBuffers *buffers, int *rate_mv,
                         int64_t *rd, RD_STATS *rd_stats, int64_t ref_best_rd,
                         int64_t ref_skip_rd, int *is_luma_interp_done,
                         int64_t rd_thresh, int funnel_exempt) {
  const AV2_COMMON *cm = &cpi->common;
  MACROBLOCKD *xd = &x->e_mbd;
  MB_MODE_INFO *mbmi = xd->mi[0];
  const PREDICTION_MODE this_mode = mbmi->mode;
  const INTER_MODE_SPEED_FEATURES *const inter_sf = &cpi->sf.inter_sf;

  BEST_COMP_TYPE_STATS best_type_stats;
  // Initializing BEST_COMP_TYPE_STATS.
  best_type_stats.best_compound_data.type = COMPOUND_AVERAGE;
  best_type_stats.best_compmode_interinter_cost = 0;
  best_type_stats.comp_best_model_rd = INT64_MAX;
  best_type_stats.cwp_idx = CWP_EQUAL;

  const bool is_refinemv_mode =
      this_mode >= NEAR_NEARMV_OPTFLOW ||
      (mbmi->refinemv_flag && switchable_refinemv_flag(cm, mbmi));

  // Determine the number of valid compound types to be
  // evaluated and populate the same in the local array valid_comp_types[].
  COMPOUND_TYPE valid_comp_types[COMPOUND_TYPES] = { COMPOUND_AVERAGE,
                                                     COMPOUND_WEDGE,
                                                     COMPOUND_DIFFWTD };
  const int valid_type_count = compute_valid_comp_types(
      x, cpi, bsize, masked_compound_used, mode_search_mask, valid_comp_types);

  // Populate local array comp_type_cost[] to store mode signaling cost for
  // different compound types. Group index and mask type costs are only added
  // when refine mv is disabled. CWP cost for COMPOUND_AVERAGE is always added.
  int comp_type_cost[COMPOUND_TYPES] = { 0 };
  calc_comp_type_cost(cpi, x, bsize, masked_compound_used, is_refinemv_mode,
                      comp_type_cost);

  const int prune_idx = inter_sf->prune_comp_type_by_comp_avg;
  // Factors to control gating of masked compound type selection based on best
  // approximate rd so far.
  const int max_rd_threshold_mul = masked_rd_threshold_mul[prune_idx];
  const int max_rd_threshold_div = masked_rd_threshold_div[prune_idx];
  const int num_pix = 1 << num_pels_log2_lookup[bsize];
  const int mask_len = num_pix * sizeof(xd->seg_mask[0]);
  bool is_newmv_searched = false;

  int_mv best_mv[2] = { cur_mv[0], cur_mv[1] };
  int best_tmp_rate_mv = *rate_mv;
  *rd = INT64_MAX;

  // Indicates whether to obtain the masked compound type predictor.
  int calc_pred_masked_compound = 1;

  // If COMPOUND_AVERAGE is not valid, use the spare buffer.
  if (valid_comp_types[0] != COMPOUND_AVERAGE) restore_dst_buf(xd, *tmp_dst, 1);

  // Loop over valid compound types.
  for (int cmp_type_idx = 0; cmp_type_idx < valid_type_count; ++cmp_type_idx) {
    COMPOUND_TYPE cur_type = valid_comp_types[cmp_type_idx];

    assert(IMPLIES(is_thin_4xn_nx4_block(bsize), cur_type != COMPOUND_DIFFWTD));

    update_mbmi_for_compound_type(mbmi, cur_type);
    int comp_type_rate = comp_type_cost[cur_type];
    const int64_t mode_rd =
        RDCOST(x->rdmult, comp_type_rate + rd_stats->rate, 0);
    if (mode_rd >= ref_best_rd) continue;

    int64_t comp_model_rd_cur = INT64_MAX;
    int64_t best_rd_cur = INT64_MAX;
    int tmp_rate_mv = *rate_mv;

    if (cur_type == COMPOUND_AVERAGE) {
      av2_enc_build_inter_predictor(cm, xd, xd->mi_row, xd->mi_col, orig_dst,
                                    bsize, AVM_PLANE_Y, AVM_PLANE_Y,
                                    x->tip_unit_hooks);
      *is_luma_interp_done = 1;

      // Compute RD cost.
      RD_STATS est_rd_stats;
      const int64_t tmp_rd_thresh = AVMMIN(*rd, rd_thresh) - mode_rd;
      int64_t est_rd = INT64_MAX;
      int eval_txfm = 1;
      int rate_sum, tmp_skip_txfm_sb;
      int64_t dist_sum, tmp_skip_sse_sb;
      // Check if the mode is good enough based on skip rd.
      if (inter_sf->txfm_rd_gate_level) {
        int64_t sse_y = compute_sse_plane(x, xd, PLANE_TYPE_Y, bsize);
        int64_t skip_rd =
            RDCOST(x->rdmult, comp_type_rate + *rate_mv, (sse_y << 4));
        eval_txfm = check_txfm_eval(x, bsize, ref_skip_rd, skip_rd,
                                    inter_sf->txfm_rd_gate_level, 1);
      }
      // Evaluate further if skip rd is low enough.
      const int comp_avg_pct =
          xd->lossless[mbmi->segment_id]
              ? 0
              : inter_sf->inter_cand_funnel.comp_avg_model_rd_pct;
      int luma_model_rd_done = 0;
      if (eval_txfm && comp_avg_pct > 0 && !mbmi->skip_mode) {
        // Inter candidate funnel (comp_avg_model_rd_pct): rank the
        // compound-average candidate by its luma model RD before the luma
        // transform RD estimate, and skip that estimate, which drops the
        // compound candidate, when the model RD is far above the best one of
        // the block.
        model_rd_sb_fn[MODELRD_TYPE_MASKED_COMPOUND](
            cpi, bsize, x, xd, 0, 0, &rate_sum, &dist_sum, &tmp_skip_txfm_sb,
            &tmp_skip_sse_sb, NULL, NULL, NULL);
        luma_model_rd_done = 1;
        // Compare across all compound modes and reference pairs of the block,
        // so include the full candidate rate: rd_stats->rate holds the mode,
        // reference, DRL and MV rates (rate_mv is already in it).
        const int64_t mrd = RDCOST(
            x->rdmult, comp_type_rate + rd_stats->rate + rate_sum, dist_sum);
        const int64_t best_mrd = x->best_comp_avg_model_rd;
        if (mrd < best_mrd) x->best_comp_avg_model_rd = mrd;
        // Anchors still set the block's best, but are never dropped.
        if (!funnel_exempt &&
            model_rd_exceeds_best(mrd, best_mrd, comp_avg_pct))
          eval_txfm = 0;
      }
      if (eval_txfm) {
        est_rd =
            estimate_yrd_for_sb(cpi, bsize, x, tmp_rd_thresh, &est_rd_stats);
      }

      if (est_rd != INT64_MAX) {
        best_rd_cur =
            RDCOST(x->rdmult, comp_type_rate + *rate_mv + est_rd_stats.rate,
                   est_rd_stats.dist);
        // The luma predictor is unchanged since the funnel's model RD above,
        // so its rate_sum / dist_sum are reused.
        if (!luma_model_rd_done) {
          model_rd_sb_fn[MODELRD_TYPE_MASKED_COMPOUND](
              cpi, bsize, x, xd, 0, 0, &rate_sum, &dist_sum, &tmp_skip_txfm_sb,
              &tmp_skip_sse_sb, NULL, NULL, NULL);
        }
        comp_model_rd_cur =
            RDCOST(x->rdmult, comp_type_rate + *rate_mv + rate_sum, dist_sum);
      }
      // Use spare buffer for other compound types.
      restore_dst_buf(xd, *tmp_dst, 1);
    } else {
      // Handle masked compound types.
      const int64_t approx_rd =
          ((*rd / max_rd_threshold_div) * max_rd_threshold_mul);
      // Evaluate COMPOUND_WEDGE / COMPOUND_DIFFWTD if approximated cost is
      // within threshold.
      if (approx_rd < ref_best_rd) {
        const int64_t tmp_rd_thresh = AVMMIN(*rd, rd_thresh);
        best_rd_cur = masked_compound_type_rd(
            cpi, x, cur_mv, bsize, &comp_type_rate, *rate_mv, orig_dst,
            &tmp_rate_mv, buffers, rd_stats->rate, tmp_rd_thresh,
            &calc_pred_masked_compound, best_type_stats.comp_best_model_rd,
            &comp_model_rd_cur, ref_skip_rd, &is_newmv_searched);
      }
    }
    // Update stats for best compound type.
    if (best_rd_cur < *rd) {
      update_best_info(mbmi, rd, &best_type_stats, best_rd_cur,
                       comp_model_rd_cur, comp_type_rate);
      if (cur_type >= COMPOUND_WEDGE) {
        assert(masked_compound_used);
        memcpy(buffers->tmp_best_mask_buf, xd->seg_mask, mask_len);
        if (is_newmv_searched && cur_type == COMPOUND_WEDGE) {
          av2_copy_array(best_mv, mbmi->mv, 2);
          best_tmp_rate_mv = tmp_rate_mv;
        }
      }
    }
    // Reset to original mvs for next iteration.
    av2_copy_array(mbmi->mv, cur_mv, 2);
  }

  // Update mbmi with the best compound type and associated data.
  if (mbmi->interinter_comp.type != best_type_stats.best_compound_data.type) {
    mbmi->comp_group_idx =
        best_type_stats.best_compound_data.type >= COMPOUND_WEDGE;
    mbmi->interinter_comp = best_type_stats.best_compound_data;
    memcpy(xd->seg_mask, buffers->tmp_best_mask_buf, mask_len);
    mbmi->cwp_idx = best_type_stats.cwp_idx;
  }
  if (is_newmv_searched && mbmi->interinter_comp.type == COMPOUND_WEDGE) {
    av2_copy_array(mbmi->mv, best_mv, 2);
    rd_stats->rate += best_tmp_rate_mv - *rate_mv;
    *rate_mv = best_tmp_rate_mv;
  }

  restore_dst_buf(xd, *orig_dst, 1);
  return best_type_stats.best_compmode_interinter_cost;
}
