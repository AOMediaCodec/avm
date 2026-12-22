/*
 * Copyright (c) 2026, Alliance for Open Media. All rights reserved
 *
 * This source code is subject to the terms of the BSD 3-Clause Clear License
 * and the Alliance for Open Media Patent License 1.0. If the BSD 3-Clause Clear
 * License was not distributed with this source code in the LICENSE file, you
 * can obtain it at aomedia.org/license/software-license/bsd-3-c-c/.  If the
 * Alliance for Open Media Patent License 1.0 was not distributed with this
 * source code in the PATENTS file, you can obtain it at
 * aomedia.org/license/patent-license/.
 */

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

extern "C" {
#include "config/avm_dsp_rtcd.h"

#include "av2/common/av2_common_int.h"
#include "av2/common/blockd.h"
#include "av2/common/enums.h"
#include "av2/common/mv.h"
#include "av2/encoder/block.h"
#include "av2/encoder/mcomp.h"
#include "av2/encoder/speed_features.h"
#include "avm_dsp/variance.h"
#include "avm_mem/avm_mem.h"
}

namespace {

constexpr int kBlockSize = 8;
constexpr int kRefStride = 256;
constexpr int kRefHeight = 256;
constexpr int kRefOriginRow = 128;
constexpr int kRefOriginCol = 128;
constexpr uint16_t kPixelLow = 40;
constexpr uint16_t kPixelHigh = 200;

void Sad8x8x4dFallbackWrapper(const uint16_t *src_ptr, int src_stride,
                              const uint16_t *const ref_ptr[], int ref_stride,
                              unsigned int *sad_array) {
  avm_highbd_sad8x8x4d(src_ptr, src_stride, ref_ptr, ref_stride, sad_array);
}

avm_variance_fn_ptr_t MakeBlock8x8FnPtr() {
  avm_variance_fn_ptr_t vfp = {};
  vfp.vf = avm_highbd_8_variance8x8;
  vfp.sdf = avm_highbd_sad8x8;
  vfp.sdx4df = avm_highbd_sad8x8x4d;
  vfp.sdsf = avm_highbd_sad_skip_8x8;
  vfp.sdsx4df = avm_highbd_sad_skip_8x8x4d;
  return vfp;
}

void PlaceBlock(uint16_t *ref_origin, int stride, int row, int col,
                const uint16_t *src, int src_stride) {
  for (int r = 0; r < kBlockSize; ++r) {
    std::copy_n(src + r * src_stride, kBlockSize,
                ref_origin + (row + r) * stride + col);
  }
}

class McompExhaustiveMeshTest : public ::testing::Test {
 protected:
  void SetUp() override {
    cm_ = static_cast<AV2_COMMON *>(
        avm_memalign(alignof(AV2_COMMON), sizeof(*cm_)));
    ASSERT_NE(cm_, nullptr);
    std::memset(cm_, 0, sizeof(*cm_));

    x_ = static_cast<MACROBLOCK *>(
        avm_memalign(alignof(MACROBLOCK), sizeof(*x_)));
    ASSERT_NE(x_, nullptr);
    std::memset(x_, 0, sizeof(*x_));

    mv_costs_ = static_cast<MvCosts *>(
        avm_memalign(alignof(MvCosts), sizeof(*mv_costs_)));
    ASSERT_NE(mv_costs_, nullptr);
    std::memset(mv_costs_, 0, sizeof(*mv_costs_));

    x_->e_mbd.bd = 8;
    // Non-constant horizontal stripe pattern: non-zero variance against the
    // zero background, and identical across rows so row-skip SAD matches full
    // SAD.
    src_buf_.resize(kBlockSize * kBlockSize);
    for (int r = 0; r < kBlockSize; ++r) {
      for (int c = 0; c < kBlockSize; ++c) {
        src_buf_[r * kBlockSize + c] = (c & 1) ? kPixelHigh : kPixelLow;
      }
    }
    ref_buf_.assign(kRefStride * kRefHeight, 0);
    src_2d_.buf = src_buf_.data();
    src_2d_.stride = kBlockSize;
    ref_2d_.buf = ref_buf_.data() + kRefOriginRow * kRefStride + kRefOriginCol;
    ref_2d_.stride = kRefStride;

    vfp_ = MakeBlock8x8FnPtr();
    av2_init_motion_compensation_bigdia(&search_sites_,
                                        /*enable_high_motion=*/0, kRefStride);
  }

  void TearDown() override {
    avm_free(mv_costs_);
    avm_free(x_);
    avm_free(cm_);
  }

  FULLPEL_MOTION_SEARCH_PARAMS MakeBaseParams(const MESH_PATTERN *mesh_patterns,
                                              const MV *ref_mv,
                                              bool use_skip_sad) {
    FULLPEL_MOTION_SEARCH_PARAMS params = {};
    params.bsize = BLOCK_8X8;
    params.vfp = &vfp_;
    params.xd = &x_->e_mbd;
    params.cm = cm_;
    params.ms_buffers.src = &src_2d_;
    params.ms_buffers.ref = &ref_2d_;
    params.search_method = FAST_DIAMOND;
    params.search_sites = &search_sites_;
    params.run_mesh_search = 1;
    params.mesh_patterns[0] = mesh_patterns;
    params.mesh_patterns[1] = mesh_patterns;
    params.mv_cost_params.ref_mv = ref_mv;
    params.mv_cost_params.full_ref_mv = get_fullmv_from_mv(ref_mv);
    params.mv_cost_params.mv_cost_type = MV_COST_NONE;
    params.mv_cost_params.mv_costs = mv_costs_;
    params.mv_cost_params.pb_mv_precision = MV_PRECISION_ONE_PEL;
    params.sdf = use_skip_sad ? vfp_.sdsf : vfp_.sdf;
    params.sdx4df = use_skip_sad ? vfp_.sdsx4df : vfp_.sdx4df;
    return params;
  }

  AV2_COMMON *cm_ = nullptr;
  MACROBLOCK *x_ = nullptr;
  MvCosts *mv_costs_ = nullptr;
  std::vector<uint16_t> src_buf_;
  std::vector<uint16_t> ref_buf_;
  struct buf_2d src_2d_ = {};
  struct buf_2d ref_2d_ = {};
  avm_variance_fn_ptr_t vfp_ = {};
  search_site_config search_sites_ = {};
};

// Verify exhaustive_mesh_search() evaluates the inclusive rightmost column
// col_hi / end_col for every (col_hi - col_lo + 1) % 4 remainder, on both the
// horizontal-SAD path (xd != NULL) and the 4-way/scalar fallback (xd == NULL),
// for regular and row-skip SAD.
TEST_F(McompExhaustiveMeshTest, ExhaustiveMeshSearchIncludesEndCol) {
  const MESH_PATTERN mesh_patterns[MAX_MESH_STEP] = {
    { 10, 1 }, { 0, 0 }, { 0, 0 }, { 0, 0 }
  };
  const MV ref_mv = kZeroMv;
  const FULLPEL_MV start_mv = { 0, 0 };
  constexpr int kTargetRow = 10;

  struct ColWindow {
    int col_min;
    int col_max;
  };
  // Covers widths 16 (%4==0), 17 (%4==1), 18 (%4==2), 19 (%4==3), symmetric
  // [-10, 10] (width 21, %4==1), and 1-column clamped [0, 0] (width 1, %4==1).
  const ColWindow kWindows[] = {
    { -10, 5 }, { -10, 6 }, { -10, 7 }, { -10, 8 }, { -10, 10 }, { 0, 0 },
  };

  for (bool use_xd : { true, false }) {
    for (bool use_skip_sad : { false, true }) {
      for (const ColWindow &win : kWindows) {
        SCOPED_TRACE(::testing::Message()
                     << "use_xd=" << use_xd << " use_skip_sad=" << use_skip_sad
                     << " col_min=" << win.col_min
                     << " col_max=" << win.col_max);
        std::fill(ref_buf_.begin(), ref_buf_.end(), 0);
        PlaceBlock(ref_2d_.buf, kRefStride, kTargetRow, win.col_max,
                   src_2d_.buf, src_2d_.stride);

        FULLPEL_MOTION_SEARCH_PARAMS params =
            MakeBaseParams(mesh_patterns, &ref_mv, use_skip_sad);
        if (!use_xd) params.xd = nullptr;
        params.mv_limits = { win.col_min, win.col_max, -10, 10 };

        FULLPEL_MV best_mv = {};
        const int var =
            av2_full_pixel_search(start_mv, &params, MAX_MVSEARCH_STEPS - 1,
                                  /*cost_list=*/nullptr, &best_mv,
                                  /*second_best_mv=*/nullptr);
        EXPECT_EQ(var, 0);
        EXPECT_EQ(best_mv.row, kTargetRow);
        EXPECT_EQ(best_mv.col, win.col_max);
      }
    }
  }
}

// Verify local-IntraBC exhaustive_mesh_search() evaluates both the 65-column
// interior partition boundary (part_end_col = part_start_col + 64, 65 % 4 == 1)
// and a non-multiple-of-4 trailing end_col on both the horizontal-SAD path and
// the fallback path.
TEST_F(McompExhaustiveMeshTest, ExhaustiveMeshSearchIntraBcIncludesPartEndCol) {
  const MESH_PATTERN mesh_patterns[MAX_MESH_STEP] = {
    { 80, 1 }, { 0, 0 }, { 0, 0 }, { 0, 0 }
  };
  const int mib_size_log2 = mi_size_wide_log2[BLOCK_64X64];
  cm_->seq_params.monochrome = 1;
  cm_->features.allow_local_intrabc = 1;

  MACROBLOCKD *const xd = &x_->e_mbd;
  xd->tile.mi_row_start = 0;
  xd->tile.mi_row_end = 64;
  xd->tile.mi_col_start = 0;
  xd->tile.mi_col_end = 64;
  xd->is_mi_coded_stride = 1 << mib_size_log2;

  // Current 8x8 block sits at (y=16, x=192), i.e., SB (row=0, col=3).
  // Any DV with row in [-16, 0] and col in [-96, -16] references SB col 1 or 2
  // in the same SB row and is valid under local IntraBC.
  const int mi_row = 4;
  const int mi_col = 48;
  const MV ref_mv = { 0, -16 * 8 };
  const FULLPEL_MV start_mv = { 0, -16 };
  constexpr int kTargetRow = -12;

  struct IntraBcCase {
    int col_min;
    int col_max;
    int target_col;
  };
  // Case 1: start_col=-80, end_col=0. Chunk 0 is [-80, -16] (part_size=65),
  // so target_col = start_mv.col + (-16) = -32 is an interior part_end_col.
  // Case 2: start_col=-79, end_col=0. Chunk 1 is [-14, 0] (width 15, %4==3),
  // so target_col = start_mv.col + 0 = -16 is the final end_col.
  const IntraBcCase kCases[] = {
    { -96, -16, -32 },
    { -95, -16, -16 },
  };

  for (bool force_fallback : { false, true }) {
    for (const IntraBcCase &tc : kCases) {
      SCOPED_TRACE(::testing::Message()
                   << "force_fallback=" << force_fallback
                   << " col_min=" << tc.col_min << " col_max=" << tc.col_max
                   << " target_col=" << tc.target_col);
      std::fill(ref_buf_.begin(), ref_buf_.end(), 0);
      PlaceBlock(ref_2d_.buf, kRefStride, kTargetRow, tc.target_col,
                 src_2d_.buf, src_2d_.stride);

      FULLPEL_MOTION_SEARCH_PARAMS params =
          MakeBaseParams(mesh_patterns, &ref_mv, /*use_skip_sad=*/false);
      params.is_intra_mode = 1;
      params.mib_size_log2 = mib_size_log2;
      params.mi_row = mi_row;
      params.mi_col = mi_col;
      params.mv_limits = { tc.col_min, tc.col_max, -16, 0 };
      if (force_fallback) {
        // Differs from vfp_->sdx4df to exercise the scalar/4-way fallback
        // loop even when AVX2 horizontal SAD is available.
        params.sdx4df = Sad8x8x4dFallbackWrapper;
      }

      FULLPEL_MV best_mv = {};
      const int var =
          av2_full_pixel_search(start_mv, &params, MAX_MVSEARCH_STEPS - 1,
                                /*cost_list=*/nullptr, &best_mv,
                                /*second_best_mv=*/nullptr);
      EXPECT_EQ(var, 0);
      EXPECT_EQ(best_mv.row, kTargetRow);
      EXPECT_EQ(best_mv.col, tc.target_col);
    }
  }
}

}  // namespace
