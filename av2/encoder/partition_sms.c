/*
 * Copyright (c) 2026, Alliance for Open Media. All rights reserved
 *
 * Unified SMS partition pre-screener implementation.
 * See partition_sms.h for usage.
 */

#include "av2/encoder/partition_sms.h"
#include "av2/encoder/partition_sms_weights.h"

#include "av2/common/mv.h"
#include "av2/common/pred_common.h"
#include "av2/common/quant_common.h"
#include "av2/encoder/ml.h"
#include "avm_ports/avm_once.h"
#include "avm_ports/system_state.h"
#include "config/av2_rtcd.h"

#include <assert.h>

#include "config/avm_config.h"

#if ARCH_X86
// On 32-bit x86, scalar float operations run on the x87 unit, which rounds to
// 64 bits by default. Round to 24 bits like the SSE float operations of the
// SIMD kernels, so av2_intra_mlp_layer() gives the same results whether the C
// or a SIMD version is used. x86-64 already does scalar float math in SSE.
#include "avm_ports/x86.h"
#define FLOATING_POINT_SET_SINGLE_PRECISION \
  unsigned short x87_orig_mode = x87_set_single_precision();
#define FLOATING_POINT_RESTORE_PRECISION x87_set_control_word(x87_orig_mode);
#else
#define FLOATING_POINT_SET_SINGLE_PRECISION
#define FLOATING_POINT_RESTORE_PRECISION
#endif  // ARCH_X86

/* Per-bsize HORZ threshold LUT: [bsize_slot]
 * bsize_slot: 0=128x128, 1=64x64, 2=32x32, 3=16x16, 4=8x8 */
#define SMS_N_BSIZE_SLOTS 5
#define SMS_N_SPLIT_PARTS 4

static const float sms_horz_thresh[SMS_N_BSIZE_SLOTS] = {
  /* 128x128 */ 0.55f,
  /* 64x64   */ 0.20f,
  /* 32x32   */ 0.55f,
  /* 16x16   */ 0.55f,
  /* 8x8     */ 0.55f,
};

/* Map BLOCK_SIZE → bsize_slot (0=128x128 .. 4=8x8). Returns -1 if not tracked.
 */
static int sms_bsize_slot(BLOCK_SIZE bsize) {
  switch (bsize) {
    case BLOCK_128X128: return 0;
    case BLOCK_64X64: return 1;
    case BLOCK_32X32: return 2;
    case BLOCK_16X16: return 3;
    case BLOCK_8X8: return 4;
    default: return -1;
  }
}

/* -------------------------------------------------------------------
 * Feature extraction
 * ------------------------------------------------------------------- */

/* Average TMVP MVs over a rectangular region (mi_row, mi_col, mi_h×mi_w).
 * Returns zero MV when TMVP is unavailable or all sampled entries are invalid.
 * TMVP is stored at 8×8-pixel (TMVP_SHIFT_BITS MI-unit) granularity; the loop
 * steps by that stride so each entry is sampled at most once.  For sub-blocks
 * smaller than the TMVP granularity (e.g. 4×4 quadrants of an 8×8 block, where
 * mi_h = mi_w = 1 < step = 2) the loop still executes once, reading the TMVP
 * entry at the top-left corner of the sub-block. */
static MV get_tmvp_mv_avg(const AV2_COMMON *cm, int mi_row, int mi_col,
                          int mi_h, int mi_w) {
  MV avg = { 0, 0 };
  if (!cm->features.allow_ref_frame_mvs || !cm->tpl_mvs_rows) return avg;

  const int tpl_rows = cm->mi_params.mi_rows >> TMVP_SHIFT_BITS;
  const int tpl_cols = cm->mi_params.mi_cols >> TMVP_SHIFT_BITS;
  const int step = 1 << TMVP_SHIFT_BITS;

  int sum_row = 0, sum_col = 0, count = 0;
  for (int r = mi_row; r < mi_row + mi_h; r += step) {
    for (int c = mi_col; c < mi_col + mi_w; c += step) {
      const int tr = r >> TMVP_SHIFT_BITS;
      const int tc = c >> TMVP_SHIFT_BITS;
      if (tr < 0 || tr >= tpl_rows || tc < 0 || tc >= tpl_cols) continue;
      const TPL_MV_REF *tpl = &cm->tpl_mvs_rows[tr][tc];
      if (tpl->mfmv0.as_int == INVALID_MV) continue;
      sum_row += tpl->mfmv0.as_mv.row;
      sum_col += tpl->mfmv0.as_mv.col;
      count++;
    }
  }
  if (count > 0) {
    avg.row = sum_row / count;
    avg.col = sum_col / count;
  }
  return avg;
}

/* Features: block/sub-block/rect-half SSE and variance, whole-block and
 * sub-block TMVP motion vectors, above/left neighbor context, resolution and
 * pyramid level, and derived terms (dc_q, SSE spread, SSE/variance asymmetry,
 * MV std-dev, MV split interactions). */

static void extract_sms_features(const AV2_COMP *cpi, const MACROBLOCK *x,
                                 const SIMPLE_MOTION_DATA_TREE *sms_tree,
                                 int mi_row, int mi_col, BLOCK_SIZE bsize,
                                 float *feat) {
  const AV2_COMMON *const cm = &cpi->common;
  const MACROBLOCKD *const xd = &x->e_mbd;
  int f = 0;

  /* Gather sub-block pointers */
  const SIMPLE_MOTION_DATA_TREE *q[SMS_N_SPLIT_PARTS];
  for (int i = 0; i < SMS_N_SPLIT_PARTS; ++i) q[i] = sms_tree->split[i];

  /* Gather rect SSE/var (h0,h1,v0,v1) */
  float rect_sse[SMS_N_SPLIT_PARTS] = { 0 },
        rect_var[SMS_N_SPLIT_PARTS] = { 0 };
  if (sms_tree->sms_rect_valid) {
    for (int i = 0; i < SMS_N_SPLIT_PARTS; ++i) {
      rect_sse[i] = (float)sms_tree->sms_rect_feat[2 * i];
      rect_var[i] = (float)sms_tree->sms_rect_feat[2 * i + 1];
    }
  }

  feat[f++] = log1pf((float)sms_tree->sms_none_feat[0]);
  for (int i = 0; i < SMS_N_SPLIT_PARTS; ++i)
    feat[f++] = q[i] ? log1pf((float)q[i]->sms_none_feat[0]) : 0.0f;
  feat[f++] = log1pf(rect_sse[0]);
  feat[f++] = log1pf(rect_sse[1]);
  feat[f++] = log1pf(rect_sse[2]);
  feat[f++] = log1pf(rect_sse[3]);

  feat[f++] = log1pf((float)sms_tree->sms_none_feat[1]);
  for (int i = 0; i < SMS_N_SPLIT_PARTS; ++i)
    feat[f++] = q[i] ? log1pf((float)q[i]->sms_none_feat[1]) : 0.0f;
  feat[f++] = log1pf(rect_var[0]);
  feat[f++] = log1pf(rect_var[1]);
  feat[f++] = log1pf(rect_var[2]);
  feat[f++] = log1pf(rect_var[3]);

  const int blk_h = mi_size_high[bsize];
  const int blk_w = mi_size_wide[bsize];
  const int half_h = blk_h / 2;
  const int half_w = blk_w / 2;
  const int qr[SMS_N_SPLIT_PARTS] = { mi_row, mi_row, mi_row + half_h,
                                      mi_row + half_h };
  const int qc[SMS_N_SPLIT_PARTS] = { mi_col, mi_col + half_w, mi_col,
                                      mi_col + half_w };

  const MV tmvp_whole = get_tmvp_mv_avg(cm, mi_row, mi_col, blk_h, blk_w);
  MV tmvp_quad[SMS_N_SPLIT_PARTS];
  for (int i = 0; i < SMS_N_SPLIT_PARTS; ++i)
    tmvp_quad[i] = get_tmvp_mv_avg(cm, qr[i], qc[i], half_h, half_w);

  feat[f++] = (float)tmvp_whole.row / 128.0f;
  for (int i = 0; i < SMS_N_SPLIT_PARTS; ++i)
    feat[f++] = (float)tmvp_quad[i].row / 128.0f;

  feat[f++] = (float)tmvp_whole.col / 128.0f;
  for (int i = 0; i < SMS_N_SPLIT_PARTS; ++i)
    feat[f++] = (float)tmvp_quad[i].col / 128.0f;

  const int has_above = !!xd->above_mbmi;
  const int has_left = !!xd->left_mbmi;
  const BLOCK_SIZE above_bs =
      has_above ? xd->above_mbmi->sb_type[xd->tree_type == CHROMA_PART] : bsize;
  const BLOCK_SIZE left_bs =
      has_left ? xd->left_mbmi->sb_type[xd->tree_type == CHROMA_PART] : bsize;
  feat[f++] = (float)has_above;
  feat[f++] = (float)mi_size_wide_log2[above_bs];
  feat[f++] = (float)mi_size_high_log2[above_bs];
  feat[f++] = (float)has_left;
  feat[f++] = (float)mi_size_wide_log2[left_bs];
  feat[f++] = (float)mi_size_high_log2[left_bs];

  const int min_dim = AVMMIN(cm->width, cm->height);
  feat[f++] = (float)((min_dim >= 480) + (min_dim >= 720));

  feat[f++] = (float)cm->cur_frame->pyramid_level;

  const float eps = 1.0f;

  const int dc_q = av2_dc_quant_QTX(x->qindex, 0,
                                    cm->seq_params.base_y_dc_delta_q, xd->bd) >>
                   (xd->bd - 8);

  const float sse_w = feat[0];
  const float sse_q0 = feat[1], sse_q1 = feat[2], sse_q2 = feat[3],
              sse_q3 = feat[4];
  const float sse_h0 = feat[5], sse_h1 = feat[6];
  const float sse_v0 = feat[7], sse_v1 = feat[8];
  const float var_w = feat[9];
  const float var_h0 = feat[14], var_h1 = feat[15];
  const float var_v0 = feat[16], var_v1 = feat[17];
  const float mr_q0 = feat[19], mr_q1 = feat[20], mr_q2 = feat[21],
              mr_q3 = feat[22];
  const float mc_q0 = feat[24], mc_q1 = feat[25], mc_q2 = feat[26],
              mc_q3 = feat[27];

  const float dc_q_norm = log1pf((float)dc_q) / 10.0f;
  feat[f++] = dc_q_norm;

  float qmax = sse_q0, qmin = sse_q0;
  if (sse_q1 > qmax) qmax = sse_q1;
  if (sse_q1 < qmin) qmin = sse_q1;
  if (sse_q2 > qmax) qmax = sse_q2;
  if (sse_q2 < qmin) qmin = sse_q2;
  if (sse_q3 > qmax) qmax = sse_q3;
  if (sse_q3 < qmin) qmin = sse_q3;
  feat[f++] = (qmax - qmin) / (sse_w + eps);

  feat[f++] = (sse_h0 - sse_h1) / (sse_w + eps);

  feat[f++] = (sse_v0 - sse_v1) / (sse_w + eps);

  const float mr_mean = (mr_q0 + mr_q1 + mr_q2 + mr_q3) * 0.25f;
  feat[f++] = sqrtf(0.25f * ((mr_q0 - mr_mean) * (mr_q0 - mr_mean) +
                             (mr_q1 - mr_mean) * (mr_q1 - mr_mean) +
                             (mr_q2 - mr_mean) * (mr_q2 - mr_mean) +
                             (mr_q3 - mr_mean) * (mr_q3 - mr_mean)));

  const float mc_mean = (mc_q0 + mc_q1 + mc_q2 + mc_q3) * 0.25f;
  feat[f++] = sqrtf(0.25f * ((mc_q0 - mc_mean) * (mc_q0 - mc_mean) +
                             (mc_q1 - mc_mean) * (mc_q1 - mc_mean) +
                             (mc_q2 - mc_mean) * (mc_q2 - mc_mean) +
                             (mc_q3 - mc_mean) * (mc_q3 - mc_mean)));

  feat[f++] = sse_w / (dc_q_norm * dc_q_norm + eps);

  feat[f++] =
      log1pf((sse_q0 + sse_q1 + sse_q2 + sse_q3) / (expm1f(sse_w) + eps));

  feat[f++] = (mr_q0 + mr_q1 - mr_q2 - mr_q3) * 0.5f;
  feat[f++] = (mc_q0 + mc_q1 - mc_q2 - mc_q3) * 0.5f;
  feat[f++] = (mr_q0 + mr_q2 - mr_q1 - mr_q3) * 0.5f;
  feat[f++] = (mc_q0 + mc_q2 - mc_q1 - mc_q3) * 0.5f;

  feat[f++] = (var_h0 - var_h1) / (var_w + eps);

  feat[f++] = (var_v0 - var_v1) / (var_w + eps);

  assert(f == SMS_UNIFIED_IN_DIM && "Feature count mismatch");
}

/* -------------------------------------------------------------------
 * Per-bsize NN configs — weight arrays live in partition_sms_weights.h
 * ------------------------------------------------------------------- */

static const NN_CONFIG sms_nn_configs[SMS_N_BSIZE_SLOTS] = {
  /* 128x128 */ { SMS_UNIFIED_IN_DIM,
                  SMS_UNIFIED_N_CLASSES,
                  2,
                  { SMS_UNIFIED_H1_DIM, SMS_UNIFIED_H2_DIM },
                  { sms_w1_128, sms_w2_128, sms_w3_128 },
                  { sms_b1_128, sms_b2_128, sms_b3_128 } },
  /* 64x64   */
  { SMS_UNIFIED_IN_DIM,
    SMS_UNIFIED_N_CLASSES,
    2,
    { SMS_UNIFIED_H1_DIM, SMS_UNIFIED_H2_DIM },
    { sms_w1_64, sms_w2_64, sms_w3_64 },
    { sms_b1_64, sms_b2_64, sms_b3_64 } },
  /* 32x32   */
  { SMS_UNIFIED_IN_DIM,
    SMS_UNIFIED_N_CLASSES,
    2,
    { SMS_UNIFIED_H1_DIM, SMS_UNIFIED_H2_DIM },
    { sms_w1_32, sms_w2_32, sms_w3_32 },
    { sms_b1_32, sms_b2_32, sms_b3_32 } },
  /* 16x16   */
  { SMS_UNIFIED_IN_DIM,
    SMS_UNIFIED_N_CLASSES,
    2,
    { SMS_UNIFIED_H1_DIM, SMS_UNIFIED_H2_DIM },
    { sms_w1_16, sms_w2_16, sms_w3_16 },
    { sms_b1_16, sms_b2_16, sms_b3_16 } },
  /* 8x8     */
  { SMS_UNIFIED_IN_DIM,
    SMS_UNIFIED_N_CLASSES,
    2,
    { SMS_UNIFIED_H1_DIM, SMS_UNIFIED_H2_DIM },
    { sms_w1_8, sms_w2_8, sms_w3_8 },
    { sms_b1_8, sms_b2_8, sms_b3_8 } },
};

/* Input-major copies of the hidden-layer weights above, so those layers can run
 * through av2_intra_mlp_layer(). That sums each output in the order
 * av2_nn_predict() does (bias, then inputs in order), so the outputs are
 * identical. */
static float sms_w1_t[SMS_N_BSIZE_SLOTS]
                     [SMS_UNIFIED_IN_DIM * SMS_UNIFIED_H1_DIM];
static float sms_w2_t[SMS_N_BSIZE_SLOTS]
                     [SMS_UNIFIED_H1_DIM * SMS_UNIFIED_H2_DIM];
static float sms_w3_t[SMS_N_BSIZE_SLOTS]
                     [SMS_UNIFIED_N_CLASSES * SMS_UNIFIED_H2_DIM];

static void transpose_weights(const float *w, int num_out, int num_in,
                              float *w_t) {
  for (int o = 0; o < num_out; o++)
    for (int i = 0; i < num_in; i++) w_t[i * num_out + o] = w[o * num_in + i];
}

static void init_sms_nn_weights_t(void) {
  for (int s = 0; s < SMS_N_BSIZE_SLOTS; s++) {
    const NN_CONFIG *cfg = &sms_nn_configs[s];
    transpose_weights(cfg->weights[0], SMS_UNIFIED_H1_DIM, SMS_UNIFIED_IN_DIM,
                      sms_w1_t[s]);
    transpose_weights(cfg->weights[1], SMS_UNIFIED_H2_DIM, SMS_UNIFIED_H1_DIM,
                      sms_w2_t[s]);
    transpose_weights(cfg->weights[2], SMS_UNIFIED_N_CLASSES,
                      SMS_UNIFIED_H2_DIM, sms_w3_t[s]);
  }
}

// Same result as av2_nn_predict(feat, &sms_nn_configs[slot], 1, out).
static void sms_nn_predict(int slot, const float *feat, float *out) {
  avm_once(init_sms_nn_weights_t);
  const NN_CONFIG *cfg = &sms_nn_configs[slot];
  float h1[SMS_UNIFIED_H1_DIM], h2[SMS_UNIFIED_H2_DIM];
  FLOATING_POINT_SET_SINGLE_PRECISION
  av2_intra_mlp_layer(feat, SMS_UNIFIED_IN_DIM, sms_w1_t[slot], cfg->bias[0],
                      h1, SMS_UNIFIED_H1_DIM, 1);
  av2_intra_mlp_layer(h1, SMS_UNIFIED_H1_DIM, sms_w2_t[slot], cfg->bias[1], h2,
                      SMS_UNIFIED_H2_DIM, 1);
  av2_intra_mlp_layer(h2, SMS_UNIFIED_H2_DIM, sms_w3_t[slot], cfg->bias[2], out,
                      SMS_UNIFIED_N_CLASSES, 0);
  FLOATING_POINT_RESTORE_PRECISION
  av2_nn_output_prec_reduce(out, SMS_UNIFIED_N_CLASSES);
}

/* -------------------------------------------------------------------
 * Public API — Step 1: compute and cache MLP output
 * ------------------------------------------------------------------- */

void av2_sms_unified_compute(AV2_COMP *const cpi, MACROBLOCK *x,
                             SIMPLE_MOTION_DATA_TREE *sms_tree, int mi_row,
                             int mi_col, BLOCK_SIZE bsize) {
  // Run SMS motion search if not already done — independent of anchor flags.
  av2_sms_run_motion_search(cpi, x, sms_tree, mi_row, mi_col, bsize);
  if (!sms_tree || !sms_tree->sms_none_valid) return;

  avm_clear_system_state();

  const int slot = sms_bsize_slot(bsize);
  if (slot < 0) return;
  float feat[SMS_UNIFIED_IN_DIM];
  extract_sms_features(cpi, x, sms_tree, mi_row, mi_col, bsize, feat);

  sms_nn_predict(slot, feat, sms_tree->sms_unified_probs);
  av2_nn_softmax(sms_tree->sms_unified_probs, sms_tree->sms_unified_probs,
                 SMS_UNIFIED_N_CLASSES);
  sms_tree->sms_unified_valid = 1;
}

/* -------------------------------------------------------------------
 * Public API — Step 2: prune HORZ
 * Called at the rect gate, before HORZ RD search.
 * ------------------------------------------------------------------- */

void av2_sms_unified_prune_horz(const AV2_COMP *cpi,
                                SIMPLE_MOTION_DATA_TREE *sms_tree,
                                PartitionSearchState *part_search_state) {
  if (!sms_tree || !sms_tree->sms_unified_valid) return;
  if (frame_is_intra_only(&cpi->common) || cpi->is_screen_content_type) return;

  const float *probs = sms_tree->sms_unified_probs;
  const int slot = sms_bsize_slot(sms_tree->block_size);
  if (slot < 0) return;

  const bool horz_qualifies =
      sms_horz_thresh[slot] > 0.0f &&
      probs[PARTITION_HORZ] < sms_horz_thresh[slot] &&
      part_search_state->partition_allowed[PARTITION_HORZ];

  if (horz_qualifies) part_search_state->prune_partition[PARTITION_HORZ] = true;
}

// Per-bsize VERT pruning thresholds (2 res buckets × 3 QP buckets × 5 bsize
// slots). Res: 0=min-side<2160, 1=min-side>=2160. QP: 0=qindex<=160,
// 1=qindex<=210, 2=qindex>210. Cols: 0=128x128, 1=64x64, 2=32x32, 3=16x16,
// 4=8x8.
static const float sms_vert_thresh[2][3][5] = {
  // 1080p
  {
      { 0.30f, 0.00f, 0.00f, 0.55f, 0.00f },
      { 0.30f, 0.00f, 0.00f, 0.55f, 0.00f },
      { 0.30f, 0.00f, 0.00f, 0.55f, 0.00f },
  },
  // 4K
  {
      { 0.30f, 0.00f, 0.15f, 0.55f, 0.00f },
      { 0.00f, 0.00f, 0.00f, 0.00f, 0.00f },
      { 0.00f, 0.00f, 0.00f, 0.00f, 0.00f },
  },
};

static int sms_qp_bucket(int qindex, int bit_depth) {
  const int offset = MAXQ_OFFSET * (bit_depth - 8);
  if (qindex <= 160 + offset) return 0;
  if (qindex <= 210 + offset) return 1;
  return 2;
}

static int sms_res_bucket(const AV2_COMMON *cm) {
  return (AVMMIN(cm->width, cm->height) >= 2160) ? 1 : 0;
}

void av2_sms_unified_prune_vert(const AV2_COMP *cpi, const MACROBLOCK *x,
                                SIMPLE_MOTION_DATA_TREE *sms_tree,
                                PartitionSearchState *part_search_state) {
  if (!sms_tree || !sms_tree->sms_unified_valid) return;
  if (frame_is_intra_only(&cpi->common) || cpi->is_screen_content_type) return;

  const float *probs = sms_tree->sms_unified_probs;
  const int slot = sms_bsize_slot(sms_tree->block_size);
  if (slot < 0) return;

  const int rbucket = sms_res_bucket(&cpi->common);
  const int qbucket =
      sms_qp_bucket(x->qindex, cpi->common.seq_params.bit_depth);
  const float thresh = sms_vert_thresh[rbucket][qbucket][slot];

  const bool vert_qualifies =
      thresh > 0.0f && probs[PARTITION_VERT] < thresh &&
      part_search_state->partition_allowed[PARTITION_VERT];

  if (vert_qualifies) part_search_state->prune_partition[PARTITION_VERT] = true;
}
