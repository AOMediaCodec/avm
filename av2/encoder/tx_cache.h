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

// Transform search result cache.  An entry holds the transform type that won
// for a key, plus the scope it was produced in so that entries from earlier
// scopes are ignored and recycled instead of cleared.  The table is
// heap-allocated on demand per ThreadData (referenced from TxfmSearchInfo)
// when TX_SPEED_FEATURES::use_tx_result_cache is enabled.
//
// A scope is one superblock row of a tile (see av2_encode_sb_row()). It must
// not be wider: each thread has its own table, and a superblock row is the
// largest unit that is always encoded by a single thread, in the same order,
// regardless of the number of threads or of tile / row multi-threading. With
// a wider (e.g. frame) scope, hits would depend on which blocks the same
// thread happened to encode earlier, making the output depend on the thread
// count.

#ifndef AVM_AV2_ENCODER_TX_CACHE_H_
#define AVM_AV2_ENCODER_TX_CACHE_H_

#include <stdint.h>

#include "config/av2_rtcd.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TX_CACHE_BITS 16  // 64K entries, 1 MiB
#define TX_CACHE_SIZE (1u << TX_CACHE_BITS)
#define TX_CACHE_MASK (TX_CACHE_SIZE - 1u)
#define TX_CACHE_PROBE 8  // linear probe depth

/*! Cache slot: a fully mixed key, the transform type that won for it, and the
 *  scope it belongs to.
 */
typedef struct {
  uint64_t key;     // hash of the residual and all state that picks the winner
  uint16_t winner;  // full tx_type: primary | secondary | secondary set
  uint16_t eob;     // winning eob (used by speed-0 full-result cache)
  uint8_t txb_ctx;  // winning txb_entropy_ctx
  uint8_t skip_trellis;  // winning post-SATD skip_trellis flag
  uint8_t has_full;      // 1 if full RD stats are populated
  uint8_t pad_;
  uint32_t tag;  // scope + 1; 0 means never written, stale = recycled
  int32_t rate;  // winning best_rd_stats.rate
  int64_t dist;  // winning best_rd_stats.dist
  int64_t sse;   // winning best_rd_stats.sse
} TxCacheEntry;

/*! Transform search result cache. Entries are scoped to the scope they were
 *  produced in, so the table is never cleared (except on scope wrap-around).
 */
typedef struct {
  TxCacheEntry entries[TX_CACHE_SIZE];
  uint32_t scope;  // current scope; bumped by av2_tx_cache_new_scope()
} TxCache;

/*! Folds an extra 64-bit state word into hash \c h using FNV-1a mixing. */
uint64_t av2_tx_cache_fold(uint64_t h, uint64_t v);

/*! Folds the remaining state that can flip which candidate wins into the seed
 *  \c h and returns the final, never-zero cache key. \c is_dry_pass keeps the
 *  fast two-pass dry pass, which searches fewer tx types, apart from the rest.
 */
uint64_t av2_tx_cache_mix(uint64_t h, uint32_t sb_row, uint32_t sb_col,
                          int is_inter, int is_fsc, int intra_mode,
                          int rd_model, int skip_trellis, int tx_set_type,
                          int use_qmatrix, int rdmult, int is_dry_pass);

/*! Starts a new scope: all entries stored so far become invisible. */
void av2_tx_cache_new_scope(TxCache *cache);

/*! Returns the winning tx_type cached for \c key in the current scope, or -1
 *  on a miss.
 */
int av2_tx_cache_lookup(const TxCache *cache, uint64_t key);

/*! Stores \c winner as the result for \c key in the current scope. */
void av2_tx_cache_store(TxCache *cache, uint64_t key, uint16_t winner);

/*! Returns a pointer to the cached entry for \c key in the current scope, or
 *  NULL on a miss.
 */
const TxCacheEntry *av2_tx_cache_lookup_entry(const TxCache *cache,
                                              uint64_t key);

/*! Stores \c winner and full RD stats for \c key in the current scope. */
void av2_tx_cache_store_full(TxCache *cache, uint64_t key, uint16_t winner,
                             int32_t rate, int64_t dist, int64_t sse,
                             uint16_t eob, uint8_t txb_ctx,
                             uint8_t skip_trellis);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_ENCODER_TX_CACHE_H_
