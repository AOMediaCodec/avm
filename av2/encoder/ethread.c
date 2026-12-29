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

#include <assert.h>
#include <stddef.h>

#include "config/avm_dsp_rtcd.h"
#include "config/avm_scale_rtcd.h"

#include "avm_dsp/psnr.h"
#include "av2/common/av2_loopfilter.h"
#include "av2/common/thread_common.h"
#include "av2/common/tip.h"
#include "av2/common/warped_motion.h"

#include "av2/encoder/encodeframe.h"
#include "av2/encoder/encodeframe_utils.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/encoder_alloc.h"
#include "av2/encoder/ethread.h"
#include "av2/encoder/firstpass.h"
#include "av2/encoder/global_motion.h"
#include "av2/encoder/global_motion_facade.h"
#include "av2/encoder/rdopt.h"
#include "avm_dsp/avm_dsp_common.h"
#include "av2/encoder/tpl_model.h"

static AVM_INLINE void accumulate_rd_opt(ThreadData *td, ThreadData *td_t) {
  for (int i = 0; i < REFERENCE_MODES; i++)
    td->rd_counts.comp_pred_diff[i] += td_t->rd_counts.comp_pred_diff[i];

  td->rd_counts.compound_ref_used_flag |=
      td_t->rd_counts.compound_ref_used_flag;
  td->rd_counts.skip_mode_used_flag |= td_t->rd_counts.skip_mode_used_flag;

  for (int i = 0; i < TX_SIZES_ALL; i++) {
    for (int j = 0; j < PRIMARY_TX_TYPES; j++)
      td->rd_counts.tx_type_used[i][j] += td_t->rd_counts.tx_type_used[i][j];
  }

  for (int i = 0; i < 2; i++) {
    td->rd_counts.warped_used[i] += td_t->rd_counts.warped_used[i];
    td->rd_counts.seg_tmp_pred_cost[i] += td_t->rd_counts.seg_tmp_pred_cost[i];
  }
  td->rd_counts.bawp_eligible_area += td_t->rd_counts.bawp_eligible_area;
  td->rd_counts.bawp_used_area += td_t->rd_counts.bawp_used_area;
}

void av2_row_mt_sync_read_dummy(AV2EncRowMultiThreadSync *row_mt_sync, int r,
                                int c) {
  (void)row_mt_sync;
  (void)r;
  (void)c;
  return;
}

void av2_row_mt_sync_write_dummy(AV2EncRowMultiThreadSync *row_mt_sync, int r,
                                 int c, int cols) {
  (void)row_mt_sync;
  (void)r;
  (void)c;
  (void)cols;
  return;
}

void av2_row_mt_sync_read(AV2EncRowMultiThreadSync *row_mt_sync, int r, int c) {
#if CONFIG_MULTITHREAD
  const int nsync = row_mt_sync->sync_range;

  if (r) {
    pthread_mutex_t *const mutex = &row_mt_sync->mutex_[r - 1];
    pthread_mutex_lock(mutex);

    while (c > row_mt_sync->num_finished_cols[r - 1] - nsync) {
      pthread_cond_wait(&row_mt_sync->cond_[r - 1], mutex);
    }
    pthread_mutex_unlock(mutex);
  }
#else
  (void)row_mt_sync;
  (void)r;
  (void)c;
#endif  // CONFIG_MULTITHREAD
}

void av2_row_mt_sync_write(AV2EncRowMultiThreadSync *row_mt_sync, int r, int c,
                           int cols) {
#if CONFIG_MULTITHREAD
  const int nsync = row_mt_sync->sync_range;
  int cur;
  // Only signal when there are enough encoded blocks for next row to run.
  int sig = 1;

  if (c < cols - 1) {
    cur = c;
    if (c % nsync) sig = 0;
  } else {
    cur = cols + nsync;
  }

  if (sig) {
    pthread_mutex_lock(&row_mt_sync->mutex_[r]);

    row_mt_sync->num_finished_cols[r] = cur;

    pthread_cond_signal(&row_mt_sync->cond_[r]);
    pthread_mutex_unlock(&row_mt_sync->mutex_[r]);
  }
#else
  (void)row_mt_sync;
  (void)r;
  (void)c;
  (void)cols;
#endif  // CONFIG_MULTITHREAD
}

// Allocate memory for row synchronization
static void row_mt_sync_mem_alloc(AV2EncRowMultiThreadSync *row_mt_sync,
                                  AV2_COMMON *cm, int rows) {
#if CONFIG_MULTITHREAD
  int i;

  CHECK_MEM_ERROR(cm, row_mt_sync->mutex_,
                  avm_malloc(sizeof(*row_mt_sync->mutex_) * rows));
  if (row_mt_sync->mutex_) {
    for (i = 0; i < rows; ++i) {
      pthread_mutex_init(&row_mt_sync->mutex_[i], NULL);
    }
  }

  CHECK_MEM_ERROR(cm, row_mt_sync->cond_,
                  avm_malloc(sizeof(*row_mt_sync->cond_) * rows));
  if (row_mt_sync->cond_) {
    for (i = 0; i < rows; ++i) {
      pthread_cond_init(&row_mt_sync->cond_[i], NULL);
    }
  }
#endif  // CONFIG_MULTITHREAD

  CHECK_MEM_ERROR(cm, row_mt_sync->num_finished_cols,
                  avm_malloc(sizeof(*row_mt_sync->num_finished_cols) * rows));

  row_mt_sync->rows = rows;
  // Set up nsync.
  row_mt_sync->sync_range = 1;
}

// Deallocate row based multi-threading synchronization related mutex and data
static void row_mt_sync_mem_dealloc(AV2EncRowMultiThreadSync *row_mt_sync) {
  if (row_mt_sync != NULL) {
#if CONFIG_MULTITHREAD
    int i;

    if (row_mt_sync->mutex_ != NULL) {
      for (i = 0; i < row_mt_sync->rows; ++i) {
        pthread_mutex_destroy(&row_mt_sync->mutex_[i]);
      }
      avm_free(row_mt_sync->mutex_);
    }
    if (row_mt_sync->cond_ != NULL) {
      for (i = 0; i < row_mt_sync->rows; ++i) {
        pthread_cond_destroy(&row_mt_sync->cond_[i]);
      }
      avm_free(row_mt_sync->cond_);
    }
#endif  // CONFIG_MULTITHREAD
    avm_free(row_mt_sync->num_finished_cols);

    // clear the structure as the source of this call may be dynamic change
    // in tiles in which case this call will be followed by an _alloc()
    // which may fail.
    av2_zero(*row_mt_sync);
  }
}

static void row_mt_mem_alloc(AV2_COMP *cpi, int max_rows, int max_cols,
                             int alloc_row_ctx) {
  struct AV2Common *cm = &cpi->common;
  AV2EncRowMultiThreadInfo *const enc_row_mt = &cpi->mt_info.enc_row_mt;
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  int tile_col, tile_row;

  // Allocate memory for row based multi-threading
  for (tile_row = 0; tile_row < tile_rows; tile_row++) {
    for (tile_col = 0; tile_col < tile_cols; tile_col++) {
      int tile_index = tile_row * tile_cols + tile_col;
      TileDataEnc *const this_tile = &cpi->tile_data[tile_index];

      row_mt_sync_mem_alloc(&this_tile->row_mt_sync, cm, max_rows);

      this_tile->row_ctx = NULL;
      if (alloc_row_ctx) {
        assert(max_cols > 0);
        const int num_row_ctx = AVMMAX(1, (max_cols - 1));
        CHECK_MEM_ERROR(cm, this_tile->row_ctx,
                        (FRAME_CONTEXT *)avm_memalign(
                            16, num_row_ctx * sizeof(*this_tile->row_ctx)));
      }
    }
  }
  enc_row_mt->allocated_tile_cols = tile_cols;
  enc_row_mt->allocated_tile_rows = tile_rows;
  enc_row_mt->allocated_rows = max_rows;
  enc_row_mt->allocated_cols = max_cols - 1;
  enc_row_mt->row_mt_exit = false;
}

void av2_row_mt_mem_dealloc(AV2_COMP *cpi) {
  AV2EncRowMultiThreadInfo *const enc_row_mt = &cpi->mt_info.enc_row_mt;
  const int tile_cols = enc_row_mt->allocated_tile_cols;
  const int tile_rows = enc_row_mt->allocated_tile_rows;
  int tile_col, tile_row;

  // Free row based multi-threading sync memory
  for (tile_row = 0; tile_row < tile_rows; tile_row++) {
    for (tile_col = 0; tile_col < tile_cols; tile_col++) {
      int tile_index = tile_row * tile_cols + tile_col;
      TileDataEnc *const this_tile = &cpi->tile_data[tile_index];

      row_mt_sync_mem_dealloc(&this_tile->row_mt_sync);

      if (cpi->oxcf.algo_cfg.cdf_update_mode) avm_free(this_tile->row_ctx);
    }
  }
  enc_row_mt->allocated_rows = 0;
  enc_row_mt->allocated_cols = 0;
  enc_row_mt->allocated_tile_cols = 0;
  enc_row_mt->allocated_tile_rows = 0;
}

static AVM_INLINE void assign_tile_to_thread(int *thread_id_to_tile_id,
                                             int num_tiles, int num_workers) {
  int tile_id = 0;
  int i;

  for (i = 0; i < num_workers; i++) {
    thread_id_to_tile_id[i] = tile_id++;
    if (tile_id == num_tiles) tile_id = 0;
  }
}

static AVM_INLINE int get_next_job(TileDataEnc *const tile_data,
                                   int *current_mi_row, int mib_size) {
  AV2EncRowMultiThreadSync *const row_mt_sync = &tile_data->row_mt_sync;
  const int mi_row_end = tile_data->tile_info.mi_row_end;

  if (row_mt_sync->next_mi_row < mi_row_end) {
    *current_mi_row = row_mt_sync->next_mi_row;
    row_mt_sync->num_threads_working++;
    row_mt_sync->next_mi_row += mib_size;
    return 1;
  }
  return 0;
}

static AVM_INLINE void switch_tile_and_get_next_job(
    AV2_COMMON *const cm, TileDataEnc *const tile_data, int *cur_tile_id,
    int *current_mi_row, int *end_of_frame, int is_firstpass) {
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;

  int tile_id = -1;  // Stores the tile ID with minimum proc done
  int max_mis_to_encode = 0;
  int min_num_threads_working = INT_MAX;

  for (int tile_row = 0; tile_row < tile_rows; tile_row++) {
    for (int tile_col = 0; tile_col < tile_cols; tile_col++) {
      int tile_index = tile_row * tile_cols + tile_col;
      TileDataEnc *const this_tile = &tile_data[tile_index];
      AV2EncRowMultiThreadSync *const row_mt_sync = &this_tile->row_mt_sync;

      int num_b_rows_in_tile =
          is_firstpass ? av2_get_mb_rows_in_tile(this_tile->tile_info)
                       : av2_get_sb_rows_in_tile(cm, this_tile->tile_info);
      int num_b_cols_in_tile =
          is_firstpass ? av2_get_mb_cols_in_tile(this_tile->tile_info)
                       : av2_get_sb_cols_in_tile(cm, this_tile->tile_info);
      int theoretical_limit_on_threads =
          AVMMIN((num_b_cols_in_tile + 1) >> 1, num_b_rows_in_tile);
      int num_threads_working = row_mt_sync->num_threads_working;

      if (num_threads_working < theoretical_limit_on_threads) {
        int num_mis_to_encode =
            this_tile->tile_info.mi_row_end - row_mt_sync->next_mi_row;

        // Tile to be processed by this thread is selected on the basis of
        // availability of jobs:
        // 1) If jobs are available, tile to be processed is chosen on the
        // basis of minimum number of threads working for that tile. If two or
        // more tiles have same number of threads working for them, then the
        // tile with maximum number of jobs available will be chosen.
        // 2) If no jobs are available, then end_of_frame is reached.
        if (num_mis_to_encode > 0) {
          if (num_threads_working < min_num_threads_working) {
            min_num_threads_working = num_threads_working;
            max_mis_to_encode = 0;
          }
          if (num_threads_working == min_num_threads_working &&
              num_mis_to_encode > max_mis_to_encode) {
            tile_id = tile_index;
            max_mis_to_encode = num_mis_to_encode;
          }
        }
      }
    }
  }
  if (tile_id == -1) {
    *end_of_frame = 1;
  } else {
    // Update the current tile id to the tile id that will be processed next,
    // which will be the least processed tile.
    *cur_tile_id = tile_id;
    get_next_job(&tile_data[tile_id], current_mi_row,
                 is_firstpass ? FP_MIB_SIZE : cm->mib_size);
  }
}

static int fp_enc_row_mt_worker_hook(void *arg1, void *unused) {
  EncWorkerData *const thread_data = (EncWorkerData *)arg1;
  AV2_COMP *const cpi = thread_data->cpi;
  AV2_COMMON *const cm = &cpi->common;
  int thread_id = thread_data->thread_id;
  AV2EncRowMultiThreadInfo *const enc_row_mt = &cpi->mt_info.enc_row_mt;
  int cur_tile_id = enc_row_mt->thread_id_to_tile_id[thread_id];
#if CONFIG_MULTITHREAD
  pthread_mutex_t *enc_row_mt_mutex_ = enc_row_mt->mutex_;
#endif
  (void)unused;

  assert(cur_tile_id != -1);

  int end_of_frame = 0;
  while (1) {
    int current_mi_row = -1;
#if CONFIG_MULTITHREAD
    pthread_mutex_lock(enc_row_mt_mutex_);
#endif
    if (!get_next_job(&cpi->tile_data[cur_tile_id], &current_mi_row,
                      FP_MIB_SIZE)) {
      // No jobs are available for the current tile. Query for the status of
      // other tiles and get the next job if available
      switch_tile_and_get_next_job(cm, cpi->tile_data, &cur_tile_id,
                                   &current_mi_row, &end_of_frame, 1);
    }
#if CONFIG_MULTITHREAD
    pthread_mutex_unlock(enc_row_mt_mutex_);
#endif
    if (end_of_frame == 1) break;

    TileDataEnc *const this_tile = &cpi->tile_data[cur_tile_id];
    AV2EncRowMultiThreadSync *const row_mt_sync = &this_tile->row_mt_sync;
    ThreadData *td = thread_data->td;

    assert(current_mi_row != -1 &&
           current_mi_row <= this_tile->tile_info.mi_row_end);

    av2_first_pass_row(cpi, td, this_tile, current_mi_row >> FP_MIB_SIZE_LOG2);
#if CONFIG_MULTITHREAD
    pthread_mutex_lock(enc_row_mt_mutex_);
#endif
    row_mt_sync->num_threads_working--;
#if CONFIG_MULTITHREAD
    pthread_mutex_unlock(enc_row_mt_mutex_);
#endif
  }

  return 1;
}

static void set_encoding_done(AV2_COMP *cpi) {
  AV2_COMMON *const cm = &cpi->common;
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  AV2EncRowMultiThreadInfo *const enc_row_mt = &cpi->mt_info.enc_row_mt;
  const int mib_size = cm->seq_params.mib_size;

  // In case of row-multithreading, due to top-right dependency, the worker on
  // an SB row waits for the completion of the encode of the top and top-right
  // SBs. Hence, in case a thread (main/worker) encounters an error, update that
  // encoding of every SB row in the frame is complete in order to avoid the
  // dependent workers of every tile from waiting indefinitely.
  for (int tile_row = 0; tile_row < tile_rows; tile_row++) {
    for (int tile_col = 0; tile_col < tile_cols; tile_col++) {
      TileDataEnc *const this_tile =
          &cpi->tile_data[tile_row * tile_cols + tile_col];
      const TileInfo *const tile_info = &this_tile->tile_info;
      AV2EncRowMultiThreadSync *const row_mt_sync = &this_tile->row_mt_sync;
      const int sb_cols_in_tile = av2_get_sb_cols_in_tile(cm, *tile_info);
      for (int mi_row = tile_info->mi_row_start, sb_row_in_tile = 0;
           mi_row < tile_info->mi_row_end;
           mi_row += mib_size, sb_row_in_tile++) {
        enc_row_mt->sync_write_ptr(row_mt_sync, sb_row_in_tile,
                                   sb_cols_in_tile - 1, sb_cols_in_tile);
      }
    }
  }
}

static AVM_INLINE void free_td_pc_root(ThreadData *td, const AV2_COMMON *cm) {
  av2_free_pc_tree_recursive(td->pc_root, av2_num_planes(cm), 0, 0);
  td->pc_root = NULL;
}

static int enc_row_mt_worker_hook(void *arg1, void *unused) {
  EncWorkerData *const thread_data = (EncWorkerData *)arg1;
  AV2_COMP *const cpi = thread_data->cpi;
  int thread_id = thread_data->thread_id;
  AV2EncRowMultiThreadInfo *const enc_row_mt = &cpi->mt_info.enc_row_mt;
#if CONFIG_MULTITHREAD
  pthread_mutex_t *enc_row_mt_mutex_ = enc_row_mt->mutex_;
#endif
  (void)unused;

  struct avm_internal_error_info *const error_info = &thread_data->error_info;
  MACROBLOCKD *const xd = &thread_data->td->mb.e_mbd;
  xd->error_info = error_info;

  // The jmp_buf is valid only for the duration of the function that calls
  // setjmp(). Therefore, this function must reset the 'setjmp' field to 0
  // before it returns.
  if (setjmp(error_info->jmp)) {
    error_info->setjmp = 0;
#if CONFIG_MULTITHREAD
    pthread_mutex_lock(enc_row_mt_mutex_);
    enc_row_mt->row_mt_exit = true;
    pthread_mutex_unlock(enc_row_mt_mutex_);
#endif
    set_encoding_done(cpi);
    free_td_pc_root(thread_data->td, &cpi->common);
    return 0;
  }
  error_info->setjmp = 1;

  AV2_COMMON *const cm = &cpi->common;
  int cur_tile_id = enc_row_mt->thread_id_to_tile_id[thread_id];

  assert(cur_tile_id != -1);

  if (cpi->sf.rt_sf.use_nonrd_partition && thread_data->td->pc_root == NULL) {
    thread_data->td->pc_root = av2_alloc_pc_tree_node(
        SHARED_PART, 0, 0, cm->sb_size, cm->sb_size, NULL, PARTITION_NONE, 0, 1,
        cm->seq_params.subsampling_x, cm->seq_params.subsampling_y);
  }

  int end_of_frame = 0;
  bool row_mt_exit = false;

  while (1) {
    int current_mi_row = -1;
#if CONFIG_MULTITHREAD
    pthread_mutex_lock(enc_row_mt_mutex_);
#endif
    row_mt_exit = enc_row_mt->row_mt_exit;
    if (!row_mt_exit && !get_next_job(&cpi->tile_data[cur_tile_id],
                                      &current_mi_row, cm->mib_size)) {
      // No jobs are available for the current tile. Query for the status of
      // other tiles and get the next job if available
      switch_tile_and_get_next_job(cm, cpi->tile_data, &cur_tile_id,
                                   &current_mi_row, &end_of_frame, 0);
    }
#if CONFIG_MULTITHREAD
    pthread_mutex_unlock(enc_row_mt_mutex_);
#endif
    // When row_mt_exit is set to true, other workers need not pursue any
    // further jobs.
    if (row_mt_exit) break;

    if (end_of_frame == 1) break;

    TileDataEnc *const this_tile = &cpi->tile_data[cur_tile_id];
    AV2EncRowMultiThreadSync *const row_mt_sync = &this_tile->row_mt_sync;
    const TileInfo *const tile_info = &this_tile->tile_info;
    const int tile_row = tile_info->tile_row;
    const int tile_col = tile_info->tile_col;
    ThreadData *td = thread_data->td;

    assert(current_mi_row != -1 && current_mi_row <= tile_info->mi_row_end);

    td->mb.e_mbd.tile_ctx = td->tctx;

    if (this_tile->allow_update_cdf) {
      td->mb.row_ctx = this_tile->row_ctx;
      if (current_mi_row == tile_info->mi_row_start)
        memcpy(td->mb.e_mbd.tile_ctx, &this_tile->tctx, sizeof(FRAME_CONTEXT));
    } else {
      memcpy(td->mb.e_mbd.tile_ctx, &this_tile->tctx, sizeof(FRAME_CONTEXT));
    }

    av2_init_above_context(&cm->above_contexts, av2_num_planes(cm), tile_row,
                           &td->mb.e_mbd);

    if (cm->seq_params.enable_cfl_intra || cm->seq_params.enable_mhccp) {
      av2_cfl_init(&td->mb.e_mbd.cfl, &cm->seq_params);
    }
    av2_zero(td->mb.e_mbd.ref_mv_bank);

    av2_zero(td->mb.e_mbd.warp_param_bank);

    av2_encode_sb_row(cpi, td, tile_row, tile_col, current_mi_row);
#if CONFIG_MULTITHREAD
    pthread_mutex_lock(enc_row_mt_mutex_);
#endif
    row_mt_sync->num_threads_working--;
#if CONFIG_MULTITHREAD
    pthread_mutex_unlock(enc_row_mt_mutex_);
#endif
  }

  // Worker threads persist pc_root across frames (freed on sb_size change or
  // teardown). Free cpi->td.pc_root because single-threaded paths assume NULL.
  if (thread_data->td == &cpi->td) free_td_pc_root(thread_data->td, cm);
  error_info->setjmp = 0;
  return 1;
}

static int enc_worker_hook(void *arg1, void *arg2) {
  EncWorkerData *const thread_data = (EncWorkerData *)arg1;
  const int num_workers = (int)(intptr_t)arg2;
  AV2_COMP *const cpi = thread_data->cpi;
  MACROBLOCKD *const xd = &thread_data->td->mb.e_mbd;
  struct avm_internal_error_info *const error_info = &thread_data->error_info;
  const AV2_COMMON *const cm = &cpi->common;
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  int t;

  xd->error_info = error_info;

  // The jmp_buf is valid only for the duration of the function that calls
  // setjmp(). Therefore, this function must reset the 'setjmp' field to 0
  // before it returns.
  if (setjmp(error_info->jmp)) {
    error_info->setjmp = 0;
    free_td_pc_root(thread_data->td, cm);
    return 0;
  }
  error_info->setjmp = 1;

  if (cpi->sf.rt_sf.use_nonrd_partition && thread_data->td->pc_root == NULL) {
    thread_data->td->pc_root = av2_alloc_pc_tree_node(
        SHARED_PART, 0, 0, cm->sb_size, cm->sb_size, NULL, PARTITION_NONE, 0, 1,
        cm->seq_params.subsampling_x, cm->seq_params.subsampling_y);
  }

  for (t = thread_data->start; t < tile_rows * tile_cols; t += num_workers) {
    int tile_row = t / tile_cols;
    int tile_col = t % tile_cols;

    TileDataEnc *const this_tile =
        &cpi->tile_data[tile_row * cm->tiles.cols + tile_col];
    thread_data->td->mb.e_mbd.tile_ctx = &this_tile->tctx;
    av2_encode_tile(cpi, thread_data->td, tile_row, tile_col);
  }

  if (thread_data->td == &cpi->td) free_td_pc_root(thread_data->td, cm);
  error_info->setjmp = 0;
  return 1;
}

// Allocates ThreadData and basic scratch buffers shared by firstpass and
// encode/TPL workers for slot i > 0 if not already present. Filter-only
// workers leave thread_data->td == NULL. Idempotent on OOM retry here (and in
// fp_create_enc_workers()); the remaining encode-only allocations in
// create_enc_workers() remain unguarded on retry (though free_thread_data()
// still cleans them up on teardown).
static AVM_INLINE void alloc_worker_thread_data(AV2_COMMON *cm,
                                                EncWorkerData *thread_data) {
  if (thread_data->td == NULL) {
    CHECK_MEM_ERROR(cm, thread_data->td,
                    avm_memalign(32, sizeof(*thread_data->td)));
    av2_zero(*thread_data->td);
  }
  ThreadData *const td = thread_data->td;

  // Set up shared coeff buffers (free any partial allocation from a prior OOM).
  if (td->shared_coeff_buf.dqcoeff_buf[MAX_MB_PLANE - 1] == NULL) {
    av2_free_shared_coeff_buffer(&td->shared_coeff_buf);
    av2_setup_shared_coeff_buffer(cm, &td->shared_coeff_buf);
  }
  if (td->src_diff_buf == NULL) {
    CHECK_MEM_ERROR(cm, td->src_diff_buf,
                    avm_memalign(32, MAX_MB_PLANE * MAX_SB_SQUARE *
                                         sizeof(*td->src_diff_buf)));
  }
  if (td->temp_coeff_buf == NULL) {
    CHECK_MEM_ERROR(cm, td->temp_coeff_buf,
                    avm_memalign(32, MAX_MB_PLANE * MAX_TX_SQUARE *
                                         sizeof(*td->temp_coeff_buf)));
  }
}

static AVM_INLINE void create_enc_workers(AV2_COMP *cpi, int num_workers) {
  AV2_COMMON *const cm = &cpi->common;
  const AVxWorkerInterface *const winterface = avm_get_worker_interface();
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  int sb_mi_size = av2_get_sb_mi_size(cm);

  assert(mt_info->workers != NULL);
  assert(mt_info->tile_thr_data != NULL);
  assert(num_workers <= mt_info->num_workers);

  if (num_workers <= mt_info->num_enc_workers) return;

#if CONFIG_MULTITHREAD
  if (cpi->oxcf.row_mt == 1) {
    AV2EncRowMultiThreadInfo *enc_row_mt = &mt_info->enc_row_mt;
    if (enc_row_mt->mutex_ == NULL) {
      CHECK_MEM_ERROR(cm, enc_row_mt->mutex_,
                      avm_malloc(sizeof(*(enc_row_mt->mutex_))));
      if (enc_row_mt->mutex_) pthread_mutex_init(enc_row_mt->mutex_, NULL);
    }
  }
#endif

  for (int i = mt_info->num_enc_workers; i < num_workers; ++i) {
    AVxWorker *const worker = &mt_info->workers[i];
    EncWorkerData *const thread_data = &mt_info->tile_thr_data[i];

    thread_data->cpi = cpi;
    thread_data->thread_id = i;

    if (i > 0) {
      alloc_worker_thread_data(cm, thread_data);
      thread_data->td->sb_size = cpi->td.sb_size;
      // Set up sms_tree.
      av2_setup_sms_tree(cpi, thread_data->td);
      av2_setup_sms_bufs(cm, thread_data->td);

      for (int x = 0; x < 2; x++)
        CHECK_MEM_ERROR(cm, thread_data->td->hash_value_buffer[x],
                        (uint32_t *)avm_malloc(
                            AVM_BUFFER_SIZE_FOR_BLOCK_HASH *
                            sizeof(*thread_data->td->hash_value_buffer[0])));

      // Allocate frame counters in thread data.
      CHECK_MEM_ERROR(cm, thread_data->td->counts,
                      avm_calloc(1, sizeof(*thread_data->td->counts)));

      // Allocate buffers used by palette coding mode.
      CHECK_MEM_ERROR(
          cm, thread_data->td->palette_buffer,
          avm_memalign(16, sizeof(*thread_data->td->palette_buffer)));

      alloc_compound_type_rd_buffers(cm, &thread_data->td->comp_rd_buffer);

      CHECK_MEM_ERROR(
          cm, thread_data->td->tmp_conv_dst,
          avm_memalign(32, MAX_SB_SIZE * MAX_SB_SIZE *
                               sizeof(*thread_data->td->tmp_conv_dst)));

      CHECK_MEM_ERROR(
          cm, thread_data->td->coef_info,
          avm_malloc(MAX_TX_SQUARE * sizeof(*thread_data->td->coef_info)));

      CHECK_MEM_ERROR(
          cm, thread_data->td->dqcoeff_buf,
          avm_memalign(32,
                       MAX_SB_SQUARE * sizeof(*thread_data->td->dqcoeff_buf)));

      // Temporary buffers used during the SMVR and OPFL processing.
      CHECK_MEM_ERROR(
          cm, thread_data->td->opfl_vxy_bufs,
          avm_memalign(
              32, N_OF_OFFSETS * 4 * sizeof(*thread_data->td->opfl_vxy_bufs)));
      CHECK_MEM_ERROR(
          cm, thread_data->td->opfl_gxy_bufs,
          avm_memalign(
              32, MAX_SB_SQUARE * 4 * sizeof(*thread_data->td->opfl_gxy_bufs)));
      CHECK_MEM_ERROR(
          cm, thread_data->td->opfl_dst_bufs,
          avm_memalign(
              32, MAX_SB_SQUARE * 2 * sizeof(*thread_data->td->opfl_dst_bufs)));

      CHECK_MEM_ERROR(
          cm, thread_data->td->upsample_pred,
          avm_memalign(16, ((MAX_SB_SIZE + 16) + 16) * MAX_SB_SIZE *
                               sizeof(*thread_data->td->upsample_pred)));

      CHECK_MEM_ERROR(
          cm, thread_data->td->joint_mvd_pred_buf,
          avm_memalign(32, JOINT_MVD_PRED_BUF_PELS *
                               sizeof(*thread_data->td->joint_mvd_pred_buf)));

      CHECK_MEM_ERROR(
          cm, thread_data->td->tmp_pred_bufs,
          avm_memalign(32, MAX_MB_PLANE * MAX_SB_SQUARE *
                               sizeof(*thread_data->td->tmp_pred_bufs)));

      // Scratch for the CCTX search and the one-sided OPFL MV refinement.
      CHECK_MEM_ERROR(
          cm, thread_data->td->cctx_scratch,
          avm_memalign(32, (2 * MAX_SB_SQUARE + 4 * MAX_TX_SQUARE) *
                               sizeof(*thread_data->td->cctx_scratch)));
      CHECK_MEM_ERROR(
          cm, thread_data->td->cctx_recon,
          avm_memalign(
              32, 2 * MAX_TX_SQUARE * sizeof(*thread_data->td->cctx_recon)));
      CHECK_MEM_ERROR(
          cm, thread_data->td->omvs_scratch,
          avm_memalign(
              32, 6 * MAX_SB_SQUARE * sizeof(*thread_data->td->omvs_scratch)));

      CHECK_MEM_ERROR(
          cm, thread_data->td->resi_stat_eobs,
          avm_memalign(
              32, MAX_MIB_SQUARE * sizeof(*thread_data->td->resi_stat_eobs)));
      CHECK_MEM_ERROR(
          cm, thread_data->td->resi_stat_bobs,
          avm_memalign(
              32, MAX_MIB_SQUARE * sizeof(*thread_data->td->resi_stat_bobs)));
      CHECK_MEM_ERROR(
          cm, thread_data->td->resi_stat_txb_entropy_ctx,
          avm_memalign(
              32, MAX_MIB_SQUARE *
                      sizeof(*thread_data->td->resi_stat_txb_entropy_ctx)));
      CHECK_MEM_ERROR(
          cm, thread_data->td->mbmi_ext,
          avm_calloc(sb_mi_size, sizeof(*thread_data->td->mbmi_ext)));
      CHECK_MEM_ERROR(cm, thread_data->td->mb_rd_record,
                      avm_calloc(1, sizeof(*thread_data->td->mb_rd_record)));
      CHECK_MEM_ERROR(cm, thread_data->td->winner_mode_stats,
                      avm_calloc(MAX_WINNER_MODE_COUNT,
                                 sizeof(*thread_data->td->winner_mode_stats)));

      // The thread was started in av2_create_workers().
#if CONFIG_MULTITHREAD
      assert(worker->impl_ != NULL);
#endif
    } else {
      // Main thread acts as a worker and uses the thread data in cpi.
      thread_data->td = &cpi->td;
    }
    if (thread_data->td->mb_rd_record != NULL) {
      av2_crc32c_calculator_init(
          &thread_data->td->mb_rd_record->crc_calculator);
    }
    if (cpi->oxcf.row_mt == 1)
      CHECK_MEM_ERROR(
          cm, thread_data->td->tctx,
          (FRAME_CONTEXT *)avm_memalign(16, sizeof(*thread_data->td->tctx)));
    winterface->sync(worker);
    mt_info->num_enc_workers = i + 1;
  }
}

int av2_run_workers(AVxWorker *workers, int num_workers, AVxWorkerHook hook,
                    void *data1, void *data2, size_t data2_size) {
  if (num_workers <= 1) return hook(data1, data2);
  const AVxWorkerInterface *const winterface = avm_get_worker_interface();
  for (int i = 0; i < num_workers; ++i) {
    AVxWorker *const worker = &workers[i];
    worker->hook = hook;
    worker->data1 = data1;
    worker->data2 = data2 ? (uint8_t *)data2 + i * data2_size : NULL;
    worker->had_error = 0;
  }
  // av2_create_workers() started a thread for every worker; the first one
  // runs on the calling thread.
  for (int i = 1; i < num_workers; ++i) {
#if CONFIG_MULTITHREAD
    assert(workers[i].impl_ != NULL);
#endif
    winterface->launch(&workers[i]);
  }
  winterface->execute(&workers[0]);
  // Clear the error flags so the next tile encoding sync does not see them.
  int ok = 1;
  for (int i = 0; i < num_workers; ++i) {
    ok &= winterface->sync(&workers[i]);
    workers[i].had_error = 0;
  }
  return ok;
}

void av2_create_workers(AV2_COMP *cpi, int num_workers) {
  AV2_COMMON *const cm = &cpi->common;
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  const AVxWorkerInterface *const winterface = avm_get_worker_interface();

  CHECK_MEM_ERROR(cm, mt_info->workers,
                  avm_malloc(num_workers * sizeof(*mt_info->workers)));

  CHECK_MEM_ERROR(cm, mt_info->tile_thr_data,
                  avm_calloc(num_workers, sizeof(*mt_info->tile_thr_data)));

  // Leave tile_thr_data[i].td NULL here; ThreadData and scratch buffers are
  // allocated lazily by create_enc_workers() and fp_create_enc_workers() so
  // filter-only workers do not hold encode-stage memory.
  for (int i = 0; i < num_workers; ++i) {
    AVxWorker *const worker = &mt_info->workers[i];
    winterface->init(worker);
    worker->thread_name = "avm enc worker";
    mt_info->tile_thr_data[i].thread_id = i;
    ++mt_info->num_workers;
  }

  // Start all the threads here, so every later multi-threaded step can count
  // on them and a failure is reported once. The first worker also gets a
  // thread, as the frame level stages (loop filter, CDEF, CCSO, loop
  // restoration) launch all their workers; the tile encoding and
  // av2_run_workers() run it on the calling thread. Done after the loop above,
  // so the encoder teardown ends every started thread if one fails.
  for (int i = 0; i < num_workers; ++i) {
    if (!winterface->reset(&mt_info->workers[i]))
      avm_internal_error(&cm->error, AVM_CODEC_ERROR,
                         "Tile encoder thread creation failed");
  }
}

static AVM_INLINE void fp_create_enc_workers(AV2_COMP *cpi, int num_workers) {
  AV2_COMMON *const cm = &cpi->common;
  const AVxWorkerInterface *const winterface = avm_get_worker_interface();
  MultiThreadInfo *const mt_info = &cpi->mt_info;

  assert(mt_info->workers != NULL);
  assert(mt_info->tile_thr_data != NULL);
  assert(num_workers <= mt_info->num_workers);

  if (num_workers <= mt_info->num_fp_workers) return;

#if CONFIG_MULTITHREAD
  AV2EncRowMultiThreadInfo *enc_row_mt = &mt_info->enc_row_mt;
  if (enc_row_mt->mutex_ == NULL) {
    CHECK_MEM_ERROR(cm, enc_row_mt->mutex_,
                    avm_malloc(sizeof(*(enc_row_mt->mutex_))));
    if (enc_row_mt->mutex_) pthread_mutex_init(enc_row_mt->mutex_, NULL);
  }
#endif

  for (int i = mt_info->num_fp_workers; i < num_workers; ++i) {
    AVxWorker *const worker = &mt_info->workers[i];
    EncWorkerData *const thread_data = &mt_info->tile_thr_data[i];

    thread_data->cpi = cpi;
    thread_data->thread_id = i;

    if (i > 0) {
      alloc_worker_thread_data(cm, thread_data);
      // Set up firstpass PICK_MODE_CONTEXT.
      if (thread_data->td->firstpass_ctx == NULL) {
        thread_data->td->firstpass_ctx = av2_alloc_pmc(
            cm, SHARED_PART, 0, 0, BLOCK_16X16, NULL, PARTITION_NONE, 0,
            cm->seq_params.subsampling_x, cm->seq_params.subsampling_y,
            &thread_data->td->shared_coeff_buf);
      }

      // The thread was started in av2_create_workers().
#if CONFIG_MULTITHREAD
      assert(worker->impl_ != NULL);
#endif
    } else {
      // Main thread acts as a worker and uses the thread data in cpi.
      thread_data->td = &cpi->td;
    }
    winterface->sync(worker);
    mt_info->num_fp_workers = i + 1;
  }
}

static AVM_INLINE void launch_enc_workers(MultiThreadInfo *const mt_info,
                                          int num_workers) {
  const AVxWorkerInterface *const winterface = avm_get_worker_interface();
  // Encode a frame
  for (int i = num_workers - 1; i >= 0; i--) {
    AVxWorker *const worker = &mt_info->workers[i];
    EncWorkerData *const thread_data = (EncWorkerData *)worker->data1;

    // Set the starting tile for each thread.
    thread_data->start = i;

    if (i == 0)
      winterface->execute(worker);
    else
      winterface->launch(worker);
  }
}

static AVM_INLINE void sync_enc_workers(MultiThreadInfo *const mt_info,
                                        AV2_COMMON *const cm, int num_workers) {
  const AVxWorkerInterface *const winterface = avm_get_worker_interface();
  int had_error = mt_info->workers[0].had_error;
  struct avm_internal_error_info error_info;

  // Read the error_info of main thread.
  if (had_error) {
    AVxWorker *const worker = &mt_info->workers[0];
    error_info = ((EncWorkerData *)worker->data1)->error_info;
  }

  // Encoding ends.
  for (int i = num_workers - 1; i >= 0; i--) {
    AVxWorker *const worker = &mt_info->workers[i];
    if (!winterface->sync(worker)) {
      had_error = 1;
      error_info = ((EncWorkerData *)worker->data1)->error_info;
    }
  }

  if (had_error)
    avm_internal_error(&cm->error, error_info.error_code, "%s",
                       error_info.detail);
}

static AVM_INLINE void accumulate_counters_enc_workers(AV2_COMP *cpi,
                                                       int num_workers) {
  for (int i = num_workers - 1; i >= 0; i--) {
    AVxWorker *const worker = &cpi->mt_info.workers[i];
    EncWorkerData *const thread_data = (EncWorkerData *)worker->data1;
    cpi->intrabc_used |= thread_data->td->intrabc_used;
    cpi->deltaq_used |= thread_data->td->deltaq_used;
    cpi->palette_pixel_num += thread_data->td->mb.palette_pixels;

    // Accumulate counters.
    if (i > 0) {
      av2_accumulate_frame_counts(&cpi->counts, thread_data->td->counts);
      accumulate_rd_opt(&cpi->td, thread_data->td);
      cpi->td.mb.txfm_search_info.txb_split_count +=
          thread_data->td->mb.txfm_search_info.txb_split_count;
#if CONFIG_SPEED_STATS
      cpi->td.mb.txfm_search_info.tx_search_count +=
          thread_data->td->mb.txfm_search_info.tx_search_count;
#endif  // CONFIG_SPEED_STATS
      if (cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ) {
        av2_accumulate_cyclic_refresh_counters(&cpi->td.mb,
                                               &thread_data->td->mb);
      }
    }
  }
}

typedef struct {
  size_t start;
  size_t end;
} CopySkipRange;

#define FIELD_END(type, field) \
  (offsetof(type, field) + sizeof(((const type *)0)->field))
#define SKIP_FIELD(type, field) \
  { offsetof(type, field), FIELD_END(type, field) }

// Copies [0, total_size) from src to dst excluding sorted non-overlapping
// half-open intervals in skips[].
static AVM_INLINE void copy_struct_excluding(void *dst, const void *src,
                                             size_t total_size,
                                             const CopySkipRange *skips,
                                             size_t num_skips) {
  size_t pos = 0;
  for (size_t i = 0; i < num_skips; ++i) {
    assert(skips[i].start >= pos && skips[i].end >= skips[i].start &&
           skips[i].end <= total_size);
    if (skips[i].start > pos) {
      memcpy((uint8_t *)dst + pos, (const uint8_t *)src + pos,
             skips[i].start - pos);
    }
    pos = skips[i].end;
  }
  if (pos < total_size) {
    memcpy((uint8_t *)dst + pos, (const uint8_t *)src + pos, total_size - pos);
  }
}

// Copies the full MACROBLOCK state from src to dst while preserving dst's
// persistent inter_modes_info pointer. Used by firstpass and TPL stages that
// share tile_thr_data with the main encoder and do not run per-SB encode
// resets (e.g. blk_skip, ref_mv_bank, is_mi_coded).
static AVM_INLINE void copy_macroblock_preserve_persistent(
    MACROBLOCK *dst, const MACROBLOCK *src) {
  struct inter_modes_info *const inter_modes_info = dst->inter_modes_info;
  *dst = *src;
  dst->inter_modes_info = inter_modes_info;
}

// Copies frame-level MACROBLOCK state from src to dst while skipping large
// per-SB scratch fields (~715 KB) and preserving dst->inter_modes_info. Each
// skipped entry spans exactly one field so newly inserted sibling fields are
// copied by default.
static AVM_INLINE void copy_macroblock_frame_state(MACROBLOCK *dst,
                                                   const MACROBLOCK *src) {
  static_assert(FIELD_END(MACROBLOCK, e_mbd.wienerns_info) <=
                        offsetof(MACROBLOCK, e_mbd.seg_mask) &&
                    FIELD_END(MACROBLOCK, e_mbd.seg_mask) <=
                        offsetof(MACROBLOCK, e_mbd.cfl.recon_buf_q3) &&
                    FIELD_END(MACROBLOCK, e_mbd.cfl.recon_buf_q3) <=
                        offsetof(MACROBLOCK, e_mbd.cfl.ac_buf_q3) &&
                    FIELD_END(MACROBLOCK, e_mbd.cfl.ac_buf_q3) <=
                        offsetof(MACROBLOCK, e_mbd.cfl.mhccp_ref_buf_q3) &&
                    FIELD_END(MACROBLOCK, e_mbd.cfl.mhccp_ref_buf_q3) <=
                        offsetof(MACROBLOCK, e_mbd.refinemv_subinfo) &&
                    FIELD_END(MACROBLOCK, e_mbd.refinemv_subinfo) <=
                        offsetof(MACROBLOCK, e_mbd.mv_refined) &&
                    FIELD_END(MACROBLOCK, e_mbd.mv_refined) <=
                        offsetof(MACROBLOCK, sb_enc.tpl_inter_cost) &&
                    FIELD_END(MACROBLOCK, sb_enc.tpl_inter_cost) <=
                        offsetof(MACROBLOCK, sb_enc.tpl_intra_cost) &&
                    FIELD_END(MACROBLOCK, sb_enc.tpl_intra_cost) <=
                        offsetof(MACROBLOCK, sb_enc.tpl_mv) &&
                    FIELD_END(MACROBLOCK, sb_enc.tpl_mv) <=
                        offsetof(MACROBLOCK, picked_ref_frames_mask) &&
                    FIELD_END(MACROBLOCK, picked_ref_frames_mask) <=
                        offsetof(MACROBLOCK, txfm_search_info.tx_type_map_) &&
                    FIELD_END(MACROBLOCK, txfm_search_info.tx_type_map_) <=
                        offsetof(MACROBLOCK, txfm_search_info.cctx_type_map_) &&
                    FIELD_END(MACROBLOCK, txfm_search_info.cctx_type_map_) <=
                        offsetof(MACROBLOCK, two_pass.unit_dry_rd),
                "MACROBLOCK skip table must be sorted and non-overlapping");
  static const CopySkipRange kMacroblockSkipRanges[] = {
    SKIP_FIELD(MACROBLOCK, e_mbd.wienerns_info),
    SKIP_FIELD(MACROBLOCK, e_mbd.seg_mask),
    SKIP_FIELD(MACROBLOCK, e_mbd.cfl.recon_buf_q3),
    SKIP_FIELD(MACROBLOCK, e_mbd.cfl.ac_buf_q3),
    SKIP_FIELD(MACROBLOCK, e_mbd.cfl.mhccp_ref_buf_q3),
    SKIP_FIELD(MACROBLOCK, e_mbd.refinemv_subinfo),
    SKIP_FIELD(MACROBLOCK, e_mbd.mv_refined),
    SKIP_FIELD(MACROBLOCK, sb_enc.tpl_inter_cost),
    SKIP_FIELD(MACROBLOCK, sb_enc.tpl_intra_cost),
    SKIP_FIELD(MACROBLOCK, sb_enc.tpl_mv),
    SKIP_FIELD(MACROBLOCK, picked_ref_frames_mask),
    SKIP_FIELD(MACROBLOCK, txfm_search_info.tx_type_map_),
    SKIP_FIELD(MACROBLOCK, txfm_search_info.cctx_type_map_),
    SKIP_FIELD(MACROBLOCK, two_pass.unit_dry_rd),
  };
  struct inter_modes_info *const inter_modes_info = dst->inter_modes_info;
  copy_struct_excluding(
      dst, src, sizeof(*dst), kMacroblockSkipRanges,
      sizeof(kMacroblockSkipRanges) / sizeof(kMacroblockSkipRanges[0]));
  dst->inter_modes_info = inter_modes_info;
}
#undef SKIP_FIELD
#undef FIELD_END

static AVM_INLINE void prepare_enc_workers(AV2_COMP *cpi, AVxWorkerHook hook,
                                           int num_workers) {
  AV2_COMMON *const cm = &cpi->common;
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  for (int i = num_workers - 1; i >= 0; i--) {
    AVxWorker *const worker = &mt_info->workers[i];
    EncWorkerData *const thread_data = &mt_info->tile_thr_data[i];

    worker->hook = hook;
    worker->data1 = thread_data;
    worker->data2 = (void *)(intptr_t)num_workers;

    thread_data->cpi = cpi;
    if (i == 0) {
      thread_data->td = &cpi->td;
    }

    thread_data->td->intrabc_used = 0;
    thread_data->td->deltaq_used = 0;

    // Before encoding a frame, copy the thread data from cpi.
    if (thread_data->td != &cpi->td) {
      copy_macroblock_frame_state(&thread_data->td->mb, &cpi->td.mb);
      thread_data->td->rd_counts = cpi->td.rd_counts;

      for (int x = 0; x < 2; x++) {
        thread_data->td->mb.intrabc_hash_info.hash_value_buffer[x] =
            thread_data->td->hash_value_buffer[x];
      }
      thread_data->td->mb.mbmi_ext = thread_data->td->mbmi_ext;

      // When MV cost updates are enabled during tile/row encoding, workers
      // mutate their own shell cost tables in av2_set_cost_upd_freq(). When
      // COST_UPD_OFF (e.g., default realtime mode), workers safely share
      // cpi->td's tables read-only with zero copying.
      if (cpi->oxcf.cost_upd_freq.mv != COST_UPD_OFF) {
        if (thread_data->td->nmv_joint_shell_cost == NULL) {
          CHECK_MEM_ERROR(
              cm, thread_data->td->nmv_joint_shell_cost,
              avm_calloc(NUM_MV_PRECISIONS,
                         sizeof(*thread_data->td->nmv_joint_shell_cost)));
        }
        thread_data->td->mb.mv_costs.nmv_joint_shell_cost =
            thread_data->td->nmv_joint_shell_cost;
        if (cpi->oxcf.cost_upd_freq.mv == COST_UPD_TILE) {
          const int mb_precision_set =
              av2_get_mv_precision_set(cm->features.fr_mv_precision);
          const PRECISION_SET *const precision_def =
              &av2_mv_precision_sets[mb_precision_set];
          for (int p = 0; p < precision_def->num_precisions; ++p) {
            const MvSubpelPrecision prec = precision_def->precision[p];
            memcpy(thread_data->td->nmv_joint_shell_cost[prec],
                   cpi->td.nmv_joint_shell_cost[prec],
                   sizeof(*thread_data->td->nmv_joint_shell_cost));
          }
        }
        av2_zero(thread_data->td->mb.mv_costs.dv_joint_shell_cost);
        if (cm->features.allow_intrabc) {
          av2_alloc_dv_joint_shell_cost(cm, thread_data->td);
          for (int p = 0; p < av2_intraBc_precision_sets.num_precisions; ++p) {
            const MvSubpelPrecision prec =
                av2_intraBc_precision_sets.precision[p];
            thread_data->td->mb.mv_costs.dv_joint_shell_cost[prec] =
                &thread_data->td->dv_joint_shell_cost[prec][0];
            if (cpi->oxcf.cost_upd_freq.mv == COST_UPD_TILE) {
              memcpy(thread_data->td->dv_joint_shell_cost[prec],
                     cpi->td.dv_joint_shell_cost[prec],
                     sizeof(*thread_data->td->dv_joint_shell_cost));
            }
          }
        } else {
          thread_data->td->mb.dv_costs.dv_joint_shell_cost = NULL;
        }
      }
    }
    thread_data->td->mb.palette_pixels = 0;
    if (cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ) {
      av2_init_cyclic_refresh_counters(&thread_data->td->mb);
    }

    if (!cpi->sf.rt_sf.use_nonrd_pickmode || cm->seq_params.enable_sdp) {
      alloc_inter_modes_info_data(&cpi->common, &thread_data->td->mb);
    }
    if (thread_data->td->counts != &cpi->counts) {
      memcpy(thread_data->td->counts, &cpi->counts, sizeof(cpi->counts));
    }

    if (thread_data->td->sb_size != cpi->common.sb_size) {
      av2_free_sms_tree(thread_data->td);
      av2_setup_sms_tree(cpi, thread_data->td);
      thread_data->td->sb_size = cpi->common.sb_size;
    }
    if (thread_data->td != &cpi->td && thread_data->td->pc_root != NULL &&
        thread_data->td->pc_root->block_size != cm->sb_size) {
      free_td_pc_root(thread_data->td, cm);
    }

    if (i > 0) {
      av2_bind_plane_scratch_bufs(thread_data->td);
      thread_data->td->mb.winner_mode_stats =
          thread_data->td->winner_mode_stats;
      thread_data->td->mb.txfm_search_info.mb_rd_record =
          thread_data->td->mb_rd_record;
      if (cpi->sf.tx_sf.use_tx_result_cache) {
        if (thread_data->td->tx_result_cache == NULL) {
          CHECK_MEM_ERROR(
              cm, thread_data->td->tx_result_cache,
              avm_calloc(1, sizeof(*thread_data->td->tx_result_cache)));
        }
        thread_data->td->mb.txfm_search_info.tx_result_cache =
            thread_data->td->tx_result_cache;
      } else {
        thread_data->td->mb.txfm_search_info.tx_result_cache = NULL;
      }
      thread_data->td->mb.palette_buffer = thread_data->td->palette_buffer;
      thread_data->td->mb.comp_rd_buffer = thread_data->td->comp_rd_buffer;
      thread_data->td->mb.tmp_conv_dst = thread_data->td->tmp_conv_dst;
      thread_data->td->mb.upsample_pred = thread_data->td->upsample_pred;
      thread_data->td->mb.coef_info = thread_data->td->coef_info;
      thread_data->td->mb.dqcoeff_buf = thread_data->td->dqcoeff_buf;
      // Temporary buffers used during the SMVR and OPFL processing.
      thread_data->td->mb.opfl_vxy_bufs = thread_data->td->opfl_vxy_bufs;
      thread_data->td->mb.opfl_gxy_bufs = thread_data->td->opfl_gxy_bufs;
      thread_data->td->mb.opfl_dst_bufs = thread_data->td->opfl_dst_bufs;
      thread_data->td->mb.tmp_pred_bufs = thread_data->td->tmp_pred_bufs;
      thread_data->td->mb.cctx_scratch = thread_data->td->cctx_scratch;
      thread_data->td->mb.cctx_recon = thread_data->td->cctx_recon;
      thread_data->td->mb.omvs_scratch = thread_data->td->omvs_scratch;
      thread_data->td->mb.resi_stat_eobs = thread_data->td->resi_stat_eobs;
      thread_data->td->mb.resi_stat_bobs = thread_data->td->resi_stat_bobs;
      thread_data->td->mb.resi_stat_txb_entropy_ctx =
          thread_data->td->resi_stat_txb_entropy_ctx;
      thread_data->td->mb.e_mbd.tmp_conv_dst = thread_data->td->mb.tmp_conv_dst;
      thread_data->td->mb.e_mbd.tmp_upsample_pred =
          thread_data->td->mb.upsample_pred;
      thread_data->td->mb.joint_mvd_pred.buf =
          thread_data->td->joint_mvd_pred_buf;
      thread_data->td->mb.joint_mvd_pred.num_filled = 0;
      // Temporary buffers used during the SMVR and OPFL processing.
      thread_data->td->mb.e_mbd.opfl_vxy_bufs =
          thread_data->td->mb.opfl_vxy_bufs;
      thread_data->td->mb.e_mbd.opfl_gxy_bufs =
          thread_data->td->mb.opfl_gxy_bufs;
      thread_data->td->mb.e_mbd.opfl_dst_bufs =
          thread_data->td->mb.opfl_dst_bufs;
    }
    // Each thread installs its own TIP unit cache (see encode_sb_row()), so a
    // worker's copy of cpi->td.mb must not carry the master thread's.
    thread_data->td->mb.tip_unit_hooks = NULL;
    av2_zero(thread_data->td->mb.e_mbd.ref_mv_bank);
    av2_zero(thread_data->td->mb.e_mbd.warp_param_bank);
  }
}

static AVM_INLINE void fp_prepare_enc_workers(AV2_COMP *cpi, AVxWorkerHook hook,
                                              int num_workers) {
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  for (int i = num_workers - 1; i >= 0; i--) {
    AVxWorker *const worker = &mt_info->workers[i];
    EncWorkerData *const thread_data = &mt_info->tile_thr_data[i];

    worker->hook = hook;
    worker->data1 = thread_data;
    worker->data2 = NULL;

    thread_data->cpi = cpi;
    if (i == 0) {
      thread_data->td = &cpi->td;
    }

    // Before encoding a frame, copy the thread data from cpi.
    if (thread_data->td != &cpi->td) {
      copy_macroblock_preserve_persistent(&thread_data->td->mb, &cpi->td.mb);
    }

    if (i > 0) {
      av2_bind_plane_scratch_bufs(thread_data->td);
      thread_data->td->mb.winner_mode_stats = NULL;
      thread_data->td->mb.txfm_search_info.mb_rd_record = NULL;
      thread_data->td->mb.txfm_search_info.tx_result_cache = NULL;
      thread_data->td->mb.upsample_pred = thread_data->td->upsample_pred;
      thread_data->td->mb.cctx_scratch = thread_data->td->cctx_scratch;
      thread_data->td->mb.cctx_recon = thread_data->td->cctx_recon;
      thread_data->td->mb.omvs_scratch = thread_data->td->omvs_scratch;
      thread_data->td->mb.resi_stat_eobs = thread_data->td->resi_stat_eobs;
      thread_data->td->mb.resi_stat_bobs = thread_data->td->resi_stat_bobs;
      thread_data->td->mb.resi_stat_txb_entropy_ctx =
          thread_data->td->resi_stat_txb_entropy_ctx;
      thread_data->td->mb.e_mbd.tmp_upsample_pred =
          thread_data->td->mb.upsample_pred;
      thread_data->td->mb.joint_mvd_pred.buf =
          thread_data->td->joint_mvd_pred_buf;
      thread_data->td->mb.joint_mvd_pred.num_filled = 0;
    }
  }
}

// Computes the number of workers for row multi-threading of encoding stage
static AVM_INLINE int compute_num_enc_row_mt_workers(AV2_COMMON *const cm,
                                                     int max_threads) {
  TileInfo tile_info;
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  int total_num_threads_row_mt = 0;
  for (int row = 0; row < tile_rows; row++) {
    for (int col = 0; col < tile_cols; col++) {
      av2_tile_init(&tile_info, cm, row, col);
      const int num_sb_rows_in_tile = av2_get_sb_rows_in_tile(cm, tile_info);
      const int num_sb_cols_in_tile = av2_get_sb_cols_in_tile(cm, tile_info);
      total_num_threads_row_mt +=
          AVMMIN((num_sb_cols_in_tile + 1) >> 1, num_sb_rows_in_tile);
    }
  }
  return AVMMIN(max_threads, total_num_threads_row_mt);
}

// Computes the number of workers for tile multi-threading of encoding stage
static AVM_INLINE int compute_num_enc_tile_mt_workers(AV2_COMMON *const cm,
                                                      int max_threads) {
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  return AVMMIN(max_threads, tile_cols * tile_rows);
}

// Computes the number of workers for encoding stage (row/tile multi-threading)
int av2_compute_num_enc_workers(AV2_COMP *cpi, int max_workers) {
  if (max_workers <= 1) return 1;
  if (cpi->oxcf.row_mt)
    return compute_num_enc_row_mt_workers(&cpi->common, max_workers);
  else
    return compute_num_enc_tile_mt_workers(&cpi->common, max_workers);
}

void av2_encode_tiles_mt(AV2_COMP *cpi) {
  AV2_COMMON *const cm = &cpi->common;
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  int num_workers = av2_compute_num_enc_workers(cpi, mt_info->num_workers);

  assert(IMPLIES(cpi->tile_data == NULL,
                 cpi->allocated_tiles < tile_cols * tile_rows));
  if (cpi->allocated_tiles < tile_cols * tile_rows) av2_alloc_tile_data(cpi);

  av2_init_tile_data(cpi);
  // Lazily allocate encode worker data only for the workers used here.
  if (num_workers > mt_info->num_enc_workers) {
    create_enc_workers(cpi, num_workers);
  }
  prepare_enc_workers(cpi, enc_worker_hook, num_workers);
  launch_enc_workers(&cpi->mt_info, num_workers);
  sync_enc_workers(&cpi->mt_info, cm, num_workers);
  accumulate_counters_enc_workers(cpi, num_workers);
}

// Accumulate frame counts. FRAME_COUNTS consist solely of 'unsigned int'
// members, so we treat it as an array, and sum over the whole length.
void av2_accumulate_frame_counts(FRAME_COUNTS *acc_counts,
                                 const FRAME_COUNTS *counts) {
  unsigned int *const acc = (unsigned int *)acc_counts;
  const unsigned int *const cnt = (const unsigned int *)counts;

  const unsigned int n_counts = sizeof(FRAME_COUNTS) / sizeof(unsigned int);

  for (unsigned int i = 0; i < n_counts; i++) acc[i] += cnt[i];
}

// Computes the maximum number of sb_rows for row multi-threading of encoding
// stage
static AVM_INLINE void compute_max_sb_rows_cols(AV2_COMP *cpi, int *max_sb_rows,
                                                int *max_sb_cols) {
  AV2_COMMON *const cm = &cpi->common;
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  for (int row = 0; row < tile_rows; row++) {
    for (int col = 0; col < tile_cols; col++) {
      const int tile_index = row * cm->tiles.cols + col;
      TileInfo tile_info = cpi->tile_data[tile_index].tile_info;
      const int num_sb_rows_in_tile = av2_get_sb_rows_in_tile(cm, tile_info);
      const int num_sb_cols_in_tile = av2_get_sb_cols_in_tile(cm, tile_info);
      *max_sb_rows = AVMMAX(*max_sb_rows, num_sb_rows_in_tile);
      *max_sb_cols = AVMMAX(*max_sb_cols, num_sb_cols_in_tile);
    }
  }
}

// Computes the number of workers for firstpass stage (row/tile multi-threading)
int av2_fp_compute_num_enc_workers(AV2_COMP *cpi) {
  AV2_COMMON *cm = &cpi->common;
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  int total_num_threads_row_mt = 0;
  TileInfo tile_info;

  if (cpi->oxcf.max_threads <= 1) return 1;

  for (int row = 0; row < tile_rows; row++) {
    for (int col = 0; col < tile_cols; col++) {
      av2_tile_init(&tile_info, cm, row, col);
      const int num_mb_rows_in_tile = av2_get_mb_rows_in_tile(tile_info);
      const int num_mb_cols_in_tile = av2_get_mb_cols_in_tile(tile_info);
      total_num_threads_row_mt +=
          AVMMIN((num_mb_cols_in_tile + 1) >> 1, num_mb_rows_in_tile);
    }
  }
  return AVMMIN(cpi->oxcf.max_threads, total_num_threads_row_mt);
}

// Computes the maximum number of mb_rows for row multi-threading of firstpass
// stage
static AVM_INLINE int fp_compute_max_mb_rows(
    const AV2_COMMON *const cm, const TileDataEnc *const tile_data) {
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  int max_mb_rows = 0;
  for (int row = 0; row < tile_rows; row++) {
    for (int col = 0; col < tile_cols; col++) {
      const int tile_index = row * cm->tiles.cols + col;
      TileInfo tile_info = tile_data[tile_index].tile_info;
      const int num_mb_rows_in_tile = av2_get_mb_rows_in_tile(tile_info);
      max_mb_rows = AVMMAX(max_mb_rows, num_mb_rows_in_tile);
    }
  }
  return max_mb_rows;
}

void av2_encode_tiles_row_mt(AV2_COMP *cpi) {
  AV2_COMMON *const cm = &cpi->common;
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  AV2EncRowMultiThreadInfo *const enc_row_mt = &mt_info->enc_row_mt;
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  int *thread_id_to_tile_id = enc_row_mt->thread_id_to_tile_id;
  int max_sb_rows = 0, max_sb_cols = 0;

  // TODO(ravi.chaudhary@ittiam.com): Currently the percentage of
  // post-processing stages in encoder is quiet low, so limiting the number of
  // threads to the theoretical limit in row-mt does not have much impact on
  // post-processing multi-threading stage. Need to revisit this when
  // post-processing time starts shooting up.
  int num_workers = av2_compute_num_enc_workers(cpi, mt_info->num_workers);

  assert(IMPLIES(cpi->tile_data == NULL,
                 cpi->allocated_tiles < tile_cols * tile_rows));
  if (cpi->allocated_tiles < tile_cols * tile_rows) {
    av2_row_mt_mem_dealloc(cpi);
    av2_alloc_tile_data(cpi);
  }

  av2_init_tile_data(cpi);

  compute_max_sb_rows_cols(cpi, &max_sb_rows, &max_sb_cols);

  if (enc_row_mt->allocated_tile_cols != tile_cols ||
      enc_row_mt->allocated_tile_rows != tile_rows ||
      enc_row_mt->allocated_rows != max_sb_rows ||
      enc_row_mt->allocated_cols != (max_sb_cols - 1)) {
    av2_row_mt_mem_dealloc(cpi);
    row_mt_mem_alloc(cpi, max_sb_rows, max_sb_cols,
                     cpi->oxcf.algo_cfg.cdf_update_mode);
  }

  memset(thread_id_to_tile_id, -1,
         sizeof(*thread_id_to_tile_id) * MAX_NUM_THREADS);

  for (int tile_row = 0; tile_row < tile_rows; tile_row++) {
    for (int tile_col = 0; tile_col < tile_cols; tile_col++) {
      int tile_index = tile_row * tile_cols + tile_col;
      TileDataEnc *const this_tile = &cpi->tile_data[tile_index];
      AV2EncRowMultiThreadSync *const row_mt_sync = &this_tile->row_mt_sync;

      // Initialize num_finished_cols to -1 for all rows.
      memset(row_mt_sync->num_finished_cols, -1,
             sizeof(*row_mt_sync->num_finished_cols) * max_sb_rows);
      row_mt_sync->next_mi_row = this_tile->tile_info.mi_row_start;
      row_mt_sync->num_threads_working = 0;

      av2_inter_mode_data_init(this_tile);
      av2_zero_above_context(cm, &cpi->td.mb.e_mbd,
                             this_tile->tile_info.mi_col_start,
                             this_tile->tile_info.mi_col_end, tile_row);
    }
  }

  // Lazily allocate encode worker data only for the workers used here.
  if (num_workers > mt_info->num_enc_workers) {
    create_enc_workers(cpi, num_workers);
  }
  assign_tile_to_thread(thread_id_to_tile_id, tile_cols * tile_rows,
                        num_workers);
  prepare_enc_workers(cpi, enc_row_mt_worker_hook, num_workers);
  launch_enc_workers(&cpi->mt_info, num_workers);
  sync_enc_workers(&cpi->mt_info, cm, num_workers);
  accumulate_counters_enc_workers(cpi, num_workers);
}

void av2_fp_encode_tiles_row_mt(AV2_COMP *cpi) {
  AV2_COMMON *const cm = &cpi->common;
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  AV2EncRowMultiThreadInfo *const enc_row_mt = &mt_info->enc_row_mt;
  const int tile_cols = cm->tiles.cols;
  const int tile_rows = cm->tiles.rows;
  int *thread_id_to_tile_id = enc_row_mt->thread_id_to_tile_id;
  int num_workers = 0;
  int max_mb_rows = 0;

  assert(IMPLIES(cpi->tile_data == NULL,
                 cpi->allocated_tiles < tile_cols * tile_rows));
  if (cpi->allocated_tiles < tile_cols * tile_rows) {
    av2_row_mt_mem_dealloc(cpi);
    av2_alloc_tile_data(cpi);
  }

  av2_init_tile_data(cpi);

  max_mb_rows = fp_compute_max_mb_rows(cm, cpi->tile_data);

  // TODO(ravi.chaudhary@ittiam.com): Currently the percentage of
  // post-processing stages in encoder is quiet low, so limiting the number of
  // threads to the theoretical limit in row-mt does not have much impact on
  // post-processing multi-threading stage. Need to revisit this when
  // post-processing time starts shooting up.
  num_workers = av2_fp_compute_num_enc_workers(cpi);

  if (enc_row_mt->allocated_tile_cols != tile_cols ||
      enc_row_mt->allocated_tile_rows != tile_rows ||
      enc_row_mt->allocated_rows != max_mb_rows) {
    av2_row_mt_mem_dealloc(cpi);
    row_mt_mem_alloc(cpi, max_mb_rows, -1, 0);
  }

  memset(thread_id_to_tile_id, -1,
         sizeof(*thread_id_to_tile_id) * MAX_NUM_THREADS);

  for (int tile_row = 0; tile_row < tile_rows; tile_row++) {
    for (int tile_col = 0; tile_col < tile_cols; tile_col++) {
      int tile_index = tile_row * tile_cols + tile_col;
      TileDataEnc *const this_tile = &cpi->tile_data[tile_index];
      AV2EncRowMultiThreadSync *const row_mt_sync = &this_tile->row_mt_sync;

      // Initialize num_finished_cols to -1 for all rows.
      memset(row_mt_sync->num_finished_cols, -1,
             sizeof(*row_mt_sync->num_finished_cols) * max_mb_rows);
      row_mt_sync->next_mi_row = this_tile->tile_info.mi_row_start;
      row_mt_sync->num_threads_working = 0;
    }
  }

  num_workers = AVMMIN(num_workers, mt_info->num_workers);
  // Lazily allocate firstpass worker data only for the workers used here.
  if (num_workers > mt_info->num_fp_workers) {
    fp_create_enc_workers(cpi, num_workers);
  }
  assign_tile_to_thread(thread_id_to_tile_id, tile_cols * tile_rows,
                        num_workers);
  fp_prepare_enc_workers(cpi, fp_enc_row_mt_worker_hook, num_workers);
  launch_enc_workers(&cpi->mt_info, num_workers);
  sync_enc_workers(&cpi->mt_info, cm, num_workers);
}

void av2_tpl_row_mt_sync_read_dummy(AV2TplRowMultiThreadSync *tpl_mt_sync,
                                    int r, int c) {
  (void)tpl_mt_sync;
  (void)r;
  (void)c;
  return;
}

void av2_tpl_row_mt_sync_write_dummy(AV2TplRowMultiThreadSync *tpl_mt_sync,
                                     int r, int c, int cols) {
  (void)tpl_mt_sync;
  (void)r;
  (void)c;
  (void)cols;
  return;
}

void av2_tpl_row_mt_sync_read(AV2TplRowMultiThreadSync *tpl_row_mt_sync, int r,
                              int c) {
#if CONFIG_MULTITHREAD
  int nsync = tpl_row_mt_sync->sync_range;

  if (r) {
    pthread_mutex_t *const mutex = &tpl_row_mt_sync->mutex_[r - 1];
    pthread_mutex_lock(mutex);

    while (c > tpl_row_mt_sync->num_finished_cols[r - 1] - nsync)
      pthread_cond_wait(&tpl_row_mt_sync->cond_[r - 1], mutex);
    pthread_mutex_unlock(mutex);
  }
#else
  (void)tpl_row_mt_sync;
  (void)r;
  (void)c;
#endif  // CONFIG_MULTITHREAD
}

void av2_tpl_row_mt_sync_write(AV2TplRowMultiThreadSync *tpl_row_mt_sync, int r,
                               int c, int cols) {
#if CONFIG_MULTITHREAD
  int nsync = tpl_row_mt_sync->sync_range;
  int cur;
  // Only signal when there are enough encoded blocks for next row to run.
  int sig = 1;

  if (c < cols - 1) {
    cur = c;
    if (c % nsync) sig = 0;
  } else {
    cur = cols + nsync;
  }

  if (sig) {
    pthread_mutex_lock(&tpl_row_mt_sync->mutex_[r]);

    tpl_row_mt_sync->num_finished_cols[r] = cur;

    pthread_cond_signal(&tpl_row_mt_sync->cond_[r]);
    pthread_mutex_unlock(&tpl_row_mt_sync->mutex_[r]);
  }
#else
  (void)tpl_row_mt_sync;
  (void)r;
  (void)c;
  (void)cols;
#endif  // CONFIG_MULTITHREAD
}

// Each worker calls tpl_worker_hook() and computes the tpl data.
static int tpl_worker_hook(void *arg1, void *unused) {
  (void)unused;
  EncWorkerData *thread_data = (EncWorkerData *)arg1;
  AV2_COMP *cpi = thread_data->cpi;
  AV2_COMMON *cm = &cpi->common;
  MACROBLOCK *x = &thread_data->td->mb;
  MACROBLOCKD *xd = &x->e_mbd;
  CommonModeInfoParams *mi_params = &cm->mi_params;
  BLOCK_SIZE bsize = convert_length_to_bsize(cpi->tpl_data.tpl_bsize_1d);
  TX_SIZE tx_size = max_txsize_lookup[bsize];
  int mi_height = mi_size_high[bsize];
  int num_active_workers = cpi->tpl_data.tpl_mt_sync.num_threads_working;
  for (int mi_row = thread_data->start * mi_height; mi_row < mi_params->mi_rows;
       mi_row += num_active_workers * mi_height) {
    // Motion estimation row boundary
    av2_set_mv_row_limits(mi_params, &x->mv_limits, mi_row, mi_height,
                          cpi->oxcf.border_in_pixels);
    xd->mb_to_top_edge = -GET_MV_SUBPEL(mi_row * MI_SIZE);
    xd->mb_to_bottom_edge =
        GET_MV_SUBPEL((mi_params->mi_rows - mi_height - mi_row) * MI_SIZE);
    av2_mc_flow_dispenser_row(cpi, x, mi_row, bsize, tx_size);
  }
  return 1;
}

// Deallocate tpl synchronization related mutex and data.
void av2_tpl_dealloc(AV2TplRowMultiThreadSync *tpl_sync) {
  assert(tpl_sync != NULL);

#if CONFIG_MULTITHREAD
  if (tpl_sync->mutex_ != NULL) {
    for (int i = 0; i < tpl_sync->rows; ++i)
      pthread_mutex_destroy(&tpl_sync->mutex_[i]);
    avm_free(tpl_sync->mutex_);
  }
  if (tpl_sync->cond_ != NULL) {
    for (int i = 0; i < tpl_sync->rows; ++i)
      pthread_cond_destroy(&tpl_sync->cond_[i]);
    avm_free(tpl_sync->cond_);
  }
#endif  // CONFIG_MULTITHREAD

  avm_free(tpl_sync->num_finished_cols);
  // clear the structure as the source of this call may be a resize in which
  // case this call will be followed by an _alloc() which may fail.
  av2_zero(*tpl_sync);
}

// Allocate memory for tpl row synchronization.
void av2_tpl_alloc(AV2TplRowMultiThreadSync *tpl_sync, AV2_COMMON *cm,
                   int mb_rows) {
  tpl_sync->rows = mb_rows;
#if CONFIG_MULTITHREAD
  {
    CHECK_MEM_ERROR(cm, tpl_sync->mutex_,
                    avm_malloc(sizeof(*tpl_sync->mutex_) * mb_rows));
    if (tpl_sync->mutex_) {
      for (int i = 0; i < mb_rows; ++i)
        pthread_mutex_init(&tpl_sync->mutex_[i], NULL);
    }

    CHECK_MEM_ERROR(cm, tpl_sync->cond_,
                    avm_malloc(sizeof(*tpl_sync->cond_) * mb_rows));
    if (tpl_sync->cond_) {
      for (int i = 0; i < mb_rows; ++i)
        pthread_cond_init(&tpl_sync->cond_[i], NULL);
    }
  }
#endif  // CONFIG_MULTITHREAD
  CHECK_MEM_ERROR(cm, tpl_sync->num_finished_cols,
                  avm_malloc(sizeof(*tpl_sync->num_finished_cols) * mb_rows));

  // Set up nsync.
  tpl_sync->sync_range = 1;
}

// Each worker is prepared by assigning the hook function and individual thread
// data.
static AVM_INLINE void prepare_tpl_workers(AV2_COMP *cpi, AVxWorkerHook hook,
                                           int num_workers) {
  MultiThreadInfo *mt_info = &cpi->mt_info;
  for (int i = num_workers - 1; i >= 0; i--) {
    AVxWorker *worker = &mt_info->workers[i];
    EncWorkerData *thread_data = &mt_info->tile_thr_data[i];

    worker->hook = hook;
    worker->data1 = thread_data;
    worker->data2 = NULL;

    thread_data->cpi = cpi;
    if (i == 0) {
      thread_data->td = &cpi->td;
    }

    // Before encoding a frame, copy the thread data from cpi.
    if (thread_data->td != &cpi->td) {
      copy_macroblock_preserve_persistent(&thread_data->td->mb, &cpi->td.mb);
      thread_data->td->mb.mbmi_ext = thread_data->td->mbmi_ext;
    }

    if (i > 0) {
      av2_bind_plane_scratch_bufs(thread_data->td);
      thread_data->td->mb.winner_mode_stats = NULL;
      thread_data->td->mb.txfm_search_info.mb_rd_record = NULL;
      thread_data->td->mb.txfm_search_info.tx_result_cache = NULL;
      thread_data->td->mb.upsample_pred = thread_data->td->upsample_pred;
      thread_data->td->mb.cctx_scratch = thread_data->td->cctx_scratch;
      thread_data->td->mb.cctx_recon = thread_data->td->cctx_recon;
      thread_data->td->mb.omvs_scratch = thread_data->td->omvs_scratch;
      thread_data->td->mb.resi_stat_eobs = thread_data->td->resi_stat_eobs;
      thread_data->td->mb.resi_stat_bobs = thread_data->td->resi_stat_bobs;
      thread_data->td->mb.resi_stat_txb_entropy_ctx =
          thread_data->td->resi_stat_txb_entropy_ctx;
      thread_data->td->mb.e_mbd.tmp_upsample_pred =
          thread_data->td->mb.upsample_pred;
      thread_data->td->mb.joint_mvd_pred.buf =
          thread_data->td->joint_mvd_pred_buf;
      thread_data->td->mb.joint_mvd_pred.num_filled = 0;
    }
  }
}

// Computes num_workers for tpl multi-threading.
static AVM_INLINE int compute_num_tpl_workers(AV2_COMP *cpi) {
  return av2_compute_num_enc_workers(cpi, cpi->mt_info.num_workers);
}

// Implements multi-threading for tpl.
void av2_mc_flow_dispenser_mt(AV2_COMP *cpi) {
  AV2_COMMON *cm = &cpi->common;
  CommonModeInfoParams *mi_params = &cm->mi_params;
  MultiThreadInfo *mt_info = &cpi->mt_info;
  TplParams *tpl_data = &cpi->tpl_data;
  AV2TplRowMultiThreadSync *tpl_sync = &tpl_data->tpl_mt_sync;
  int mb_rows = mi_params->mb_rows;
  int num_workers = compute_num_tpl_workers(cpi);

  if (num_workers > 1 && num_workers > mt_info->num_enc_workers) {
    create_enc_workers(cpi, num_workers);
  }

  if (mb_rows != tpl_sync->rows) {
    av2_tpl_dealloc(tpl_sync);
    av2_tpl_alloc(tpl_sync, cm, mb_rows);
  }
  tpl_sync->num_threads_working = num_workers;

  // Initialize cur_mb_col to -1 for all MB rows.
  memset(tpl_sync->num_finished_cols, -1,
         sizeof(*tpl_sync->num_finished_cols) * mb_rows);

  prepare_tpl_workers(cpi, tpl_worker_hook, num_workers);
  launch_enc_workers(&cpi->mt_info, num_workers);
  sync_enc_workers(&cpi->mt_info, cm, num_workers);
}

// Checks if a job is available in the current direction. If a job is available,
// frame_idx will be populated and returns 1, else returns 0.
static AVM_INLINE int get_next_gm_job(AV2_COMP *cpi, int *frame_idx,
                                      int cur_dir) {
  GlobalMotionInfo *gm_info = &cpi->gm_info;
  JobInfo *job_info = &cpi->mt_info.gm_sync.job_info;

  int total_refs = gm_info->num_ref_frames[cur_dir];
  int8_t cur_frame_to_process = job_info->next_frame_to_process[cur_dir];

  if (cur_frame_to_process < total_refs && !job_info->early_exit[cur_dir]) {
    *frame_idx = gm_info->reference_frames[cur_dir][cur_frame_to_process].frame;
    job_info->next_frame_to_process[cur_dir] += 1;
    return 1;
  }
  return 0;
}

// Switches the current direction and calls the function get_next_gm_job() if
// the speed feature 'prune_ref_frame_for_gm_search' is not set.
static AVM_INLINE void switch_direction(AV2_COMP *cpi, int *frame_idx,
                                        int *cur_dir) {
  if (cpi->sf.gm_sf.prune_ref_frame_for_gm_search) return;
  // Switch the direction and get next job
  *cur_dir = !(*cur_dir);
  get_next_gm_job(cpi, frame_idx, *(cur_dir));
}

// Initializes inliers, num_inliers and segment_map.
static AVM_INLINE void init_gm_thread_data(
    const GlobalMotionInfo *gm_info, GlobalMotionThreadData *thread_data) {
  for (int m = 0; m < RANSAC_NUM_MOTIONS; m++) {
    MotionModel motion_params = thread_data->motion_models[m];
    av2_zero(motion_params.params);
    motion_params.num_inliers = 0;
  }

  av2_zero_array(thread_data->segment_map,
                 gm_info->segment_map_w * gm_info->segment_map_h);
}

// Hook function for each thread in global motion multi-threading.
static int gm_mt_worker_hook(void *arg1, void *unused) {
  (void)unused;

  EncWorkerData *thread_data = (EncWorkerData *)arg1;
  AV2_COMP *cpi = thread_data->cpi;
  struct avm_internal_error_info *const error_info = &thread_data->error_info;
  GlobalMotionInfo *gm_info = &cpi->gm_info;
  MultiThreadInfo *mt_info = &cpi->mt_info;
  JobInfo *job_info = &mt_info->gm_sync.job_info;
  int thread_id = thread_data->thread_id;
  GlobalMotionThreadData *gm_thread_data =
      &mt_info->gm_sync.thread_data[thread_id];
#if CONFIG_MULTITHREAD
  pthread_mutex_t *gm_mt_mutex_ = mt_info->gm_sync.mutex_;
#endif

  if (setjmp(error_info->jmp)) {
    error_info->setjmp = 0;
    return 0;
  }
  error_info->setjmp = 1;

  int cur_dir = job_info->thread_id_to_dir[thread_id];

  while (1) {
    int ref_buf_idx = -1;
    int ref_frame_idx = -1;

#if CONFIG_MULTITHREAD
    pthread_mutex_lock(gm_mt_mutex_);
#endif

    // Populates ref_buf_idx(the reference frame type) for which global motion
    // estimation will be done.
    if (!get_next_gm_job(cpi, &ref_buf_idx, cur_dir)) {
      // No jobs are available for the current direction. Switch
      // to other direction and get the next job, if available.
      switch_direction(cpi, &ref_buf_idx, &cur_dir);
    }

    // 'ref_frame_idx' holds the index of the current reference frame type in
    // gm_info->reference_frames. job_info->next_frame_to_process will be
    // incremented in get_next_gm_job() and hence subtracting by 1.
    ref_frame_idx = job_info->next_frame_to_process[cur_dir] - 1;

#if CONFIG_MULTITHREAD
    pthread_mutex_unlock(gm_mt_mutex_);
#endif

    if (ref_buf_idx == -1) break;

    init_gm_thread_data(gm_info, gm_thread_data);

    // Compute global motion for the given ref_buf_idx.
    av2_compute_gm_for_valid_ref_frames(
        cpi, error_info, gm_info->ref_buf, ref_buf_idx,
        gm_thread_data->motion_models, gm_thread_data->segment_map,
        gm_info->segment_map_w, gm_info->segment_map_h);

#if CONFIG_MULTITHREAD
    pthread_mutex_lock(gm_mt_mutex_);
#endif
    assert(ref_frame_idx != -1);
    // If global motion w.r.t. current ref frame is
    // INVALID/TRANSLATION/IDENTITY, skip the evaluation of global motion w.r.t
    // the remaining ref frames in that direction. The below exit is disabled
    // when ref frame distance w.r.t. current frame is zero. E.g.:
    // source_alt_ref_frame w.r.t. ARF frames.
    if (cpi->sf.gm_sf.prune_ref_frame_for_gm_search &&
        gm_info->reference_frames[cur_dir][ref_frame_idx].distance != 0 &&
        cpi->common.global_motion[ref_buf_idx].wmtype <= TRANSLATION)
      job_info->early_exit[cur_dir] = 1;

#if CONFIG_MULTITHREAD
    pthread_mutex_unlock(gm_mt_mutex_);
#endif
  }
  error_info->setjmp = 0;
  return 1;
}

// Assigns global motion hook function and thread data to each worker.
static AVM_INLINE void prepare_gm_workers(AV2_COMP *cpi, AVxWorkerHook hook,
                                          int num_workers) {
  MultiThreadInfo *mt_info = &cpi->mt_info;
  for (int i = num_workers - 1; i >= 0; i--) {
    AVxWorker *worker = &mt_info->workers[i];
    EncWorkerData *thread_data = &mt_info->tile_thr_data[i];

    worker->hook = hook;
    worker->data1 = thread_data;
    worker->data2 = NULL;

    thread_data->cpi = cpi;
    thread_data->thread_id = i;
  }
}

// Assigns available threads to past/future direction.
static AVM_INLINE void assign_thread_to_dir(int8_t *thread_id_to_dir,
                                            int num_workers) {
  int8_t frame_dir_idx = 0;

  for (int i = 0; i < num_workers; i++) {
    thread_id_to_dir[i] = frame_dir_idx++;
    if (frame_dir_idx == MAX_DIRECTIONS) frame_dir_idx = 0;
  }
}

// Computes number of workers for global motion multi-threading.
static AVM_INLINE int compute_gm_workers(const AV2_COMP *cpi) {
  int total_refs =
      cpi->gm_info.num_ref_frames[0] + cpi->gm_info.num_ref_frames[1];
  int max_num_workers = cpi->mt_info.num_workers;
  int max_allowed_workers = cpi->sf.gm_sf.prune_ref_frame_for_gm_search
                                ? AVMMIN(MAX_DIRECTIONS, max_num_workers)
                                : max_num_workers;

  return (AVMMIN(total_refs, max_allowed_workers));
}

// Frees the memory allocated for each worker in global motion multi-threading.
void av2_gm_dealloc(AV2GlobalMotionSync *gm_sync_data) {
  if (gm_sync_data->thread_data != NULL) {
    for (int j = 0; j < gm_sync_data->allocated_workers; j++) {
      GlobalMotionThreadData *thread_data = &gm_sync_data->thread_data[j];
      avm_free(thread_data->segment_map);

      for (int m = 0; m < RANSAC_NUM_MOTIONS; m++)
        avm_free(thread_data->motion_models[m].inliers);
    }
    avm_free(gm_sync_data->thread_data);
  }
}

// Allocates memory for inliers and segment_map for each worker in global motion
// multi-threading.
static AVM_INLINE void gm_alloc(AV2_COMP *cpi, int num_workers) {
  AV2_COMMON *cm = &cpi->common;
  AV2GlobalMotionSync *gm_sync = &cpi->mt_info.gm_sync;
  GlobalMotionInfo *gm_info = &cpi->gm_info;

  gm_sync->allocated_workers = num_workers;
  gm_sync->allocated_width = cpi->source->y_width;
  gm_sync->allocated_height = cpi->source->y_height;

  CHECK_MEM_ERROR(cm, gm_sync->thread_data,
                  avm_malloc(sizeof(*gm_sync->thread_data) * num_workers));

  for (int i = 0; i < num_workers; i++) {
    GlobalMotionThreadData *thread_data = &gm_sync->thread_data[i];
    CHECK_MEM_ERROR(
        cm, thread_data->segment_map,
        avm_malloc(sizeof(*thread_data->segment_map) * gm_info->segment_map_w *
                   gm_info->segment_map_h));

    for (int m = 0; m < RANSAC_NUM_MOTIONS; m++) {
      CHECK_MEM_ERROR(
          cm, thread_data->motion_models[m].inliers,
          avm_malloc(sizeof(*thread_data->motion_models[m].inliers) * 2 *
                     MAX_CORNERS));
    }
  }
}

// Implements multi-threading for global motion.
void av2_global_motion_estimation_mt(AV2_COMP *cpi) {
  AV2GlobalMotionSync *gm_sync = &cpi->mt_info.gm_sync;
  JobInfo *job_info = &gm_sync->job_info;

  av2_zero(*job_info);

  int num_workers = compute_gm_workers(cpi);
  if (num_workers <= 0) return;

#if CONFIG_MULTITHREAD
  if (gm_sync->mutex_ == NULL) {
    AV2_COMMON *const cm = &cpi->common;
    CHECK_MEM_ERROR(cm, gm_sync->mutex_,
                    avm_malloc(sizeof(*(gm_sync->mutex_))));
    if (gm_sync->mutex_) pthread_mutex_init(gm_sync->mutex_, NULL);
  }
#endif

  if (num_workers > gm_sync->allocated_workers ||
      cpi->source->y_width != gm_sync->allocated_width ||
      cpi->source->y_height != gm_sync->allocated_height) {
    av2_gm_dealloc(gm_sync);
    gm_alloc(cpi, num_workers);
  }

  assign_thread_to_dir(job_info->thread_id_to_dir, num_workers);
  prepare_gm_workers(cpi, gm_mt_worker_hook, num_workers);
  launch_enc_workers(&cpi->mt_info, num_workers);
  sync_enc_workers(&cpi->mt_info, &cpi->common, num_workers);
}

// Multi-threading of the TIP frame work of the encoder: the build of the TIP
// frame, its loop filter and the SSE against the source. Each of them is split
// into jobs that write disjoint parts of the output (rows of TIP units of the
// frame, groups of rows or columns of the plane for the loop filter) or into
// integer partial sums, and the job to worker assignment is static, so the
// result does not depend on the number of threads or on their schedule.

typedef enum {
  TIP_MT_LF_VERT,
  TIP_MT_LF_HORZ,
  TIP_MT_SSE,
} TipMtPhase;

// Loop filter jobs: groups of rows (vertical edges) or columns (horizontal
// edges) of a plane. Both are multiples of 4, the unit of the filters.
#define TIP_MT_LF_STRIPE_ROWS 32
#define TIP_MT_LF_STRIPE_COLS 64

typedef struct {
  TipMtPhase phase;
  int num_workers;
  // TIP frame loop filter.
  int plane_start;
  int plane_end;
  uint16_t *lf_dst[MAX_MB_PLANE];
  int lf_stride[MAX_MB_PLANE];
  int lf_width[MAX_MB_PLANE];
  int lf_height[MAX_MB_PLANE];
  // SSE.
  const YV12_BUFFER_CONFIG *src;
  const YV12_BUFFER_CONFIG *rec;
  int include_chroma;
  int64_t sse_part[MAX_NUM_THREADS];
} TipMtJob;

static int tip_mt_worker_hook(void *arg1, void *arg2) {
  TipMtJob *const job = (TipMtJob *)arg1;
  EncWorkerData *const thread_data = (EncWorkerData *)arg2;
  AV2_COMMON *const cm = &thread_data->cpi->common;
  struct avm_internal_error_info *const error_info = &thread_data->error_info;
  const int tid = thread_data->thread_id;
  const int num_workers = job->num_workers;

  // The jmp_buf is valid only for the duration of the function that calls
  // setjmp(). Therefore, this function must reset the 'setjmp' field to 0
  // before it returns.
  if (setjmp(error_info->jmp)) {
    error_info->setjmp = 0;
    return 0;
  }
  error_info->setjmp = 1;

  switch (job->phase) {
    case TIP_MT_LF_VERT: {
      int k = 0;
      for (int plane = job->plane_start; plane < job->plane_end; ++plane) {
        for (int row = 0; row < job->lf_height[plane];
             row += TIP_MT_LF_STRIPE_ROWS, ++k) {
          if (k % num_workers != tid) continue;
          loop_filter_tip_plane_vert_rows(
              cm, plane, job->lf_dst[plane], job->lf_stride[plane],
              job->lf_width[plane], row,
              AVMMIN(row + TIP_MT_LF_STRIPE_ROWS, job->lf_height[plane]));
        }
      }
      break;
    }
    case TIP_MT_LF_HORZ: {
      int k = 0;
      for (int plane = job->plane_start; plane < job->plane_end; ++plane) {
        for (int col = 0; col < job->lf_width[plane];
             col += TIP_MT_LF_STRIPE_COLS, ++k) {
          if (k % num_workers != tid) continue;
          loop_filter_tip_plane_horz_cols(
              cm, plane, job->lf_dst[plane], job->lf_stride[plane],
              job->lf_height[plane], col,
              AVMMIN(col + TIP_MT_LF_STRIPE_COLS, job->lf_width[plane]));
        }
      }
      break;
    }
    case TIP_MT_SSE: {
      const YV12_BUFFER_CONFIG *const src = job->src;
      const YV12_BUFFER_CONFIG *const rec = job->rec;
      int64_t sse = 0;
      // Luma: the 16x16 blocks by rows of blocks, and the strips on the right
      // and at the bottom that they do not cover, as in
      // avm_highbd_get_y_sse().
      const int block_rows = src->y_crop_height / 16;
      sse += avm_highbd_get_sse_block_rows(
          src->y_buffer, src->y_stride, rec->y_buffer, rec->y_stride,
          src->y_crop_width, (int)((int64_t)block_rows * tid / num_workers),
          (int)((int64_t)block_rows * (tid + 1) / num_workers));
      // Each thread also takes the rows of the strip on the right that are
      // next to its block rows, and the columns of the bottom strip.
      const int edge_rows0 =
          (int)((int64_t)src->y_crop_height * tid / num_workers);
      const int edge_rows1 =
          (int)((int64_t)src->y_crop_height * (tid + 1) / num_workers);
      sse += avm_highbd_get_sse_right_edge(
          src->y_buffer, src->y_stride, rec->y_buffer, rec->y_stride,
          src->y_crop_width, edge_rows0, edge_rows1);
      const int bottom_width = src->y_crop_width - src->y_crop_width % 16;
      sse += avm_highbd_get_sse_bottom_edge(
          src->y_buffer, src->y_stride, rec->y_buffer, rec->y_stride,
          src->y_crop_height, (int)((int64_t)bottom_width * tid / num_workers),
          (int)((int64_t)bottom_width * (tid + 1) / num_workers));
      if (job->include_chroma) {
        // Chroma: groups of 16 rows.
        const int row_groups = (src->uv_height + 15) / 16;
        const int row0 = 16 * (int)((int64_t)row_groups * tid / num_workers);
        const int row1 =
            AVMMIN(16 * (int)((int64_t)row_groups * (tid + 1) / num_workers),
                   src->uv_height);
        if (row1 > row0) {
          sse += avm_highbd_sse(src->u_buffer + row0 * src->uv_stride,
                                src->uv_stride,
                                rec->u_buffer + row0 * rec->uv_stride,
                                rec->uv_stride, src->uv_width, row1 - row0);
          sse += avm_highbd_sse(src->v_buffer + row0 * src->uv_stride,
                                src->uv_stride,
                                rec->v_buffer + row0 * rec->uv_stride,
                                rec->uv_stride, src->uv_width, row1 - row0);
        }
      }
      job->sse_part[tid] = sse;
      break;
    }
    default: assert(0); break;
  }

  error_info->setjmp = 0;
  return 1;
}

// Number of threads for the TIP frame work, 1 if it is done on the main thread.
// The worker threads and their buffers are those of the tile encoding, so they
// exist once a frame has been encoded with them.
static int tip_mt_num_workers(AV2_COMP *cpi) {
#if CONFIG_MULTITHREAD
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  if (!cpi->sf.hl_sf.enable_tip_mt) return 1;
  if (mt_info->workers == NULL || mt_info->tile_thr_data == NULL ||
      mt_info->num_workers <= 1 || mt_info->num_enc_workers <= 1)
    return 1;
  int num_workers = av2_compute_num_enc_workers(cpi, mt_info->num_workers);
  num_workers = AVMMIN(num_workers, mt_info->num_enc_workers);
  num_workers = AVMMIN(num_workers, MAX_NUM_THREADS);
  return AVMMAX(num_workers, 1);
#else
  (void)cpi;
  return 1;
#endif  // CONFIG_MULTITHREAD
}

static void tip_mt_run(AV2_COMP *cpi, TipMtJob *job) {
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  const int num_workers = job->num_workers;
  for (int i = 0; i < num_workers; i++) {
    EncWorkerData *const thread_data = &mt_info->tile_thr_data[i];
    thread_data->cpi = cpi;
    thread_data->thread_id = i;
  }
  if (!av2_run_workers(mt_info->workers, num_workers, tip_mt_worker_hook, job,
                       mt_info->tile_thr_data, sizeof(*mt_info->tile_thr_data)))
    avm_internal_error(&cpi->common.error, AVM_CODEC_ERROR,
                       "TIP frame job failed");
}

void av2_enc_build_tip_frame(AV2_COMP *cpi, int copy_refined_mvs) {
  AV2_COMMON *const cm = &cpi->common;
  ThreadData *const td = &cpi->td;
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  const int num_workers = tip_mt_num_workers(cpi);
  if (num_workers <= 1) {
    av2_setup_tip_frame(cm, &td->mb.e_mbd, NULL, td->mb.tmp_conv_dst,
                        av2_enc_calc_subpel_params, copy_refined_mvs);
    return;
  }

  // Each thread works on its own copy of the MACROBLOCKD, with the temporary
  // buffers of its tile encoding thread, as the decoder does.
  if (mt_info->num_tip_worker_data < num_workers) {
    avm_free(mt_info->tip_worker_data);
    mt_info->tip_worker_data = NULL;
    mt_info->num_tip_worker_data = 0;
    CHECK_MEM_ERROR(
        cm, mt_info->tip_worker_data,
        avm_memalign(32, num_workers * sizeof(*mt_info->tip_worker_data)));
    mt_info->num_tip_worker_data = num_workers;
  }
  for (int i = 0; i < num_workers; ++i) {
    TIPWorkerData *const tip_data = &mt_info->tip_worker_data[i];
    tip_data->xd = td->mb.e_mbd;
    tip_data->xd.error_info = &mt_info->tile_thr_data[i].error_info;
    tip_data->mc_buf[0] = NULL;
    tip_data->mc_buf[1] = NULL;
    if (i == 0) {
      tip_data->tmp_conv_dst = td->mb.tmp_conv_dst;
    } else {
      ThreadData *const thread_td = mt_info->tile_thr_data[i].td;
      tip_data->tmp_conv_dst = thread_td->tmp_conv_dst;
      tip_data->xd.tmp_conv_dst = thread_td->tmp_conv_dst;
      tip_data->xd.opfl_vxy_bufs = thread_td->opfl_vxy_bufs;
      tip_data->xd.opfl_gxy_bufs = thread_td->opfl_gxy_bufs;
      tip_data->xd.opfl_dst_bufs = thread_td->opfl_dst_bufs;
    }
  }

  av2_setup_tip_frame_mt(cm, av2_enc_calc_subpel_params, copy_refined_mvs,
                         mt_info->workers, num_workers, &mt_info->tip_sync,
                         mt_info->tip_worker_data);
  avm_extend_frame_borders(&cm->tip_ref.tip_frame->buf, av2_num_planes(cm),
                           cm->decoding);
}

void av2_enc_loop_filter_tip_frame(AV2_COMP *cpi, int plane_start,
                                   int plane_end) {
  AV2_COMMON *const cm = &cpi->common;
  MACROBLOCKD *const xd = &cpi->td.mb.e_mbd;
  // The job arrays below have MAX_MB_PLANE entries.
  assert(plane_start >= AVM_PLANE_Y);
  assert(plane_end <= MAX_MB_PLANE);
  if (!cm->lf.apply_deblocking_filter_tip) return;
  const int num_workers = tip_mt_num_workers(cpi);
  if (num_workers <= 1) {
    loop_filter_tip_frame(cm, xd, plane_start, plane_end);
    return;
  }

  TipMtJob job;
  av2_zero(job);
  job.num_workers = num_workers;
  job.plane_start = plane_start;
  job.plane_end = plane_end;
  for (int plane = plane_start; plane < plane_end; ++plane) {
    setup_tip_dst_planes(cm, xd, plane, 0, 0);
    const struct buf_2d *const dst_buf = &xd->tip_plane[plane].dst;
    job.lf_dst[plane] = dst_buf->buf;
    job.lf_stride[plane] = dst_buf->stride;
    job.lf_width[plane] = dst_buf->width;
    job.lf_height[plane] = dst_buf->height;
  }
  // The horizontal edges are filtered on the output of the vertical edges.
  job.phase = TIP_MT_LF_VERT;
  tip_mt_run(cpi, &job);
  job.phase = TIP_MT_LF_HORZ;
  tip_mt_run(cpi, &job);
}

int64_t av2_enc_tip_sse(AV2_COMP *cpi, const YV12_BUFFER_CONFIG *src,
                        const YV12_BUFFER_CONFIG *rec, int include_chroma) {
  const int num_workers = tip_mt_num_workers(cpi);
  if (num_workers <= 1) {
    int64_t sse = avm_highbd_get_y_sse(src, rec);
    if (include_chroma) {
      sse += avm_highbd_sse(src->u_buffer, src->uv_stride, rec->u_buffer,
                            rec->uv_stride, src->uv_width, src->uv_height);
      sse += avm_highbd_sse(src->v_buffer, src->uv_stride, rec->v_buffer,
                            rec->uv_stride, src->uv_width, src->uv_height);
    }
    return sse;
  }

  assert(src->y_crop_width == rec->y_crop_width);
  assert(src->y_crop_height == rec->y_crop_height);
  TipMtJob job;
  av2_zero(job);
  job.phase = TIP_MT_SSE;
  job.num_workers = num_workers;
  job.src = src;
  job.rec = rec;
  job.include_chroma = include_chroma;
  tip_mt_run(cpi, &job);
  // The sums are integers, so their order does not matter.
  int64_t sse = 0;
  for (int i = 0; i < num_workers; ++i) sse += job.sse_part[i];
  return sse;
}

typedef struct {
  int start;
  int num_workers;
} IntraBCHashWorkerData;

// Builds the IntraBC hash tables with index start, start + num_workers, ...
static int intrabc_hash_worker_hook(void *arg1, void *arg2) {
  AV2_COMP *const cpi = (AV2_COMP *)arg1;
  const IntraBCHashWorkerData *const data = (const IntraBCHashWorkerData *)arg2;
  const int num_tables = cpi->td.mb.intrabc_hash_info.num_tile_tables;
  for (int i = data->start; i < num_tables; i += data->num_workers) {
    if (!av2_build_intrabc_hash_table(cpi, i)) return 0;
  }
  return 1;
}

bool av2_build_intrabc_hash_tables_mt(AV2_COMP *cpi, int num_workers) {
  MultiThreadInfo *const mt_info = &cpi->mt_info;
  assert(mt_info->workers != NULL);
  assert(num_workers > 1 && num_workers <= mt_info->num_workers);
  assert(num_workers <= MAX_INTRABC_HASH_TABLES);
  IntraBCHashWorkerData worker_data[MAX_INTRABC_HASH_TABLES];
  for (int i = 0; i < num_workers; ++i) {
    worker_data[i].start = i;
    worker_data[i].num_workers = num_workers;
  }
  return av2_run_workers(mt_info->workers, num_workers,
                         intrabc_hash_worker_hook, cpi, worker_data,
                         sizeof(worker_data[0])) != 0;
}
