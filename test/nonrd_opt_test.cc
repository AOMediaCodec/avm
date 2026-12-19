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
#include "av2/encoder/rd.h"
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

int64_t ComputeBlockSse(const uint16_t *src, const uint16_t *dst, int stride,
                        int bw, int bh) {
  int64_t sse = 0;
  for (int r = 0; r < bh; ++r) {
    for (int c = 0; c < bw; ++c) {
      const int d = static_cast<int>(src[r * stride + c]) -
                    static_cast<int>(dst[r * stride + c]);
      sse += static_cast<int64_t>(d) * d;
    }
  }
  return sse;
}

void ExpectRdStatsEq(const RD_STATS &got, int got_skip, const RD_STATS &ref,
                     int ref_skip) {
  EXPECT_EQ(got.rate, ref.rate);
  EXPECT_EQ(got.dist, ref.dist);
  EXPECT_EQ(got.sse, ref.sse);
  EXPECT_EQ(got.rdcost, ref.rdcost);
  EXPECT_EQ(got.skip_txfm, ref.skip_txfm);
  EXPECT_EQ(got_skip, ref_skip);
}

// Verify av2_block_yrd_nonrd() matches av2_block_yrd() across the
// use_8x8_parseval and known_sse fast paths, as well as the exact rd_thresh
// early-exit boundary for both all-skip and non-skip partial prefixes.
TEST_F(NonRdOptTest, BlockYrdNonRdFastPathsAndEarlyExit) {
  MACROBLOCK *const x = &cpi_->td.mb;
  constexpr int kBaseRate = 500;

  // 1. use_8x8_parseval (TX_8X8 + DCT_DCT + bd==8 + known_sse>=0) across
  // single-TU and multi-TU blocks with varied residuals (zero, sub-quant skip,
  // structured non-uniform, and large residuals).
  for (BLOCK_SIZE bsize : { BLOCK_8X8, BLOCK_16X8, BLOCK_16X16, BLOCK_32X32 }) {
    const int bw = block_size_wide[bsize];
    const int bh = block_size_high[bsize];
    for (int pattern = 0; pattern < 4; ++pattern) {
      SCOPED_TRACE(::testing::Message()
                   << "parseval bsize=" << static_cast<int>(bsize)
                   << " pattern=" << pattern);
      for (int r = 0; r < bh; ++r) {
        for (int c = 0; c < bw; ++c) {
          dst_buf_[r * kBufStride + c] = 128;
          int diff = 0;
          if (pattern == 1) {
            diff = ((r + c) & 1) ? 2 : -1;  // Small non-zero (quantizes to 0)
          } else if (pattern == 2) {
            diff = ((r * 7 + c * 13) % 41) - 20;  // Mixed small/medium EOB
          } else if (pattern == 3) {
            diff = (((r * 11 + c * 5) & 7) * 14) - 49;  // High EOB
          }
          src_buf_[r * kBufStride + c] = static_cast<uint16_t>(128 + diff);
        }
      }
      const int64_t known_sse =
          ComputeBlockSse(src_buf_, dst_buf_, kBufStride, bw, bh);

      RD_STATS ref;
      int ref_skip = -1;
      av2_block_yrd(cpi_, x, &ref, &ref_skip, bsize, TX_8X8, DCT_DCT);

      const int64_t full_skip_rd = RDCOST(x->rdmult, kBaseRate, known_sse << 4);
      const int64_t full_rd = RDCOST(x->rdmult, kBaseRate + ref.rate, ref.dist);
      // Test INT64_MAX (parseval on), just above full_skip_rd (parseval on at
      // boundary), and just above full_rd (non-exit boundary with parseval off
      // whenever full_rd < full_skip_rd).
      for (int64_t thresh : { INT64_MAX, full_skip_rd + 1, full_rd + 1 }) {
        RD_STATS got;
        int got_skip = -1;
        av2_block_yrd_nonrd(cpi_, x, &got, &got_skip, bsize, TX_8X8, DCT_DCT,
                            kBaseRate, thresh, known_sse,
                            /*reuse_src_diff=*/false);
        ExpectRdStatsEq(got, got_skip, ref, ref_skip);
      }
    }
  }

  // 2. known_sse single-TU eob==0 fast path (IDTX and even-residual TX_16X16)
  // and !use_hadamard model-RD fallback path.
  std::fill_n(src_buf_, kBufSize, 128);
  std::fill_n(dst_buf_, kBufSize, 128);
  // Zero-mean +-2 quad: quantizes to eob==0 for both IDTX and Hadamard 8x8 /
  // 16x16 while keeping every 8x8 Hadamard coefficient a multiple of 8 (no
  // shift rounding in hadamard_16x16).
  src_buf_[0 * kBufStride + 0] = 130;
  src_buf_[0 * kBufStride + 1] = 126;
  src_buf_[1 * kBufStride + 0] = 126;
  src_buf_[1 * kBufStride + 1] = 130;
  struct SingleTuCase {
    BLOCK_SIZE bsize;
    TX_SIZE tx_size;
    PRIMARY_TX_TYPE tx_type;
  };
  const SingleTuCase kSingleTuCases[] = {
    { BLOCK_8X8, TX_8X8, IDTX },
    { BLOCK_16X16, TX_16X16, IDTX },
    { BLOCK_16X16, TX_16X16, DCT_DCT },
  };
  for (const SingleTuCase &tc : kSingleTuCases) {
    SCOPED_TRACE(::testing::Message()
                 << "single_tu_skip bsize=" << static_cast<int>(tc.bsize)
                 << " tx_size=" << static_cast<int>(tc.tx_size)
                 << " tx_type=" << static_cast<int>(tc.tx_type));
    const int64_t known_sse =
        ComputeBlockSse(src_buf_, dst_buf_, kBufStride,
                        block_size_wide[tc.bsize], block_size_high[tc.bsize]);
    ASSERT_GT(known_sse, 0);
    RD_STATS ref, got;
    int ref_skip = -1, got_skip = -1;
    av2_block_yrd(cpi_, x, &ref, &ref_skip, tc.bsize, tc.tx_size, tc.tx_type);
    ASSERT_EQ(ref_skip, 1);
    av2_block_yrd_nonrd(cpi_, x, &got, &got_skip, tc.bsize, tc.tx_size,
                        tc.tx_type, kBaseRate, INT64_MAX, known_sse,
                        /*reuse_src_diff=*/false);
    ExpectRdStatsEq(got, got_skip, ref, ref_skip);
  }
  // Non-Hadamard fallback (!use_hadamard): known_sse matches vf SSE.
  std::fill_n(src_buf_, kBufSize, 150);
  std::fill_n(dst_buf_, kBufSize, 128);
  struct FallbackCase {
    BLOCK_SIZE bsize;
    TX_SIZE tx_size;
  };
  const FallbackCase kFallbackCases[] = {
    { BLOCK_4X4, TX_4X4 },
    { BLOCK_8X4, TX_8X4 },
    { BLOCK_8X8, TX_16X16 },
  };
  for (const FallbackCase &tc : kFallbackCases) {
    unsigned int vf_sse = 0;
    cpi_->fn_ptr[tc.bsize].vf(src_buf_, kBufStride, dst_buf_, kBufStride,
                              &vf_sse);
    RD_STATS ref, got;
    int ref_skip = -1, got_skip = -1;
    av2_block_yrd(cpi_, x, &ref, &ref_skip, tc.bsize, tc.tx_size, DCT_DCT);
    av2_block_yrd_nonrd(cpi_, x, &got, &got_skip, tc.bsize, tc.tx_size, DCT_DCT,
                        kBaseRate, INT64_MAX, static_cast<int64_t>(vf_sse),
                        /*reuse_src_diff=*/false);
    ExpectRdStatsEq(got, got_skip, ref, ref_skip);
  }

  // 3. Exact rd_thresh early-exit boundary on 2-TU blocks:
  //    (a) TU 0 skips (all_skip branch) while TU 1 is non-skip
  //    (b) TU 0 is non-skip (partial_rate branch) and TU 1 is non-skip
  struct EarlyExitCase {
    BLOCK_SIZE bsize;
    BLOCK_SIZE tu0_bsize;
    TX_SIZE tx_size;
    PRIMARY_TX_TYPE tx_type;
    bool expect_tu0_skip;
  };
  const EarlyExitCase kEarlyExitCases[] = {
    { BLOCK_16X8, BLOCK_8X8, TX_8X8, DCT_DCT, true },
    { BLOCK_16X8, BLOCK_8X8, TX_8X8, DCT_DCT, false },
    { BLOCK_16X8, BLOCK_8X8, TX_8X8, IDTX, true },
    { BLOCK_16X8, BLOCK_8X8, TX_8X8, IDTX, false },
    { BLOCK_32X16, BLOCK_16X16, TX_16X16, DCT_DCT, true },
    { BLOCK_32X16, BLOCK_16X16, TX_16X16, DCT_DCT, false },
  };
  for (const EarlyExitCase &tc : kEarlyExitCases) {
    SCOPED_TRACE(::testing::Message()
                 << "early_exit bsize=" << static_cast<int>(tc.bsize)
                 << " tx_size=" << static_cast<int>(tc.tx_size)
                 << " tx_type=" << static_cast<int>(tc.tx_type)
                 << " tu0_skip=" << tc.expect_tu0_skip);
    const int bw = block_size_wide[tc.bsize];
    const int bh = block_size_high[tc.bsize];
    const int tu_w = block_size_wide[tc.tu0_bsize];
    std::fill_n(src_buf_, kBufSize, 128);
    std::fill_n(dst_buf_, kBufSize, 128);
    for (int r = 0; r < bh; ++r) {
      for (int c = 0; c < bw; ++c) {
        if (c >= tu_w) {
          src_buf_[r * kBufStride + c] = 168;
        } else if (!tc.expect_tu0_skip) {
          src_buf_[r * kBufStride + c] = 178;
        }
      }
    }
    if (tc.expect_tu0_skip) {
      // Non-zero TU 0 residual that quantizes to eob==0.
      src_buf_[0 * kBufStride + 0] = 130;
      src_buf_[0 * kBufStride + 1] = 126;
      src_buf_[1 * kBufStride + 0] = 126;
      src_buf_[1 * kBufStride + 1] = 130;
    }
    const int64_t known_sse =
        ComputeBlockSse(src_buf_, dst_buf_, kBufStride, bw, bh);

    RD_STATS tu0_ref, full_ref;
    int tu0_skip = -1, full_skip = -1;
    av2_block_yrd(cpi_, x, &tu0_ref, &tu0_skip, tc.tu0_bsize, tc.tx_size,
                  tc.tx_type);
    ASSERT_EQ(tu0_skip, tc.expect_tu0_skip ? 1 : 0);
    av2_block_yrd(cpi_, x, &full_ref, &full_skip, tc.bsize, tc.tx_size,
                  tc.tx_type);

    const int64_t tu0_bound =
        tc.expect_tu0_skip
            ? RDCOST(x->rdmult, kBaseRate, tu0_ref.sse)
            : RDCOST(x->rdmult, kBaseRate + tu0_ref.rate, tu0_ref.dist);
    ASSERT_GT(tu0_bound, 0);

    for (int64_t sse_arg : { static_cast<int64_t>(-1), known_sse }) {
      // Exact boundary: rd_thresh == tu0_bound triggers early exit after TU 0.
      RD_STATS pruned;
      int pruned_skip = -1;
      av2_block_yrd_nonrd(cpi_, x, &pruned, &pruned_skip, tc.bsize, tc.tx_size,
                          tc.tx_type, kBaseRate, tu0_bound, sse_arg,
                          /*reuse_src_diff=*/false);
      EXPECT_EQ(pruned.rdcost, INT64_MAX);

      // One above TU 0's lower bound: must not prune after TU 0 and must match
      // av2_block_yrd() identically across the full 2-TU block.
      RD_STATS kept;
      int kept_skip = -1;
      av2_block_yrd_nonrd(cpi_, x, &kept, &kept_skip, tc.bsize, tc.tx_size,
                          tc.tx_type, kBaseRate, tu0_bound + 1, sse_arg,
                          /*reuse_src_diff=*/false);
      ExpectRdStatsEq(kept, kept_skip, full_ref, full_skip);
    }
  }
}

// Verify av2_block_yrd_nonrd(..., IDTX, ..., reuse_src_diff=true) after a
// preceding DCT_DCT call matches av2_block_yrd(..., IDTX) identically.
TEST_F(NonRdOptTest, BlockYrdNonRdReuseSrcDiff) {
  MACROBLOCK *const x = &cpi_->td.mb;
  constexpr int kBaseRate = 500;
  struct ReuseCase {
    BLOCK_SIZE bsize;
    TX_SIZE tx_size;
  };
  const ReuseCase kCases[] = {
    { BLOCK_8X8, TX_8X8 },
    { BLOCK_16X16, TX_16X16 },
    { BLOCK_32X16, TX_16X16 },
  };
  for (const ReuseCase &tc : kCases) {
    SCOPED_TRACE(::testing::Message()
                 << "reuse_src_diff bsize=" << static_cast<int>(tc.bsize)
                 << " tx_size=" << static_cast<int>(tc.tx_size));
    const int bw = block_size_wide[tc.bsize];
    const int bh = block_size_high[tc.bsize];
    const int num_4x4_blk = mi_size_wide[tc.bsize] * mi_size_high[tc.bsize];
    for (int r = 0; r < bh; ++r) {
      for (int c = 0; c < bw; ++c) {
        dst_buf_[r * kBufStride + c] = 128;
        const int diff = ((r * 7 + c * 13) % 41) - 20;
        src_buf_[r * kBufStride + c] = static_cast<uint16_t>(128 + diff);
      }
    }
    const int64_t known_sse =
        ComputeBlockSse(src_buf_, dst_buf_, kBufStride, bw, bh);

    uint8_t *const blk_skip = x->txfm_search_info.blk_skip[AVM_PLANE_Y];
    std::memset(blk_skip, kBlkSkipSentinel1,
                sizeof(x->txfm_search_info.blk_skip[AVM_PLANE_Y]));
    RD_STATS ref_idtx;
    int ref_skip = -1;
    av2_block_yrd(cpi_, x, &ref_idtx, &ref_skip, tc.bsize, tc.tx_size, IDTX);
    uint8_t ref_blk_skip[MAX_MIB_SIZE * MAX_MIB_SIZE];
    std::memcpy(ref_blk_skip, blk_skip, sizeof(ref_blk_skip));

    std::fill_n(x->plane[AVM_PLANE_Y].src_diff, MAX_SB_SQUARE, kSrcDiffPoison);
    std::memset(blk_skip, kBlkSkipSentinel1,
                sizeof(x->txfm_search_info.blk_skip[AVM_PLANE_Y]));
    RD_STATS dct_rdc;
    int dct_skip = -1;
    av2_block_yrd_nonrd(cpi_, x, &dct_rdc, &dct_skip, tc.bsize, tc.tx_size,
                        DCT_DCT, kBaseRate, INT64_MAX, known_sse,
                        /*reuse_src_diff=*/false);
    RD_STATS got_idtx;
    int got_skip = -1;
    av2_block_yrd_nonrd(cpi_, x, &got_idtx, &got_skip, tc.bsize, tc.tx_size,
                        IDTX, kBaseRate, INT64_MAX, known_sse,
                        /*reuse_src_diff=*/true);
    ExpectRdStatsEq(got_idtx, got_skip, ref_idtx, ref_skip);
    for (int i = 0; i < num_4x4_blk; ++i) {
      EXPECT_EQ(is_blk_skip(blk_skip, i), is_blk_skip(ref_blk_skip, i));
    }
  }
}

}  // namespace
