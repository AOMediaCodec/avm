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

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "config/avm_config.h"
#include "config/avm_version.h"

#include "avm/internal/avm_codec_internal.h"
#include "avm/internal/avm_image_internal.h"
#include "avm/avmdx.h"
#include "avm/avm_decoder.h"
#include "avm_dsp/bitreader_buffer.h"
#include "avm_dsp/avm_dsp_common.h"
#include "avm_ports/mem_ops.h"
#include "avm_util/avm_thread.h"

#include "av2/common/alloccommon.h"
#include "av2/common/frame_buffers.h"
#include "av2/common/enums.h"
#include "av2/common/obu_util.h"
#include "av2/common/gdf.h"

#include "av2/decoder/decoder.h"
#include "av2/decoder/decodeframe.h"
#include "av2/decoder/decoder_model.h"
#include "av2/decoder/obu.h"

#include "avm_dsp/bitwriter_buffer.h"
#include "av2/common/enums.h"

#include "av2/av2_iface_common.h"

struct avm_codec_alg_priv {
  avm_codec_priv_t base;
  avm_codec_dec_cfg_t cfg;
  avm_codec_stream_info_t si;
  avm_image_t img;
  int flushed;
  int invert_tile_order;
  RefCntBuffer *last_show_frame;  // Last output frame buffer
  int byte_alignment;
  int skip_loop_filter;
  int skip_film_grain;
  int64_t random_access_point_index;
  int bru_opt_mode;
  unsigned int msdo_atlas_id;  // AV2D_SET_MSDO_ATLAS_ID
  unsigned int row_mt;
  int selected_ops_id;
  int selected_op_index;
  int enable_sub_bitstream_extraction;
  // Local OPS selections: [xlayer_id, ops_id, op_index] per entry
  int local_ops_selections[MAX_NUM_XLAYERS - 1][3];
  int num_local_ops_selections;
  int output_all_layers;
  avm_decoder_model_check_mode_t decoder_model_check_mode;
  int decoder_model_check_every_rap;
  int compressed_input_started;
  int decoder_model_fatal_latched;

  AVxWorker *frame_worker;

  avm_image_t image_with_grain;
  avm_codec_frame_buffer_t grain_image_frame_buffers[REF_FRAMES + 1];
  size_t num_grain_image_frame_buffers;
  int need_resync;  // wait for key/intra-only frame
  // BufferPool that holds all reference frames. Shared by all the FrameWorkers.
  BufferPool *buffer_pool;

  // External frame buffer info to save for AV2 common.
  void *ext_priv;  // Private data associated with the external frame buffers.
  avm_get_frame_buffer_cb_fn_t get_ext_fb_cb;
  avm_release_frame_buffer_cb_fn_t release_ext_fb_cb;

  // To collect stats for sub-gop unit test case
  unsigned int enable_subgop_stats;
#if CONFIG_INSPECTION
  // Inspection callback when a regular frame finishes decoding.
  avm_inspect_cb inspect_cb;
  // Inspection callback when a superblock finishes decoding.
  avm_inspect_cb inspect_sb_cb;
  // Inspection callback when a TIP frame is output.
  avm_inspect_cb inspect_tip_cb;
  void *inspect_ctx;
#endif
};

static avm_codec_err_t decoder_init(avm_codec_ctx_t *ctx) {
  // This function only allocates space for the avm_codec_alg_priv_t
  // structure. More memory may be required at the time the stream
  // information becomes known.
  if (!ctx->priv) {
    avm_codec_alg_priv_t *const priv =
        (avm_codec_alg_priv_t *)avm_calloc(1, sizeof(*priv));
    if (priv == NULL) return AVM_CODEC_MEM_ERROR;

    ctx->priv = (avm_codec_priv_t *)priv;
    ctx->priv->init_flags = ctx->init_flags;
    priv->flushed = 0;

    if (ctx->config.dec) {
      priv->cfg = *ctx->config.dec;
      ctx->config.dec = &priv->cfg;
    }
    priv->num_grain_image_frame_buffers = 0;
    // Turn row_mt off by default.
    priv->row_mt = 0;

    priv->selected_ops_id = -1;
    priv->selected_op_index = -1;
    priv->random_access_point_index = 0;
    priv->enable_sub_bitstream_extraction = 0;
    priv->num_local_ops_selections = 0;
    priv->decoder_model_check_mode = AVM_DECODER_MODEL_CHECK_OFF;
    priv->decoder_model_check_every_rap = 1;

    init_ibp_info(ctx->priv->ibp_directional_weights);
  }

  return AVM_CODEC_OK;
}

static avm_codec_err_t decoder_destroy(avm_codec_alg_priv_t *ctx) {
#if CONFIG_THROUGHPUT_ANALYSIS
  printf(
      "avg_ctx_syms : %lld\t avg_bypass_syms : %lld\t max_ctx_syms : %lld\t "
      "max_bypass_syms : %lld\t max_bits : %lld\t total_bits : %lld\t "
      "context_switches : %lld\t total_hits : %lld\n",
      (long long)(tot_ctx_syms / tot_frames),
      (long long)(tot_bypass_syms / tot_frames), max_ctx_syms, max_bypass_syms,
      (long long)(max_bits / 65536), (long long)(tot_bits / 65536),
      (long long)(total_context_switch / tot_frames),
      (long long)(total_total_hits / tot_frames));
#endif  // CONFIG_THROUGHPUT_ANALYSIS

  if (ctx->frame_worker != NULL) {
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    avm_get_worker_interface()->end(worker);
    avm_free(frame_worker_data->pbi->common.tpl_mvs);
    avm_free(frame_worker_data->pbi->common.tpl_mvs_rows);
    frame_worker_data->pbi->common.tpl_mvs = NULL;
    for (int rf = 0; rf < INTER_REFS_PER_FRAME; rf++) {
      avm_free(frame_worker_data->pbi->common.id_offset_map[rf]);
      avm_free(frame_worker_data->pbi->common.id_offset_map_rows[rf]);
      frame_worker_data->pbi->common.id_offset_map[rf] = NULL;
      for (int k = 0; k < 3; k++) {
        avm_free(frame_worker_data->pbi->common.blk_id_map[k][rf]);
        avm_free(frame_worker_data->pbi->common.blk_id_map_rows[k][rf]);
        frame_worker_data->pbi->common.blk_id_map[k][rf] = NULL;
      }
    }
    av2_remove_common(&frame_worker_data->pbi->common);
    AV2Decoder *const pbi = frame_worker_data->pbi;
    av2_free_cdef_buffers(&pbi->common, &pbi->cdef_worker, &pbi->cdef_sync,
                          pbi->num_workers);
    av2_free_cdef_sync(&pbi->cdef_sync);
    av2_free_restoration_buffers(&frame_worker_data->pbi->common);
    free_gdf_buffers(&frame_worker_data->pbi->common.gdf_info);
    av2_decoder_remove(frame_worker_data->pbi);
    avm_free(frame_worker_data);
#if CONFIG_MULTITHREAD
    pthread_mutex_destroy(&ctx->buffer_pool->pool_mutex);
#endif
  }

  if (ctx->buffer_pool) {
    for (size_t i = 0; i < ctx->num_grain_image_frame_buffers; i++) {
      ctx->buffer_pool->release_fb_cb(ctx->buffer_pool->cb_priv,
                                      &ctx->grain_image_frame_buffers[i]);
    }
    av2_free_ref_frame_buffers(ctx->buffer_pool);
    av2_free_internal_frame_buffers(&ctx->buffer_pool->int_frame_buffers);
  }

  avm_free(ctx->frame_worker);
  avm_free(ctx->buffer_pool);
  avm_img_free(&ctx->img);
  avm_img_free(&ctx->image_with_grain);
  avm_free(ctx);
  return AVM_CODEC_OK;
}

// Reads the bitdepth lut index in color_config() and sets *bit_depth
// accordingly.
static avm_codec_err_t parse_bitdepth(struct avm_read_bit_buffer *rb,
                                      BITSTREAM_PROFILE profile,
                                      avm_bit_depth_t *bit_depth) {
  (void)profile;
  const uint32_t bitdepth_lut_idx = avm_rb_read_uvlc(rb);
  const int bitdepth = av2_get_bitdepth_from_index(bitdepth_lut_idx);
  if (bitdepth < 0)
    return AVM_CODEC_UNSUP_BITSTREAM;
  else
    *bit_depth = (avm_bit_depth_t)bitdepth;
  return AVM_CODEC_OK;
}

static avm_codec_err_t parse_chroma_format_bitdepth(
    struct avm_read_bit_buffer *rb, BITSTREAM_PROFILE profile) {
  const uint32_t chroma_format_idc = avm_rb_read_uvlc(rb);

  avm_bit_depth_t bit_depth;
  avm_codec_err_t err = parse_bitdepth(rb, profile, &bit_depth);
  if (err != AVM_CODEC_OK) return err;
  int subsampling_x;
  int subsampling_y;
  err = av2_get_chroma_subsampling(chroma_format_idc, &subsampling_x,
                                   &subsampling_y);
  if (err != AVM_CODEC_OK) return err;
  return AVM_CODEC_OK;
}

static avm_codec_err_t decoder_peek_si_internal(const uint8_t *data,
                                                size_t data_sz,
                                                avm_codec_stream_info_t *si,
                                                int *is_intra_only) {
  int intra_only_flag = 0;
  int got_sequence_header = 0;
  int found_keyframe = 0;

  if (data + data_sz <= data || data_sz < 1) return AVM_CODEC_INVALID_PARAM;

  si->w = 0;
  si->h = 0;
  si->is_kf = 0;  // is_kf indicates whether the current packet contains a RAP

  ObuHeader obu_header;
  memset(&obu_header, 0, sizeof(obu_header));
  size_t payload_size = 0;
  size_t bytes_read = 0;
  uint8_t single_picture_header_flag = 0;
  avm_codec_err_t status = avm_read_obu_header_and_size(
      data, data_sz, &obu_header, &payload_size, &bytes_read);
  if (status != AVM_CODEC_OK) return status;

  // If the first OBU is a temporal delimiter, skip over it and look at the next
  // OBU in the bitstream
  if (obu_header.type == OBU_TEMPORAL_DELIMITER) {
    // Skip any associated payload (there shouldn't be one, but just in case)
    if (data_sz - bytes_read < payload_size) return AVM_CODEC_CORRUPT_FRAME;
    data += bytes_read + payload_size;
    data_sz -= bytes_read + payload_size;

    status = avm_read_obu_header_and_size(data, data_sz, &obu_header,
                                          &payload_size, &bytes_read);
    if (status != AVM_CODEC_OK) return status;
  }
  while (1) {
    data += bytes_read;
    data_sz -= bytes_read;
    if (data_sz < payload_size) return AVM_CODEC_CORRUPT_FRAME;
    // Check that the selected OBU is a sequence header
    if (obu_header.type == OBU_SEQUENCE_HEADER) {
      // Sanity check on sequence header size
      if (data_sz < 2) return AVM_CODEC_CORRUPT_FRAME;
      // Read a few values from the sequence header payload
      struct avm_read_bit_buffer rb = { data, data + payload_size, 0, NULL,
                                        NULL };

      avm_rb_read_uvlc(&rb);  // seq_header_id

      BITSTREAM_PROFILE profile = av2_read_profile(&rb);  // profile
      single_picture_header_flag = avm_rb_read_bit(&rb);
      int seq_level_idx =
          avm_rb_read_literal(&rb, LEVEL_BITS);  // seq_level_idx
      if (seq_level_idx >= SEQ_LEVEL_4_0 && !single_picture_header_flag)
        avm_rb_read_bit(&rb);  // seq_tier_flag
      status = parse_chroma_format_bitdepth(&rb, profile);
      if (status != AVM_CODEC_OK) return status;
      if (!single_picture_header_flag) {
        avm_rb_read_literal(&rb, 3);  // seq_lcr_id
        avm_rb_read_bit(&rb);         // still_picture
        avm_rb_read_literal(&rb, TLAYER_BITS);
        int max_mlayer_id = avm_rb_read_literal(&rb, MLAYER_BITS);
        if (max_mlayer_id > 0) {
          int n = avm_ceil_log2(max_mlayer_id + 1);
          avm_rb_read_literal(&rb, n);
        }
        avm_rb_read_bit(&rb);  // monotonic_output_order_flag
      }

      int num_bits_width = avm_rb_read_literal(&rb, 4) + 1;
      int num_bits_height = avm_rb_read_literal(&rb, 4) + 1;
      int max_frame_width = avm_rb_read_literal(&rb, num_bits_width) + 1;
      int max_frame_height = avm_rb_read_literal(&rb, num_bits_height) + 1;
      si->w = max_frame_width;
      si->h = max_frame_height;

      bool conf_win_flag = avm_rb_read_bit(&rb);
      if (conf_win_flag) {
        si->conf_win_left_offset = avm_rb_read_uvlc(&rb);
        si->conf_win_right_offset = avm_rb_read_uvlc(&rb);
        si->conf_win_top_offset = avm_rb_read_uvlc(&rb);
        si->conf_win_bottom_offset = avm_rb_read_uvlc(&rb);
      }

      got_sequence_header = 1;
    } else if (obu_header.type == OBU_CLOSED_LOOP_KEY ||
               obu_header.type == OBU_OPEN_LOOP_KEY) {
      found_keyframe = 1;
      break;
    } else if (obu_header.type == OBU_LEADING_TILE_GROUP ||
               obu_header.type == OBU_REGULAR_TILE_GROUP) {
      if (data_sz < 1) return AVM_CODEC_CORRUPT_FRAME;
      struct avm_read_bit_buffer rb = { data, data + payload_size, 0, NULL,
                                        NULL };
      int first_tile_group_in_frame = avm_rb_read_bit(&rb);
      if (!first_tile_group_in_frame) {
        avm_rb_read_bit(&rb);  // send_uncompressed_header_flag
      }
      uint32_t mfh_id = avm_rb_read_uvlc(&rb);
      if (mfh_id == 0) {
        uint32_t seq_header_id_in_frame_header = avm_rb_read_uvlc(&rb);
        (void)seq_header_id_in_frame_header;
      }
      FRAME_TYPE frame_type = avm_rb_read_bit(&rb) ? INTER_FRAME : INTRA_FRAME;
      if (frame_type == INTRA_ONLY_FRAME) {
        intra_only_flag = 1;
      }
    }
    // skip past any unread OBU header data
    data += payload_size;
    data_sz -= payload_size;
    if (data_sz == 0) break;  // exit if we're out of OBUs
    status = avm_read_obu_header_and_size(data, data_sz, &obu_header,
                                          &payload_size, &bytes_read);
    if (status != AVM_CODEC_OK) return status;
  }
  if (got_sequence_header && found_keyframe) si->is_kf = 1;
  if (is_intra_only != NULL) *is_intra_only = intra_only_flag;
  return AVM_CODEC_OK;
}

static avm_codec_err_t decoder_peek_si(const uint8_t *data, size_t data_sz,
                                       avm_codec_stream_info_t *si) {
  return decoder_peek_si_internal(data, data_sz, si, NULL);
}

static avm_codec_err_t decoder_get_si(avm_codec_alg_priv_t *ctx,
                                      avm_codec_stream_info_t *si) {
  memcpy(si, &ctx->si, sizeof(*si));

  return AVM_CODEC_OK;
}

static void set_error_detail(avm_codec_alg_priv_t *ctx,
                             const char *const error) {
  ctx->base.err_detail = error;
}

static avm_codec_err_t update_error_state(
    avm_codec_alg_priv_t *ctx, const struct avm_internal_error_info *error) {
  if (error->error_code)
    set_error_detail(ctx, error->has_detail ? error->detail : NULL);

  return error->error_code;
}

static void init_buffer_callbacks(avm_codec_alg_priv_t *ctx) {
  AVxWorker *const worker = ctx->frame_worker;
  FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
  AV2Decoder *const pbi = frame_worker_data->pbi;
  AV2_COMMON *const cm = &pbi->common;
  BufferPool *const pool = cm->buffer_pool;

  cm->cur_frame = NULL;
  cm->features.byte_alignment = ctx->byte_alignment;
  pbi->skip_loop_filter = ctx->skip_loop_filter;
  pbi->skip_film_grain = ctx->skip_film_grain;
  pbi->random_access_point_index = ctx->random_access_point_index;
  pbi->bru_opt_mode = ctx->bru_opt_mode;

  if (ctx->get_ext_fb_cb != NULL && ctx->release_ext_fb_cb != NULL) {
    pool->get_fb_cb = ctx->get_ext_fb_cb;
    pool->release_fb_cb = ctx->release_ext_fb_cb;
    pool->cb_priv = ctx->ext_priv;
  } else {
    pool->get_fb_cb = av2_get_frame_buffer;
    pool->release_fb_cb = av2_release_frame_buffer;

    if (av2_alloc_internal_frame_buffers(&pool->int_frame_buffers))
      avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                         "Failed to initialize internal frame buffers");

    pool->cb_priv = &pool->int_frame_buffers;
  }
}

static int frame_worker_hook(void *arg1, void *arg2) {
  FrameWorkerData *const frame_worker_data = (FrameWorkerData *)arg1;
  const uint8_t *data = frame_worker_data->data;
  (void)arg2;

  int result = av2_receive_compressed_data(frame_worker_data->pbi,
                                           frame_worker_data->data_size, &data);
  frame_worker_data->data_end = data;

  if (result != 0) {
    // Check decode result in serial decode.
    if (frame_worker_data->pbi->decoder_model_verifier != NULL &&
        !av2_decoder_model_verifier_should_stop(frame_worker_data->pbi)) {
      av2_decoder_model_verifier_on_recovery_reset(frame_worker_data->pbi);
    }
    frame_worker_data->pbi->need_resync = 1;
  }
  return !result;
}

static avm_codec_err_t init_decoder(avm_codec_alg_priv_t *ctx) {
  const AVxWorkerInterface *const winterface = avm_get_worker_interface();

  ctx->last_show_frame = NULL;
  ctx->need_resync = 1;
  ctx->flushed = 0;

  ctx->buffer_pool = (BufferPool *)avm_calloc(1, sizeof(BufferPool));
  if (ctx->buffer_pool == NULL) return AVM_CODEC_MEM_ERROR;

#if CONFIG_MULTITHREAD
  if (pthread_mutex_init(&ctx->buffer_pool->pool_mutex, NULL)) {
    set_error_detail(ctx, "Failed to allocate buffer pool mutex");
    return AVM_CODEC_MEM_ERROR;
  }
#endif

  ctx->frame_worker = (AVxWorker *)avm_malloc(sizeof(*ctx->frame_worker));
  if (ctx->frame_worker == NULL) {
    set_error_detail(ctx, "Failed to allocate frame_worker");
    return AVM_CODEC_MEM_ERROR;
  }

  AVxWorker *const worker = ctx->frame_worker;
  FrameWorkerData *frame_worker_data = NULL;
  winterface->init(worker);
  worker->thread_name = "avm frameworker";
  worker->data1 = avm_memalign(32, sizeof(FrameWorkerData));
  if (worker->data1 == NULL) {
    set_error_detail(ctx, "Failed to allocate frame_worker_data");
    return AVM_CODEC_MEM_ERROR;
  }
  frame_worker_data = (FrameWorkerData *)worker->data1;
#if CONFIG_PARAKIT_COLLECT_DATA
  frame_worker_data->pbi = av2_decoder_create(
      ctx->buffer_pool, ctx->cfg.path_parakit, ctx->cfg.suffix_parakit);
#else
  frame_worker_data->pbi = av2_decoder_create(ctx->buffer_pool);
#endif

  if (frame_worker_data->pbi == NULL) {
    set_error_detail(ctx, "Failed to allocate frame_worker_data");
    return AVM_CODEC_MEM_ERROR;
  }
  frame_worker_data->received_frame = 0;

  // If decoding in serial mode, FrameWorker thread could create tile worker
  // thread or loopfilter thread.
  frame_worker_data->pbi->max_threads = ctx->cfg.threads;
  frame_worker_data->pbi->inv_tile_order = ctx->invert_tile_order;
  frame_worker_data->pbi->selected_ops_id = ctx->selected_ops_id;
  frame_worker_data->pbi->selected_op_index = ctx->selected_op_index;
  av2_sbe_init(&frame_worker_data->pbi->sbe_state);
  frame_worker_data->pbi->sbe_state.extraction_enabled =
      ctx->enable_sub_bitstream_extraction;
  // Propagate local OPS selections to SBE state
  for (int i = 0; i < ctx->num_local_ops_selections; i++) {
    int xid = ctx->local_ops_selections[i][0];
    if (xid >= 0 && xid < MAX_NUM_XLAYERS - 1) {
      frame_worker_data->pbi->sbe_state.local_ops_selected[xid] = 1;
      frame_worker_data->pbi->sbe_state.local_ops_id[xid] =
          ctx->local_ops_selections[i][1];
      frame_worker_data->pbi->sbe_state.local_op_idx[xid] =
          ctx->local_ops_selections[i][2];
    }
  }
  frame_worker_data->pbi->output_all_layers = ctx->output_all_layers;
  frame_worker_data->pbi->decoder_model_check_mode =
      ctx->decoder_model_check_mode;
  frame_worker_data->pbi->decoder_model_check_every_rap =
      ctx->decoder_model_check_every_rap;
  if (ctx->decoder_model_check_mode != AVM_DECODER_MODEL_CHECK_OFF) {
    av2_decoder_model_verifier_init(frame_worker_data->pbi);
  }
  frame_worker_data->pbi->row_mt = ctx->row_mt;
  frame_worker_data->pbi->is_fwd_kf_present = 0;
  frame_worker_data->pbi->enable_subgop_stats = ctx->enable_subgop_stats;
  frame_worker_data->pbi->msdo_atlas_id = (int)ctx->msdo_atlas_id;
  frame_worker_data->pbi->is_arf_frame_present = 0;

  memcpy(frame_worker_data->pbi->common.ibp_directional_weights,
         ctx->base.ibp_directional_weights,
         sizeof(ctx->base.ibp_directional_weights));
  worker->hook = frame_worker_hook;
  frame_worker_data->pbi->olk_encountered = 0;
  frame_worker_data->pbi->random_accessed = false;
  frame_worker_data->pbi->random_access_point_index = 0;
  frame_worker_data->pbi->random_access_point_count = 0;
  frame_worker_data->pbi->is_multistream = 0;
  frame_worker_data->pbi->multistream_decoder_mode = 0;
  frame_worker_data->pbi->msdo_is_present_in_tu = 0;
  init_buffer_callbacks(ctx);
  for (int i = 0; i < INTER_REFS_PER_FRAME; ++i) {
    frame_worker_data->pbi->common.remapped_ref_idx[i] = INVALID_IDX;
  }
  for (int i = 0; i < frame_worker_data->pbi->common.seq_params.ref_frames;
       i++) {
    frame_worker_data->pbi->common.ref_frame_map[i] = NULL;
  }
  frame_worker_data->pbi->common.mfh_valid[0] = true;
  for (int i = 1; i < MAX_MFH_NUM; i++) {
    frame_worker_data->pbi->common.mfh_valid[i] = false;
  }
  // Initialize cm->cur_mfh_id to -1 to help detect if cm->cur_mfh_id is used
  // before being assigned a valid value.
  frame_worker_data->pbi->common.cur_mfh_id = -1;
  return AVM_CODEC_OK;
}

static INLINE void check_resync(avm_codec_alg_priv_t *const ctx,
                                const AV2Decoder *const pbi) {
  // Clear resync flag if worker got a key frame or intra only frame.
  if (ctx->need_resync == 1 && pbi->need_resync == 0 &&
      frame_is_intra_only(&pbi->common))
    ctx->need_resync = 0;
}
// The input "data" to decode_one() contains only one
// (global, local hls, sh, meta_data + frame_unit + meta_data, padding)
static avm_codec_err_t decode_one(avm_codec_alg_priv_t *ctx,
                                  const uint8_t **data, size_t data_sz,
                                  void *user_priv) {
  const AVxWorkerInterface *const winterface = avm_get_worker_interface();

  // Determine the stream parameters. Note that we rely on peek_si to
  // validate that we have a buffer that does not wrap around the top
  // of the heap.
  if (!ctx->si.h) {
    int is_intra_only = 0;
    const avm_codec_err_t res =
        decoder_peek_si_internal(*data, data_sz, &ctx->si, &is_intra_only);
    if (res != AVM_CODEC_OK) return res;

    if (!ctx->si.is_kf && !is_intra_only) return AVM_CODEC_ERROR;
  }

  AVxWorker *const worker = ctx->frame_worker;
  FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
  frame_worker_data->data = *data;
  frame_worker_data->data_size = data_sz;
  frame_worker_data->user_priv = user_priv;
  frame_worker_data->received_frame = 1;

  frame_worker_data->pbi->row_mt = ctx->row_mt;

  worker->had_error = 0;
  winterface->execute(worker);

  // Update data pointer after decode.
  *data = frame_worker_data->data_end;

  if (worker->had_error)
    return update_error_state(ctx, &frame_worker_data->pbi->common.error);

  check_resync(ctx, frame_worker_data->pbi);

  return AVM_CODEC_OK;
}

#if CONFIG_INSPECTION
// This function enables the inspector to inspect non visible frames.
static avm_codec_err_t decoder_inspect(avm_codec_alg_priv_t *ctx,
                                       const uint8_t *data, size_t data_sz,
                                       void *user_priv) {
  avm_codec_err_t res = AVM_CODEC_OK;

  Av2DecodeReturn *data2 = (Av2DecodeReturn *)user_priv;

  if (ctx->frame_worker == NULL) {
    res = init_decoder(ctx);
    if (res != AVM_CODEC_OK) return res;
  }
  FrameWorkerData *const frame_worker_data =
      (FrameWorkerData *)ctx->frame_worker->data1;
  AV2Decoder *const pbi = frame_worker_data->pbi;
  AV2_COMMON *const cm = &pbi->common;
  frame_worker_data->pbi->inspect_cb = ctx->inspect_cb;
  frame_worker_data->pbi->inspect_sb_cb = ctx->inspect_sb_cb;
  frame_worker_data->pbi->inspect_tip_cb = ctx->inspect_tip_cb;
  frame_worker_data->pbi->inspect_ctx = ctx->inspect_ctx;
  res = av2_receive_compressed_data(frame_worker_data->pbi, data_sz, &data);
  if (res != AVM_CODEC_OK && pbi->decoder_model_verifier != NULL &&
      !av2_decoder_model_verifier_should_stop(frame_worker_data->pbi)) {
    av2_decoder_model_verifier_on_recovery_reset(frame_worker_data->pbi);
  }
  check_resync(ctx, frame_worker_data->pbi);

  if (ctx->frame_worker->had_error)
    return update_error_state(ctx, &frame_worker_data->pbi->common.error);

  data2->idx = -1;

  for (int i = 0; i < frame_worker_data->pbi->common.seq_params.ref_frames; ++i)
    if (cm->ref_frame_map[i] == cm->cur_frame) data2->idx = i;
  data2->buf = data;
  return res;
}
#endif

static void set_last_frame_unit(struct AV2Decoder *pbi) {
  for (int obu_idx = 0; obu_idx < pbi->num_obus_with_frame_unit; obu_idx++) {
    int xId = pbi->obu_list[obu_idx].xlayer_id;
    if (pbi->obu_list[obu_idx].is_vcl == 1 &&
        pbi->obu_list[obu_idx].first_tile_group == 1) {
      if (pbi->obu_list[obu_idx].showable_frame == 0 &&
          pbi->last_frame_unit[xId].showable_frame == 1) {
        pbi->last_displayable_frame_unit[xId] = pbi->last_frame_unit[xId];
      }
      pbi->last_frame_unit[xId] = pbi->obu_list[obu_idx];
    } else if (pbi->obu_list[obu_idx].is_vcl == 1) {
      // pbi->obu_list[obu_idx].first_tile_group is not decoded when the layer
      // is dropped. last_frame_unit is set even when the obu is dropped
      pbi->last_frame_unit[xId] = pbi->obu_list[obu_idx];
    }
  }
}

static void bitreader_set_failed(void *data, avm_codec_err_t error,
                                 const char *detail) {
  bool *failed = (bool *)data;
  (void)error;
  (void)detail;
  *failed = true;
}

// This function checks the size of one frame unit
// data(globalHLS+localHLS+SH+(CI+MFH+QM+FGM+BRT+MT)+(tilegroup+...+tilegroup)+MT+PADDING)
// and returns the size. It counts number of obus in this frame unit data. It
// gets xlayer_id, mlayer_id, tlayer_id of this frame unit data. It checks which
// obu_types are present in this frame unit data :
// pbi->obus_in_frame_unit_data[tlayer_id][mlayer_id][obu_type]=1
//
static size_t check_frame_unit_data(struct AV2Decoder *pbi, const uint8_t *data,
                                    size_t data_sz, int *xlayer_id,
                                    int *mlayer_id, int *tlayer_id) {
  for (int tid = 0; tid < MAX_NUM_TLAYERS; tid++)
    for (int mid = 0; mid < MAX_NUM_MLAYERS; mid++)
      for (int type = 0; type < NUM_OBU_TYPES; type++)
        pbi->obus_in_frame_unit_data[tid][mid][type] = false;

  pbi->glcr_obu_in_frame_unit = false;
  pbi->prescan_glcr_will_activate = false;
  avm_codec_err_t res = AVM_CODEC_OK;
  pbi->num_obus_with_frame_unit = 0;
  const uint8_t *data_read = data;
  size_t bytes_available = data_sz;
  ObuHeader obu_header;
  bool vcl_found = false;  // Track if we've found any VCL OBU

  // Temporary tracking for CMVS-end activation check.
  // Sequence headers: seq_lcr_id per [xlayer][seq_header_id], -1 = not seen.
  int prescan_sh_lcr[MAX_NUM_XLAYERS][MAX_SEQ_NUM];
  memset(prescan_sh_lcr, -1, sizeof(prescan_sh_lcr));
  // MFH: mfh_seq_header_id per mfh_id, -1 = not seen.
  int prescan_mfh_sh[MAX_MFH_NUM];
  memset(prescan_mfh_sh, -1, sizeof(prescan_mfh_sh));
  // New global LCRs in this frame unit (indexed by
  // lcr_global_config_record_id).
  bool prescan_new_glcr[MAX_NUM_LCR];
  memset(prescan_new_glcr, 0, sizeof(prescan_new_glcr));
  // New local LCRs: lcr_global_id per [xlayer][lcr_local_id], -1 = not seen.
  int prescan_new_local_lcr[MAX_NUM_XLAYERS][MAX_NUM_LCR];
  memset(prescan_new_local_lcr, -1, sizeof(prescan_new_local_lcr));

  // Initialize output layer IDs to invalid values
  *xlayer_id = -1;
  *mlayer_id = -1;
  *tlayer_id = -1;

  while (bytes_available > 0) {
    size_t payload_size = 0;
    size_t bytes_read = 0;
    res = avm_read_obu_header_and_size(data_read, bytes_available, &obu_header,
                                       &payload_size, &bytes_read);

    if (res != AVM_CODEC_OK) return 0;
    if (bytes_available - bytes_read < payload_size) {
      return 0;
    }

    bool is_vcl = is_single_tile_vcl_obu(obu_header.type) ||
                  is_multi_tile_vcl_obu(obu_header.type);
    if (is_vcl) {
      if (payload_size < 1) return 0;
      // Check if this VCL OBU starts a new tile group (picture unit)
      uint8_t first_byte_payload = data_read[bytes_read];
      bool is_first_tile = is_single_tile_vcl_obu(obu_header.type)
                               ? true
                               : ((first_byte_payload & 128) >> 7);
      // If this is a first_tile_group and we already saw a VCL OBU,
      // this marks the start of a NEW picture unit
      if (is_first_tile && vcl_found) {
        // Boundary detected! Return WITHOUT including this OBU
        return data_read - data;
      }
      // This VCL OBU is part of the current picture unit
      vcl_found = true;
      // Capture layer IDs from the FIRST VCL OBU (the picture unit's layer)
      if (*mlayer_id == -1) {  // Only set once, from first VCL OBU
        *mlayer_id = obu_header.obu_mlayer_id;
        *tlayer_id = obu_header.obu_tlayer_id;
        *xlayer_id = obu_header.obu_xlayer_id;
      }
    } else {
      // Check if this non-VCL OBU appears after a VCL OBU
      if (vcl_found) {
        // Special case: Temporal delimiter after VCL always starts new TU
        if (obu_header.type == OBU_TEMPORAL_DELIMITER) {
          // Boundary detected! Return WITHOUT including this TD
          return data_read - data;
        }

        // Determine if this is suffix metadata/padding (part of current frame
        // unit) or prefix HLS (start of next frame unit)
        bool is_suffix_or_padding = false;

        // OBU_PADDING is always allowed after VCL
        if (obu_header.type == OBU_PADDING) {
          is_suffix_or_padding = true;
        }

        // OBU_METADATA_SHORT and OBU_METADATA_GROUP can be suffix (part of
        // picture unit) Read the metadata_is_suffix flag from the first bit of
        // the payload
        if (obu_header.type == OBU_METADATA_SHORT ||
            obu_header.type == OBU_METADATA_GROUP) {
          if (payload_size < 1) return 0;
          uint8_t first_payload_byte = data_read[bytes_read];
          bool metadata_is_suffix = (first_payload_byte & 0x80) >> 7;

          if (metadata_is_suffix) {
            is_suffix_or_padding = true;
          }
        }

        // If it's not suffix/padding, it's a prefix HLS for next picture unit
        if (!is_suffix_or_padding) {
          // Boundary detected! Return WITHOUT including this HLS OBU
          return data_read - data;
        }
      }
    }
    // update the state
    pbi->num_obus_with_frame_unit++;
    // Record this OBU's presence using its own layer IDs
    pbi->obus_in_frame_unit_data[obu_header.obu_tlayer_id]
                                [obu_header.obu_mlayer_id][obu_header.type] =
        true;
    // Detect Global LCR (xlayer_id == GLOBAL_XLAYER_ID) so the multistream
    // reset logic can check it in the same temporal domain as
    // obus_in_frame_unit_data.
    if (obu_header.type == OBU_LAYER_CONFIGURATION_RECORD &&
        obu_header.obu_xlayer_id == GLOBAL_XLAYER_ID) {
      pbi->glcr_obu_in_frame_unit = true;
    }

    // --- Scan-ahead for CMVS-end activation check ---
    // Track sequence headers, MFH, LCR OBUs, and frame headers so the
    // CMVS-end check can determine global LCR activation before decode.

    // Sequence header: extract seq_header_id and seq_lcr_id.
    if (obu_header.type == OBU_SEQUENCE_HEADER) {
      bool failed = false;
      struct avm_read_bit_buffer rb = { data_read + bytes_read,
                                        data_read + bytes_read + payload_size,
                                        0, &failed, bitreader_set_failed };
      uint32_t sh_id = avm_rb_read_uvlc(&rb);  // seq_header_id
      if (sh_id < MAX_SEQ_NUM) {
        BITSTREAM_PROFILE profile = av2_read_profile(&rb);
        int sph = avm_rb_read_bit(&rb);  // single_picture_header_flag
        int level = avm_rb_read_literal(&rb, LEVEL_BITS);
        if (level >= SEQ_LEVEL_4_0 && !sph) avm_rb_read_bit(&rb);  // seq_tier
        if (parse_chroma_format_bitdepth(&rb, profile) != AVM_CODEC_OK)
          return 0;
        int lcr_id = sph ? LCR_ID_UNSPECIFIED : avm_rb_read_literal(&rb, 3);
        prescan_sh_lcr[obu_header.obu_xlayer_id][sh_id] = lcr_id;
      }
      if (failed) return 0;
    }

    // Multi-frame header: extract mfh_id and mfh_seq_header_id.
    if (obu_header.type == OBU_MULTI_FRAME_HEADER) {
      bool failed = false;
      struct avm_read_bit_buffer rb = { data_read + bytes_read,
                                        data_read + bytes_read + payload_size,
                                        0, &failed, bitreader_set_failed };
      uint32_t mfh_sh = avm_rb_read_uvlc(&rb);          // mfh_seq_header_id
      uint32_t mfh_id_minus_1 = avm_rb_read_uvlc(&rb);  // mfh_id_minus_1
      if (mfh_id_minus_1 < MAX_MFH_NUM - 1 && mfh_sh < MAX_SEQ_NUM)
        prescan_mfh_sh[mfh_id_minus_1 + 1] = mfh_sh;
      if (failed) return 0;
    }

    // LCR OBU: extract IDs for local and global LCRs.
    if (obu_header.type == OBU_LAYER_CONFIGURATION_RECORD) {
      bool failed = false;
      struct avm_read_bit_buffer rb = { data_read + bytes_read,
                                        data_read + bytes_read + payload_size,
                                        0, &failed, bitreader_set_failed };
      if (obu_header.obu_xlayer_id == GLOBAL_XLAYER_ID) {
        int lcr_id =
            avm_rb_read_literal(&rb, 3);  // lcr_global_config_record_id
        if (lcr_id < MAX_NUM_LCR) prescan_new_glcr[lcr_id] = true;
      } else {
        int g_id = avm_rb_read_literal(&rb, 3);  // lcr_global_id
        int l_id = avm_rb_read_literal(&rb, 3);  // lcr_local_id
        if (l_id < MAX_NUM_LCR)
          prescan_new_local_lcr[obu_header.obu_xlayer_id][l_id] = g_id;
      }
      if (failed) return 0;
    }

    // CLK/OLK frame header: extract seq_header_id and check activation.
    // By OBU ordering, all SH/MFH/LCR OBUs precede the frame header.
    if (obu_header.type == OBU_CLOSED_LOOP_KEY ||
        obu_header.type == OBU_OPEN_LOOP_KEY) {
      bool failed = false;
      struct avm_read_bit_buffer rb = { data_read + bytes_read,
                                        data_read + bytes_read + payload_size,
                                        0, &failed, bitreader_set_failed };
      avm_rb_read_bit(&rb);                     // is_first_tile_group
      uint32_t mfh_id = avm_rb_read_uvlc(&rb);  // cur_mfh_id (0 = no MFH)
      uint32_t sh_id = UINT32_MAX;
      if (mfh_id == 0) {
        sh_id = avm_rb_read_uvlc(&rb);  // seq_header_id_in_frame_header
      } else if (mfh_id < MAX_MFH_NUM) {
        sh_id = prescan_mfh_sh[mfh_id] >= 0
                    ? (uint32_t)prescan_mfh_sh[mfh_id]
                    : (pbi->common.mfh_valid[mfh_id]
                           ? (uint32_t)pbi->common.mfh_params[mfh_id]
                                 .mfh_seq_header_id
                           : UINT32_MAX);
      }

      if (sh_id < MAX_SEQ_NUM) {
        int xl = obu_header.obu_xlayer_id;
        // Get seq_lcr_id from this frame unit's SH or previously parsed SH.
        int seq_lcr_id = prescan_sh_lcr[xl][sh_id] >= 0
                             ? prescan_sh_lcr[xl][sh_id]
                             : (pbi->seq_list[xl][sh_id].seq_header_id != -1
                                    ? pbi->seq_list[xl][sh_id].seq_lcr_id
                                    : LCR_ID_UNSPECIFIED);

        if (seq_lcr_id != LCR_ID_UNSPECIFIED && seq_lcr_id < MAX_NUM_LCR) {
          // Replicate find_active_lcr: check local LCRs first, then global.
          bool local_found = false;
          int local_global_id = -1;
          if (xl < GLOBAL_XLAYER_ID) {
            // New local LCR from this frame unit
            if (prescan_new_local_lcr[xl][seq_lcr_id] >= 0) {
              local_found = true;
              local_global_id = prescan_new_local_lcr[xl][seq_lcr_id];
            }
            // Existing local LCRs from previous TUs
            if (!local_found) {
              for (int i = 0; i < MAX_NUM_LCR; i++) {
                LayerConfigurationRecord *c = &pbi->lcr_list[xl][i];
                if (c->valid && !c->is_global &&
                    c->local_lcr.lcr_local_id == seq_lcr_id) {
                  local_found = true;
                  local_global_id = c->local_lcr.lcr_global_id;
                  break;
                }
              }
            }
          }

          if (local_found) {
            // Global LCR activated via local LCR's lcr_global_id
            if (local_global_id > LCR_ID_UNSPECIFIED &&
                local_global_id < MAX_NUM_LCR) {
              if (prescan_new_glcr[local_global_id] ||
                  (pbi->lcr_list[GLOBAL_XLAYER_ID][local_global_id].valid &&
                   pbi->lcr_list[GLOBAL_XLAYER_ID][local_global_id]
                       .is_global)) {
                pbi->prescan_glcr_will_activate = true;
              }
            }
          } else {
            // No local LCR; check global LCR directly
            if (prescan_new_glcr[seq_lcr_id] ||
                (pbi->lcr_list[GLOBAL_XLAYER_ID][seq_lcr_id].valid &&
                 pbi->lcr_list[GLOBAL_XLAYER_ID][seq_lcr_id].is_global)) {
              pbi->prescan_glcr_will_activate = true;
            }
          }
        }
      }
      if (failed) return 0;
    }

    // Advance to next OBU
    data_read += bytes_read + payload_size;
    bytes_available -= bytes_read + payload_size;
  }

  if (!vcl_found) return 0;
  // one frame unit in this data
  return data_sz;
}

// If the decoder starts decoding from the middle of the bitstream,
// unwanted obus MUST BE already discarded up to the random access point in
// read_frame(). decoder_decode() drops only leading frames. If the decoder
// drops layers or extracts layers, that happens before decoder_decode()
// At this point, all the neccessary out-of-band obus MUST BE included in data.
// "data" fed here is complete. From this point, all the neccessary obus are
// present, every layers are decoded only leading frames are dropped.
// random accessibility and validity of bitstream are not checked here.
static avm_codec_err_t decoder_decode(avm_codec_alg_priv_t *ctx,
                                      const uint8_t *data, size_t data_sz,
                                      void *user_priv) {
  avm_codec_err_t res = AVM_CODEC_OK;

#if CONFIG_INSPECTION
  if (user_priv != 0) {
    if (data != NULL && data_sz != 0) {
      ctx->compressed_input_started = 1;
      if (ctx->decoder_model_fatal_latched) {
        set_error_detail(ctx, "Decoder model conformance violation");
        return AVM_CODEC_UNSUP_BITSTREAM;
      }
    }
    res = decoder_inspect(ctx, data, data_sz, user_priv);
    if (ctx->frame_worker != NULL) {
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)ctx->frame_worker->data1;
      AV2Decoder *const pbi = frame_worker_data->pbi;
      if (av2_decoder_model_verifier_should_stop(pbi)) {
        av2_decoder_model_verifier_finish(pbi);
        ctx->decoder_model_fatal_latched = 1;
        set_error_detail(ctx, "Decoder model conformance violation");
        return AVM_CODEC_UNSUP_BITSTREAM;
      }
    }
    return res;
  }
#endif

  // Release any pending output frames from the previous decoder_decode call.
  // We need to do this even if the decoder is being flushed or the input
  // arguments are invalid.
  if (ctx->frame_worker) {
    BufferPool *const pool = ctx->buffer_pool;
    lock_buffer_pool(pool);
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    struct AV2Decoder *pbi = frame_worker_data->pbi;
    if (ctx->enable_subgop_stats)
      memset(&pbi->subgop_stats, 0, sizeof(pbi->subgop_stats));
    for (size_t j = 0; j < pbi->num_output_frames; j++) {
      decrease_ref_count(pbi->output_frames[j], pool);
    }
    pbi->num_output_frames = 0;
    ctx->last_show_frame = NULL;
    unlock_buffer_pool(pool);
    for (size_t j = 0; j < ctx->num_grain_image_frame_buffers; j++) {
      pool->release_fb_cb(pool->cb_priv, &ctx->grain_image_frame_buffers[j]);
      ctx->grain_image_frame_buffers[j].data = NULL;
      ctx->grain_image_frame_buffers[j].size = 0;
      ctx->grain_image_frame_buffers[j].priv = NULL;
    }
    ctx->num_grain_image_frame_buffers = 0;
    // Output any frames in the buffer
    // that have implicit_output_picture == 1 but have not yet been output. This
    // is useful when OBUs are lost due to channel errors or removed for
    // temporal scalability.
    if (data == NULL && data_sz == 0) {
      AV2_COMMON *const cm = &pbi->common;
      if (!av2_ci_temporal_unit_complete(pbi)) {
        set_error_detail(ctx,
                         "Content interpretation changed without a key frame");
        return AVM_CODEC_CORRUPT_FRAME;
      }
      av2_decoder_model_verifier_before_final_output(pbi, UINT64_MAX, true);
      if (av2_decoder_model_verifier_should_stop(pbi)) {
        av2_decoder_model_verifier_finish(pbi);
        ctx->decoder_model_fatal_latched = 1;
        set_error_detail(ctx, "Decoder model conformance violation");
        return AVM_CODEC_UNSUP_BITSTREAM;
      }
      avm_codec_err_t err = flush_all_xlayer_frames(pbi, cm, false);
      if (pbi->decoder_model_verifier != NULL ||
          pbi->decoder_model_verifier_allocation_failed) {
        av2_decoder_model_verifier_finish(pbi);
      }
      if (av2_decoder_model_verifier_should_stop(pbi)) {
        ctx->decoder_model_fatal_latched = 1;
        set_error_detail(ctx, "Decoder model conformance violation");
        return AVM_CODEC_UNSUP_BITSTREAM;
      }

      bool global_lcr_present = false;
      bool local_lcr_present = false;
      for (int j = 0; j < MAX_NUM_LCR; j++) {
        if (pbi->lcr_list[GLOBAL_XLAYER_ID][j].valid) global_lcr_present = true;
      }
      for (int i = 0; i < GLOBAL_XLAYER_ID && !local_lcr_present; i++) {
        for (int j = 0; j < MAX_NUM_LCR; j++) {
          if (pbi->lcr_list[i][j].valid) {
            local_lcr_present = true;
            break;
          }
        }
      }

      if (!conformance_check_msdo_lcr(pbi, global_lcr_present,
                                      local_lcr_present)) {
        return AVM_CODEC_UNSUP_BITSTREAM;
      }
      return err;
    }
  }

  /* Sanity checks */
  /* NULL data ptr allowed if data_sz is 0 too */
  if (data == NULL && data_sz == 0) {
    ctx->flushed = 1;
    return AVM_CODEC_OK;
  }
  if (data == NULL || data_sz == 0) return AVM_CODEC_INVALID_PARAM;

  ctx->compressed_input_started = 1;
  if (ctx->decoder_model_fatal_latched) {
    set_error_detail(ctx, "Decoder model conformance violation");
    return AVM_CODEC_UNSUP_BITSTREAM;
  }

  // Reset flushed when receiving a valid frame.
  ctx->flushed = 0;

  // Initialize the decoder worker on the first frame.
  if (ctx->frame_worker == NULL) {
    res = init_decoder(ctx);
    if (res != AVM_CODEC_OK) return res;
  }

#if CONFIG_INSPECTION
  FrameWorkerData *const frame_worker_data =
      (FrameWorkerData *)ctx->frame_worker->data1;
  frame_worker_data->pbi->inspect_cb = ctx->inspect_cb;
  frame_worker_data->pbi->inspect_sb_cb = ctx->inspect_sb_cb;
  frame_worker_data->pbi->inspect_tip_cb = ctx->inspect_tip_cb;
  frame_worker_data->pbi->inspect_ctx = ctx->inspect_ctx;
#endif

  const uint8_t *data_start = data;
  const uint8_t *data_end = data + data_sz;

#if !CONFIG_INSPECTION
  AVxWorker *const worker = ctx->frame_worker;
  FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
#endif  // !CONFIG_INSPECTION

  // When this function (avm_codec_decode()) is invoked at the encoder as a test
  // decoder, the input to this function (data) may contain more than one
  // frame_unit(for example, doh16,8,4,3,2,1). Therefore, "data" is analyzed and
  // loop with while() to make the test decoder in the encoder works same as a
  // standalone decoder.
  struct AV2Decoder *pbi = frame_worker_data->pbi;
  bool ra_counted_in_tu = false;
  while (data_start < data_end) {
    int xlayer_id = -1;
    int mlayer_id = -1;  // vcl obu's mlayer_id
    int tlayer_id = -1;
    size_t frame_unit_size =
        check_frame_unit_data(pbi, data_start, data_end - data_start,
                              &xlayer_id, &mlayer_id, &tlayer_id);
    if (frame_unit_size == 0 || frame_unit_size == SIZE_MAX) {
      return AVM_CODEC_ERROR;
    }

    const bool has_td =
        pbi->obus_in_frame_unit_data[0][0][OBU_TEMPORAL_DELIMITER];

    if (has_td) {
      pbi->last_decoded_xlayer_id = -1;
      ra_counted_in_tu = false;
    }

    const bool has_key_obu =
        pbi->obus_in_frame_unit_data[tlayer_id][mlayer_id]
                                    [OBU_CLOSED_LOOP_KEY] ||
        pbi->obus_in_frame_unit_data[tlayer_id][mlayer_id][OBU_OPEN_LOOP_KEY] ||
        pbi->obus_in_frame_unit_data[tlayer_id][mlayer_id][OBU_RAS_FRAME];
    const bool has_nonclk_key_obu =
        has_key_obu && !pbi->obus_in_frame_unit_data[tlayer_id][mlayer_id]
                                                    [OBU_CLOSED_LOOP_KEY];

    pbi->current_mlayer_id = mlayer_id;
    pbi->current_tlayer_id = tlayer_id;

    // droping leading obus if neccessary
    // pbi->random_accessed is set when random_access_point_count reaches
    // random_access_point_index
    const bool has_leading_frame =
        pbi->obus_in_frame_unit_data[tlayer_id][mlayer_id]
                                    [OBU_LEADING_TILE_GROUP] ||
        pbi->obus_in_frame_unit_data[tlayer_id][mlayer_id][OBU_LEADING_SEF] ||
        pbi->obus_in_frame_unit_data[tlayer_id][mlayer_id][OBU_LEADING_TIP];

    const bool is_target_rap =
        (pbi->random_access_point_count - 1 == pbi->random_access_point_index);

    if (pbi->random_accessed && has_leading_frame && is_target_rap) {
      data_start += frame_unit_size;
      continue;
    } else if (pbi->random_accessed && has_td && !has_leading_frame) {
      // This is the start of the first non-leading frame TU after RA
      pbi->random_accessed = false;
    }

    // Count random access points and derive random_accessed (0-based).
    // This runs after the reset logic above so that random_accessed
    // persists from the key OBU into subsequent frame units.
    if (has_key_obu && !ra_counted_in_tu) {
      ra_counted_in_tu = true;
      if (has_nonclk_key_obu &&
          pbi->random_access_point_count == pbi->random_access_point_index) {
        pbi->random_accessed = true;
      }
      pbi->random_access_point_count++;
    }

    // Skip all frame units before the target random access point
    if (pbi->random_access_point_index > 0 &&
        pbi->random_access_point_count <= pbi->random_access_point_index) {
      data_start += frame_unit_size;
      continue;
    }

    // A random access point (the TD plus a key OBU, as for the checks above)
    // starts a new coded video sequence, and the HLS OBUs it needs are resent in
    // the same temporal unit. Forget the global atlases of the previous
    // sequence, so AV2D_GET_ATLAS_INFO only reports atlases received since the
    // last random access point. Local atlases follow the random access points
    // of their own extended layer and are kept.
    if (has_td && has_key_obu) {
      for (int a = 0; a < MAX_NUM_ATLAS_SEG_ID; a++)
        pbi->atlas_list[GLOBAL_XLAYER_ID][a].valid = 0;
      pbi->atlas_counter[GLOBAL_XLAYER_ID] = 0;
    }

    // Reset last_frame_unit and last_displayable_frame_unit for this xlayer
    // when a keyframe is present in a TU (identified by the TD). In a combined
    // TU the TD is only in the first frame unit, so last_decoded_xlayer_id
    // tracks xlayer changes across calls to detect combined TU boundaries.
    if (pbi->last_decoded_xlayer_id != xlayer_id && has_key_obu &&
        xlayer_id >= 0) {
      memset(&pbi->last_frame_unit[xlayer_id], -1,
             sizeof(pbi->last_frame_unit[xlayer_id]));
      memset(&pbi->last_displayable_frame_unit[xlayer_id], -1,
             sizeof(pbi->last_displayable_frame_unit[xlayer_id]));
    }
    pbi->last_decoded_xlayer_id = xlayer_id;
    int num_obu_here = frame_worker_data->pbi->num_obus_with_frame_unit;
    pbi->obu_list = (obu_info *)malloc(sizeof(obu_info) * num_obu_here);
    for (int obu_idx = 0; obu_idx < num_obu_here; obu_idx++) {
      memset(&pbi->obu_list[obu_idx], -1, sizeof(obu_info));
      pbi->obu_list[obu_idx].xlayer_id = xlayer_id;
      pbi->obu_list[obu_idx].mlayer_id = mlayer_id;
      pbi->obu_list[obu_idx].tlayer_id = tlayer_id;
    }

    for (int i = 0; i < MAX_NUM_MLAYERS; i++)
      pbi->num_displayable_frame_unit[i] = 0;

    // Decode in serial mode.

    // This boundary is established by the raw pre-scan, before Annex F can
    // remove a frame unit. It therefore remains unique even when consecutive
    // source frames are not decoded.
    if (pbi->decoder_model_verifier != NULL) {
      av2_decoder_model_verifier_on_source_frame_unit_start(
          pbi, xlayer_id, mlayer_id, tlayer_id);
    }

    res = decode_one(ctx, &data_start, frame_unit_size, user_priv);

    if (res == AVM_CODEC_OK) set_last_frame_unit(pbi);
    free(pbi->obu_list);
    pbi->obu_list = NULL;
    pbi->num_obus_with_frame_unit = 0;

    if (av2_decoder_model_verifier_should_stop(pbi)) {
      av2_decoder_model_verifier_finish(pbi);
      ctx->decoder_model_fatal_latched = 1;
      set_error_detail(ctx, "Decoder model conformance violation");
      return AVM_CODEC_UNSUP_BITSTREAM;
    }
    if (res != AVM_CODEC_OK) return res;
  }

  if (data_start != data_end) {
    return AVM_CODEC_ERROR;
  }
  return res;
}

typedef struct {
  BufferPool *pool;
  avm_codec_frame_buffer_t *fb;
} AllocCbParam;

static void *AllocWithGetFrameBufferCb(void *priv, size_t size) {
  AllocCbParam *param = (AllocCbParam *)priv;
  if (param->pool->get_fb_cb(param->pool->cb_priv, size, param->fb) < 0)
    return NULL;
  if (param->fb->data == NULL || param->fb->size < size) return NULL;
  return param->fb->data;
}

// If grain_params->apply_grain is false, returns img. Otherwise, adds film
// grain to img, saves the result in grain_img, and returns grain_img.
static avm_image_t *add_grain_if_needed(avm_codec_alg_priv_t *ctx,
                                        avm_image_t *img,
                                        avm_image_t *grain_img,
                                        avm_film_grain_t *grain_params) {
  if (!grain_params->apply_grain) return img;

  const int w_even = ALIGN_POWER_OF_TWO(img->d_w, 1);
  const int h_even = ALIGN_POWER_OF_TWO(img->d_h, 1);

  BufferPool *const pool = ctx->buffer_pool;
  avm_codec_frame_buffer_t *fb =
      &ctx->grain_image_frame_buffers[ctx->num_grain_image_frame_buffers];
  AllocCbParam param;
  param.pool = pool;
  param.fb = fb;
  if (!avm_img_alloc_with_cb(grain_img, img->fmt, w_even, h_even, 16,
                             AllocWithGetFrameBufferCb, &param)) {
    return NULL;
  }

  grain_img->user_priv = img->user_priv;
  grain_img->fb_priv = fb->priv;
  avm_img_remove_metadata(grain_img);
  grain_img->metadata = img->metadata;
  grain_img->tlayer_id = img->tlayer_id;
  grain_img->mlayer_id = img->mlayer_id;
  grain_img->xlayer_id = img->xlayer_id;
  grain_img->stream_id = img->stream_id;
  grain_img->display_order_hint = img->display_order_hint;
  img->metadata = NULL;
  if (av2_add_film_grain(grain_params, img, grain_img)) {
    pool->release_fb_cb(pool->cb_priv, fb);
    return NULL;
  }

  ctx->num_grain_image_frame_buffers++;
  return grain_img;
}

// Copies and clears the metadata from AV2Decoder.
static void move_decoder_metadata_to_img(AV2Decoder *pbi, avm_image_t *img) {
  if (pbi->metadata && img) {
    assert(!img->metadata);
    img->metadata = pbi->metadata;
    pbi->metadata = NULL;
  }
}

static void copy_frame_hash_metadata_to_img(
    avm_image_t *img, RefCntBuffer *const output_frame_buf) {
  // Note that `av2_num_planes()` may return an obsolete value if stream
  // switches to/from monochrome. So we use `monochrome` flag from
  // `output_frame_buf` to determine the number of planes.
  const int num_planes = output_frame_buf->buf.monochrome ? 1 : 3;
  if (!output_frame_buf || !img) return;

  if (output_frame_buf->raw_frame_hash.is_present) {
    FrameHash *raw = &output_frame_buf->raw_frame_hash;
    const int sz = 1 + (raw->per_plane ? num_planes * 16 : 16);
    avm_img_add_metadata(img, OBU_METADATA_TYPE_DECODED_FRAME_HASH,
                         (uint8_t *)raw, sz, AVM_MIF_ANY_FRAME);
  }
  if (output_frame_buf->grain_frame_hash.is_present) {
    FrameHash *grain = &output_frame_buf->grain_frame_hash;
    const int sz = 1 + (grain->per_plane ? num_planes * 16 : 16);
    avm_img_add_metadata(img, OBU_METADATA_TYPE_DECODED_FRAME_HASH,
                         (uint8_t *)grain, sz, AVM_MIF_ANY_FRAME);
  }
}

static avm_image_t *decoder_get_frame_(avm_codec_alg_priv_t *ctx,
                                       avm_codec_iter_t *iter,
                                       int update_iter) {
  avm_image_t *img = NULL;

  if (!iter) {
    return NULL;
  }

  // To avoid having to allocate any extra storage, treat 'iter' as
  // simply a pointer to an integer index
  uintptr_t *index = (uintptr_t *)iter;

  if (ctx->frame_worker != NULL) {
    const AVxWorkerInterface *const winterface = avm_get_worker_interface();
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    AV2Decoder *const pbi = frame_worker_data->pbi;
    // Wait for the frame from worker thread.
    if (winterface->sync(worker)) {
      // Check if worker has received any frames.
      if (frame_worker_data->received_frame == 1) {
        frame_worker_data->received_frame = 0;
        check_resync(ctx, frame_worker_data->pbi);
      }
      YV12_BUFFER_CONFIG *sd;
      avm_film_grain_t *grain_params;
      if (av2_get_raw_frame(frame_worker_data->pbi, *index, &sd,
                            &grain_params) == 0) {
        RefCntBuffer *const output_frame_buf = pbi->output_frames[*index];
        ctx->last_show_frame = output_frame_buf;
        if (ctx->need_resync) return NULL;
        avm_img_remove_metadata(&ctx->img);
        yuvconfig2image(&ctx->img, sd, frame_worker_data->user_priv);
        move_decoder_metadata_to_img(pbi, &ctx->img);
        copy_frame_hash_metadata_to_img(&ctx->img, output_frame_buf);

        ctx->img.fb_priv = output_frame_buf->raw_frame_buffer.priv;
        img = &ctx->img;
        img->tlayer_id = output_frame_buf->tlayer_id;
        img->mlayer_id = output_frame_buf->mlayer_id;
        img->xlayer_id = output_frame_buf->xlayer_id;
        img->stream_id = output_frame_buf->stream_id;
        img->display_order_hint = output_frame_buf->display_order_hint;

        if (pbi->skip_film_grain) grain_params->apply_grain = 0;
        avm_image_t *res =
            add_grain_if_needed(ctx, img, &ctx->image_with_grain, grain_params);
        if (!res) {
          avm_internal_error(&pbi->common.error, AVM_CODEC_CORRUPT_FRAME,
                             "Grain systhesis failed\n");
        }
        if (update_iter)
          *index += 1;  // Advance the iterator to point to the next image
        return res;
      }
    } else {
      // Decoding failed. Release the worker thread.
      frame_worker_data->received_frame = 0;
      ctx->need_resync = 1;
      if (ctx->flushed != 1) return NULL;
    }
  }
  return NULL;
}

static avm_image_t *decoder_get_frame(avm_codec_alg_priv_t *ctx,
                                      avm_codec_iter_t *iter) {
  return decoder_get_frame_(ctx, iter, 1);
}

static avm_image_t *decoder_peek_frame(avm_codec_alg_priv_t *ctx,
                                       avm_codec_iter_t *iter) {
  return decoder_get_frame_(ctx, iter, 0);
}

static avm_codec_err_t decoder_set_fb_fn(
    avm_codec_alg_priv_t *ctx, avm_get_frame_buffer_cb_fn_t cb_get,
    avm_release_frame_buffer_cb_fn_t cb_release, void *cb_priv) {
  if (cb_get == NULL || cb_release == NULL) {
    return AVM_CODEC_INVALID_PARAM;
  } else if (ctx->frame_worker == NULL) {
    // If the decoder has already been initialized, do not accept changes to
    // the frame buffer functions.
    ctx->get_ext_fb_cb = cb_get;
    ctx->release_ext_fb_cb = cb_release;
    ctx->ext_priv = cb_priv;
    return AVM_CODEC_OK;
  }

  return AVM_CODEC_ERROR;
}

static avm_codec_err_t ctrl_set_reference(avm_codec_alg_priv_t *ctx,
                                          va_list args) {
  av2_ref_frame_t *const data = va_arg(args, av2_ref_frame_t *);

  if (data) {
    // Must be declared as `volatile` due to the `setjmp` call below.
    avm_image_t *volatile hbd_img = NULL;
    av2_ref_frame_t *const frame = data;
    YV12_BUFFER_CONFIG sd;
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    if (!(frame->img.fmt & AVM_IMG_FMT_HIGHBITDEPTH)) {
      if (frame->use_external_ref) return AVM_CODEC_INVALID_PARAM;
      hbd_img = avm_img_alloc(NULL, frame->img.fmt | AVM_IMG_FMT_HIGHBITDEPTH,
                              frame->img.w, frame->img.h, 32);
      if (!hbd_img) return AVM_CODEC_MEM_ERROR;
      image2yuvconfig_upshift(hbd_img, &frame->img, &sd);
    } else {
      image2yuvconfig(&frame->img, &sd);
    }
    avm_codec_err_t res = AVM_CODEC_OK;
    struct avm_internal_error_info *const error =
        &frame_worker_data->pbi->common.error;
    if (setjmp(error->jmp)) {
      res = error->error_code;
    } else {
      error->setjmp = 1;
      res = av2_set_reference_dec(&frame_worker_data->pbi->common, frame->idx,
                                  frame->use_external_ref, &sd);
    }
    error->setjmp = 0;
    avm_img_free(hbd_img);
    return res;
  } else {
    return AVM_CODEC_INVALID_PARAM;
  }
}

static avm_codec_err_t ctrl_copy_reference(avm_codec_alg_priv_t *ctx,
                                           va_list args) {
  const av2_ref_frame_t *const frame = va_arg(args, av2_ref_frame_t *);
  if (frame) {
    YV12_BUFFER_CONFIG sd;
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    if (!(frame->img.fmt & AVM_IMG_FMT_HIGHBITDEPTH)) {
      set_error_detail(ctx, "Incorrect buffer bitdepth");
      return AVM_CODEC_INVALID_PARAM;
    }
    image2yuvconfig(&frame->img, &sd);
    avm_codec_err_t res = AVM_CODEC_OK;
    struct avm_internal_error_info *const error =
        &frame_worker_data->pbi->common.error;
    if (setjmp(error->jmp)) {
      error->setjmp = 0;
      return error->error_code;
    }
    error->setjmp = 1;
    res = av2_copy_reference_dec(frame_worker_data->pbi, frame->idx, &sd);
    error->setjmp = 0;
    return res;
  } else {
    return AVM_CODEC_INVALID_PARAM;
  }
}

static avm_codec_err_t ctrl_get_reference(avm_codec_alg_priv_t *ctx,
                                          va_list args) {
  av2_ref_frame_t *data = va_arg(args, av2_ref_frame_t *);
  if (data) {
    YV12_BUFFER_CONFIG *fb;
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    fb = get_ref_frame(&frame_worker_data->pbi->common, data->idx);
    if (fb == NULL) return AVM_CODEC_ERROR;
    yuvconfig2image(&data->img, fb, NULL);
    return AVM_CODEC_OK;
  } else {
    return AVM_CODEC_INVALID_PARAM;
  }
}

static avm_codec_err_t ctrl_get_new_frame_image(avm_codec_alg_priv_t *ctx,
                                                va_list args) {
  avm_image_t *new_img = va_arg(args, avm_image_t *);
  if (new_img) {
    YV12_BUFFER_CONFIG new_frame;
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    if (av2_get_frame_to_show(frame_worker_data->pbi, &new_frame) == 0) {
      yuvconfig2image(new_img, &new_frame, NULL);
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  } else {
    return AVM_CODEC_INVALID_PARAM;
  }
}

static avm_codec_err_t ctrl_copy_new_frame_image(avm_codec_alg_priv_t *ctx,
                                                 va_list args) {
  avm_image_t *img = va_arg(args, avm_image_t *);
  if (img) {
    YV12_BUFFER_CONFIG new_frame;
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;

    if (av2_get_frame_to_show(frame_worker_data->pbi, &new_frame) == 0) {
      YV12_BUFFER_CONFIG sd;
      if (!(img->fmt & AVM_IMG_FMT_HIGHBITDEPTH)) {
        set_error_detail(ctx, "Incorrect buffer bitdepth");
        return AVM_CODEC_INVALID_PARAM;
      }
      image2yuvconfig(img, &sd);
      return av2_copy_new_frame_dec(&frame_worker_data->pbi->common, &new_frame,
                                    &sd);
    } else {
      return AVM_CODEC_ERROR;
    }
  } else {
    return AVM_CODEC_INVALID_PARAM;
  }
}

static avm_codec_err_t ctrl_incr_output_frames_offset(avm_codec_alg_priv_t *ctx,
                                                      va_list args) {
  int incr = va_arg(args, int);
  ((FrameWorkerData *)ctx->frame_worker->data1)->pbi->output_frames_offset +=
      incr;
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_get_last_ref_updates(avm_codec_alg_priv_t *ctx,
                                                 va_list args) {
  int *const update_info = va_arg(args, int *);

  if (update_info) {
    if (ctx->frame_worker) {
      AVxWorker *const worker = ctx->frame_worker;
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      *update_info =
          frame_worker_data->pbi->common.current_frame.refresh_frame_flags;
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }

  return AVM_CODEC_INVALID_PARAM;
}

static avm_codec_err_t ctrl_get_last_quantizer(avm_codec_alg_priv_t *ctx,
                                               va_list args) {
  int *const arg = va_arg(args, int *);
  if (arg == NULL) return AVM_CODEC_INVALID_PARAM;
  *arg = ((FrameWorkerData *)ctx->frame_worker->data1)
             ->pbi->common.quant_params.base_qindex;
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_get_fwd_kf_value(avm_codec_alg_priv_t *ctx,
                                             va_list args) {
  int *const arg = va_arg(args, int *);
  if (arg == NULL) return AVM_CODEC_INVALID_PARAM;
  *arg = ((FrameWorkerData *)ctx->frame_worker->data1)->pbi->is_fwd_kf_present;
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_get_altref_present(avm_codec_alg_priv_t *ctx,
                                               va_list args) {
  int *const arg = va_arg(args, int *);
  if (arg == NULL) return AVM_CODEC_INVALID_PARAM;
  *arg =
      ((FrameWorkerData *)ctx->frame_worker->data1)->pbi->is_arf_frame_present;
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_get_frame_flags(avm_codec_alg_priv_t *ctx,
                                            va_list args) {
  int *const arg = va_arg(args, int *);
  if (arg == NULL) return AVM_CODEC_INVALID_PARAM;
  *arg = 0;

  FRAME_TYPE frame_type;
  int immediate_output_picture;
  int apply_grain;

  if (ctx->last_show_frame != NULL) {
    frame_type = ctx->last_show_frame->frame_type;
    immediate_output_picture = ctx->last_show_frame->immediate_output_picture;
    apply_grain = ctx->last_show_frame->film_grain_params.apply_grain;
  } else {
    const AV2Decoder *pbi = ((FrameWorkerData *)ctx->frame_worker->data1)->pbi;
    frame_type = pbi->common.current_frame.frame_type;
    immediate_output_picture = pbi->common.immediate_output_picture;
    apply_grain = pbi->common.film_grain_params.apply_grain;
  }

  switch (frame_type) {
    case KEY_FRAME:
      *arg |= AVM_FRAME_IS_KEY;
      *arg |= AVM_FRAME_IS_INTRAONLY;
      if (!immediate_output_picture) {
        *arg |= AVM_FRAME_IS_DELAYED_RANDOM_ACCESS_POINT;
      }
      break;
    case INTRA_ONLY_FRAME: *arg |= AVM_FRAME_IS_INTRAONLY; break;
    case S_FRAME: *arg |= AVM_FRAME_IS_SWITCH; break;
  }
  if (apply_grain) {
    *arg |= AVM_FRAME_HAS_FILM_GRAIN_PARAMS;
  }
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_get_tile_info(avm_codec_alg_priv_t *ctx,
                                          va_list args) {
  avm_tile_info *const tile_info = va_arg(args, avm_tile_info *);

  if (tile_info) {
    if (ctx->frame_worker) {
      AVxWorker *const worker = ctx->frame_worker;
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      const AV2Decoder *pbi = frame_worker_data->pbi;
      const CommonTileParams *tiles = &pbi->common.tiles;

      int tile_rows = tiles->rows;
      int tile_cols = tiles->cols;

      if (tiles->uniform_spacing) {
        tile_info->tile_rows = 1 << tiles->log2_rows;
        tile_info->tile_columns = 1 << tiles->log2_cols;
      } else {
        tile_info->tile_rows = tile_rows;
        tile_info->tile_columns = tile_cols;
      }

      for (int tile_col = 1; tile_col <= tile_cols; tile_col++) {
        tile_info->tile_widths[tile_col - 1] =
            tiles->col_start_sb[tile_col] - tiles->col_start_sb[tile_col - 1];
      }

      for (int tile_row = 1; tile_row <= tile_rows; tile_row++) {
        tile_info->tile_heights[tile_row - 1] =
            tiles->row_start_sb[tile_row] - tiles->row_start_sb[tile_row - 1];
      }
      tile_info->num_tile_groups = pbi->num_tile_groups;
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }

  return AVM_CODEC_INVALID_PARAM;
}

static avm_codec_err_t ctrl_get_screen_content_tools_info(
    avm_codec_alg_priv_t *ctx, va_list args) {
  avm_screen_content_tools_info *const sc_info =
      va_arg(args, avm_screen_content_tools_info *);
  if (sc_info) {
    if (ctx->frame_worker) {
      AVxWorker *const worker = ctx->frame_worker;
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      const AV2Decoder *pbi = frame_worker_data->pbi;
      sc_info->allow_screen_content_tools =
          pbi->common.features.allow_screen_content_tools;
      sc_info->allow_intrabc = pbi->common.features.allow_intrabc;
      sc_info->force_integer_mv =
          (int)pbi->common.features.cur_frame_force_integer_mv;
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }
  return AVM_CODEC_INVALID_PARAM;
}

static avm_codec_err_t ctrl_get_still_picture(avm_codec_alg_priv_t *ctx,
                                              va_list args) {
  avm_still_picture_info *const still_picture_info =
      va_arg(args, avm_still_picture_info *);
  if (still_picture_info) {
    if (ctx->frame_worker) {
      AVxWorker *const worker = ctx->frame_worker;
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      const AV2Decoder *pbi = frame_worker_data->pbi;
      still_picture_info->is_still_picture =
          (int)pbi->common.seq_params.still_picture;
      still_picture_info->is_single_picture_header_flag =
          (int)(pbi->common.seq_params.single_picture_header_flag);
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_get_sb_size(avm_codec_alg_priv_t *ctx,
                                        va_list args) {
  avm_superblock_size_t *const sb_size = va_arg(args, avm_superblock_size_t *);
  if (sb_size) {
    if (ctx->frame_worker) {
      AVxWorker *const worker = ctx->frame_worker;
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      const AV2Decoder *pbi = frame_worker_data->pbi;
      if (pbi->common.sb_size == BLOCK_256X256) {
        *sb_size = AVM_SUPERBLOCK_SIZE_256X256;
      } else if (pbi->common.sb_size == BLOCK_128X128) {
        *sb_size = AVM_SUPERBLOCK_SIZE_128X128;
      } else {
        *sb_size = AVM_SUPERBLOCK_SIZE_64X64;
      }
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }
  return AVM_CODEC_INVALID_PARAM;
}

static avm_codec_err_t ctrl_get_show_existing_frame_flag(
    avm_codec_alg_priv_t *ctx, va_list args) {
  int *const arg = va_arg(args, int *);
  if (arg == NULL) return AVM_CODEC_INVALID_PARAM;
  *arg = ((FrameWorkerData *)ctx->frame_worker->data1)
             ->pbi->common.show_existing_frame;
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_get_s_frame_info(avm_codec_alg_priv_t *ctx,
                                             va_list args) {
  avm_s_frame_info *const s_frame_info = va_arg(args, avm_s_frame_info *);
  if (s_frame_info) {
    if (ctx->frame_worker) {
      AVxWorker *const worker = ctx->frame_worker;
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      AV2Decoder *pbi = frame_worker_data->pbi;
      s_frame_info->is_s_frame = pbi->sframe_info.is_s_frame;
      s_frame_info->is_s_frame_at_altref =
          pbi->sframe_info.is_s_frame_at_altref;
      // Reset after getting info.
      pbi->sframe_info.is_s_frame = 0;
      pbi->sframe_info.is_s_frame_at_altref = 0;
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_enable_subgop_stats(avm_codec_alg_priv_t *ctx,
                                                va_list args) {
  const unsigned int arg = va_arg(args, unsigned int);
  ctx->enable_subgop_stats = arg;
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_get_dec_frame_info(avm_codec_alg_priv_t *ctx,
                                               va_list args) {
  SubGOPData *subgop_data = va_arg(args, SubGOPData *);
  if (!ctx->frame_worker) return AVM_CODEC_ERROR;
  const AVxWorker *const worker = ctx->frame_worker;
  FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
  const AV2Decoder *const pbi = frame_worker_data->pbi;
  const SubGOPStatsDec *const subgop_stats = &pbi->subgop_stats;
  SubGOPStepData *subgop_step = subgop_data->step;
  const int stat_count = subgop_stats->stat_count;

  // Collects already decoded out of order frames info along with in-order
  // frame
  subgop_step += subgop_data->step_idx_dec;
  for (int step_idx = 0; step_idx < stat_count; step_idx++) {
    SubGOPStepData *step_data = &subgop_step[step_idx];
    step_data->disp_frame_idx = subgop_stats->disp_frame_idx[step_idx];
    step_data->show_existing_frame =
        subgop_stats->show_existing_frame[step_idx];
    step_data->immediate_output_picture =
        subgop_stats->immediate_output_picture[step_idx];
    step_data->qindex = subgop_stats->qindex[step_idx];
    step_data->refresh_frame_flags =
        subgop_stats->refresh_frame_flags[step_idx];
    for (MV_REFERENCE_FRAME ref_frame = 0;
         ref_frame < frame_worker_data->pbi->common.seq_params.ref_frames;
         ++ref_frame)
      step_data->ref_frame_map[ref_frame] =
          subgop_stats->ref_frame_map[step_idx][ref_frame];
    subgop_data->step_idx_dec++;
  }
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_get_frame_corrupted(avm_codec_alg_priv_t *ctx,
                                                va_list args) {
  int *corrupted = va_arg(args, int *);

  if (corrupted) {
    if (ctx->frame_worker) {
      AVxWorker *const worker = ctx->frame_worker;
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      AV2Decoder *const pbi = frame_worker_data->pbi;
      if (pbi->seen_frame_header && pbi->num_output_frames == 0)
        return AVM_CODEC_ERROR;
      if (ctx->last_show_frame != NULL)
        *corrupted = ctx->last_show_frame->buf.corrupted;
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }

  return AVM_CODEC_INVALID_PARAM;
}

static avm_codec_err_t ctrl_get_frame_size(avm_codec_alg_priv_t *ctx,
                                           va_list args) {
  int *const frame_size = va_arg(args, int *);

  if (frame_size) {
    if (ctx->frame_worker) {
      AVxWorker *const worker = ctx->frame_worker;
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      const AV2_COMMON *const cm = &frame_worker_data->pbi->common;
      frame_size[0] = cm->width;
      frame_size[1] = cm->height;
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }

  return AVM_CODEC_INVALID_PARAM;
}

static avm_codec_err_t ctrl_get_render_size(avm_codec_alg_priv_t *ctx,
                                            va_list args) {
  int *const render_size = va_arg(args, int *);

  if (render_size) {
    if (ctx->frame_worker) {
      AVxWorker *const worker = ctx->frame_worker;
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      const AV2_COMMON *const cm = &frame_worker_data->pbi->common;
      render_size[0] = cm->render_width;
      render_size[1] = cm->render_height;
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }

  return AVM_CODEC_INVALID_PARAM;
}

static avm_codec_err_t ctrl_get_bit_depth(avm_codec_alg_priv_t *ctx,
                                          va_list args) {
  unsigned int *const bit_depth = va_arg(args, unsigned int *);
  AVxWorker *const worker = ctx->frame_worker;

  if (bit_depth) {
    if (worker) {
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      const AV2_COMMON *const cm = &frame_worker_data->pbi->common;
      *bit_depth = cm->seq_params.bit_depth;
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }

  return AVM_CODEC_INVALID_PARAM;
}

static avm_img_fmt_t get_img_format(int subsampling_x, int subsampling_y) {
  avm_img_fmt_t fmt = 0;

  if (subsampling_x == 0 && subsampling_y == 0)
    fmt = AVM_IMG_FMT_I444;
  else if (subsampling_x == 1 && subsampling_y == 0)
    fmt = AVM_IMG_FMT_I422;
  else if (subsampling_x == 1 && subsampling_y == 1)
    fmt = AVM_IMG_FMT_I420;

  fmt |= AVM_IMG_FMT_HIGHBITDEPTH;
  return fmt;
}

static avm_codec_err_t ctrl_get_img_format(avm_codec_alg_priv_t *ctx,
                                           va_list args) {
  avm_img_fmt_t *const img_fmt = va_arg(args, avm_img_fmt_t *);
  AVxWorker *const worker = ctx->frame_worker;

  if (img_fmt) {
    if (worker) {
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      const AV2_COMMON *const cm = &frame_worker_data->pbi->common;

      *img_fmt = get_img_format(cm->seq_params.subsampling_x,
                                cm->seq_params.subsampling_y);
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }

  return AVM_CODEC_INVALID_PARAM;
}

static avm_codec_err_t ctrl_get_tile_size(avm_codec_alg_priv_t *ctx,
                                          va_list args) {
  unsigned int *const tile_size = va_arg(args, unsigned int *);
  AVxWorker *const worker = ctx->frame_worker;

  if (tile_size) {
    if (worker) {
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      const AV2_COMMON *const cm = &frame_worker_data->pbi->common;
      int tile_width, tile_height;
      av2_get_uniform_tile_size(cm, &tile_width, &tile_height);
      *tile_size = ((tile_width * MI_SIZE) << 16) + tile_height * MI_SIZE;
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }
  return AVM_CODEC_INVALID_PARAM;
}

static avm_codec_err_t ctrl_get_tile_count(avm_codec_alg_priv_t *ctx,
                                           va_list args) {
  unsigned int *const tile_count = va_arg(args, unsigned int *);

  if (tile_count) {
    AVxWorker *const worker = ctx->frame_worker;
    if (worker) {
      FrameWorkerData *const frame_worker_data =
          (FrameWorkerData *)worker->data1;
      *tile_count = frame_worker_data->pbi->tile_count_minus_1 + 1;
      return AVM_CODEC_OK;
    } else {
      return AVM_CODEC_ERROR;
    }
  }
  return AVM_CODEC_INVALID_PARAM;
}

static avm_codec_err_t ctrl_set_invert_tile_order(avm_codec_alg_priv_t *ctx,
                                                  va_list args) {
  ctx->invert_tile_order = va_arg(args, int);
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_byte_alignment(avm_codec_alg_priv_t *ctx,
                                               va_list args) {
  const int legacy_byte_alignment = 0;
  const int min_byte_alignment = 32;
  const int max_byte_alignment = 1024;
  const int byte_alignment = va_arg(args, int);

  if (byte_alignment != legacy_byte_alignment &&
      (byte_alignment < min_byte_alignment ||
       byte_alignment > max_byte_alignment ||
       (byte_alignment & (byte_alignment - 1)) != 0))
    return AVM_CODEC_INVALID_PARAM;

  ctx->byte_alignment = byte_alignment;
  if (ctx->frame_worker) {
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    frame_worker_data->pbi->common.features.byte_alignment = byte_alignment;
  }
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_skip_loop_filter(avm_codec_alg_priv_t *ctx,
                                                 va_list args) {
  ctx->skip_loop_filter = va_arg(args, int);

  if (ctx->frame_worker) {
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    frame_worker_data->pbi->skip_loop_filter = ctx->skip_loop_filter;
  }

  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_skip_film_grain(avm_codec_alg_priv_t *ctx,
                                                va_list args) {
  ctx->skip_film_grain = va_arg(args, int);

  if (ctx->frame_worker) {
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    frame_worker_data->pbi->skip_film_grain = ctx->skip_film_grain;
  }

  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_random_access(avm_codec_alg_priv_t *ctx,
                                              va_list args) {
  ctx->random_access_point_index = va_arg(args, int);

  if (ctx->frame_worker) {
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    frame_worker_data->pbi->random_access_point_index =
        ctx->random_access_point_index;
  }
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_msdo_atlas_id(avm_codec_alg_priv_t *ctx,
                                              va_list args) {
  const unsigned int id = va_arg(args, unsigned int);
  if (id >= MAX_NUM_ATLAS_SEG_ID) return AVM_CODEC_INVALID_PARAM;
  ctx->msdo_atlas_id = id;

  if (ctx->frame_worker) {
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    frame_worker_data->pbi->msdo_atlas_id = (int)id;
  }

  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_bru_opt_mode(avm_codec_alg_priv_t *ctx,
                                             va_list args) {
  ctx->bru_opt_mode = va_arg(args, int);

  if (ctx->frame_worker) {
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    frame_worker_data->pbi->bru_opt_mode = ctx->bru_opt_mode;
  }

  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_get_accounting(avm_codec_alg_priv_t *ctx,
                                           va_list args) {
#if !CONFIG_ACCOUNTING
  (void)ctx;
  (void)args;
  return AVM_CODEC_INCAPABLE;
#else
  if (ctx->frame_worker) {
    AVxWorker *const worker = ctx->frame_worker;
    FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
    AV2Decoder *pbi = frame_worker_data->pbi;
    Accounting **acct = va_arg(args, Accounting **);
    *acct = &pbi->accounting;
    return AVM_CODEC_OK;
  }
  return AVM_CODEC_ERROR;
#endif
}

static avm_codec_err_t ctrl_set_selected_ops(avm_codec_alg_priv_t *ctx,
                                             va_list args) {
  int *ops_params = va_arg(args, int *);
  ctx->selected_ops_id = ops_params[0];
  ctx->selected_op_index = ops_params[1];
  if (ctx->selected_ops_id < 0 || ctx->selected_op_index < 0)
    return AVM_CODEC_INVALID_PARAM;
  // Enable sub-bitstream extraction when an operating point is selected
  ctx->enable_sub_bitstream_extraction = 1;
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_output_all_layers(avm_codec_alg_priv_t *ctx,
                                                  va_list args) {
  ctx->output_all_layers = va_arg(args, int);
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_decoder_model_check_mode(
    avm_codec_alg_priv_t *ctx, va_list args) {
  const int raw_mode = va_arg(args, int);
  if (raw_mode < AVM_DECODER_MODEL_CHECK_OFF ||
      raw_mode > AVM_DECODER_MODEL_CHECK_WARN ||
      ctx->compressed_input_started) {
    return AVM_CODEC_INVALID_PARAM;
  }
  const avm_decoder_model_check_mode_t mode =
      (avm_decoder_model_check_mode_t)raw_mode;
  ctx->decoder_model_check_mode = mode;
  if (ctx->frame_worker != NULL) {
    FrameWorkerData *const frame_worker_data =
        (FrameWorkerData *)ctx->frame_worker->data1;
    AV2Decoder *const pbi = frame_worker_data->pbi;
    av2_decoder_model_verifier_destroy(pbi);
    pbi->decoder_model_check_mode = mode;
    if (mode != AVM_DECODER_MODEL_CHECK_OFF) {
      av2_decoder_model_verifier_init(pbi);
    }
  }
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_decoder_model_check_every_rap(
    avm_codec_alg_priv_t *ctx, va_list args) {
  const int check_every_rap = va_arg(args, int);
  if ((check_every_rap != 0 && check_every_rap != 1) ||
      ctx->compressed_input_started) {
    return AVM_CODEC_INVALID_PARAM;
  }
  ctx->decoder_model_check_every_rap = check_every_rap;
  if (ctx->frame_worker != NULL) {
    FrameWorkerData *const frame_worker_data =
        (FrameWorkerData *)ctx->frame_worker->data1;
    AV2Decoder *const pbi = frame_worker_data->pbi;
    av2_decoder_model_verifier_destroy(pbi);
    pbi->decoder_model_check_every_rap = check_every_rap;
    if (pbi->decoder_model_check_mode != AVM_DECODER_MODEL_CHECK_OFF) {
      av2_decoder_model_verifier_init(pbi);
    }
  }
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_sub_bitstream_extraction(
    avm_codec_alg_priv_t *ctx, va_list args) {
  ctx->enable_sub_bitstream_extraction = va_arg(args, int);
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_selected_local_ops(avm_codec_alg_priv_t *ctx,
                                                   va_list args) {
  int *params = va_arg(args, int *);
  int xlayer_id = params[0];
  int ops_id = params[1];
  int op_index = params[2];
  if (xlayer_id < 0 || xlayer_id >= MAX_NUM_XLAYERS - 1 || ops_id < 0 ||
      op_index < 0)
    return AVM_CODEC_INVALID_PARAM;
  if (ctx->num_local_ops_selections >= MAX_NUM_XLAYERS - 1)
    return AVM_CODEC_INVALID_PARAM;
  ctx->local_ops_selections[ctx->num_local_ops_selections][0] = xlayer_id;
  ctx->local_ops_selections[ctx->num_local_ops_selections][1] = ops_id;
  ctx->local_ops_selections[ctx->num_local_ops_selections][2] = op_index;
  ctx->num_local_ops_selections++;
  // Enable sub-bitstream extraction when local OPS is selected
  ctx->enable_sub_bitstream_extraction = 1;
  return AVM_CODEC_OK;
}

static avm_codec_err_t ctrl_set_inspection_callback(avm_codec_alg_priv_t *ctx,
                                                    va_list args) {
#if !CONFIG_INSPECTION
  (void)ctx;
  (void)args;
  return AVM_CODEC_INCAPABLE;
#else
  avm_inspect_init *init = va_arg(args, avm_inspect_init *);
  ctx->inspect_cb = init->inspect_cb;
  ctx->inspect_sb_cb = init->inspect_sb_cb;
  ctx->inspect_tip_cb = init->inspect_tip_cb;
  ctx->inspect_ctx = init->inspect_ctx;
  return AVM_CODEC_OK;
#endif
}

static avm_codec_err_t ctrl_set_row_mt(avm_codec_alg_priv_t *ctx,
                                       va_list args) {
  ctx->row_mt = va_arg(args, unsigned int);
  return AVM_CODEC_OK;
}

// Fills the layer/view fields of an AV2D_GET_LCR_INFO xlayer entry from the
// embedded layer info of an LCR. The xlayer-level layer_type, auxiliary_type
// and view_type describe embedded layer 0; mlayers[] holds every embedded layer
// listed in lcr_mlayer_map, indexed by obu_mlayer_id.
static void fill_xlayer_embedded_info(avm_xlayer_layer_info_t *xl,
                                      const struct LCRXLayerInfo *xli,
                                      int is_global, int atlas_id_present,
                                      int atlas_id) {
  xl->lcr_is_global = is_global;
  xl->atlas_id_present = atlas_id_present;
  xl->atlas_id = atlas_id_present ? atlas_id : -1;
  // Signalled only when the LCR has no embedded layer info.
  xl->xlayer_atlas_segment_id =
      (is_global && atlas_id_present &&
       !xli->lcr_embedded_layer_info_present_flag)
          ? xli->lcr_xlayer_atlas_segment_id
          : -1;
  xl->num_mlayers = 0;
  xl->layer_type = 0;
  xl->auxiliary_type = -1;
  xl->view_type = 0;
  xl->bit_depth = 0;
  if (xli->lcr_rep_info_present_flag &&
      xli->rep_params.lcr_format_info_present_flag) {
    const int bd =
        av2_get_bitdepth_from_index((uint32_t)xli->rep_params.lcr_bit_depth_idc);
    if (bd > 0) xl->bit_depth = bd;
  }
  if (!xli->lcr_embedded_layer_info_present_flag) return;

  const struct EmbeddedLayerInfo *ml = &xli->mlayer_params;
  xl->num_mlayers = ml->MLayerCount;
  xl->layer_type = ml->lcr_layer_type[0];
  xl->auxiliary_type =
      (ml->lcr_layer_type[0] == AUX_LAYER) ? ml->lcr_auxiliary_type[0] : -1;
  xl->view_type = ml->lcr_view_type[0];

  for (int m = 0; m < AVM_LCR_MAX_MLAYERS && m < MAX_NUM_MLAYERS; m++) {
    if (!(ml->lcr_mlayer_map & (1 << m))) continue;
    avm_mlayer_layer_info_t *out = &xl->mlayers[m];
    out->present = 1;
    out->layer_type = ml->lcr_layer_type[m];
    out->auxiliary_type =
        (ml->lcr_layer_type[m] == AUX_LAYER) ? ml->lcr_auxiliary_type[m] : -1;
    out->view_type = ml->lcr_view_type[m];
    out->view_id =
        (ml->lcr_view_type[m] == VIEW_EXPLICIT) ? ml->lcr_view_id[m] : -1;
    out->atlas_segment_id =
        atlas_id_present ? ml->lcr_layer_atlas_segment_id[m] : -1;
  }
}

// Fills `out` with the layer info of extended layer `xl` from the activated
// LCR `lcr`: the local LCR of the layer, or the entry of the layer in a global
// LCR. Returns 1 when `out` was filled and 0 when the LCR does not describe the
// layer.
static int fill_xlayer_from_active_lcr(
    const struct LayerConfigurationRecord *lcr, int xl,
    avm_xlayer_layer_info_t *out) {
  if (!lcr || !lcr->valid) return 0;
  const struct LCRXLayerInfo *xli = NULL;
  int present, id;
  if (lcr->is_global) {
    const struct GlobalLayerConfigurationRecord *g = &lcr->global_lcr;
    for (int i = 0; i < g->LcrMaxNumXLayerCount && i < 31; i++) {
      if (g->LcrXLayerID[i] == xl) {
        xli = &g->xlayer_info[i];
        break;
      }
    }
    present = g->lcr_global_atlas_id_present_flag;
    id = g->lcr_global_atlas_id;
  } else {
    xli = &lcr->local_lcr.xlayer_info;
    present = lcr->local_lcr.lcr_local_atlas_id_present_flag;
    id = lcr->local_lcr.lcr_local_atlas_id;
  }
  if (!xli) return 0;
  out->xlayer_id = xl;
  out->max_width = xli->rep_params.lcr_max_pic_width;
  out->max_height = xli->rep_params.lcr_max_pic_height;
  fill_xlayer_embedded_info(out, xli, lcr->is_global, present, id);
  return 1;
}

static avm_codec_err_t ctrl_get_lcr_info(avm_codec_alg_priv_t *ctx,
                                         va_list args) {
  avm_lcr_info_t *const info = va_arg(args, avm_lcr_info_t *);
  if (!info) return AVM_CODEC_INVALID_PARAM;

  memset(info, 0, sizeof(*info));

  if (!ctx->frame_worker) return AVM_CODEC_ERROR;

  AVxWorker *const worker = ctx->frame_worker;
  FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
  AV2Decoder *const pbi = frame_worker_data->pbi;

  // Try global LCR first (stored at xlayer_id = GLOBAL_XLAYER_ID = 31)
  const struct GlobalLayerConfigurationRecord *glcr = NULL;
  for (int lcr_idx = 0; lcr_idx < MAX_NUM_LCR; lcr_idx++) {
    const struct LayerConfigurationRecord *lcr =
        &pbi->lcr_list[GLOBAL_XLAYER_ID][lcr_idx];
    if (lcr->valid && lcr->is_global) {
      glcr = &lcr->global_lcr;
      break;
    }
  }

  if (glcr) {
    info->num_xlayers = glcr->LcrMaxNumXLayerCount;
    for (int i = 0; i < info->num_xlayers && i < 31; i++) {
      avm_xlayer_layer_info_t *xl = &info->xlayers[i];
      xl->xlayer_id = glcr->LcrXLayerID[i];
      // Prefer the LCR that the extended layer activated.
      if (xl->xlayer_id >= 0 && xl->xlayer_id < MAX_NUM_XLAYERS &&
          fill_xlayer_from_active_lcr(pbi->active_lcr_of_xlayer[xl->xlayer_id],
                                      xl->xlayer_id, xl))
        continue;
      const struct LCRXLayerInfo *xli = &glcr->xlayer_info[i];
      xl->max_width = xli->rep_params.lcr_max_pic_width;
      xl->max_height = xli->rep_params.lcr_max_pic_height;
      fill_xlayer_embedded_info(
          xl, xli, 1, glcr->lcr_global_atlas_id_present_flag,
          glcr->lcr_global_atlas_id);
    }
    return AVM_CODEC_OK;
  }

  // Fallback: assemble from local LCRs per xlayer
  int count = 0;
  for (int xlid = 0; xlid < GLOBAL_XLAYER_ID && count < 31; xlid++) {
    avm_xlayer_layer_info_t *xl = &info->xlayers[count];
    // The LCR that the extended layer activated, else its first valid local
    // LCR.
    if (fill_xlayer_from_active_lcr(pbi->active_lcr_of_xlayer[xlid], xlid,
                                    xl)) {
      count++;
      continue;
    }
    for (int lcr_idx = 0; lcr_idx < MAX_NUM_LCR; lcr_idx++) {
      const struct LayerConfigurationRecord *lcr =
          &pbi->lcr_list[xlid][lcr_idx];
      if (lcr->valid && !lcr->is_global) {
        xl->xlayer_id = xlid;
        const struct LCRXLayerInfo *xli = &lcr->local_lcr.xlayer_info;
        xl->max_width = xli->rep_params.lcr_max_pic_width;
        xl->max_height = xli->rep_params.lcr_max_pic_height;
        fill_xlayer_embedded_info(
            xl, xli, 0, lcr->local_lcr.lcr_local_atlas_id_present_flag,
            lcr->local_lcr.lcr_local_atlas_id);
        count++;
        break;  // found LCR for this xlayer, move to next
      }
    }
  }
  info->num_xlayers = count;

  return (count > 0) ? AVM_CODEC_OK : AVM_CODEC_ERROR;
}

// Fills `info` from the atlas `asi`, which was found on the extended layer
// `xlid`. Returns 1 when it was filled and 0 when the atlas cannot be reported
// (for example an empty basic atlas).
static int fill_atlas_info(const struct AtlasSegmentInfo *asi, int xlid,
                           avm_atlas_info_t *info) {
  if (asi->atlas_segment_mode_idc == ENHANCED_ATLAS) {
    // Enhanced atlas: dimensions and segments from region info + mapping
    const struct AtlasRegionInfo *reg = &asi->ats_reg_params;
    const struct AtlasRegionToSegmentMapping *rsm = &asi->ats_reg_seg_map;
    info->atlas_segment_mode_idc = asi->atlas_segment_mode_idc;
    info->atlas_width = reg->AtlasWidth;
    info->atlas_height = reg->AtlasHeight;
    info->num_segments = rsm->ats_num_atlas_segments_minus_1 + 1;
    // For enhanced atlas, derive segment positions from region mapping
    for (int s = 0; s < info->num_segments && s < 256; s++) {
      // Compute segment position from top-left region column/row
      int col = rsm->ats_top_left_region_column[s];
      int row = rsm->ats_top_left_region_row[s];
      int single_br_col = -1, single_br_row = -1;
      if (rsm->ats_single_region_per_atlas_segment_flag) {
        // One region per segment, in row-major order; the per segment
        // columns and rows are not signalled.
        const int num_cols = reg->ats_num_region_columns_minus_1 + 1;
        col = single_br_col = s % num_cols;
        row = single_br_row = s / num_cols;
      }
      int seg_x = 0, seg_y = 0;
      int seg_w = 0, seg_h = 0;
      // A uniform grid has one region width and height; the per column
      // and per row arrays are only filled for a non-uniform grid.
      const int uniform = reg->ats_uniform_spacing_flag;
      const int uw = reg->ats_region_width_minus_1 + 1;
      const int uh = reg->ats_region_height_minus_1 + 1;
      for (int c = 0; c < col; c++)
        seg_x += uniform ? uw : reg->ats_column_width_minus_1[c] + 1;
      for (int r = 0; r < row; r++)
        seg_y += uniform ? uh : reg->ats_row_height_minus_1[r] + 1;
      int br_col = rsm->ats_bottom_right_region_column[s];
      int br_row = rsm->ats_bottom_right_region_row[s];
      if (single_br_col >= 0) {
        br_col = single_br_col;
        br_row = single_br_row;
      }
      for (int c = col; c <= br_col; c++)
        seg_w += uniform ? uw : reg->ats_column_width_minus_1[c] + 1;
      for (int r = row; r <= br_row; r++)
        seg_h += uniform ? uh : reg->ats_row_height_minus_1[r] + 1;
      // Use label segment info for xlayer_id mapping
      const struct AtlasLabelSegmentInfo *lsi = &asi->ats_label_seg;
      int seg_label_id = lsi->ats_signalled_atlas_segment_ids_flag
                             ? lsi->AtlasSegmentIndexToID[s]
                             : s;
      info->segments[s].xlayer_id = seg_label_id;
      info->segments[s].segment_id = seg_label_id;
      info->segments[s].pos_x = seg_x;
      info->segments[s].pos_y = seg_y;
      info->segments[s].width = seg_w;
      info->segments[s].height = seg_h;
    }
    return 1;
  } else if (asi->atlas_segment_mode_idc == BASIC_ATLAS ||
             asi->atlas_segment_mode_idc == MULTISTREAM_ATLAS ||
             asi->atlas_segment_mode_idc == MULTISTREAM_ALPHA_ATLAS) {
    // Basic/multistream atlas: dimensions and segments from basic info
    const struct AtlasBasicInfo *abi = asi->ats_basic_info;
    if (!abi) abi = &asi->ats_basic_info_s;
    if (!abi || (abi->AtlasWidth == 0 && abi->AtlasHeight == 0)) return 0;
    info->atlas_width = abi->AtlasWidth;
    info->atlas_height = abi->AtlasHeight;
    info->num_segments = abi->ats_num_atlas_segments_minus_1 + 1;
    info->atlas_segment_mode_idc = asi->atlas_segment_mode_idc;
    if (asi->atlas_segment_mode_idc == MULTISTREAM_ATLAS ||
        asi->atlas_segment_mode_idc == MULTISTREAM_ALPHA_ATLAS) {
      // Report the effective values: when no background is signalled each
      // component is inferred to be 16. The stored values are only valid
      // when the present flag is set.
      info->background_present = abi->ats_background_info_present_flag;
      info->background_red =
          info->background_present ? abi->ats_background_red_value : 16;
      info->background_green =
          info->background_present ? abi->ats_background_green_value : 16;
      info->background_blue =
          info->background_present ? abi->ats_background_blue_value : 16;
    }
    for (int s = 0; s < info->num_segments && s < 256; s++) {
      const struct AtlasLabelSegmentInfo *blsi = &asi->ats_label_seg;
      info->segments[s].segment_id = blsi->ats_signalled_atlas_segment_ids_flag
                                         ? blsi->AtlasSegmentIndexToID[s]
                                         : s;
      info->segments[s].xlayer_id =
          abi->ats_stream_id_present ? abi->ats_input_stream_id[s] : s;
      info->segments[s].pos_x = abi->ats_segment_top_left_pos_x[s];
      info->segments[s].pos_y = abi->ats_segment_top_left_pos_y[s];
      info->segments[s].width = abi->ats_segment_width[s];
      info->segments[s].height = abi->ats_segment_height[s];
      // The alpha flag is only signalled for MULTISTREAM_ALPHA_ATLAS and
      // never for the last segment; it is inferred to be 0 otherwise (the
      // stored entries are not valid in those cases).
      info->segments[s].alpha_segment_flag =
          asi->atlas_segment_mode_idc == MULTISTREAM_ALPHA_ATLAS &&
          abi->ats_alpha_segments_present_flag &&
          s < info->num_segments - 1 && abi->ats_alpha_segment_flag[s];
    }
    return 1;
  } else if (asi->atlas_segment_mode_idc == SINGLE_ATLAS) {
    // Single atlas: single segment, dimensions from nominal_width/height
    info->atlas_segment_mode_idc = asi->atlas_segment_mode_idc;
    info->atlas_width = asi->ats_nominal_width_minus1 + 1;
    info->atlas_height = asi->ats_nominal_height_minus1 + 1;
    info->num_segments = 1;
    info->segments[0].xlayer_id = xlid;
    info->segments[0].segment_id = 0;
    info->segments[0].pos_x = 0;
    info->segments[0].pos_y = 0;
    info->segments[0].width = info->atlas_width;
    info->segments[0].height = info->atlas_height;
    return 1;
  }

  return 0;
}

static avm_codec_err_t ctrl_get_atlas_info(avm_codec_alg_priv_t *ctx,
                                           va_list args) {
  avm_atlas_info_t *const info = va_arg(args, avm_atlas_info_t *);
  if (!info) return AVM_CODEC_INVALID_PARAM;

  // The caller sets xlayer_id to the extended layer it asks about (-1: any).
  const int request = info->xlayer_id;
  memset(info, 0, sizeof(*info));
  info->xlayer_id = request;
  info->atlas_segment_mode_idc = -1;
  info->atlas_segment_id = -1;
  info->atlas_obu_xlayer_id = -1;

  if (!ctx->frame_worker) return AVM_CODEC_ERROR;

  AVxWorker *const worker = ctx->frame_worker;
  FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
  AV2Decoder *const pbi = frame_worker_data->pbi;

  info->multistream_decoder_mode = pbi->multistream_decoder_mode;

  // The atlas that the LCR of the extended layer points to (activated with
  // the LCR chosen by seq_lcr_id): that of the asked layer, or else that of
  // the lowest extended layer that has one.
  const int first = request >= 0 ? request : 0;
  const int last = request >= 0 ? request : MAX_NUM_XLAYERS - 1;
  for (int xl = first; xl <= last && xl < MAX_NUM_XLAYERS; xl++) {
    const struct AtlasSegmentInfo *asi = pbi->active_atlas_of_xlayer[xl];
    if (asi && asi->valid && fill_atlas_info(asi, asi->obu_xlayer_id, info)) {
      info->atlas_segment_id = asi->atlas_segment_id;
      info->atlas_obu_xlayer_id = asi->obu_xlayer_id;
      return AVM_CODEC_OK;
    }
  }
  // The multistream atlas of an MSDO is a global atlas (Annex D). When an MSDO
  // is in effect and no LCR is activated for any extended layer, it is the
  // global atlas whose atlas_segment_id is msdo_atlas_id
  // (AV2D_SET_MSDO_ATLAS_ID, default 0). There is no fallback to another atlas:
  // the call fails when that atlas is not stored or is not a multistream atlas.
  int lcr_activated = pbi->active_lcr != NULL;
  for (int xl = 0; xl < MAX_NUM_XLAYERS && !lcr_activated; xl++)
    lcr_activated = pbi->active_lcr_of_xlayer[xl] != NULL;
  if (pbi->multistream_decoder_mode && !lcr_activated) {
    for (int i = 0; i < pbi->atlas_counter[GLOBAL_XLAYER_ID]; i++) {
      const struct AtlasSegmentInfo *asi =
          &pbi->atlas_list[GLOBAL_XLAYER_ID][i];
      if (!asi->valid || asi->atlas_segment_id != pbi->msdo_atlas_id) continue;
      if ((asi->atlas_segment_mode_idc != MULTISTREAM_ATLAS &&
           asi->atlas_segment_mode_idc != MULTISTREAM_ALPHA_ATLAS) ||
          !fill_atlas_info(asi, GLOBAL_XLAYER_ID, info))
        return AVM_CODEC_ERROR;
      info->atlas_segment_id = asi->atlas_segment_id;
      info->atlas_obu_xlayer_id = GLOBAL_XLAYER_ID;
      return AVM_CODEC_OK;
    }
  }

  // No atlas applies: no LCR points to one and there is no atlas for an MSDO.
  return AVM_CODEC_ERROR;
}

static avm_codec_err_t ctrl_get_monotonic_output_order(
    avm_codec_alg_priv_t *ctx, va_list args) {
  unsigned int *const val = va_arg(args, unsigned int *);
  if (!val) return AVM_CODEC_INVALID_PARAM;
  if (!ctx->frame_worker) return AVM_CODEC_ERROR;

  AVxWorker *const worker = ctx->frame_worker;
  FrameWorkerData *const frame_worker_data = (FrameWorkerData *)worker->data1;
  AV2Decoder *const pbi = frame_worker_data->pbi;
  *val = pbi->common.seq_params.monotonic_output_order_flag;
  return AVM_CODEC_OK;
}

static avm_codec_ctrl_fn_map_t decoder_ctrl_maps[] = {
  { AV2_COPY_REFERENCE, ctrl_copy_reference },

  // Setters
  { AV2_SET_REFERENCE, ctrl_set_reference },
  { AV2_INVERT_TILE_DECODE_ORDER, ctrl_set_invert_tile_order },
  { AV2_SET_BYTE_ALIGNMENT, ctrl_set_byte_alignment },
  { AV2_SET_SKIP_LOOP_FILTER, ctrl_set_skip_loop_filter },
  { AV2D_SET_SELECTED_OPS, ctrl_set_selected_ops },
  { AV2D_SET_SUB_BITSTREAM_EXTRACTION, ctrl_set_sub_bitstream_extraction },
  { AV2D_SET_SELECTED_LOCAL_OPS, ctrl_set_selected_local_ops },
  { AV2D_SET_OUTPUT_ALL_LAYERS, ctrl_set_output_all_layers },
  { AV2_SET_INSPECTION_CALLBACK, ctrl_set_inspection_callback },
  { AV2D_SET_ROW_MT, ctrl_set_row_mt },
  { AV2D_SET_SKIP_FILM_GRAIN, ctrl_set_skip_film_grain },
  { AV2D_SET_RANDOM_ACCESS, ctrl_set_random_access },
  { AV2D_SET_BRU_OPT_MODE, ctrl_set_bru_opt_mode },
  { AV2D_SET_DECODER_MODEL_CHECK_EVERY_RAP,
    ctrl_set_decoder_model_check_every_rap },
  { AV2D_SET_DECODER_MODEL_CHECK_MODE, ctrl_set_decoder_model_check_mode },
  { AV2D_SET_MSDO_ATLAS_ID, ctrl_set_msdo_atlas_id },
  { AV2D_ENABLE_SUBGOP_STATS, ctrl_enable_subgop_stats },

  // Getters
  { AVMD_GET_FRAME_CORRUPTED, ctrl_get_frame_corrupted },
  { AVMD_GET_LAST_QUANTIZER, ctrl_get_last_quantizer },
  { AVMD_GET_LAST_REF_UPDATES, ctrl_get_last_ref_updates },
  { AV2D_GET_BIT_DEPTH, ctrl_get_bit_depth },
  { AV2D_GET_IMG_FORMAT, ctrl_get_img_format },
  { AV2D_GET_TILE_SIZE, ctrl_get_tile_size },
  { AV2D_GET_TILE_COUNT, ctrl_get_tile_count },
  { AV2D_GET_DISPLAY_SIZE, ctrl_get_render_size },
  { AV2D_GET_FRAME_SIZE, ctrl_get_frame_size },
  { AV2_GET_ACCOUNTING, ctrl_get_accounting },
  { AV2_GET_NEW_FRAME_IMAGE, ctrl_get_new_frame_image },
  { AV2_COPY_NEW_FRAME_IMAGE, ctrl_copy_new_frame_image },
  { AVMD_INCR_OUTPUT_FRAMES_OFFSET, ctrl_incr_output_frames_offset },
  { AV2_GET_REFERENCE, ctrl_get_reference },
  { AVMD_GET_FWD_KF_PRESENT, ctrl_get_fwd_kf_value },
  { AVMD_GET_ALTREF_PRESENT, ctrl_get_altref_present },
  { AVMD_GET_FRAME_FLAGS, ctrl_get_frame_flags },
  { AVMD_GET_TILE_INFO, ctrl_get_tile_info },
  { AVMD_GET_SCREEN_CONTENT_TOOLS_INFO, ctrl_get_screen_content_tools_info },
  { AVMD_GET_STILL_PICTURE, ctrl_get_still_picture },
  { AVMD_GET_SB_SIZE, ctrl_get_sb_size },
  { AVMD_GET_SHOW_EXISTING_FRAME_FLAG, ctrl_get_show_existing_frame_flag },
  { AVMD_GET_S_FRAME_INFO, ctrl_get_s_frame_info },
  { AVMD_GET_FRAME_INFO, ctrl_get_dec_frame_info },
  { AV2D_GET_LCR_INFO, ctrl_get_lcr_info },
  { AV2D_GET_ATLAS_INFO, ctrl_get_atlas_info },
  { AV2D_GET_MONOTONIC_OUTPUT_ORDER, ctrl_get_monotonic_output_order },

  CTRL_MAP_END,
};

// This data structure and function are exported in avm/avmdx.h
#ifndef VERSION_STRING
#define VERSION_STRING
#endif
avm_codec_iface_t avm_codec_av2_dx_algo = {
  "AOMedia Project AV2 Decoder" VERSION_STRING,
  AVM_CODEC_INTERNAL_ABI_VERSION,
  AVM_CODEC_CAP_DECODER |
      AVM_CODEC_CAP_EXTERNAL_FRAME_BUFFER,  // avm_codec_caps_t
  decoder_init,                             // avm_codec_init_fn_t
  decoder_destroy,                          // avm_codec_destroy_fn_t
  decoder_ctrl_maps,                        // avm_codec_ctrl_fn_map_t
  {
      // NOLINT
      decoder_peek_si,     // avm_codec_peek_si_fn_t
      decoder_get_si,      // avm_codec_get_si_fn_t
      decoder_decode,      // avm_codec_decode_fn_t
      decoder_get_frame,   // avm_codec_get_frame_fn_t
      decoder_peek_frame,  // avm_codec_peek_frame_fn_t
      decoder_set_fb_fn,   // avm_codec_set_fb_fn_t
  },
  {
      // NOLINT
      0,
      NULL,  // avm_codec_enc_cfg_t
      NULL,  // avm_codec_encode_fn_t
      NULL,  // avm_codec_get_cx_data_fn_t
      NULL,  // avm_codec_enc_config_set_fn_t
      NULL,  // avm_codec_get_global_headers_fn_t
      NULL   // avm_codec_get_preview_frame_fn_t
  },
  NULL  // avm_codec_set_option_fn_t
};

avm_codec_iface_t *avm_codec_av2_dx(void) { return &avm_codec_av2_dx_algo; }
