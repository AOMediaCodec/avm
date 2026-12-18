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

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "config/avm_config.h"

#include "avm/avm_image.h"
#include "avm/internal/avm_image_internal.h"
#include "avm_mem/avm_mem.h"
#include "avm_mem/include/avm_mem_intrnl.h"
#include "avm_ports/avm_timer.h"
#include "test/acm_random.h"
#include "test/register_state_check.h"

namespace {

using libavm_test::ACMRandom;

using Memset16Func = void *(*)(void *dest, int val, size_t length);
using UpshiftPlaneFunc = void (*)(uint8_t *dst, ptrdiff_t dst_stride,
                                  const uint8_t *src, ptrdiff_t src_stride,
                                  int width, int height, int input_shift);

class AvmMemset16Test : public ::testing::TestWithParam<Memset16Func> {};

TEST_P(AvmMemset16Test, EdgeLengthsAndUnalignedOffsets) {
  const Memset16Func func = GetParam();
  constexpr size_t kGuardBytes = 64;
  constexpr size_t kMaxLen = 2048;
  constexpr uint8_t kCanary = 0xA5;
  const int kValues[] = { 0,      1,      0x00FF, 0xFF00,    0x1234,
                          0x8000, 0xFFFF, -1,     0x12345678 };
  const size_t kOffsets[] = { 0, 1, 2, 3, 4, 6, 7, 14, 15, 16, 30, 31 };

  std::vector<size_t> lengths;
  for (size_t len = 0; len <= 67; ++len) lengths.push_back(len);
  for (size_t len :
       { 68, 95, 96, 127, 128, 129, 255, 256, 260, 640, 1280, 1920 }) {
    lengths.push_back(len);
  }

  std::vector<uint8_t> buf(kGuardBytes * 2 + 32 + kMaxLen * sizeof(uint16_t));
  std::vector<uint8_t> ref(buf.size());

  for (size_t offset : kOffsets) {
    for (size_t len : lengths) {
      const int val =
          kValues[(len + offset) % (sizeof(kValues) / sizeof(kValues[0]))];
      std::fill(buf.begin(), buf.end(), kCanary);
      std::fill(ref.begin(), ref.end(), kCanary);

      uint8_t *const dst = buf.data() + kGuardBytes + offset;
      uint8_t *const ref_dst = ref.data() + kGuardBytes + offset;

      void *ret = nullptr;
      ASM_REGISTER_STATE_CHECK(ret = func(dst, val, len));
      EXPECT_EQ(ret, dst);
      avm_memset16_c(ref_dst, val, len);
      ASSERT_EQ(buf, ref) << "len=" << len << " offset=" << offset
                          << " val=" << val;
    }
  }
}

TEST_P(AvmMemset16Test, DISABLED_Speed) {
  const Memset16Func func = GetParam();
  constexpr int kIters = 2000000;
  uint16_t *const buf =
      static_cast<uint16_t *>(avm_memalign(32, 2048 * sizeof(uint16_t)));
  ASSERT_NE(buf, nullptr);
  memset(buf, 0, 2048 * sizeof(uint16_t));

  for (size_t len : { 8, 16, 32, 64, 128, 260, 1280 }) {
    for (int i = 0; i < 1000; ++i) func(buf, i, len);

    avm_usec_timer timer;
    avm_usec_timer_start(&timer);
    for (int i = 0; i < kIters; ++i) {
      func(buf, i & 0x3FF, len);
    }
    avm_usec_timer_mark(&timer);
    const int64_t elapsed_us = avm_usec_timer_elapsed(&timer);
    printf("avm_memset16 len=%4zu: %8lld us (%d iters, %.2f ns/call)\n", len,
           static_cast<long long>(elapsed_us), kIters,
           static_cast<double>(elapsed_us) * 1000.0 / kIters);
  }
  avm_free(buf);
}

INSTANTIATE_TEST_SUITE_P(C, AvmMemset16Test,
                         ::testing::Values(&avm_memset16_c));
#if HAVE_SSE2
INSTANTIATE_TEST_SUITE_P(SSE2, AvmMemset16Test,
                         ::testing::Values(&avm_memset16_sse2));
#endif
#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(AVX2, AvmMemset16Test,
                         ::testing::Values(&avm_memset16_avx2));
#endif

TEST(AvmMemset16ApiTest, DispatchedAndInt16) {
  constexpr size_t kGuard = 16;
  for (size_t len = 0; len <= 67; ++len) {
    std::vector<uint16_t> buf(kGuard * 2 + len, 0x5A5A);
    std::vector<uint16_t> ref(kGuard * 2 + len, 0x5A5A);
    const int val = static_cast<int>(len * 97 + 13);
    EXPECT_EQ(avm_memset16(buf.data() + kGuard, val, len), buf.data() + kGuard);
    avm_memset16_c(ref.data() + kGuard, val, len);
    ASSERT_EQ(buf, ref) << "avm_memset16 len=" << len;

    for (int16_t s16 : { 0, 1, -1, 12345, -12345, 32767, -32768 }) {
      std::vector<int16_t> sbuf(kGuard * 2 + len, 0x2B2B);
      std::vector<int16_t> sref(kGuard * 2 + len, 0x2B2B);
      EXPECT_EQ(avm_memset_int16(sbuf.data() + kGuard, s16, len),
                sbuf.data() + kGuard);
      for (size_t i = 0; i < len; ++i) sref[kGuard + i] = s16;
      ASSERT_EQ(sbuf, sref) << "avm_memset_int16 len=" << len << " val=" << s16;
    }
  }
}

void VerifyUpshiftPlane(UpshiftPlaneFunc func, UpshiftPlaneFunc ref_func,
                        ptrdiff_t src_stride, ptrdiff_t dst_stride,
                        bool test_in_place, const char *label) {
  ACMRandom rnd(ACMRandom::DeterministicSeed());
  constexpr int kMaxH = 5;
  constexpr int kGuard = 64;
  constexpr uint8_t kCanary = 0xCD;

  std::vector<int> widths;
  for (int w = 0; w <= 67; ++w) widths.push_back(w);
  widths.push_back(96);
  widths.push_back(129);

  std::vector<uint8_t> src_buf(kGuard * 2 + 32 + src_stride * kMaxH);
  std::vector<uint8_t> dst_buf(kGuard * 2 + 32 + dst_stride * kMaxH);
  std::vector<uint8_t> ref_buf(dst_buf.size());
  for (uint8_t &b : src_buf) b = rnd.Rand8();

  for (int shift : { 0, 1, 2, 3, 4, 7, 8, 15, 16, 17 }) {
    for (int offset : { 0, 1, 2, 7, 15, 16, 31 }) {
      for (int w : widths) {
        const int h = (w % 3 == 0) ? 1 : ((w % 3 == 1) ? 3 : kMaxH);
        const bool neg_stride = ((w + shift) & 1) != 0;
        std::fill(dst_buf.begin(), dst_buf.end(), kCanary);
        std::fill(ref_buf.begin(), ref_buf.end(), kCanary);

        const uint8_t *src_ptr = src_buf.data() + kGuard + offset;
        uint8_t *dst_ptr = dst_buf.data() + kGuard + offset;
        uint8_t *ref_ptr = ref_buf.data() + kGuard + offset;
        ptrdiff_t s_stride = src_stride;
        ptrdiff_t d_stride = dst_stride;
        if (neg_stride) {
          src_ptr += (h - 1) * src_stride;
          dst_ptr += (h - 1) * dst_stride;
          ref_ptr += (h - 1) * dst_stride;
          s_stride = -s_stride;
          d_stride = -d_stride;
        }

        ASM_REGISTER_STATE_CHECK(
            func(dst_ptr, d_stride, src_ptr, s_stride, w, h, shift));
        ref_func(ref_ptr, d_stride, src_ptr, s_stride, w, h, shift);
        ASSERT_EQ(dst_buf, ref_buf)
            << label << " w=" << w << " h=" << h << " shift=" << shift
            << " offset=" << offset << " neg=" << neg_stride;
      }
    }
  }

  if (test_in_place) {
    for (int shift : { 0, 2, 4, 16 }) {
      for (int w : { 0, 1, 7, 8, 15, 16, 31, 32, 33, 65 }) {
        dst_buf = src_buf;
        ref_buf = src_buf;
        uint8_t *dst_ptr = dst_buf.data() + kGuard + 2;
        uint8_t *ref_ptr = ref_buf.data() + kGuard + 2;
        ASM_REGISTER_STATE_CHECK(
            func(dst_ptr, dst_stride, dst_ptr, dst_stride, w, kMaxH, shift));
        ref_func(ref_ptr, dst_stride, ref_ptr, dst_stride, w, kMaxH, shift);
        ASSERT_EQ(dst_buf, ref_buf)
            << label << " in-place w=" << w << " shift=" << shift;
      }
    }
  }
}

void RunUpshiftPlaneSpeed(UpshiftPlaneFunc func, const char *label, int src_bps,
                          const std::vector<int> &shifts) {
  constexpr int kDims[][2] = { { 1280, 720 }, { 1920, 1080 } };
  constexpr int kIters = 2000;
  // Offset dst by 128 bytes when src and dst share row stride to avoid
  // artificial 4K-aliasing stalls between independent allocations.
  const size_t dst_off = (src_bps == 2) ? 128 : 0;

  for (const auto &dim : kDims) {
    const int w = dim[0];
    const int h = dim[1];
    const ptrdiff_t src_stride = static_cast<ptrdiff_t>(w) * src_bps;
    const ptrdiff_t dst_stride = static_cast<ptrdiff_t>(w) * 2;
    uint8_t *const src =
        static_cast<uint8_t *>(avm_memalign(32, src_stride * h));
    uint8_t *const dst_raw =
        static_cast<uint8_t *>(avm_memalign(32, dst_stride * h + dst_off));
    ASSERT_NE(src, nullptr);
    ASSERT_NE(dst_raw, nullptr);
    uint8_t *const dst = dst_raw + dst_off;
    memset(src, 0x5A, src_stride * h);
    memset(dst, 0, dst_stride * h);

    for (int shift : shifts) {
      for (int i = 0; i < 20; ++i) {
        func(dst, dst_stride, src, src_stride, w, h, shift);
      }
      avm_usec_timer timer;
      avm_usec_timer_start(&timer);
      for (int i = 0; i < kIters; ++i) {
        func(dst, dst_stride, src, src_stride, w, h, shift);
      }
      avm_usec_timer_mark(&timer);
      const int64_t elapsed_us = avm_usec_timer_elapsed(&timer);
      printf("%s %dx%d shift=%d: %8lld us (%d iters, %.2f us/frame)\n", label,
             w, h, shift, static_cast<long long>(elapsed_us), kIters,
             static_cast<double>(elapsed_us) / kIters);
    }
    avm_free(src);
    avm_free(dst_raw);
  }
}

class AvmLowbdImgUpshiftPlaneTest
    : public ::testing::TestWithParam<UpshiftPlaneFunc> {};

TEST_P(AvmLowbdImgUpshiftPlaneTest, EdgeWidthsShiftsOffsetsAndStrides) {
  constexpr int kMaxW = 132;
  VerifyUpshiftPlane(GetParam(), &avm_lowbd_img_upshift_plane_c, kMaxW + 41,
                     (kMaxW + 23) * 2 + 1, /*test_in_place=*/false, "lowbd");
}

TEST_P(AvmLowbdImgUpshiftPlaneTest, DISABLED_Speed) {
  RunUpshiftPlaneSpeed(GetParam(), "lowbd_upshift_plane", /*src_bps=*/1,
                       { 0, 2 });
}

INSTANTIATE_TEST_SUITE_P(C, AvmLowbdImgUpshiftPlaneTest,
                         ::testing::Values(&avm_lowbd_img_upshift_plane_c));
#if HAVE_SSE2
INSTANTIATE_TEST_SUITE_P(SSE2, AvmLowbdImgUpshiftPlaneTest,
                         ::testing::Values(&avm_lowbd_img_upshift_plane_sse2));
#endif
#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(AVX2, AvmLowbdImgUpshiftPlaneTest,
                         ::testing::Values(&avm_lowbd_img_upshift_plane_avx2));
#endif

class AvmHighbdImgUpshiftPlaneTest
    : public ::testing::TestWithParam<UpshiftPlaneFunc> {};

TEST_P(AvmHighbdImgUpshiftPlaneTest, EdgeWidthsShiftsOffsetsAndInPlace) {
  constexpr int kMaxW = 132;
  const ptrdiff_t stride = (kMaxW + 25) * 2 + 1;
  VerifyUpshiftPlane(GetParam(), &avm_highbd_img_upshift_plane_c, stride,
                     stride, /*test_in_place=*/true, "highbd");
}

TEST_P(AvmHighbdImgUpshiftPlaneTest, DISABLED_Speed) {
  RunUpshiftPlaneSpeed(GetParam(), "highbd_upshift_plane", /*src_bps=*/2,
                       { 2 });
}

INSTANTIATE_TEST_SUITE_P(C, AvmHighbdImgUpshiftPlaneTest,
                         ::testing::Values(&avm_highbd_img_upshift_plane_c));
#if HAVE_SSE2
INSTANTIATE_TEST_SUITE_P(SSE2, AvmHighbdImgUpshiftPlaneTest,
                         ::testing::Values(&avm_highbd_img_upshift_plane_sse2));
#endif
#if HAVE_AVX2
INSTANTIATE_TEST_SUITE_P(AVX2, AvmHighbdImgUpshiftPlaneTest,
                         ::testing::Values(&avm_highbd_img_upshift_plane_avx2));
#endif

std::pair<int, int> PlaneDims(const avm_image_t &img, int plane) {
  if (plane == 0)
    return { static_cast<int>(img.d_w), static_cast<int>(img.d_h) };
  return {
    (static_cast<int>(img.d_w) + img.x_chroma_shift) >> img.x_chroma_shift,
    (static_cast<int>(img.d_h) + img.y_chroma_shift) >> img.y_chroma_shift
  };
}

template <typename SrcT>
void CheckImgUpshiftFormat(avm_img_fmt_t fmt, avm_img_fmt_t dst_fmt,
                           ACMRandom *rnd) {
  constexpr unsigned int kDims[][2] = {
    { 17, 11 }, { 64, 18 }, { 65, 19 }, { 131, 37 }
  };
  for (const auto &dim : kDims) {
    for (int shift : { 0, 2, 4, 16 }) {
      for (int mono_case = 0; mono_case < 3; ++mono_case) {
        avm_image_t src, dst;
        ASSERT_NE(avm_img_alloc(&src, fmt, dim[0], dim[1], 16), nullptr);
        ASSERT_NE(avm_img_alloc(&dst, dst_fmt, dim[0], dim[1], 16), nullptr);
        src.monochrome = (mono_case > 0) ? 1 : 0;
        dst.monochrome = (mono_case == 2) ? 1 : 0;

        for (int p = 0; p < 3; ++p) {
          const auto [pw, ph] = PlaneDims(src, p);
          for (int y = 0; y < ph; ++y) {
            auto *sr =
                reinterpret_cast<SrcT *>(src.planes[p] + y * src.stride[p]);
            auto *dr =
                reinterpret_cast<uint16_t *>(dst.planes[p] + y * dst.stride[p]);
            for (int x = 0; x < pw; ++x) {
              sr[x] = sizeof(SrcT) == 1 ? static_cast<SrcT>(rnd->Rand8())
                                        : static_cast<SrcT>(rnd->Rand16());
              dr[x] = 0x7777;
            }
          }
        }

        if (shift == 2 && mono_case == 0 && (dim[1] & 1) == 0) {
          avm_img_flip(&src);
          avm_img_flip(&dst);
        }

        avm_img_upshift(&dst, &src, shift);

        for (int p = 0; p < 3; ++p) {
          const auto [pw, ph] = PlaneDims(src, p);
          for (int y = 0; y < ph; ++y) {
            const auto *sr = reinterpret_cast<const SrcT *>(src.planes[p] +
                                                            y * src.stride[p]);
            const auto *dr = reinterpret_cast<const uint16_t *>(
                dst.planes[p] + y * dst.stride[p]);
            for (int x = 0; x < pw; ++x) {
              uint16_t expected = 0x7777;
              if (p == 0 || !dst.monochrome) {
                expected = (p > 0 && src.monochrome) || shift >= 16
                               ? 0
                               : static_cast<uint16_t>(
                                     static_cast<uint32_t>(sr[x]) << shift);
              }
              ASSERT_EQ(dr[x], expected)
                  << "api fmt=" << fmt << " p=" << p << " x=" << x << " y=" << y
                  << " shift=" << shift << " mono=" << mono_case;
            }
          }
        }

        avm_img_free(&src);
        avm_img_free(&dst);
      }
    }
  }
}

TEST(AvmImgUpshiftApiTest, FormatsMonochromeAndFlipped) {
  ACMRandom rnd(ACMRandom::DeterministicSeed());
  for (avm_img_fmt_t fmt : { AVM_IMG_FMT_I420, AVM_IMG_FMT_YV12,
                             AVM_IMG_FMT_I422, AVM_IMG_FMT_I444 }) {
    CheckImgUpshiftFormat<uint8_t>(
        fmt, static_cast<avm_img_fmt_t>(fmt + AVM_IMG_FMT_HIGHBITDEPTH), &rnd);
  }
  for (avm_img_fmt_t fmt :
       { AVM_IMG_FMT_I42016, AVM_IMG_FMT_I42216, AVM_IMG_FMT_I44416 }) {
    CheckImgUpshiftFormat<uint16_t>(fmt, fmt, &rnd);
  }
}

}  // namespace
