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

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "config/avm_config.h"

#include "avm/avmcx.h"
#include "avm/avm_encoder.h"
#if CONFIG_AV2_DECODER
#include "avm/avm_decoder.h"
#include "avm/avmdx.h"
#endif
#include "av2/common/enums.h"
#include "test/acm_random.h"

namespace {

TEST(EncodeAPI, InvalidParams) {
  uint8_t buf[1] = { 0 };
  avm_image_t img;
  avm_codec_ctx_t enc;
  avm_codec_enc_cfg_t cfg;

  EXPECT_EQ(&img, avm_img_wrap(&img, AVM_IMG_FMT_I420, 1, 1, 1, buf));

  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(NULL, NULL, NULL, 0));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, NULL, NULL, 0));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_encode(NULL, NULL, 0, 0, 0));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_encode(NULL, &img, 0, 0, 0));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_destroy(NULL));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM,
            avm_codec_enc_config_default(NULL, NULL, 0));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM,
            avm_codec_enc_config_default(NULL, &cfg, 0));
  EXPECT_TRUE(avm_codec_error(NULL) != NULL);

  avm_codec_iface_t *iface = avm_codec_av2_cx();
  SCOPED_TRACE(avm_codec_iface_name(iface));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(NULL, iface, NULL, 0));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, iface, NULL, 0));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM,
            avm_codec_enc_config_default(iface, &cfg, 2));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_enc_config_default(iface, &cfg, 0));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  EXPECT_EQ(NULL, avm_codec_get_global_headers(NULL));

  avm_fixed_buf_t *glob_headers = avm_codec_get_global_headers(&enc);
  EXPECT_TRUE(glob_headers->buf != NULL);
  if (glob_headers) {
    free(glob_headers->buf);
    free(glob_headers);
  }
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, NULL, 0, 0, 0));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
}

TEST(EncodeAPI, InvalidControlId) {
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_ctx_t enc;
  avm_codec_enc_cfg_t cfg;
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_enc_config_default(iface, &cfg, 0));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  EXPECT_EQ(AVM_CODEC_ERROR, avm_codec_control(&enc, -1, 0));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_control(&enc, 0, 0));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
}

TEST(EncodeAPI, ReservedProfileIsRejected) {
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_ctx_t enc;
  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_config_default(iface, &cfg, 0));
  cfg.g_profile = RESERVED_PROFILES_START;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, iface, &cfg, 0));
}

TEST(EncodeAPI, EncodeOddWidthHeight420) {
  constexpr unsigned int kWidth = 9;
  constexpr unsigned kHeight = 9;
  uint8_t buf[3 * (kWidth + 1) * (kHeight + 1)] = { 0 };
  avm_image_t img;
  EXPECT_EQ(&img,
            avm_img_wrap(&img, AVM_IMG_FMT_I420, kWidth, kHeight, 1, buf));
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  EXPECT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.g_profile = 0;
  cfg.g_bit_depth = AVM_BITS_8;
  cfg.g_input_bit_depth = 8;
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_lag_in_frames = 0;
  avm_codec_ctx_t enc;
  EXPECT_EQ(avm_codec_enc_init(&enc, iface, &cfg, 0), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_encode(&enc, &img, 0, 1, 0), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
}

// A test that reproduces https://github.com/AOMediaCodec/avm/issues/717.
TEST(EncodeAPI, AvmIssue717Width2) {
  constexpr unsigned int kWidth = 2;
  constexpr unsigned int kHeight = 34;
  constexpr unsigned int kChromaWidth = kWidth / 2;
  constexpr unsigned int kChromaHeight = kHeight / 2;
  // clang-format off
  uint16_t buf[kWidth * kHeight + 2 * kChromaWidth * kChromaHeight] = {
    // Y plane:
    0, 30, 30, 60, 60, 90, 90, 120,          //
    120, 150, 150, 180, 180, 210, 210, 240,  //
    240, 270, 270, 300, 300, 330, 330, 361,  //
    361, 391, 391, 421, 421, 451, 451, 481,  //
    481, 511, 511, 541, 541, 571, 571, 601,  //
    601, 631, 631, 661, 661, 692, 692, 722,  //
    722, 752, 752, 782, 782, 812, 812, 842,  //
    842, 872, 872, 902, 902, 932, 932, 962,  //
    962, 992, 992, 1023,                     //
    // U plane:
    0, 63, 127, 191, 255, 319, 383, 447,     //
    511, 575, 639, 703, 767, 831, 895, 959,  //
    1023,                                    //
    // V plane:
    0, 63, 127, 191, 255, 319, 383, 447,     //
    511, 575, 639, 703, 767, 831, 895, 959,  //
    1023,                                    //
  };
  // clang-format on
  avm_image_t img;
  EXPECT_EQ(&img, avm_img_wrap(&img, AVM_IMG_FMT_I42016, kWidth, kHeight, 1,
                               reinterpret_cast<uint8_t *>(buf)));
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  EXPECT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.rc_end_usage = AVM_Q;
  cfg.g_profile = 0;
  cfg.g_bit_depth = AVM_BITS_10;
  cfg.g_input_bit_depth = 10;
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_limit = 1;
  cfg.g_lag_in_frames = 0;
  cfg.kf_mode = AVM_KF_DISABLED;
  cfg.kf_max_dist = 0;
  cfg.rc_min_quantizer = -48;
  cfg.rc_max_quantizer = 255;
  avm_codec_ctx_t enc;
  EXPECT_EQ(avm_codec_enc_init(&enc, iface, &cfg, AVM_CODEC_USE_PSNR),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_QP, 101), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AV2E_SET_COLOR_RANGE, AVM_CR_FULL_RANGE),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_set_option(&enc, "enable-ext-partitions", "0"),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_set_option(&enc, "enable-uneven-4way-partitions", "0"),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_TUNING, AVM_TUNE_SSIM),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_encode(&enc, &img, 0, 1, 0), AVM_CODEC_OK);
  const avm_codec_cx_pkt_t *pkt;
  avm_codec_iter_t iter = nullptr;
  while ((pkt = avm_codec_get_cx_data(&enc, &iter)) != nullptr) {
    if (pkt->kind == AVM_CODEC_PSNR_PKT) {
      // In commit 2f829d09, PSNR is 39.31. But in the next commit (d7372c17),
      // PSNR drops to 20.88.
      EXPECT_GE(pkt->data.psnr.psnr[0], 39.0);
    }
  }
  EXPECT_EQ(avm_codec_encode(&enc, nullptr, 0, 1, 0), AVM_CODEC_OK);
  iter = nullptr;
  EXPECT_EQ(avm_codec_get_cx_data(&enc, &iter), nullptr);
  EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
}

// A test that reproduces https://github.com/AOMediaCodec/avm/issues/717.
TEST(EncodeAPI, AvmIssue717Width4) {
  constexpr unsigned int kWidth = 4;
  constexpr unsigned int kHeight = 34;
  constexpr unsigned int kChromaWidth = kWidth / 2;
  constexpr unsigned int kChromaHeight = kHeight / 2;
  // clang-format off
  uint16_t buf[kWidth * kHeight + 2 * kChromaWidth * kChromaHeight] = {
    // Y plane:
    0, 28, 56, 85, 28, 56, 85, 113,           //
    56, 85, 113, 142, 85, 113, 142, 170,      //
    113, 142, 170, 198, 142, 170, 198, 227,   //
    170, 198, 227, 255, 198, 227, 255, 284,   //
    227, 255, 284, 312, 255, 284, 312, 341,   //
    284, 312, 341, 369, 312, 341, 369, 397,   //
    341, 369, 397, 426, 369, 397, 426, 454,   //
    397, 426, 454, 483, 426, 454, 483, 511,   //
    454, 483, 511, 539, 483, 511, 539, 568,   //
    511, 539, 568, 596, 539, 568, 596, 625,   //
    568, 596, 625, 653, 596, 625, 653, 682,   //
    625, 653, 682, 710, 653, 682, 710, 738,   //
    682, 710, 738, 767, 710, 738, 767, 795,   //
    738, 767, 795, 824, 767, 795, 824, 852,   //
    795, 824, 852, 880, 824, 852, 880, 909,   //
    852, 880, 909, 937, 880, 909, 937, 966,   //
    909, 937, 966, 994, 937, 966, 994, 1023,  //
    // U plane:
    0, 60, 60, 120, 120, 180, 180, 240,      //
    240, 300, 300, 361, 361, 421, 421, 481,  //
    481, 541, 541, 601, 601, 661, 661, 722,  //
    722, 782, 782, 842, 842, 902, 902, 962,  //
    962, 1023,                               //
    // V plane:
    0, 60, 60, 120, 120, 180, 180, 240,      //
    240, 300, 300, 361, 361, 421, 421, 481,  //
    481, 541, 541, 601, 601, 661, 661, 722,  //
    722, 782, 782, 842, 842, 902, 902, 962,  //
    962, 1023,                               //
  };
  // clang-format on
  avm_image_t img;
  EXPECT_EQ(&img, avm_img_wrap(&img, AVM_IMG_FMT_I42016, kWidth, kHeight, 1,
                               reinterpret_cast<uint8_t *>(buf)));
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  EXPECT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.rc_end_usage = AVM_Q;
  cfg.g_profile = 0;
  cfg.g_bit_depth = AVM_BITS_10;
  cfg.g_input_bit_depth = 10;
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_limit = 1;
  cfg.g_lag_in_frames = 0;
  cfg.kf_mode = AVM_KF_DISABLED;
  cfg.kf_max_dist = 0;
  cfg.rc_min_quantizer = -48;
  cfg.rc_max_quantizer = 255;
  avm_codec_ctx_t enc;
  EXPECT_EQ(avm_codec_enc_init(&enc, iface, &cfg, AVM_CODEC_USE_PSNR),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_QP, 101), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AV2E_SET_COLOR_RANGE, AVM_CR_FULL_RANGE),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_set_option(&enc, "enable-ext-partitions", "0"),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_set_option(&enc, "enable-uneven-4way-partitions", "0"),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_TUNING, AVM_TUNE_SSIM),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_encode(&enc, &img, 0, 1, 0), AVM_CODEC_OK);
  const avm_codec_cx_pkt_t *pkt;
  avm_codec_iter_t iter = nullptr;
  while ((pkt = avm_codec_get_cx_data(&enc, &iter)) != nullptr) {
    if (pkt->kind == AVM_CODEC_PSNR_PKT) {
      // In commit 2f829d09, PSNR is 39.26. But in the next commit (d7372c17),
      // PSNR drops to 28.96.
      EXPECT_GE(pkt->data.psnr.psnr[0], 39.0);
    }
  }
  EXPECT_EQ(avm_codec_encode(&enc, nullptr, 0, 1, 0), AVM_CODEC_OK);
  iter = nullptr;
  EXPECT_EQ(avm_codec_get_cx_data(&enc, &iter), nullptr);
  EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
}

TEST(EncodeAPI, GdfOptimizer8x8) {
  constexpr unsigned int kWidth = 8;
  constexpr unsigned kHeight = 8;
  uint8_t buf[3 * kWidth * kHeight] = { 0 };
  avm_image_t img;
  EXPECT_EQ(&img,
            avm_img_wrap(&img, AVM_IMG_FMT_I444, kWidth, kHeight, 1, buf));
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  EXPECT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.g_profile = MAIN_444_10_IP1;
  cfg.g_bit_depth = AVM_BITS_8;
  cfg.g_input_bit_depth = 8;
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_lag_in_frames = 0;
  avm_codec_ctx_t enc;
  EXPECT_EQ(avm_codec_enc_init(&enc, iface, &cfg, 0), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_encode(&enc, &img, 0, 1, 0), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
}

// A test that reproduces https://github.com/AOMediaCodec/avm/issues/749.
TEST(EncodeAPI, AvmIssue749) {
  constexpr unsigned int kWidth = 12;
  constexpr unsigned int kHeight = 34;
  constexpr unsigned int kChromaWidth = kWidth / 2;
  constexpr unsigned int kChromaHeight = kHeight / 2;
  uint8_t buf[kWidth * kHeight + 2 * kChromaWidth * kChromaHeight] = {
    // Y plane:
    0x00, 0x05, 0x0b, 0x11, 0x17, 0x1c, 0x22, 0x28, 0x2e, 0x34, 0x39, 0x3f,
    0x05, 0x0b, 0x11, 0x17, 0x1c, 0x22, 0x28, 0x2e, 0x34, 0x39, 0x3f, 0x45,
    0x0b, 0x11, 0x17, 0x1c, 0x22, 0x28, 0x2e, 0x34, 0x39, 0x3f, 0x45, 0x4b,
    0x11, 0x17, 0x1c, 0x22, 0x28, 0x2e, 0x34, 0x39, 0x3f, 0x45, 0x4b, 0x51,
    0x17, 0x1c, 0x22, 0x28, 0x2e, 0x34, 0x39, 0x3f, 0x45, 0x4b, 0x51, 0x56,
    0x1c, 0x22, 0x28, 0x2e, 0x34, 0x39, 0x3f, 0x45, 0x4b, 0x51, 0x56, 0x5c,
    0x22, 0x28, 0x2e, 0x34, 0x39, 0x3f, 0x45, 0x4b, 0x51, 0x56, 0x5c, 0x62,
    0x28, 0x2e, 0x34, 0x39, 0x3f, 0x45, 0x4b, 0x51, 0x56, 0x5c, 0x62, 0x68,
    0x2e, 0x34, 0x39, 0x3f, 0x45, 0x4b, 0x51, 0x56, 0x5c, 0x62, 0x68, 0x6e,
    0x34, 0x39, 0x3f, 0x45, 0x4b, 0x51, 0x56, 0x5c, 0x62, 0x68, 0x6e, 0x73,
    0x39, 0x3f, 0x45, 0x4b, 0x51, 0x56, 0x5c, 0x62, 0x68, 0x6e, 0x73, 0x79,
    0x3f, 0x45, 0x4b, 0x51, 0x56, 0x5c, 0x62, 0x68, 0x6e, 0x73, 0x79, 0x7f,
    0x45, 0x4b, 0x51, 0x56, 0x5c, 0x62, 0x68, 0x6e, 0x73, 0x79, 0x7f, 0x85,
    0x4b, 0x51, 0x56, 0x5c, 0x62, 0x68, 0x6e, 0x73, 0x79, 0x7f, 0x85, 0x8b,
    0x51, 0x56, 0x5c, 0x62, 0x68, 0x6e, 0x73, 0x79, 0x7f, 0x85, 0x8b, 0x90,
    0x56, 0x5c, 0x62, 0x68, 0x6e, 0x73, 0x79, 0x7f, 0x85, 0x8b, 0x90, 0x96,
    0x5c, 0x62, 0x68, 0x6e, 0x73, 0x79, 0x7f, 0x85, 0x8b, 0x90, 0x96, 0x9c,
    0x62, 0x68, 0x6e, 0x73, 0x79, 0x7f, 0x85, 0x8b, 0x90, 0x96, 0x9c, 0xa2,
    0x68, 0x6e, 0x73, 0x79, 0x7f, 0x85, 0x8b, 0x90, 0x96, 0x9c, 0xa2, 0xa8,
    0x6e, 0x73, 0x79, 0x7f, 0x85, 0x8b, 0x90, 0x96, 0x9c, 0xa2, 0xa8, 0xad,
    0x73, 0x79, 0x7f, 0x85, 0x8b, 0x90, 0x96, 0x9c, 0xa2, 0xa8, 0xad, 0xb3,
    0x79, 0x7f, 0x85, 0x8b, 0x90, 0x96, 0x9c, 0xa2, 0xa8, 0xad, 0xb3, 0xb9,
    0x7f, 0x85, 0x8b, 0x90, 0x96, 0x9c, 0xa2, 0xa8, 0xad, 0xb3, 0xb9, 0xbf,
    0x85, 0x8b, 0x90, 0x96, 0x9c, 0xa2, 0xa8, 0xad, 0xb3, 0xb9, 0xbf, 0xc5,
    0x8b, 0x90, 0x96, 0x9c, 0xa2, 0xa8, 0xad, 0xb3, 0xb9, 0xbf, 0xc5, 0xca,
    0x90, 0x96, 0x9c, 0xa2, 0xa8, 0xad, 0xb3, 0xb9, 0xbf, 0xc5, 0xca, 0xd0,
    0x96, 0x9c, 0xa2, 0xa8, 0xad, 0xb3, 0xb9, 0xbf, 0xc5, 0xca, 0xd0, 0xd6,
    0x9c, 0xa2, 0xa8, 0xad, 0xb3, 0xb9, 0xbf, 0xc5, 0xca, 0xd0, 0xd6, 0xdc,
    0xa2, 0xa8, 0xad, 0xb3, 0xb9, 0xbf, 0xc5, 0xca, 0xd0, 0xd6, 0xdc, 0xe2,
    0xa8, 0xad, 0xb3, 0xb9, 0xbf, 0xc5, 0xca, 0xd0, 0xd6, 0xdc, 0xe2, 0xe7,
    0xad, 0xb3, 0xb9, 0xbf, 0xc5, 0xca, 0xd0, 0xd6, 0xdc, 0xe2, 0xe7, 0xed,
    0xb3, 0xb9, 0xbf, 0xc5, 0xca, 0xd0, 0xd6, 0xdc, 0xe2, 0xe7, 0xed, 0xf3,
    0xb9, 0xbf, 0xc5, 0xca, 0xd0, 0xd6, 0xdc, 0xe2, 0xe7, 0xed, 0xf3, 0xf9,
    0xbf, 0xc5, 0xca, 0xd0, 0xd6, 0xdc, 0xe2, 0xe7, 0xed, 0xf3, 0xf9, 0xff,
    // U plane:
    0x00, 0x0c, 0x18, 0x24, 0x30, 0x3c, 0x0c, 0x18, 0x24, 0x30, 0x3c, 0x48,
    0x18, 0x24, 0x30, 0x3c, 0x48, 0x55, 0x24, 0x30, 0x3c, 0x48, 0x55, 0x61,
    0x30, 0x3c, 0x48, 0x55, 0x61, 0x6d, 0x3c, 0x48, 0x55, 0x61, 0x6d, 0x79,
    0x48, 0x55, 0x61, 0x6d, 0x79, 0x85, 0x55, 0x61, 0x6d, 0x79, 0x85, 0x91,
    0x61, 0x6d, 0x79, 0x85, 0x91, 0x9d, 0x6d, 0x79, 0x85, 0x91, 0x9d, 0xaa,
    0x79, 0x85, 0x91, 0x9d, 0xaa, 0xb6, 0x85, 0x91, 0x9d, 0xaa, 0xb6, 0xc2,
    0x91, 0x9d, 0xaa, 0xb6, 0xc2, 0xce, 0x9d, 0xaa, 0xb6, 0xc2, 0xce, 0xda,
    0xaa, 0xb6, 0xc2, 0xce, 0xda, 0xe6, 0xb6, 0xc2, 0xce, 0xda, 0xe6, 0xf2,
    0xc2, 0xce, 0xda, 0xe6, 0xf2, 0xff,
    // V plane:
    0x00, 0x0c, 0x18, 0x24, 0x30, 0x3c, 0x0c, 0x18, 0x24, 0x30, 0x3c, 0x48,
    0x18, 0x24, 0x30, 0x3c, 0x48, 0x55, 0x24, 0x30, 0x3c, 0x48, 0x55, 0x61,
    0x30, 0x3c, 0x48, 0x55, 0x61, 0x6d, 0x3c, 0x48, 0x55, 0x61, 0x6d, 0x79,
    0x48, 0x55, 0x61, 0x6d, 0x79, 0x85, 0x55, 0x61, 0x6d, 0x79, 0x85, 0x91,
    0x61, 0x6d, 0x79, 0x85, 0x91, 0x9d, 0x6d, 0x79, 0x85, 0x91, 0x9d, 0xaa,
    0x79, 0x85, 0x91, 0x9d, 0xaa, 0xb6, 0x85, 0x91, 0x9d, 0xaa, 0xb6, 0xc2,
    0x91, 0x9d, 0xaa, 0xb6, 0xc2, 0xce, 0x9d, 0xaa, 0xb6, 0xc2, 0xce, 0xda,
    0xaa, 0xb6, 0xc2, 0xce, 0xda, 0xe6, 0xb6, 0xc2, 0xce, 0xda, 0xe6, 0xf2,
    0xc2, 0xce, 0xda, 0xe6, 0xf2, 0xff
  };
  avm_image_t img;
  EXPECT_EQ(&img,
            avm_img_wrap(&img, AVM_IMG_FMT_I420, kWidth, kHeight, 1, buf));
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  EXPECT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.rc_end_usage = AVM_Q;
  cfg.g_profile = 0;
  cfg.g_bit_depth = AVM_BITS_8;
  cfg.g_input_bit_depth = 8;
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_limit = 1;
  cfg.g_lag_in_frames = 0;
  cfg.kf_mode = AVM_KF_DISABLED;
  cfg.kf_max_dist = 0;
  cfg.rc_min_quantizer = 0;
  cfg.rc_max_quantizer = 255;
  avm_codec_ctx_t enc;
  EXPECT_EQ(avm_codec_enc_init(&enc, iface, &cfg, AVM_CODEC_USE_PSNR),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_QP, 127), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AV2E_SET_COLOR_RANGE, AVM_CR_FULL_RANGE),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_set_option(&enc, "enable-ext-partitions", "0"),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_set_option(&enc, "enable-uneven-4way-partitions", "0"),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_TUNING, AVM_TUNE_SSIM),
            AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_encode(&enc, &img, 0, 1, 0), AVM_CODEC_OK);
  const avm_codec_cx_pkt_t *pkt;
  avm_codec_iter_t iter = nullptr;
  while ((pkt = avm_codec_get_cx_data(&enc, &iter)) != nullptr) {
    if (pkt->kind == AVM_CODEC_PSNR_PKT) {
      EXPECT_GE(pkt->data.psnr.psnr[0], 41.3);
    }
  }
  EXPECT_EQ(avm_codec_encode(&enc, nullptr, 0, 1, 0), AVM_CODEC_OK);
  iter = nullptr;
  EXPECT_EQ(avm_codec_get_cx_data(&enc, &iter), nullptr);
  EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
}

// Encodes one 64x64 intra frame of 2x2 blocks with deterministic random
// full-range values at the given bit depth and qp, and returns the compressed
// size in bytes. High-contrast content keeps residual at high qindex, so the
// size follows the superblock qindex that the delta-q objective codes.
size_t EncodeHighbdBlockNoiseFrame(avm_bit_depth_t bit_depth, int qp) {
  constexpr unsigned int kWidth = 64;
  constexpr unsigned int kHeight = 64;
  constexpr unsigned int kChromaSize = (kWidth / 2) * (kHeight / 2);
  const uint16_t max_value = (1 << bit_depth) - 1;
  std::vector<uint16_t> buf(kWidth * kHeight + 2 * kChromaSize);
  libavm_test::ACMRandom rnd(libavm_test::ACMRandom::DeterministicSeed());
  uint16_t *plane = buf.data();
  for (int p = 0; p < 3; ++p) {
    const unsigned int w = p ? kWidth / 2 : kWidth;
    const unsigned int h = p ? kHeight / 2 : kHeight;
    for (unsigned int r = 0; r < h; r += 2) {
      for (unsigned int c = 0; c < w; c += 2) {
        const uint16_t v = rnd.Rand16() & max_value;
        plane[r * w + c] = v;
        plane[r * w + c + 1] = v;
        plane[(r + 1) * w + c] = v;
        plane[(r + 1) * w + c + 1] = v;
      }
    }
    plane += w * h;
  }
  avm_image_t img;
  EXPECT_EQ(&img, avm_img_wrap(&img, AVM_IMG_FMT_I42016, kWidth, kHeight, 1,
                               reinterpret_cast<uint8_t *>(buf.data())));
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  EXPECT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.rc_end_usage = AVM_Q;
  if (qp < cfg.rc_min_quantizer) cfg.rc_min_quantizer = qp;
  cfg.g_profile = MAIN_420_10_IP0;
#if CONFIG_12BIT_PROFILE
  if (bit_depth == AVM_BITS_12) cfg.g_profile = MAIN_444C_12_IP2;
#endif  // CONFIG_12BIT_PROFILE
  cfg.g_bit_depth = bit_depth;
  cfg.g_input_bit_depth = bit_depth;
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_limit = 1;
  cfg.g_threads = 1;
  cfg.kf_max_dist = 0;
  avm_codec_ctx_t enc;
  EXPECT_EQ(avm_codec_enc_init(&enc, iface, &cfg, 0), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_CPUUSED, 6), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_QP, qp), AVM_CODEC_OK);
  size_t bytes = 0;
  const avm_codec_cx_pkt_t *pkt;
  avm_codec_iter_t iter = nullptr;
  EXPECT_EQ(avm_codec_encode(&enc, &img, 0, 1, 0), AVM_CODEC_OK);
  while ((pkt = avm_codec_get_cx_data(&enc, &iter)) != nullptr) {
    if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) bytes += pkt->data.frame.sz;
  }
  EXPECT_EQ(avm_codec_encode(&enc, nullptr, 0, 1, 0), AVM_CODEC_OK);
  iter = nullptr;
  while ((pkt = avm_codec_get_cx_data(&enc, &iter)) != nullptr) {
    if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) bytes += pkt->data.frame.sz;
  }
  EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  return bytes;
}

// With the delta-q objective (deltaq-mode 1, the default, with TPL), the
// superblock qindex must be able to reach the bit depth's maximum qindex. A
// clamp to the 8-bit limit of 252 codes every superblock of a high-qindex
// 10/12-bit frame at about qindex 252, so raising qp past the 8-bit range stops
// shrinking the frame. Qindex = qp + 48 at 10-bit and qp + 96 at 12-bit.
TEST(EncodeAPI, HighbdDeltaQReachesMaxQindex10Bit) {
  // qp 206 -> qindex 254 (under 8-bit range), qp 230 -> qindex 278.
  const size_t bytes_206 = EncodeHighbdBlockNoiseFrame(AVM_BITS_10, 206);
  const size_t bytes_230 = EncodeHighbdBlockNoiseFrame(AVM_BITS_10, 230);
  EXPECT_LT(bytes_230 * 4, bytes_206)
      << "qp206 " << bytes_206 << " B, qp230 " << bytes_230 << " B";
}

#if CONFIG_12BIT_PROFILE
TEST(EncodeAPI, HighbdDeltaQReachesMaxQindex12Bit) {
  // qp 158 -> qindex 254 (under 8-bit range), qp 255 -> qindex 351.
  const size_t bytes_158 = EncodeHighbdBlockNoiseFrame(AVM_BITS_12, 158);
  const size_t bytes_255 = EncodeHighbdBlockNoiseFrame(AVM_BITS_12, 255);
  EXPECT_LT(bytes_255 * 4, bytes_158)
      << "qp158 " << bytes_158 << " B, qp255 " << bytes_255 << " B";
}
#endif  // CONFIG_12BIT_PROFILE

// High-bit-depth lossless (qindex 0) and negative qp values have
// base_qindex < (bit_depth - 8) * MAXQ_OFFSET. Verify encoding succeeds
// without tripping 8-bit-equivalent qindex assertions.
TEST(EncodeAPI, HighbdLosslessAndNegativeQp) {
  EXPECT_GT(EncodeHighbdBlockNoiseFrame(AVM_BITS_10, -48), 0u);
  EXPECT_GT(EncodeHighbdBlockNoiseFrame(AVM_BITS_10, -10), 0u);
#if CONFIG_12BIT_PROFILE
  EXPECT_GT(EncodeHighbdBlockNoiseFrame(AVM_BITS_12, -96), 0u);
#endif  // CONFIG_12BIT_PROFILE
}

TEST(EncodeAPI, KeyFlagWithKeyframeFiltering) {
  constexpr unsigned int kWidth = 64;
  constexpr unsigned int kHeight = 64;
  constexpr int kFrames = 10;
  std::vector<uint8_t> buf(kWidth * kHeight * 3 / 2);
  libavm_test::ACMRandom rnd(libavm_test::ACMRandom::DeterministicSeed());
  avm_image_t img;
  ASSERT_EQ(&img, avm_img_wrap(&img, AVM_IMG_FMT_I420, kWidth, kHeight, 1,
                               buf.data()));

  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_lag_in_frames = 19;
  cfg.g_threads = 1;

  avm_codec_ctx_t enc;
  ASSERT_EQ(avm_codec_enc_init(&enc, iface, &cfg, 0), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AVME_SET_CPUUSED, 5), AVM_CODEC_OK);
  EXPECT_EQ(avm_codec_control(&enc, AV2E_SET_ENABLE_KEYFRAME_FILTERING, 2),
            AVM_CODEC_OK);

  avm_codec_frame_flags_t first_flags = 0;
  bool got_pkt = false;
  for (int i = 0; i <= kFrames && !got_pkt; ++i) {
    if (i < kFrames) {
      for (uint8_t &v : buf) v = rnd.Rand8();
    }
    EXPECT_EQ(avm_codec_encode(&enc, i < kFrames ? &img : nullptr, i, 1, 0),
              AVM_CODEC_OK);
    avm_codec_iter_t iter = nullptr;
    const avm_codec_cx_pkt_t *pkt;
    while ((pkt = avm_codec_get_cx_data(&enc, &iter)) != nullptr) {
      if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) {
        first_flags = pkt->data.frame.flags;
        got_pkt = true;
        break;
      }
    }
  }
  EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  ASSERT_TRUE(got_pkt);
  EXPECT_TRUE(first_flags & AVM_FRAME_IS_KEY);
  EXPECT_TRUE(first_flags & AVM_FRAME_IS_INTRAONLY);
}

TEST(EncodeAPI, TuneMetricValidationAndVmafPath) {
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  for (const unsigned int usage :
       { AVM_USAGE_GOOD_QUALITY, AVM_USAGE_REALTIME }) {
    avm_codec_enc_cfg_t cfg;
    EXPECT_EQ(avm_codec_enc_config_default(iface, &cfg, usage), AVM_CODEC_OK);
    cfg.g_w = 64;
    cfg.g_h = 64;
    avm_codec_ctx_t enc;
    ASSERT_EQ(avm_codec_enc_init(&enc, iface, &cfg, 0), AVM_CODEC_OK);

    // Out-of-range and reserved/removed tuning values must be rejected.
    for (const int invalid_metric : { -1, 2, 3, 4, 5, 8 }) {
      EXPECT_EQ(avm_codec_control(&enc, AVME_SET_TUNING, invalid_metric),
                AVM_CODEC_INVALID_PARAM);
    }

    for (const int metric :
         { AVM_TUNE_VMAF_MAX_GAIN, AVM_TUNE_VMAF_NEG_MAX_GAIN }) {
#if CONFIG_TUNE_VMAF
      EXPECT_EQ(avm_codec_control(&enc, AVME_SET_TUNING, metric), AVM_CODEC_OK);
#else
      EXPECT_EQ(avm_codec_control(&enc, AVME_SET_TUNING, metric),
                AVM_CODEC_INVALID_PARAM);
#endif
    }

    EXPECT_EQ(avm_codec_control(&enc, AV2E_SET_VMAF_MODEL_PATH,
                                static_cast<const char *>(nullptr)),
              AVM_CODEC_INVALID_PARAM);
    for (const char *custom_path : { "/tmp/nonexistent_vmaf_model.json",
                                     "/tmp/second_vmaf_model.json" }) {
      std::string model_path = custom_path;
      EXPECT_EQ(
          avm_codec_control(&enc, AV2E_SET_VMAF_MODEL_PATH, model_path.c_str()),
          AVM_CODEC_OK);
      model_path.assign(model_path.size(), 'X');
    }
    // Failed control after a custom path must leave the previous path intact.
    EXPECT_EQ(avm_codec_control(&enc, AV2E_SET_VMAF_MODEL_PATH,
                                static_cast<const char *>(nullptr)),
              AVM_CODEC_INVALID_PARAM);
#if CONFIG_TUNE_VMAF
    {
      std::string model_path = "/tmp/another_vmaf_model.json";
      EXPECT_EQ(
          avm_codec_set_option(&enc, "vmaf-model-path", model_path.c_str()),
          AVM_CODEC_OK);
      model_path.assign(model_path.size(), 'Y');
    }
    EXPECT_EQ(avm_codec_set_option(&enc, "vmaf-model-path", nullptr),
              AVM_CODEC_INVALID_PARAM);
    EXPECT_EQ(avm_codec_set_option(&enc, "vmaf-model-path",
                                   "/usr/local/share/model/vmaf_v0.6.1.json"),
              AVM_CODEC_OK);
    EXPECT_EQ(avm_codec_set_option(&enc, "vmaf-model-path",
                                   "/tmp/final_vmaf_model.json"),
              AVM_CODEC_OK);
#endif

    EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  }
}

#if CONFIG_TUNE_VMAF
void FillTestImage(avm_image_t *img, libavm_test::ACMRandom *rnd, int frame_idx,
                   int bit_depth) {
  const int max_val = (1 << bit_depth) - 1;
  for (int plane = 0; plane < 3; ++plane) {
    const unsigned int plane_w = (plane == 0) ? img->d_w : (img->d_w + 1) / 2;
    const unsigned int plane_h = (plane == 0) ? img->d_h : (img->d_h + 1) / 2;
    for (unsigned int y = 0; y < plane_h; ++y) {
      if (bit_depth > 8) {
        uint16_t *row = reinterpret_cast<uint16_t *>(img->planes[plane] +
                                                     y * img->stride[plane]);
        for (unsigned int x = 0; x < plane_w; ++x) {
          row[x] = static_cast<uint16_t>(
              (x * 7 + y * 13 + frame_idx * 29 + (rnd->Rand8() & 0x3f)) &
              max_val);
        }
      } else {
        uint8_t *row = img->planes[plane] + y * img->stride[plane];
        for (unsigned int x = 0; x < plane_w; ++x) {
          row[x] = static_cast<uint8_t>(
              (x * 7 + y * 13 + frame_idx * 29 + (rnd->Rand8() & 0x3f)) &
              max_val);
        }
      }
    }
  }
}

std::vector<uint8_t> SnapshotImagePlanes(const avm_image_t *img,
                                         int bit_depth) {
  std::vector<uint8_t> bytes;
  const size_t sample_bytes = (bit_depth > 8) ? 2 : 1;
  for (int plane = 0; plane < 3; ++plane) {
    const unsigned int plane_w = (plane == 0) ? img->d_w : (img->d_w + 1) / 2;
    const unsigned int plane_h = (plane == 0) ? img->d_h : (img->d_h + 1) / 2;
    const size_t row_bytes = plane_w * sample_bytes;
    for (unsigned int y = 0; y < plane_h; ++y) {
      const uint8_t *row = img->planes[plane] + y * img->stride[plane];
      bytes.insert(bytes.end(), row, row + row_bytes);
    }
  }
  return bytes;
}

class ScopedVmafDecoder {
 public:
  ScopedVmafDecoder() = default;
  ~ScopedVmafDecoder() { Destroy(); }

  void Init() {
#if CONFIG_AV2_DECODER
    ASSERT_EQ(avm_codec_dec_init(&dec_, avm_codec_av2_dx(), nullptr, 0),
              AVM_CODEC_OK);
    initialized_ = true;
#endif
  }

  void DrainEncoderPackets(avm_codec_ctx_t *enc, int *encoded_frames,
                           bool *got_pkt = nullptr) {
    const avm_codec_cx_pkt_t *pkt = nullptr;
    avm_codec_iter_t iter = nullptr;
    while ((pkt = avm_codec_get_cx_data(enc, &iter)) != nullptr) {
      if (got_pkt != nullptr) *got_pkt = true;
      if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) {
        ++(*encoded_frames);
#if CONFIG_AV2_DECODER
        ASSERT_EQ(avm_codec_decode(
                      &dec_, static_cast<const uint8_t *>(pkt->data.frame.buf),
                      pkt->data.frame.sz, nullptr),
                  AVM_CODEC_OK);
        avm_codec_iter_t dec_iter = nullptr;
        while (avm_codec_get_frame(&dec_, &dec_iter) != nullptr) {
          ++decoded_frames_;
        }
#endif
      }
    }
  }

  void FlushEncoder(avm_codec_ctx_t *enc, int *encoded_frames) {
    bool got_pkt = false;
    do {
      got_pkt = false;
      ASSERT_EQ(avm_codec_encode(enc, nullptr, 0, 0, 0), AVM_CODEC_OK);
      DrainEncoderPackets(enc, encoded_frames, &got_pkt);
    } while (got_pkt);
  }

#if CONFIG_AV2_DECODER
  int decoded_frames() const { return decoded_frames_; }
#endif

  void Destroy() {
#if CONFIG_AV2_DECODER
    if (initialized_) {
      EXPECT_EQ(avm_codec_destroy(&dec_), AVM_CODEC_OK);
      initialized_ = false;
    }
#endif
  }

 private:
#if CONFIG_AV2_DECODER
  avm_codec_ctx_t dec_{};
  bool initialized_ = false;
  int decoded_frames_ = 0;
#endif
};

void InitVmafTestEncoder(avm_codec_ctx_t *enc, avm_codec_enc_cfg_t *cfg,
                         unsigned int usage, unsigned int w, unsigned int h,
                         int lag_in_frames, int bit_depth, int tuning) {
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  ASSERT_EQ(avm_codec_enc_config_default(iface, cfg, usage), AVM_CODEC_OK);
  cfg->g_w = w;
  cfg->g_h = h;
  cfg->g_lag_in_frames = lag_in_frames;
  cfg->g_bit_depth = (bit_depth > 8) ? AVM_BITS_10 : AVM_BITS_8;
  cfg->g_input_bit_depth = bit_depth;
  cfg->rc_end_usage = AVM_Q;
  cfg->rc_min_quantizer = 0;
  cfg->rc_max_quantizer = 255;
  ASSERT_EQ(avm_codec_enc_init(enc, iface, cfg, 0), AVM_CODEC_OK);
  ASSERT_EQ(avm_codec_control(enc, AVME_SET_CPUUSED, 7), AVM_CODEC_OK);
  ASSERT_EQ(avm_codec_control(enc, AVME_SET_QP, 160), AVM_CODEC_OK);
  ASSERT_EQ(avm_codec_control(enc, AVME_SET_TUNING, tuning), AVM_CODEC_OK);
}

TEST(EncodeAPI, TuneVmafEndToEnd) {
  // 1. 8-bit 82x66 (non-multiple-of-64) across all active VMAF tune modes with
  // hierarchical ARFs, SEF, and temporal filtering: verify caller input pixels
  // remain untouched and all frames decode cleanly.
  for (const int tuning :
       { AVM_TUNE_VMAF_MAX_GAIN, AVM_TUNE_VMAF_NEG_MAX_GAIN }) {
    SCOPED_TRACE(tuning);
    avm_codec_ctx_t enc;
    avm_codec_enc_cfg_t cfg;
    InitVmafTestEncoder(&enc, &cfg, AVM_USAGE_GOOD_QUALITY, 82, 66, 6, 8,
                        tuning);
    ASSERT_EQ(avm_codec_control(&enc, AVME_SET_ARNR_MAXFRAMES, 3u),
              AVM_CODEC_OK);
    ASSERT_EQ(avm_codec_control(&enc, AVME_SET_ARNR_STRENGTH, 3u),
              AVM_CODEC_OK);
    ScopedVmafDecoder dec;
    dec.Init();

    avm_image_t *img = avm_img_alloc(nullptr, AVM_IMG_FMT_I420, 82, 66, 32);
    ASSERT_NE(img, nullptr);
    libavm_test::ACMRandom rnd(17 + tuning);
    int encoded_frames = 0;
    for (int f = 0; f < 8; ++f) {
      FillTestImage(img, &rnd, f, 8);
      const std::vector<uint8_t> before = SnapshotImagePlanes(img, 8);
      ASSERT_EQ(avm_codec_encode(&enc, img, f, 1, 0), AVM_CODEC_OK);
      EXPECT_EQ(SnapshotImagePlanes(img, 8), before);
      dec.DrainEncoderPackets(&enc, &encoded_frames);
    }
    dec.FlushEncoder(&enc, &encoded_frames);
    EXPECT_GT(encoded_frames, 0);
#if CONFIG_AV2_DECODER
    EXPECT_EQ(dec.decoded_frames(), 8);
#endif
    avm_img_free(img);
    dec.Destroy();
    EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  }

  // 2. 10-bit 90x70 with mid-stream tuning switch and built-in model reload.
  {
    avm_codec_ctx_t enc;
    avm_codec_enc_cfg_t cfg;
    InitVmafTestEncoder(&enc, &cfg, AVM_USAGE_GOOD_QUALITY, 90, 70, 4, 10,
                        AVM_TUNE_VMAF_NEG_MAX_GAIN);
    ScopedVmafDecoder dec;
    dec.Init();

    avm_image_t *img = avm_img_alloc(nullptr, AVM_IMG_FMT_I42016, 90, 70, 32);
    ASSERT_NE(img, nullptr);
    libavm_test::ACMRandom rnd(42);
    int encoded_frames = 0;
    for (int f = 0; f < 6; ++f) {
      if (f == 3) {
        ASSERT_EQ(
            avm_codec_control(&enc, AVME_SET_TUNING, AVM_TUNE_VMAF_MAX_GAIN),
            AVM_CODEC_OK);
        ASSERT_EQ(avm_codec_set_option(&enc, "vmaf-model-path", "vmaf_v0.6.1"),
                  AVM_CODEC_OK);
      }
      FillTestImage(img, &rnd, f, 10);
      ASSERT_EQ(avm_codec_encode(&enc, img, f, 1, 0), AVM_CODEC_OK);
      dec.DrainEncoderPackets(&enc, &encoded_frames);
    }
    dec.FlushEncoder(&enc, &encoded_frames);
    EXPECT_GE(encoded_frames, 6);
#if CONFIG_AV2_DECODER
    EXPECT_EQ(dec.decoded_frames(), 6);
#endif
    avm_img_free(img);
    dec.Destroy();
    EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  }

  // 3. Small 24x24 (<= 32px) realtime and 42x38 (33..63px) VMAF-NEG encodes.
  struct SmallFrameCase {
    unsigned int w;
    unsigned int h;
    unsigned int usage;
    int frames;
    int seed;
  };
  for (const SmallFrameCase &tc : {
           SmallFrameCase{ 24, 24, AVM_USAGE_REALTIME, 4, 99 },
           SmallFrameCase{ 42, 38, AVM_USAGE_GOOD_QUALITY, 3, 107 },
       }) {
    SCOPED_TRACE(tc.w);
    avm_codec_ctx_t enc;
    avm_codec_enc_cfg_t cfg;
    InitVmafTestEncoder(&enc, &cfg, tc.usage, tc.w, tc.h, 0, 8,
                        AVM_TUNE_VMAF_NEG_MAX_GAIN);
    ScopedVmafDecoder dec;
    dec.Init();

    avm_image_t *img = avm_img_alloc(nullptr, AVM_IMG_FMT_I420, tc.w, tc.h, 32);
    ASSERT_NE(img, nullptr);
    libavm_test::ACMRandom rnd(tc.seed);
    int encoded_frames = 0;
    for (int f = 0; f < tc.frames; ++f) {
      FillTestImage(img, &rnd, f, 8);
      ASSERT_EQ(avm_codec_encode(&enc, img, f, 1, 0), AVM_CODEC_OK);
      dec.DrainEncoderPackets(&enc, &encoded_frames);
    }
    dec.FlushEncoder(&enc, &encoded_frames);
    EXPECT_GE(encoded_frames, tc.frames);
#if CONFIG_AV2_DECODER
    EXPECT_EQ(dec.decoded_frames(), tc.frames);
#endif
    avm_img_free(img);
    dec.Destroy();
    EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  }

  // 4a. Dynamic downscale/upscale bounce (160x160 -> 64x64 -> 160x160) across
  // both VMAF modes (regression test for H1 copy_and_extend_frame).
  for (const int tuning :
       { AVM_TUNE_VMAF_MAX_GAIN, AVM_TUNE_VMAF_NEG_MAX_GAIN }) {
    SCOPED_TRACE(tuning);
    avm_codec_ctx_t enc;
    avm_codec_enc_cfg_t cfg;
    InitVmafTestEncoder(&enc, &cfg, AVM_USAGE_GOOD_QUALITY, 160, 160, 0, 8,
                        tuning);
    ASSERT_EQ(avm_codec_control(&enc, AV2E_SET_ENABLE_RESTORATION, 0u),
              AVM_CODEC_OK);
    ScopedVmafDecoder dec;
    dec.Init();

    avm_image_t *img_large =
        avm_img_alloc(nullptr, AVM_IMG_FMT_I420, 160, 160, 32);
    avm_image_t *img_small =
        avm_img_alloc(nullptr, AVM_IMG_FMT_I420, 64, 64, 32);
    ASSERT_NE(img_large, nullptr);
    ASSERT_NE(img_small, nullptr);
    libavm_test::ACMRandom rnd(123 + tuning);
    int encoded_frames = 0;
    for (int f = 0; f < 6; ++f) {
      if (f == 2) {
        cfg.g_w = 64;
        cfg.g_h = 64;
        ASSERT_EQ(avm_codec_enc_config_set(&enc, &cfg), AVM_CODEC_OK);
      } else if (f == 4) {
        cfg.g_w = 160;
        cfg.g_h = 160;
        ASSERT_EQ(avm_codec_enc_config_set(&enc, &cfg), AVM_CODEC_OK);
      }
      avm_image_t *img = (f >= 2 && f < 4) ? img_small : img_large;
      FillTestImage(img, &rnd, f, 8);
      ASSERT_EQ(avm_codec_encode(&enc, img, f, 1, 0), AVM_CODEC_OK);
      dec.DrainEncoderPackets(&enc, &encoded_frames);
    }
    dec.FlushEncoder(&enc, &encoded_frames);
    EXPECT_GE(encoded_frames, 6);
#if CONFIG_AV2_DECODER
    EXPECT_EQ(dec.decoded_frames(), 6);
#endif
    avm_img_free(img_large);
    avm_img_free(img_small);
    dec.Destroy();
    EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  }

  // 4b. Downscale (160x160 -> 64x64) followed by chained upscale (96x96 ->
  // 160x160 with fixed 128x128 superblocks so av2_change_config clears
  // initial_dimensions on 96x96 and defers 160x160 compressor buffer
  // reallocation to av2_setup_frame): regression test for M1, staying within
  // initial 160x160 compressor dimensions.
  {
    avm_codec_ctx_t enc;
    avm_codec_enc_cfg_t cfg;
    InitVmafTestEncoder(&enc, &cfg, AVM_USAGE_GOOD_QUALITY, 160, 160, 0, 8,
                        AVM_TUNE_VMAF_MAX_GAIN);
    ASSERT_EQ(avm_codec_control(&enc, AV2E_SET_ENABLE_RESTORATION, 0u),
              AVM_CODEC_OK);
    ScopedVmafDecoder dec;
    dec.Init();

    avm_image_t *img_large =
        avm_img_alloc(nullptr, AVM_IMG_FMT_I420, 160, 160, 32);
    avm_image_t *img_small =
        avm_img_alloc(nullptr, AVM_IMG_FMT_I420, 64, 64, 32);
    ASSERT_NE(img_large, nullptr);
    ASSERT_NE(img_small, nullptr);
    libavm_test::ACMRandom rnd(456);
    int encoded_frames = 0;

    FillTestImage(img_large, &rnd, 0, 8);
    ASSERT_EQ(avm_codec_encode(&enc, img_large, 0, 1, 0), AVM_CODEC_OK);
    dec.DrainEncoderPackets(&enc, &encoded_frames);

    cfg.g_w = 64;
    cfg.g_h = 64;
    ASSERT_EQ(avm_codec_enc_config_set(&enc, &cfg), AVM_CODEC_OK);
    FillTestImage(img_small, &rnd, 1, 8);
    ASSERT_EQ(avm_codec_encode(&enc, img_small, 1, 1, 0), AVM_CODEC_OK);
    dec.DrainEncoderPackets(&enc, &encoded_frames);

    ASSERT_EQ(avm_codec_control(
                  &enc, AV2E_SET_SUPERBLOCK_SIZE,
                  static_cast<unsigned int>(AVM_SUPERBLOCK_SIZE_128X128)),
              AVM_CODEC_OK);
    cfg.g_w = 96;
    cfg.g_h = 96;
    ASSERT_EQ(avm_codec_enc_config_set(&enc, &cfg), AVM_CODEC_OK);
    cfg.g_w = 160;
    cfg.g_h = 160;
    ASSERT_EQ(avm_codec_enc_config_set(&enc, &cfg), AVM_CODEC_OK);

    for (int f = 2; f < 4; ++f) {
      FillTestImage(img_large, &rnd, f, 8);
      ASSERT_EQ(avm_codec_encode(&enc, img_large, f, 1, 0), AVM_CODEC_OK);
      dec.DrainEncoderPackets(&enc, &encoded_frames);
    }
    dec.FlushEncoder(&enc, &encoded_frames);
    EXPECT_GE(encoded_frames, 4);
#if CONFIG_AV2_DECODER
    EXPECT_EQ(dec.decoded_frames(), 4);
#endif
    avm_img_free(img_large);
    avm_img_free(img_small);
    dec.Destroy();
    EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  }

  // 4c. Large-ratio realtime dynamic downscale (640x720 -> 640x80, lag=0)
  // across both VMAF modes: regression test for gaussian_blur() destination
  // bounds when lookahead buffers retain the larger initial allocation height.
  for (const int tuning :
       { AVM_TUNE_VMAF_MAX_GAIN, AVM_TUNE_VMAF_NEG_MAX_GAIN }) {
    SCOPED_TRACE(tuning);
    avm_codec_ctx_t enc;
    avm_codec_enc_cfg_t cfg;
    InitVmafTestEncoder(&enc, &cfg, AVM_USAGE_REALTIME, 640, 720, 0, 8, tuning);
    ASSERT_EQ(avm_codec_control(&enc, AVME_SET_CPUUSED, 9), AVM_CODEC_OK);
    ASSERT_EQ(avm_codec_control(&enc, AV2E_SET_ENABLE_RESTORATION, 0u),
              AVM_CODEC_OK);
    ScopedVmafDecoder dec;
    dec.Init();

    avm_image_t *img_tall =
        avm_img_alloc(nullptr, AVM_IMG_FMT_I420, 640, 720, 32);
    avm_image_t *img_short =
        avm_img_alloc(nullptr, AVM_IMG_FMT_I420, 640, 80, 32);
    ASSERT_NE(img_tall, nullptr);
    ASSERT_NE(img_short, nullptr);
    libavm_test::ACMRandom rnd(789 + tuning);
    int encoded_frames = 0;
    for (int f = 0; f < 4; ++f) {
      if (f == 2) {
        cfg.g_w = 640;
        cfg.g_h = 80;
        ASSERT_EQ(avm_codec_enc_config_set(&enc, &cfg), AVM_CODEC_OK);
      }
      avm_image_t *img = (f < 2) ? img_tall : img_short;
      FillTestImage(img, &rnd, f, 8);
      ASSERT_EQ(avm_codec_encode(&enc, img, f, 1, 0), AVM_CODEC_OK);
      dec.DrainEncoderPackets(&enc, &encoded_frames);
    }
    dec.FlushEncoder(&enc, &encoded_frames);
    EXPECT_GE(encoded_frames, 4);
#if CONFIG_AV2_DECODER
    EXPECT_EQ(dec.decoded_frames(), 4);
#endif
    avm_img_free(img_tall);
    avm_img_free(img_short);
    dec.Destroy();
    EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  }

  // 5. Verify rc_min_quantizer / rc_max_quantizer bounds are respected by
  // av2_get_vmaf_base_qindex() across both VMAF modes in VBR mode.
  for (const int tuning :
       { AVM_TUNE_VMAF_MAX_GAIN, AVM_TUNE_VMAF_NEG_MAX_GAIN }) {
    SCOPED_TRACE(tuning);
    avm_codec_iface_t *iface = avm_codec_av2_cx();
    avm_codec_enc_cfg_t cfg;
    ASSERT_EQ(avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY),
              AVM_CODEC_OK);
    cfg.g_w = 64;
    cfg.g_h = 64;
    cfg.g_lag_in_frames = 0;
    cfg.rc_end_usage = AVM_VBR;
    cfg.rc_target_bitrate = 20;
    cfg.rc_min_quantizer = 100;
    cfg.rc_max_quantizer = 130;
    avm_codec_ctx_t enc;
    ASSERT_EQ(avm_codec_enc_init(&enc, iface, &cfg, 0), AVM_CODEC_OK);
    ASSERT_EQ(avm_codec_control(&enc, AVME_SET_CPUUSED, 7), AVM_CODEC_OK);
    ASSERT_EQ(avm_codec_control(&enc, AVME_SET_TUNING, tuning), AVM_CODEC_OK);
    ScopedVmafDecoder dec;
    dec.Init();

    avm_image_t *img = avm_img_alloc(nullptr, AVM_IMG_FMT_I420, 64, 64, 32);
    ASSERT_NE(img, nullptr);
    libavm_test::ACMRandom rnd(901 + tuning);
    int encoded_frames = 0;
    for (int f = 0; f < 4; ++f) {
      FillTestImage(img, &rnd, f, 8);
      ASSERT_EQ(avm_codec_encode(&enc, img, f, 1, 0), AVM_CODEC_OK);
      int base_q = -1;
      ASSERT_EQ(avm_codec_control(&enc, AVME_GET_LAST_QUANTIZER, &base_q),
                AVM_CODEC_OK);
      EXPECT_GE(base_q, 100);
      EXPECT_LE(base_q, 130);
      dec.DrainEncoderPackets(&enc, &encoded_frames);
    }
    dec.FlushEncoder(&enc, &encoded_frames);
    EXPECT_GE(encoded_frames, 4);
#if CONFIG_AV2_DECODER
    EXPECT_EQ(dec.decoded_frames(), 4);
#endif
    avm_img_free(img);
    dec.Destroy();
    EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
  }
}
#endif  // CONFIG_TUNE_VMAF

TEST(EncodeAPI, TwoPassInvalidStats) {
  constexpr unsigned int kWidth = 64;
  constexpr unsigned int kHeight = 64;
  constexpr unsigned int kNumFrames = 4;

  avm_codec_iface_t *iface = avm_codec_av2_cx();
  ASSERT_NE(iface, nullptr);

  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_timebase.num = 1;
  cfg.g_timebase.den = 30;
  cfg.g_pass = AVM_RC_FIRST_PASS;
  cfg.rc_end_usage = AVM_VBR;
  cfg.rc_target_bitrate = 150;
  cfg.g_lag_in_frames = 4;

  avm_codec_ctx_t enc;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AVME_SET_CPUUSED, 7));

  avm_image_t *img =
      avm_img_alloc(nullptr, AVM_IMG_FMT_I420, kWidth, kHeight, 32);
  ASSERT_NE(img, nullptr);

  std::vector<uint8_t> stats_buf;
  size_t stats_pkt_sz = 0;
  unsigned int stats_pkt_count = 0;
  unsigned int frame_pkt_count = 0;

  auto drain_pass1 = [&]() {
    avm_codec_iter_t iter = nullptr;
    while (const avm_codec_cx_pkt_t *pkt = avm_codec_get_cx_data(&enc, &iter)) {
      if (pkt->kind == AVM_CODEC_STATS_PKT) {
        ++stats_pkt_count;
        const size_t sz = pkt->data.twopass_stats.sz;
        ASSERT_GT(sz, 0u);
        if (stats_pkt_sz == 0) {
          stats_pkt_sz = sz;
        } else {
          EXPECT_EQ(sz, stats_pkt_sz);
        }
        const auto *bytes =
            reinterpret_cast<const uint8_t *>(pkt->data.twopass_stats.buf);
        stats_buf.insert(stats_buf.end(), bytes, bytes + sz);
      } else if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) {
        ++frame_pkt_count;
      }
    }
  };

  for (unsigned int f = 0; f < kNumFrames; ++f) {
    for (int p = 0; p < 3; ++p) {
      const int h =
          (p == 0) ? static_cast<int>(kHeight) : static_cast<int>(kHeight / 2);
      const int w =
          (p == 0) ? static_cast<int>(kWidth) : static_cast<int>(kWidth / 2);
      for (int y = 0; y < h; ++y) {
        memset(img->planes[p] + y * img->stride[p],
               static_cast<int>((64 + f * 24 + y) & 0xff), w);
      }
    }
    ASSERT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, img, f, 1, 0));
    ASSERT_NO_FATAL_FAILURE(drain_pass1());
  }
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, nullptr, 0, 0, 0));
  ASSERT_NO_FATAL_FAILURE(drain_pass1());
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));

  ASSERT_EQ(frame_pkt_count, 0u);
  ASSERT_EQ(stats_pkt_count, kNumFrames + 1);
  ASSERT_EQ(stats_buf.size(), (kNumFrames + 1) * stats_pkt_sz);

  cfg.g_pass = AVM_RC_LAST_PASS;

  // NULL buffer.
  cfg.rc_twopass_stats_in.buf = nullptr;
  cfg.rc_twopass_stats_in.sz = 0;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, iface, &cfg, 0));

  // Truncated packet.
  cfg.rc_twopass_stats_in.buf = stats_buf.data();
  cfg.rc_twopass_stats_in.sz = stats_buf.size() - 1;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, iface, &cfg, 0));

  // Fewer than two packets.
  cfg.rc_twopass_stats_in.buf = stats_buf.data();
  cfg.rc_twopass_stats_in.sz = stats_pkt_sz;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, iface, &cfg, 0));

  // Missing EOS summary packet.
  cfg.rc_twopass_stats_in.buf = stats_buf.data();
  cfg.rc_twopass_stats_in.sz = kNumFrames * stats_pkt_sz;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_init(&enc, iface, &cfg, 0));

  // Valid stats buffer succeeds.
  cfg.rc_twopass_stats_in.buf = stats_buf.data();
  cfg.rc_twopass_stats_in.sz = stats_buf.size();
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
  avm_img_free(img);
}

// Regression test for superblock recode abort in the fast two-pass dry pass.
// Frames 0 and 3 share a high-contrast texture while the intervening frames are
// flat: on frame 3, the closest refs (ranks 0 and 1) are flat and far worse
// than the keyframe (rank >= 2), so init_mode_skip_mask() sets
// INTER_NEAR_GLOBAL on ranks 0/1, dry-pass ref_rank_cap skips rank >= 2, NEWMV
// on the flat refs yields illegal zero MVD, and the TPL NN skips intra
// fallback. Previously this exhausted both attempts and aborted with
// "The same superblock is recoded twice. Infinite loop detected?".
TEST(EncodeAPI, DryPassSuperblockRecodeNoAbort) {
  constexpr unsigned int kWidth = 128;
  constexpr unsigned int kHeight = 128;
  constexpr int kNumFrames = 7;

  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY),
            AVM_CODEC_OK);
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_threads = 1;
  cfg.g_lag_in_frames = kNumFrames;
  cfg.rc_end_usage = AVM_Q;

  avm_codec_ctx_t enc;
  ASSERT_EQ(avm_codec_enc_init(&enc, iface, &cfg, 0), AVM_CODEC_OK);
  ASSERT_EQ(avm_codec_set_option(&enc, "enable-tip", "0"), AVM_CODEC_OK);
  ASSERT_EQ(avm_codec_control(&enc, AVME_SET_CPUUSED, 7), AVM_CODEC_OK);
  ASSERT_EQ(avm_codec_control(&enc, AVME_SET_QP, 120), AVM_CODEC_OK);

#if CONFIG_AV2_DECODER
  avm_codec_ctx_t dec;
  ASSERT_EQ(avm_codec_dec_init(&dec, avm_codec_av2_dx(), nullptr, 0),
            AVM_CODEC_OK);
  int decoded_frames = 0;
#endif

  avm_image_t *img_tex =
      avm_img_alloc(nullptr, AVM_IMG_FMT_I420, kWidth, kHeight, 1);
  avm_image_t *img_flat =
      avm_img_alloc(nullptr, AVM_IMG_FMT_I420, kWidth, kHeight, 1);
  ASSERT_NE(img_tex, nullptr);
  ASSERT_NE(img_flat, nullptr);

  libavm_test::ACMRandom rnd(42);
  for (unsigned int r = 0; r < kHeight; ++r) {
    uint8_t *row =
        img_tex->planes[AVM_PLANE_Y] + r * img_tex->stride[AVM_PLANE_Y];
    for (unsigned int c = 0; c < kWidth; ++c) {
      row[c] = static_cast<uint8_t>(16 + rnd.PseudoUniform(220));
    }
    memset(img_flat->planes[AVM_PLANE_Y] + r * img_flat->stride[AVM_PLANE_Y],
           16, kWidth);
  }
  for (int p = AVM_PLANE_U; p <= AVM_PLANE_V; ++p) {
    for (unsigned int r = 0; r < kHeight / 2; ++r) {
      memset(img_tex->planes[p] + r * img_tex->stride[p], 128, kWidth / 2);
      memset(img_flat->planes[p] + r * img_flat->stride[p], 128, kWidth / 2);
    }
  }

  int encoded_packets = 0;
  auto drain_packets = [&]() -> bool {
    avm_codec_iter_t iter = nullptr;
    const avm_codec_cx_pkt_t *pkt;
    bool got_data = false;
    while ((pkt = avm_codec_get_cx_data(&enc, &iter)) != nullptr) {
      got_data = true;
      if (pkt->kind == AVM_CODEC_CX_FRAME_PKT) {
        ++encoded_packets;
#if CONFIG_AV2_DECODER
        EXPECT_EQ(avm_codec_decode(
                      &dec, static_cast<const uint8_t *>(pkt->data.frame.buf),
                      pkt->data.frame.sz, nullptr),
                  AVM_CODEC_OK);
        avm_codec_iter_t dec_iter = nullptr;
        while (avm_codec_get_frame(&dec, &dec_iter) != nullptr) {
          ++decoded_frames;
        }
#endif
      }
    }
    return got_data;
  };

  bool ok = true;
  for (int f = 0; f < kNumFrames && ok; ++f) {
    avm_image_t *src = (f == 0 || f == 3) ? img_tex : img_flat;
    const avm_codec_err_t res = avm_codec_encode(&enc, src, f, 1, 0);
    EXPECT_EQ(res, AVM_CODEC_OK) << avm_codec_error_detail(&enc);
    if (res != AVM_CODEC_OK) {
      ok = false;
      break;
    }
    drain_packets();
  }
  while (ok) {
    const avm_codec_err_t res = avm_codec_encode(&enc, nullptr, 0, 0, 0);
    EXPECT_EQ(res, AVM_CODEC_OK) << avm_codec_error_detail(&enc);
    if (res != AVM_CODEC_OK) {
      ok = false;
      break;
    }
    if (!drain_packets()) break;
  }
  if (ok) {
    EXPECT_GT(encoded_packets, 0);
#if CONFIG_AV2_DECODER
    EXPECT_EQ(decoded_frames, kNumFrames);
#endif
  }

  avm_img_free(img_tex);
  avm_img_free(img_flat);
#if CONFIG_AV2_DECODER
  EXPECT_EQ(avm_codec_destroy(&dec), AVM_CODEC_OK);
#endif
  EXPECT_EQ(avm_codec_destroy(&enc), AVM_CODEC_OK);
}

#if !CONFIG_MULTITHREAD
TEST(EncodeAPI, ClampThreadsWhenSingleThreaded) {
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_config_default(iface, &cfg, 0));
  cfg.g_threads = 4;

  avm_codec_ctx_t enc;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  EXPECT_EQ(enc.config.enc->g_threads, 1u);

  // Also verify avm_codec_enc_config_set() clamps g_threads to 1.
  cfg.g_threads = 2;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_config_set(&enc, &cfg));
  EXPECT_EQ(enc.config.enc->g_threads, 1u);

  // Values above MAX_NUM_THREADS are still rejected.
  cfg.g_threads = 65;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_config_set(&enc, &cfg));

  EXPECT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
}
#endif  // !CONFIG_MULTITHREAD

TEST(EncodeAPI, ZeroFrameFlushMultiThread) {
  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_config_default(iface, &cfg, 0));
  cfg.g_threads = 2;
  avm_codec_ctx_t enc;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AV2E_SET_TILE_COLUMNS, 1));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, nullptr, 0, 0, 0));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
}

#if CONFIG_12BIT_PROFILE
// A configuration change that fails inside av2_change_config() must be
// reported to the caller, and the encoder must refuse further calls instead of
// running with a partially applied configuration.
TEST(EncodeAPI, PostInitConfigFailureIsReported) {
  constexpr unsigned int kWidth = 64;
  constexpr unsigned int kHeight = 64;
  std::vector<uint8_t> buf(kWidth * kHeight * 3 / 2, 0);
  avm_image_t img;
  ASSERT_EQ(&img, avm_img_wrap(&img, AVM_IMG_FMT_I420, kWidth, kHeight, 1,
                               buf.data()));

  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.g_profile = 0;
  cfg.g_bit_depth = AVM_BITS_8;
  cfg.g_input_bit_depth = AVM_BITS_8;
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_lag_in_frames = 0;
  cfg.g_threads = 1;

  avm_codec_ctx_t enc;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, &img, 0, 1, 0));

  // 12-bit content requires the 12-bit profile, so this fails in
  // av2_change_config().
  cfg.g_bit_depth = AVM_BITS_12;
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_config_set(&enc, &cfg));

  // The partially reconfigured encoder must not be used any further.
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_encode(&enc, &img, 1, 1, 0));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM, avm_codec_enc_config_set(&enc, &cfg));

  // A rejected change must not take ownership of the new path, or the caller
  // and avm_codec_destroy() would both free it.
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM,
            avm_codec_control(&enc, AV2E_SET_VMAF_MODEL_PATH,
                              "/tmp/rejected_vmaf_model.json"));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM,
            avm_codec_set_option(&enc, "vmaf-model-path",
                                 "/tmp/rejected_vmaf_model.json"));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
}
#endif  // CONFIG_12BIT_PROFILE

// A rejected option must leave the encoder usable.
TEST(EncodeAPI, RejectedOptionKeepsEncoderUsable) {
  constexpr unsigned int kWidth = 64;
  constexpr unsigned int kHeight = 64;
  std::vector<uint8_t> buf(kWidth * kHeight * 3 / 2, 0);
  avm_image_t img;
  ASSERT_EQ(&img, avm_img_wrap(&img, AVM_IMG_FMT_I420, kWidth, kHeight, 1,
                               buf.data()));

  avm_codec_iface_t *iface = avm_codec_av2_cx();
  avm_codec_enc_cfg_t cfg;
  ASSERT_EQ(AVM_CODEC_OK,
            avm_codec_enc_config_default(iface, &cfg, AVM_USAGE_GOOD_QUALITY));
  cfg.g_w = kWidth;
  cfg.g_h = kHeight;
  cfg.g_lag_in_frames = 0;
  cfg.g_threads = 1;

  avm_codec_ctx_t enc;
  ASSERT_EQ(AVM_CODEC_OK, avm_codec_enc_init(&enc, iface, &cfg, 0));
  EXPECT_EQ(AVM_CODEC_INVALID_PARAM,
            avm_codec_control(&enc, AVME_SET_TUNING, 3));

  EXPECT_EQ(AVM_CODEC_OK, avm_codec_encode(&enc, &img, 0, 1, 0));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_control(&enc, AVME_SET_CPUUSED, 3));
  EXPECT_EQ(AVM_CODEC_OK, avm_codec_destroy(&enc));
}

}  // namespace
