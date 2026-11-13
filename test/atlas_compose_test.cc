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

#include <string.h>

#include "avm/avm_image.h"
#include "avm/avmdx.h"
#include "common/atlas_compose.h"
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

namespace {

// A 16-bit storage image filled with one value per plane.
class Image {
 public:
  Image(int w, int h, int bit_depth, int y, int u, int v,
        avm_img_fmt_t fmt = AVM_IMG_FMT_I42016) {
    img_ = avm_img_alloc(NULL, fmt, w, h, 16);
    img_->bit_depth = bit_depth;
    Fill(0, y);
    Fill(1, u);
    Fill(2, v);
  }
  ~Image() { avm_img_free(img_); }
  avm_image_t *get() { return img_; }
  void Fill(int plane, int val) {
    const int w = avm_img_plane_width(img_, plane);
    const int h = avm_img_plane_height(img_, plane);
    for (int r = 0; r < h; r++) {
      uint16_t *row = Row(plane, r);
      for (int c = 0; c < w; c++) row[c] = (uint16_t)val;
    }
  }
  uint16_t *Row(int plane, int r) {
    return (uint16_t *)(img_->planes[plane] +
                        (ptrdiff_t)r * img_->stride[plane]);
  }
  int Y(int x, int y) { return Row(0, y)[x]; }
  int U(int x, int y) { return Row(1, y)[x]; }

 private:
  avm_image_t *img_;
};

// The atlas as AV2D_GET_ATLAS_INFO reports it.
struct Atlas {
  avm_atlas_info_t info;
  Atlas(int mode, int w, int h) {
    memset(&info, 0, sizeof(info));
    info.atlas_segment_mode_idc = mode;
    info.atlas_width = w;
    info.atlas_height = h;
  }
  void Seg(int x, int y, int w, int h, int alpha = 0) {
    const int i = info.num_segments++;
    info.segments[i].xlayer_id = i;
    info.segments[i].pos_x = x;
    info.segments[i].pos_y = y;
    info.segments[i].width = w;
    info.segments[i].height = h;
    info.segments[i].alpha_segment_flag = alpha;
  }
  void Background(int r, int g, int b) {
    info.background_present = 1;
    info.background_red = r;
    info.background_green = g;
    info.background_blue = b;
  }
};

const int kMulti = 3, kMultiAlpha = 4;
// The background when none is signalled: red = green = blue = 16 converted
// with BT.709 limited range (Y = 30 at 8 bits, 119 at 10 bits; U = V = 128
// scaled to the bit depth).
const int kBg8 = 30, kBg10 = 119;

TEST(AtlasComposeTest, TwoSegmentsSideBySide) {
  Atlas a(kMulti, 64, 32);
  a.Seg(0, 0, 32, 32);
  a.Seg(32, 0, 32, 32);
  Image s0(32, 32, 10, 100, 110, 120), s1(32, 32, 10, 200, 210, 220);
  Image canvas(64, 32, 10, 0, 0, 0);
  const avm_image_t *src[2] = { s0.get(), s1.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(0, 0), 100);
  EXPECT_EQ(canvas.Y(31, 31), 100);
  EXPECT_EQ(canvas.Y(32, 0), 200);
  EXPECT_EQ(canvas.Y(63, 31), 200);
  EXPECT_EQ(canvas.U(15, 15), 110);
  EXPECT_EQ(canvas.U(16, 0), 210);
}

TEST(AtlasComposeTest, DefaultBackgroundIsRgb16) {
  Atlas a(kMulti, 64, 64);
  a.Seg(16, 16, 32, 32);
  Image s0(32, 32, 10, 500, 510, 520);
  Image canvas(64, 64, 10, 7, 7, 7);
  const avm_image_t *src[1] = { s0.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(0, 0), kBg10);
  EXPECT_EQ(canvas.U(0, 0), 512);  // 128 at 10 bits
  EXPECT_EQ(canvas.Y(63, 63), kBg10);
  EXPECT_EQ(canvas.Y(16, 16), 500);
  EXPECT_EQ(canvas.Y(47, 47), 500);
  EXPECT_EQ(canvas.Y(48, 48), kBg10);
}

TEST(AtlasComposeTest, SignalledBackgroundUsesBt709) {
  Atlas a(kMulti, 32, 32);
  a.Background(255, 255, 255);
  Image canvas(32, 32, 8, 0, 0, 0);
  ASSERT_EQ(atlas_compose_frame(&a.info, NULL, canvas.get()), -1);
  const avm_image_t *none[1] = { NULL };
  ASSERT_EQ(atlas_compose_frame(&a.info, none, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(5, 5), 235);  // white, limited range
  EXPECT_EQ(canvas.U(2, 2), 128);
  a.Background(0, 0, 0);
  ASSERT_EQ(atlas_compose_frame(&a.info, none, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(5, 5), 16);
}

TEST(AtlasComposeTest, MissingFrameLeavesBackground) {
  Atlas a(kMulti, 64, 32);
  a.Seg(0, 0, 32, 32);
  a.Seg(32, 0, 32, 32);
  Image s0(32, 32, 8, 100, 110, 120);
  Image canvas(64, 32, 8, 0, 0, 0);
  const avm_image_t *src[2] = { s0.get(), NULL };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(0, 0), 100);
  EXPECT_EQ(canvas.Y(40, 10), kBg8);
}

TEST(AtlasComposeTest, SegmentIsClippedToCanvas) {
  Atlas a(kMulti, 40, 40);
  a.Seg(24, 24, 32, 32);  // extends past the canvas
  Image s0(32, 32, 8, 99, 99, 99);
  Image canvas(40, 40, 8, 0, 0, 0);
  const avm_image_t *src[1] = { s0.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(39, 39), 99);
  EXPECT_EQ(canvas.Y(23, 23), kBg8);
}

TEST(AtlasComposeTest, LaterSegmentOverwritesEarlier) {
  Atlas a(kMulti, 32, 32);
  a.Seg(0, 0, 32, 32);
  a.Seg(8, 8, 16, 16);
  Image s0(32, 32, 8, 50, 60, 70), s1(16, 16, 8, 150, 160, 170);
  Image canvas(32, 32, 8, 0, 0, 0);
  const avm_image_t *src[2] = { s0.get(), s1.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(0, 0), 50);
  EXPECT_EQ(canvas.Y(10, 10), 150);
}

TEST(AtlasComposeTest, ResamplesToSegmentSize) {
  Atlas a(kMulti, 64, 64);
  a.Seg(0, 0, 64, 64);
  Image s0(16, 16, 8, 120, 130, 140);  // a flat frame stays flat when scaled
  Image canvas(64, 64, 8, 0, 0, 0);
  const avm_image_t *src[1] = { s0.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(0, 0), 120);
  EXPECT_EQ(canvas.Y(63, 63), 120);
  EXPECT_EQ(canvas.U(31, 31), 130);
}

TEST(AtlasComposeTest, DownscaleKeepsFlatValue) {
  Atlas a(kMulti, 16, 16);
  a.Seg(0, 0, 16, 16);
  Image s0(48, 40, 8, 77, 88, 99);
  Image canvas(16, 16, 8, 0, 0, 0);
  const avm_image_t *src[1] = { s0.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(8, 8), 77);
  EXPECT_EQ(canvas.U(4, 4), 88);
}

TEST(AtlasComposeTest, MixedBitDepthIsScaledToCanvas) {
  Atlas a(kMulti, 64, 32);
  a.Seg(0, 0, 32, 32);
  a.Seg(32, 0, 32, 32);
  Image s0(32, 32, 8, 100, 128, 128), s1(32, 32, 10, 801, 512, 512);
  Image canvas(64, 32, 10, 0, 0, 0);
  const avm_image_t *src[2] = { s0.get(), s1.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(0, 0), 400);  // 8 -> 10 bits: shift left by 2
  EXPECT_EQ(canvas.Y(40, 0), 801);
  // A deeper frame on a shallower canvas is rounded down.
  Image canvas8(64, 32, 8, 0, 0, 0);
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas8.get()), 0);
  EXPECT_EQ(canvas8.Y(40, 0), 200);  // (801 + 2) >> 2
}

TEST(AtlasComposeTest, ChromaFormatMismatchFails) {
  Atlas a(kMulti, 32, 32);
  a.Seg(0, 0, 32, 32);
  Image s0(32, 32, 8, 1, 2, 3, AVM_IMG_FMT_I44416);
  Image canvas(32, 32, 8, 0, 0, 0);
  const avm_image_t *src[1] = { s0.get() };
  EXPECT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), -1);
}

TEST(AtlasComposeTest, WrongModeFails) {
  Atlas a(1, 32, 32);  // Basic atlas
  a.Seg(0, 0, 32, 32);
  Image s0(32, 32, 8, 1, 2, 3), canvas(32, 32, 8, 0, 0, 0);
  const avm_image_t *src[1] = { s0.get() };
  EXPECT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), -1);
}

// The blend is Round2( ( alphaMax - a ) * canvas + a * texture, bd ) with
// alphaMax = ( 1 << bd ) - 1, as in the specification; at 8 bits:
static int Blend(int bg, int a, int fg) {
  return ((255 - a) * bg + a * fg + 128) >> 8;
}

TEST(AtlasComposeTest, AlphaBlend) {
  Atlas a(kMultiAlpha, 32, 32);
  a.Seg(0, 0, 32, 32, 1);  // matte
  a.Seg(0, 0, 32, 32);     // texture
  Image matte(32, 32, 8, 128, 128, 128), tex(32, 32, 8, 200, 210, 220);
  Image canvas(32, 32, 8, 0, 0, 0);
  const avm_image_t *src[2] = { matte.get(), tex.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(10, 10), Blend(kBg8, 128, 200));
  EXPECT_EQ(canvas.U(5, 5), Blend(128, 128, 210));
}

TEST(AtlasComposeTest, AlphaZeroAndMaxFollowTheSpecificationFormula) {
  Atlas a(kMultiAlpha, 32, 32);
  a.Seg(0, 0, 32, 32, 1);
  a.Seg(0, 0, 32, 32);
  Image matte(32, 32, 8, 0, 128, 128), tex(32, 32, 8, 200, 210, 220);
  Image canvas(32, 32, 8, 0, 0, 0);
  const avm_image_t *src[2] = { matte.get(), tex.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(10, 10), Blend(kBg8, 0, 200));
  matte.Fill(0, 255);
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  // An opaque matte (255) is one step darker than the texture: 255 * 200 / 256.
  EXPECT_EQ(canvas.Y(10, 10), Blend(kBg8, 255, 200));
  EXPECT_EQ(canvas.Y(10, 10), 199);
}

TEST(AtlasComposeTest, TextureOpaqueOutsideMatte) {
  Atlas a(kMultiAlpha, 32, 32);
  a.Seg(0, 0, 16, 32, 1);  // the matte covers the left half
  a.Seg(0, 0, 32, 32);
  Image matte(16, 32, 8, 0, 128, 128), tex(32, 32, 8, 200, 210, 220);
  Image canvas(32, 32, 8, 0, 0, 0);
  const avm_image_t *src[2] = { matte.get(), tex.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(5, 5), Blend(kBg8, 0, 200));     // transparent
  EXPECT_EQ(canvas.Y(20, 5), Blend(kBg8, 255, 200));  // outside: alphaMax
  EXPECT_EQ(canvas.U(10, 2), Blend(128, 255, 210));
}

TEST(AtlasComposeTest, AlphaMatteAtOtherBitDepthAndSize) {
  Atlas a(kMultiAlpha, 32, 32);
  a.Seg(0, 0, 16, 16, 1);  // 16x16 matte stretched over the texture
  a.Seg(0, 0, 32, 32);
  Image matte(16, 16, 10, 512, 512, 512), tex(32, 32, 10, 800, 512, 512);
  Image canvas(32, 32, 10, 0, 0, 0);
  const avm_image_t *src[2] = { matte.get(), tex.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  // Inside the matte rectangle: about half-way between the background and 800
  // (alphaMax is 1023 at 10 bits).
  EXPECT_EQ(canvas.Y(4, 4), ((1023 - 512) * kBg10 + 512 * 800 + 512) >> 10);
}

TEST(AtlasComposeTest, LastSegmentCannotBeAnAlphaSegment) {
  Atlas a(kMultiAlpha, 32, 32);
  a.Seg(0, 0, 32, 32, 1);
  Image matte(32, 32, 8, 1, 2, 3), canvas(32, 32, 8, 0, 0, 0);
  const avm_image_t *src[1] = { matte.get() };
  EXPECT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), -1);
}

TEST(AtlasComposeTest, MissingMatteSkipsTheTexture) {
  Atlas a(kMultiAlpha, 32, 32);
  a.Seg(0, 0, 32, 32, 1);
  a.Seg(0, 0, 32, 32);
  Image tex(32, 32, 8, 200, 210, 220), canvas(32, 32, 8, 0, 0, 0);
  const avm_image_t *src[2] = { NULL, tex.get() };
  ASSERT_EQ(atlas_compose_frame(&a.info, src, canvas.get()), 0);
  EXPECT_EQ(canvas.Y(10, 10), kBg8);
}

TEST(AtlasResampleImageTest, SizesFormatAndFlatValues) {
  Image src(48, 40, 10, 700, 300, 400);
  src.get()->xlayer_id = 3;
  src.get()->mlayer_id = 1;
  avm_image_t *up = atlas_resample_image(src.get(), 96, 80);
  ASSERT_NE(up, nullptr);
  EXPECT_EQ(up->d_w, 96u);
  EXPECT_EQ(up->d_h, 80u);
  EXPECT_EQ(up->fmt, src.get()->fmt);
  EXPECT_EQ(up->bit_depth, 10u);
  EXPECT_EQ(up->xlayer_id, 3);
  EXPECT_EQ(up->mlayer_id, 1);
  EXPECT_EQ(avm_img_plane_width(up, 1), 48);
  EXPECT_EQ(avm_img_plane_height(up, 1), 40);
  EXPECT_EQ(((uint16_t *)up->planes[0])[5], 700);
  EXPECT_EQ(((uint16_t *)(up->planes[1] + 7 * up->stride[1]))[9], 300);
  EXPECT_EQ(((uint16_t *)(up->planes[2] + 7 * up->stride[2]))[9], 400);
  avm_img_free(up);
  avm_image_t *down = atlas_resample_image(src.get(), 17, 13);
  ASSERT_NE(down, nullptr);
  EXPECT_EQ(((uint16_t *)down->planes[0])[3], 700);
  avm_img_free(down);
}

TEST(AtlasResampleImageTest, SameSizeCopiesAndBadArgumentsFail) {
  Image src(32, 16, 8, 11, 22, 33);
  avm_image_t *same = atlas_resample_image(src.get(), 32, 16);
  ASSERT_NE(same, nullptr);
  EXPECT_EQ(((uint16_t *)same->planes[0])[0], 11);
  EXPECT_NE(same->planes[0], src.get()->planes[0]);
  avm_img_free(same);
  EXPECT_EQ(atlas_resample_image(src.get(), 0, 16), nullptr);
  EXPECT_EQ(atlas_resample_image(NULL, 8, 8), nullptr);
}

TEST(AtlasResampleImageTest, GradientIsInterpolated) {
  Image src(2, 2, 8, 0, 128, 128);
  src.Row(0, 0)[1] = 100;
  src.Row(0, 1)[1] = 100;
  avm_image_t *up = atlas_resample_image(src.get(), 4, 2);
  ASSERT_NE(up, nullptr);
  const uint16_t *row = (const uint16_t *)up->planes[0];
  EXPECT_EQ(row[0], 0);  // the left edge keeps the left sample
  EXPECT_EQ(row[3], 100);
  EXPECT_LT(row[1], row[2]);  // a ramp in between
  avm_img_free(up);
}

}  // namespace
