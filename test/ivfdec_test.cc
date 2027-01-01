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

#include <cstdio>
#include <cstring>

#include "avm_ports/mem_ops.h"
#include "common/ivfdec.h"
#include "common/tools_common.h"
#include "test/video_source.h"
#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

namespace {

struct IvfFramerateParam {
  int header_rate;
  int header_scale;
  int expected_numerator;
  int expected_denominator;
};

class IvfFramerateTest : public ::testing::TestWithParam<IvfFramerateParam> {};

TEST_P(IvfFramerateTest, ReadsFramerateFromHeader) {
  const IvfFramerateParam &param = GetParam();

  char header[32] = { 'D', 'K', 'I', 'F' };
  mem_put_le16(header + 6, 32);  // header size
  mem_put_le16(header + 12, 352);
  mem_put_le16(header + 14, 288);
  mem_put_le32(header + 16, param.header_rate);
  mem_put_le32(header + 20, param.header_scale);

  libavm_test::TempOutFile ivf_file;
  ASSERT_NE(ivf_file.file(), nullptr);
  ASSERT_EQ(fwrite(header, 1, sizeof(header), ivf_file.file()), sizeof(header));
  rewind(ivf_file.file());

  AvxInputContext input;
  memset(&input, 0, sizeof(input));
  input.file = ivf_file.file();

  ASSERT_EQ(file_is_ivf(&input), 1);
  EXPECT_EQ(input.framerate.numerator, param.expected_numerator);
  EXPECT_EQ(input.framerate.denominator, param.expected_denominator);
}

const IvfFramerateParam kIvfFramerateParams[] = {
  // Integer frame rates.
  { 30, 1, 30, 1 },
  { 999, 1, 999, 1 },
  // Fractional frame rates.
  { 24000, 1001, 24000, 1001 },
  { 30000, 1001, 30000, 1001 },
  { 60000, 1001, 60000, 1001 },
  // Invalid frame rates fall back to 30 fps.
  { 0, 1, 30, 1 },
  { 30, 0, 30, 1 },
  { -1, 1, 30, 1 },
  { 1000, 1, 30, 1 },
  { 90000, 1, 30, 1 },
  { 30, 1000000000, 30, 1 },
};

INSTANTIATE_TEST_SUITE_P(IvfDec, IvfFramerateTest,
                         ::testing::ValuesIn(kIvfFramerateParams));

}  // namespace
