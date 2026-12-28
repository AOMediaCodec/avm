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

#include "av2/encoder/encodetxb.h"
#include "avm_ports/mem.h"
#include "av2/common/blockd.h"
#include "av2/common/hr_coding.h"
#include "av2/common/idct.h"
#include "av2/common/pred_common.h"
#include "av2/common/reconintra.h"
#include "av2/common/scan.h"
#include "av2/common/secondary_tx.h"
#include "av2/encoder/bitstream.h"
#include "av2/common/cost.h"
#include "av2/encoder/encodeframe.h"
#include "av2/encoder/hash.h"
#include "av2/encoder/rdopt.h"
#include "av2/encoder/tokenize.h"

// In get_lf_limits(), 2D coefficients are in the low-frequency region iff
// (row + col) < LF_2D_LIM for luma (i.e., anti-diagonals
// d = 0, 1, ..., LF_2D_LIM - 1) and (row + col) < LF_2D_LIM_UV for chroma.
// Because TX_CLASS_2D scans traverse anti-diagonals in non-decreasing order of
// (row + col), (row + col) < LF_2D_LIM iff
// scan index < LF_2D_LIM * (LF_2D_LIM + 1) / 2 (valid when limit <= 4, the
// minimum transform dimension).
#define LF_2D_SCAN_LIM_Y (LF_2D_LIM * (LF_2D_LIM + 1) / 2)
#define LF_2D_SCAN_LIM_UV (LF_2D_LIM_UV * (LF_2D_LIM_UV + 1) / 2)

// set rd related information for the coefficient at current position.
void set_coeff_info(tran_low_t qc_low, tran_low_t dqc_low, tran_low_t qc_up,
                    tran_low_t dqc_up, int64_t cost_low, int64_t cost_up,
                    int rate_low, int rate_up, bool upround,
                    coeff_info *coef_info, const int scan_idx) {
  if (!scan_idx) {
    return;
  }
  coef_info[scan_idx].upround = upround;
  if (upround) {
    coef_info[scan_idx].qc = qc_low;
    coef_info[scan_idx].dqc = dqc_low;
  } else {
    coef_info[scan_idx].qc = qc_up;
    coef_info[scan_idx].dqc = dqc_up;
  }

  coef_info[scan_idx].tunable =
      (abs(coef_info[scan_idx].qc) < MAX_BASE_BR_RANGE) ||
      ((abs(qc_up) == MAX_BASE_BR_RANGE) && upround);
  if (coef_info[scan_idx].tunable) {
    if (upround) {
      coef_info[scan_idx].delta_cost = (cost_low - cost_up);
      coef_info[scan_idx].delta_rate = (rate_low - rate_up);
    } else {
      coef_info[scan_idx].delta_cost = (cost_up - cost_low);
      coef_info[scan_idx].delta_rate = (rate_up - rate_low);
    }
  }
}

static AVM_FORCE_INLINE int get_dqv(const int32_t *dequant, int coeff_idx,
                                    const qm_val_t *iqmatrix) {
  int dqv = dequant[!!coeff_idx];
  if (iqmatrix != NULL)
    dqv =
        ((iqmatrix[coeff_idx] * dqv) + (1 << (AVM_QM_BITS - 1))) >> AVM_QM_BITS;
  return dqv;
}

void av2_alloc_txb_buf(AV2_COMP *cpi) {
  AV2_COMMON *cm = &cpi->common;
  // We use the frame level sb size here instead of the seq level sb size
  // (fr_sb_size <= seq_sb_size) for both the superblock count and the
  // per-superblock storage size.
  const int size = ((cm->mi_params.mi_rows >> cm->mib_size_log2) + 1) *
                   ((cm->mi_params.mi_cols >> cm->mib_size_log2) + 1);
  const int sb_size = 1 << (cm->mib_size_log2 + MI_SIZE_LOG2);
  assert(sb_size == 64 || sb_size == 128 || sb_size == 256);
  const int sb_square = sb_size * sb_size;
  const int sb_blocks = sb_square / (TX_SIZE_W_MIN * TX_SIZE_H_MIN);
  const size_t tcoeff_elems = (size_t)MAX_MB_PLANE * sb_square;
  const size_t ctx_elems = (size_t)MAX_MB_PLANE * sb_blocks;
  const size_t sb_bytes = tcoeff_elems * sizeof(tran_low_t) +
                          ctx_elems * (2 * sizeof(uint16_t) + sizeof(uint8_t));
  assert(sb_bytes % 32 == 0);

  av2_free_txb_buf(cpi);
  // Reject sizes whose size_t multiplications would overflow.
  if (size <= 0 || (size_t)size > SIZE_MAX / sb_bytes ||
      (size_t)size > SIZE_MAX / sizeof(CB_COEFF_BUFFER)) {
    avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                       "Failed to allocate coefficient buffers");
    return;
  }
  CB_COEFF_BUFFER *const base =
      (CB_COEFF_BUFFER *)avm_memalign(32, sizeof(*base) * (size_t)size);
  uint8_t *const blob = (uint8_t *)avm_memalign(32, sb_bytes * (size_t)size);
  if (base == NULL || blob == NULL) {
    avm_free(base);
    avm_free(blob);
    avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                       "Failed to allocate coefficient buffers");
    return;
  }
  cpi->coeff_buffer_base = base;
  cpi->coeff_buffer_data = blob;
  cpi->coeff_buffer_count = size;
  uint8_t *data = blob;
  for (int i = 0; i < size; ++i) {
    CB_COEFF_BUFFER *const buf = &cpi->coeff_buffer_base[i];
    tran_low_t *const tcoeff = (tran_low_t *)data;
    uint16_t *const eobs = (uint16_t *)(tcoeff + tcoeff_elems);
    uint16_t *const bobs = eobs + ctx_elems;
    uint8_t *const entropy_ctx = (uint8_t *)(bobs + ctx_elems);
    for (int plane = 0; plane < MAX_MB_PLANE; ++plane) {
      buf->tcoeff[plane] = tcoeff + (size_t)plane * sb_square;
      buf->eobs[plane] = eobs + (size_t)plane * sb_blocks;
      buf->bobs[plane] = bobs + (size_t)plane * sb_blocks;
      buf->entropy_ctx[plane] = entropy_ctx + (size_t)plane * sb_blocks;
    }
    data += sb_bytes;
  }
}

void av2_free_txb_buf(AV2_COMP *cpi) {
  avm_free(cpi->coeff_buffer_data);
  cpi->coeff_buffer_data = NULL;
  avm_free(cpi->coeff_buffer_base);
  cpi->coeff_buffer_base = NULL;
  cpi->coeff_buffer_count = 0;
}

/*!\brief Code an input integer value using Exp-Golomb coding with order k
 * and write the resulting codeword to bitstream
 *
 * \ingroup coefficient_coding
 *
 * This function codes an input integer value level using Exp-Golomb coding
 * with order k and writes the resulting codeword to bitstream
 *
 * \param[in]    w         Pointer to the bitstream writer
 * \param[in]    level     Input integer value to be coded
 * \param[in]    k         Order of Exp-Golomb coding
 *
 */
static void write_exp_golomb(avm_writer *w, int level, int k) {
  int x = level + (1 << k);
  int length = 0;

  length = get_msb(x) + 1;
  assert(length > k);

  avm_write_literal(w, 0, length - 1 - k);
  avm_write_literal(w, x, length);
}

/*!\brief Encode an input integer value using Truncated-Rice coding and write
 * to bitstream
 *
 * \ingroup coefficient_coding
 *
 * This function encodes an input integer value using Truncated-Rice
 * coding with a given set of parameters: Rice parameter m, maximum
 * unary prefix length cmax, and Exp-Golomb order of k.
 *
 * It first derives the unary prefix q based on the input integer level and
 * Rice parameter m. Given a shorter prefix (q < cmax), it encodes the
 * remaining offset of the integer using Golomb-Rice coding; otherwise
 * (i.e., when q >= cmax) it keeps the prefix length at cmax, and encodes the
 * remaining offset using Exp-Golomb with order k.
 *
 * Finally, it writes the resulting binary codeword to the bitstream w.
 *
 * \param[in]    w         Pointer to the bitstream writer
 * \param[in]    level     Input integer value to be coded
 * \param[in]    m         Parameter of the Rice distribution
 * \param[in]    k         Order of the Exp-Golomb code
 * \param[in]    cmax      Maximum unary prefix length above which Exp-Golomb
 *                         is used instead of Golomb-Rice coding
 *
 */
static void write_truncated_rice(avm_writer *w, int level, int m, int k,
                                 int cmax) {
  int q = level >> m;

  if (q >= cmax) {
    avm_write_literal(w, 0, cmax);
    write_exp_golomb(w, level - (cmax << m), k);
  } else {
    const int mask = (1 << m) - 1;
    avm_write_literal(w, 0, q);
    avm_write_literal(w, 1, 1);
    avm_write_literal(w, level & mask, m);
  }
}

/*!\brief Encode and write to bitstream the input high range (HR) value of the
 * coefficient level using adaptive Truncated-Rice coding .
 *
 * \ingroup coefficient_coding
 *
 * This function encodes the input high range (HR) value of the coefficient
 * level level using adaptive Truncated-Rice. It first derives the Rice
 * parameter m from the input context value ctx. It then invokes the
 * write_truncated_rice function to encode the input value (level) with
 * Rice parameter m, Exp-Golomb at order k = m + 1, and maximum unary prefix
 * length of cmax = AVMMIN(m + 4, 6). The write_truncated_rice function is
 * also in charge of writing the resulting codeword to the bitstream w.
 *
 * \param[in]    w         Pointer to the bitstream writer
 * \param[in]    level     Input high range (HR) value of the coefficient level
 *                         to be coded
 * \param[in]    ctx       Context value
 *
 */
static void write_adaptive_hr(avm_writer *w, int level, int ctx) {
  int m = get_adaptive_param(ctx);
  write_truncated_rice(w, level, m, m + 1, AVMMIN(m + 4, 6));
}

static AVM_FORCE_INLINE int64_t get_coeff_dist(tran_low_t tcoeff,
                                               tran_low_t dqcoeff, int shift) {
  const int64_t diff = (tcoeff - dqcoeff) * (1 << shift);
  const int64_t error = diff * diff;
  return error;
}

static AVM_FORCE_INLINE int get_eob_pos_token(const int eob, int *const extra) {
  assert(eob > 0);
  if (eob == 1) {
    *extra = 0;
    return 1;
  }
  const int t = get_msb(eob - 1) + 2;
  *extra = eob - av2_eob_group_start[t];
  return t;
}

static AVM_FORCE_INLINE int get_active_txb_height4(const int16_t *const scan,
                                                   int eob, int bwl, int width,
                                                   int height,
                                                   TX_CLASS tx_class) {
  int active_h;
  if (tx_class == TX_CLASS_2D) {
    const int last_pos = scan[eob - 1];
    const int diag = (last_pos >> bwl) + (last_pos & (width - 1));
    active_h = AVMMIN(height, diag + 1);
  } else if (tx_class == TX_CLASS_VERT) {
    active_h = ((eob - 1) >> bwl) + 1;
  } else {
    active_h = AVMMIN(height, eob);
  }
  return (active_h + 3) & ~3;
}

#if CONFIG_ENTROPY_STATS
void av2_update_eob_context(int cdf_idx, int eob, TX_SIZE tx_size, int is_inter,
                            PLANE_TYPE plane, FRAME_CONTEXT *ec_ctx,
                            FRAME_COUNTS *counts, uint8_t allow_update_cdf) {
#else
void av2_update_eob_context(int eob, TX_SIZE tx_size, int is_inter,
                            PLANE_TYPE plane, FRAME_CONTEXT *ec_ctx,
                            uint8_t allow_update_cdf) {
#endif
  int eob_extra;
  const int eob_pt = get_eob_pos_token(eob, &eob_extra);
  const int eob_multi_size = txsize_log2_minus4[tx_size];
  const int pl_ctx = get_eob_plane_ctx(plane, is_inter);
  switch (eob_multi_size) {
    case 0:
#if CONFIG_ENTROPY_STATS
      ++counts->eob_multi16[cdf_idx][pl_ctx][eob_pt - 1];
#endif
      if (allow_update_cdf) {
        update_cdf(ec_ctx->eob_flag_cdf16[pl_ctx], eob_pt - 1,
                   EOB_MAX_SYMS - 6);
      }
      break;
    case 1:
#if CONFIG_ENTROPY_STATS
      ++counts->eob_multi32[cdf_idx][pl_ctx][eob_pt - 1];
#endif
      if (allow_update_cdf)
        update_cdf(ec_ctx->eob_flag_cdf32[pl_ctx], eob_pt - 1,
                   EOB_MAX_SYMS - 5);
      break;
    case 2:
#if CONFIG_ENTROPY_STATS
      ++counts->eob_multi64[cdf_idx][pl_ctx][eob_pt - 1];
#endif
      if (allow_update_cdf)
        update_cdf(ec_ctx->eob_flag_cdf64[pl_ctx], eob_pt - 1,
                   EOB_MAX_SYMS - 4);
      break;
    case 3:
#if CONFIG_ENTROPY_STATS
      ++counts->eob_multi128[cdf_idx][pl_ctx][eob_pt - 1];
#endif
      if (allow_update_cdf) {
        update_cdf(ec_ctx->eob_flag_cdf128[pl_ctx], eob_pt - 1,
                   EOB_MAX_SYMS - 3);
      }
      break;
    case 4:
      if (allow_update_cdf) {
        int eob_pt_low = AVMMIN(eob_pt - 1, EOB_PT_INDEX_COUNT - 1);
        update_cdf(ec_ctx->eob_flag_cdf256[pl_ctx], eob_pt_low,
                   EOB_MAX_SYMS - 3);
#if CONFIG_ENTROPY_STATS
        ++counts->eob_multi256[cdf_idx][pl_ctx][eob_pt_low];
#endif
      }
      break;
    case 5:
      if (allow_update_cdf) {
        int eob_pt_low = AVMMIN(eob_pt - 1, EOB_PT_INDEX_COUNT - 1);
        update_cdf(ec_ctx->eob_flag_cdf512[pl_ctx], eob_pt_low,
                   EOB_MAX_SYMS - 3);
#if CONFIG_ENTROPY_STATS
        ++counts->eob_multi512[cdf_idx][pl_ctx][eob_pt_low];
#endif
      }
      break;
    case 6:
    default:
      if (allow_update_cdf) {
        int eob_pt_low = AVMMIN(eob_pt - 1, EOB_PT_INDEX_COUNT - 1);
        update_cdf(ec_ctx->eob_flag_cdf1024[pl_ctx], eob_pt_low,
                   EOB_MAX_SYMS - 3);
#if CONFIG_ENTROPY_STATS
        ++counts->eob_multi1024[cdf_idx][pl_ctx][eob_pt_low];
#endif
      }
      break;
  }

  const int eob_offset_bits = av2_eob_offset_bits[eob_pt];
  if (eob_offset_bits > 0) {
    int eob_shift = eob_offset_bits - 1;
    int bit = (eob_extra & (1 << eob_shift)) ? 1 : 0;
#if CONFIG_ENTROPY_STATS
    counts->eob_extra[cdf_idx][bit]++;
#endif  // CONFIG_ENTROPY_STATS
    if (allow_update_cdf) update_cdf(ec_ctx->eob_extra_cdf, bit, 2);
  }
}

static AVM_FORCE_INLINE int get_eob_cost(int eob,
                                         const LV_MAP_EOB_COST *txb_eob_costs,
                                         const LV_MAP_COEFF_COST *txb_costs,
                                         const int is_inter, TX_SIZE tx_size) {
  if (eob <= 2) return txb_eob_costs->eob_cost[is_inter][eob - 1];
  int eob_cost = 0;
  int eob_extra;
  const int eob_pt = get_eob_pos_token(eob, &eob_extra);
  int eob_multi_size = txsize_log2_minus4[tx_size];
  int eob_pt_low = AVMMIN(eob_pt - 1, EOB_PT_INDEX_COUNT - 1);
  eob_cost += txb_eob_costs->eob_cost[is_inter][eob_pt_low];
  if (eob_multi_size == 4 && (eob_pt_low == EOB_PT_INDEX_COUNT - 1))
    eob_cost += av2_cost_literal(1);
  else if (eob_multi_size > 4 && (eob_pt_low == EOB_PT_INDEX_COUNT - 1))
    eob_cost += av2_cost_literal(2);
  const int eob_offset_bits = av2_eob_offset_bits[eob_pt];
  if (eob_offset_bits > 0) {
    const int eob_ctx = eob_pt - 3;
    const int eob_shift = eob_offset_bits - 1;
    const int bit = (eob_extra & (1 << eob_shift)) ? 1 : 0;
    eob_cost += txb_costs->eob_extra_cost[eob_ctx][bit];
    if (eob_offset_bits > 1) eob_cost += av2_cost_literal(eob_offset_bits - 1);
  }
  return eob_cost;
}

static AVM_FORCE_INLINE int get_br_ph_cost(tran_low_t level, int hr_ctx,
                                           int *hr_level) {
  int cost = 0;
  *hr_level = 0;
  if (level >= 1 + NUM_BASE_LEVELS) {
    const int r = level - NUM_BASE_LEVELS - 1;
    *hr_level = r;
    cost += av2_cost_literal(get_adaptive_hr_length(r, hr_ctx));
  }
  return cost;
}

static AVM_FORCE_INLINE int get_br_cost(tran_low_t level, const int *coeff_lps,
                                        int hr_ctx, int *hr_level) {
  if (LIKELY(level < 1 + NUM_BASE_LEVELS + COEFF_BASE_RANGE)) {
    *hr_level = 0;
    return coeff_lps[level - 1 - NUM_BASE_LEVELS];
  }
  const int r = level - COEFF_BASE_RANGE - NUM_BASE_LEVELS - 1;
  *hr_level = r;
  return coeff_lps[COEFF_BASE_RANGE] +
         av2_cost_literal(get_adaptive_hr_length(r, hr_ctx));
}

static AVM_FORCE_INLINE int get_br_lf_cost_uv(tran_low_t level, int hr_ctx,
                                              int *hr_level) {
  int cost = 0;
  *hr_level = 0;
  if (level >= 1 + LF_NUM_BASE_LEVELS) {
    const int r = level - LF_NUM_BASE_LEVELS - 1;
    *hr_level = r;
    cost += av2_cost_literal(get_adaptive_hr_length(r, hr_ctx));
  }
  return cost;
}

static AVM_FORCE_INLINE int get_br_lf_cost(tran_low_t level,
                                           const int *coeff_lps, int hr_ctx,
                                           int *hr_level) {
  if (LIKELY(level < 1 + LF_NUM_BASE_LEVELS + COEFF_BASE_RANGE)) {
    *hr_level = 0;
    return coeff_lps[level - 1 - LF_NUM_BASE_LEVELS];
  }
  const int r = level - COEFF_BASE_RANGE - LF_NUM_BASE_LEVELS - 1;
  *hr_level = r;
  return coeff_lps[COEFF_BASE_RANGE] +
         av2_cost_literal(get_adaptive_hr_length(r, hr_ctx));
}

static AVM_FORCE_INLINE int get_br_cost_with_diff(tran_low_t level,
                                                  const int *coeff_lps,
                                                  int *diff, int hr_ctx,
                                                  int *hr_level) {
  const int base_range = AVMMIN(level - 1 - NUM_BASE_LEVELS, COEFF_BASE_RANGE);
  int cost = coeff_lps[base_range];

  if (level <= COEFF_BASE_RANGE + 1 + NUM_BASE_LEVELS)
    *diff += coeff_lps[base_range + COEFF_BASE_RANGE + 1];

  *hr_level = 0;
  if (level >= COEFF_BASE_RANGE + 1 + NUM_BASE_LEVELS) {
    const int r = level - COEFF_BASE_RANGE - NUM_BASE_LEVELS - 1;
    *hr_level = r;

    int bits, diff_bits;
    bits = get_adaptive_hr_length_diff(r, hr_ctx, &diff_bits);
    *diff += av2_cost_literal(diff_bits);
    cost += av2_cost_literal(bits);
  }

  return cost;
}

static AVM_FORCE_INLINE int get_br_lf_cost_with_diff_uv(tran_low_t level,
                                                        int *diff, int hr_ctx,
                                                        int *hr_level) {
  int cost = 0;
  *hr_level = 0;
  if (level >= 1 + LF_NUM_BASE_LEVELS) {
    const int r = level - LF_NUM_BASE_LEVELS - 1;
    *hr_level = r;
    int bits, diff_bits;
    bits = get_adaptive_hr_length_diff(r, hr_ctx, &diff_bits);
    *diff += av2_cost_literal(diff_bits);
    cost += av2_cost_literal(bits);
  }
  return cost;
}

static AVM_FORCE_INLINE int get_br_lf_cost_with_diff(tran_low_t level,
                                                     const int *coeff_lps,
                                                     int *diff, int hr_ctx,
                                                     int *hr_level) {
  const int base_range =
      AVMMIN(level - 1 - LF_NUM_BASE_LEVELS, COEFF_BASE_RANGE);
  int cost = coeff_lps[base_range];

  if (level <= COEFF_BASE_RANGE + 1 + LF_NUM_BASE_LEVELS)
    *diff += coeff_lps[base_range + COEFF_BASE_RANGE + 1];

  *hr_level = 0;
  if (level >= COEFF_BASE_RANGE + 1 + LF_NUM_BASE_LEVELS) {
    const int r = level - COEFF_BASE_RANGE - LF_NUM_BASE_LEVELS - 1;
    *hr_level = r;
    int bits, diff_bits;
    bits = get_adaptive_hr_length_diff(r, hr_ctx, &diff_bits);
    *diff += av2_cost_literal(diff_bits);
    cost += av2_cost_literal(bits);
  }

  return cost;
}

static INLINE int get_low_range(int abs_qc, int lf) {
  int base_levels = lf ? 6 : 4;
  int parity = abs_qc & 1;
#if ((COEFF_BASE_RANGE & 1) == 1)
  int br_max = COEFF_BASE_RANGE + base_levels - 1 - parity;
  int low = AVMMIN(abs_qc, br_max);
  low -= base_levels - 1;
#else
  int abs2 = abs_qc & ~1;
  int low = AVMMIN(abs2, COEFF_BASE_RANGE + base_levels - 2) + parity;
  low -= base_levels - 1;
#endif
  return low;
}

static INLINE int get_high_range_uv(int abs_qc, int lf) {
  int base_levels = lf ? 6 : 4;
  int parity = abs_qc & 1;
  // int br_max = base_levels - 1 - parity;
  int high_range = (abs_qc - parity - (base_levels - 1)) >> 1;
  return high_range;
}

static INLINE int get_high_range(int abs_qc, int lf) {
  int base_levels = lf ? 6 : 4;
  int low_range = get_low_range(abs_qc, lf);
  int high_range = (abs_qc - low_range - (base_levels - 1)) >> 1;
  return high_range;
}

static INLINE int get_nz_map_ctx_chroma(const uint8_t *const levels,
                                        const int coeff_idx, const int bwl,
                                        const int height, const int scan_idx,
                                        const int is_eob,
                                        const TX_CLASS tx_class,
                                        const int plane) {
  if (is_eob) {
    return get_lower_levels_ctx_eob(bwl, height, scan_idx);
  }
  int stats = 0;
  const int row = coeff_idx >> bwl;
  const int col = coeff_idx - (row << bwl);
  int limits = get_lf_limits(row, col, tx_class, plane);
  if (limits) {
    stats = get_nz_mag_lf_chroma(levels + get_padded_idx(coeff_idx, bwl), bwl,
                                 tx_class);
    return get_nz_map_ctx_from_stats_lf_chroma(stats, tx_class, plane);
  } else {
    stats = get_nz_mag_chroma(levels + get_padded_idx(coeff_idx, bwl), bwl,
                              tx_class);
    return get_nz_map_ctx_from_stats_chroma(stats, coeff_idx, tx_class, plane);
  }
}

static INLINE int get_nz_map_ctx(const uint8_t *const levels,
                                 const int coeff_idx, const int bwl,
                                 const int height, const int scan_idx,
                                 const int is_eob, const TX_CLASS tx_class,
                                 const int plane) {
  if (is_eob) {
    if (scan_idx == 0) return 0;
    if (scan_idx <= (height << bwl) / 8) return 1;
    if (scan_idx <= (height << bwl) / 4) return 2;
    return 3;
  }
  int stats = 0;
  const int row = coeff_idx >> bwl;
  const int col = coeff_idx - (row << bwl);
  int limits = get_lf_limits(row, col, tx_class, plane);
  if (limits) {
    stats =
        get_nz_mag_lf(levels + get_padded_idx(coeff_idx, bwl), bwl, tx_class);
    return get_nz_map_ctx_from_stats_lf(stats, coeff_idx, bwl, tx_class);
  } else {
    stats = get_nz_mag(levels + get_padded_idx(coeff_idx, bwl), bwl, tx_class);
    return get_nz_map_ctx_from_stats(stats, coeff_idx, bwl, tx_class, plane);
  }
}

static INLINE int get_nz_map_ctx_skip(const uint8_t *const levels,
                                      const int height, const int scan_idx,
                                      const int is_bob, const int coeff_idx,
                                      const int bwl) {
  if (is_bob) {
    return get_lower_levels_ctx_bob(bwl, height, scan_idx);
  }
  return get_nz_mag_skip(levels + get_padded_idx_left(coeff_idx, bwl), bwl);
}

void av2_txb_init_levels_signs_c(const tran_low_t *const coeff, const int width,
                                 const int height, uint8_t *const levels,
                                 int8_t *const signs) {
  const int stride = width + TX_PAD_LEFT;
  int8_t *si = signs;
  uint8_t *ls = levels;
  // bottom 4 pad
  memset(levels + stride * (height + TX_PAD_TOP), 0,
         sizeof(*levels) * (TX_PAD_BOTTOM * stride + TX_PAD_END));
  memset(signs + stride * (height + TX_PAD_TOP), 0,
         sizeof(*signs) * (TX_PAD_BOTTOM * stride + TX_PAD_END));
  // top 4 pad
  memset(levels, 0, sizeof(*levels) * (TX_PAD_TOP * stride));
  ls += TX_PAD_TOP * stride;
  memset(signs, 0, sizeof(*signs) * (TX_PAD_TOP * stride));
  si += TX_PAD_TOP * stride;
  for (int i = 0; i < height; i++) {
    // left 4 pad
    for (int j = 0; j < TX_PAD_LEFT; j++) {
      *ls++ = 0;
      *si++ = 0;
    }
    for (int j = 0; j < width; j++) {
      *si++ = (int8_t)(coeff[i * width + j] > 0) ? 1 : -1;
      *ls++ = (uint8_t)clamp(abs(coeff[i * width + j]), 0, INT8_MAX);
    }
  }
}

void av2_txb_init_levels_skip_c(const tran_low_t *const coeff, const int width,
                                const int height, uint8_t *const levels) {
  const int stride = width + TX_PAD_LEFT;
  uint8_t *ls = levels;
  // bottom 4 padded region
  memset(levels + stride * (height + TX_PAD_TOP), 0,
         sizeof(*levels) * (TX_PAD_BOTTOM * stride + TX_PAD_END));
  // top 4 padded region
  memset(levels, 0, sizeof(*levels) * (TX_PAD_TOP * stride));
  ls += TX_PAD_TOP * stride;
  for (int i = 0; i < height; i++) {
    // left 4 padded region for each row
    for (int j = 0; j < TX_PAD_LEFT; j++) {
      *ls++ = 0;
    }
    for (int j = 0; j < width; j++) {
      *ls++ = (uint8_t)clamp(abs(coeff[i * width + j]), 0, INT8_MAX);
    }
  }
}

void av2_txb_init_levels_c(const tran_low_t *const coeff, const int width,
                           const int height, uint8_t *const levels) {
  const int stride = width + TX_PAD_HOR;
  uint8_t *ls = levels;

  memset(levels + stride * height, 0,
         sizeof(*levels) * (TX_PAD_BOTTOM * stride + TX_PAD_END));

  for (int i = 0; i < height; i++) {
    for (int j = 0; j < width; j++) {
      *ls++ = (uint8_t)clamp(abs(coeff[i * width + j]), 0, INT8_MAX);
    }
    for (int j = 0; j < TX_PAD_HOR; j++) {
      *ls++ = 0;
    }
  }
}

void av2_get_nz_map_contexts_c(const uint8_t *const levels,
                               const int16_t *const scan, const uint16_t eob,
                               const TX_SIZE tx_size, const TX_CLASS tx_class,
                               int8_t *const coeff_contexts, const int plane) {
  const int bwl = get_txb_bwl(tx_size);
  const int height = get_txb_high(tx_size);
  for (int i = 0; i < eob; ++i) {
    const int pos = scan[i];
    if (plane > 0) {
      coeff_contexts[pos] = get_nz_map_ctx_chroma(
          levels, pos, bwl, height, i, i == eob - 1, tx_class, plane);
    } else {
      coeff_contexts[pos] = get_nz_map_ctx(levels, pos, bwl, height, i,
                                           i == eob - 1, tx_class, plane);
    }
  }
}

// Encodes the EOB syntax in the bitstream.
static INLINE void code_eob(MACROBLOCK *const x, avm_writer *w, int plane,
                            TX_SIZE tx_size, int eob) {
  MACROBLOCKD *xd = &x->e_mbd;
  FRAME_CONTEXT *ec_ctx = xd->tile_ctx;
  const int is_inter = is_inter_block(xd->mi[0], xd->tree_type);
  const int pl_ctx = get_eob_plane_ctx(plane, is_inter);

  // test
  int eob_multi_size = txsize_log2_minus4[tx_size];
  int eob_extra;
  const int eob_pt = get_eob_pos_token(eob, &eob_extra);
  int eob_pt_low = AVMMIN(eob_pt - 1, EOB_PT_INDEX_COUNT - 1);
  switch (eob_multi_size) {
    case 0:
      avm_write_symbol(w, eob_pt - 1, ec_ctx->eob_flag_cdf16[pl_ctx],
                       EOB_MAX_SYMS - 6);
      break;
    case 1:
      avm_write_symbol(w, eob_pt - 1, ec_ctx->eob_flag_cdf32[pl_ctx],
                       EOB_MAX_SYMS - 5);
      break;
    case 2:
      avm_write_symbol(w, eob_pt - 1, ec_ctx->eob_flag_cdf64[pl_ctx],
                       EOB_MAX_SYMS - 4);
      break;
    case 3:
      avm_write_symbol(w, eob_pt - 1, ec_ctx->eob_flag_cdf128[pl_ctx],
                       EOB_MAX_SYMS - 3);
      break;
    case 4:
      avm_write_symbol(w, eob_pt_low, ec_ctx->eob_flag_cdf256[pl_ctx],
                       EOB_MAX_SYMS - 3);
      if (eob_pt_low == EOB_PT_INDEX_COUNT - 1)
        avm_write_literal(w, eob_pt - 1 - eob_pt_low, 1);
      break;
    case 5:
      avm_write_symbol(w, eob_pt_low, ec_ctx->eob_flag_cdf512[pl_ctx],
                       EOB_MAX_SYMS - 3);
      if (eob_pt_low == EOB_PT_INDEX_COUNT - 1)
        avm_write_literal(w, eob_pt - 1 - eob_pt_low, 2);
      break;
    default:
      avm_write_symbol(w, eob_pt_low, ec_ctx->eob_flag_cdf1024[pl_ctx],
                       EOB_MAX_SYMS - 3);
      if (eob_pt_low == EOB_PT_INDEX_COUNT - 1)
        avm_write_literal(w, eob_pt - 1 - eob_pt_low, 2);
      break;
  }
  const int eob_offset_bits = av2_eob_offset_bits[eob_pt];
  if (eob_offset_bits > 0) {
    int eob_shift = eob_offset_bits - 1;
    int bit = (eob_extra & (1 << eob_shift)) ? 1 : 0;
    avm_write_symbol(w, bit, ec_ctx->eob_extra_cdf, 2);
    // Zero out top bit; write (eob_offset_bits - 1) lsb bits.
    eob_extra &= (1 << (eob_offset_bits - 1)) - 1;
    avm_write_literal(w, eob_extra, eob_offset_bits - 1);
  }
}

void av2_get_nz_map_contexts_skip_c(const uint8_t *const levels,
                                    const int16_t *const scan,
                                    const uint16_t bob, const uint16_t eob,
                                    const TX_SIZE tx_size,
                                    int8_t *const coeff_contexts) {
  const int bwl = get_txb_bwl(tx_size);
  const int height = get_txb_high(tx_size);
  for (int i = bob; i < eob; ++i) {
    const int pos = scan[i];
    coeff_contexts[pos] =
        get_nz_map_ctx_skip(levels, height, i, bob == i, pos, bwl);
  }
}

int av2_write_sig_txtype(const AV2_COMMON *const cm, MACROBLOCK *const x,
                         avm_writer *w, int blk_row, int blk_col, int plane,
                         int block, TX_SIZE tx_size) {
  MACROBLOCKD *xd = &x->e_mbd;
  const CB_COEFF_BUFFER *cb_coef_buff = x->cb_coef_buff;
  const int txb_offset =
      x->mbmi_ext_frame->cb_offset[plane] / (TX_SIZE_W_MIN * TX_SIZE_H_MIN);

  const uint16_t *eob_txb = cb_coef_buff->eobs[plane] + txb_offset;
  const uint16_t eob = eob_txb[block];
  const uint16_t *bob_txb = cb_coef_buff->bobs[plane] + txb_offset;
  const uint16_t bob_code = bob_txb[block];
  const uint8_t *entropy_ctx = cb_coef_buff->entropy_ctx[plane] + txb_offset;

  int txb_skip_ctx = (entropy_ctx[block] & TXB_SKIP_CTX_MASK);
  if (plane == AVM_PLANE_V) {
    txb_skip_ctx += (xd->eob_u_flag ? V_TXB_SKIP_CONTEXT_OFFSET : 0);
  }

  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  FRAME_CONTEXT *ec_ctx = xd->tile_ctx;

  const PLANE_TYPE plane_type = get_plane_type(plane);
  const TX_TYPE tx_type =
      av2_get_tx_type(xd, plane_type, blk_row, blk_col, tx_size,
                      is_reduced_tx_set_used(cm, plane_type));
  const int is_inter = is_inter_block(xd->mi[0], xd->tree_type);
  const int is_fsc = ((cm->seq_params.enable_fsc &&
                       xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] &&
                       plane == PLANE_TYPE_Y) ||
                      use_inter_fsc(cm, plane, tx_type.primary_tx, is_inter));

  if (plane == AVM_PLANE_U) {
    xd->eob_u_flag = eob ? 1 : 0;
  }
  if (plane == AVM_PLANE_Y || plane == AVM_PLANE_U) {
    const int pred_mode_ctx =
        (is_inter || xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
    avm_write_symbol(w, eob == 0,
                     ec_ctx->txb_skip_cdf[pred_mode_ctx][txs_ctx][txb_skip_ctx],
                     2);
  } else {
    avm_write_symbol(w, eob == 0, ec_ctx->v_txb_skip_cdf[txb_skip_ctx], 2);
  }

  if (eob == 0) {
    return 0;
  }
  int esc_eob = is_fsc ? bob_code : eob;
  const int dc_skip = (eob == 1) && !is_inter;
  code_eob(x, w, plane, tx_size, esc_eob);
  av2_write_tx_type(cm, xd, tx_type, tx_size, w, plane, esc_eob, dc_skip);
  if (plane == AVM_PLANE_U && is_cctx_allowed(cm, xd)) {
    const int skip_cctx = is_inter ? 0 : (eob == 1);
    CctxType cctx_type = av2_get_cctx_type(xd, blk_row, blk_col);
    if (eob > 0 && !skip_cctx) {
      av2_write_cctx_type(cm, xd, cctx_type, tx_size, w);
    }
  }
  return 1;
}

static void write_low_range(avm_writer *w, avm_cdf_prob *cdf, int level, int lf,
                            int enable_tcq) {
  if (enable_tcq) {
    int br = get_low_range(level, lf);
    for (int idx = 0; idx < COEFF_BASE_RANGE; idx += BR_CDF_SIZE - 1) {
      const int k = AVMMIN(br, BR_CDF_SIZE - 1);
      br -= k;
      avm_write_symbol(w, k, cdf, BR_CDF_SIZE);
      if (k < BR_CDF_SIZE - 1) break;
    }
  } else {
    const int base_range =
        level - 1 - (lf ? LF_NUM_BASE_LEVELS : NUM_BASE_LEVELS);
    for (int idx = 0; idx < COEFF_BASE_RANGE; idx += BR_CDF_SIZE - 1) {
      const int k = AVMMIN(base_range - idx, BR_CDF_SIZE - 1);
      avm_write_symbol(w, k, cdf, BR_CDF_SIZE);
      if (k < BR_CDF_SIZE - 1) break;
    }
  }
}

void av2_write_coeffs_txb_skip(const AV2_COMMON *const cm, MACROBLOCK *const x,
                               avm_writer *w, int blk_row, int blk_col,
                               int plane, int block, TX_SIZE tx_size) {
  MACROBLOCKD *xd = &x->e_mbd;
  const CB_COEFF_BUFFER *cb_coef_buff = x->cb_coef_buff;
  const uint16_t eob = av2_get_max_eob(tx_size);
  FRAME_CONTEXT *ec_ctx = xd->tile_ctx;
  const PLANE_TYPE plane_type = get_plane_type(plane);
  const TX_TYPE tx_type =
      av2_get_tx_type(xd, plane_type, blk_row, blk_col, tx_size,
                      is_reduced_tx_set_used(cm, plane_type));
  const int width = get_txb_wide(tx_size);
  const int height = get_txb_high(tx_size);
  uint8_t levels_buf[TX_PAD_2D];
  int8_t signs_buf[TX_PAD_2D];
  const tran_low_t *tcoeff_txb =
      cb_coef_buff->tcoeff[plane] + x->mbmi_ext_frame->cb_offset[plane];
  const tran_low_t *tcoeff = tcoeff_txb + BLOCK_OFFSET(block);
  av2_txb_init_levels_signs(tcoeff, width, height, levels_buf, signs_buf);
  uint8_t *const levels = set_levels(levels_buf, width);
  int8_t *const signs = set_signs(signs_buf, width);
  const SCAN_ORDER *const scan_order = get_scan(tx_size, tx_type.primary_tx);
  const int16_t *const scan = scan_order->scan;
  const int bwl = get_txb_bwl(tx_size);
  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  const int size_ctx = AVMMIN(txs_ctx, TX_16X16);

  DECLARE_ALIGNED(16, int8_t, coeff_contexts[MAX_TX_SQUARE]);
  const int txb_offset =
      x->mbmi_ext_frame->cb_offset[plane] / (TX_SIZE_W_MIN * TX_SIZE_H_MIN);
  const uint16_t *bob_txb = cb_coef_buff->bobs[plane] + txb_offset;
  const int bob_code = bob_txb[block];
  int bob = av2_get_max_eob(tx_size) - bob_code;
  av2_get_nz_map_contexts_skip(levels, scan, bob, eob, tx_size, coeff_contexts);
  for (int c = bob; c < eob; ++c) {
    const int pos = scan[c];
    const int coeff_ctx = coeff_contexts[pos];
    const tran_low_t v = tcoeff[pos];
    const tran_low_t level = abs(v);
    if (c == bob) {
      avm_write_symbol(w, AVMMIN(level, 3) - 1,
                       ec_ctx->coeff_base_bob_cdf[size_ctx][coeff_ctx], 3);
    } else {
      avm_write_symbol(w, AVMMIN(level, 3),
                       ec_ctx->coeff_base_cdf_idtx[size_ctx][coeff_ctx], 4);
    }
    if (level > NUM_BASE_LEVELS) {
      // level is above 1.
      const int br_ctx = get_br_ctx_skip(levels, pos, bwl);
      avm_cdf_prob *cdf = ec_ctx->coeff_br_cdf_idtx[size_ctx][br_ctx];
      write_low_range(w, cdf, level, 0, 0);
    }
  }

  int hr_level_avg = 0;
  // Loop to code all signs, bypass levels in the transform block
  for (int c = 0; c < eob; c++) {
    const int pos = scan[c];
    const tran_low_t v = tcoeff[pos];
    const tran_low_t level = abs(v);
    const int sign = (v < 0) ? 1 : 0;
    if (level) {
      int idtx_sign_ctx = get_sign_ctx_skip(signs, levels, pos, bwl);
      avm_write_symbol(w, sign, ec_ctx->idtx_sign_cdf[size_ctx][idtx_sign_ctx],
                       2);
      if (level > COEFF_BASE_RANGE + NUM_BASE_LEVELS) {
        int hr_level = level - COEFF_BASE_RANGE - 1 - NUM_BASE_LEVELS;
        write_adaptive_hr(w, hr_level, hr_level_avg);
        hr_level_avg = (hr_level_avg + hr_level) >> 1;
      }
    }
  }
}

static INLINE void write_coeff_hidden(avm_writer *w, TX_CLASS tx_class,
                                      const int16_t *scan, int bwl,
                                      uint8_t *levels, const int level,
                                      base_ph_cdf_arr base_cdf_ph) {
  const int q_index = (level >> 1);
  const int pos = scan[0];

  int ctx_id = get_base_ctx_ph(levels, pos, bwl, tx_class);
  avm_write_symbol(w, AVMMIN(q_index, 3), base_cdf_ph[ctx_id], 4);
}

static void write_high_range(avm_writer *w, int enable_tcq, int level, int lf,
                             int *hr_avg, int plane) {
  int max = lf ? (plane == 0 ? (COEFF_BASE_RANGE + LF_NUM_BASE_LEVELS)
                             : LF_NUM_BASE_LEVELS)
               : COEFF_BASE_RANGE + NUM_BASE_LEVELS;
  max -= enable_tcq ? 1 : 0;
  if (level > max) {
    int hr = 0;
    if (enable_tcq) {
      if (lf && (plane != 0)) {
        hr = get_high_range_uv(level, lf);
      } else {
        hr = get_high_range(level, lf);
      }
    } else {
      hr = level - max - 1;
    }
    int hr_level_avg = *hr_avg;
    write_adaptive_hr(w, hr, hr_level_avg);
    *hr_avg = (hr_level_avg + hr) >> 1;
  }
}

void av2_write_coeffs_txb(const AV2_COMMON *const cm, MACROBLOCK *const x,
                          avm_writer *w, int blk_row, int blk_col, int plane,
                          int block, TX_SIZE tx_size) {
  MACROBLOCKD *xd = &x->e_mbd;
  const CB_COEFF_BUFFER *cb_coef_buff = x->cb_coef_buff;
  const int txb_offset =
      x->mbmi_ext_frame->cb_offset[plane] / (TX_SIZE_W_MIN * TX_SIZE_H_MIN);
  const uint16_t *eob_txb = cb_coef_buff->eobs[plane] + txb_offset;
  const uint16_t eob = eob_txb[block];
  const uint8_t *entropy_ctx = cb_coef_buff->entropy_ctx[plane] + txb_offset;
  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  FRAME_CONTEXT *ec_ctx = xd->tile_ctx;
  if (!cm->features.coded_lossless) {
    // Assert only when LR is enabled.
    assert((eob == 0) == av2_get_txk_skip(cm, xd->mi_row, xd->mi_col,
                                          xd->tree_type,
                                          &xd->mi[0]->chroma_ref_info, plane,
                                          blk_row, blk_col));
  }
  if (eob == 0) return;

  const PLANE_TYPE plane_type = get_plane_type(plane);
  const TX_TYPE tx_type =
      av2_get_tx_type(xd, plane_type, blk_row, blk_col, tx_size,
                      is_reduced_tx_set_used(cm, plane_type));

  const TX_CLASS tx_class = tx_type_to_class[tx_type.primary_tx];
  const int tcq_mode =
      tcq_enable(cm->features.tcq_mode, xd->lossless[xd->mi[0]->segment_id],
                 plane, tx_class);

  // write sec_tx_type here
  // Only y plane's sec_tx_type is transmitted
  if ((plane == AVM_PLANE_Y) &&
      (is_inter_block(xd->mi[0], xd->tree_type)
           ? (eob > 3 && cm->seq_params.enable_inter_ist)
           : (eob != 1 && cm->seq_params.enable_ist &&
              !xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART]))) {
    av2_write_sec_tx_type(cm, xd, tx_type, tx_size, eob, w);
  }

  const tran_low_t *tcoeff_txb =
      cb_coef_buff->tcoeff[plane] + x->mbmi_ext_frame->cb_offset[plane];
  const tran_low_t *tcoeff = tcoeff_txb + BLOCK_OFFSET(block);

  if (eob == 1) {
    const tran_low_t v = tcoeff[0];
    const tran_low_t level = abs(v);
    const int sign = (v < 0) ? 1 : 0;
    if (plane > 0) {
      avm_write_symbol(w, AVMMIN(level, LF_BASE_SYMBOLS - 1) - 1,
                       ec_ctx->coeff_base_lf_eob_uv_cdf[0],
                       LF_BASE_SYMBOLS - 1);
      avm_write_literal(w, sign, 1);
    } else {
      avm_write_symbol(w, AVMMIN(level, LF_BASE_SYMBOLS - 1) - 1,
                       ec_ctx->coeff_base_lf_eob_cdf[txs_ctx][0],
                       LF_BASE_SYMBOLS - 1);
      if (level > LF_NUM_BASE_LEVELS) {
        const int br_ctx = get_br_ctx_lf_eob(0, tx_class);
        write_low_range(w, ec_ctx->coeff_br_lf_cdf[br_ctx], level, 1, tcq_mode);
      }
      const int dc_sign_ctx =
          (entropy_ctx[block] >> DC_SIGN_CTX_SHIFT) & DC_SIGN_CTX_MASK;
      avm_write_symbol(w, sign,
                       ec_ctx->dc_sign_cdf[PLANE_TYPE_Y][0][dc_sign_ctx], 2);
    }
    int hr_level_avg = 0;
    write_high_range(w, tcq_mode, level, 1, &hr_level_avg, plane);
    return;
  }

  const int width = get_txb_wide(tx_size);
  if (eob == 2 && tx_class == TX_CLASS_2D) {
    const int pos1 = width;
    const tran_low_t v1 = tcoeff[pos1];
    const tran_low_t level1 = abs(v1);
    const tran_low_t v0 = tcoeff[0];
    const tran_low_t level0 = abs(v0);
    int state = tcq_init_state(tcq_mode);
    const int coeff_ctx0 = (AVMMIN(level1, 5) + 1) >> 1;
    if (plane > 0) {
      avm_write_symbol(w, AVMMIN(level1, 3) - 1,
                       ec_ctx->coeff_base_eob_uv_cdf[1], 3);
      if (level1 > NUM_BASE_LEVELS) {
        write_low_range(w, ec_ctx->coeff_br_uv_cdf[0], level1, 0, tcq_mode);
      }
      avm_write_symbol(
          w, AVMMIN(level0, LF_BASE_SYMBOLS - 1),
          ec_ctx->coeff_base_lf_uv_cdf[coeff_ctx0 +
                                       (plane == AVM_PLANE_V ? 4 : 0)],
          LF_BASE_SYMBOLS);
    } else {
      avm_write_symbol(w, AVMMIN(level1, LF_BASE_SYMBOLS - 1) - 1,
                       ec_ctx->coeff_base_lf_eob_cdf[txs_ctx][1],
                       LF_BASE_SYMBOLS - 1);
      if (level1 > LF_NUM_BASE_LEVELS) {
        write_low_range(w, ec_ctx->coeff_br_lf_cdf[7], level1, 1, tcq_mode);
      }
      state = tcq_next_state(state, level1);
      const int q_i = tcq_quant(state);
      avm_write_symbol(w, AVMMIN(level0, LF_BASE_SYMBOLS - 1),
                       ec_ctx->coeff_base_lf_cdf[txs_ctx][coeff_ctx0][q_i],
                       LF_BASE_SYMBOLS);
      if (level0 > LF_NUM_BASE_LEVELS) {
        const int br_ctx0 =
            AVMMIN((AVMMIN(level1, MAX_VAL_BR_CTX) + 1) >> 1, 6);
        write_low_range(w, ec_ctx->coeff_br_lf_cdf[br_ctx0], level0, 1,
                        tcq_mode);
      }
    }
    int hr_level_avg = 0;
    avm_write_bit(w, (v1 < 0) ? 1 : 0);
    write_high_range(w, tcq_mode, level1, plane == AVM_PLANE_Y, &hr_level_avg,
                     plane);
    if (level0) {
      const int sign0 = (v0 < 0) ? 1 : 0;
      if (plane == AVM_PLANE_Y) {
        const int dc_sign_ctx =
            (entropy_ctx[block] >> DC_SIGN_CTX_SHIFT) & DC_SIGN_CTX_MASK;
        avm_write_symbol(w, sign0,
                         ec_ctx->dc_sign_cdf[PLANE_TYPE_Y][0][dc_sign_ctx], 2);
      } else {
        avm_write_literal(w, sign0, 1);
      }
      write_high_range(w, tcq_mode, level0, 1, &hr_level_avg, plane);
    }
    return;
  }

  const int height = get_txb_high(tx_size);
  const int bwl = get_txb_bwl(tx_size);
  const SCAN_ORDER *const scan_order = get_scan(tx_size, tx_type.primary_tx);
  const int16_t *const scan = scan_order->scan;
  uint8_t levels_buf[TX_PAD_2D];
  uint8_t *const levels = set_levels(levels_buf, width);
  const int init_h4 =
      get_active_txb_height4(scan, eob, bwl, width, height, tx_class);
  av2_txb_init_levels(tcoeff, width, init_h4, levels);
  DECLARE_ALIGNED(16, int8_t, coeff_contexts[MAX_TX_SQUARE]);
  av2_get_nz_map_contexts(levels, scan, eob, tx_size, tx_class, coeff_contexts,
                          plane);

  bool enable_parity_hiding =
      cm->features.allow_parity_hiding &&
      !xd->lossless[xd->mi[0]->segment_id] && plane == PLANE_TYPE_Y &&
      ph_allowed_tx_types[tx_type.primary_tx] && (eob > PHTHRESH);

  int state = tcq_init_state(tcq_mode);
  // Loop to code AC coefficient magnitudes
  for (int c = eob - 1; c > 0; --c) {
    const int pos = scan[c];
    const int coeff_ctx = coeff_contexts[pos];
    const tran_low_t v = tcoeff[pos];
    const tran_low_t level = abs(v);
    int q_i = tcq_quant(state);

    if (c == eob - 1) {
      const int row = pos >> bwl;
      const int col = pos - (row << bwl);
      int limits = get_lf_limits(row, col, tx_class, plane);
      if (plane > 0) {
        if (limits) {
          avm_write_symbol(w, AVMMIN(level, LF_BASE_SYMBOLS - 1) - 1,
                           ec_ctx->coeff_base_lf_eob_uv_cdf[coeff_ctx],
                           LF_BASE_SYMBOLS - 1);
        } else {
          avm_write_symbol(w, AVMMIN(level, 3) - 1,
                           ec_ctx->coeff_base_eob_uv_cdf[coeff_ctx], 3);
        }
      } else {
        if (limits) {
          avm_write_symbol(w, AVMMIN(level, LF_BASE_SYMBOLS - 1) - 1,
                           ec_ctx->coeff_base_lf_eob_cdf[txs_ctx][coeff_ctx],
                           LF_BASE_SYMBOLS - 1);
        } else {
          avm_write_symbol(w, AVMMIN(level, 3) - 1,
                           ec_ctx->coeff_base_eob_cdf[txs_ctx][coeff_ctx], 3);
        }
      }
    } else {
      const int row = pos >> bwl;
      const int col = pos - (row << bwl);
      int limits = get_lf_limits(row, col, tx_class, plane);
      if (plane > 0) {
        if (limits) {
          avm_write_symbol(w, AVMMIN(level, LF_BASE_SYMBOLS - 1),
                           ec_ctx->coeff_base_lf_uv_cdf[coeff_ctx],
                           LF_BASE_SYMBOLS);
        } else {
          avm_write_symbol(w, AVMMIN(level, 3),
                           ec_ctx->coeff_base_uv_cdf[coeff_ctx], 4);
        }
      } else {
        if (limits) {
          avm_write_symbol(w, AVMMIN(level, LF_BASE_SYMBOLS - 1),
                           ec_ctx->coeff_base_lf_cdf[txs_ctx][coeff_ctx][q_i],
                           LF_BASE_SYMBOLS);
        } else {
          avm_write_symbol(w, AVMMIN(level, 3),
                           ec_ctx->coeff_base_cdf[txs_ctx][coeff_ctx][q_i], 4);
        }
      }
    }

    const int row = pos >> bwl;
    const int col = pos - (row << bwl);
    int limits = get_lf_limits(row, col, tx_class, plane);
    if (plane > 0) {
      if (!limits) {
        if (level > NUM_BASE_LEVELS) {
          const int br_ctx = get_br_ctx_chroma(levels, pos, bwl, tx_class);
          avm_cdf_prob *cdf = ec_ctx->coeff_br_uv_cdf[br_ctx];
          write_low_range(w, cdf, level, 0, tcq_mode);
        }
      }
    } else {
      if (limits) {
        if (level > LF_NUM_BASE_LEVELS) {
          const int br_ctx = get_br_lf_ctx(levels, pos, bwl, tx_class);
          avm_cdf_prob *cdf = ec_ctx->coeff_br_lf_cdf[br_ctx];
          write_low_range(w, cdf, level, 1, tcq_mode);
        }
      } else {
        if (level > NUM_BASE_LEVELS) {
          const int br_ctx = get_br_ctx(levels, pos, bwl, tx_class);
          avm_cdf_prob *cdf = ec_ctx->coeff_br_cdf[br_ctx];
          write_low_range(w, cdf, level, 0, tcq_mode);
        }
      }
    }
    state = tcq_next_state(state, level);
  }

  // Code DC coefficient magnitude
  int num_nz = 0;
  bool is_hidden = false;
  if (enable_parity_hiding) {
    for (int c = eob - 1; c > 0; --c) {
      const int pos = scan[c];
      num_nz += !!tcoeff[pos];
      if (num_nz >= PHTHRESH) break;
    }
    is_hidden = num_nz >= PHTHRESH;
  }
  if (is_hidden) {
    const int pos = scan[0];
    const tran_low_t v = tcoeff[pos];
    const tran_low_t level = abs(v);
    write_coeff_hidden(w, tx_class, scan, bwl, levels, level,
                       ec_ctx->coeff_base_ph_cdf);
  } else {
    const int c = 0;
    const int pos = scan[c];
    const int coeff_ctx = coeff_contexts[pos];
    const tran_low_t v = tcoeff[pos];
    const tran_low_t level = abs(v);
    int q_i = tcq_quant(state);

    if (plane > 0) {
      if (c == eob - 1) {
        const int row = pos >> bwl;
        const int col = pos - (row << bwl);
        int limits = get_lf_limits(row, col, tx_class, plane);
        if (limits) {
          avm_write_symbol(w, AVMMIN(level, LF_BASE_SYMBOLS - 1) - 1,
                           ec_ctx->coeff_base_lf_eob_uv_cdf[coeff_ctx],
                           LF_BASE_SYMBOLS - 1);
        } else {
          avm_write_symbol(w, AVMMIN(level, 3) - 1,
                           ec_ctx->coeff_base_eob_uv_cdf[coeff_ctx], 3);
        }
      } else {
        const int row = pos >> bwl;
        const int col = pos - (row << bwl);
        int limits = get_lf_limits(row, col, tx_class, plane);
        if (limits) {
          avm_write_symbol(w, AVMMIN(level, LF_BASE_SYMBOLS - 1),
                           ec_ctx->coeff_base_lf_uv_cdf[coeff_ctx],
                           LF_BASE_SYMBOLS);
        } else {
          avm_write_symbol(w, AVMMIN(level, 3),
                           ec_ctx->coeff_base_uv_cdf[coeff_ctx], 4);
        }
      }
    } else {
      if (c == eob - 1) {
        const int row = pos >> bwl;
        const int col = pos - (row << bwl);
        int limits = get_lf_limits(row, col, tx_class, plane);
        if (limits) {
          avm_write_symbol(w, AVMMIN(level, LF_BASE_SYMBOLS - 1) - 1,
                           ec_ctx->coeff_base_lf_eob_cdf[txs_ctx][coeff_ctx],
                           LF_BASE_SYMBOLS - 1);
        } else {
          avm_write_symbol(w, AVMMIN(level, 3) - 1,
                           ec_ctx->coeff_base_eob_cdf[txs_ctx][coeff_ctx], 3);
        }
      } else {
        const int row = pos >> bwl;
        const int col = pos - (row << bwl);
        int limits = get_lf_limits(row, col, tx_class, plane);
        if (limits) {
          avm_write_symbol(w, AVMMIN(level, LF_BASE_SYMBOLS - 1),
                           ec_ctx->coeff_base_lf_cdf[txs_ctx][coeff_ctx][q_i],
                           LF_BASE_SYMBOLS);
        } else {
          avm_write_symbol(w, AVMMIN(level, 3),
                           ec_ctx->coeff_base_cdf[txs_ctx][coeff_ctx][q_i], 4);
        }
      }
    }

    const int row = pos >> bwl;
    const int col = pos - (row << bwl);
    int limits = get_lf_limits(row, col, tx_class, plane);
    if (plane > 0) {
      if (!limits) {
        if (level > NUM_BASE_LEVELS) {
          const int br_ctx = get_br_ctx_chroma(levels, pos, bwl, tx_class);
          avm_cdf_prob *cdf = ec_ctx->coeff_br_uv_cdf[br_ctx];
          write_low_range(w, cdf, level, 0, tcq_mode);
        }
      }
    } else {
      if (limits) {
        if (level > LF_NUM_BASE_LEVELS) {
          const int br_ctx = get_br_lf_ctx(levels, pos, bwl, tx_class);
          avm_cdf_prob *cdf = ec_ctx->coeff_br_lf_cdf[br_ctx];
          write_low_range(w, cdf, level, 1, tcq_mode);
        }
      } else {
        if (level > NUM_BASE_LEVELS) {
          const int br_ctx = get_br_ctx(levels, pos, bwl, tx_class);
          avm_cdf_prob *cdf = ec_ctx->coeff_br_cdf[br_ctx];
          write_low_range(w, cdf, level, 0, tcq_mode);
        }
      }
    }
  }

  int hr_level_avg = 0;
  // Loop to code all signs in the transform block,
  // starting with the sign of DC (if applicable)
  for (int c = eob - 1; c >= 0; --c) {
    const tran_low_t v = tcoeff[scan[c]];
    const tran_low_t level = abs(v);
    const int sign = (v < 0) ? 1 : 0;
    if (level) {
      const int pos = scan[c];
      const int row = pos >> bwl;
      const int col = pos - (row << bwl);
      const bool dc_2dtx = (c == 0);
      const bool dc_hor = (col == 0) && tx_class == TX_CLASS_HORIZ;
      const bool dc_ver = (row == 0) && tx_class == TX_CLASS_VERT;
      if (dc_2dtx || dc_hor || dc_ver) {
        if (plane == AVM_PLANE_Y) {
          const int dc_sign_ctx =
              dc_2dtx
                  ? (entropy_ctx[block] >> DC_SIGN_CTX_SHIFT) & DC_SIGN_CTX_MASK
                  : 0;
          avm_write_symbol(
              w, sign,
              ec_ctx->dc_sign_cdf[plane_type][is_hidden ? 1 : 0][dc_sign_ctx],
              2);
        } else {
          avm_write_literal(w, sign, 1);
        }
      } else {
        avm_write_bit(w, sign);
      }
      if (is_hidden && c == 0) {
        int q_index = level >> 1;
        if (q_index > NUM_BASE_LEVELS) {
          int hr_level = q_index - 1 - NUM_BASE_LEVELS;
          write_adaptive_hr(w, hr_level, hr_level_avg >> 1);
          hr_level_avg = (hr_level_avg + hr_level) >> 1;
        }
      } else {
        int limits = get_lf_limits(row, col, tx_class, plane);
        write_high_range(w, tcq_mode, level, limits, &hr_level_avg, plane);
      }
    }
  }
}

void av2_write_intra_coeffs_mb(const AV2_COMMON *const cm, MACROBLOCK *x,
                               avm_writer *w, BLOCK_SIZE bsize) {
  MACROBLOCKD *xd = &x->e_mbd;
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  int block[MAX_MB_PLANE] = { 0 };
  int row, col;
  assert(bsize == get_plane_block_size(bsize, xd->plane[0].subsampling_x,
                                       xd->plane[0].subsampling_y));
  const int max_blocks_wide = max_block_wide(xd, bsize, 0);
  const int max_blocks_high = max_block_high(xd, bsize, 0);
  const BLOCK_SIZE max_unit_bsize = BLOCK_64X64;
  int mu_blocks_wide = mi_size_wide[max_unit_bsize];
  int mu_blocks_high = mi_size_high[max_unit_bsize];
  mu_blocks_wide = AVMMIN(max_blocks_wide, mu_blocks_wide);
  mu_blocks_high = AVMMIN(max_blocks_high, mu_blocks_high);

  const int mu128_wide = mi_size_wide[BLOCK_128X128];
  const int mu128_high = mi_size_high[BLOCK_128X128];
  // Loop through each 128x128 block within the current coding block
  for (int row128 = 0; row128 < max_blocks_high; row128 += mu128_high) {
    for (int col128 = 0; col128 < max_blocks_wide; col128 += mu128_wide) {
      // Loop through each 64x64 block within the current 128x128 block
      for (row = row128; row < AVMMIN(row128 + mu128_high, max_blocks_high);
           row += mu_blocks_high) {
        for (col = col128; col < AVMMIN(col128 + mu128_wide, max_blocks_wide);
             col += mu_blocks_wide) {
          const int plane_start = get_partition_plane_start(xd->tree_type);
          const int plane_end =
              get_partition_plane_end(xd->tree_type, av2_num_planes(cm));
          for (int plane = plane_start; plane < plane_end; ++plane) {
            if (plane == AVM_PLANE_Y && !xd->lossless[mbmi->segment_id]) {
              const struct macroblockd_plane *const pd = &xd->plane[plane];
              const int ss_x = pd->subsampling_x;
              const int ss_y = pd->subsampling_y;
              const BLOCK_SIZE plane_bsize =
                  get_mb_plane_block_size(xd, mbmi, plane, ss_x, ss_y);
              const int plane_unit_height =
                  get_plane_tx_unit_height(xd, plane_bsize, plane, row, ss_y);
              const int plane_unit_width =
                  get_plane_tx_unit_width(xd, plane_bsize, plane, col, ss_x);

              const TX_SIZE max_tx_size = max_txsize_rect_lookup[plane_bsize];
              TXB_POS_INFO txb_pos;
              TX_SIZE sub_txs[MAX_TX_PARTITIONS];
              get_tx_partition_sizes(mbmi->tx_partition_type[0], max_tx_size,
                                     &txb_pos, sub_txs, xd->error_info);
              for (int txb_idx = 0; txb_idx < txb_pos.n_partitions; ++txb_idx) {
                TX_SIZE tx_size = sub_txs[txb_idx];
                const int stepr = tx_size_high_unit[tx_size];
                const int stepc = tx_size_wide_unit[tx_size];
                const int step = stepr * stepc;
                int blk_row = row + txb_pos.row_offset[txb_idx];
                int blk_col = col + txb_pos.col_offset[txb_idx];
                xd->mi[0]->txb_idx = txb_idx;
                if (blk_row >= plane_unit_height || blk_col >= plane_unit_width)
                  continue;

                const int code_rest = av2_write_sig_txtype(
                    cm, x, w, blk_row, blk_col, plane, block[plane], tx_size);
                const TX_TYPE tx_type = av2_get_tx_type(
                    xd, get_plane_type(plane), blk_row, blk_col, tx_size,
                    is_reduced_tx_set_used(cm, get_plane_type(plane)));
                if (code_rest) {
                  if (((cm->seq_params.enable_fsc &&
                        mbmi->fsc_mode[xd->tree_type == CHROMA_PART] &&
                        tx_type.primary_tx == IDTX && plane == PLANE_TYPE_Y) ||
                       use_inter_fsc(cm, plane, tx_type.primary_tx,
                                     is_inter))) {
                    av2_write_coeffs_txb_skip(cm, x, w, blk_row, blk_col, plane,
                                              block[plane], tx_size);
                  } else {
                    av2_write_coeffs_txb(cm, x, w, blk_row, blk_col, plane,
                                         block[plane], tx_size);
                  }
                }
                block[plane] += step;
              }
            } else {
              if (plane && !xd->is_chroma_ref) break;
              if (plane == AVM_PLANE_U && is_cctx_allowed(cm, xd)) continue;
              const TX_SIZE tx_size = av2_get_tx_size(plane, xd);
              const int stepr = tx_size_high_unit[tx_size];
              const int stepc = tx_size_wide_unit[tx_size];
              const int step = stepr * stepc;
              const struct macroblockd_plane *const pd = &xd->plane[plane];
              const int ss_x = pd->subsampling_x;
              const int ss_y = pd->subsampling_y;
              const BLOCK_SIZE plane_bsize =
                  get_mb_plane_block_size(xd, mbmi, plane, ss_x, ss_y);
              const int plane_unit_height =
                  get_plane_tx_unit_height(xd, plane_bsize, plane, row, ss_y);
              const int plane_unit_width =
                  get_plane_tx_unit_width(xd, plane_bsize, plane, col, ss_x);

              const bool lossless = xd->lossless[mbmi->segment_id];
              if (plane != AVM_PLANE_Y && !lossless &&
                  ((ss_x && (col & 16)) || (ss_y && (row & 16)))) {
                continue;
              }

              for (int blk_row = row >> ss_y; blk_row < plane_unit_height;
                   blk_row += stepr) {
                for (int blk_col = col >> ss_x; blk_col < plane_unit_width;
                     blk_col += stepc) {
                  // Loop order for the two chroma planes is changed for CCTX
                  // because the transform information for both planes are
                  // needed at once at the decoder side.
                  if (plane == AVM_PLANE_V && is_cctx_allowed(cm, xd)) {
                    const int code_rest = av2_write_sig_txtype(
                        cm, x, w, blk_row, blk_col, AVM_PLANE_U,
                        block[AVM_PLANE_U], tx_size);
                    if (code_rest)
                      av2_write_coeffs_txb(cm, x, w, blk_row, blk_col,
                                           AVM_PLANE_U, block[AVM_PLANE_U],
                                           tx_size);
                    block[AVM_PLANE_U] += step;
                  }

                  const int code_rest = av2_write_sig_txtype(
                      cm, x, w, blk_row, blk_col, plane, block[plane], tx_size);
                  const TX_TYPE tx_type = av2_get_tx_type(
                      xd, get_plane_type(plane), blk_row, blk_col, tx_size,
                      is_reduced_tx_set_used(cm, get_plane_type(plane)));
                  if (code_rest) {
                    if (((cm->seq_params.enable_fsc &&
                          mbmi->fsc_mode[xd->tree_type == CHROMA_PART] &&
                          tx_type.primary_tx == IDTX &&
                          plane == PLANE_TYPE_Y) ||
                         use_inter_fsc(cm, plane, tx_type.primary_tx,
                                       is_inter))) {
                      av2_write_coeffs_txb_skip(cm, x, w, blk_row, blk_col,
                                                plane, block[plane], tx_size);
                    } else {
                      av2_write_coeffs_txb(cm, x, w, blk_row, blk_col, plane,
                                           block[plane], tx_size);
                    }
                  }
                  block[plane] += step;
                }
              }
            }
          }
        }
      }
    }
  }
}

int get_cctx_type_cost(const AV2_COMMON *cm, const MACROBLOCK *x,
                       const MACROBLOCKD *xd, int plane, TX_SIZE tx_size,
                       int block, CctxType cctx_type) {
  const int skip_cctx = is_inter_block(xd->mi[0], xd->tree_type)
                            ? 0
                            : (x->plane[plane].eobs[block] == 1);
  if (plane == AVM_PLANE_U && x->plane[plane].eobs[block] &&
      is_cctx_allowed(cm, xd) && !skip_cctx) {
    (void)tx_size;
    return x->mode_costs.cctx_type_cost[cctx_type];
  } else {
    return 0;
  }
}

// This function gets the estimated bit cost for a 'secondary tx set'
static int get_sec_tx_set_cost(const MACROBLOCK *x, const MACROBLOCKD *xd,
                               const MB_MODE_INFO *mbmi, TX_SIZE tx_size,
                               TX_TYPE tx_type) {
  assert(av2_tx_type_in_range(tx_type.primary_tx, tx_type.sec_tx,
                              tx_type.sec_set, tx_size_wide[tx_size],
                              tx_size_high[tx_size]));
  uint8_t stx_set_flag = tx_type.sec_set;
  if (tx_type.primary_tx == ADST_ADST) stx_set_flag -= IST_SET_SIZE;
  uint8_t intra_mode = get_intra_mode(mbmi, PLANE_TYPE_Y);
  if (!is_inter_block(mbmi, xd->tree_type) && tx_size_wide[tx_size] >= 8 &&
      tx_size_high[tx_size] >= 8 && tx_type.primary_tx == ADST_ADST) {
    return x->mode_costs.most_probable_stx_set_flag_cost_ADST_ADST
        [most_probable_stx_mapping_ADST_ADST[intra_mode][stx_set_flag]];
  } else {
    return x->mode_costs.most_probable_stx_set_flag_cost
        [most_probable_stx_mapping[intra_mode][stx_set_flag]];
  }
}

// TODO(angiebird): use this function whenever it's possible
int get_tx_type_cost(const MACROBLOCK *x, const MACROBLOCKD *xd, int plane,
                     TX_SIZE tx_size, TX_TYPE tx_type, int reduced_tx_set_used,
                     int eob, int bob_code, int is_fsc) {
  if (plane > 0) return 0;

  const TX_SIZE square_tx_size = txsize_sqr_map[tx_size];

  const MB_MODE_INFO *mbmi = xd->mi[0];
  if (mbmi->fsc_mode[xd->tree_type == CHROMA_PART] &&
      !is_inter_block(mbmi, xd->tree_type) && plane == PLANE_TYPE_Y) {
    return 0;
  }
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const TX_SIZE tx_size_sqr_up = txsize_sqr_up_map[tx_size];
  if (xd->lossless[xd->mi[0]->segment_id]) {
    if (is_inter && tx_size == TX_4X4) {
      int lossless_inter_tx_type = tx_type.primary_tx == IDTX;
      return x->mode_costs.lossless_inter_tx_type_cost[lossless_inter_tx_type];
    }
  }
  if (get_ext_tx_types(tx_size, is_inter, reduced_tx_set_used) > 1 &&
      !xd->lossless[xd->mi[0]->segment_id]) {
    const int ext_tx_set =
        get_ext_tx_set(tx_size, is_inter, reduced_tx_set_used);
    if (is_inter) {
      if (ext_tx_set > 0) {
        const int esc_eob = is_fsc ? bob_code : eob;
        const int eob_tx_ctx =
            get_lp2tx_ctx(tx_size, get_txb_bwl(tx_size), esc_eob);
        const TxSetType tx_set_type =
            av2_get_ext_tx_set_type(tx_size, is_inter, reduced_tx_set_used);
        int tx_type_cost = 0;
        if (tx_set_type != EXT_TX_SET_LONG_SIDE_64 &&
            tx_set_type != EXT_TX_SET_LONG_SIDE_32) {
          int tx_type_idx = av2_ext_tx_ind[tx_set_type][tx_type.primary_tx];
          if (ext_tx_set == 1 || ext_tx_set == 2) {
            int tx_set = tx_type_idx < INTER_TX_TYPE_INDEX_COUNT ? 0 : 1;
            tx_type_cost +=
                x->mode_costs.inter_tx_type_set_cost[ext_tx_set - 1][eob_tx_ctx]
                                                    [square_tx_size][tx_set];
            if (tx_set == 0) {
              tx_type_cost +=
                  x->mode_costs.inter_tx_type_idx_cost[ext_tx_set - 1]
                                                      [eob_tx_ctx][tx_type_idx];
            } else {
              tx_type_cost +=
                  ((ext_tx_set == 1)
                       ? x->mode_costs.inter_tx_type_offset_1_cost
                             [eob_tx_ctx]
                             [tx_type_idx - INTER_TX_TYPE_INDEX_COUNT]
                       : x->mode_costs.inter_tx_type_offset_2_cost
                             [eob_tx_ctx]
                             [tx_type_idx - INTER_TX_TYPE_INDEX_COUNT]);
            }
          } else {
            tx_type_cost =
                x->mode_costs
                    .inter_tx_type_costs[ext_tx_set][eob_tx_ctx][square_tx_size]
                                        [tx_type.primary_tx];
          }
        } else {
          bool is_long_side_dct = is_dct_type(tx_size, tx_type.primary_tx);
          if (tx_size_sqr_up == TX_32X32) {
            tx_type_cost +=
                x->mode_costs.tx_ext_32_costs[is_inter][is_long_side_dct];
          }

          int tx_idx_for_large_txfm = get_idx_from_txtype_for_large_txfm(
              tx_set_type, tx_type.primary_tx,
              is_long_side_dct);  // 0: DCT_DCT, 1: ADST, 2: FLIPADST, // 3:
                                  // Identity
          tx_type_cost +=
              x->mode_costs
                  .inter_ext_tx_short_side_costs[eob_tx_ctx][square_tx_size]
                                                [tx_idx_for_large_txfm];
        }

        if (xd->enable_ist &&
            block_signals_sec_tx_type(xd, tx_size, tx_type.primary_tx, eob)) {
          tx_type_cost +=
              x->mode_costs
                  .stx_flag_cost[is_inter][square_tx_size][tx_type.sec_tx];
        }
        return tx_type_cost;
      }
    } else {
      if (reduced_tx_set_used == 2) {
        return 0;
      }
      if (ext_tx_set > 0) {
        PREDICTION_MODE intra_dir;
        intra_dir = get_intra_mode(mbmi, AVM_PLANE_Y);
        int tx_type_cost = 0;
        if (eob != 1) {
          const TxSetType tx_set_type =
              av2_get_ext_tx_set_type(tx_size, is_inter, reduced_tx_set_used);
          const int size_info = av2_size_class[tx_size];
          const int tx_type_idx = av2_tx_type_to_idx(
              tx_type.primary_tx, tx_set_type, intra_dir, size_info);
          if (tx_set_type != EXT_TX_SET_LONG_SIDE_64 &&
              tx_set_type != EXT_TX_SET_LONG_SIDE_32) {
            tx_type_cost +=
                x->mode_costs.intra_tx_type_costs[ext_tx_set +
                                                  (reduced_tx_set_used ? 1 : 0)]
                                                 [square_tx_size][tx_type_idx];
          } else {
            bool is_long_side_dct = is_dct_type(tx_size, tx_type.primary_tx);
            if (tx_size_sqr_up == TX_32X32) {
              tx_type_cost +=
                  x->mode_costs.tx_ext_32_costs[is_inter][is_long_side_dct];
            }

            int tx_idx_for_large_txfm = get_idx_from_txtype_for_large_txfm(
                tx_set_type, tx_type.primary_tx,
                is_long_side_dct);  // 0: DCT_DCT, 1: ADST, 2: FLIPADST, // 3:
                                    // Identity
            tx_type_cost +=
                x->mode_costs
                    .intra_ext_tx_short_side_costs[square_tx_size]
                                                  [tx_idx_for_large_txfm];
          }
        } else {
          return tx_type_cost;
        }

        if (xd->enable_ist &&
            block_signals_sec_tx_type(xd, tx_size, tx_type.primary_tx, eob)) {
          tx_type_cost +=
              x->mode_costs
                  .stx_flag_cost[is_inter][square_tx_size][tx_type.sec_tx];
          if (tx_type.sec_tx > 0)
            tx_type_cost += get_sec_tx_set_cost(x, xd, mbmi, tx_size, tx_type);
        }
        return tx_type_cost;
      }
    }
  } else if (!xd->lossless[xd->mi[0]->segment_id]) {
    if (xd->enable_ist &&
        block_signals_sec_tx_type(xd, tx_size, tx_type.primary_tx, eob)) {
      int tx_type_cost =
          x->mode_costs.stx_flag_cost[is_inter][square_tx_size][tx_type.sec_tx];
      if (tx_type.sec_tx > 0 && !is_inter)
        tx_type_cost += get_sec_tx_set_cost(x, xd, mbmi, tx_size, tx_type);
      return tx_type_cost;
    }
  }
  return 0;
}

static AVM_FORCE_INLINE int get_skip_nz_sign_br_cost(
    const LV_MAP_COEFF_COST *coeff_costs, int coeff_ctx, tran_low_t v, int pos,
    int bwl, const uint8_t *levels, const int8_t *signs, bool is_bob,
    int *hr_level_avg) {
  if (!is_bob && !v) return coeff_costs->idtx_base_cost[coeff_ctx][0];
  const int level = abs(v);
  int cost = is_bob
                 ? coeff_costs->base_bob_cost[coeff_ctx][AVMMIN(level, 3) - 1]
                 : coeff_costs->idtx_base_cost[coeff_ctx][AVMMIN(level, 3)];
  if (!is_bob || v) {
    const int idtx_sign_ctx = get_sign_ctx_skip(signs, levels, pos, bwl);
    cost += coeff_costs->idtx_sign_cost[idtx_sign_ctx][v < 0];
    if (level > NUM_BASE_LEVELS) {
      const int ctx = get_br_ctx_skip(levels, pos, bwl);
      int hr_level = 0;
      cost += get_br_cost(level, coeff_costs->lps_cost_skip[ctx], *hr_level_avg,
                          &hr_level);
      *hr_level_avg = (*hr_level_avg + hr_level) >> 1;
    }
  }
  return cost;
}

static AVM_FORCE_INLINE const int *get_base_cost_ptr(
    const LV_MAP_COEFF_COST *txb_costs, int plane, int limits, int coeff_ctx) {
  if (plane > 0) {
    return limits ? txb_costs->base_lf_cost_uv[coeff_ctx]
                  : txb_costs->base_cost_uv[coeff_ctx];
  }
  return limits ? txb_costs->base_lf_cost[coeff_ctx][0]
                : txb_costs->base_cost[coeff_ctx][0];
}

static AVM_FORCE_INLINE int get_coeff_sign_cost(
    int plane, int ci, int sign, int bwl, TX_CLASS tx_class, int dc_sign_ctx,
    int dc_ph_group, const LV_MAP_COEFF_COST *coeff_costs) {
  if (plane == AVM_PLANE_Y) {
    if (ci == 0) {
      return coeff_costs->dc_sign_cost[dc_ph_group][dc_sign_ctx][sign];
    }
    if (tx_class != TX_CLASS_2D &&
        ((tx_class == TX_CLASS_HORIZ && (ci & ((1 << bwl) - 1)) == 0) ||
         (tx_class == TX_CLASS_VERT && (ci >> bwl) == 0))) {
      return coeff_costs->dc_sign_cost[dc_ph_group][0][sign];
    }
  }
  return av2_cost_literal(1);
}

static AVM_NOINLINE int warehouse_efficients_txb_skip(
    const AV2_COMMON *cm, const MACROBLOCK *x, const int plane, const int block,
    const TX_SIZE tx_size, const TXB_CTX *const txb_ctx,
    const struct macroblock_plane *p, const int eob,
    const LV_MAP_COEFF_COST *const coeff_costs, const MACROBLOCKD *const xd,
    const TX_TYPE tx_type, const CctxType cctx_type, int reduced_tx_set_used) {
  const tran_low_t *const qcoeff = p->qcoeff + BLOCK_OFFSET(block);
  const int txb_skip_ctx = txb_ctx->txb_skip_ctx;
  const int bwl = get_txb_bwl(tx_size);
  const int width = get_txb_wide(tx_size);
  const int height = get_txb_high(tx_size);
  const SCAN_ORDER *const scan_order = get_scan(tx_size, tx_type.primary_tx);
  const int16_t *const scan = scan_order->scan;
  uint8_t levels_buf[TX_PAD_2D];
  uint8_t *const levels = set_levels(levels_buf, width);
  const MB_MODE_INFO *mbmi = xd->mi[0];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int pred_mode_ctx =
      (is_inter || xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
  int cost = coeff_costs->txb_skip_cost[pred_mode_ctx][txb_skip_ctx][0];
  int8_t signs_buf[TX_PAD_2D];
  int8_t *const signs = set_signs(signs_buf, width);
  av2_txb_init_levels_signs(qcoeff, width, height, levels_buf, signs_buf);
  const int bob_code = p->bobs[block];
  const int bob = av2_get_max_eob(tx_size) - bob_code;
  const int is_fsc = ((cm->seq_params.enable_fsc &&
                       xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] &&
                       plane == PLANE_TYPE_Y) ||
                      use_inter_fsc(cm, plane, tx_type.primary_tx, is_inter));
  cost += get_tx_type_cost(x, xd, plane, tx_size, tx_type, reduced_tx_set_used,
                           eob, bob_code, is_fsc);

  const int eob_multi_size = txsize_log2_minus4[tx_size];
  const LV_MAP_EOB_COST *const eob_costs =
      &x->coeff_costs.eob_costs[eob_multi_size][PLANE_TYPE_Y];
  cost += get_eob_cost(bob_code, eob_costs, coeff_costs, is_inter, tx_size);

  cost += get_cctx_type_cost(cm, x, xd, plane, tx_size, block, cctx_type);
  DECLARE_ALIGNED(16, int8_t, coeff_contexts[MAX_TX_SQUARE]);
  av2_get_nz_map_contexts_skip(levels, scan, bob, eob, tx_size, coeff_contexts);

  int hr_level_avg = 0;
  if (bob < eob) {
    const int pos = scan[bob];
    cost += get_skip_nz_sign_br_cost(coeff_costs, coeff_contexts[pos],
                                     qcoeff[pos], pos, bwl, levels, signs,
                                     /*is_bob=*/true, &hr_level_avg);
    for (int c = bob + 1; c < eob; ++c) {
      const int cpos = scan[c];
      cost += get_skip_nz_sign_br_cost(coeff_costs, coeff_contexts[cpos],
                                       qcoeff[cpos], cpos, bwl, levels, signs,
                                       /*is_bob=*/false, &hr_level_avg);
    }
  }
  return cost;
}

static AVM_FORCE_INLINE int get_coeff_cost(
    const tran_low_t qcoeff, int pos, int coeff_ctx, int bwl, TX_CLASS tx_class,
    int plane, int limits, bool is_eob, bool is_dc, int dc_sign_ctx,
    int dc_ph_group, const uint8_t *levels,
    const LV_MAP_COEFF_COST *coeff_costs, int *hr_level_avg) {
  if (!qcoeff) {
    assert(!is_eob);
    return get_base_cost_ptr(coeff_costs, plane, limits, coeff_ctx)[0];
  }
  const int sign = AVMSIGN(qcoeff);
  const int level = (qcoeff ^ sign) - sign;
  const int lf_idx = AVMMIN(level, LF_BASE_SYMBOLS - 1) - (is_eob ? 1 : 0);
  const int base_idx = AVMMIN(level, 3) - (is_eob ? 1 : 0);
  int cost;
  if (is_eob) {
    if (plane != AVM_PLANE_Y) {
      cost = limits ? coeff_costs->base_lf_eob_cost_uv[coeff_ctx][lf_idx]
                    : coeff_costs->base_eob_cost_uv[coeff_ctx][base_idx];
    } else {
      cost = limits ? coeff_costs->base_lf_eob_cost[coeff_ctx][lf_idx]
                    : coeff_costs->base_eob_cost[coeff_ctx][base_idx];
    }
  } else {
    cost = get_base_cost_ptr(coeff_costs, plane, limits,
                             coeff_ctx)[limits ? lf_idx : base_idx];
  }
  cost += get_coeff_sign_cost(plane, is_dc ? 0 : pos, qcoeff < 0, bwl, tx_class,
                              dc_sign_ctx, dc_ph_group, coeff_costs);
  const int hr_ctx = is_eob ? 0 : *hr_level_avg;
  if (plane != AVM_PLANE_Y) {
    if (limits) {
      if (level > LF_NUM_BASE_LEVELS) {
        int hr_level = 0;
        cost += get_br_lf_cost_uv(level, hr_ctx, &hr_level);
        *hr_level_avg = (hr_ctx + hr_level) >> 1;
      }
    } else if (level > NUM_BASE_LEVELS) {
      const int ctx =
          is_eob ? 0 : get_br_ctx_chroma(levels, pos, bwl, tx_class);
      int hr_level = 0;
      cost +=
          get_br_cost(level, coeff_costs->lps_cost_uv[ctx], hr_ctx, &hr_level);
      *hr_level_avg = (hr_ctx + hr_level) >> 1;
    }
  } else {
    if (limits) {
      if (level > LF_NUM_BASE_LEVELS) {
        const int ctx = is_eob ? get_br_ctx_lf_eob(pos, tx_class)
                               : get_br_lf_ctx(levels, pos, bwl, tx_class);
        int hr_level = 0;
        cost += get_br_lf_cost(level, coeff_costs->lps_lf_cost[ctx], hr_ctx,
                               &hr_level);
        *hr_level_avg = (hr_ctx + hr_level) >> 1;
      }
    } else if (level > NUM_BASE_LEVELS) {
      const int ctx = is_eob ? 0 : get_br_ctx(levels, pos, bwl, tx_class);
      int hr_level = 0;
      cost += get_br_cost(level, coeff_costs->lps_cost[ctx], hr_ctx, &hr_level);
      *hr_level_avg = (hr_ctx + hr_level) >> 1;
    }
  }
  return cost;
}

static AVM_NOINLINE int warehouse_efficients_txb_multi(
    const struct macroblock_plane *p, const int plane, const int block,
    const TX_SIZE tx_size, const TXB_CTX *const txb_ctx, const int eob,
    const LV_MAP_COEFF_COST *const coeff_costs, const TX_TYPE tx_type,
    const TX_CLASS tx_class, bool enable_parity_hiding,
    const LV_MAP_COEFF_COST *const coeff_costs_ph) {
  assert(eob > 1);
  const tran_low_t *const qcoeff = p->qcoeff + BLOCK_OFFSET(block);
  const int bwl = get_txb_bwl(tx_size);
  const int width = get_txb_wide(tx_size);
  const int height = get_txb_high(tx_size);
  int cost = 0;

  if (eob == 2 && tx_class == TX_CLASS_2D) {
    int hr_level_avg = 0;
    const int pos1 = width;
    const tran_low_t v1 = qcoeff[pos1];
    const int level1 = abs(v1);
    cost +=
        get_coeff_cost(v1, pos1, 1, bwl, TX_CLASS_2D, plane,
                       plane == AVM_PLANE_Y, /*is_eob=*/true,
                       /*is_dc=*/false, 0, 0, NULL, coeff_costs, &hr_level_avg);
    const int coeff_ctx0 =
        ((AVMMIN(level1, 5) + 1) >> 1) + (plane == AVM_PLANE_V ? 4 : 0);
    const tran_low_t v0 = qcoeff[0];
    if (!v0) {
      cost +=
          get_base_cost_ptr(coeff_costs, plane, /*limits=*/1, coeff_ctx0)[0];
    } else {
      const int level0 = abs(v0);
      cost +=
          get_base_cost_ptr(coeff_costs, plane, /*limits=*/1,
                            coeff_ctx0)[AVMMIN(level0, LF_BASE_SYMBOLS - 1)];
      if (plane != AVM_PLANE_Y) {
        cost += av2_cost_literal(1);
        if (level0 > LF_NUM_BASE_LEVELS) {
          int hr_level = 0;
          cost += get_br_lf_cost_uv(level0, hr_level_avg, &hr_level);
        }
      } else {
        cost += coeff_costs->dc_sign_cost[0][txb_ctx->dc_sign_ctx][v0 < 0];
        if (level0 > LF_NUM_BASE_LEVELS) {
          const int br_ctx0 =
              AVMMIN((AVMMIN(level1, MAX_VAL_BR_CTX) + 1) >> 1, 6);
          int hr_level = 0;
          cost += get_br_lf_cost(level0, coeff_costs->lps_lf_cost[br_ctx0],
                                 hr_level_avg, &hr_level);
        }
      }
    }
    return cost;
  }

  const SCAN_ORDER *const scan_order = get_scan(tx_size, tx_type.primary_tx);
  const int16_t *const scan = scan_order->scan;
  uint8_t levels_buf[TX_PAD_2D];
  uint8_t *const levels = set_levels(levels_buf, width);
  DECLARE_ALIGNED(16, int8_t, coeff_contexts[MAX_TX_SQUARE]);
  const int init_h4 =
      get_active_txb_height4(scan, eob, bwl, width, height, tx_class);
  av2_txb_init_levels(qcoeff, width, init_h4, levels);
  av2_get_nz_map_contexts(levels, scan, eob, tx_size, tx_class, coeff_contexts,
                          plane);

  // Parity hiding is decided by the number of non-zero coefficients outside
  // DC. It has to be known up front, since the bitstream codes every
  // dc_sign symbol in the block (including the first column / row of 1D
  // transforms) with the dc_sign_cdf group selected by is_hidden.
  int num_nz = 0;
  if (enable_parity_hiding) {
    for (int si = eob - 1; si > 0; --si) {
      num_nz += !!qcoeff[scan[si]];
      if (num_nz >= PHTHRESH) break;
    }
  }
  const bool is_hidden = enable_parity_hiding && num_nz >= PHTHRESH;
  const int dc_ph_group = is_hidden ? 1 : 0;

  int hr_level_avg = 0;
  int c = eob - 1;
  {
    const int pos = scan[c];
    const int row = pos >> bwl;
    const int col = pos - (row << bwl);
    const int limits = get_lf_limits(row, col, tx_class, plane);
    cost += get_coeff_cost(qcoeff[pos], pos, coeff_contexts[pos], bwl, tx_class,
                           plane, limits, /*is_eob=*/true,
                           /*is_dc=*/false, txb_ctx->dc_sign_ctx, dc_ph_group,
                           levels, coeff_costs, &hr_level_avg);
  }

  c = eob - 2;
  if (tx_class == TX_CLASS_2D) {
    if (plane == AVM_PLANE_Y) {
      for (; c >= LF_2D_SCAN_LIM_Y; --c) {
        const int pos = scan[c];
        cost += get_coeff_cost(qcoeff[pos], pos, coeff_contexts[pos], bwl,
                               TX_CLASS_2D, AVM_PLANE_Y, /*limits=*/0,
                               /*is_eob=*/false, /*is_dc=*/false, 0,
                               dc_ph_group, levels, coeff_costs, &hr_level_avg);
      }
      for (; c >= 1; --c) {
        const int pos = scan[c];
        cost += get_coeff_cost(qcoeff[pos], pos, coeff_contexts[pos], bwl,
                               TX_CLASS_2D, AVM_PLANE_Y, /*limits=*/1,
                               /*is_eob=*/false, /*is_dc=*/false, 0,
                               dc_ph_group, levels, coeff_costs, &hr_level_avg);
      }
    } else {
      for (; c >= LF_2D_SCAN_LIM_UV; --c) {
        const int pos = scan[c];
        cost += get_coeff_cost(qcoeff[pos], pos, coeff_contexts[pos], bwl,
                               TX_CLASS_2D, plane, /*limits=*/0,
                               /*is_eob=*/false, /*is_dc=*/false, 0,
                               dc_ph_group, levels, coeff_costs, &hr_level_avg);
      }
    }
  } else {
    for (; c >= 1; --c) {
      const int pos = scan[c];
      const int row = pos >> bwl;
      const int col = pos - (row << bwl);
      const int limits = get_lf_limits(row, col, tx_class, plane);
      cost += get_coeff_cost(qcoeff[pos], pos, coeff_contexts[pos], bwl,
                             tx_class, plane, limits, /*is_eob=*/false,
                             /*is_dc=*/false, 0, dc_ph_group, levels,
                             coeff_costs, &hr_level_avg);
    }
  }
  // c == 0 after previous loop
  assert(c == 0);
  if (is_hidden) {
    const int pos = scan[c];
    const tran_low_t v = qcoeff[pos];
    const int level = abs(v);
    const int q_index = level >> 1;
    cost += coeff_costs_ph->base_ph_cost[get_base_ctx_ph(
        levels, pos, bwl, tx_class)][AVMMIN(q_index, 3)];
    if (v) {
      cost +=
          coeff_costs->dc_sign_cost[dc_ph_group][txb_ctx->dc_sign_ctx][v < 0];

      if (q_index > NUM_BASE_LEVELS) {
        int hr_level = 0;
        cost += get_br_ph_cost(q_index, hr_level_avg >> 1, &hr_level);
      }
    }
    return cost;
  }
  // Parity hiding is not used here, so dc_ph_group == 0.
  assert(dc_ph_group == 0);
  {
    const int pos = scan[c];
    cost += get_coeff_cost(qcoeff[pos], pos, coeff_contexts[pos], bwl, tx_class,
                           plane, /*limits=*/1, /*is_eob=*/false,
                           /*is_dc=*/true, txb_ctx->dc_sign_ctx, 0, levels,
                           coeff_costs, &hr_level_avg);
  }
  return cost;
}

int av2_cost_coeffs_txb(const AV2_COMMON *cm, const MACROBLOCK *x,
                        const int plane, const int block, const TX_SIZE tx_size,
                        const TX_TYPE tx_type, const CctxType cctx_type,
                        const TXB_CTX *const txb_ctx, int reduced_tx_set_used) {
  const struct macroblock_plane *p = &x->plane[plane];
  const int eob = p->eobs[block];
  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  const PLANE_TYPE plane_type = get_plane_type(plane);
  const LV_MAP_COEFF_COST *const coeff_costs =
      &x->coeff_costs.coeff_costs[txs_ctx][plane_type];
  const MACROBLOCKD *const xd = &x->e_mbd;
  const MB_MODE_INFO *mbmi = xd->mi[0];
  if (eob == 0) {
    int skip_cost = 0;
    int txb_skip_ctx = txb_ctx->txb_skip_ctx;
    if (plane == AVM_PLANE_Y || plane == AVM_PLANE_U) {
      const int is_inter = is_inter_block(mbmi, xd->tree_type);
      const int pred_mode_ctx =
          (is_inter || mbmi->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
      skip_cost += coeff_costs->txb_skip_cost[pred_mode_ctx][txb_skip_ctx][1];
    } else {
      txb_skip_ctx +=
          (x->plane[AVM_PLANE_U].eobs[block] ? V_TXB_SKIP_CONTEXT_OFFSET : 0);
      skip_cost += coeff_costs->v_txb_skip_cost[txb_skip_ctx][1];
    }
    skip_cost +=
        get_cctx_type_cost(cm, x, xd, plane, tx_size, block, cctx_type);
    return skip_cost;
  }
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  if (((cm->seq_params.enable_fsc &&
        mbmi->fsc_mode[xd->tree_type == CHROMA_PART] &&
        tx_type.primary_tx == IDTX && plane == PLANE_TYPE_Y) ||
       use_inter_fsc(cm, plane, tx_type.primary_tx, is_inter))) {
    return warehouse_efficients_txb_skip(cm, x, plane, block, tx_size, txb_ctx,
                                         p, eob, coeff_costs, xd, tx_type,
                                         cctx_type, reduced_tx_set_used);
  }

  int txb_skip_ctx = txb_ctx->txb_skip_ctx;
  int cost;
  if (plane == AVM_PLANE_V) {
    txb_skip_ctx +=
        (x->plane[AVM_PLANE_U].eobs[block] ? V_TXB_SKIP_CONTEXT_OFFSET : 0);
    cost = coeff_costs->v_txb_skip_cost[txb_skip_ctx][0];
  } else {
    const int pred_mode_ctx =
        (is_inter || mbmi->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
    cost = coeff_costs->txb_skip_cost[pred_mode_ctx][txb_skip_ctx][0];
  }
  const int is_fsc =
      (cm->seq_params.enable_fsc &&
       mbmi->fsc_mode[xd->tree_type == CHROMA_PART] && plane == PLANE_TYPE_Y);
  cost += get_tx_type_cost(x, xd, plane, tx_size, tx_type, reduced_tx_set_used,
                           eob, p->bobs[block], is_fsc);
  cost += get_cctx_type_cost(cm, x, xd, plane, tx_size, block, cctx_type);
  const int eob_multi_size = txsize_log2_minus4[tx_size];
  const LV_MAP_EOB_COST *const eob_costs =
      &x->coeff_costs.eob_costs[eob_multi_size][plane_type];
  cost += get_eob_cost(eob, eob_costs, coeff_costs, is_inter, tx_size);

  const TX_CLASS tx_class = tx_type_to_class[tx_type.primary_tx];
  if (eob == 1) {
    const tran_low_t dc = (p->qcoeff + BLOCK_OFFSET(block))[0];
    int hr_level_avg = 0;
    return cost + get_coeff_cost(dc, 0, 0, get_txb_bwl(tx_size), tx_class,
                                 plane, /*limits=*/1, /*is_eob=*/true,
                                 /*is_dc=*/true, txb_ctx->dc_sign_ctx, 0, NULL,
                                 coeff_costs, &hr_level_avg);
  }
  bool enable_parity_hiding =
      cm->features.allow_parity_hiding &&
      !xd->lossless[xd->mi[0]->segment_id] && plane == PLANE_TYPE_Y &&
      ph_allowed_tx_types[tx_type.primary_tx] && (eob > PHTHRESH);
  return cost + warehouse_efficients_txb_multi(
                    p, plane, block, tx_size, txb_ctx, eob, coeff_costs,
                    tx_type, tx_class, enable_parity_hiding,
                    &x->coeff_costs.coeff_costs[0][0]);
}

static AVM_FORCE_INLINE int get_two_coeff_cost_simple(
    int plane, int ci, tran_low_t qc, tran_low_t abs_qc, int coeff_ctx,
    const LV_MAP_COEFF_COST *txb_costs, int bwl, TX_CLASS tx_class,
    const uint8_t *levels, int *cost_low, int limits, int hr_level_avg,
    int *hr_level) {
  // this simple version assumes the coeff's scan_idx is not DC (scan_idx != 0)
  // and not the last (scan_idx != eob - 1) and abs_qc >= 1.
  assert(ci > 0);
  assert(abs_qc > 0);
  const int max_base = limits ? (LF_BASE_SYMBOLS - 1) : 3;
  const int *const base =
      get_base_cost_ptr(txb_costs, plane, limits, coeff_ctx);
  int cost = base[AVMMIN(abs_qc, max_base)];
  int diff = (abs_qc <= max_base) ? (base[abs_qc] - base[abs_qc - 1]) : 0;

  const int sign_cost =
      get_coeff_sign_cost(plane, ci, qc < 0, bwl, tx_class, 0, 0, txb_costs);
  diff += (abs_qc == 1) ? sign_cost : 0;
  cost += sign_cost;
  if (plane > 0) {
    if (limits) {
      if (abs_qc > LF_NUM_BASE_LEVELS) {
        int brcost_diff = 0;
        cost += get_br_lf_cost_with_diff_uv(abs_qc, &brcost_diff, hr_level_avg,
                                            hr_level);
        diff += brcost_diff;
      }
    } else if (abs_qc > NUM_BASE_LEVELS) {
      const int br_ctx = get_br_ctx_chroma(levels, ci, bwl, tx_class);
      int brcost_diff = 0;
      cost += get_br_cost_with_diff(abs_qc, txb_costs->lps_cost_uv[br_ctx],
                                    &brcost_diff, hr_level_avg, hr_level);
      diff += brcost_diff;
    }
  } else {
    if (limits) {
      if (abs_qc > LF_NUM_BASE_LEVELS) {
        const int br_ctx = get_br_lf_ctx(levels, ci, bwl, tx_class);
        int brcost_diff = 0;
        cost += get_br_lf_cost_with_diff(abs_qc, txb_costs->lps_lf_cost[br_ctx],
                                         &brcost_diff, hr_level_avg, hr_level);
        diff += brcost_diff;
      }
    } else if (abs_qc > NUM_BASE_LEVELS) {
      const int br_ctx = get_br_ctx(levels, ci, bwl, tx_class);
      int brcost_diff = 0;
      cost += get_br_cost_with_diff(abs_qc, txb_costs->lps_cost[br_ctx],
                                    &brcost_diff, hr_level_avg, hr_level);
      diff += brcost_diff;
    }
  }
  *cost_low = cost - diff;

  return cost;
}

/* returns the coefficient encoding cost (level and sign) for first position */
static INLINE int get_coeff_cost_bob(int pos, tran_low_t abs_qc, int sign,
                                     int coeff_ctx,
                                     const LV_MAP_COEFF_COST *txb_costs,
                                     int bwl, const uint8_t *levels,
                                     const int8_t *signs) {
  int cost = txb_costs->base_bob_cost[coeff_ctx][AVMMIN(abs_qc, 3) - 1];
  if (abs_qc != 0) {
    int idtx_sign_ctx = get_sign_ctx_skip(signs, levels, pos, bwl);
    cost += txb_costs->idtx_sign_cost[idtx_sign_ctx][sign];
    if (abs_qc > NUM_BASE_LEVELS) {
      int br_ctx = get_br_ctx_skip(levels, pos, bwl);
      int hr_level_avg = 0;
      int dummy_hr_level;
      cost += get_br_cost(abs_qc, txb_costs->lps_cost_skip[br_ctx],
                          hr_level_avg, &dummy_hr_level);
    }
  }
  return cost;
}

/* returns the coefficient encoding cost (level and sign) for non-first position
 * coeffs */
static INLINE int get_coeff_cost_fsc(int is_first, int pos, tran_low_t abs_qc,
                                     int sign, int coeff_ctx,
                                     const LV_MAP_COEFF_COST *txb_costs,
                                     int bwl, const uint8_t *levels,
                                     const int8_t *signs, int hr_level_avg,
                                     int *hr_level) {
  int cost = 0;
  if (is_first) {
    cost += txb_costs->base_bob_cost[coeff_ctx][AVMMIN(abs_qc, 3) - 1];
  } else {
    cost += txb_costs->idtx_base_cost[coeff_ctx][AVMMIN(abs_qc, 3)];
  }
  if (abs_qc != 0) {
    int idtx_sign_ctx = get_sign_ctx_skip(signs, levels, pos, bwl);
    cost += txb_costs->idtx_sign_cost[idtx_sign_ctx][sign];
  }
  if (abs_qc > NUM_BASE_LEVELS) {
    const int ctx = get_br_ctx_skip(levels, pos, bwl);
    cost += get_br_cost(abs_qc, txb_costs->lps_cost_skip[ctx], hr_level_avg,
                        hr_level);
  }
  return cost;
}

static AVM_FORCE_INLINE int get_coeff_cost_general(
    int is_last, int ci, tran_low_t abs_qc, int sign, int coeff_ctx,
    int dc_sign_ctx, const LV_MAP_COEFF_COST *txb_costs, int bwl,
    TX_CLASS tx_class, const uint8_t *levels, int plane, int limits,
    int hr_level_avg, int *hr_level) {
  int cost;
  if (is_last) {
    if (limits) {
      const int idx = AVMMIN(abs_qc, LF_BASE_SYMBOLS - 1) - 1;
      cost = plane > 0 ? txb_costs->base_lf_eob_cost_uv[coeff_ctx][idx]
                       : txb_costs->base_lf_eob_cost[coeff_ctx][idx];
    } else {
      const int idx = AVMMIN(abs_qc, 3) - 1;
      cost = plane > 0 ? txb_costs->base_eob_cost_uv[coeff_ctx][idx]
                       : txb_costs->base_eob_cost[coeff_ctx][idx];
    }
  } else {
    const int idx = AVMMIN(abs_qc, limits ? (LF_BASE_SYMBOLS - 1) : 3);
    cost = get_base_cost_ptr(txb_costs, plane, limits, coeff_ctx)[idx];
  }
  if (abs_qc != 0) {
    cost += get_coeff_sign_cost(plane, ci, sign, bwl, tx_class, dc_sign_ctx, 0,
                                txb_costs);
    if (plane > 0) {
      if (limits) {
        if (abs_qc > LF_NUM_BASE_LEVELS) {
          cost += get_br_lf_cost_uv(abs_qc, hr_level_avg, hr_level);
        }
      } else if (abs_qc > NUM_BASE_LEVELS) {
        const int br_ctx =
            is_last ? 0 : get_br_ctx_chroma(levels, ci, bwl, tx_class);
        cost += get_br_cost(abs_qc, txb_costs->lps_cost_uv[br_ctx],
                            hr_level_avg, hr_level);
      }
    } else {
      if (limits) {
        if (abs_qc > LF_NUM_BASE_LEVELS) {
          const int br_ctx = is_last ? get_br_ctx_lf_eob(ci, tx_class)
                                     : get_br_lf_ctx(levels, ci, bwl, tx_class);
          cost += get_br_lf_cost(abs_qc, txb_costs->lps_lf_cost[br_ctx],
                                 hr_level_avg, hr_level);
        }
      } else if (abs_qc > NUM_BASE_LEVELS) {
        const int br_ctx = is_last ? 0 : get_br_ctx(levels, ci, bwl, tx_class);
        cost += get_br_cost(abs_qc, txb_costs->lps_cost[br_ctx], hr_level_avg,
                            hr_level);
      }
    }
  }
  return cost;
}

static AVM_FORCE_INLINE int get_coeff_cost_eob(
    int ci, tran_low_t abs_qc, int sign, int coeff_ctx, int dc_sign_ctx,
    const LV_MAP_COEFF_COST *txb_costs, int bwl, TX_CLASS tx_class, int plane,
    int limits) {
  int dummy_hr_level = 0;
  return get_coeff_cost_general(/*is_last=*/1, ci, abs_qc, sign, coeff_ctx,
                                dc_sign_ctx, txb_costs, bwl, tx_class,
                                /*levels=*/NULL, plane, limits,
                                /*hr_level_avg=*/0, &dummy_hr_level);
}

static AVM_FORCE_INLINE void get_qc_dqc_low(tran_low_t abs_qc, int sign,
                                            int dqv, int shift,
                                            tran_low_t *qc_low,
                                            tran_low_t *dqc_low) {
  tran_low_t abs_qc_low = abs_qc - 1;
  *qc_low = (-sign ^ abs_qc_low) + sign;
  assert((sign ? -abs_qc_low : abs_qc_low) == *qc_low);

  tran_low_t abs_dqc_low =
      (tran_low_t)(ROUND_POWER_OF_TWO_64((tran_high_t)abs_qc_low * dqv,
                                         QUANT_TABLE_BITS) >>
                   shift);

  *dqc_low = (-sign ^ abs_dqc_low) + sign;
  assert((sign ? -abs_dqc_low : abs_dqc_low) == *dqc_low);
}

/* optimizes the coefficient values for IDTX/FSC case by reducing level value or
 * zeroing */
static INLINE void update_coeff_fsc_general(
    int *accu_rate, int64_t *accu_dist, int si, int bob, int bwl, int height,
    int64_t rdmult, int shift, const int32_t *dequant, const int16_t *scan,
    const LV_MAP_COEFF_COST *txb_costs, const tran_low_t *tcoeff,
    tran_low_t *qcoeff, tran_low_t *dqcoeff, uint8_t *levels, int8_t *signs,
    const qm_val_t *iqmatrix, int *hr_level_avg) {
  const int dqv = get_dqv(dequant, scan[si], iqmatrix);
  const int pos = scan[si];
  const tran_low_t qc = qcoeff[pos];
  const int is_first = (si == bob);
  int hr_level = 0;
  int hr_level_low = 0;
  const int coeff_ctx =
      get_upper_levels_ctx_general(is_first, si, bwl, height, levels, pos);
  if (qc == 0) {
    if (is_first) {
      *accu_rate += txb_costs->base_bob_cost[coeff_ctx][0];
    } else {
      *accu_rate += txb_costs->idtx_base_cost[coeff_ctx][0];
    }
  } else {
    const int sign = (qc < 0) ? 1 : 0;
    const tran_low_t abs_qc = abs(qc);
    const tran_low_t tqc = tcoeff[pos];
    const tran_low_t dqc = dqcoeff[pos];
    const int64_t dist = get_coeff_dist(tqc, dqc, shift);
    const int64_t dist0 = get_coeff_dist(tqc, 0, shift);
    const int rate =
        get_coeff_cost_fsc(is_first, pos, abs_qc, sign, coeff_ctx, txb_costs,
                           bwl, levels, signs, *hr_level_avg, &hr_level);

    const int64_t rd = RDCOST(rdmult, rate, dist);
    tran_low_t qc_low, dqc_low;
    tran_low_t abs_qc_low;
    int64_t dist_low, rd_low;
    int rate_low;
    if (abs_qc == 1) {
      abs_qc_low = qc_low = dqc_low = 0;
      dist_low = dist0;
      if (is_first) {
        rate_low = txb_costs->base_bob_cost[coeff_ctx][0];
      } else {
        rate_low = txb_costs->idtx_base_cost[coeff_ctx][0];
      }
    } else {
      get_qc_dqc_low(abs_qc, sign, dqv, shift, &qc_low, &dqc_low);
      abs_qc_low = abs_qc - 1;
      dist_low = get_coeff_dist(tqc, dqc_low, shift);
      rate_low = get_coeff_cost_fsc(is_first, pos, abs_qc_low, sign, coeff_ctx,
                                    txb_costs, bwl, levels, signs,
                                    *hr_level_avg, &hr_level_low);
    }
    rd_low = RDCOST(rdmult, rate_low, dist_low);
    if (rd_low < rd) {
      qcoeff[pos] = qc_low;
      dqcoeff[pos] = dqc_low;
      levels[get_padded_idx_left(pos, bwl)] = AVMMIN(abs_qc_low, INT8_MAX);
      *accu_rate += rate_low;
      *accu_dist += dist_low - dist0;
      *hr_level_avg = (*hr_level_avg + hr_level_low) >> 1;
    } else {
      *accu_rate += rate;
      *accu_dist += dist - dist0;
      *hr_level_avg = (*hr_level_avg + hr_level) >> 1;
    }
  }
}

static INLINE void update_coeff_general(
    int *accu_rate, int64_t *accu_dist, int si, int eob, TX_CLASS tx_class,
    int bwl, int height, int64_t rdmult, int shift, int dc_sign_ctx,
    const int32_t *dequant, const int16_t *scan,
    const LV_MAP_COEFF_COST *txb_costs, const tran_low_t *tcoeff,
    tran_low_t *qcoeff, tran_low_t *dqcoeff, uint8_t *levels,
    const qm_val_t *iqmatrix, int plane, coeff_info *coef_info,
    bool enable_parity_hiding, int *hr_level_avg) {
  const int ci = scan[si];
  const tran_low_t qc = qcoeff[ci];
  const int is_last = si == (eob - 1);
  const int coeff_ctx = get_lower_levels_ctx_general(
      is_last, si, bwl, height, levels, ci, tx_class, plane);
  int hr_level = 0;
  int hr_level_low = 0;

  const int row = ci >> bwl;
  const int col = ci - (row << bwl);
  const int limits = get_lf_limits(row, col, tx_class, plane);
  const int zero_cost =
      get_base_cost_ptr(txb_costs, plane, limits, coeff_ctx)[0];
  if (qc == 0) {
    *accu_rate += zero_cost;
  } else {
    const int dqv = get_dqv(dequant, scan[si], iqmatrix);
    const int sign = (qc < 0) ? 1 : 0;
    const tran_low_t abs_qc = abs(qc);
    const tran_low_t tqc = tcoeff[ci];
    const tran_low_t dqc = dqcoeff[ci];
    const int64_t dist = get_coeff_dist(tqc, dqc, shift);
    const int64_t dist0 = get_coeff_dist(tqc, 0, shift);
    const int rate = get_coeff_cost_general(
        is_last, ci, abs_qc, sign, coeff_ctx, dc_sign_ctx, txb_costs, bwl,
        tx_class, levels, plane, limits, *hr_level_avg, &hr_level);
    const int64_t rd = RDCOST(rdmult, rate, dist);

    tran_low_t qc_low, dqc_low;
    tran_low_t abs_qc_low;
    int64_t dist_low, rd_low;
    int rate_low;
    if (abs_qc == 1) {
      abs_qc_low = qc_low = dqc_low = 0;
      dist_low = dist0;
      rate_low = zero_cost;
    } else {
      get_qc_dqc_low(abs_qc, sign, dqv, shift, &qc_low, &dqc_low);
      abs_qc_low = abs_qc - 1;
      dist_low = get_coeff_dist(tqc, dqc_low, shift);
      rate_low = get_coeff_cost_general(
          is_last, ci, abs_qc_low, sign, coeff_ctx, dc_sign_ctx, txb_costs, bwl,
          tx_class, levels, plane, limits, *hr_level_avg, &hr_level_low);
    }

    rd_low = RDCOST(rdmult, rate_low, dist_low);
    if (rd_low < rd) {
      qcoeff[ci] = qc_low;
      dqcoeff[ci] = dqc_low;
      levels[get_padded_idx(ci, bwl)] = AVMMIN(abs_qc_low, UINT8_MAX);
      *hr_level_avg = (*hr_level_avg + hr_level_low) >> 1;
      *accu_rate += rate_low;
      *accu_dist += dist_low - dist0;
      if (enable_parity_hiding)
        set_coeff_info(qc_low, dqc_low, qc, dqc, rd_low, rd, rate_low, rate,
                       false, coef_info, si);
    } else {
      *hr_level_avg = (*hr_level_avg + hr_level) >> 1;
      *accu_rate += rate;
      *accu_dist += dist - dist0;
      if (enable_parity_hiding)
        set_coeff_info(qc_low, dqc_low, qc, dqc, rd_low, rd, rate_low, rate,
                       true, coef_info, si);
    }
  }
}

static AVM_NOINLINE void update_coeff_simple_gt1(
    int *accu_rate, int si, int ci, tran_low_t qc, tran_low_t abs_qc,
    int coeff_ctx, TX_CLASS tx_class, int bwl, int64_t rdmult, int shift,
    const int32_t *dequant, const LV_MAP_COEFF_COST *txb_costs,
    const tran_low_t *tcoeff, tran_low_t *qcoeff, tran_low_t *dqcoeff,
    uint8_t *levels, const qm_val_t *iqmatrix, coeff_info *coef_info,
    bool enable_parity_hiding, int plane, int limits, int *hr_level_avg) {
  const tran_low_t abs_tqc = abs(tcoeff[ci]);
  const tran_low_t abs_dqc = abs(dqcoeff[ci]);
  int hr_level = 0;
  int rate_low = 0;
  const int rate = get_two_coeff_cost_simple(
      plane, ci, qc, abs_qc, coeff_ctx, txb_costs, bwl, tx_class, levels,
      &rate_low, limits, *hr_level_avg, &hr_level);

  if (abs_dqc < abs_tqc) {
    *accu_rate += rate;
    return;
  }

  const int dqv = get_dqv(dequant, ci, iqmatrix);
  const int64_t dist = get_coeff_dist(abs_tqc, abs_dqc, shift);
  const int64_t rd = RDCOST(rdmult, rate, dist);

  const tran_low_t abs_qc_low = abs_qc - 1;
  const tran_low_t abs_dqc_low =
      (tran_low_t)ROUND_POWER_OF_TWO_64((tran_high_t)abs_qc_low * dqv,
                                        QUANT_TABLE_BITS) >>
      shift;
  const int64_t dist_low = get_coeff_dist(abs_tqc, abs_dqc_low, shift);
  const int64_t rd_low = RDCOST(rdmult, rate_low, dist_low);

  if (rd_low < rd) {
    const tran_low_t qc_low = qc < 0 ? -abs_qc_low : abs_qc_low;
    const tran_low_t dqc_low = qc < 0 ? -abs_dqc_low : abs_dqc_low;
    if (UNLIKELY(enable_parity_hiding))
      set_coeff_info(qc_low, dqc_low, qc, dqcoeff[ci], rd_low, rd, rate_low,
                     rate, false, coef_info, si);
    qcoeff[ci] = qc_low;
    dqcoeff[ci] = dqc_low;
    levels[get_padded_idx(ci, bwl)] = AVMMIN(abs_qc_low, UINT8_MAX);
    *accu_rate += rate_low;
    if (hr_level > 0) hr_level--;
    *hr_level_avg = (*hr_level_avg + hr_level) >> 1;
  } else {
    *accu_rate += rate;
    if (UNLIKELY(enable_parity_hiding)) {
      const tran_low_t qc_low = qc < 0 ? -abs_qc_low : abs_qc_low;
      const tran_low_t dqc_low = qc < 0 ? -abs_dqc_low : abs_dqc_low;
      set_coeff_info(qc_low, dqc_low, qc, dqcoeff[ci], rd_low, rd, rate_low,
                     rate, true, coef_info, si);
    }
    *hr_level_avg = (*hr_level_avg + hr_level) >> 1;
  }
}

static AVM_FORCE_INLINE void update_coeff_simple(
    int *accu_rate, int si, int eob, TX_CLASS tx_class, int bwl, int64_t rdmult,
    int shift, const int32_t *dequant, const int16_t *scan,
    const LV_MAP_COEFF_COST *txb_costs, const tran_low_t *tcoeff,
    tran_low_t *qcoeff, tran_low_t *dqcoeff, uint8_t *levels,
    const qm_val_t *iqmatrix, coeff_info *coef_info, bool enable_parity_hiding,
    int plane, int limits, int *hr_level_avg) {
  (void)eob;
  // this simple version assumes the coeff's scan_idx is not DC (scan_idx != 0)
  // and not the last (scan_idx != eob - 1)
  assert(si != eob - 1);
  assert(si > 0);
  const int ci = scan[si];
  const tran_low_t qc = qcoeff[ci];

  int coeff_ctx;
  if (plane > 0) {
    coeff_ctx =
        limits
            ? get_lower_levels_lf_ctx_chroma(levels, ci, bwl, tx_class, plane)
            : get_lower_levels_ctx_chroma(levels, ci, bwl, tx_class, plane);
  } else {
    coeff_ctx = limits ? get_lower_levels_lf_ctx(levels, ci, bwl, tx_class)
                       : get_lower_levels_ctx(levels, ci, bwl, tx_class, plane);
  }

  const int *const base =
      get_base_cost_ptr(txb_costs, plane, limits, coeff_ctx);
  if (qc == 0) {
    *accu_rate += base[0];
    return;
  }

  const tran_low_t abs_qc = abs(qc);
  if (abs_qc == 1) {
    const int sign_cost =
        get_coeff_sign_cost(plane, ci, qc < 0, bwl, tx_class, 0, 0, txb_costs);
    const int rate = base[1] + sign_cost;
    const tran_low_t abs_tqc = abs(tcoeff[ci]);
    const tran_low_t abs_dqc = abs(dqcoeff[ci]);
    if (abs_dqc < abs_tqc) {
      *accu_rate += rate;
      return;
    }
    const int rate_low = base[0];
    const int64_t dist = get_coeff_dist(abs_tqc, abs_dqc, shift);
    const int64_t dist_low = get_coeff_dist(abs_tqc, 0, shift);
    const int64_t rd = RDCOST(rdmult, rate, dist);
    const int64_t rd_low = RDCOST(rdmult, rate_low, dist_low);
    if (rd_low < rd) {
      if (UNLIKELY(enable_parity_hiding))
        set_coeff_info(0, 0, qc, dqcoeff[ci], rd_low, rd, rate_low, rate, false,
                       coef_info, si);
      qcoeff[ci] = 0;
      dqcoeff[ci] = 0;
      levels[get_padded_idx(ci, bwl)] = 0;
      *accu_rate += rate_low;
    } else {
      if (UNLIKELY(enable_parity_hiding))
        set_coeff_info(0, 0, qc, dqcoeff[ci], rd_low, rd, rate_low, rate, true,
                       coef_info, si);
      *accu_rate += rate;
    }
    *hr_level_avg >>= 1;
    return;
  }

  update_coeff_simple_gt1(accu_rate, si, ci, qc, abs_qc, coeff_ctx, tx_class,
                          bwl, rdmult, shift, dequant, txb_costs, tcoeff,
                          qcoeff, dqcoeff, levels, iqmatrix, coef_info,
                          enable_parity_hiding, plane, limits, hr_level_avg);
}

static AVM_FORCE_INLINE void update_coeff_bob(
    int *accu_rate, int64_t *accu_dist, int *bob_code, int *eob, int *nz_num,
    int *nz_ci, int si, int bwl, int height, int64_t rdmult, int shift,
    const int32_t *dequant, const int16_t *scan,
    const LV_MAP_EOB_COST *txb_eob_costs, const LV_MAP_COEFF_COST *txb_costs,
    const tran_low_t *tcoeff, tran_low_t *qcoeff, tran_low_t *dqcoeff,
    uint8_t *levels, int8_t *signs, int sharpness, const qm_val_t *iqmatrix,
    const TX_SIZE tx_size, int is_inter, int *hr_level_avg) {
  const int dqv = get_dqv(dequant, scan[si], iqmatrix);
  const int pos = scan[si];
  const tran_low_t qc = qcoeff[pos];
  const int coeff_ctx = get_upper_levels_ctx_2d(levels, pos, bwl);
  int hr_level = 0;
  int hr_level_low = 0;
  if (qc == 0) {
    *accu_rate += txb_costs->idtx_base_cost[coeff_ctx][0];
  } else {
    int lower_level = 0;
    const tran_low_t abs_qc = abs(qc);
    const tran_low_t tqc = tcoeff[pos];
    const tran_low_t dqc = dqcoeff[pos];
    const int sign = (qc < 0) ? 1 : 0;
    const int64_t dist0 = get_coeff_dist(tqc, 0, shift);
    int64_t dist = get_coeff_dist(tqc, dqc, shift) - dist0;
    int rate = get_coeff_cost_fsc(0, pos, abs_qc, sign, coeff_ctx, txb_costs,
                                  bwl, levels, signs, *hr_level_avg, &hr_level);
    int64_t rd = RDCOST(rdmult, *accu_rate + rate, *accu_dist + dist);

    tran_low_t qc_low, dqc_low;
    tran_low_t abs_qc_low;
    int64_t dist_low, rd_low;
    int rate_low;
    if (abs_qc == 1) {
      abs_qc_low = 0;
      dqc_low = qc_low = 0;
      dist_low = 0;
      rate_low = txb_costs->idtx_base_cost[coeff_ctx][0];
      rd_low = RDCOST(rdmult, *accu_rate + rate_low, *accu_dist);
    } else {
      get_qc_dqc_low(abs_qc, sign, dqv, shift, &qc_low, &dqc_low);
      abs_qc_low = abs_qc - 1;
      dist_low = get_coeff_dist(tqc, dqc_low, shift) - dist0;
      rate_low =
          get_coeff_cost_fsc(0, pos, abs_qc_low, sign, coeff_ctx, txb_costs,
                             bwl, levels, signs, *hr_level_avg, &hr_level_low);
      rd_low = RDCOST(rdmult, *accu_rate + rate_low, *accu_dist + dist_low);
    }
    int lower_level_new_bob = 0;
    const int new_bob = si;
    const int new_bob_code = av2_get_max_eob(tx_size) - new_bob;
    const int coeff_ctx_new_eob = get_lower_levels_ctx_bob(bwl, height, si);
    const int new_bob_cost =
        get_eob_cost(new_bob_code, txb_eob_costs, txb_costs, is_inter, tx_size);
    int rate_coeff_bob =
        new_bob_cost + get_coeff_cost_bob(pos, abs_qc, sign, coeff_ctx_new_eob,
                                          txb_costs, bwl, levels, signs);
    int64_t dist_new_bob = dist;
    int64_t rd_new_bob = RDCOST(rdmult, rate_coeff_bob, dist_new_bob);
    if (abs_qc_low > 0) {
      const int rate_coeff_bob_low =
          new_bob_cost + get_coeff_cost_bob(pos, abs_qc_low, sign,
                                            coeff_ctx_new_eob, txb_costs, bwl,
                                            levels, signs);

      const int64_t dist_new_bob_low = dist_low;
      const int64_t rd_new_bob_low =
          RDCOST(rdmult, rate_coeff_bob_low, dist_new_bob_low);
      if (rd_new_bob_low < rd_new_bob) {
        lower_level_new_bob = 1;
        rd_new_bob = rd_new_bob_low;
        rate_coeff_bob = rate_coeff_bob_low;
        dist_new_bob = dist_new_bob_low;
      }
    }
    if (rd_low < rd) {
      lower_level = 1;
      rd = rd_low;
      rate = rate_low;
      dist = dist_low;
    }
    if (sharpness == 0 && rd_new_bob < rd) {
      for (int ni = 0; ni < *nz_num; ++ni) {
        int last_ci = nz_ci[ni];
        levels[get_padded_idx_left(last_ci, bwl)] = 0;
        qcoeff[last_ci] = 0;
        dqcoeff[last_ci] = 0;
      }
      *bob_code = new_bob_code;
      // This means the FP is at the latest element.
      // Set eob = 0
      if (new_bob_code == 0) *eob = 0;
      *nz_num = 0;
      *accu_rate = rate_coeff_bob;
      *accu_dist = dist_new_bob;
      lower_level = lower_level_new_bob;
      *hr_level_avg = 0;
    } else {
      *accu_rate += rate;
      *accu_dist += dist;
    }

    if (lower_level) {
      *hr_level_avg = (*hr_level_avg + hr_level_low) >> 1;
    } else {
      *hr_level_avg = (*hr_level_avg + hr_level) >> 1;
    }

    if (lower_level) {
      qcoeff[pos] = qc_low;
      dqcoeff[pos] = dqc_low;
      levels[get_padded_idx_left(pos, bwl)] = AVMMIN(abs_qc_low, INT8_MAX);
    }
    if (qcoeff[pos]) {
      nz_ci[*nz_num] = pos;
      ++*nz_num;
    }
  }
}

// This function iterates over the coefficients in reverse scan order (except DC
// (scan_idx != 0) and the last (scan_idx != eob - 1)) and decides on lowering
// its level based on rate-distortion cost.
static AVM_FORCE_INLINE void update_coeff_simple_facade(
    int *accu_rate, int *si, int eob, TX_CLASS tx_class, int bwl,
    int64_t rdmult, int shift, const int32_t *dequant, const int16_t *scan,
    const LV_MAP_COEFF_COST *txb_costs, const tran_low_t *tcoeff,
    tran_low_t *qcoeff, tran_low_t *dqcoeff, uint8_t *levels,
    const qm_val_t *iqmatrix, coeff_info *coef_info, bool enable_parity_hiding,
    int plane, int *hr_level_avg) {
  if (tx_class == TX_CLASS_2D) {
    if (plane == AVM_PLANE_Y) {
      for (; *si >= LF_2D_SCAN_LIM_Y; --*si) {
        update_coeff_simple(
            accu_rate, *si, eob, TX_CLASS_2D, bwl, rdmult, shift, dequant, scan,
            txb_costs, tcoeff, qcoeff, dqcoeff, levels, iqmatrix, coef_info,
            enable_parity_hiding, AVM_PLANE_Y, /*limits=*/0, hr_level_avg);
      }
      for (; *si >= 1; --*si) {
        update_coeff_simple(
            accu_rate, *si, eob, TX_CLASS_2D, bwl, rdmult, shift, dequant, scan,
            txb_costs, tcoeff, qcoeff, dqcoeff, levels, iqmatrix, coef_info,
            enable_parity_hiding, AVM_PLANE_Y, /*limits=*/1, hr_level_avg);
      }
    } else {
      assert(!enable_parity_hiding);
      for (; *si >= LF_2D_SCAN_LIM_UV; --*si) {
        update_coeff_simple(accu_rate, *si, eob, TX_CLASS_2D, bwl, rdmult,
                            shift, dequant, scan, txb_costs, tcoeff, qcoeff,
                            dqcoeff, levels, iqmatrix, coef_info,
                            /*enable_parity_hiding=*/false, plane,
                            /*limits=*/0, hr_level_avg);
      }
    }
    return;
  }
  for (; *si >= 1; --*si) {
    const int ci = scan[*si];
    const int row = ci >> bwl;
    const int col = ci - (row << bwl);
    const int limits = get_lf_limits(row, col, tx_class, plane);
    update_coeff_simple(accu_rate, *si, eob, tx_class, bwl, rdmult, shift,
                        dequant, scan, txb_costs, tcoeff, qcoeff, dqcoeff,
                        levels, iqmatrix, coef_info, enable_parity_hiding,
                        plane, limits, hr_level_avg);
  }
}

static AVM_FORCE_INLINE void update_coeff_eob(
    int *accu_rate, int64_t *accu_dist, int *eob, int *nz_num, int *nz_ci,
    int si, TX_SIZE tx_size, int is_inter, TX_CLASS tx_class, int dc_sign_ctx,
    int64_t rdmult, int shift, const int32_t *dequant, const int16_t *scan,
    const LV_MAP_EOB_COST *txb_eob_costs, const LV_MAP_COEFF_COST *txb_costs,
    const tran_low_t *tcoeff, tran_low_t *qcoeff, tran_low_t *dqcoeff,
    uint8_t *levels, int sharpness, const qm_val_t *iqmatrix, int plane,
    int limits, coeff_info *coef_info, bool enable_parity_hiding,
    int *hr_level_avg) {
  const int bwl = get_txb_bwl(tx_size);
  const int height = get_txb_high(tx_size);
  assert(si != *eob - 1);
  const int ci = scan[si];
  const tran_low_t qc = qcoeff[ci];
  int coeff_ctx;

  int hr_level = 0;
  int hr_level_low = 0;
  if (plane > 0) {
    coeff_ctx =
        limits
            ? get_lower_levels_lf_ctx_chroma(levels, ci, bwl, tx_class, plane)
            : get_lower_levels_ctx_chroma(levels, ci, bwl, tx_class, plane);
  } else {
    coeff_ctx = limits ? get_lower_levels_lf_ctx(levels, ci, bwl, tx_class)
                       : get_lower_levels_ctx(levels, ci, bwl, tx_class, plane);
  }
  const int zero_cost =
      get_base_cost_ptr(txb_costs, plane, limits, coeff_ctx)[0];
  if (qc == 0) {
    *accu_rate += zero_cost;
  } else {
    const int dqv = get_dqv(dequant, scan[si], iqmatrix);
    int64_t rd_eob_low = INT64_MAX >> 1;
    int rate_eob_low = INT32_MAX >> 1;
    int lower_level = 0;
    const tran_low_t abs_qc = abs(qc);
    const tran_low_t tqc = tcoeff[ci];
    const tran_low_t dqc = dqcoeff[ci];
    const int sign = (qc < 0) ? 1 : 0;
    const int64_t dist0 = get_coeff_dist(tqc, 0, shift);
    int64_t dist = get_coeff_dist(tqc, dqc, shift) - dist0;
    int rate = get_coeff_cost_general(
        0, ci, abs_qc, sign, coeff_ctx, dc_sign_ctx, txb_costs, bwl, tx_class,
        levels, plane, limits, *hr_level_avg, &hr_level);
    int64_t rd = RDCOST(rdmult, *accu_rate + rate, *accu_dist + dist);

    tran_low_t qc_low, dqc_low;
    tran_low_t abs_qc_low;
    int64_t dist_low, rd_low;
    int rate_low;
    if (abs_qc == 1) {
      abs_qc_low = 0;
      dqc_low = qc_low = 0;
      dist_low = 0;
      rate_low = zero_cost;
      rd_low = RDCOST(rdmult, *accu_rate + rate_low, *accu_dist);
    } else {
      get_qc_dqc_low(abs_qc, sign, dqv, shift, &qc_low, &dqc_low);
      abs_qc_low = abs_qc - 1;
      dist_low = get_coeff_dist(tqc, dqc_low, shift) - dist0;
      rate_low = get_coeff_cost_general(
          0, ci, abs_qc_low, sign, coeff_ctx, dc_sign_ctx, txb_costs, bwl,
          tx_class, levels, plane, limits, *hr_level_avg, &hr_level_low);
      rd_low = RDCOST(rdmult, *accu_rate + rate_low, *accu_dist + dist_low);
    }
    const int rate_up_backup = rate;
    const int64_t rd_up_backup = rd;
    const int64_t dist_up = dist;
    if (rd_low < rd) {
      lower_level = 1;
      rd = rd_low;
      rate = rate_low;
      dist = dist_low;
    }

    bool updated_eob = false;
    if (sharpness == 0) {
      int lower_level_new_eob = 0;
      const int new_eob = si + 1;
      const int coeff_ctx_new_eob = get_lower_levels_ctx_eob(bwl, height, si);
      const int new_eob_cost =
          get_eob_cost(new_eob, txb_eob_costs, txb_costs, is_inter, tx_size);
      int rate_coeff_eob =
          new_eob_cost + get_coeff_cost_eob(ci, abs_qc, sign, coeff_ctx_new_eob,
                                            dc_sign_ctx, txb_costs, bwl,
                                            tx_class, plane, limits);
      int64_t dist_new_eob = dist_up;
      int64_t rd_new_eob = RDCOST(rdmult, rate_coeff_eob, dist_new_eob);
      const int rateeobup = rate_coeff_eob;
      const int64_t rdeobup = rd_new_eob;
      if (abs_qc_low > 0) {
        const int rate_coeff_eob_low =
            new_eob_cost + get_coeff_cost_eob(ci, abs_qc_low, sign,
                                              coeff_ctx_new_eob, dc_sign_ctx,
                                              txb_costs, bwl, tx_class, plane,
                                              limits);
        const int64_t dist_new_eob_low = dist_low;
        const int64_t rd_new_eob_low =
            RDCOST(rdmult, rate_coeff_eob_low, dist_new_eob_low);
        rate_eob_low = rate_coeff_eob_low;
        rd_eob_low = rd_new_eob_low;
        if (rd_new_eob_low < rd_new_eob) {
          lower_level_new_eob = 1;
          rd_new_eob = rd_new_eob_low;
          rate_coeff_eob = rate_coeff_eob_low;
          dist_new_eob = dist_new_eob_low;
        }
      }

      if (rd_new_eob < rd) {
        updated_eob = true;
        for (int ni = 0; ni < *nz_num; ++ni) {
          int last_ci = nz_ci[ni];
          levels[get_padded_idx(last_ci, bwl)] = 0;
          qcoeff[last_ci] = 0;
          dqcoeff[last_ci] = 0;
        }
        *eob = new_eob;
        *nz_num = 0;
        *hr_level_avg = 0;
        *accu_rate = rate_coeff_eob;
        *accu_dist = dist_new_eob;
        lower_level = lower_level_new_eob;
        if (abs_qc > 1 && enable_parity_hiding) {
          set_coeff_info(qc_low, dqc_low, qc, dqc, rd_eob_low, rdeobup,
                         rate_eob_low, rateeobup, !lower_level, coef_info, si);
        }
      }
    }
    if (!updated_eob) {
      *accu_rate += rate;
      *accu_dist += dist;
      if (enable_parity_hiding)
        set_coeff_info(qc_low, dqc_low, qc, dqc, rd_low, rd_up_backup, rate_low,
                       rate_up_backup, !lower_level, coef_info, si);
    }

    if (lower_level) {
      *hr_level_avg = (*hr_level_avg + hr_level_low) >> 1;
      qcoeff[ci] = qc_low;
      dqcoeff[ci] = dqc_low;
      levels[get_padded_idx(ci, bwl)] = AVMMIN(abs_qc_low, UINT8_MAX);
    } else {
      *hr_level_avg = (*hr_level_avg + hr_level) >> 1;
    }
    if (qcoeff[ci]) {
      nz_ci[*nz_num] = ci;
      ++*nz_num;
    }
  }
}

// This function iterates over the coefficients in reverse scan order (except
// the last (scan_idx != eob - 1)) and updates the end-of-block (EOB) and
// coefficient values based on rate-distortion cost.
static AVM_FORCE_INLINE void update_coeff_eob_facade(
    int *accu_rate, int64_t *accu_dist, int *eob, int *nz_num, int *nz_ci,
    int *si, TX_SIZE tx_size, int is_inter, TX_CLASS tx_class, int dc_sign_ctx,
    int64_t rdmult, int shift, const int32_t *dequant, const int16_t *scan,
    const LV_MAP_EOB_COST *txb_eob_costs, const LV_MAP_COEFF_COST *txb_costs,
    const tran_low_t *tcoeff, tran_low_t *qcoeff, tran_low_t *dqcoeff,
    uint8_t *levels, int sharpness, const qm_val_t *iqmatrix, int plane,
    coeff_info *coef_info, bool enable_parity_hiding, int max_nz_num,
    int *hr_level_avg) {
  if (tx_class == TX_CLASS_2D) {
    if (plane == AVM_PLANE_Y) {
      for (; *si >= LF_2D_SCAN_LIM_Y && *nz_num <= max_nz_num; --*si) {
        update_coeff_eob(accu_rate, accu_dist, eob, nz_num, nz_ci, *si, tx_size,
                         is_inter, TX_CLASS_2D, dc_sign_ctx, rdmult, shift,
                         dequant, scan, txb_eob_costs, txb_costs, tcoeff,
                         qcoeff, dqcoeff, levels, sharpness, iqmatrix,
                         AVM_PLANE_Y, /*limits=*/0, coef_info,
                         enable_parity_hiding, hr_level_avg);
      }
      for (; *si >= 1 && *nz_num <= max_nz_num; --*si) {
        update_coeff_eob(accu_rate, accu_dist, eob, nz_num, nz_ci, *si, tx_size,
                         is_inter, TX_CLASS_2D, dc_sign_ctx, rdmult, shift,
                         dequant, scan, txb_eob_costs, txb_costs, tcoeff,
                         qcoeff, dqcoeff, levels, sharpness, iqmatrix,
                         AVM_PLANE_Y, /*limits=*/1, coef_info,
                         enable_parity_hiding, hr_level_avg);
      }
    } else {
      assert(!enable_parity_hiding);
      for (; *si >= LF_2D_SCAN_LIM_UV && *nz_num <= max_nz_num; --*si) {
        update_coeff_eob(accu_rate, accu_dist, eob, nz_num, nz_ci, *si, tx_size,
                         is_inter, TX_CLASS_2D, dc_sign_ctx, rdmult, shift,
                         dequant, scan, txb_eob_costs, txb_costs, tcoeff,
                         qcoeff, dqcoeff, levels, sharpness, iqmatrix, plane,
                         /*limits=*/0, coef_info,
                         /*enable_parity_hiding=*/false, hr_level_avg);
      }
    }
    if (*si == 0 && *nz_num <= max_nz_num) {
      update_coeff_eob(accu_rate, accu_dist, eob, nz_num, nz_ci, 0, tx_size,
                       is_inter, TX_CLASS_2D, dc_sign_ctx, rdmult, shift,
                       dequant, scan, txb_eob_costs, txb_costs, tcoeff, qcoeff,
                       dqcoeff, levels, sharpness, iqmatrix, plane,
                       /*limits=*/1, coef_info, enable_parity_hiding,
                       hr_level_avg);
      --*si;
    }
    return;
  }
  const int bwl = get_txb_bwl(tx_size);
  for (; *si >= 0 && *nz_num <= max_nz_num; --*si) {
    const int ci = scan[*si];
    const int row = ci >> bwl;
    const int col = ci - (row << bwl);
    const int limits = get_lf_limits(row, col, tx_class, plane);
    update_coeff_eob(accu_rate, accu_dist, eob, nz_num, nz_ci, *si, tx_size,
                     is_inter, tx_class, dc_sign_ctx, rdmult, shift, dequant,
                     scan, txb_eob_costs, txb_costs, tcoeff, qcoeff, dqcoeff,
                     levels, sharpness, iqmatrix, plane, limits, coef_info,
                     enable_parity_hiding, hr_level_avg);
  }
}

static INLINE void update_skip(int *accu_rate, int64_t accu_dist, int *eob,
                               int nz_num, int *nz_ci, int64_t rdmult,
                               int skip_cost, int non_skip_cost,
                               tran_low_t *qcoeff, tran_low_t *dqcoeff,
                               int sharpness) {
  const int64_t rd = RDCOST(rdmult, *accu_rate + non_skip_cost, accu_dist);
  const int64_t rd_new_eob = RDCOST(rdmult, skip_cost, 0);
  if (sharpness == 0 && rd_new_eob < rd) {
    for (int i = 0; i < nz_num; ++i) {
      const int ci = nz_ci[i];
      qcoeff[ci] = 0;
      dqcoeff[ci] = 0;
      // no need to set up levels because this is the last step
      // levels[get_padded_idx(ci, bwl)] = 0;
    }
    *accu_rate = 0;
    *eob = 0;
  }
}

// This function returns the rate saving if the parity of current
// DC coefficient is hidden.
static AVM_FORCE_INLINE int rate_save(const LV_MAP_COEFF_COST *txb_costs,
                                      const LV_MAP_COEFF_COST *txb_costs_ph,
                                      tran_low_t level, int bwl, int pos,
                                      uint8_t *levels, int dc_sign_ctx,
                                      TX_CLASS tx_class, int *rate, int plane,
                                      int hr_level_avg) {
  tran_low_t abslevel = abs(level), q_index = abslevel >> 1;
  int sign = level < 0;
  const int row = pos >> bwl;
  const int col = pos - (row << bwl);
  int limits = get_lf_limits(row, col, tx_class, 0);
  int coeff_ctx = 0;
  int dummy_hr_level;
  if (limits) {
    coeff_ctx = get_lower_levels_lf_ctx(levels, pos, bwl, tx_class);
  } else {
    coeff_ctx = get_lower_levels_ctx(levels, pos, bwl, tx_class, plane);
  }
  *rate = get_coeff_cost_general(0, pos, abslevel, level < 0, coeff_ctx,
                                 dc_sign_ctx, txb_costs, bwl, tx_class, levels,
                                 0, limits, hr_level_avg, &dummy_hr_level);

  const int base_ctx_ph = get_base_ctx_ph(levels, pos, bwl, tx_class);
  int rate_ph = txb_costs_ph->base_ph_cost[base_ctx_ph][AVMMIN(q_index, 3)];
  if (q_index > NUM_BASE_LEVELS) {
    rate_ph += get_br_ph_cost(q_index, hr_level_avg, &dummy_hr_level);
  }
  const int dc_ph_group = 1;  // PH enabled
  if (abslevel)
    rate_ph += txb_costs->dc_sign_cost[dc_ph_group][dc_sign_ctx][sign];
  return rate_ph - *rate;
}

typedef struct {
  int rate;
  int64_t cost;
  tran_low_t qcoeff;
  tran_low_t dqcoeff;
  int scan_idx;
} tune_cand;

// This function calculates the cost change if the parity of DC position
// is tuned and hidden.
static AVM_FORCE_INLINE void cost_hide_par(
    const tran_low_t qcoeff, const tran_low_t dqcoeff, const tran_low_t tcoeff,
    const int shift, const LV_MAP_COEFF_COST *txb_costs, const int pos,
    const LV_MAP_COEFF_COST *txb_costs_ph, int dc_sign_ctx, TX_CLASS tx_class,
    uint8_t *levels, const int bwl, const int64_t rdmult,
    const int32_t *dequant, const qm_val_t *iqmatrix, tune_cand *t_cand,
    int rate_cur, int hr_level_avg) {
  const int dqv = get_dqv(dequant, pos, iqmatrix);
  tran_low_t abslevel = abs(qcoeff), abstqc = abs(tcoeff);
  int64_t dist = get_coeff_dist(tcoeff, dqcoeff, shift);
  int rate = rate_cur;
  int64_t cost = RDCOST(rdmult, rate, dist);

  tran_low_t abslevel_cand =
      abs(dqcoeff) > abstqc ? abslevel - 1 : abslevel + 1;
  tran_low_t absdqc_cand =
      (tran_low_t)(ROUND_POWER_OF_TWO_64((tran_high_t)abslevel_cand * dqv,
                                         QUANT_TABLE_BITS) >>
                   shift);
  int64_t dist_cand = get_coeff_dist(abs(tcoeff), absdqc_cand, shift);
  int q_index = abslevel_cand >> 1;
  int rate_cand = txb_costs_ph->base_ph_cost[get_base_ctx_ph(
      levels, pos, bwl, tx_class)][AVMMIN(q_index, 3)];
  if (abslevel_cand) {
    const int dc_ph_group = 1;  // PH enabled
    rate_cand += txb_costs->dc_sign_cost[dc_ph_group][dc_sign_ctx][tcoeff < 0];
    if (q_index > NUM_BASE_LEVELS) {
      int dummy_hr_level;
      rate_cand += get_br_ph_cost(q_index, hr_level_avg, &dummy_hr_level);
    }
  }
  int64_t cost_cand = RDCOST(rdmult, rate_cand, dist_cand);
  const int sign = tcoeff < 0 ? -1 : 1;

  t_cand->cost = cost_cand - cost;
  t_cand->qcoeff = abslevel_cand * sign;
  t_cand->dqcoeff = absdqc_cand * sign;
  t_cand->rate = rate_cand - rate;
  t_cand->scan_idx = 0;
}

// This function finds best candidate for tuning among non-DC
// positions when current region has PHTHRESH - 1 non-zero
// coefficients.
static AVM_FORCE_INLINE bool region_nz_minus(
    const int eob, tran_low_t *qcoeff, int ratesaving, const int16_t *scan,
    coeff_info *coef_info, tune_cand *t_cand, const int64_t rdmult) {
  int64_t cost = INT64_MAX >> 1;
  int find_si = -1;
  for (int scan_idx = eob - 1; scan_idx > 0; --scan_idx) {
    int blkpos = scan[scan_idx];
    if (abs(qcoeff[blkpos]) == 0 && !coef_info[scan_idx].upround &&
        coef_info[scan_idx].tunable)  // from 0 to 1
    {
      if (coef_info[scan_idx].delta_cost < cost) {
        cost = coef_info[scan_idx].delta_cost;
        find_si = scan_idx;
      }
    }
  }
  if (find_si == -1) {
    return false;
  }
  t_cand->qcoeff = coef_info[find_si].qc;
  t_cand->dqcoeff = coef_info[find_si].dqc;
  t_cand->rate = coef_info[find_si].delta_rate + ratesaving;
  t_cand->cost = coef_info[find_si].delta_cost + RDCOST(rdmult, ratesaving, 0);
  t_cand->scan_idx = find_si;
  return true;
}

// This function finds best candidate for tuning among non-DC
// positions when current region has PHTHRESH non-zero coefficients.
static AVM_FORCE_INLINE bool region_nz_equal(const int eob, tran_low_t *qcoeff,
                                             const int ratesaving,
                                             const int16_t *scan,
                                             coeff_info *coef_info,
                                             tune_cand *t_cand,
                                             const int64_t rdmult) {
  int64_t cost = INT64_MAX >> 1, cost_up0 = INT64_MAX >> 1,
          cost_tune = INT64_MAX >> 1;
  int si = -1, si_up0 = -1, si_tune = -1;
  for (int scan_idx = eob - 1; scan_idx > 0; --scan_idx) {
    if (coef_info[scan_idx].tunable) {
      if (!(abs(qcoeff[scan[scan_idx]]) == 1 && coef_info[scan_idx].upround)) {
        if (coef_info[scan_idx].delta_cost < cost) {
          cost = coef_info[scan_idx].delta_cost;
          si = scan_idx;
        }
      } else  // from 1 to 0
      {
        if (coef_info[scan_idx].delta_cost < cost_up0) {
          cost_up0 = coef_info[scan_idx].delta_cost;
          si_up0 = scan_idx;
        }
      }
    }
  }
  int64_t costsaving = RDCOST(rdmult, ratesaving, 0);
  if (cost + costsaving < cost_tune) {
    cost_tune = cost + costsaving;
    si_tune = si;
  }
  bool disable = false;
  if (cost_up0 < cost_tune)  // no extra saving for sig
  {
    si_tune = si_up0;
    cost_tune = cost_up0;
    disable = true;
  }

  // modify
  if (si_tune == -1)  // not find any tunable position.
  {
    return false;
  } else {
    t_cand->scan_idx = si_tune;
    t_cand->qcoeff = coef_info[si_tune].qc;
    t_cand->dqcoeff = coef_info[si_tune].dqc;
    t_cand->rate = coef_info[si_tune].delta_rate;
    t_cand->cost = cost_tune;
    if (!disable) {
      t_cand->rate += ratesaving;
    }
    return true;
  }
}

// This function finds best candidate for tuning among non-DC
// positions when current region has more than PHTHRESH non-zero
// coefficients.
static AVM_FORCE_INLINE bool region_nz_plus(const int eob, const int ratesaving,
                                            coeff_info *coef_info,
                                            tune_cand *t_cand,
                                            const int64_t rdmult) {
  int64_t cost = INT64_MAX >> 1;
  int find_si = -1;
  for (int scan_idx = eob - 1; scan_idx > 0; --scan_idx) {
    if (coef_info[scan_idx].tunable && coef_info[scan_idx].delta_cost < cost) {
      cost = coef_info[scan_idx].delta_cost;
      find_si = scan_idx;
    }
  }

  if (find_si == -1) {
    return false;
  }
  t_cand->scan_idx = find_si;
  t_cand->qcoeff = coef_info[find_si].qc;
  t_cand->dqcoeff = coef_info[find_si].dqc;
  t_cand->rate = coef_info[find_si].delta_rate + ratesaving;
  t_cand->cost = cost + RDCOST(rdmult, ratesaving, 0);
  return true;
}

static AVM_FORCE_INLINE bool parity_hide_tb(
    const int eob, const int16_t *scan, uint8_t *levels, const int bwl,
    const int64_t rdmult, const int shift, const LV_MAP_COEFF_COST *txb_costs,
    const LV_MAP_COEFF_COST *txb_costs_ph, const int32_t *dequant,
    const qm_val_t *iqmatrix, int dc_sign_ctx, const TX_CLASS tx_class,
    tran_low_t *qcoeff, tran_low_t *dqcoeff, const tran_low_t *tcoeff,
    coeff_info *coef_info, int *accu_rate, int plane, int hr_level_avg) {
  int nzsbb = 0, sum_abs1 = 0;
  for (int scan_idx = eob - 1; scan_idx > 0; --scan_idx) {
    const int blkpos = scan[scan_idx];
    if (qcoeff[blkpos]) {
      ++nzsbb;
      sum_abs1 += AVMMIN(abs(qcoeff[blkpos]), MAX_BASE_BR_RANGE);
    }
  }
  int hidepos = scan[0], rate_cur = 0;
  bool needtune = (qcoeff[hidepos] & 1) != (sum_abs1 & 1);
  if (nzsbb < PHTHRESH - 1 ||
      (!needtune && nzsbb == PHTHRESH - 1))  // disable coef_info for this sbb
  {
    return false;  // not hide
  }

  const int ratesaving =
      rate_save(txb_costs, txb_costs_ph, qcoeff[hidepos], bwl, hidepos, levels,
                dc_sign_ctx, tx_class, &rate_cur, plane, hr_level_avg);

  if (!needtune && nzsbb >= PHTHRESH) {
    *accu_rate += ratesaving;
    return true;  // hide
  }

  tune_cand t_cand_dc = { 0 }, t_cand_non_dc = { 0 };
  t_cand_dc.cost = INT64_MAX;
  t_cand_non_dc.cost = INT64_MAX;
  // we change the quantized level's parity to check the rate change.
  if (nzsbb >= PHTHRESH) {
    cost_hide_par(qcoeff[hidepos], dqcoeff[hidepos], tcoeff[hidepos], shift,
                  txb_costs, hidepos, txb_costs_ph, dc_sign_ctx, tx_class,
                  levels, bwl, rdmult, dequant, iqmatrix, &t_cand_dc, rate_cur,
                  hr_level_avg);
  }

  // we change the level candidates to check the cost change.
  if (nzsbb == PHTHRESH - 1) {
    region_nz_minus(eob, qcoeff, ratesaving, scan, coef_info, &t_cand_non_dc,
                    rdmult);
  }
  if (nzsbb == PHTHRESH) {
    region_nz_equal(eob, qcoeff, ratesaving, scan, coef_info, &t_cand_non_dc,
                    rdmult);
  }
  if (nzsbb > PHTHRESH) {
    region_nz_plus(eob, ratesaving, coef_info, &t_cand_non_dc, rdmult);
  }
  tune_cand *best =
      t_cand_dc.cost < t_cand_non_dc.cost ? &t_cand_dc : &t_cand_non_dc;

  if (nzsbb == PHTHRESH - 1 && best->cost > 0) {
    assert(nzsbb == PHTHRESH - 1);
    return false;
  } else {
    int tune_pos = scan[best->scan_idx];
    qcoeff[tune_pos] = best->qcoeff;
    dqcoeff[tune_pos] = best->dqcoeff;
    *accu_rate += best->rate;
    levels[get_padded_idx(tune_pos, bwl)] =
        AVMMIN(abs(best->qcoeff), UINT8_MAX);

    return true;
  }
}

/*
 Helper function to aid coefficient optimization over the quantized coefficient
 samples when the transform type is 2D IDTX. See av2_optimize_fsc(...).
 */
int av2_optimize_fsc_block(const struct AV2_COMP *cpi, MACROBLOCK *x, int plane,
                           int block, TX_SIZE tx_size, TX_TYPE tx_type,
                           const TXB_CTX *const txb_ctx, int *rate_cost,
                           int sharpness) {
  MACROBLOCKD *xd = &x->e_mbd;
  const struct macroblock_plane *p = &x->plane[plane];
  const SCAN_ORDER *scan_order = get_scan(tx_size, tx_type.primary_tx);
  const int16_t *scan = scan_order->scan;
  const int shift = av2_get_tx_scale(tx_size);
  int eob = p->eobs[block];
  int bob_code = p->bobs[block];
  int bob = av2_get_max_eob(tx_size) - bob_code;
  int hr_level_avg = 0;
  const int32_t *dequant = p->dequant_QTX;
  const qm_val_t *iqmatrix = av2_get_iqmatrix(
      &cpi->common.quant_params, xd, plane, tx_size, tx_type.primary_tx);
  const int block_offset = BLOCK_OFFSET(block);
  tran_low_t *qcoeff = p->qcoeff + block_offset;
  tran_low_t *dqcoeff = p->dqcoeff + block_offset;
  const tran_low_t *tcoeff = p->coeff + block_offset;
  const CoeffCosts *coeff_costs = &x->coeff_costs;
  const AV2_COMMON *cm = &cpi->common;
  const PLANE_TYPE plane_type = get_plane_type(plane);
  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  const MB_MODE_INFO *mbmi = xd->mi[0];
  const int bwl = get_txb_bwl(tx_size);
  const int width = get_txb_wide(tx_size);
  const int height = get_txb_high(tx_size);
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int is_fsc =
      ((cm->seq_params.enable_fsc &&
        xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] &&
        plane == PLANE_TYPE_Y) ||
       use_inter_fsc(&cpi->common, plane, tx_type.primary_tx, is_inter));
  const LV_MAP_COEFF_COST *txb_costs =
      &coeff_costs->coeff_costs[txs_ctx][plane_type];
  const int eob_multi_size = txsize_log2_minus4[tx_size];
  const LV_MAP_EOB_COST *txb_eob_costs =
      &coeff_costs->eob_costs[eob_multi_size][plane_type];
  const int rshift =
      (sharpness +
       (cpi->oxcf.q_cfg.aq_mode == VARIANCE_AQ && mbmi->segment_id < 4
            ? 7 - mbmi->segment_id
            : 2) +
       (cpi->oxcf.q_cfg.aq_mode != VARIANCE_AQ &&
                cpi->oxcf.q_cfg.deltaq_mode == DELTA_Q_PERCEPTUAL &&
                cm->delta_q_info.delta_q_present_flag && x->sb_energy_level < 0
            ? (3 - x->sb_energy_level)
            : 0));
  int64_t rdmult = av2_compute_rdmult_for_plane(
      x->rdmult, plane_rd_mult[is_inter][plane_type], xd->bd, rshift);
  rdmult = av2_scale_resized_txb_rdmult(cpi, rdmult);
  uint8_t levels_buf[TX_PAD_2D];
  int8_t signs_buf[TX_PAD_2D];
  uint8_t *const levels = set_levels(levels_buf, width);
  int8_t *const signs = set_signs(signs_buf, width);
  av2_txb_init_levels_signs(qcoeff, width, height, levels_buf, signs_buf);
  int txb_skip_ctx = txb_ctx->txb_skip_ctx;
  const int pred_mode_ctx =
      (is_inter || mbmi->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
  int non_skip_cost = txb_costs->txb_skip_cost[pred_mode_ctx][txb_skip_ctx][0];
  int skip_cost = txb_costs->txb_skip_cost[pred_mode_ctx][txb_skip_ctx][1];
  const int bob_cost =
      get_eob_cost(bob_code, txb_eob_costs, txb_costs, is_inter, tx_size);
  int accu_rate = bob_cost;
  int64_t accu_dist = 0;
  int si = bob;
  const int ci = scan[si];
  const tran_low_t qc = qcoeff[ci];
  const tran_low_t abs_qc = abs(qc);
  const int sign = qc < 0;
  const int max_nz_num = 8;
  int nz_num = 1;
  int nz_ci[9] = { ci, 0, 0, 0, 0, 0, 0, 0, 0 };
  if (abs_qc >= 2) {
    update_coeff_fsc_general(&accu_rate, &accu_dist, si, bob, bwl, height,
                             rdmult, shift, dequant, scan, txb_costs, tcoeff,
                             qcoeff, dqcoeff, levels, signs, iqmatrix,
                             &hr_level_avg);
    ++si;
  } else {
    assert(abs_qc == 1);
    const int coeff_ctx = get_lower_levels_ctx_bob(bwl, height, si);
    accu_rate += get_coeff_cost_bob(ci, abs_qc, sign, coeff_ctx, txb_costs, bwl,
                                    levels, signs);
    const tran_low_t tqc = tcoeff[ci];
    const tran_low_t dqc = dqcoeff[ci];
    const int64_t dist = get_coeff_dist(tqc, dqc, shift);
    const int64_t dist0 = get_coeff_dist(tqc, 0, shift);
    accu_dist += dist - dist0;
    ++si;
  }

  // Move BOB
  for (; si < eob && nz_num <= max_nz_num; ++si) {
    update_coeff_bob(&accu_rate, &accu_dist, &bob_code, &eob, &nz_num, nz_ci,
                     si, bwl, height, rdmult, shift, dequant, scan,
                     txb_eob_costs, txb_costs, tcoeff, qcoeff, dqcoeff, levels,
                     signs, sharpness, iqmatrix, tx_size, is_inter,
                     &hr_level_avg);
  }

  update_skip(&accu_rate, accu_dist, &eob, nz_num, nz_ci, rdmult, skip_cost,
              non_skip_cost, qcoeff, dqcoeff, sharpness);

  for (; si < eob; ++si) {
    update_coeff_fsc_general(&accu_rate, &accu_dist, si, bob, bwl, height,
                             rdmult, shift, dequant, scan, txb_costs, tcoeff,
                             qcoeff, dqcoeff, levels, signs, iqmatrix,
                             &hr_level_avg);
  }

  if (eob == 0) {
    accu_rate += skip_cost;
  } else {
    const int tx_type_cost = get_tx_type_cost(x, xd, plane, tx_size, tx_type,
                                              cm->features.reduced_tx_set_used,
                                              eob, bob_code, is_fsc);
    accu_rate += non_skip_cost + tx_type_cost;
  }
  p->eobs[block] = eob;
  p->bobs[block] = bob_code;
  p->txb_entropy_ctx[block] =
      av2_get_txb_entropy_context(qcoeff, scan_order, p->eobs[block]);
  *rate_cost = accu_rate;
  return eob;
}

static AVM_FORCE_INLINE void get_txb_skip_costs(
    const MACROBLOCK *x, const MACROBLOCKD *xd,
    const LV_MAP_COEFF_COST *txb_costs, int plane, int block, int txb_skip_ctx,
    int is_inter, int *non_skip_cost, int *skip_cost) {
  if (plane == AVM_PLANE_V) {
    txb_skip_ctx +=
        (x->plane[AVM_PLANE_U].eobs[block] ? V_TXB_SKIP_CONTEXT_OFFSET : 0);
    *non_skip_cost = txb_costs->v_txb_skip_cost[txb_skip_ctx][0];
    *skip_cost = txb_costs->v_txb_skip_cost[txb_skip_ctx][1];
  } else {
    const int pred_mode_ctx =
        (is_inter || xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
    *non_skip_cost = txb_costs->txb_skip_cost[pred_mode_ctx][txb_skip_ctx][0];
    *skip_cost = txb_costs->txb_skip_cost[pred_mode_ctx][txb_skip_ctx][1];
  }
}

static AVM_FORCE_INLINE uint8_t get_dc_entropy_context(tran_low_t dc) {
  int cul_level = AVMMIN(COEFF_CONTEXT_MASK, abs(dc));
  set_dc_sign(&cul_level, dc);
  return (uint8_t)cul_level;
}

static AVM_FORCE_INLINE int finalize_txb_opt(
    const AV2_COMMON *cm, MACROBLOCK *x, MACROBLOCKD *xd,
    struct macroblock_plane *p, int plane, int block, TX_SIZE tx_size,
    TX_TYPE tx_type, CctxType cctx_type, const SCAN_ORDER *scan_order,
    const tran_low_t *qcoeff, int eob, int is_inter, int non_skip_cost,
    int skip_cost, int accu_rate, int *rate_cost) {
  const int bob_code = p->bobs[block];
  if (tx_type.primary_tx == IDTX) {
    set_bob(x, plane, block, tx_size, tx_type.primary_tx);
  }
  if (eob == 0) {
    accu_rate += skip_cost;
    p->txb_entropy_ctx[block] = 0;
  } else {
    const int is_fsc = ((cm->seq_params.enable_fsc &&
                         xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] &&
                         plane == PLANE_TYPE_Y) ||
                        use_inter_fsc(cm, plane, tx_type.primary_tx, is_inter));
    accu_rate +=
        non_skip_cost + get_tx_type_cost(x, xd, plane, tx_size, tx_type,
                                         cm->features.reduced_tx_set_used, eob,
                                         bob_code, is_fsc);
    p->txb_entropy_ctx[block] =
        (eob == 1) ? get_dc_entropy_context(qcoeff[0])
                   : av2_get_txb_entropy_context(qcoeff, scan_order, eob);
  }
  p->eobs[block] = eob;
  *rate_cost = accu_rate +
               get_cctx_type_cost(cm, x, xd, plane, tx_size, block, cctx_type);
  return eob;
}

static AVM_NOINLINE int optimize_txb_multi(const struct AV2_COMP *cpi,
                                           MACROBLOCK *x, int plane, int block,
                                           TX_SIZE tx_size, TX_TYPE tx_type,
                                           CctxType cctx_type,
                                           const TXB_CTX *const txb_ctx,
                                           int *rate_cost, int sharpness,
                                           int64_t rdmult, int is_inter);

int av2_optimize_txb_new(const struct AV2_COMP *cpi, MACROBLOCK *x, int plane,
                         int block, TX_SIZE tx_size, TX_TYPE tx_type,
                         CctxType cctx_type, const TXB_CTX *const txb_ctx,
                         int *rate_cost, int sharpness) {
  MACROBLOCKD *xd = &x->e_mbd;
  struct macroblock_plane *p = &x->plane[plane];
  int eob = p->eobs[block];
  // This function is not called if eob = 0.
  assert(eob > 0);

  const AV2_COMMON *cm = &cpi->common;
  const PLANE_TYPE plane_type = get_plane_type(plane);
  const MB_MODE_INFO *mbmi = xd->mi[0];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int rshift =
      (sharpness +
       (cpi->oxcf.q_cfg.aq_mode == VARIANCE_AQ && mbmi->segment_id < 4
            ? 7 - mbmi->segment_id
            : 2) +
       (cpi->oxcf.q_cfg.aq_mode != VARIANCE_AQ &&
                cpi->oxcf.q_cfg.deltaq_mode == DELTA_Q_PERCEPTUAL &&
                cm->delta_q_info.delta_q_present_flag && x->sb_energy_level < 0
            ? (3 - x->sb_energy_level)
            : 0));
  int64_t rdmult = av2_compute_rdmult_for_plane(
      x->rdmult, plane_rd_mult[is_inter][plane_type], xd->bd, rshift);
  rdmult = av2_scale_resized_txb_rdmult(cpi, rdmult);

  if (eob > 1) {
    return optimize_txb_multi(cpi, x, plane, block, tx_size, tx_type, cctx_type,
                              txb_ctx, rate_cost, sharpness, rdmult, is_inter);
  }

  // Fast path for eob == 1 (DC-only): avoids levels_buf allocation and
  // multi-coefficient trellis passes.
  const int block_offset = BLOCK_OFFSET(block);
  tran_low_t *qcoeff = p->qcoeff + block_offset;
  tran_low_t *dqcoeff = p->dqcoeff + block_offset;
  const tran_low_t *tcoeff = p->coeff + block_offset;
  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  const TX_CLASS tx_class = tx_type_to_class[tx_type.primary_tx];
  const int bwl = get_txb_bwl(tx_size);
  const int shift = av2_get_tx_scale(tx_size);
  const LV_MAP_COEFF_COST *txb_costs =
      &x->coeff_costs.coeff_costs[txs_ctx][plane_type];
  const int eob_multi_size = txsize_log2_minus4[tx_size];
  int accu_rate = x->coeff_costs.eob_costs[eob_multi_size][plane_type]
                      .eob_cost[is_inter][0];
  int64_t accu_dist = 0;

  const tran_low_t qc = qcoeff[0];
  const tran_low_t abs_qc = abs(qc);
  const int sign = qc < 0;
  const tran_low_t tqc = tcoeff[0];
  const tran_low_t dqc = dqcoeff[0];
  const int64_t dist = get_coeff_dist(tqc, dqc, shift);
  const int64_t dist0 = get_coeff_dist(tqc, 0, shift);
  const int rate =
      get_coeff_cost_eob(0, abs_qc, sign, 0, txb_ctx->dc_sign_ctx, txb_costs,
                         bwl, tx_class, plane, /*limits=*/1);
  if (abs_qc >= 2) {
    const qm_val_t *iqmatrix = av2_get_iqmatrix(&cm->quant_params, xd, plane,
                                                tx_size, tx_type.primary_tx);
    const int dqv = get_dqv(p->dequant_QTX, 0, iqmatrix);
    tran_low_t qc_low, dqc_low;
    get_qc_dqc_low(abs_qc, sign, dqv, shift, &qc_low, &dqc_low);
    const int64_t dist_low = get_coeff_dist(tqc, dqc_low, shift);
    const int rate_low =
        get_coeff_cost_eob(0, abs_qc - 1, sign, 0, txb_ctx->dc_sign_ctx,
                           txb_costs, bwl, tx_class, plane, /*limits=*/1);
    if (RDCOST(rdmult, rate_low, dist_low) < RDCOST(rdmult, rate, dist)) {
      qcoeff[0] = qc_low;
      dqcoeff[0] = dqc_low;
      accu_rate += rate_low;
      accu_dist = dist_low - dist0;
    } else {
      accu_rate += rate;
      accu_dist = dist - dist0;
    }
  } else {
    assert(abs_qc == 1);
    accu_rate += rate;
    accu_dist = dist - dist0;
  }

  int non_skip_cost, skip_cost;
  get_txb_skip_costs(x, xd, txb_costs, plane, block, txb_ctx->txb_skip_ctx,
                     is_inter, &non_skip_cost, &skip_cost);
  if (sharpness == 0 &&
      RDCOST(rdmult, skip_cost, 0) <
          RDCOST(rdmult, accu_rate + non_skip_cost, accu_dist)) {
    qcoeff[0] = 0;
    dqcoeff[0] = 0;
    eob = 0;
    accu_rate = 0;
  }
  return finalize_txb_opt(cm, x, xd, p, plane, block, tx_size, tx_type,
                          cctx_type, /*scan_order=*/NULL, qcoeff, eob, is_inter,
                          non_skip_cost, skip_cost, accu_rate, rate_cost);
}

static AVM_NOINLINE int optimize_txb_multi(const struct AV2_COMP *cpi,
                                           MACROBLOCK *x, int plane, int block,
                                           TX_SIZE tx_size, TX_TYPE tx_type,
                                           CctxType cctx_type,
                                           const TXB_CTX *const txb_ctx,
                                           int *rate_cost, int sharpness,
                                           int64_t rdmult, int is_inter) {
  MACROBLOCKD *xd = &x->e_mbd;
  struct macroblock_plane *p = &x->plane[plane];
  const SCAN_ORDER *scan_order = get_scan(tx_size, tx_type.primary_tx);
  const int16_t *scan = scan_order->scan;
  const int shift = av2_get_tx_scale(tx_size);
  int eob = p->eobs[block];
  assert(eob > 1);
  const int32_t *dequant = p->dequant_QTX;
  const qm_val_t *iqmatrix = av2_get_iqmatrix(
      &cpi->common.quant_params, xd, plane, tx_size, tx_type.primary_tx);
  const int block_offset = BLOCK_OFFSET(block);
  tran_low_t *qcoeff = p->qcoeff + block_offset;
  tran_low_t *dqcoeff = p->dqcoeff + block_offset;
  const tran_low_t *tcoeff = p->coeff + block_offset;
  const CoeffCosts *coeff_costs = &x->coeff_costs;

  const AV2_COMMON *cm = &cpi->common;
  const PLANE_TYPE plane_type = get_plane_type(plane);
  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  const TX_CLASS tx_class = tx_type_to_class[tx_type.primary_tx];
  const int bwl = get_txb_bwl(tx_size);
  const int width = get_txb_wide(tx_size);
  const int height = get_txb_high(tx_size);
  assert(width == (1 << bwl));
  int hr_level_avg = 0;
  const LV_MAP_COEFF_COST *txb_costs =
      &coeff_costs->coeff_costs[txs_ctx][plane_type];
  const int eob_multi_size = txsize_log2_minus4[tx_size];
  const LV_MAP_EOB_COST *txb_eob_costs =
      &coeff_costs->eob_costs[eob_multi_size][plane_type];
  const LV_MAP_COEFF_COST *txb_costs_ph =
      &coeff_costs->coeff_costs[0][plane_type];

  bool enable_parity_hiding =
      cm->features.allow_parity_hiding &&
      !xd->lossless[xd->mi[0]->segment_id] && plane == PLANE_TYPE_Y &&
      ph_allowed_tx_types[tx_type.primary_tx] && (eob > PHTHRESH);
  coeff_info *coef_info = x->coef_info;
  if (UNLIKELY(enable_parity_hiding)) {
    for (int scan_idx = 0; scan_idx < eob; scan_idx++) {
      coef_info[scan_idx].tunable = false;
      coef_info[scan_idx].upround = false;
    }
  }

  uint8_t levels_buf[TX_PAD_2D];
  uint8_t *const levels = set_levels(levels_buf, width);
  const int init_h4 =
      get_active_txb_height4(scan, eob, bwl, width, height, tx_class);
  av2_txb_init_levels(qcoeff, width, init_h4, levels);

  const int eob_cost =
      get_eob_cost(eob, txb_eob_costs, txb_costs, is_inter, tx_size);
  int accu_rate = eob_cost;
  int64_t accu_dist = 0;
  int si = eob - 1;
  const int ci = scan[si];
  const tran_low_t qc = qcoeff[ci];
  const tran_low_t abs_qc = abs(qc);
  const int sign = qc < 0;
  const int max_nz_num = 2;
  int nz_num = 1;
  int nz_ci[3] = { ci, 0, 0 };
  if (abs_qc >= 2) {
    update_coeff_general(&accu_rate, &accu_dist, si, eob, tx_class, bwl, height,
                         rdmult, shift, txb_ctx->dc_sign_ctx, dequant, scan,
                         txb_costs, tcoeff, qcoeff, dqcoeff, levels, iqmatrix,
                         plane, coef_info, enable_parity_hiding, &hr_level_avg);
    --si;
  } else {
    assert(abs_qc == 1);
    const int coeff_ctx = get_lower_levels_ctx_eob(bwl, height, si);
    const int row = ci >> bwl;
    const int col = ci - (row << bwl);
    const int limits = get_lf_limits(row, col, tx_class, plane);
    accu_rate +=
        get_coeff_cost_eob(ci, abs_qc, sign, coeff_ctx, txb_ctx->dc_sign_ctx,
                           txb_costs, bwl, tx_class, plane, limits);
    const tran_low_t tqc = tcoeff[ci];
    const tran_low_t dqc = dqcoeff[ci];
    const int64_t dist = get_coeff_dist(tqc, dqc, shift);
    const int64_t dist0 = get_coeff_dist(tqc, 0, shift);
    accu_dist += dist - dist0;
    --si;
  }

  assert(tx_class < TX_CLASSES);
  update_coeff_eob_facade(&accu_rate, &accu_dist, &eob, &nz_num, nz_ci, &si,
                          tx_size, is_inter, tx_class, txb_ctx->dc_sign_ctx,
                          rdmult, shift, dequant, scan, txb_eob_costs,
                          txb_costs, tcoeff, qcoeff, dqcoeff, levels, sharpness,
                          iqmatrix, plane, coef_info, enable_parity_hiding,
                          max_nz_num, &hr_level_avg);

  int non_skip_cost, skip_cost;
  get_txb_skip_costs(x, xd, txb_costs, plane, block, txb_ctx->txb_skip_ctx,
                     is_inter, &non_skip_cost, &skip_cost);
  if (si == -1 && nz_num <= max_nz_num) {
    update_skip(&accu_rate, accu_dist, &eob, nz_num, nz_ci, rdmult, skip_cost,
                non_skip_cost, qcoeff, dqcoeff, sharpness);
  }

  update_coeff_simple_facade(&accu_rate, &si, eob, tx_class, bwl, rdmult, shift,
                             dequant, scan, txb_costs, tcoeff, qcoeff, dqcoeff,
                             levels, iqmatrix, coef_info, enable_parity_hiding,
                             plane, &hr_level_avg);

  // DC position
  if (si == 0) {
    // no need to update accu_dist because it's not used after this point
    int64_t dummy_dist = 0;
    update_coeff_general(&accu_rate, &dummy_dist, si, eob, tx_class, bwl,
                         height, rdmult, shift, txb_ctx->dc_sign_ctx, dequant,
                         scan, txb_costs, tcoeff, qcoeff, dqcoeff, levels,
                         iqmatrix, plane, coef_info, enable_parity_hiding,
                         &hr_level_avg);
  }

  if (UNLIKELY(enable_parity_hiding)) {
    parity_hide_tb(eob, scan, levels, bwl, rdmult, shift, txb_costs,
                   txb_costs_ph, dequant, iqmatrix, txb_ctx->dc_sign_ctx,
                   tx_class, qcoeff, dqcoeff, tcoeff, coef_info, &accu_rate,
                   plane, hr_level_avg);
  }

  return finalize_txb_opt(cm, x, xd, p, plane, block, tx_size, tx_type,
                          cctx_type, scan_order, qcoeff, eob, is_inter,
                          non_skip_cost, skip_cost, accu_rate, rate_cost);
}

uint8_t av2_get_txb_entropy_context(const tran_low_t *qcoeff,
                                    const SCAN_ORDER *scan_order, int eob) {
  if (eob == 0) return 0;
  const tran_low_t dc = qcoeff[0];
  int cul_level = abs(dc);
  if (cul_level < COEFF_CONTEXT_MASK) {
    const int16_t *const scan = scan_order->scan;
    for (int c = 1; c < eob; ++c) {
      cul_level += abs(qcoeff[scan[c]]);
      if (cul_level >= COEFF_CONTEXT_MASK) {
        cul_level = COEFF_CONTEXT_MASK;
        break;
      }
    }
  } else {
    cul_level = COEFF_CONTEXT_MASK;
  }

  set_dc_sign(&cul_level, dc);

  return (uint8_t)cul_level;
}

// Update counts of cctx types
static void update_cctx_type_count(const AV2_COMMON *cm, MACROBLOCKD *xd,
                                   int blk_row, int blk_col, TX_SIZE tx_size,
                                   FRAME_COUNTS *counts,
                                   uint8_t allow_update_cdf) {
  const MB_MODE_INFO *mbmi = xd->mi[0];
  FRAME_CONTEXT *fc = xd->tile_ctx;
#if !CONFIG_ENTROPY_STATS
  (void)counts;
#endif  // !CONFIG_ENTROPY_STATS
  if (!xd->lossless[mbmi->segment_id] &&
      !mbmi->skip_txfm[xd->tree_type == CHROMA_PART] &&
      !segfeature_active(&cm->seg, mbmi->segment_id, SEG_LVL_SKIP)) {
    const CctxType cctx_type = av2_get_cctx_type(xd, blk_row, blk_col);
    (void)tx_size;
    if (allow_update_cdf) update_cdf(fc->cctx_type_cdf, cctx_type, CCTX_TYPES);
#if CONFIG_ENTROPY_STATS
    ++counts->cctx_type[cctx_type];
#endif  // CONFIG_ENTROPY_STATS
  }
}

// This function updates the cdf for a 'secondary tx set'
static void update_sec_tx_set_cdf(MACROBLOCKD *xd, FRAME_CONTEXT *fc,
                                  MB_MODE_INFO *mbmi, TX_SIZE tx_size,
                                  TX_TYPE tx_type) {
  assert(av2_tx_type_in_range(tx_type.primary_tx, tx_type.sec_tx,
                              tx_type.sec_set, tx_size_wide[tx_size],
                              tx_size_high[tx_size]));
  uint8_t stx_set_flag = tx_type.sec_set;
  if (tx_type.primary_tx == ADST_ADST) stx_set_flag -= IST_SET_SIZE;
  uint8_t intra_mode = get_intra_mode(mbmi, PLANE_TYPE_Y);
  if (!is_inter_block(mbmi, xd->tree_type) && tx_size_wide[tx_size] >= 8 &&
      tx_size_high[tx_size] >= 8 && tx_type.primary_tx == ADST_ADST) {
    update_cdf(fc->most_probable_stx_set_cdf_ADST_ADST,
               most_probable_stx_mapping_ADST_ADST[intra_mode][stx_set_flag],
               IST_REDUCED_SET_SIZE);
  } else {
    update_cdf(fc->most_probable_stx_set_cdf,
               most_probable_stx_mapping[intra_mode][stx_set_flag],
               IST_SET_SIZE);
  }
}

static void update_tx_type_count(const AV2_COMP *cpi, const AV2_COMMON *cm,
                                 MACROBLOCKD *xd, int blk_row, int blk_col,
                                 int plane, TX_SIZE tx_size,
                                 FRAME_COUNTS *counts, uint8_t allow_update_cdf,
                                 int eob, int bob_code, int is_fsc) {
  MB_MODE_INFO *mbmi = xd->mi[0];
  int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int reduced_tx_set_used =
      is_reduced_tx_set_used(cm, get_plane_type(plane));
  FRAME_CONTEXT *fc = xd->tile_ctx;
#if !CONFIG_ENTROPY_STATS
  (void)counts;
#endif  // !CONFIG_ENTROPY_STATS

  // Only y plane's tx_type is updated
  if (plane > 0) return;
  const TX_TYPE tx_type = av2_get_tx_type(xd, PLANE_TYPE_Y, blk_row, blk_col,
                                          tx_size, reduced_tx_set_used);
  if (is_inter) {
    if (cpi->oxcf.txfm_cfg.use_inter_dct_only) {
      assert(tx_type.primary_tx == DCT_DCT && tx_type.sec_tx == 0);
    }
  } else {
    if (cpi->oxcf.txfm_cfg.use_intra_dct_only) {
      assert(tx_type.primary_tx == DCT_DCT ||
             (cm->seq_params.enable_idtx_intra && tx_type.primary_tx == IDTX));
    } else if (cpi->oxcf.txfm_cfg.use_intra_default_tx_only) {
      const PRIMARY_TX_TYPE default_type = get_default_tx_type(
          PLANE_TYPE_Y, xd, tx_size, cpi->is_screen_content_type);
      (void)default_type;
      // assert(tx_type.primary_tx == default_type);
    }
  }

  if (xd->lossless[mbmi->segment_id]) {
    if (is_inter && tx_size == TX_4X4) {
      update_cdf(xd->tile_ctx->lossless_inter_tx_type_cdf,
                 tx_type.primary_tx == IDTX, 2);
    }
    return;
  }

  if (get_ext_tx_types(tx_size, is_inter, reduced_tx_set_used) > 1 &&
      !mbmi->skip_txfm[xd->tree_type == CHROMA_PART] &&
      !segfeature_active(&cm->seg, mbmi->segment_id, SEG_LVL_SKIP)) {
    const int eset = get_ext_tx_set(tx_size, is_inter, reduced_tx_set_used);
    if (eset > 0) {
      const TxSetType tx_set_type =
          av2_get_ext_tx_set_type(tx_size, is_inter, reduced_tx_set_used);
      const TX_SIZE tx_size_sqr_up = txsize_sqr_up_map[tx_size];
      if (is_inter) {
        const int esc_eob = is_fsc ? bob_code : eob;
        const int eob_tx_ctx =
            get_lp2tx_ctx(tx_size, get_txb_bwl(tx_size), esc_eob);
        if (tx_set_type != EXT_TX_SET_LONG_SIDE_64 &&
            tx_set_type != EXT_TX_SET_LONG_SIDE_32) {
          if (allow_update_cdf) {
            int tx_type_idx = av2_ext_tx_ind[tx_set_type][tx_type.primary_tx];
            if (eset == 1 || eset == 2) {
              int tx_set = tx_type_idx < INTER_TX_TYPE_INDEX_COUNT ? 0 : 1;
              update_cdf(fc->inter_tx_type_set[eset - 1][eob_tx_ctx]
                                              [txsize_sqr_map[tx_size]],
                         tx_set, 2);
#if CONFIG_ENTROPY_STATS
              ++counts->inter_tx_type_set[eset - 1][eob_tx_ctx]
                                         [txsize_sqr_map[tx_size]][tx_set];
#endif
              if (tx_set == 0) {
                update_cdf(fc->inter_tx_type_idx[eset - 1][eob_tx_ctx],
                           tx_type_idx, INTER_TX_TYPE_INDEX_COUNT);
#if CONFIG_ENTROPY_STATS
                ++counts->inter_tx_type_idx[eset - 1][eob_tx_ctx][tx_type_idx];
#endif
              } else {
                (eset == 1)
                    ? update_cdf(fc->inter_tx_type_offset_1[eob_tx_ctx],
                                 tx_type_idx - INTER_TX_TYPE_INDEX_COUNT,
                                 INTER_TX_TYPE_OFFSET1_COUNT)
                    : update_cdf(fc->inter_tx_type_offset_2[eob_tx_ctx],
                                 tx_type_idx - INTER_TX_TYPE_INDEX_COUNT,
                                 INTER_TX_TYPE_OFFSET2_COUNT);
#if CONFIG_ENTROPY_STATS
                (eset == 1)
                    ? ++counts
                            ->inter_tx_type_offset_1[eob_tx_ctx]
                                                    [tx_type_idx -
                                                     INTER_TX_TYPE_INDEX_COUNT]
                    : ++counts
                            ->inter_tx_type_offset_2[eob_tx_ctx]
                                                    [tx_type_idx -
                                                     INTER_TX_TYPE_INDEX_COUNT];
#endif
              }
            } else {
              update_cdf(fc->inter_ext_tx_cdf[eset][eob_tx_ctx]
                                             [txsize_sqr_map[tx_size]],
                         tx_type_idx, av2_num_ext_tx_set[tx_set_type]);
#if CONFIG_ENTROPY_STATS
              ++counts->inter_ext_tx[eset][eob_tx_ctx][txsize_sqr_map[tx_size]]
                                    [tx_type_idx];
#endif
            }
          }
        } else {
          bool is_long_side_dct = is_dct_type(tx_size, tx_type.primary_tx);
          if (tx_size_sqr_up == TX_32X32) {
            if (allow_update_cdf) {
              update_cdf(fc->tx_ext_32_cdf[is_inter], is_long_side_dct, 2);
            }
#if CONFIG_ENTROPY_STATS
            ++counts->tx_ext_32[is_inter][is_long_side_dct];
#endif  // CONFIG_ENTROPY_STATS
          }

          int tx_type_idx = get_idx_from_txtype_for_large_txfm(
              tx_set_type, tx_type.primary_tx,
              is_long_side_dct);  // 0: DCT_DCT, 1: ADST, 2: FLIPADST,
                                  // 3: Identity
          if (allow_update_cdf) {
            update_cdf(fc->inter_ext_tx_short_side_cdf[eob_tx_ctx]
                                                      [txsize_sqr_map[tx_size]],
                       tx_type_idx, 4);
          }
#if CONFIG_ENTROPY_STATS
          ++counts->inter_ext_tx_short_side[eob_tx_ctx][txsize_sqr_map[tx_size]]
                                           [tx_type_idx];
#endif  // CONFIG_ENTROPY_STATS
        }
        // Modified condition for CDF update
        if (allow_update_cdf && cm->seq_params.enable_inter_ist &&
            block_signals_sec_tx_type(xd, tx_size, tx_type.primary_tx, eob)) {
          update_cdf(fc->stx_cdf[is_inter][txsize_sqr_map[tx_size]],
                     tx_type.sec_tx, STX_TYPES);
        }
      } else {
        if (mbmi->fsc_mode[xd->tree_type == CHROMA_PART] && allow_update_cdf) {
          return;
        }
        if (cm->features.reduced_tx_set_used == 2 && allow_update_cdf) {
          return;
        }

        if (eob == 1 && allow_update_cdf) return;
        PREDICTION_MODE intra_dir;
        if (mbmi->is_wide_angle[0][mbmi->txb_idx])
          intra_dir = mbmi->mapped_intra_mode[0][mbmi->txb_idx];
        else
          intra_dir = mbmi->mode;
        if (tx_set_type != EXT_TX_SET_LONG_SIDE_64 &&
            tx_set_type != EXT_TX_SET_LONG_SIDE_32) {
#if CONFIG_ENTROPY_STATS
          const PRIMARY_TX_TYPE primary_tx_type = tx_type.primary_tx;
          ++counts->intra_ext_tx[eset][txsize_sqr_map[tx_size]]
                                [av2_tx_type_to_idx(primary_tx_type,
                                                    tx_set_type, intra_dir,
                                                    av2_size_class[tx_size])];
#endif  // CONFIG_ENTROPY_STATS
          if (allow_update_cdf) {
            update_cdf(
                fc->intra_ext_tx_cdf[eset +
                                     (cm->features.reduced_tx_set_used ? 1 : 0)]
                                    [txsize_sqr_map[tx_size]],
                av2_tx_type_to_idx(tx_type.primary_tx, tx_set_type, intra_dir,
                                   av2_size_class[tx_size]),
                cm->features.reduced_tx_set_used
                    ? av2_num_reduced_tx_set[cm->features.reduced_tx_set_used -
                                             1]
                    : av2_num_ext_tx_set_intra[tx_set_type]);
          }
        } else {
          bool is_long_side_dct = is_dct_type(tx_size, tx_type.primary_tx);
          if (tx_size_sqr_up == TX_32X32) {
            if (allow_update_cdf) {
              update_cdf(fc->tx_ext_32_cdf[is_inter], is_long_side_dct, 2);
            }
#if CONFIG_ENTROPY_STATS
            ++counts->tx_ext_32[is_inter][is_long_side_dct];
#endif  // CONFIG_ENTROPY_STATS
          }
          int tx_type_idx = get_idx_from_txtype_for_large_txfm(
              tx_set_type, tx_type.primary_tx,
              is_long_side_dct);  // 0: DCT_DCT, 1: ADST, 2: FLIPADST,
                                  // 3: Identity
          if (allow_update_cdf) {
            update_cdf(fc->intra_ext_tx_short_side_cdf[txsize_sqr_map[tx_size]],
                       tx_type_idx, 4);
          }
#if CONFIG_ENTROPY_STATS
          ++counts
                ->intra_ext_tx_short_side[txsize_sqr_map[tx_size]][tx_type_idx];
#endif  // CONFIG_ENTROPY_STATS
        }
        //  Modified condition for CDF update
        if (allow_update_cdf && cm->seq_params.enable_ist &&
            block_signals_sec_tx_type(xd, tx_size, tx_type.primary_tx, eob)) {
          update_cdf(fc->stx_cdf[is_inter][txsize_sqr_map[tx_size]],
                     tx_type.sec_tx, STX_TYPES);
          if (tx_type.sec_tx > 0)
            update_sec_tx_set_cdf(xd, fc, mbmi, tx_size, tx_type);
        }
      }
    }
  }
  // CDF update for txsize_sqr_up_map[tx_size] >= TX_32X32
  else if (!mbmi->skip_txfm[xd->tree_type == CHROMA_PART] &&
           !segfeature_active(&cm->seg, mbmi->segment_id, SEG_LVL_SKIP) &&
           (is_inter ? cm->seq_params.enable_inter_ist
                     : cm->seq_params.enable_ist) &&
           block_signals_sec_tx_type(xd, tx_size, tx_type.primary_tx, eob)) {
    if (eob == 1 && !is_inter && allow_update_cdf) return;
    if (allow_update_cdf) {
      update_cdf(fc->stx_cdf[is_inter][txsize_sqr_map[tx_size]], tx_type.sec_tx,
                 STX_TYPES);
      if (tx_type.sec_tx > 0 && !is_inter)
        update_sec_tx_set_cdf(xd, fc, mbmi, tx_size, tx_type);
    }
  }
}

#if CONFIG_ENTROPY_STATS
typedef enum { BR_LPS_MAIN, BR_LPS_LF, BR_LPS_SKIP } BrLpsKind;
#endif

static AVM_FORCE_INLINE void update_br_cdf(avm_cdf_prob *br_cdf, int base_range,
                                           uint8_t allow_update_cdf
#if CONFIG_ENTROPY_STATS
                                           ,
                                           FRAME_COUNTS *counts,
                                           BrLpsKind lps_kind, int ctx0,
                                           int br_ctx,
                                           unsigned int *multi_counts
#endif
) {
  for (int idx = 0; idx < COEFF_BASE_RANGE; idx += BR_CDF_SIZE - 1) {
    const int k = AVMMIN(base_range - idx, BR_CDF_SIZE - 1);
    if (allow_update_cdf) {
      update_cdf(br_cdf, k, BR_CDF_SIZE);
    }
#if CONFIG_ENTROPY_STATS
    for (int lps = 0; lps < BR_CDF_SIZE - 1; lps++) {
      if (lps_kind == BR_LPS_SKIP) {
        ++counts->coeff_lps_skip[ctx0][lps][br_ctx][lps == k];
      } else if (lps_kind == BR_LPS_LF) {
        ++counts->coeff_lps_lf[lps][br_ctx][lps == k];
      } else if (br_ctx < LEVEL_CONTEXTS) {
        ++counts->coeff_lps[ctx0][lps][br_ctx][lps == k];
      }
      if (lps == k) break;
    }
    ++multi_counts[k];
#endif  // CONFIG_ENTROPY_STATS
    if (k < BR_CDF_SIZE - 1) break;
  }
}

static AVM_FORCE_INLINE void update_skip_nz_br_sign(
    FRAME_CONTEXT *ec_ctx, int size_ctx, int coeff_ctx, tran_low_t v, int pos,
    int bwl, const uint8_t *levels, const int8_t *signs, bool is_bob,
    uint8_t allow_update_cdf, int *cul_level
#if CONFIG_ENTROPY_STATS
    ,
    ThreadData *td, int cdf_idx
#endif
) {
  const tran_low_t level = abs(v);
  if (is_bob) {
    const int sym = AVMMIN(level, 3) - 1;
    if (allow_update_cdf) {
      update_cdf(ec_ctx->coeff_base_bob_cdf[size_ctx][coeff_ctx], sym, 3);
    }
#if CONFIG_ENTROPY_STATS
    ++td->counts->coeff_base_bob_multi[cdf_idx][size_ctx][coeff_ctx][sym];
#endif
  } else {
    const int sym = AVMMIN(level, 3);
    if (allow_update_cdf) {
      update_cdf(ec_ctx->coeff_base_cdf_idtx[size_ctx][coeff_ctx], sym, 4);
    }
#if CONFIG_ENTROPY_STATS
    ++td->counts->coeff_base_multi_skip[cdf_idx][size_ctx][coeff_ctx][sym];
#endif
  }
  if (level) {
    if (*cul_level < COEFF_CONTEXT_MASK) *cul_level += level;
    if (level > NUM_BASE_LEVELS) {
      const int br_ctx = get_br_ctx_skip(levels, pos, bwl);
      update_br_cdf(ec_ctx->coeff_br_cdf_idtx[size_ctx][br_ctx],
                    level - 1 - NUM_BASE_LEVELS, allow_update_cdf
#if CONFIG_ENTROPY_STATS
                    ,
                    td->counts, BR_LPS_SKIP, size_ctx, br_ctx,
                    td->counts->coeff_lps_multi_skip[cdf_idx][size_ctx][br_ctx]
#endif
      );
    }
    const int idtx_sign = (v < 0) ? 1 : 0;
    const int idtx_sign_ctx = get_sign_ctx_skip(signs, levels, pos, bwl);
#if CONFIG_ENTROPY_STATS
    ++td->counts->idtx_sign[cdf_idx][size_ctx][idtx_sign_ctx][idtx_sign];
#endif  // CONFIG_ENTROPY_STATS
    if (allow_update_cdf) {
      update_cdf(ec_ctx->idtx_sign_cdf[size_ctx][idtx_sign_ctx], idtx_sign, 2);
    }
  }
}

void av2_update_and_record_txb_skip_context(int plane, int block, int blk_row,
                                            int blk_col, BLOCK_SIZE plane_bsize,
                                            TX_SIZE tx_size, void *arg) {
  struct tokenize_b_args *const args = arg;
  const AV2_COMP *cpi = args->cpi;
  const AV2_COMMON *cm = &cpi->common;
  ThreadData *const td = args->td;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  struct macroblock_plane *p = &x->plane[plane];
  struct macroblockd_plane *pd = &xd->plane[plane];
  const int eob = p->eobs[block];
  const int bob_code = p->bobs[block];
  const int block_offset = BLOCK_OFFSET(block);
  tran_low_t *qcoeff = p->qcoeff + block_offset;
  const PLANE_TYPE plane_type = pd->plane_type;
  const TX_TYPE tx_type =
      av2_get_tx_type(xd, plane_type, blk_row, blk_col, tx_size,
                      is_reduced_tx_set_used(cm, plane_type));
  const SCAN_ORDER *const scan_order = get_scan(tx_size, tx_type.primary_tx);
  tran_low_t *tcoeff;
  MB_MODE_INFO *mbmi = xd->mi[0];
  int is_inter = is_inter_block(mbmi, xd->tree_type);
  if (args->dry_run == OUTPUT_ENABLED) {
    TXB_CTX txb_ctx;
    get_txb_ctx(plane_bsize, tx_size, plane,
                pd->above_entropy_context + blk_col,
                pd->left_entropy_context + blk_row, &txb_ctx,
                mbmi->fsc_mode[xd->tree_type == CHROMA_PART] &&
                    cm->seq_params.enable_fsc);
    const int bwl = get_txb_bwl(tx_size);
    const int width = get_txb_wide(tx_size);
    const int height = get_txb_high(tx_size);
    const uint8_t allow_update_cdf = args->allow_update_cdf;
    const TX_SIZE txsize_ctx = get_txsize_entropy_ctx(tx_size);
    FRAME_CONTEXT *ec_ctx = xd->tile_ctx;
#if CONFIG_ENTROPY_STATS
    int cdf_idx = cm->coef_cdf_category;
    ++td->counts->txb_skip[cdf_idx][txsize_ctx][txb_ctx.txb_skip_ctx][eob == 0];
#endif  // CONFIG_ENTROPY_STATS
    if (allow_update_cdf) {
      const int pred_mode_ctx =
          (is_inter || mbmi->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
      update_cdf(
          ec_ctx->txb_skip_cdf[pred_mode_ctx][txsize_ctx][txb_ctx.txb_skip_ctx],
          eob == 0, 2);
    }
    CB_COEFF_BUFFER *cb_coef_buff = x->cb_coef_buff;
    const int txb_offset =
        x->mbmi_ext_frame->cb_offset[plane] / (TX_SIZE_W_MIN * TX_SIZE_H_MIN);
    uint16_t *eob_txb = cb_coef_buff->eobs[plane] + txb_offset;
    uint8_t *const entropy_ctx = cb_coef_buff->entropy_ctx[plane] + txb_offset;
    entropy_ctx[block] = txb_ctx.txb_skip_ctx;
    eob_txb[block] = eob;
    uint16_t *bob_txb = cb_coef_buff->bobs[plane] + txb_offset;
    bob_txb[block] = bob_code;

    if (eob == 0) {
      av2_set_entropy_contexts(xd, pd, plane, plane_bsize, tx_size, 0, blk_col,
                               blk_row);
      return;
    }
    assert(eob == av2_get_max_eob(tx_size));
    const int segment_id = mbmi->segment_id;
    const int seg_eob = av2_get_tx_eob(&cpi->common.seg, segment_id, tx_size);
    tran_low_t *tcoeff_txb =
        cb_coef_buff->tcoeff[plane] + x->mbmi_ext_frame->cb_offset[plane];
    tcoeff = tcoeff_txb + block_offset;
    memcpy(tcoeff, qcoeff, sizeof(*tcoeff) * seg_eob);

    update_tx_type_count(cpi, cm, xd, blk_row, blk_col, plane, tx_size,
                         td->counts, allow_update_cdf, eob, bob_code,
                         1 /* is_fsc */);
    const int16_t *const scan = scan_order->scan;
    // record tx type usage
    td->rd_counts.tx_type_used[tx_size][tx_type.primary_tx]++;
    int bob = av2_get_max_eob(tx_size) - bob_code;
#if CONFIG_ENTROPY_STATS
    av2_update_eob_context(cdf_idx, bob_code, tx_size, is_inter, plane_type,
                           ec_ctx, td->counts, allow_update_cdf);
#else
    av2_update_eob_context(bob_code, tx_size, is_inter, plane_type, ec_ctx,
                           allow_update_cdf);
#endif
#if !CONFIG_ENTROPY_STATS
    if (!allow_update_cdf) {
      const uint8_t cul_level =
          av2_get_txb_entropy_context(tcoeff, scan_order, eob);
      av2_set_entropy_contexts(xd, pd, plane, plane_bsize, tx_size, cul_level,
                               blk_col, blk_row);
      return;
    }
#endif
    uint8_t levels_buf[TX_PAD_2D];
    uint8_t *const levels = set_levels(levels_buf, width);
    int8_t signs_buf[TX_PAD_2D];
    int8_t *const signs = set_signs(signs_buf, width);
    av2_txb_init_levels_signs(tcoeff, width, height, levels_buf, signs_buf);

    DECLARE_ALIGNED(16, int8_t, coeff_contexts[MAX_TX_SQUARE]);
    av2_get_nz_map_contexts_skip(levels, scan, bob, eob, tx_size,
                                 coeff_contexts);
    const int size_ctx = AVMMIN(txsize_ctx, TX_16X16);
    int cul_level = 0;
    if (bob < eob) {
      const int pos0 = scan[bob];
      update_skip_nz_br_sign(ec_ctx, size_ctx, coeff_contexts[pos0],
                             qcoeff[pos0], pos0, bwl, levels, signs,
                             /*is_bob=*/true, allow_update_cdf, &cul_level
#if CONFIG_ENTROPY_STATS
                             ,
                             td, cdf_idx
#endif
      );
      for (int c = bob + 1; c < eob; ++c) {
        const int pos = scan[c];
        update_skip_nz_br_sign(ec_ctx, size_ctx, coeff_contexts[pos],
                               qcoeff[pos], pos, bwl, levels, signs,
                               /*is_bob=*/false, allow_update_cdf, &cul_level
#if CONFIG_ENTROPY_STATS
                               ,
                               td, cdf_idx
#endif
        );
      }
    }
    cul_level = AVMMIN(cul_level, COEFF_CONTEXT_MASK);
    set_dc_sign(&cul_level, qcoeff[0]);
    av2_set_entropy_contexts(xd, pd, plane, plane_bsize, tx_size,
                             (uint8_t)cul_level, blk_col, blk_row);
    return;
  }
  const uint8_t cul_level =
      av2_get_txb_entropy_context(qcoeff, scan_order, eob);
  av2_set_entropy_contexts(xd, pd, plane, plane_bsize, tx_size, cul_level,
                           blk_col, blk_row);
}

void update_coeff_ctx_hiden(TX_CLASS tx_class, const int16_t *scan, int bwl,
                            uint8_t *levels, int level,
                            base_ph_cdf_arr base_cdf_ph
#if CONFIG_ENTROPY_STATS
                            ,
                            ThreadData *const td, int cdf_idx
#endif  // CONFIG_ENTROPY_STATS
) {
  const int q_index = (level >> 1);
  const int pos = scan[0];
  int coeff_ctx = get_base_ctx_ph(levels, pos, bwl, tx_class);
  update_cdf(base_cdf_ph[coeff_ctx], AVMMIN(q_index, 3), 4);
#if CONFIG_ENTROPY_STATS
  ++td->counts->coeff_base_ph_multi[cdf_idx][coeff_ctx][AVMMIN(level, 3)];
#endif  // CONFIG_ENTROPY_STATS
}

static AVM_FORCE_INLINE void update_coeff_base_br_cdf(
    FRAME_CONTEXT *ec_ctx, TX_SIZE txsize_ctx, int plane, int coeff_ctx,
    int q_i, tran_low_t level, bool is_eob, int limits, const uint8_t *levels,
    int pos, int bwl, TX_CLASS tx_class, int fixed_br_ctx,
    uint8_t allow_update_cdf
#if CONFIG_ENTROPY_STATS
    ,
    ThreadData *td, int cdf_idx
#endif
) {
  if (plane > 0) {
    if (limits) {
      const int sym = AVMMIN(level, LF_BASE_SYMBOLS - 1) - (is_eob ? 1 : 0);
      if (allow_update_cdf) {
        if (is_eob) {
          update_cdf(ec_ctx->coeff_base_lf_eob_uv_cdf[coeff_ctx], sym,
                     LF_BASE_SYMBOLS - 1);
        } else {
          update_cdf(ec_ctx->coeff_base_lf_uv_cdf[coeff_ctx], sym,
                     LF_BASE_SYMBOLS);
        }
      }
#if CONFIG_ENTROPY_STATS
      if (is_eob) {
        ++td->counts->coeff_base_lf_eob_multi_uv[cdf_idx][coeff_ctx][sym];
      } else {
        ++td->counts->coeff_base_lf_multi_uv[cdf_idx][coeff_ctx][sym];
      }
#endif
    } else {
      const int sym = AVMMIN(level, 3) - (is_eob ? 1 : 0);
      if (allow_update_cdf) {
        if (is_eob) {
          update_cdf(ec_ctx->coeff_base_eob_uv_cdf[coeff_ctx], sym, 3);
        } else {
          update_cdf(ec_ctx->coeff_base_uv_cdf[coeff_ctx], sym, 4);
        }
      }
#if CONFIG_ENTROPY_STATS
      if (is_eob) {
        ++td->counts->coeff_base_eob_multi_uv[cdf_idx][coeff_ctx][sym];
      } else {
        ++td->counts->coeff_base_multi_uv[cdf_idx][coeff_ctx][sym];
      }
#endif
      if (level > NUM_BASE_LEVELS) {
        const int br_ctx = (fixed_br_ctx >= 0)
                               ? fixed_br_ctx
                               : get_br_ctx_chroma(levels, pos, bwl, tx_class);
        update_br_cdf(ec_ctx->coeff_br_uv_cdf[br_ctx],
                      level - 1 - NUM_BASE_LEVELS, allow_update_cdf
#if CONFIG_ENTROPY_STATS
                      ,
                      td->counts, BR_LPS_MAIN, AVMMIN(txsize_ctx, TX_32X32),
                      br_ctx, td->counts->coeff_lps_multi_uv[cdf_idx][br_ctx]
#endif
        );
      }
    }
  } else if (limits) {
    const int sym = AVMMIN(level, LF_BASE_SYMBOLS - 1) - (is_eob ? 1 : 0);
    if (allow_update_cdf) {
      if (is_eob) {
        update_cdf(ec_ctx->coeff_base_lf_eob_cdf[txsize_ctx][coeff_ctx], sym,
                   LF_BASE_SYMBOLS - 1);
      } else {
        update_cdf(ec_ctx->coeff_base_lf_cdf[txsize_ctx][coeff_ctx][q_i], sym,
                   LF_BASE_SYMBOLS);
      }
    }
#if CONFIG_ENTROPY_STATS
    if (is_eob) {
      ++td->counts
            ->coeff_base_lf_eob_multi[cdf_idx][txsize_ctx][coeff_ctx][sym];
    } else {
      ++td->counts
            ->coeff_base_lf_multi[cdf_idx][txsize_ctx][coeff_ctx][q_i][sym];
    }
#endif
    if (level > LF_NUM_BASE_LEVELS) {
      const int br_ctx =
          (fixed_br_ctx >= 0)
              ? fixed_br_ctx
              : (levels ? get_br_lf_ctx(levels, pos, bwl, tx_class)
                        : get_br_ctx_lf_eob(pos, tx_class));
      update_br_cdf(ec_ctx->coeff_br_lf_cdf[br_ctx],
                    level - 1 - LF_NUM_BASE_LEVELS, allow_update_cdf
#if CONFIG_ENTROPY_STATS
                    ,
                    td->counts, BR_LPS_LF, 0, br_ctx,
                    td->counts->coeff_lps_lf_multi[cdf_idx][br_ctx]
#endif
      );
    }
  } else {
    const int sym = AVMMIN(level, 3) - (is_eob ? 1 : 0);
    if (allow_update_cdf) {
      if (is_eob) {
        update_cdf(ec_ctx->coeff_base_eob_cdf[txsize_ctx][coeff_ctx], sym, 3);
      } else {
        update_cdf(ec_ctx->coeff_base_cdf[txsize_ctx][coeff_ctx][q_i], sym, 4);
      }
    }
#if CONFIG_ENTROPY_STATS
    if (is_eob) {
      ++td->counts->coeff_base_eob_multi[cdf_idx][txsize_ctx][coeff_ctx][sym];
    } else {
      ++td->counts->coeff_base_multi[cdf_idx][txsize_ctx][coeff_ctx][q_i][sym];
    }
#endif
    if (level > NUM_BASE_LEVELS) {
      const int br_ctx = (fixed_br_ctx >= 0)
                             ? fixed_br_ctx
                             : get_br_ctx(levels, pos, bwl, tx_class);
      update_br_cdf(ec_ctx->coeff_br_cdf[br_ctx], level - 1 - NUM_BASE_LEVELS,
                    allow_update_cdf
#if CONFIG_ENTROPY_STATS
                    ,
                    td->counts, BR_LPS_MAIN, AVMMIN(txsize_ctx, TX_32X32),
                    br_ctx, td->counts->coeff_lps_multi[cdf_idx][br_ctx]
#endif
      );
    }
  }
}

static AVM_FORCE_INLINE void update_dc_sign_and_set_ctx(
    MACROBLOCKD *xd, struct macroblockd_plane *pd, FRAME_CONTEXT *ec_ctx,
    int plane, PLANE_TYPE plane_type, int block, int blk_row, int blk_col,
    BLOCK_SIZE plane_bsize, TX_SIZE tx_size, TX_CLASS tx_class, int eob,
    int width, int height, int bwl, const int16_t *scan,
    const tran_low_t *tcoeff, tran_low_t v0, int dc_sign_ctx, int dc_ph_group,
    int cul_level, uint8_t allow_update_cdf, uint8_t *entropy_ctx,
    bool check_1d_signs
#if CONFIG_ENTROPY_STATS
    ,
    ThreadData *td, int cdf_idx
#endif
) {
  (void)bwl;
  if (v0 != 0) {
    const int dc_sign = (v0 < 0) ? 1 : 0;
    if (allow_update_cdf && plane != AVM_PLANE_V) {
#if CONFIG_ENTROPY_STATS
      ++td->counts
            ->dc_sign[cdf_idx][plane_type][dc_ph_group][dc_sign_ctx][dc_sign];
#endif  // CONFIG_ENTROPY_STATS
      update_cdf(ec_ctx->dc_sign_cdf[plane_type][dc_ph_group][dc_sign_ctx],
                 dc_sign, 2);
    }
    entropy_ctx[block] |= dc_sign_ctx << DC_SIGN_CTX_SHIFT;
  }
  if (check_1d_signs && tx_class != TX_CLASS_2D && allow_update_cdf &&
      plane != AVM_PLANE_V) {
    const int dc_limit =
        AVMMIN(eob, tx_class == TX_CLASS_VERT ? width : height);
    for (int c = 1; c < dc_limit; ++c) {
      const int pos = scan[c];
      assert(tx_class == TX_CLASS_VERT ? (pos >> bwl) == 0
                                       : (pos & (width - 1)) == 0);
      const tran_low_t v = tcoeff[pos];
      if (v != 0) {
        const int dc_sign = (v < 0) ? 1 : 0;
#if CONFIG_ENTROPY_STATS
        ++td->counts->dc_sign[cdf_idx][plane_type][dc_ph_group][0][dc_sign];
#endif  // CONFIG_ENTROPY_STATS
        update_cdf(ec_ctx->dc_sign_cdf[plane_type][dc_ph_group][0], dc_sign, 2);
      }
    }
  }
  cul_level = AVMMIN(cul_level, COEFF_CONTEXT_MASK);
  set_dc_sign(&cul_level, v0);
  av2_set_entropy_contexts(xd, pd, plane, plane_bsize, tx_size,
                           (uint8_t)cul_level, blk_col, blk_row);
}

static AVM_NOINLINE void update_and_record_txb_context_multi(
    const AV2_COMP *cpi, ThreadData *const td, int plane, int block,
    int blk_row, int blk_col, BLOCK_SIZE plane_bsize, TX_SIZE tx_size,
    TX_TYPE tx_type, int eob, uint8_t allow_update_cdf,
    const TXB_CTX *const txb_ctx, uint8_t *const entropy_ctx,
    tran_low_t *const tcoeff, const tran_low_t *const qcoeff);

void av2_update_and_record_txb_context(int plane, int block, int blk_row,
                                       int blk_col, BLOCK_SIZE plane_bsize,
                                       TX_SIZE tx_size, void *arg) {
  struct tokenize_b_args *const args = arg;
  const AV2_COMP *cpi = args->cpi;
  const AV2_COMMON *cm = &cpi->common;
  ThreadData *const td = args->td;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  struct macroblock_plane *p = &x->plane[plane];
  struct macroblockd_plane *pd = &xd->plane[plane];
  const int eob = p->eobs[block];
  const int bob_code = p->bobs[block];
  const int block_offset = BLOCK_OFFSET(block);
  tran_low_t *qcoeff = p->qcoeff + block_offset;
  const PLANE_TYPE plane_type = pd->plane_type;
  const int is_inter = is_inter_block(xd->mi[0], xd->tree_type);
  if (eob == 1 && plane_type == 0 &&
      !xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] && !is_inter) {
    update_txk_array(xd, blk_row, blk_col, tx_size,
                     MAKE_TX_TYPE_FROM_PRIMARY_TX_TYPE(DCT_DCT));
  }
  const TX_TYPE tx_type =
      av2_get_tx_type(xd, plane_type, blk_row, blk_col, tx_size,
                      is_reduced_tx_set_used(cm, plane_type));
  if (((cm->seq_params.enable_fsc &&
        xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] &&
        tx_type.primary_tx == IDTX && plane == PLANE_TYPE_Y) ||
       use_inter_fsc(cm, plane, tx_type.primary_tx, is_inter))) {
    av2_update_and_record_txb_skip_context(plane, block, blk_row, blk_col,
                                           plane_bsize, tx_size, arg);
    return;
  }
  if (args->dry_run == OUTPUT_ENABLED) {
    MB_MODE_INFO *mbmi = xd->mi[0];
    TXB_CTX txb_ctx;
    get_txb_ctx(plane_bsize, tx_size, plane,
                pd->above_entropy_context + blk_col,
                pd->left_entropy_context + blk_row, &txb_ctx,
                xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] &&
                    cm->seq_params.enable_fsc);
    const uint8_t allow_update_cdf = args->allow_update_cdf;
    const TX_SIZE txsize_ctx = get_txsize_entropy_ctx(tx_size);
    FRAME_CONTEXT *ec_ctx = xd->tile_ctx;
#if CONFIG_ENTROPY_STATS
    int cdf_idx = cm->coef_cdf_category;
    if (plane == AVM_PLANE_Y || plane == AVM_PLANE_U) {
      ++td->counts
            ->txb_skip[cdf_idx][txsize_ctx][txb_ctx.txb_skip_ctx][eob == 0];
    } else {
      ++td->counts->v_txb_skip[cdf_idx][txb_ctx.txb_skip_ctx][eob == 0];
    }
#endif  // CONFIG_ENTROPY_STATS
    if (allow_update_cdf) {
      int txb_skip_ctx = txb_ctx.txb_skip_ctx;
      if (plane == AVM_PLANE_Y || plane == AVM_PLANE_U) {
        const int pred_mode_ctx =
            (is_inter || mbmi->fsc_mode[xd->tree_type == CHROMA_PART]) ? 1 : 0;
        update_cdf(
            ec_ctx->txb_skip_cdf[pred_mode_ctx][txsize_ctx][txb_skip_ctx],
            eob == 0, 2);
      } else {
        txb_skip_ctx +=
            (x->plane[AVM_PLANE_U].eobs[block] ? V_TXB_SKIP_CONTEXT_OFFSET : 0);
        update_cdf(ec_ctx->v_txb_skip_cdf[txb_skip_ctx], eob == 0, 2);
      }
    }

    CB_COEFF_BUFFER *cb_coef_buff = x->cb_coef_buff;
    const int txb_offset =
        x->mbmi_ext_frame->cb_offset[plane] / (TX_SIZE_W_MIN * TX_SIZE_H_MIN);
    uint16_t *eob_txb = cb_coef_buff->eobs[plane] + txb_offset;
    uint8_t *const entropy_ctx = cb_coef_buff->entropy_ctx[plane] + txb_offset;
    entropy_ctx[block] = txb_ctx.txb_skip_ctx;
    eob_txb[block] = eob;
    uint16_t *bob_txb = cb_coef_buff->bobs[plane] + txb_offset;
    bob_txb[block] = bob_code;

    const int skip_cctx = is_inter ? 0 : (eob == 1);
    if (is_cctx_allowed(cm, xd) && plane == AVM_PLANE_U && !skip_cctx &&
        eob > 0)
      update_cctx_type_count(cm, xd, blk_row, blk_col, tx_size, td->counts,
                             allow_update_cdf);
    if (eob == 0) {
      av2_set_entropy_contexts(xd, pd, plane, plane_bsize, tx_size, 0, blk_col,
                               blk_row);
      return;
    }

    update_tx_type_count(cpi, cm, xd, blk_row, blk_col, plane, tx_size,
                         td->counts, allow_update_cdf, eob, bob_code,
                         0 /* is_fsc */);
    // record tx type usage
    td->rd_counts.tx_type_used[tx_size][tx_type.primary_tx]++;
#if CONFIG_ENTROPY_STATS
    av2_update_eob_context(cdf_idx, eob, tx_size, is_inter, plane_type, ec_ctx,
                           td->counts, allow_update_cdf);
#else
    av2_update_eob_context(eob, tx_size, is_inter, plane_type, ec_ctx,
                           allow_update_cdf);
#endif

    tran_low_t *tcoeff_txb =
        cb_coef_buff->tcoeff[plane] + x->mbmi_ext_frame->cb_offset[plane];
    tran_low_t *tcoeff = tcoeff_txb + block_offset;
    if (eob == 1) {
      const tran_low_t v = qcoeff[0];
      tcoeff[0] = v;
      const tran_low_t level = abs(v);
      update_coeff_base_br_cdf(ec_ctx, txsize_ctx, plane, /*coeff_ctx=*/0,
                               /*q_i=*/0, level, /*is_eob=*/true, /*limits=*/1,
                               /*levels=*/NULL, /*pos=*/0, /*bwl=*/0,
                               tx_type_to_class[tx_type.primary_tx],
                               /*fixed_br_ctx=*/-1, allow_update_cdf
#if CONFIG_ENTROPY_STATS
                               ,
                               td, cdf_idx
#endif
      );
      update_dc_sign_and_set_ctx(xd, pd, ec_ctx, plane, plane_type, block,
                                 blk_row, blk_col, plane_bsize, tx_size,
                                 TX_CLASS_2D, 1, 0, 0, 0, /*scan=*/NULL, tcoeff,
                                 v, txb_ctx.dc_sign_ctx, /*dc_ph_group=*/0,
                                 level, allow_update_cdf, entropy_ctx,
                                 /*check_1d_signs=*/false
#if CONFIG_ENTROPY_STATS
                                 ,
                                 td, cdf_idx
#endif
      );
      return;
    }

    update_and_record_txb_context_multi(
        cpi, td, plane, block, blk_row, blk_col, plane_bsize, tx_size, tx_type,
        eob, allow_update_cdf, &txb_ctx, entropy_ctx, tcoeff, qcoeff);
    return;
  }

  uint8_t cul_level;
  if (eob == 0) {
    cul_level = 0;
  } else if (eob == 1) {
    cul_level = get_dc_entropy_context(qcoeff[0]);
  } else {
    const SCAN_ORDER *const scan_order = get_scan(tx_size, tx_type.primary_tx);
    cul_level = av2_get_txb_entropy_context(qcoeff, scan_order, eob);
  }
  av2_set_entropy_contexts(xd, pd, plane, plane_bsize, tx_size, cul_level,
                           blk_col, blk_row);
}

static AVM_NOINLINE void update_and_record_txb_context_multi(
    const AV2_COMP *cpi, ThreadData *const td, int plane, int block,
    int blk_row, int blk_col, BLOCK_SIZE plane_bsize, TX_SIZE tx_size,
    TX_TYPE tx_type, int eob, uint8_t allow_update_cdf,
    const TXB_CTX *const txb_ctx, uint8_t *const entropy_ctx,
    tran_low_t *const tcoeff, const tran_low_t *const qcoeff) {
  const AV2_COMMON *cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  struct macroblockd_plane *pd = &xd->plane[plane];
  const PLANE_TYPE plane_type = pd->plane_type;
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  const TX_SIZE txsize_ctx = get_txsize_entropy_ctx(tx_size);
  FRAME_CONTEXT *ec_ctx = xd->tile_ctx;
  const TX_CLASS tx_class = tx_type_to_class[tx_type.primary_tx];
  const int bwl = get_txb_bwl(tx_size);
  const int width = get_txb_wide(tx_size);
  const int height = get_txb_high(tx_size);
#if CONFIG_ENTROPY_STATS
  const int cdf_idx = cm->coef_cdf_category;
#endif

  if (eob == 2 && tx_class == TX_CLASS_2D) {
    const int pos1 = width;
    const tran_low_t v0 = qcoeff[0];
    const tran_low_t v1 = qcoeff[pos1];
    tcoeff[0] = v0;
    tcoeff[pos1] = v1;
    const tran_low_t level0 = abs(v0);
    const tran_low_t level1 = abs(v1);
    const int coeff_ctx0 =
        ((AVMMIN(level1, 5) + 1) >> 1) + (plane == AVM_PLANE_V ? 4 : 0);

    update_coeff_base_br_cdf(ec_ctx, txsize_ctx, plane, /*coeff_ctx=*/1,
                             /*q_i=*/0, level1, /*is_eob=*/true,
                             /*limits=*/plane == 0, /*levels=*/NULL, pos1, bwl,
                             TX_CLASS_2D, /*fixed_br_ctx=*/plane > 0 ? 0 : 7,
                             allow_update_cdf
#if CONFIG_ENTROPY_STATS
                             ,
                             td, cdf_idx
#endif
    );
    int q_i = 0;
    if (plane == 0) {
      const int tcq_mode =
          tcq_enable(cm->features.tcq_mode, xd->lossless[mbmi->segment_id], 0,
                     TX_CLASS_2D);
      q_i = tcq_quant(tcq_next_state(tcq_init_state(tcq_mode), level1));
    }
    const int br_ctx0 = AVMMIN((AVMMIN(level1, MAX_VAL_BR_CTX) + 1) >> 1, 6);
    update_coeff_base_br_cdf(ec_ctx, txsize_ctx, plane, coeff_ctx0, q_i, level0,
                             /*is_eob=*/false, /*limits=*/1, /*levels=*/NULL, 0,
                             bwl, TX_CLASS_2D, br_ctx0, allow_update_cdf
#if CONFIG_ENTROPY_STATS
                             ,
                             td, cdf_idx
#endif
    );
    update_dc_sign_and_set_ctx(
        xd, pd, ec_ctx, plane, plane_type, block, blk_row, blk_col, plane_bsize,
        tx_size, TX_CLASS_2D, 2, width, height, bwl,
        /*scan=*/NULL, tcoeff, v0, txb_ctx->dc_sign_ctx,
        /*dc_ph_group=*/0, level0 + level1, allow_update_cdf, entropy_ctx,
        /*check_1d_signs=*/false
#if CONFIG_ENTROPY_STATS
        ,
        td, cdf_idx
#endif
    );
    return;
  }

  const int seg_eob = av2_get_tx_eob(&cm->seg, mbmi->segment_id, tx_size);
  memcpy(tcoeff, qcoeff, sizeof(*tcoeff) * seg_eob);

  const SCAN_ORDER *const scan_order = get_scan(tx_size, tx_type.primary_tx);
#if !CONFIG_ENTROPY_STATS
  if (!allow_update_cdf) {
    if (qcoeff[0] != 0) {
      entropy_ctx[block] |= txb_ctx->dc_sign_ctx << DC_SIGN_CTX_SHIFT;
    }
    const uint8_t cul_level =
        av2_get_txb_entropy_context(tcoeff, scan_order, eob);
    av2_set_entropy_contexts(xd, pd, plane, plane_bsize, tx_size, cul_level,
                             blk_col, blk_row);
    return;
  }
#endif
  const int16_t *const scan = scan_order->scan;
  uint8_t levels_buf[TX_PAD_2D];
  uint8_t *const levels = set_levels(levels_buf, width);
  const int init_h4 =
      get_active_txb_height4(scan, eob, bwl, width, height, tx_class);
  av2_txb_init_levels(tcoeff, width, init_h4, levels);

  DECLARE_ALIGNED(16, int8_t, coeff_contexts[MAX_TX_SQUARE]);
  av2_get_nz_map_contexts(levels, scan, eob, tx_size, tx_class, coeff_contexts,
                          plane);

  const bool enable_parity_hiding =
      cm->features.allow_parity_hiding && !xd->lossless[mbmi->segment_id] &&
      plane == PLANE_TYPE_Y && ph_allowed_tx_types[tx_type.primary_tx] &&
      (eob > PHTHRESH);
  const int tcq_mode = tcq_enable(
      cm->features.tcq_mode, xd->lossless[mbmi->segment_id], plane, tx_class);
  int state = tcq_init_state(tcq_mode);

  // Peel c = eob - 1 (last non-zero coefficient).
  const int eob_pos = scan[eob - 1];
  const int eob_ctx = coeff_contexts[eob_pos];
  const tran_low_t eob_level = abs(qcoeff[eob_pos]);
  assert(eob_ctx < 4);
  assert(eob_level > 0);
  int cul_level = AVMMIN(eob_level, COEFF_CONTEXT_MASK);
  int num_nz = 1;
  {
    const int row = eob_pos >> bwl;
    const int col = eob_pos - (row << bwl);
    const int limits = get_lf_limits(row, col, tx_class, plane);
    update_coeff_base_br_cdf(ec_ctx, txsize_ctx, plane, eob_ctx, /*q_i=*/0,
                             eob_level, /*is_eob=*/true, limits, levels,
                             eob_pos, bwl, tx_class, /*fixed_br_ctx=*/-1,
                             allow_update_cdf
#if CONFIG_ENTROPY_STATS
                             ,
                             td, cdf_idx
#endif
    );
    state = tcq_next_state(state, eob_level);
  }

  for (int c = eob - 2; c > 0; --c) {
    const int pos = scan[c];
    const tran_low_t level = abs(qcoeff[pos]);
    const int q_i = tcq_quant(state);
    if (level) {
      if (cul_level < COEFF_CONTEXT_MASK) cul_level += level;
      if (UNLIKELY(enable_parity_hiding)) ++num_nz;
    }
    const int row = pos >> bwl;
    const int col = pos - (row << bwl);
    const int limits = get_lf_limits(row, col, tx_class, plane);
    update_coeff_base_br_cdf(ec_ctx, txsize_ctx, plane, coeff_contexts[pos],
                             q_i, level, /*is_eob=*/false, limits, levels, pos,
                             bwl, tx_class, /*fixed_br_ctx=*/-1,
                             allow_update_cdf
#if CONFIG_ENTROPY_STATS
                             ,
                             td, cdf_idx
#endif
    );
    state = tcq_next_state(state, level);
  }

  const tran_low_t v0 = qcoeff[0];
  const tran_low_t level0 = abs(v0);
  if (cul_level < COEFF_CONTEXT_MASK) cul_level += level0;
  const bool is_hidden = enable_parity_hiding && num_nz >= PHTHRESH;
  if (UNLIKELY(is_hidden)) {
    if (allow_update_cdf) {
      update_coeff_ctx_hiden(tx_class, scan, bwl, levels, level0,
                             ec_ctx->coeff_base_ph_cdf
#if CONFIG_ENTROPY_STATS
                             ,
                             td, cdf_idx
#endif  // CONFIG_ENTROPY_STATS
      );
    }
  } else {
    update_coeff_base_br_cdf(ec_ctx, txsize_ctx, plane, coeff_contexts[0],
                             tcq_quant(state), level0, /*is_eob=*/false,
                             /*limits=*/1, levels, 0, bwl, tx_class,
                             /*fixed_br_ctx=*/-1, allow_update_cdf
#if CONFIG_ENTROPY_STATS
                             ,
                             td, cdf_idx
#endif
    );
  }

  update_dc_sign_and_set_ctx(xd, pd, ec_ctx, plane, plane_type, block, blk_row,
                             blk_col, plane_bsize, tx_size, tx_class, eob,
                             width, height, bwl, scan, tcoeff, v0,
                             txb_ctx->dc_sign_ctx, is_hidden ? 1 : 0, cul_level,
                             allow_update_cdf, entropy_ctx,
                             /*check_1d_signs=*/true
#if CONFIG_ENTROPY_STATS
                             ,
                             td, cdf_idx
#endif
  );
}

// Update context for each intra txfm block. We put Luma plane handling
// separately because the txfm block derivation is different from Chroma plane.
void av2_update_intra_mb_txb_context(const AV2_COMP *cpi, ThreadData *td,
                                     RUN_TYPE dry_run, BLOCK_SIZE bsize,
                                     uint8_t allow_update_cdf) {
  const AV2_COMMON *const cm = &cpi->common;
  const int num_planes = av2_num_planes(cm);
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  struct tokenize_b_args arg = { cpi, td, 0, allow_update_cdf, dry_run };
  if (mbmi->skip_txfm[xd->tree_type == CHROMA_PART]) {
    assert(bsize == mbmi->sb_type[av2_get_sdp_idx(xd->tree_type)]);
    av2_reset_entropy_context(xd, bsize, num_planes);
    return;
  }
  const int plane_start = get_partition_plane_start(xd->tree_type);
  const int plane_end = get_partition_plane_end(xd->tree_type, num_planes);
  for (int plane = plane_start; plane < plane_end; ++plane) {
    const struct macroblockd_plane *const pd = &xd->plane[plane];
    const int ss_x = pd->subsampling_x;
    const int ss_y = pd->subsampling_y;
    const BLOCK_SIZE plane_bsize =
        get_mb_plane_block_size(xd, mbmi, plane, ss_x, ss_y);

    if (plane == AVM_PLANE_Y && !xd->lossless[mbmi->segment_id]) {
      const TX_SIZE max_tx_size = max_txsize_rect_lookup[plane_bsize];
      get_tx_partition_sizes(mbmi->tx_partition_type[0], max_tx_size,
                             &mbmi->txb_pos, mbmi->sub_txs, xd->error_info);
      // If mb_to_right_edge is < 0 we are in a situation in which
      // the current block size extends into the UMV and we won't
      // visit the sub blocks that are wholly within the UMV.
      const int max_blocks_wide = max_block_wide(xd, plane_bsize, plane);
      const int max_blocks_high = max_block_high(xd, plane_bsize, plane);
      const BLOCK_SIZE max_unit_bsize = get_plane_block_size(
          BLOCK_64X64, pd->subsampling_x, pd->subsampling_y);
      const int mu_blocks_wide =
          AVMMIN(mi_size_wide[max_unit_bsize], max_blocks_wide);
      const int mu_blocks_high =
          AVMMIN(mi_size_high[max_unit_bsize], max_blocks_high);

      // Keep track of the row and column of the blocks we use so that we know
      // if we are in the unrestricted motion border.
      int i = 0;
      const int mu128_wide = mi_size_wide[BLOCK_128X128] >> ss_x;
      const int mu128_high = mi_size_high[BLOCK_128X128] >> ss_y;
      // Loop through each 128x128 block within the current coding block
      for (int row128 = 0; row128 < max_blocks_high; row128 += mu128_high) {
        for (int col128 = 0; col128 < max_blocks_wide; col128 += mu128_wide) {
          // Loop through each 64x64 block within the current 128x128 block
          for (int r = row128; r < AVMMIN(row128 + mu128_high, max_blocks_high);
               r += mu_blocks_high) {
            const int unit_height = AVMMIN(mu_blocks_high + r, max_blocks_high);
            for (int c = col128;
                 c < AVMMIN(col128 + mu128_wide, max_blocks_wide);
                 c += mu_blocks_wide) {
              const int unit_width =
                  AVMMIN(mu_blocks_wide + c, max_blocks_wide);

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
                av2_update_and_record_txb_context(
                    plane, i, blk_row, blk_col, plane_bsize, sub_tx_size, &arg);
                i += step;
              }
            }
          }
        }
      }
    } else {
      if (plane && !xd->is_chroma_ref) break;

      av2_foreach_transformed_block_in_plane(
          xd, plane_bsize, plane, av2_update_and_record_txb_context, &arg);
    }
  }
}

CB_COEFF_BUFFER *av2_get_cb_coeff_buffer(const struct AV2_COMP *cpi, int mi_row,
                                         int mi_col) {
  const AV2_COMMON *const cm = &cpi->common;
  const int mib_size_log2 = cm->mib_size_log2;
  const int stride = (cm->mi_params.mi_cols >> mib_size_log2) + 1;
  const int offset =
      (mi_row >> mib_size_log2) * stride + (mi_col >> mib_size_log2);
  assert(offset >= 0 && offset < cpi->coeff_buffer_count);
  return cpi->coeff_buffer_base + offset;
}
