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

#include "config/avm_config.h"
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "av2/common/alloccommon.h"
#include "av2/common/av2_common_int.h"
#include "av2/common/frame_buffers.h"
#include "av2/common/gdf.h"
#include "av2/common/thread_common.h"
#include "av2/decoder/annexF.h"
#include "av2/decoder/decoder.h"
#include "avm/avm_codec.h"
#include "avm/avm_encoder.h"
#include "avm/avm_image.h"
#include "avm/avmcx.h"
#include "avm_mem/avm_mem.h"
#include "avm_util/avm_thread.h"

namespace {

class InternalDecoderGuard {
 public:
  InternalDecoderGuard() = default;

  ~InternalDecoderGuard() { Reset(); }

  void Init() {
    pool_ = static_cast<BufferPool *>(avm_calloc(1, sizeof(*pool_)));
    ASSERT_NE(pool_, nullptr);
#if CONFIG_MULTITHREAD
    ASSERT_EQ(pthread_mutex_init(&pool_->pool_mutex, nullptr), 0);
    mutex_inited_ = true;
#endif
#if CONFIG_PARAKIT_COLLECT_DATA
    pbi_ = av2_decoder_create(pool_, nullptr, nullptr);
#else
    pbi_ = av2_decoder_create(pool_);
#endif
    ASSERT_NE(pbi_, nullptr);
    pbi_->max_threads = 1;
    av2_sbe_init(&pbi_->sbe_state);
    std::memset(obu_list_, -1, sizeof(obu_list_));
    for (auto &obu : obu_list_) {
      obu.xlayer_id = 0;
      obu.mlayer_id = 0;
      obu.tlayer_id = 0;
    }
    pbi_->obu_list = obu_list_;
    pool_->get_fb_cb = av2_get_frame_buffer;
    pool_->release_fb_cb = av2_release_frame_buffer;
    ASSERT_EQ(av2_alloc_internal_frame_buffers(&pool_->int_frame_buffers), 0);
    pool_->cb_priv = &pool_->int_frame_buffers;
    for (int i = 0; i < INTER_REFS_PER_FRAME; ++i) {
      pbi_->common.remapped_ref_idx[i] = INVALID_IDX;
    }
    pbi_->common.mfh_valid[0] = true;
    pbi_->common.cur_mfh_id = -1;
  }

  AV2Decoder *pbi() const { return pbi_; }

 private:
  void Reset() {
    if (pbi_ != nullptr) {
      AV2_COMMON *const cm = &pbi_->common;
      avm_free(cm->tpl_mvs);
      avm_free(cm->tpl_mvs_rows);
      cm->tpl_mvs = nullptr;
      for (int rf = 0; rf < INTER_REFS_PER_FRAME; ++rf) {
        avm_free(cm->id_offset_map[rf]);
        avm_free(cm->id_offset_map_rows[rf]);
        cm->id_offset_map[rf] = nullptr;
        for (int k = 0; k < 3; ++k) {
          avm_free(cm->blk_id_map[k][rf]);
          avm_free(cm->blk_id_map_rows[k][rf]);
          cm->blk_id_map[k][rf] = nullptr;
        }
      }
      av2_remove_common(cm);
      av2_free_cdef_buffers(cm, &pbi_->cdef_worker, &pbi_->cdef_sync,
                            pbi_->num_workers);
      av2_free_cdef_sync(&pbi_->cdef_sync);
      av2_free_restoration_buffers(cm);
      free_gdf_buffers(&cm->gdf_info);
      gdf_free_guided_frame(cm);
      av2_decoder_remove(pbi_);
      pbi_ = nullptr;
    }
    if (pool_ != nullptr) {
      av2_free_ref_frame_buffers(pool_);
      av2_free_internal_frame_buffers(&pool_->int_frame_buffers);
#if CONFIG_MULTITHREAD
      if (mutex_inited_) {
        pthread_mutex_destroy(&pool_->pool_mutex);
        mutex_inited_ = false;
      }
#endif
      avm_free(pool_);
      pool_ = nullptr;
    }
  }

  BufferPool *pool_ = nullptr;
  AV2Decoder *pbi_ = nullptr;
  obu_info obu_list_[64];
#if CONFIG_MULTITHREAD
  bool mutex_inited_ = false;
#endif
};

std::vector<uint8_t> EncodeSingleIntraFrame(unsigned int width,
                                            unsigned int height, int cpu_used,
                                            int qp, int min_partition_size,
                                            int max_partition_size,
                                            avm_superblock_size_t sb_size,
                                            int use_ml_erp_pruning) {
  avm_codec_iface_t *const iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  EXPECT_EQ(avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY),
            AVM_CODEC_OK);
  cfg.g_w = width;
  cfg.g_h = height;
  cfg.g_threads = 1;
  cfg.g_lag_in_frames = 0;
  cfg.rc_end_usage = AVM_Q;

  avm_codec_ctx_t enc;
  EXPECT_EQ(avm_codec_enc_init(&enc, iface, &cfg, 0), AVM_CODEC_OK);
  if (use_ml_erp_pruning >= 0) {
    EXPECT_EQ(avm_codec_set_option(&enc, "use-ml-erp-pruning",
                                   use_ml_erp_pruning == 0 ? "0" : "2"),
              AVM_CODEC_OK);
  }
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_CPUUSED, cpu_used), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_QP, qp), AVM_CODEC_OK);
  EXPECT_EQ(
      avm_codec_control(&enc, AV2E_SET_MIN_PARTITION_SIZE, min_partition_size),
      AVM_CODEC_OK);
  EXPECT_EQ(
      avm_codec_control(&enc, AV2E_SET_MAX_PARTITION_SIZE, max_partition_size),
      AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AV2E_SET_SUPERBLOCK_SIZE, sb_size),
            AVM_CODEC_OK);

  avm_image_t *const img =
      avm_img_alloc(nullptr, AVM_IMG_FMT_I420, width, height, 1);
  EXPECT_NE(img, nullptr);
  if (img != nullptr) {
    for (unsigned int r = 0; r < height; ++r) {
      uint8_t *const row =
          img->planes[AVM_PLANE_Y] + r * img->stride[AVM_PLANE_Y];
      for (unsigned int c = 0; c < width; ++c) {
        row[c] = static_cast<uint8_t>(100 + ((r + c) & 7));
      }
    }
    for (int p = AVM_PLANE_U; p <= AVM_PLANE_V; ++p) {
      for (unsigned int r = 0; r < height / 2; ++r) {
        std::memset(img->planes[p] + r * img->stride[p], 128, width / 2);
      }
    }
  }

  std::vector<uint8_t> bitstream;
  auto drain = [&]() {
    avm_codec_iter_t iter = nullptr;
    const avm_codec_cx_pkt_t *pkt;
    while ((pkt = avm_codec_get_cx_data(&enc, &iter)) != nullptr) {
      if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) {
        const auto *buf = static_cast<const uint8_t *>(pkt->data.frame.buf);
        bitstream.assign(buf, buf + pkt->data.frame.sz);
      }
    }
  };

  EXPECT_EQ(avm_codec_encode(&enc, img, 0, 1, 0), AVM_CODEC_OK)
      << avm_codec_error_detail(&enc);
  drain();
  EXPECT_EQ(avm_codec_encode(&enc, nullptr, 0, 0, 0), AVM_CODEC_OK)
      << avm_codec_error_detail(&enc);
  drain();

  avm_img_free(img);
  EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  return bitstream;
}

void ExpectDecodedBlocksWithinMaxPartitionSize(
    const std::vector<uint8_t> &bitstream, int max_partition_size) {
  ASSERT_FALSE(bitstream.empty());

  InternalDecoderGuard dec;
  ASSERT_NO_FATAL_FAILURE(dec.Init());
  AV2Decoder *const pbi = dec.pbi();

  const uint8_t *data = bitstream.data();
  ASSERT_EQ(av2_receive_compressed_data(pbi, bitstream.size(), &data), 0);

  const CommonModeInfoParams *const mi_params = &pbi->common.mi_params;
  ASSERT_GT(mi_params->mi_rows, 0);
  ASSERT_GT(mi_params->mi_cols, 0);

  int max_y_w = 0;
  int max_y_h = 0;
  int max_uv_w = 0;
  int max_uv_h = 0;
  for (int r = 0; r < mi_params->mi_rows; ++r) {
    for (int c = 0; c < mi_params->mi_cols; ++c) {
      const MB_MODE_INFO *const mbmi =
          mi_params->mi_grid_base[get_mi_grid_idx(mi_params, r, c)];
      ASSERT_NE(mbmi, nullptr);
      const BLOCK_SIZE y_bsize = mbmi->sb_type[PLANE_TYPE_Y];
      ASSERT_LT(y_bsize, BLOCK_SIZES_ALL);
      max_y_w = std::max<int>(max_y_w, block_size_wide[y_bsize]);
      max_y_h = std::max<int>(max_y_h, block_size_high[y_bsize]);

      const BLOCK_SIZE uv_bsize = mbmi->sb_type[PLANE_TYPE_UV];
      ASSERT_LT(uv_bsize, BLOCK_SIZES_ALL);
      max_uv_w = std::max<int>(max_uv_w, block_size_wide[uv_bsize]);
      max_uv_h = std::max<int>(max_uv_h, block_size_high[uv_bsize]);
    }
  }

  EXPECT_LE(max_y_w, max_partition_size);
  EXPECT_LE(max_y_h, max_partition_size);
  EXPECT_LE(max_uv_w, max_partition_size);
  EXPECT_LE(max_uv_h, max_partition_size);
}

// Regression test: intra two-pass search must respect max_partition_size both
// in the wet pass (try_none_with_forced_split) and under ML split pruning.
TEST(PartitionSizeTest, IntraTwoPassRespectsMaxPartitionSize) {
  struct TestCase {
    int min_partition_size;
    int max_partition_size;
    avm_superblock_size_t sb_size;
    int use_ml_erp_pruning;
  };
  const TestCase kCases[] = {
    { 8, 8, AVM_SUPERBLOCK_SIZE_64X64, 0 },
    { 8, 8, AVM_SUPERBLOCK_SIZE_64X64, -1 },
    { 8, 16, AVM_SUPERBLOCK_SIZE_64X64, 0 },
    { 8, 16, AVM_SUPERBLOCK_SIZE_64X64, -1 },
    { 8, 32, AVM_SUPERBLOCK_SIZE_64X64, 0 },
    { 8, 32, AVM_SUPERBLOCK_SIZE_64X64, -1 },
    { 8, 32, AVM_SUPERBLOCK_SIZE_128X128, 0 },
    { 8, 32, AVM_SUPERBLOCK_SIZE_128X128, -1 },
  };
  for (const auto &tc : kCases) {
    SCOPED_TRACE(::testing::Message()
                 << "min=" << tc.min_partition_size
                 << " max=" << tc.max_partition_size
                 << " sb_size=" << static_cast<int>(tc.sb_size)
                 << " ml_erp=" << tc.use_ml_erp_pruning);
    const std::vector<uint8_t> bitstream = EncodeSingleIntraFrame(
        /*width=*/176, /*height=*/144, /*cpu_used=*/5, /*qp=*/250,
        tc.min_partition_size, tc.max_partition_size, tc.sb_size,
        tc.use_ml_erp_pruning);
    ExpectDecodedBlocksWithinMaxPartitionSize(bitstream, tc.max_partition_size);
  }
}

}  // namespace
