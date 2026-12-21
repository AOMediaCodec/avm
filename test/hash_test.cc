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

#include <cstdint>
#include <cstdlib>
#include <new>
#include <tuple>
#include <vector>

#include "config/avm_config.h"
#include "config/av2_rtcd.h"

#include "avm_ports/avm_timer.h"
#include "av2/encoder/hash.h"
#include "av2/encoder/hash_motion.h"
#include "avm_mem/avm_mem.h"
#include "test/acm_random.h"
#include "test/register_state_check.h"
#include "test/util.h"
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

namespace {

typedef uint32_t (*get_crc32c_value_func)(void *calculator, uint8_t *p,
                                          size_t length);

typedef std::tuple<get_crc32c_value_func, int> HashParam;

class AV2Crc32cHashTest : public ::testing::TestWithParam<HashParam> {
 public:
  ~AV2Crc32cHashTest();
  void SetUp();

  void TearDown();

 protected:
  void RunCheckOutput(get_crc32c_value_func test_impl);
  void RunSpeedTest(get_crc32c_value_func test_impl);

  void RunZeroTest(get_crc32c_value_func test_impl);
  void RunAllLengthsTest(get_crc32c_value_func test_impl);
  void RunMisalignedTest(get_crc32c_value_func test_impl);
  void RunExtremeTest(get_crc32c_value_func test_impl);
  void RunRandomTest(get_crc32c_value_func test_impl);
  void RunUnalignedAndTailTest(get_crc32c_value_func test_impl);

  libavm_test::ACMRandom rnd_;
  CRC32C calc_;
  uint8_t *buffer_;
  int bsize_;
  size_t length_;
};

AV2Crc32cHashTest::~AV2Crc32cHashTest() { ; }

void AV2Crc32cHashTest::SetUp() {
  rnd_.Reset(libavm_test::ACMRandom::DeterministicSeed());
  av2_crc32c_calculator_init(&calc_);

  bsize_ = GET_PARAM(1);
  length_ = bsize_ * bsize_ * sizeof(uint16_t);
  buffer_ = new uint8_t[length_];
  ASSERT_TRUE(buffer_ != NULL);
  for (size_t i = 0; i < length_; ++i) {
    buffer_[i] = rnd_.Rand8();
  }
}

void AV2Crc32cHashTest::TearDown() { delete[] buffer_; }

void AV2Crc32cHashTest::RunCheckOutput(get_crc32c_value_func test_impl) {
  get_crc32c_value_func ref_impl = av2_get_crc32c_value_c;
  // for the same buffer crc should be the same
  uint32_t crc0 = test_impl(&calc_, buffer_, length_);
  uint32_t crc1 = test_impl(&calc_, buffer_, length_);
  uint32_t crc2 = ref_impl(&calc_, buffer_, length_);
  ASSERT_EQ(crc0, crc1);
  ASSERT_EQ(crc0, crc2);  // should equal to software version
  // modify buffer
  buffer_[0] += 1;
  uint32_t crc3 = test_impl(&calc_, buffer_, length_);
  uint32_t crc4 = ref_impl(&calc_, buffer_, length_);
  ASSERT_NE(crc0, crc3);  // crc should not equal to previous one
  ASSERT_EQ(crc3, crc4);
}

void AV2Crc32cHashTest::RunSpeedTest(get_crc32c_value_func test_impl) {
  get_crc32c_value_func impls[] = { av2_get_crc32c_value_c, test_impl };
  const int repeat = 10000000 / (bsize_ + bsize_);

  avm_usec_timer timer;
  double time[2];
  for (int i = 0; i < 2; ++i) {
    avm_usec_timer_start(&timer);
    for (int j = 0; j < repeat; ++j) {
      impls[i](&calc_, buffer_, length_);
    }
    avm_usec_timer_mark(&timer);
    time[i] = static_cast<double>(avm_usec_timer_elapsed(&timer));
  }
  printf("hash %3dx%-3d:%7.2f/%7.2fus", bsize_, bsize_, time[0], time[1]);
  printf("(%3.2f)\n", time[0] / time[1]);
}

void AV2Crc32cHashTest::RunZeroTest(get_crc32c_value_func test_impl) {
  uint8_t buffer0[1024] = { 0 };
  // for buffer with different size the crc should not be the same
  const uint32_t crc0 = test_impl(&calc_, buffer0, 32);
  const uint32_t crc1 = test_impl(&calc_, buffer0, 128);
  const uint32_t crc2 = test_impl(&calc_, buffer0, 1024);
  ASSERT_NE(crc0, crc1);
  ASSERT_NE(crc0, crc2);
  ASSERT_NE(crc1, crc2);
}

void AV2Crc32cHashTest::RunAllLengthsTest(get_crc32c_value_func test_impl) {
  const size_t kMaxLen = 64;
  uint8_t *buf = static_cast<uint8_t *>(avm_memalign(16, kMaxLen));
  ASSERT_TRUE(buf != NULL);
  for (size_t i = 0; i < kMaxLen; ++i) buf[i] = rnd_.Rand8();
  for (size_t len = 0; len <= kMaxLen; ++len) {
    const uint32_t ref = av2_get_crc32c_value_c(&calc_, buf, len);
    uint32_t crc = 0;
    ASM_REGISTER_STATE_CHECK(crc = test_impl(&calc_, buf, len));
    ASSERT_EQ(ref, crc) << "len " << len;
  }
  for (size_t tail = 1; tail < 8; ++tail) {
    const size_t len = length_ - tail;
    const uint32_t ref = av2_get_crc32c_value_c(&calc_, buffer_, len);
    uint32_t crc = 0;
    ASM_REGISTER_STATE_CHECK(crc = test_impl(&calc_, buffer_, len));
    ASSERT_EQ(ref, crc) << "len " << len;
  }
  avm_free(buf);
}

void AV2Crc32cHashTest::RunMisalignedTest(get_crc32c_value_func test_impl) {
  uint8_t *buf = static_cast<uint8_t *>(avm_memalign(16, length_ + 8));
  ASSERT_TRUE(buf != NULL);
  for (size_t i = 0; i < length_ + 8; ++i) buf[i] = rnd_.Rand8();
  for (size_t offset = 1; offset < 8; ++offset) {
    for (size_t tail = 0; tail < 8; ++tail) {
      const size_t len = length_ - tail;
      const uint32_t ref = av2_get_crc32c_value_c(&calc_, buf + offset, len);
      uint32_t crc = 0;
      ASM_REGISTER_STATE_CHECK(crc = test_impl(&calc_, buf + offset, len));
      ASSERT_EQ(ref, crc) << "offset " << offset << " len " << len;
    }
  }
  avm_free(buf);
}

void AV2Crc32cHashTest::RunExtremeTest(get_crc32c_value_func test_impl) {
  const size_t size = length_ > 64 ? length_ : 64;
  uint8_t *buf = static_cast<uint8_t *>(avm_memalign(16, size));
  ASSERT_TRUE(buf != NULL);
  const uint8_t kValues[] = { 0x00, 0xff };
  for (const uint8_t value : kValues) {
    memset(buf, value, size);
    for (size_t len = 0; len <= size; ++len) {
      if (len > 64 && len != size) continue;
      const uint32_t ref = av2_get_crc32c_value_c(&calc_, buf, len);
      uint32_t crc = 0;
      ASM_REGISTER_STATE_CHECK(crc = test_impl(&calc_, buf, len));
      ASSERT_EQ(ref, crc) << "value " << static_cast<int>(value) << " len "
                          << len;
    }
  }
  avm_free(buf);
}

void AV2Crc32cHashTest::RunRandomTest(get_crc32c_value_func test_impl) {
  uint8_t *buf = static_cast<uint8_t *>(avm_memalign(16, length_ + 8));
  ASSERT_TRUE(buf != NULL);
  for (size_t i = 0; i < length_ + 8; ++i) buf[i] = rnd_.Rand8();
  for (int iter = 0; iter < 1000; ++iter) {
    const size_t offset = rnd_.PseudoUniform(8);
    const size_t len = rnd_.PseudoUniform(static_cast<int>(length_) + 1);
    const uint32_t ref = av2_get_crc32c_value_c(&calc_, buf + offset, len);
    uint32_t crc = 0;
    ASM_REGISTER_STATE_CHECK(crc = test_impl(&calc_, buf + offset, len));
    ASSERT_EQ(ref, crc) << "iter " << iter << " offset " << offset << " len "
                        << len;
  }
  avm_free(buf);
}

void AV2Crc32cHashTest::RunUnalignedAndTailTest(
    get_crc32c_value_func test_impl) {
  const size_t kMaxOff = 8;
  const size_t kMaxLen = 72;
  uint8_t *buf = static_cast<uint8_t *>(avm_memalign(16, kMaxOff + kMaxLen));
  ASSERT_TRUE(buf != NULL);
  for (size_t i = 0; i < kMaxOff + kMaxLen; ++i) buf[i] = rnd_.Rand8();
  for (size_t off = 0; off < kMaxOff; ++off) {
    for (size_t len = 0; len <= kMaxLen; ++len) {
      const uint32_t ref = av2_get_crc32c_value_c(&calc_, buf + off, len);
      uint32_t crc = 0;
      ASM_REGISTER_STATE_CHECK(crc = test_impl(&calc_, buf + off, len));
      ASSERT_EQ(ref, crc) << "off " << off << " len " << len;
    }
  }
  avm_free(buf);
}

TEST_P(AV2Crc32cHashTest, CheckOutput) { RunCheckOutput(GET_PARAM(0)); }

TEST_P(AV2Crc32cHashTest, CheckZero) { RunZeroTest(GET_PARAM(0)); }

TEST_P(AV2Crc32cHashTest, CheckAllLengths) { RunAllLengthsTest(GET_PARAM(0)); }

TEST_P(AV2Crc32cHashTest, CheckMisaligned) { RunMisalignedTest(GET_PARAM(0)); }

TEST_P(AV2Crc32cHashTest, CheckExtremes) { RunExtremeTest(GET_PARAM(0)); }

TEST_P(AV2Crc32cHashTest, CheckRandom) { RunRandomTest(GET_PARAM(0)); }

TEST_P(AV2Crc32cHashTest, CheckUnalignedAndTailLengths) {
  RunUnalignedAndTailTest(GET_PARAM(0));
}

TEST_P(AV2Crc32cHashTest, DISABLED_Speed) { RunSpeedTest(GET_PARAM(0)); }

const int kValidBlockSize[] = { 256, 128, 64, 32, 16, 8, 4 };

INSTANTIATE_TEST_SUITE_P(
    C, AV2Crc32cHashTest,
    ::testing::Combine(::testing::Values(&av2_get_crc32c_value_c),
                       ::testing::ValuesIn(kValidBlockSize)));

#if HAVE_SSE4_2
INSTANTIATE_TEST_SUITE_P(
    SSE4_2, AV2Crc32cHashTest,
    ::testing::Combine(::testing::Values(&av2_get_crc32c_value_sse4_2),
                       ::testing::ValuesIn(kValidBlockSize)));

TEST(TxCacheHashTest, CheckOutputSSE42MatchesC) {
  libavm_test::ACMRandom rnd(libavm_test::ACMRandom::DeterministicSeed());
  int16_t residual[64 * 64];
  for (int i = 0; i < 64 * 64; ++i) {
    residual[i] = static_cast<int16_t>(rnd.Rand16());
  }
  const int sizes[] = { 4, 8, 16, 32, 64 };
  for (int tx_w : sizes) {
    for (int tx_h : sizes) {
      const uint64_t h_c =
          av2_tx_cache_hash_c(residual, 64, tx_w, tx_h, 135, 2, 1);
      const uint64_t h_sse42 =
          av2_tx_cache_hash_sse4_2(residual, 64, tx_w, tx_h, 135, 2, 1);
      ASSERT_EQ(h_c, h_sse42) << "Mismatch at size " << tx_w << "x" << tx_h;
    }
  }
}
#endif

#if HAVE_NEON
INSTANTIATE_TEST_SUITE_P(
    NEON, AV2Crc32cHashTest,
    ::testing::Combine(::testing::Values(&av2_get_crc32c_value_neon),
                       ::testing::ValuesIn(kValidBlockSize)));

TEST(TxCacheHashTest, CheckOutputNeonMatchesC) {
  libavm_test::ACMRandom rnd(libavm_test::ACMRandom::DeterministicSeed());
  int16_t residual[64 * 64];
  for (int i = 0; i < 64 * 64; ++i) {
    residual[i] = static_cast<int16_t>(rnd.Rand16());
  }
  const int sizes[] = { 4, 8, 16, 32, 64 };
  for (int tx_w : sizes) {
    for (int tx_h : sizes) {
      const uint64_t h_c =
          av2_tx_cache_hash_c(residual, 64, tx_w, tx_h, 135, 2, 1);
      const uint64_t h_neon =
          av2_tx_cache_hash_neon(residual, 64, tx_w, tx_h, 135, 2, 1);
      ASSERT_EQ(h_c, h_neon) << "Mismatch at size " << tx_w << "x" << tx_h;
    }
  }
}
#endif

typedef void (*combine_block_hashes_func)(void *crc_calculator,
                                          const uint32_t *top,
                                          const uint32_t *bottom, uint32_t *dst,
                                          int width, int sub_size);

class AV2CombineBlockHashesTest
    : public ::testing::TestWithParam<combine_block_hashes_func> {
 protected:
  void SetUp() override {
    rnd_.Reset(libavm_test::ACMRandom::DeterministicSeed());
    av2_crc32c_calculator_init(&calc_);
  }

  void RunCheckOutput(int width, int sub_size, bool flat, int offset) {
    if (width == 0) {
      GetParam()(&calc_, nullptr, nullptr, nullptr, 0, sub_size);
      return;
    }
    // Exact upper bound (no trailing slack) so ASan catches SIMD over-reads.
    const int in_size = offset + width + sub_size;
    std::vector<uint32_t> top(in_size), bottom(in_size);
    auto gen = [&]() {
      return flat ? static_cast<uint32_t>(rnd_.Rand8() % 2)
                  : ((static_cast<uint32_t>(rnd_.Rand16()) << 16) |
                     rnd_.Rand16());
    };
    for (int i = 0; i < in_size; ++i) {
      top[i] = gen();
      bottom[i] = gen();
    }
    const int out_size = offset + width + 3;
    std::vector<uint32_t> ref(out_size, 0xDEADBEEFu);
    std::vector<uint32_t> out(out_size, 0xDEADBEEFu);
    av2_combine_block_hashes_c(&calc_, top.data() + offset,
                               bottom.data() + offset, ref.data() + offset,
                               width, sub_size);
    GetParam()(&calc_, top.data() + offset, bottom.data() + offset,
               out.data() + offset, width, sub_size);
    ASSERT_EQ(ref, out) << "width " << width << " sub_size " << sub_size
                        << " flat " << flat << " offset " << offset;
  }

  libavm_test::ACMRandom rnd_;
  CRC32C calc_;
};

TEST_P(AV2CombineBlockHashesTest, CheckOutput) {
  for (int sub_size : { 1, 2, 4, 8, 16 }) {
    for (int width : { 0, 1, 2, 3, 4, 5, 6, 7, 8, 64, 129 }) {
      for (int offset : { 0, 1 }) {
        for (bool flat : { false, true }) {
          for (int i = 0; i < 3; ++i)
            RunCheckOutput(width, sub_size, flat, offset);
        }
      }
    }
  }
}

// The hash of 4 values is the CRC-32C of their little-endian bytes, independent
// of CPU byte order.
TEST_P(AV2CombineBlockHashesTest, KnownValues) {
  const uint32_t top[] = { 0x00000000u, 0x01234567u, 0x89abcdefu,
                           0xfedcba98u, 0x76543210u, 0xffffffffu };
  const uint32_t bottom[] = { 0x00000001u, 0x80000000u, 0x0f0f0f0fu,
                              0xdeadbeefu, 0x12345678u, 0xa5a5a5a5u };
  const uint32_t expected[] = { 0xff9c1f5au, 0x9316cf55u, 0xca1073adu,
                                0x6680eda7u };
  uint32_t out[4];
  GetParam()(&calc_, top, bottom, out, 4, 2);
  for (int i = 0; i < 4; ++i) EXPECT_EQ(expected[i], out[i]) << "x " << i;
}

INSTANTIATE_TEST_SUITE_P(C, AV2CombineBlockHashesTest,
                         ::testing::Values(&av2_combine_block_hashes_c));
#if HAVE_SSE4_2
INSTANTIATE_TEST_SUITE_P(SSE4_2, AV2CombineBlockHashesTest,
                         ::testing::Values(&av2_combine_block_hashes_sse4_2));
#endif
#if HAVE_NEON
INSTANTIATE_TEST_SUITE_P(NEON, AV2CombineBlockHashesTest,
                         ::testing::Values(&av2_combine_block_hashes_neon));
#endif

class AV2BlockHashTest : public ::testing::Test {
 protected:
  void SetUp() override {
    av2_hash_table_init(&info_);
    buf0_.resize(AVM_BUFFER_SIZE_FOR_BLOCK_HASH);
    buf1_.resize(AVM_BUFFER_SIZE_FOR_BLOCK_HASH);
    info_.hash_value_buffer[0] = buf0_.data();
    info_.hash_value_buffer[1] = buf1_.data();
  }
  void TearDown() override { av2_hash_tables_destroy(&info_); }

  void ExpectSingleEntry(uint32_t key, uint16_t x, uint16_t y, uint32_t h) {
    hash_table *t = &info_.tile_tables[0];
    ASSERT_EQ(av2_hash_table_count(t, key), 1) << "x " << x << " y " << y;
    const block_hash *e = av2_hash_get_first_block_hash(t, key);
    EXPECT_EQ(e[0].x, x);
    EXPECT_EQ(e[0].y, y);
    EXPECT_EQ(e[0].hash_value2, h);
  }

  IntraBCHashInfo info_ = {};
  std::vector<uint32_t> buf0_;
  std::vector<uint32_t> buf1_;
};

TEST_F(AV2BlockHashTest, MatchesSingleBlockHash) {
  libavm_test::ACMRandom rnd(libavm_test::ACMRandom::DeterministicSeed());
  const int kWidth = 75, kHeight = 41, kStride = kWidth + 5;
  const int kHashStride = kWidth + 9;
  const uint32_t kUnset = 0xDEADBEEFu;
  const IntraBCHashRegion kRegions[] = {
    { 0, 0, kWidth, kHeight },
    { 3, 5, 10, 12 },
    { 0, 0, 4, 4 },
    { 1, 2, 8, 8 },
    { 5, 7, 12, 40 },
    { 64, 30, kWidth, kHeight },
    { 0, 0, 7, kHeight },
    { 2, 0, kWidth, 3 },
    { 9, 9, 9, 20 },
  };

  std::vector<uint16_t> pixels(kStride * kHeight);
  for (unsigned int bd : { 8u, 10u, 12u }) {
    const uint16_t mask = static_cast<uint16_t>((1u << bd) - 1u);
    for (uint16_t &p : pixels)
      p = (rnd.Rand8() < 128) ? 7u : static_cast<uint16_t>(rnd.Rand16() & mask);
    YV12_BUFFER_CONFIG pic = {};
    pic.y_stride = kStride;
    pic.y_buffer = pixels.data();

    for (const IntraBCHashRegion &region : kRegions) {
      for (int with_4x4 : { 0, 1 }) {
        std::vector<uint32_t> hashes[4];
        for (auto &h : hashes) h.assign(kHashStride * kHeight, kUnset);
        ASSERT_TRUE(av2_generate_block_8x8_hash_value(
            &info_, &pic, &region, with_4x4 ? hashes[0].data() : nullptr,
            hashes[1].data(), kHashStride));
        av2_generate_block_hash_value(&info_, &region, 16, hashes[1].data(),
                                      hashes[2].data(), kHashStride);
        av2_generate_block_hash_value(&info_, &region, 32, hashes[2].data(),
                                      hashes[3].data(), kHashStride);
        for (int s_idx = 0; s_idx < 4; ++s_idx) {
          const int size = 4 << s_idx;
          for (int y = 0; y < kHeight; ++y) {
            for (int x = 0; x < kHashStride; ++x) {
              const bool inside = x >= region.x_start && y >= region.y_start &&
                                  x + size <= region.x_end &&
                                  y + size <= region.y_end;
              uint32_t expected = kUnset, hv1 = 0;
              if (inside && (size != 4 || with_4x4)) {
                av2_get_block_hash_value(&info_, pic.y_buffer + y * kStride + x,
                                         kStride, size, &hv1, &expected);
              }
              ASSERT_EQ(expected, hashes[s_idx][y * kHashStride + x])
                  << "bd " << bd << " size " << size << " x " << x << " y "
                  << y;
            }
          }
        }
      }
    }
  }
}

TEST_F(AV2BlockHashTest, KnownValues) {
  const int kSize = 16;
  const uint32_t kExpected[2][3] = {
    { 0xcf80714au, 0x4609549au, 0x198c5543u },
    { 0x178eba79u, 0xe5a79f58u, 0x2813775fu },
  };
  uint16_t pixels[2][kSize * kSize];
  for (int y = 0; y < kSize; ++y) {
    for (int x = 0; x < kSize; ++x) {
      pixels[0][y * kSize + x] =
          static_cast<uint16_t>((x * 29 + y * 71 + x * y) & 0xff);
      pixels[1][y * kSize + x] =
          static_cast<uint16_t>((x * 29 + y * 71 + x * y * 3) & 0x3ff);
    }
  }
  for (int hbd = 0; hbd <= 1; ++hbd) {
    for (int i = 0; i < 3; ++i) {
      uint32_t hv1 = 0, hv2 = 0;
      av2_get_block_hash_value(&info_, pixels[hbd], kSize, 4 << i, &hv1, &hv2);
      EXPECT_EQ(kExpected[hbd][i], hv2)
          << "hbd " << hbd << " size " << (4 << i);
    }
  }
}

TEST_F(AV2BlockHashTest, BucketCapAndDispersion) {
  ASSERT_TRUE(av2_hash_tables_create(&info_, 1));
  hash_table *t = &info_.tile_tables[0];
  // 32x32 -> 25x25 = 625 8x8 positions (> 256 cap) plus adjacent buckets.
  const int kW = 32, kH = 32, kStride = kW + 8;
  const uint32_t kHash = 0x12345678u, kPrev = kHash - 1u, kNext = kHash + 1u;
  std::vector<uint32_t> hashes(kStride * kH, kHash);
  hashes[1 * kStride + 1] = kPrev;
  hashes[3 * kStride + 2] = kNext;
  const IntraBCHashRegion reg = { 0, 0, kW, kH };
  ASSERT_TRUE(av2_add_to_hash_map_by_row_with_precal_data(t, hashes.data(),
                                                          kStride, &reg, 8));

  const uint32_t kPfx = 1u << 16;
  const uint32_t key_main = kPfx | (kHash & 0xffffu);
  ExpectSingleEntry(kPfx | (kPrev & 0xffffu), 1, 1, kPrev);
  ExpectSingleEntry(kPfx | (kNext & 0xffffu), 2, 3, kNext);
  ASSERT_EQ(av2_hash_table_count(t, key_main), 256);
  const block_hash *entries = av2_hash_get_first_block_hash(t, key_main);
  std::vector<uint8_t> seen(kW * kH, 0);
  // First 4x4 = 16 entries must be the coarse step-8 grid (0, 8, 16, 24).
  for (int i = 0; i < 256; ++i) {
    ASSERT_LT(entries[i].x, 25u);
    ASSERT_LT(entries[i].y, 25u);
    EXPECT_EQ(entries[i].hash_value2, kHash);
    ASSERT_EQ(seen[entries[i].y * kW + entries[i].x]++, 0u);
    if (i < 16) {
      EXPECT_EQ(entries[i].x % 8u, 0u);
      EXPECT_EQ(entries[i].y % 8u, 0u);
    }
  }

  // Exact visit-once coverage on odd offset regions for all 4 block sizes.
  const int kOddW = 40, kOddH = 42;
  std::vector<uint32_t> unique_h(kOddW * kOddH);
  for (int i = 0; i < kOddW * kOddH; ++i)
    unique_h[i] = static_cast<uint32_t>(i + 1);
  const IntraBCHashRegion odd_reg = { 3, 5, 38, 40 };
  for (int s_idx = 0; s_idx < NUM_INTRABC_HASH_BLOCK_SIZES; ++s_idx) {
    const int bs = 4 << s_idx;
    ASSERT_TRUE(av2_hash_tables_create(&info_, 1));
    t = &info_.tile_tables[0];
    ASSERT_TRUE(av2_add_to_hash_map_by_row_with_precal_data(
        t, unique_h.data(), kOddW, &odd_reg, bs));
    const int x_end = odd_reg.x_end - bs + 1, y_end = odd_reg.y_end - bs + 1;
    for (int y = 0; y < kOddH; ++y) {
      for (int x = 0; x < kOddW; ++x) {
        const uint32_t h = unique_h[y * kOddW + x];
        const uint32_t key =
            (static_cast<uint32_t>(s_idx) << 16) | (h & 0xffffu);
        const bool inside = x >= odd_reg.x_start && x < x_end &&
                            y >= odd_reg.y_start && y < y_end;
        if (inside) {
          ExpectSingleEntry(key, static_cast<uint16_t>(x),
                            static_cast<uint16_t>(y), h);
        } else {
          ASSERT_EQ(av2_hash_table_count(t, key), 0);
        }
      }
    }
  }
}

TEST_F(AV2BlockHashTest, TableResizeAndBounds) {
  EXPECT_FALSE(av2_hash_tables_create(&info_, 0));
  EXPECT_FALSE(av2_hash_tables_create(&info_, -1));

  // Exercise 1 -> 1 (grow/shrink) -> 4 -> 2 table transitions and clearing.
  std::vector<uint32_t> hashes(40 * 40, 0x42u);
  const uint32_t key_8 = (1u << 16) | 0x42u;
  struct Step {
    int tables, dim, expected;
  };
  const Step kSteps[] = {
    { 1, 12, 25 }, { 1, 40, 256 }, { 1, 12, 25 }, { 4, 0, 0 }, { 2, 12, 25 }
  };
  for (const Step &s : kSteps) {
    ASSERT_TRUE(av2_hash_tables_create(&info_, s.tables));
    hash_table *t = &info_.tile_tables[0];
    EXPECT_EQ(info_.num_tile_tables, s.tables);
    EXPECT_EQ(av2_hash_table_count(t, key_8), 0);
    if (s.dim > 0) {
      const IntraBCHashRegion reg = { 0, 0, s.dim, s.dim };
      ASSERT_TRUE(av2_add_to_hash_map_by_row_with_precal_data(t, hashes.data(),
                                                              40, &reg, 8));
      EXPECT_EQ(av2_hash_table_count(t, key_8), s.expected);
    }
  }
  // Unbuilt size (4x4) and out-of-range size_index must return 0.
  hash_table *t = &info_.tile_tables[0];
  EXPECT_EQ(av2_hash_table_count(t, 0x42u), 0);
  EXPECT_EQ(av2_hash_table_count(
                t, static_cast<uint32_t>(NUM_INTRABC_HASH_BLOCK_SIZES) << 16),
            0);

  // Tile-to-table index mapping (single and shared >16 tiles).
  info_.table_cols = info_.table_rows = info_.tile_cols_per_table =
      info_.tile_rows_per_table = 1;
  EXPECT_EQ(av2_intrabc_hash_table_idx(&info_, 0, 0), 0);
  info_.table_cols = info_.table_rows = 4;
  info_.tile_cols_per_table = 2;
  const int kIdxCases[][3] = {
    { 0, 0, 0 }, { 0, 1, 0 }, { 0, 2, 1 }, { 3, 7, 15 }
  };
  for (const auto &c : kIdxCases) {
    EXPECT_EQ(av2_intrabc_hash_table_idx(&info_, c[0], c[1]), c[2]);
  }

  info_.frame_hash_width = info_.frame_hash_height = 8;
  av2_hash_free_frame_buffers(&info_);
  EXPECT_EQ(info_.frame_hash_width, 0);
  EXPECT_EQ(info_.frame_hash_height, 0);
  EXPECT_NE(info_.tile_tables, nullptr);
  av2_hash_tables_destroy(&info_);
  EXPECT_EQ(info_.tile_tables, nullptr);
  EXPECT_EQ(info_.num_tile_tables, 0);
  EXPECT_EQ(info_.table_cols | info_.table_rows | info_.tile_cols_per_table |
                info_.tile_rows_per_table,
            0);
}

}  // namespace
