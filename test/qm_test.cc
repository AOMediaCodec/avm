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

#include <cstring>
#include <vector>

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "av2/common/alloccommon.h"
#include "av2/common/av2_common_int.h"
#include "av2/common/obu_util.h"
#include "av2/common/quant_common.h"
#include "av2/decoder/decoder.h"
#include "av2/decoder/decodeframe.h"
#include "av2/encoder/lcr_syntax.h"
extern "C" {
#include "av2/decoder/obu.h"
}
#include "avm/avm_codec.h"
#include "avm/avm_decoder.h"
#include "avm/avm_encoder.h"
#include "avm/avm_image.h"
#include "avm/avmcx.h"
#include "avm/avmdx.h"
#include "avm_dsp/bitwriter_buffer.h"
#include "avm_dsp/bitreader_buffer.h"
#include "avm_mem/avm_mem.h"

namespace {

static void rb_error_handler(void *data, avm_codec_err_t error,
                             const char *detail) {
  (void)data;
  (void)error;
  (void)detail;
}

// Write a QM OBU manually. Supports predefined matrices only
// (user-defined matrices require codec-internal scan order tables).
static uint32_t write_qm_obu_predefined(int qm_bit_map,
                                        int qm_chroma_info_present_flag,
                                        uint8_t *dst) {
  struct avm_write_bit_buffer wb = { dst, 0 };
  avm_wb_write_literal(&wb, qm_bit_map, NUM_CUSTOM_QMS);
  avm_wb_write_bit(&wb, qm_chroma_info_present_flag);

  if (qm_bit_map != 0) {
    for (int j = 0; j < NUM_CUSTOM_QMS; j++) {
      if (qm_bit_map & (1 << j)) {
        avm_wb_write_bit(&wb, 1);  // qm_is_predefined_flag = true
      }
    }
  }

  avm_wb_write_bit(&wb, 1);  // trailing stop bit
  int pad = (8 - wb.bit_offset % 8) % 8;
  if (pad > 0) {
    avm_wb_write_literal(&wb, 0, pad);
  }
  return avm_wb_bytes_written(&wb);
}

class QmTest : public ::testing::Test {
 protected:
  void SetUp() override {
    pbi_ = static_cast<AV2Decoder *>(avm_memalign(32, sizeof(AV2Decoder)));
    ASSERT_NE(pbi_, nullptr);
    memset(pbi_, 0, sizeof(*pbi_));
    memset(buf_, 0, sizeof(buf_));
  }
  void TearDown() override { avm_free(pbi_); }

  AV2Decoder *pbi_;
  uint8_t buf_[4096];
};

// qm_bit_map == 0: all predefined, resets all QM slots.
TEST_F(QmTest, AllPredefinedBitmapZero) {
  int qm_bit_map = 0;
  uint32_t written = write_qm_obu_predefined(qm_bit_map, 1, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t acc_bitmap = 0;
  int zero_signalled = 0;
  uint32_t read = read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb);
  ASSERT_EQ(read, written);

  EXPECT_EQ(zero_signalled, 1);
  for (int j = 0; j < NUM_CUSTOM_QMS; j++) {
    EXPECT_FALSE(pbi_->qm_list[j].is_user_defined_qm) << "qm_id=" << j;
    EXPECT_EQ(pbi_->qm_protected[j], 1) << "qm_id=" << j;
  }
}

// Single predefined QM at slot 0.
TEST_F(QmTest, SinglePredefinedSlot0) {
  int qm_bit_map = 0x1;
  uint32_t written = write_qm_obu_predefined(qm_bit_map, 1, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t acc_bitmap = 0;
  int zero_signalled = 0;
  uint32_t read = read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb);
  ASSERT_EQ(read, written);

  EXPECT_EQ(zero_signalled, 0);
  EXPECT_EQ(acc_bitmap, 0x1u);
  EXPECT_FALSE(pbi_->qm_list[0].is_user_defined_qm);
  EXPECT_EQ(pbi_->qm_list[0].qm_id, 0);
  EXPECT_EQ(pbi_->qm_protected[0], 1);
}

// Multiple predefined QMs at slots 0, 3, 14.
TEST_F(QmTest, MultiplePredefinedSlots) {
  int qm_bit_map = (1 << 0) | (1 << 3) | (1 << 14);
  uint32_t written = write_qm_obu_predefined(qm_bit_map, 0, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t acc_bitmap = 0;
  int zero_signalled = 0;
  uint32_t read = read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb);
  ASSERT_EQ(read, written);

  EXPECT_EQ(acc_bitmap, (uint32_t)qm_bit_map);
  EXPECT_FALSE(pbi_->qm_list[0].is_user_defined_qm);
  EXPECT_FALSE(pbi_->qm_list[3].is_user_defined_qm);
  EXPECT_FALSE(pbi_->qm_list[14].is_user_defined_qm);
  EXPECT_EQ(pbi_->qm_list[0].qm_id, 0);
  EXPECT_EQ(pbi_->qm_list[3].qm_id, 3);
  EXPECT_EQ(pbi_->qm_list[14].qm_id, 14);
}

// Chroma info present flag: true vs false.
TEST_F(QmTest, ChromaInfoPresentFlag) {
  for (int chroma = 0; chroma < 2; chroma++) {
    int qm_bit_map = 0x1;
    memset(buf_, 0, sizeof(buf_));
    uint32_t written = write_qm_obu_predefined(qm_bit_map, chroma, buf_);
    ASSERT_GT(written, 0u) << "chroma=" << chroma;

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                      rb_error_handler };
    uint32_t acc_bitmap = 0;
    int zero_signalled = 0;
    uint32_t read = read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb);
    ASSERT_EQ(read, written) << "chroma=" << chroma;

    int expected_planes = chroma ? 3 : 1;
    EXPECT_EQ(pbi_->qm_list[0].quantizer_matrix_num_planes, expected_planes);
  }
}

// Bitmap boundary: all bits set (0x7FFF for 15 QMs).
TEST_F(QmTest, AllSlotsPredefined) {
  int qm_bit_map = (1 << NUM_CUSTOM_QMS) - 1;
  uint32_t written = write_qm_obu_predefined(qm_bit_map, 1, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t acc_bitmap = 0;
  int zero_signalled = 0;
  uint32_t read = read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb);
  ASSERT_EQ(read, written);

  EXPECT_EQ(acc_bitmap, (uint32_t)qm_bit_map);
  for (int j = 0; j < NUM_CUSTOM_QMS; j++) {
    EXPECT_FALSE(pbi_->qm_list[j].is_user_defined_qm) << "qm_id=" << j;
    EXPECT_EQ(pbi_->qm_list[j].qm_id, j) << "qm_id=" << j;
  }
}

// Accumulated bitmap across multiple OBU reads.
TEST_F(QmTest, AccumulatedBitmap) {
  // First OBU: slots 0 and 1.
  int bm1 = 0x3;
  uint32_t w1 = write_qm_obu_predefined(bm1, 1, buf_);
  ASSERT_GT(w1, 0u);

  struct avm_read_bit_buffer rb1 = { buf_, buf_ + w1, 0, nullptr,
                                     rb_error_handler };
  uint32_t acc_bitmap = 0;
  int zero_signalled = 0;
  uint32_t r1 = read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb1);
  ASSERT_EQ(r1, w1);
  EXPECT_EQ(acc_bitmap, 0x3u);

  // Second OBU: slots 4 and 5 (non-overlapping).
  uint8_t buf2[256];
  int bm2 = 0x30;
  uint32_t w2 = write_qm_obu_predefined(bm2, 1, buf2);
  ASSERT_GT(w2, 0u);

  struct avm_read_bit_buffer rb2 = { buf2, buf2 + w2, 0, nullptr,
                                     rb_error_handler };
  uint32_t r2 = read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb2);
  ASSERT_EQ(r2, w2);
  EXPECT_EQ(acc_bitmap, 0x33u);
}

// Tlayer and mlayer IDs are stored per QM slot.
TEST_F(QmTest, TlayerMlayerIds) {
  int qm_bit_map = 0x1;
  uint32_t written = write_qm_obu_predefined(qm_bit_map, 1, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t acc_bitmap = 0;
  int zero_signalled = 0;
  uint32_t read = read_qm_obu(pbi_, 2, 1, &acc_bitmap, &zero_signalled, &rb);
  ASSERT_EQ(read, written);

  EXPECT_EQ(pbi_->qm_list[0].qm_tlayer_id, 2);
  EXPECT_EQ(pbi_->qm_list[0].qm_mlayer_id, 1);
}

TEST_F(QmTest, SingleBitPositionSweep) {
  for (int bit = 0; bit < NUM_CUSTOM_QMS; bit++) {
    int qm_bit_map = 1 << bit;
    memset(buf_, 0, sizeof(buf_));
    uint32_t written = write_qm_obu_predefined(qm_bit_map, 1, buf_);
    ASSERT_GT(written, 0u) << "bit=" << bit;

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                      rb_error_handler };
    uint32_t acc_bitmap = 0;
    int zero_signalled = 0;
    uint32_t read = read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb);
    ASSERT_EQ(read, written) << "bit=" << bit;
    EXPECT_EQ(acc_bitmap, (uint32_t)(1 << bit)) << "bit=" << bit;
    EXPECT_EQ(pbi_->qm_list[bit].qm_id, bit) << "bit=" << bit;
    EXPECT_FALSE(pbi_->qm_list[bit].is_user_defined_qm) << "bit=" << bit;
    EXPECT_EQ(pbi_->qm_protected[bit], 1) << "bit=" << bit;
  }
}

TEST_F(QmTest, ZeroBitmapFlagNotSetForNonZero) {
  int qm_bit_map = 0x1;
  uint32_t written = write_qm_obu_predefined(qm_bit_map, 1, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t acc_bitmap = 0;
  int zero_signalled = 0;
  read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb);
  EXPECT_EQ(zero_signalled, 0);
}

TEST_F(QmTest, PredefinedMatrixNotUserDefined) {
  int qm_bit_map = (1 << 0) | (1 << 7) | (1 << 14);
  uint32_t written = write_qm_obu_predefined(qm_bit_map, 0, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t acc_bitmap = 0;
  int zero_signalled = 0;
  read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb);

  EXPECT_FALSE(pbi_->qm_list[0].is_user_defined_qm);
  EXPECT_FALSE(pbi_->qm_list[7].is_user_defined_qm);
  EXPECT_FALSE(pbi_->qm_list[14].is_user_defined_qm);
  EXPECT_EQ(pbi_->qm_list[0].quantizer_matrix_num_planes, 1);
  EXPECT_EQ(pbi_->qm_list[7].quantizer_matrix_num_planes, 1);
  EXPECT_EQ(pbi_->qm_list[14].quantizer_matrix_num_planes, 1);
}

TEST_F(QmTest, ProtectedFlagPersistsAcrossObus) {
  // First OBU: slots 0 and 1.
  uint32_t w1 = write_qm_obu_predefined(0x3, 1, buf_);
  ASSERT_GT(w1, 0u);

  struct avm_read_bit_buffer rb1 = { buf_, buf_ + w1, 0, nullptr,
                                     rb_error_handler };
  uint32_t acc_bitmap = 0;
  int zero_signalled = 0;
  read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb1);

  EXPECT_EQ(pbi_->qm_protected[0], 1);
  EXPECT_EQ(pbi_->qm_protected[1], 1);
  EXPECT_EQ(pbi_->qm_protected[2], 0);

  // Second OBU: slot 5.
  uint8_t buf2[256];
  uint32_t w2 = write_qm_obu_predefined(1 << 5, 1, buf2);
  ASSERT_GT(w2, 0u);

  struct avm_read_bit_buffer rb2 = { buf2, buf2 + w2, 0, nullptr,
                                     rb_error_handler };
  read_qm_obu(pbi_, 0, 0, &acc_bitmap, &zero_signalled, &rb2);

  // All three slots should be protected.
  EXPECT_EQ(pbi_->qm_protected[0], 1);
  EXPECT_EQ(pbi_->qm_protected[1], 1);
  EXPECT_EQ(pbi_->qm_protected[5], 1);
  // Untouched slots remain unprotected.
  EXPECT_EQ(pbi_->qm_protected[3], 0);
}

// Writes a user-defined 3-plane QM OBU for slot `qm_id` where all matrices are
// filled with the constant coefficient `fill_val` (in [1, 127]).
static uint32_t write_qm_obu_user_defined(int qm_id, uint8_t fill_val,
                                          uint8_t *dst) {
  struct avm_write_bit_buffer wb = { dst, 0 };
  avm_wb_write_literal(&wb, 1 << qm_id, NUM_CUSTOM_QMS);
  avm_wb_write_bit(&wb, 1);  // qm_chroma_info_present_flag
  avm_wb_write_bit(&wb, 0);  // qm_is_predefined_flag = false
  for (int t = 0; t < 3; t++) {
    if (t == 0) {
      avm_wb_write_bit(&wb, 1);  // qm_8x8_is_symmetric
    } else if (t == 2) {
      avm_wb_write_bit(&wb, 1);  // qm_4x8_is_transpose_of_8x4
    }
    if (t != 2) {
      // Set first coefficient to fill_val, then signal 0 to repeat until end.
      avm_wb_write_svlc(&wb, static_cast<int32_t>(fill_val) - 32);
      avm_wb_write_svlc(&wb, -static_cast<int32_t>(fill_val));
    }
    avm_wb_write_bit(&wb, 1);  // c=1: qm_copy_from_previous_plane
    avm_wb_write_bit(&wb, 1);  // c=2: qm_copy_from_previous_plane
  }
  avm_wb_write_bit(&wb, 1);  // trailing stop bit
  const int pad = (8 - wb.bit_offset % 8) % 8;
  if (pad > 0) {
    avm_wb_write_literal(&wb, 0, pad);
  }
  return avm_wb_bytes_written(&wb);
}

static size_t append_obu(OBU_TYPE type, int xlayer_id, const uint8_t *payload,
                         size_t payload_size, uint8_t *dst) {
  const size_t obu_size = 2 + payload_size;
  size_t length_field_size = 0;
  if (avm_uleb_encode(obu_size, 8, dst, &length_field_size) != 0) {
    return 0;
  }
  dst[length_field_size] = static_cast<uint8_t>((1 << 7) | (type << 2));
  dst[length_field_size + 1] = static_cast<uint8_t>(xlayer_id & 0x1F);
  if (payload_size > 0) {
    memcpy(dst + length_field_size + 2, payload, payload_size);
  }
  return length_field_size + obu_size;
}

static size_t append_user_qm_obu(int xlayer_id, int qm_id, uint8_t fill_val,
                                 uint8_t *dst) {
  uint8_t payload[64] = { 0 };
  const uint32_t sz = write_qm_obu_user_defined(qm_id, fill_val, payload);
  return append_obu(OBU_QUANTIZATION_MATRIX, xlayer_id, payload, sz, dst);
}

static size_t append_msdo_obu(const int *stream_ids, int num_streams,
                              int level_idx, uint8_t *dst) {
  uint8_t payload[64] = { 0 };
  struct avm_write_bit_buffer wb = { payload, 0 };
  avm_wb_write_literal(&wb, num_streams - 2, 3);
  avm_wb_write_literal(&wb, 0, PROFILE_BITS);
  avm_wb_write_literal(&wb, level_idx, LEVEL_BITS);
  avm_wb_write_bit(&wb, 0);
  avm_wb_write_bit(&wb, 1);  // multistream_even_allocation_flag
  for (int i = 0; i < num_streams; i++) {
    avm_wb_write_literal(&wb, stream_ids[i], XLAYER_BITS);
    avm_wb_write_literal(&wb, 0, PROFILE_BITS);
    avm_wb_write_literal(&wb, level_idx, LEVEL_BITS);
    avm_wb_write_bit(&wb, 0);
  }
  avm_wb_write_bit(&wb, 1);  // msdo_doh_constraint_flag
  avm_wb_write_bit(&wb, 1);  // trailing stop bit
  const int pad = (8 - wb.bit_offset % 8) % 8;
  if (pad > 0) {
    avm_wb_write_literal(&wb, 0, pad);
  }
  return append_obu(OBU_MULTI_STREAM_DECODER_OPERATION, GLOBAL_XLAYER_ID,
                    payload, avm_wb_bytes_written(&wb), dst);
}

static size_t append_glcr_obu(int record_id, uint32_t xlayer_map,
                              uint8_t *dst) {
  LayerConfigurationRecord lcr;
  memset(&lcr, 0, sizeof(lcr));
  lcr.valid = 1;
  lcr.is_global = true;
  lcr.xlayer_id = GLOBAL_XLAYER_ID;
  lcr.lcr_id = record_id;
  lcr.global_lcr.lcr_global_config_record_id = record_id;
  lcr.global_lcr.lcr_xlayer_map = xlayer_map;
  lcr.global_lcr.lcr_doh_constraint_flag = 1;
  for (int i = 0; i < 31; i++) {
    if ((xlayer_map & (1u << i)) != 0) {
      lcr.global_lcr.LcrXLayerID[lcr.global_lcr.LcrMaxNumXLayerCount++] = i;
    }
  }
  uint8_t payload[64] = { 0 };
  struct avm_write_bit_buffer wb = { payload, 0 };
  av2_write_lcr_global_info(&lcr, &wb);
  avm_wb_write_bit(&wb, 0);  // lcr_extension_present_flag
  avm_wb_write_bit(&wb, 1);  // trailing stop bit
  const int pad = (8 - wb.bit_offset % 8) % 8;
  if (pad > 0) {
    avm_wb_write_literal(&wb, 0, pad);
  }
  return append_obu(OBU_LAYER_CONFIGURATION_RECORD, GLOBAL_XLAYER_ID, payload,
                    avm_wb_bytes_written(&wb), dst);
}

class MultistreamQmTest : public ::testing::Test {
 protected:
  void SetUp() override {
    memset(&pool_, 0, sizeof(pool_));
#if CONFIG_PARAKIT_COLLECT_DATA
    pbi_ = av2_decoder_create(&pool_, nullptr, nullptr);
#else
    pbi_ = av2_decoder_create(&pool_);
#endif
    ASSERT_NE(pbi_, nullptr);
    memset(obu_list_, -1, sizeof(obu_list_));
    pbi_->obu_list = obu_list_;
  }

  void TearDown() override {
    if (pbi_ != nullptr) {
      av2_remove_common(&pbi_->common);
      av2_decoder_remove(pbi_);
    }
  }

  int DecodeObus(const uint8_t *data, size_t size, bool has_msdo) {
    memset(pbi_->obus_in_frame_unit_data, 0,
           sizeof(pbi_->obus_in_frame_unit_data));
    pbi_->obus_in_frame_unit_data[0][0][OBU_MULTI_STREAM_DECODER_OPERATION] =
        has_msdo;
    const uint8_t *data_end = nullptr;
    return avm_decode_frame_from_obus(pbi_, data, data + size, &data_end);
  }

  BufferPool pool_;
  AV2Decoder *pbi_ = nullptr;
  obu_info obu_list_[16];
};

TEST_F(MultistreamQmTest, PerStreamUserQmIsolatedAndFreedOnTeardown) {
  const int kStreams[3] = { 0, 1, 2 };
  uint8_t tu[256] = { 0 };
  size_t len =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu);
  len += append_msdo_obu(kStreams, 3, 0, tu + len);
  len += append_user_qm_obu(0, 2, 17, tu + len);
  ASSERT_EQ(DecodeObus(tu, len, true), 0);

  uint8_t qm1[64] = { 0 };
  const size_t qm1_len = append_user_qm_obu(1, 2, 41, qm1);
  ASSERT_EQ(DecodeObus(qm1, qm1_len, false), 0);

  uint8_t qm2[64] = { 0 };
  const size_t qm2_len = append_user_qm_obu(2, 2, 73, qm2);
  ASSERT_EQ(DecodeObus(qm2, qm2_len, false), 0);

  ASSERT_TRUE(pbi_->qm_list[2].is_user_defined_qm);
  ASSERT_NE(pbi_->qm_list[2].quantizer_matrix, nullptr);
  EXPECT_EQ(pbi_->qm_list[2].quantizer_matrix[0][0][0], 73);
}

TEST_F(MultistreamQmTest, ActiveStreamQmReplacementAndTeardownNoDoubleFree) {
  const int kStreams[2] = { 0, 1 };
  uint8_t tu1[256] = { 0 };
  size_t len1 =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu1);
  len1 += append_msdo_obu(kStreams, 2, 0, tu1 + len1);
  len1 += append_user_qm_obu(0, 0, 25, tu1 + len1);
  ASSERT_EQ(DecodeObus(tu1, len1, true), 0);

  uint8_t s1[64] = { 0 };
  const size_t s1_len = append_user_qm_obu(1, 0, 55, s1);
  ASSERT_EQ(DecodeObus(s1, s1_len, false), 0);

  // Restore stream 0, overwrite its QM slot 0, and tear down before storing.
  uint8_t tu2[128] = { 0 };
  size_t len2 =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu2);
  len2 += append_user_qm_obu(0, 0, 99, tu2 + len2);
  ASSERT_EQ(DecodeObus(tu2, len2, false), 0);

  ASSERT_TRUE(pbi_->qm_list[0].is_user_defined_qm);
  ASSERT_NE(pbi_->qm_list[0].quantizer_matrix, nullptr);
  EXPECT_EQ(pbi_->qm_list[0].quantizer_matrix[0][0][0], 99);

  // Verify stream 1 still retains its own matrix, then restore stream 0 again.
  av2_store_xlayer_context(pbi_, &pbi_->common, 0);
  pbi_->common.xlayer_id = 1;
  av2_restore_xlayer_context(pbi_, &pbi_->common, 1);
  ASSERT_NE(pbi_->qm_list[0].quantizer_matrix, nullptr);
  EXPECT_EQ(pbi_->qm_list[0].quantizer_matrix[0][0][0], 55);

  av2_store_xlayer_context(pbi_, &pbi_->common, 1);
  pbi_->common.xlayer_id = 0;
  av2_restore_xlayer_context(pbi_, &pbi_->common, 0);
  ASSERT_NE(pbi_->qm_list[0].quantizer_matrix, nullptr);
  EXPECT_EQ(pbi_->qm_list[0].quantizer_matrix[0][0][0], 99);
}

TEST_F(MultistreamQmTest, RestoreWithoutInterveningStoreResetsMovedFromSlot) {
  const int kStreams[2] = { 0, 1 };
  uint8_t tu[256] = { 0 };
  size_t len =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu);
  len += append_msdo_obu(kStreams, 2, 0, tu + len);
  len += append_user_qm_obu(0, 2, 31, tu + len);
  ASSERT_EQ(DecodeObus(tu, len, true), 0);
  pbi_->qm_list[2].qm_from_leading = 1;

  av2_store_xlayer_context(pbi_, &pbi_->common, 0);
  EXPECT_EQ(pbi_->qm_list[2].qm_from_leading, 0);
  EXPECT_EQ(pbi_->qm_list[2].qm_id, -1);
  EXPECT_EQ(pbi_->qm_list[2].qm_tlayer_id, -1);
  EXPECT_EQ(pbi_->qm_list[2].qm_mlayer_id, -1);
  EXPECT_FALSE(pbi_->qm_list[2].is_user_defined_qm);
  EXPECT_EQ(pbi_->qm_list[2].quantizer_matrix, nullptr);
  EXPECT_FALSE(pbi_->qm_list[2].quantizer_matrix_allocated);
  EXPECT_EQ(pbi_->qm_list[2].quantizer_matrix_num_planes, -1);
  EXPECT_EQ(pbi_->qm_protected[2], 0);

  av2_restore_xlayer_context(pbi_, &pbi_->common, 0);
  ASSERT_NE(pbi_->qm_list[2].quantizer_matrix, nullptr);
  EXPECT_EQ(pbi_->qm_list[2].quantizer_matrix[0][0][0], 31);
  const struct quantization_matrix_set &moved_from =
      pbi_->stream_info[0].qm_list_buf[2];
  EXPECT_EQ(moved_from.qm_from_leading, 0);
  EXPECT_EQ(moved_from.qm_id, -1);
  EXPECT_EQ(moved_from.qm_tlayer_id, -1);
  EXPECT_EQ(moved_from.qm_mlayer_id, -1);
  EXPECT_FALSE(moved_from.is_user_defined_qm);
  EXPECT_EQ(moved_from.quantizer_matrix, nullptr);
  EXPECT_FALSE(moved_from.quantizer_matrix_allocated);
  EXPECT_EQ(moved_from.quantizer_matrix_num_planes, -1);
  EXPECT_EQ(pbi_->stream_info[0].qm_protected_buf[2], 0);

  // A second restore without an intervening store frees the active matrix and
  // leaves the slot unset rather than resembling a predefined QM.
  av2_restore_xlayer_context(pbi_, &pbi_->common, 0);
  EXPECT_EQ(pbi_->qm_list[2].qm_from_leading, 0);
  EXPECT_EQ(pbi_->qm_list[2].qm_id, -1);
  EXPECT_EQ(pbi_->qm_list[2].qm_tlayer_id, -1);
  EXPECT_EQ(pbi_->qm_list[2].qm_mlayer_id, -1);
  EXPECT_FALSE(pbi_->qm_list[2].is_user_defined_qm);
  EXPECT_EQ(pbi_->qm_list[2].quantizer_matrix, nullptr);
  EXPECT_FALSE(pbi_->qm_list[2].quantizer_matrix_allocated);
  EXPECT_EQ(pbi_->qm_list[2].quantizer_matrix_num_planes, -1);
  EXPECT_EQ(pbi_->qm_protected[2], 0);
}

TEST_F(MultistreamQmTest, MsdoConfigChangeFreesPreviousStreamQms) {
  const int kStreams3[3] = { 0, 1, 2 };
  uint8_t tu1[256] = { 0 };
  size_t len1 =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu1);
  len1 += append_msdo_obu(kStreams3, 3, 0, tu1 + len1);
  len1 += append_user_qm_obu(0, 1, 11, tu1 + len1);
  ASSERT_EQ(DecodeObus(tu1, len1, true), 0);

  uint8_t qm1[64] = { 0 };
  ASSERT_EQ(DecodeObus(qm1, append_user_qm_obu(1, 1, 22, qm1), false), 0);
  uint8_t qm2[64] = { 0 };
  ASSERT_EQ(DecodeObus(qm2, append_user_qm_obu(2, 1, 33, qm2), false), 0);

  // Shrink from 3 streams to 2 streams and allocate a new QM on stream 0.
  const int kStreams2[2] = { 0, 1 };
  uint8_t tu2[256] = { 0 };
  size_t len2 =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu2);
  len2 += append_msdo_obu(kStreams2, 2, 4, tu2 + len2);
  len2 += append_user_qm_obu(0, 1, 44, tu2 + len2);
  ASSERT_EQ(DecodeObus(tu2, len2, true), 0);
  ASSERT_NE(pbi_->qm_list[1].quantizer_matrix, nullptr);
  EXPECT_EQ(pbi_->qm_list[1].quantizer_matrix[0][0][0], 44);
}

TEST_F(MultistreamQmTest, GlobalLcrReallocPreservesAndFreesAllStreamQms) {
  const int kStreams2[2] = { 0, 1 };
  uint8_t tu1[256] = { 0 };
  size_t len1 =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu1);
  len1 += append_msdo_obu(kStreams2, 2, 0, tu1 + len1);
  len1 += append_user_qm_obu(0, 4, 19, tu1 + len1);
  ASSERT_EQ(DecodeObus(tu1, len1, true), 0);

  uint8_t qm1[64] = { 0 };
  ASSERT_EQ(DecodeObus(qm1, append_user_qm_obu(1, 4, 37, qm1), false), 0);

  // Grow stream_info to 3 streams via Global LCR and allocate QM on stream 2.
  uint8_t tu2[256] = { 0 };
  size_t len2 =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu2);
  len2 += append_glcr_obu(1, 0x7, tu2 + len2);
  len2 += append_user_qm_obu(2, 4, 61, tu2 + len2);
  ASSERT_EQ(DecodeObus(tu2, len2, false), 0);

  // Verify streams 0 and 1 kept their matrices across the GLCR reallocation.
  av2_store_xlayer_context(pbi_, &pbi_->common, 2);
  pbi_->common.xlayer_id = 0;
  av2_restore_xlayer_context(pbi_, &pbi_->common, 0);
  ASSERT_NE(pbi_->qm_list[4].quantizer_matrix, nullptr);
  EXPECT_EQ(pbi_->qm_list[4].quantizer_matrix[0][0][0], 19);

  av2_store_xlayer_context(pbi_, &pbi_->common, 0);
  pbi_->common.xlayer_id = 1;
  av2_restore_xlayer_context(pbi_, &pbi_->common, 1);
  ASSERT_NE(pbi_->qm_list[4].quantizer_matrix, nullptr);
  EXPECT_EQ(pbi_->qm_list[4].quantizer_matrix[0][0][0], 37);
}

TEST_F(MultistreamQmTest, SingleStreamToMultistreamTransitionFreesOldQm) {
  uint8_t tu1[128] = { 0 };
  size_t len1 =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu1);
  len1 += append_user_qm_obu(0, 3, 29, tu1 + len1);
  ASSERT_EQ(DecodeObus(tu1, len1, false), 0);
  ASSERT_NE(pbi_->qm_list[3].quantizer_matrix, nullptr);

  const int kStreams2[2] = { 0, 1 };
  uint8_t tu2[256] = { 0 };
  size_t len2 =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu2);
  len2 += append_msdo_obu(kStreams2, 2, 0, tu2 + len2);
  len2 += append_user_qm_obu(0, 3, 67, tu2 + len2);
  ASSERT_EQ(DecodeObus(tu2, len2, true), 0);
  ASSERT_NE(pbi_->qm_list[3].quantizer_matrix, nullptr);
  EXPECT_EQ(pbi_->qm_list[3].quantizer_matrix[0][0][0], 67);
}

TEST_F(MultistreamQmTest, CmvsEndResetFreesInactiveStreamQms) {
  const int kStreams2[2] = { 0, 1 };
  uint8_t tu1[256] = { 0 };
  size_t len1 =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, tu1);
  len1 += append_msdo_obu(kStreams2, 2, 0, tu1 + len1);
  len1 += append_user_qm_obu(0, 5, 13, tu1 + len1);
  ASSERT_EQ(DecodeObus(tu1, len1, true), 0);

  uint8_t qm1[64] = { 0 };
  ASSERT_EQ(DecodeObus(qm1, append_user_qm_obu(1, 5, 83, qm1), false), 0);

  // Trigger CMVS-end reset at a single-stream RAP TU without MSDO or GLCR.
  memset(pbi_->obus_in_frame_unit_data, 0,
         sizeof(pbi_->obus_in_frame_unit_data));
  pbi_->current_tlayer_id = 0;
  pbi_->current_mlayer_id = 0;
  pbi_->prescan_glcr_will_activate = false;
  pbi_->obus_in_frame_unit_data[0][0][OBU_TEMPORAL_DELIMITER] = true;
  pbi_->obus_in_frame_unit_data[0][0][OBU_CLOSED_LOOP_KEY] = true;
  uint8_t td[16] = { 0 };
  const size_t td_len =
      append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr, 0, td);
  const uint8_t *data_end = nullptr;
  ASSERT_EQ(avm_decode_frame_from_obus(pbi_, td, td + td_len, &data_end), 0);
  EXPECT_EQ(pbi_->is_multistream, 0);
  EXPECT_EQ(pbi_->stream_info, nullptr);
}

TEST(QmDecodeApiTest, MultistreamUserDefinedQmDoesNotLeak) {
  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(avm_codec_enc_config_default(avm_codec_av2_cx(), &cfg, 0),
            AVM_CODEC_OK);
  cfg.g_w = 64;
  cfg.g_h = 64;
  cfg.g_lag_in_frames = 0;
  cfg.rc_end_usage = AVM_Q;
  cfg.rc_min_quantizer = 200;
  cfg.rc_max_quantizer = 200;

  avm_codec_ctx_t enc;
  ASSERT_EQ(avm_codec_enc_init(&enc, avm_codec_av2_cx(), &cfg, 0),
            AVM_CODEC_OK);
  ASSERT_EQ(avm_codec_control(&enc, AVME_SET_CPUUSED, 6), AVM_CODEC_OK);
  ASSERT_EQ(avm_codec_control(&enc, AV2E_SET_ENABLE_QM, 1), AVM_CODEC_OK);
  ASSERT_EQ(avm_codec_control(&enc, AV2E_SET_QM_MIN, 0), AVM_CODEC_OK);
  ASSERT_EQ(avm_codec_control(&enc, AV2E_SET_QM_MAX, 0), AVM_CODEC_OK);

  avm_image_t raw;
  ASSERT_NE(avm_img_alloc(&raw, AVM_IMG_FMT_I420, cfg.g_w, cfg.g_h, 16),
            nullptr);
  for (unsigned int y = 0; y < cfg.g_h; ++y) {
    for (unsigned int x = 0; x < cfg.g_w; ++x) {
      raw.planes[0][y * raw.stride[0] + x] =
          static_cast<uint8_t>((x * 5 + y * 3) & 0xFF);
    }
  }
  memset(raw.planes[1], 128, raw.stride[1] * (cfg.g_h / 2));
  memset(raw.planes[2], 128, raw.stride[2] * (cfg.g_h / 2));

  // Encode a keyframe (TU 0) and an inter frame (TU 1) both using qm_id 0.
  std::vector<uint8_t> sh_data;
  std::vector<uint8_t> kf_data;
  std::vector<uint8_t> inter_data;
  OBU_TYPE inter_type = OBU_REGULAR_TILE_GROUP;
  for (int f = 0; f < 2; ++f) {
    raw.planes[0][0] = static_cast<uint8_t>(40 + f * 80);
    ASSERT_EQ(
        avm_codec_encode(&enc, &raw, f, 1, f == 0 ? AVM_EFLAG_FORCE_KF : 0),
        AVM_CODEC_OK);
    avm_codec_iter_t iter = nullptr;
    const avm_codec_cx_pkt_t *pkt = avm_codec_get_cx_data(&enc, &iter);
    ASSERT_NE(pkt, nullptr);
    ASSERT_EQ(pkt->kind, AVM_CODEC_CX_FRAME_PKT);

    const uint8_t *cur = static_cast<const uint8_t *>(pkt->data.frame.buf);
    const uint8_t *end = cur + pkt->data.frame.sz;
    while (cur < end) {
      ObuHeader hdr;
      memset(&hdr, 0, sizeof(hdr));
      size_t payload_size = 0;
      size_t bytes_read = 0;
      ASSERT_EQ(avm_read_obu_header_and_size(cur, end - cur, &hdr,
                                             &payload_size, &bytes_read),
                AVM_CODEC_OK);
      const uint8_t *p = cur + bytes_read;
      if (f == 0 && hdr.type == OBU_SEQUENCE_HEADER) {
        sh_data.assign(p, p + payload_size);
      } else if (f == 0 && hdr.type == OBU_CLOSED_LOOP_KEY) {
        kf_data.assign(p, p + payload_size);
      } else if (f == 1 && hdr.type == OBU_REGULAR_TILE_GROUP) {
        inter_type = hdr.type;
        inter_data.assign(p, p + payload_size);
      }
      cur += bytes_read + payload_size;
    }
  }
  ASSERT_FALSE(sh_data.empty());
  ASSERT_FALSE(kf_data.empty());
  ASSERT_FALSE(inter_data.empty());

  // TU 0 signals distinct user-defined QM 0 per stream; TU 1 decodes inter
  // frames on both streams using the restored per-stream QM 0 without
  // re-signalling QM OBUs.
  const int kStreams[2] = { 0, 1 };
  std::vector<uint8_t> fu0(sh_data.size() + kf_data.size() + 128, 0);
  size_t fu0_len = append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr,
                              0, fu0.data());
  fu0_len += append_msdo_obu(kStreams, 2, 0, fu0.data() + fu0_len);
  fu0_len += append_glcr_obu(1, 0x3, fu0.data() + fu0_len);
  fu0_len += append_obu(OBU_SEQUENCE_HEADER, 0, sh_data.data(), sh_data.size(),
                        fu0.data() + fu0_len);
  fu0_len += append_user_qm_obu(0, 0, 23, fu0.data() + fu0_len);
  fu0_len += append_obu(OBU_CLOSED_LOOP_KEY, 0, kf_data.data(), kf_data.size(),
                        fu0.data() + fu0_len);

  std::vector<uint8_t> fu1(sh_data.size() + kf_data.size() + 128, 0);
  size_t fu1_len = append_obu(OBU_SEQUENCE_HEADER, 1, sh_data.data(),
                              sh_data.size(), fu1.data());
  fu1_len += append_user_qm_obu(1, 0, 47, fu1.data() + fu1_len);
  fu1_len += append_obu(OBU_CLOSED_LOOP_KEY, 1, kf_data.data(), kf_data.size(),
                        fu1.data() + fu1_len);

  std::vector<uint8_t> fu2(inter_data.size() + 64, 0);
  size_t fu2_len = append_obu(OBU_TEMPORAL_DELIMITER, GLOBAL_XLAYER_ID, nullptr,
                              0, fu2.data());
  fu2_len += append_obu(inter_type, 0, inter_data.data(), inter_data.size(),
                        fu2.data() + fu2_len);

  std::vector<uint8_t> fu3(inter_data.size() + 64, 0);
  const size_t fu3_len = append_obu(inter_type, 1, inter_data.data(),
                                    inter_data.size(), fu3.data());

  avm_codec_ctx_t dec;
  ASSERT_EQ(avm_codec_dec_init(&dec, avm_codec_av2_dx(), nullptr, 0),
            AVM_CODEC_OK);
  const uint8_t *units[4] = { fu0.data(), fu1.data(), fu2.data(), fu3.data() };
  const size_t sizes[4] = { fu0_len, fu1_len, fu2_len, fu3_len };
  int decoded_frames = 0;
  for (int i = 0; i < 4; ++i) {
    EXPECT_EQ(avm_codec_decode(&dec, units[i], sizes[i], nullptr), AVM_CODEC_OK)
        << "unit " << i << ": " << avm_codec_error_detail(&dec);
    avm_codec_iter_t img_iter = nullptr;
    while (avm_codec_get_frame(&dec, &img_iter) != nullptr) {
      ++decoded_frames;
    }
  }
  EXPECT_EQ(decoded_frames, 4);
  EXPECT_EQ(avm_codec_destroy(&dec), AVM_CODEC_OK);

  avm_img_free(&raw);
  EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
}

// A user-defined copy of a predefined level gets its forward weights (4x4 is
// derived from the 8x8 matrix, so it is left out).
TEST_F(QmTest, UserDefinedCopyOfPredefinedHasSameWeights) {
  static CommonQuantParams predefined, user;
  av2_qm_init(&predefined, 3);
  av2_qm_init(&user, 3);
  const TX_SIZE fund_tsize[3] = { TX_8X8, TX_8X4, TX_4X8 };
  for (int level = 0; level < NUM_CUSTOM_QMS; ++level) {
    qm_val_t ***set = av2_alloc_qmset();
    for (int t = 0; t < 3; ++t) {
      for (int c = 0; c < 3; ++c) {
        memcpy(set[t][c], predefined.giqmatrix[level][c][fund_tsize[t]],
               tx_size_2d[fund_tsize[t]] * sizeof(qm_val_t));
      }
    }
    av2_qm_frame_update(&user, 3, level, set);
    av2_free_qmset(set);
    for (int c = 0; c < 3; ++c) {
      for (int t = 0; t < TX_SIZES_ALL; ++t) {
        if (t == TX_4X4 || av2_get_adjusted_tx_size(t) != t) continue;
        if (tx_size_wide[t] > 8 || tx_size_high[t] > 8) continue;
        const qm_val_t *want = predefined.gqmatrix[level][c][t];
        const qm_val_t *got = user.gqmatrix[level][c][t];
        for (int i = 0; i < tx_size_2d[t]; ++i) {
          ASSERT_EQ(got[i], want[i]) << "level " << level << " plane " << c
                                     << " tx_size " << t << " index " << i;
        }
      }
    }
  }
}

}  // namespace
