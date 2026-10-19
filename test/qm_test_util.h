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

#ifndef AVM_TEST_QM_TEST_UTIL_H_
#define AVM_TEST_QM_TEST_UTIL_H_

#include <cstdint>

#include "av2/common/quant_common.h"

namespace qm_test {

// Writes a QM OBU carrying `qm_set` as user-defined QM `level`, with chroma,
// through the encoder's write_qm_obu(). This lives apart from qm_test.cc
// because av2/encoder/encoder.h and av2/decoder/decoder.h both define
// ThreadData, so no translation unit can include both.
uint32_t WriteUserQmObuWithEncoder(int level, qm_val_t ***qm_set, uint8_t *dst);

}  // namespace qm_test

#endif  // AVM_TEST_QM_TEST_UTIL_H_
