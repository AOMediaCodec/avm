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

// Alpha information metadata (METADATA_TYPE_ALPHA_INFORMATION): payload
// syntax, and the path through the encoder and the decoder.

#include <cstring>
#include <string>
#include <vector>

#include "avm/avm_decoder.h"
#include "avm/avm_encoder.h"
#include "avm/avm_image.h"
#include "avm/avmcx.h"
#include "avm/avmdx.h"
#include "avm/internal/avm_image_internal.h"
#include "config/avm_config.h"
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

namespace {

TEST(AlphaInformation, TypeValue) {
  EXPECT_EQ(static_cast<int>(OBU_METADATA_TYPE_ALPHA_INFORMATION), 11);
}

TEST(AlphaInformation, SimplePremultipliedIsOneByte0x30) {
  avm_metadata_alpha_information_t info;
  memset(&info, 0, sizeof(info));
  info.alpha_use_idc = AVM_ALPHA_PREMULTIPLIED;
  info.alpha_simple_flag = 1;
  uint8_t buf[16];
  size_t sz = 0;
  ASSERT_EQ(avm_alpha_information_write(&info, buf, &sz), 0);
  ASSERT_EQ(sz, 1u);
  EXPECT_EQ(buf[0], 0x30);

  avm_metadata_alpha_information_t out;
  ASSERT_EQ(avm_alpha_information_parse(buf, sz, 10, &out), 0);
  EXPECT_EQ(out.alpha_use_idc, AVM_ALPHA_PREMULTIPLIED);
  EXPECT_EQ(out.alpha_simple_flag, 1);
  EXPECT_EQ(out.alpha_transparent_value, 0u);
  EXPECT_EQ(out.alpha_opaque_value, 1023u);  // inferred from the bit depth
}

TEST(AlphaInformation, FullSyntaxRoundTrip) {
  avm_metadata_alpha_information_t info;
  memset(&info, 0, sizeof(info));
  info.alpha_use_idc = AVM_ALPHA_STRAIGHT;
  info.alpha_simple_flag = 0;
  info.alpha_value_length = 10;
  info.alpha_bitdepth_msb_align_flag = 1;
  info.alpha_clip_idc = 2;
  info.alpha_incr_flag = 0;
  info.alpha_transparent_value = 64;
  info.alpha_opaque_value = 940;
  info.native_color_domain_flag = 1;
  info.color_range = 1;
  info.color_primaries = 1;
  info.transfer_characteristics = 13;
  info.matrix_coefficients = 0;
  uint8_t buf[16];
  size_t sz = 0;
  ASSERT_EQ(avm_alpha_information_write(&info, buf, &sz), 0);
  // 3 + 1 + 5 + 1 + 2 + 1 + 10 + 10 + 1 + 1 + 24 = 59 bits
  EXPECT_EQ(sz, 8u);
  EXPECT_EQ(buf[7] & 0x1F, 0);  // the remaining bits are zero
  avm_metadata_alpha_information_t out;
  ASSERT_EQ(avm_alpha_information_parse(buf, sz, 0, &out), 0);
  EXPECT_EQ(memcmp(&info, &out, sizeof(info)), 0);

  // without the native color domain: 35 bits
  info.native_color_domain_flag = 0;
  info.color_range = info.color_primaries = info.transfer_characteristics = 0;
  ASSERT_EQ(avm_alpha_information_write(&info, buf, &sz), 0);
  EXPECT_EQ(sz, 5u);
  ASSERT_EQ(avm_alpha_information_parse(buf, sz, 0, &out), 0);
  EXPECT_EQ(memcmp(&info, &out, sizeof(info)), 0);

  // 32 bit values
  info.alpha_value_length = 32;
  info.alpha_transparent_value = 0;
  info.alpha_opaque_value = 0xFFFFFFFFu;
  ASSERT_EQ(avm_alpha_information_write(&info, buf, &sz), 0);
  ASSERT_EQ(avm_alpha_information_parse(buf, sz, 0, &out), 0);
  EXPECT_EQ(out.alpha_opaque_value, 0xFFFFFFFFu);
}

TEST(AlphaInformation, ReservedUseIsIgnoredAndShortPayloadIsAnError) {
  avm_metadata_alpha_information_t out;
  const uint8_t reserved[] = { 0x70 };  // ai_alpha_use_idc = 3
  EXPECT_EQ(avm_alpha_information_parse(reserved, 1, 8, &out), 1);
  EXPECT_EQ(out.alpha_use_idc, 3);
  const uint8_t truncated[] = { 0x20 };  // simple_flag 0: more elements follow
  EXPECT_EQ(avm_alpha_information_parse(truncated, 1, 8, &out), -1);
  EXPECT_EQ(avm_alpha_information_parse(truncated, 0, 8, &out), -1);
  EXPECT_EQ(avm_alpha_information_parse(nullptr, 1, 8, &out), -1);
}

TEST(AlphaInformation, WriteRejectsValuesThatCannotBeCoded) {
  avm_metadata_alpha_information_t info;
  memset(&info, 0, sizeof(info));
  uint8_t buf[16];
  size_t sz;
  info.alpha_use_idc = 3;  // reserved
  info.alpha_simple_flag = 1;
  EXPECT_EQ(avm_alpha_information_write(&info, buf, &sz), -1);
  info.alpha_use_idc = AVM_ALPHA_STRAIGHT;
  info.alpha_simple_flag = 0;
  info.alpha_value_length = 0;
  EXPECT_EQ(avm_alpha_information_write(&info, buf, &sz), -1);
  info.alpha_value_length = 8;
  info.alpha_opaque_value = 256;  // does not fit in 8 bits
  EXPECT_EQ(avm_alpha_information_write(&info, buf, &sz), -1);
  info.alpha_opaque_value = 255;
  info.alpha_clip_idc = 3;  // reserved
  EXPECT_EQ(avm_alpha_information_write(&info, buf, &sz), -1);
  info.alpha_clip_idc = 2;
  EXPECT_EQ(avm_alpha_information_write(&info, buf, &sz), 0);
}

#if CONFIG_AV2_ENCODER && CONFIG_AV2_DECODER

// The alpha information of the encoder configuration: premultiplied alpha with
// explicit 10 bit values.
static avm_metadata_alpha_information_t TestAlphaInfo() {
  avm_metadata_alpha_information_t info;
  memset(&info, 0, sizeof(info));
  info.alpha_use_idc = AVM_ALPHA_PREMULTIPLIED;
  info.alpha_simple_flag = 0;
  info.alpha_value_length = 10;
  info.alpha_clip_idc = 2;
  info.alpha_transparent_value = 64;
  info.alpha_opaque_value = 940;
  return info;
}

struct EncodeParams {
  bool use_short_metadata = false;
  bool suffix = false;
  int persistence = AVM_GLOBAL_PERSISTENCE;
  bool every_frame = false;
  // Attach an alpha information unit with other values to every source frame.
  // The encoder ignores it, the unit of the configuration is written.
  bool attach_other_unit = false;
  // false: the values are set with AV2E_SET_ALPHA_INFORMATION, true: with the
  // alpha-* options (name, value).
  bool use_options = false;
};

// What the decoder returns for one decoded frame.
struct DecodedAlpha {
  int valid = 0;
  int persistence = 0;
  avm_metadata_alpha_information_t info;
  size_t num_metadata = 0;  // alpha units in the image metadata
  std::vector<uint8_t> payload;
  int metadata_layer_idc = 0;
  int metadata_persistence_idc = 0;
  int metadata_necessity_idc = 0;
  int metadata_is_suffix = 0;
};

static void EncodeFrames(const EncodeParams &p,
                         std::vector<std::vector<uint8_t>> *tus) {
  constexpr int kWidth = 64, kHeight = 64;
  static unsigned char buffer[kWidth * kHeight * 3 / 2] = { 0 };
  avm_image_t img;
  ASSERT_EQ(&img,
            avm_img_wrap(&img, AVM_IMG_FMT_I420, kWidth, kHeight, 1, buffer));

  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_config_default(iface, &cfg, 0));
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_lag_in_frames = 0;
  cfg.g_threads = 1;
  cfg.use_short_metadata = p.use_short_metadata;
  avm_codec_ctx_t enc;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AVME_SET_CPUUSED, 9));

  avm_metadata_alpha_information_t info = TestAlphaInfo();
  if (p.use_options) {
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc, "alpha-info", "1"));
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc, "alpha-use-idc", "1"));
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc, "alpha-simple", "0"));
    EXPECT_EQ(AVM_CODEC_OK,
              avm_codec_set_option(&enc, "alpha-value-length", "10"));
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc, "alpha-clip-idc", "2"));
    EXPECT_EQ(AVM_CODEC_OK,
              avm_codec_set_option(&enc, "alpha-transparent", "64"));
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc, "alpha-opaque", "940"));
  } else {
    ASSERT_EQ(AVM_CODEC_OK,
              avm_codec_control(&enc, AV2E_SET_ALPHA_INFORMATION, &info));
  }
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc, "alpha-info-suffix",
                                               p.suffix ? "1" : "0"));
  const std::string persistence = std::to_string(p.persistence);
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc, "alpha-info-persistence",
                                               persistence.c_str()));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc, "alpha-info-interval",
                                               p.every_frame ? "1" : "0"));

  auto collect = [&]() {
    avm_codec_iter_t it = nullptr;
    while (const avm_codec_cx_pkt_t *pkt = avm_codec_get_cx_data(&enc, &it)) {
      if (pkt->kind != AVM_CODEC_CX_FRAME_PKT) continue;
      const uint8_t *d = static_cast<const uint8_t *>(pkt->data.frame.buf);
      tus->emplace_back(d, d + pkt->data.frame.sz);
    }
  };
  for (int f = 0; f < 3; f++) {
    if (p.attach_other_unit) {
      avm_metadata_alpha_information_t other;
      memset(&other, 0, sizeof(other));
      other.alpha_use_idc = AVM_ALPHA_STRAIGHT;
      other.alpha_simple_flag = 1;
      uint8_t payload[16];
      size_t payload_sz = 0;
      ASSERT_EQ(avm_alpha_information_write(&other, payload, &payload_sz), 0);
      if (img.metadata) avm_img_remove_metadata(&img);
      ASSERT_EQ(0,
                avm_img_add_metadata(&img, OBU_METADATA_TYPE_ALPHA_INFORMATION,
                                     payload, payload_sz, AVM_MIF_ANY_FRAME));
    }
    ASSERT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, &img, f, 1, 0));
    collect();
  }
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, nullptr, 0, 0, 0));
  collect();
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
  if (img.metadata) avm_img_metadata_array_free(img.metadata);
  ASSERT_GE(tus->size(), 3u);
}

static void DecodeAndQuery(const std::vector<std::vector<uint8_t>> &tus,
                           std::vector<DecodedAlpha> *result) {
  avm_codec_ctx_t dec;
  ASSERT_EQ(AVM_CODEC_OK,
            avm_codec_dec_init(&dec, avm_codec_av2_dx(), nullptr, 0));
  for (const auto &tu : tus) {
    ASSERT_EQ(AVM_CODEC_OK,
              avm_codec_decode(&dec, tu.data(), tu.size(), nullptr));
    avm_codec_iter_t it = nullptr;
    const avm_image_t *out = avm_codec_get_frame(&dec, &it);
    ASSERT_NE(out, nullptr);
    DecodedAlpha d;
    avm_alpha_information_query_t q;
    memset(&q, 0, sizeof(q));
    ASSERT_EQ(AVM_CODEC_OK,
              avm_codec_control(&dec, AV2D_GET_ALPHA_INFORMATION, &q));
    d.valid = q.valid;
    d.persistence = q.persistence;
    d.info = q.info;
    if (out->metadata) {
      for (size_t i = 0; i < out->metadata->sz; i++) {
        const avm_metadata_t *m = out->metadata->metadata_array[i];
        if (m->type != OBU_METADATA_TYPE_ALPHA_INFORMATION) continue;
        d.num_metadata++;
        d.payload.assign(m->payload, m->payload + m->sz);
        d.metadata_layer_idc = m->layer_idc;
        d.metadata_persistence_idc = m->persistence_idc;
        d.metadata_necessity_idc = m->necessity_idc;
        d.metadata_is_suffix = m->is_suffix;
      }
    }
    // another layer has none
    avm_alpha_information_query_t other_layer;
    memset(&other_layer, 0, sizeof(other_layer));
    other_layer.xlayer_id = 1;
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&dec, AV2D_GET_ALPHA_INFORMATION,
                                              &other_layer));
    EXPECT_EQ(other_layer.valid, 0);
    result->push_back(d);
  }
  // out-of-range layers are rejected
  avm_alpha_information_query_t q;
  memset(&q, 0, sizeof(q));
  q.xlayer_id = 31;
  EXPECT_NE(AVM_CODEC_OK,
            avm_codec_control(&dec, AV2D_GET_ALPHA_INFORMATION, &q));
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_destroy(&dec));
}

static void ExpectTestAlphaInfo(const avm_metadata_alpha_information_t &info) {
  EXPECT_EQ(info.alpha_use_idc, AVM_ALPHA_PREMULTIPLIED);
  EXPECT_EQ(info.alpha_opaque_value, 940u);
  EXPECT_EQ(info.alpha_transparent_value, 64u);
  EXPECT_EQ(info.alpha_clip_idc, 2);
}

// The encoder writes the alpha information of its configuration in the key
// frames, GLOBAL_PERSISTENCE: as a group OBU or a short OBU, before or after
// the frame, set by the control or by the options.
TEST(AlphaInformation, EncoderWritesAndDecoderQueries) {
  uint8_t expected[16];
  size_t expected_sz = 0;
  const avm_metadata_alpha_information_t info = TestAlphaInfo();
  ASSERT_EQ(avm_alpha_information_write(&info, expected, &expected_sz), 0);

  for (int use_short = 0; use_short < 2; use_short++) {
    for (int suffix = 0; suffix < 2; suffix++) {
      for (int use_options = 0; use_options < 2; use_options++) {
        SCOPED_TRACE(::testing::Message()
                     << "short " << use_short << " suffix " << suffix
                     << " options " << use_options);
        EncodeParams p;
        p.use_short_metadata = use_short;
        p.suffix = suffix;
        p.use_options = use_options;
        std::vector<std::vector<uint8_t>> tus;
        EncodeFrames(p, &tus);
        std::vector<DecodedAlpha> frames;
        DecodeAndQuery(tus, &frames);
        ASSERT_EQ(frames.size(), tus.size());
        for (size_t f = 0; f < frames.size(); f++) {
          // GLOBAL persistence: the information of the first frame stays valid
          ASSERT_EQ(frames[f].valid, 1) << "frame " << f;
          EXPECT_EQ(frames[f].persistence, AVM_GLOBAL_PERSISTENCE);
          ExpectTestAlphaInfo(frames[f].info);
        }
        // the unit is in the image metadata of the first frame only
        ASSERT_EQ(frames[0].num_metadata, 1u);
        EXPECT_EQ(frames[0].payload,
                  std::vector<uint8_t>(expected, expected + expected_sz));
        EXPECT_EQ(frames[0].metadata_layer_idc, AVM_LAYER_CURRENT);
        EXPECT_EQ(frames[0].metadata_persistence_idc, AVM_GLOBAL_PERSISTENCE);
        EXPECT_EQ(frames[0].metadata_is_suffix, suffix);
        // a short metadata OBU has no necessity_idc
        if (!use_short) {
          EXPECT_EQ(frames[0].metadata_necessity_idc, AVM_NECESSITY_NECESSARY);
        }
        for (size_t f = 1; f < frames.size(); f++)
          EXPECT_EQ(frames[f].num_metadata, 0u) << "frame " << f;
      }
    }
  }
}

// NO_PERSISTENCE with the unit in every frame: valid in every temporal unit.
// NO_PERSISTENCE in the key frame only: valid in the key frame only.
TEST(AlphaInformation, EncoderNoPersistenceAndFrameInterval) {
  for (int use_short = 0; use_short < 2; use_short++) {
    SCOPED_TRACE(::testing::Message() << "short " << use_short);
    EncodeParams p;
    p.use_short_metadata = use_short;
    p.persistence = AVM_NO_PERSISTENCE;

    p.every_frame = true;
    std::vector<std::vector<uint8_t>> tus;
    EncodeFrames(p, &tus);
    std::vector<DecodedAlpha> frames;
    DecodeAndQuery(tus, &frames);
    for (size_t f = 0; f < frames.size(); f++) {
      ASSERT_EQ(frames[f].valid, 1) << "frame " << f;
      EXPECT_EQ(frames[f].persistence, AVM_NO_PERSISTENCE);
      EXPECT_EQ(frames[f].num_metadata, 1u) << "frame " << f;
      ExpectTestAlphaInfo(frames[f].info);
    }

    p.every_frame = false;
    tus.clear();
    frames.clear();
    EncodeFrames(p, &tus);
    DecodeAndQuery(tus, &frames);
    ASSERT_GE(frames.size(), 2u);
    EXPECT_EQ(frames[0].valid, 1);
    EXPECT_EQ(frames[0].persistence, AVM_NO_PERSISTENCE);
    for (size_t f = 1; f < frames.size(); f++)
      EXPECT_EQ(frames[f].valid, 0) << "frame " << f;
  }
}

// An alpha information unit attached to the source image is ignored: the unit
// of the encoder configuration is written, once.
TEST(AlphaInformation, EncoderIgnoresUnitAttachedToSourceImage) {
  for (int use_short = 0; use_short < 2; use_short++) {
    SCOPED_TRACE(::testing::Message() << "short " << use_short);
    EncodeParams p;
    p.use_short_metadata = use_short;
    p.attach_other_unit = true;
    std::vector<std::vector<uint8_t>> tus;
    EncodeFrames(p, &tus);
    std::vector<DecodedAlpha> frames;
    DecodeAndQuery(tus, &frames);
    for (size_t f = 0; f < frames.size(); f++) {
      ASSERT_EQ(frames[f].valid, 1) << "frame " << f;
      ExpectTestAlphaInfo(frames[f].info);
    }
    EXPECT_EQ(frames[0].num_metadata, 1u);
  }
}

TEST(AlphaInformation, EncoderControlRejectsValuesThatCannotBeCoded) {
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_config_default(iface, &cfg, 0));
  cfg.g_w = 64;
  cfg.g_h = 64;
  avm_codec_ctx_t enc;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  avm_metadata_alpha_information_t info = TestAlphaInfo();
  EXPECT_EQ(AVM_CODEC_OK,
            avm_codec_control(&enc, AV2E_SET_ALPHA_INFORMATION, &info));
  info.alpha_use_idc = 3;  // reserved
  EXPECT_NE(AVM_CODEC_OK,
            avm_codec_control(&enc, AV2E_SET_ALPHA_INFORMATION, &info));
  info = TestAlphaInfo();
  info.alpha_opaque_value = 1u << 10;  // does not fit in 10 bits
  EXPECT_NE(AVM_CODEC_OK,
            avm_codec_control(&enc, AV2E_SET_ALPHA_INFORMATION, &info));
  // NULL disables the unit
  EXPECT_EQ(AVM_CODEC_OK,
            avm_codec_control(&enc, AV2E_SET_ALPHA_INFORMATION, nullptr));
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
}
#endif  // CONFIG_AV2_ENCODER && CONFIG_AV2_DECODER

}  // namespace
