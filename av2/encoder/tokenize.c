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
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "avm_mem/avm_mem.h"

#include "av2/common/entropy.h"
#include "av2/common/pred_common.h"
#include "av2/common/scan.h"
#include "av2/common/seg_common.h"

#include "av2/common/cost.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/encodetxb.h"
#include "av2/encoder/rdopt.h"
#include "av2/encoder/tokenize.h"

// Fast rate-only palette color map costing for horizontal (direction == 0)
// or vertical (direction == 1) scan with early exit at max_rate.
// Early exit relies on all symbol costs in identity_row_cost and color_cost
// being non-negative (true for av2_cost_tokens_from_cdf(), which is > 0).
static int cost_color_map_fast(const Av2ColorMapParam *param, int direction,
                               int max_rate) {
  const uint8_t *const color_map = param->color_map;
  const int (*const row_cost)[3] = *param->identity_row_cost;
  const int num_colors = param->n_colors;
  assert(num_colors >= PALETTE_MIN_SIZE && num_colors <= PALETTE_MAX_SIZE);
  const int palette_size_idx = num_colors - PALETTE_MIN_SIZE;
  const int (*const c_cost)[PALETTE_COLORS] =
      (*param->color_cost)[palette_size_idx];
  const int stride = param->plane_width;
  const int rows = param->rows;
  const int cols = param->cols;
  assert(rows > 0 && cols > 0);
  assert(stride >= cols && param->plane_height >= rows);
  int this_rate = 0;

  if (param->plane_width < 64 && param->plane_height < 64) {
    this_rate += av2_cost_literal(1);  // direction_cost
  }

  int prev_identity_row_flag = 0;
  if (!direction) {
    for (int y = 0; y < rows; ++y) {
      const uint8_t *const cur_row = color_map + y * stride;
      const uint8_t *const prev_row = (y > 0) ? cur_row - stride : NULL;
      int identity_row_flag;
      if (y > 0 && memcmp(prev_row, cur_row, cols) == 0) {
        identity_row_flag = 2;
      } else {
        identity_row_flag = 1;
        const uint8_t first = cur_row[0];
        for (int x = 1; x < cols; ++x) {
          if (cur_row[x] != first) {
            identity_row_flag = 0;
            break;
          }
        }
      }
      const int ctx = (y == 0) ? 3 : prev_identity_row_flag;
      this_rate += row_cost[ctx][identity_row_flag];
      if (identity_row_flag == 1) {
        if (y > 0) {
          const int idx =
              av2_get_palette_color_idx_border(prev_row[0], cur_row[0]);
          assert(idx >= 0 && idx < num_colors);
          this_rate += c_cost[0][idx];
        }
      } else if (identity_row_flag == 0) {
        if (y == 0) {
          int left = cur_row[0];
          for (int x = 1; x < cols; ++x) {
            const int cur = cur_row[x];
            const int idx = av2_get_palette_color_idx_border(left, cur);
            assert(idx >= 0 && idx < num_colors);
            this_rate += c_cost[0][idx];
            left = cur;
          }
        } else {
          int n0 = cur_row[0];
          int n1 = prev_row[0];
          const int first_idx = av2_get_palette_color_idx_border(n1, n0);
          assert(first_idx >= 0 && first_idx < num_colors);
          this_rate += c_cost[0][first_idx];
          for (int x = 1; x < cols; ++x) {
            const int cur = cur_row[x];
            const int n2 = prev_row[x];
            int color_new_idx;
            const int color_ctx = av2_get_palette_color_ctx_interior(
                n0, n1, n2, cur, &color_new_idx);
            assert(color_new_idx >= 0 && color_new_idx < num_colors);
            this_rate += c_cost[color_ctx][color_new_idx];
            n0 = cur;
            n1 = n2;
          }
        }
      }
      if (this_rate >= max_rate) return this_rate;
      prev_identity_row_flag = identity_row_flag;
    }
  } else {
    for (int x = 0; x < cols; ++x) {
      int is_copy = (x > 0);
      int is_const = 1;
      const uint8_t first = color_map[x];
      const uint8_t *row = color_map;
      for (int y = 0; y < rows; ++y, row += stride) {
        const uint8_t val = row[x];
        if (is_copy && row[x - 1] != val) is_copy = 0;
        if (is_const && val != first) is_const = 0;
        if (!is_copy && !is_const) break;
      }
      const int identity_row_flag = is_copy ? 2 : is_const;
      const int ctx = (x == 0) ? 3 : prev_identity_row_flag;
      this_rate += row_cost[ctx][identity_row_flag];
      if (identity_row_flag == 1) {
        if (x > 0) {
          const int idx =
              av2_get_palette_color_idx_border(color_map[x - 1], color_map[x]);
          assert(idx >= 0 && idx < num_colors);
          this_rate += c_cost[0][idx];
        }
      } else if (identity_row_flag == 0) {
        if (x == 0) {
          int top = color_map[0];
          const uint8_t *rptr = color_map + stride;
          for (int y = 1; y < rows; ++y, rptr += stride) {
            const int cur = rptr[0];
            const int idx = av2_get_palette_color_idx_border(top, cur);
            assert(idx >= 0 && idx < num_colors);
            this_rate += c_cost[0][idx];
            top = cur;
          }
        } else {
          int n1 = color_map[x - 1];
          int n2 = color_map[x];
          const int first_idx = av2_get_palette_color_idx_border(n1, n2);
          assert(first_idx >= 0 && first_idx < num_colors);
          this_rate += c_cost[0][first_idx];
          const uint8_t *rptr = color_map + stride;
          for (int y = 1; y < rows; ++y, rptr += stride) {
            const int n0 = rptr[x - 1];
            const int cur = rptr[x];
            int color_new_idx;
            const int color_ctx = av2_get_palette_color_ctx_interior(
                n0, n1, n2, cur, &color_new_idx);
            assert(color_new_idx >= 0 && color_new_idx < num_colors);
            this_rate += c_cost[color_ctx][color_new_idx];
            n1 = n0;
            n2 = cur;
          }
        }
      }
      if (this_rate >= max_rate) return this_rate;
      prev_identity_row_flag = identity_row_flag;
    }
  }
  return this_rate;
}

// Tokenizes a palette color map for the chosen scan direction, updating CDFs
// and entropy stats when requested.
static void tokenize_color_map(const Av2ColorMapParam *param, TokenExtra **t,
                               int plane, int allow_update_cdf,
                               FRAME_COUNTS *counts, int direction) {
  const uint8_t *const color_map = param->color_map;
  MapCdf map_cdf = param->map_cdf;
  IdentityRowCdf identity_row_cdf = param->identity_row_cdf;
  const int plane_block_width = param->plane_width;
  const int rows = param->rows;
  const int cols = param->cols;
  const int num_colors = param->n_colors;
  const int palette_size_idx = num_colors - PALETTE_MIN_SIZE;

  (void)plane;
  (void)counts;
  int prev_identity_row_flag = 0;
  int identity_row_flag = 0;
  const int axis1_limit = direction ? rows : cols;
  const int axis2_limit = direction ? cols : rows;
  for (int ax2 = 0; ax2 < axis2_limit; ax2++) {
    int line_copy_flag = 0;
    if (ax2 > 0) {
      line_copy_flag = 1;
      for (int ax1 = 0; ax1 < axis1_limit; ax1++) {
        const int y = direction ? ax1 : ax2;
        const int x = direction ? ax2 : ax1;
        if (direction) {
          // Vertical
          if (color_map[y * plane_block_width + (x - 1)] !=
              color_map[y * plane_block_width + x]) {
            line_copy_flag = 0;
            break;
          }
        } else {
          // Horizontal
          if (color_map[(y - 1) * plane_block_width + x] !=
              color_map[y * plane_block_width + x]) {
            line_copy_flag = 0;
            break;
          }
        }
      }
    }
    if (line_copy_flag) {
      identity_row_flag = 2;
    } else {
      identity_row_flag = 1;
      for (int ax1 = 1; ax1 < axis1_limit; ax1++) {
        const int y = direction ? ax1 : ax2;
        const int x = direction ? ax2 : ax1;
        if (direction) {
          if (color_map[(y - 1) * plane_block_width + x] !=
              color_map[y * plane_block_width + x]) {
            identity_row_flag = 0;
            break;
          }
          // Vertical
        } else {
          // Horizontal
          if (color_map[y * plane_block_width + x - 1] !=
              color_map[y * plane_block_width + x]) {
            identity_row_flag = 0;
            break;
          }
        }
      }
    }
    const int ctx = ax2 == 0 ? 3 : prev_identity_row_flag;
    for (int ax1 = 0; ax1 < axis1_limit; ax1++) {
      if (ax1 == 0 && ax2 == 0) {
        (*t)->token = param->color_map[0];
        // These are used to derive colour map cdf during the bitstream
        // preparation. Therefore, they are initialized to -1 as an indication
        // of invalidity when not required.
        (*t)->color_map_palette_size_idx = -1;
        (*t)->color_map_ctx_idx = -1;
        (*t)->identity_row_flag = identity_row_flag;
        (*t)->identity_row_ctx = ctx;
        (*t)->direction = direction;
        (*t)++;
        if (allow_update_cdf) {
          update_cdf(identity_row_cdf[ctx], identity_row_flag, 3);
        }
      } else {
        int color_new_idx;
        const int y = direction ? ax1 : ax2;
        const int x = direction ? ax2 : ax1;
        const int color_ctx = av2_get_palette_color_ctx_enc(
            color_map, plane_block_width, y, x, &color_new_idx);
        assert(color_new_idx >= 0 && color_new_idx < num_colors);
        (*t)->token = color_new_idx;
        (*t)->color_map_palette_size_idx = palette_size_idx;
        (*t)->color_map_ctx_idx = color_ctx;
        (*t)->identity_row_flag = identity_row_flag;
        (*t)->identity_row_ctx = ctx;
        (*t)->direction = direction;
        (*t)++;

        if (allow_update_cdf) {
          if (ax1 == 0) update_cdf(identity_row_cdf[ctx], identity_row_flag, 3);

          if (!line_copy_flag && (!identity_row_flag || ax1 == 0)) {
            update_cdf(map_cdf[palette_size_idx][color_ctx], color_new_idx,
                       num_colors);
          }
        }
#if CONFIG_ENTROPY_STATS
        if (counts != NULL) {
          if (plane) {
            ++counts->palette_uv_color_index[palette_size_idx][color_ctx]
                                            [color_new_idx];
          } else {
            ++counts->palette_y_color_index[palette_size_idx][color_ctx]
                                           [color_new_idx];
          }
        }
#endif
      }
    }
    prev_identity_row_flag = identity_row_flag;
  }
}

static void get_palette_params(const MACROBLOCK *const x, int plane,
                               BLOCK_SIZE bsize, Av2ColorMapParam *params) {
  const MACROBLOCKD *const xd = &x->e_mbd;
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  const PALETTE_MODE_INFO *const pmi = &mbmi->palette_mode_info;
  params->color_map = xd->plane[plane].color_index_map;
  params->map_cdf = xd->tile_ctx->palette_y_color_index_cdf;

  params->identity_row_cdf = plane ? xd->tile_ctx->identity_row_cdf_uv
                                   : xd->tile_ctx->identity_row_cdf_y;
  params->identity_row_cost = plane ? &x->mode_costs.palette_uv_row_flag_cost
                                    : &x->mode_costs.palette_y_row_flag_cost;
  params->color_cost = &x->mode_costs.palette_y_color_cost;
  params->n_colors = pmi->palette_size[plane];
  av2_get_block_dimensions(bsize, plane, xd, &params->plane_width,
                           &params->plane_height, &params->rows, &params->cols);
}

// TODO(any): Remove this function
static void get_color_map_params(const MACROBLOCK *const x, int plane,
                                 BLOCK_SIZE bsize, TX_SIZE tx_size,
                                 COLOR_MAP_TYPE type,
                                 Av2ColorMapParam *params) {
  (void)tx_size;
  memset(params, 0, sizeof(*params));
  switch (type) {
    case PALETTE_MAP: get_palette_params(x, plane, bsize, params); break;
    default: assert(0 && "Invalid color map type"); return;
  }
}

int av2_cost_color_map(const MACROBLOCK *const x, int plane, BLOCK_SIZE bsize,
                       TX_SIZE tx_size, COLOR_MAP_TYPE type) {
  assert(plane == 0 || plane == 1);
  Av2ColorMapParam color_map_params;
  get_color_map_params(x, plane, bsize, tx_size, type, &color_map_params);

  const int dir0 = cost_color_map_fast(&color_map_params, 0, INT_MAX);
  // Direction 1 is only allowed for blocks smaller than 64 in both dimensions.
  if (color_map_params.plane_width >= 64 ||
      color_map_params.plane_height >= 64) {
    return dir0;
  }
  const int dir1 = cost_color_map_fast(&color_map_params, 1, dir0);
  return AVMMIN(dir0, dir1);
}

void av2_tokenize_color_map(const MACROBLOCK *const x, int plane,
                            TokenExtra **t, BLOCK_SIZE bsize, TX_SIZE tx_size,
                            COLOR_MAP_TYPE type, int allow_update_cdf,
                            FRAME_COUNTS *counts) {
  assert(plane == 0 || plane == 1);
  Av2ColorMapParam color_map_params;
  get_color_map_params(x, plane, bsize, tx_size, type, &color_map_params);
  int direction = 0;
  // Direction 1 is only allowed for blocks smaller than 64 in both dimensions,
  // so the costs are only needed to choose the direction in that case.
  if (color_map_params.plane_width < 64 && color_map_params.plane_height < 64) {
    const int cost_dir0 = cost_color_map_fast(&color_map_params, 0, INT_MAX);
    const int cost_dir1 = cost_color_map_fast(
        &color_map_params, 1, (cost_dir0 < INT_MAX) ? cost_dir0 + 1 : INT_MAX);
    direction = (cost_dir0 < cost_dir1) ? 0 : 1;
  }
  tokenize_color_map(&color_map_params, t, plane, allow_update_cdf, counts,
                     direction);
}

static void tokenize_vartx(ThreadData *td, TX_SIZE tx_size,
                           BLOCK_SIZE plane_bsize, int blk_row, int blk_col,
                           int block, int plane, void *arg) {
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *const mbmi = xd->mi[0];
  const struct macroblockd_plane *const pd = &xd->plane[plane];
  const int max_blocks_high = max_block_high(xd, plane_bsize, plane);
  const int max_blocks_wide = max_block_wide(xd, plane_bsize, plane);

  if (blk_row >= max_blocks_high || blk_col >= max_blocks_wide) return;
  const int index = av2_get_txb_size_index(plane_bsize, blk_row, blk_col);

  if (mbmi->tx_partition_type[index] == TX_PARTITION_NONE || plane) {
    plane_bsize = get_mb_plane_block_size(xd, mbmi, plane, pd->subsampling_x,
                                          pd->subsampling_y);
    av2_update_and_record_txb_context(plane, block, blk_row, blk_col,
                                      plane_bsize, tx_size, arg);
  } else {
    TXB_POS_INFO txb_pos;
    TX_SIZE sub_txs[MAX_TX_PARTITIONS] = { 0 };
    get_tx_partition_sizes(mbmi->tx_partition_type[index], tx_size, &txb_pos,
                           sub_txs, xd->error_info);
    plane_bsize =
        get_plane_block_size(mbmi->sb_type[xd->tree_type == CHROMA_PART],
                             pd->subsampling_x, pd->subsampling_y);
    for (int txb_idx = 0; txb_idx < txb_pos.n_partitions; ++txb_idx) {
      const TX_SIZE sub_tx = sub_txs[txb_idx];
      int bsw = tx_size_wide_unit[sub_tx];
      int bsh = tx_size_high_unit[sub_tx];
      const int sub_step = bsw * bsh;
      const int offsetr = blk_row + txb_pos.row_offset[txb_idx];
      const int offsetc = blk_col + txb_pos.col_offset[txb_idx];
      if (offsetr >= max_blocks_high || offsetc >= max_blocks_wide) continue;
      av2_update_and_record_txb_context(plane, block, offsetr, offsetc,
                                        plane_bsize, sub_tx, arg);
      block += sub_step;
    }
  }
}

void av2_tokenize_sb_vartx(const AV2_COMP *cpi, ThreadData *td,
                           RUN_TYPE dry_run, BLOCK_SIZE bsize, int *rate,
                           uint8_t allow_update_cdf, int plane_start,
                           int plane_end) {
  assert(bsize < BLOCK_SIZES_ALL);
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  const int mi_row = xd->mi_row;
  const int mi_col = xd->mi_col;
  if (mi_row >= cm->mi_params.mi_rows || mi_col >= cm->mi_params.mi_cols)
    return;

  const int num_planes = av2_num_planes(cm);
  MB_MODE_INFO *const mbmi = xd->mi[0];
  struct tokenize_b_args arg = { cpi, td, 0, allow_update_cdf, dry_run };
  if (mbmi->skip_txfm[xd->tree_type == CHROMA_PART]) {
    assert(bsize == mbmi->sb_type[av2_get_sdp_idx(xd->tree_type)]);
    av2_reset_entropy_context(xd, bsize, num_planes);
    return;
  }
  for (int plane = plane_start; plane < plane_end; ++plane) {
    if (plane && !xd->is_chroma_ref) break;
    const struct macroblockd_plane *const pd = &xd->plane[plane];
    const int ss_x = pd->subsampling_x;
    const int ss_y = pd->subsampling_y;
    const BLOCK_SIZE plane_bsize =
        get_mb_plane_block_size(xd, mbmi, plane, ss_x, ss_y);
    const BLOCK_SIZE bsize_base =
        plane ? mbmi->chroma_ref_info.bsize_base : bsize;
    assert(plane_bsize == get_plane_block_size(bsize_base, ss_x, ss_y));
    (void)bsize_base;
    assert(plane_bsize < BLOCK_SIZES_ALL);
    const int mi_width = mi_size_wide[plane_bsize];
    const int mi_height = mi_size_high[plane_bsize];
    const TX_SIZE max_tx_size = get_vartx_max_txsize(xd, plane_bsize, plane);
    const int bw = tx_size_wide_unit[max_tx_size];
    const int bh = tx_size_high_unit[max_tx_size];
    int block = 0;
    const int step = bw * bh;

    const int lossless = xd->lossless[mbmi->segment_id];
    const BLOCK_SIZE max_unit_bsize = get_plane_block_size(
        BLOCK_64X64, lossless ? ss_x : 0, lossless ? ss_y : 0);
    int mu_blocks_wide = mi_size_wide[max_unit_bsize];
    int mu_blocks_high = mi_size_high[max_unit_bsize];

    mu_blocks_wide = AVMMIN(mi_width, mu_blocks_wide);
    mu_blocks_high = AVMMIN(mi_height, mu_blocks_high);

    const int mu128_wide = mi_size_wide[BLOCK_128X128] >> ss_x;
    const int mu128_high = mi_size_high[BLOCK_128X128] >> ss_y;
    // Loop through each 128x128 block within the current coding block
    for (int row128 = 0; row128 < mi_height; row128 += mu128_high) {
      for (int col128 = 0; col128 < mi_width; col128 += mu128_wide) {
        // Loop through each 64x64 block within the current 128x128 block
        for (int idy = row128; idy < AVMMIN(row128 + mu128_high, mi_height);
             idy += mu_blocks_high) {
          for (int idx = col128; idx < AVMMIN(col128 + mu128_wide, mi_width);
               idx += mu_blocks_wide) {
            const int unit_height = AVMMIN(mu_blocks_high + idy, mi_height);
            const int unit_width = AVMMIN(mu_blocks_wide + idx, mi_width);
            for (int blk_row = idy; blk_row < unit_height; blk_row += bh) {
              for (int blk_col = idx; blk_col < unit_width; blk_col += bw) {
                tokenize_vartx(td, max_tx_size, plane_bsize, blk_row, blk_col,
                               block, plane, &arg);
                block += step;
              }
            }
          }
        }
      }
    }
  }
  if (rate) *rate += arg.this_rate;
}
