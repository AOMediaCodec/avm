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

#ifndef AVM_AV2_ENCODER_HASH_H_
#define AVM_AV2_ENCODER_HASH_H_

#include "config/avm_config.h"

#include "avm/avm_integer.h"

#ifdef __cplusplus
extern "C" {
#endif

// CRC32C: POLY = 0x82f63b78;
typedef struct _CRC32C {
  /* Table for a quadword-at-a-time software crc. */
  uint32_t table[8][256];
} CRC32C;

// init table for software version crc32c
void av2_crc32c_calculator_init(CRC32C *p_crc32c);

// IntraBC is restricted to blocks smaller than 64x64 (see av2_allow_intrabc()),
// so the largest square block hashed is 32x32 (16x16 = 256 2x2 sub-blocks).
#define MAX_INTRABC_HASH_BLOCK_SIZE_LOG2 5
#define MAX_INTRABC_HASH_BLOCK_SIZE (1 << MAX_INTRABC_HASH_BLOCK_SIZE_LOG2)
#define AVM_BUFFER_SIZE_FOR_BLOCK_HASH \
  (1 << (2 * (MAX_INTRABC_HASH_BLOCK_SIZE_LOG2 - 1)))

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_ENCODER_HASH_H_
