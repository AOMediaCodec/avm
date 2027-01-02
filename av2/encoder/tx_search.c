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

#include "av2/common/blockd.h"
#include "av2/common/cfl.h"
#include "av2/common/reconintra.h"
#include "av2/encoder/block.h"
#include "av2/encoder/encodetxb.h"
#include "av2/encoder/encodemb.h"
#include "av2/encoder/hybrid_fwd_txfm.h"
#include "av2/common/idct.h"
#include "av2/encoder/model_rd.h"
#include "av2/encoder/random.h"
#include "av2/encoder/rdopt_utils.h"
#include "av2/encoder/tx_prune_model_weights.h"
#include "av2/encoder/tx_search.h"
#include "av2/encoder/tx_cache.h"

#if ARCH_X86
// On 32-bit x86, scalar float operations run on the x87 unit, which rounds to
// 64 bits by default. Round to 24 bits like the SSE/AVX float operations of the
// SIMD kernels, so av2_get_energy_distribution_finer() gives bit-exact results
// whether the C or AVX2 version is used. x86-64 already does scalar float math
// in SSE.
#include "avm_ports/x86.h"
#define FLOATING_POINT_SET_SINGLE_PRECISION \
  unsigned short x87_orig_mode = x87_set_single_precision();
#define FLOATING_POINT_RESTORE_PRECISION x87_set_control_word(x87_orig_mode);
#else
#define FLOATING_POINT_SET_SINGLE_PRECISION
#define FLOATING_POINT_RESTORE_PRECISION
#endif  // ARCH_X86

#if !CONFIG_NN_V2
void av2_init_tx_search_nn_weights(void) {
  for (int t = 0; t < TX_SIZES_ALL; t++) {
    if (av2_tx_type_nnconfig_map_hor[t])
      av2_nn_predict_register(av2_tx_type_nnconfig_map_hor[t]);
    if (av2_tx_type_nnconfig_map_ver[t])
      av2_nn_predict_register(av2_tx_type_nnconfig_map_ver[t]);
  }
}
#endif  // !CONFIG_NN_V2

struct rdcost_block_args {
  const AV2_COMP *cpi;
  MACROBLOCK *x;
  ENTROPY_CONTEXT t_above[MAX_MIB_SIZE];
  ENTROPY_CONTEXT t_left[MAX_MIB_SIZE];
  RD_STATS rd_stats;
  int64_t current_rd;
  int64_t best_rd;
  int exit_early;
  int incomplete_exit;
  FAST_TX_SEARCH_MODE ftxs_mode;
  int skip_trellis;
};

typedef struct {
  int64_t rd;
  int txb_entropy_ctx;
  TX_TYPE tx_type;
} TxCandidateInfo;

// Mapping of index to IST kernel set (for encoder search only)
static const uint8_t ist_intra_stx_mapping[IST_SET_SIZE][IST_SET_SIZE] = {
  { 6, 1, 0, 5, 4, 3, 2 },  // DC_PRED
  { 1, 6, 0, 4, 2, 5, 3 },  // V_PRED, H_PRED, SMOOTH_V_PREDï¼Œ SMOOTH_H_PRED
  { 2, 6, 0, 5, 1, 4, 3 },  // D45_PRED
  { 3, 4, 6, 1, 0, 2, 5 },  // D135_PRED
  { 4, 1, 3, 6, 0, 5, 2 },  // D113_PRED, D157_PRED
  { 5, 0, 6, 2, 1, 4, 3 },  // D203_PRED, D67_PRED
  { 6, 1, 0, 5, 4, 3, 2 },  // SMOOTH_PRED
};
static const uint8_t
    ist_intra_stx_mapping_ADST_ADST[IST_SET_SIZE][IST_REDUCED_SET_SIZE] = {
      { 3, 1, 0, 2 },  // DC_PRED
      { 1, 3, 0, 2 },  // V_PRED, H_PRED, SMOOTH_V_PREDï¼Œ SMOOTH_H_PRED
      { 1, 3, 0, 2 },  // D45_PRED
      { 0, 2, 3, 1 },  // D135_PRED
      { 2, 1, 0, 3 },  // D113_PRED, D157_PRED
      { 1, 0, 3, 2 },  // D203_PRED, D67_PRED
      { 3, 1, 0, 2 },  // SMOOTH_PRED
    };

// origin_threshold * 128 / 100
static const uint32_t skip_pred_threshold[3][BLOCK_SIZES_ALL] = {
  {
      64, 64, 64, 70, 60, 60, 68, 68, 68, 68, 68, 68, 68, 68, 68,
      68, 68, 68, 68, 64, 64, 70, 70, 68, 68, 60, 60, 68, 68,
  },
  {
      88, 88, 88, 86, 87, 87, 68, 68, 68, 68, 68, 68, 68, 68, 68,
      68, 68, 68, 68, 88, 88, 86, 86, 68, 68, 87, 87, 68, 68,
  },
  {
      90, 93, 93, 90, 93, 93, 74, 74, 74, 74, 74, 74, 74, 74, 74,
      74, 74, 74, 74, 90, 90, 90, 90, 74, 74, 93, 93, 74, 74,
  },
};

// lookup table for predict_skip_txfm
// int max_tx_size = max_txsize_rect_lookup[bsize];
// if (tx_size_high[max_tx_size] > 16 || tx_size_wide[max_tx_size] > 16)
//   max_tx_size = AVMMIN(max_txsize_lookup[bsize], TX_16X16);
static const TX_SIZE max_predict_sf_tx_size[BLOCK_SIZES_ALL] = {
  TX_4X4,   TX_4X8,   TX_8X4,   TX_8X8,   TX_8X16,  TX_16X8,
  TX_16X16, TX_16X16, TX_16X16, TX_16X16, TX_16X16, TX_16X16,
  TX_16X16, TX_16X16, TX_16X16, TX_16X16, TX_16X16, TX_16X16,
  TX_16X16, TX_4X16,  TX_16X4,  TX_8X8,   TX_8X8,   TX_16X16,
  TX_16X16, TX_4X16,  TX_16X4,  TX_8X16,  TX_16X8,
};

// look-up table for sqrt of number of pixels in a transform block
// rounded up to the nearest integer.
// Note that width or height of 64 is considered 32 instead.
static const int sqrt_tx_pixels_2d[TX_SIZES_ALL] = {
  4, 8, 16, 32, 32, 6,  6,  12, 12, 23, 23, 32, 32,
  8, 8, 16, 16, 23, 23, 11, 11, 16, 16, 11, 11,
};

// look-up table of transform partition type pruning level used to prune the
// evaluation of transform partition type based on none rd.
static const int tx_partition_prune_level[2][6] = { { 0, 1, 3, 3, 2, 3 },
                                                    { 0, 1, 2, 1, 2, 3 } };

// look-up table of transform type pruning level used to prune the evaluation of
// transform type based on best rd and eob.
static const int tx_type_prune_level[2][6] = {
  { 0, 1, 2, 1, 2, 3 },  // eob >= max_eob / 8
  { 0, 1, 3, 3, 2, 3 }   // eob < max_eob / 8
};
static const int tx_type_prune_level_3regions[3][6] = {
  { 0, 1, 2, 1, 1, 3 },  // eob >= max_eob / 4
  { 0, 1, 2, 1, 2, 3 },  // max_eob / 12 <= eob < max_eob / 4
  { 0, 1, 3, 3, 3, 3 },  // eob < max_eob / 12
};
static INLINE uint32_t get_block_residue_hash(MACROBLOCK *x, BLOCK_SIZE bsize) {
  const int rows = block_size_high[bsize];
  const int cols = block_size_wide[bsize];
  const int16_t *diff = x->plane[0].src_diff;
  const uint32_t hash =
      av2_get_crc32c_value(&x->txfm_search_info.mb_rd_record->crc_calculator,
                           (uint8_t *)diff, 2 * rows * cols);
  return (hash << 5) + bsize;
}

static INLINE int32_t find_mb_rd_info(const MB_RD_RECORD *const mb_rd_record,
                                      const int64_t ref_best_rd,
                                      const uint32_t hash) {
  int32_t match_index = -1;
  if (ref_best_rd != INT64_MAX) {
    for (int i = 0; i < mb_rd_record->num; ++i) {
      const int index = (mb_rd_record->index_start + i) % RD_RECORD_BUFFER_LEN;
      // If there is a match in the tx_rd_record, fetch the RD decision and
      // terminate early.
      if (mb_rd_record->tx_rd_info[index].hash_value == hash) {
        match_index = index;
        break;
      }
    }
  }
  return match_index;
}

static AVM_INLINE void fetch_tx_rd_info(int n4,
                                        const MB_RD_INFO *const tx_rd_info,
                                        RD_STATS *const rd_stats,
                                        MACROBLOCK *const x) {
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  mbmi->tx_size = tx_rd_info->tx_size;
  memcpy(x->txfm_search_info.blk_skip[AVM_PLANE_Y], tx_rd_info->blk_skip,
         sizeof(*tx_rd_info->blk_skip) * n4);
  av2_copy(mbmi->tx_partition_type, tx_rd_info->tx_partition_type);
  av2_copy_array(xd->tx_type_map, tx_rd_info->tx_type_map, n4);
  *rd_stats = tx_rd_info->rd_stats;
}

// Compute the pixel domain distortion from diff on all visible 4x4s in the
// transform block.
static INLINE int64_t pixel_diff_dist(const AV2_COMMON *cm, const MACROBLOCK *x,
                                      int plane, int blk_row, int blk_col,
                                      BLOCK_SIZE plane_bsize, int txb_cols,
                                      int txb_rows,
                                      unsigned int *block_mse_q8) {
  int visible_rows, visible_cols;
  const MACROBLOCKD *xd = &x->e_mbd;
  get_visible_dimensions(xd, plane, blk_col, blk_row, txb_cols, txb_rows,
                         cm->width, cm->height, &visible_cols, &visible_rows);
  const int diff_stride = block_size_wide[plane_bsize];
  const int16_t *diff = x->plane[plane].src_diff;

  diff += ((blk_row * diff_stride + blk_col) << MI_SIZE_LOG2);
  uint64_t sse;
  if (visible_cols > 0 && visible_rows > 0) {
    sse = avm_sum_squares_2d_i16(diff, diff_stride, visible_cols, visible_rows);
  } else {
    sse = 0;
  }
  if (block_mse_q8 != NULL) {
    if (visible_cols > 0 && visible_rows > 0) {
      const int n = visible_cols * visible_rows;
      if (LIKELY((n & (n - 1)) == 0)) {
        *block_mse_q8 = (unsigned int)((sse << 8) >> get_msb(n));
      } else {
        *block_mse_q8 = (unsigned int)((256 * sse) / n);
      }
    } else {
      *block_mse_q8 = 0;
    }
  }
  return sse;
}

// Computes the residual block's SSE and mean on all visible 4x4s in the
// transform block
static INLINE int64_t pixel_diff_stats(
    MACROBLOCK *x, int plane, int blk_row, int blk_col,
    const BLOCK_SIZE plane_bsize, const TX_SIZE tx_size,
    unsigned int *block_mse_q8, int64_t *per_px_mean, uint64_t *block_var) {
  int visible_rows, visible_cols;
  const MACROBLOCKD *xd = &x->e_mbd;
  get_txb_dimensions(xd, plane, plane_bsize, blk_row, blk_col,
                     tx_size_wide[tx_size], tx_size_high[tx_size], NULL, NULL,
                     &visible_cols, &visible_rows);
  const int diff_stride = block_size_wide[plane_bsize];
  const int16_t *diff = x->plane[plane].src_diff;

  diff += ((blk_row * diff_stride + blk_col) << MI_SIZE_LOG2);
  uint64_t sse = 0;
  int sum = 0;
  sse = avm_sum_sse_2d_i16(diff, diff_stride, visible_cols, visible_rows, &sum);
  if (visible_cols > 0 && visible_rows > 0) {
    const int n = visible_cols * visible_rows;
    if (LIKELY((n & (n - 1)) == 0)) {
      // For power-of-two n = 2^shift, 1.0 / n is exact in IEEE-754 double and
      // |sum| < 2^24, sum^2 < 2^48 < 2^53, 256 * sse < 2^44 < 2^53 even at
      // 12-bit 64x64, so integer right shifts are bit-exact with the FP path.
      const int shift = get_msb(n);
      const uint64_t abs_sum =
          (uint64_t)(sum < 0 ? -(int64_t)sum : (int64_t)sum);
      const int64_t abs_mean = (int64_t)(abs_sum >> shift) << 7;
      *per_px_mean = sum > 0 ? abs_mean : -abs_mean;
      *block_mse_q8 = (unsigned int)((sse << 8) >> shift);
      *block_var = sse - ((abs_sum * abs_sum) >> shift);
    } else {
      avm_clear_system_state();
      double norm_factor = 1.0 / n;
      int sign_sum = sum > 0 ? 1 : -1;
      // Conversion to transform domain
      *per_px_mean = (int64_t)(norm_factor * abs(sum)) << 7;
      *per_px_mean = sign_sum * (*per_px_mean);
      *block_mse_q8 = (unsigned int)(norm_factor * (256 * sse));
      *block_var = (uint64_t)(sse - (uint64_t)(norm_factor * sum * sum));
    }
  } else {
    *block_mse_q8 = UINT_MAX;
  }
  return sse;
}

// Uses simple features on top of DCT coefficients to quickly predict
// whether optimal RD decision is to skip encoding the residual.
// The sse value is stored in dist.
static int predict_skip_txfm(const AV2_COMMON *cm, MACROBLOCK *x,
                             BLOCK_SIZE bsize, int64_t *dist,
                             int reduced_tx_set) {
  const TxfmSearchParams *txfm_params = &x->txfm_search_params;
  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  const MACROBLOCKD *xd = &x->e_mbd;
  (void)cm;

  const int32_t dc_q =
      av2_dc_quant_QTX(x->qindex, 0, cm->seq_params.base_y_dc_delta_q, xd->bd);

  *dist = pixel_diff_dist(cm, x, 0, 0, 0, bsize, block_size_wide[bsize],
                          block_size_high[bsize], NULL);

  const int64_t mse = *dist / bw / bh;
  // Normalized quantizer takes the transform upscaling factor (8 for tx size
  // smaller than 32) into account.
  const int32_t normalized_dc_q =
      ROUND_POWER_OF_TWO(dc_q, (3 + QUANT_TABLE_BITS));

  const int64_t mse_thresh = (int64_t)normalized_dc_q * normalized_dc_q / 8;
  // For faster early skip decision, use dist to compare against threshold so
  // that quality risk is less for the skip=1 decision. Otherwise, use mse
  // since the fwd_txfm coeff checks will take care of quality
  // TODO(any): Use dist to return 0 when skip_txfm_level is 1
  int64_t pred_err = (txfm_params->skip_txfm_level >= 2) ? *dist : mse;
  // Predict not to skip when error is larger than threshold.
  if (pred_err > mse_thresh) return 0;
  // Return as skip otherwise for aggressive early skip
  else if (txfm_params->skip_txfm_level >= 2)
    return 1;

  const int max_tx_size = max_predict_sf_tx_size[bsize];
  const int tx_h = tx_size_high[max_tx_size];
  const int tx_w = tx_size_wide[max_tx_size];
  DECLARE_ALIGNED(32, tran_low_t, coefs[32 * 32]);
  TxfmParam param;
  param.primary_tx_type = DCT_DCT;
  param.tx_size = max_tx_size;
  param.bd = xd->bd;
  param.lossless = 0;
  param.use_ddt =
      replace_adst_by_ddt(cm->seq_params.enable_inter_ddt,
                          cm->features.allow_screen_content_tools, xd);
  param.tx_set_type = av2_get_ext_tx_set_type(
      param.tx_size, is_inter_block(xd->mi[0], xd->tree_type), reduced_tx_set);
  const int bd_idx = (xd->bd == 8) ? 0 : ((xd->bd == 10) ? 1 : 2);
  const uint32_t max_qcoef_thresh = skip_pred_threshold[bd_idx][bsize];
  const int16_t *src_diff = x->plane[0].src_diff;
  const int n_coeff = tx_w * tx_h;

  const int32_t ac_q = av2_ac_quant_QTX(x->qindex, 0, 0, xd->bd);
  const uint32_t dc_thresh =
      (uint32_t)ROUND_POWER_OF_TWO((max_qcoef_thresh * dc_q), QUANT_TABLE_BITS);
  const uint32_t ac_thresh =
      (uint32_t)ROUND_POWER_OF_TWO((max_qcoef_thresh * ac_q), QUANT_TABLE_BITS);

  for (int row = 0; row < bh; row += tx_h) {
    for (int col = 0; col < bw; col += tx_w) {
      av2_fwd_txfm(src_diff + col, coefs, bw, &param);
      // Operating on TX domain, not pixels; we want the QTX quantizers
      const uint32_t dc_coef = (((uint32_t)abs(coefs[0])) << 7);
      if (dc_coef >= dc_thresh) return 0;
      for (int i = 1; i < n_coeff; ++i) {
        const uint32_t ac_coef = (((uint32_t)abs(coefs[i])) << 7);
        if (ac_coef >= ac_thresh) return 0;
      }
    }
    src_diff += tx_h * bw;
  }
  return 1;
}

// Used to set proper context for early termination with skip = 1.
static AVM_INLINE void set_skip_txfm(MACROBLOCK *x, RD_STATS *rd_stats,
                                     BLOCK_SIZE bsize, int64_t dist,
                                     const AV2_COMMON *cm) {
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const int n4 = bsize_to_num_blk(bsize);
  const TX_SIZE tx_size = max_txsize_rect_lookup[bsize];
  memset(xd->tx_type_map, DCT_DCT, sizeof(xd->tx_type_map[0]) * n4);
  const int num_4x4_blk_chroma =
      (xd->plane[1].height * xd->plane[1].width) >> (2 * MI_SIZE_LOG2);
  memset(xd->cctx_type_map, CCTX_NONE,
         sizeof(xd->cctx_type_map[0]) * num_4x4_blk_chroma);
  memset(mbmi->tx_partition_type, TX_PARTITION_NONE,
         sizeof(mbmi->tx_partition_type));
  mbmi->tx_size = tx_size;
  for (int i = 0; i < n4; ++i)
    set_blk_skip(x->txfm_search_info.blk_skip[0], i, 1);
  rd_stats->skip_txfm = 1;
  dist = ROUND_POWER_OF_TWO(dist, (xd->bd - 8) * 2);
  rd_stats->dist = rd_stats->sse = (dist << 4);
  // Though decision is to make the block as skip based on luma stats,
  // it is possible that block becomes non skip after chroma rd. In addition
  // intermediate non skip costs calculated by caller function will be
  // incorrect, if rate is set as  zero (i.e., if zero_blk_rate is not
  // accounted). Hence intermediate rate is populated to code the luma tx blks
  // as skip, the caller function based on final rd decision (i.e., skip vs
  // non-skip) sets the final rate accordingly. Here the rate populated
  // corresponds to coding all the tx blocks with zero_blk_rate (based on max tx
  // size possible) in the current block. Eg: For 128*128 block, rate would be
  // 4 * zero_blk_rate where zero_blk_rate corresponds to coding of one 64x64 tx
  // block as 'all zeros'
  ENTROPY_CONTEXT ctxa[MAX_MIB_SIZE];
  ENTROPY_CONTEXT ctxl[MAX_MIB_SIZE];
  av2_get_entropy_contexts(bsize, &xd->plane[0], ctxa, ctxl);
  ENTROPY_CONTEXT *ta = ctxa;
  ENTROPY_CONTEXT *tl = ctxl;
  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  TXB_CTX txb_ctx;
  get_txb_ctx(bsize, tx_size, 0, ta, tl, &txb_ctx,
              mbmi->fsc_mode[xd->tree_type == CHROMA_PART] &&
                  cm->seq_params.enable_fsc);
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int pred_mode_ctx =
      (is_inter || mbmi->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
  const int zero_blk_rate =
      x->coeff_costs.coeff_costs[txs_ctx][PLANE_TYPE_Y]
          .txb_skip_cost[pred_mode_ctx][txb_ctx.txb_skip_ctx][1];
  rd_stats->rate = zero_blk_rate *
                   (block_size_wide[bsize] >> tx_size_wide_log2[tx_size]) *
                   (block_size_high[bsize] >> tx_size_high_log2[tx_size]);
}

static AVM_INLINE void save_tx_rd_info(int n4, uint32_t hash,
                                       const MACROBLOCK *const x,
                                       const RD_STATS *const rd_stats,
                                       MB_RD_RECORD *tx_rd_record) {
  int index;
  if (tx_rd_record->num < RD_RECORD_BUFFER_LEN) {
    index =
        (tx_rd_record->index_start + tx_rd_record->num) % RD_RECORD_BUFFER_LEN;
    ++tx_rd_record->num;
  } else {
    index = tx_rd_record->index_start;
    tx_rd_record->index_start =
        (tx_rd_record->index_start + 1) % RD_RECORD_BUFFER_LEN;
  }
  MB_RD_INFO *const tx_rd_info = &tx_rd_record->tx_rd_info[index];
  const MACROBLOCKD *const xd = &x->e_mbd;
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  tx_rd_info->hash_value = hash;
  tx_rd_info->tx_size = mbmi->tx_size;
  memcpy(tx_rd_info->blk_skip, x->txfm_search_info.blk_skip[AVM_PLANE_Y],
         sizeof(*tx_rd_info->blk_skip) * n4);
  av2_copy(tx_rd_info->tx_partition_type, mbmi->tx_partition_type);
  av2_copy_array(tx_rd_info->tx_type_map, xd->tx_type_map, n4);
  tx_rd_info->rd_stats = *rd_stats;
}

// NOTE: CONFIG_COLLECT_RD_STATS has 3 possible values
// 0: Do not collect any RD stats
// 1: Collect RD stats for transform units
// 2: Collect RD stats for partition units
#if CONFIG_COLLECT_RD_STATS

static AVM_INLINE void get_energy_distribution_fine(
    const AV2_COMP *cpi, BLOCK_SIZE bsize, const uint16_t *src, int src_stride,
    const uint16_t *dst, int dst_stride, int need_4th, double *hordist,
    double *verdist) {
  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  unsigned int esq[16] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };

  if (bsize < BLOCK_16X16 || (bsize >= BLOCK_4X16 && bsize <= BLOCK_32X8) ||
      (bsize >= BLOCK_4X32 && bsize <= BLOCK_64X8)) {
    // Special cases: calculate 'esq' values manually, as we don't have 'vf'
    // functions for the 16 (very small) sub-blocks of this block.
    const int w_shift = (bw == 4)    ? 0
                        : (bw == 8)  ? 1
                        : (bw == 16) ? 2
                        : (bw == 32) ? 3
                                     : 4;
    const int h_shift = (bh == 4)    ? 0
                        : (bh == 8)  ? 1
                        : (bh == 16) ? 2
                        : (bh == 32) ? 3
                                     : 4;
    assert(bw <= 64);
    assert(bh <= 64);
    assert(((bw - 1) >> w_shift) + (((bh - 1) >> h_shift) << 2) == 15);
    for (int i = 0; i < bh; ++i)
      for (int j = 0; j < bw; ++j) {
        const int index = (j >> w_shift) + ((i >> h_shift) << 2);
        esq[index] += (src[j + i * src_stride] - dst[j + i * dst_stride]) *
                      (src[j + i * src_stride] - dst[j + i * dst_stride]);
      }
  } else {  // Calculate 'esq' values using 'vf' functions on the 16 sub-blocks.
    const int f_index =
        (bsize < BLOCK_SIZES) ? bsize - BLOCK_16X16 : bsize - BLOCK_8X16;
    assert(f_index >= 0 && f_index < BLOCK_SIZES_ALL);
    const BLOCK_SIZE subsize = (BLOCK_SIZE)f_index;
    assert(block_size_wide[bsize] == 4 * block_size_wide[subsize]);
    assert(block_size_high[bsize] == 4 * block_size_high[subsize]);
    cpi->fn_ptr[subsize].vf(src, src_stride, dst, dst_stride, &esq[0]);
    cpi->fn_ptr[subsize].vf(src + bw / 4, src_stride, dst + bw / 4, dst_stride,
                            &esq[1]);
    cpi->fn_ptr[subsize].vf(src + bw / 2, src_stride, dst + bw / 2, dst_stride,
                            &esq[2]);
    cpi->fn_ptr[subsize].vf(src + 3 * bw / 4, src_stride, dst + 3 * bw / 4,
                            dst_stride, &esq[3]);
    src += bh / 4 * src_stride;
    dst += bh / 4 * dst_stride;

    cpi->fn_ptr[subsize].vf(src, src_stride, dst, dst_stride, &esq[4]);
    cpi->fn_ptr[subsize].vf(src + bw / 4, src_stride, dst + bw / 4, dst_stride,
                            &esq[5]);
    cpi->fn_ptr[subsize].vf(src + bw / 2, src_stride, dst + bw / 2, dst_stride,
                            &esq[6]);
    cpi->fn_ptr[subsize].vf(src + 3 * bw / 4, src_stride, dst + 3 * bw / 4,
                            dst_stride, &esq[7]);
    src += bh / 4 * src_stride;
    dst += bh / 4 * dst_stride;

    cpi->fn_ptr[subsize].vf(src, src_stride, dst, dst_stride, &esq[8]);
    cpi->fn_ptr[subsize].vf(src + bw / 4, src_stride, dst + bw / 4, dst_stride,
                            &esq[9]);
    cpi->fn_ptr[subsize].vf(src + bw / 2, src_stride, dst + bw / 2, dst_stride,
                            &esq[10]);
    cpi->fn_ptr[subsize].vf(src + 3 * bw / 4, src_stride, dst + 3 * bw / 4,
                            dst_stride, &esq[11]);
    src += bh / 4 * src_stride;
    dst += bh / 4 * dst_stride;

    cpi->fn_ptr[subsize].vf(src, src_stride, dst, dst_stride, &esq[12]);
    cpi->fn_ptr[subsize].vf(src + bw / 4, src_stride, dst + bw / 4, dst_stride,
                            &esq[13]);
    cpi->fn_ptr[subsize].vf(src + bw / 2, src_stride, dst + bw / 2, dst_stride,
                            &esq[14]);
    cpi->fn_ptr[subsize].vf(src + 3 * bw / 4, src_stride, dst + 3 * bw / 4,
                            dst_stride, &esq[15]);
  }

  double total = (double)esq[0] + esq[1] + esq[2] + esq[3] + esq[4] + esq[5] +
                 esq[6] + esq[7] + esq[8] + esq[9] + esq[10] + esq[11] +
                 esq[12] + esq[13] + esq[14] + esq[15];
  if (total > 0) {
    const double e_recip = 1.0 / total;
    hordist[0] = ((double)esq[0] + esq[4] + esq[8] + esq[12]) * e_recip;
    hordist[1] = ((double)esq[1] + esq[5] + esq[9] + esq[13]) * e_recip;
    hordist[2] = ((double)esq[2] + esq[6] + esq[10] + esq[14]) * e_recip;
    if (need_4th) {
      hordist[3] = ((double)esq[3] + esq[7] + esq[11] + esq[15]) * e_recip;
    }
    verdist[0] = ((double)esq[0] + esq[1] + esq[2] + esq[3]) * e_recip;
    verdist[1] = ((double)esq[4] + esq[5] + esq[6] + esq[7]) * e_recip;
    verdist[2] = ((double)esq[8] + esq[9] + esq[10] + esq[11]) * e_recip;
    if (need_4th) {
      verdist[3] = ((double)esq[12] + esq[13] + esq[14] + esq[15]) * e_recip;
    }
  } else {
    hordist[0] = verdist[0] = 0.25;
    hordist[1] = verdist[1] = 0.25;
    hordist[2] = verdist[2] = 0.25;
    if (need_4th) {
      hordist[3] = verdist[3] = 0.25;
    }
  }
}

static double get_sse_norm(const int16_t *diff, int stride, int w, int h) {
  double sum = 0.0;
  for (int j = 0; j < h; ++j) {
    for (int i = 0; i < w; ++i) {
      const int err = diff[j * stride + i];
      sum += err * err;
    }
  }
  assert(w > 0 && h > 0);
  return sum / (w * h);
}

static double get_sad_norm(const int16_t *diff, int stride, int w, int h) {
  double sum = 0.0;
  for (int j = 0; j < h; ++j) {
    for (int i = 0; i < w; ++i) {
      sum += abs(diff[j * stride + i]);
    }
  }
  assert(w > 0 && h > 0);
  return sum / (w * h);
}

static AVM_INLINE void get_2x2_normalized_sses_and_sads(
    const AV2_COMP *const cpi, BLOCK_SIZE tx_bsize, const uint16_t *const src,
    int src_stride, const uint16_t *const dst, int dst_stride,
    const int16_t *const src_diff, int diff_stride, double *const sse_norm_arr,
    double *const sad_norm_arr) {
  const BLOCK_SIZE tx_bsize_half =
      get_partition_subsize(tx_bsize, PARTITION_SPLIT);
  if (tx_bsize_half == BLOCK_INVALID) {  // manually calculate stats
    const int half_width = block_size_wide[tx_bsize] / 2;
    const int half_height = block_size_high[tx_bsize] / 2;
    for (int row = 0; row < 2; ++row) {
      for (int col = 0; col < 2; ++col) {
        const int16_t *const this_src_diff =
            src_diff + row * half_height * diff_stride + col * half_width;
        if (sse_norm_arr) {
          sse_norm_arr[row * 2 + col] =
              get_sse_norm(this_src_diff, diff_stride, half_width, half_height);
        }
        if (sad_norm_arr) {
          sad_norm_arr[row * 2 + col] =
              get_sad_norm(this_src_diff, diff_stride, half_width, half_height);
        }
      }
    }
  } else {  // use function pointers to calculate stats
    const int half_width = block_size_wide[tx_bsize_half];
    const int half_height = block_size_high[tx_bsize_half];
    const int num_samples_half = half_width * half_height;
    for (int row = 0; row < 2; ++row) {
      for (int col = 0; col < 2; ++col) {
        const uint16_t *const this_src =
            src + row * half_height * src_stride + col * half_width;
        const uint16_t *const this_dst =
            dst + row * half_height * dst_stride + col * half_width;

        if (sse_norm_arr) {
          unsigned int this_sse;
          cpi->fn_ptr[tx_bsize_half].vf(this_src, src_stride, this_dst,
                                        dst_stride, &this_sse);
          sse_norm_arr[row * 2 + col] = (double)this_sse / num_samples_half;
        }

        if (sad_norm_arr) {
          const unsigned int this_sad = cpi->fn_ptr[tx_bsize_half].sdf(
              this_src, src_stride, this_dst, dst_stride);
          sad_norm_arr[row * 2 + col] = (double)this_sad / num_samples_half;
        }
      }
    }
  }
}

#if CONFIG_COLLECT_RD_STATS == 1
static double get_mean(const int16_t *diff, int stride, int w, int h) {
  double sum = 0.0;
  for (int j = 0; j < h; ++j) {
    for (int i = 0; i < w; ++i) {
      sum += diff[j * stride + i];
    }
  }
  assert(w > 0 && h > 0);
  return sum / (w * h);
}
static AVM_INLINE void PrintTransformUnitStats(
    const AV2_COMP *const cpi, MACROBLOCK *x, const RD_STATS *const rd_stats,
    int blk_row, int blk_col, BLOCK_SIZE plane_bsize, TX_SIZE tx_size,
    PRIMARY_TX_TYPE primary_tx_type, int64_t rd) {
  if (rd_stats->rate == INT_MAX || rd_stats->dist == INT64_MAX) return;

  // Generate small sample to restrict output size.
  static unsigned int seed = 21743;
  if (lcg_rand16(&seed) % 256 > 0) return;

  const char output_file[] = "tu_stats.txt";
  FILE *fout = fopen(output_file, "a");
  if (!fout) return;

  const int tx_bsize = enc_txsize_to_bsize[tx_size];
  const MACROBLOCKD *const xd = &x->e_mbd;
  const int plane = 0;
  struct macroblock_plane *const p = &x->plane[plane];
  const struct macroblockd_plane *const pd = &xd->plane[plane];
  const int txw = tx_size_wide[tx_size];
  const int txh = tx_size_high[tx_size];
  const int dequant_shift = xd->bd - 5;

  const int q_step =
      ROUND_POWER_OF_TWO(p->dequant_QTX[1], QUANT_TABLE_BITS) >> dequant_shift;

  const int num_samples = txw * txh;

  const double rate_norm = (double)rd_stats->rate / num_samples;
  const double dist_norm = (double)rd_stats->dist / num_samples;

  fprintf(fout, "%g %g", rate_norm, dist_norm);

  const int src_stride = p->src.stride;
  const uint16_t *const src =
      &p->src.buf[(blk_row * src_stride + blk_col) << MI_SIZE_LOG2];
  const int dst_stride = pd->dst.stride;
  const uint16_t *const dst =
      &pd->dst.buf[(blk_row * dst_stride + blk_col) << MI_SIZE_LOG2];
  unsigned int sse;
  cpi->fn_ptr[tx_bsize].vf(src, src_stride, dst, dst_stride, &sse);
  const double sse_norm = (double)sse / num_samples;

  const unsigned int sad =
      cpi->fn_ptr[tx_bsize].sdf(src, src_stride, dst, dst_stride);
  const double sad_norm = (double)sad / num_samples;

  fprintf(fout, " %g %g", sse_norm, sad_norm);

  const int diff_stride = block_size_wide[plane_bsize];
  const int16_t *const src_diff =
      &p->src_diff[(blk_row * diff_stride + blk_col) << MI_SIZE_LOG2];

  double sse_norm_arr[4], sad_norm_arr[4];
  get_2x2_normalized_sses_and_sads(cpi, tx_bsize, src, src_stride, dst,
                                   dst_stride, src_diff, diff_stride,
                                   sse_norm_arr, sad_norm_arr);
  for (int i = 0; i < 4; ++i) {
    fprintf(fout, " %g", sse_norm_arr[i]);
  }
  for (int i = 0; i < 4; ++i) {
    fprintf(fout, " %g", sad_norm_arr[i]);
  }

  const TX_TYPE_1D tx_type_1d_row = htx_tab[primary_tx_type];
  const TX_TYPE_1D tx_type_1d_col = vtx_tab[primary_tx_type];

  fprintf(fout, " %d %d %d %d %d", q_step, tx_size_wide[tx_size],
          tx_size_high[tx_size], tx_type_1d_row, tx_type_1d_col);

  int model_rate;
  int64_t model_dist;
  model_rd_sse_fn[MODELRD_CURVFIT](cpi, x, tx_bsize, plane, sse, num_samples,
                                   &model_rate, &model_dist);
  const double model_rate_norm = (double)model_rate / num_samples;
  const double model_dist_norm = (double)model_dist / num_samples;
  fprintf(fout, " %g %g", model_rate_norm, model_dist_norm);

  const double mean = get_mean(src_diff, diff_stride, txw, txh);
  float hor_corr, vert_corr;
  av2_get_horver_correlation_full(src_diff, diff_stride, txw, txh, &hor_corr,
                                  &vert_corr);
  fprintf(fout, " %g %g %g", mean, hor_corr, vert_corr);

  double hdist[4] = { 0 }, vdist[4] = { 0 };
  get_energy_distribution_fine(cpi, tx_bsize, src, src_stride, dst, dst_stride,
                               1, hdist, vdist);
  fprintf(fout, " %g %g %g %g %g %g %g %g", hdist[0], hdist[1], hdist[2],
          hdist[3], vdist[0], vdist[1], vdist[2], vdist[3]);

  fprintf(fout, " %d %" PRId64, x->rdmult, rd);

  fprintf(fout, "\n");
  fclose(fout);
}
#endif  // CONFIG_COLLECT_RD_STATS == 1

#if CONFIG_COLLECT_RD_STATS >= 2
static int64_t get_sse(const AV2_COMP *cpi, const MACROBLOCK *x) {
  const AV2_COMMON *cm = &cpi->common;
  const int num_planes = av2_num_planes(cm);
  const MACROBLOCKD *xd = &x->e_mbd;
  const MB_MODE_INFO *mbmi = xd->mi[0];
  int64_t total_sse = 0;
  for (int plane = 0; plane < num_planes; ++plane) {
    const struct macroblock_plane *const p = &x->plane[plane];
    const struct macroblockd_plane *const pd = &xd->plane[plane];
    const BLOCK_SIZE bs = get_mb_plane_block_size(
        xd, mbmi, plane, pd->subsampling_x, pd->subsampling_y);
    unsigned int sse;

    if (x->skip_chroma_rd && plane) continue;

    cpi->fn_ptr[bs].vf(p->src.buf, p->src.stride, pd->dst.buf, pd->dst.stride,
                       &sse);
    total_sse += sse;
  }
  total_sse <<= 4;
  return total_sse;
}

static int get_est_rate_dist(const TileDataEnc *tile_data, BLOCK_SIZE bsize,
                             int64_t sse, int *est_residue_cost,
                             int64_t *est_dist) {
  avm_clear_system_state();
  const InterModeRdModel *md = &tile_data->inter_mode_rd_models[bsize];
  if (md->ready) {
    if (sse < md->dist_mean) {
      *est_residue_cost = 0;
      *est_dist = sse;
    } else {
      *est_dist = (int64_t)round(md->dist_mean);
      const double est_ld = md->a * sse + md->b;
      // Clamp estimated rate cost by INT_MAX / 2.
      // TODO(angiebird@google.com): find better solution than clamping.
      if (fabs(est_ld) < 1e-2) {
        *est_residue_cost = INT_MAX / 2;
      } else {
        double est_residue_cost_dbl = ((sse - md->dist_mean) / est_ld);
        if (est_residue_cost_dbl < 0) {
          *est_residue_cost = 0;
        } else {
          *est_residue_cost =
              (int)AVMMIN((int64_t)round(est_residue_cost_dbl), INT_MAX / 2);
        }
      }
      if (*est_residue_cost <= 0) {
        *est_residue_cost = 0;
        *est_dist = sse;
      }
    }
    return 1;
  }
  return 0;
}

static double get_highbd_diff_mean(const uint16_t *src, int src_stride,
                                   const uint16_t *dst, int dst_stride, int w,
                                   int h) {
  double sum = 0.0;
  for (int j = 0; j < h; ++j) {
    for (int i = 0; i < w; ++i) {
      const int diff = src[j * src_stride + i] - dst[j * dst_stride + i];
      sum += diff;
    }
  }
  assert(w > 0 && h > 0);
  return sum / (w * h);
}

static AVM_INLINE void PrintPredictionUnitStats(const AV2_COMP *const cpi,
                                                const TileDataEnc *tile_data,
                                                MACROBLOCK *x,
                                                const RD_STATS *const rd_stats,
                                                BLOCK_SIZE plane_bsize) {
  if (rd_stats->rate == INT_MAX || rd_stats->dist == INT64_MAX) return;

  if (cpi->sf.inter_sf.inter_mode_rd_model_estimation == 1 &&
      (tile_data == NULL ||
       !tile_data->inter_mode_rd_models[plane_bsize].ready))
    return;
  (void)tile_data;
  // Generate small sample to restrict output size.
  static unsigned int seed = 95014;

  if ((lcg_rand16(&seed) % (1 << (14 - num_pels_log2_lookup[plane_bsize]))) !=
      1)
    return;

  const char output_file[] = "pu_stats.txt";
  FILE *fout = fopen(output_file, "a");
  if (!fout) return;

  MACROBLOCKD *const xd = &x->e_mbd;
  const int plane = 0;
  struct macroblock_plane *const p = &x->plane[plane];
  struct macroblockd_plane *pd = &xd->plane[plane];
  const int diff_stride = block_size_wide[plane_bsize];
  int bw, bh;
  get_txb_dimensions(xd, plane, plane_bsize, 0, 0, block_size_wide[plane_bsize],
                     block_size_high[plane_bsize], NULL, NULL, &bw, &bh);
  const int num_samples = bw * bh;
  const int dequant_shift = xd->bd - 5;

  const int q_step =
      ROUND_POWER_OF_TWO(p->dequant_QTX[1], QUANT_TABLE_BITS) >> dequant_shift;

  const int shift = (xd->bd - 8);

  const double rate_norm = (double)rd_stats->rate / num_samples;
  const double dist_norm = (double)rd_stats->dist / num_samples;
  const double rdcost_norm =
      (double)RDCOST(x->rdmult, rd_stats->rate, rd_stats->dist) / num_samples;

  fprintf(fout, "%g %g %g", rate_norm, dist_norm, rdcost_norm);

  const int src_stride = p->src.stride;
  const uint16_t *const src = p->src.buf;
  const int dst_stride = pd->dst.stride;
  const uint16_t *const dst = pd->dst.buf;
  const int16_t *const src_diff = p->src_diff;

  int64_t sse = calculate_sse(xd, p, pd, bw, bh);
  const double sse_norm = (double)sse / num_samples;

  const unsigned int sad =
      cpi->fn_ptr[plane_bsize].sdf(src, src_stride, dst, dst_stride);
  const double sad_norm =
      (double)sad / (1 << num_pels_log2_lookup[plane_bsize]);

  fprintf(fout, " %g %g", sse_norm, sad_norm);

  double sse_norm_arr[4], sad_norm_arr[4];
  get_2x2_normalized_sses_and_sads(cpi, plane_bsize, src, src_stride, dst,
                                   dst_stride, src_diff, diff_stride,
                                   sse_norm_arr, sad_norm_arr);
  if (shift) {
    for (int k = 0; k < 4; ++k) sse_norm_arr[k] /= (1 << (2 * shift));
    for (int k = 0; k < 4; ++k) sad_norm_arr[k] /= (1 << shift);
  }
  for (int i = 0; i < 4; ++i) {
    fprintf(fout, " %g", sse_norm_arr[i]);
  }
  for (int i = 0; i < 4; ++i) {
    fprintf(fout, " %g", sad_norm_arr[i]);
  }

  fprintf(fout, " %d %d %d %d", q_step, x->rdmult, bw, bh);

  int model_rate;
  int64_t model_dist;
  model_rd_sse_fn[MODELRD_CURVFIT](cpi, x, plane_bsize, plane, sse, num_samples,
                                   &model_rate, &model_dist);
  const double model_rdcost_norm =
      (double)RDCOST(x->rdmult, model_rate, model_dist) / num_samples;
  const double model_rate_norm = (double)model_rate / num_samples;
  const double model_dist_norm = (double)model_dist / num_samples;
  fprintf(fout, " %g %g %g", model_rate_norm, model_dist_norm,
          model_rdcost_norm);

  double mean;
  mean = get_highbd_diff_mean(p->src.buf, p->src.stride, pd->dst.buf,
                              pd->dst.stride, bw, bh);
  mean /= (1 << shift);
  float hor_corr, vert_corr;
  av2_get_horver_correlation_full(src_diff, diff_stride, bw, bh, &hor_corr,
                                  &vert_corr);
  fprintf(fout, " %g %g %g", mean, hor_corr, vert_corr);

  double hdist[4] = { 0 }, vdist[4] = { 0 };
  get_energy_distribution_fine(cpi, plane_bsize, src, src_stride, dst,
                               dst_stride, 1, hdist, vdist);
  fprintf(fout, " %g %g %g %g %g %g %g %g", hdist[0], hdist[1], hdist[2],
          hdist[3], vdist[0], vdist[1], vdist[2], vdist[3]);

  if (cpi->sf.inter_sf.inter_mode_rd_model_estimation == 1) {
    assert(tile_data->inter_mode_rd_models[plane_bsize].ready);
    const int64_t overall_sse = get_sse(cpi, x);
    int est_residue_cost = 0;
    int64_t est_dist = 0;
    get_est_rate_dist(tile_data, plane_bsize, overall_sse, &est_residue_cost,
                      &est_dist);
    const double est_residue_cost_norm = (double)est_residue_cost / num_samples;
    const double est_dist_norm = (double)est_dist / num_samples;
    const double est_rdcost_norm =
        (double)RDCOST(x->rdmult, est_residue_cost, est_dist) / num_samples;
    fprintf(fout, " %g %g %g", est_residue_cost_norm, est_dist_norm,
            est_rdcost_norm);
  }

  fprintf(fout, "\n");
  fclose(fout);
}
#endif  // CONFIG_COLLECT_RD_STATS >= 2
#endif  // CONFIG_COLLECT_RD_STATS

static AVM_INLINE void inverse_transform_block_facade(
    MACROBLOCK *const x, int plane, int block, int blk_row, int blk_col,
    int eob, TX_SIZE tx_size, int use_ddt, int reduced_tx_set) {
  if (!eob) return;
  struct macroblock_plane *const p = &x->plane[plane];
  MACROBLOCKD *const xd = &x->e_mbd;
  tran_low_t *dqcoeff = p->dqcoeff + BLOCK_OFFSET(block);
  const PLANE_TYPE plane_type = get_plane_type(plane);
  const TX_TYPE tx_type = av2_get_tx_type(xd, plane_type, blk_row, blk_col,
                                          tx_size, reduced_tx_set);

  struct macroblockd_plane *const pd = &xd->plane[plane];
  const int dst_stride = pd->dst.stride;
  uint16_t *dst =
      &pd->dst.buf[(blk_row * dst_stride + blk_col) << MI_SIZE_LOG2];
  av2_inverse_transform_block(xd, dqcoeff, plane, tx_type, tx_size, dst,
                              dst_stride, eob, use_ddt, reduced_tx_set);
}

static INLINE void recon_intra(const AV2_COMP *cpi, MACROBLOCK *x, int plane,
                               int block, int blk_row, int blk_col,
                               BLOCK_SIZE plane_bsize, TX_SIZE tx_size,
                               const TXB_CTX *const txb_ctx, int skip_trellis,
                               TX_TYPE best_tx_type, int do_quant,
                               int *rate_cost, uint16_t best_eob) {
  const AV2_COMMON *cm = &cpi->common;
  MACROBLOCKD *xd = &x->e_mbd;
  MB_MODE_INFO *mbmi = xd->mi[0];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  if (!is_inter && best_eob &&
      (blk_row + tx_size_high_unit[tx_size] < mi_size_high[plane_bsize] ||
       blk_col + tx_size_wide_unit[tx_size] < mi_size_wide[plane_bsize])) {
    CctxType cctx_type = av2_get_cctx_type(xd, blk_row, blk_col);
    // if the quantized coefficients are stored in the dqcoeff buffer, we don't
    // need to do transform and quantization again.
    if (do_quant) {
      TxfmParam txfm_param_intra;
      QUANT_PARAM quant_param_intra;
      av2_setup_xform(cm, x, plane, tx_size, best_tx_type, cctx_type,
                      &txfm_param_intra);
      av2_setup_quant(tx_size, !skip_trellis,
                      skip_trellis
                          ? (USE_B_QUANT_NO_TRELLIS ? AV2_XFORM_QUANT_B
                                                    : AV2_XFORM_QUANT_FP)
                          : AV2_XFORM_QUANT_FP,
                      cpi->oxcf.q_cfg.quant_b_adapt, &quant_param_intra);
      av2_setup_qmatrix(&cm->quant_params, xd, plane, tx_size,
                        best_tx_type.primary_tx, &quant_param_intra);
      av2_subtract_txb(x, plane, plane_bsize, blk_col, blk_row, tx_size,
                       cm->width, cm->height, best_tx_type.primary_tx);
      const uint8_t fsc_mode =
          ((cm->seq_params.enable_fsc &&
            xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] &&
            plane == PLANE_TYPE_Y) ||
           use_inter_fsc(cm, plane, best_tx_type.primary_tx, 0 /*is_inter*/));
      const TX_CLASS tx_class = tx_type_to_class[best_tx_type.primary_tx];
      int use_tcq =
          tcq_enable(cpi->common.features.tcq_mode,
                     xd->lossless[x->e_mbd.mi[0]->segment_id], plane, tx_class);
      // When enable_trellis_deadzone_boost is set, the increased deadzone
      // is applied for every trellis-quantized block, not only for TCQ.
      int use_deadzone_boost = 0;
      bool use_trellis_quant = quant_param_intra.use_optimize_b && !fsc_mode;
      if (cpi->sf.tx_sf.enable_trellis_deadzone_boost &&
          !xd->lossless[x->e_mbd.mi[0]->segment_id]) {
        use_deadzone_boost = use_trellis_quant;
      } else if (cpi->sf.tx_sf.enable_tcq_deadzone_boost &&
                 !xd->lossless[x->e_mbd.mi[0]->segment_id]) {
        use_deadzone_boost = use_tcq && use_trellis_quant &&
                             cm->quant_params.base_qindex <
                                 cpi->sf.tx_sf.adaptive_tcq_threshold_qidx;
      }
      av2_xform_quant(use_deadzone_boost, cm, x, plane, block, blk_row, blk_col,
                      plane_bsize, &txfm_param_intra, &quant_param_intra);

      if (fsc_mode && quant_param_intra.use_optimize_b) {
        av2_optimize_fsc(cpi, x, plane, block, tx_size, best_tx_type, txb_ctx,
                         rate_cost);
      } else if (quant_param_intra.use_optimize_b) {
        av2_optimize_b(cpi, x, plane, block, tx_size, best_tx_type, cctx_type,
                       txb_ctx, rate_cost, cpi->sf.tx_sf.delay_trellis_start);
      } else {
        bool enable_parity_hiding =
            cm->features.allow_parity_hiding &&
            !xd->lossless[xd->mi[0]->segment_id] && plane == PLANE_TYPE_Y &&
            ph_allowed_tx_types[best_tx_type.primary_tx] &&
            (x->plane[AVM_PLANE_Y].eobs[block] > PHTHRESH);
        if (enable_parity_hiding)
          parity_hiding_trellis_off(cpi, x, plane, block, tx_size,
                                    best_tx_type);
      }
    }

    // In CCTX, reconstruction for U plane relies on dqcoeffs of V plane, so the
    // below operators for U are performed together with V once dqcoeffs of V
    // are obtained.
    if (plane == AVM_PLANE_V) {
      tran_low_t *dqcoeff_c1 =
          x->plane[AVM_PLANE_U].dqcoeff + BLOCK_OFFSET(block);
      tran_low_t *dqcoeff_c2 =
          x->plane[AVM_PLANE_V].dqcoeff + BLOCK_OFFSET(block);
      const int max_chroma_eob = AVMMAX(x->plane[AVM_PLANE_U].eobs[block],
                                        x->plane[AVM_PLANE_V].eobs[block]);
      av2_inv_cross_chroma_tx_block(dqcoeff_c1, dqcoeff_c2, tx_size, cctx_type,
                                    xd->bd);
      inverse_transform_block_facade(
          x, AVM_PLANE_U, block, blk_row, blk_col, max_chroma_eob, tx_size,
          replace_adst_by_ddt(cm->seq_params.enable_inter_ddt,
                              cm->features.allow_screen_content_tools, xd),
          cm->features.reduced_tx_set_used);
      inverse_transform_block_facade(
          x, AVM_PLANE_V, block, blk_row, blk_col, max_chroma_eob, tx_size,
          replace_adst_by_ddt(cm->seq_params.enable_inter_ddt,
                              cm->features.allow_screen_content_tools, xd),
          cm->features.reduced_tx_set_used);
    } else if (plane == AVM_PLANE_Y) {
      inverse_transform_block_facade(
          x, plane, block, blk_row, blk_col, x->plane[plane].eobs[block],
          tx_size,
          replace_adst_by_ddt(cm->seq_params.enable_inter_ddt,
                              cm->features.allow_screen_content_tools, xd),
          cm->features.reduced_tx_set_used);
    }

    // This may happen because of hash collision. The eob stored in the hash
    // table is non-zero, but the real eob is zero. We need to make sure tx_type
    // is DCT_DCT in this case.
    if (plane == 0 && x->plane[plane].eobs[block] == 0 &&
        (best_tx_type.primary_tx != DCT_DCT || best_tx_type.sec_tx > 0)) {
      update_txk_array(xd, blk_row, blk_col, tx_size,
                       MAKE_TX_TYPE_FROM_PRIMARY_TX_TYPE(DCT_DCT));
    }
    if (plane == 0 && x->plane[plane].eobs[block] == 1 &&
        (best_tx_type.primary_tx != DCT_DCT || best_tx_type.sec_tx > 0) &&
        !is_inter) {
      update_txk_array(xd, blk_row, blk_col, tx_size,
                       MAKE_TX_TYPE_FROM_PRIMARY_TX_TYPE(DCT_DCT));
    }
  }
}

static unsigned pixel_dist_visible_only(
    const AV2_COMP *const cpi, const MACROBLOCK *x, const uint16_t *src,
    const int src_stride, const uint16_t *dst, const int dst_stride,
    TX_SIZE tx_size, int txb_rows, int txb_cols, int visible_rows,
    int visible_cols) {
  if (txb_rows == visible_rows && txb_cols == visible_cols) {
    const int tx_bsize = enc_txsize_to_bsize[tx_size];
    unsigned sse;
    cpi->fn_ptr[tx_bsize].vf(src, src_stride, dst, dst_stride, &sse);
    return sse;
  }

  const MACROBLOCKD *xd = &x->e_mbd;
  uint64_t sse64 = avm_highbd_sse_odd_size(src, src_stride, dst, dst_stride,
                                           visible_cols, visible_rows);
  return (unsigned int)ROUND_POWER_OF_TWO(sse64, (xd->bd - 8) * 2);
}

// Compute the pixel domain distortion from src and dst on all visible 4x4s in
// the
// transform block.
static unsigned pixel_dist(const AV2_COMP *const cpi, const MACROBLOCK *x,
                           int plane, const uint16_t *src, const int src_stride,
                           const uint16_t *dst, const int dst_stride,
                           int blk_row, int blk_col, TX_SIZE tx_size) {
  const MACROBLOCKD *xd = &x->e_mbd;
  const AV2_COMMON *const cm = &cpi->common;
  const int txb_cols = tx_size_wide[tx_size];
  const int txb_rows = tx_size_high[tx_size];

  int visible_rows, visible_cols;
  get_visible_dimensions(xd, plane, blk_col, blk_row, txb_cols, txb_rows,
                         cm->width, cm->height, &visible_cols, &visible_rows);

  return pixel_dist_visible_only(cpi, x, src, src_stride, dst, dst_stride,
                                 tx_size, txb_rows, txb_cols, visible_rows,
                                 visible_cols);
}

static INLINE int64_t dist_block_px_domain(const AV2_COMP *cpi, MACROBLOCK *x,
                                           int plane, int block, int blk_row,
                                           int blk_col, TX_SIZE tx_size) {
  MACROBLOCKD *const xd = &x->e_mbd;
  const struct macroblock_plane *const p = &x->plane[plane];
  const uint16_t eob = p->eobs[block];
  const int bsw = tx_size_wide[tx_size];
  const int bsh = tx_size_high[tx_size];
  const int src_stride = x->plane[plane].src.stride;
  const int dst_stride = xd->plane[plane].dst.stride;
  // Scale the transform block index to pixel unit.
  const int src_idx = (blk_row * src_stride + blk_col) << MI_SIZE_LOG2;
  const int dst_idx = (blk_row * dst_stride + blk_col) << MI_SIZE_LOG2;
  const uint16_t *src = &x->plane[plane].src.buf[src_idx];
  const uint16_t *dst = &xd->plane[plane].dst.buf[dst_idx];
  tran_low_t *dqcoeff = p->dqcoeff + BLOCK_OFFSET(block);

  assert(cpi != NULL);
  assert(tx_size_wide_log2[0] == tx_size_high_log2[0]);

  DECLARE_ALIGNED(16, uint16_t, recon[MAX_TX_SQUARE]);

  avm_highbd_convolve_copy(dst, dst_stride, recon, MAX_TX_SIZE, bsw, bsh);

  const PLANE_TYPE plane_type = get_plane_type(plane);
  TX_TYPE tx_type =
      av2_get_tx_type(xd, plane_type, blk_row, blk_col, tx_size,
                      is_reduced_tx_set_used(&cpi->common, plane_type));
  av2_inverse_transform_block(
      xd, dqcoeff, plane, tx_type, tx_size, recon, MAX_TX_SIZE, eob,
      replace_adst_by_ddt(cpi->common.seq_params.enable_inter_ddt,
                          cpi->common.features.allow_screen_content_tools, xd),
      cpi->common.features.reduced_tx_set_used);

  return 16 * pixel_dist(cpi, x, plane, src, src_stride, recon, MAX_TX_SIZE,
                         blk_row, blk_col, tx_size);
}

// Evaluate U and V distortion jointly for cross chroma component transform
// search.
static INLINE int64_t joint_uv_dist_block_px_domain(const AV2_COMP *cpi,
                                                    MACROBLOCK *x, int block,
                                                    int blk_row, int blk_col,
                                                    TX_SIZE tx_size) {
  MACROBLOCKD *const xd = &x->e_mbd;
  const struct macroblock_plane *const p_c1 = &x->plane[AVM_PLANE_U];
  const struct macroblock_plane *const p_c2 = &x->plane[AVM_PLANE_V];
  const struct macroblockd_plane *const pd_c1 = &xd->plane[AVM_PLANE_U];
  const struct macroblockd_plane *const pd_c2 = &xd->plane[AVM_PLANE_V];
  const uint16_t max_chroma_eob = AVMMAX(p_c1->eobs[block], p_c2->eobs[block]);
  const int eob_max = av2_get_max_eob(tx_size);
  const int bsw = tx_size_wide[tx_size];
  const int bsh = tx_size_high[tx_size];
  // Scale the transform block index to pixel unit.
  const int src_idx_c1 = (blk_row * p_c1->src.stride + blk_col) << MI_SIZE_LOG2;
  const int src_idx_c2 = (blk_row * p_c2->src.stride + blk_col) << MI_SIZE_LOG2;
  const int dst_idx_c1 = (blk_row * pd_c1->dst.stride + blk_col)
                         << MI_SIZE_LOG2;
  const int dst_idx_c2 = (blk_row * pd_c2->dst.stride + blk_col)
                         << MI_SIZE_LOG2;
  const uint16_t *src_c1 = &p_c1->src.buf[src_idx_c1];
  const uint16_t *src_c2 = &p_c2->src.buf[src_idx_c2];
  const uint16_t *dst_c1 = &pd_c1->dst.buf[dst_idx_c1];
  const uint16_t *dst_c2 = &pd_c2->dst.buf[dst_idx_c2];
  // p_c1->dqcoeff and p_c2->dqcoeff must remain unchanged here because the best
  // dqcoeff in the CCTX domain may be used in the search later.
  // Past the four search_cctx_type buffers, which are live here.
  tran_low_t *tmp_dqcoeff_c1 =
      x->cctx_scratch + 2 * MAX_SB_SQUARE + 2 * MAX_TX_SQUARE;
  tran_low_t *tmp_dqcoeff_c2 = tmp_dqcoeff_c1 + MAX_TX_SQUARE;
  memcpy(tmp_dqcoeff_c1, p_c1->dqcoeff + BLOCK_OFFSET(block),
         sizeof(tran_low_t) * eob_max);
  memcpy(tmp_dqcoeff_c2, p_c2->dqcoeff + BLOCK_OFFSET(block),
         sizeof(tran_low_t) * eob_max);

  assert(p_c1->eobs[block] > 0);
  assert(cpi != NULL);
  assert(tx_size_wide_log2[0] == tx_size_high_log2[0]);

  uint16_t *recon_c1 = x->cctx_recon;
  uint16_t *recon_c2 = x->cctx_recon + MAX_TX_SQUARE;

  avm_highbd_convolve_copy(dst_c1, pd_c1->dst.stride, recon_c1, MAX_TX_SIZE,
                           bsw, bsh);
  avm_highbd_convolve_copy(dst_c2, pd_c2->dst.stride, recon_c2, MAX_TX_SIZE,
                           bsw, bsh);

  CctxType cctx_type = av2_get_cctx_type(xd, blk_row, blk_col);
  TX_TYPE tx_type =
      av2_get_tx_type(xd, PLANE_TYPE_UV, blk_row, blk_col, tx_size,
                      is_reduced_tx_set_used(&cpi->common, PLANE_TYPE_UV));
  av2_inv_cross_chroma_tx_block(tmp_dqcoeff_c1, tmp_dqcoeff_c2, tx_size,
                                cctx_type, xd->bd);
  av2_inverse_transform_block(
      xd, tmp_dqcoeff_c1, AVM_PLANE_U, tx_type, tx_size, recon_c1, MAX_TX_SIZE,
      max_chroma_eob,
      replace_adst_by_ddt(cpi->common.seq_params.enable_inter_ddt,
                          cpi->common.features.allow_screen_content_tools, xd),
      cpi->common.features.reduced_tx_set_used);
  av2_inverse_transform_block(
      xd, tmp_dqcoeff_c2, AVM_PLANE_V, tx_type, tx_size, recon_c2, MAX_TX_SIZE,
      max_chroma_eob,
      replace_adst_by_ddt(cpi->common.seq_params.enable_inter_ddt,
                          cpi->common.features.allow_screen_content_tools, xd),
      cpi->common.features.reduced_tx_set_used);

  int64_t dist_c1 =
      pixel_dist(cpi, x, AVM_PLANE_U, src_c1, p_c1->src.stride, recon_c1,
                 MAX_TX_SIZE, blk_row, blk_col, tx_size);
  int64_t dist_c2 =
      pixel_dist(cpi, x, AVM_PLANE_V, src_c2, p_c2->src.stride, recon_c2,
                 MAX_TX_SIZE, blk_row, blk_col, tx_size);

  return 16 * (dist_c1 + dist_c2);
}

static INLINE void dist_block_tx_domain(MACROBLOCK *x, int plane, int block,
                                        TX_SIZE tx_size, int64_t *out_dist,
                                        int64_t *out_sse) {
  const struct macroblock_plane *const p = &x->plane[plane];
  // Transform domain distortion computation is more efficient as it does
  // not involve an inverse transform, but it is less accurate.
  const int buffer_length = av2_get_max_eob(tx_size);
  int64_t this_sse;
  // TX-domain results need to shift down to Q2/D10 to match pixel
  // domain distortion values which are in Q2^2
  int shift = (MAX_TX_SCALE - av2_get_tx_scale(tx_size)) * 2;
  const int block_offset = BLOCK_OFFSET(block);
  tran_low_t *const coeff = p->coeff + block_offset;
  tran_low_t *const dqcoeff = p->dqcoeff + block_offset;
  MACROBLOCKD *const xd = &x->e_mbd;
  *out_dist =
      av2_highbd_block_error(coeff, dqcoeff, buffer_length, &this_sse, xd->bd);

  *out_dist = RIGHT_SIGNED_SHIFT(*out_dist, shift);
  *out_sse = RIGHT_SIGNED_SHIFT(this_sse, shift);
}

// These thresholds were calibrated to provide a certain number of TX types
// pruned by the model on average, i.e. selecting a threshold with index i
// will lead to pruning i+1 TX types on average
static const float *prune_2D_adaptive_thresholds[] = {
  // TX_4X4
  (float[]){ 0.00549f, 0.01306f, 0.02039f, 0.02747f, 0.03406f, 0.04065f,
             0.04724f, 0.05383f, 0.06067f, 0.06799f, 0.07605f, 0.08533f,
             0.09778f, 0.11780f },
  // TX_8X8
  (float[]){ 0.00037f, 0.00183f, 0.00525f, 0.01038f, 0.01697f, 0.02502f,
             0.03381f, 0.04333f, 0.05286f, 0.06287f, 0.07434f, 0.08850f,
             0.10803f, 0.14124f },
  // TX_16X16
  (float[]){ 0.01404f, 0.02000f, 0.04211f, 0.05164f, 0.05798f, 0.06335f,
             0.06897f, 0.07629f, 0.08875f, 0.11169f },
  // TX_32X32
  NULL,
  // TX_64X64
  NULL,
  // TX_4X8
  (float[]){ 0.00183f, 0.00745f, 0.01428f, 0.02185f, 0.02966f, 0.03723f,
             0.04456f, 0.05188f, 0.05920f, 0.06702f, 0.07605f, 0.08704f,
             0.10168f, 0.12585f },
  // TX_8X4
  (float[]){ 0.00085f, 0.00476f, 0.01135f, 0.01892f, 0.02698f, 0.03528f,
             0.04358f, 0.05164f, 0.05994f, 0.06848f, 0.07849f, 0.09021f,
             0.10583f, 0.13123f },
  // TX_8X16
  (float[]){ 0.00037f, 0.00232f, 0.00671f, 0.01257f, 0.01965f, 0.02722f,
             0.03552f, 0.04382f, 0.05237f, 0.06189f, 0.07336f, 0.08728f,
             0.10730f, 0.14221f },
  // TX_16X8
  (float[]){ 0.00061f, 0.00330f, 0.00818f, 0.01453f, 0.02185f, 0.02966f,
             0.03772f, 0.04578f, 0.05383f, 0.06262f, 0.07288f, 0.08582f,
             0.10339f, 0.13464f },
  // TX_16X32
  NULL,
  // TX_32X16
  NULL,
  // TX_32X64
  NULL,
  // TX_64X32
  NULL,
  // TX_4X16
  (float[]){ 0.00232f, 0.00671f, 0.01257f, 0.01941f, 0.02673f, 0.03430f,
             0.04211f, 0.04968f, 0.05750f, 0.06580f, 0.07507f, 0.08655f,
             0.10242f, 0.12878f },
  // TX_16X4
  (float[]){ 0.00110f, 0.00525f, 0.01208f, 0.01990f, 0.02795f, 0.03601f,
             0.04358f, 0.05115f, 0.05896f, 0.06702f, 0.07629f, 0.08752f,
             0.10217f, 0.12610f },
  // TX_8X32
  NULL,
  // TX_32X8
  NULL,
  // TX_16X64
  NULL,
  // TX_64X16
  NULL,
  // TX_4X32
  NULL,
  // TX_32X4
  NULL,
  // TX_8X64
  NULL,
  // TX_64X8
  NULL,
  // TX_4X64
  NULL,
  // TX_64X4
  NULL,
};

// Probabilities are sorted in descending order.
static INLINE void sort_probability(float prob[], PRIMARY_TX_TYPE txk[],
                                    int len) {
  int i, j, k;

  for (i = 1; i <= len - 1; ++i) {
    for (j = 0; j < i; ++j) {
      if (prob[j] < prob[i]) {
        float temp;
        PRIMARY_TX_TYPE tempi;

        temp = prob[i];
        tempi = txk[i];

        for (k = i; k > j; k--) {
          prob[k] = prob[k - 1];
          txk[k] = txk[k - 1];
        }

        prob[j] = temp;
        txk[j] = tempi;
        break;
      }
    }
  }
}

static INLINE float get_adaptive_thresholds(
    TX_SIZE tx_size, TxSetType tx_set_type,
    TX_TYPE_PRUNE_MODE prune_2d_txfm_mode) {
  const int prune_aggr_table[5][2] = {
    { 4, 1 }, { 6, 3 }, { 9, 6 }, { 9, 6 }, { 12, 9 }
  };
  int pruning_aggressiveness = 0;
  if (tx_set_type == EXT_TX_SET_ALL16)
    pruning_aggressiveness =
        prune_aggr_table[prune_2d_txfm_mode - TX_TYPE_PRUNE_1][0];
  else if (tx_set_type == EXT_TX_SET_DTT9_IDTX_1DDCT)
    pruning_aggressiveness =
        prune_aggr_table[prune_2d_txfm_mode - TX_TYPE_PRUNE_1][1];

  return prune_2D_adaptive_thresholds[tx_size][pruning_aggressiveness];
}

void av2_get_energy_distribution_finer_c(const int16_t *diff, int stride,
                                         int bw, int bh, float *hordist,
                                         float *verdist) {
  // First compute downscaled block energy values (esq); downscale factors
  // are defined by w_shift and h_shift.
  unsigned int esq[256];
  const int w_shift = bw <= 8 ? 0 : 1;
  const int h_shift = bh <= 8 ? 0 : 1;
  const int esq_w = bw >> w_shift;
  const int esq_h = bh >> h_shift;
  const int esq_sz = esq_w * esq_h;
  int i, j;
  memset(esq, 0, esq_sz * sizeof(esq[0]));
  if (w_shift) {
    for (i = 0; i < bh; i++) {
      unsigned int *cur_esq_row = esq + (i >> h_shift) * esq_w;
      const int16_t *cur_diff_row = diff + i * stride;
      for (j = 0; j < bw; j += 2) {
        cur_esq_row[j >> 1] += (cur_diff_row[j] * cur_diff_row[j] +
                                cur_diff_row[j + 1] * cur_diff_row[j + 1]);
      }
    }
  } else {
    for (i = 0; i < bh; i++) {
      unsigned int *cur_esq_row = esq + (i >> h_shift) * esq_w;
      const int16_t *cur_diff_row = diff + i * stride;
      for (j = 0; j < bw; j++) {
        cur_esq_row[j] += cur_diff_row[j] * cur_diff_row[j];
      }
    }
  }

  uint64_t total = 0;
  for (i = 0; i < esq_sz; i++) total += esq[i];

  FLOATING_POINT_SET_SINGLE_PRECISION
  // Output hordist and verdist arrays are normalized 1D projections of esq
  if (total == 0) {
    float hor_val = 1.0f / esq_w;
    for (j = 0; j < esq_w - 1; j++) hordist[j] = hor_val;
    float ver_val = 1.0f / esq_h;
    for (i = 0; i < esq_h - 1; i++) verdist[i] = ver_val;
    FLOATING_POINT_RESTORE_PRECISION
    return;
  }

  const float e_recip = 1.0f / (float)total;
  memset(hordist, 0, (esq_w - 1) * sizeof(hordist[0]));
  memset(verdist, 0, (esq_h - 1) * sizeof(verdist[0]));
  const unsigned int *cur_esq_row;
  for (i = 0; i < esq_h - 1; i++) {
    cur_esq_row = esq + i * esq_w;
    for (j = 0; j < esq_w - 1; j++) {
      hordist[j] += (float)cur_esq_row[j];
      verdist[i] += (float)cur_esq_row[j];
    }
    verdist[i] += (float)cur_esq_row[j];
  }
  cur_esq_row = esq + i * esq_w;
  for (j = 0; j < esq_w - 1; j++) hordist[j] += (float)cur_esq_row[j];

  for (j = 0; j < esq_w - 1; j++) hordist[j] *= e_recip;
  for (i = 0; i < esq_h - 1; i++) verdist[i] *= e_recip;
  FLOATING_POINT_RESTORE_PRECISION
}

static AVM_NOINLINE void prune_tx_2D(MACROBLOCK *x, BLOCK_SIZE bsize,
                                     TX_SIZE tx_size, int blk_row, int blk_col,
                                     TxSetType tx_set_type,
                                     TX_TYPE_PRUNE_MODE prune_2d_txfm_mode,
                                     PRIMARY_TX_TYPE *txk_map,
                                     uint16_t *allowed_tx_mask) {
  PRIMARY_TX_TYPE tx_type_table_2D[PRIMARY_TX_TYPES] = {
    DCT_DCT,      DCT_ADST,      DCT_FLIPADST,      V_DCT,
    ADST_DCT,     ADST_ADST,     ADST_FLIPADST,     V_ADST,
    FLIPADST_DCT, FLIPADST_ADST, FLIPADST_FLIPADST, V_FLIPADST,
    H_DCT,        H_ADST,        H_FLIPADST,        IDTX
  };
  if (tx_set_type != EXT_TX_SET_ALL16 &&
      tx_set_type != EXT_TX_SET_DTT9_IDTX_1DDCT)
    return;
#if CONFIG_NN_V2
  NN_CONFIG_V2 *nn_config_hor = av2_tx_type_nnconfig_map_hor[tx_size];
  NN_CONFIG_V2 *nn_config_ver = av2_tx_type_nnconfig_map_ver[tx_size];
#else
  const NN_CONFIG *nn_config_hor = av2_tx_type_nnconfig_map_hor[tx_size];
  const NN_CONFIG *nn_config_ver = av2_tx_type_nnconfig_map_ver[tx_size];
#endif
  if (!nn_config_hor || !nn_config_ver) return;  // Model not established yet.

  avm_clear_system_state();
  float hfeatures[16], vfeatures[16];
  float hscores[4], vscores[4];
  float scores_2D_raw[16];
  float scores_2D[16];
  const int bw = tx_size_wide[tx_size];
  const int bh = tx_size_high[tx_size];
  const int hfeatures_num = bw <= 8 ? bw : bw / 2;
  const int vfeatures_num = bh <= 8 ? bh : bh / 2;
  assert(hfeatures_num <= 16);
  assert(vfeatures_num <= 16);

  const struct macroblock_plane *const p = &x->plane[0];
  const int diff_stride = block_size_wide[bsize];
  const int16_t *diff = p->src_diff + 4 * blk_row * diff_stride + 4 * blk_col;
  av2_get_energy_distribution_finer(diff, diff_stride, bw, bh, hfeatures,
                                    vfeatures);
  av2_get_horver_correlation_full(diff, diff_stride, bw, bh,
                                  &hfeatures[hfeatures_num - 1],
                                  &vfeatures[vfeatures_num - 1]);
  avm_clear_system_state();
#if CONFIG_NN_V2
  av2_nn_predict_v2(hfeatures, nn_config_hor, 0, hscores);
  av2_nn_predict_v2(vfeatures, nn_config_ver, 0, vscores);
#else
  av2_nn_predict(hfeatures, nn_config_hor, 1, hscores);
  av2_nn_predict(vfeatures, nn_config_ver, 1, vscores);
#endif
  avm_clear_system_state();

  for (int i = 0; i < 4; i++) {
    float *cur_scores_2D = scores_2D_raw + i * 4;
    cur_scores_2D[0] = vscores[i] * hscores[0];
    cur_scores_2D[1] = vscores[i] * hscores[1];
    cur_scores_2D[2] = vscores[i] * hscores[2];
    cur_scores_2D[3] = vscores[i] * hscores[3];
  }

  av2_nn_softmax(scores_2D_raw, scores_2D, 16);

  const float score_thresh =
      get_adaptive_thresholds(tx_size, tx_set_type, prune_2d_txfm_mode);

  // Always keep the TX type with the highest score, prune all others with
  // score below score_thresh.
  int max_score_i = 0;
  float max_score = 0.0f;
  uint16_t allow_bitmask = 0;
  float sum_score = 0.0;
  // Calculate sum of allowed tx type score and Populate allow bit mask based
  // on score_thresh and allowed_tx_mask
  for (int tx_idx = 0; tx_idx < PRIMARY_TX_TYPES; tx_idx++) {
    int allow_tx_type = *allowed_tx_mask & (1 << tx_type_table_2D[tx_idx]);
    if (scores_2D[tx_idx] > max_score && allow_tx_type) {
      max_score = scores_2D[tx_idx];
      max_score_i = tx_idx;
    }
    if (scores_2D[tx_idx] >= score_thresh && allow_tx_type) {
      // Set allow mask based on score_thresh
      allow_bitmask |= (1 << tx_type_table_2D[tx_idx]);

      // Accumulate score of allowed tx type
      sum_score += scores_2D[tx_idx];
    }
  }
  if (!((allow_bitmask >> max_score_i) & 0x01)) {
    // Set allow mask based on tx type with max score
    allow_bitmask |= (1 << tx_type_table_2D[max_score_i]);
    sum_score += scores_2D[max_score_i];
  }
  // Sort tx type probability of all types
  sort_probability(scores_2D, tx_type_table_2D, PRIMARY_TX_TYPES);

  // Enable more pruning based on tx type probability and number of allowed tx
  // types
  if (prune_2d_txfm_mode >= TX_TYPE_PRUNE_4) {
    float temp_score = 0.0;
    float score_ratio = 0.0;
    int tx_idx, tx_count = 0;
    const float inv_sum_score = 100 / sum_score;
    // Get allowed tx types based on sorted probability score and tx count
    for (tx_idx = 0; tx_idx < PRIMARY_TX_TYPES; tx_idx++) {
      // Skip the tx type which has more than 30% of cumulative
      // probability and allowed tx type count is more than 2
      if (score_ratio > 30.0 && tx_count >= 2) break;

      // Calculate cumulative probability of allowed tx types
      if (allow_bitmask & (1 << tx_type_table_2D[tx_idx])) {
        // Calculate cumulative probability
        temp_score += scores_2D[tx_idx];

        // Calculate percentage of cumulative probability of allowed tx type
        score_ratio = temp_score * inv_sum_score;
        tx_count++;
      }
    }
    // Set remaining tx types as pruned
    for (; tx_idx < PRIMARY_TX_TYPES; tx_idx++)
      allow_bitmask &= ~(1 << tx_type_table_2D[tx_idx]);
  }
  memcpy(txk_map, tx_type_table_2D, sizeof(tx_type_table_2D));
  *allowed_tx_mask = allow_bitmask;
}

static AVM_INLINE uint16_t get_tx_mask(const AV2_COMP *cpi, MACROBLOCK *x,
                                       int plane, int blk_row, int blk_col,
                                       BLOCK_SIZE plane_bsize, TX_SIZE tx_size,
                                       FAST_TX_SEARCH_MODE ftxs_mode,
                                       int dc_only_blk,
                                       PRIMARY_TX_TYPE *allowed_txk_types,
                                       PRIMARY_TX_TYPE *txk_map) {
  if (dc_only_blk) {
    *allowed_txk_types = DCT_DCT;
    return ALLOW_TX_MASK(DCT_DCT);
  }

  const AV2_COMMON *cm = &cpi->common;
  MACROBLOCKD *xd = &x->e_mbd;
  MB_MODE_INFO *mbmi = xd->mi[0];
  PREDICTION_MODE intra_dir = get_intra_mode(mbmi, AVM_PLANE_Y);
  const TxfmSearchParams *txfm_params = &x->txfm_search_params;
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int fast_tx_search = ftxs_mode & FTXS_DCT_AND_1D_DCT_ONLY;
  // if txk_allowed = PRIMARY_TX_TYPES, >1 tx types are allowed, else, if
  // txk_allowed < PRIMARY_TX_TYPES, only that specific tx type is allowed.
  PRIMARY_TX_TYPE txk_allowed = PRIMARY_TX_TYPES;

  if ((!is_inter && txfm_params->use_default_intra_tx_type) ||
      (is_inter && txfm_params->use_default_inter_tx_type)) {
    txk_allowed =
        get_default_tx_type(0, xd, tx_size, cpi->is_screen_content_type);
  } else if (x->rd_model == LOW_TXFM_RD) {
    if (plane == 0) txk_allowed = DCT_DCT;
  }

  const TxSetType tx_set_type = av2_get_ext_tx_set_type(
      tx_size, is_inter, cm->features.reduced_tx_set_used);

  PRIMARY_TX_TYPE uv_primary_tx_type = DCT_DCT;
  if (plane) {
    // tx_type of PLANE_TYPE_UV should be the same as PLANE_TYPE_Y
    const TX_TYPE uv_tx_type =
        av2_get_tx_type(xd, get_plane_type(plane), blk_row, blk_col, tx_size,
                        is_reduced_tx_set_used(cm, get_plane_type(plane)));
    uv_primary_tx_type = txk_allowed = uv_tx_type.primary_tx;
  }
  uint16_t ext_tx_used_flag =
      cpi->sf.tx_sf.tx_type_search.use_reduced_intra_txset &&
              tx_set_type == EXT_TX_SET_DTT4_IDTX_1DDCT
          ? av2_reduced_intra_tx_used_flag[intra_dir]
          : av2_ext_tx_used_flag[tx_set_type];
  if (tx_set_type == EXT_TX_SET_LONG_SIDE_64 ||
      tx_set_type == EXT_TX_SET_LONG_SIDE_32) {
    adjust_ext_tx_used_flag(tx_size, tx_set_type, &ext_tx_used_flag);
  }

  if (xd->lossless[mbmi->segment_id] ||
      (txsize_sqr_up_map[tx_size] > TX_32X32 &&
       txsize_sqr_map[tx_size] == TX_32X32) ||
      ext_tx_used_flag == 0x0001 ||
      (is_inter && cpi->oxcf.txfm_cfg.use_inter_dct_only) ||
      (!is_inter && cpi->oxcf.txfm_cfg.use_intra_dct_only)) {
    txk_allowed = DCT_DCT;
  }

  if (!is_inter) {
    uint16_t mdtx_mask =
        av2_md_trfm_used_flag[av2_size_class[tx_size]]
                             [is_inter ? 0 : av2_md_class[intra_dir]];
    ext_tx_used_flag &= mdtx_mask;
    if (cm->features.reduced_tx_set_used == 1) {
      ext_tx_used_flag &=
          (1 << DCT_DCT) | (1 << ADST_ADST);  // DCT_DCT, ADST_ADST
    } else if (cm->features.reduced_tx_set_used == 2) {
      ext_tx_used_flag &= (1 << DCT_DCT) | (1 << IDTX);  // DCT_DCT, IDTX
    } else if (cm->features.reduced_tx_set_used == 3) {
      ext_tx_used_flag &=
          (1 << DCT_DCT) | (1 << ADST_ADST);  // DCT_DCT, ADST_ADST
    }
    if (txsize_sqr_up_map[tx_size] == TX_32X32) ext_tx_used_flag |= (1 << IDTX);
  } else {
    if (cm->features.reduced_tx_set_used == 1) {
      ext_tx_used_flag &= (1 << DCT_DCT) | (1 << IDTX);  // DCT_DCT, IDTX
    } else if (cm->features.reduced_tx_set_used == 2) {
      ext_tx_used_flag &= (1 << DCT_DCT) | (1 << IDTX);  // DCT_DCT, IDTX
    } else if (cm->features.reduced_tx_set_used == 3) {
      ext_tx_used_flag &= (1 << DCT_DCT) | (1 << IDTX) | (1 << V_DCT) |
                          (1 << H_DCT);  // DCT_DCT, IDTX, H_DCT, V_DCT
    }
  }

  if (cpi->oxcf.txfm_cfg.enable_flip_idtx == 0)
    ext_tx_used_flag &= DCT_ADST_TX_MASK;

  uint16_t allowed_tx_mask = 0;  // 1: allow; 0: skip.
  if (txk_allowed < PRIMARY_TX_TYPES) {
    allowed_tx_mask = 1 << txk_allowed;
    allowed_tx_mask &= ext_tx_used_flag;
  } else if (fast_tx_search) {
    allowed_tx_mask =
        (1 << V_DCT) | (1 << H_DCT) | (1 << DCT_DCT);  // V_DCT, H_DCT, DCT_DCT
    allowed_tx_mask &= ext_tx_used_flag;
  } else {
    assert(plane == 0);
    allowed_tx_mask = ext_tx_used_flag;
    int num_allowed = 0;
    const FRAME_UPDATE_TYPE update_type = get_frame_update_type(&cpi->gf_group);
    const int *tx_type_probs =
        cpi->frame_probs.tx_type_probs[update_type][tx_size];
    int i;

    if (cpi->sf.tx_sf.tx_type_search.prune_tx_type_using_stats) {
      // TODO(yunqing): adjust the thresholds.
      static const int thresh_arr[FRAME_UPDATE_TYPES] = { 10, 17, 17, 10, 17,
                                                          17, 17, 0,  0 };

      const int thresh = thresh_arr[update_type];
      uint16_t prune = 0;
      int max_prob = -1;
      int max_idx = 0;
      for (i = 0; i < PRIMARY_TX_TYPES; i++) {
        if (tx_type_probs[i] > max_prob && (allowed_tx_mask & (1 << i))) {
          max_prob = tx_type_probs[i];
          max_idx = i;
        }
        if (tx_type_probs[i] < thresh) prune |= (1 << i);
      }
      if ((prune >> max_idx) & 0x01) prune &= ~(1 << max_idx);
      // In av2_default_tx_type_probs (trained on natural video), IDTX has
      // near-zero initial probability (< thresh), which prunes IDTX on the
      // first frame and permanently locks it out via the per-frame EMA update.
      // On screen content, exempt IDTX, V_DCT, and H_DCT while keeping
      // statistical pruning for the remaining transform types.
      if (av2_is_strong_scc(cpi)) {
        prune &= ~((1 << IDTX) | (1 << V_DCT) | (1 << H_DCT));
      }
      allowed_tx_mask &= (~prune);
    }
    for (i = 0; i < PRIMARY_TX_TYPES; i++) {
      if (allowed_tx_mask & (1 << i)) num_allowed++;
    }
    assert(num_allowed > 0);

    int allowed_tx_count =
        (txfm_params->prune_2d_txfm_mode >= TX_TYPE_PRUNE_4) ? 1 : 5;
    // !fast_tx_search && txk_end != txk_start && plane == 0
    if (txfm_params->prune_2d_txfm_mode >= TX_TYPE_PRUNE_1 && is_inter &&
        num_allowed > allowed_tx_count) {
      const uint16_t scc_tx_mask =
          allowed_tx_mask & ((1 << IDTX) | (1 << V_DCT) | (1 << H_DCT));
      prune_tx_2D(x, plane_bsize, tx_size, blk_row, blk_col, tx_set_type,
                  txfm_params->prune_2d_txfm_mode, txk_map, &allowed_tx_mask);
      if (cpi->sf.tx_sf.tx_type_search.winner_mode_tx_type_pruning >= 1 &&
          av2_is_strong_scc(cpi)) {
        allowed_tx_mask |= scc_tx_mask;
      }
    }
  }

  if (tx_set_type == EXT_TX_SET_LONG_SIDE_64 ||
      tx_set_type == EXT_TX_SET_LONG_SIDE_32) {
    if (txsize_sqr_map[tx_size] >= TX_8X8) {
      allowed_tx_mask &= 0xF1FF;
    }
  }

  if (mbmi->fsc_mode[xd->tree_type == CHROMA_PART] &&
      txsize_sqr_up_map[tx_size] <= TX_32X32 && plane == PLANE_TYPE_Y) {
    txk_allowed = IDTX;
    allowed_tx_mask = (1 << txk_allowed);
  }

  if (mbmi->fsc_mode[xd->tree_type == CHROMA_PART] == 0 && is_inter == 0 &&
      (allowed_tx_mask >> IDTX)) {
    uint16_t fsc_mask = UINT16_MAX - (1 << IDTX);
    allowed_tx_mask &= fsc_mask;
  }

  if (xd->lossless[mbmi->segment_id]) {
    if (!is_inter && plane) {
      if (mbmi->fsc_mode[PLANE_TYPE_Y]) {
        txk_allowed = IDTX;
        allowed_tx_mask = 1 << txk_allowed;
      }
    } else if (is_inter) {
      if (tx_size != TX_4X4) {
        assert(!plane);
        txk_allowed = IDTX;
        allowed_tx_mask = 1 << txk_allowed;
      } else if (tx_size == TX_4X4 && !plane) {
        txk_allowed = PRIMARY_TX_TYPES;
        allowed_tx_mask = (1 << DCT_DCT) | (1 << IDTX);
      } else if (tx_size == TX_4X4 && plane) {
        const TX_TYPE plane_tx_type = av2_get_tx_type(
            xd, get_plane_type(plane), blk_row, blk_col, tx_size,
            is_reduced_tx_set_used(cm, get_plane_type(plane)));
        txk_allowed = plane_tx_type.primary_tx;
        allowed_tx_mask = 1 << txk_allowed;
      }
    }
  }

  // Need to have at least one transform type allowed.
  if (allowed_tx_mask == 0) {
    txk_allowed = (plane ? uv_primary_tx_type : DCT_DCT);
    allowed_tx_mask = (1 << txk_allowed);
  }

  assert(IMPLIES(txk_allowed < PRIMARY_TX_TYPES,
                 allowed_tx_mask == 1 << txk_allowed));
  *allowed_txk_types = txk_allowed;
  return allowed_tx_mask;
}

#if CONFIG_RD_DEBUG
static INLINE void update_txb_coeff_cost(RD_STATS *rd_stats, int plane,
                                         TX_SIZE tx_size, int blk_row,
                                         int blk_col, int txb_coeff_cost) {
  (void)blk_row;
  (void)blk_col;
  (void)tx_size;
  rd_stats->txb_coeff_cost[plane] += txb_coeff_cost;

  {
    const int txb_h = tx_size_high_unit[tx_size];
    const int txb_w = tx_size_wide_unit[tx_size];
    int idx, idy;
    for (idy = 0; idy < txb_h; ++idy)
      for (idx = 0; idx < txb_w; ++idx)
        rd_stats->txb_coeff_cost_map[plane][blk_row + idy][blk_col + idx] = 0;

    rd_stats->txb_coeff_cost_map[plane][blk_row][blk_col] = txb_coeff_cost;
  }
  assert(blk_row < TXB_COEFF_COST_MAP_SIZE);
  assert(blk_col < TXB_COEFF_COST_MAP_SIZE);
}
#endif

static INLINE int cost_coeffs(const AV2_COMMON *cm, MACROBLOCK *x, int plane,
                              int block, TX_SIZE tx_size, const TX_TYPE tx_type,
                              const CctxType cctx_type,
                              const TXB_CTX *const txb_ctx,
                              int reduced_tx_set_used) {
#if TXCOEFF_COST_TIMER
  struct avm_usec_timer timer;
  avm_usec_timer_start(&timer);
#endif
  const int cost = av2_cost_coeffs_txb(cm, x, plane, block, tx_size, tx_type,
                                       cctx_type, txb_ctx, reduced_tx_set_used);
#if TXCOEFF_COST_TIMER
  AV2_COMMON *tmp_cm = (AV2_COMMON *)&cpi->common;
  avm_usec_timer_mark(&timer);
  const int64_t elapsed_time = avm_usec_timer_elapsed(&timer);
  tmp_cm->txcoeff_cost_timer += elapsed_time;
  ++tmp_cm->txcoeff_cost_count;
#endif
  return cost;
}

static int skip_trellis_opt_based_on_satd(MACROBLOCK *x,
                                          QUANT_PARAM *quant_param, int plane,
                                          int block, TX_SIZE tx_size,
                                          int quant_b_adapt, int qstep,
                                          unsigned int coeff_opt_satd_threshold,
                                          int skip_trellis, int dc_only_blk) {
  if (skip_trellis || (coeff_opt_satd_threshold == UINT_MAX))
    return skip_trellis;

  const struct macroblock_plane *const p = &x->plane[plane];
  const int block_offset = BLOCK_OFFSET(block);
  tran_low_t *const coeff_ptr = p->coeff + block_offset;
  const int n_coeffs = av2_get_max_eob(tx_size);
  const int shift = (MAX_TX_SCALE - av2_get_tx_scale(tx_size));
  int satd = (dc_only_blk) ? abs(coeff_ptr[0]) : avm_satd(coeff_ptr, n_coeffs);
  satd = RIGHT_SIGNED_SHIFT(satd, shift);
  satd >>= (x->e_mbd.bd - 8);

  const int skip_block_trellis =
      ((uint64_t)satd >
       (uint64_t)coeff_opt_satd_threshold * qstep * sqrt_tx_pixels_2d[tx_size]);

  av2_setup_quant(
      tx_size, !skip_block_trellis,
      skip_block_trellis
          ? (USE_B_QUANT_NO_TRELLIS ? AV2_XFORM_QUANT_B : AV2_XFORM_QUANT_FP)
          : AV2_XFORM_QUANT_FP,
      quant_b_adapt, quant_param);

  return skip_block_trellis;
}

// Predict DC only blocks if the residual variance is below a qstep based
// threshold.For such blocks, transform type search is bypassed.
static INLINE void predict_dc_only_block(
    MACROBLOCK *x, int plane, BLOCK_SIZE plane_bsize, TX_SIZE tx_size,
    int block, int blk_row, int blk_col, RD_STATS *best_rd_stats,
    int64_t *block_sse, unsigned int *block_mse_q8, int64_t *per_px_mean,
    int *dc_only_blk, const AV2_COMMON *cm) {
  MACROBLOCKD *xd = &x->e_mbd;
  MB_MODE_INFO *mbmi = xd->mi[0];
  const int dequant_shift = xd->bd - 5;

  const int qstep =
      ROUND_POWER_OF_TWO(x->plane[plane].dequant_QTX[1], QUANT_TABLE_BITS) >>
      dequant_shift;
  const int dc_qstep =
      ROUND_POWER_OF_TWO(x->plane[plane].dequant_QTX[0], QUANT_TABLE_BITS) >>
      dequant_shift;

  uint64_t block_var = UINT64_MAX;
  *block_sse = pixel_diff_stats(x, plane, blk_row, blk_col, plane_bsize,
                                tx_size, block_mse_q8, per_px_mean, &block_var);
  assert((*block_mse_q8) != UINT_MAX);
  uint64_t var_threshold = (uint64_t)(1.8 * qstep * qstep);
  block_var = ROUND_POWER_OF_TWO(block_var, (xd->bd - 8) * 2);
  // Early prediction of skip block if residual mean and variance are less
  // than qstep based threshold. Skip prediction is disabled at level 2.
  const bool allow_skip_txfm = x->txfm_search_params.predict_dc_level != 2;
  if (allow_skip_txfm &&
      (((llabs(*per_px_mean) * dc_coeff_scale[tx_size]) < (dc_qstep << 12)) &&
       (block_var < var_threshold)) &&
      (!xd->lossless[xd->mi[0]->segment_id] || *block_sse == 0)) {
    // If the normalized mean of residual block is less than the dc qstep and
    // the  normalized block variance is less than ac qstep, then the block is
    // assumed to be a skip block and its rdcost is updated accordingly.
    best_rd_stats->skip_txfm = 1;

    x->plane[plane].eobs[block] = 0;
    x->plane[plane].bobs[block] = 0;

    *block_sse = ROUND_POWER_OF_TWO((*block_sse), (xd->bd - 8) * 2);

    best_rd_stats->dist = (*block_sse) << 4;
    best_rd_stats->sse = best_rd_stats->dist;

    ENTROPY_CONTEXT ctxa[MAX_MIB_SIZE];
    ENTROPY_CONTEXT ctxl[MAX_MIB_SIZE];
    av2_get_entropy_contexts(plane_bsize, &xd->plane[plane], ctxa, ctxl);
    ENTROPY_CONTEXT *ta = ctxa;
    ENTROPY_CONTEXT *tl = ctxl;
    const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
    TXB_CTX txb_ctx_tmp;
    const PLANE_TYPE plane_type = get_plane_type(plane);
    get_txb_ctx(plane_bsize, tx_size, plane, ta, tl, &txb_ctx_tmp,
                mbmi->fsc_mode[xd->tree_type == CHROMA_PART] &&
                    cm->seq_params.enable_fsc);
    int zero_blk_rate = 0;
    if (plane == AVM_PLANE_Y || plane == AVM_PLANE_U) {
      const int is_inter = is_inter_block(mbmi, xd->tree_type);
      const int pred_mode_ctx =
          (is_inter || mbmi->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
      zero_blk_rate =
          x->coeff_costs.coeff_costs[txs_ctx][plane_type]
              .txb_skip_cost[pred_mode_ctx][txb_ctx_tmp.txb_skip_ctx][1];
    } else {
      zero_blk_rate = x->coeff_costs.coeff_costs[txs_ctx][plane_type]
                          .v_txb_skip_cost[txb_ctx_tmp.txb_skip_ctx][1];
    }
    best_rd_stats->rate = zero_blk_rate;

    best_rd_stats->rdcost =
        RDCOST(x->rdmult, best_rd_stats->rate, best_rd_stats->sse);

    x->plane[plane].txb_entropy_ctx[block] = 0;
  } else if (block_var < var_threshold &&
             (!xd->lossless[xd->mi[0]->segment_id] || *block_sse == 0)) {
    // Predict DC only blocks based on residual variance.
    // For chroma plane, this early prediction is disabled for intra blocks.
    if ((plane == 0) || (plane > 0 && is_inter_block(mbmi, xd->tree_type)))
      *dc_only_blk = 1;
  }
}

// Margin added to the IST energy bounds to cover the rounding of the
// secondary transform kernels, as a right shift of the energy.
#define IST_INPUT_ENERGY_MARGIN_SHIFT 5

// Prune the RD evaluation of secondary transform using the partial rd computed
// based on minimum distortion after secondary transform
static bool prune_sec_txfm_rd_eval(int64_t sec_tx_sse_to_be_coded,
                                   int64_t block_sse, int64_t best_rd,
                                   int rdmult, int min_rate,
                                   bool prune_tx_rd_eval_sec_tx_sse) {
  if (!prune_tx_rd_eval_sec_tx_sse) return false;
  if (sec_tx_sse_to_be_coded == INT64_MAX) return false;
  // When combining with a non-zero rate lower bound, add a 1/32 margin to
  // sec_tx_sse_to_be_coded to cover secondary transform kernel rounding.
  const int64_t eff_sse =
      min_rate > 0 ? sec_tx_sse_to_be_coded + (sec_tx_sse_to_be_coded >>
                                               IST_INPUT_ENERGY_MARGIN_SHIFT)
                   : sec_tx_sse_to_be_coded;
  if (RDCOST(rdmult, min_rate, AVMMAX((block_sse - eff_sse), 0)) > best_rd) {
    return true;
  }
  return false;
}

// Prune transform type search based on EOB count and block properties.
static AVM_INLINE bool prune_tx_search_by_eob(
    int eob, int plane, bool is_inter, PRIMARY_TX_TYPE primary_tx_type, int stx,
    bool *const eob_found, bool prune_intra_ist_stx_by_zero_eob) {
  if (plane == AVM_PLANE_Y && !is_inter &&
      (eob == 1 || (prune_intra_ist_stx_by_zero_eob && eob == 0))) {
    if (primary_tx_type == DCT_DCT && stx == 0) *eob_found = true;
    const bool kill =
        (eob == 1) ? (primary_tx_type != DCT_DCT || stx > 0) : (stx > 0);
    if (kill) return true;
  }
  if (eob <= 3 && plane == AVM_PLANE_Y && is_inter && stx) return true;
  return false;
}

// Pre-RD gate inside the tx-type search loop:
// Computes a lightweight RD cost estimate before the expensive trellis /
// av2_optimize_b path and prunes the candidate when this exceeds the current
// best by more than a margin. Returns true when the candidate should be
// skipped, false otherwise.
//
// The margin is fixed (option 1) or a function of qindex (option 2).
//
// TCQ changes the two parts of the pre rdcost differently. It is seen that,
// after trellis, rate cost falls about 8% at low q and about 40% at high q. The
// rate cost drop is more at higher qps because the block is more sparse leading
// to many trailing coefficients being dropped. Distortion changes much less. It
// can improve but mostly it worsens on average by 6%.
//
// Consider the ratio of post_rdcost to pre_rdcost as R. At a given qindex, R
// takes a range of values. From this spread, R' is chosen as the nth centile.
// That is, for about n% of candidates, trellis brings the cost below R' *
// pre_rdcost, and these are not covered. This is done over various q's and a
// curve is fit through these points: The curve approximates to R' = c1 - (c2 *
// q * q), where q is qindex in 8-bit scale. The function below uses 2nd centile
// fit trained on boosted frames data.
//
// (c1, c2)
//   centile |    non-boosted    |      boosted
//   --------+-------------------+-------------------
//      1    | 0.7988, 5.640e-06 | 0.8170, 5.120e-06
//      2    | 0.8242, 4.933e-06 | 0.8448, 4.432e-06
//      3    | 0.8383, 4.458e-06 | 0.8590, 3.930e-06
//      5    | 0.8558, 3.818e-06 | 0.8758, 3.294e-06
//     10    | 0.8802, 2.950e-06 | 0.8991, 2.532e-06
static AVM_INLINE bool prune_tx_search_by_pre_rd_check(
    const AV2_COMMON *cm, MACROBLOCK *x, const TXB_CTX *txb_ctx,
    int64_t best_rd, int64_t block_sse, int stx, int plane, int block,
    uint16_t eob, TX_SIZE tx_size, TX_TYPE tx_type, bool fsc_mode_in,
    bool use_optimize_b, int prune_tx_search_by_pre_rd) {
  if (!prune_tx_search_by_pre_rd || !use_optimize_b || fsc_mode_in ||
      eob == 0 || best_rd == INT64_MAX)
    return false;

  const int qindex_8b =
      get_qindex_8bit_equiv(x->qindex, cm->seq_params.bit_depth);
  // At high qindex this sf costs more than it saves
  if (prune_tx_search_by_pre_rd > 1 && qindex_8b > 185) return false;

  const int pre_rate =
      cost_coeffs(cm, x, plane, block, tx_size, tx_type, CCTX_NONE, txb_ctx,
                  cm->features.reduced_tx_set_used);
  int64_t pre_dist, pre_sse;
  dist_block_tx_domain(x, plane, block, tx_size, &pre_dist, &pre_sse);
  // When STX is active, dist_block_tx_domain() only sees the coded primary
  // coefficients. Similarly, for 64-length transforms, only the coefficients of
  // the 2x downsampled residue are coded (see get_tx_blk_distortion()). In both
  // cases, add the uncoded residual energy (block_sse - pre_sse) so the
  // distortion estimate covers the full block.
  if (stx != 0 || txsize_sqr_up_map[tx_size] == TX_64X64) {
    pre_dist = pre_dist + AVMMAX((block_sse - pre_sse), 0);
  }
  const int64_t pre_rd = RDCOST(x->rdmult, pre_rate, pre_dist);
  double ratio = prune_tx_search_by_pre_rd > 1
                     ? (0.8448 - 4.432e-06 * qindex_8b * qindex_8b)
                     : 0.875;
  return (pre_rd * ratio) > best_rd;
}

// Returns the maximum number of IST set candidates to evaluate based on block
// properties.
static AVM_INLINE int get_ist_max_set_id(bool skip_stx, bool is_inter, int txw,
                                         int txh,
                                         PRIMARY_TX_TYPE primary_tx_type) {
  if (skip_stx || is_inter) return 1;
  const int max_set_id_ptx_type[4] = { IST_REDUCED_SEARCH_SET_SIZE, 1, 1,
                                       IST_REDUCED_SET_SIZE };
  assert(primary_tx_type == DCT_DCT || primary_tx_type == ADST_ADST);
  assert(IST_REDUCED_SEARCH_SET_SIZE <= IST_SET_SIZE);
  return (txw < 8 || txh < 8) ? IST_REDUCED_SEARCH_SET_SIZE
                              : max_set_id_ptx_type[primary_tx_type];
}

// Maps candidate search set index to the actual IST set ID.
static AVM_INLINE uint8_t get_ist_set_id(int set_idx, bool is_inter,
                                         PREDICTION_MODE intra_mode, int txw,
                                         int txh,
                                         PRIMARY_TX_TYPE primary_tx_type) {
  if (is_inter) return (uint8_t)set_idx;

  const PREDICTION_MODE mode = AVMMIN(intra_mode, SMOOTH_H_PRED);
  const int intra_stx_mode = stx_transpose_mapping[mode];
  if (txw < 8 || txh < 8) {
    assert(set_idx < IST_REDUCED_SEARCH_SET_SIZE);
    return ist_intra_stx_mapping[intra_stx_mode][set_idx];
  } else {
    assert((primary_tx_type == DCT_DCT) ? set_idx < IST_REDUCED_SEARCH_SET_SIZE
           : (primary_tx_type == ADST_ADST) ? set_idx < IST_REDUCED_SET_SIZE
                                            : !set_idx);
    if (primary_tx_type == ADST_ADST)
      return ist_intra_stx_mapping_ADST_ADST[intra_stx_mode][set_idx];
    else
      return ist_intra_stx_mapping[intra_stx_mode][set_idx];
  }
}

// Prune rectangular transform types for 32xN/Nx32 and 64xN/Nx64 blocks.
static AVM_INLINE bool prune_rectangular_tx_type(
    int tx_idx, TxSetType tx_set_type, int plane, bool is_fsc,
    bool is_rect_horz, uint16_t allowed_tx_mask, TX_TYPE best_tx_type,
    PRIMARY_TX_TYPE *const primary_tx_type,
    PRIMARY_TX_TYPE *const best_long_side_tx_type) {
  if (tx_set_type == EXT_TX_SET_LONG_SIDE_32 && plane == AVM_PLANE_Y &&
      !is_fsc) {
    const PRIMARY_TX_TYPE txk_map_rect_horz_32[PRIMARY_TX_TYPES] = {
      DCT_DCT,       V_DCT,         ADST_DCT,     DCT_ADST,
      ADST_ADST,     FLIPADST_DCT,  DCT_FLIPADST, FLIPADST_FLIPADST,
      ADST_FLIPADST, FLIPADST_ADST, IDTX,         H_DCT,
      V_ADST,        H_ADST,        V_FLIPADST,   H_FLIPADST
    };
    const PRIMARY_TX_TYPE txk_map_rect_vert_32[PRIMARY_TX_TYPES] = {
      DCT_DCT,       H_DCT,         ADST_DCT,     DCT_ADST,
      ADST_ADST,     FLIPADST_DCT,  DCT_FLIPADST, FLIPADST_FLIPADST,
      ADST_FLIPADST, FLIPADST_ADST, IDTX,         V_DCT,
      V_ADST,        H_ADST,        V_FLIPADST,   H_FLIPADST
    };
    assert(tx_idx < PRIMARY_TX_TYPES);
    *primary_tx_type = is_rect_horz ? txk_map_rect_horz_32[tx_idx]
                                    : txk_map_rect_vert_32[tx_idx];

    if (tx_idx == 2) *best_long_side_tx_type = best_tx_type.primary_tx;

    if (tx_idx >= 2) {
      if (!(ALLOW_TX_MASK(*primary_tx_type) & allowed_tx_mask)) return true;
      const TX_TYPE_1D best_long_side_1d =
          is_rect_horz ? htx_tab[*best_long_side_tx_type]
                       : vtx_tab[*best_long_side_tx_type];
      const TX_TYPE_1D cand_long_side_1d =
          is_rect_horz ? htx_tab[*primary_tx_type] : vtx_tab[*primary_tx_type];

      // Prune the current transform if its long side doesn't match with best
      // long side.
      if (cand_long_side_1d != best_long_side_1d) {
        return true;
      }
    }
  }

  if (tx_set_type == EXT_TX_SET_LONG_SIDE_64 ||
      tx_set_type == EXT_TX_SET_LONG_SIDE_32) {
    if (*primary_tx_type == DCT_FLIPADST &&
        best_tx_type.primary_tx == DCT_ADST) {
      return true;
    }
    if (*primary_tx_type == FLIPADST_DCT &&
        best_tx_type.primary_tx == ADST_DCT) {
      return true;
    }
  }

  return false;
}

// Calculate distortion for a given transform block
static AVM_INLINE RD_STATS get_tx_blk_distortion(
    const AV2_COMP *cpi, MACROBLOCK *x, int plane, int block, int blk_row,
    int blk_col, TX_SIZE tx_size, int64_t block_sse, int eob, int dc_only_blk,
    int fsc_mode_in, int use_transform_domain_distortion) {
  RD_STATS this_rd_stats;
  av2_invalid_rd_stats(&this_rd_stats);

  if (eob == 0) {
    // When eob is 0, pixel domain distortion is more efficient and
    // accurate.
    this_rd_stats.dist = this_rd_stats.sse = block_sse;
  } else if (dc_only_blk || (fsc_mode_in && plane == AVM_PLANE_Y)) {
    this_rd_stats.sse = block_sse;
    this_rd_stats.dist =
        dist_block_px_domain(cpi, x, plane, block, blk_row, blk_col, tx_size);
  } else if (use_transform_domain_distortion) {
    dist_block_tx_domain(x, plane, block, tx_size, &this_rd_stats.dist,
                         &this_rd_stats.sse);
    if (txsize_sqr_up_map[tx_size] == TX_64X64) {
      // For 64-length transforms, only a 2x downsampled (32-length) version
      // of the residue is coded. As the forward transform is the orthogonal
      // projection onto the (2x replicated) 32-point basis functions, the
      // pixel domain distortion is the sum of the quantization error of the
      // coded coefficients and the energy lost by the downsampling, i.e.
      // (block_sse - coded_sse).
      this_rd_stats.dist += AVMMAX(block_sse - this_rd_stats.sse, 0);
      this_rd_stats.sse = block_sse;
    }
  } else {
    int64_t sse_diff = INT64_MAX;
    // high_energy threshold assumes that every pixel within a txfm block
    // has a residue energy of at least 25% of the maximum, i.e. 128 * 128
    // for 8 bit.
    const int64_t high_energy_thresh =
        ((int64_t)128 * 128 * tx_size_2d[tx_size]);
    const int is_high_energy = (block_sse >= high_energy_thresh);
    if (tx_size == TX_64X64 || is_high_energy) {
      // For 64-length transforms, only a downsampled (32-length) version of
      // the residue is coded (the decoder upsamples the 32-point inverse
      // transform output by 2x replication), so the inverse transform has a
      // tendency to overflow. sse_diff is effectively the energy lost by
      // that downsampling, here we use it to decide if we should do pixel
      // domain distortion. If the energy is mostly captured by the coded
      // coefficients, then it is unlikely that we have overflow issue in
      // inverse transform.
      dist_block_tx_domain(x, plane, block, tx_size, &this_rd_stats.dist,
                           &this_rd_stats.sse);
      sse_diff = block_sse - this_rd_stats.sse;
    }

    if (tx_size != TX_64X64 || !is_high_energy ||
        (sse_diff * 2) < this_rd_stats.sse) {
      const int64_t tx_domain_dist = this_rd_stats.dist;
      this_rd_stats.dist =
          dist_block_px_domain(cpi, x, plane, block, blk_row, blk_col, tx_size);
      // For high energy blocks, occasionally, the pixel domain distortion
      // can be artificially low due to clamping at reconstruction stage
      // even when inverse transform output is hugely different from the
      // actual residue.
      if (is_high_energy && this_rd_stats.dist < tx_domain_dist)
        this_rd_stats.dist = tx_domain_dist;
    } else {
      assert(sse_diff < INT64_MAX);
      this_rd_stats.dist += sse_diff;
    }
    this_rd_stats.sse = block_sse;
  }
  return this_rd_stats;
}

// Lightweight pre-distortion RD gate used inside search_tx_type's inner loop.
// Computes an approximate RD cost using transform-domain distortion and returns
// true when the candidate should be skipped (pruned).
static INLINE bool prune_tx_type_rd_calc_using_tx_domain_dist(
    MACROBLOCK *x, const uint16_t *eobs_ptr, int64_t block_sse,
    int64_t sec_tx_sse_to_be_coded, int64_t best_rd, int64_t ref_best_rd,
    int plane, int block, int stx, int rate_cost,
    int use_transform_domain_distortion, TX_SIZE tx_size,
    bool skip_pixel_dist_calc_using_tx_dist) {
  if (!skip_pixel_dist_calc_using_tx_dist || eobs_ptr[block] == 0 ||
      best_rd == INT64_MAX || use_transform_domain_distortion)
    return false;

  // sec_tx_sse_to_be_coded is the residual SSE after the forward
  // secondary transform, set by the prune_tx_rd_eval_sec_tx_sse filter earlier
  // in the loop. When available, block_sse - sec_tx_sse_to_be_coded is the
  // minimum distortion. If even this optimistic estimate exceeds best_rd or
  // ref_best_rd, there is no need to run the more expensive
  // dist_block_tx_domain() call below.
  if (sec_tx_sse_to_be_coded != INT64_MAX) {
    int64_t tmp_rd = RDCOST(x->rdmult, rate_cost,
                            AVMMAX((block_sse - sec_tx_sse_to_be_coded), 0));
    if (tmp_rd > AVMMIN(best_rd, ref_best_rd)) return true;
  }

  // Compute the tx-domain distortion. For 64x64 blocks or when a secondary
  // transform (stx) is applied, the coded coefficients cover only part of the
  // transform domain, so the residual energy (block_sse - coded_sse) is added
  // as a correction. Prune if the resulting RD exceeds the threshold.
  RD_STATS this_rd_stats;
  dist_block_tx_domain(x, plane, block, tx_size, &this_rd_stats.dist,
                       &this_rd_stats.sse);
  int64_t tx_domain_dist;
  if (stx != 0 || txsize_sqr_up_map[tx_size] == TX_64X64)
    tx_domain_dist =
        this_rd_stats.dist + AVMMAX((block_sse - this_rd_stats.sse), 0);
  else
    tx_domain_dist = this_rd_stats.dist;
  const int64_t tx_domain_rd = RDCOST(x->rdmult, rate_cost, tx_domain_dist);
  if (tx_domain_rd > AVMMIN(best_rd, ref_best_rd)) return true;

  return false;
}

// Cap on tx-partition-type sweep in the fast two-pass dry pass. Value 2 =
// TX_PARTITION_NONE + TX_PARTITION_SPLIT.
#define DRY_PASS_ALLOWED_MAX_TX_PARTITION_TYPES 2

// True when the fast two-pass dry pass should cap its inner tx-search loops
// (IST set / stx sweep and tx-partition-type sweep). Gated on speed >= 5 and
// inter frames only: on intra frames the capped dry pass mis-ranks shapes.
static AVM_INLINE bool dry_pass_caps_tx_search(const MACROBLOCK *x,
                                               const AV2_COMP *cpi) {
  return x->two_pass.apply_dry_pass_shortcuts && cpi->oxcf.speed >= 5 &&
         !frame_is_intra_only(&cpi->common);
}

// True when the fast two-pass dry pass should cap its tx-partition-type sweep
// to NONE + SPLIT. Enabled on intra frames whenever dry-pass shortcuts apply,
// and on inter frames at speed >= 5.
static AVM_INLINE bool dry_pass_caps_tx_part(const MACROBLOCK *x,
                                             const AV2_COMP *cpi) {
  return x->two_pass.apply_dry_pass_shortcuts &&
         (cpi->oxcf.speed >= 5 || frame_is_intra_only(&cpi->common));
}

// Effective disable_multiway_tx_part_in_rough_mode for the current block.
// Levels 2 and 3 (defer intra splits to winner mode) apply to intra blocks
// only; inter blocks use level 1 (defer multiway splits only). Level 4 defers
// allowed tx splits to winner mode for both intra and inter blocks.
static AVM_INLINE int get_tx_part_rough_mode_level(const AV2_COMP *cpi,
                                                   const MB_MODE_INFO *mbmi,
                                                   int tree_type) {
  const int level =
      cpi->sf.winner_mode_sf.disable_multiway_tx_part_in_rough_mode;
  if ((level == 2 || level == 3) && is_inter_block(mbmi, tree_type)) return 1;
  return level;
}

// True when the caller's winner-mode evaluation has already picked a
// tx-partition in mbmi->tx_partition_type[] for the current block, so a
// tx-partition search should defer to it instead of re-evaluating from scratch.
// Only level 1 reuses it; with levels >= 2, winner mode searches all allowed tx
// partitions (intra blocks at levels 2-3, both intra and inter at level 4).
static AVM_INLINE bool winner_mode_tx_partition_preselected(
    const TxfmSearchParams *txfm_params, const MB_MODE_INFO *mbmi,
    int tree_type, const AV2_COMP *cpi) {
  return txfm_params->eval_mode_type == WINNER_MODE_EVAL &&
         mbmi->region_type == MIXED_INTER_INTRA_REGION &&
         get_tx_part_rough_mode_level(cpi, mbmi, tree_type) == 1;
}

// True when winner-mode evaluation runs the deferred full intra tx-partition
// search for rough-mode levels >= 2 (where rough mode capped intra splits
// and winner mode discards TX_PARTITION_NONE if no split improves on it).
static AVM_INLINE bool winner_mode_defers_intra_tx_splits(
    const TxfmSearchParams *txfm_params, const MB_MODE_INFO *mbmi,
    int tree_type, const AV2_COMP *cpi) {
  return txfm_params->eval_mode_type == WINNER_MODE_EVAL &&
         mbmi->region_type == MIXED_INTER_INTRA_REGION &&
         get_tx_part_rough_mode_level(cpi, mbmi, tree_type) >= 2;
}

// Returns an upper bound of the energy any secondary transform (IST) kernel can
// keep, computed from the primary coefficients cached in temp_coeff by the
// primary trial. The IST only takes coefficients from the top-left 4x4 or 8x8
// low-frequency region of the primary coefficients, and the IST kernels are
// close to orthonormal, so the energy of that region bounds the energy any IST
// kernel can keep. Scaled the same way as sec_tx_sse in av2_fwd_stxfm().
static AVM_INLINE int64_t get_ist_input_energy_bound(const MACROBLOCK *x,
                                                     TX_SIZE tx_size, int bd) {
  const int32_t *const coeff = x->plane[AVM_PLANE_Y].temp_coeff;
  const int width = AVMMIN(tx_size_wide[tx_size], 32);
  const int height = AVMMIN(tx_size_high[tx_size], 32);
  const int sb_size = (width >= 8 && height >= 8) ? 8 : 4;
  uint64_t energy = 0;
  for (int r = 0; r < sb_size; ++r) {
    for (int c = 0; c < sb_size; ++c) {
      const int64_t v = coeff[r * width + c];
      energy += (uint64_t)(v * v);
    }
  }
  const int bd_shift = 2 * (bd - 8);
  const int rounding = bd_shift > 0 ? 1 << (bd_shift - 1) : 0;
  energy = (energy + rounding) >> bd_shift;
  const int tx_shift = (MAX_TX_SCALE - av2_get_tx_scale(tx_size)) * 2;
  energy = RIGHT_SIGNED_SHIFT(energy, tx_shift);
  energy += energy >> IST_INPUT_ENERGY_MARGIN_SHIFT;
  return (int64_t)energy;
}

typedef struct {
  const AV2_COMP *cpi;
  MACROBLOCK *x;
  int plane;
  int block;
  int blk_row;
  int blk_col;
  BLOCK_SIZE plane_bsize;
  TX_SIZE tx_size;
  uint8_t txw;
  uint8_t txh;
  int is_inter;
  int is_fsc;
  int is_lossless;
  int dc_only_blk;
  int64_t block_sse;
  int qstep;
  int tx_type_map_idx;
  int64_t ref_best_rd;
  int64_t per_px_mean;
  const TXB_CTX *txb_ctx;
  int use_transform_domain_distortion;
  int max_eob;
} TxSearchCtx;

// Computes an exact lower bound on the non-tx-type coefficient rate for any
// valid secondary transform (IST) candidate of primary_tx_type:
//   txb_skip_cost[0] + min_eob_cost(eob in [min_eob, max_ist_eob]) + 1-bit sign
// The EOB coefficient is always non-DC (eob >= 2 on intra, >= 4 on inter) and
// AV2 parity hiding applies only to DC, so its 1-bit sign is always coded.
static AVM_INLINE int get_exact_ist_base_rate(const TxSearchCtx *ctx,
                                              PRIMARY_TX_TYPE primary_tx_type) {
  const MACROBLOCK *const x = ctx->x;
  const TX_SIZE tx_size = ctx->tx_size;
  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  const LV_MAP_COEFF_COST *const txb_costs =
      &x->coeff_costs.coeff_costs[txs_ctx][PLANE_TYPE_Y];
  const int eob_multi_size = txsize_log2_minus4[tx_size];
  const LV_MAP_EOB_COST *const eob_costs =
      &x->coeff_costs.eob_costs[eob_multi_size][PLANE_TYPE_Y];
  const int is_inter = ctx->is_inter;
  const int skip_cost0 =
      txb_costs->txb_skip_cost[is_inter][ctx->txb_ctx->txb_skip_ctx][0];

  const int st_size_class =
      (ctx->txw == 8 && ctx->txh == 8 && primary_tx_type == DCT_DCT) ? 1
      : (ctx->txw >= 8 && ctx->txh >= 8) ? (primary_tx_type == DCT_DCT ? 2 : 3)
                                         : 0;
  const int max_ist_eob = (st_size_class == 0)   ? IST_4x4_HEIGHT
                          : (st_size_class == 1) ? IST_8x8_HEIGHT_RED
                          : (st_size_class == 3) ? IST_ADST_NZ_CNT
                                                 : IST_8x8_HEIGHT;
  int min_eob_cost;
  if (!is_inter) {
    // eob == 2 (eob_pt = 2, no extra bits).
    min_eob_cost = eob_costs->eob_cost[0][1];
    // eob in [3, 4] (eob_pt = 3, 1 extra bit).
    const int c3 =
        eob_costs->eob_cost[0][2] + AVMMIN(txb_costs->eob_extra_cost[0][0],
                                           txb_costs->eob_extra_cost[0][1]);
    min_eob_cost = AVMMIN(min_eob_cost, c3);
  } else {
    // Inter IST requires eob >= 4: eob == 4 (eob_pt = 3, bit = 1).
    min_eob_cost = eob_costs->eob_cost[1][2] + txb_costs->eob_extra_cost[0][1];
  }
  // eob in [5, 8] (eob_pt = 4, 2 offset bits -> 1 ctx bit + 1 literal bit).
  {
    const int c4 = eob_costs->eob_cost[is_inter][3] +
                   AVMMIN(txb_costs->eob_extra_cost[1][0],
                          txb_costs->eob_extra_cost[1][1]) +
                   av2_cost_literal(1);
    min_eob_cost = AVMMIN(min_eob_cost, c4);
  }
  if (max_ist_eob >= 9) {
    // eob in [9, 16] (eob_pt = 5, 3 offset bits -> 1 ctx bit + 2 literal bits).
    const int c5 = eob_costs->eob_cost[is_inter][4] +
                   AVMMIN(txb_costs->eob_extra_cost[2][0],
                          txb_costs->eob_extra_cost[2][1]) +
                   av2_cost_literal(2);
    min_eob_cost = AVMMIN(min_eob_cost, c5);
  }
  if (max_ist_eob >= 17) {
    // eob in [17, max_ist_eob] (eob_pt = 6, 4 offset bits). When
    // max_ist_eob <= 24 (e.g. 20), only the bit=0 half is reachable.
    const int extra6 = max_ist_eob > 24
                           ? AVMMIN(txb_costs->eob_extra_cost[3][0],
                                    txb_costs->eob_extra_cost[3][1])
                           : txb_costs->eob_extra_cost[3][0];
    const int c6 =
        eob_costs->eob_cost[is_inter][5] + extra6 + av2_cost_literal(3);
    min_eob_cost = AVMMIN(min_eob_cost, c6);
  }
  return skip_cost0 + min_eob_cost + av2_cost_literal(1);
}

// Exact lower bound on get_tx_type_cost() for a specific IST candidate
// (primary_tx_type, stx > 0, stx_set) across all valid EOB values.
static AVM_INLINE int get_exact_ist_tx_type_cost(
    const TxSearchCtx *ctx, PRIMARY_TX_TYPE primary_tx_type, int stx,
    SEC_TX_SET stx_set) {
  const AV2_COMMON *const cm = &ctx->cpi->common;
  const MACROBLOCK *const x = ctx->x;
  const MACROBLOCKD *const xd = &x->e_mbd;
  const TX_TYPE tx_type = pack_tx_type(primary_tx_type, stx, stx_set);
  const int reduced_tx_set = cm->features.reduced_tx_set_used;
  if (!ctx->is_inter) {
    return get_tx_type_cost(x, xd, AVM_PLANE_Y, ctx->tx_size, tx_type,
                            reduced_tx_set, /*eob=*/2, 0, 0);
  }
  // For inter IST (txw >= 16, txh >= 16, 4 <= eob <= 32), eob_tx_ctx is always
  // 0 except at eob == 17 when txw == 16 (ctx == 1).
  int cost = get_tx_type_cost(x, xd, AVM_PLANE_Y, ctx->tx_size, tx_type,
                              reduced_tx_set, /*eob=*/4, 0, 0);
  if (ctx->txw == 16) {
    const int c1 = get_tx_type_cost(x, xd, AVM_PLANE_Y, ctx->tx_size, tx_type,
                                    reduced_tx_set, /*eob=*/17, 0, 0);
    cost = AVMMIN(cost, c1);
  }
  return cost;
}

// Evaluates one transform type candidate and updates the best candidate.
// Returns the RD cost of the candidate, or INT64_MAX if it is pruned.
static AVM_FORCE_INLINE int64_t evaluate_tx_candidate(
    const TxSearchCtx *ctx, PRIMARY_TX_TYPE primary_tx_type, int stx,
    SEC_TX_SET stx_set, int min_stx_rate, TxfmParam *txfm_param,
    QUANT_PARAM *quant_param, int skip_trellis, int skip_trellis_in,
    uint8_t *skip_trellis_based_on_satd, int *coeffs_available, bool *eob_found,
    int64_t *best_rd, RD_STATS *best_rd_stats, TX_TYPE *best_tx_type,
    uint8_t *best_txb_ctx, uint16_t *best_eob, tran_low_t **best_dqcoeff,
    bool *early_term, int *ist_buf_filled, int ist_follows) {
  const AV2_COMP *const cpi = ctx->cpi;
  const AV2_COMMON *const cm = &cpi->common;
  const TX_SPEED_FEATURES *const tx_sf = &cpi->sf.tx_sf;
  MACROBLOCK *const x = ctx->x;
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const TxfmSearchParams *const txfm_params = &x->txfm_search_params;
  struct macroblock_plane *const mb_plane = &x->plane[ctx->plane];
  const uint16_t *const eobs_ptr = mb_plane->eobs;

  TX_TYPE tx_type = pack_tx_type(primary_tx_type, stx, stx_set);
  txfm_param->primary_tx_type = primary_tx_type;
  txfm_param->sec_tx_type = stx;
  txfm_param->sec_tx_set = stx_set;

  assert(av2_tx_type_in_range(tx_type.primary_tx, tx_type.sec_tx,
                              tx_type.sec_set, ctx->txw, ctx->txh));
  if (av2_use_qmatrix(&cm->quant_params, xd, mbmi->segment_id)) {
    av2_setup_qmatrix(&cm->quant_params, xd, ctx->plane, ctx->tx_size,
                      tx_type.primary_tx, quant_param);
  }
  if (ctx->plane == AVM_PLANE_Y)
    xd->tx_type_map[ctx->tx_type_map_idx] = tx_type;
  int64_t sec_tx_sse_to_be_coded = INT64_MAX;
  int64_t *const sec_tx_sse_ptr =
      tx_sf->prune_tx_rd_eval_sec_tx_sse ? &sec_tx_sse_to_be_coded : NULL;
  if (!ctx->dc_only_blk)
    av2_xform(x, ctx->plane, ctx->block, ctx->blk_row, ctx->blk_col,
              ctx->plane_bsize, txfm_param, ist_follows ? 1 : 2, sec_tx_sse_ptr,
              ist_buf_filled);
  else
    av2_xform_dc_only(x, ctx->plane, ctx->block, txfm_param, ctx->per_px_mean);
  if (prune_sec_txfm_rd_eval(sec_tx_sse_to_be_coded, ctx->block_sse, *best_rd,
                             x->rdmult, min_stx_rate,
                             tx_sf->prune_tx_rd_eval_sec_tx_sse)) {
    return INT64_MAX;
  }
  *coeffs_available = 1;

  const TX_CLASS tx_class = tx_type_to_class[primary_tx_type];
  const bool use_tcq = tcq_enable(cpi->common.features.tcq_mode,
                                  ctx->is_lossless, ctx->plane, tx_class);
  if (UNLIKELY(use_tcq)) {
    skip_trellis_based_on_satd[primary_tx_type] = (uint8_t)skip_trellis;
  } else {
    skip_trellis_based_on_satd[primary_tx_type] =
        (uint8_t)skip_trellis_opt_based_on_satd(
            x, quant_param, ctx->plane, ctx->block, ctx->tx_size,
            cpi->oxcf.q_cfg.quant_b_adapt, ctx->qstep,
            txfm_params->coeff_opt_satd_threshold, skip_trellis_in,
            ctx->dc_only_blk);
  }

  uint8_t fsc_mode_in =
      ((cm->seq_params.enable_fsc && ctx->is_fsc &&
        ctx->plane == AVM_PLANE_Y) ||
       use_inter_fsc(cm, ctx->plane, tx_type.primary_tx, ctx->is_inter));
  // When enable_trellis_deadzone_boost is set, the increased deadzone is
  // applied for every trellis-quantized block, not only for TCQ.
  int use_deadzone_boost = 0;
  bool use_trellis_quant = quant_param->use_optimize_b && !fsc_mode_in;
  if (tx_sf->enable_trellis_deadzone_boost && !ctx->is_lossless) {
    use_deadzone_boost = use_trellis_quant;
  } else if (tx_sf->enable_tcq_deadzone_boost && !ctx->is_lossless) {
    use_deadzone_boost =
        use_tcq && use_trellis_quant &&
        cm->quant_params.base_qindex < tx_sf->adaptive_tcq_threshold_qidx;
  }
  av2_quant(use_deadzone_boost, x, ctx->plane, ctx->block, txfm_param,
            quant_param);
  uint16_t *const eob = &mb_plane->eobs[ctx->block];
  if (UNLIKELY(fsc_mode_in)) {
    if (primary_tx_type == IDTX) {
      if (*eob != 0) *eob = av2_get_max_eob(txfm_param->tx_size);
    }
  }

  // Pre-skip the all-zero (eob == 0) and DC-only (eob == 1) cases on
  // intra luma. The eob == 1 branch kills the candidate when the
  // primary is non-DCT or stx > 0. The eob == 0 branch is narrower:
  // it only kills stx > 0 candidates, so a non-DCT primary with
  // stx == 0 that quantized to all-zero can still win via skip
  // coding (bitstream signals the tx_type and elides the
  // coefficients).
  if (prune_tx_search_by_eob(*eob, ctx->plane, ctx->is_inter, primary_tx_type,
                             stx, eob_found,
                             tx_sf->prune_intra_ist_stx_by_zero_eob)) {
    return INT64_MAX;
  }
  if (prune_tx_search_by_pre_rd_check(
          cm, x, ctx->txb_ctx, *best_rd, ctx->block_sse, stx, ctx->plane,
          ctx->block, *eob, ctx->tx_size, tx_type, fsc_mode_in,
          quant_param->use_optimize_b, tx_sf->prune_tx_search_by_pre_rd)) {
    return INT64_MAX;
  }
  int rate_cost = 0;
  if (UNLIKELY(fsc_mode_in && quant_param->use_optimize_b)) {
    av2_optimize_fsc(cpi, x, ctx->plane, ctx->block, ctx->tx_size, tx_type,
                     ctx->txb_ctx, &rate_cost);
  } else if (quant_param->use_optimize_b) {
    av2_optimize_b(cpi, x, ctx->plane, ctx->block, ctx->tx_size, tx_type,
                   CCTX_NONE, ctx->txb_ctx, &rate_cost,
                   tx_sf->delay_trellis_start);
  } else {
    const bool enable_parity_hiding =
        cm->features.allow_parity_hiding && !ctx->is_lossless &&
        ctx->plane == AVM_PLANE_Y && ph_allowed_tx_types[primary_tx_type] &&
        (mb_plane->eobs[ctx->block] > PHTHRESH);
    if (UNLIKELY(enable_parity_hiding))
      parity_hiding_trellis_off(cpi, x, ctx->plane, ctx->block, ctx->tx_size,
                                tx_type);

    rate_cost =
        cost_coeffs(cm, x, ctx->plane, ctx->block, ctx->tx_size, tx_type,
                    CCTX_NONE, ctx->txb_ctx, cm->features.reduced_tx_set_used);
  }
  // Post-trellis safety net: re-apply the same eob == 0 / eob == 1
  // pre-skip logic in case trellis (RDOQ) adjusted the eob across
  // the threshold.
  if (prune_tx_search_by_eob(*eob, ctx->plane, ctx->is_inter, primary_tx_type,
                             stx, eob_found,
                             tx_sf->prune_intra_ist_stx_by_zero_eob)) {
    return INT64_MAX;
  }

  // If rd cost based on coeff rate alone is already more than best_rd,
  // terminate early.
  if (RDCOST(x->rdmult, rate_cost, 0) > *best_rd) return INT64_MAX;

  if (prune_tx_type_rd_calc_using_tx_domain_dist(
          x, eobs_ptr, ctx->block_sse, sec_tx_sse_to_be_coded, *best_rd,
          ctx->ref_best_rd, ctx->plane, ctx->block, stx, rate_cost,
          ctx->use_transform_domain_distortion, ctx->tx_size,
          tx_sf->skip_pixel_dist_calc_using_tx_dist)) {
    return INT64_MAX;
  }
  RD_STATS this_rd_stats = get_tx_blk_distortion(
      cpi, x, ctx->plane, ctx->block, ctx->blk_row, ctx->blk_col, ctx->tx_size,
      ctx->block_sse, eobs_ptr[ctx->block], ctx->dc_only_blk, fsc_mode_in,
      ctx->use_transform_domain_distortion);

  this_rd_stats.rate = rate_cost;

  const int64_t rd = RDCOST(x->rdmult, this_rd_stats.rate, this_rd_stats.dist);

  if (ctx->is_lossless) {
    assert(this_rd_stats.dist == 0);
  }

  if (rd < *best_rd) {
    *best_rd = rd;
    *best_rd_stats = this_rd_stats;
    *best_tx_type = tx_type;
    *best_txb_ctx = mb_plane->txb_entropy_ctx[ctx->block];
    *best_eob = mb_plane->eobs[ctx->block];
    // Swap dqcoeff buffers.
    tran_low_t *const tmp_dqcoeff = *best_dqcoeff;
    *best_dqcoeff = mb_plane->dqcoeff;
    mb_plane->dqcoeff = tmp_dqcoeff;
  }

#if CONFIG_COLLECT_RD_STATS == 1
  if (ctx->plane == AVM_PLANE_Y) {
    PrintTransformUnitStats(cpi, x, &this_rd_stats, ctx->blk_row, ctx->blk_col,
                            ctx->plane_bsize, ctx->tx_size, tx_type.primary_tx,
                            rd);
  }
#endif  // CONFIG_COLLECT_RD_STATS == 1

#if COLLECT_TX_SIZE_DATA
  collect_tx_size_data(x, ctx->plane, ctx->blk_row, ctx->blk_col,
                       ctx->plane_bsize, ctx->tx_size, tx_type.primary_tx, rd);
#endif  // COLLECT_TX_SIZE_DATA

  assert(tx_sf->adaptive_tx_type_search_idx < 6);
  // Terminate the search early, If the best rd is higher than the
  // reference best rd and number of coded coefficients are smaller
  // than a threshold.
  int search_level = 0;
  if (tx_sf->enable_adaptive_tx_search_level) {
    const int eob_level = (mb_plane->eobs[ctx->block] >= (ctx->max_eob / 4)) ? 0
                          : (mb_plane->eobs[ctx->block] >= (ctx->max_eob / 12))
                              ? 1
                              : 2;
    search_level =
        tx_type_prune_level_3regions[eob_level]
                                    [tx_sf->adaptive_tx_type_search_idx];
  } else {
    search_level =
        tx_type_prune_level[mb_plane->eobs[ctx->block] < ctx->max_eob / 8]
                           [tx_sf->adaptive_tx_type_search_idx];
  }
  if (search_level &&
      (*best_rd - (*best_rd >> search_level)) > ctx->ref_best_rd) {
    *early_term = true;
  }

  // Terminate transform type search if the block has been quantized to
  // all zero.
  if (tx_sf->tx_type_search.skip_tx_search && !(*best_eob) &&
      (!cpi->sf.tx_sf.tx_type_search.eob_adapt_skip_tx_search ||
       ctx->max_eob <= cpi->sf.tx_sf.tx_type_search.skip_tx_search_max_eob)) {
    *early_term = true;
  }

  return rd;
}

// Outlined secondary transform (IST) candidate loop (disabled in realtime
// mode) so evaluate_tx_candidate() is not duplicated inside search_tx_type().
static AVM_NOINLINE void search_sec_tx_type_ist(
    const TxSearchCtx *ctx, PRIMARY_TX_TYPE primary_tx_type,
    PREDICTION_MODE intra_mode, int64_t primary_tx_rd, int tx_cache_hit,
    TX_TYPE tx_cache_winner, TxfmParam *txfm_param, QUANT_PARAM *quant_param,
    int skip_trellis, uint8_t *skip_trellis_based_on_satd,
    int *coeffs_available, bool *eob_found, int64_t *best_rd,
    RD_STATS *best_rd_stats, TX_TYPE *best_tx_type, uint8_t *best_txb_ctx,
    uint16_t *best_eob, tran_low_t **best_dqcoeff, bool *skip_idx) {
  const AV2_COMP *const cpi = ctx->cpi;
  const TX_SPEED_FEATURES *const tx_sf = &cpi->sf.tx_sf;
  MACROBLOCK *const x = ctx->x;
  MACROBLOCKD *const xd = &x->e_mbd;

  // Skip the IST trials for inter DCT_DCT if its primary trial (stx == 0)
  // is not promising compared to the reference RD or skip RD.
  if (tx_sf->prune_inter_ist_by_dct_rd && ctx->is_inter &&
      primary_tx_type == DCT_DCT) {
    const int skip_ctx = av2_get_skip_txfm_context(xd);
    const int64_t skip_rd = RDCOST(
        x->rdmult, x->mode_costs.skip_txfm_cost[skip_ctx][1], ctx->block_sse);
    const int64_t rd_limit =
        (ctx->ref_best_rd != INT64_MAX && ctx->ref_best_rd > 0)
            ? ctx->ref_best_rd
            : skip_rd;
    if (primary_tx_rd > rd_limit) {
      return;
    }
  }

  // On a cache hit, evaluate only the cached secondary transform, keeping
  // the no-IST candidate above as a baseline.
  if (tx_cache_hit && (tx_cache_winner.primary_tx != primary_tx_type ||
                       tx_cache_winner.sec_tx == 0)) {
    return;
  }

  // Skip all IST trials of this primary type with one check. Any IST kernel
  // keeps at most the energy of the low-frequency region of the primary
  // coefficients, and everything else becomes distortion. If even this lower
  // bound of the distortion (with zero rate) exceeds best_rd, every IST trial
  // would be pruned by prune_sec_txfm_rd_eval(), so only check it together
  // with that speed feature.
  int64_t ist_energy = INT64_MAX;
  if (tx_sf->prune_tx_rd_eval_sec_tx_sse && *best_rd != INT64_MAX) {
    ist_energy = get_ist_input_energy_bound(x, ctx->tx_size, xd->bd);
    if (RDCOST(x->rdmult, 0, AVMMAX(ctx->block_sse - ist_energy, 0)) > *best_rd)
      return;
  }

  const int max_set_id = get_ist_max_set_id(
      /*skip_stx=*/false, ctx->is_inter, ctx->txw, ctx->txh, primary_tx_type);
  assert(max_set_id < IST_SET_SIZE);

  // At GOOD speed 0, tighten the IST energy and pre-transform bounds with the
  // exact minimum signaling/EOB/sign rate for each candidate.
  const bool use_exact_ist_rate_bound = cpi->oxcf.mode == GOOD &&
                                        cpi->oxcf.speed == 0 &&
                                        tx_sf->prune_tx_rd_eval_sec_tx_sse;
  int64_t skip_rd = INT64_MAX;
  int cand_min_rate[IST_SET_SIZE][STX_TYPES] = { { 0 } };
  SEC_TX_SET stx_sets[IST_SET_SIZE];
  for (int set_idx = 0; set_idx < max_set_id; ++set_idx) {
    const uint8_t set_id = get_ist_set_id(set_idx, ctx->is_inter, intra_mode,
                                          ctx->txw, ctx->txh, primary_tx_type);
    stx_sets[set_idx] =
        (SEC_TX_SET)((primary_tx_type == ADST_ADST) ? set_id + IST_SET_SIZE
                                                    : set_id);
  }
  if (use_exact_ist_rate_bound) {
    const int ist_base_rate = get_exact_ist_base_rate(ctx, primary_tx_type);
    if (!ctx->is_inter && !tx_sf->prune_intra_ist_stx_by_zero_eob) {
      const TX_SIZE txs_ctx = get_txsize_entropy_ctx(ctx->tx_size);
      const int skip_cost1 =
          x->coeff_costs.coeff_costs[txs_ctx][PLANE_TYPE_Y]
              .txb_skip_cost[0][ctx->txb_ctx->txb_skip_ctx][1];
      skip_rd = RDCOST(x->rdmult, skip_cost1, ctx->block_sse);
    }
    int min_all_ist_rate = INT_MAX;
    for (int set_idx = 0; set_idx < max_set_id; ++set_idx) {
      const SEC_TX_SET stx_set = stx_sets[set_idx];
      for (int stx = 1; stx < STX_TYPES; ++stx) {
        if (tx_cache_hit &&
            pack_tx_type(primary_tx_type, stx, stx_set).packed_tx_type !=
                tx_cache_winner.packed_tx_type) {
          cand_min_rate[set_idx][stx] = 0;
          continue;
        }
        const int r = ist_base_rate + get_exact_ist_tx_type_cost(
                                          ctx, primary_tx_type, stx, stx_set);
        cand_min_rate[set_idx][stx] = r;
        if (r < min_all_ist_rate) min_all_ist_rate = r;
      }
    }
    if (min_all_ist_rate < INT_MAX && *best_rd != INT64_MAX &&
        *best_rd <= skip_rd &&
        RDCOST(x->rdmult, min_all_ist_rate,
               AVMMAX(ctx->block_sse - ist_energy, 0)) > *best_rd) {
      return;
    }
  }

  // Tracks filled ist_input_buf slots and whether p->coeff has been zeroed
  // once (slot IST_COEFF_ZEROED_SLOT) for this IST search.
  int ist_buf_filled[IST_BUF_STATE_SLOTS] = { 0 };
  for (int set_idx = 0; set_idx < max_set_id && !(*skip_idx); ++set_idx) {
    txfm_param->sec_tx_set_idx = set_idx;
    const SEC_TX_SET stx_set = stx_sets[set_idx];
    for (int stx = 1; stx < STX_TYPES && !(*skip_idx); ++stx) {
      if (tx_cache_hit &&
          pack_tx_type(primary_tx_type, stx, stx_set).packed_tx_type !=
              tx_cache_winner.packed_tx_type) {
        continue;
      }
      const int min_stx_rate = (use_exact_ist_rate_bound &&
                                *best_rd != INT64_MAX && *best_rd <= skip_rd)
                                   ? cand_min_rate[set_idx][stx]
                                   : 0;
      if (min_stx_rate > 0 && RDCOST(x->rdmult, min_stx_rate, 0) > *best_rd) {
        continue;
      }
      evaluate_tx_candidate(
          ctx, primary_tx_type, stx, stx_set, min_stx_rate, txfm_param,
          quant_param, skip_trellis, skip_trellis, skip_trellis_based_on_satd,
          coeffs_available, eob_found, best_rd, best_rd_stats, best_tx_type,
          best_txb_ctx, best_eob, best_dqcoeff, skip_idx, ist_buf_filled, 1);
    }
  }
}

// Search for the best transform type for a given transform block.
// This function can be used for both inter and intra, both luma and chroma.
static void search_tx_type(const AV2_COMP *cpi, MACROBLOCK *x, int plane,
                           int block, int blk_row, int blk_col,
                           BLOCK_SIZE plane_bsize, TX_SIZE tx_size,
                           int *coeffs_available, const TXB_CTX *const txb_ctx,
                           FAST_TX_SEARCH_MODE ftxs_mode, int skip_trellis,
                           int64_t ref_best_rd, RD_STATS *best_rd_stats) {
  const AV2_COMMON *cm = &cpi->common;
  const TX_SPEED_FEATURES *const tx_sf = &cpi->sf.tx_sf;
  MACROBLOCKD *xd = &x->e_mbd;
  MB_MODE_INFO *mbmi = xd->mi[0];
  const TxfmSearchParams *txfm_params = &x->txfm_search_params;
  const bool is_fsc = mbmi->fsc_mode[xd->tree_type == CHROMA_PART];
  const PREDICTION_MODE intra_mode = get_intra_mode(mbmi, plane);
  const bool is_inter = is_inter_block(mbmi, xd->tree_type);
  const bool is_lossless = xd->lossless[mbmi->segment_id];
  const uint8_t txw = tx_size_wide[tx_size];
  const uint8_t txh = tx_size_high[tx_size];

  int64_t best_rd = INT64_MAX;
  uint16_t best_eob = 0;
  TX_TYPE best_tx_type = MAKE_TX_TYPE_FROM_PRIMARY_TX_TYPE(DCT_DCT);
  int rate_cost = 0;
  // The buffer used to swap dqcoeff in macroblockd_plane so we can keep dqcoeff
  // of the best tx_type.
  tran_low_t *const this_dqcoeff = x->dqcoeff_buf;
  struct macroblock_plane *const mb_plane = &x->plane[plane];
  tran_low_t *orig_dqcoeff = mb_plane->dqcoeff;
  tran_low_t *best_dqcoeff = this_dqcoeff;
  const int tx_type_map_idx =
      plane ? 0 : blk_row * xd->tx_type_map_stride + blk_col;
  av2_invalid_rd_stats(best_rd_stats);

  if (UNLIKELY(is_fsc && (txw > FSC_MAXWIDTH || txh > FSC_MAXHEIGHT) &&
               plane == AVM_PLANE_Y))
    return;

  skip_trellis |=
      !is_trellis_used(cpi->optimize_seg_arr[mbmi->segment_id], DRY_RUN_NORMAL);
  // Skip RDOQ in the dry pass, except under TCQ whose state-machine dequant
  // needs trellis-quantized coefficients for correct distortion.
  skip_trellis |=
      x->two_pass.apply_dry_pass_shortcuts &&
      !tcq_enable(cm->features.tcq_mode, is_lossless, plane, TX_CLASS_2D);

  uint8_t best_txb_ctx = 0;
  // txk_allowed = PRIMARY_TX_TYPES: >1 tx types are allowed.
  // txk_allowed < PRIMARY_TX_TYPES: only that specific tx type is allowed.
  PRIMARY_TX_TYPE txk_allowed = PRIMARY_TX_TYPES;
  PRIMARY_TX_TYPE txk_map[PRIMARY_TX_TYPES] = { DCT_DCT,
                                                ADST_DCT,
                                                DCT_ADST,
                                                ADST_ADST,
                                                FLIPADST_DCT,
                                                DCT_FLIPADST,
                                                FLIPADST_FLIPADST,
                                                ADST_FLIPADST,
                                                FLIPADST_ADST,
                                                IDTX,
                                                V_DCT,
                                                H_DCT,
                                                V_ADST,
                                                H_ADST,
                                                V_FLIPADST,
                                                H_FLIPADST };

  const int dequant_shift = xd->bd - 5;

  const int qstep =
      ROUND_POWER_OF_TWO(mb_plane->dequant_QTX[1], QUANT_TABLE_BITS) >>
      dequant_shift;

  const bool predict_dc_block =
      txfm_params->predict_dc_level && txw != 64 && txh != 64;

  // At GOOD speed 0, cache full exact transform RD results per superblock,
  // keyed by block coordinates and all search-affecting parameters so hits
  // bypass pixel_diff_dist, prune_tx_2D, fwd/inv transform, quant, and TCQ
  // while leaving cpu-used >= 1 and REALTIME 100% unchanged.
  TxCache *tx_cache = NULL;
  uint64_t tx_cache_key = 0;
  int tx_cache_hit = 0;
  TX_TYPE tx_cache_winner = MAKE_TX_TYPE_FROM_PRIMARY_TX_TYPE(DCT_DCT);
  const bool use_full_tx_cache =
      cpi->oxcf.mode == GOOD && cpi->oxcf.speed == 0 &&
      tx_sf->use_tx_result_cache && plane == AVM_PLANE_Y && !is_lossless &&
      !predict_dc_block;
  if (use_full_tx_cache) {
    tx_cache = x->txfm_search_info.tx_result_cache;
    const int diff_stride = block_size_wide[plane_bsize];
    const int16_t *const residual =
        x->plane[AVM_PLANE_Y].src_diff +
        (((blk_row * diff_stride) + blk_col) << MI_SIZE_LOG2);
    uint64_t base =
        av2_tx_cache_hash(residual, diff_stride, txw, txh, x->qindex,
                          txb_ctx ? txb_ctx->txb_skip_ctx : 0,
                          txb_ctx ? txb_ctx->dc_sign_ctx : 0);
    const uint64_t extra_flags =
        ((uint64_t)tx_size << 1) |
        ((uint64_t)txfm_params->prune_2d_txfm_mode << 8) |
        ((uint64_t)(ftxs_mode & FTXS_DCT_AND_1D_DCT_ONLY) << 12) |
        ((uint64_t)(txfm_params->use_default_intra_tx_type != 0) << 14) |
        ((uint64_t)(txfm_params->use_default_inter_tx_type != 0) << 15) |
        ((uint64_t)(mbmi->segment_id & 0xF) << 16) |
        ((uint64_t)(mbmi->use_intrabc[0] != 0) << 20) |
        ((uint64_t)(xd->tree_type & 0x7) << 21) |
        ((uint64_t)(txfm_params->use_transform_domain_distortion & 0x7) << 24);
    const uint64_t coeff_opt_th =
        ((uint64_t)txfm_params->coeff_opt_dist_threshold << 32) |
        (uint32_t)txfm_params->coeff_opt_satd_threshold;
    base = av2_tx_cache_fold(base, extra_flags);
    base = av2_tx_cache_fold(base, coeff_opt_th);
    tx_cache_key = av2_tx_cache_mix(
        base, (uint32_t)(xd->mi_row + blk_row),
        (uint32_t)(xd->mi_col + blk_col), is_inter, is_fsc,
        is_inter ? 0 : intra_mode, x->rd_model, skip_trellis,
        av2_get_ext_tx_set_type(tx_size, is_inter,
                                cm->features.reduced_tx_set_used),
        av2_use_qmatrix(&cm->quant_params, xd, mbmi->segment_id), x->rdmult,
        x->two_pass.apply_dry_pass_shortcuts);
    const TxCacheEntry *const ce =
        av2_tx_cache_lookup_entry(tx_cache, tx_cache_key);
    if (ce != NULL && ce->has_full) {
      TX_TYPE wt;
      wt.packed_tx_type = ce->winner;
      xd->enable_ist = (is_inter ? cm->seq_params.enable_inter_ist
                                 : cm->seq_params.enable_ist) &&
                       !is_fsc && !is_lossless;
      best_rd_stats->rate = ce->rate;
      best_rd_stats->dist = ce->dist;
      best_rd_stats->sse = ce->sse;
      best_rd_stats->skip_txfm = (ce->eob == 0);
      update_txk_array(xd, blk_row, blk_col, tx_size, wt);
      mb_plane->txb_entropy_ctx[block] = ce->txb_ctx;
      mb_plane->eobs[block] = ce->eob;
      recon_intra(cpi, x, plane, block, blk_row, blk_col, plane_bsize, tx_size,
                  txb_ctx, ce->skip_trellis, wt, 1, &rate_cost, ce->eob);
      mb_plane->txb_entropy_ctx[block] = ce->txb_ctx;
      mb_plane->eobs[block] = ce->eob;
      return;
    }
  }

  int64_t block_sse;
  unsigned int block_mse_q8;
  int dc_only_blk = 0;
  int64_t per_px_mean = INT64_MAX;
  if (predict_dc_block) {
    predict_dc_only_block(x, plane, plane_bsize, tx_size, block, blk_row,
                          blk_col, best_rd_stats, &block_sse, &block_mse_q8,
                          &per_px_mean, &dc_only_blk, cm);
    if (best_rd_stats->skip_txfm == 1) {
      // Ensure that xd->tx_type_map is initialized.
      if (plane == AVM_PLANE_Y)
        update_txk_array(xd, blk_row, blk_col, tx_size,
                         MAKE_TX_TYPE_FROM_PRIMARY_TX_TYPE(DCT_DCT));
      return;
    }
  } else {
    block_sse = pixel_diff_dist(cm, x, plane, blk_row, blk_col, plane_bsize,
                                txw, txh, &block_mse_q8);
    assert(block_mse_q8 != UINT_MAX);
  }

  // Bit mask to indicate which transform types are allowed in the RD search.
  uint16_t allowed_tx_mask =
      get_tx_mask(cpi, x, plane, blk_row, blk_col, plane_bsize, tx_size,
                  ftxs_mode, dc_only_blk, &txk_allowed, txk_map);

  block_sse = ROUND_POWER_OF_TWO(block_sse, (xd->bd - 8) * 2);
  block_mse_q8 = ROUND_POWER_OF_TWO(block_mse_q8, (xd->bd - 8) * 2);
  block_sse *= 16;
  // Use mse / qstep^2 based threshold logic to take decision of R-D
  // optimization of coeffs. For smaller residuals, coeff optimization
  // would be helpful. For larger residuals, R-D optimization may not be
  // effective.
  // TODO(any): Experiment with variance and mean based thresholds
  int perform_block_coeff_opt = 0;
  // With enable_tcq_coeff_opt_threshold the TCQ blocks also go through the
  // threshold logic instead of always doing coeff optimization.
  if (UNLIKELY(
          !cpi->sf.rd_sf.enable_tcq_coeff_opt_threshold &&
          tcq_enable(cm->features.tcq_mode, is_lossless, plane, TX_CLASS_2D))) {
    perform_block_coeff_opt = 1;
  } else {
    perform_block_coeff_opt =
        ((uint64_t)block_mse_q8 <=
         (uint64_t)txfm_params->coeff_opt_dist_threshold * qstep * qstep);
  }
  skip_trellis |= !perform_block_coeff_opt;

  // Flag to indicate if distortion should be calculated in transform domain or
  // not during iterating through transform type candidates.
  // Transform domain distortion is accurate for higher residuals.
  // TODO(any): Experiment with variance and mean based thresholds
  int use_transform_domain_distortion =
      (txfm_params->use_transform_domain_distortion > 0) &&
      (block_mse_q8 >= txfm_params->tx_domain_dist_threshold) &&
      // Note: 64-length transforms are allowed too: see the correction for
      // the downsampling loss in get_tx_blk_distortion().
      // Use pixel domain distortion for IST
      // TODO(any): Make IST compatible with tx domain distortion
      !(cm->seq_params.enable_ist || cm->seq_params.enable_inter_ist) &&
      // Use pixel domain distortion for DC only blocks
      !dc_only_blk;
  // Flag to indicate if an extra calculation of distortion in the pixel domain
  // should be performed at the end, after the best transform type has been
  // decided.
  int calc_pixel_domain_distortion_final =
      txfm_params->use_transform_domain_distortion == 1 &&
      use_transform_domain_distortion && x->rd_model != LOW_TXFM_RD;
  if (calc_pixel_domain_distortion_final &&
      (txk_allowed < PRIMARY_TX_TYPES || allowed_tx_mask == 0x0001))
    calc_pixel_domain_distortion_final = use_transform_domain_distortion = 0;

  TxfmParam txfm_param;
  QUANT_PARAM quant_param;
  uint8_t skip_trellis_based_on_satd[PRIMARY_TX_TYPES] = { 0 };
  av2_setup_xform(cm, x, plane, tx_size,
                  MAKE_TX_TYPE_FROM_PRIMARY_TX_TYPE(DCT_DCT), CCTX_NONE,
                  &txfm_param);

  const int xform_quant_b =
      USE_B_QUANT_NO_TRELLIS ? AV2_XFORM_QUANT_B : AV2_XFORM_QUANT_FP;
  av2_setup_quant(tx_size, !skip_trellis,
                  skip_trellis ? xform_quant_b : AV2_XFORM_QUANT_FP,
                  cpi->oxcf.q_cfg.quant_b_adapt, &quant_param);

  bool eob_found = false;
  const bool is_rect_horz = txw > txh;
  PRIMARY_TX_TYPE best_long_side_tx_type = DCT_DCT;

  const int is_border_block = get_visible_dimensions(
      xd, plane, blk_col, blk_row, txw, txh, cm->width, cm->height, NULL, NULL);

  xd->enable_ist = (is_inter ? cm->seq_params.enable_inter_ist
                             : cm->seq_params.enable_ist) &&
                   !is_fsc && !is_lossless;

  // Transform search result cache (speed >= 1 winner-only path).  Deliberately
  // placed here: it is after skip_trellis is final and after the block above
  // that turns off transform-domain distortion when `allowed_tx_mask ==
  // 0x0001`, so restricting the mask cannot change any earlier decision.
  if (!use_full_tx_cache && UNLIKELY(tx_sf->use_tx_result_cache &&
                                     plane == AVM_PLANE_Y && !dc_only_blk)) {
    tx_cache = x->txfm_search_info.tx_result_cache;
    const int diff_stride = block_size_wide[plane_bsize];
    const int16_t *const residual =
        x->plane[AVM_PLANE_Y].src_diff +
        (((blk_row * diff_stride) + blk_col) << MI_SIZE_LOG2);
    const uint64_t base =
        av2_tx_cache_hash(residual, diff_stride, txw, txh, x->qindex,
                          txb_ctx ? txb_ctx->txb_skip_ctx : 0,
                          txb_ctx ? txb_ctx->dc_sign_ctx : 0) ^
        (tx_size << 1);
    tx_cache_key = av2_tx_cache_mix(
        base, 0u, 0u, is_inter, is_fsc, intra_mode, x->rd_model, skip_trellis,
        av2_get_ext_tx_set_type(tx_size, is_inter,
                                cm->features.reduced_tx_set_used),
        av2_use_qmatrix(&cm->quant_params, xd, mbmi->segment_id), x->rdmult,
        x->two_pass.apply_dry_pass_shortcuts);
    const int cached = av2_tx_cache_lookup(tx_cache, tx_cache_key);
    if (cached >= 0) {
      tx_cache_hit = 1;
      tx_cache_winner.packed_tx_type = (uint16_t)cached;
      const uint16_t winner_bit = 1 << tx_cache_winner.primary_tx;
      if (allowed_tx_mask & winner_bit) {
        // Keep DCT_DCT in the mask: the prune gates inside the loop can reject
        // the winner, and a single-candidate mask would then leave the search
        // with nothing evaluated.
        const uint16_t dct_bit = 1 << DCT_DCT;
        allowed_tx_mask &= winner_bit | dct_bit;
      } else {
        // The cached winner is not a candidate here, so drop the hit: leaving
        // it set would make every secondary transform mismatch it and skip the
        // whole IST search.
        tx_cache_hit = 0;
        tx_cache_winner = MAKE_TX_TYPE_FROM_PRIMARY_TX_TYPE(DCT_DCT);
      }
    }
  }

  const int max_eob = av2_get_max_eob(tx_size);

  TxSearchCtx ctx;
  ctx.cpi = cpi;
  ctx.x = x;
  ctx.plane = plane;
  ctx.block = block;
  ctx.blk_row = blk_row;
  ctx.blk_col = blk_col;
  ctx.plane_bsize = plane_bsize;
  ctx.tx_size = tx_size;
  ctx.txw = txw;
  ctx.txh = txh;
  ctx.is_inter = is_inter;
  ctx.is_fsc = is_fsc;
  ctx.is_lossless = is_lossless;
  ctx.dc_only_blk = dc_only_blk;
  ctx.block_sse = block_sse;
  ctx.qstep = qstep;
  ctx.tx_type_map_idx = tx_type_map_idx;
  ctx.ref_best_rd = ref_best_rd;
  ctx.per_px_mean = per_px_mean;
  ctx.txb_ctx = txb_ctx;
  ctx.use_transform_domain_distortion = use_transform_domain_distortion;
  ctx.max_eob = max_eob;

  // Fold loop-invariant FSC/IDTX gates into rem_tx_mask so the loop exits as
  // soon as all allowed transform types have been visited.
  uint16_t rem_tx_mask = allowed_tx_mask;
  if (UNLIKELY(is_fsc && plane == AVM_PLANE_Y)) {
    rem_tx_mask &= (uint16_t)(1u << IDTX);
  }
  if (!is_lossless && !is_fsc && !is_inter) {
    rem_tx_mask &= (uint16_t)~(1u << IDTX);
  }
  const bool need_rect_prune =
      txfm_param.tx_set_type == EXT_TX_SET_LONG_SIDE_32 ||
      txfm_param.tx_set_type == EXT_TX_SET_LONG_SIDE_64;

  // For each primary transform type, evaluate the primary trial (stx = 0)
  // first, then its secondary transform (IST) trials.
  bool any_early_term = false;
  for (int tx_idx = 0; tx_idx < PRIMARY_TX_TYPES && rem_tx_mask; ++tx_idx) {
    PRIMARY_TX_TYPE primary_tx_type = txk_map[tx_idx];
    if (UNLIKELY(need_rect_prune) &&
        prune_rectangular_tx_type(tx_idx, txfm_param.tx_set_type, plane, is_fsc,
                                  is_rect_horz, allowed_tx_mask, best_tx_type,
                                  &primary_tx_type, &best_long_side_tx_type)) {
      rem_tx_mask &= (uint16_t)~(1u << primary_tx_type);
      continue;
    }
    const uint16_t tx_bit = (uint16_t)(1u << primary_tx_type);
    if (!(rem_tx_mask & tx_bit)) continue;
    rem_tx_mask &= (uint16_t)~tx_bit;

    const int skip_trellis_in = skip_trellis;
    // skip_trellis_opt_based_on_satd() may have changed the trellis setting in
    // quant_param for the previous primary; reset it for this primary.
    av2_update_trellisq(!skip_trellis_in,
                        skip_trellis_in ? xform_quant_b : AV2_XFORM_QUANT_FP,
                        cpi->oxcf.q_cfg.quant_b_adapt, &quant_param);
    if (UNLIKELY(is_border_block))
      av2_subtract_txb(x, plane, plane_bsize, blk_col, blk_row, tx_size,
                       cm->width, cm->height, primary_tx_type);

    // Fast dry pass ranks shapes only; force the (set_idx=0, stx=0) baseline.
    const bool skip_stx =
        !xd->enable_ist ||
        (primary_tx_type != DCT_DCT && primary_tx_type != ADST_ADST) ||
        plane != AVM_PLANE_Y ||
        (is_inter ? (primary_tx_type != DCT_DCT || txw < 16 || txh < 16)
                  : intra_mode >= PAETH_PRED) ||
        dc_only_blk || eob_found || dry_pass_caps_tx_search(x, cpi);

    bool skip_idx = false;
    // Primary transform search (stx = 0).
    txfm_param.sec_tx_set_idx = 0;
    const int64_t primary_tx_rd = evaluate_tx_candidate(
        &ctx, primary_tx_type, 0, SEC_TX_SET_0, /*min_stx_rate=*/0, &txfm_param,
        &quant_param, skip_trellis, skip_trellis_in, skip_trellis_based_on_satd,
        coeffs_available, &eob_found, &best_rd, best_rd_stats, &best_tx_type,
        &best_txb_ctx, &best_eob, &best_dqcoeff, &skip_idx, NULL, !skip_stx);
    if (skip_idx) {
      any_early_term = true;
      break;
    }

    // Only the DCT_DCT primary trial (stx == 0) can set eob_found, so it
    // cannot change during the IST trials below.
    if (LIKELY(skip_stx || eob_found)) continue;

    search_sec_tx_type_ist(&ctx, primary_tx_type, intra_mode, primary_tx_rd,
                           tx_cache_hit, tx_cache_winner, &txfm_param,
                           &quant_param, skip_trellis,
                           skip_trellis_based_on_satd, coeffs_available,
                           &eob_found, &best_rd, best_rd_stats, &best_tx_type,
                           &best_txb_ctx, &best_eob, &best_dqcoeff, &skip_idx);
    if (skip_idx) {
      any_early_term = true;
      break;
    }
  }

  if (((best_eob == 1 && best_tx_type.primary_tx != DCT_DCT &&
        plane == AVM_PLANE_Y) ||
       best_rd == INT64_MAX) &&
      !is_inter) {
    best_tx_type = MAKE_TX_TYPE_FROM_PRIMARY_TX_TYPE(DCT_DCT);
  }

  if (use_full_tx_cache) {
    if (!any_early_term && best_rd != INT64_MAX &&
        !calc_pixel_domain_distortion_final &&
        !(best_eob == 1 && best_tx_type.primary_tx != DCT_DCT && !is_inter)) {
      av2_tx_cache_store_full(
          tx_cache, tx_cache_key, best_tx_type.packed_tx_type,
          best_rd_stats->rate, best_rd_stats->dist, best_rd_stats->sse,
          best_eob, best_txb_ctx,
          skip_trellis_based_on_satd[best_tx_type.primary_tx]);
    }
  } else if (tx_cache != NULL && best_rd != INT64_MAX &&
             !(best_eob == 1 && best_tx_type.primary_tx != DCT_DCT &&
               !is_inter)) {
    av2_tx_cache_store(tx_cache, tx_cache_key, best_tx_type.packed_tx_type);
  }

  best_rd_stats->skip_txfm = best_eob == 0;
  if (plane == AVM_PLANE_Y)
    update_txk_array(xd, blk_row, blk_col, tx_size, best_tx_type);
  mb_plane->txb_entropy_ctx[block] = best_txb_ctx;
  mb_plane->eobs[block] = best_eob;
  skip_trellis = skip_trellis_based_on_satd[best_tx_type.primary_tx];

  // Point dqcoeff to the quantized coefficients corresponding to the best
  // transform type, then we can skip transform and quantization, e.g. in the
  // final pixel domain distortion calculation and recon_intra().
  mb_plane->dqcoeff = best_dqcoeff;

  if (calc_pixel_domain_distortion_final && best_eob) {
    best_rd_stats->dist =
        dist_block_px_domain(cpi, x, plane, block, blk_row, blk_col, tx_size);
    best_rd_stats->sse = block_sse;
  }

  if (plane == AVM_PLANE_Y && best_eob == 1 &&
      best_tx_type.primary_tx != DCT_DCT && !is_inter) {
    av2_invalid_rd_stats(best_rd_stats);
  }

  // Intra mode needs decoded pixels such that the next transform block
  // can use them for prediction. If cctx is enabled, this reconstruction
  // should be done later in search_cctx_type, when cctx type is chosen.
  if (plane == AVM_PLANE_Y || !is_cctx_allowed(cm, xd)) {
    recon_intra(cpi, x, plane, block, blk_row, blk_col, plane_bsize, tx_size,
                txb_ctx, skip_trellis, best_tx_type, 0, &rate_cost, best_eob);
    mb_plane->dqcoeff = orig_dqcoeff;
  }
}

// Search for the best CCTX type for a given transform block.
static void search_cctx_type(const AV2_COMP *cpi, MACROBLOCK *x, int block,
                             int blk_row, int blk_col, BLOCK_SIZE plane_bsize,
                             TX_SIZE tx_size, int uv_coeffs_available,
                             const TXB_CTX *const txb_ctx_uv,
                             const int skip_trellis, RD_STATS *best_rd_stats) {
  const AV2_COMMON *cm = &cpi->common;
  MACROBLOCKD *xd = &x->e_mbd;
  MB_MODE_INFO *mbmi = xd->mi[0];
  struct macroblock_plane *const p_c1 = &x->plane[AVM_PLANE_U];
  struct macroblock_plane *const p_c2 = &x->plane[AVM_PLANE_V];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);

  const int max_eob = av2_get_max_eob(tx_size);
  int64_t best_rd = RDCOST(x->rdmult, best_rd_stats->rate, best_rd_stats->dist);
  uint16_t best_eob_c1 = p_c1->eobs[block];
  uint16_t best_eob_c2 = p_c2->eobs[block];
  if (cpi->oxcf.mode == REALTIME && cpi->oxcf.speed >= 7 && best_eob_c1 == 0 &&
      best_eob_c2 == 0) {
    best_rd_stats->skip_txfm = 1;
    update_cctx_array(xd, blk_row, blk_col, 0, 0, TX_4X4, CCTX_NONE);
    return;
  }
  CctxType best_cctx_type = CCTX_NONE;
  TX_TYPE tx_type =
      av2_get_tx_type(xd, PLANE_TYPE_UV, blk_row, blk_col, tx_size,
                      is_reduced_tx_set_used(cm, PLANE_TYPE_UV));
  TxfmParam txfm_param;
  av2_setup_xform(cm, x, AVM_PLANE_U, tx_size, tx_type, CCTX_NONE, &txfm_param);
  QUANT_PARAM quant_param;
  // Match search_tx_type(): honor segment trellis setting during RD search.
  const int skip_trellis_eff =
      skip_trellis ||
      !is_trellis_used(cpi->optimize_seg_arr[mbmi->segment_id], DRY_RUN_NORMAL);
  int xform_quant_idx =
      skip_trellis_eff
          ? (USE_B_QUANT_NO_TRELLIS ? AV2_XFORM_QUANT_B : AV2_XFORM_QUANT_FP)
          : AV2_XFORM_QUANT_FP;
  av2_setup_quant(tx_size, !skip_trellis_eff, xform_quant_idx,
                  cpi->oxcf.q_cfg.quant_b_adapt, &quant_param);

  if (!uv_coeffs_available) {
    for (int plane = AVM_PLANE_U; plane <= AVM_PLANE_V; plane++) {
      av2_subtract_txb(x, plane, plane_bsize, blk_col, blk_row, tx_size,
                       cm->width, cm->height, tx_type.primary_tx);
    }
    av2_xform(x, AVM_PLANE_U, block, blk_row, blk_col, plane_bsize, &txfm_param,
              0, NULL, NULL);
    av2_xform(x, AVM_PLANE_V, block, blk_row, blk_col, plane_bsize, &txfm_param,
              0, NULL, NULL);
    if (av2_use_qmatrix(&cm->quant_params, xd, mbmi->segment_id))
      av2_setup_qmatrix(&cm->quant_params, xd, AVM_PLANE_U, tx_size,
                        tx_type.primary_tx, &quant_param);
    av2_quant(0, x, AVM_PLANE_U, block, &txfm_param, &quant_param);
    if (av2_use_qmatrix(&cm->quant_params, xd, mbmi->segment_id))
      av2_setup_qmatrix(&cm->quant_params, xd, AVM_PLANE_V, tx_size,
                        tx_type.primary_tx, &quant_param);
    av2_quant(0, x, AVM_PLANE_V, block, &txfm_param, &quant_param);
  }

  int rate_cost[2] = { 0, 0 };

  // The buffer used to swap dqcoeff in macroblockd_plane so we can keep dqcoeff
  // of the best tx_type. best_dqcoeff are initialized as those dqcoeffs
  // obtained earlier with CCTX_NONE
  const int max_sb_square_y = 1 << num_pels_log2_lookup[cm->sb_size];
  const int max_sb_square_uv =
      max_sb_square_y >>
      (cm->seq_params.subsampling_x + cm->seq_params.subsampling_y);
  assert(max_sb_square_uv <= MAX_SB_SQUARE);
  (void)max_sb_square_uv;
  tran_low_t *this_dqcoeff_c1 = x->cctx_scratch;
  tran_low_t *this_dqcoeff_c2 = x->cctx_scratch + MAX_SB_SQUARE;
  memcpy(this_dqcoeff_c1 + BLOCK_OFFSET(block),
         p_c1->dqcoeff + BLOCK_OFFSET(block), sizeof(tran_low_t) * max_eob);
  memcpy(this_dqcoeff_c2 + BLOCK_OFFSET(block),
         p_c2->dqcoeff + BLOCK_OFFSET(block), sizeof(tran_low_t) * max_eob);
  tran_low_t *orig_dqcoeff_c1 = p_c1->dqcoeff;
  tran_low_t *orig_dqcoeff_c2 = p_c2->dqcoeff;
  tran_low_t *best_dqcoeff_c1 = this_dqcoeff_c1;
  tran_low_t *best_dqcoeff_c2 = this_dqcoeff_c2;

  uint16_t *eobs_ptr_c1 = x->plane[AVM_PLANE_U].eobs;
  uint16_t *eobs_ptr_c2 = x->plane[AVM_PLANE_V].eobs;
  uint8_t best_txb_ctx_c1 = 0;
  uint8_t best_txb_ctx_c2 = 0;

  // CCTX is performed in-place, so these buffers are needed to store original
  // transform coefficients.
  tran_low_t *orig_coeff_c1 = x->cctx_scratch + 2 * MAX_SB_SQUARE;
  tran_low_t *orig_coeff_c2 = orig_coeff_c1 + MAX_TX_SQUARE;
  memcpy(orig_coeff_c1, p_c1->coeff + BLOCK_OFFSET(block),
         sizeof(tran_low_t) * max_eob);
  memcpy(orig_coeff_c2, p_c2->coeff + BLOCK_OFFSET(block),
         sizeof(tran_low_t) * max_eob);

  // Iterate through all transform type candidates.
  for (CctxType cctx_type = CCTX_START; cctx_type < CCTX_TYPES; ++cctx_type) {
    RD_STATS this_rd_stats;
    av2_invalid_rd_stats(&this_rd_stats);

    update_cctx_array(xd, blk_row, blk_col, 0, 0, TX_4X4, cctx_type);
    forward_cross_chroma_transform(x, block, tx_size, cctx_type);

    int skip_cctx_eval = 0;
    for (int plane = AVM_PLANE_U; plane <= AVM_PLANE_V; plane++) {
      if (av2_use_qmatrix(&cm->quant_params, xd, mbmi->segment_id))
        av2_setup_qmatrix(&cm->quant_params, xd, plane, tx_size,
                          tx_type.primary_tx, &quant_param);
      av2_quant(0, x, plane, block, &txfm_param, &quant_param);

      skip_cctx_eval = skip_cctx_eval_based_on_eob(
          plane, is_inter, eobs_ptr_c1[block], cctx_type);
      if (skip_cctx_eval) break;

      // Calculate rate cost of quantized coefficients.
      uint8_t fsc_mode =
          ((cm->seq_params.enable_fsc &&
            mbmi->fsc_mode[xd->tree_type == CHROMA_PART] &&
            plane == PLANE_TYPE_Y) ||
           use_inter_fsc(cm, plane, tx_type.primary_tx, is_inter));
      if (quant_param.use_optimize_b) {
        if (fsc_mode)
          av2_optimize_fsc(cpi, x, plane, block, tx_size, tx_type,
                           &txb_ctx_uv[plane - AVM_PLANE_U],
                           &rate_cost[plane - AVM_PLANE_U]);
        else
          av2_optimize_b(cpi, x, plane, block, tx_size, tx_type, cctx_type,
                         &txb_ctx_uv[plane - AVM_PLANE_U],
                         &rate_cost[plane - AVM_PLANE_U], false);
        skip_cctx_eval = skip_cctx_eval_based_on_eob(
            plane, is_inter, eobs_ptr_c1[block], cctx_type);
        if (skip_cctx_eval) break;
      } else {
        rate_cost[plane - AVM_PLANE_U] = cost_coeffs(
            cm, x, plane, block, tx_size, tx_type, cctx_type,
            &txb_ctx_uv[plane - AVM_PLANE_U], cm->features.reduced_tx_set_used);
      }
    }

    // Recover the original transform coefficients
    if (cctx_type < CCTX_TYPES - 1) {
      memcpy(p_c1->coeff + BLOCK_OFFSET(block), orig_coeff_c1,
             sizeof(tran_low_t) * max_eob);
      memcpy(p_c2->coeff + BLOCK_OFFSET(block), orig_coeff_c2,
             sizeof(tran_low_t) * max_eob);
    }
    if (skip_cctx_eval) continue;

    // TODO(kslu) for negative angles, skip av2_xform_quant and reuse previous
    // dqcoeffs
    uint64_t sse_dqcoeff_c1 = avm_sum_squares_i32(
        p_c1->dqcoeff + BLOCK_OFFSET(block), (int32_t)max_eob);
    uint64_t sse_dqcoeff_c2 = avm_sum_squares_i32(
        p_c2->dqcoeff + BLOCK_OFFSET(block), (int32_t)max_eob);
    if (sse_dqcoeff_c2 > sse_dqcoeff_c1) continue;

    // If rd cost based on coeff rate alone is already more than best_rd,
    // terminate early.
    if (RDCOST(x->rdmult, rate_cost[0] + rate_cost[1], 0) > best_rd) continue;

    // Calculate distortion.
    if (eobs_ptr_c1[block] == 0 && eobs_ptr_c2[block] == 0) {
      // When eob is 0, pixel domain distortion is more efficient and accurate.
      this_rd_stats.dist = this_rd_stats.sse = best_rd_stats->sse;
    } else {
      this_rd_stats.dist = joint_uv_dist_block_px_domain(cpi, x, block, blk_row,
                                                         blk_col, tx_size);
      this_rd_stats.sse = best_rd_stats->sse;
    }

    this_rd_stats.rate = rate_cost[0] + rate_cost[1];

    const int64_t rd =
        RDCOST(x->rdmult, this_rd_stats.rate, this_rd_stats.dist);

    if (rd < best_rd) {
      best_rd = rd;
      *best_rd_stats = this_rd_stats;
      best_cctx_type = cctx_type;
      best_txb_ctx_c1 = p_c1->txb_entropy_ctx[block];
      best_txb_ctx_c2 = p_c2->txb_entropy_ctx[block];
      best_eob_c1 = p_c1->eobs[block];
      best_eob_c2 = p_c2->eobs[block];
      // Swap dqcoeff buffers
      tran_low_t *const tmp_dqcoeff_c1 = best_dqcoeff_c1;
      tran_low_t *const tmp_dqcoeff_c2 = best_dqcoeff_c2;
      best_dqcoeff_c1 = p_c1->dqcoeff;
      best_dqcoeff_c2 = p_c2->dqcoeff;
      p_c1->dqcoeff = tmp_dqcoeff_c1;
      p_c2->dqcoeff = tmp_dqcoeff_c2;
    }
  }

  assert(best_rd != INT64_MAX);

  best_rd_stats->skip_txfm = (best_eob_c1 == 0 && best_eob_c2 == 0);

  if (best_eob_c1 == 1 && !is_inter && best_cctx_type != CCTX_NONE) {
    best_cctx_type = CCTX_NONE;
    update_cctx_array(xd, blk_row, blk_col, 0, 0, TX_4X4, CCTX_NONE);
  } else {
    update_cctx_array(xd, blk_row, blk_col, 0, 0, TX_4X4, best_cctx_type);
  }

  p_c1->txb_entropy_ctx[block] = best_txb_ctx_c1;
  p_c2->txb_entropy_ctx[block] = best_txb_ctx_c2;
  p_c1->eobs[block] = best_eob_c1;
  p_c2->eobs[block] = best_eob_c2;

  assert(IMPLIES(best_cctx_type > CCTX_NONE, best_eob_c1 > 0));

  // Point dqcoeff to the quantized coefficients corresponding to the best
  // transform type, then we can skip transform and quantization, e.g. in the
  // final pixel domain distortion calculation and recon_intra().
  p_c1->dqcoeff = best_dqcoeff_c1;
  p_c2->dqcoeff = best_dqcoeff_c2;

  // Intra mode needs decoded pixels such that the next transform block can use
  // them for prediction. Here, quantization is not need, so there is no need
  // to run recon_intra with AVM_PLANE_U. Note that transforms for both chroma
  // planes will be handled in recon_intra with AVM_PLANE_V.
  recon_intra(cpi, x, AVM_PLANE_V, block, blk_row, blk_col, plane_bsize,
              tx_size, &txb_ctx_uv[1], skip_trellis, tx_type, 0, &rate_cost[1],
              AVMMAX(best_eob_c1, best_eob_c2));
  p_c1->dqcoeff = orig_dqcoeff_c1;
  p_c2->dqcoeff = orig_dqcoeff_c2;
}

// Reconstruct a chroma transform block with CCTX_NONE from the quantized
// coefficients left in dqcoeff by search_tx_type(), for use when the CCTX
// search is skipped. This matches the reconstruction at the end of
// search_cctx_type() when CCTX_NONE wins.
static void recon_intra_uv_cctx_none(const AV2_COMP *cpi, MACROBLOCK *x,
                                     int block, int blk_row, int blk_col,
                                     BLOCK_SIZE plane_bsize, TX_SIZE tx_size,
                                     const TXB_CTX *const txb_ctx_v,
                                     const int skip_trellis) {
  const AV2_COMMON *cm = &cpi->common;
  MACROBLOCKD *xd = &x->e_mbd;
  const TX_TYPE tx_type =
      av2_get_tx_type(xd, PLANE_TYPE_UV, blk_row, blk_col, tx_size,
                      is_reduced_tx_set_used(cm, PLANE_TYPE_UV));
  int rate_cost = 0;
  const uint16_t max_eob = AVMMAX(x->plane[AVM_PLANE_U].eobs[block],
                                  x->plane[AVM_PLANE_V].eobs[block]);
  recon_intra(cpi, x, AVM_PLANE_V, block, blk_row, blk_col, plane_bsize,
              tx_size, txb_ctx_v, skip_trellis, tx_type, 0, &rate_cost,
              max_eob);
}

// Pick transform type for a luma transform block of tx_size. Note this function
// is used only for inter-predicted blocks.
static AVM_INLINE void tx_type_rd(const AV2_COMP *cpi, MACROBLOCK *x,
                                  TX_SIZE tx_size, int blk_row, int blk_col,
                                  int block, int plane_bsize, TXB_CTX *txb_ctx,
                                  RD_STATS *rd_stats,
                                  FAST_TX_SEARCH_MODE ftxs_mode,
                                  int64_t ref_rdcost) {
  av2_subtract_txb(x, AVM_PLANE_Y, plane_bsize, blk_col, blk_row, tx_size,
                   cpi->common.width, cpi->common.height, DCT_DCT);
  RD_STATS this_rd_stats;
  const int skip_trellis = 0;
  int dummy = 0;
  search_tx_type(cpi, x, 0, block, blk_row, blk_col, plane_bsize, tx_size,
                 &dummy, txb_ctx, ftxs_mode, skip_trellis, ref_rdcost,
                 &this_rd_stats);

  if (this_rd_stats.dist == INT64_MAX || this_rd_stats.rate == INT_MAX) {
    return;
  }

  av2_merge_rd_stats(rd_stats, &this_rd_stats);
}

static AVM_INLINE void try_tx_block_no_split(
    const AV2_COMP *cpi, MACROBLOCK *x, int blk_row, int blk_col, int block,
    TX_SIZE tx_size, int depth, BLOCK_SIZE plane_bsize,
    const ENTROPY_CONTEXT *ta, const ENTROPY_CONTEXT *tl,
    int txfm_partition_ctx, RD_STATS *rd_stats, int64_t ref_best_rd,
    FAST_TX_SEARCH_MODE ftxs_mode, TxCandidateInfo *no_split,
    const AV2_COMMON *cm) {
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  struct macroblock_plane *const p = &x->plane[0];
  const int bw = mi_size_wide[plane_bsize];
  const ENTROPY_CONTEXT *const pta = ta + blk_col;
  const ENTROPY_CONTEXT *const ptl = tl + blk_row;
  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  TXB_CTX txb_ctx;
  get_txb_ctx(plane_bsize, tx_size, 0, pta, ptl, &txb_ctx,
              mbmi->fsc_mode[xd->tree_type == CHROMA_PART] &&
                  cm->seq_params.enable_fsc);
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int pred_mode_ctx =
      (is_inter || mbmi->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
  const int zero_blk_rate =
      x->coeff_costs.coeff_costs[txs_ctx][PLANE_TYPE_Y]
          .txb_skip_cost[pred_mode_ctx][txb_ctx.txb_skip_ctx][1];
  rd_stats->zero_rate = zero_blk_rate;
  tx_type_rd(cpi, x, tx_size, blk_row, blk_col, block, plane_bsize, &txb_ctx,
             rd_stats, ftxs_mode, ref_best_rd);
  assert(rd_stats->rate < INT_MAX);

  const int pick_skip_txfm =
      !xd->lossless[mbmi->segment_id] &&
      (rd_stats->skip_txfm == 1 ||
       RDCOST(x->rdmult, rd_stats->rate, rd_stats->dist) >=
           RDCOST(x->rdmult, zero_blk_rate, rd_stats->sse));
  if (pick_skip_txfm) {
#if CONFIG_RD_DEBUG
    update_txb_coeff_cost(rd_stats, 0, tx_size, blk_row, blk_col,
                          zero_blk_rate - rd_stats->rate);
#endif  // CONFIG_RD_DEBUG
    rd_stats->rate = zero_blk_rate;
    rd_stats->dist = rd_stats->sse;
    p->eobs[block] = 0;
    p->bobs[block] = 0;
    // The block is coded as all-zero, so its entropy context is 0.
    p->txb_entropy_ctx[block] = 0;
    update_txk_array(xd, blk_row, blk_col, tx_size,
                     MAKE_TX_TYPE_FROM_PRIMARY_TX_TYPE(DCT_DCT));
  }
  rd_stats->skip_txfm = pick_skip_txfm;
  set_blk_skip(x->txfm_search_info.blk_skip[0], blk_row * bw + blk_col,
               pick_skip_txfm);

  (void)depth;
  (void)txfm_partition_ctx;

  no_split->rd = RDCOST(x->rdmult, rd_stats->rate, rd_stats->dist);
  no_split->txb_entropy_ctx = p->txb_entropy_ctx[block];
  no_split->tx_type =
      xd->tx_type_map[blk_row * xd->tx_type_map_stride + blk_col];
}

// Store the NONE transform partition RD
static AVM_INLINE void push_top_tx_part_none_rd(int64_t *top_rds, int cnt,
                                                int64_t rd) {
  assert(cnt > 0 && cnt <= TOP_INTER_TX_PART_COUNT);
  for (int i = 0; i < cnt; ++i) {
    if (rd < top_rds[i]) {
      for (int j = cnt - 1; j > i; --j) {
        top_rds[j] = top_rds[j - 1];
      }
      top_rds[i] = rd;
      break;
    }
  }
}

static AVM_INLINE bool prune_by_top_tx_part_none_rd(const int64_t *top_rds,
                                                    int cnt, int64_t rd) {
  assert(cnt > 0 && cnt <= TOP_INTER_TX_PART_COUNT);
  return top_rds[cnt - 1] != INT64_MAX && rd > top_rds[cnt - 1];
}

static AVM_INLINE int get_active_inter_top_tx_part_cnt(
    const MB_MODE_INFO *mbmi, TX_PARTITION_TYPE type,
    bool prune_inter_tx_part_rd_eval) {
  if (!prune_inter_tx_part_rd_eval || type != TX_PARTITION_NONE ||
      mbmi->skip_mode != 0 || !is_inter_ref_frame(mbmi->ref_frame[0])) {
    return 0;
  }
  return TOP_INTER_TX_PART_COUNT;
}

// Prune directional/multi-way transform partitions based on the winning
// partition so far and `restrict_tx_partition_type_search` (levels 0..3).
static AVM_INLINE bool prune_tx_partition_type(TX_PARTITION_TYPE type,
                                               TX_PARTITION_TYPE best_type,
                                               bool is_rect, int restrict_level,
                                               bool is_inter) {
  if ((type == TX_PARTITION_HORZ4 && best_type == TX_PARTITION_VERT) ||
      (type == TX_PARTITION_VERT4 && best_type == TX_PARTITION_HORZ)) {
    return true;
  }
  if (restrict_level <= 0 || type < TX_PARTITION_HORZ) return false;
  if (restrict_level >= 3) return true;
  if (type < TX_PARTITION_HORZ4) return false;
  if (!is_rect) return true;

  if ((type == TX_PARTITION_HORZ4 && best_type != TX_PARTITION_HORZ) ||
      (type == TX_PARTITION_VERT4 && best_type != TX_PARTITION_VERT)) {
    return true;
  }

  if (!is_inter || restrict_level >= 2) {
    if ((type == TX_PARTITION_HORZ5 && best_type != TX_PARTITION_HORZ &&
         best_type != TX_PARTITION_HORZ4) ||
        (type == TX_PARTITION_VERT5 && best_type != TX_PARTITION_VERT &&
         best_type != TX_PARTITION_VERT4)) {
      return true;
    }
  }
  return false;
}

// Compute the half-open [first_type, end_type) interval of TX_PARTITION_TYPE
// candidates allowed by sequence flags, dry-pass shortcuts, rough/winner
// evaluation stage, and quad-split-only restriction caps.
static AVM_INLINE void get_tx_partition_search_range(
    const AV2_COMP *cpi, const MACROBLOCK *x,
    const TxfmSearchParams *txfm_params, bool tx_partition_preselected,
    int *first_type, int *end_type) {
  const MACROBLOCKD *const xd = &x->e_mbd;
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  int first = TX_PARTITION_NONE;
  int end = TX_PARTITION_TYPES;

  if (cpi->oxcf.txfm_cfg.reduced_tx_part_set) {
    end = AVMMIN(end, TX_PARTITION_VERT + 1);
  }
  // Fast dry pass ranks shapes only; cap to NONE + SPLIT (NONE alone
  // under-ranks blocks that want a split). Skip the cap when the caller has
  // pre-selected a multiway partition via WINNER_MODE_EVAL, so we do not
  // silently discard it.
  if (dry_pass_caps_tx_part(x, cpi) && !tx_partition_preselected) {
    end = AVMMIN(end, DRY_PASS_ALLOWED_MAX_TX_PARTITION_TYPES);
  }
  if (!cpi->sf.tx_sf.enable_tx_partition) {
    end = AVMMIN(end, TX_PARTITION_NONE + 1);
  }
  if (cpi->sf.tx_sf.restrict_tx_partition_type_search >= 3) {
    end = AVMMIN(end, TX_PARTITION_SPLIT + 1);
  }

  const int rough_level =
      get_tx_part_rough_mode_level(cpi, mbmi, xd->tree_type);
  if (rough_level > 0 && mbmi->region_type == MIXED_INTER_INTRA_REGION) {
    if (rough_level >= 2) {
      if (txfm_params->eval_mode_type == MODE_EVAL) {
        const int max_rough =
            (rough_level == 2) ? TX_PARTITION_SPLIT : TX_PARTITION_NONE;
        end = AVMMIN(end, max_rough + 1);
      }
    } else if (txfm_params->eval_mode_type == MODE_EVAL) {
      end = AVMMIN(end, TX_PARTITION_VERT + 1);
    } else if (txfm_params->eval_mode_type == WINNER_MODE_EVAL) {
      first = TX_PARTITION_HORZ4;
    }
  }

  *first_type = first;
  *end_type = end;
}

// Search for the best tx partition type for a given luma block.
// Number of strips the residual is divided into along each axis when testing
// whether it is stationary.
#define TX_PART_STRIPS_LOG2 2
#define TX_PART_STRIPS (1 << TX_PART_STRIPS_LOG2)

// The residual counts as stationary along an axis when its strongest strip
// exceeds the average strip by at most 1/TX_PART_STATIONARITY_MARGIN, so the
// strip energies must agree to within (1 + 1/MARGIN).
// MARGIN = 2 --> 1.5X
#define TX_PART_STATIONARITY_MARGIN 2

// Tests whether the prediction residual of a transform block is stationary
// along each axis.
//
// Splitting a transform block trades away the coding gain of one large
// transform in exchange for describing the pieces separately, and pays the rate
// of signalling the split on top. That trade can only pay off when the residual
// is non stationary along the split axis: if its energy is spread evenly across
// the block then every piece sees the same statistics the whole block did, so
// the split gives up transform gain and buys nothing back.
//
// The residual is divided into TX_PART_STRIPS strips along each axis and the
// strip energies are compared against their mean. Horizontal partitions cut the
// block into strips stacked vertically, so they are governed by the variation
// across rows, and vertical partitions by the variation across columns. The
// measurement is subsampled on larger blocks, which costs a small fraction of a
// single partition trial.
static AVM_INLINE void measure_residual_stationarity(
    const MACROBLOCK *x, BLOCK_SIZE plane_bsize, int blk_row, int blk_col,
    TX_SIZE max_tx_size, int margin, int *stationary_rows,
    int *stationary_cols) {
  *stationary_rows = 0;
  *stationary_cols = 0;

  const int txw = tx_size_wide[max_tx_size];
  const int txh = tx_size_high[max_tx_size];
  // Below two samples per strip the measurement is meaningless.
  if (txw < TX_PART_STRIPS * 2 || txh < TX_PART_STRIPS * 2) return;

  const struct macroblock_plane *const p = &x->plane[0];
  const int diff_stride = block_size_wide[plane_bsize];
  const int16_t *const diff =
      &p->src_diff[(blk_row * diff_stride + blk_col) << MI_SIZE_LOG2];
  const int step_y = txh >= 16 ? 2 : 1;
  const int step_x = txw >= 16 ? 2 : 1;
  const int strip_h = txh >> TX_PART_STRIPS_LOG2;
  const int strip_w = txw >> TX_PART_STRIPS_LOG2;

  uint64_t row_energy[TX_PART_STRIPS] = { 0 };
  uint64_t col_energy[TX_PART_STRIPS] = { 0 };
  uint64_t total = 0;

  for (int i = 0; i < txh; i += step_y) {
    const int16_t *const row = diff + (ptrdiff_t)i * diff_stride;
    const int strip_i = i / strip_h;
    assert(strip_i < TX_PART_STRIPS);
    for (int j = 0; j < txw; j += step_x) {
      const uint64_t magnitude = (uint64_t)abs((int)row[j]);
      row_energy[strip_i] += magnitude;
      const int strip_j = j / strip_w;
      assert(strip_j < TX_PART_STRIPS);
      col_energy[strip_j] += magnitude;
      total += magnitude;
    }
  }
  if (total == 0) {
    // A residual that is identically zero is trivially stationary: no split can
    // describe it any better than the whole block does.
    *stationary_rows = 1;
    *stationary_cols = 1;
    return;
  }

  const uint64_t mean = total >> TX_PART_STRIPS_LOG2;
  uint64_t max_row = 0;
  uint64_t max_col = 0;
  for (int s = 0; s < TX_PART_STRIPS; ++s) {
    if (row_energy[s] > max_row) max_row = row_energy[s];
    if (col_energy[s] > max_col) max_col = col_energy[s];
  }

  // max <= mean * (1 + 1/margin), written without division.
  const uint64_t bound = mean * (margin + 1);
  *stationary_rows = (max_row * margin <= bound);
  *stationary_cols = (max_col * margin <= bound);
}

// True when `type` cuts the block along an axis the residual is stationary on,
// so that the split cannot describe the residual any better than
// TX_PARTITION_NONE already does.
static AVM_INLINE int tx_partition_cuts_stationary_axis(TX_PARTITION_TYPE type,
                                                        int stationary_rows,
                                                        int stationary_cols) {
  switch (type) {
    case TX_PARTITION_HORZ:
    case TX_PARTITION_HORZ4:
    case TX_PARTITION_HORZ5: return stationary_rows;
    case TX_PARTITION_VERT:
    case TX_PARTITION_VERT4:
    case TX_PARTITION_VERT5: return stationary_cols;
    case TX_PARTITION_SPLIT: return stationary_rows && stationary_cols;
    default: return 0;
  }
}

static void select_tx_partition_type(
    const AV2_COMP *cpi, MACROBLOCK *x, int blk_row, int blk_col, int block,
    BLOCK_SIZE plane_bsize, ENTROPY_CONTEXT *ta, ENTROPY_CONTEXT *tl,
    TXFM_CONTEXT *tx_above, TXFM_CONTEXT *tx_left, RD_STATS *rd_stats,
    int64_t ref_best_rd, int *is_cost_valid, FAST_TX_SEARCH_MODE ftxs_mode,
    int blk_idx) {
  av2_init_rd_stats(rd_stats);
  if (ref_best_rd < 0) {
    *is_cost_valid = 0;
    return;
  }
  MACROBLOCKD *const xd = &x->e_mbd;
  const struct macroblockd_plane *const pd = &xd->plane[0];
  const int max_blocks_high = max_block_high(xd, plane_bsize, 0);
  const int max_blocks_wide = max_block_wide(xd, plane_bsize, 0);
  if (blk_row >= max_blocks_high || blk_col >= max_blocks_wide) return;
  const int bw = block_size_wide[plane_bsize] >> tx_size_wide_log2[0];
  MB_MODE_INFO *const mbmi = xd->mi[0];
  struct macroblock_plane *const p = &x->plane[0];
  const TX_SIZE max_tx_size = max_txsize_rect_lookup[plane_bsize];
  const int mi_width = mi_size_wide[plane_bsize];
  const int mi_height = mi_size_high[plane_bsize];
  const int is_rect = is_rect_tx(max_tx_size);
  const int txw = tx_size_wide[max_tx_size];
  const int txh = tx_size_high[max_tx_size];
  const int max_txw_txh = AVMMAX(txw, txh);
  assert(max_tx_size < TX_SIZES_ALL);
  TX_SIZE sub_txs[MAX_TX_PARTITIONS] = { 0 };

  int64_t best_rd = INT64_MAX;

  const TxfmSearchParams *txfm_params = &x->txfm_search_params;
  const int txb_size_index =
      is_inter_block(mbmi, xd->tree_type)
          ? av2_get_txb_size_index(plane_bsize, blk_row, blk_col)
          : 0;
  const bool tx_partition_preselected = winner_mode_tx_partition_preselected(
      txfm_params, mbmi, xd->tree_type, cpi);
  TX_PARTITION_TYPE best_tx_partition =
      tx_partition_preselected ? mbmi->tx_partition_type[txb_size_index]
                               : TX_PARTITION_INVALID;
  uint8_t best_partition_entropy_ctxs[MAX_TX_PARTITIONS] = { 0 };
  TX_TYPE best_partition_tx_types[MAX_TX_PARTITIONS] = { 0 };
  uint8_t full_blk_skip[MAX_TX_PARTITIONS] = { 0 };

  // Axes along which this block's residual carries no structure a split could
  // exploit. Measured lazily -- see the call site below for why.
  int stationary_rows = 0;
  int stationary_cols = 0;
  int stationarity_valid = 0;

  int first_type, end_type;
  get_tx_partition_search_range(cpi, x, txfm_params, tx_partition_preselected,
                                &first_type, &end_type);

  const bool bypass_rt_tx_stat =
      cpi->oxcf.mode == REALTIME && cpi->oxcf.speed >= 7 &&
      !cpi->is_screen_content_type && !frame_is_intra_only(&cpi->common) &&
      x->source_sad_level >= kLowSad;
  ENTROPY_CONTEXT base_ta[MAX_MIB_SIZE];
  ENTROPY_CONTEXT base_tl[MAX_MIB_SIZE];
  av2_get_entropy_contexts(plane_bsize, pd, base_ta, base_tl);

  for (int type_idx = first_type; type_idx < end_type; ++type_idx) {
    const TX_PARTITION_TYPE type = (TX_PARTITION_TYPE)type_idx;

    // Skip any illegal partitions for this block size
    if (!use_tx_partition(type, plane_bsize, max_tx_size)) continue;

    if (cpi->sf.tx_sf.prune_tx_part_stationarity && !bypass_rt_tx_stat &&
        type != TX_PARTITION_NONE) {
      if (!stationarity_valid) {
        const int margin = (cpi->oxcf.mode == GOOD && cpi->oxcf.speed >= 6)
                               ? 1
                               : TX_PART_STATIONARITY_MARGIN;
        measure_residual_stationarity(x, plane_bsize, blk_row, blk_col,
                                      max_tx_size, margin, &stationary_rows,
                                      &stationary_cols);
        stationarity_valid = 1;
      }
      if (tx_partition_cuts_stationary_axis(type, stationary_rows,
                                            stationary_cols)) {
        continue;
      }
    }

    if (prune_tx_partition_type(type, best_tx_partition, is_rect,
                                cpi->sf.tx_sf.restrict_tx_partition_type_search,
                                true)) {
      continue;
    }

    RD_STATS partition_rd_stats;
    av2_init_rd_stats(&partition_rd_stats);
    int64_t tmp_rd = 0;
    bool all_zero_blk = true;

    // Initialize entropy contexts for this search iteration
    ENTROPY_CONTEXT cur_ta[MAX_MIB_SIZE];
    ENTROPY_CONTEXT cur_tl[MAX_MIB_SIZE];
    memcpy(cur_ta, base_ta, sizeof(ENTROPY_CONTEXT) * mi_width);
    memcpy(cur_tl, base_tl, sizeof(ENTROPY_CONTEXT) * mi_height);

    // Add rate cost of signalling this partition type
    if (max_tx_size > TX_4X4) {
      partition_rd_stats.rate += inter_tx_partition_cost(
          x, type, mbmi->sb_type[xd->tree_type == CHROMA_PART], max_tx_size);
    }

    // Get transform sizes created by this partition type
    TXB_POS_INFO txb_pos;
    get_tx_partition_sizes(type, max_tx_size, &txb_pos, sub_txs,
                           xd->error_info);
    uint8_t this_blk_skip[MAX_TX_PARTITIONS] = { 0 };
    uint8_t partition_entropy_ctxs[MAX_TX_PARTITIONS] = { 0 };
    TX_TYPE partition_tx_types[MAX_TX_PARTITIONS] = { 0 };
    int cur_block = block;

    // Compute cost of each tx size in this partition
    for (int txb_idx = 0; txb_idx < txb_pos.n_partitions; ++txb_idx) {
      // Terminate early if the rd cost is higher than the reference rd
      if (tmp_rd > ref_best_rd) {
        tmp_rd = INT64_MAX;
        continue;
      }

      RD_STATS this_rd_stats;
      av2_init_rd_stats(&this_rd_stats);
      const TX_SIZE sub_tx = sub_txs[txb_idx];
      int bsw = tx_size_wide_unit[sub_tx];
      int bsh = tx_size_high_unit[sub_tx];
      const int sub_step = bsw * bsh;
      const int offsetr = blk_row + txb_pos.row_offset[txb_idx];
      const int offsetc = blk_col + txb_pos.col_offset[txb_idx];
      if (offsetr >= max_blocks_high || offsetc >= max_blocks_wide) continue;
      // Try tx size and compute rd cost
      TxCandidateInfo no_split = { INT64_MAX, 0, { PRIMARY_TX_TYPES } };
      try_tx_block_no_split(cpi, x, offsetr, offsetc, cur_block, sub_tx, 0,
                            plane_bsize, cur_ta, cur_tl, -1, &this_rd_stats,
                            ref_best_rd - tmp_rd, ftxs_mode, &no_split,
                            &cpi->common);
      partition_entropy_ctxs[txb_idx] = no_split.txb_entropy_ctx;
      partition_tx_types[txb_idx] = no_split.tx_type;
      this_blk_skip[txb_idx] = this_rd_stats.skip_txfm;
      if (this_rd_stats.skip_txfm == 0) all_zero_blk = false;

      av2_merge_rd_stats(&partition_rd_stats, &this_rd_stats);
      tmp_rd =
          RDCOST(x->rdmult, partition_rd_stats.rate, partition_rd_stats.dist);

      // Terminate early if the rd cost is higher than the best so far
      if (tmp_rd > best_rd) {
        tmp_rd = INT64_MAX;
        continue;
      }

      p->txb_entropy_ctx[cur_block] = no_split.txb_entropy_ctx;
      av2_set_txb_context(x, 0, cur_block, sub_tx, cur_ta + offsetc,
                          cur_tl + offsetr);
      cur_block += sub_step;
    }

    const int inter_top_cnt = get_active_inter_top_tx_part_cnt(
        mbmi, type, cpi->sf.tx_sf.prune_inter_tx_part_rd_eval);
    if (inter_top_cnt > 0) {
      assert(blk_idx < MAX_TX_BLOCKS_IN_MAX_SB);
      push_top_tx_part_none_rd(x->top_tx_part_rd[blk_idx], inter_top_cnt,
                               tmp_rd);
    }

    if (all_zero_blk == true && type != TX_PARTITION_NONE) continue;

    // Update the best partition so far
    if (tmp_rd <= best_rd) {
      best_rd = tmp_rd;
      best_tx_partition = type;
      memcpy(best_partition_entropy_ctxs, partition_entropy_ctxs,
             sizeof(*partition_entropy_ctxs) * MAX_TX_PARTITIONS);
      memcpy(best_partition_tx_types, partition_tx_types,
             sizeof(*partition_tx_types) * MAX_TX_PARTITIONS);
      memcpy(rd_stats, &partition_rd_stats, sizeof(*rd_stats));
      memcpy(full_blk_skip, this_blk_skip,
             sizeof(*this_blk_skip) * MAX_TX_PARTITIONS);
    }

    // Early termination based on rd of NONE mode
    if (type == TX_PARTITION_NONE && tmp_rd != INT64_MAX) {
      if (p->eobs[block] == 0) break;

      const int search_level =
          tx_partition_prune_level[max_txw_txh == 64]
                                  [cpi->sf.tx_sf
                                       .adaptive_tx_partition_type_search_idx];
      if (search_level && (tmp_rd - (tmp_rd >> search_level)) > ref_best_rd) {
        *is_cost_valid = 0;
        break;
      }
    }

    if (inter_top_cnt > 0 &&
        prune_by_top_tx_part_none_rd(x->top_tx_part_rd[blk_idx], inter_top_cnt,
                                     tmp_rd)) {
      break;
    }
  }

  if (best_rd == INT64_MAX) *is_cost_valid = 0;

  // Finalize tx size selection once best partition is found
  int index = av2_get_txb_size_index(plane_bsize, blk_row, blk_col);
  mbmi->tx_partition_type[index] = best_tx_partition;
  TXB_POS_INFO txb_pos;
  get_tx_partition_sizes(best_tx_partition, max_tx_size, &txb_pos, sub_txs,
                         xd->error_info);

  for (int txb_idx = 0; txb_idx < txb_pos.n_partitions; ++txb_idx) {
    const TX_SIZE sub_tx = sub_txs[txb_idx];
    int bsw = tx_size_wide_unit[sub_tx];
    int bsh = tx_size_high_unit[sub_tx];
    const int sub_step = bsw * bsh;
    const int offsetr = blk_row + txb_pos.row_offset[txb_idx];
    const int offsetc = blk_col + txb_pos.col_offset[txb_idx];
    ENTROPY_CONTEXT *pta = ta + offsetc;
    ENTROPY_CONTEXT *ptl = tl + offsetr;
    const TX_SIZE tx_size_selected = sub_tx;
    p->txb_entropy_ctx[block] = best_partition_entropy_ctxs[txb_idx];
    av2_set_txb_context(x, 0, block, tx_size_selected, pta, ptl);
    txfm_partition_update(tx_above + offsetc, tx_left + offsetr, sub_tx,
                          sub_tx);
    mbmi->tx_size = tx_size_selected;
    update_txk_array(xd, offsetr, offsetc, sub_tx,
                     best_partition_tx_types[txb_idx]);
    set_blk_skip(x->txfm_search_info.blk_skip[0], offsetr * bw + offsetc,
                 full_blk_skip[txb_idx]);
    block += sub_step;
  }
}

static AVM_INLINE void choose_largest_tx_size(const AV2_COMP *const cpi,
                                              MACROBLOCK *x, RD_STATS *rd_stats,
                                              int64_t ref_best_rd,
                                              BLOCK_SIZE bs) {
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const TxfmSearchParams *txfm_params = &x->txfm_search_params;
  mbmi->tx_size = tx_size_from_tx_mode(bs, txfm_params->tx_mode_search_type);

  memset(mbmi->tx_partition_type, TX_PARTITION_NONE,
         sizeof(mbmi->tx_partition_type));

  const int skip_ctx = av2_get_skip_txfm_context(xd);
  const int no_skip_txfm_rate = x->mode_costs.skip_txfm_cost[skip_ctx][0];
  const int skip_txfm_rate = x->mode_costs.skip_txfm_cost[skip_ctx][1];
  // Skip RDcost is used only for Inter blocks
  const int64_t skip_txfm_rd = is_inter_block(mbmi, xd->tree_type)
                                   ? RDCOST(x->rdmult, skip_txfm_rate, 0)
                                   : INT64_MAX;
  const int64_t no_skip_txfm_rd = is_inter_block(mbmi, xd->tree_type)
                                      ? RDCOST(x->rdmult, no_skip_txfm_rate, 0)
                                      : 0;
  // Trellis is decided centrally inside search_tx_type() (reached transitively
  // via av2_txfm_rd_in_plane -> block_rd_txfm), which OR-s in the dry-pass
  // skip regardless of what the caller passes here.
  const int skip_trellis = 0;
  av2_txfm_rd_in_plane(x, cpi, rd_stats, ref_best_rd,
                       AVMMIN(no_skip_txfm_rd, skip_txfm_rd), AVM_PLANE_Y, bs,
                       FTXS_NONE, skip_trellis);
}

static AVM_INLINE void choose_lossless_tx_size(const AV2_COMP *const cpi,
                                               MACROBLOCK *x,
                                               RD_STATS *rd_stats,
                                               int64_t ref_best_rd,
                                               BLOCK_SIZE bs) {
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const int skip_trellis = 0;
  const bool is_fsc = mbmi->fsc_mode[xd->tree_type == CHROMA_PART];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  int rate_tx_large = INT_MAX;
  int rate_tx_4x4 = INT_MAX;

  const bool allow_large_tx =
      bs > BLOCK_4X4 && (is_inter || (!is_inter && is_fsc));
  const TX_SIZE large_tx_size = lossless_max_txsize_lookup[bs];

  if (allow_large_tx) {
    mbmi->tx_size = large_tx_size;
    memset(mbmi->tx_partition_type, TX_PARTITION_NONE,
           sizeof(mbmi->tx_partition_type));
    // TODO(any) : Pass this_rd based on skip/non-skip cost
    av2_txfm_rd_in_plane(x, cpi, rd_stats, ref_best_rd, 0, 0, bs, FTXS_NONE,
                         skip_trellis);
    rate_tx_large = rd_stats->rate;
  }

  mbmi->tx_size = TX_4X4;
  memset(mbmi->tx_partition_type, TX_PARTITION_NONE,
         sizeof(mbmi->tx_partition_type));
  // TODO(any) : Pass this_rd based on skip/non-skip cost
  av2_txfm_rd_in_plane(x, cpi, rd_stats, ref_best_rd, 0, 0, bs, FTXS_NONE,
                       skip_trellis);
  rate_tx_4x4 = rd_stats->rate;

  const int bsize_group = size_group_lookup[bs];
  const int *const tx_size_costs =
      x->mode_costs.lossless_tx_size_cost[bsize_group][is_inter];

  if (allow_large_tx) {
    const bool both_rates_valid =
        (rate_tx_4x4 != INT_MAX) && (rate_tx_large != INT_MAX);
    if (both_rates_valid) {
      // Add signaling costs for comparison if both modes are valid
      rate_tx_4x4 += tx_size_costs[0];
      rate_tx_large += tx_size_costs[1];
    }
    if (rate_tx_large == INT_MAX ||
        (both_rates_valid && (rate_tx_4x4 < rate_tx_large))) {
      // TX_4X4 has lower rate or is the only valid option
      if (rd_stats->rate != INT_MAX) rd_stats->rate += tx_size_costs[0];
    } else {
      // Larger TX size has lower rate
      mbmi->tx_size = large_tx_size;
      memset(mbmi->tx_partition_type, TX_PARTITION_NONE,
             sizeof(mbmi->tx_partition_type));
      // TODO(any) : Pass this_rd based on skip/non-skip cost
      av2_txfm_rd_in_plane(x, cpi, rd_stats, ref_best_rd, 0, 0, bs, FTXS_NONE,
                           skip_trellis);
      rd_stats->rate += tx_size_costs[1];
    }
  }

  // If the final decision is a skip, we do not signal the tx_size,
  // and the implicit tx_size is TX_4X4.
  if (rd_stats->skip_txfm) {
    if (rd_stats->rate != INT_MAX)
      rd_stats->rate -= tx_size_costs[mbmi->tx_size != TX_4X4];
    mbmi->tx_size = TX_4X4;
  }
}

// Search for the best uniform transform size and type for current coding block.
static void choose_tx_size_type_from_rd(const AV2_COMP *const cpi,
                                        MACROBLOCK *x, RD_STATS *rd_stats,
                                        int64_t ref_best_rd, BLOCK_SIZE bs) {
  av2_invalid_rd_stats(rd_stats);

  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const TxfmSearchParams *txfm_params = &x->txfm_search_params;
  TxfmSearchInfo *txfm_info = &x->txfm_search_info;
  const int num_blks = bsize_to_num_blk(bs);
  const TX_SIZE max_tx_size = max_txsize_rect_lookup[bs];
  const int tx_select = txfm_params->tx_mode_search_type == TX_MODE_SELECT;
  TX_SIZE chosen_tx_size = TX_4X4;
  if (!tx_select)
    chosen_tx_size = tx_size_from_tx_mode(bs, txfm_params->tx_mode_search_type);

  TX_TYPE best_txk_type_map[MAX_MIB_SIZE * MAX_MIB_SIZE];
  uint8_t best_blk_skip[MAX_MIB_SIZE * MAX_MIB_SIZE];
  TX_SIZE best_tx_size = max_tx_size;
  int is_wide_angle_mapped[MAX_TX_PARTITIONS] = { 0 };
  int mapped_wide_angle[MAX_TX_PARTITIONS] = { 0 };
  assert(!is_inter_block(mbmi, xd->tree_type));
  const bool tx_partition_preselected = winner_mode_tx_partition_preselected(
      txfm_params, mbmi, xd->tree_type, cpi);
  TX_PARTITION_TYPE best_tx_partition_type =
      tx_partition_preselected ? mbmi->tx_partition_type[0] : TX_PARTITION_NONE;
  int64_t best_rd = INT64_MAX;
  x->rd_model = FULL_TXFM_RD;
  int64_t cur_rd = INT64_MAX;
  const bool is_rect = is_rect_tx(max_tx_size);
  int first_type, end_type;
  get_tx_partition_search_range(cpi, x, txfm_params, tx_partition_preselected,
                                &first_type, &end_type);
  for (int type_idx = first_type; type_idx < end_type; ++type_idx) {
    const TX_PARTITION_TYPE type = (TX_PARTITION_TYPE)type_idx;

    // Skip any illegal partitions for this block size
    if (!use_tx_partition(type, bs, max_tx_size)) continue;

    mbmi->tx_partition_type[0] = type;
    get_tx_partition_sizes(type, max_tx_size, &mbmi->txb_pos, mbmi->sub_txs,
                           xd->error_info);
    TX_SIZE cur_tx_size = mbmi->sub_txs[mbmi->txb_pos.n_partitions - 1];
    if (!tx_select && cur_tx_size != chosen_tx_size) continue;
#if CONFIG_DIST_8X8
    if (x->using_dist_8x8) {
      if (tx_size_wide[cur_tx_size] < 8 || tx_size_high[cur_tx_size] < 8)
        continue;
    }
#endif

    if (prune_tx_partition_type(type, best_tx_partition_type, is_rect,
                                cpi->sf.tx_sf.restrict_tx_partition_type_search,
                                false)) {
      continue;
    }

    RD_STATS this_rd_stats;
    cur_rd = av2_uniform_txfm_yrd(cpi, x, &this_rd_stats, ref_best_rd, bs,
                                  cur_tx_size, FTXS_NONE, 0);

    if (cur_rd < best_rd) {
      av2_copy_array(best_blk_skip, txfm_info->blk_skip[AVM_PLANE_Y], num_blks);
      av2_copy_array(best_txk_type_map, xd->tx_type_map, num_blks);
      best_tx_size = cur_tx_size;
      for (int i = 0; i < MAX_TX_PARTITIONS; ++i) {
        is_wide_angle_mapped[i] = mbmi->is_wide_angle[0][i];
        mapped_wide_angle[i] = mbmi->mapped_intra_mode[0][i];
      }
      best_tx_partition_type = type;
      best_rd = cur_rd;
      *rd_stats = this_rd_stats;
    }
    if (cur_tx_size == TX_4X4) break;
    if (x->prune_tx_partition && type == TX_PARTITION_NONE) {
      push_top_tx_part_none_rd(x->top_tx_part_rd[0], TOP_TX_PART_COUNT, cur_rd);
      if (prune_by_top_tx_part_none_rd(x->top_tx_part_rd[0], TOP_TX_PART_COUNT,
                                       cur_rd)) {
        break;
      }
    }
  }

  // With intra splits deferred to winner mode, a winner that still picks
  // TX_PARTITION_NONE gains little over its rough-mode result: return invalid
  // stats so the caller keeps the rough-mode result.
  if (winner_mode_defers_intra_tx_splits(txfm_params, mbmi, xd->tree_type,
                                         cpi) &&
      best_tx_partition_type == TX_PARTITION_NONE) {
    av2_invalid_rd_stats(rd_stats);
    return;
  }

  if (rd_stats->rate != INT_MAX) {
    mbmi->tx_size = best_tx_size;

    for (int i = 0; i < MAX_TX_PARTITIONS; ++i) {
      mbmi->is_wide_angle[0][i] = is_wide_angle_mapped[i];
      mbmi->mapped_intra_mode[0][i] = mapped_wide_angle[i];
    }

    memset(mbmi->tx_partition_type, best_tx_partition_type,
           sizeof(mbmi->tx_partition_type));
    av2_copy_array(xd->tx_type_map, best_txk_type_map, num_blks);
    av2_copy_array(txfm_info->blk_skip[AVM_PLANE_Y], best_blk_skip, num_blks);
  }
}

// Search for the best transform type for the given transform block in the
// given plane/channel, and calculate the corresponding RD cost.
static AVM_INLINE void block_rd_txfm(int plane, int block, int blk_row,
                                     int blk_col, BLOCK_SIZE plane_bsize,
                                     TX_SIZE tx_size, void *arg) {
  struct rdcost_block_args *args = arg;
  MACROBLOCK *const x = args->x;
  MACROBLOCKD *const xd = &x->e_mbd;
  // The luma prediction intra_model_yrd() left in dst is valid only for the
  // first block of a TX_PARTITION_NONE search at the size it predicted.
  int reuse_intra_y_pred = 0;
  if (plane == AVM_PLANE_Y && x->intra_y_pred_ready) {
    const MB_MODE_INFO *const mbmi = xd->mi[0];
    reuse_intra_y_pred =
        blk_row == 0 && blk_col == 0 && tx_size == x->intra_y_pred_tx &&
        mbmi->tx_partition_type[0] == TX_PARTITION_NONE && mbmi->txb_idx == 0;
    x->intra_y_pred_ready = 0;
  }
  if (args->exit_early) {
    args->incomplete_exit = 1;
    return;
  }

  const int is_inter = is_inter_block(xd->mi[0], xd->tree_type);
  const AV2_COMP *cpi = args->cpi;
  ENTROPY_CONTEXT *a = args->t_above + blk_col;
  ENTROPY_CONTEXT *l = args->t_left + blk_row;
  const AV2_COMMON *cm = &cpi->common;
  RD_STATS this_rd_stats;
  av2_init_rd_stats(&this_rd_stats);

  if (!is_inter && !reuse_intra_y_pred) {
    av2_predict_intra_block_facade(cm, xd, plane, blk_col, blk_row, tx_size);
  }
  av2_subtract_txb(x, plane, plane_bsize, blk_col, blk_row, tx_size, cm->width,
                   cm->height, DCT_DCT);

  TXB_CTX txb_ctx;
  get_txb_ctx(plane_bsize, tx_size, plane, a, l, &txb_ctx,
              xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] &&
                  cm->seq_params.enable_fsc);
  int dummy = 0;
  search_tx_type(cpi, x, plane, block, blk_row, blk_col, plane_bsize, tx_size,
                 &dummy, &txb_ctx, args->ftxs_mode, args->skip_trellis,
                 args->best_rd - args->current_rd, &this_rd_stats);

  if (this_rd_stats.dist == INT64_MAX || this_rd_stats.rate == INT_MAX) {
    args->exit_early = 1;
    args->incomplete_exit = 1;
    return;
  }

  if (plane == AVM_PLANE_Y && xd->cfl.store_y && xd->tree_type == SHARED_PART) {
    assert(!is_inter || plane_bsize < BLOCK_8X8);
  }

#if CONFIG_RD_DEBUG
  update_txb_coeff_cost(&this_rd_stats, plane, tx_size, blk_row, blk_col,
                        this_rd_stats.rate);
#endif  // CONFIG_RD_DEBUG
  av2_set_txb_context(x, plane, block, tx_size, a, l);

  const int blk_idx =
      blk_row * (block_size_wide[plane_bsize] >> MI_SIZE_LOG2) + blk_col;

  TxfmSearchInfo *txfm_info = &x->txfm_search_info;
  if (plane == 0)
    set_blk_skip(txfm_info->blk_skip[plane], blk_idx,
                 x->plane[plane].eobs[block] == 0);
  else
    set_blk_skip(txfm_info->blk_skip[plane], blk_idx, 0);

  int64_t rd;
  if (is_inter) {
    const int64_t no_skip_txfm_rd =
        RDCOST(x->rdmult, this_rd_stats.rate, this_rd_stats.dist);
    const int64_t skip_txfm_rd =
        xd->lossless[xd->mi[0]->segment_id] && this_rd_stats.sse > 0
            ? INT64_MAX
            : RDCOST(x->rdmult, 0, this_rd_stats.sse);
    rd = AVMMIN(no_skip_txfm_rd, skip_txfm_rd);
    this_rd_stats.skip_txfm &= !x->plane[plane].eobs[block];
  } else {
    // Signal non-skip_txfm for Intra blocks
    rd = RDCOST(x->rdmult, this_rd_stats.rate, this_rd_stats.dist);
    this_rd_stats.skip_txfm = 0;
  }

  av2_merge_rd_stats(&args->rd_stats, &this_rd_stats);

  args->current_rd += rd;
  if (args->current_rd > args->best_rd) args->exit_early = 1;
}

int64_t av2_uniform_txfm_yrd(const AV2_COMP *const cpi, MACROBLOCK *x,
                             RD_STATS *rd_stats, int64_t ref_best_rd,
                             BLOCK_SIZE bs, TX_SIZE tx_size,
                             FAST_TX_SEARCH_MODE ftxs_mode, int skip_trellis) {
  assert(IMPLIES(is_rect_tx(tx_size), is_rect_tx_allowed_bsize(bs)));
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const TxfmSearchParams *txfm_params = &x->txfm_search_params;
  const ModeCosts *mode_costs = &x->mode_costs;
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int tx_select = txfm_params->tx_mode_search_type == TX_MODE_SELECT &&
                        block_signals_txsize(mbmi->sb_type[PLANE_TYPE_Y]);
  int tx_size_rate = 0;
  if (tx_select) {
    const TX_SIZE max_tx_size = max_txsize_rect_lookup[bs];
    tx_size_rate = is_inter
                       ? inter_tx_partition_cost(
                             x, 0, mbmi->sb_type[PLANE_TYPE_Y], max_tx_size)
                       : tx_size_cost(x, bs, tx_size);
  }
  const int skip_ctx = av2_get_skip_txfm_context(xd);
  const int no_skip_txfm_rate = mode_costs->skip_txfm_cost[skip_ctx][0];
  const int skip_txfm_rate = mode_costs->skip_txfm_cost[skip_ctx][1];
  const int64_t skip_txfm_rd =
      is_inter ? RDCOST(x->rdmult, skip_txfm_rate, 0) : INT64_MAX;
  const int64_t no_this_rd =
      is_inter ? RDCOST(x->rdmult, no_skip_txfm_rate + tx_size_rate, 0) : 0;
  if (xd->lossless[mbmi->segment_id]) {
    get_tx_partition_sizes(mbmi->tx_partition_type[0], TX_4X4, &mbmi->txb_pos,
                           mbmi->sub_txs, xd->error_info);
  } else {
    get_tx_partition_sizes(mbmi->tx_partition_type[0],
                           max_txsize_rect_lookup[bs], &mbmi->txb_pos,
                           mbmi->sub_txs, xd->error_info);
  }

  mbmi->tx_size = mbmi->sub_txs[mbmi->txb_pos.n_partitions - 1];
  av2_txfm_rd_in_plane(x, cpi, rd_stats, ref_best_rd,
                       AVMMIN(no_this_rd, skip_txfm_rd), AVM_PLANE_Y, bs,
                       ftxs_mode, skip_trellis);

  if (rd_stats->rate == INT_MAX) return INT64_MAX;

  int64_t rd;
  // rdstats->rate should include all the rate except skip/non-skip cost as the
  // same is accounted in the caller functions after rd evaluation of all
  // planes. However the decisions should be done after considering the
  // skip/non-skip header cost
  if (rd_stats->skip_txfm && is_inter) {
    rd = RDCOST(x->rdmult, skip_txfm_rate, rd_stats->sse);
  } else {
    // Intra blocks are always signalled as non-skip
    rd = RDCOST(x->rdmult, rd_stats->rate + no_skip_txfm_rate + tx_size_rate,
                rd_stats->dist);
    rd_stats->rate += tx_size_rate;
  }
  // Check if forcing the block to skip transform leads to smaller RD cost.
  if (is_inter && !rd_stats->skip_txfm && !xd->lossless[mbmi->segment_id]) {
    int64_t temp_skip_txfm_rd =
        xd->lossless[xd->mi[0]->segment_id] && rd_stats->sse > 0
            ? INT64_MAX
            : RDCOST(x->rdmult, skip_txfm_rate, rd_stats->sse);
    if (temp_skip_txfm_rd <= rd) {
      rd = temp_skip_txfm_rd;
      rd_stats->rate = 0;
      rd_stats->dist = rd_stats->sse;
      rd_stats->skip_txfm = 1;
    }
  }

  return rd;
}

// Search for the best cross chroma component transform (cctx) type for the
// given transform block and obtain the corresponding RD cost.
static AVM_INLINE void block_rd_txfm_joint_uv(int dummy_plane, int block,
                                              int blk_row, int blk_col,
                                              BLOCK_SIZE plane_bsize,
                                              TX_SIZE tx_size, void *arg) {
  (void)dummy_plane;
  struct rdcost_block_args *args = arg;
  MACROBLOCK *const x = args->x;
  MACROBLOCKD *const xd = &x->e_mbd;
  const int is_inter = is_inter_block(xd->mi[0], xd->tree_type);

  const AV2_COMP *cpi = args->cpi;
  const AV2_COMMON *cm = &cpi->common;
  RD_STATS rd_stats_joint_uv;
  av2_init_rd_stats(&rd_stats_joint_uv);
  update_cctx_array(xd, blk_row, blk_col, 0, 0, TX_4X4, CCTX_NONE);

  // Obtain RD cost for CCTX_NONE
  RD_STATS rd_stats_uv[2];
  av2_init_rd_stats(&rd_stats_uv[0]);
  av2_init_rd_stats(&rd_stats_uv[1]);
  TXB_CTX txb_ctx_uv[2];
  int uv_coeffs_available[2] = { 0, 0 };
  for (int plane = AVM_PLANE_U; plane <= AVM_PLANE_V; ++plane) {
    RD_STATS *this_rd_stats = &rd_stats_uv[plane - AVM_PLANE_U];
    TXB_CTX *txb_ctx = &txb_ctx_uv[plane - AVM_PLANE_U];

    if (args->exit_early) args->incomplete_exit = 1;

    if (!is_inter) {
      av2_predict_intra_block_facade(cm, xd, plane, blk_col, blk_row, tx_size);
    }
    av2_subtract_txb(x, plane, plane_bsize, blk_col, blk_row, tx_size,
                     cm->width, cm->height, DCT_DCT);

    const struct macroblockd_plane *const pd = &xd->plane[plane];
    av2_get_entropy_contexts(plane_bsize, pd, args->t_above, args->t_left);

    ENTROPY_CONTEXT *a = args->t_above + blk_col;
    ENTROPY_CONTEXT *l = args->t_left + blk_row;

    get_txb_ctx(plane_bsize, tx_size, plane, a, l, txb_ctx,
                xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] &&
                    cm->seq_params.enable_fsc);

    // Obtain stats for CCTX_NONE
    search_tx_type(cpi, x, plane, block, blk_row, blk_col, plane_bsize, tx_size,
                   &uv_coeffs_available[plane - AVM_PLANE_U], txb_ctx,
                   args->ftxs_mode, args->skip_trellis,
                   args->best_rd - args->current_rd, this_rd_stats);
    if (this_rd_stats->dist == INT64_MAX || this_rd_stats->rate == INT_MAX) {
      args->exit_early = 1;
      args->incomplete_exit = 1;
    }

#if CONFIG_RD_DEBUG
    update_txb_coeff_cost(this_rd_stats, plane, tx_size, blk_row, blk_col,
                          this_rd_stats->rate);
#endif  // CONFIG_RD_DEBUG
    av2_set_txb_context(x, plane, block, tx_size, a, l);

    const int blk_idx =
        blk_row * (block_size_wide[plane_bsize] >> MI_SIZE_LOG2) + blk_col;
    TxfmSearchInfo *txfm_info = &x->txfm_search_info;
    set_blk_skip(txfm_info->blk_skip[plane], blk_idx, 0);

    int64_t rd;
    if (is_inter) {
      const int64_t no_skip_txfm_rd =
          RDCOST(x->rdmult, this_rd_stats->rate, this_rd_stats->dist);
      const int64_t skip_txfm_rd =
          xd->lossless[xd->mi[0]->segment_id] && this_rd_stats->sse > 0
              ? INT64_MAX
              : RDCOST(x->rdmult, 0, this_rd_stats->sse);
      rd = AVMMIN(no_skip_txfm_rd, skip_txfm_rd);
      this_rd_stats->skip_txfm &= !x->plane[plane].eobs[block];
    } else {
      // Signal non-skip_txfm for Intra blocks
      rd = RDCOST(x->rdmult, this_rd_stats->rate, this_rd_stats->dist);
      this_rd_stats->skip_txfm = 0;
    }

    args->current_rd += rd;
    av2_merge_rd_stats(&rd_stats_joint_uv, this_rd_stats);
  }

  if (!rd_stats_uv[0].skip_txfm || !rd_stats_uv[1].skip_txfm) {
    const bool skip_cctx_for_dry_pass = x->two_pass.apply_dry_pass_shortcuts &&
                                        cpi->sf.tx_sf.disable_cctx_dry_pass;
    if (!skip_cctx_for_dry_pass) {
      if (x->skip_cctx_search) {
        // Keep CCTX_NONE (set above) and only reconstruct the block, which
        // search_cctx_type() would otherwise do for the next transform blocks'
        // intra prediction.
        recon_intra_uv_cctx_none(cpi, x, block, blk_row, blk_col, plane_bsize,
                                 tx_size, &txb_ctx_uv[1], args->skip_trellis);
      } else {
        search_cctx_type(cpi, x, block, blk_row, blk_col, plane_bsize, tx_size,
                         uv_coeffs_available[0] && uv_coeffs_available[1],
                         txb_ctx_uv, args->skip_trellis, &rd_stats_joint_uv);
      }
    }
  }
  av2_merge_rd_stats(&args->rd_stats, &rd_stats_joint_uv);
}

// Jointly obtain the RD for U and V planes for the search of cctx type.
void av2_txfm_rd_joint_uv(MACROBLOCK *x, const AV2_COMP *cpi,
                          RD_STATS *rd_stats, int64_t ref_best_rd,
                          int64_t current_rd, BLOCK_SIZE plane_bsize,
                          FAST_TX_SEARCH_MODE ftxs_mode, int skip_trellis) {
  MACROBLOCKD *const xd = &x->e_mbd;
  struct rdcost_block_args args;
  args.x = x;
  args.cpi = cpi;
  args.best_rd = ref_best_rd;
  args.current_rd = current_rd;
  args.exit_early = 0;
  args.incomplete_exit = 0;
  args.ftxs_mode = ftxs_mode;
  args.skip_trellis = skip_trellis;
  av2_init_rd_stats(&args.rd_stats);

  // Note: this only works when subsampling_x and subsampling_y are the same
  // for U and V
  av2_foreach_transformed_block_in_plane(xd, plane_bsize, AVM_PLANE_U,
                                         block_rd_txfm_joint_uv, &args);

  MB_MODE_INFO *const mbmi = xd->mi[0];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int invalid_rd = is_inter ? args.incomplete_exit : args.exit_early;

  if (invalid_rd) {
    av2_invalid_rd_stats(rd_stats);
  } else {
    *rd_stats = args.rd_stats;
  }
}

// Search for the best transform size and type for current inter-predicted
// luma block with recursive transform block partitioning. The obtained
// transform selection will be saved in xd->mi[0], the corresponding RD stats
// will be saved in rd_stats. The returned value is the corresponding RD cost.
static int64_t select_tx_size_and_type(const AV2_COMP *cpi, MACROBLOCK *x,
                                       RD_STATS *rd_stats, BLOCK_SIZE bsize,
                                       int64_t ref_best_rd) {
  MACROBLOCKD *const xd = &x->e_mbd;
  const TxfmSearchParams *txfm_params = &x->txfm_search_params;
  assert(is_inter_block(xd->mi[0], xd->tree_type));
  assert(bsize < BLOCK_SIZES_ALL);
  const int fast_tx_search = txfm_params->tx_size_search_method > USE_FULL_RD;
  int64_t rd_thresh = ref_best_rd;
  if (fast_tx_search && rd_thresh < INT64_MAX) {
    if (INT64_MAX - rd_thresh > (rd_thresh >> 3)) rd_thresh += (rd_thresh >> 3);
  }
  assert(rd_thresh > 0);
  const FAST_TX_SEARCH_MODE ftxs_mode =
      fast_tx_search ? FTXS_DCT_AND_1D_DCT_ONLY : FTXS_NONE;
  const struct macroblockd_plane *const pd = &xd->plane[0];
  assert(bsize < BLOCK_SIZES_ALL);
  ENTROPY_CONTEXT ctxa[MAX_MIB_SIZE];
  ENTROPY_CONTEXT ctxl[MAX_MIB_SIZE];
  TXFM_CONTEXT tx_above[MAX_MIB_SIZE];
  TXFM_CONTEXT tx_left[MAX_MIB_SIZE];
  av2_get_entropy_contexts(bsize, pd, ctxa, ctxl);
  const TX_SIZE max_tx_size = max_txsize_rect_lookup[bsize];
  const int bh = tx_size_high_unit[max_tx_size];
  const int bw = tx_size_wide_unit[max_tx_size];
  const int step = bw * bh;
  const int skip_ctx = av2_get_skip_txfm_context(xd);
  const int no_skip_txfm_cost = x->mode_costs.skip_txfm_cost[skip_ctx][0];
  const int skip_txfm_cost = x->mode_costs.skip_txfm_cost[skip_ctx][1];
  int64_t skip_txfm_rd = RDCOST(x->rdmult, skip_txfm_cost, 0);
  int64_t no_skip_txfm_rd = RDCOST(x->rdmult, no_skip_txfm_cost, 0);
  int block = 0;

  av2_init_rd_stats(rd_stats);
  int blk_idx = 0;
  for (int idy = 0; idy < max_block_high(xd, bsize, 0); idy += bh) {
    for (int idx = 0; idx < max_block_wide(xd, bsize, 0); idx += bw) {
      const int64_t best_rd_sofar =
          (rd_thresh == INT64_MAX)
              ? INT64_MAX
              : (rd_thresh - (AVMMIN(skip_txfm_rd, no_skip_txfm_rd)));
      int is_cost_valid = 1;
      RD_STATS pn_rd_stats;
      const BLOCK_SIZE plane_bsize =
          get_plane_block_size(bsize, pd->subsampling_x, pd->subsampling_y);
      select_tx_partition_type(cpi, x, idy, idx, block, plane_bsize, ctxa, ctxl,
                               tx_above, tx_left, &pn_rd_stats, best_rd_sofar,
                               &is_cost_valid, ftxs_mode, blk_idx);
      blk_idx++;
      if (!is_cost_valid || pn_rd_stats.rate == INT_MAX) {
        av2_invalid_rd_stats(rd_stats);
        return INT64_MAX;
      }
      av2_merge_rd_stats(rd_stats, &pn_rd_stats);
      skip_txfm_rd = xd->lossless[xd->mi[0]->segment_id] && rd_stats->sse > 0
                         ? INT64_MAX
                         : RDCOST(x->rdmult, skip_txfm_cost, rd_stats->sse);
      no_skip_txfm_rd =
          RDCOST(x->rdmult, rd_stats->rate + no_skip_txfm_cost, rd_stats->dist);
      block += step;
    }
  }

  if (rd_stats->rate == INT_MAX) return INT64_MAX;

  rd_stats->skip_txfm = (skip_txfm_rd <= no_skip_txfm_rd);

  int64_t final_rd;
  if (rd_stats->skip_txfm) {
    final_rd = RDCOST(x->rdmult, skip_txfm_cost, rd_stats->sse);
  } else {
    final_rd =
        RDCOST(x->rdmult, rd_stats->rate + no_skip_txfm_cost, rd_stats->dist);
    if (!xd->lossless[xd->mi[0]->segment_id]) {
      final_rd =
          AVMMIN(final_rd, RDCOST(x->rdmult, skip_txfm_cost, rd_stats->sse));
    }
  }

  return final_rd;
}

// Return 1 to terminate transform search early. The decision is made based on
// the comparison with the reference RD cost and the model-estimated RD cost.
static AVM_INLINE int model_based_tx_search_prune(const AV2_COMP *cpi,
                                                  MACROBLOCK *x,
                                                  BLOCK_SIZE bsize,
                                                  int64_t ref_best_rd) {
  const int level = cpi->sf.tx_sf.model_based_prune_tx_search_level;
  assert(level >= 0 && level <= 2);
  int model_rate;
  int64_t model_dist;
  int model_skip;
  MACROBLOCKD *const xd = &x->e_mbd;
  model_rd_sb_fn[MODELRD_TYPE_TX_SEARCH_PRUNE](
      cpi, bsize, x, xd, 0, 0, &model_rate, &model_dist, &model_skip, NULL,
      NULL, NULL, NULL);
  if (model_skip) return 0;
  const int64_t model_rd = RDCOST(x->rdmult, model_rate, model_dist);
  // TODO(debargha, urvang): Improve the model and make the check below
  // tighter.
  static const int prune_factor_by8[] = { 3, 5 };
  const int factor = prune_factor_by8[level - 1];
  return ((model_rd * factor) >> 3) > ref_best_rd;
}

void av2_pick_recursive_tx_size_type_yrd(const AV2_COMP *cpi, MACROBLOCK *x,
                                         RD_STATS *rd_stats, BLOCK_SIZE bsize,
                                         uint8_t enable_modelrd_tx_prune,

                                         int64_t ref_best_rd) {
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const TxfmSearchParams *txfm_params = &x->txfm_search_params;
  assert(is_inter_block(xd->mi[0], xd->tree_type));

  av2_invalid_rd_stats(rd_stats);

  // If modeled RD cost is a lot worse than the best so far, terminate early.
  if (cpi->sf.tx_sf.model_based_prune_tx_search_level &&
      enable_modelrd_tx_prune && ref_best_rd != INT64_MAX) {
    if (model_based_tx_search_prune(cpi, x, bsize, ref_best_rd)) return;
  }

  // Hashing based speed feature. If the hash of the prediction residue block is
  // found in the hash table, use previous search results and terminate early.
  uint32_t hash = 0;
  MB_RD_RECORD *mb_rd_record = NULL;
  const int mi_row = x->e_mbd.mi_row;
  const int mi_col = x->e_mbd.mi_col;
  const int within_border =
      mi_row >= xd->tile.mi_row_start &&
      (mi_row + mi_size_high[bsize] < xd->tile.mi_row_end) &&
      mi_col >= xd->tile.mi_col_start &&
      (mi_col + mi_size_wide[bsize] < xd->tile.mi_col_end);
  const int is_mb_rd_hash_enabled =
      (within_border && cpi->sf.rd_sf.use_mb_rd_hash);
  const int n4 = bsize_to_num_blk(bsize);
  if (is_mb_rd_hash_enabled) {
    hash = get_block_residue_hash(x, bsize);
    mb_rd_record = x->txfm_search_info.mb_rd_record;
    const int match_index = find_mb_rd_info(mb_rd_record, ref_best_rd, hash);
    if (match_index != -1) {
      MB_RD_INFO *tx_rd_info = &mb_rd_record->tx_rd_info[match_index];
      fetch_tx_rd_info(n4, tx_rd_info, rd_stats, x);
      return;
    }
  }

  // If we predict that skip is the optimal RD decision - set the respective
  // context and terminate early.
  int64_t dist;
  if (txfm_params->skip_txfm_level && !xd->lossless[mbmi->segment_id] &&
      predict_skip_txfm(&cpi->common, x, bsize, &dist,
                        cpi->common.features.reduced_tx_set_used)) {
    set_skip_txfm(x, rd_stats, bsize, dist, &cpi->common);
    // Save the RD search results into tx_rd_record.
    if (is_mb_rd_hash_enabled)
      save_tx_rd_info(n4, hash, x, rd_stats, mb_rd_record);
    return;
  }
#if CONFIG_SPEED_STATS
  ++x->txfm_search_info.tx_search_count;
#endif  // CONFIG_SPEED_STATS

  const int64_t rd =
      select_tx_size_and_type(cpi, x, rd_stats, bsize, ref_best_rd);

  if (rd == INT64_MAX) {
    // We should always find at least one candidate unless ref_best_rd is less
    // than INT64_MAX (in which case, all the calls to select_tx_size_fix_type
    // might have failed to find something better)
    assert(IMPLIES(txfm_params->eval_mode_type != WINNER_MODE_EVAL,
                   ref_best_rd != INT64_MAX));

    // In winner ref_best_rd is INT64_MAX to avoid any early termination by cost
    av2_invalid_rd_stats(rd_stats);
    return;
  }

  // Save the RD search results into tx_rd_record.
  if (is_mb_rd_hash_enabled) {
    assert(mb_rd_record != NULL);
    save_tx_rd_info(n4, hash, x, rd_stats, mb_rd_record);
  }
}

void av2_pick_uniform_tx_size_type_yrd(const AV2_COMP *const cpi, MACROBLOCK *x,
                                       RD_STATS *rd_stats, BLOCK_SIZE bs,
                                       int64_t ref_best_rd) {
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const TxfmSearchParams *tx_params = &x->txfm_search_params;
  assert(bs == mbmi->sb_type[PLANE_TYPE_Y]);
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int mi_row = xd->mi_row;
  const int mi_col = xd->mi_col;

  av2_init_rd_stats(rd_stats);

  // Hashing based speed feature for inter blocks. If the hash of the residue
  // block is found in the table, use previously saved search results and
  // terminate early.
  uint32_t hash = 0;
  MB_RD_RECORD *mb_rd_record = NULL;
  const int num_blks = bsize_to_num_blk(bs);
  if (is_inter && cpi->sf.rd_sf.use_mb_rd_hash &&
      !xd->lossless[mbmi->segment_id]) {
    const int within_border =
        mi_row >= xd->tile.mi_row_start &&
        (mi_row + mi_size_high[bs] < xd->tile.mi_row_end) &&
        mi_col >= xd->tile.mi_col_start &&
        (mi_col + mi_size_wide[bs] < xd->tile.mi_col_end);
    if (within_border) {
      hash = get_block_residue_hash(x, bs);
      mb_rd_record = x->txfm_search_info.mb_rd_record;
      const int match_index = find_mb_rd_info(mb_rd_record, ref_best_rd, hash);
      if (match_index != -1) {
        MB_RD_INFO *tx_rd_info = &mb_rd_record->tx_rd_info[match_index];
        fetch_tx_rd_info(num_blks, tx_rd_info, rd_stats, x);
        return;
      }
    }
  }

  // If we predict that skip is the optimal RD decision - set the respective
  // context and terminate early.
  int64_t dist;
  if (tx_params->skip_txfm_level && is_inter &&
      !xd->lossless[mbmi->segment_id] &&
      predict_skip_txfm(&cpi->common, x, bs, &dist,
                        cpi->common.features.reduced_tx_set_used)) {
    // Populate rdstats as per skip decision
    set_skip_txfm(x, rd_stats, bs, dist, &cpi->common);
    // Save the RD search results into tx_rd_record.
    if (mb_rd_record) {
      save_tx_rd_info(num_blks, hash, x, rd_stats, mb_rd_record);
    }
    return;
  }

  const int num_4x4_blk_chroma =
      (xd->plane[1].height * xd->plane[1].width) >> (2 * MI_SIZE_LOG2);
  memset(xd->cctx_type_map, CCTX_NONE,
         sizeof(xd->cctx_type_map[0]) * num_4x4_blk_chroma);

  if (xd->lossless[mbmi->segment_id]) {
    choose_lossless_tx_size(cpi, x, rd_stats, ref_best_rd, bs);
  } else if (tx_params->tx_size_search_method == USE_LARGESTALL) {
    choose_largest_tx_size(cpi, x, rd_stats, ref_best_rd, bs);
  } else {
    choose_tx_size_type_from_rd(cpi, x, rd_stats, ref_best_rd, bs);
  }

  // Save the RD search results into tx_rd_record for possible reuse in future.
  if (mb_rd_record) {
    save_tx_rd_info(num_blks, hash, x, rd_stats, mb_rd_record);
  }
}

int av2_txfm_uvrd(const AV2_COMP *const cpi, MACROBLOCK *x, RD_STATS *rd_stats,
                  int64_t ref_best_rd) {
  av2_init_rd_stats(rd_stats);
  if (ref_best_rd < 0) return 0;
  if (!x->e_mbd.is_chroma_ref) return 1;

  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  struct macroblockd_plane *const pd = &xd->plane[AVM_PLANE_U];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  int64_t this_rd = 0, skip_txfm_rd = 0;
  const BLOCK_SIZE plane_bsize = get_mb_plane_block_size(
      xd, mbmi, AVM_PLANE_U, pd->subsampling_x, pd->subsampling_y);

  // Skip RDOQ in the dry pass for chroma; also flows into search_cctx_type().
  // No TCQ guard needed here: TCQ is luma-only per the finalized AV2 spec
  // (tcq_enable() gates on plane == 0).
  const int skip_trellis = x->two_pass.apply_dry_pass_shortcuts;
  int is_cost_valid = 1;
  if (is_cctx_allowed(&cpi->common, xd)) {
    RD_STATS this_rd_stats;
    int64_t chroma_ref_best_rd = ref_best_rd;
    if (cpi->sf.inter_sf.perform_best_rd_based_gating_for_chroma && is_inter &&
        chroma_ref_best_rd != INT64_MAX)
      chroma_ref_best_rd = ref_best_rd - AVMMIN(this_rd, skip_txfm_rd);
    av2_txfm_rd_joint_uv(x, cpi, &this_rd_stats, chroma_ref_best_rd, 0,
                         plane_bsize, FTXS_NONE, skip_trellis);
    if (this_rd_stats.rate == INT_MAX) {
      is_cost_valid = 0;
    } else {
      av2_merge_rd_stats(rd_stats, &this_rd_stats);
      this_rd = RDCOST(x->rdmult, rd_stats->rate, rd_stats->dist);
      skip_txfm_rd = RDCOST(x->rdmult, 0, rd_stats->sse);
      if (AVMMIN(this_rd, skip_txfm_rd) > ref_best_rd) is_cost_valid = 0;
    }
  } else {
    for (int plane = 1; plane < MAX_MB_PLANE; ++plane) {
      RD_STATS this_rd_stats;
      int64_t chroma_ref_best_rd = ref_best_rd;
      // For inter blocks, refined ref_best_rd is used for early exit
      // For intra blocks, even though current rd crosses ref_best_rd, early
      // exit is not recommended as current rd is used for gating subsequent
      // modes as well (say, for angular modes)
      // TODO(any): Extend the early exit mechanism for intra modes as well
      if (cpi->sf.inter_sf.perform_best_rd_based_gating_for_chroma &&
          is_inter && chroma_ref_best_rd != INT64_MAX)
        chroma_ref_best_rd = ref_best_rd - AVMMIN(this_rd, skip_txfm_rd);
      av2_txfm_rd_in_plane(x, cpi, &this_rd_stats, chroma_ref_best_rd, 0, plane,
                           plane_bsize, FTXS_NONE, skip_trellis);
      if (this_rd_stats.rate == INT_MAX) {
        is_cost_valid = 0;
        break;
      }
      av2_merge_rd_stats(rd_stats, &this_rd_stats);
      this_rd = RDCOST(x->rdmult, rd_stats->rate, rd_stats->dist);
      skip_txfm_rd = RDCOST(x->rdmult, 0, rd_stats->sse);
      if (AVMMIN(this_rd, skip_txfm_rd) > ref_best_rd) {
        is_cost_valid = 0;
        break;
      }
    }
  }

  if (!is_cost_valid) {
    // reset cost value
    av2_invalid_rd_stats(rd_stats);
  }

  return is_cost_valid;
}

void av2_txfm_rd_in_plane(MACROBLOCK *x, const AV2_COMP *cpi,
                          RD_STATS *rd_stats, int64_t ref_best_rd,
                          int64_t current_rd, int plane, BLOCK_SIZE plane_bsize,
                          FAST_TX_SEARCH_MODE ftxs_mode, int skip_trellis) {
  if (current_rd > ref_best_rd) {
    av2_invalid_rd_stats(rd_stats);
    return;
  }

  MACROBLOCKD *const xd = &x->e_mbd;
  const struct macroblockd_plane *const pd = &xd->plane[plane];
  struct rdcost_block_args args;
  args.x = x;
  args.cpi = cpi;
  args.best_rd = ref_best_rd;
  args.current_rd = current_rd;
  args.exit_early = 0;
  args.incomplete_exit = 0;
  args.ftxs_mode = ftxs_mode;
  args.skip_trellis = skip_trellis;

  av2_init_rd_stats(&args.rd_stats);
  av2_get_entropy_contexts(plane_bsize, pd, args.t_above, args.t_left);

  if (plane == PLANE_TYPE_Y && !xd->lossless[xd->mi[0]->segment_id]) {
    MB_MODE_INFO *mbmi = xd->mi[0];
    const TX_SIZE max_tx_size = max_txsize_rect_lookup[plane_bsize];
    get_tx_partition_sizes(mbmi->tx_partition_type[0], max_tx_size,
                           &mbmi->txb_pos, mbmi->sub_txs, xd->error_info);
    // If mb_to_right_edge is < 0 we are in a situation in which
    // the current block size extends into the UMV and we won't
    // visit the sub blocks that are wholly within the UMV.
    const int max_blocks_wide = max_block_wide(xd, plane_bsize, plane);
    const int max_blocks_high = max_block_high(xd, plane_bsize, plane);
    const BLOCK_SIZE max_unit_bsize =
        get_plane_block_size(BLOCK_64X64, pd->subsampling_x, pd->subsampling_y);
    const int mu_blocks_wide =
        AVMMIN(mi_size_wide[max_unit_bsize], max_blocks_wide);
    const int mu_blocks_high =
        AVMMIN(mi_size_high[max_unit_bsize], max_blocks_high);

    // Keep track of the row and column of the blocks we use so that we know
    // if we are in the unrestricted motion border.
    int i = 0;
    int mu128_wide = mi_size_wide[BLOCK_128X128];
    int mu128_high = mi_size_high[BLOCK_128X128];
    // Loop through each 128x128 block within the current coding block
    for (int row128 = 0; row128 < max_blocks_high; row128 += mu128_high) {
      for (int col128 = 0; col128 < max_blocks_wide; col128 += mu128_wide) {
        // Loop through each 64x64 block within the current 128x128 block
        for (int r = row128; r < AVMMIN(row128 + mu128_high, max_blocks_high);
             r += mu_blocks_high) {
          const int unit_height = AVMMIN(mu_blocks_high + r, max_blocks_high);
          for (int c = col128; c < AVMMIN(col128 + mu128_wide, max_blocks_wide);
               c += mu_blocks_wide) {
            const int unit_width = AVMMIN(mu_blocks_wide + c, max_blocks_wide);

            for (int txb_idx = 0; txb_idx < mbmi->txb_pos.n_partitions;
                 ++txb_idx) {
              TX_SIZE sub_tx_size = mbmi->sub_txs[txb_idx];
              mbmi->txb_idx = txb_idx;
              const uint8_t txw_unit = tx_size_wide_unit[sub_tx_size];
              const uint8_t txh_unit = tx_size_high_unit[sub_tx_size];
              const int step = txw_unit * txh_unit;

              int blk_row = r + mbmi->txb_pos.row_offset[txb_idx];
              int blk_col = c + mbmi->txb_pos.col_offset[txb_idx];

              if (blk_row >= unit_height || blk_col >= unit_width) continue;

              mbmi->tx_size = sub_tx_size;
              block_rd_txfm(plane, i, blk_row, blk_col, plane_bsize,
                            sub_tx_size, &args);
              i += step;
            }
          }
        }
      }
    }
  } else {
    av2_foreach_transformed_block_in_plane(xd, plane_bsize, plane,
                                           block_rd_txfm, &args);
  }

  MB_MODE_INFO *const mbmi = xd->mi[0];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int invalid_rd = is_inter ? args.incomplete_exit : args.exit_early;

  if (invalid_rd) {
    av2_invalid_rd_stats(rd_stats);
  } else {
    *rd_stats = args.rd_stats;
  }
}

int av2_txfm_search(const AV2_COMP *cpi, MACROBLOCK *x, BLOCK_SIZE bsize,
                    RD_STATS *rd_stats, RD_STATS *rd_stats_y,
                    RD_STATS *rd_stats_uv, int mode_rate,
                    uint8_t enable_modelrd_tx_prune,

                    int64_t ref_best_rd) {
  MACROBLOCKD *const xd = &x->e_mbd;
  TxfmSearchParams *txfm_params = &x->txfm_search_params;
  const int skip_ctx = av2_get_skip_txfm_context(xd);
  const int skip_txfm_cost[2] = { x->mode_costs.skip_txfm_cost[skip_ctx][0],
                                  x->mode_costs.skip_txfm_cost[skip_ctx][1] };
  const int64_t min_header_rate =
      mode_rate + AVMMIN(skip_txfm_cost[0], skip_txfm_cost[1]);
  // Account for minimum skip and non_skip rd.
  // Eventually either one of them will be added to mode_rate
  const int64_t min_header_rd_possible = RDCOST(x->rdmult, min_header_rate, 0);
  if (min_header_rd_possible >= ref_best_rd) {
    av2_invalid_rd_stats(rd_stats_y);
    return 0;
  }

  const AV2_COMMON *cm = &cpi->common;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const int64_t mode_rd = RDCOST(x->rdmult, mode_rate, 0);
  const int64_t rd_thresh =
      ref_best_rd == INT64_MAX ? INT64_MAX : ref_best_rd - mode_rd;
  av2_init_rd_stats(rd_stats);
  av2_init_rd_stats(rd_stats_y);
  rd_stats->rate = mode_rate;

  // cost and distortion
  av2_subtract_plane(x, bsize, 0, cm->width, cm->height);
  if (txfm_params->tx_mode_search_type == TX_MODE_SELECT &&
      !xd->lossless[mbmi->segment_id]) {
    av2_pick_recursive_tx_size_type_yrd(cpi, x, rd_stats_y, bsize,
                                        enable_modelrd_tx_prune,

                                        rd_thresh);
#if CONFIG_COLLECT_RD_STATS == 2
    PrintPredictionUnitStats(cpi, tile_data, x, rd_stats_y, bsize);
#endif  // CONFIG_COLLECT_RD_STATS == 2
  } else {
    av2_pick_uniform_tx_size_type_yrd(cpi, x, rd_stats_y, bsize, rd_thresh);
    memset(mbmi->tx_partition_type, TX_PARTITION_NONE,
           sizeof(mbmi->tx_partition_type));
    for (int i = 0; i < xd->height * xd->width; ++i)
      set_blk_skip(x->txfm_search_info.blk_skip[0], i, rd_stats_y->skip_txfm);
  }

  if (rd_stats_y->rate == INT_MAX) return 0;

  av2_merge_rd_stats(rd_stats, rd_stats_y);

  const int64_t non_skip_txfm_rdcosty =
      RDCOST(x->rdmult, rd_stats->rate + skip_txfm_cost[0], rd_stats->dist);
  const int64_t skip_txfm_rdcosty =
      xd->lossless[mbmi->segment_id] && rd_stats->sse > 0
          ? INT64_MAX
          : RDCOST(x->rdmult, mode_rate + skip_txfm_cost[1], rd_stats->sse);
  const int64_t min_rdcosty = AVMMIN(non_skip_txfm_rdcosty, skip_txfm_rdcosty);
  if (min_rdcosty > ref_best_rd) {
    const int64_t tokenonly_rdy =
        AVMMIN(RDCOST(x->rdmult, rd_stats_y->rate, rd_stats_y->dist),
               RDCOST(x->rdmult, 0, rd_stats_y->sse));
    // Invalidate rd_stats_y to skip the rest of the motion modes search
    if (tokenonly_rdy -
            (tokenonly_rdy >> cpi->sf.inter_sf.prune_motion_mode_level) >
        rd_thresh) {
      av2_invalid_rd_stats(rd_stats_y);
    }
    return 0;
  }

  av2_init_rd_stats(rd_stats_uv);
  const int num_planes = av2_num_planes(cm);
  if (num_planes > 1 && xd->tree_type != LUMA_PART) {
    int64_t ref_best_chroma_rd = ref_best_rd;
    // Calculate best rd cost possible for chroma
    if (cpi->sf.inter_sf.perform_best_rd_based_gating_for_chroma &&
        (ref_best_chroma_rd != INT64_MAX)) {
      ref_best_chroma_rd = (ref_best_chroma_rd -
                            AVMMIN(non_skip_txfm_rdcosty, skip_txfm_rdcosty));
    }
    const int is_cost_valid_uv =
        av2_txfm_uvrd(cpi, x, rd_stats_uv, ref_best_chroma_rd);
    if (!is_cost_valid_uv) return 0;
    av2_merge_rd_stats(rd_stats, rd_stats_uv);
  }

  int choose_skip_txfm = rd_stats->skip_txfm;
  if (!choose_skip_txfm && !xd->lossless[mbmi->segment_id]) {
    const int64_t rdcost_no_skip_txfm = RDCOST(
        x->rdmult, rd_stats_y->rate + rd_stats_uv->rate + skip_txfm_cost[0],
        rd_stats->dist);
    const int64_t rdcost_skip_txfm =
        RDCOST(x->rdmult, skip_txfm_cost[1], rd_stats->sse);
    if (rdcost_no_skip_txfm >= rdcost_skip_txfm) choose_skip_txfm = 1;
  }

  if (mbmi->skip_mode) rd_stats->skip_txfm = choose_skip_txfm;

  if (choose_skip_txfm) {
    rd_stats_y->rate = 0;
    rd_stats_uv->rate = 0;
    rd_stats->rate = mode_rate + skip_txfm_cost[1];
    rd_stats->dist = rd_stats->sse;
    rd_stats_y->dist = rd_stats_y->sse;
    rd_stats_uv->dist = rd_stats_uv->sse;
    mbmi->skip_txfm[xd->tree_type == CHROMA_PART] = 1;
    assert(IMPLIES(xd->lossless[mbmi->segment_id], rd_stats->dist == 0));
    if (rd_stats->skip_txfm) {
      const int64_t tmprd = RDCOST(x->rdmult, rd_stats->rate, rd_stats->dist);
      if (tmprd > ref_best_rd) return 0;
    }
  } else {
    rd_stats->rate += skip_txfm_cost[0];
    mbmi->skip_txfm[xd->tree_type == CHROMA_PART] = 0;
  }

  return 1;
}
