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

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "config/avm_config.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "avm_mem/avm_mem.h"
#include "av2/common/av2_common_int.h"
#include "av2/common/blockd.h"
#include "av2/common/enums.h"
#include "av2/common/mv.h"
#include "av2/common/mvref_common.h"
#include "av2/common/tile_common.h"
#if CONFIG_AV2_ENCODER
#include "av2/encoder/mcomp.h"
#endif  // CONFIG_AV2_ENCODER

namespace {
TEST(IntrabcTest, DvValidation) {
  struct DvTestCase {
    MV dv;
    int mi_row_offset;
    int mi_col_offset;
    BLOCK_SIZE bsize;
    bool valid;
  };
  const int kSubPelScale = 8;
  const int kTileMaxMibWidth = 8;
  const DvTestCase kDvCases[] = {
    { { 0, 0 }, 0, 0, BLOCK_128X128, false },
    { { 0, 0 }, 0, 0, BLOCK_64X64, false },
    { { 0, 0 }, 0, 0, BLOCK_32X32, false },
    { { 0, 0 }, 0, 0, BLOCK_16X16, false },
    { { 0, 0 }, 0, 0, BLOCK_8X8, false },
    { { 0, 0 }, 0, 0, BLOCK_4X4, false },
    { { -MAX_SB_SIZE * kSubPelScale, -MAX_SB_SIZE * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_16X16,
      true },
    { { 0, -MAX_SB_SIZE * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_16X16,
      false },
    { { -MAX_SB_SIZE * kSubPelScale, 0 },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_16X16,
      true },
    { { MAX_SB_SIZE * kSubPelScale, 0 },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_16X16,
      false },
    { { 0, MAX_SB_SIZE * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_16X16,
      false },
    { { -32 * kSubPelScale, -32 * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_32X32,
      true },
    { { -32 * kSubPelScale, -32 * kSubPelScale },
      32 / MI_SIZE,
      32 / MI_SIZE,
      BLOCK_32X32,
      false },
    { { -32 * kSubPelScale - kSubPelScale / 2, -32 * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_32X32,
      true },
    { { -33 * kSubPelScale, -32 * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_32X32,
      true },
    { { -32 * kSubPelScale, -32 * kSubPelScale - kSubPelScale / 2 },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_32X32,
      true },
    { { -32 * kSubPelScale, -33 * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_32X32,
      true },
    { { -MAX_SB_SIZE * kSubPelScale, -MAX_SB_SIZE * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_LARGEST,
      true },
    { { -(MAX_SB_SIZE + 1) * kSubPelScale, -MAX_SB_SIZE * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_LARGEST,
      false },
    { { -MAX_SB_SIZE * kSubPelScale, -(MAX_SB_SIZE + 1) * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_LARGEST,
      false },
    { { -(MAX_SB_SIZE - 1) * kSubPelScale, -MAX_SB_SIZE * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_LARGEST,
      false },
    { { -MAX_SB_SIZE * kSubPelScale, -(MAX_SB_SIZE - 1) * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_LARGEST,
      true },
    { { -(MAX_SB_SIZE - 1) * kSubPelScale, -(MAX_SB_SIZE - 1) * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_LARGEST,
      false },
    { { -MAX_SB_SIZE * kSubPelScale, MAX_SB_SIZE * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_LARGEST,
      false },
    { { -MAX_SB_SIZE * kSubPelScale,
        (kTileMaxMibWidth - 2) * MAX_SB_SIZE * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_LARGEST,
      false },
    { { -MAX_SB_SIZE * kSubPelScale,
        ((kTileMaxMibWidth - 2) * MAX_SB_SIZE + 1) * kSubPelScale },
      MAX_SB_SIZE / MI_SIZE,
      MAX_SB_SIZE / MI_SIZE,
      BLOCK_LARGEST,
      false },
  };

  auto xd = reinterpret_cast<MACROBLOCKD *>(
      avm_memalign(alignof(MACROBLOCKD), sizeof(MACROBLOCKD)));
  ASSERT_NE(xd, nullptr);
  memset(xd, 0, sizeof(*xd));
  xd->tile.mi_row_start = 8 * MAX_MIB_SIZE;
  xd->tile.mi_row_end = 16 * MAX_MIB_SIZE;
  xd->tile.mi_col_start = 24 * MAX_MIB_SIZE;
  xd->tile.mi_col_end = xd->tile.mi_col_start + kTileMaxMibWidth * MAX_MIB_SIZE;
  xd->plane[1].subsampling_x = 1;
  xd->plane[1].subsampling_y = 1;
  xd->plane[2].subsampling_x = 1;
  xd->plane[2].subsampling_y = 1;
  xd->mi = NULL;

  auto cm = reinterpret_cast<AV2_COMMON *>(
      avm_memalign(alignof(AV2_COMMON), sizeof(AV2_COMMON)));
  ASSERT_NE(cm, nullptr);
  memset(cm, 0, sizeof(*cm));
  cm->features.allow_global_intrabc = 1;

  for (const DvTestCase &dv_case : kDvCases) {
    const int mi_row = xd->tile.mi_row_start + dv_case.mi_row_offset;
    const int mi_col = xd->tile.mi_col_start + dv_case.mi_col_offset;
    xd->is_chroma_ref = 1;
    EXPECT_EQ(static_cast<int>(dv_case.valid),
              av2_is_dv_valid(dv_case.dv, cm, xd, mi_row, mi_col, dv_case.bsize,
                              MAX_MIB_SIZE_LOG2));
  }

  avm_free(xd);
  avm_free(cm);
}

#if CONFIG_AV2_ENCODER
TEST(IntrabcTest, FastFullpelDvValidationEquivalence) {
  auto *x = reinterpret_cast<MACROBLOCK *>(
      avm_memalign(alignof(MACROBLOCK), sizeof(MACROBLOCK)));
  auto *cm = reinterpret_cast<AV2_COMMON *>(
      avm_memalign(alignof(AV2_COMMON), sizeof(AV2_COMMON)));
  ASSERT_TRUE(x != nullptr && cm != nullptr);
  memset(x, 0, sizeof(*x));
  memset(cm, 0, sizeof(*cm));

  constexpr int kSbRows = 16, kSbCols = 24;
  std::vector<SB_INFO> sbi_grid(kSbRows * kSbCols);
  const int kMibLog2List[] = { 4, 5, 6 };
  const BLOCK_SIZE kBsizes[] = { BLOCK_4X4,    BLOCK_4X8,    BLOCK_8X4,
                                 BLOCK_4X16,   BLOCK_16X4,   BLOCK_8X8,
                                 BLOCK_8X32,   BLOCK_32X8,   BLOCK_16X16,
                                 BLOCK_32X32,  BLOCK_64X64,  BLOCK_64X128,
                                 BLOCK_128X64, BLOCK_128X128 };
  const int kOffsets[] = { -512, -320, -257, -256, -255, -192, -132, -129, -128,
                           -127, -96,  -65,  -64,  -63,  -33,  -32,  -31,  -17,
                           -16,  -15,  -9,   -8,   -7,   -5,   -4,   -3,   -2,
                           -1,   0,    1,    2,    3,    4,    7,    8,    16,
                           32,   64,   127,  128,  129,  256 };
  struct DvTestCfg {
    int key, loc, glob, sdp, mono, bru, rowmt, cref, cpart, vert, orig, w,
        null64;
  };
  // Flags: key, loc, glob, sdp, mono, bru, rowmt, cref, cpart, vert,
  //        tile_origin_sb (0=frame edge), tile_w_mi, null_mi_on_64.
  const DvTestCfg kCfgs[] = {
    { 1, 1, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { 1, 1, 1, 0, 0, 1, 1, 1, 0, 1, 0, 0, 0 },
    { 1, 1, 1, 1, 0, 0, 1, 1, 1, 0, 4, 0, 0 },
    { 1, 1, 1, 1, 1, 0, 0, 1, 0, 1, 4, 0, 0 },
    { 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 4, 0, 0 },
    { 1, 0, 1, 1, 0, 0, 1, 1, 1, 1, 4, 0, 0 },
    { 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 4, 33, 0 },
    { 1, 1, 0, 0, 0, 1, 1, 1, 0, 0, 4, 0, 1 },
    { 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 4, 0, 0 },
    { 0, 1, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 1 },
    { 0, 1, 0, 1, 0, 0, 0, 1, 1, 1, 4, 0, 0 },
    { 0, 1, 0, 0, 1, 0, 1, 1, 0, 0, 4, 0, 0 },
    { 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 4, 0, 0 },
  };

  MACROBLOCKD *const xd = &x->e_mbd;
  cm->sbi_params = { sbi_grid.data(), kSbCols, kSbRows, kSbCols, 0 };
  xd->plane[1].subsampling_x = xd->plane[1].subsampling_y = 1;
  xd->plane[2].subsampling_x = xd->plane[2].subsampling_y = 1;
  xd->is_mi_coded_stride = MAX_MIB_SIZE;
  uint32_t rng = 0x12345678U;
  for (int t = 0; t < 2; ++t) {
    for (int k = 0; k < MAX_MIB_SQUARE; ++k) {
      rng = rng * 1664525U + 1013904223U;
      xd->is_mi_coded[t][k] = static_cast<uint8_t>(rng % 3U);
    }
  }

  for (int mib_log2 : kMibLog2List) {
    if (mib_log2 > MAX_MIB_SIZE_LOG2) continue;
    const int sb_mi = 1 << mib_log2;
    const int h = sb_mi / 2;
    struct Pos {
      int r, c;
    };
    std::vector<Pos> positions = { { 0, 0 },
                                   { 1, 1 },
                                   { h, h },
                                   { sb_mi, sb_mi },
                                   { sb_mi * 2, sb_mi * 2 },
                                   { sb_mi * 2 + h, sb_mi * 3 + h } };
    if (sb_mi >= 32) {
      // Cover all 4 quadrants (Q0..Q3) inside a 128x128 or 256x256 SB.
      positions.push_back({ sb_mi, sb_mi * 2 });
      positions.push_back({ sb_mi, sb_mi * 2 + h });
      positions.push_back({ sb_mi + h, sb_mi * 2 });
      positions.push_back({ sb_mi + h, sb_mi * 2 + h });
    }
    cm->mib_size_log2 = mib_log2;
    cm->mib_size = sb_mi;

    for (size_t cfg_idx = 0; cfg_idx < sizeof(kCfgs) / sizeof(kCfgs[0]);
         ++cfg_idx) {
      const DvTestCfg &cfg = kCfgs[cfg_idx];
      xd->tile.mi_row_start = cfg.orig * sb_mi;
      xd->tile.mi_row_end = (cfg.orig + 10) * sb_mi;
      xd->tile.mi_col_start = cfg.orig * sb_mi;
      for (int idx = 0; idx < kSbRows * kSbCols; ++idx) {
        sbi_grid[idx].sb_active_mode =
            ((idx + static_cast<int>(cfg_idx)) % 3 == 0) ? BRU_INACTIVE_SB
                                                         : BRU_ACTIVE_SB;
      }
      cm->current_frame.frame_type = cfg.key ? KEY_FRAME : INTER_FRAME;
      cm->features.allow_local_intrabc = cfg.loc;
      cm->features.allow_global_intrabc = cfg.glob;
      cm->seq_params.enable_sdp = cfg.sdp;
      cm->seq_params.monochrome = cfg.mono;
      cm->bru.enabled = (mib_log2 == 4) && cfg.bru;
      x->rowmt_ibc_restrict = cfg.rowmt;
      xd->is_chroma_ref = cfg.cref;
      xd->tree_type = cfg.cpart ? CHROMA_PART : SHARED_PART;

      for (const Pos &pos : positions) {
        const int mi_row = xd->tile.mi_row_start + pos.r;
        const int mi_col = xd->tile.mi_col_start + pos.c;
        for (BLOCK_SIZE bsize : kBsizes) {
          if (bsize == BLOCK_128X128 &&
              (pos.r != sb_mi * 2 || pos.c != sb_mi * 2)) {
            continue;
          }
          const int bw = block_size_wide[bsize];
          const int bh = block_size_high[bsize];
          const int tile_w_mi =
              cfg.w ? cfg.w : (((bw <= 64 && bh <= 64) ? 10 : 12) * sb_mi);
          xd->tile.mi_col_end = xd->tile.mi_col_start + tile_w_mi;
          if (mi_row + mi_size_high[bsize] > xd->tile.mi_row_end ||
              mi_col + mi_size_wide[bsize] > xd->tile.mi_col_end) {
            continue;
          }

          MB_MODE_INFO mbmi;
          memset(&mbmi, 0, sizeof(mbmi));
          mbmi.sb_root_partition_info =
              (mib_log2 > 4)
                  ? (cfg.vert ? SB_VERT_PARTITION : SB_HORZ_OR_QUAD_PARTITION)
                  : INVALID_INTRABC_SB_PARTITION;
          mbmi.chroma_ref_info = {
            xd->is_chroma_ref,
            0,
            std::max(xd->tile.mi_row_start, mi_row - (bh < 8 ? 1 : 0)),
            std::max(xd->tile.mi_col_start, mi_col - (bw < 8 ? 1 : 0)),
            bsize,
            (bw < 8 && bh > 8)   ? BLOCK_8X16
            : (bh < 8 && bw > 8) ? BLOCK_16X8
                                 : ((bw < 8 || bh < 8) ? BLOCK_8X8 : bsize)
          };
          MB_MODE_INFO *mi_ptr = &mbmi;
          xd->mi = (mib_log2 == 4 && cfg.null64) ? nullptr : &mi_ptr;

          IntraBcFullpelDvBounds bounds;
          av2_init_intrabc_fullpel_dv_bounds(&bounds, cm, xd, mi_row, mi_col,
                                             bsize, mib_log2);
          for (int dr : kOffsets) {
            for (int dc : kOffsets) {
              const FULLPEL_MV full_dv = { dr, dc };
              ASSERT_EQ(
                  av2_is_fullpel_dv_valid_fast(&bounds, full_dv),
                  av2_enc_is_dv_valid(get_mv_from_fullmv(&full_dv), cm, xd,
                                      mi_row, mi_col, bsize, mib_log2))
                  << "mib_log2=" << mib_log2 << " bsize=" << bsize
                  << " cfg=" << cfg_idx << " mi=(" << mi_row << "," << mi_col
                  << ") dv=(" << dr << "," << dc << ")";
            }
          }
        }
      }
    }
  }
  avm_free(cm);
  avm_free(x);
}
#endif  // CONFIG_AV2_ENCODER
}  // namespace
