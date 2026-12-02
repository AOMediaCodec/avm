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

#include <climits>
#include <csetjmp>
#include <cstdint>
#include <cstring>

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "av2/encoder/atlas_syntax.h"
#include "avm/avm_decoder.h"
#include "avm/avm_integer.h"
#include "avm/avmdx.h"
#include "common/tu_assembler.h"
#include "common/xlayer_config.h"
#include "common/xlayer_config_parse.h"
#include "av2/decoder/decoder.h"
#include "av2/decoder/decodeframe.h"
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

// Write an Atlas OBU: body + extension_flag(0) + trailing bits.
static uint32_t write_atlas_obu(struct AtlasSegmentInfo *atlas, uint8_t *dst) {
  struct avm_write_bit_buffer wb = { dst, 0 };
  av2_write_atlas_segment_info(atlas, &wb);
  avm_wb_write_bit(&wb, 0);  // ats_extension_present_flag
  avm_wb_write_bit(&wb, 1);  // trailing stop bit
  int pad = (8 - wb.bit_offset % 8) % 8;
  if (pad > 0) avm_wb_write_literal(&wb, 0, pad);
  return avm_wb_bytes_written(&wb);
}

static avm_codec_err_t read_atlas_with_setjmp(AV2Decoder *pbi, int xlayer_id,
                                              struct avm_read_bit_buffer *rb,
                                              uint32_t *bytes_read) {
  struct avm_internal_error_info *const error = &pbi->common.error;
  error->error_code = AVM_CODEC_OK;
  if (setjmp(error->jmp)) {
    error->setjmp = 0;
    return error->error_code;
  }
  error->setjmp = 1;
  *bytes_read = av2_read_atlas_segment_info_obu(pbi, xlayer_id, rb);
  error->setjmp = 0;
  return error->error_code;
}

class AtlasTest : public ::testing::Test {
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

TEST_F(AtlasTest, SingleAtlasRoundtrip) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = SINGLE_ATLAS;
  src.ats_nominal_width_minus1 = 1919;
  src.ats_nominal_height_minus1 = 1079;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  const int xlayer_id = 0;
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, xlayer_id, &rb);
  ASSERT_EQ(read, written);

  const AtlasSegmentInfo *dst = &pbi_->atlas_list[xlayer_id][0];
  ASSERT_TRUE(dst->valid);
  EXPECT_EQ(dst->atlas_segment_id, 1);
  EXPECT_EQ(dst->atlas_segment_mode_idc, SINGLE_ATLAS);
  EXPECT_EQ(dst->ats_nominal_width_minus1, 1919u);
  EXPECT_EQ(dst->ats_nominal_height_minus1, 1079u);
}

TEST_F(AtlasTest, MultistreamAtlasRoundtrip) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 2;
  src.atlas_segment_mode_idc = MULTISTREAM_ATLAS;

  AtlasBasicInfo basic;
  memset(&basic, 0, sizeof(basic));
  basic.ats_atlas_width = 3840;
  basic.ats_atlas_height = 2160;
  basic.ats_num_atlas_segments_minus_1 = 1;  // 2 segments
  basic.ats_background_info_present_flag = 1;
  basic.ats_background_red_value = 128;
  basic.ats_background_green_value = 64;
  basic.ats_background_blue_value = 32;
  // Stream ids that differ from the segment indices, so confusing the two
  // would be caught.
  basic.ats_input_stream_id[0] = 5;
  basic.ats_segment_top_left_pos_x[0] = 0;
  basic.ats_segment_top_left_pos_y[0] = 0;
  basic.ats_segment_width[0] = 1920;
  basic.ats_segment_height[0] = 2160;
  basic.ats_input_stream_id[1] = 2;
  basic.ats_segment_top_left_pos_x[1] = 1920;
  basic.ats_segment_top_left_pos_y[1] = 0;
  basic.ats_segment_width[1] = 1920;
  basic.ats_segment_height[1] = 2160;

  src.ats_basic_info = &basic;
  src.ats_basic_info_s = basic;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  const int xlayer_id = 0;
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, xlayer_id, &rb);
  ASSERT_EQ(read, written);

  const AtlasSegmentInfo *dst = &pbi_->atlas_list[xlayer_id][0];
  ASSERT_TRUE(dst->valid);
  EXPECT_EQ(dst->atlas_segment_id, 2);
  EXPECT_EQ(dst->atlas_segment_mode_idc, MULTISTREAM_ATLAS);

  const AtlasBasicInfo *db = dst->ats_basic_info;
  ASSERT_NE(db, nullptr);
  // Multistream atlases always carry stream ids (there is no presence bit).
  EXPECT_EQ(db->ats_stream_id_present, 1);
  EXPECT_EQ(db->ats_atlas_width, 3840u);
  EXPECT_EQ(db->ats_atlas_height, 2160u);
  EXPECT_EQ(db->ats_num_atlas_segments_minus_1, 1);
  EXPECT_EQ(db->ats_background_info_present_flag, 1);
  EXPECT_EQ(db->ats_background_red_value, 128);
  EXPECT_EQ(db->ats_background_green_value, 64);
  EXPECT_EQ(db->ats_background_blue_value, 32);
  EXPECT_EQ(db->ats_input_stream_id[0], 5);
  EXPECT_EQ(db->ats_segment_width[0], 1920u);
  EXPECT_EQ(db->ats_input_stream_id[1], 2);
  EXPECT_EQ(db->ats_segment_top_left_pos_x[1], 1920u);
  EXPECT_EQ(db->ats_segment_width[1], 1920u);
}

TEST_F(AtlasTest, MultistreamAlphaAtlasRoundtrip) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 3;
  src.atlas_segment_mode_idc = MULTISTREAM_ALPHA_ATLAS;

  AtlasBasicInfo basic;
  memset(&basic, 0, sizeof(basic));
  basic.ats_atlas_width = 1920;
  basic.ats_atlas_height = 1080;
  basic.ats_num_atlas_segments_minus_1 = 1;  // 2 segments
  basic.ats_alpha_segments_present_flag = 1;
  basic.ats_input_stream_id[0] = 0;
  basic.ats_segment_width[0] = 1920;
  basic.ats_segment_height[0] = 1080;
  basic.ats_alpha_segment_flag[0] = 1;
  basic.ats_input_stream_id[1] = 1;
  basic.ats_segment_width[1] = 1920;
  basic.ats_segment_height[1] = 1080;

  src.ats_basic_info = &basic;
  src.ats_basic_info_s = basic;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  const int xlayer_id = 0;
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, xlayer_id, &rb);
  ASSERT_EQ(read, written);

  const AtlasSegmentInfo *dst = &pbi_->atlas_list[xlayer_id][0];
  ASSERT_TRUE(dst->valid);
  EXPECT_EQ(dst->atlas_segment_mode_idc, MULTISTREAM_ALPHA_ATLAS);
  EXPECT_EQ(dst->ats_basic_info->ats_stream_id_present, 1);
  EXPECT_EQ(dst->ats_basic_info->ats_alpha_segments_present_flag, 1);
  EXPECT_EQ(dst->ats_basic_info->ats_alpha_segment_flag[0], 1);
}

TEST_F(AtlasTest, BasicAtlasRoundtrip) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = BASIC_ATLAS;

  AtlasBasicInfo basic;
  memset(&basic, 0, sizeof(basic));
  basic.ats_stream_id_present = 1;
  basic.ats_atlas_width = 1920;
  basic.ats_atlas_height = 1080;
  basic.ats_num_atlas_segments_minus_1 = 0;  // 1 segment
  basic.ats_input_stream_id[0] = 0;
  basic.ats_segment_top_left_pos_x[0] = 0;
  basic.ats_segment_top_left_pos_y[0] = 0;
  basic.ats_segment_width[0] = 1920;
  basic.ats_segment_height[0] = 1080;

  src.ats_basic_info = &basic;
  src.ats_basic_info_s = basic;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  const int xlayer_id = 0;
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, xlayer_id, &rb);
  ASSERT_EQ(read, written);

  const AtlasSegmentInfo *dst = &pbi_->atlas_list[xlayer_id][0];
  ASSERT_TRUE(dst->valid);
  EXPECT_EQ(dst->atlas_segment_mode_idc, BASIC_ATLAS);
  EXPECT_EQ(dst->ats_basic_info->ats_stream_id_present, 1);
  EXPECT_EQ(dst->ats_basic_info->ats_atlas_width, 1920u);
  EXPECT_EQ(dst->ats_basic_info->ats_atlas_height, 1080u);
  EXPECT_EQ(dst->ats_basic_info->ats_segment_width[0], 1920u);
  EXPECT_EQ(dst->ats_basic_info->ats_segment_height[0], 1080u);
}

TEST_F(AtlasTest, LabelSegmentInfoRoundtrip) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = SINGLE_ATLAS;
  src.ats_nominal_width_minus1 = 255;
  src.ats_nominal_height_minus1 = 255;
  src.ats_label_seg.ats_signalled_atlas_segment_ids_flag = 1;
  src.ats_label_seg.ats_atlas_segment_id[0] = 42;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  const int xlayer_id = 0;
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, xlayer_id, &rb);
  ASSERT_EQ(read, written);

  const AtlasSegmentInfo *dst = &pbi_->atlas_list[xlayer_id][0];
  EXPECT_EQ(dst->ats_label_seg.ats_signalled_atlas_segment_ids_flag, 1);
  EXPECT_EQ(dst->ats_label_seg.ats_atlas_segment_id[0], 42);
}

TEST_F(AtlasTest, EnhancedAtlasUniformRoundtrip) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = ENHANCED_ATLAS;

  // 2x2 uniform region grid, each region 960x540
  src.ats_reg_params.ats_num_region_columns_minus_1 = 1;
  src.ats_reg_params.ats_num_region_rows_minus_1 = 1;
  src.ats_reg_params.ats_uniform_spacing_flag = 1;
  src.ats_reg_params.ats_region_width_minus_1 = 959;
  src.ats_reg_params.ats_region_height_minus_1 = 539;
  src.ats_reg_params.NumRegionsInAtlas = 4;

  // Single region per segment → 4 segments
  src.ats_reg_seg_map.ats_single_region_per_atlas_segment_flag = 1;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
  ASSERT_EQ(read, written);

  const AtlasSegmentInfo *dst = &pbi_->atlas_list[0][0];
  ASSERT_TRUE(dst->valid);
  EXPECT_EQ(dst->atlas_segment_mode_idc, ENHANCED_ATLAS);
  EXPECT_EQ(dst->ats_reg_params.ats_uniform_spacing_flag, 1);
  EXPECT_EQ(dst->ats_reg_params.ats_region_width_minus_1, 959u);
  EXPECT_EQ(dst->ats_reg_params.ats_region_height_minus_1, 539u);
  EXPECT_EQ(dst->ats_reg_params.NumRegionsInAtlas, 4);
  EXPECT_EQ(dst->ats_reg_seg_map.ats_single_region_per_atlas_segment_flag, 1);
  EXPECT_EQ(dst->ats_reg_seg_map.ats_num_atlas_segments_minus_1, 3);
}

TEST_F(AtlasTest, EnhancedAtlasNonUniformRoundtrip) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = ENHANCED_ATLAS;

  // 2 columns, 1 row, non-uniform: col widths 640 and 1280
  src.ats_reg_params.ats_num_region_columns_minus_1 = 1;
  src.ats_reg_params.ats_num_region_rows_minus_1 = 0;
  src.ats_reg_params.ats_uniform_spacing_flag = 0;
  src.ats_reg_params.ats_column_width_minus_1[0] = 639;
  src.ats_reg_params.ats_column_width_minus_1[1] = 1279;
  src.ats_reg_params.ats_row_height_minus_1[0] = 1079;
  src.ats_reg_params.NumRegionsInAtlas = 2;

  // Multi-region mapping: 1 segment spanning both regions
  src.ats_reg_seg_map.ats_single_region_per_atlas_segment_flag = 0;
  src.ats_reg_seg_map.ats_num_atlas_segments_minus_1 = 0;
  src.ats_reg_seg_map.ats_top_left_region_column[0] = 0;
  src.ats_reg_seg_map.ats_top_left_region_row[0] = 0;
  src.ats_reg_seg_map.ats_bottom_right_region_column_offset[0] = 1;
  src.ats_reg_seg_map.ats_bottom_right_region_row_offset[0] = 0;
  // Derived values required by encoder assert
  src.ats_reg_seg_map.ats_bottom_right_region_column[0] = 0 + 1;
  src.ats_reg_seg_map.ats_bottom_right_region_row[0] = 0 + 0;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
  ASSERT_EQ(read, written);

  const AtlasSegmentInfo *dst = &pbi_->atlas_list[0][0];
  ASSERT_TRUE(dst->valid);
  EXPECT_EQ(dst->ats_reg_params.ats_uniform_spacing_flag, 0);
  EXPECT_EQ(dst->ats_reg_params.ats_column_width_minus_1[0], 639u);
  EXPECT_EQ(dst->ats_reg_params.ats_column_width_minus_1[1], 1279u);
  EXPECT_EQ(dst->ats_reg_params.ats_row_height_minus_1[0], 1079u);
  EXPECT_EQ(dst->ats_reg_seg_map.ats_single_region_per_atlas_segment_flag, 0);
  EXPECT_EQ(dst->ats_reg_seg_map.ats_bottom_right_region_column[0], 1ULL);
  EXPECT_EQ(dst->ats_reg_seg_map.ats_bottom_right_region_row[0], 0ULL);
}

TEST_F(AtlasTest, MultipleAtlasObus) {
  // Write first Atlas OBU (segment_id = 1)
  AtlasSegmentInfo src1;
  memset(&src1, 0, sizeof(src1));
  src1.valid = 1;
  src1.atlas_segment_id = 1;
  src1.atlas_segment_mode_idc = SINGLE_ATLAS;
  src1.ats_nominal_width_minus1 = 1919;
  src1.ats_nominal_height_minus1 = 1079;

  uint32_t w1 = write_atlas_obu(&src1, buf_);
  ASSERT_GT(w1, 0u);

  // Write second Atlas OBU (segment_id = 2) after the first
  AtlasSegmentInfo src2;
  memset(&src2, 0, sizeof(src2));
  src2.valid = 1;
  src2.atlas_segment_id = 2;
  src2.atlas_segment_mode_idc = SINGLE_ATLAS;
  src2.ats_nominal_width_minus1 = 639;
  src2.ats_nominal_height_minus1 = 479;

  uint32_t w2 = write_atlas_obu(&src2, buf_ + w1);
  ASSERT_GT(w2, 0u);

  // Read first
  struct avm_read_bit_buffer rb1 = { buf_, buf_ + w1, 0, nullptr,
                                     rb_error_handler };
  uint32_t r1 = av2_read_atlas_segment_info_obu(pbi_, 0, &rb1);
  ASSERT_EQ(r1, w1);

  // Read second
  struct avm_read_bit_buffer rb2 = { buf_ + w1, buf_ + w1 + w2, 0, nullptr,
                                     rb_error_handler };
  uint32_t r2 = av2_read_atlas_segment_info_obu(pbi_, 0, &rb2);
  ASSERT_EQ(r2, w2);

  EXPECT_EQ(pbi_->atlas_counter[0], 2);
  EXPECT_EQ(pbi_->atlas_list[0][0].atlas_segment_id, 1);
  EXPECT_EQ(pbi_->atlas_list[0][0].ats_nominal_width_minus1, 1919u);
  EXPECT_EQ(pbi_->atlas_list[0][1].atlas_segment_id, 2);
  EXPECT_EQ(pbi_->atlas_list[0][1].ats_nominal_width_minus1, 639u);
}

TEST_F(AtlasTest, MultistreamSegmentCountSweep) {
  const int seg_counts[] = { 1, 2, 4 };
  for (int si = 0; si < 3; si++) {
    int n = seg_counts[si];
    AtlasSegmentInfo src;
    memset(&src, 0, sizeof(src));
    src.valid = 1;
    src.atlas_segment_id = 1;
    src.atlas_segment_mode_idc = MULTISTREAM_ATLAS;

    AtlasBasicInfo basic;
    memset(&basic, 0, sizeof(basic));
    basic.ats_atlas_width = 1920 * n;
    basic.ats_atlas_height = 1080;
    basic.ats_num_atlas_segments_minus_1 = n - 1;
    for (int i = 0; i < n; i++) {
      basic.ats_input_stream_id[i] = i;
      basic.ats_segment_top_left_pos_x[i] = 1920 * i;
      basic.ats_segment_width[i] = 1920;
      basic.ats_segment_height[i] = 1080;
    }
    src.ats_basic_info = &basic;
    src.ats_basic_info_s = basic;

    memset(buf_, 0, sizeof(buf_));
    uint32_t written = write_atlas_obu(&src, buf_);
    ASSERT_GT(written, 0u) << "segments=" << n;

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                      rb_error_handler };
    uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
    ASSERT_EQ(read, written) << "segments=" << n;

    const AtlasBasicInfo *db = pbi_->atlas_list[0][0].ats_basic_info;
    ASSERT_NE(db, nullptr);
    EXPECT_EQ(db->ats_num_atlas_segments_minus_1, n - 1);
    for (int i = 0; i < n; i++) {
      EXPECT_EQ(db->ats_input_stream_id[i], i);
    }
  }
}

TEST_F(AtlasTest, BasicAtlasNoStreamId) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = BASIC_ATLAS;

  AtlasBasicInfo basic;
  memset(&basic, 0, sizeof(basic));
  basic.ats_stream_id_present = 0;
  basic.ats_atlas_width = 1920;
  basic.ats_atlas_height = 1080;
  basic.ats_num_atlas_segments_minus_1 = 0;
  basic.ats_segment_width[0] = 1920;
  basic.ats_segment_height[0] = 1080;
  src.ats_basic_info = &basic;
  src.ats_basic_info_s = basic;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
  ASSERT_EQ(read, written);
  EXPECT_EQ(pbi_->atlas_list[0][0].ats_basic_info->ats_stream_id_present, 0);
}

TEST_F(AtlasTest, MultistreamNoBackground) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = MULTISTREAM_ATLAS;

  AtlasBasicInfo basic;
  memset(&basic, 0, sizeof(basic));
  basic.ats_atlas_width = 1920;
  basic.ats_atlas_height = 1080;
  basic.ats_num_atlas_segments_minus_1 = 0;
  basic.ats_background_info_present_flag = 0;
  basic.ats_input_stream_id[0] = 0;
  basic.ats_segment_width[0] = 1920;
  basic.ats_segment_height[0] = 1080;
  src.ats_basic_info = &basic;
  src.ats_basic_info_s = basic;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
  ASSERT_EQ(read, written);
  EXPECT_EQ(
      pbi_->atlas_list[0][0].ats_basic_info->ats_background_info_present_flag,
      0);
}

TEST_F(AtlasTest, MultistreamAlphaNoAlpha) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = MULTISTREAM_ALPHA_ATLAS;

  AtlasBasicInfo basic;
  memset(&basic, 0, sizeof(basic));
  basic.ats_atlas_width = 1920;
  basic.ats_atlas_height = 1080;
  basic.ats_num_atlas_segments_minus_1 = 0;
  basic.ats_alpha_segments_present_flag = 0;
  basic.ats_input_stream_id[0] = 0;
  basic.ats_segment_width[0] = 1920;
  basic.ats_segment_height[0] = 1080;
  src.ats_basic_info = &basic;
  src.ats_basic_info_s = basic;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
  ASSERT_EQ(read, written);
  EXPECT_EQ(
      pbi_->atlas_list[0][0].ats_basic_info->ats_alpha_segments_present_flag,
      0);
}

TEST_F(AtlasTest, MultistreamAlphaWithBackground) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = MULTISTREAM_ALPHA_ATLAS;

  AtlasBasicInfo basic;
  memset(&basic, 0, sizeof(basic));
  basic.ats_atlas_width = 1920;
  basic.ats_atlas_height = 1080;
  basic.ats_num_atlas_segments_minus_1 = 0;
  basic.ats_alpha_segments_present_flag = 0;
  basic.ats_background_info_present_flag = 1;
  basic.ats_background_red_value = 255;
  basic.ats_background_green_value = 128;
  basic.ats_background_blue_value = 0;
  basic.ats_input_stream_id[0] = 0;
  basic.ats_segment_width[0] = 1920;
  basic.ats_segment_height[0] = 1080;
  src.ats_basic_info = &basic;
  src.ats_basic_info_s = basic;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
  ASSERT_EQ(read, written);

  const AtlasBasicInfo *db = pbi_->atlas_list[0][0].ats_basic_info;
  EXPECT_EQ(db->ats_background_info_present_flag, 1);
  EXPECT_EQ(db->ats_background_red_value, 255);
  EXPECT_EQ(db->ats_background_green_value, 128);
  EXPECT_EQ(db->ats_background_blue_value, 0);
}

// Covers num_region_rows >= 3 branch.
TEST_F(AtlasTest, EnhancedAtlasThreeRows) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = ENHANCED_ATLAS;

  // 1 column × 3 rows, uniform
  src.ats_reg_params.ats_num_region_columns_minus_1 = 0;
  src.ats_reg_params.ats_num_region_rows_minus_1 = 2;
  src.ats_reg_params.ats_uniform_spacing_flag = 1;
  src.ats_reg_params.ats_region_width_minus_1 = 1919;
  src.ats_reg_params.ats_region_height_minus_1 = 359;
  src.ats_reg_params.NumRegionsInAtlas = 3;

  src.ats_reg_seg_map.ats_single_region_per_atlas_segment_flag = 1;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
  ASSERT_EQ(read, written);

  const AtlasSegmentInfo *dst = &pbi_->atlas_list[0][0];
  EXPECT_EQ(dst->ats_reg_params.ats_num_region_rows_minus_1, 2);
  EXPECT_EQ(dst->ats_reg_params.NumRegionsInAtlas, 3);
  EXPECT_EQ(dst->ats_reg_seg_map.ats_num_atlas_segments_minus_1, 2);
}

TEST_F(AtlasTest, BasicAtlasSegmentCountSweep) {
  const int seg_counts[] = { 2, 4, 8 };
  for (int si = 0; si < 3; si++) {
    int n = seg_counts[si];
    AtlasSegmentInfo src;
    memset(&src, 0, sizeof(src));
    src.valid = 1;
    src.atlas_segment_id = 1;
    src.atlas_segment_mode_idc = BASIC_ATLAS;

    AtlasBasicInfo basic;
    memset(&basic, 0, sizeof(basic));
    basic.ats_stream_id_present = 1;
    basic.ats_atlas_width = 480 * n;
    basic.ats_atlas_height = 270;
    basic.ats_num_atlas_segments_minus_1 = n - 1;
    for (int i = 0; i < n; i++) {
      basic.ats_input_stream_id[i] = i;
      basic.ats_segment_top_left_pos_x[i] = 480 * i;
      basic.ats_segment_width[i] = 480;
      basic.ats_segment_height[i] = 270;
    }
    src.ats_basic_info = &basic;
    src.ats_basic_info_s = basic;

    memset(buf_, 0, sizeof(buf_));
    uint32_t written = write_atlas_obu(&src, buf_);
    ASSERT_GT(written, 0u) << "segments=" << n;

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                      rb_error_handler };
    uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
    ASSERT_EQ(read, written) << "segments=" << n;
    EXPECT_EQ(
        pbi_->atlas_list[0][0].ats_basic_info->ats_num_atlas_segments_minus_1,
        n - 1);
  }
}

TEST_F(AtlasTest, DimensionExtremes) {
  const uint32_t dims[] = { 0u, 1u, 65535u, static_cast<uint32_t>(INT_MAX),
                            UINT32_MAX - 1u };
  for (size_t di = 0; di < sizeof(dims) / sizeof(dims[0]); di++) {
    AtlasSegmentInfo src;
    memset(&src, 0, sizeof(src));
    src.valid = 1;
    src.atlas_segment_id = 1;
    src.atlas_segment_mode_idc = SINGLE_ATLAS;
    src.ats_nominal_width_minus1 = dims[di];
    src.ats_nominal_height_minus1 = dims[di];

    memset(buf_, 0, sizeof(buf_));
    uint32_t written = write_atlas_obu(&src, buf_);
    ASSERT_GT(written, 0u) << "dim=" << dims[di];

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                      rb_error_handler };
    uint32_t read = 0;
    ASSERT_EQ(read_atlas_with_setjmp(pbi_, 0, &rb, &read), AVM_CODEC_OK)
        << "dim=" << dims[di];
    ASSERT_EQ(read, written) << "dim=" << dims[di];
    EXPECT_EQ(pbi_->atlas_list[0][0].ats_nominal_width_minus1, dims[di]);
    EXPECT_EQ(pbi_->atlas_list[0][0].ats_nominal_height_minus1, dims[di]);
  }
}

TEST_F(AtlasTest, LabelSegmentIdRange) {
  const int ids[] = { 0, 127, 255 };
  for (int ii = 0; ii < 3; ii++) {
    AtlasSegmentInfo src;
    memset(&src, 0, sizeof(src));
    src.valid = 1;
    src.atlas_segment_id = 1;
    src.atlas_segment_mode_idc = SINGLE_ATLAS;
    src.ats_nominal_width_minus1 = 255;
    src.ats_nominal_height_minus1 = 255;
    src.ats_label_seg.ats_signalled_atlas_segment_ids_flag = 1;
    src.ats_label_seg.ats_atlas_segment_id[0] = ids[ii];

    memset(buf_, 0, sizeof(buf_));
    uint32_t written = write_atlas_obu(&src, buf_);
    ASSERT_GT(written, 0u) << "label_id=" << ids[ii];

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                      rb_error_handler };
    uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
    ASSERT_EQ(read, written) << "label_id=" << ids[ii];
    EXPECT_EQ(pbi_->atlas_list[0][0].ats_label_seg.ats_atlas_segment_id[0],
              ids[ii]);
  }
}

TEST_F(AtlasTest, EnhancedAtlas4x4) {
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = ENHANCED_ATLAS;

  src.ats_reg_params.ats_num_region_columns_minus_1 = 3;
  src.ats_reg_params.ats_num_region_rows_minus_1 = 3;
  src.ats_reg_params.ats_uniform_spacing_flag = 1;
  src.ats_reg_params.ats_region_width_minus_1 = 479;
  src.ats_reg_params.ats_region_height_minus_1 = 269;
  src.ats_reg_params.NumRegionsInAtlas = 16;
  src.ats_reg_seg_map.ats_single_region_per_atlas_segment_flag = 1;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t read = av2_read_atlas_segment_info_obu(pbi_, 0, &rb);
  ASSERT_EQ(read, written);
  EXPECT_EQ(pbi_->atlas_list[0][0].ats_reg_params.NumRegionsInAtlas, 16);
}

// Verifies uniform ENHANCED_ATLAS roundtrips max uvlc() region dimensions
// ((1 << 32) - 2) on a 64x64 grid and derives 64-bit AtlasWidth/AtlasHeight.
TEST_F(AtlasTest, EnhancedAtlasUniformSpecMaxUvlc) {
  const uint32_t kMaxUvlc = UINT32_MAX - 1u;
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = ENHANCED_ATLAS;

  // 64x64 uniform grid with max uvlc() region dimensions -> 64 * 2^32
  // AtlasWidth/AtlasHeight.
  src.ats_reg_params.ats_num_region_columns_minus_1 = MAX_ATLAS_REGIONS - 1;
  src.ats_reg_params.ats_num_region_rows_minus_1 = MAX_ATLAS_REGIONS - 1;
  src.ats_reg_params.ats_uniform_spacing_flag = 1;
  src.ats_reg_params.ats_region_width_minus_1 = kMaxUvlc;
  src.ats_reg_params.ats_region_height_minus_1 = kMaxUvlc;
  src.ats_reg_params.NumRegionsInAtlas = MAX_ATLAS_REGIONS * MAX_ATLAS_REGIONS;

  src.ats_reg_seg_map.ats_single_region_per_atlas_segment_flag = 0;
  src.ats_reg_seg_map.ats_num_atlas_segments_minus_1 = 0;
  src.ats_reg_seg_map.ats_top_left_region_column[0] = 0;
  src.ats_reg_seg_map.ats_top_left_region_row[0] = 0;
  src.ats_reg_seg_map.ats_bottom_right_region_column_offset[0] =
      MAX_ATLAS_REGIONS - 1;
  src.ats_reg_seg_map.ats_bottom_right_region_row_offset[0] =
      MAX_ATLAS_REGIONS - 1;
  src.ats_reg_seg_map.ats_bottom_right_region_column[0] = MAX_ATLAS_REGIONS - 1;
  src.ats_reg_seg_map.ats_bottom_right_region_row[0] = MAX_ATLAS_REGIONS - 1;

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t read = 0;
  ASSERT_EQ(read_atlas_with_setjmp(pbi_, 0, &rb, &read), AVM_CODEC_OK);
  ASSERT_EQ(read, written);

  const AtlasRegionInfo &reg = pbi_->atlas_list[0][0].ats_reg_params;
  EXPECT_EQ(reg.ats_region_width_minus_1, kMaxUvlc);
  EXPECT_EQ(reg.ats_region_height_minus_1, kMaxUvlc);
  const uint64_t expected_dim =
      static_cast<uint64_t>(MAX_ATLAS_REGIONS) * (uint64_t{ kMaxUvlc } + 1ULL);
  EXPECT_EQ(reg.AtlasWidth, expected_dim);
  EXPECT_EQ(reg.AtlasHeight, expected_dim);
}

// Verifies non-uniform ENHANCED_ATLAS and region-to-segment mapping roundtrip
// max uvlc() values and derive 64-bit atlas dimensions and region coordinates.
TEST_F(AtlasTest, EnhancedAtlasNonUniformAndMappingSpecMaxUvlc) {
  const uint32_t kMaxUvlc = UINT32_MAX - 1u;
  AtlasSegmentInfo src;
  memset(&src, 0, sizeof(src));
  src.valid = 1;
  src.atlas_segment_id = 1;
  src.atlas_segment_mode_idc = ENHANCED_ATLAS;

  // 2x2 non-uniform grid with max uvlc() column widths and row heights.
  src.ats_reg_params.ats_num_region_columns_minus_1 = 1;
  src.ats_reg_params.ats_num_region_rows_minus_1 = 1;
  src.ats_reg_params.ats_uniform_spacing_flag = 0;
  src.ats_reg_params.ats_column_width_minus_1[0] = kMaxUvlc;
  src.ats_reg_params.ats_column_width_minus_1[1] = kMaxUvlc;
  src.ats_reg_params.ats_row_height_minus_1[0] = kMaxUvlc;
  src.ats_reg_params.ats_row_height_minus_1[1] = kMaxUvlc;
  src.ats_reg_params.NumRegionsInAtlas = 4;

  // Multi-region mapping with max uvlc() top-left and offset coordinates.
  src.ats_reg_seg_map.ats_single_region_per_atlas_segment_flag = 0;
  src.ats_reg_seg_map.ats_num_atlas_segments_minus_1 = 0;
  src.ats_reg_seg_map.ats_top_left_region_column[0] = kMaxUvlc;
  src.ats_reg_seg_map.ats_top_left_region_row[0] = kMaxUvlc;
  src.ats_reg_seg_map.ats_bottom_right_region_column_offset[0] = kMaxUvlc;
  src.ats_reg_seg_map.ats_bottom_right_region_row_offset[0] = kMaxUvlc;
  src.ats_reg_seg_map.ats_bottom_right_region_column[0] =
      2ULL * uint64_t{ kMaxUvlc };
  src.ats_reg_seg_map.ats_bottom_right_region_row[0] =
      2ULL * uint64_t{ kMaxUvlc };

  uint32_t written = write_atlas_obu(&src, buf_);
  ASSERT_GT(written, 0u);

  struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                    rb_error_handler };
  uint32_t read = 0;
  ASSERT_EQ(read_atlas_with_setjmp(pbi_, 0, &rb, &read), AVM_CODEC_OK);
  ASSERT_EQ(read, written);

  const AtlasRegionInfo &reg = pbi_->atlas_list[0][0].ats_reg_params;
  EXPECT_EQ(reg.ats_column_width_minus_1[0], kMaxUvlc);
  EXPECT_EQ(reg.ats_column_width_minus_1[1], kMaxUvlc);
  EXPECT_EQ(reg.ats_row_height_minus_1[0], kMaxUvlc);
  EXPECT_EQ(reg.ats_row_height_minus_1[1], kMaxUvlc);
  const uint64_t expected_dim = 2ULL * (uint64_t{ kMaxUvlc } + 1ULL);
  EXPECT_EQ(reg.AtlasWidth, expected_dim);
  EXPECT_EQ(reg.AtlasHeight, expected_dim);

  const AtlasRegionToSegmentMapping &map =
      pbi_->atlas_list[0][0].ats_reg_seg_map;
  EXPECT_EQ(map.ats_top_left_region_column[0], kMaxUvlc);
  EXPECT_EQ(map.ats_top_left_region_row[0], kMaxUvlc);
  EXPECT_EQ(map.ats_bottom_right_region_column_offset[0], kMaxUvlc);
  EXPECT_EQ(map.ats_bottom_right_region_row_offset[0], kMaxUvlc);
  EXPECT_EQ(map.ats_bottom_right_region_column[0], 2ULL * uint64_t{ kMaxUvlc });
  EXPECT_EQ(map.ats_bottom_right_region_row[0], 2ULL * uint64_t{ kMaxUvlc });
}

// Verifies BASIC_ATLAS, MULTISTREAM_ATLAS, and MULTISTREAM_ALPHA_ATLAS
// roundtrip max uvlc() atlas and segment dimensions/positions.
TEST_F(AtlasTest, BasicAndMultistreamSpecMaxUvlc) {
  const uint32_t kMaxUvlc = UINT32_MAX - 1u;
  const struct {
    int mode;
    int xlayer_id;
  } cases[] = {
    { BASIC_ATLAS, 0 },
    { MULTISTREAM_ATLAS, GLOBAL_XLAYER_ID },
    { MULTISTREAM_ALPHA_ATLAS, GLOBAL_XLAYER_ID },
  };

  for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ci++) {
    AtlasSegmentInfo src;
    memset(&src, 0, sizeof(src));
    src.valid = 1;
    src.atlas_segment_id = 1;
    src.atlas_segment_mode_idc = cases[ci].mode;

    AtlasBasicInfo basic;
    memset(&basic, 0, sizeof(basic));
    basic.ats_stream_id_present = 1;
    basic.ats_atlas_width = kMaxUvlc;
    basic.ats_atlas_height = kMaxUvlc;
    basic.ats_num_atlas_segments_minus_1 = 0;
    basic.ats_input_stream_id[0] = 0;
    basic.ats_segment_top_left_pos_x[0] = kMaxUvlc;
    basic.ats_segment_top_left_pos_y[0] = kMaxUvlc;
    basic.ats_segment_width[0] = kMaxUvlc;
    basic.ats_segment_height[0] = kMaxUvlc;
    src.ats_basic_info = &basic;
    src.ats_basic_info_s = basic;

    memset(buf_, 0, sizeof(buf_));
    uint32_t written = write_atlas_obu(&src, buf_);
    ASSERT_GT(written, 0u) << "mode=" << cases[ci].mode;

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + written, 0, nullptr,
                                      rb_error_handler };
    uint32_t read = 0;
    ASSERT_EQ(read_atlas_with_setjmp(pbi_, cases[ci].xlayer_id, &rb, &read),
              AVM_CODEC_OK)
        << "mode=" << cases[ci].mode;
    ASSERT_EQ(read, written) << "mode=" << cases[ci].mode;

    const AtlasBasicInfo *db =
        pbi_->atlas_list[cases[ci].xlayer_id][0].ats_basic_info;
    ASSERT_NE(db, nullptr);
    EXPECT_EQ(db->ats_atlas_width, kMaxUvlc);
    EXPECT_EQ(db->ats_atlas_height, kMaxUvlc);
    EXPECT_EQ(db->AtlasWidth, kMaxUvlc);
    EXPECT_EQ(db->AtlasHeight, kMaxUvlc);
    EXPECT_EQ(db->ats_segment_top_left_pos_x[0], kMaxUvlc);
    EXPECT_EQ(db->ats_segment_top_left_pos_y[0], kMaxUvlc);
    EXPECT_EQ(db->ats_segment_width[0], kMaxUvlc);
    EXPECT_EQ(db->ats_segment_height[0], kMaxUvlc);
  }
}

// Verifies spec-bounded UVLC elements (mode_idc, region counts, segment
// counts) still reject out-of-range unsigned values including >= 0x80000000.
TEST_F(AtlasTest, OutOfRangeBoundedUvlcRejected) {
  const uint32_t kHighBitValue = 0x80000000u;

  auto pad_trailing = [](struct avm_write_bit_buffer *wb) {
    avm_wb_write_bit(wb, 0);  // ats_extension_present_flag
    avm_wb_write_bit(wb, 1);  // trailing stop bit
    int pad = (8 - wb->bit_offset % 8) % 8;
    if (pad > 0) avm_wb_write_literal(wb, 0, pad);
  };

  // Invalid atlas_segment_mode_idc (5 and >= 0x80000000u).
  const uint32_t bad_modes[] = { ATLAS_TYPES, kHighBitValue };
  for (size_t mi = 0; mi < sizeof(bad_modes) / sizeof(bad_modes[0]); mi++) {
    memset(buf_, 0, sizeof(buf_));
    struct avm_write_bit_buffer wb = { buf_, 0 };
    avm_wb_write_literal(&wb, 1, ATLAS_SEG_ID_BITS);
    avm_wb_write_uvlc(&wb, bad_modes[mi]);
    pad_trailing(&wb);

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + avm_wb_bytes_written(&wb), 0,
                                      nullptr, rb_error_handler };
    uint32_t read = 0;
    EXPECT_EQ(read_atlas_with_setjmp(pbi_, 0, &rb, &read), AVM_CODEC_ERROR)
        << "mode_idc=" << bad_modes[mi];
  }

  // Invalid ats_num_region_columns_minus_1 (>= 0x80000000u).
  {
    memset(buf_, 0, sizeof(buf_));
    struct avm_write_bit_buffer wb = { buf_, 0 };
    avm_wb_write_literal(&wb, 1, ATLAS_SEG_ID_BITS);
    avm_wb_write_uvlc(&wb, ENHANCED_ATLAS);
    avm_wb_write_uvlc(&wb, kHighBitValue);  // ats_num_region_columns_minus_1
    pad_trailing(&wb);

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + avm_wb_bytes_written(&wb), 0,
                                      nullptr, rb_error_handler };
    uint32_t read = 0;
    EXPECT_EQ(read_atlas_with_setjmp(pbi_, 0, &rb, &read),
              AVM_CODEC_UNSUP_BITSTREAM);
  }

  // Invalid ats_num_region_rows_minus_1 (>= 0x80000000u).
  {
    memset(buf_, 0, sizeof(buf_));
    struct avm_write_bit_buffer wb = { buf_, 0 };
    avm_wb_write_literal(&wb, 1, ATLAS_SEG_ID_BITS);
    avm_wb_write_uvlc(&wb, ENHANCED_ATLAS);
    avm_wb_write_uvlc(&wb, 0);              // ats_num_region_columns_minus_1
    avm_wb_write_uvlc(&wb, kHighBitValue);  // ats_num_region_rows_minus_1
    pad_trailing(&wb);

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + avm_wb_bytes_written(&wb), 0,
                                      nullptr, rb_error_handler };
    uint32_t read = 0;
    EXPECT_EQ(read_atlas_with_setjmp(pbi_, 0, &rb, &read),
              AVM_CODEC_UNSUP_BITSTREAM);
  }

  // Invalid ats_num_atlas_segments_minus_1 (>= 0x80000000u) in ENHANCED_ATLAS.
  {
    memset(buf_, 0, sizeof(buf_));
    struct avm_write_bit_buffer wb = { buf_, 0 };
    avm_wb_write_literal(&wb, 1, ATLAS_SEG_ID_BITS);
    avm_wb_write_uvlc(&wb, ENHANCED_ATLAS);
    avm_wb_write_uvlc(&wb, 0);              // columns_minus_1
    avm_wb_write_uvlc(&wb, 0);              // rows_minus_1
    avm_wb_write_bit(&wb, 1);               // uniform_spacing_flag
    avm_wb_write_uvlc(&wb, 15);             // region_width_minus_1
    avm_wb_write_uvlc(&wb, 15);             // region_height_minus_1
    avm_wb_write_bit(&wb, 0);               // single_region_per_atlas_segment
    avm_wb_write_uvlc(&wb, kHighBitValue);  // ats_num_atlas_segments_minus_1
    pad_trailing(&wb);

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + avm_wb_bytes_written(&wb), 0,
                                      nullptr, rb_error_handler };
    uint32_t read = 0;
    EXPECT_EQ(read_atlas_with_setjmp(pbi_, 0, &rb, &read),
              AVM_CODEC_UNSUP_BITSTREAM);
  }

  // Invalid ats_num_atlas_segments_minus_1 (>= 0x80000000u) in BASIC_ATLAS,
  // MULTISTREAM_ATLAS, and MULTISTREAM_ALPHA_ATLAS.
  const struct {
    int mode;
    int xlayer_id;
  } seg_modes[] = {
    { BASIC_ATLAS, 0 },
    { MULTISTREAM_ATLAS, GLOBAL_XLAYER_ID },
    { MULTISTREAM_ALPHA_ATLAS, GLOBAL_XLAYER_ID },
  };
  for (size_t si = 0; si < sizeof(seg_modes) / sizeof(seg_modes[0]); si++) {
    memset(buf_, 0, sizeof(buf_));
    struct avm_write_bit_buffer wb = { buf_, 0 };
    avm_wb_write_literal(&wb, 1, ATLAS_SEG_ID_BITS);
    avm_wb_write_uvlc(&wb, seg_modes[si].mode);
    if (seg_modes[si].mode == BASIC_ATLAS) {
      avm_wb_write_bit(&wb, 0);  // ats_stream_id_present
    }
    avm_wb_write_uvlc(&wb, 1920);           // ats_atlas_width
    avm_wb_write_uvlc(&wb, 1080);           // ats_atlas_height
    avm_wb_write_uvlc(&wb, kHighBitValue);  // ats_num_atlas_segments_minus_1
    pad_trailing(&wb);

    memset(pbi_, 0, sizeof(*pbi_));
    struct avm_read_bit_buffer rb = { buf_, buf_ + avm_wb_bytes_written(&wb), 0,
                                      nullptr, rb_error_handler };
    uint32_t read = 0;
    EXPECT_EQ(read_atlas_with_setjmp(pbi_, seg_modes[si].xlayer_id, &rb, &read),
              AVM_CODEC_UNSUP_BITSTREAM)
        << "mode=" << seg_modes[si].mode;
  }
}

// The atlas OBU that the TU assembler writes from an xlayer config is read back
// by the decoder with the values of the config. (The assembler used to write
// the multistream atlas with the layout of the Basic atlas.)
TEST_F(AtlasTest, TuAssemblerMultistreamAtlasIsReadByDecoder) {
  MultiXLayerConfig cfg;
  xlayer_config_init(&cfg);
  cfg.num_xlayers = 2;
  const int ids[2] = { 3, 6 };  // stream ids that differ from segment indices
  for (int i = 0; i < 2; i++) {
    cfg.xlayers[i].xlayer_id = ids[i];
    cfg.xlayers[i].width = 480;
    cfg.xlayers[i].height = 270;
  }
  cfg.enable_atlas = 1;
  cfg.atlas_mode = MULTISTREAM_ATLAS;

  TUAssembler ta;
  ASSERT_EQ(tu_assembler_init(&ta, &cfg), 0);
  ASSERT_EQ(tu_assembler_write_atlas(&ta), 0);

  uint64_t obu_size = 0;
  size_t length_field_size = 0;
  ASSERT_EQ(avm_uleb_decode(ta.buffer, ta.size, &obu_size, &length_field_size),
            0);
  const size_t header_size = 2;  // OBU header with extension
  const uint8_t *payload = ta.buffer + length_field_size + header_size;
  struct avm_read_bit_buffer rb = { payload, payload + obu_size - header_size,
                                    0, nullptr, rb_error_handler };
  av2_read_atlas_segment_info_obu(pbi_, GLOBAL_XLAYER_ID, &rb);

  const AtlasSegmentInfo *dst = &pbi_->atlas_list[GLOBAL_XLAYER_ID][0];
  ASSERT_TRUE(dst->valid);
  EXPECT_EQ(dst->atlas_segment_mode_idc, MULTISTREAM_ATLAS);
  const AtlasBasicInfo *db = dst->ats_basic_info;
  ASSERT_NE(db, nullptr);
  EXPECT_EQ(db->ats_atlas_width, 960);
  EXPECT_EQ(db->ats_atlas_height, 270);
  EXPECT_EQ(db->ats_num_atlas_segments_minus_1, 1);
  EXPECT_EQ(db->ats_input_stream_id[0], 3);
  EXPECT_EQ(db->ats_input_stream_id[1], 6);
  EXPECT_EQ(db->ats_segment_top_left_pos_x[0], 0);
  EXPECT_EQ(db->ats_segment_top_left_pos_x[1], 480);
  EXPECT_EQ(db->ats_segment_width[1], 480);
  EXPECT_EQ(db->ats_segment_height[1], 270);
  tu_assembler_free(&ta);
}

// Reads the atlas OBU written by the TU assembler with the decoder's reader.
static void ReadAssemblerAtlas(AV2Decoder *pbi, const TUAssembler &ta) {
  uint64_t obu_size = 0;
  size_t length_field_size = 0;
  ASSERT_EQ(avm_uleb_decode(ta.buffer, ta.size, &obu_size, &length_field_size),
            0);
  const size_t header_size = 2;  // OBU header with extension
  const uint8_t *payload = ta.buffer + length_field_size + header_size;
  struct avm_read_bit_buffer rb = { payload, payload + obu_size - header_size,
                                    0, nullptr, rb_error_handler };
  av2_read_atlas_segment_info_obu(pbi, GLOBAL_XLAYER_ID, &rb);
}

static void SetXLayer(MultiXLayerConfig *cfg, int i, int id, int w, int h) {
  cfg->xlayers[i].xlayer_id = id;
  cfg->xlayers[i].width = w;
  cfg->xlayers[i].height = h;
  snprintf(cfg->xlayers[i].input_filename, PATH_MAX, "x%d.raw", id);
}

// MULTISTREAM_ALPHA_ATLAS: an alpha xlayer (alpha_for) is written as the
// segment just before its texture, flagged as alpha, with the position and
// size of the texture, even when it is listed after the texture in the config.
TEST_F(AtlasTest, TuAssemblerAlphaAtlasPairsAlphaBeforeTexture) {
  MultiXLayerConfig cfg;
  xlayer_config_init(&cfg);
  cfg.num_xlayers = 2;
  SetXLayer(&cfg, 0, 0, 360, 480);  // texture
  SetXLayer(&cfg, 1, 1, 360, 480);  // alpha of xlayer 0
  cfg.xlayers[1].layer_type = AUX_LAYER;
  cfg.xlayers[1].auxiliary_type = LCR_ALPHA_AUX;
  cfg.xlayers[1].alpha_for = 0;
  cfg.enable_atlas = 1;
  cfg.atlas_mode = MULTISTREAM_ALPHA_ATLAS;
  ASSERT_EQ(validate_multi_xlayer_config(&cfg), 0);

  TUAssembler ta;
  ASSERT_EQ(tu_assembler_init(&ta, &cfg), 0);
  ASSERT_EQ(tu_assembler_write_atlas(&ta), 0);
  ReadAssemblerAtlas(pbi_, ta);
  tu_assembler_free(&ta);

  const AtlasSegmentInfo *dst = &pbi_->atlas_list[GLOBAL_XLAYER_ID][0];
  ASSERT_TRUE(dst->valid);
  EXPECT_EQ(dst->atlas_segment_mode_idc, MULTISTREAM_ALPHA_ATLAS);
  const AtlasBasicInfo *db = dst->ats_basic_info;
  ASSERT_NE(db, nullptr);
  EXPECT_EQ(db->ats_atlas_width, 360);  // the alpha is not placed on its own
  EXPECT_EQ(db->ats_atlas_height, 480);
  EXPECT_EQ(db->ats_num_atlas_segments_minus_1, 1);
  EXPECT_EQ(db->ats_alpha_segments_present_flag, 1);
  EXPECT_EQ(db->ats_input_stream_id[0], 1);  // alpha first
  EXPECT_EQ(db->ats_alpha_segment_flag[0], 1);
  EXPECT_EQ(db->ats_input_stream_id[1], 0);  // then its texture (last: no flag)
  for (int k = 0; k < 2; k++) {
    EXPECT_EQ(db->ats_segment_top_left_pos_x[k], 0);
    EXPECT_EQ(db->ats_segment_top_left_pos_y[k], 0);
    EXPECT_EQ(db->ats_segment_width[k], 360);
    EXPECT_EQ(db->ats_segment_height[k], 480);
  }
}

// Two textures with an alpha each, in a different order in the config.
TEST_F(AtlasTest, TuAssemblerAlphaAtlasTwoPairs) {
  MultiXLayerConfig cfg;
  xlayer_config_init(&cfg);
  cfg.num_xlayers = 4;
  SetXLayer(&cfg, 0, 2, 200, 100);  // texture B
  SetXLayer(&cfg, 1, 5, 300, 100);  // alpha of texture A (xlayer 7)
  SetXLayer(&cfg, 2, 7, 300, 100);  // texture A
  SetXLayer(&cfg, 3, 9, 200, 100);  // alpha of texture B (xlayer 2)
  for (int i : { 1, 3 }) {
    cfg.xlayers[i].layer_type = AUX_LAYER;
    cfg.xlayers[i].auxiliary_type = LCR_ALPHA_AUX;
  }
  cfg.xlayers[1].alpha_for = 7;
  cfg.xlayers[3].alpha_for = 2;
  cfg.enable_atlas = 1;
  cfg.atlas_mode = MULTISTREAM_ALPHA_ATLAS;
  ASSERT_EQ(validate_multi_xlayer_config(&cfg), 0);

  TUAssembler ta;
  ASSERT_EQ(tu_assembler_init(&ta, &cfg), 0);
  ASSERT_EQ(tu_assembler_write_atlas(&ta), 0);
  ReadAssemblerAtlas(pbi_, ta);
  tu_assembler_free(&ta);

  const AtlasBasicInfo *db =
      pbi_->atlas_list[GLOBAL_XLAYER_ID][0].ats_basic_info;
  ASSERT_NE(db, nullptr);
  EXPECT_EQ(db->ats_num_atlas_segments_minus_1, 3);
  // Segments follow the textures in config order: [alpha, texture] pairs.
  const int stream_id[4] = { 9, 2, 5, 7 };
  const int alpha[4] = { 1, 0, 1, 0 };
  const int pos_x[4] = { 0, 0, 200, 200 };  // texture B at 0, texture A at 200
  const int width[4] = { 200, 200, 300, 300 };
  for (int k = 0; k < 4; k++) {
    EXPECT_EQ(db->ats_input_stream_id[k], stream_id[k]) << "segment " << k;
    if (k < 3) EXPECT_EQ(db->ats_alpha_segment_flag[k], alpha[k]) << k;
    EXPECT_EQ(db->ats_segment_top_left_pos_x[k], pos_x[k]) << "segment " << k;
    EXPECT_EQ(db->ats_segment_width[k], width[k]) << "segment " << k;
  }
  EXPECT_EQ(db->ats_atlas_width, 500);
  EXPECT_EQ(db->ats_atlas_height, 100);
}

// AV2D_SET_MSDO_ATLAS_ID takes an atlas_segment_id: 0 to 7 are accepted, any
// other value is rejected.
TEST(MsdoAtlasIdTest, ControlRange) {
  avm_codec_ctx_t dec;
  ASSERT_EQ(AVM_CODEC_OK,
            avm_codec_dec_init(&dec, avm_codec_av2_dx(), NULL, 0));
  for (unsigned int id = 0; id < 8; id++)
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&dec, AV2D_SET_MSDO_ATLAS_ID, id))
        << "id " << id;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM,
            avm_codec_control(&dec, AV2D_SET_MSDO_ATLAS_ID, 8u));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM,
            avm_codec_control(&dec, AV2D_SET_MSDO_ATLAS_ID, 255u));
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_destroy(&dec));
}

// With no OBU decoded yet there is no MSDO and no atlas, whatever the atlas id
// asked for: AV2D_GET_ATLAS_INFO fails and reports no atlas.
TEST(MsdoAtlasIdTest, NoAtlasBeforeAnyObu) {
  avm_codec_ctx_t dec;
  ASSERT_EQ(AVM_CODEC_OK,
            avm_codec_dec_init(&dec, avm_codec_av2_dx(), NULL, 0));
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_control(&dec, AV2D_SET_MSDO_ATLAS_ID, 3u));
  avm_atlas_info_t info;
  memset(&info, 0, sizeof(info));
  info.xlayer_id = -1;
  EXPECT_NE(AVM_CODEC_OK, avm_codec_control(&dec, AV2D_GET_ATLAS_INFO, &info));
  EXPECT_EQ(info.atlas_segment_id, -1);
  EXPECT_EQ(info.atlas_segment_mode_idc, -1);
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_destroy(&dec));
}

}  // namespace
