#include <cassert>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

#include "av2/common/cost.h"
#include "av2/common/entropymode.h"
#include "av2/encoder/tokenize.h"
#include "avm_dsp/prob.h"
#include "avm_mem/avm_mem.h"
#include "config/avm_config.h"

#define NUM_PALETTE_NEIGHBORS 3
#define MAX_COLOR_CONTEXT_HASH 8
#define LEGACY_PALETTE_COLOR_INDEX_CONTEXTS 6
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

static void swap_color_order(uint8_t *color_order, uint8_t *color_order_status,
                             int switch_idx, int max_idx,
                             int *color_order_cnt) {
  color_order[switch_idx] = max_idx;
  color_order_status[max_idx] = 1;
  (*color_order_cnt)++;
}

// Negative values are invalid
static const int palette_color_index_context_lookup[MAX_COLOR_CONTEXT_HASH +
                                                    1] = { -1, -1, 0, -1, -1,
                                                           4,  3,  2, 1 };

int derive_color_index_ctx(uint8_t *color_order, int *color_idx,
                           const uint8_t *color_map, int stride, int r, int c) {
  int color_index_ctx = 0;
  uint8_t color_status[PALETTE_MAX_SIZE] = { 0 };
  int color_cnt = 0;
  for (int j = 0; j < PALETTE_MAX_SIZE; ++j) {
    color_order[j] = j;
  }

  if (r > 0 && c > 0) {
    int color_neighbors[3] = { 0 };
    color_neighbors[0] = color_map[0];
    color_neighbors[1] = color_map[1];
    color_neighbors[2] = color_map[2];
    // color_neighbors[0] = color_map[r * stride + c - 1];
    // color_neighbors[1] = color_map[(r - 1) * stride + c - 1];
    // color_neighbors[2] = color_map[(r - 1) * stride + c];

    if (color_neighbors[0] == color_neighbors[1] &&
        color_neighbors[0] == color_neighbors[2]) {
      color_index_ctx = 4;
      swap_color_order(color_order, color_status, 0, color_neighbors[0],
                       &color_cnt);
    } else if (color_neighbors[0] == color_neighbors[2]) {
      color_index_ctx = 3;
      swap_color_order(color_order, color_status, 0, color_neighbors[0],
                       &color_cnt);
      swap_color_order(color_order, color_status, 1, color_neighbors[1],
                       &color_cnt);
    } else if (color_neighbors[0] == color_neighbors[1]) {
      color_index_ctx = 2;
      swap_color_order(color_order, color_status, 0, color_neighbors[0],
                       &color_cnt);
      swap_color_order(color_order, color_status, 1, color_neighbors[2],
                       &color_cnt);
    } else if (color_neighbors[1] == color_neighbors[2]) {
      color_index_ctx = 2;
      swap_color_order(color_order, color_status, 0, color_neighbors[2],
                       &color_cnt);
      swap_color_order(color_order, color_status, 1, color_neighbors[0],
                       &color_cnt);
    } else {
      color_index_ctx = 1;
      int min_color = AVMMIN(color_neighbors[0], color_neighbors[2]);
      int max_color = AVMMAX(color_neighbors[0], color_neighbors[2]);
      swap_color_order(color_order, color_status, 0, min_color, &color_cnt);
      swap_color_order(color_order, color_status, 1, max_color, &color_cnt);
      swap_color_order(color_order, color_status, 2, color_neighbors[1],
                       &color_cnt);
    }
  } else if (c == 0 && r > 0) {
    color_index_ctx = 0;
    const int color_neighbor = color_map[2];
    swap_color_order(color_order, color_status, 0, color_neighbor, &color_cnt);
  } else if (c > 0 && r == 0) {
    color_index_ctx = 0;
    const int color_neighbor = color_map[0];
    swap_color_order(color_order, color_status, 0, color_neighbor, &color_cnt);
  }

  int write_idx = color_cnt;
  for (int read_idx = 0; read_idx < PALETTE_MAX_SIZE; read_idx++) {
    if (color_status[read_idx] == 0) {
      color_order[write_idx] = read_idx;
      write_idx++;
    }
  }

  if (color_idx != NULL) {
    // If any of the neighbor color has higher index than current color index,
    // then we move up by 1 unless the current color is the same as one of the
    // neighbor
    const int current_color = *color_idx = color_map[r * stride + c];
    for (int idx = 0; idx < PALETTE_MAX_SIZE; idx++) {
      if (color_order[idx] == current_color) {
        *color_idx = idx;
        break;
      }
    }
  }
  return color_index_ctx;
}

int new_av2_get_palette_color_index_context(
    const uint8_t *color_map, int stride, int r, int c, int palette_size,
    uint8_t *color_order, int *color_idx, int row_flag, int prev_row_flag) {
  assert(palette_size <= PALETTE_MAX_SIZE);
  assert(r > 0 || c > 0);
  (void)palette_size;

  int color_index_ctx =
      derive_color_index_ctx(color_order, color_idx, color_map, stride, r, c);
  // Special context value for the first (and only) index of an identity row
  // and when the previous row is also an identity row.
  if (c == 0 && row_flag && prev_row_flag)
    color_index_ctx = LEGACY_PALETTE_COLOR_INDEX_CONTEXTS - 1;
  return color_index_ctx;
}

int old_av2_get_palette_color_index_context(
    const uint8_t *color_map, int stride, int r, int c, int palette_size,
    uint8_t *color_order, int *color_idx, int row_flag, int prev_row_flag) {
  assert(palette_size <= PALETTE_MAX_SIZE);
  assert(r > 0 || c > 0);

  // Get color indices of neighbors.
  int color_neighbors[NUM_PALETTE_NEIGHBORS];
  color_neighbors[0] = (c - 1 >= 0) ? color_map[0] : -1;
  color_neighbors[1] = (c - 1 >= 0 && r - 1 >= 0) ? color_map[1] : -1;
  color_neighbors[2] = (r - 1 >= 0) ? color_map[2] : -1;
  // color_neighbors[0] = (c - 1 >= 0) ? color_map[r * stride + c - 1] : -1;
  // color_neighbors[1] =
  //     (c - 1 >= 0 && r - 1 >= 0) ? color_map[(r - 1) * stride + c - 1] : -1;
  // color_neighbors[2] = (r - 1 >= 0) ? color_map[(r - 1) * stride + c] : -1;

  // The +10 below should not be needed. But we get a warning "array subscript
  // is above array bounds [-Werror=array-bounds]" without it, possibly due to
  // this (or similar) bug: https://gcc.gnu.org/bugzilla/show_bug.cgi?id=59124
  int scores[PALETTE_MAX_SIZE + 10] = { 0 };
  int i;
  static const int weights[NUM_PALETTE_NEIGHBORS] = { 2, 1, 2 };
  for (i = 0; i < NUM_PALETTE_NEIGHBORS; ++i) {
    if (color_neighbors[i] >= 0) {
      scores[color_neighbors[i]] += weights[i];
    }
  }

  int inverse_color_order[PALETTE_MAX_SIZE];
  for (i = 0; i < PALETTE_MAX_SIZE; ++i) {
    color_order[i] = i;
    inverse_color_order[i] = i;
  }

  // Get the top NUM_PALETTE_NEIGHBORS scores (sorted from large to small).
  for (i = 0; i < NUM_PALETTE_NEIGHBORS; ++i) {
    int max = scores[i];
    int max_idx = i;
    for (int j = i + 1; j < palette_size; ++j) {
      if (scores[j] > max) {
        max = scores[j];
        max_idx = j;
      }
    }
    if (max_idx != i) {
      // Move the score at index 'max_idx' to index 'i', and shift the scores
      // from 'i' to 'max_idx - 1' by 1.
      const int max_score = scores[max_idx];
      const uint8_t max_color_order = color_order[max_idx];
      for (int k = max_idx; k > i; --k) {
        scores[k] = scores[k - 1];
        color_order[k] = color_order[k - 1];
        inverse_color_order[color_order[k]] = k;
      }
      scores[i] = max_score;
      color_order[i] = max_color_order;
      inverse_color_order[color_order[i]] = i;
    }
  }

  if (color_idx != NULL)
    *color_idx = inverse_color_order[color_map[r * stride + c]];

  // Special context value for the first (and only) index of an identity row and
  // when the previous row is also an identity row.
  if (c == 0 && row_flag && prev_row_flag)
    return LEGACY_PALETTE_COLOR_INDEX_CONTEXTS - 1;

  // Get hash value of context.
  int color_index_ctx_hash = 0;
  static const int hash_multipliers[NUM_PALETTE_NEIGHBORS] = { 1, 2, 2 };
  for (i = 0; i < NUM_PALETTE_NEIGHBORS; ++i) {
    color_index_ctx_hash += scores[i] * hash_multipliers[i];
  }
  assert(color_index_ctx_hash > 0);
  assert(color_index_ctx_hash <= MAX_COLOR_CONTEXT_HASH);

  // Lookup context from hash.
  const int color_index_ctx =
      palette_color_index_context_lookup[color_index_ctx_hash];
  assert(color_index_ctx >= 0);
  assert(color_index_ctx < LEGACY_PALETTE_COLOR_INDEX_CONTEXTS);
  return color_index_ctx;
}

TEST(PaletteContextTest, TestTopAndLeftNeighbor) {
  uint8_t color_map[3];
  uint8_t color_order[8];
  const int stride = 1;
  const int r = 1;
  const int c = 1;
  const int palette_size = 8;
  const int row_flag = 0;
  const int prev_row_flag = 0;
  for (int i = 0; i < PALETTE_MAX_SIZE; i++)
    for (int j = 0; j < PALETTE_MAX_SIZE; j++)
      for (int k = 0; k < PALETTE_MAX_SIZE; k++) {
        color_map[0] = i;
        color_map[1] = j;
        color_map[2] = k;
        const int old_ctx = old_av2_get_palette_color_index_context(
            color_map, stride, r, c, palette_size, color_order, NULL, row_flag,
            prev_row_flag);
        const int new_ctx = new_av2_get_palette_color_index_context(
            color_map, stride, r, c, palette_size, color_order, NULL, row_flag,
            prev_row_flag);
        GTEST_ASSERT_EQ(old_ctx, new_ctx);
      }
}

TEST(PaletteContextTest, TestLeftNeighbor) {
  uint8_t color_map[3];
  uint8_t color_order[8];
  const int stride = 1;
  const int r = 0;
  const int c = 1;
  const int palette_size = 8;
  const int row_flag = 0;
  const int prev_row_flag = 0;
  for (int i = 0; i < PALETTE_MAX_SIZE; i++)
    for (int j = 0; j < PALETTE_MAX_SIZE; j++)
      for (int k = 0; k < PALETTE_MAX_SIZE; k++) {
        color_map[0] = i;
        color_map[1] = j;
        color_map[2] = k;
        const int old_ctx = old_av2_get_palette_color_index_context(
            color_map, stride, r, c, palette_size, color_order, NULL, row_flag,
            prev_row_flag);
        const int new_ctx = new_av2_get_palette_color_index_context(
            color_map, stride, r, c, palette_size, color_order, NULL, row_flag,
            prev_row_flag);
        GTEST_ASSERT_EQ(old_ctx, new_ctx);
      }
}

TEST(PaletteContextTest, TestTopNeighbor) {
  uint8_t color_map[3];
  uint8_t color_order[8];
  const int stride = 1;
  const int r = 1;
  const int c = 0;
  const int palette_size = 8;
  const int row_flag = 0;
  const int prev_row_flag = 0;
  for (int i = 0; i < PALETTE_MAX_SIZE; i++)
    for (int j = 0; j < PALETTE_MAX_SIZE; j++)
      for (int k = 0; k < PALETTE_MAX_SIZE; k++) {
        color_map[0] = i;
        color_map[1] = j;
        color_map[2] = k;
        const int old_ctx = old_av2_get_palette_color_index_context(
            color_map, stride, r, c, palette_size, color_order, NULL, row_flag,
            prev_row_flag);
        const int new_ctx = new_av2_get_palette_color_index_context(
            color_map, stride, r, c, palette_size, color_order, NULL, row_flag,
            prev_row_flag);
        GTEST_ASSERT_EQ(old_ctx, new_ctx);
      }
}

TEST(PaletteContextTest, EncHelperMatchesReferenceExhaustive) {
  uint8_t color_order[PALETTE_MAX_SIZE];

  // Exhaustively verify all 8^4 interior (left, top-left, top, cur) states.
  for (int n0 = 0; n0 < PALETTE_MAX_SIZE; ++n0) {
    for (int n1 = 0; n1 < PALETTE_MAX_SIZE; ++n1) {
      for (int n2 = 0; n2 < PALETTE_MAX_SIZE; ++n2) {
        for (int cur = 0; cur < PALETTE_MAX_SIZE; ++cur) {
          const uint8_t color_map[4] = { static_cast<uint8_t>(n1),
                                         static_cast<uint8_t>(n2),
                                         static_cast<uint8_t>(n0),
                                         static_cast<uint8_t>(cur) };
          int ref_idx = -1;
          int enc_idx = -1;
          int interior_idx = -1;
          const int ref_ctx = av2_get_palette_color_index_context(
              color_map, 2, 1, 1, color_order, &ref_idx);
          const int enc_ctx =
              av2_get_palette_color_ctx_enc(color_map, 2, 1, 1, &enc_idx);
          const int interior_ctx = av2_get_palette_color_ctx_interior(
              n0, n1, n2, cur, &interior_idx);
          ASSERT_EQ(enc_ctx, ref_ctx);
          ASSERT_EQ(enc_idx, ref_idx);
          ASSERT_EQ(interior_ctx, ref_ctx);
          ASSERT_EQ(interior_idx, ref_idx);
        }
      }
    }
  }

  // Exhaustively verify all 8^2 border states for top row (r=0, c=1) and
  // left column (r=1, c=0).
  for (int nb = 0; nb < PALETTE_MAX_SIZE; ++nb) {
    for (int cur = 0; cur < PALETTE_MAX_SIZE; ++cur) {
      const uint8_t map_top[2] = { static_cast<uint8_t>(nb),
                                   static_cast<uint8_t>(cur) };
      int ref_idx = -1;
      int enc_idx = -1;
      const int ref_ctx_top = av2_get_palette_color_index_context(
          map_top, 2, 0, 1, color_order, &ref_idx);
      const int enc_ctx_top =
          av2_get_palette_color_ctx_enc(map_top, 2, 0, 1, &enc_idx);
      ASSERT_EQ(enc_ctx_top, ref_ctx_top);
      ASSERT_EQ(enc_idx, ref_idx);
      ASSERT_EQ(av2_get_palette_color_idx_border(nb, cur), ref_idx);

      const uint8_t map_left[4] = { static_cast<uint8_t>(nb), 0,
                                    static_cast<uint8_t>(cur), 0 };
      ref_idx = -1;
      enc_idx = -1;
      const int ref_ctx_left = av2_get_palette_color_index_context(
          map_left, 2, 1, 0, color_order, &ref_idx);
      const int enc_ctx_left =
          av2_get_palette_color_ctx_enc(map_left, 2, 1, 0, &enc_idx);
      ASSERT_EQ(enc_ctx_left, ref_ctx_left);
      ASSERT_EQ(enc_idx, ref_idx);
    }
  }

  // Verify non-trivial stride and (r, c) > 1 indexing.
  uint8_t grid[64];
  for (int i = 0; i < 64; ++i) grid[i] = static_cast<uint8_t>((i * 5 + 3) % 8);
  const int coords[][2] = { { 0, 5 }, { 3, 0 }, { 3, 5 }, { 7, 7 } };
  for (const auto &rc : coords) {
    int ref_idx = -1;
    int enc_idx = -1;
    const int ref_ctx = av2_get_palette_color_index_context(
        grid, 8, rc[0], rc[1], color_order, &ref_idx);
    const int enc_ctx =
        av2_get_palette_color_ctx_enc(grid, 8, rc[0], rc[1], &enc_idx);
    ASSERT_EQ(enc_ctx, ref_ctx);
    ASSERT_EQ(enc_idx, ref_idx);
  }
}

namespace {

int ReferencePaletteDirectionCost(const uint8_t *color_map, int plane_width,
                                  int plane_height, int rows, int cols,
                                  int n_colors, const int row_cost[4][3],
                                  const int color_cost[5][PALETTE_COLORS],
                                  int direction,
                                  std::vector<int> *line_flags = nullptr,
                                  std::vector<int> *line_ctxs = nullptr) {
  int rate = (plane_width < 64 && plane_height < 64) ? av2_cost_literal(1) : 0;
  int prev_flag = 0;
  const int axis1_limit = direction ? rows : cols;
  const int axis2_limit = direction ? cols : rows;
  if (line_flags) line_flags->assign(axis2_limit, -1);
  if (line_ctxs) line_ctxs->assign(axis2_limit, -1);
  uint8_t color_order[PALETTE_MAX_SIZE];

  for (int ax2 = 0; ax2 < axis2_limit; ++ax2) {
    int line_copy = (ax2 > 0);
    if (line_copy) {
      for (int ax1 = 0; ax1 < axis1_limit; ++ax1) {
        const int y = direction ? ax1 : ax2;
        const int x = direction ? ax2 : ax1;
        const int prev_pos =
            direction ? (y * plane_width + x - 1) : ((y - 1) * plane_width + x);
        if (color_map[prev_pos] != color_map[y * plane_width + x]) {
          line_copy = 0;
          break;
        }
      }
    }
    int flag = line_copy ? 2 : 1;
    if (!line_copy) {
      for (int ax1 = 1; ax1 < axis1_limit; ++ax1) {
        const int y = direction ? ax1 : ax2;
        const int x = direction ? ax2 : ax1;
        const int prev_pos =
            direction ? ((y - 1) * plane_width + x) : (y * plane_width + x - 1);
        if (color_map[prev_pos] != color_map[y * plane_width + x]) {
          flag = 0;
          break;
        }
      }
    }
    const int ctx = (ax2 == 0) ? 3 : prev_flag;
    if (line_flags) (*line_flags)[ax2] = flag;
    if (line_ctxs) (*line_ctxs)[ax2] = ctx;
    rate += row_cost[ctx][flag];
    for (int ax1 = 0; ax1 < axis1_limit; ++ax1) {
      if (ax1 == 0 && ax2 == 0) continue;
      if (line_copy || (flag == 1 && ax1 > 0)) continue;
      const int y = direction ? ax1 : ax2;
      const int x = direction ? ax2 : ax1;
      int color_idx = -1;
      const int color_ctx = av2_get_palette_color_index_context(
          color_map, plane_width, y, x, color_order, &color_idx);
      EXPECT_GE(color_idx, 0);
      EXPECT_LT(color_idx, n_colors);
      rate += color_cost[color_ctx][color_idx];
    }
    prev_flag = flag;
  }
  return rate;
}

void InitUniformCdf(avm_cdf_prob *cdf, int nsymbs) {
  for (int i = 0; i < nsymbs - 1; ++i) {
    cdf[i] =
        static_cast<avm_cdf_prob>(AVM_ICDF((CDF_PROB_TOP * (i + 1)) / nsymbs));
  }
  cdf[nsymbs - 1] = 0;
  cdf[nsymbs] = 0;
  cdf[nsymbs + 1] = 2;
  cdf[nsymbs + 2] = 3;
  cdf[nsymbs + 3] = 4;
}

}  // namespace

TEST(PaletteContextTest, CostAndTokenizeColorMapMatchesReference) {
  auto *x = static_cast<MACROBLOCK *>(avm_memalign(32, sizeof(MACROBLOCK)));
  ASSERT_NE(x, nullptr);
  memset(x, 0, sizeof(MACROBLOCK));
  std::unique_ptr<MACROBLOCK, decltype(&avm_free)> x_guard(x, avm_free);

  MB_MODE_INFO mbmi;
  memset(&mbmi, 0, sizeof(mbmi));
  MB_MODE_INFO *mi_ptr = &mbmi;
  auto *fc = static_cast<FRAME_CONTEXT *>(avm_calloc(1, sizeof(FRAME_CONTEXT)));
  ASSERT_NE(fc, nullptr);
  std::unique_ptr<FRAME_CONTEXT, decltype(&avm_free)> fc_guard(fc, avm_free);

  MACROBLOCKD *const xd = &x->e_mbd;
  xd->mi = &mi_ptr;
  xd->tile_ctx = fc;

  // Populate realistic, distinct, strictly positive costs across
  // contexts/colors.
  for (int c = 0; c < PALETTE_ROW_FLAG_CONTEXTS; ++c) {
    for (int f = 0; f < 3; ++f) {
      x->mode_costs.palette_y_row_flag_cost[c][f] = 40 + c * 17 + f * 31;
    }
  }
  for (int s = 0; s < PALETTE_SIZES; ++s) {
    for (int c = 0; c < PALETTE_COLOR_INDEX_CONTEXTS; ++c) {
      for (int i = 0; i < PALETTE_COLORS; ++i) {
        x->mode_costs.palette_y_color_cost[s][c][i] =
            16 + s * 7 + c * 19 + i * 23;
      }
    }
  }

  struct Case {
    BLOCK_SIZE bsize;
    int rows;
    int cols;
    int n_colors;
    // 0=random, 1=horiz-friendly, 2=vert-friendly, 3=symmetric tie,
    // 4=constant first row (dir0), 5=constant first col (dir1)
    int pattern;
    int allow_update_cdf;
  };
  const Case cases[] = {
    { BLOCK_8X8, 8, 8, 2, 0, 0 },
    { BLOCK_8X8, 8, 8, 8, 1, 0 },
    { BLOCK_8X8, 8, 8, 5, 2, 0 },
    { BLOCK_8X8, 8, 8, 4, 3, 0 },      // exact dir0 == dir1 tie -> dir1 chosen
    { BLOCK_8X8, 8, 8, 4, 4, 1 },      // const row 0 (cols > 1) + CDF updates
    { BLOCK_8X8, 8, 8, 4, 5, 1 },      // const col 0 (rows > 1) + CDF updates
    { BLOCK_8X16, 16, 8, 6, 0, 0 },    // non-square
    { BLOCK_16X8, 8, 16, 7, 1, 0 },    // non-square
    { BLOCK_8X8, 1, 1, 3, 0, 1 },      // 1x1 clipped + CDF updates
    { BLOCK_8X8, 1, 8, 4, 0, 0 },      // single row clipped
    { BLOCK_8X8, 8, 1, 4, 0, 0 },      // single col clipped
    { BLOCK_16X16, 5, 7, 6, 0, 1 },    // arbitrary clipped + CDF updates
    { BLOCK_64X64, 64, 64, 8, 2, 0 },  // >= 64 forces dir0 only
    { BLOCK_64X32, 13, 19, 5, 2, 0 },  // plane_width >= 64 even clipped < 64
    { BLOCK_32X64, 17, 11, 5, 2, 0 },  // plane_height >= 64 even clipped < 64
  };

  std::minstd_rand rng(0x12345678u);

  for (const Case &tc : cases) {
    const int pw = block_size_wide[tc.bsize];
    const int ph = block_size_high[tc.bsize];
    mbmi.palette_mode_info.palette_size[0] = tc.n_colors;
    xd->mb_to_bottom_edge = (tc.rows - ph) * 8;
    xd->mb_to_right_edge = (tc.cols - pw) * 8;

    // Exact-sized allocation with 0xFF garbage outside [rows, cols) to catch
    // any out-of-bounds or past-the-end accesses under ASan/UBSan.
    std::vector<uint8_t> cmap(pw * ph, 0xFF);
    for (int r = 0; r < tc.rows; ++r) {
      for (int c = 0; c < tc.cols; ++c) {
        uint8_t v = 0;
        if (tc.pattern == 0) {
          v = static_cast<uint8_t>(rng() % tc.n_colors);
        } else if (tc.pattern == 1) {
          // Mix of copy rows, constant rows, and varied rows.
          if (r % 3 == 2)
            v = cmap[(r - 1) * pw + c];
          else if (r % 3 == 1)
            v = static_cast<uint8_t>(r % tc.n_colors);
          else
            v = static_cast<uint8_t>((r + c) % tc.n_colors);
        } else if (tc.pattern == 2) {
          // Mix of copy cols, constant cols, and varied cols.
          if (c % 3 == 2)
            v = cmap[r * pw + (c - 1)];
          else if (c % 3 == 1)
            v = static_cast<uint8_t>(c % tc.n_colors);
          else
            v = static_cast<uint8_t>((r + c) % tc.n_colors);
        } else if (tc.pattern == 3) {
          // Transpose-symmetric block -> guarantees cost_dir0 == cost_dir1.
          v = static_cast<uint8_t>((r + c) % tc.n_colors);
        } else if (tc.pattern == 4) {
          // First row constant (y == 0, cols > 1), followed by copy, constant,
          // copy, and varied rows -> guarantees dir0 with flag[0] == 1.
          if (r <= 1)
            v = 0;
          else if (r <= 3)
            v = 1;
          else
            v = static_cast<uint8_t>((r + c) % tc.n_colors);
        } else {
          // Transpose of pattern 4: first col constant (x == 0, rows > 1) ->
          // guarantees dir1 with flag[0] == 1.
          if (c <= 1)
            v = 0;
          else if (c <= 3)
            v = 1;
          else
            v = static_cast<uint8_t>((r + c) % tc.n_colors);
        }
        cmap[r * pw + c] = v;
      }
    }
    xd->plane[0].color_index_map = cmap.data();

    const int sidx = tc.n_colors - PALETTE_MIN_SIZE;
    std::vector<int> dir0_flags, dir0_ctxs, dir1_flags, dir1_ctxs;
    const int ref_dir0 = ReferencePaletteDirectionCost(
        cmap.data(), pw, ph, tc.rows, tc.cols, tc.n_colors,
        x->mode_costs.palette_y_row_flag_cost,
        x->mode_costs.palette_y_color_cost[sidx], 0, &dir0_flags, &dir0_ctxs);
    const bool allow_dir1 = (pw < 64 && ph < 64);
    const int ref_dir1 =
        allow_dir1 ? ReferencePaletteDirectionCost(
                         cmap.data(), pw, ph, tc.rows, tc.cols, tc.n_colors,
                         x->mode_costs.palette_y_row_flag_cost,
                         x->mode_costs.palette_y_color_cost[sidx], 1,
                         &dir1_flags, &dir1_ctxs)
                   : ref_dir0;
    const int expected_cost =
        allow_dir1 ? AVMMIN(ref_dir0, ref_dir1) : ref_dir0;
    const int expected_dir = (allow_dir1 && !(ref_dir0 < ref_dir1)) ? 1 : 0;
    const std::vector<int> &ref_flags = expected_dir ? dir1_flags : dir0_flags;
    const std::vector<int> &ref_ctxs = expected_dir ? dir1_ctxs : dir0_ctxs;
    if (tc.pattern == 3) {
      ASSERT_EQ(ref_dir0, ref_dir1);
      ASSERT_EQ(expected_dir, 1);
    } else if (tc.pattern == 4) {
      ASSERT_EQ(expected_dir, 0);
      ASSERT_EQ(ref_flags[0], 1);
    } else if (tc.pattern == 5) {
      ASSERT_EQ(expected_dir, 1);
      ASSERT_EQ(ref_flags[0], 1);
    }

    EXPECT_EQ(av2_cost_color_map(x, 0, tc.bsize, TX_4X4, PALETTE_MAP),
              expected_cost);

    // Initialize valid CDFs and snapshot them to verify CDF update parity.
    for (int c = 0; c < PALETTE_ROW_FLAG_CONTEXTS; ++c) {
      InitUniformCdf(fc->identity_row_cdf_y[c], 3);
    }
    for (int s = 0; s < PALETTE_SIZES; ++s) {
      for (int c = 0; c < PALETTE_COLOR_INDEX_CONTEXTS; ++c) {
        InitUniformCdf(fc->palette_y_color_index_cdf[s][c],
                       s + PALETTE_MIN_SIZE);
      }
    }
    avm_cdf_prob ref_row_cdf[PALETTE_ROW_FLAG_CONTEXTS][CDF_SIZE(3)];
    avm_cdf_prob ref_color_cdf[PALETTE_SIZES][PALETTE_COLOR_INDEX_CONTEXTS]
                              [CDF_SIZE(PALETTE_COLORS)];
    memcpy(ref_row_cdf, fc->identity_row_cdf_y, sizeof(ref_row_cdf));
    memcpy(ref_color_cdf, fc->palette_y_color_index_cdf, sizeof(ref_color_cdf));

    std::vector<TokenExtra> toks(tc.rows * tc.cols);
    TokenExtra *tok_ptr = toks.data();
    av2_tokenize_color_map(x, 0, &tok_ptr, tc.bsize, TX_4X4, PALETTE_MAP,
                           tc.allow_update_cdf, nullptr);
    ASSERT_EQ(tok_ptr - toks.data(), tc.rows * tc.cols);
    EXPECT_EQ(toks[0].token, cmap[0]);
    EXPECT_EQ(toks[0].direction, expected_dir);
    EXPECT_EQ(toks[0].color_map_palette_size_idx, -1);
    EXPECT_EQ(toks[0].color_map_ctx_idx, -1);

    uint8_t color_order[PALETTE_MAX_SIZE];
    const int axis1_limit = expected_dir ? tc.rows : tc.cols;
    const int axis2_limit = expected_dir ? tc.cols : tc.rows;
    int idx = 0;
    for (int ax2 = 0; ax2 < axis2_limit; ++ax2) {
      const int line_flag = ref_flags[ax2];
      const int line_ctx = ref_ctxs[ax2];
      if (tc.allow_update_cdf) {
        update_cdf(ref_row_cdf[line_ctx], static_cast<int8_t>(line_flag), 3);
      }
      for (int ax1 = 0; ax1 < axis1_limit; ++ax1, ++idx) {
        EXPECT_EQ(toks[idx].direction, expected_dir);
        EXPECT_EQ(toks[idx].identity_row_flag, line_flag);
        EXPECT_EQ(toks[idx].identity_row_ctx, line_ctx);
        if (ax1 == 0 && ax2 == 0) continue;
        const int y = expected_dir ? ax1 : ax2;
        const int px = expected_dir ? ax2 : ax1;
        int ref_cidx = -1;
        const int ref_cctx = av2_get_palette_color_index_context(
            cmap.data(), pw, y, px, color_order, &ref_cidx);
        EXPECT_EQ(toks[idx].token, ref_cidx);
        EXPECT_EQ(toks[idx].color_map_ctx_idx, ref_cctx);
        EXPECT_EQ(toks[idx].color_map_palette_size_idx, sidx);
        if (tc.allow_update_cdf && line_flag != 2 &&
            (line_flag == 0 || ax1 == 0)) {
          update_cdf(ref_color_cdf[sidx][ref_cctx],
                     static_cast<int8_t>(ref_cidx), tc.n_colors);
        }
      }
    }

    EXPECT_EQ(memcmp(fc->identity_row_cdf_y, ref_row_cdf, sizeof(ref_row_cdf)),
              0);
    EXPECT_EQ(memcmp(fc->palette_y_color_index_cdf, ref_color_cdf,
                     sizeof(ref_color_cdf)),
              0);
  }
}
