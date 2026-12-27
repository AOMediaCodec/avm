/*
 * Copyright (c) 2024, Alliance for Open Media. All rights reserved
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
#include <immintrin.h> /* AVX2 */

#include "avm/avm_integer.h"
#include "avm_dsp/x86/mem_sse2.h"
#include "av2/common/av2_common_int.h"
#include "av2/common/quant_common.h"
#include "av2/encoder/trellis_quant.h"
#include "av2/encoder/x86/trellis_quant_avx2.h"
#include "avm_dsp/x86/synonyms.h"
#include "avm_dsp/x86/synonyms_avx2.h"

// Update neighbor coeff magnitudes state for current diagonal.
// Diagonal is indicated by its last (col, row) position.
void av2_update_nbr_diagonal_avx2(struct tcq_ctx_t *tcq_ctx, int row, int col,
                                  int bwl) {
  tcq_update_nbr_diagonal_inline(tcq_ctx, _mm_loadu_si64(tcq_ctx->orig_st), row,
                                 col, bwl, /*write_orig_st=*/1);
}

// Pre-calculate eob bits (rate) for each EOB candidate position from 1
// to the initial eob location. Store rate in array block_eob_rate[],
// starting with index.
void av2_calc_block_eob_rate_avx2(struct macroblock *x, int plane,
                                  TX_SIZE tx_size, int eob,
                                  uint16_t *block_eob_rate) {
  const MACROBLOCKD *xd = &x->e_mbd;
  const MB_MODE_INFO *mbmi = xd->mi[0];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const PLANE_TYPE plane_type = get_plane_type(plane);
  const TX_SIZE txs_ctx = get_txsize_entropy_ctx(tx_size);
  const CoeffCosts *coeff_costs = &x->coeff_costs;
  const LV_MAP_COEFF_COST *txb_costs =
      &coeff_costs->coeff_costs[txs_ctx][plane_type];
  const int eob_multi_size = txsize_log2_minus4[tx_size];
  const LV_MAP_EOB_COST *txb_eob_costs =
      &coeff_costs->eob_costs[eob_multi_size][plane_type];

  const int *tbl_eob_cost = txb_eob_costs->eob_cost[is_inter];
  const int (*tbl_eob_extra)[2] = txb_costs->eob_extra_cost;

  static const int8_t kShuf[4][32] = {
    { -1, -1, -1, -1, 0, 1, 4, 5, 8, 9, 8, 9, 12, 13, 12, 13,
      0,  1,  0,  1,  0, 1, 0, 1, 4, 5, 4, 5, 4,  5,  4,  5 },
    { 0, 1, 4, 5, 8, 9, 8, 9, 12, 13, 12, 13, 12, 13, 12, 13,
      0, 1, 0, 1, 0, 1, 0, 1, 0,  1,  0,  1,  0,  1,  0,  1 },
    { 8,  9,  8,  9,  8,  9,  8,  9,  8,  9,  8,  9,  8,  9,  8,  9,
      12, 13, 12, 13, 12, 13, 12, 13, 12, 13, 12, 13, 12, 13, 12, 13 },
  };
#define BC1 (1 << AV2_PROB_COST_SHIFT)
#define BC2 (2 * BC1)
  static const uint16_t kBitCost[16] = {
    0, 0, 0, 0, BC1, BC1, BC1, BC1, BC2, BC2, BC2, BC2, BC2, BC2, BC2, BC2
  };

  // Write first 16 costs, block_eob_rate[0:15]
  // Convert 32-bit eob_pt costs { 0 1 2 3 4 5 6 7 } + eob_extra_cost
  // to expanded 16-bit costs { 0 1 2 2 3 3 3 3 4 4 4 4 4 4 4 4 }.
  __m256i eob_cost0_7 = _mm256_lddqu_si256((__m256i *)tbl_eob_cost);
  __m256i eob_extra0_7 = _mm256_lddqu_si256((__m256i *)tbl_eob_extra);
  __m256i shuf0 = _mm256_lddqu_si256((__m256i *)kShuf[0]);
  __m256i shuf1 = _mm256_lddqu_si256((__m256i *)kShuf[1]);
  __m256i eob_extra = _mm256_shuffle_epi8(eob_extra0_7, shuf0);
  __m256i eob_rate0_15 = _mm256_shuffle_epi8(eob_cost0_7, shuf1);
  eob_rate0_15 = _mm256_add_epi16(eob_rate0_15, eob_extra);
  __m256i bit_cost = _mm256_lddqu_si256((__m256i *)kBitCost);
  eob_rate0_15 = _mm256_add_epi16(eob_rate0_15, bit_cost);
  _mm256_storeu_si256((__m256i *)&block_eob_rate[0], eob_rate0_15);
  if (eob <= 16) return;

  // Write second 16 costs, block_eob_rate[16:31]
  __m256i eob_cost4_7 = _mm256_permute4x64_epi64(eob_cost0_7, 0xEE);
  __m256i eob_extra4_7 = _mm256_permute4x64_epi64(eob_extra0_7, 0xEE);
  __m256i shuf2 = _mm256_lddqu_si256((__m256i *)kShuf[2]);
  __m256i shuf3 = _mm256_set1_epi16(0x0504);
  __m256i eob_extra16_31 = _mm256_shuffle_epi8(eob_extra4_7, shuf2);
  __m256i eob_rate16_31 = _mm256_shuffle_epi8(eob_cost4_7, shuf3);
  eob_rate16_31 = _mm256_add_epi16(eob_rate16_31, eob_extra16_31);
  __m256i bit_cost16_31 = _mm256_set1_epi16(3 * BC1);
  eob_rate16_31 = _mm256_add_epi16(eob_rate16_31, bit_cost16_31);
  _mm256_storeu_si256((__m256i *)&block_eob_rate[16], eob_rate16_31);

  // Write costs beyond position 32, block_eob_rate[32+]
  int scan_pos = 32;
  int n_offset_bits = 4;
  while (scan_pos < eob) {
    int eob_pt_low = AVMMIN(2 + n_offset_bits, EOB_PT_INDEX_COUNT - 1);
    int eob_pt_rate = tbl_eob_cost[eob_pt_low];
    if (eob_multi_size == 4 && (eob_pt_low == EOB_PT_INDEX_COUNT - 1))
      eob_pt_rate += av2_cost_literal(1);
    else if (eob_multi_size > 4 && (eob_pt_low == EOB_PT_INDEX_COUNT - 1))
      eob_pt_rate += av2_cost_literal(2);
    for (int bit = 0; bit < 2; bit++) {
      int eob_ctx = n_offset_bits;
      int extra_bit_rate = tbl_eob_extra[eob_ctx][bit];
      int eob_rate =
          eob_pt_rate + extra_bit_rate + av2_cost_literal(n_offset_bits);
      for (int i = 0; i < (1 << n_offset_bits); i += 16) {
        __m256i rate = _mm256_set1_epi16(eob_rate);
        _mm256_storeu_si256((__m256i *)&block_eob_rate[scan_pos], rate);
        scan_pos += 16;
      }
    }
    n_offset_bits++;
  }
}

// One backtrack step in pure GPRs (avoids XMM->GPR cross-domain stall on the
// serial prev_id chain and skips dequant multiply when abs_level == 0).
static AVM_FORCE_INLINE int find_best_path_step(
    const tcq_node_t *trellis, const int16_t *scan, const tran_low_t *tcoeff,
    int scan_pos, int prev_id, uint32_t dqv, uint64_t round, int shift,
    tran_low_t *qcoeff, tran_low_t *dqcoeff) {
  uint32_t info;
  memcpy(
      &info,
      (const uint8_t *)&trellis[(scan_pos << TCQ_N_STATES_LOG) + prev_id] + 12,
      sizeof(info));
  const int next_prev_id = (int32_t)info >> 24;
  const int abs_level = (int)(info & 0xFFFFFFu);
  const int blk_pos = scan[scan_pos];
  if (abs_level == 0) {
    qcoeff[blk_pos] = 0;
    dqcoeff[blk_pos] = 0;
  } else {
    const int dq = next_prev_id >= 0 ? tcq_quant(next_prev_id) : 0;
    const int qc = 2 * abs_level - dq;
    const int dqc = (int)(((uint64_t)(uint32_t)qc * dqv + round) >> shift);
    const int sgn = tcoeff[blk_pos] >> 31;
    qcoeff[blk_pos] = (abs_level ^ sgn) - sgn;
    dqcoeff[blk_pos] = (dqc ^ sgn) - sgn;
  }
  return next_prev_id;
}

// Backtracking reads one trellis row (8 nodes, 128 bytes) per scan position,
// starting at DC. The rows near DC were written last, so paths of up to
// TCQ_BT_L1_ROWS rows (32 KB, the L1 size) are not prefetched. In longer
// paths only the first TCQ_BT_PF_ROW rows (20 KB) are taken to be in L1, and
// the rows from TCQ_BT_PF_ROW on are prefetched TCQ_BT_PF_DIST positions
// ahead.
#define TCQ_BT_L1_ROWS 256
#define TCQ_BT_PF_ROW 160
#define TCQ_BT_PF_DIST 8

int av2_find_best_path_avx2(const struct tcq_node_t *trellis,
                            const int16_t *scan, const int32_t *dequant,
                            const qm_val_t *iqmatrix, const tran_low_t *tcoeff,
                            int first_scan_pos, int log_scale,
                            tran_low_t *qcoeff, tran_low_t *dqcoeff,
                            int *min_rate, int64_t *min_cost) {
  int64_t min_path_cost = INT64_MAX;
  int trel_min_rate = INT32_MAX;
  int prev_id = -2;
  for (int state = 0; state < TCQ_N_STATES; state++) {
    const tcq_node_t *decision = &trellis[state];
    if (decision->rdCost < min_path_cost) {
      prev_id = state;
      min_path_cost = decision->rdCost;
      trel_min_rate = decision->rate;
    }
  }

  // Backtrack to reconstruct qcoeff / dqcoeff blocks.
  int scan_pos = 0;
  if (!iqmatrix) {
    const uint32_t dqv_dc = (uint32_t)dequant[0];
    const uint32_t dqv_ac = (uint32_t)dequant[1];
    const uint64_t round = (uint64_t)1 << (QUANT_TABLE_BITS - 1);
    const int shift = QUANT_TABLE_BITS + log_scale;
    uint32_t dqv = dqv_dc;
    if (first_scan_pos < TCQ_BT_L1_ROWS) {
      for (; prev_id >= 0; scan_pos++) {
        prev_id = find_best_path_step(trellis, scan, tcoeff, scan_pos, prev_id,
                                      dqv, round, shift, qcoeff, dqcoeff);
        dqv = dqv_ac;
      }
    } else {
      // Prefetching starts TCQ_BT_PF_DIST positions before TCQ_BT_PF_ROW.
      for (; prev_id >= 0 && scan_pos < TCQ_BT_PF_ROW - TCQ_BT_PF_DIST;
           scan_pos++) {
        prev_id = find_best_path_step(trellis, scan, tcoeff, scan_pos, prev_id,
                                      dqv, round, shift, qcoeff, dqcoeff);
        dqv = dqv_ac;
      }
      for (; prev_id >= 0 && scan_pos <= first_scan_pos - TCQ_BT_PF_DIST;
           scan_pos++) {
        const tcq_node_t *ahead =
            &trellis[(scan_pos + TCQ_BT_PF_DIST) << TCQ_N_STATES_LOG];
        _mm_prefetch((const char *)ahead, _MM_HINT_T0);
        _mm_prefetch((const char *)&ahead[TCQ_N_STATES - 1], _MM_HINT_T0);
        prev_id = find_best_path_step(trellis, scan, tcoeff, scan_pos, prev_id,
                                      dqv_ac, round, shift, qcoeff, dqcoeff);
      }
      // The last rows are already prefetched.
      for (; prev_id >= 0; scan_pos++) {
        prev_id = find_best_path_step(trellis, scan, tcoeff, scan_pos, prev_id,
                                      dqv_ac, round, shift, qcoeff, dqcoeff);
      }
    }
  } else {
    for (; prev_id >= 0; scan_pos++) {
      const tcq_node_t *decision =
          &trellis[(scan_pos << TCQ_N_STATES_LOG) + prev_id];
      prev_id = decision->prevId;
      int abs_level = decision->absLevel;
      int blk_pos = scan[scan_pos];
      int sign = tcoeff[blk_pos] < 0;
      qcoeff[blk_pos] = sign ? -abs_level : abs_level;
      int dqv = get_dqv(dequant, blk_pos, iqmatrix);
      int dq = prev_id >= 0 ? tcq_quant(prev_id) : 0;
      int qc = (abs_level == 0) ? 0 : (2 * abs_level - dq);
      int dqc = (tran_low_t)ROUND_POWER_OF_TWO_64((tran_high_t)qc * dqv,
                                                  QUANT_TABLE_BITS) >>
                log_scale;
      dqcoeff[blk_pos] = sign ? -dqc : dqc;
    }
  }
  int eob = scan_pos;

  for (; scan_pos <= first_scan_pos; scan_pos++) {
    int blk_pos = scan[scan_pos];
    qcoeff[blk_pos] = 0;
    dqcoeff[blk_pos] = 0;
  }

  *min_rate = trel_min_rate;
  *min_cost = min_path_cost;
  return eob;
}

// -----------------------------------------------------------------------------

// absLevel | prevId << 24 of each state, lane order.
static AVM_FORCE_INLINE __m256i tcq_regs_hi(const TcqRegs *s) {
  return _mm256_or_si256(
      _mm256_srli_epi64(s->info_a, 32),
      _mm256_andnot_si256(_mm256_set1_epi64x(0xFFFFFFFF), s->info_b));
}

static AVM_FORCE_INLINE __m256i tcq_gt(__m256i a, __m256i b) {
  return _mm256_cmpgt_epi64(a, b);
}

static AVM_FORCE_INLINE __m256i tcq_sel(__m256i m, __m256i a, __m256i b) {
  return _mm256_blendv_epi8(a, b, m);
}

// No vpminsq: blend on m.
static AVM_FORCE_INLINE __m256i tcq_min(__m256i m, __m256i a, __m256i b) {
  return tcq_sel(m, a, b);
}

// Each state keeps the cheaper of its even candidate and its partner's odd
// candidate (ties go to the even one), then moves to its next state.
// Updates s->orig in parallel with the state shuffle (4 instructions, off hi).
static AVM_FORCE_INLINE void tcq_select(TcqRegs *s, const TcqCand *k,
                                        int try_eob, __m256i eob_cand_rd,
                                        __m256i eob_cand_info) {
  const __m256i use_odd_a = tcq_gt(k->ev_rd_a, k->od_rd_b);
  const __m256i use_odd_b = tcq_gt(k->ev_rd_b, k->od_rd_a);
  __m256i orig_sel = tcq_select_orig(s->orig, use_odd_a, use_odd_b);
  const __m256i ra = tcq_sel(use_odd_a, k->ev_rd_a, k->od_rd_b);
  const __m256i rb = tcq_sel(use_odd_b, k->ev_rd_b, k->od_rd_a);
  const __m256i ia = tcq_sel(use_odd_a, k->ev_info_a, k->od_info_b);
  const __m256i ib = tcq_sel(use_odd_b, k->ev_info_b, k->od_info_a);
  __m256i rlo = _mm256_unpacklo_epi64(ra, rb);
  const __m256i rhi = _mm256_unpackhi_epi64(ra, rb);
  __m256i ilo = _mm256_unpacklo_epi64(ia, ib);
  const __m256i ihi = _mm256_unpackhi_epi64(ia, ib);
  if (try_eob) {
    // New eob of states 0 and 4: lanes 0 and 1 of rlo / ilo. Lanes 2 and 3
    // feed rd_b, so eob_cand_rd must be INT64_MAX there.
    const __m256i use = tcq_gt(rlo, eob_cand_rd);
    rlo = tcq_sel(use, rlo, eob_cand_rd);
    ilo = tcq_sel(use, ilo, eob_cand_info);
    const __m256i eob01 =
        _mm256_and_si256(_mm256_shuffle_epi32(use, 0x08),
                         _mm256_setr_epi32(-1, -1, 0, 0, 0, 0, 0, 0));
    orig_sel = _mm256_or_si256(orig_sel, eob01);
  }
  s->orig = tcq_permute_orig(orig_sel);
  s->rd_a = _mm256_permute2x128_si256(rlo, rhi, 0x20);
  s->rd_b = _mm256_permute2x128_si256(rhi, rlo, 0x31);
  s->info_a = _mm256_permute2x128_si256(ilo, ihi, 0x20);
  s->info_b = _mm256_permute2x128_si256(ihi, ilo, 0x31);
}

// Specialized select for q1 where only state 4 (rb lane 0) has a new-eob.
static AVM_FORCE_INLINE void tcq_select_q1(TcqRegs *s, const TcqCand *k,
                                           int try_eob, int64_t eob1_rd,
                                           int64_t eob1_info, __m256i inf) {
  const __m256i use_odd_a = tcq_gt(k->ev_rd_a, k->od_rd_b);
  const __m256i use_odd_b = tcq_gt(k->ev_rd_b, k->od_rd_a);
  __m256i orig_sel = tcq_select_orig(s->orig, use_odd_a, use_odd_b);
  const __m256i ra = tcq_sel(use_odd_a, k->ev_rd_a, k->od_rd_b);
  __m256i rb = tcq_sel(use_odd_b, k->ev_rd_b, k->od_rd_a);
  const __m256i ia = tcq_sel(use_odd_a, k->ev_info_a, k->od_info_b);
  __m256i ib = tcq_sel(use_odd_b, k->ev_info_b, k->od_info_a);
  if (try_eob) {
    const __m256i eob_rd =
        _mm256_blend_epi32(inf, _mm256_set1_epi64x(eob1_rd), 0x03);
    const __m256i use = tcq_gt(rb, eob_rd);
    rb = tcq_sel(use, rb, eob_rd);
    ib = tcq_sel(use, ib, _mm256_set1_epi64x(eob1_info));
    orig_sel = _mm256_or_si256(
        orig_sel, _mm256_blend_epi32(_mm256_setzero_si256(), use, 0x02));
  }
  s->orig = tcq_permute_orig(orig_sel);
  const __m256i rlo = _mm256_unpacklo_epi64(ra, rb);
  const __m256i rhi = _mm256_unpackhi_epi64(ra, rb);
  const __m256i ilo = _mm256_unpacklo_epi64(ia, ib);
  const __m256i ihi = _mm256_unpackhi_epi64(ia, ib);
  s->rd_a = _mm256_permute2x128_si256(rlo, rhi, 0x20);
  s->rd_b = _mm256_permute2x128_si256(rhi, rlo, 0x31);
  s->info_a = _mm256_permute2x128_si256(ilo, ihi, 0x20);
  s->info_b = _mm256_permute2x128_si256(ihi, ilo, 0x31);
}

// Per-origin tables of the general path, even | odd << 16 for Q0 and Q1. The
// context offsets are at most 6, so the lookups read entries 0 to 6 only.
static AVM_FORCE_INLINE void tcq_lookup_origins(const uint16_t *t, __m256i ia,
                                                __m256i ib, __m256i ha,
                                                __m256i hb, __m256i *ga,
                                                __m256i *gb) {
  const __m256i t0 = _mm256_loadu_si256((const __m256i *)t);  // entries 0-3
  const __m256i t3 =
      _mm256_loadu_si256((const __m256i *)(t + 12));  // entries 3-6
  // Index 2 * n of entry n in t0 is 2 * n - 6 in t3 (mod 8).
  const __m256i six = _mm256_set1_epi32(6);
  *ga = _mm256_blendv_epi8(
      _mm256_permutevar8x32_epi32(t0, ia),
      _mm256_permutevar8x32_epi32(t3, _mm256_sub_epi32(ia, six)), ha);
  *gb = _mm256_blendv_epi8(
      _mm256_permutevar8x32_epi32(t0, ib),
      _mm256_permutevar8x32_epi32(t3, _mm256_sub_epi32(ib, six)), hb);
}

static AVM_FORCE_INLINE void tcq_origin_index(__m256i nib, __m256i *ia,
                                              __m256i *ib, __m256i *ha,
                                              __m256i *hb) {
  const __m256i odd = _mm256_setr_epi32(0, 1, 0, 1, 0, 1, 0, 1);
  const __m256i three = _mm256_set1_epi32(3);
  const __m256i na = _mm256_permutevar8x32_epi32(
      nib, _mm256_setr_epi32(0, 0, 1, 1, 4, 4, 5, 5));
  const __m256i nb = _mm256_permutevar8x32_epi32(
      nib, _mm256_setr_epi32(2, 2, 3, 3, 6, 6, 7, 7));
  *ia = _mm256_add_epi32(_mm256_add_epi32(na, na), odd);
  *ib = _mm256_add_epi32(_mm256_add_epi32(nb, nb), odd);
  *ha = _mm256_cmpgt_epi32(na, three);
  *hb = _mm256_cmpgt_epi32(nb, three);
}

static AVM_FORCE_INLINE void tcq_tables_full(const uint16_t *low,
                                             const uint16_t *mid, __m256i nib,
                                             __m256i mnib, __m256i *teo0,
                                             __m256i *teo1, __m256i *neg_eo) {
  __m256i ia, ib, ha, hb;
  tcq_origin_index(nib, &ia, &ib, &ha, &hb);
  __m256i ga, gb;
  tcq_lookup_origins(low, ia, ib, ha, hb, &ga, &gb);
  __m128i n0 = _mm_loadl_epi64((const __m128i *)low);
  if (mid) {
    tcq_origin_index(mnib, &ia, &ib, &ha, &hb);
    __m256i ma, mb;
    tcq_lookup_origins(mid, ia, ib, ha, hb, &ma, &mb);
    // Entries < 2^14: 16-bit sums fit.
    ga = _mm256_add_epi16(ga, ma);
    gb = _mm256_add_epi16(gb, mb);
    n0 = _mm_add_epi16(n0, _mm_loadl_epi64((const __m128i *)mid));
  }
  *teo0 = _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(ga),
                                                _mm256_castsi256_ps(gb), 0x88));
  const __m256i hi = _mm256_castps_si256(_mm256_shuffle_ps(
      _mm256_castsi256_ps(ga), _mm256_castsi256_ps(gb), 0xDD));
  *teo1 = _mm256_or_si256(_mm256_slli_epi32(hi, 16), _mm256_srli_epi32(hi, 16));
  // n0 = { Q0 even | Q0 odd << 16, Q1 even | Q1 odd << 16 }.
  n0 = _mm_shufflelo_epi16(n0, 0xB4);
  const __m256i nb = _mm256_broadcastq_epi64(n0);
  *neg_eo = _mm256_permutevar8x32_epi32(
      nb, _mm256_setr_epi32(0, 0, 0, 0, 1, 1, 1, 1));
}

// Fast branchless loop when every position on the diagonal has qidx == 0.
static AVM_FORCE_INLINE void tcq_diagonal_q1(
    const TcqConsts *c, const TcqSegPos *d, const TcqDiagTables *t, int seg_lo,
    int scan_hi, int scan_lo, int col, int try_eob, TcqRegs *s,
    tcq_ctx_t *tcq_ctx, int compact, uint32_t (*bt)[TCQ_N_STATES],
    tcq_node_t *trellis) {
  const __m128i nib_mask = _mm_set1_epi8(15);
  const __m256i inf = _mm256_set1_epi64x(INT64_MAX);
  for (int i = scan_hi - seg_lo, scan_pos = scan_hi; scan_pos >= scan_lo;
       --scan_pos, --i, --col) {
    const __m128i cb = _mm_loadl_epi64((const __m128i *)tcq_ctx->ctx[col]);
    const __m256i nib = _mm256_cvtepu8_epi32(_mm_and_si128(cb, nib_mask));
    const __m256i dist_odd = _mm256_permute4x64_epi64(
        _mm256_castsi128_si256(_mm_load_si128((const __m128i *)d->dist[i])),
        0x50);
    TcqCand cand;
    tcq_cand_q1(s, c, _mm256_permutevar8x32_epi32(t->lq0, nib),
                _mm256_permutevar8x32_epi32(t->lq1, nib), t->neg_q1, dist_odd,
                &cand);
    tcq_select_q1(s, &cand, try_eob, d->eob1_rd[i], d->eob1_info[i], inf);
    const __m256i hi = tcq_regs_hi(s);
    tcq_store_lev_prev_q1(hi, tcq_ctx->lev_new[col], tcq_ctx->prev_st[col]);
    if (compact) {
      _mm256_store_si256((__m256i *)bt[scan_pos], hi);
    } else {
      tcq_store_nodes(s, &trellis[scan_pos << TCQ_N_STATES_LOG]);
    }
  }
}

// Process one diagonal, from scan_hi down to scan_lo. lf selects the
// low-frequency region tables; the DC position is not handled here.
static AVM_FORCE_INLINE void tcq_diagonal(
    const tcq_param_t *p, const TcqConsts *c, const TcqSegPos *d,
    const TcqDiagTables *t, int seg_lo, int scan_hi, int scan_lo, int col,
    int diag_ctx, const int lf, TcqRegs *s, tcq_ctx_t *tcq_ctx, int compact,
    uint32_t (*bt)[TCQ_N_STATES], tcq_node_t *trellis) {
  const int try_eob = p->sharpness == 0;
  // Inputs of the general path, indexed by scan_hi - scan_pos.
  TcqFullPos full[MAX_DIAG];
  if (!tcq_prepare_diagonal(p, d, seg_lo, scan_hi, scan_lo, lf, full)) {
    tcq_diagonal_q1(c, d, t, seg_lo, scan_hi, scan_lo, col, try_eob, s, tcq_ctx,
                    compact, bt, trellis);
    return;
  }

  const LV_MAP_COEFF_COST *tc = p->txb_costs;
  const int bd = get_base_diag_ctx(diag_ctx);
  const int md = get_mid_diag_ctx(diag_ctx);
  const __m128i nib_mask = _mm_set1_epi8(15);
  const __m256i inf = _mm256_set1_epi64x(INT64_MAX);
  for (int k = 0, i = scan_hi - seg_lo, scan_pos = scan_hi; scan_pos >= scan_lo;
       --scan_pos, ++k, --i, --col) {
    const __m128i cb = _mm_loadl_epi64((const __m128i *)tcq_ctx->ctx[col]);
    const __m256i nib = _mm256_cvtepu8_epi32(_mm_and_si128(cb, nib_mask));
    const int qidx = d->qidx[i];
    TcqCand cand;
    if (qidx == 0) {
      const __m256i dist_odd = _mm256_permute4x64_epi64(
          _mm256_castsi128_si256(_mm_load_si128((const __m128i *)d->dist[i])),
          0x50);
      tcq_cand_q1(s, c, _mm256_permutevar8x32_epi32(t->lq0, nib),
                  _mm256_permutevar8x32_epi32(t->lq1, nib), t->neg_q1, dist_odd,
                  &cand);
      tcq_select_q1(s, &cand, try_eob, d->eob1_rd[i], d->eob1_info[i], inf);
      const __m256i hi = tcq_regs_hi(s);
      tcq_store_lev_prev_q1(hi, tcq_ctx->lev_new[col], tcq_ctx->prev_st[col]);
      if (compact) {
        _mm256_store_si256((__m256i *)bt[scan_pos], hi);
      } else {
        tcq_store_nodes(s, &trellis[scan_pos << TCQ_N_STATES_LOG]);
      }
    } else {
      const TcqFullPos *ps = &full[k];
      const uint16_t *mid;
      const uint16_t *low = tcq_full_tbl_ptrs(tc, lf, qidx, bd, md, &mid);
      __m256i mnib = _mm256_setzero_si256();
      if (mid) {
        mnib = _mm256_cvtepu8_epi32(
            _mm_and_si128(_mm_srli_epi16(cb, 4), nib_mask));
      }
      __m256i teo0, teo1, neg_eo;
      tcq_tables_full(low, mid, nib, mnib, &teo0, &teo1, &neg_eo);
      tcq_cand_full(s, c, teo0, teo1, neg_eo,
                    _mm256_permutevar8x32_epi32(t->lz, nib), t->neg_z, ps,
                    &cand);
      tcq_select(s, &cand, try_eob, ps->eob_rd, ps->eob_info);
      const __m256i hi = tcq_regs_hi(s);
      tcq_store_lev_prev(hi, tcq_ctx->lev_new[col], tcq_ctx->prev_st[col]);
      if (compact) {
        _mm256_store_si256((__m256i *)bt[scan_pos], hi);
      } else {
        tcq_store_nodes(s, &trellis[scan_pos << TCQ_N_STATES_LOG]);
      }
    }
  }
}

void av2_trellis_loop_diagonal_st8_avx2(const tcq_param_t *p, int scan_hi,
                                        int scan_lo, tcq_ctx_t *tcq_ctx,
                                        tcq_node_t *trellis) {
  (void)scan_lo;
  tcq_trellis_loop(p, scan_hi, tcq_ctx, trellis);
}

int av2_trellis_quant_compact_st8_avx2(const struct tcq_param_t *p,
                                       int first_scan_pos,
                                       struct tcq_ctx_t *tcq_ctx,
                                       const struct tcq_node_t *first_nodes,
                                       int non_skip_cost, int64_t rd_cost_skip,
                                       tran_low_t *qcoeff, tran_low_t *dqcoeff,
                                       int *min_rate, int64_t *min_cost) {
  return tcq_quant_compact_st8_impl(p, first_scan_pos, tcq_ctx, first_nodes,
                                    non_skip_cost, rd_cost_skip, qcoeff,
                                    dqcoeff, min_rate, min_cost);
}
