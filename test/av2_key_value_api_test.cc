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

#include <cstring>
#include <tuple>

#include "avm/avm_codec.h"
#include "avm/avm_decoder.h"
#include "avm/avm_encoder.h"
#include "avm/avmcx.h"
#include "avm/avmdx.h"
#include "config/avm_config.h"
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

namespace {
typedef std::tuple<const char *, const char *> KeyValParam;

class BaseKeyValAPI : public testing::Test {
 public:
  void SetUp() override {
#if CONFIG_AV2_ENCODER
    avm_codec_iface_t *iface_cx = avm_codec_av2_cx();
    avm_codec_enc_cfg_t enc_cfg;

    EXPECT_EQ(AVM_CODEC_OK,
              avm_codec_enc_config_default(iface_cx, &enc_cfg, 0));
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc_, iface_cx, &enc_cfg, 0));
#endif
#if CONFIG_AV2_DECODER
    avm_codec_iface_t *iface_dx = avm_codec_av2_dx();
    avm_codec_dec_cfg_t dec_cfg = { 0, 0, 0, NULL, NULL };

    EXPECT_EQ(AVM_CODEC_OK, avm_codec_dec_init(&dec_, iface_dx, &dec_cfg, 0));
#endif
  }

  void TearDown() override {
#if CONFIG_AV2_ENCODER
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc_));
#endif
#if CONFIG_AV2_DECODER
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_destroy(&dec_));
#endif
  }

 protected:
#if CONFIG_AV2_ENCODER
  avm_codec_ctx_t enc_;
#endif
#if CONFIG_AV2_DECODER
  avm_codec_ctx_t dec_;
#endif
};

// Tests on encoder options.
// Need to add ones for the decoder in the future if it is also supported in the
// key & value API.
#if CONFIG_AV2_ENCODER
class EncValidTest : public BaseKeyValAPI,
                     public testing::WithParamInterface<KeyValParam> {};
class EncInvalidTest : public BaseKeyValAPI,
                       public testing::WithParamInterface<KeyValParam> {};

TEST_P(EncValidTest, Valid) {
  const char *key = std::get<0>(GetParam());
  const char *val = std::get<1>(GetParam());
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc_, key, val));
}

TEST_P(EncInvalidTest, NullArg) {
  const char *key = std::get<0>(GetParam());
  const char *val = std::get<1>(GetParam());
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_set_option(nullptr, key, val));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_set_option(&enc_, nullptr, val));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_set_option(&enc_, key, nullptr));
}

TEST_P(EncInvalidTest, InvalidParam) {
  const char *key = std::get<0>(GetParam());
  const char *val = std::get<1>(GetParam());
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_set_option(&enc_, key, val));
  ASSERT_NE(avm_codec_error_detail(&enc_), nullptr);
  EXPECT_GT(strlen(avm_codec_error_detail(&enc_)), 0u);
}

// No test for ratio / list for now since the API does not support any of the
// parameters of these type.
// The string type typically involves reading a path/file, which brings
// potential fails.
const KeyValParam enc_valid_params[] = {
  std::make_tuple("min-gf-interval", "10"),    // uint
  std::make_tuple("min-partition-size", "4"),  // int
  std::make_tuple("tune", "psnr"),             // enum
  std::make_tuple("coeff-cost-upd-freq", "3"),
  std::make_tuple("mode-cost-upd-freq", "3"),
};

const KeyValParam enc_invalid_params[] = {
  // no match
  std::make_tuple("a-b-c", "10"),
  // uint
  std::make_tuple("min-gf-interval", "-1"),
  std::make_tuple("min-gf-interval", "1.1"),
  std::make_tuple("min-gf-interval", "abc"),
  // int
  std::make_tuple("min-partition-size", "1.1"),
  std::make_tuple("min-partition-size", "abc"),
  // enum
  std::make_tuple("tune", "PsnR1"),
  // out of range
  std::make_tuple("cq-level", "1000"),
  std::make_tuple("coeff-cost-upd-freq", "4"),
  std::make_tuple("mode-cost-upd-freq", "4"),
};

INSTANTIATE_TEST_SUITE_P(KeyValAPI, EncValidTest,
                         testing::ValuesIn(enc_valid_params));

INSTANTIATE_TEST_SUITE_P(KeyValAPI, EncInvalidTest,
                         testing::ValuesIn(enc_invalid_params));

TEST_F(BaseKeyValAPI, CpuUsedGoodQualityClamping) {
  int speed = -1;
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc_, AV2E_GET_CPUUSED, &speed));
  EXPECT_EQ(0, speed);

  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc_, AVME_SET_CPUUSED,
                                            AVM_MAX_SPEED_GOOD_QUALITY - 1));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc_, AV2E_GET_CPUUSED, &speed));
  EXPECT_EQ(AVM_MAX_SPEED_GOOD_QUALITY - 1, speed);

  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc_, AVME_SET_CPUUSED,
                                            AVM_MAX_SPEED_GOOD_QUALITY));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc_, AV2E_GET_CPUUSED, &speed));
  EXPECT_EQ(AVM_MAX_SPEED_GOOD_QUALITY, speed);

  // In good quality mode, cpu_used > AVM_MAX_SPEED_GOOD_QUALITY should be
  // clamped to AVM_MAX_SPEED_GOOD_QUALITY.
  for (int s = AVM_MAX_SPEED_GOOD_QUALITY + 1; s <= 10; ++s) {
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc_, AVME_SET_CPUUSED, s));
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc_, AV2E_GET_CPUUSED, &speed));
    EXPECT_EQ(AVM_MAX_SPEED_GOOD_QUALITY, speed);
  }

  // Test setting via key-value option
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc_, "cpu-used", "5"));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc_, AV2E_GET_CPUUSED, &speed));
  EXPECT_EQ(5, speed);

  EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc_, "cpu-used", "8"));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc_, AV2E_GET_CPUUSED, &speed));
  EXPECT_EQ(AVM_MAX_SPEED_GOOD_QUALITY, speed);

  EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc_, "cpu-used", "9"));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc_, AV2E_GET_CPUUSED, &speed));
  EXPECT_EQ(AVM_MAX_SPEED_GOOD_QUALITY, speed);
}

TEST(KeyValAPIRtc, CpuUsedRealtimeClamping) {
  avm_codec_iface_t *iface_cx = avm_codec_av2_cx();
  avm_codec_enc_cfg_t enc_cfg;
  avm_codec_ctx_t enc;

  EXPECT_EQ(AVM_CODEC_OK, avm_codec_enc_config_default(iface_cx, &enc_cfg,
                                                       AVM_USAGE_REALTIME));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface_cx, &enc_cfg, 0));

  int speed = -1;
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AV2E_GET_CPUUSED, &speed));
  EXPECT_EQ(AVM_MIN_SPEED_REALTIME, speed);

  // In realtime mode, speeds < AVM_MIN_SPEED_REALTIME should be clamped.
  for (int i = 0; i < AVM_MIN_SPEED_REALTIME; ++i) {
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AVME_SET_CPUUSED, i));
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AV2E_GET_CPUUSED, &speed));
    EXPECT_EQ(AVM_MIN_SPEED_REALTIME, speed);
  }

  // In realtime mode, speeds >= AVM_MIN_SPEED_REALTIME should not be clamped.
  for (int i = AVM_MIN_SPEED_REALTIME; i <= 10; ++i) {
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AVME_SET_CPUUSED, i));
    EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AV2E_GET_CPUUSED, &speed));
    EXPECT_EQ(i, speed);
  }

  // Test setting via key-value option
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc, "cpu-used", "3"));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AV2E_GET_CPUUSED, &speed));
  EXPECT_EQ(AVM_MIN_SPEED_REALTIME, speed);

  EXPECT_EQ(AVM_CODEC_OK, avm_codec_set_option(&enc, "cpu-used", "9"));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AV2E_GET_CPUUSED, &speed));
  EXPECT_EQ(9, speed);

  EXPECT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
}
#endif  // CONFIG_AV2_ENCODER

}  // namespace
