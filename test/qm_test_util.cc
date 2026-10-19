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

#include "test/qm_test_util.h"

#include <memory>

#include "av2/encoder/bitstream.h"
#include "av2/encoder/encoder.h"

namespace qm_test {

uint32_t WriteUserQmObuWithEncoder(int level, qm_val_t ***qm_set,
                                   uint8_t *dst) {
  std::unique_ptr<AV2_COMP> cpi(new AV2_COMP());
  struct qm_obu *obu = &cpi->qmobu_list[0];
  obu->qm_bit_map = 1 << level;
  obu->qm_chroma_info_present_flag = 1;
  obu->qm_list[level].is_user_defined_qm = true;
  obu->qm_list[level].quantizer_matrix = qm_set;
  return write_qm_obu(cpi.get(), 0, dst);
}

}  // namespace qm_test
