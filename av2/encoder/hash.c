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

#include "av2/encoder/hash.h"

#include <assert.h>
#include <stddef.h>

#include "config/av2_rtcd.h"

/* CRC-32C (iSCSI) polynomial in reversed bit order. */
#define POLY 0x82f63b78u

/* Construct table for software CRC-32C calculation. */
void av2_crc32c_calculator_init(CRC32C *p_crc32c) {
  uint32_t crc;

  for (int n = 0; n < 256; n++) {
    crc = (uint32_t)n;
    crc = crc & 1 ? (crc >> 1) ^ POLY : crc >> 1;
    crc = crc & 1 ? (crc >> 1) ^ POLY : crc >> 1;
    crc = crc & 1 ? (crc >> 1) ^ POLY : crc >> 1;
    crc = crc & 1 ? (crc >> 1) ^ POLY : crc >> 1;
    crc = crc & 1 ? (crc >> 1) ^ POLY : crc >> 1;
    crc = crc & 1 ? (crc >> 1) ^ POLY : crc >> 1;
    crc = crc & 1 ? (crc >> 1) ^ POLY : crc >> 1;
    crc = crc & 1 ? (crc >> 1) ^ POLY : crc >> 1;
    p_crc32c->table[0][n] = crc;
  }
  for (int n = 0; n < 256; n++) {
    crc = p_crc32c->table[0][n];
    for (int k = 1; k < 8; k++) {
      crc = p_crc32c->table[0][crc & 0xff] ^ (crc >> 8);
      p_crc32c->table[k][n] = crc;
    }
  }
}

/* Table-driven software version as a fall-back.  This is about 15 times slower
 than using the hardware instructions.  This assumes little-endian integers,
 as is the case on Intel processors that the assembler code here is for. */
uint32_t av2_get_crc32c_value_c(void *c, uint8_t *buf, size_t len) {
  const uint8_t *next = (const uint8_t *)(buf);
  uint64_t crc;
  CRC32C *p = (CRC32C *)c;
  crc = 0xffffffffu;
  while (len && ((uintptr_t)next & 7) != 0) {
    crc = p->table[0][(crc ^ *next++) & 0xff] ^ (crc >> 8);
    len--;
  }
  while (len >= 8) {
    crc ^= *(const uint64_t *)next;
    crc = p->table[7][crc & 0xff] ^ p->table[6][(crc >> 8) & 0xff] ^
          p->table[5][(crc >> 16) & 0xff] ^ p->table[4][(crc >> 24) & 0xff] ^
          p->table[3][(crc >> 32) & 0xff] ^ p->table[2][(crc >> 40) & 0xff] ^
          p->table[1][(crc >> 48) & 0xff] ^ p->table[0][crc >> 56];
    next += 8;
    len -= 8;
  }
  while (len) {
    crc = p->table[0][(crc ^ *next++) & 0xff] ^ (crc >> 8);
    len--;
  }
  return (uint32_t)crc ^ 0xffffffffu;
}

// For each of the width positions in a row, hashes the 4 sub-block hashes at
// that position and sub_size to the right of it, in top and then in bottom.
// The two rows are separate pointers so they can come from a ring buffer.
// Each value goes into the CRC low byte first, as the CRC32C instructions take
// it, so the hash does not depend on the byte order of the CPU.
void av2_combine_block_hashes_c(void *crc_calculator, const uint32_t *top,
                                const uint32_t *bottom, uint32_t *dst,
                                int width, int sub_size) {
  assert(width >= 0);
  if (width <= 0) return;
  assert(sub_size > 0);
  assert(crc_calculator != NULL && top != NULL && bottom != NULL &&
         dst != NULL);
  assert(dst != top && dst != bottom);
  assert(dst != top + sub_size && dst != bottom + sub_size);

  const CRC32C *const p = (const CRC32C *)crc_calculator;
  const uint32_t *const top_right = top + sub_size;
  const uint32_t *const bottom_right = bottom + sub_size;
  for (int x = 0; x < width; x++) {
    const uint32_t v[4] = { top[x], top_right[x], bottom[x], bottom_right[x] };
    uint32_t crc = 0xffffffffu;
    for (int i = 0; i < 4; i++) {
      crc ^= v[i];
      crc = p->table[3][crc & 0xff] ^ p->table[2][(crc >> 8) & 0xff] ^
            p->table[1][(crc >> 16) & 0xff] ^ p->table[0][crc >> 24];
    }
    dst[x] = crc ^ 0xffffffffu;
  }
}
