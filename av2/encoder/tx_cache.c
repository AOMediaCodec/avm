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

#include <assert.h>
#include <string.h>

#include "avm/avm_integer.h"
#include "av2/encoder/tx_cache.h"

#if defined(__clang__) && defined(__has_attribute)
#if __has_attribute(no_sanitize)
#define AVM_NO_UNSIGNED_OVERFLOW_CHECK \
  __attribute__((no_sanitize("unsigned-integer-overflow")))
#endif
#endif

#ifndef AVM_NO_UNSIGNED_OVERFLOW_CHECK
#define AVM_NO_UNSIGNED_OVERFLOW_CHECK
#endif

AVM_NO_UNSIGNED_OVERFLOW_CHECK static AVM_INLINE uint64_t
tx_cache_fold(uint64_t h, uint64_t v) {
  h ^= v;
  h *= 1099511628211ULL;
  return h;
}

static AVM_INLINE uint32_t crc32c_u64_c(uint32_t crc, uint64_t v) {
  for (int i = 0; i < 64; ++i) {
    const uint32_t bit = (crc ^ (uint32_t)v) & 1u;
    crc >>= 1;
    if (bit) crc ^= 0x82F63B78u;
    v >>= 1;
  }
  return crc;
}

// Dual-stream CRC-32C over the residual, the quantizer and the entropy
// contexts.
uint64_t av2_tx_cache_hash_c(const int16_t *residual, int stride, int tx_w,
                             int tx_h, int qindex, int txb_skip_ctx,
                             int dc_sign_ctx) {
  assert(stride >= tx_w);  // else rows overlap and distinct residuals alias
  assert((tx_w & 3) == 0);
  uint32_t crc_lo = 0xFFFFFFFFu;
  uint32_t crc_hi = 0x9E3779B9u;
  for (int r = 0; r < tx_h; ++r) {
    const int16_t *row = residual + (size_t)r * stride;
    for (int c = 0; c < tx_w; c += 4) {
      uint64_t v;
      memcpy(&v, &row[c], sizeof(v));
      crc_lo = crc32c_u64_c(crc_lo, v);
      crc_hi = crc32c_u64_c(crc_hi, v ^ 0xA5A5A5A5A5A5A5A5ULL);
    }
  }
  const uint64_t meta0 = ((uint64_t)qindex << 32) |
                         ((uint64_t)txb_skip_ctx << 16) | (uint32_t)dc_sign_ctx;
  const uint64_t meta1 = ((uint64_t)tx_w << 32) | (uint32_t)tx_h;
  crc_lo = crc32c_u64_c(crc_lo, meta0);
  crc_hi = crc32c_u64_c(crc_hi, meta1);
  return ((uint64_t)crc_hi << 32) | crc_lo;
}

// Fold in the rest of the state that can flip which candidate wins. Only
// bounded fields are bit-packed; unbounded ones are folded separately so they
// cannot alias. The superblock coordinates are zero: the key is scoped by the
// table's scope instead (see tx_cache.h).
AVM_NO_UNSIGNED_OVERFLOW_CHECK uint64_t av2_tx_cache_mix(
    uint64_t h, uint32_t sb_row, uint32_t sb_col, int is_inter, int is_fsc,
    int intra_mode, int rd_model, int skip_trellis, int tx_set_type,
    int use_qmatrix, int rdmult, int is_dry_pass) {
  const uint32_t flags =
      ((is_inter != 0) << 0) | ((is_fsc != 0) << 1) |
      ((skip_trellis != 0) << 2) | ((use_qmatrix != 0) << 3) |
      ((rd_model & 0xF) << 4) | ((intra_mode & 0x3F) << 8) |
      ((is_dry_pass != 0) << 14) | ((tx_set_type & 0xFF) << 16);
  h = tx_cache_fold(h, flags);
  h = tx_cache_fold(h, (uint32_t)rdmult);
  h = tx_cache_fold(h, ((uint64_t)sb_row << 32) | sb_col);
  h ^= h >> 31;
  return h ? h : 1;
}

AVM_NO_UNSIGNED_OVERFLOW_CHECK uint64_t av2_tx_cache_fold(uint64_t h,
                                                          uint64_t v) {
  return tx_cache_fold(h, v);
}

#undef AVM_NO_UNSIGNED_OVERFLOW_CHECK

void av2_tx_cache_new_scope(TxCache *cache) {
  ++cache->scope;
  if (cache->scope + 1 == 0) {
    // The tag (scope + 1) would wrap to 0, which means "never written", and
    // would also start reusing old tags: clear the table and start over.
    memset(cache->entries, 0, sizeof(cache->entries));
    cache->scope = 0;
  }
}

// Cached winning tx_type for the current scope, or -1 on a miss. A
// never-written slot (tag 0) ends the probe: no store for this scope can have
// walked past it.
int av2_tx_cache_lookup(const TxCache *cache, uint64_t key) {
  const uint32_t tag = cache->scope + 1;
  const uint32_t idx = (uint32_t)key & TX_CACHE_MASK;
  for (int p = 0; p < TX_CACHE_PROBE; ++p) {
    const TxCacheEntry *e = &cache->entries[(idx + p) & TX_CACHE_MASK];
    if (e->tag == 0) return -1;
    if (e->tag == tag && e->key == key) return e->winner;
  }
  return -1;
}

// Takes the first slot in the window that is free, stale, or already this key.
void av2_tx_cache_store(TxCache *cache, uint64_t key, uint16_t winner) {
  const uint32_t tag = cache->scope + 1;
  const uint32_t idx = (uint32_t)key & TX_CACHE_MASK;
  for (int p = 0; p < TX_CACHE_PROBE; ++p) {
    TxCacheEntry *e = &cache->entries[(idx + p) & TX_CACHE_MASK];
    if (e->tag != tag || e->key == key) {
      e->key = key;
      e->winner = winner;
      e->has_full = 0;
      e->tag = tag;
      return;
    }
  }
  // Window full of this scope's entries: overwrite the first so it never
  // stalls.
  TxCacheEntry *e = &cache->entries[idx];
  e->key = key;
  e->winner = winner;
  e->has_full = 0;
  e->tag = tag;
}

const TxCacheEntry *av2_tx_cache_lookup_entry(const TxCache *cache,
                                              uint64_t key) {
  const uint32_t tag = cache->scope + 1;
  const uint32_t idx = (uint32_t)key & TX_CACHE_MASK;
  for (int p = 0; p < TX_CACHE_PROBE; ++p) {
    const TxCacheEntry *e = &cache->entries[(idx + p) & TX_CACHE_MASK];
    if (e->tag == 0) return NULL;
    if (e->tag == tag && e->key == key) return e;
  }
  return NULL;
}

void av2_tx_cache_store_full(TxCache *cache, uint64_t key, uint16_t winner,
                             int32_t rate, int64_t dist, int64_t sse,
                             uint16_t eob, uint8_t txb_ctx,
                             uint8_t skip_trellis) {
  const uint32_t tag = cache->scope + 1;
  const uint32_t idx = (uint32_t)key & TX_CACHE_MASK;
  TxCacheEntry *slot = &cache->entries[idx];
  for (int p = 0; p < TX_CACHE_PROBE; ++p) {
    TxCacheEntry *e = &cache->entries[(idx + p) & TX_CACHE_MASK];
    if (e->tag != tag || e->key == key) {
      slot = e;
      break;
    }
  }
  slot->key = key;
  slot->winner = winner;
  slot->eob = eob;
  slot->txb_ctx = txb_ctx;
  slot->skip_trellis = skip_trellis;
  slot->has_full = 1;
  slot->rate = rate;
  slot->dist = dist;
  slot->sse = sse;
  slot->tag = tag;
}
