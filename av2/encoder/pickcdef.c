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

#include <math.h>
#include <string.h>

#include "config/av2_rtcd.h"
#include "config/avm_dsp_rtcd.h"
#include "config/avm_scale_rtcd.h"

#include "avm/avm_integer.h"
#include "avm_ports/system_state.h"
#include "av2/common/av2_common_int.h"
#include "av2/common/reconinter.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/ethread.h"
#include "av2/encoder/pickcdef.h"

#define REDUCED_PRI_STRENGTHS_LVL1 8
#define REDUCED_PRI_STRENGTHS_LVL2 5
#define REDUCED_SEC_STRENGTHS_LVL3 2

#define REDUCED_TOTAL_STRENGTHS_LVL1 \
  (REDUCED_PRI_STRENGTHS_LVL1 * CDEF_SEC_STRENGTHS)
#define REDUCED_TOTAL_STRENGTHS_LVL2 \
  (REDUCED_PRI_STRENGTHS_LVL2 * CDEF_SEC_STRENGTHS)
#define REDUCED_TOTAL_STRENGTHS_LVL3 \
  (REDUCED_PRI_STRENGTHS_LVL2 * REDUCED_SEC_STRENGTHS_LVL3)
#define TOTAL_STRENGTHS (CDEF_PRI_STRENGTHS * CDEF_SEC_STRENGTHS)

static const int priconv_lvl1[REDUCED_PRI_STRENGTHS_LVL1] = { 0, 1, 2,  3,
                                                              5, 7, 10, 13 };
static const int priconv_lvl2[REDUCED_PRI_STRENGTHS_LVL2] = { 0, 2, 4, 8, 14 };
static const int secconv_lvl3[REDUCED_SEC_STRENGTHS_LVL3] = { 0, 2 };
static const int nb_cdef_strengths[CDEF_PICK_METHODS] = {
  TOTAL_STRENGTHS, REDUCED_TOTAL_STRENGTHS_LVL1, REDUCED_TOTAL_STRENGTHS_LVL2,
  REDUCED_TOTAL_STRENGTHS_LVL3, TOTAL_STRENGTHS
};

// Get primary and secondary filter strength for the given strength index and
// search method
static INLINE void get_cdef_filter_strengths(CDEF_PICK_METHOD pick_method,
                                             int *pri_strength,
                                             int *sec_strength,
                                             int strength_idx) {
  const int tot_sec_filter = (pick_method == CDEF_FAST_SEARCH_LVL3)
                                 ? REDUCED_SEC_STRENGTHS_LVL3
                                 : CDEF_SEC_STRENGTHS;
  const int pri_idx = strength_idx / tot_sec_filter;
  const int sec_idx = strength_idx % tot_sec_filter;
  *pri_strength = pri_idx;
  *sec_strength = sec_idx;
  if (pick_method == CDEF_FULL_SEARCH) return;

  switch (pick_method) {
    case CDEF_FAST_SEARCH_LVL1: *pri_strength = priconv_lvl1[pri_idx]; break;
    case CDEF_FAST_SEARCH_LVL2: *pri_strength = priconv_lvl2[pri_idx]; break;
    case CDEF_FAST_SEARCH_LVL3:
      *pri_strength = priconv_lvl2[pri_idx];
      *sec_strength = secconv_lvl3[sec_idx];
      break;
    default: assert(0 && "Invalid CDEF search method");
  }
}

// Store CDEF filter strength calculated from strength index for given search
// method
#define STORE_CDEF_FILTER_STRENGTH(cdef_strength, pick_method, strength_idx) \
  get_cdef_filter_strengths((pick_method), &pri_strength, &sec_strength,     \
                            (strength_idx));                                 \
  cdef_strength = pri_strength * CDEF_SEC_STRENGTHS + sec_strength;

/* Search for the best strength to add as an option, knowing we
   already selected nb_strengths options. */
static uint64_t search_one(int *lev, int nb_strengths,
                           uint64_t mse[][TOTAL_STRENGTHS], int sb_count,
                           CDEF_PICK_METHOD pick_method) {
  uint64_t tot_mse[TOTAL_STRENGTHS];
  const int total_strengths = nb_cdef_strengths[pick_method];
  int i, j;
  uint64_t best_tot_mse = (uint64_t)1 << 63;
  int best_id = 0;
  memset(tot_mse, 0, sizeof(tot_mse));
  for (i = 0; i < sb_count; i++) {
    int gi;
    uint64_t best_mse = (uint64_t)1 << 63;
    /* Find best mse among already selected options. */
    for (gi = 0; gi < nb_strengths; gi++) {
      if (mse[i][lev[gi]] < best_mse) {
        best_mse = mse[i][lev[gi]];
      }
    }
    /* Find best mse when adding each possible new option. */
    for (j = 0; j < total_strengths; j++) {
      uint64_t best = best_mse;
      if (mse[i][j] < best) best = mse[i][j];
      tot_mse[j] += best;
    }
  }
  for (j = 0; j < total_strengths; j++) {
    if (tot_mse[j] < best_tot_mse) {
      best_tot_mse = tot_mse[j];
      best_id = j;
    }
  }
  lev[nb_strengths] = best_id;
  return best_tot_mse;
}

/* Search for the best luma+chroma strength to add as an option, knowing we
   already selected nb_strengths options. */
static uint64_t search_one_dual(int *lev0, int *lev1, int nb_strengths,
                                uint64_t (**mse)[TOTAL_STRENGTHS],
                                const uint64_t *m0_min, const uint64_t *m1_min,
                                int sb_count, CDEF_PICK_METHOD pick_method) {
  const int total_strengths = nb_cdef_strengths[pick_method];
  uint64_t best_tot_mse = (uint64_t)1 << 63;
  int best_id0 = 0;
  int best_id1 = 0;

  if (nb_strengths == 0) {
    uint64_t tot0[TOTAL_STRENGTHS];
    uint64_t tot1[TOTAL_STRENGTHS];
    memset(tot0, 0, total_strengths * sizeof(tot0[0]));
    memset(tot1, 0, total_strengths * sizeof(tot1[0]));
    for (int i = 0; i < sb_count; ++i) {
      const uint64_t *const m0 = mse[0][i];
      const uint64_t *const m1 = mse[1][i];
      for (int j = 0; j < total_strengths; ++j) {
        tot0[j] += m0[j];
        tot1[j] += m1[j];
      }
    }
    uint64_t best0 = UINT64_MAX;
    uint64_t best1 = UINT64_MAX;
    for (int j = 0; j < total_strengths; ++j) {
      if (tot0[j] < best0) {
        best0 = tot0[j];
        best_id0 = j;
      }
      if (tot1[j] < best1) {
        best1 = tot1[j];
        best_id1 = j;
      }
    }
    const uint64_t sum = best0 + best1;
    if (sum < best_tot_mse) {
      best_tot_mse = sum;
    } else {
      best_id0 = 0;
      best_id1 = 0;
    }
    lev0[0] = best_id0;
    lev1[0] = best_id1;
    return best_tot_mse;
  }

  uint64_t tot_mse[TOTAL_STRENGTHS * TOTAL_STRENGTHS];
  uint64_t const_add[TOTAL_STRENGTHS];
  memset(tot_mse, 0,
         (size_t)total_strengths * total_strengths * sizeof(tot_mse[0]));
  memset(const_add, 0, total_strengths * sizeof(const_add[0]));
  uint64_t global_const = 0;
  for (int i = 0; i < sb_count; ++i) {
    const uint64_t *const m0_row = mse[0][i];
    const uint64_t *const m1_row = mse[1][i];
    uint64_t best_mse = (uint64_t)1 << 63;
    /* Find best mse among already selected options. */
    for (int gi = 0; gi < nb_strengths; ++gi) {
      const uint64_t curr = m0_row[lev0[gi]] + m1_row[lev1[gi]];
      if (curr < best_mse) {
        best_mse = curr;
      }
    }
    /* If even (min_j m0[j] + min_k m1[k]) >= best_mse, no (j, k) pair can
       improve on best_mse for this SB. */
    const uint64_t min0 = m0_min[i];
    const uint64_t min1 = m1_min[i];
    if (min0 >= best_mse || best_mse - min0 <= min1) {
      global_const += best_mse;
      continue;
    }
    /* Find best mse when adding each possible new option.
       min(m0 + m1[k], best_mse) == best_mse when m0 + min1 >= best_mse, and
       m0 + min(m1[k], best_mse - m0) otherwise. */
    const uint64_t m0_thresh = best_mse - min1;
    for (int j = 0; j < total_strengths; ++j) {
      const uint64_t m0 = m0_row[j];
      if (m0 >= m0_thresh) {
        const_add[j] += best_mse;
        continue;
      }
      const_add[j] += m0;
      const uint64_t rem = best_mse - m0;
      uint64_t *const tot_row = tot_mse + j * total_strengths;
      for (int k = 0; k < total_strengths; ++k) {
        const uint64_t m1 = m1_row[k];
        tot_row[k] += (m1 < rem) ? m1 : rem;
      }
    }
  }
  for (int j = 0; j < total_strengths; ++j) {
    const uint64_t base = global_const + const_add[j];
    const uint64_t *const tot_row = tot_mse + j * total_strengths;
    for (int k = 0; k < total_strengths; ++k) {
      const uint64_t val = base + tot_row[k];
      if (val < best_tot_mse) {
        best_tot_mse = val;
        best_id0 = j;
        best_id1 = k;
      }
    }
  }
  lev0[nb_strengths] = best_id0;
  lev1[nb_strengths] = best_id1;
  return best_tot_mse;
}

/* Search for the set of strengths that minimizes mse. */
static uint64_t joint_strength_search(int *best_lev, int nb_strengths,
                                      uint64_t mse[][TOTAL_STRENGTHS],
                                      int sb_count,
                                      CDEF_PICK_METHOD pick_method) {
  uint64_t best_tot_mse;
  int fast = (pick_method >= CDEF_FAST_SEARCH_LVL1 &&
              pick_method <= CDEF_FAST_SEARCH_LVL3);
  int i;
  best_tot_mse = (uint64_t)1 << 63;
  /* Greedy search: add one strength options at a time. */
  for (i = 0; i < nb_strengths; i++) {
    best_tot_mse = search_one(best_lev, i, mse, sb_count, pick_method);
  }
  /* Trying to refine the greedy search by reconsidering each
     already-selected option. */
  if (!fast) {
    for (i = 0; i < 4 * nb_strengths; i++) {
      int j;
      for (j = 0; j < nb_strengths - 1; j++) best_lev[j] = best_lev[j + 1];
      best_tot_mse =
          search_one(best_lev, nb_strengths - 1, mse, sb_count, pick_method);
    }
  }
  return best_tot_mse;
}

/* Refine a precomputed greedy set of luma+chroma strengths by reconsidering
   each already-selected option. Early-exits once a full rotation makes no
   changes and rotates to match the exact iteration count. */
static uint64_t joint_strength_search_dual(
    int *best_lev0, int *best_lev1, int nb_strengths, const int *greedy_lev0,
    const int *greedy_lev1, uint64_t greedy_tot_mse,
    uint64_t (**mse)[TOTAL_STRENGTHS], const uint64_t *m0_min,
    const uint64_t *m1_min, int sb_count, CDEF_PICK_METHOD pick_method) {
  memcpy(best_lev0, greedy_lev0, nb_strengths * sizeof(best_lev0[0]));
  memcpy(best_lev1, greedy_lev1, nb_strengths * sizeof(best_lev1[0]));
  if (nb_strengths <= 1) {
    return greedy_tot_mse;
  }
  uint64_t best_tot_mse = greedy_tot_mse;
  const int max_iters = 4 * nb_strengths;
  int unchanged = 0;
  for (int i = 0; i < max_iters; ++i) {
    const int old0 = best_lev0[0];
    const int old1 = best_lev1[0];
    for (int j = 0; j < nb_strengths - 1; ++j) {
      best_lev0[j] = best_lev0[j + 1];
      best_lev1[j] = best_lev1[j + 1];
    }
    best_tot_mse = search_one_dual(best_lev0, best_lev1, nb_strengths - 1, mse,
                                   m0_min, m1_min, sb_count, pick_method);
    if (best_lev0[nb_strengths - 1] == old0 &&
        best_lev1[nb_strengths - 1] == old1) {
      ++unchanged;
      if (unchanged == nb_strengths) {
        const int rem = (max_iters - 1 - i) % nb_strengths;
        if (rem > 0) {
          int tmp0[CDEF_MAX_STRENGTHS];
          int tmp1[CDEF_MAX_STRENGTHS];
          for (int j = 0; j < nb_strengths; ++j) {
            const int src = (j + rem) % nb_strengths;
            tmp0[j] = best_lev0[src];
            tmp1[j] = best_lev1[src];
          }
          memcpy(best_lev0, tmp0, nb_strengths * sizeof(best_lev0[0]));
          memcpy(best_lev1, tmp1, nb_strengths * sizeof(best_lev1[0]));
        }
        break;
      }
    } else {
      unchanged = 0;
    }
  }
  return best_tot_mse;
}

static void copy_sb16_16_highbd(uint16_t *dst, int dstride, const void *src,
                                int src_voffset, int src_hoffset, int sstride,
                                int vsize, int hsize) {
  int r;
  const uint16_t *src16 = (uint16_t *)src;
  const uint16_t *base = &src16[src_voffset * sstride + src_hoffset];
  for (r = 0; r < vsize; r++)
    memcpy(dst + r * dstride, base + r * sstride, hsize * sizeof(*base));
}

static INLINE void fill_cdef_rect(uint16_t *dst, int dstride, int v, int h,
                                  uint16_t val) {
  for (int i = 0; i < v; ++i) {
    uint16_t *const row = dst + i * dstride;
    for (int j = 0; j < h; ++j) row[j] = val;
  }
}

static int sb_all_skip(const CommonModeInfoParams *const mi_params, int mi_row,
                       int mi_col) {
  const int maxr = AVMMIN(mi_params->mi_rows - mi_row, MI_SIZE_64X64);
  const int maxc = AVMMIN(mi_params->mi_cols - mi_col, MI_SIZE_64X64);
  const int stride = mi_params->mi_stride;
  MB_MODE_INFO **mbmi = mi_params->mi_grid_base + mi_row * stride + mi_col;
  for (int r = 0; r < maxr; ++r, mbmi += stride) {
    for (int c = 0; c < maxc; ++c) {
      if (!mbmi[c]->skip_txfm[PLANE_TYPE_Y]) return 0;
    }
  }
  return 1;
}

static AVM_INLINE void reset_frame_mi_cdef_strength(AV2_COMMON *cm) {
  CommonModeInfoParams *const mi_params = &cm->mi_params;
  const int mi_rows = mi_params->mi_rows;
  const int mi_cols = mi_params->mi_cols;
  const int mi_stride = mi_params->mi_stride;
  for (int mi_row = 0; mi_row < mi_rows; mi_row++) {
    for (int mi_col = 0; mi_col < mi_cols; mi_col++) {
      const int grid_idx = mi_row * mi_stride + mi_col;
      MB_MODE_INFO *const mbmi = mi_params->mi_grid_base[grid_idx];
      mbmi->cdef_strength = -1;
    }
  }
}

static int sb_has_active_cdef_block(const CommonModeInfoParams *const mi_params,
                                    int mi_row, int mi_col) {
  const int maxr = AVMMIN(mi_params->mi_rows - mi_row, MI_SIZE_64X64);
  const int maxc = AVMMIN(mi_params->mi_cols - mi_col, MI_SIZE_64X64);
  const int stride = mi_params->mi_stride;
  MB_MODE_INFO **row_ptr = mi_params->mi_grid_base + mi_row * stride + mi_col;
  for (int r = 0; r < maxr; ++r, row_ptr += stride) {
    for (int c = 0; c < maxc;) {
      const MB_MODE_INFO *const mbmi = row_ptr[c];
      if (!is_inter_ref_frame(mbmi->ref_frame[0]) ||
          have_newmv_in_inter_mode(mbmi->mode)) {
        return 1;
      }
      c += mi_size_wide[mbmi->sb_type[PLANE_TYPE_Y]];
    }
  }
  return 0;
}

static INLINE int eval_cdef_strength_curve(int qindex_8bit, int q0, double a,
                                           double b, double c, int max_val) {
  if (qindex_8bit < q0) return 0;
  const double dq = (double)(qindex_8bit - q0);
  const double raw = a * dq * dq + b * dq + c;
  if (raw <= 0.0) return 0;
  if (raw >= (double)max_val) return max_val;
  return (int)(raw + 0.5);
}

static void pick_cdef_from_qp(AV2_COMMON *const cm, bool is_screen_content) {
  const int qindex_offset =
      ((int)cm->seq_params.bit_depth - AVM_BITS_8) * MAXQ_OFFSET;
  const int qindex_8bit =
      clamp(cm->quant_params.base_qindex - qindex_offset, MINQ, MAXQ_8_BITS);
  CdefInfo *const cdef_info = &cm->cdef_info;
  cdef_info->nb_cdef_strengths = 1;
  cdef_info->cdef_damping = AVMMIN(3 + (qindex_8bit >> 6), 6);

  int predicted_y_f1 = 0;
  int predicted_y_f2 = 0;
  int predicted_uv_f1 = 0;
  int predicted_uv_f2 = 0;
  const int num_planes = av2_num_planes(cm);
  const bool is_intra_only = frame_is_intra_only(cm);
  avm_clear_system_state();
  if (is_screen_content) {
    if (!is_intra_only) {
      predicted_y_f1 =
          eval_cdef_strength_curve(qindex_8bit, 70, 0.00022, 0.015, 0.65, 6);
      predicted_y_f2 =
          eval_cdef_strength_curve(qindex_8bit, 120, 0.0, 0.025, 0.55, 2);
      if (num_planes > 1) {
        predicted_uv_f1 =
            eval_cdef_strength_curve(qindex_8bit, 70, 0.00018, 0.012, 0.65, 5);
        predicted_uv_f2 =
            eval_cdef_strength_curve(qindex_8bit, 90, 0.0, 0.020, 0.55, 1);
      }
    } else {
      predicted_y_f1 =
          eval_cdef_strength_curve(qindex_8bit, 70, 0.00060, 0.015, 0.70, 8);
      predicted_y_f2 =
          eval_cdef_strength_curve(qindex_8bit, 105, 0.0, 0.025, 0.55, 2);
      if (num_planes > 1) {
        predicted_uv_f1 =
            eval_cdef_strength_curve(qindex_8bit, 70, 0.00020, 0.010, 0.65, 6);
        predicted_uv_f2 =
            eval_cdef_strength_curve(qindex_8bit, 100, 0.0, 0.020, 0.55, 1);
      }
    }
  } else if (!is_intra_only) {
    predicted_y_f1 =
        eval_cdef_strength_curve(qindex_8bit, 65, 0.00025, 0.024, 0.85, 6);
    predicted_y_f2 =
        eval_cdef_strength_curve(qindex_8bit, 150, 0.0, 0.025, 0.55, 1);
    if (num_planes > 1) {
      predicted_uv_f1 =
          eval_cdef_strength_curve(qindex_8bit, 60, 0.0, 0.0155, 0.52, 3);
      predicted_uv_f2 = 0;
    }
  } else {
    predicted_y_f1 = eval_cdef_strength_curve(qindex_8bit, 82, 0.0020537,
                                              0.023802, 1.0982, 10);
    predicted_y_f2 =
        eval_cdef_strength_curve(qindex_8bit, 67, 0.0005406, 0.0, 0.9557, 2);
    if (num_planes > 1) {
      predicted_uv_f1 = eval_cdef_strength_curve(qindex_8bit, 59, 0.0002465,
                                                 0.062936, 0.4972, 8);
      predicted_uv_f2 = eval_cdef_strength_curve(qindex_8bit, 115, 0.0002500,
                                                 0.050000, 0.0, 1);
    }
  }

  cdef_info->cdef_strengths[0] =
      predicted_y_f1 * CDEF_SEC_STRENGTHS + predicted_y_f2;
  cdef_info->cdef_uv_strengths[0] =
      (num_planes > 1)
          ? (predicted_uv_f1 * CDEF_SEC_STRENGTHS + predicted_uv_f2)
          : 0;
  cdef_info->cdef_frame_enable = (cdef_info->cdef_strengths[0] != 0 ||
                                  cdef_info->cdef_uv_strengths[0] != 0);
  if (!cdef_info->cdef_frame_enable) return;

  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  const int nvfb = (mi_params->mi_rows + MI_SIZE_64X64 - 1) / MI_SIZE_64X64;
  const int nhfb = (mi_params->mi_cols + MI_SIZE_64X64 - 1) / MI_SIZE_64X64;

  // On camera inter frames, avoid closed-loop luma temporal blur on static
  // background filter blocks (no intra or NEWMV blocks) while keeping gentle
  // directional chroma filtering at medium/high QP.
  if (!is_screen_content && !is_intra_only) {
    const int inactive_uv_strength =
        (num_planes > 1 && cdef_info->cdef_uv_strengths[0] > 0 &&
         qindex_8bit >= 65)
            ? CDEF_SEC_STRENGTHS
            : 0;
    if (cdef_info->cdef_strengths[0] != 0 ||
        cdef_info->cdef_uv_strengths[0] != inactive_uv_strength) {
      cdef_info->nb_cdef_strengths = 2;
      cdef_info->cdef_strengths[1] = 0;
      cdef_info->cdef_uv_strengths[1] = inactive_uv_strength;
      int active_count = 0;
      int inactive_count = 0;
      for (int r = 0; r < nvfb; ++r) {
        for (int c = 0; c < nhfb; ++c) {
          const int mi_row = r * MI_SIZE_64X64;
          const int mi_col = c * MI_SIZE_64X64;
          if (cdef_info->cdef_on_skip_txfm_frame_enable == 0 &&
              sb_all_skip(mi_params, mi_row, mi_col)) {
            continue;
          }
          MB_MODE_INFO *const tl =
              mi_params->mi_grid_base[mi_row * mi_params->mi_stride + mi_col];
          if (cm->bru.enabled && tl->sb_active_mode != BRU_ACTIVE_SB) {
            tl->cdef_strength = -1;
            continue;
          }
          const BLOCK_SIZE bs = tl->sb_type[PLANE_TYPE_Y];
          if (bs > BLOCK_64X64 && bs <= BLOCK_256X256) {
            const int bw = block_size_wide[bs];
            const int bh = block_size_high[bs];
            if ((bw == 256 && (c & 3)) || (bh == 256 && (r & 3)) ||
                (bw == 128 && (c & 1)) || (bh == 128 && (r & 1))) {
              continue;
            }
          }
          if (sb_has_active_cdef_block(mi_params, mi_row, mi_col)) {
            tl->cdef_strength = 0;
            ++active_count;
          } else {
            tl->cdef_strength = 1;
            ++inactive_count;
          }
        }
      }
      if (active_count == 0 && inactive_count == 0) {
        cdef_info->nb_cdef_strengths = 1;
        cdef_info->cdef_strengths[0] = 0;
        cdef_info->cdef_uv_strengths[0] = 0;
        cdef_info->cdef_frame_enable = 0;
      } else if (active_count == 0) {
        cdef_info->nb_cdef_strengths = 1;
        cdef_info->cdef_strengths[0] = cdef_info->cdef_strengths[1];
        cdef_info->cdef_uv_strengths[0] = cdef_info->cdef_uv_strengths[1];
        cdef_info->cdef_frame_enable = (cdef_info->cdef_strengths[0] != 0 ||
                                        cdef_info->cdef_uv_strengths[0] != 0);
        if (!cdef_info->cdef_frame_enable) {
          reset_frame_mi_cdef_strength(cm);
        } else {
          for (int r = 0; r < nvfb; ++r) {
            for (int c = 0; c < nhfb; ++c) {
              MB_MODE_INFO *const tl =
                  mi_params
                      ->mi_grid_base[r * MI_SIZE_64X64 * mi_params->mi_stride +
                                     c * MI_SIZE_64X64];
              if (tl->cdef_strength == 1) tl->cdef_strength = 0;
            }
          }
        }
      } else if (inactive_count == 0) {
        cdef_info->nb_cdef_strengths = 1;
      }
      return;
    }
  }

  int has_filtered_sb = 0;
  for (int r = 0; r < nvfb; ++r) {
    for (int c = 0; c < nhfb; ++c) {
      const int mi_row = r * MI_SIZE_64X64;
      const int mi_col = c * MI_SIZE_64X64;
      MB_MODE_INFO *const tl =
          mi_params->mi_grid_base[mi_row * mi_params->mi_stride + mi_col];
      if ((cm->bru.enabled && tl->sb_active_mode != BRU_ACTIVE_SB) ||
          (cdef_info->cdef_on_skip_txfm_frame_enable == 0 &&
           sb_all_skip(mi_params, mi_row, mi_col))) {
        tl->cdef_strength = -1;
      } else {
        tl->cdef_strength = 0;
        has_filtered_sb = 1;
      }
    }
  }
  if (!has_filtered_sb) {
    cdef_info->cdef_strengths[0] = 0;
    cdef_info->cdef_uv_strengths[0] = 0;
    cdef_info->cdef_frame_enable = 0;
  }
}

static AVM_INLINE int get_cdef_context(const AV2_COMMON *const cm,
                                       int cur_cdef_pos) {
  const CommonModeInfoParams *const mi_params = &cm->mi_params;

  int mi_row = cur_cdef_pos / mi_params->mi_stride;
  int mi_col = cur_cdef_pos % mi_params->mi_stride;

  const int neighbor0_cdef_x = mi_col - MI_SIZE_64X64;
  const int neighbor0_cdef_y = mi_row;
  const int neighbor1_cdef_x = mi_col;
  const int neighbor1_cdef_y = mi_row - MI_SIZE_64X64;
  if (mi_row > 0 && mi_col > 0) {
    const int neighbor0_cdef_idx =
        neighbor0_cdef_y * mi_params->mi_stride + neighbor0_cdef_x;
    const int neighbor1_cdef_idx =
        neighbor1_cdef_y * mi_params->mi_stride + neighbor1_cdef_x;

    const int neighbor0_strength_0 =
        mi_params->mi_grid_base[neighbor0_cdef_idx]->cdef_strength == 0;
    const int neighbor1_strength_0 =
        mi_params->mi_grid_base[neighbor1_cdef_idx]->cdef_strength == 0;
    return neighbor0_strength_0 && neighbor1_strength_0
               ? 3
               : neighbor0_strength_0 || neighbor1_strength_0;
  } else if (mi_row > 0 || mi_col > 0) {
    int neighbor_cdef_idx = 0;
    if (mi_row > 0) {
      neighbor_cdef_idx =
          neighbor1_cdef_y * mi_params->mi_stride + neighbor1_cdef_x;
    } else {
      neighbor_cdef_idx =
          neighbor0_cdef_y * mi_params->mi_stride + neighbor0_cdef_x;
    }

    const int neighbor_strength_0 =
        mi_params->mi_grid_base[neighbor_cdef_idx]->cdef_strength == 0;
    return neighbor_strength_0 ? 2 : 0;
  } else {
    return 0;
  }
}

// One filter block of the CDEF search, in raster order.
typedef struct {
  int fbr;
  int fbc;
  BLOCK_SIZE bs;
  int nhb;
  int nvb;
  int hb_step;
  int vb_step;
} CdefSearchJob;

// Read-only inputs of the CDEF search shared by all threads, plus the job
// counter and the per-filter-block output (mse).
typedef struct {
  const AV2_COMMON *cm;
  const MACROBLOCKD *xd;
  const CdefSearchJob *jobs;
  int num_jobs;
  int next_job;  // Protected by job_mutex.
#if CONFIG_MULTITHREAD
  pthread_mutex_t job_mutex;
#endif                                  // CONFIG_MULTITHREAD
  uint64_t (*mse[2])[TOTAL_STRENGTHS];  // Written at distinct job indices.
  int num_planes;
  int nvfb;
  int nhfb;
  int damping;
  int coeff_shift;
  int total_strengths;
  CDEF_PICK_METHOD pick_method;
  int mi_wide_l2[3];
  int mi_high_l2[3];
  int xdec[3];
  int ydec[3];
  uint16_t *ref_buffer[3];
  int ref_stride[3];
} CdefSearchCtx;

// Per-thread scratch buffers and partial results of the CDEF search.
typedef struct {
  DECLARE_ALIGNED(32, uint16_t, inbuf[CDEF_INBUF_SIZE]);
  cdef_list dlist[MI_SIZE_256X256 * MI_SIZE_256X256];
  int dir[CDEF_NBLOCKS][CDEF_NBLOCKS];
  int var[CDEF_NBLOCKS][CDEF_NBLOCKS];
  uint64_t unfiltered_mse;  // Integer sum, independent of the job order.
} CdefSearchScratch;

// Returns the next unprocessed job index, or -1 if all jobs are taken.
static int get_cdef_search_job(CdefSearchCtx *ctx) {
  int job_idx = -1;
#if CONFIG_MULTITHREAD
  pthread_mutex_lock(&ctx->job_mutex);
#endif  // CONFIG_MULTITHREAD
  if (ctx->next_job < ctx->num_jobs) job_idx = ctx->next_job++;
#if CONFIG_MULTITHREAD
  pthread_mutex_unlock(&ctx->job_mutex);
#endif  // CONFIG_MULTITHREAD
  return job_idx;
}

// Batch size for luma 8x8 CDEF search: 16 * 64 uint16_t = 2 KB (L1-hot).
#define CDEF_SEARCH_BATCH_PIXELS 1024
#define CDEF_LUMA_BATCH (CDEF_SEARCH_BATCH_PIXELS / 64)

static INLINE void flush_luma_mse_batch(uint16_t *const *pend_ref,
                                        const uint8_t *pend_p0,
                                        const uint8_t *pend_p1,
                                        const uint8_t *pend_s, int n_pend,
                                        uint16_t *batch_dst, int ref_stride,
                                        int tot_sec, uint64_t *raw_mse) {
  for (int k = 0; k < n_pend; ++k) {
    const uint64_t m = avm_mse_wxh_16bit_highbd(pend_ref[k], ref_stride,
                                                &batch_dst[k * 64], 8, 8, 8);
    const int s = pend_s[k];
    for (int p = pend_p0[k]; p < pend_p1[k]; ++p) {
      raw_mse[p * tot_sec + s] += m;
    }
  }
}

static INLINE void enqueue_luma_mse_batch(uint16_t *ref_blk, int p0, int p1,
                                          int s, uint16_t **pend_ref,
                                          uint8_t *pend_p0, uint8_t *pend_p1,
                                          uint8_t *pend_s, int *n_pend,
                                          uint16_t *batch_dst, int ref_stride,
                                          int tot_sec, uint64_t *raw_mse) {
  const int idx = (*n_pend)++;
  pend_ref[idx] = ref_blk;
  pend_p0[idx] = (uint8_t)p0;
  pend_p1[idx] = (uint8_t)p1;
  pend_s[idx] = (uint8_t)s;
  if (*n_pend == CDEF_LUMA_BATCH) {
    flush_luma_mse_batch(pend_ref, pend_p0, pend_p1, pend_s, *n_pend, batch_dst,
                         ref_stride, tot_sec, raw_mse);
    *n_pend = 0;
  }
}

// Computes the mse of every strength for one filter block and all planes.
static void cdef_search_filter_block(const CdefSearchCtx *ctx,
                                     CdefSearchScratch *scratch, int job_idx) {
  const AV2_COMMON *const cm = ctx->cm;
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  const CdefSearchJob *const job = &ctx->jobs[job_idx];
  const int fbr = job->fbr;
  const int fbc = job->fbc;
  const int nhb = job->nhb;
  const int nvb = job->nvb;
  const int nvfb = ctx->nvfb;
  const int nhfb = ctx->nhfb;
  uint16_t *const inbuf = scratch->inbuf;
  uint16_t *const in = inbuf + CDEF_VBORDER * CDEF_BSTRIDE + CDEF_HBORDER;

  const int cdef_count = av2_cdef_compute_sb_list(
      cm, mi_params, fbr * MI_SIZE_64X64, fbc * MI_SIZE_64X64, scratch->dlist,
      job->bs, ctx->num_planes);
  if (cdef_count == 0) {
    memset(ctx->mse[0][job_idx], 0,
           ctx->total_strengths * sizeof(ctx->mse[0][job_idx][0]));
    if (ctx->num_planes > 1) {
      memset(ctx->mse[1][job_idx], 0,
             ctx->total_strengths * sizeof(ctx->mse[1][job_idx][0]));
    }
    return;
  }

  const int tot_sec = (ctx->pick_method == CDEF_FAST_SEARCH_LVL3)
                          ? REDUCED_SEC_STRENGTHS_LVL3
                          : CDEF_SEC_STRENGTHS;
  const int tot_pri = ctx->total_strengths / tot_sec;
  assert(tot_pri > 0 && tot_pri <= CDEF_PRI_STRENGTHS);
  const int coeff_shift = ctx->coeff_shift;
  const int mse_shift = 2 * coeff_shift;
  int pri_str[CDEF_PRI_STRENGTHS] = { 0 };
  int sec_str[CDEF_SEC_STRENGTHS] = { 0 };
  for (int p = 0; p < tot_pri; ++p) {
    int pri, sec;
    get_cdef_filter_strengths(ctx->pick_method, &pri, &sec, p * tot_sec);
    pri_str[p] = pri << coeff_shift;
  }
  for (int s = 0; s < tot_sec; ++s) {
    int pri, sec;
    get_cdef_filter_strengths(ctx->pick_method, &pri, &sec, s);
    sec_str[s] = (sec + (sec == 3)) << coeff_shift;
  }
  assert(pri_str[0] == 0 && sec_str[0] == 0);

  const cdef_filter_block_func filter_both = av2_cdef_filter_16_0;
  const cdef_filter_block_func filter_pri = av2_cdef_filter_16_1;
  const cdef_filter_block_func filter_sec = av2_cdef_filter_16_2;
  DECLARE_ALIGNED(32, uint16_t, batch_dst[CDEF_SEARCH_BATCH_PIXELS]);

  const int yoff = CDEF_VBORDER * (fbr != 0);
  const int xoff = CDEF_HBORDER * (fbc != 0);
  for (int pli = 0; pli < ctx->num_planes; pli++) {
    /* We avoid filtering the pixels for which some of the pixels to
       average are outside the frame. We could change the filter instead,
       but it would add special cases for any future vectorization. */
    const int ysize = (nvb << ctx->mi_high_l2[pli]) +
                      CDEF_VBORDER * (fbr + job->vb_step < nvfb) + yoff;
    const int xsize = (nhb << ctx->mi_wide_l2[pli]) +
                      CDEF_HBORDER * (fbc + job->hb_step < nhfb) + xoff;
    const int row = fbr * MI_SIZE_64X64 << ctx->mi_high_l2[pli];
    const int col = fbc * MI_SIZE_64X64 << ctx->mi_wide_l2[pli];
    // Fill only the outer border pixels of the active filter window that will
    // not be overwritten by copy_sb16_16_highbd(). dlist covers 8x8 luma
    // blocks (2x2 MI), so odd nvb/nhb rounds up by 1 MI.
    const int total_h =
        (((nvb + 1) & ~1) << ctx->mi_high_l2[pli]) + 2 * CDEF_VBORDER;
    const int total_w =
        (((nhb + 1) & ~1) << ctx->mi_wide_l2[pli]) + 2 * CDEF_HBORDER;
    const int copy_r0 = CDEF_VBORDER - yoff;
    const int copy_r1 = copy_r0 + ysize;
    const int copy_c0 = CDEF_HBORDER - xoff;
    const int copy_c1 = copy_c0 + xsize;
    if (copy_r0 > 0) {
      fill_cdef_rect(inbuf, CDEF_BSTRIDE, copy_r0, total_w, CDEF_VERY_LARGE);
    }
    if (copy_r1 < total_h) {
      fill_cdef_rect(inbuf + copy_r1 * CDEF_BSTRIDE, CDEF_BSTRIDE,
                     total_h - copy_r1, total_w, CDEF_VERY_LARGE);
    }
    if (copy_c0 > 0) {
      fill_cdef_rect(inbuf + copy_r0 * CDEF_BSTRIDE, CDEF_BSTRIDE, ysize,
                     copy_c0, CDEF_VERY_LARGE);
    }
    if (copy_c1 < total_w) {
      fill_cdef_rect(inbuf + copy_r0 * CDEF_BSTRIDE + copy_c1, CDEF_BSTRIDE,
                     ysize, total_w - copy_c1, CDEF_VERY_LARGE);
    }
    // The input window does not depend on the strength, and
    // filtering does not modify 'in', so copy it only once.
    copy_sb16_16_highbd(&in[(-yoff * CDEF_BSTRIDE - xoff)], CDEF_BSTRIDE,
                        ctx->xd->plane[pli].dst.buf, row - yoff, col - xoff,
                        ctx->xd->plane[pli].dst.stride, ysize, xsize);

    if (pli == 0 && ctx->total_strengths > 1) {
      int bi;
      for (bi = 0; bi < cdef_count - 1; bi += 2) {
        const int by1 = scratch->dlist[bi].by;
        const int bx1 = scratch->dlist[bi].bx;
        const int by2 = scratch->dlist[bi + 1].by;
        const int bx2 = scratch->dlist[bi + 1].bx;
        av2_cdef_find_dir_dual(
            &in[8 * by1 * CDEF_BSTRIDE + 8 * bx1],
            &in[8 * by2 * CDEF_BSTRIDE + 8 * bx2], CDEF_BSTRIDE,
            &scratch->var[by1][bx1], &scratch->var[by2][bx2], coeff_shift,
            &scratch->dir[by1][bx1], &scratch->dir[by2][bx2]);
      }
      if (cdef_count & 1) {
        const int by = scratch->dlist[bi].by;
        const int bx = scratch->dlist[bi].bx;
        scratch->dir[by][bx] =
            av2_cdef_find_dir(&in[8 * by * CDEF_BSTRIDE + 8 * bx], CDEF_BSTRIDE,
                              &scratch->var[by][bx], coeff_shift);
      }
    }

    const int xdec = ctx->xdec[pli];
    const int ydec = ctx->ydec[pli];
    const int bw_log2 = 3 - xdec;
    const int bh_log2 = 3 - ydec;
    const int block_width = 1 << bw_log2;
    const int block_height = 1 << bh_log2;
    const int eff_damping = ctx->damping + coeff_shift - (pli != AVM_PLANE_Y);
    const int ref_stride = ctx->ref_stride[pli];
    uint16_t *const ref_base = ctx->ref_buffer[pli] + row * ref_stride + col;

    uint64_t raw_mse[TOTAL_STRENGTHS];
    memset(raw_mse, 0, ctx->total_strengths * sizeof(raw_mse[0]));

    if (pli == AVM_PLANE_Y) {
      assert(xdec == 0 && ydec == 0);
      // Deduplicate primary strengths whose variance-adjusted strength t
      // coincides, and batch filtered 8x8 blocks in an L1-hot buffer before
      // running MSE so filter writes and MSE reads never stall each other.
      uint16_t *pend_ref[CDEF_LUMA_BATCH];
      uint8_t pend_p0[CDEF_LUMA_BATCH];
      uint8_t pend_p1[CDEF_LUMA_BATCH];
      uint8_t pend_s[CDEF_LUMA_BATCH];
      int n_pend = 0;

      for (int bi = 0; bi < cdef_count; ++bi) {
        const int by = scratch->dlist[bi].by;
        const int bx = scratch->dlist[bi].bx;
        uint16_t *const ref_blk = &ref_base[(by << 3) * ref_stride + (bx << 3)];
        uint16_t *const in_blk = &in[(by << 3) * CDEF_BSTRIDE + (bx << 3)];
        const uint64_t unfilt = avm_mse_wxh_16bit_highbd(
            ref_blk, ref_stride, in_blk, CDEF_BSTRIDE, 8, 8);
        const int dir_val = scratch->dir[by][bx];
        const int block_var = scratch->var[by][bx];

        int var_factor = 0;
        int p_zero_end = tot_pri;
        if (block_var != 0) {
          var_factor =
              4 + (block_var >> 6 ? AVMMIN(get_msb(block_var >> 6), 12) : 0);
          p_zero_end = 1;
          while (p_zero_end < tot_pri &&
                 ((pri_str[p_zero_end] * var_factor + 8) >> 4) == 0) {
            ++p_zero_end;
          }
        }

        // s == 0 with t == 0 is unfiltered regardless of dir.
        for (int p = 0; p < p_zero_end; ++p) {
          raw_mse[p * tot_sec] += unfilt;
        }

        // s > 0 with t == 0: av2_cdef_filter_fb passes dir == 0 for p == 0 and
        // dir_val for p >= 1. Merge them whenever dir_val == 0 or
        // p_zero_end == 1.
        if (dir_val == 0 || p_zero_end == 1) {
          for (int s = 1; s < tot_sec; ++s) {
            filter_sec(&batch_dst[n_pend * 64], 8, in_blk, 0, sec_str[s], 0,
                       eff_damping, eff_damping, coeff_shift, 8, 8);
            enqueue_luma_mse_batch(ref_blk, 0, p_zero_end, s, pend_ref, pend_p0,
                                   pend_p1, pend_s, &n_pend, batch_dst,
                                   ref_stride, tot_sec, raw_mse);
          }
        } else {
          for (int s = 1; s < tot_sec; ++s) {
            filter_sec(&batch_dst[n_pend * 64], 8, in_blk, 0, sec_str[s], 0,
                       eff_damping, eff_damping, coeff_shift, 8, 8);
            enqueue_luma_mse_batch(ref_blk, 0, 1, s, pend_ref, pend_p0, pend_p1,
                                   pend_s, &n_pend, batch_dst, ref_stride,
                                   tot_sec, raw_mse);

            filter_sec(&batch_dst[n_pend * 64], 8, in_blk, 0, sec_str[s],
                       dir_val, eff_damping, eff_damping, coeff_shift, 8, 8);
            enqueue_luma_mse_batch(ref_blk, 1, p_zero_end, s, pend_ref, pend_p0,
                                   pend_p1, pend_s, &n_pend, batch_dst,
                                   ref_stride, tot_sec, raw_mse);
          }
        }

        // Remaining primary strengths have monotonically non-decreasing t > 0.
        if (p_zero_end < tot_pri) {
          int p = p_zero_end;
          int t = (pri_str[p] * var_factor + 8) >> 4;
          while (p < tot_pri) {
            int p_end = p + 1;
            int next_t = 0;
            while (p_end < tot_pri) {
              next_t = (pri_str[p_end] * var_factor + 8) >> 4;
              if (next_t != t) break;
              ++p_end;
            }
            filter_pri(&batch_dst[n_pend * 64], 8, in_blk, t, 0, dir_val,
                       eff_damping, eff_damping, coeff_shift, 8, 8);
            enqueue_luma_mse_batch(ref_blk, p, p_end, 0, pend_ref, pend_p0,
                                   pend_p1, pend_s, &n_pend, batch_dst,
                                   ref_stride, tot_sec, raw_mse);
            for (int s = 1; s < tot_sec; ++s) {
              filter_both(&batch_dst[n_pend * 64], 8, in_blk, t, sec_str[s],
                          dir_val, eff_damping, eff_damping, coeff_shift, 8, 8);
              enqueue_luma_mse_batch(ref_blk, p, p_end, s, pend_ref, pend_p0,
                                     pend_p1, pend_s, &n_pend, batch_dst,
                                     ref_stride, tot_sec, raw_mse);
            }
            p = p_end;
            t = next_t;
          }
        }
      }
      if (n_pend > 0) {
        flush_luma_mse_batch(pend_ref, pend_p0, pend_p1, pend_s, n_pend,
                             batch_dst, ref_stride, tot_sec, raw_mse);
      }
    } else {
      // Chroma has no variance-based primary strength adjustment. Iterate
      // (p, s) outer and batch blocks in the 2 KB L1-hot buffer so filter and
      // MSE loops run back-to-back without RAW stalls or tmp_dst overhead.
      const int is_chroma_sub_asym = (pli == 1 && xdec != ydec);
      static const int conv422[8] = { 7, 0, 2, 4, 5, 6, 6, 6 };
      static const int conv440[8] = { 1, 2, 2, 2, 3, 4, 6, 0 };
      const int *const dir_conv = xdec ? conv422 : conv440;

      uint64_t unfilt_sum = 0;
      uint64_t lossless_sum = 0;
      int has_lossless = 0;
      for (int bi = 0; bi < cdef_count; ++bi) {
        const int by = scratch->dlist[bi].by;
        const int bx = scratch->dlist[bi].bx;
        const uint64_t m = avm_mse_wxh_16bit_highbd(
            &ref_base[(by << bh_log2) * ref_stride + (bx << bw_log2)],
            ref_stride, &in[(by << bh_log2) * CDEF_BSTRIDE + (bx << bw_log2)],
            CDEF_BSTRIDE, block_width, block_height);
        unfilt_sum += m;
        if (scratch->dlist[bi].chroma_lossless) {
          lossless_sum += m;
          has_lossless = 1;
        }
      }
      raw_mse[0] = unfilt_sum;

      const int blk_step = block_width * block_height;
      const int batch_max = CDEF_SEARCH_BATCH_PIXELS / blk_step;
      for (int p = 0; p < tot_pri; ++p) {
        const int pri_val = pri_str[p];
        const int s_start = (p == 0) ? 1 : 0;
        for (int s = s_start; s < tot_sec; ++s) {
          // Match av2_cdef_filter_fb()'s per-call in-place dir conversion for
          // 4:2:2/4:4:0 so search remains bit-exact; do not hoist out of loop.
          if (is_chroma_sub_asym) {
            for (int bi = 0; bi < cdef_count; ++bi) {
              const int by = scratch->dlist[bi].by;
              const int bx = scratch->dlist[bi].bx;
              scratch->dir[by][bx] = dir_conv[scratch->dir[by][bx]];
            }
          }
          const int sec_val = sec_str[s];
          const cdef_filter_block_func filter_fn = (p == 0)   ? filter_sec
                                                   : (s == 0) ? filter_pri
                                                              : filter_both;
          uint64_t mse_sum = lossless_sum;
          for (int b0 = 0; b0 < cdef_count; b0 += batch_max) {
            const int b1 = AVMMIN(b0 + batch_max, cdef_count);
            for (int bi = b0; bi < b1; ++bi) {
              if (has_lossless && scratch->dlist[bi].chroma_lossless) continue;
              const int by = scratch->dlist[bi].by;
              const int bx = scratch->dlist[bi].bx;
              filter_fn(&batch_dst[(bi - b0) * blk_step], block_width,
                        &in[(by << bh_log2) * CDEF_BSTRIDE + (bx << bw_log2)],
                        pri_val, sec_val, p ? scratch->dir[by][bx] : 0,
                        eff_damping, eff_damping, coeff_shift, block_width,
                        block_height);
            }
            for (int bi = b0; bi < b1; ++bi) {
              if (has_lossless && scratch->dlist[bi].chroma_lossless) continue;
              const int by = scratch->dlist[bi].by;
              const int bx = scratch->dlist[bi].bx;
              mse_sum += avm_mse_wxh_16bit_highbd(
                  &ref_base[(by << bh_log2) * ref_stride + (bx << bw_log2)],
                  ref_stride, &batch_dst[(bi - b0) * blk_step], block_width,
                  block_width, block_height);
            }
          }
          raw_mse[p * tot_sec + s] = mse_sum;
        }
      }
    }

    scratch->unfiltered_mse += raw_mse[0] >> mse_shift;
    if (pli < 2) {
      for (int gi = 0; gi < ctx->total_strengths; ++gi) {
        ctx->mse[pli][job_idx][gi] = raw_mse[gi] >> mse_shift;
      }
    } else {
      for (int gi = 0; gi < ctx->total_strengths; ++gi) {
        ctx->mse[1][job_idx][gi] += raw_mse[gi] >> mse_shift;
      }
    }
  }
}

// Worker hook of the CDEF search: processes filter blocks until none is left.
static int cdef_search_worker_hook(void *arg1, void *arg2) {
  CdefSearchCtx *const ctx = (CdefSearchCtx *)arg1;
  CdefSearchScratch *const scratch = (CdefSearchScratch *)arg2;
  av2_zero(scratch->dir);
  av2_zero(scratch->var);
  int job_idx;
  while ((job_idx = get_cdef_search_job(ctx)) >= 0) {
    cdef_search_filter_block(ctx, scratch, job_idx);
  }
  return 1;
}

void av2_cdef_search(const YV12_BUFFER_CONFIG *frame,
                     const YV12_BUFFER_CONFIG *ref, AV2_COMMON *cm,
                     MACROBLOCKD *xd,
#if CONFIG_ENTROPY_STATS
                     ThreadData *td,
#endif  // CONFIG_ENTROPY_STATS
                     CDEF_PICK_METHOD pick_method, int rdmult,
                     int bias_against_cdef, bool is_screen_content,
                     AVxWorker *workers, int num_workers) {
  if (cm->seq_params.enable_cdef_on_skip_txfm == CDEF_ON_SKIP_TXFM_DISABLED) {
    cm->cdef_info.cdef_on_skip_txfm_frame_enable = 0;
  } else {
    cm->cdef_info.cdef_on_skip_txfm_frame_enable = 1;
  }

  reset_frame_mi_cdef_strength(cm);

  if (pick_method == CDEF_PICK_FROM_Q) {
    pick_cdef_from_qp(cm, is_screen_content);
    return;
  }

  avm_cdf_prob cdef_strength_index0_cdf[CDEF_STRENGTH_INDEX0_CTX][CDF_SIZE(2)];
  avm_cdf_prob cdef_cdf[CDEF_STRENGTHS_NUM - 1][CDF_SIZE(CDEF_STRENGTHS_NUM)];
  av2_copy(cdef_strength_index0_cdf, cm->fc->cdef_strength_index0_cdf);
  av2_copy(cdef_cdf, cm->fc->cdef_cdf);

  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  const int nvfb = (mi_params->mi_rows + MI_SIZE_64X64 - 1) / MI_SIZE_64X64;
  const int nhfb = (mi_params->mi_cols + MI_SIZE_64X64 - 1) / MI_SIZE_64X64;
  int *sb_index = avm_malloc(nvfb * nhfb * sizeof(*sb_index));

  int damping_offset =
      clamp(cm->quant_params.base_qindex -
                (cm->seq_params.bit_depth == AVM_BITS_8    ? 0
                 : cm->seq_params.bit_depth == AVM_BITS_10 ? 2 * MAXQ_OFFSET
                                                           : 4 * MAXQ_OFFSET),
            MINQ, MAXQ_8_BITS) >>
      6;
  const int damping = AVMMIN(3 + damping_offset, 6);
  const int fast = (pick_method >= CDEF_FAST_SEARCH_LVL1 &&
                    pick_method <= CDEF_FAST_SEARCH_LVL3);
  const int total_strengths = nb_cdef_strengths[pick_method];
  const int num_planes = av2_num_planes(cm);
  av2_setup_dst_planes(xd->plane, frame, 0, 0, 0, num_planes, NULL);
  uint64_t (*mse[2])[TOTAL_STRENGTHS];
  mse[0] = avm_malloc(sizeof(**mse) * nvfb * nhfb);
  mse[1] = avm_malloc(sizeof(**mse) * nvfb * nhfb);

  int mi_wide_l2[3];
  int mi_high_l2[3];
  int xdec[3];
  int ydec[3];
  uint16_t *ref_buffer[3] = { ref->y_buffer, ref->u_buffer, ref->v_buffer };
  int ref_stride[3] = { ref->y_stride, ref->uv_stride, ref->uv_stride };

  for (int pli = 0; pli < num_planes; pli++) {
    xdec[pli] = xd->plane[pli].subsampling_x;
    ydec[pli] = xd->plane[pli].subsampling_y;
    mi_wide_l2[pli] = MI_SIZE_LOG2 - xd->plane[pli].subsampling_x;
    mi_high_l2[pli] = MI_SIZE_LOG2 - xd->plane[pli].subsampling_y;
  }

  const int coeff_shift = AVMMAX(cm->seq_params.bit_depth - 8, 0);
  // Collect the filter blocks to search in raster order. The mse of a filter
  // block is stored at its position in this list, so the result does not
  // depend on which thread processes which block.
  CdefSearchJob *jobs;
  CHECK_MEM_ERROR(cm, jobs, avm_malloc(nvfb * nhfb * sizeof(*jobs)));
  int sb_count = 0;
  for (int fbr = 0; fbr < nvfb; ++fbr) {
    for (int fbc = 0; fbc < nhfb; ++fbc) {
      // No filtering if the entire filter block is skipped
      if (cm->cdef_info.cdef_on_skip_txfm_frame_enable == 0 &&
          sb_all_skip(mi_params, fbr * MI_SIZE_64X64, fbc * MI_SIZE_64X64)) {
        continue;
      }

      MB_MODE_INFO *const mbmi =
          mi_params->mi_grid_base[MI_SIZE_64X64 * fbr * mi_params->mi_stride +
                                  MI_SIZE_64X64 * fbc];
      if (cm->bru.enabled && mbmi->sb_active_mode != BRU_ACTIVE_SB) {
        mbmi->cdef_strength = -1;
        continue;
      }
      BLOCK_SIZE bs = mbmi->sb_type[PLANE_TYPE_Y];
      if (bs > BLOCK_64X64 && bs <= BLOCK_256X256) {
        const int bw = block_size_wide[bs];
        const int bh = block_size_high[bs];
        if ((bw == 256 && (fbc & 3)) || (bh == 256 && (fbr & 3))) {
          continue;
        };
        if ((bw == 128 && (fbc & 1)) || (bh == 128 && (fbr & 1))) {
          continue;
        };
      }

      int nhb = AVMMIN(MI_SIZE_64X64, mi_params->mi_cols - MI_SIZE_64X64 * fbc);
      int nvb = AVMMIN(MI_SIZE_64X64, mi_params->mi_rows - MI_SIZE_64X64 * fbr);
      int hb_step = 1;
      int vb_step = 1;
      if (bs > BLOCK_64X64 && bs <= BLOCK_256X256) {
        if (block_size_wide[bs] == 256) {
          nhb =
              AVMMIN(MI_SIZE_256X256, mi_params->mi_cols - MI_SIZE_64X64 * fbc);
          hb_step = 4;
        }
        if (block_size_high[bs] == 256) {
          nvb =
              AVMMIN(MI_SIZE_256X256, mi_params->mi_rows - MI_SIZE_64X64 * fbr);
          vb_step = 4;
        }
        if (block_size_wide[bs] == 128) {
          nhb =
              AVMMIN(MI_SIZE_128X128, mi_params->mi_cols - MI_SIZE_64X64 * fbc);
          hb_step = 2;
        }
        if (block_size_high[bs] == 128) {
          nvb =
              AVMMIN(MI_SIZE_128X128, mi_params->mi_rows - MI_SIZE_64X64 * fbr);
          vb_step = 2;
        }
      } else {
        bs = BLOCK_64X64;
      }

      CdefSearchJob *const job = &jobs[sb_count];
      job->fbr = fbr;
      job->fbc = fbc;
      job->bs = bs;
      job->nhb = nhb;
      job->nvb = nvb;
      job->hb_step = hb_step;
      job->vb_step = vb_step;
      sb_index[sb_count++] =
          MI_SIZE_64X64 * fbr * mi_params->mi_stride + MI_SIZE_64X64 * fbc;
    }
  }

  CdefSearchCtx search_ctx;
  search_ctx.cm = cm;
  search_ctx.xd = xd;
  search_ctx.jobs = jobs;
  search_ctx.num_jobs = sb_count;
  search_ctx.next_job = 0;
  search_ctx.mse[0] = mse[0];
  search_ctx.mse[1] = mse[1];
  search_ctx.num_planes = num_planes;
  search_ctx.nvfb = nvfb;
  search_ctx.nhfb = nhfb;
  search_ctx.damping = damping;
  search_ctx.coeff_shift = coeff_shift;
  search_ctx.total_strengths = total_strengths;
  search_ctx.pick_method = pick_method;
  for (int pli = 0; pli < num_planes; pli++) {
    search_ctx.mi_wide_l2[pli] = mi_wide_l2[pli];
    search_ctx.mi_high_l2[pli] = mi_high_l2[pli];
    search_ctx.xdec[pli] = xdec[pli];
    search_ctx.ydec[pli] = ydec[pli];
    search_ctx.ref_buffer[pli] = ref_buffer[pli];
    search_ctx.ref_stride[pli] = ref_stride[pli];
  }
#if CONFIG_MULTITHREAD
  pthread_mutex_init(&search_ctx.job_mutex, NULL);
#endif  // CONFIG_MULTITHREAD

  const int use_mt = num_workers > 1 && sb_count > 1;
  const int num_scratch = use_mt ? num_workers : 1;
  CdefSearchScratch *scratch;
  CHECK_MEM_ERROR(cm, scratch,
                  avm_memalign(32, num_scratch * sizeof(*scratch)));
  for (int i = 0; i < num_scratch; i++) {
    scratch[i].unfiltered_mse = 0;
  }
  int had_error = 0;
  if (use_mt) {
    had_error = !av2_run_workers(workers, num_workers, cdef_search_worker_hook,
                                 &search_ctx, scratch, sizeof(*scratch));
  } else {
    av2_zero(scratch->dir);
    av2_zero(scratch->var);
    for (int i = 0; i < sb_count; ++i) {
      cdef_search_filter_block(&search_ctx, scratch, i);
    }
  }
  uint64_t unfiltered_mse = 0;
  for (int i = 0; i < num_scratch; i++) {
    unfiltered_mse += scratch[i].unfiltered_mse;
  }
#if CONFIG_MULTITHREAD
  pthread_mutex_destroy(&search_ctx.job_mutex);
#endif  // CONFIG_MULTITHREAD
  avm_free(scratch);
  avm_free(jobs);
  if (had_error) {
    avm_free(mse[0]);
    avm_free(mse[1]);
    avm_free(sb_index);
    avm_internal_error(&cm->error, AVM_CODEC_ERROR, "Failed to search cdef");
  }

  /* Search for different number of signalling bits. */
  int best_nb_strength = 0;
  uint64_t best_rd = UINT64_MAX;
  CdefInfo *const cdef_info = &cm->cdef_info;
  int best_cdef_on = 0;
  int greedy_lev0[CDEF_MAX_STRENGTHS] = { 0 };
  int greedy_lev1[CDEF_MAX_STRENGTHS] = { 0 };
  uint64_t greedy_mse[CDEF_MAX_STRENGTHS] = { 0 };
  uint64_t *m0_min = NULL;
  uint64_t *m1_min = NULL;
  if (num_planes > 1) {
    if (sb_count > 0) {
      m0_min = avm_malloc(2 * (size_t)sb_count * sizeof(*m0_min));
      if (!m0_min) {
        avm_free(mse[0]);
        avm_free(mse[1]);
        avm_free(sb_index);
        avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                           "Failed to allocate cdef min mse arrays");
      }
      m1_min = m0_min + sb_count;
      for (int i = 0; i < sb_count; ++i) {
        uint64_t min0 = mse[0][i][0];
        uint64_t min1 = mse[1][i][0];
        for (int j = 1; j < total_strengths; ++j) {
          if (mse[0][i][j] < min0) min0 = mse[0][i][j];
          if (mse[1][i][j] < min1) min1 = mse[1][i][j];
        }
        m0_min[i] = min0;
        m1_min[i] = min1;
      }
    }
    for (int i = 0; i < 8; ++i) {
      greedy_mse[i] = search_one_dual(greedy_lev0, greedy_lev1, i, mse, m0_min,
                                      m1_min, sb_count, pick_method);
    }
  }
  for (int nb_strengths = 1; nb_strengths <= 8; nb_strengths++) {
    int best_lev0[CDEF_MAX_STRENGTHS];
    int best_lev1[CDEF_MAX_STRENGTHS] = { 0 };
    uint64_t tot_mse;
    if (num_planes > 1) {
      tot_mse = joint_strength_search_dual(
          best_lev0, best_lev1, nb_strengths, greedy_lev0, greedy_lev1,
          greedy_mse[nb_strengths - 1], mse, m0_min, m1_min, sb_count,
          pick_method);
    } else {
      tot_mse = joint_strength_search(best_lev0, nb_strengths, mse[0], sb_count,
                                      pick_method);
    }

    int luma_strength_less_4_count = 0;
    int chroma_strength_less_4_count = 0;
    for (int level = 0; level < nb_strengths; ++level) {
      if (best_lev0[level] < 4) {
        luma_strength_less_4_count++;
      }
      if (num_planes > 1 && best_lev1[level] < 4) {
        chroma_strength_less_4_count++;
      }
    }
    int luma_bits = luma_strength_less_4_count * 2;
    luma_bits +=
        (nb_strengths - luma_strength_less_4_count) * CDEF_STRENGTH_BITS;
    // Bits to indicate if each strength is less than 4
    luma_bits += nb_strengths;

    int chroma_bits = 0;
    if (num_planes > 1) {
      chroma_bits += chroma_strength_less_4_count * 2;
      chroma_bits +=
          (nb_strengths - chroma_strength_less_4_count) * CDEF_STRENGTH_BITS;
      // Bits to indicate if each strength is less than 4
      chroma_bits += nb_strengths;
    }

    /* check if cdef is on for the current frame, and assign total bits
     * accordingly. */
    const int cdef_on_bits = luma_bits + chroma_bits + 1 + 2 + 3;

    const int cdef_off_bit = 1;
    const int is_cdef_on = (nb_strengths != 1 || best_lev0[0] || best_lev1[0]);
    const int total_bits = is_cdef_on ? cdef_on_bits : cdef_off_bit;
    int rate_cost = av2_cost_literal(total_bits);
    if (is_cdef_on) {
      tot_mse = 0;
      int cost_from_cdf[CDEF_STRENGTHS_NUM];
      if (nb_strengths > 2) {
        av2_cost_tokens_from_cdf(cost_from_cdf, cdef_cdf[nb_strengths - 3],
                                 CDEF_STRENGTHS_NUM, NULL);
      }
      for (int count_idx = 0; count_idx < sb_count; count_idx++) {
        uint64_t best_mse = UINT64_MAX;
        uint64_t best_rdo = UINT64_MAX;
        int best_sb_rate_cost = 0;
        int best_gi = 0;
        const int strength_index0_ctx =
            get_cdef_context(cm, sb_index[count_idx]);
        int strength_index0_cost[2];
        if (nb_strengths >= 2) {
          av2_cost_tokens_from_cdf(
              strength_index0_cost,
              cdef_strength_index0_cdf[strength_index0_ctx], 2, NULL);
        }
        for (int gi = 0; gi < nb_strengths; gi++) {
          uint64_t curr = mse[0][count_idx][best_lev0[gi]];
          if (num_planes > 1) curr += mse[1][count_idx][best_lev1[gi]];
          int sb_rate_cost = 0;
          if (nb_strengths >= 2) {
            if (gi == 0) {
              sb_rate_cost = strength_index0_cost[1];
            } else if (gi == 1 && nb_strengths == 2) {
              sb_rate_cost = strength_index0_cost[0];
            } else {
              sb_rate_cost = strength_index0_cost[0] + cost_from_cdf[gi - 1];
            }
          }

          const uint64_t curr_rdo = RDCOST(rdmult, sb_rate_cost, curr * 16);
          if (curr_rdo < best_rdo) {
            best_gi = gi;
            best_sb_rate_cost = sb_rate_cost;
            best_mse = curr;
            best_rdo = curr_rdo;
          }
        }
        rate_cost += best_sb_rate_cost;
        tot_mse += best_mse;
        if (nb_strengths >= 2) {
          update_cdf(cdef_strength_index0_cdf[strength_index0_ctx],
                     best_gi == 0, 2);
          if (nb_strengths > 2 && best_gi >= 1) {
            update_cdf(cdef_cdf[nb_strengths - 3], best_gi - 1,
                       nb_strengths - 1);
            av2_cost_tokens_from_cdf(cost_from_cdf, cdef_cdf[nb_strengths - 3],
                                     CDEF_STRENGTHS_NUM, NULL);
          }
        }

        mi_params->mi_grid_base[sb_index[count_idx]]->cdef_strength = best_gi;
        BLOCK_SIZE bsize_y =
            mi_params->mi_grid_base[sb_index[count_idx]]->sb_type[PLANE_TYPE_Y];
        const int bh = mi_size_high[bsize_y];
        const int bw = mi_size_wide[bsize_y];
        int mi_row = sb_index[count_idx] / mi_params->mi_stride;
        int mi_col = sb_index[count_idx] % mi_params->mi_stride;
        if (bsize_y == BLOCK_256X256 || bsize_y == BLOCK_256X128 ||
            bsize_y == BLOCK_128X256 || bsize_y == BLOCK_128X128 ||
            bsize_y == BLOCK_128X64 || bsize_y == BLOCK_64X128) {
          const int x_inside_boundary = AVMMIN(bw, mi_params->mi_cols - mi_col);
          const int y_inside_boundary = AVMMIN(bh, mi_params->mi_rows - mi_row);
          int idx = mi_params->mi_stride;
          for (int y = 0; y < y_inside_boundary; ++y) {
            for (int x = 0; x < x_inside_boundary; ++x) {
              mi_params->mi_grid_base[sb_index[count_idx] + y * idx + x]
                  ->cdef_strength = best_gi;
            }
          }
        }
      }
    }
    const uint64_t dist = tot_mse * 16;
    const uint64_t rd = RDCOST(rdmult, rate_cost, dist);
    if (rd < best_rd) {
      best_cdef_on = is_cdef_on;
      best_rd = rd;
      best_nb_strength = nb_strengths;
      memcpy(cdef_info->cdef_strengths, best_lev0,
             nb_strengths * sizeof(best_lev0[0]));
      if (num_planes > 1) {
        memcpy(cdef_info->cdef_uv_strengths, best_lev1,
               nb_strengths * sizeof(best_lev1[0]));
      }
    }
  }

  if (best_cdef_on) {
    uint64_t unfiltered_rd =
        RDCOST(rdmult, av2_cost_literal(1), unfiltered_mse * 16);

    if (unfiltered_rd < INT64_MAX && bias_against_cdef) {
      const double bias_against_cdef_thr = 0.9;
      unfiltered_rd = (int64_t)(unfiltered_rd * bias_against_cdef_thr);
    }

    if (unfiltered_rd < best_rd) {
      best_nb_strength = 1;
      cm->cdef_info.cdef_frame_enable = 0;
      cm->cdef_info.cdef_strengths[0] = 0;
      cm->cdef_info.nb_cdef_strengths = 1;
      cm->cdef_info.cdef_uv_strengths[0] = 0;
    }
  }

  av2_copy(cdef_strength_index0_cdf, cm->fc->cdef_strength_index0_cdf);
  av2_copy(cdef_cdf, cm->fc->cdef_cdf);
  cdef_info->nb_cdef_strengths = best_nb_strength;
  int final_cost_from_cdf[CDEF_STRENGTHS_NUM];
  if (best_nb_strength > 2) {
    av2_cost_tokens_from_cdf(final_cost_from_cdf,
                             cdef_cdf[best_nb_strength - 3], CDEF_STRENGTHS_NUM,
                             NULL);
  }
  for (int i = 0; i < sb_count; i++) {
    uint64_t best_mse = UINT64_MAX;
    int best_gi = 0;
    const int strength_index0_ctx = get_cdef_context(cm, sb_index[i]);
    int strength_index0_cost[2];
    if (best_nb_strength >= 2) {
      av2_cost_tokens_from_cdf(strength_index0_cost,
                               cdef_strength_index0_cdf[strength_index0_ctx], 2,
                               NULL);
    }
    for (int gi = 0; gi < best_nb_strength; gi++) {
      uint64_t curr = mse[0][i][cdef_info->cdef_strengths[gi]];
      if (num_planes > 1) curr += mse[1][i][cdef_info->cdef_uv_strengths[gi]];
      int sb_rate_cost = 0;
      if (best_nb_strength >= 2) {
        if (gi == 0) {
          sb_rate_cost = strength_index0_cost[1];
        } else if (gi == 1 && best_nb_strength == 2) {
          sb_rate_cost = strength_index0_cost[0];
        } else {
          sb_rate_cost = strength_index0_cost[0] + final_cost_from_cdf[gi - 1];
        }
      }

      curr = RDCOST(rdmult, sb_rate_cost, curr * 16);
      if (curr < best_mse) {
        best_gi = gi;
        best_mse = curr;
      }
    }
    if (best_nb_strength >= 2) {
#if CONFIG_ENTROPY_STATS
      ++td->counts
            ->cdef_strength_index0_cnts[strength_index0_ctx][best_gi == 0];
      if (best_nb_strength > 2 && best_gi >= 1) {
        ++td->counts->cdef_cnts[best_nb_strength - 3][best_gi];
      }
#endif  // CONFIG_ENTROPY_STATS
      update_cdf(cdef_strength_index0_cdf[strength_index0_ctx], best_gi == 0,
                 2);
      if (best_nb_strength > 2 && best_gi >= 1) {
        update_cdf(cdef_cdf[best_nb_strength - 3], best_gi - 1,
                   best_nb_strength - 1);
        av2_cost_tokens_from_cdf(final_cost_from_cdf,
                                 cdef_cdf[best_nb_strength - 3],
                                 CDEF_STRENGTHS_NUM, NULL);
      }
    }

    mi_params->mi_grid_base[sb_index[i]]->cdef_strength = best_gi;
    BLOCK_SIZE bsize_y =
        mi_params->mi_grid_base[sb_index[i]]->sb_type[PLANE_TYPE_Y];
    const int bh = mi_size_high[bsize_y];
    const int bw = mi_size_wide[bsize_y];
    int mi_row = sb_index[i] / mi_params->mi_stride;
    int mi_col = sb_index[i] % mi_params->mi_stride;
    int nhb = AVMMIN(AVMMAX(bw, MI_SIZE_64X64), mi_params->mi_cols - mi_col);
    int nvb = AVMMIN(AVMMAX(bh, MI_SIZE_64X64), mi_params->mi_rows - mi_row);
    for (int j = 0; j < nvb; j++) {
      for (int k = 0; k < nhb; k++) {
        const int grid_idx = get_mi_grid_idx(mi_params, mi_row + j, mi_col + k);
        mi_params->mi_grid_base[grid_idx]->cdef_strength = best_gi;
      }
    }
  }

  if (fast) {
    for (int j = 0; j < cdef_info->nb_cdef_strengths; j++) {
      const int luma_strength = cdef_info->cdef_strengths[j];
      const int chroma_strength = cdef_info->cdef_uv_strengths[j];
      int pri_strength, sec_strength;

      STORE_CDEF_FILTER_STRENGTH(cdef_info->cdef_strengths[j], pick_method,
                                 luma_strength);
      STORE_CDEF_FILTER_STRENGTH(cdef_info->cdef_uv_strengths[j], pick_method,
                                 chroma_strength);
    }
  }

  cdef_info->cdef_damping = damping;
  cdef_info->cdef_frame_enable =
      (cdef_info->nb_cdef_strengths > 1 || cdef_info->cdef_strengths[0] ||
       cdef_info->cdef_uv_strengths[0]);

  avm_free(m0_min);
  avm_free(mse[0]);
  avm_free(mse[1]);
  avm_free(sb_index);
}
