/*
 * Copyright (c) 2026, Alliance for Open Media. All rights reserved
 *
 * This source code is subject to the terms of the BSD 3-Clause Clear License
 * and the Alliance for Open Media Patent License 1.0. If the BSD 3-Clause Clear
 * License was not distributed with this source code in the LICENSE file, you
 * can obtain it at aomedia.org/license/software-license/bsd-3-clause-clear/. If
 * the Alliance for Open Media Patent License 1.0 was not distributed with this
 * source code in the PATENTS file, you can obtain it at
 * aomedia.org/license/patent-license/.
 */

#include <algorithm>
#include <cstdint>
#include <cstring>

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "av2/common/blockd.h"
#include "av2/common/enums.h"
#include "av2/encoder/av2_quantize.h"
#include "av2/encoder/block.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/nonrd_opt.h"
#include "avm_mem/avm_mem.h"

namespace {

constexpr int kBufStride = 64;
constexpr int kBufSize = kBufStride * kBufStride;
// Matches av2_rd_pick_partition()'s uninitialized marker (bit 4 set, bits
// 0xEE clear so is_blk_skip() assertions pass on initialized entries while
// untouched entries retain bit 4 in Debug and opposite bit 0 in Release).
constexpr uint8_t kBlkSkipSentinel0 = 0x10;
constexpr uint8_t kBlkSkipSentinel1 = 0x11;
constexpr int16_t kSrcDiffPoison = 1024;

unsigned int ConstantBlockVariance(const uint16_t *a, int /*a_stride*/,
                                   const uint16_t *b, int /*b_stride*/,
                                   unsigned int *sse) {
  const int diff = static_cast<int>(a[0]) - static_cast<int>(b[0]);
  *sse = diff == 0 ? 0u : static_cast<unsigned int>(diff * diff) * kBufSize;
  return 0u;
}

class NonRdOptTest : public ::testing::Test {
 protected:
  void SetUp() override {
    cpi_ = static_cast<AV2_COMP *>(avm_memalign(32, sizeof(*cpi_)));
    ASSERT_NE(cpi_, nullptr);
    std::memset(cpi_, 0, sizeof(*cpi_));

    src_diff_buf_ = static_cast<int16_t *>(
        avm_memalign(32, MAX_SB_SQUARE * sizeof(*src_diff_buf_)));
    ASSERT_NE(src_diff_buf_, nullptr);

    auto *const quants = &cpi_->enc_quant_dequant_params.quants;
    auto *const dequants = &cpi_->enc_quant_dequant_params.dequants;
    av2_build_quantizer(AVM_BITS_8, 0, 0, 0, 0, 0, 0, 0, 0, quants, dequants);
    for (int bs = 0; bs < BLOCK_SIZES_ALL; ++bs) {
      cpi_->fn_ptr[bs].vf = ConstantBlockVariance;
    }

    MACROBLOCK *const x = &cpi_->td.mb;
    mi_ptr_ = &mbmi_;
    x->e_mbd.mi = &mi_ptr_;
    x->e_mbd.bd = 8;
    x->rdmult = 100;

    constexpr int kQIndex = 128;
    struct macroblock_plane *const p = &x->plane[AVM_PLANE_Y];
    p->zbin_QTX = quants->y_zbin[kQIndex];
    p->round_fp_QTX = quants->y_round_fp[kQIndex];
    p->quant_fp_QTX = quants->y_quant_fp[kQIndex];
    p->quant_shift_QTX = quants->y_quant_shift[kQIndex];
    p->dequant_QTX = dequants->y_dequant_QTX[kQIndex];
    p->src.buf = src_buf_;
    p->src.stride = kBufStride;
    p->src_diff = src_diff_buf_;

    x->e_mbd.plane[AVM_PLANE_Y].dst.buf = dst_buf_;
    x->e_mbd.plane[AVM_PLANE_Y].dst.stride = kBufStride;
  }

  void TearDown() override {
    avm_free(src_diff_buf_);
    avm_free(cpi_);
  }

  void RunBlockYrdCase(BLOCK_SIZE bsize, TX_SIZE tx_size, uint16_t src_val,
                       uint16_t dst_val, int16_t src_diff_fill,
                       uint8_t blk_skip_sentinel, bool expect_skip) {
    MACROBLOCK *const x = &cpi_->td.mb;
    uint8_t *const blk_skip = x->txfm_search_info.blk_skip[AVM_PLANE_Y];
    const int num_4x4_blk = mi_size_wide[bsize] * mi_size_high[bsize];

    std::fill_n(src_buf_, kBufSize, src_val);
    std::fill_n(dst_buf_, kBufSize, dst_val);

    for (PRIMARY_TX_TYPE tx_type : { DCT_DCT, IDTX }) {
      SCOPED_TRACE(::testing::Message()
                   << "bsize=" << static_cast<int>(bsize)
                   << " tx_size=" << static_cast<int>(tx_size)
                   << " tx_type=" << static_cast<int>(tx_type));
      std::fill_n(x->plane[AVM_PLANE_Y].src_diff, MAX_SB_SQUARE, src_diff_fill);
      std::memset(blk_skip, blk_skip_sentinel,
                  sizeof(x->txfm_search_info.blk_skip[AVM_PLANE_Y]));

      RD_STATS rd_stats;
      int skippable = expect_skip ? 0 : 1;
      av2_block_yrd(cpi_, x, &rd_stats, &skippable, bsize, tx_size, tx_type);

      if (expect_skip) {
        EXPECT_EQ(rd_stats.sse, 0);
        EXPECT_EQ(rd_stats.dist, 0);
        EXPECT_EQ(rd_stats.rate, 0);
      } else {
        EXPECT_GT(rd_stats.sse, 0);
      }
      EXPECT_EQ(skippable, expect_skip ? 1 : 0);
      if (tx_type == IDTX) {
        for (int i = 0; i < num_4x4_blk; ++i) {
          EXPECT_EQ(is_blk_skip(blk_skip, i), expect_skip ? 1 : 0);
        }
        for (int i = num_4x4_blk; i < MAX_MIB_SIZE * MAX_MIB_SIZE; ++i) {
          ASSERT_EQ(blk_skip[i], blk_skip_sentinel)
              << "blk_skip overwritten past num_4x4_blk=" << num_4x4_blk
              << " at index " << i;
        }
      } else {
        for (int i = 0; i < MAX_MIB_SIZE * MAX_MIB_SIZE; ++i) {
          ASSERT_EQ(blk_skip[i], blk_skip_sentinel)
              << "blk_skip modified for DCT_DCT at index " << i;
        }
      }
    }
  }

  AV2_COMP *cpi_ = nullptr;
  int16_t *src_diff_buf_ = nullptr;
  alignas(32) uint16_t src_buf_[kBufSize]{};
  alignas(32) uint16_t dst_buf_[kBufSize]{};
  MB_MODE_INFO mbmi_{};
  MB_MODE_INFO *mi_ptr_ = nullptr;
};

// av2_clamp_yrd_tx_size_nonrd() must cap square transform sizes while leaving
// rectangular transform sizes (>= TX_SIZES) intact.
TEST(NonRdOptClampTest, ClampYrdTxSizePreservesRectangularTransforms) {
  for (TX_SIZE max_sq : { TX_16X16, TX_32X32 }) {
    for (int tx = 0; tx < TX_SIZES_ALL; ++tx) {
      const auto tx_size = static_cast<TX_SIZE>(tx);
      const TX_SIZE expected =
          (tx_size < TX_SIZES) ? std::min(max_sq, tx_size) : tx_size;
      EXPECT_EQ(av2_clamp_yrd_tx_size_nonrd(tx_size, max_sq), expected)
          << "tx_size=" << tx << " max_sq=" << static_cast<int>(max_sq);
    }
  }
}

// Verify av2_block_yrd() across all block sizes up to 64x64 with Hadamard
// square transforms (both aligned and oversized/unaligned) and rectangular
// transforms: never read stale src_diff past bw * bh, leave blk_skip untouched
// for DCT_DCT, and never write blk_skip past num_4x4_blk for IDTX.
TEST_F(NonRdOptTest, BlockYrdBoundsAndFallback) {
  for (int bs = 0; bs < BLOCK_SIZES_ALL; ++bs) {
    const auto bsize = static_cast<BLOCK_SIZE>(bs);
    if (block_size_wide[bsize] > kBufStride ||
        block_size_high[bsize] > kBufStride) {
      continue;
    }
    const TX_SIZE kTxSizes[] = { TX_8X8, TX_16X16, TX_32X32,
                                 max_txsize_rect_lookup[bsize] };
    for (TX_SIZE tx_size : kTxSizes) {
      RunBlockYrdCase(bsize, tx_size, 128, 128, kSrcDiffPoison,
                      kBlkSkipSentinel1, /*expect_skip=*/true);
      RunBlockYrdCase(bsize, tx_size, 128, 128, 0, kBlkSkipSentinel0,
                      /*expect_skip=*/true);
      RunBlockYrdCase(bsize, tx_size, 200, 100, kSrcDiffPoison,
                      kBlkSkipSentinel1, /*expect_skip=*/false);
    }
  }
}

}  // namespace
