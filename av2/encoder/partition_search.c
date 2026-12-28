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

#include "avm/avm_codec.h"
#include "avm_ports/system_state.h"
#include "avm_dsp/psnr.h"
#include "av2/common/bru.h"
#include "avm_ports/avm_timer.h"

#include "av2/encoder/partition_et.h"
#include "av2/encoder/partition_mlp.h"
#include "av2/encoder/partition_sms.h"

#include "av2/common/av2_common_int.h"
#include "av2/common/av2_loopfilter.h"
#include "av2/common/blockd.h"
#include "av2/common/common_data.h"
#include "av2/common/enums.h"
#include "av2/common/reconintra.h"

#include "av2/encoder/aq_complexity.h"
#include "av2/encoder/aq_variance.h"
#include "av2/encoder/block.h"
#include "av2/encoder/context_tree.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/encodeframe.h"
#include "av2/encoder/encodeframe_utils.h"
#include "av2/encoder/encodemv.h"
#include "av2/encoder/motion_search_facade.h"
#include "av2/encoder/nonrd_opt.h"
#include "av2/encoder/partition_search.h"
#include "av2/encoder/partition_strategy.h"
#include "av2/encoder/reconinter_enc.h"
#include "av2/encoder/tokenize.h"
#include "av2/encoder/tx_search.h"
#include "av2/common/reconinter.h"

#include "avm_util/debug_util.h"

#if CONFIG_TUNE_VMAF
#include "av2/encoder/tune_vmaf.h"
#endif

#if CONFIG_ML_PART_SPLIT
#include "av2/encoder/partition_ml.h"
#endif

static double get_partition_size_multiplier(BLOCK_SIZE bsize) {
  switch (bsize) {
    case BLOCK_128X128:
    case BLOCK_128X64:
    case BLOCK_64X128: return 1.0;
    case BLOCK_64X64:
    case BLOCK_64X32:
    case BLOCK_32X64: return 1.005;  // 0.5% penalty
    case BLOCK_32X32:
    case BLOCK_32X16:
    case BLOCK_16X32:
    case BLOCK_16X64:
    case BLOCK_64X16:
    case BLOCK_8X64:
    case BLOCK_64X8: return 1.01;  // 1% penalty
    case BLOCK_16X16:
    case BLOCK_16X8:
    case BLOCK_8X16:
    case BLOCK_8X32:
    case BLOCK_32X8:
    case BLOCK_4X32:
    case BLOCK_32X4: return 1.02;  // 2% penalty
    case BLOCK_8X8:
    case BLOCK_8X4:
    case BLOCK_4X8:
    case BLOCK_4X16:
    case BLOCK_16X4: return 1.04;  // 4% penalty
    case BLOCK_4X4: return 1.08;   // 8% penalty
    default: return 1.0;
  }
}

static inline int allow_partition_size_bias(const AV2_COMP *const cpi) {
  return cpi->sf.lc_sf.enable_partition_size_bias &&
         cpi->common.current_frame.frame_type == INTER_FRAME;
}

static void apply_partition_size_bias(RD_STATS *rdc, BLOCK_SIZE bsize,
                                      bool found_partition) {
  if (found_partition && rdc->rdcost < INT64_MAX && rdc->rate < INT_MAX &&
      rdc->dist < INT64_MAX) {
    const double mult = get_partition_size_multiplier(bsize);
    if (mult > 1.0) {
      rdc->rate = (rdc->rate * mult > (double)INT_MAX)
                      ? INT_MAX
                      : (int)(rdc->rate * mult);
      // Since (double)INT64_MAX rounds up to 2^63, any double greater than OR
      // EQUAL to it is an overflow.
      rdc->dist = (rdc->dist * mult >= (double)INT64_MAX)
                      ? INT64_MAX
                      : (int64_t)(rdc->dist * mult);
      rdc->rdcost = (rdc->rdcost * mult >= (double)INT64_MAX)
                        ? INT64_MAX
                        : (int64_t)(rdc->rdcost * mult);
    }
  }
}

static void update_partition_cdfs_and_counts(MACROBLOCKD *xd, int blk_col,
                                             int blk_row, TX_SIZE max_tx_size,
                                             int allow_update_cdf,
                                             FRAME_COUNTS *counts) {
  (void)counts;
  MB_MODE_INFO *mbmi = xd->mi[0];
  const BLOCK_SIZE bsize = mbmi->sb_type[xd->tree_type == CHROMA_PART];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  const int txb_size_index =
      is_inter ? av2_get_txb_size_index(bsize, blk_row, blk_col) : 0;
  const TX_PARTITION_TYPE partition = mbmi->tx_partition_type[txb_size_index];
  const int allow_horz = allow_tx_horz_split(bsize, max_tx_size);
  const int allow_vert = allow_tx_vert_split(bsize, max_tx_size);
  const int plane_type = xd->tree_type == CHROMA_PART;
  const int is_fsc = (xd->mi[0]->fsc_mode[xd->tree_type == CHROMA_PART] &&
                      plane_type == PLANE_TYPE_Y);
  const int bsize_group = size_to_tx_part_group_lookup[bsize];
  const int txsize_group_h_and_v = get_vert_and_horz_group(bsize);
  const int txsize_group_h_or_v = get_vert_or_horz_group(bsize);
  assert(!(txsize_group_h_and_v == BLOCK_INVALID &&
           txsize_group_h_or_v == BLOCK_INVALID));
  int do_partition = 0;
  if (allow_horz || allow_vert) {
    do_partition = (partition != TX_PARTITION_NONE);
    if (allow_update_cdf) {
      avm_cdf_prob *do_partition_cdf =
          xd->tile_ctx->txfm_do_partition_cdf[is_fsc][is_inter][bsize_group];
      update_cdf(do_partition_cdf, do_partition, 2);
    }
#if CONFIG_ENTROPY_STATS
    ++counts->txfm_do_partition[is_fsc][is_inter][bsize_group][do_partition];
#endif  // CONFIG_ENTROPY_STATS
  }

  if (do_partition) {
    if (allow_horz && allow_vert) {
      assert(txsize_group_h_or_v > 0);
      const TX_PARTITION_TYPE split4_partition =
          get_split4_partition(partition);
      if (allow_update_cdf) {
        avm_cdf_prob *partition_type_cdf =
            xd->tile_ctx->txfm_4way_partition_type_cdf[is_fsc][is_inter]
                                                      [txsize_group_h_and_v];
        update_cdf(partition_type_cdf, split4_partition - 1,
                   TX_PARTITION_TYPE_NUM);
      }
#if CONFIG_ENTROPY_STATS
      ++counts->txfm_4way_partition_type[is_fsc][is_inter][txsize_group_h_and_v]
                                        [split4_partition - 1];
#endif  // CONFIG_ENTROPY_STATS
    } else if (allow_horz || allow_vert) {
      int has_first_split = 0;
      if (partition == TX_PARTITION_VERT4 || partition == TX_PARTITION_HORZ4)
        has_first_split = 1;

      if (allow_update_cdf && txsize_group_h_or_v) {
        avm_cdf_prob *partition_type_cdf =
            xd->tile_ctx
                ->txfm_2or3_way_partition_type_cdf[is_fsc][is_inter]
                                                  [txsize_group_h_or_v - 1];
        update_cdf(partition_type_cdf, has_first_split, 2);
      }
#if CONFIG_ENTROPY_STATS
      if (txsize_group_h_or_v) {
        ++counts->txfm_2or3_way_partition_type[is_fsc][is_inter]
                                              [txsize_group_h_or_v - 1]
                                              [has_first_split];
      }
#endif  // CONFIG_ENTROPY_STATS
    }
  }
}

static void update_txfm_count(MACROBLOCK *x, MACROBLOCKD *xd,
                              FRAME_COUNTS *counts, TX_SIZE tx_size, int depth,
                              int blk_row, int blk_col,
                              uint8_t allow_update_cdf) {
  MB_MODE_INFO *mbmi = xd->mi[0];
  const BLOCK_SIZE bsize = mbmi->sb_type[xd->tree_type == CHROMA_PART];
  const int max_blocks_high = max_block_high(xd, bsize, 0);
  const int max_blocks_wide = max_block_wide(xd, bsize, 0);
  const int txb_size_index = av2_get_txb_size_index(bsize, blk_row, blk_col);

  if (blk_row >= max_blocks_high || blk_col >= max_blocks_wide) return;
  assert(tx_size > TX_4X4);
  (void)depth;
  int num_txfm_blocks =
      get_tx_partition_sizes(mbmi->tx_partition_type[txb_size_index], tx_size,
                             &mbmi->txb_pos, mbmi->sub_txs, xd->error_info);
  TX_SIZE this_size = mbmi->sub_txs[num_txfm_blocks - 1];
  if (mbmi->tx_partition_type[txb_size_index] != TX_PARTITION_NONE)
    ++x->txfm_search_info.txb_split_count;

  update_partition_cdfs_and_counts(xd, blk_col, blk_row, tx_size,
                                   allow_update_cdf, counts);
  mbmi->tx_size = this_size;
}

static void tx_partition_count_update(MACROBLOCK *x, BLOCK_SIZE plane_bsize,
                                      FRAME_COUNTS *td_counts,
                                      uint8_t allow_update_cdf) {
  MACROBLOCKD *xd = &x->e_mbd;
  const int mi_width = mi_size_wide[plane_bsize];
  const int mi_height = mi_size_high[plane_bsize];
  const TX_SIZE max_tx_size = get_vartx_max_txsize(xd, plane_bsize, 0);
  const int bh = tx_size_high_unit[max_tx_size];
  const int bw = tx_size_wide_unit[max_tx_size];

  for (int idy = 0; idy < mi_height; idy += bh) {
    for (int idx = 0; idx < mi_width; idx += bw) {
      update_txfm_count(x, xd, td_counts, max_tx_size, 0, idy, idx,
                        allow_update_cdf);
    }
  }
}

static void align_segment_id_with_final_skip(const AV2_COMP *const cpi,
                                             MACROBLOCKD *const xd,
                                             MB_MODE_INFO *const mbmi,
                                             BLOCK_SIZE bsize) {
  const AV2_COMMON *const cm = &cpi->common;
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  const struct segmentation *const seg = &cm->seg;
  if (xd->tree_type == CHROMA_PART || !seg->enabled || seg->segid_preskip ||
      !seg->update_map || cm->features.has_lossless_segment ||
      !mbmi->skip_txfm[PLANE_TYPE_Y]) {
    return;
  }
  int cdf_num;
  const int pred = av2_get_spatial_seg_pred(cm, xd, &cdf_num, 1);
  if (pred == mbmi->segment_id) return;
  for (int y = 0; y < mi_size_high[bsize]; ++y) {
    for (int x = 0; x < mi_size_wide[bsize]; ++x) {
      const int row = xd->mi_row + y, col = xd->mi_col + x;
      if (row >= mi_params->mi_rows || col >= mi_params->mi_cols) continue;
      mi_params->mi_grid_base[get_mi_grid_idx(mi_params, row, col)]
          ->segment_id = pred;
    }
  }
  mbmi->segment_id = pred;
}

static void encode_superblock(const AV2_COMP *const cpi, TileDataEnc *tile_data,
                              ThreadData *td, TokenExtra **t, RUN_TYPE dry_run,
                              BLOCK_SIZE bsize, int plane_start, int plane_end,
                              int *rate) {
  const AV2_COMMON *const cm = &cpi->common;
  const int num_planes = av2_num_planes(cm);
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO **mi_4x4 = xd->mi;
  MB_MODE_INFO *mbmi = mi_4x4[0];
  const int seg_skip =
      segfeature_active(&cm->seg, mbmi->segment_id, SEG_LVL_SKIP);
  const int mis = cm->mi_params.mi_stride;
  const int mi_width = mi_size_wide[bsize];
  const int mi_height = mi_size_high[bsize];
  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  xd->cfl.use_dc_pred_cache = 0;
  xd->cfl.dc_pred_is_cached[0] = 0;
  xd->cfl.dc_pred_is_cached[1] = 0;
  // Initialize tx_mode and tx_size_search_method
  TxfmSearchParams *txfm_params = &x->txfm_search_params;
  set_tx_size_search_method(cm, txfm_params,
                            cpi->sf.tx_sf.tx_size_search_method, x,
                            cpi->sf.tx_sf.use_largest_tx_size_for_small_bsize);

  const int mi_row = xd->mi_row;
  const int mi_col = xd->mi_col;
  if (!is_inter) {
    if (xd->tree_type != LUMA_PART) {
      xd->cfl.store_y = store_cfl_required(cm, xd);
    }
    mbmi->skip_txfm[xd->tree_type == CHROMA_PART] = 1;
    for (int plane = plane_start; plane < plane_end; ++plane) {
      if (plane == AVM_PLANE_Y || !is_cctx_allowed(cm, xd))
        av2_encode_intra_block_plane(cpi, x, bsize, plane, dry_run,
                                     cpi->optimize_seg_arr[mbmi->segment_id]);
      else if (plane == AVM_PLANE_U)
        av2_encode_intra_block_joint_uv(
            cpi, x, bsize, dry_run, cpi->optimize_seg_arr[mbmi->segment_id]);
    }

    // If there is at least one lossless segment, force the skip for intra
    // block to be 0, in order to avoid the segment_id to be changed by in
    // write_segment_id().
    if (!cpi->common.seg.segid_preskip && cpi->common.seg.update_map &&
        cpi->enc_seg.has_lossless_segment)
      mbmi->skip_txfm[xd->tree_type == CHROMA_PART] = 0;

    xd->cfl.store_y = 0;
    if (av2_allow_palette(PLANE_TYPE_Y, cm->features.allow_screen_content_tools,
                          bsize)) {
      for (int plane = plane_start; plane < AVMMIN(2, plane_end); ++plane) {
        if (mbmi->palette_mode_info.palette_size[plane] > 0) {
          if (!dry_run) {
            av2_tokenize_color_map(x, plane, t, bsize, mbmi->tx_size,
                                   PALETTE_MAP, tile_data->allow_update_cdf,
                                   td->counts);
          }
        }
      }
    }

    av2_update_intra_mb_txb_context(cpi, td, dry_run, bsize,
                                    tile_data->allow_update_cdf);
  } else {
    int ref;
    const int is_compound = has_second_ref(mbmi);

    set_ref_ptrs(cm, xd, mbmi->ref_frame[0], mbmi->ref_frame[1]);
    for (ref = 0; ref < 1 + is_compound; ++ref) {
      const YV12_BUFFER_CONFIG *cfg =
          get_ref_frame_yv12_buf(cm, mbmi->ref_frame[ref]);
      assert(IMPLIES(!is_intrabc_block(mbmi, xd->tree_type), cfg));
      av2_setup_pre_planes(xd, ref, cfg, mi_row, mi_col,
                           xd->block_ref_scale_factors[ref], num_planes,
                           &mbmi->chroma_ref_info);
    }
    int start_plane = 0;
    if (x->reuse_inter_pred_y) {
      start_plane = 1;
      x->reuse_inter_pred_y = 0;
    }
    // set the buf to access the neighboring samples for bawp
    struct macroblockd_plane *p = xd->plane;
    const BUFFER_SET orig_dst = {
      { p[0].dst.buf, p[1].dst.buf, p[2].dst.buf },
      { p[0].dst.stride, p[1].dst.stride, p[2].dst.stride },
    };
    if (start_plane < av2_num_planes(cm)) {
      av2_enc_build_inter_predictor(cm, xd, mi_row, mi_col, &orig_dst, bsize,
                                    start_plane, av2_num_planes(cm) - 1,
                                    x->tip_unit_hooks);
    }

#if CONFIG_MISMATCH_DEBUG
    if (dry_run == OUTPUT_ENABLED) {
      for (int plane = plane_start; plane < plane_end; ++plane) {
        const struct macroblockd_plane *pd = &xd->plane[plane];
        int pixel_c, pixel_r;
        if (plane && !xd->is_chroma_ref) continue;
        if (plane) {
          mi_to_pixel_loc(&pixel_c, &pixel_r,
                          mbmi->chroma_ref_info.mi_col_chroma_base,
                          mbmi->chroma_ref_info.mi_row_chroma_base, 0, 0,
                          pd->subsampling_x, pd->subsampling_y);
        } else {
          mi_to_pixel_loc(&pixel_c, &pixel_r, mi_col, mi_row, 0, 0,
                          pd->subsampling_x, pd->subsampling_y);
        }
        mismatch_record_block_pre(pd->dst.buf, pd->dst.stride,
                                  cm->current_frame.display_order_hint, plane,
                                  pixel_c, pixel_r, pd->width, pd->height);
      }
    }
#else
    (void)num_planes;
#endif  // CONFIG_MISMATCH_DEBUG

    av2_encode_sb(cpi, x, bsize, dry_run, plane_start, plane_end);
    // Final skip is known only after av2_encode_sb(); align before chroma.
    if (dry_run == OUTPUT_ENABLED)
      align_segment_id_with_final_skip(cpi, xd, mbmi, bsize);
    av2_tokenize_sb_vartx(cpi, td, dry_run, bsize, rate,
                          tile_data->allow_update_cdf, plane_start, plane_end);
  }

  if (!dry_run) {
    if (av2_allow_intrabc(cm, xd, bsize) &&
        is_intrabc_block(mbmi, xd->tree_type))
      td->intrabc_used = 1;
    if (txfm_params->tx_mode_search_type == TX_MODE_SELECT &&
        !xd->lossless[mbmi->segment_id] &&
        mbmi->sb_type[xd->tree_type == CHROMA_PART] > BLOCK_4X4 &&
        !(is_inter &&
          (mbmi->skip_txfm[xd->tree_type == CHROMA_PART] || seg_skip))) {
      if (is_inter) {
        tx_partition_count_update(x, bsize, td->counts,
                                  tile_data->allow_update_cdf);
      } else {
        if (mbmi->tx_partition_type[0] != TX_PARTITION_NONE &&
            xd->tree_type != CHROMA_PART)
          ++x->txfm_search_info.txb_split_count;
        if (block_signals_txsize(bsize) && xd->tree_type != CHROMA_PART) {
          const TX_SIZE max_tx_size = max_txsize_rect_lookup[bsize];
          update_partition_cdfs_and_counts(
              xd, 0, 0, max_tx_size, tile_data->allow_update_cdf, td->counts);
        }
      }
      if (xd->tree_type != CHROMA_PART)
        assert(
            IMPLIES(is_rect_tx(mbmi->tx_size), is_rect_tx_allowed(xd, mbmi)));
    } else {
      if (mbmi->tx_partition_type[0] != TX_PARTITION_NONE)
        ++x->txfm_search_info.txb_split_count;
    }

    if (xd->lossless[mbmi->segment_id]) {
      if (bsize > BLOCK_4X4) {
        const bool is_fsc = mbmi->fsc_mode[xd->tree_type == CHROMA_PART];
        const int bsize_group = size_group_lookup[bsize];
        if (is_inter || (!is_inter && is_fsc))
          update_cdf(xd->tile_ctx->lossless_tx_size_cdf[bsize_group][is_inter],
                     mbmi->tx_size != TX_4X4, 2);
      }
    }
  }

  if (is_inter_block(mbmi, xd->tree_type) && !xd->is_chroma_ref &&
      (is_cfl_allowed(cm->seq_params.enable_cfl_intra, xd) ||
       is_mhccp_allowed(cm, xd))) {
    av2_cfl_store_block(xd, mbmi->sb_type[xd->tree_type == CHROMA_PART],
                        mbmi->tx_size, cm->seq_params.cfl_ds_filter_index);
  }
  if (xd->tree_type == LUMA_PART) {
    const CommonModeInfoParams *const mi_params = &cm->mi_params;
    for (int y = 0; y < mi_height; y++) {
      for (int x_idx = 0; x_idx < mi_width; x_idx++) {
        if ((xd->mb_to_right_edge >> (3 + MI_SIZE_LOG2)) + mi_width > x_idx &&
            (xd->mb_to_bottom_edge >> (3 + MI_SIZE_LOG2)) + mi_height > y) {
          if (y == 0 && x_idx == 0) continue;
          const int mi_idx =
              get_alloc_mi_idx(mi_params, mi_row + y, mi_col + x_idx);
          xd->mi[x_idx + y * mis] = get_mi_alloc_entry(mi_params, mi_idx);
          xd->mi[x_idx + y * mis]->skip_txfm[PLANE_TYPE_Y] =
              xd->mi[0]->skip_txfm[PLANE_TYPE_Y];
        }
      }
    }
  }

  av2_mark_block_as_coded(xd, bsize, cm->sb_size);
}

void setup_block_rdmult(const AV2_COMP *const cpi, MACROBLOCK *const x,
                        int mi_row, int mi_col, BLOCK_SIZE bsize,
                        AQ_MODE aq_mode, MB_MODE_INFO *mbmi) {
  x->rdmult = cpi->rd.RDMULT;
  MACROBLOCKD *const xd = &x->e_mbd;
  if (aq_mode != NO_AQ && xd->tree_type != CHROMA_PART) {
    assert(mbmi != NULL);
    if (aq_mode == VARIANCE_AQ) {
      if (cpi->vaq_refresh) {
        const int energy = bsize <= BLOCK_16X16
                               ? x->mb_energy
                               : av2_log_block_var(cpi, x, bsize
#if CONFIG_MIXED_LOSSLESS_ENCODE
                                                   ,
                                                   mi_row, mi_col
#endif  // CONFIG_MIXED_LOSSLESS_ENCODE
                                 );
        mbmi->segment_id = energy;
      }
      x->rdmult = set_segment_rdmult(cpi, x, mbmi->segment_id);
    } else if (aq_mode == COMPLEXITY_AQ) {
      x->rdmult = set_segment_rdmult(cpi, x, mbmi->segment_id);
    } else if (aq_mode == CYCLIC_REFRESH_AQ) {
      // If segment is boosted, use rdmult for that segment.
      if (cyclic_refresh_segment_id_boosted(mbmi->segment_id))
        x->rdmult = av2_cyclic_refresh_get_rdmult(cpi->cyclic_refresh);
    }
  }

  const AV2_COMMON *const cm = &cpi->common;
  if (cm->delta_q_info.delta_q_present_flag) {
    x->rdmult =
        av2_get_hier_tpl_rdmult(cpi, x, bsize, mi_row, mi_col, x->rdmult);
  } else if (cpi->oxcf.algo_cfg.enable_tpl_model &&
             cpi->oxcf.q_cfg.deltaq_mode == DELTA_Q_OBJECTIVE &&
             cpi->oxcf.q_cfg.aq_mode == NO_AQ &&
             cpi->gf_group.index < MAX_TPL_FRAME_IDX &&
             cpi->gf_group.update_type[cpi->gf_group.index] ==
                 INTNL_ARF_UPDATE &&
             cpi->tpl_data.tpl_frame[cpi->gf_group.index].is_valid &&
             cpi->tpl_sb_rdmult_scaling_factors != NULL) {
    x->rdmult =
        av2_get_hier_tpl_rdmult(cpi, x, bsize, mi_row, mi_col, x->rdmult);
  }

  if (cpi->oxcf.tune_cfg.tuning == AVM_TUNE_SSIM) {
    av2_set_ssim_rdmult(cpi, &x->mv_costs, bsize, mi_row, mi_col, &x->rdmult);
  }
#if CONFIG_TUNE_VMAF
  else if (is_vmaf_tuning_mode(cpi->oxcf.tune_cfg.tuning)) {
    av2_set_vmaf_rdmult(cpi, x, bsize, mi_row, mi_col, &x->rdmult);
  }
#endif
}

void av2_set_offsets_without_segment_id(
    const AV2_COMP *const cpi, const TileInfo *const tile, MACROBLOCK *const x,
    int mi_row, int mi_col, BLOCK_SIZE bsize,
    const CHROMA_REF_INFO *chroma_ref_info) {
  const AV2_COMMON *const cm = &cpi->common;
  const int num_planes = av2_num_planes(cm);
  MACROBLOCKD *const xd = &x->e_mbd;
  assert(bsize < BLOCK_SIZES_ALL);
  const int mi_width = mi_size_wide[bsize];
  const int mi_height = mi_size_high[bsize];

  set_mode_info_offsets(&cpi->common.mi_params, &cpi->mbmi_ext_info, x, xd,
                        mi_row, mi_col);

  set_entropy_context(xd, mi_row, mi_col, num_planes, chroma_ref_info);

  // Set up destination pointers.
  av2_setup_dst_planes(xd->plane, &cm->cur_frame->buf, mi_row, mi_col, 0,
                       num_planes, chroma_ref_info);

  // Set up limit values for MV components.
  // Mv beyond the range do not produce new/different prediction block.
  av2_set_mv_limits(&cm->mi_params, &x->mv_limits, mi_row, mi_col, mi_height,
                    mi_width, cpi->oxcf.border_in_pixels);

  set_plane_n4(xd, mi_width, mi_height, num_planes, chroma_ref_info);

  // Set up distance of MB to edge of frame in 1/8th pel units.
  set_mi_row_col(cm, xd, tile, mi_row, mi_height, mi_col, mi_width,
                 cm->mi_params.mi_rows, cm->mi_params.mi_cols, chroma_ref_info);
  xd->mi[0]->chroma_mi_row_start = mi_row;
  xd->mi[0]->chroma_mi_col_start = mi_col;

  // Set up source buffers.
  av2_setup_src_planes(x, cpi->source, mi_row, mi_col, num_planes,
                       chroma_ref_info);

  xd->tile = *tile;
}

void av2_set_offsets(const AV2_COMP *const cpi, const TileInfo *const tile,
                     MACROBLOCK *const x, int mi_row, int mi_col,
                     BLOCK_SIZE bsize, const CHROMA_REF_INFO *chroma_ref_info) {
  const AV2_COMMON *const cm = &cpi->common;
  const struct segmentation *const seg = &cm->seg;
  MACROBLOCKD *const xd = &x->e_mbd;
  MB_MODE_INFO *mbmi;

  av2_set_offsets_without_segment_id(cpi, tile, x, mi_row, mi_col, bsize,
                                     chroma_ref_info);

  if (xd->tree_type == CHROMA_PART) {
    if (seg->enabled) {
      av2_init_plane_quantizers(cpi, x, xd->mi[0]->segment_id);
    }
    return;
  }

  // Setup segment ID.
  mbmi = xd->mi[0];
  if (xd->tree_type != CHROMA_PART) {
    mbmi->mi_row_start = mi_row;
    mbmi->mi_col_start = mi_col;
  }
  mbmi->segment_id = 0;

  if (seg->enabled) {
    if (seg->enabled && !cpi->vaq_refresh) {
      const uint8_t *const map =
          seg->update_map ? cpi->enc_seg.map : cm->last_frame_seg_map;
      mbmi->segment_id =
          map ? get_segment_id(&cm->mi_params, map, bsize, mi_row, mi_col) : 0;
    }
    av2_init_plane_quantizers(cpi, x, mbmi->segment_id);
  }
}

// Percent the dry-pass rdcost is inflated by before the wet pass uses it as an
// initial rd limit, to absorb the context drift between the passes.
#define TWO_PASS_WARMSTART_MARGIN_PCT 4

// Minimum block side (pixels) at which the intra-frame wet pass also evaluates
// PARTITION_NONE on blocks the dry pass split.
#define INTRA_WET_PASS_NONE_MIN_SIDE 32

// Dense index into unit_dry_rd's size dimension, biased by 1 so 0 means "no
// slot". Only sizes with both sides >= TWO_PASS_DRY_RD_MIN_1D are listed; the
// dry pass cannot produce the rest.
static const int8_t dry_rd_bsize_idx[BLOCK_SIZES_ALL] = {
  [BLOCK_16X16] = 1,    [BLOCK_16X32] = 2,    [BLOCK_32X16] = 3,
  [BLOCK_32X32] = 4,    [BLOCK_32X64] = 5,    [BLOCK_64X32] = 6,
  [BLOCK_64X64] = 7,    [BLOCK_64X128] = 8,   [BLOCK_128X64] = 9,
  [BLOCK_128X128] = 10, [BLOCK_16X64] = 11,   [BLOCK_64X16] = 12,
  [BLOCK_128X256] = 13, [BLOCK_256X128] = 14, [BLOCK_256X256] = 15,
};

// Slot for a block in the dry-pass rd grid, or -1 if the dry pass cannot have
// recorded it. The size is checked first, so blocks below the floor cost one
// table lookup.
static AVM_INLINE int dry_pass_rd_slot(BLOCK_SIZE sb_size, int mi_row,
                                       int mi_col, BLOCK_SIZE bsize) {
  if (bsize >= BLOCK_SIZES_ALL) return -1;
  const int size_idx = dry_rd_bsize_idx[bsize] - 1;
  // The table must agree with the real block dimensions.
  assert((size_idx >= 0) == (block_size_wide[bsize] >= TWO_PASS_DRY_RD_MIN_1D &&
                             block_size_high[bsize] >= TWO_PASS_DRY_RD_MIN_1D));
  assert(size_idx < TWO_PASS_DRY_RD_BSIZES);
  if (size_idx < 0) return -1;
  const int align_mask = (1 << TWO_PASS_DRY_RD_UNIT_LOG2) - 1;
  if ((mi_row | mi_col) & align_mask) return -1;
  const int gr =
      (mi_row & (mi_size_high[sb_size] - 1)) >> TWO_PASS_DRY_RD_UNIT_LOG2;
  const int gc =
      (mi_col & (mi_size_wide[sb_size] - 1)) >> TWO_PASS_DRY_RD_UNIT_LOG2;
  if (gr >= TWO_PASS_DRY_RD_SIDE || gc >= TWO_PASS_DRY_RD_SIDE) return -1;
  return (gr * TWO_PASS_DRY_RD_SIDE + gc) * TWO_PASS_DRY_RD_BSIZES + size_idx;
}

// Record the dry pass's best rdcost for this block. Keyed by position and by
// exact block size: rd cost scales with block area, so a smaller block's rdcost
// is not a valid bound for a larger one.
static AVM_INLINE void record_dry_pass_rd(MACROBLOCK *x, BLOCK_SIZE sb_size,
                                          int mi_row, int mi_col,
                                          BLOCK_SIZE bsize, int64_t rdcost) {
  if (rdcost <= 0 || rdcost == INT64_MAX) return;
  const int slot_idx = dry_pass_rd_slot(sb_size, mi_row, mi_col, bsize);
  if (slot_idx < 0) return;
  int64_t *const slot = &x->two_pass.unit_dry_rd[slot_idx];
  if (*slot == 0 || rdcost < *slot) *slot = rdcost;
}

// The wet pass's initial rd limit for this block: the dry pass's rdcost plus a
// margin, or 0 when the dry pass has no record for it.
static AVM_INLINE int64_t dry_pass_rd_bound(const MACROBLOCK *x,
                                            BLOCK_SIZE sb_size, int mi_row,
                                            int mi_col, BLOCK_SIZE bsize) {
  if (!x->two_pass.may_consume_dry_pass_info) return 0;
  const int slot_idx = dry_pass_rd_slot(sb_size, mi_row, mi_col, bsize);
  if (slot_idx < 0) return 0;
  const int64_t rd = x->two_pass.unit_dry_rd[slot_idx];
  if (rd <= 0) return 0;
  // Guard the multiply against overflow on very large rd values.
  if (rd > INT64_MAX / (100 + TWO_PASS_WARMSTART_MARGIN_PCT)) return 0;
  return rd * (100 + TWO_PASS_WARMSTART_MARGIN_PCT) / 100;
}

// The dry-pass block whose refs this wet-pass block reuses, or NULL.
static AVM_INLINE const DRY_PASS_BLOCK *find_dry_pass_block(const MACROBLOCK *x,
                                                            int mi_row,
                                                            int mi_col,
                                                            BLOCK_SIZE bsize) {
  if (!x->two_pass.may_consume_dry_pass_info ||
      x->e_mbd.tree_type != SHARED_PART) {
    return NULL;
  }
  for (int i = 0; i < x->two_pass.num_dry_reuse_blocks; i++) {
    const DRY_PASS_BLOCK *const b = &x->two_pass.dry_reuse_blocks[i];
    if (b->mi_row == mi_row && b->mi_col == mi_col && b->bsize == bsize) {
      return b;
    }
  }
  return NULL;
}

/*!\brief Interface for AV2 mode search for an individual coding block
 *
 * \ingroup partition_search
 * \callgraph
 * \callergraph
 * Searches prediction modes, transform, and coefficient coding modes for an
 * individual coding block. This function is the top-level interface that
 * directs the encoder to the proper mode search function, among these
 * implemented for inter/intra + rd/non-rd + non-skip segment/skip segment.
 *
 * \param[in]    cpi            Top-level encoder structure
 * \param[in]    td             Pointer to thread data
 * \param[in]    tile_data      Pointer to struct holding adaptive
 *                              data/contexts/models for the tile during
 *                              encoding
 * \param[in]    x              Pointer to structure holding all the data for
 *                              the current macroblock
 * \param[in]    mi_row         Row coordinate of the block in a step size of
 *                              MI_SIZE
 * \param[in]    mi_col         Column coordinate of the block in a step size of
 *                              MI_SIZE
 * \param[in]    rd_cost        Pointer to structure holding rate and distortion
 *                              stats for the current block
 * \param[in]    cur_region_type      Region type of the current block
 * \param[in]    sb_root_partition_info      Partition information of the
 * superblock \param[in]    bsize          Current block size \param[in]    ctx
 * Pointer to structure holding coding contexts and chosen modes for the current
 * block \param[in]    best_rd        Upper bound of rd cost of a valid
 * partition
 * \param[in]    multi_pass_mode     Multi-pass mode for the current superblock
 *                                   (identifies which pass of the two-pass
 *                                   partition search is active)
 * \param[in]    part_search_state   Pointer to the current partition search
 *                                   state; used to derive per-block two-pass
 *                                   flags. May be NULL when not applicable.
 * \param[in]    skip_inter_modes_by_none_part Skip the inter modes selected by
 *                                             is_intermode_selected() for
 *                                             prune_inter_modes_by_none_part.
 *
 * Nothing is returned. Instead, the chosen modes and contexts necessary
 * for reconstruction are stored in ctx, the rate-distortion stats are stored in
 * rd_cost. If no valid mode leading to rd_cost <= best_rd, the status will be
 * signalled by an INT64_MAX rd_cost->rdcost.
 */
static void pick_sb_modes(AV2_COMP *const cpi, ThreadData *td,
                          TileDataEnc *tile_data, MACROBLOCK *const x,
                          int mi_row, int mi_col, RD_STATS *rd_cost,
                          REGION_TYPE cur_region_type,
                          int sb_root_partition_info, BLOCK_SIZE bsize,
                          PICK_MODE_CONTEXT *ctx, RD_STATS best_rd,
                          SB_MULTI_PASS_MODE multi_pass_mode,
                          const PartitionSearchState *part_search_state,
                          bool skip_inter_modes_by_none_part) {
  if (best_rd.rdcost < 0) {
    ctx->rd_stats.rdcost = INT64_MAX;
    ctx->rd_stats.skip_txfm = 0;
    av2_invalid_rd_stats(rd_cost);
    return;
  }

  // Own the per-block two-pass flags here so every caller is covered.
  av2_set_two_pass_flags(cpi, x, multi_pass_mode, part_search_state);

  AV2_COMMON *const cm = &cpi->common;
  const int num_planes = av2_num_planes(cm);
  MACROBLOCKD *const xd = &x->e_mbd;
  int plane_type = (xd->tree_type == CHROMA_PART);
  assert(is_bsize_geq(bsize, cpi->common.mi_params.mi_alloc_bsize));

  av2_set_offsets(cpi, &tile_data->tile_info, x, mi_row, mi_col, bsize,
                  &ctx->chroma_ref_info);

  xd->mi[0]->region_type = cur_region_type;
  // set tree_type for each mbmi
  xd->mi[0]->tree_type = xd->tree_type;
  xd->mi[0]->sb_root_partition_info = sb_root_partition_info;
  xd->reduced_tx_part_set = cm->seq_params.reduced_tx_part_set;

  if (ctx->rd_mode_is_ready) {
    assert(ctx->mic.sb_type[plane_type] == bsize);
    assert(ctx->mic.partition == PARTITION_NONE);
    rd_cost->rate = ctx->rd_stats.rate;
    rd_cost->dist = ctx->rd_stats.dist;
    rd_cost->rdcost = ctx->rd_stats.rdcost;
    const int is_inter = is_inter_block(&ctx->mic, xd->tree_type);
    if (cm->seq_params.enable_refmvbank && is_inter) {
      av2_update_ref_mv_bank(cm, xd, 1, &ctx->mic);
    } else {
      decide_rmb_unit_update_count(cm, xd, &ctx->mic);
    }
    if (is_inter) av2_update_warp_param_bank(cm, xd, 0, &ctx->mic);
    return;
  }

  MB_MODE_INFO *mbmi;
  struct macroblock_plane *const p = x->plane;
  struct macroblockd_plane *const pd = xd->plane;
  const AQ_MODE aq_mode = cpi->oxcf.q_cfg.aq_mode;
  TxfmSearchInfo *txfm_info = &x->txfm_search_info;

  int i;

#if CONFIG_COLLECT_COMPONENT_TIMING
  start_timing(cpi, rd_pick_sb_modes_time);
#endif

  avm_clear_system_state();

  mbmi = xd->mi[0];
  mbmi->sb_type[plane_type] = bsize;
  if (xd->tree_type == SHARED_PART) mbmi->sb_type[PLANE_TYPE_UV] = bsize;
  mbmi->partition = PARTITION_NONE;
  mbmi->chroma_ref_info = ctx->chroma_ref_info;

#if CONFIG_RD_DEBUG
  mbmi->mi_row = mi_row;
  mbmi->mi_col = mi_col;
#endif

  // Sets up the tx_type_map buffer in MACROBLOCKD.
  xd->tx_type_map = txfm_info->tx_type_map_;
  xd->tx_type_map_stride = mi_size_wide[bsize];
  const BLOCK_SIZE chroma_bsize = get_bsize_base(xd, &ctx->mic, AVM_PLANE_U);
  xd->cctx_type_map = txfm_info->cctx_type_map_;
  xd->cctx_type_map_stride = mi_size_wide[chroma_bsize];

  for (i = 0; i < num_planes; ++i) {
    p[i].coeff = ctx->coeff[i];
    p[i].qcoeff = ctx->qcoeff[i];
    p[i].dqcoeff = ctx->dqcoeff[i];
    p[i].eobs = ctx->eobs[i];
    p[i].bobs = ctx->bobs[i];
    p[i].txb_entropy_ctx = ctx->txb_entropy_ctx[i];
  }

  for (i = 0; i < 2; ++i) pd[i].color_index_map = ctx->color_index_map[i];

  ctx->skippable = 0;
  x->reuse_inter_pred_y = 0;
  // Set to zero to make sure we do not use the previous encoded frame stats
  mbmi->skip_txfm[xd->tree_type == CHROMA_PART] = 0;
  // Reset skip mode flag.
  mbmi->skip_mode = 0;

  // In non-RD pickmode, skip redundant pixel variance scans in two cases:
  // 1) bsize == cm->sb_size when variance-based partitioning already populated
  //    x->source_variance.
  // 2) Exact zero-SAD static superblocks (force_zeromv_skip_for_sb_nonrd == 2),
  //    where try_exact_zeromv_skip_nonrd() exits before reading variance; if
  //    that early exit is not taken, av2_nonrd_pick_inter_mode_sb() computes
  //    x->source_variance lazily when UINT_MAX.
  if (!cpi->sf.rt_sf.use_nonrd_pickmode || bsize != cm->sb_size ||
      x->source_variance == UINT_MAX) {
    if (cpi->sf.rt_sf.use_nonrd_pickmode && xd->tree_type == SHARED_PART &&
        !frame_is_intra_only(cm) && mbmi->region_type != INTRA_REGION &&
        x->force_zeromv_skip_for_sb_nonrd == 2) {
      x->source_variance = UINT_MAX;
    } else {
      x->source_variance = av2_high_get_sby_perpixel_variance(
          cpi, &x->plane[0].src, bsize, xd->bd);
    }
  }

  // Initialize default mode evaluation params
  set_mode_eval_params(cpi, x, DEFAULT_EVAL);

  // Save rdmult before it might be changed, so it can be restored later.
  const int orig_rdmult = x->rdmult;
  setup_block_rdmult(cpi, x, mi_row, mi_col, bsize, aq_mode, mbmi);

  // For VARIANCE_AQ, segment id is set in setup_block_rdmult().
  // Thus plane quantizers need to initialized again
  if (cpi->oxcf.q_cfg.aq_mode == VARIANCE_AQ && cpi->vaq_refresh)
    av2_init_plane_quantizers(cpi, x, mbmi->segment_id);

  // Set error per bit for current rdmult
  av2_set_error_per_bit(&x->mv_costs, x->rdmult);
  av2_rd_cost_update(x->rdmult, &best_rd);

  const int super_block_upper_left = ((mi_row & (cm->mib_size - 1)) == 0) &&
                                     ((mi_col & (cm->mib_size - 1)) == 0);

  if (!super_block_upper_left) {
    xd->mi[0]->current_qindex = x->qindex_without_seg_delta;
  }
  get_qindex_with_offsets(cm, x->qindex, xd->mi[0]->final_qindex_dc,
                          xd->mi[0]->final_qindex_ac);

  // Find best coding mode & reconstruct the MB so it is available
  // as a predictor for MBs that follow in the SB
  if (frame_is_intra_only(cm) || mbmi->region_type == INTRA_REGION) {
#if CONFIG_COLLECT_COMPONENT_TIMING
    start_timing(cpi, av2_rd_pick_intra_mode_sb_time);
#endif
    if (cpi->sf.rt_sf.use_nonrd_pickmode && xd->tree_type == SHARED_PART) {
      if (cpi->sf.rt_sf.hybrid_intra_pickmode_nonrd && bsize < BLOCK_16X16) {
        av2_rd_pick_intra_mode_sb(cpi, td, x, rd_cost, bsize, ctx,
                                  best_rd.rdcost);
      } else {
        av2_nonrd_pick_intra_mode(cpi, x, rd_cost, bsize, ctx);
      }
    } else {
      av2_rd_pick_intra_mode_sb(cpi, td, x, rd_cost, bsize, ctx,
                                best_rd.rdcost);
    }
#if CONFIG_COLLECT_COMPONENT_TIMING
    end_timing(cpi, av2_rd_pick_intra_mode_sb_time);
#endif
  } else {
#if CONFIG_COLLECT_COMPONENT_TIMING
    start_timing(cpi, av2_rd_pick_inter_mode_sb_time);
#endif
    if (segfeature_active(&cm->seg, mbmi->segment_id, SEG_LVL_SKIP)) {
      if (cpi->sf.rt_sf.use_nonrd_pickmode && xd->tree_type == SHARED_PART) {
        av2_nonrd_pick_inter_mode_sb_seg_skip(cpi, tile_data, x, rd_cost, bsize,
                                              ctx);
      } else {
        // SEG_LVL_SKIP blocks bypass the dry-pass shortcuts by design.
        av2_rd_pick_inter_mode_sb_seg_skip(cpi, x, mi_row, mi_col, rd_cost,
                                           bsize, ctx, best_rd.rdcost);
      }
    } else if (cpi->sf.rt_sf.use_nonrd_pickmode &&
               xd->tree_type == SHARED_PART) {
      av2_nonrd_pick_inter_mode_sb(cpi, tile_data, x, rd_cost, bsize, ctx);
    } else {
      // Wet pass: start from the dry pass's rd for this block plus a margin, so
      // pruning bites from the first candidate. The bound can be violated
      // because the two passes see different contexts, so if it leaves the
      // block with no valid mode the search is re-run once with the original
      // limit.
      const int64_t warmstart_bound =
          dry_pass_rd_bound(x, cm->sb_size, mi_row, mi_col, bsize);
      const bool warmstart_applied =
          warmstart_bound > 0 && warmstart_bound < best_rd.rdcost;
      x->two_pass.cur_dry_pass_rd = 0;
      if (x->two_pass.may_consume_dry_pass_info) {
        const int slot_idx =
            dry_pass_rd_slot(cm->sb_size, mi_row, mi_col, bsize);
        if (slot_idx >= 0)
          x->two_pass.cur_dry_pass_rd = x->two_pass.unit_dry_rd[slot_idx];
      }
      // Try the reused dry-pass refs first; fall back to the full search.
      x->two_pass.dry_reuse = find_dry_pass_block(x, mi_row, mi_col, bsize);
      av2_rd_pick_inter_mode_sb(
          cpi, tile_data, x, rd_cost, bsize, ctx,
          warmstart_applied ? warmstart_bound : best_rd.rdcost,
          skip_inter_modes_by_none_part);
      if ((warmstart_applied || x->two_pass.dry_reuse) &&
          rd_cost->rate == INT_MAX) {
        x->two_pass.dry_reuse = NULL;
        av2_rd_pick_inter_mode_sb(cpi, tile_data, x, rd_cost, bsize, ctx,
                                  best_rd.rdcost,
                                  skip_inter_modes_by_none_part);
      }
      x->two_pass.dry_reuse = NULL;
    }
    // Dry pass: record the rd it achieved, to bound the wet pass on this block.
    if (x->two_pass.apply_dry_pass_shortcuts && rd_cost->rate != INT_MAX) {
      record_dry_pass_rd(x, cm->sb_size, mi_row, mi_col, bsize,
                         rd_cost->rdcost);
    }
#if CONFIG_COLLECT_COMPONENT_TIMING
    end_timing(cpi, av2_rd_pick_inter_mode_sb_time);
#endif
  }

  const int is_inter = is_inter_block(mbmi, xd->tree_type);
  // Dry pass: remember whether this block chose intra. A block that found no
  // mode says nothing, so it keeps the value of its enclosing block.
  if (x->two_pass.apply_dry_pass_shortcuts && rd_cost->rate != INT_MAX &&
      is_bsize_geq(bsize, x->two_pass.dry_pass_lite_below)) {
    x->two_pass.dry_pass_lite_parent_intra = !is_inter;
  }
  if (cm->seq_params.enable_refmvbank && is_inter) {
    av2_update_ref_mv_bank(cm, xd, 1, mbmi);
  } else {
    decide_rmb_unit_update_count(cm, xd, mbmi);
  }

  if (is_inter) av2_update_warp_param_bank(cm, xd, 0, mbmi);

  // Examine the resulting rate and for AQ mode 2 make a segment choice.
  if (rd_cost->rate != INT_MAX && aq_mode == COMPLEXITY_AQ &&
      bsize >= BLOCK_16X16 && xd->tree_type != CHROMA_PART) {
    av2_caq_select_segment(cpi, x, bsize, mi_row, mi_col, rd_cost->rate);
  }

  x->rdmult = orig_rdmult;

  // TODO(jingning) The rate-distortion optimization flow needs to be
  // refactored to provide proper exit/return handle.
  if (rd_cost->rate == INT_MAX) rd_cost->rdcost = INT64_MAX;

  ctx->rd_stats.rate = rd_cost->rate;
  ctx->rd_stats.dist = rd_cost->dist;
  ctx->rd_stats.rdcost = rd_cost->rdcost;

#if CONFIG_COLLECT_COMPONENT_TIMING
  end_timing(cpi, rd_pick_sb_modes_time);
#endif
}

static void update_skip_drl_index_stats(int max_drl_bits, FRAME_CONTEXT *fc,
                                        FRAME_COUNTS *counts,
                                        const MB_MODE_INFO *mbmi) {
#if !CONFIG_ENTROPY_STATS
  (void)counts;
#endif  // !CONFIG_ENTROPY_STATS
  assert(have_drl_index(mbmi->mode));
  assert(get_ref_mv_idx(mbmi, 0) < max_drl_bits + 1);
  assert(get_ref_mv_idx(mbmi, 1) < max_drl_bits + 1);

  for (int idx = 0; idx < max_drl_bits; ++idx) {
    avm_cdf_prob *drl_cdf = fc->skip_drl_cdf[AVMMIN(idx, 2)];
    update_cdf(drl_cdf, mbmi->ref_mv_idx[0] != idx, 2);
#if CONFIG_ENTROPY_STATS
    counts->skip_drl_cnts[AVMMIN(idx, 2)][mbmi->ref_mv_idx[0] != idx]++;
#endif  // CONFIG_ENTROPY_STATS
    if (mbmi->ref_mv_idx[0] == idx) break;
  }
}

static void update_tip_drl_index_stats(int max_drl_bits, FRAME_CONTEXT *fc,
                                       FRAME_COUNTS *counts,
                                       const MB_MODE_INFO *mbmi) {
#if !CONFIG_ENTROPY_STATS
  (void)counts;
#endif  // !CONFIG_ENTROPY_STATS
  assert(have_drl_index(mbmi->mode));
  assert(get_ref_mv_idx(mbmi, 0) < max_drl_bits + 1);
  assert(get_ref_mv_idx(mbmi, 1) < max_drl_bits + 1);
  for (int idx = 0; idx < max_drl_bits; ++idx) {
    avm_cdf_prob *drl_cdf = fc->tip_drl_cdf[AVMMIN(idx, 2)];
    update_cdf(drl_cdf, mbmi->ref_mv_idx[0] != idx, 2);
#if CONFIG_ENTROPY_STATS
    counts->tip_drl_mode[AVMMIN(idx, 2)][mbmi->ref_mv_idx[0] != idx]++;
#endif  // CONFIG_ENTROPY_STATS
    if (mbmi->ref_mv_idx[0] == idx) break;
  }
}

static void update_drl_index_stats(int max_drl_bits, const int16_t mode_ctx,
                                   FRAME_CONTEXT *fc, FRAME_COUNTS *counts,
                                   const MB_MODE_INFO *mbmi) {
  if (is_tip_ref_frame(mbmi->ref_frame[0])) {
    update_tip_drl_index_stats(max_drl_bits, fc, counts, mbmi);
    return;
  }

#if !CONFIG_ENTROPY_STATS
  (void)counts;
#endif  // !CONFIG_ENTROPY_STATS
  assert(have_drl_index(mbmi->mode));
  assert(IMPLIES(mbmi->mode == WARPMV, 0));

  assert(mbmi->ref_mv_idx[0] < max_drl_bits + 1);
  assert(mbmi->ref_mv_idx[1] < max_drl_bits + 1);
  for (int ref = 0; ref < 1 + has_second_drl(mbmi); ++ref) {
    for (int idx = 0; idx < max_drl_bits; ++idx) {
      avm_cdf_prob *drl_cdf = av2_get_drl_cdf(mbmi, fc, mode_ctx, idx);
      if (ref && mbmi->ref_frame[0] == mbmi->ref_frame[1] &&
          mbmi->mode == NEAR_NEARMV && idx <= mbmi->ref_mv_idx[0])
        continue;
#if CONFIG_ENTROPY_STATS
      int drl_ctx = av2_drl_ctx(mode_ctx);
      counts->drl_mode[AVMMIN(idx, 2)][drl_ctx][mbmi->ref_mv_idx[ref] != idx]++;
#endif  // CONFIG_ENTROPY_STATS
      update_cdf(drl_cdf, mbmi->ref_mv_idx[ref] != idx, 2);
      if (mbmi->ref_mv_idx[ref] == idx) break;
    }
  }
}

// Update the stats for compound weighted prediction
static void update_cwp_idx_stats(FRAME_CONTEXT *fc, FRAME_COUNTS *counts,
                                 const AV2_COMMON *const cm, MACROBLOCKD *xd) {
#if !CONFIG_ENTROPY_STATS
  (void)counts;
#endif  // !CONFIG_ENTROPY_STATS
  const MB_MODE_INFO *mbmi = xd->mi[0];

  assert(mbmi->cwp_idx >= CWP_MIN && mbmi->cwp_idx <= CWP_MAX);
  int bit_cnt = 0;
  const int ctx = 0;

  int8_t final_idx = get_cwp_coding_idx(mbmi->cwp_idx, 1, cm, mbmi);
  for (int idx = 0; idx < MAX_CWP_NUM - 1; ++idx) {
#if CONFIG_ENTROPY_STATS
    counts->cwp_idx[bit_cnt][final_idx != idx]++;
#endif  // CONFIG_ENTROPY_STATS
    update_cdf(fc->cwp_idx_cdf[ctx][bit_cnt], final_idx != idx, 2);
    if (final_idx == idx) break;
    ++bit_cnt;
  }
}

static void update_warp_delta_param_stats(int index, int coded_value,
#if CONFIG_ENTROPY_STATS
                                          FRAME_COUNTS *counts,
#endif  // CONFIG_ENTROPY_STATS
                                          FRAME_CONTEXT *fc,
                                          int max_coded_index) {
  assert(2 <= index && index <= 5);
  int index_type = (index == 2 || index == 5) ? 0 : 1;
  int coded_value_low_max = (WARP_DELTA_NUMSYMBOLS_LOW - 1);

  update_cdf(
      fc->warp_delta_param_cdf[index_type],
      coded_value >= coded_value_low_max ? coded_value_low_max : coded_value,
      WARP_DELTA_NUMSYMBOLS_LOW);

  if (max_coded_index >= WARP_DELTA_NUMSYMBOLS_LOW &&
      coded_value >= coded_value_low_max) {
    update_cdf(fc->warp_delta_param_high_cdf[index_type], coded_value - 7,
               WARP_DELTA_NUMSYMBOLS_HIGH);
  }

#if CONFIG_ENTROPY_STATS
  const int low_coded_value =
      coded_value >= coded_value_low_max ? coded_value_low_max : coded_value;
  counts->warp_delta_param[index_type][low_coded_value]++;
  if (max_coded_index >= WARP_DELTA_NUMSYMBOLS_LOW &&
      coded_value >= coded_value_low_max) {
    counts->warp_delta_param_high[index_type][coded_value - 7]++;
  }
#endif  // CONFIG_ENTROPY_STATS
}

static void update_warp_delta_stats(const AV2_COMMON *cm,
                                    const MB_MODE_INFO *mbmi,
                                    const MB_MODE_INFO_EXT *mbmi_ext,
#if CONFIG_ENTROPY_STATS
                                    FRAME_COUNTS *counts,
#endif  // CONFIG_ENTROPY_STATS
                                    FRAME_CONTEXT *fc) {

  if (mbmi->max_num_warp_candidates > 1) {
    assert(mbmi->warp_ref_idx < mbmi->max_num_warp_candidates);
    int max_idx_bits = mbmi->max_num_warp_candidates - 1;
    for (int bit_idx = 0; bit_idx < max_idx_bits; ++bit_idx) {
      avm_cdf_prob *warp_ref_idx_cdf = av2_get_warp_ref_idx_cdf(fc, bit_idx);
      update_cdf(warp_ref_idx_cdf, mbmi->warp_ref_idx != bit_idx, 2);
      if (mbmi->warp_ref_idx == bit_idx) break;
    }
  }
  if (allow_warp_parameter_signaling(cm, mbmi)) {
    const WarpedMotionParams *params = &mbmi->wm_params[0];
    WarpedMotionParams base_params;
    av2_get_warp_base_params(
        cm, mbmi, &base_params, NULL,
        mbmi_ext->warp_param_stack[av2_ref_frame_type(mbmi->ref_frame)]);
    assert(mbmi->six_param_warp_model_flag ==
           get_default_six_param_flag(cm, mbmi));

    update_cdf(fc->warp_precision_idx_cdf[mbmi->sb_type[PLANE_TYPE_Y]],
               mbmi->warp_precision_idx, NUM_WARP_PRECISION_MODES);

    // The RDO stage should not give us a model which is not warpable.
    // Such models can still be signalled, but are effectively useless
    // as we'll just fall back to translational motion
    assert(!params->invalid);
    int step_size = 0;
    int max_coded_index = 0;
    get_warp_model_steps(mbmi, &step_size, &max_coded_index);

    for (uint8_t index = 2; index < (mbmi->six_param_warp_model_flag ? 6 : 4);
         index++) {
      int32_t value = params->wmmat[index] - base_params.wmmat[index];
      int coded_value = (value / step_size);
      assert(abs(coded_value) <= max_coded_index);
      update_warp_delta_param_stats(index, abs(coded_value),
#if CONFIG_ENTROPY_STATS
                                    counts,
#endif  // CONFIG_ENTROPY_STATS
                                    fc, max_coded_index);
      // update sign context
      if (coded_value) {
        update_cdf(fc->warp_param_sign_cdf, coded_value < 0, 2);
      }
    }
  }
}

static void update_stats(const AV2_COMMON *const cm, ThreadData *td) {
  MACROBLOCK *x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  const MB_MODE_INFO_EXT *const mbmi_ext = x->mbmi_ext;
  const CurrentFrame *const current_frame = &cm->current_frame;
  const BLOCK_SIZE bsize = mbmi->sb_type[xd->tree_type == CHROMA_PART];
  FRAME_CONTEXT *fc = xd->tile_ctx;
  const int inter_block = mbmi->ref_frame[0] != INTRA_FRAME;
  if (!bru_is_sb_active(cm, xd->mi_col, xd->mi_row)) return;
  if (cm->bridge_frame_info.is_bridge_frame) return;

  if (mbmi->region_type != INTRA_REGION && is_skip_mode_allowed(cm, xd)) {
    const int skip_mode_ctx = av2_get_skip_mode_context(xd);
#if CONFIG_ENTROPY_STATS
    td->counts->skip_mode_cnts[skip_mode_ctx][mbmi->skip_mode]++;
#endif
    update_cdf(fc->skip_mode_cdfs[skip_mode_ctx], mbmi->skip_mode, 2);
  }

  const int use_intrabc = is_intrabc_block(mbmi, xd->tree_type);
  if (!mbmi->skip_mode && !frame_is_intra_only(cm) &&
      mbmi->region_type != INTRA_REGION &&
      mbmi->sb_type[PLANE_TYPE_Y] != BLOCK_4X4) {
    const int intra_inter_ctx = av2_get_intra_inter_context(xd);
#if CONFIG_ENTROPY_STATS
    td->counts->intra_inter[intra_inter_ctx][inter_block]++;
#endif  // CONFIG_ENTROPY_STATS
    int update_inter_intra_cdf_flag = 1;
    if (mbmi->tree_type == SHARED_PART &&
        mbmi->region_type == MIXED_INTER_INTRA_REGION &&
        mbmi->chroma_ref_info.offset_started) {
      update_inter_intra_cdf_flag = 0;
    }
    if (update_inter_intra_cdf_flag)
      update_cdf(fc->intra_inter_cdf[intra_inter_ctx], inter_block, 2);
  }
  if (!inter_block && av2_allow_intrabc(cm, xd, bsize) &&
      xd->tree_type != CHROMA_PART) {
    const int intrabc_ctx = get_intrabc_ctx(xd);
    update_cdf(fc->intrabc_cdf[intrabc_ctx], use_intrabc, 2);
#if CONFIG_ENTROPY_STATS
    ++td->counts->intrabc[intrabc_ctx][use_intrabc];
#endif  // CONFIG_ENTROPY_STATS
  }

  if (inter_block || (!inter_block && use_intrabc)) {
    const int skip_ctx = av2_get_skip_txfm_context(xd);
#if CONFIG_ENTROPY_STATS
    td->counts
        ->skip_txfm[skip_ctx][mbmi->skip_txfm[xd->tree_type == CHROMA_PART]]++;
#endif
    update_cdf(fc->skip_txfm_cdfs[skip_ctx],
               mbmi->skip_txfm[xd->tree_type == CHROMA_PART], 2);
  }

#if CONFIG_ENTROPY_STATS
  // delta quant applies to both intra and inter
  const int super_block_upper_left = ((xd->mi_row & (cm->mib_size - 1)) == 0) &&
                                     ((xd->mi_col & (cm->mib_size - 1)) == 0);
  const DeltaQInfo *const delta_q_info = &cm->delta_q_info;
  if (delta_q_info->delta_q_present_flag &&
      (bsize != cm->sb_size ||
       !mbmi->skip_txfm[xd->tree_type == CHROMA_PART]) &&
      super_block_upper_left) {
    const int dq = (mbmi->current_qindex - xd->current_base_qindex) /
                   delta_q_info->delta_q_res;
    const int absdq = abs(dq);
    for (int i = 0; i < AVMMIN(absdq, DELTA_Q_SMALL); ++i) {
      td->counts->delta_q[i][1]++;
    }
    if (absdq < DELTA_Q_SMALL) td->counts->delta_q[absdq][0]++;
  }
#endif
  if (!is_inter_block(mbmi, xd->tree_type)) {
    av2_sum_intra_stats(cm, td->counts, xd, mbmi);
  }
  if (av2_allow_intrabc(cm, xd, bsize) && xd->tree_type != CHROMA_PART) {
    if (use_intrabc) {
      const int_mv ref_mv = mbmi_ext->ref_mv_stack[INTRA_FRAME][0].this_mv;
      MV mv_diff;
      MV low_prec_ref_mv = ref_mv.as_mv;
      if (mbmi->pb_mv_precision < MV_PRECISION_HALF_PEL)
        lower_mv_precision(&low_prec_ref_mv, mbmi->pb_mv_precision);
      mv_diff.row = mbmi->mv[0].as_mv.row - low_prec_ref_mv.row;
      mv_diff.col = mbmi->mv[0].as_mv.col - low_prec_ref_mv.col;

      assert(is_this_mv_precision_compliant(mbmi->mv[0].as_mv,
                                            mbmi->pb_mv_precision));
      assert(is_this_mv_precision_compliant(mv_diff, mbmi->pb_mv_precision));

      av2_update_mv_stats(&fc->ndvc, mv_diff, mbmi->pb_mv_precision, 0);
    }
    if (use_intrabc) {
      update_cdf(fc->intrabc_mode_cdf, mbmi->intrabc_mode, 2);
#if CONFIG_ENTROPY_STATS
      ++td->counts->intrabc_mode[mbmi->intrabc_mode];
#endif  // CONFIG_ENTROPY_STATS
      assert(mbmi->intrabc_drl_idx < cm->features.max_bvp_drl_bits + 1);

      if (is_intraBC_bv_precision_active(cm, mbmi->intrabc_mode)) {
        int index = av2_intraBc_precision_to_index[mbmi->pb_mv_precision];
        assert(index < av2_intraBc_precision_sets.num_precisions);
        assert(index < NUM_ALLOWED_BV_PRECISIONS);
        update_cdf(fc->intrabc_bv_precision_cdf[0], index,
                   av2_intraBc_precision_sets.num_precisions);
      }

      if (av2_allow_intrabc_morph_pred(cm)) {
        const int morph_pred_ctx = get_morph_pred_ctx(xd);
        update_cdf(fc->morph_pred_cdf[morph_pred_ctx], mbmi->morph_pred, 2);
#if CONFIG_ENTROPY_STATS
        ++td->counts->morph_pred_count[morph_pred_ctx][mbmi->morph_pred];
#endif  // CONFIG_ENTROPY_STATS

      } else {
        assert(mbmi->morph_pred == 0);
      }
    }
  }

  if (mbmi->skip_mode && have_drl_index(mbmi->mode)) {
    FRAME_COUNTS *const counts = td->counts;
    update_skip_drl_index_stats(cm->features.max_drl_bits, fc, counts, mbmi);
  }

  if (mbmi->skip_mode && switchable_refinemv_flag(cm, mbmi)) {
    const int refinemv_ctx = av2_get_refinemv_context(cm, xd, bsize);
    update_cdf(fc->refinemv_flag_cdf[refinemv_ctx], mbmi->refinemv_flag,
               REFINEMV_NUM_MODES);
  }

  if (frame_is_intra_only(cm) || mbmi->skip_mode) return;

  FRAME_COUNTS *const counts = td->counts;

  if (inter_block) {
    const MV_REFERENCE_FRAME ref0 = mbmi->ref_frame[0];
    const MV_REFERENCE_FRAME ref1 = mbmi->ref_frame[1];

    if (is_tip_allowed(cm, xd)) {
      const int tip_ctx = get_tip_ctx(xd);
      update_cdf(fc->tip_cdf[tip_ctx], is_tip_ref_frame(ref0), 2);
#if CONFIG_ENTROPY_STATS
      ++counts->tip_ref[tip_ctx][is_tip_ref_frame(ref0)];
#endif
    }

    if (current_frame->reference_mode == REFERENCE_MODE_SELECT &&
        !is_tip_ref_frame(ref0)) {
      if (is_comp_ref_allowed(bsize)) {
#if CONFIG_ENTROPY_STATS
        counts->comp_inter[av2_get_reference_mode_context(cm, xd)]
                          [has_second_ref(mbmi)]++;
#endif  // CONFIG_ENTROPY_STATS
        update_cdf(av2_get_reference_mode_cdf(cm, xd), has_second_ref(mbmi), 2);
      }
    }

    if (!cm->bru.enabled || cm->ref_frames_info.num_total_refs > 2) {
      if (has_second_ref(mbmi)) {
        const int n_refs = cm->ref_frames_info.num_total_refs;
        int n_bits = 0;
        int may_have_same_ref_comp =
            cm->ref_frames_info.num_same_ref_compound > 0;
        assert(ref0 < ref1 + may_have_same_ref_comp);
        for (int i = 0;
             (i < n_refs + n_bits - 2 || may_have_same_ref_comp) && n_bits < 2;
             i++) {
          const int bit =
              ((n_bits == 0) && (ref0 == i)) || ((n_bits == 1) && (ref1 == i));
          if (cm->bru.enabled && i == cm->bru.update_ref_idx) {
            continue;  // skip inter on bru ref
          }
          const int bit_type = n_bits == 0 ? -1
                                           : av2_get_compound_ref_bit_type(
                                                 &cm->ref_frames_info, ref0, i);
          int implicit_ref_bit = n_bits == 0 && i >= RANKED_REF0_TO_PRUNE - 1;
          implicit_ref_bit |=
              n_bits == 0 && i >= n_refs - 2 &&
              i + 1 >= cm->ref_frames_info.num_same_ref_compound;
          if (!implicit_ref_bit) {
            update_cdf(
                av2_get_pred_cdf_compound_ref(xd, i, n_bits, bit_type, n_refs),
                bit, 2);
#if CONFIG_ENTROPY_STATS
            if (n_bits == 0) {
              counts->comp_ref0[av2_get_ref_pred_context(xd, i, n_refs)][i]
                               [bit]++;
            } else {
              counts->comp_ref1[av2_get_ref_pred_context(xd, i, n_refs)]
                               [bit_type][i][bit]++;
            }
#endif  // CONFIG_ENTROPY_STATS
          }
          n_bits += bit;
          if (i < cm->ref_frames_info.num_same_ref_compound &&
              may_have_same_ref_comp) {
            may_have_same_ref_comp =
                !bit && i + 1 < cm->ref_frames_info.num_same_ref_compound;
            i -= bit;
          } else {
            may_have_same_ref_comp = 0;
          }
        }
      } else if (!is_tip_ref_frame(ref0)) {
        const int n_refs = cm->ref_frames_info.num_total_refs;
        const MV_REFERENCE_FRAME ref0_nrs = mbmi->ref_frame[0];
        for (int i = 0; i < n_refs - 1; i++) {
          const int bit = ref0_nrs == i;
          if (cm->bru.enabled && i == cm->bru.update_ref_idx) {
            continue;  // skip inter on bru ref
          }
          update_cdf(av2_get_pred_cdf_single_ref(xd, i, n_refs), bit, 2);
#if CONFIG_ENTROPY_STATS
          counts->single_ref[av2_get_ref_pred_context(xd, i, n_refs)][i][bit]++;
#endif  // CONFIG_ENTROPY_STATS
          if (bit) break;
        }
      }
    }

    if (cm->features.enable_bawp &&
        av2_allow_bawp(cm, mbmi, xd->mi_row, xd->mi_col)) {
      update_cdf(fc->bawp_cdf[0], mbmi->bawp_flag[0] > 0, 2);
      if (mbmi->bawp_flag[0] > 0 && av2_allow_explicit_bawp(mbmi)) {
        const int ctx_index =
            (mbmi->mode == NEARMV)
                ? 0
                : ((mbmi->mode == NEWMV && mbmi->use_amvd) ? 1 : 2);

        update_cdf(fc->explicit_bawp_cdf[ctx_index], mbmi->bawp_flag[0] > 1, 2);
        if (mbmi->bawp_flag[0] > 1) {
          update_cdf(fc->explicit_bawp_scale_cdf, mbmi->bawp_flag[0] - 2,
                     EXPLICIT_BAWP_SCALE_CNT);
        }
      }
      if (!cm->seq_params.monochrome && xd->is_chroma_ref &&
          mbmi->bawp_flag[0]) {
        update_cdf(fc->bawp_cdf[1], mbmi->bawp_flag[1] == 1, 2);
      }
#if CONFIG_ENTROPY_STATS
      counts->bawp[mbmi->bawp_flag[0] == 1]++;
#endif  // CONFIG_ENTROPY_STATS
    }

    const int allowed_motion_modes = motion_mode_allowed(
        cm, xd, mbmi_ext->ref_mv_stack[mbmi->ref_frame[0]], mbmi);
    MOTION_MODE motion_mode = mbmi->motion_mode;

    bool continue_motion_mode_signaling = (mbmi->mode == WARPMV) ? false : true;

    assert(IMPLIES(mbmi->mode == WARPMV, mbmi->motion_mode == WARP_DELTA));

    if (continue_motion_mode_signaling &&
        is_warp_newmv_allowed(cm, xd, mbmi, bsize) &&
        mbmi->mode == WARP_NEWMV) {
      continue_motion_mode_signaling =
          (allowed_motion_modes & (1 << WARP_CAUSAL)) ||
          (allowed_motion_modes & (1 << WARP_DELTA));

      if (continue_motion_mode_signaling &&
          allowed_motion_modes & (1 << WARP_EXTEND)) {
        const int ctx = av2_get_warp_extend_ctx(xd);
#if CONFIG_ENTROPY_STATS
        counts->warp_extend[ctx][mbmi->motion_mode == WARP_EXTEND]++;
#endif
        update_cdf(fc->warp_extend_cdf[ctx], mbmi->motion_mode == WARP_EXTEND,
                   2);
        if (motion_mode == WARP_EXTEND) {
          continue_motion_mode_signaling = false;
        }
      }

      if (continue_motion_mode_signaling &&
          (allowed_motion_modes & (1 << WARP_DELTA)) &&
          (allowed_motion_modes & (1 << WARP_CAUSAL))) {
        const int ctx = av2_get_warp_causal_ctx(xd);
        const int use_warp_causal = (mbmi->motion_mode == WARP_CAUSAL);
#if CONFIG_ENTROPY_STATS
        counts->warp_causal_cnt[ctx][use_warp_causal]++;
#endif
        update_cdf(fc->warp_causal_cdf[ctx], use_warp_causal, 2);
      }

      continue_motion_mode_signaling = false;
    }

    if (continue_motion_mode_signaling &&
        (allowed_motion_modes & (1 << INTERINTRA))) {
      const int bsize_group = size_group_lookup[bsize];
#if CONFIG_ENTROPY_STATS
      counts->interintra[bsize_group][motion_mode == INTERINTRA]++;
#endif
      update_cdf(fc->interintra_cdf[bsize_group], motion_mode == INTERINTRA, 2);

      if (motion_mode == INTERINTRA) {
#if CONFIG_ENTROPY_STATS
        counts->interintra_mode[bsize_group][mbmi->interintra_mode]++;
#endif
        update_cdf(fc->interintra_mode_cdf[bsize_group], mbmi->interintra_mode,
                   INTERINTRA_MODES);
        if (av2_is_wedge_used(bsize)) {
#if CONFIG_ENTROPY_STATS
          counts->wedge_interintra[mbmi->use_wedge_interintra]++;
#endif
          update_cdf(fc->wedge_interintra_cdf, mbmi->use_wedge_interintra, 2);
          if (mbmi->use_wedge_interintra) {
            update_wedge_mode_cdf(fc, bsize, mbmi->interintra_wedge_index
#if CONFIG_ENTROPY_STATS
                                  ,
                                  counts
#endif  // CONFIG_ENTROPY_STATS
            );
          }
        }
        continue_motion_mode_signaling = false;
      }
    }

    if (continue_motion_mode_signaling &&
        (allowed_motion_modes & (1 << WARP_CAUSAL))) {
      const int ctx = av2_get_warp_causal_ctx(xd);
      const int use_warp_causal = (mbmi->motion_mode == WARP_CAUSAL);
#if CONFIG_ENTROPY_STATS
      counts->warp_causal_cnt[ctx][use_warp_causal]++;
#endif
      update_cdf(fc->warp_causal_cdf[ctx], use_warp_causal, 2);
    }

    if (motion_mode == WARP_DELTA) {
      update_warp_delta_stats(cm, mbmi, mbmi_ext,
#if CONFIG_ENTROPY_STATS
                              counts,
#endif  // CONFIG_ENTROPY_STATS
                              fc);
      // The following line is commented out to remove a spurious
      // static analysis warning. Uncomment when adding a new motion mode
      // continue_motion_mode_signaling = false;
    }

    if (allow_warp_inter_intra(mbmi)) {
      const int bsize_group = size_group_lookup[bsize];
      update_cdf(fc->warp_interintra_cdf[bsize_group], mbmi->warp_inter_intra,
                 2);

      if (mbmi->warp_inter_intra) {
#if CONFIG_ENTROPY_STATS
        counts->interintra_mode[bsize_group][mbmi->interintra_mode]++;
#endif
        update_cdf(fc->interintra_mode_cdf[bsize_group], mbmi->interintra_mode,
                   INTERINTRA_MODES);
        if (av2_is_wedge_used(bsize)) {
#if CONFIG_ENTROPY_STATS
          counts->wedge_interintra[mbmi->use_wedge_interintra]++;
#endif
          update_cdf(fc->wedge_interintra_cdf, mbmi->use_wedge_interintra, 2);
          if (mbmi->use_wedge_interintra) {
            update_wedge_mode_cdf(fc, bsize, mbmi->interintra_wedge_index
#if CONFIG_ENTROPY_STATS
                                  ,
                                  counts
#endif  // CONFIG_ENTROPY_STATS
            );
          }
        }
      }
    }

    if (allow_warpmv_with_mvd_coding(cm, mbmi)) {
#if CONFIG_ENTROPY_STATS
      counts->warpmv_with_mvd_flag[mbmi->warpmv_with_mvd_flag]++;
#endif
      update_cdf(fc->warpmv_with_mvd_flag_cdf, mbmi->warpmv_with_mvd_flag, 2);
    } else {
      assert(mbmi->warpmv_with_mvd_flag == 0);
    }

    int is_refinemv_signaled = switchable_refinemv_flag(cm, mbmi);
    if (!mbmi->skip_mode && is_refinemv_signaled) {
      const int refinemv_ctx = av2_get_refinemv_context(cm, xd, bsize);
      update_cdf(fc->refinemv_flag_cdf[refinemv_ctx], mbmi->refinemv_flag,
                 REFINEMV_NUM_MODES);
    }
    assert(IMPLIES(mbmi->refinemv_flag && is_refinemv_signaled,
                   mbmi->comp_group_idx == 0 &&
                       mbmi->interinter_comp.type == COMPOUND_AVERAGE));
    if (has_second_ref(mbmi) && mbmi->mode < NEAR_NEARMV_OPTFLOW &&
        (!mbmi->refinemv_flag || !is_refinemv_signaled) &&
        !is_joint_amvd_coding_mode(mbmi->mode, mbmi->use_amvd)) {
      assert(current_frame->reference_mode != SINGLE_REFERENCE &&
             is_inter_compound_mode(mbmi->mode) &&
             (mbmi->motion_mode == SIMPLE_TRANSLATION ||
              is_compound_warp_causal_allowed(cm, xd, mbmi)));

      const int masked_compound_used = is_any_masked_compound_used(bsize) &&
                                       cm->seq_params.enable_masked_compound;
      if (masked_compound_used) {
        const int comp_group_idx_ctx = get_comp_group_idx_context(cm, xd);
#if CONFIG_ENTROPY_STATS
        ++counts->comp_group_idx[comp_group_idx_ctx][mbmi->comp_group_idx];
#endif
        update_cdf(fc->comp_group_idx_cdf[comp_group_idx_ctx],
                   mbmi->comp_group_idx, 2);
      }

      if (mbmi->comp_group_idx == 1) {
        assert(masked_compound_used);
        if (is_interinter_compound_used(COMPOUND_WEDGE, bsize)) {
#if CONFIG_ENTROPY_STATS
          ++counts->compound_type[mbmi->interinter_comp.type - COMPOUND_WEDGE];
#endif
          update_cdf(fc->compound_type_cdf,
                     mbmi->interinter_comp.type - COMPOUND_WEDGE,
                     MASKED_COMPOUND_TYPES);
        }
      }
    }
    if (mbmi->interinter_comp.type == COMPOUND_WEDGE) {
      if (is_interinter_compound_used(COMPOUND_WEDGE, bsize)) {
        update_wedge_mode_cdf(fc, bsize, mbmi->interinter_comp.wedge_index
#if CONFIG_ENTROPY_STATS
                              ,
                              counts
#endif  // CONFIG_ENTROPY_STATS
        );
      }
    }

    if (cm->features.enable_cwp && is_cwp_allowed(mbmi) && !mbmi->skip_mode) {
      update_cwp_idx_stats(fc, td->counts, cm, xd);
    }
  }

  if (inter_block && cm->features.interp_filter == SWITCHABLE &&
      !is_warp_mode(mbmi->motion_mode) &&
      !is_nontrans_global_motion(xd, mbmi) &&
      !(mbmi->refinemv_flag || mbmi->mode >= NEAR_NEARMV_OPTFLOW)) {
    update_filter_type_cdf(xd, mbmi);
  }
  if (inter_block &&
      !segfeature_active(&cm->seg, mbmi->segment_id, SEG_LVL_SKIP)) {
    const PREDICTION_MODE mode = mbmi->mode;
    const int16_t mode_ctx =
        av2_mode_context_analyzer(mbmi_ext->mode_context, mbmi->ref_frame);
    if (has_second_ref(mbmi)) {
      const int comp_mode_idx = opfl_get_comp_idx(mode);
      if (cm->features.opfl_refine_type == REFINE_SWITCHABLE &&
          opfl_allowed_cur_refs_bsize(cm, xd, mbmi)) {
        const int use_optical_flow = mode >= NEAR_NEARMV_OPTFLOW;
        const int allow_translational_refinement =
            is_translational_refinement_allowed(
                cm, mbmi->sb_type[xd->tree_type == CHROMA_PART], xd,
                comp_idx_to_opfl_mode[comp_mode_idx]);
        if (allow_translational_refinement) {
          const int opfl_ctx =
              get_optflow_context(comp_idx_to_opfl_mode[comp_mode_idx]);
#if CONFIG_ENTROPY_STATS
          ++counts->use_optflow[opfl_ctx][use_optical_flow];
#endif
          update_cdf(fc->use_optflow_cdf[opfl_ctx], use_optical_flow, 2);
        }
      }

      if (is_new_nearmv_pred_mode_disallowed(mbmi)) {
        const int signal_mode_idx =
            comp_mode_idx_to_mode_signal_idx[comp_mode_idx];
#if CONFIG_ENTROPY_STATS
        ++counts->inter_compound_mode_same_refs_cnt[mode_ctx][signal_mode_idx];
#endif
        update_cdf(fc->inter_compound_mode_same_refs_cdf[mode_ctx],
                   signal_mode_idx, INTER_COMPOUND_SAME_REFS_TYPES);
      } else {
        const bool is_joint =
            (comp_mode_idx == INTER_COMPOUND_OFFSET(JOINT_NEWMV));
        update_cdf(fc->inter_compound_mode_is_joint_cdf
                       [get_inter_compound_mode_is_joint_context(cm, mbmi)],
                   is_joint, NUM_OPTIONS_IS_JOINT);
        if (!is_joint) {
          update_cdf(fc->inter_compound_mode_non_joint_type_cdf[mode_ctx],
                     comp_mode_idx, NUM_OPTIONS_NON_JOINT_TYPE);
        }

#if CONFIG_ENTROPY_STATS
        ++counts->inter_compound_mode_is_joint
              [get_inter_compound_mode_is_joint_context(cm, mbmi)][is_joint];
        if (is_joint) {
          ++counts->inter_compound_mode_joint_type[0][comp_mode_idx ==
                                                      INTER_COMPOUND_OFFSET(
                                                          JOINT_NEWMV)];
        } else {
          ++counts->inter_compound_mode_non_joint_type[mode_ctx][comp_mode_idx];
        }
#endif  // CONFIG_ENTROPY_STATS
      }
      if (is_joint_mvd_coding_mode(mbmi->mode)) {
        const int is_joint_amvd_mode =
            is_joint_amvd_coding_mode(mbmi->mode, mbmi->use_amvd);
        avm_cdf_prob *jmvd_scale_mode_cdf = is_joint_amvd_mode
                                                ? fc->jmvd_amvd_scale_mode_cdf
                                                : fc->jmvd_scale_mode_cdf;
        const int jmvd_scale_cnt = is_joint_amvd_mode
                                       ? JOINT_AMVD_SCALE_FACTOR_CNT
                                       : JOINT_NEWMV_SCALE_FACTOR_CNT;
        update_cdf(jmvd_scale_mode_cdf, mbmi->jmvd_scale_mode, jmvd_scale_cnt);
      }
    } else {
      av2_update_inter_mode_stats(fc, counts, mode, mode_ctx, cm, xd, mbmi,
                                  bsize);
    }

    if (allow_amvd_mode(mbmi->mode)) {
      int amvd_index = amvd_mode_to_index(mbmi->mode);
      assert(amvd_index >= 0);
      int amvd_ctx = get_amvd_context(xd);
      update_cdf(fc->amvd_mode_cdf[amvd_index][amvd_ctx], mbmi->use_amvd, 2);
#if CONFIG_ENTROPY_STATS
      ++counts->amvd_mode[amvd_index][amvd_ctx][mbmi->use_amvd];
#endif
    }

    const int new_mv = have_newmv_in_each_reference(mbmi->mode);
    const int jmvd_base_ref_list = is_joint_mvd_coding_mode(mbmi->mode)
                                       ? get_joint_mvd_base_ref_list(cm, mbmi)
                                       : 0;
    const int is_adaptive_mvd = enable_adaptive_mvd_resolution(cm, mbmi);
    if (have_drl_index(mbmi->mode)) {
      const int16_t mode_ctx_pristine =
          av2_mode_context_pristine(mbmi_ext->mode_context, mbmi->ref_frame);
      update_drl_index_stats(cm->features.max_drl_bits, mode_ctx_pristine, fc,
                             counts, mbmi);
    }

    MV mv_diff[2] = { kZeroMv, kZeroMv };
    if (xd->tree_type != CHROMA_PART && mbmi->mode == WARPMV) {
      if (mbmi->warpmv_with_mvd_flag) {
        WarpedMotionParams ref_warp_model =
            mbmi_ext
                ->warp_param_stack[av2_ref_frame_type(mbmi->ref_frame)]
                                  [mbmi->warp_ref_idx]
                .wm_params;
        int_mv ref_mv =
            get_mv_from_wrl(xd, &ref_warp_model, mbmi->pb_mv_precision, bsize,
                            xd->mi_col, xd->mi_row);
        assert(is_adaptive_mvd == 0);
        get_mvd_from_ref_mv(mbmi->mv[0].as_mv, ref_mv.as_mv, is_adaptive_mvd,
                            mbmi->pb_mv_precision, &mv_diff[0]);

        av2_update_mv_stats(&fc->nmvc, mv_diff[0], mbmi->pb_mv_precision,
                            is_adaptive_mvd);
      }
    } else {
      if (have_newmv_in_inter_mode(mbmi->mode) &&
          xd->tree_type != CHROMA_PART) {
        const int pb_mv_precision = mbmi->pb_mv_precision;
        assert(IMPLIES(cm->features.cur_frame_force_integer_mv,
                       pb_mv_precision == MV_PRECISION_ONE_PEL));

        if (is_pb_mv_precision_active(cm, mbmi, bsize)) {
          assert(!is_adaptive_mvd);
          assert(mbmi->most_probable_pb_mv_precision <= mbmi->max_mv_precision);
          const int mpp_flag_context = av2_get_mpp_flag_context(cm, xd);
          const int mpp_flag =
              (mbmi->pb_mv_precision == mbmi->most_probable_pb_mv_precision);
          update_cdf(fc->pb_mv_mpp_flag_cdf[mpp_flag_context], mpp_flag, 2);

          if (!mpp_flag) {
            const PRECISION_SET *precision_def =
                &av2_mv_precision_sets[mbmi->mb_precision_set];
            int down = av2_get_pb_mv_precision_index(mbmi);
            int nsymbs = precision_def->num_precisions - 1;

            const int down_ctx = av2_get_pb_mv_precision_down_context(cm, xd);

            update_cdf(
                fc->pb_mv_precision_cdf[down_ctx][mbmi->max_mv_precision -
                                                  MV_PRECISION_HALF_PEL],
                down, nsymbs);
          }
        }

        if (new_mv) {
          for (int ref = 0; ref < 1 + has_second_ref(mbmi); ++ref) {
            const int_mv ref_mv = av2_get_ref_mv(x, ref);
            get_mvd_from_ref_mv(mbmi->mv[ref].as_mv, ref_mv.as_mv,
                                is_adaptive_mvd, pb_mv_precision,
                                &mv_diff[ref]);
            av2_update_mv_stats(&fc->nmvc, mv_diff[ref], pb_mv_precision,
                                is_adaptive_mvd);
          }
        } else if (have_nearmv_newmv_in_inter_mode(mbmi->mode)) {
          const int ref = mbmi->mode == NEAR_NEWMV_OPTFLOW ||
                          jmvd_base_ref_list || mbmi->mode == NEAR_NEWMV;
          const int_mv ref_mv = av2_get_ref_mv(x, ref);
          get_mvd_from_ref_mv(mbmi->mv[ref].as_mv, ref_mv.as_mv,
                              is_adaptive_mvd, pb_mv_precision, &mv_diff[ref]);

          av2_update_mv_stats(&fc->nmvc, mv_diff[ref], pb_mv_precision,
                              is_adaptive_mvd);
        }
      }
    }
  }
}

/*!\brief Reconstructs an individual coding block
 *
 * \ingroup partition_search
 * Reconstructs an individual coding block by applying the chosen modes stored
 * in ctx, also updates mode counts and entropy models.
 *
 * This function works on planes determined by get_partition_plane_start() and
 * get_partition_plane_end() based on xd->tree_type.
 *
 * \param[in]    cpi       Top-level encoder structure
 * \param[in]    tile_data Pointer to struct holding adaptive
 *                         data/contexts/models for the tile during encoding
 * \param[in]    td        Pointer to thread data
 * \param[in]    tp        Pointer to the starting token
 * \param[in]    mi_row    Row coordinate of the block in a step size of MI_SIZE
 * \param[in]    mi_col    Column coordinate of the block in a step size of
 *                         MI_SIZE
 * \param[in]    dry_run   A code indicating whether it is part of the final
 *                         pass for reconstructing the superblock
 * \param[in]    bsize     Current block size
 * \param[in]    partition Partition mode of the parent block
 * \param[in]    ctx       Pointer to structure holding coding contexts and the
 *                         chosen modes for the current block
 * \param[in]    rate      Pointer to the total rate for the current block
 *
 * Nothing is returned. Instead, reconstructions (w/o in-loop filters)
 * will be updated in the pixel buffers in td->mb.e_mbd. Also, the chosen modes
 * will be stored in the MB_MODE_INFO buffer td->mb.e_mbd.mi[0].
 */
static void encode_b(const AV2_COMP *const cpi, TileDataEnc *tile_data,
                     ThreadData *td, TokenExtra **tp, int mi_row, int mi_col,
                     RUN_TYPE dry_run, BLOCK_SIZE bsize,
                     PARTITION_TYPE partition,
                     const PICK_MODE_CONTEXT *const ctx, int *rate) {
  const AV2_COMMON *const cm = &cpi->common;
  TileInfo *const tile = &tile_data->tile_info;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *xd = &x->e_mbd;
  assert(ctx != NULL);

  av2_set_offsets_without_segment_id(cpi, tile, x, mi_row, mi_col, bsize,
                                     &ctx->chroma_ref_info);
  const int origin_mult = x->rdmult;
  setup_block_rdmult(cpi, x, mi_row, mi_col, bsize, NO_AQ, NULL);
  MB_MODE_INFO *mbmi = xd->mi[0];
  mbmi->partition = partition;
  av2_update_state(cpi, td, ctx, mi_row, mi_col, bsize, dry_run);
  mbmi->local_rest_type = 1;      // for SW it only matter 0 or 1
  mbmi->local_ccso_blk_flag = 1;  // for SW it only matter 0 or 1
  mbmi->local_gdf_mode = 1;       // for SW it only matter 0 or 1
  const int num_planes = av2_num_planes(cm);
  const int plane_start = (xd->tree_type == CHROMA_PART);
  const int plane_end = (xd->tree_type == LUMA_PART) ? 1 : num_planes;

  if (!dry_run) {
    for (int plane = plane_start; plane < plane_end; plane++) {
      x->mbmi_ext_frame->cb_offset[plane] = x->cb_offset[plane];
      assert(x->cb_offset[plane] <
             (1 << num_pels_log2_lookup[cpi->common.sb_size]));
    }
    av2_init_txk_skip_array(&cpi->common, mi_row, mi_col, bsize, 0,
                            xd->tree_type, &mbmi->chroma_ref_info, plane_start,
                            plane_end);
  }

  encode_superblock(cpi, tile_data, td, tp, dry_run, bsize, plane_start,
                    plane_end, rate);
  if (cpi->oxcf.q_cfg.aq_mode == CYCLIC_REFRESH_AQ &&
      !x->txfm_search_info.skip_txfm &&
      mbmi->skip_txfm[xd->tree_type == CHROMA_PART] &&
      xd->tree_type != CHROMA_PART && cm->seg.enabled) {
    av2_cyclic_reset_segment_skip(cpi, x, mi_row, mi_col, bsize, dry_run);
  }
  if (!dry_run && cm->seq_params.order_hint_info.enable_ref_frame_mvs) {
    const MB_MODE_INFO *const mi = &ctx->mic;
    const int bw = mi_size_wide[mi->sb_type[xd->tree_type == CHROMA_PART]];
    const int bh = mi_size_high[mi->sb_type[xd->tree_type == CHROMA_PART]];
    const int x_inside_boundary = AVMMIN(bw, cm->mi_params.mi_cols - mi_col);
    const int y_inside_boundary = AVMMIN(bh, cm->mi_params.mi_rows - mi_row);
    if (enable_refined_mvs_in_tmvp(cm, xd, mi)) {
      av2_copy_frame_refined_mvs(cm, xd, mi, mi_row, mi_col, x_inside_boundary,
                                 y_inside_boundary);
    } else {
      av2_copy_frame_mvs(cm, xd, mi, mi_row, mi_col, x_inside_boundary,
                         y_inside_boundary);
    }
  }

  if (!dry_run) {
    for (int plane = plane_start; plane < plane_end; ++plane) {
      if (plane == 0) {
        x->cb_offset[plane] += block_size_wide[bsize] * block_size_high[bsize];
      } else if (xd->is_chroma_ref) {
        const BLOCK_SIZE bsize_base = mbmi->chroma_ref_info.bsize_base;
        x->cb_offset[plane] +=
            block_size_wide[bsize_base] * block_size_high[bsize_base];
      }
    }
    if (has_second_ref(mbmi)) {
      if (mbmi->interinter_comp.type == COMPOUND_AVERAGE)
        mbmi->comp_group_idx = 0;
      else
        mbmi->comp_group_idx = 1;
    }

    // delta quant applies to both intra and inter
    const int super_block_upper_left = ((mi_row & (cm->mib_size - 1)) == 0) &&
                                       ((mi_col & (cm->mib_size - 1)) == 0);
    const DeltaQInfo *const delta_q_info = &cm->delta_q_info;
    if (delta_q_info->delta_q_present_flag &&
        (bsize != cm->sb_size ||
         !mbmi->skip_txfm[xd->tree_type == CHROMA_PART]) &&
        super_block_upper_left) {
      xd->current_base_qindex = mbmi->current_qindex;
    }

    if (delta_q_info->delta_q_present_flag && super_block_upper_left &&
        bsize == cm->sb_size && mbmi->skip_txfm[xd->tree_type == CHROMA_PART]) {
      mbmi->current_qindex = xd->current_base_qindex;
      int seg_qindex =
          av2_get_qindex(&cm->seg, mbmi->segment_id, xd->current_base_qindex,
                         cm->seq_params.bit_depth);

      get_qindex_with_offsets(cm, seg_qindex, mbmi->final_qindex_dc,
                              mbmi->final_qindex_ac);
    }
#ifndef NDEBUG
    for (int k = 0; k < num_planes; k++) {
      assert(IMPLIES(!cm->delta_q_info.delta_q_present_flag,
                     mbmi->final_qindex_dc[k] == xd->qindex[mbmi->segment_id]));
      assert(IMPLIES(!cm->delta_q_info.delta_q_present_flag,
                     mbmi->final_qindex_ac[k] == xd->qindex[mbmi->segment_id]));
    }
#endif  // NDEBUG

    RD_COUNTS *rdc = &td->rd_counts;
    if (mbmi->skip_mode) {
      assert(!frame_is_intra_only(cm));
      rdc->skip_mode_used_flag = 1;
      if (cm->current_frame.reference_mode == REFERENCE_MODE_SELECT) {
        rdc->compound_ref_used_flag = 1;
      }
      set_ref_ptrs(cm, xd, mbmi->ref_frame[0], mbmi->ref_frame[1]);
    } else if (is_inter_block(mbmi, xd->tree_type)) {
      av2_collect_neighbors_ref_counts(xd);
      if (cm->current_frame.reference_mode == REFERENCE_MODE_SELECT) {
        if (has_second_ref(mbmi)) {
          // This flag is also updated for 4x4 blocks
          rdc->compound_ref_used_flag = 1;
        }
      }
      set_ref_ptrs(cm, xd, mbmi->ref_frame[0], mbmi->ref_frame[1]);
    }

    if (tile_data->allow_update_cdf) update_stats(&cpi->common, td);
    if (cpi->sf.inter_sf.prune_bawp_by_gop_usage && !frame_is_intra_only(cm) &&
        xd->tree_type != CHROMA_PART && is_inter_block(mbmi, xd->tree_type) &&
        !is_intrabc_block(mbmi, xd->tree_type) && cm->features.enable_bawp &&
        av2_allow_bawp(cm, mbmi, xd->mi_row, xd->mi_col)) {
      const BLOCK_SIZE bs = mbmi->sb_type[PLANE_TYPE_Y];
      const int64_t area = (block_size_wide[bs] * block_size_high[bs]) >> 4;
      td->rd_counts.bawp_eligible_area += area;
      if (mbmi->bawp_flag[0]) td->rd_counts.bawp_used_area += area;
    }

    // Gather warped motion count to update the probability.
    if (cpi->sf.inter_sf.prune_warped_prob_thresh > 0 ||
        cpi->sf.inter_sf.prune_warpmv_prob_thresh > 0) {
      if (is_inter_block(mbmi, xd->tree_type)) {
        const int allowed_motion_modes = motion_mode_allowed(
            cm, xd, x->mbmi_ext->ref_mv_stack[mbmi->ref_frame[0]], mbmi);
        if (mbmi->motion_mode != INTERINTRA) {
          int is_warp_allowed = (allowed_motion_modes & (1 << WARP_CAUSAL)) ||
                                (allowed_motion_modes & (1 << WARP_DELTA)) ||
                                (allowed_motion_modes & (1 << WARP_EXTEND));
          if (is_warp_allowed) {
            td->rd_counts.warped_used[mbmi->motion_mode >= WARP_CAUSAL]++;
          }
          // TODO(rachelbarker): Add counts and pruning for WARP_DELTA and
          // WARP_EXTEND
        }
      }
    }
  }
  // TODO(Ravi/Remya): Move this copy function to a better logical place
  // This function will copy the best mode information from block
  // level (x->mbmi_ext) to frame level (cpi->mbmi_ext_info.frame_base). This
  // frame level buffer (cpi->mbmi_ext_info.frame_base) will be used during
  // bitstream preparation.
  if (xd->tree_type != CHROMA_PART) {
    av2_copy_mbmi_ext_to_mbmi_ext_frame(
        x->mbmi_ext_frame, x->mbmi_ext, mbmi, mbmi->skip_mode,
        av2_ref_frame_type(xd->mi[0]->ref_frame));
  }
  x->rdmult = origin_mult;
}

static void update_partition_stats(
    const AV2_COMMON *const cm, MACROBLOCKD *const xd,
#if CONFIG_ENTROPY_STATS
    FRAME_COUNTS *counts,
#endif  // CONFIG_ENTROPY_STATS
    REGION_TYPE parent_region_type, int allow_update_cdf,
    const CommonModeInfoParams *const mi_params,
    PARTITION_TREE const *ptree_luma, const CHROMA_REF_INFO *chroma_ref_info,
    PARTITION_TYPE partition, const int mi_row, const int mi_col,
    BLOCK_SIZE bsize, int ctx) {
  const TREE_TYPE tree_type = xd->tree_type;
  const int plane_index = tree_type == CHROMA_PART;
  FRAME_CONTEXT *fc = xd->tile_ctx;

  const bool ss_x = xd->plane[1].subsampling_x;
  const bool ss_y = xd->plane[1].subsampling_y;
  assert(xd->mi[0]);

  PARTITION_TYPE derived_partition = av2_get_normative_forced_partition_type(
      mi_params, tree_type, ss_x, ss_y, mi_row, mi_col, bsize, ptree_luma);

  bool partition_allowed[ALL_PARTITION_TYPES];
  init_allowed_partitions_for_signaling(partition_allowed, cm, xd->tree_type,
                                        parent_region_type, mi_row, mi_col,
                                        ss_x, ss_y, bsize, chroma_ref_info);
  if (derived_partition != PARTITION_INVALID &&
      partition_allowed[derived_partition]) {
    assert(partition == derived_partition &&
           "Partition does not match normatively derived partition.");
    return;
  }
  derived_partition = only_allowed_partition(partition_allowed);
  if (derived_partition != PARTITION_INVALID) {
    assert(partition == derived_partition);
    return;
  }

  const bool do_split = partition != PARTITION_NONE;
  bool implied_do_split;
  if (is_do_split_implied(partition_allowed, &implied_do_split)) {
    assert(do_split == implied_do_split);
  } else {
    if (allow_update_cdf) {
      ctx =
          partition_plane_context(xd, mi_row, mi_col, bsize, 0, SPLIT_CTX_MODE);
#if CONFIG_ENTROPY_STATS
      counts->do_split[plane_index][ctx][do_split]++;
#endif  // CONFIG_ENTROPY_STATS
      update_cdf(fc->do_split_cdf[plane_index][ctx], do_split, 2);
    }
  }
  if (!do_split) {
    return;
  }

  const bool do_square_split = partition == PARTITION_SPLIT;
  if (partition_allowed[PARTITION_SPLIT]) {
    const int square_split_ctx = partition_plane_context(
        xd, mi_row, mi_col, bsize, 0, SQUARE_SPLIT_CTX_MODE);
#if CONFIG_ENTROPY_STATS
    counts->do_square_split[plane_index][square_split_ctx][do_square_split]++;
#endif  // CONFIG_ENTROPY_STATS
    update_cdf(fc->do_square_split_cdf[plane_index][square_split_ctx],
               do_square_split, 2);
  }
  if (do_square_split) {
    return;
  }

  RECT_PART_TYPE rect_type = rect_type_implied_by_bsize(bsize, xd->tree_type);
  if (rect_type == RECT_INVALID) {
    rect_type = only_allowed_rect_type(partition_allowed);
  }
  if (rect_type == RECT_INVALID) {
    rect_type = get_rect_part_type(partition);
    const int rect_type_ctx = partition_plane_context(xd, mi_row, mi_col, bsize,
                                                      0, RECT_TYPE_CTX_MODE);
#if CONFIG_ENTROPY_STATS
    counts->rect_type[plane_index][rect_type_ctx][rect_type]++;
#endif  // CONFIG_ENTROPY_STATS
    update_cdf(fc->rect_type_cdf[plane_index][rect_type_ctx], rect_type, 2);
  } else {
    assert(rect_type == get_rect_part_type(partition));
  }

  const int rect_type_context = 0;
  bool do_ext_partition = (partition >= PARTITION_HORZ_3);
  bool implied_do_ext;
  if (is_do_ext_partition_implied(partition_allowed, rect_type,
                                  &implied_do_ext)) {
    assert(do_ext_partition == implied_do_ext);
  } else {
    ctx = partition_plane_context(xd, mi_row, mi_col, bsize, rect_type,
                                  EXT_PART_CTX_MODE);
#if CONFIG_ENTROPY_STATS
    counts->do_ext_partition[plane_index][rect_type_context][ctx]
                            [do_ext_partition]++;
#endif  // CONFIG_ENTROPY_STATS
    update_cdf(fc->do_ext_partition_cdf[plane_index][rect_type_context][ctx],
               do_ext_partition, 2);
  }
  if (do_ext_partition) {
    const bool do_uneven_4way_partition = (partition >= PARTITION_HORZ_4A);
    bool implied_do_uneven_4way;
    if (is_do_uneven_4way_partition_implied(partition_allowed, rect_type,
                                            &implied_do_uneven_4way)) {
      assert(do_uneven_4way_partition == implied_do_uneven_4way);
    } else {
      ctx = partition_plane_context(xd, mi_row, mi_col, bsize, rect_type,
                                    FOUR_WAY_CTX_MODE);
#if CONFIG_ENTROPY_STATS
      counts->do_uneven_4way_partition[plane_index][rect_type_context][ctx]
                                      [do_uneven_4way_partition]++;
#endif  // CONFIG_ENTROPY_STATS
      update_cdf(
          fc->do_uneven_4way_partition_cdf[plane_index][rect_type_context][ctx],
          do_uneven_4way_partition, 2);
    }
  }
}

/*!\brief Reconstructs a partition (may contain multiple coding blocks)
 *
 * \ingroup partition_search
 * Reconstructs a sub-partition of the superblock by applying the chosen modes
 * and partition trees stored in pc_tree.
 *
 * \param[in]    cpi        Top-level encoder structure
 * \param[in]    td         Pointer to thread data
 * \param[in]    tile_data  Pointer to struct holding adaptive
 *                          data/contexts/models for the tile during encoding
 * \param[in]    tp         Pointer to the starting token
 * \param[in]    mi_row     Row coordinate of the block in a step size of
 *                          MI_SIZE
 * \param[in]    mi_col     Column coordinate of the block in a step size of
 *                          MI_SIZE
 * \param[in]    dry_run    A code indicating whether it is part of the final
 *                          pass for reconstructing the superblock
 * \param[in]    bsize      Current block size
 * \param[in]    pc_tree    Pointer to the PC_TREE node storing the picked
 *                          partitions and mode info for the current block
 * \param[in]    ptree      Pointer to the PARTITION_TREE node holding the
 *                          partition info for the current node and all of its
 *                          descendants.
 * \param[in]    ptree_luma Pointer to the luma partition tree so that the
 *                          encoder to estimate the
 *                          partition type for chroma.
 * \param[in]     rate      Pointer to the total rate for the current block
 *
 * \remark Nothing is returned. Instead, reconstructions (w/o in-loop filters)
 * will be updated in the pixel buffers in td->mb.e_mbd.
 */
static void encode_sb(const AV2_COMP *const cpi, ThreadData *td,
                      TileDataEnc *tile_data, TokenExtra **tp, int mi_row,
                      int mi_col, RUN_TYPE dry_run, BLOCK_SIZE bsize,
                      const PC_TREE *pc_tree, PARTITION_TREE *ptree,
                      const PARTITION_TREE *ptree_luma, int *rate) {
  assert(bsize < BLOCK_SIZES_ALL);
  const AV2_COMMON *const cm = &cpi->common;
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  x->reuse_inter_pred_y = 0;

  if (mi_row >= mi_params->mi_rows || mi_col >= mi_params->mi_cols) {
    av2_mark_block_as_pseudo_coded(xd, mi_row, mi_col, bsize, cm->sb_size);
    return;
  }

  assert(bsize < BLOCK_SIZES_ALL);
  const int is_partition_root = is_partition_point(bsize);
  const int ctx = 0;
  const PARTITION_TYPE partition = pc_tree->partitioning;
  const BLOCK_SIZE subsize = get_partition_subsize(bsize, partition);

  if (subsize == BLOCK_INVALID) return;

  if (!dry_run && is_partition_root)
    update_partition_stats(
        cm, xd,
#if CONFIG_ENTROPY_STATS
        td->counts,
#endif  // CONFIG_ENTROPY_STATS
        (pc_tree->parent ? pc_tree->parent->region_type : INTRA_REGION),
        tile_data->allow_update_cdf, mi_params, ptree_luma,
        &pc_tree->chroma_ref_info, partition, mi_row, mi_col, bsize, ctx);

  PARTITION_TREE *sub_tree[4] = { NULL, NULL, NULL, NULL };
  if (bsize == cm->sb_size && pc_tree->partitioning == PARTITION_NONE) {
    xd->is_cfl_allowed_in_sdp =
        is_cfl_allowed_for_sdp(cm, xd, ptree_luma, partition, bsize);
  }
  if (dry_run) {
    if (pc_tree->partitioning == PARTITION_NONE)
      xd->is_cfl_allowed_in_sdp =
          pc_tree->is_cfl_allowed_for_this_chroma |
          is_cfl_allowed_for_sdp(cm, xd, ptree_luma, partition, bsize);
  }
  // On two-pass, store partition types in ptree even during a dry run so the
  // second pass has a shape to start from.
  if (!dry_run || (av2_two_pass_part_enabled(&cpi->sf.part_sf) && ptree)) {
    assert(ptree);

    ptree->partition = partition;
    ptree->bsize = bsize;
    ptree->mi_row = mi_row;
    ptree->mi_col = mi_col;
    PARTITION_TREE *parent = ptree->parent;
    if (bsize == cm->sb_size) {
      xd->is_cfl_allowed_in_sdp =
          is_cfl_allowed_for_sdp(cm, xd, ptree_luma, PARTITION_NONE, bsize);
      ptree->is_cfl_allowed_for_this_chroma_partition =
          CFL_DISALLOWED_FOR_CHROMA;
    }
    ptree->region_type = pc_tree->region_type;
    const int is_sb_root = bsize == cm->sb_size;
    if (parent) {
      if (parent->extended_sdp_allowed_flag)
        ptree->extended_sdp_allowed_flag =
            is_extended_sdp_allowed(cm->seq_params.enable_extended_sdp,
                                    parent->bsize, parent->partition);
      else
        ptree->extended_sdp_allowed_flag = 0;
    } else {
      ptree->extended_sdp_allowed_flag = 1;
    }
    if (!frame_is_intra_only(cm) && !is_sb_root &&
        partition != PARTITION_NONE && parent &&
        parent->region_type != INTRA_REGION && xd->tree_type != CHROMA_PART &&
        cm->seq_params.enable_extended_sdp &&
        ptree->extended_sdp_allowed_flag &&
        is_bsize_allowed_for_extended_sdp(bsize, partition)) {
      assert(xd->tree_type != CHROMA_PART);
      const int intra_region_ctx = get_intra_region_context(bsize);
      update_cdf(xd->tile_ctx->region_type_cdf[intra_region_ctx],
                 ptree->region_type, REGION_TYPES);
    }
    const int ss_x = xd->plane[1].subsampling_x;
    const int ss_y = xd->plane[1].subsampling_y;
    set_chroma_ref_info(
        xd->tree_type, mi_row, mi_col, ptree->index, bsize,
        &ptree->chroma_ref_info, parent ? &parent->chroma_ref_info : NULL,
        parent ? parent->bsize : BLOCK_INVALID,
        parent ? parent->partition : PARTITION_NONE, ss_x, ss_y);
    ptree->is_cfl_allowed_for_this_chroma_partition |=
        is_cfl_allowed_for_sdp(cm, xd, ptree_luma, partition, bsize);
    CFL_ALLOWED_FOR_SDP_TYPE is_cfl_allowed_in_sdp =
        ptree->is_cfl_allowed_for_this_chroma_partition;
    if (!cm->seq_params.enable_cfl_intra && !cm->seq_params.enable_mhccp) {
      is_cfl_allowed_in_sdp = CFL_DISALLOWED_FOR_CHROMA;
    }
    if (partition == PARTITION_NONE) {
      xd->is_cfl_allowed_in_sdp = is_cfl_allowed_in_sdp;
    } else {
      int num_sub_parts = get_subblock_count(partition);
      for (int sub_idx = 0; sub_idx < num_sub_parts; ++sub_idx) {
        sub_tree[sub_idx] = ptree->sub_tree[sub_idx] =
            av2_alloc_ptree_node(ptree, sub_idx);
        sub_tree[sub_idx]->is_cfl_allowed_for_this_chroma_partition =
            is_cfl_allowed_in_sdp;
      }
    }
    if (!cm->seq_params.enable_cfl_intra && !cm->seq_params.enable_mhccp) {
      xd->is_cfl_allowed_in_sdp = CFL_DISALLOWED_FOR_CHROMA;
    }
  }

  const int track_ptree_luma =
      is_luma_chroma_share_same_partition(xd->tree_type, ptree_luma, bsize);

  if (track_ptree_luma) {
    assert(partition ==
           sdp_chroma_part_from_luma(bsize, ptree_luma->partition,
                                     cm->seq_params.subsampling_x,
                                     cm->seq_params.subsampling_x));
    if (partition != PARTITION_NONE) {
      assert(ptree_luma);
      assert(ptree_luma->sub_tree);
    }
  }
  // encode both the luma and chroma blocks in one intra region
  int encode_sdp_intra_region_yuv = 0;
  if (!frame_is_intra_only(cm) && xd->tree_type == SHARED_PART &&
      pc_tree->region_type == INTRA_REGION) {
    encode_sdp_intra_region_yuv = 1;
    xd->tree_type = LUMA_PART;
  }

  if (partition == PARTITION_NONE) {
    encode_b(cpi, tile_data, td, tp, mi_row, mi_col, dry_run, subsize,
             partition, pc_tree->none[pc_tree->region_type], rate);
  } else {
    int num_sub_parts = 0;
    PC_TREE *const *child_nodes = get_child_pc_trees(
        pc_tree, partition, pc_tree->region_type, &num_sub_parts);
    int mi_rows[4], mi_cols[4];
    BLOCK_SIZE subblock_sizes[4];
    get_partition_subblock_layout(partition, bsize, mi_row, mi_col,
                                  subblock_sizes, mi_rows, mi_cols);
    for (int sub_idx = 0; sub_idx < num_sub_parts; ++sub_idx) {
      encode_sb(cpi, td, tile_data, tp, mi_rows[sub_idx], mi_cols[sub_idx],
                dry_run, subblock_sizes[sub_idx], child_nodes[sub_idx],
                sub_tree[sub_idx],
                track_ptree_luma ? ptree_luma->sub_tree[sub_idx] : NULL, rate);
    }
  }

  // encode the chroma blocks under one intra region in inter frame
  if (encode_sdp_intra_region_yuv && !cm->seq_params.monochrome) {
    xd->tree_type = CHROMA_PART;
    encode_b(cpi, tile_data, td, tp, mi_row, mi_col, dry_run, bsize,
             PARTITION_NONE, pc_tree->none_chroma, rate);
    xd->tree_type = SHARED_PART;
  }

  if (ptree) ptree->is_settled = 1;
  update_ext_partition_context(xd, mi_row, mi_col, subsize, bsize, partition);
}

static void build_one_split_tree(AV2_COMMON *const cm, TREE_TYPE tree_type,
                                 int mi_row, int mi_col, BLOCK_SIZE bsize,
                                 PARTITION_TREE *ptree,
                                 const PARTITION_TREE *ptree_luma) {
  CommonModeInfoParams *mi_params = &cm->mi_params;
  assert(block_size_high[bsize] == block_size_wide[bsize]);
  if (mi_row >= cm->mi_params.mi_rows || mi_col >= cm->mi_params.mi_cols)
    return;

  const int mi_grid_idx = get_mi_grid_idx(mi_params, mi_row, mi_col);
  const int mi_alloc_idx = get_alloc_mi_idx(mi_params, mi_row, mi_col);
  MB_MODE_INFO *mi = mi_params->mi_grid_base[mi_grid_idx] =
      get_mi_alloc_entry(mi_params, mi_alloc_idx);
  const int final_bsize = mi->sb_type[PLANE_TYPE_Y];

  const int ss_x = cm->seq_params.subsampling_x;
  const int ss_y = cm->seq_params.subsampling_y;
  ptree->bsize = bsize;

  PARTITION_TREE *parent = ptree->parent;
  set_chroma_ref_info(tree_type, mi_row, mi_col, ptree->index, bsize,
                      &ptree->chroma_ref_info,
                      parent ? &parent->chroma_ref_info : NULL,
                      parent ? parent->bsize : BLOCK_INVALID,
                      parent ? parent->partition : PARTITION_NONE, ss_x, ss_y);

  if (bsize == BLOCK_4X4) {
    ptree->partition = PARTITION_NONE;
    return;
  }

  const CHROMA_REF_INFO *chroma_ref_info = &ptree->chroma_ref_info;

  // In general, we simulate SPLIT partition as HORZ followed by VERT partition.
  // But in case first partition is implied to be VERT, we are forced to use
  // VERT followed by HORZ.
  PARTITION_TYPE first_partition = PARTITION_INVALID;
  {
    PARTITION_TYPE implied_first_partition = PARTITION_INVALID;
    const PARTITION_TYPE derived_partition =
        av2_get_normative_forced_partition_type(&cm->mi_params, tree_type, ss_x,
                                                ss_y, mi_row, mi_col, bsize,
                                                ptree_luma);

    bool partition_allowed[ALL_PARTITION_TYPES];
    init_allowed_partitions_for_signaling(
        partition_allowed, cm, tree_type,
        (parent ? parent->region_type : INTRA_REGION), mi_row, mi_col, ss_x,
        ss_y, bsize, chroma_ref_info);
    if (derived_partition != PARTITION_INVALID &&
        partition_allowed[derived_partition]) {
      assert(derived_partition == PARTITION_HORZ ||
             derived_partition == PARTITION_VERT ||
             derived_partition == PARTITION_NONE ||
             derived_partition == PARTITION_SPLIT);
      implied_first_partition = derived_partition;
    }
    if (implied_first_partition != PARTITION_INVALID) {
      first_partition = implied_first_partition;
    } else if (partition_allowed[PARTITION_NONE] &&
               (block_size_wide[bsize] <= block_size_wide[final_bsize]) &&
               (block_size_high[bsize] <= block_size_high[final_bsize])) {
      first_partition = PARTITION_NONE;
    } else if (partition_allowed[PARTITION_SPLIT]) {
      first_partition = PARTITION_SPLIT;
    } else if (partition_allowed[PARTITION_HORZ]) {
      first_partition = PARTITION_HORZ;
    } else if (partition_allowed[PARTITION_VERT]) {
      first_partition = PARTITION_VERT;
    }
  }
  assert(first_partition != PARTITION_INVALID);

  if (first_partition == PARTITION_NONE) {
    ptree->partition = first_partition;
    return;
  }

  const BLOCK_SIZE subsize = subsize_lookup[PARTITION_SPLIT][bsize];
  const int hbs_w = mi_size_wide[bsize] >> 1;
  const int hbs_h = mi_size_high[bsize] >> 1;

  ptree->partition = first_partition;
  const int track_ptree_luma =
      is_luma_chroma_share_same_partition(tree_type, ptree_luma, bsize);

  if (first_partition == PARTITION_SPLIT) {
    ptree->partition = first_partition;
    ptree->sub_tree[0] = av2_alloc_ptree_node(ptree, 0);
    ptree->sub_tree[1] = av2_alloc_ptree_node(ptree, 1);
    ptree->sub_tree[2] = av2_alloc_ptree_node(ptree, 2);
    ptree->sub_tree[3] = av2_alloc_ptree_node(ptree, 3);
    build_one_split_tree(cm, tree_type, mi_row, mi_col, subsize,
                         ptree->sub_tree[0],
                         track_ptree_luma ? ptree_luma->sub_tree[0] : NULL);
    build_one_split_tree(cm, tree_type, mi_row, mi_col + hbs_w, subsize,
                         ptree->sub_tree[1],
                         track_ptree_luma ? ptree_luma->sub_tree[1] : NULL);
    build_one_split_tree(cm, tree_type, mi_row + hbs_h, mi_col, subsize,
                         ptree->sub_tree[2],
                         track_ptree_luma ? ptree_luma->sub_tree[2] : NULL);
    build_one_split_tree(cm, tree_type, mi_row + hbs_h, mi_col + hbs_w, subsize,
                         ptree->sub_tree[3],
                         track_ptree_luma ? ptree_luma->sub_tree[3] : NULL);
    return;
  }

  ptree->sub_tree[0] = av2_alloc_ptree_node(ptree, 0);
  ptree->sub_tree[1] = av2_alloc_ptree_node(ptree, 1);

  const PARTITION_TYPE second_partition =
      (first_partition == PARTITION_HORZ) ? PARTITION_VERT : PARTITION_HORZ;

#ifndef NDEBUG
  // Boundary sanity checks for 2nd partitions.
  const BLOCK_SIZE subsize_of_first_partition =
      subsize_lookup[first_partition][bsize];
  {
    const PARTITION_TYPE derived_second_first_partition =
        av2_get_normative_forced_partition_type(
            &cm->mi_params, tree_type, ss_x, ss_y, mi_row, mi_col,
            subsize_of_first_partition, ptree_luma);

    bool partition_allowed[ALL_PARTITION_TYPES];
    init_allowed_partitions_for_signaling(
        partition_allowed, cm, tree_type,
        (parent ? parent->region_type : INTRA_REGION), mi_row, mi_col, ss_x,
        ss_y, subsize_of_first_partition, chroma_ref_info);
    if (derived_second_first_partition != PARTITION_INVALID &&
        partition_allowed[derived_second_first_partition]) {
      assert(second_partition == derived_second_first_partition);
    }
  }

  {
    const int mi_row_second_second =
        (first_partition == PARTITION_HORZ) ? mi_row + hbs_h : mi_row;
    const int mi_col_second_second =
        (first_partition == PARTITION_VERT) ? mi_col + hbs_w : mi_col;
    const PARTITION_TYPE derived_second_second_partition =
        av2_get_normative_forced_partition_type(
            &cm->mi_params, tree_type, ss_x, ss_y, mi_row_second_second,
            mi_col_second_second, subsize_of_first_partition, ptree_luma);

    bool partition_allowed[ALL_PARTITION_TYPES];
    init_allowed_partitions_for_signaling(
        partition_allowed, cm, tree_type,
        (parent ? parent->region_type : INTRA_REGION), mi_row_second_second,
        mi_col_second_second, ss_x, ss_y, subsize_of_first_partition,
        chroma_ref_info);
    if (derived_second_second_partition != PARTITION_INVALID &&
        partition_allowed[derived_second_second_partition]) {
      assert(second_partition == derived_second_second_partition);
    }
  }
#endif  // NDEBUG

  ptree->sub_tree[0]->partition = second_partition;
  ptree->sub_tree[0]->sub_tree[0] = av2_alloc_ptree_node(ptree, 0);
  ptree->sub_tree[0]->sub_tree[1] = av2_alloc_ptree_node(ptree, 1);

  ptree->sub_tree[1]->partition = second_partition;
  ptree->sub_tree[1]->sub_tree[0] = av2_alloc_ptree_node(ptree, 0);
  ptree->sub_tree[1]->sub_tree[1] = av2_alloc_ptree_node(ptree, 1);

  const int track_subtree0_luma =
      track_ptree_luma && is_luma_chroma_share_same_partition(
                              tree_type, ptree_luma->sub_tree[0], bsize);
  const int track_subtree1_luma =
      track_ptree_luma && is_luma_chroma_share_same_partition(
                              tree_type, ptree_luma->sub_tree[1], bsize);
  if (first_partition == PARTITION_HORZ) {
    assert(second_partition == PARTITION_VERT);
    build_one_split_tree(
        cm, tree_type, mi_row, mi_col, subsize, ptree->sub_tree[0]->sub_tree[0],
        track_subtree0_luma ? ptree_luma->sub_tree[0]->sub_tree[0] : NULL);
    build_one_split_tree(
        cm, tree_type, mi_row, mi_col + hbs_w, subsize,
        ptree->sub_tree[0]->sub_tree[1],
        track_subtree0_luma ? ptree_luma->sub_tree[0]->sub_tree[1] : NULL);
    build_one_split_tree(
        cm, tree_type, mi_row + hbs_h, mi_col, subsize,
        ptree->sub_tree[1]->sub_tree[0],
        track_subtree1_luma ? ptree_luma->sub_tree[1]->sub_tree[0] : NULL);
    build_one_split_tree(
        cm, tree_type, mi_row + hbs_h, mi_col + hbs_w, subsize,
        ptree->sub_tree[1]->sub_tree[1],
        track_subtree1_luma ? ptree_luma->sub_tree[1]->sub_tree[1] : NULL);
  } else {
    assert(first_partition == PARTITION_VERT);
    assert(second_partition == PARTITION_HORZ);
    build_one_split_tree(
        cm, tree_type, mi_row, mi_col, subsize, ptree->sub_tree[0]->sub_tree[0],
        track_subtree0_luma ? ptree_luma->sub_tree[0]->sub_tree[0] : NULL);
    build_one_split_tree(
        cm, tree_type, mi_row + hbs_h, mi_col, subsize,
        ptree->sub_tree[0]->sub_tree[1],
        track_subtree0_luma ? ptree_luma->sub_tree[0]->sub_tree[1] : NULL);
    build_one_split_tree(
        cm, tree_type, mi_row, mi_col + hbs_w, subsize,
        ptree->sub_tree[1]->sub_tree[0],
        track_subtree1_luma ? ptree_luma->sub_tree[1]->sub_tree[0] : NULL);
    build_one_split_tree(
        cm, tree_type, mi_row + hbs_h, mi_col + hbs_w, subsize,
        ptree->sub_tree[1]->sub_tree[1],
        track_subtree1_luma ? ptree_luma->sub_tree[1]->sub_tree[1] : NULL);
  }
}

void av2_build_partition_tree_fixed_partitioning(
    AV2_COMMON *const cm, TREE_TYPE tree_type, int mi_row, int mi_col,
    PARTITION_TREE *ptree, const PARTITION_TREE *ptree_luma) {
  const BLOCK_SIZE sb_size = cm->sb_size;
  build_one_split_tree(cm, tree_type, mi_row, mi_col, sb_size, ptree,
                       ptree_luma);
}

static PARTITION_TYPE get_preset_partition(const AV2_COMMON *cm,
                                           TREE_TYPE tree_type, int mi_row,
                                           int mi_col, BLOCK_SIZE bsize,
                                           PARTITION_TREE *ptree) {
  if (ptree) {
    return ptree->partition;
  }
  if (bsize >= BLOCK_8X8) {
    const int plane_type = (tree_type == CHROMA_PART);
    return get_partition(cm, plane_type, mi_row, mi_col, bsize);
  }
  return PARTITION_NONE;
}

static void init_partition_costs(const AV2_COMMON *const cm,
                                 const MACROBLOCK *const x, TREE_TYPE tree_type,
                                 REGION_TYPE parent_region_type, int mi_row,
                                 int mi_col, int ssx, int ssy, BLOCK_SIZE bsize,
                                 const PARTITION_TREE *ptree_luma,
                                 const CHROMA_REF_INFO *chroma_ref_info,
                                 int *partition_cost) {
  memset(partition_cost, 0, ALL_PARTITION_TYPES * sizeof(*partition_cost));

  PARTITION_TYPE derived_partition = av2_get_normative_forced_partition_type(
      &cm->mi_params, tree_type, ssx, ssy, mi_row, mi_col, bsize, ptree_luma);

  bool partition_allowed[ALL_PARTITION_TYPES];
  init_allowed_partitions_for_signaling(partition_allowed, cm, tree_type,
                                        parent_region_type, mi_row, mi_col, ssx,
                                        ssy, bsize, chroma_ref_info);
  if (derived_partition != PARTITION_INVALID &&
      partition_allowed[derived_partition]) {
    return;  // keep signaling costs zero.
  }
  derived_partition = only_allowed_partition(partition_allowed);
  if (derived_partition != PARTITION_INVALID) {
    return;  // keep signaling costs zero.
  }

  // Partitioning is allowed: compute costs for each partition type.
  const ModeCosts *const mode_costs = &x->mode_costs;
  const MACROBLOCKD *const xd = &x->e_mbd;
  const int plane_index = (tree_type == CHROMA_PART);

  for (PARTITION_TYPE part = 0; part < ALL_PARTITION_TYPES; part++) {
    if (!partition_allowed[part]) {
      continue;  // keep signaling costs zero (unused).
    }
    const bool do_split = part != PARTITION_NONE;
    bool implied_do_split;
    if (is_do_split_implied(partition_allowed, &implied_do_split)) {
      assert(do_split == implied_do_split);
    } else {
      const int ctx =
          partition_plane_context(xd, mi_row, mi_col, bsize, 0, SPLIT_CTX_MODE);
      partition_cost[part] +=
          mode_costs->do_split_cost[plane_index][ctx][do_split];
    }
    if (!do_split) {
      continue;
    }
    const bool do_square_split = part == PARTITION_SPLIT;
    if (partition_allowed[PARTITION_SPLIT]) {
      const int square_split_ctx = partition_plane_context(
          xd, mi_row, mi_col, bsize, 0, SQUARE_SPLIT_CTX_MODE);
      partition_cost[part] +=
          mode_costs->do_square_split_cost[plane_index][square_split_ctx]
                                          [do_square_split];
    }
    if (do_square_split) {
      continue;
    }
    RECT_PART_TYPE rect_type = rect_type_implied_by_bsize(bsize, tree_type);
    if (rect_type == RECT_INVALID) {
      rect_type = only_allowed_rect_type(partition_allowed);
    }
    if (rect_type == RECT_INVALID) {
      rect_type = get_rect_part_type(part);
      const int rect_type_ctx = partition_plane_context(
          xd, mi_row, mi_col, bsize, 0, RECT_TYPE_CTX_MODE);
      partition_cost[part] +=
          mode_costs->rect_type_cost[plane_index][rect_type_ctx][rect_type];
    } else if (rect_type != get_rect_part_type(part)) {
      partition_cost[part] = 0;  // unused
      continue;
    }
    const int rect_type_context = 0;
    bool do_ext_partition = (part >= PARTITION_HORZ_3);
    bool implied_do_ext;
    if (is_do_ext_partition_implied(partition_allowed, rect_type,
                                    &implied_do_ext)) {
      if (do_ext_partition != implied_do_ext) {
        partition_cost[part] = 0;  // unused
        continue;
      }
    } else {
      const int ctx = partition_plane_context(xd, mi_row, mi_col, bsize,
                                              rect_type, EXT_PART_CTX_MODE);
      partition_cost[part] +=
          mode_costs->do_ext_partition_cost[plane_index][rect_type_context][ctx]
                                           [do_ext_partition];
    }
    if (do_ext_partition) {
      const bool do_uneven_4way_partition = (part >= PARTITION_HORZ_4A);
      bool implied_do_uneven_4way;
      if (is_do_uneven_4way_partition_implied(partition_allowed, rect_type,
                                              &implied_do_uneven_4way)) {
        if (do_uneven_4way_partition != implied_do_uneven_4way) {
          partition_cost[part] = 0;  // unused
          continue;
        }
      } else {
        const int ctx = partition_plane_context(xd, mi_row, mi_col, bsize,
                                                rect_type, FOUR_WAY_CTX_MODE);
        partition_cost[part] +=
            mode_costs
                ->do_uneven_4way_partition_cost[plane_index][rect_type_context]
                                               [ctx][do_uneven_4way_partition];
      }
      if (do_uneven_4way_partition) {
        partition_cost[part] += av2_cost_literal(1);
      }
    }
  }
}

static bool plane_has_few_colors(const MACROBLOCKD *xd,
                                 const struct buf_2d *src, int rows, int cols,
                                 int max_colors) {
  const uint16_t *const src16 = src->buf;
  const int shift = xd->bd - 8;
  uint8_t has_color[1 << 8] = { 0 };
  int count = 0;
  for (int r = 0; r < rows; ++r) {
    const uint16_t *const row = src16 + (ptrdiff_t)r * src->stride;
    for (int c = 0; c < cols; ++c) {
      const int val = AVMMIN((int)(row[c] >> shift), 255);
      if (has_color[val]) continue;
      has_color[val] = 1;
      if (++count > max_colors) return false;
    }
  }
  return true;
}

// Screen content has at most 8 levels in a chroma plane or 64 in luma.
static bool has_few_colors(const AV2_COMMON *cm, const MACROBLOCK *x,
                           int mi_row, int mi_col, BLOCK_SIZE bsize, int uv_w,
                           int uv_h) {
  const MACROBLOCKD *const xd = &x->e_mbd;
  if (plane_has_few_colors(xd, &x->plane[AVM_PLANE_U].src, uv_h, uv_w, 8) ||
      plane_has_few_colors(xd, &x->plane[AVM_PLANE_V].src, uv_h, uv_w, 8)) {
    return true;
  }
  const int rows =
      AVMMIN(block_size_high[bsize], cm->height - mi_row * MI_SIZE);
  const int cols = AVMMIN(block_size_wide[bsize], cm->width - mi_col * MI_SIZE);
  return plane_has_few_colors(xd, &x->plane[AVM_PLANE_Y].src, rows, cols, 64);
}

// Square blocks from 16x16 to 256x256 in 4:2:0 code their chroma with
// 8x8..64x64 transforms, which can quantize localized chroma details away.
static bool may_split_on_chroma(const AV2_COMP *cpi, const MACROBLOCKD *xd,
                                BLOCK_SIZE bsize, const PARTITION_TREE *ptree) {
  const AV2_COMMON *const cm = &cpi->common;
  return cpi->sf.rt_sf.split_for_chroma_detail &&
         cpi->sf.rt_sf.use_nonrd_pickmode && ptree != NULL &&
         (bsize == BLOCK_256X256 || bsize == BLOCK_128X128 ||
          bsize == BLOCK_64X64 || bsize == BLOCK_32X32 ||
          bsize == BLOCK_16X16) &&
         xd->tree_type == SHARED_PART && av2_num_planes(cm) > 1 &&
         cm->seq_params.subsampling_x && cm->seq_params.subsampling_y;
}

static bool intra_chroma_detail_needs_split(const AV2_COMP *cpi,
                                            const MACROBLOCK *x, int mi_row,
                                            int mi_col, BLOCK_SIZE bsize) {
  const AV2_COMMON *const cm = &cpi->common;
  const MACROBLOCKD *const xd = &x->e_mbd;
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  if (x->source_variance >= 50 || is_inter_block(mbmi, xd->tree_type) ||
      is_intrabc_block(mbmi, xd->tree_type)) {
    return false;
  }

  const bool check_4x4 = (bsize == BLOCK_16X16);
  const int sub = check_4x4 ? 4 : 8;
  const BLOCK_SIZE sub_bs = check_4x4 ? BLOCK_4X4 : BLOCK_8X8;
  int vis_w;
  int vis_h;
  av2_get_visible_chroma_size_nonrd(cm, mi_row, mi_col, bsize, &vis_w, &vis_h);
  if (vis_w < sub || vis_h < sub) return false;

  for (int plane = AVM_PLANE_U; plane <= AVM_PLANE_V; ++plane) {
    const struct macroblock_plane *const p = &x->plane[plane];
    const int64_t dq =
        ROUND_POWER_OF_TWO(p->dequant_QTX[1], QUANT_TABLE_BITS) >> (xd->bd - 8);
    const unsigned int thresh = (unsigned int)AVMMAX(32, (dq * dq) >> 8);
    for (int r = 0; r < vis_h; r += sub) {
      for (int c = 0; c < vis_w; c += sub) {
        struct buf_2d buf = p->src;
        buf.buf += AVMMIN(r, vis_h - sub) * buf.stride + AVMMIN(c, vis_w - sub);
        if (av2_high_get_sby_perpixel_variance(cpi, &buf, sub_bs, xd->bd) >
            thresh) {
          return true;
        }
      }
    }
  }
  return false;
}

// A coded inter block can still lose a local chroma residual in the whole
// block transform. Split when an 8x8 chroma area (for >= 32x32 blocks) or a
// 4x4 chroma area (for 16x16 blocks with few colors or error above four times
// the block's mean luma error) exceeds its quantizer-scaled SSE threshold.
// Skipped blocks get their chroma checked in the mode search.
static bool inter_chroma_residual_needs_split(const AV2_COMP *cpi,
                                              MACROBLOCK *x, int mi_row,
                                              int mi_col, BLOCK_SIZE bsize) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCKD *const xd = &x->e_mbd;
  const MB_MODE_INFO *const mi = xd->mi[0];
  if (!is_inter_block(mi, xd->tree_type) ||
      is_intrabc_block(mi, xd->tree_type) || has_second_ref(mi) ||
      is_tip_ref_frame(mi->ref_frame[0]) || x->txfm_search_info.skip_txfm) {
    return false;
  }
  if (x->best_pred_sse_uv == NONRD_CHROMA_SSE_SPLIT_ALWAYS) return true;

  const bool check_4x4 = (bsize == BLOCK_16X16);
  const int sub = check_4x4 ? 4 : 8;
  uint64_t uv_thresh[2];
  av2_get_chroma_sse_thresh_nonrd(x, bsize, uv_thresh);
  if (x->best_pred_sse_uv >= 0 &&
      x->best_pred_sse_uv <= (int64_t)AVMMIN(uv_thresh[0], uv_thresh[1])) {
    return false;
  }

  int vis_w;
  int vis_h;
  av2_get_visible_chroma_size_nonrd(cm, mi_row, mi_col, bsize, &vis_w, &vis_h);
  if (vis_w < sub || vis_h < sub) return false;

  set_ref_ptrs(cm, xd, mi->ref_frame[0], NONE_FRAME);
  const YV12_BUFFER_CONFIG *cfg = get_ref_frame_yv12_buf(cm, mi->ref_frame[0]);
  if (cfg == NULL) return false;
  av2_setup_pre_planes(xd, 0, cfg, mi_row, mi_col,
                       xd->block_ref_scale_factors[0], av2_num_planes(cm),
                       &mi->chroma_ref_info);

  const uint64_t stop_sse =
      check_4x4 ? (uint64_t)AVMMAX((int64_t)0, x->best_pred_sse_y >> 2) : 0;
  const bool check_whole = (x->best_pred_sse_uv < 0 || !check_4x4);
  const uint64_t max_sse = av2_check_chroma_subblk_sse_nonrd(
      cpi, x, bsize, vis_w, vis_h, uv_thresh, stop_sse, check_whole);
  if (max_sse == 0) return false;
  if (!check_4x4 || max_sse > stop_sse) return true;
  return has_few_colors(cm, x, mi_row, mi_col, bsize, vis_w, vis_h);
}

// Writes a split of the block into the mode info grid. A quarter that cannot
// use PARTITION_NONE inside the frame is split further so
// build_one_split_tree() constructs a valid normative partition tree at frame
// boundaries.
static void set_split_mi_grid(AV2_COMMON *cm, int mi_row, int mi_col,
                              BLOCK_SIZE bsize) {
  const BLOCK_SIZE subsize = get_partition_subsize(bsize, PARTITION_SPLIT);
  if (subsize == BLOCK_INVALID) return;

  CommonModeInfoParams *const mi_params = &cm->mi_params;
  const int hbs = mi_size_wide[bsize] / 2;
  for (int i = 0; i < SUB_PARTITIONS_SPLIT; ++i) {
    const int row = mi_row + (i >> 1) * hbs;
    const int col = mi_col + (i & 1) * hbs;
    if (row >= mi_params->mi_rows || col >= mi_params->mi_cols) continue;
    if (subsize > BLOCK_4X4 && (row + hbs / 2 >= mi_params->mi_rows ||
                                col + hbs / 2 >= mi_params->mi_cols)) {
      set_split_mi_grid(cm, row, col, subsize);
      continue;
    }
    const int grid_idx = get_mi_grid_idx(mi_params, row, col);
    const int alloc_idx = get_alloc_mi_idx(mi_params, row, col);
    MB_MODE_INFO *const mi = mi_params->mi_grid_base[grid_idx] =
        get_mi_alloc_entry(mi_params, alloc_idx);
    mi->sb_type[PLANE_TYPE_Y] = subsize;
    mi->sb_type[PLANE_TYPE_UV] = subsize;
  }
}

// Extracts an unscaled single-ref (buffer, fullpel MV) from causal neighbor
// (r, c) for non-RD motion-merge candidate evaluation.
static bool get_nbr_ref_fmv_nonrd(const AV2_COMMON *cm, int r, int c,
                                  const YV12_BUFFER_CONFIG **yv_out,
                                  FULLPEL_MV *fmv_out) {
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  const MB_MODE_INFO *const mi =
      mi_params->mi_grid_base[r * mi_params->mi_stride + c];
  const MV_REFERENCE_FRAME rf = mi ? mi->ref_frame[0] : NONE_FRAME;
  if (rf < 0 || rf >= INTER_REFS_PER_FRAME || mi->mv[0].as_int == INVALID_MV ||
      !(cm->ref_frame_flags & (1 << rf)) ||
      (cm->bru.enabled && rf == cm->bru.update_ref_idx)) {
    return false;
  }
  const YV12_BUFFER_CONFIG *const yv = get_ref_frame_yv12_buf(cm, rf);
  if (yv == NULL || yv->y_crop_width != cm->width ||
      yv->y_crop_height != cm->height) {
    return false;
  }
  *yv_out = yv;
  *fmv_out = get_fullmv_from_mv(&mi->mv[0].as_mv);
  return true;
}

// Returns true when an above/left causal neighbor's (ref, fullpel MV) (or
// optional (primary_ref, 0, 0) fallback) predicts the whole block within
// qstep^2 >> whole_shift and every sub-block within qstep^2 >> sub_shift.
static bool nbr_mv_merge_sse_ok(const AV2_COMP *cpi, const TileInfo *tile_info,
                                const MACROBLOCK *x, int mi_row, int mi_col,
                                BLOCK_SIZE bsize, bool is_horz_sq,
                                bool try_zero_mv, int whole_shift,
                                int sub_shift) {
  const AV2_COMMON *const cm = &cpi->common;
  const MACROBLOCKD *const xd = &x->e_mbd;
  const int y0 = mi_row * MI_SIZE;
  const int x0 = mi_col * MI_SIZE;
  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  if (y0 + bh > cm->height || x0 + bw > cm->width) return false;

  // Gather unique causal (above, left) neighbor MVs within the tile, plus
  // optional (primary_ref, 0, 0) fallback.
  const YV12_BUFFER_CONFIG *c_yv[3];
  FULLPEL_MV c_mv[3];
  int n_cands = 0;
  if (mi_row > tile_info->mi_row_start &&
      get_nbr_ref_fmv_nonrd(cm, mi_row - 1, mi_col, &c_yv[0], &c_mv[0])) {
    n_cands = 1;
  }
  const YV12_BUFFER_CONFIG *tyv;
  FULLPEL_MV tmv;
  if (mi_col > tile_info->mi_col_start &&
      get_nbr_ref_fmv_nonrd(cm, mi_row, mi_col - 1, &tyv, &tmv) &&
      (n_cands == 0 || c_yv[0] != tyv || c_mv[0].row != tmv.row ||
       c_mv[0].col != tmv.col)) {
    c_yv[n_cands] = tyv;
    c_mv[n_cands++] = tmv;
  }
  const MV_REFERENCE_FRAME zrf =
      (cm->bru.enabled && cm->bru.update_ref_idx == 0) ? 1 : 0;
  if (try_zero_mv && (cm->ref_frame_flags & (1 << zrf))) {
    const YV12_BUFFER_CONFIG *const zyv = get_ref_frame_yv12_buf(cm, zrf);
    if (zyv != NULL && zyv->y_crop_width == cm->width &&
        zyv->y_crop_height == cm->height &&
        (n_cands < 1 || c_yv[0] != zyv || c_mv[0].row || c_mv[0].col) &&
        (n_cands < 2 || c_yv[1] != zyv || c_mv[1].row || c_mv[1].col)) {
      c_yv[n_cands] = zyv;
      c_mv[n_cands++] = (FULLPEL_MV){ 0, 0 };
    }
  }
  if (n_cands == 0) return false;

  // Compute segment-aware quantizer step (8-bit pixel units; skip lossless).
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  const struct segmentation *const seg = &cm->seg;
  int seg_id = 0;
  if (seg->enabled) {
    const uint8_t *const map =
        seg->update_map ? cpi->enc_seg.map : cm->last_frame_seg_map;
    if (map != NULL) {
      seg_id = get_segment_id(mi_params, map, bsize, mi_row, mi_col);
    }
  }
  if (xd->lossless[seg_id]) return false;
  const avm_bit_depth_t bit_depth = cm->seq_params.bit_depth;
  const int qindex =
      av2_get_qindex(seg, seg_id, cm->quant_params.base_qindex, bit_depth);
  const int32_t ac_q = av2_ac_quant_QTX(qindex, 0, 0, bit_depth);
  const int64_t qstep_px = av2_luma_qstep_px_nonrd(ac_q, xd->bd);
  const uint64_t qstep_sq = (uint64_t)(qstep_px * qstep_px);

  const uint64_t whole_cap = ((uint64_t)bw * bh * qstep_sq) >> whole_shift;
  const BLOCK_SIZE sub_bs = get_partition_subsize(
      bsize, is_horz_sq ? PARTITION_SPLIT : PARTITION_VERT);
  const int n_subs = is_horz_sq ? 4 : 2;
  const int sw = block_size_wide[sub_bs];
  const int sh = block_size_high[sub_bs];
  const uint64_t sub_cap = ((uint64_t)sw * sh * qstep_sq) >> sub_shift;
  const int src_stride = cpi->source->y_stride;
  const uint16_t *const src_base = cpi->source->y_buffer + y0 * src_stride + x0;

  for (int c = 0; c < n_cands; ++c) {
    const YV12_BUFFER_CONFIG *const yv = c_yv[c];
    const int ry = y0 + c_mv[c].row;
    const int rx = x0 + c_mv[c].col;
    if (ry < 0 || rx < 0 || ry + bh > yv->y_crop_height ||
        rx + bw > yv->y_crop_width) {
      continue;
    }
    const uint16_t *const ref_base = yv->y_buffer + ry * yv->y_stride + rx;
    uint64_t sse_w = 0;
    bool all_ok = true;
    for (int s = 0; s < n_subs; ++s) {
      const int sr = is_horz_sq ? ((s >> 1) * sh) : 0;
      const int sc = is_horz_sq ? ((s & 1) * sw) : (s * sw);
      unsigned int sse_s = 0;
      cpi->fn_ptr[sub_bs].vf(src_base + sr * src_stride + sc, src_stride,
                             ref_base + sr * yv->y_stride + sc, yv->y_stride,
                             &sse_s);
      sse_w += sse_s;
      if ((uint64_t)sse_s > sub_cap || sse_w > whole_cap) {
        all_ok = false;
        break;
      }
    }
    if (all_ok) return true;
  }
  return false;
}

// Collapses a VBP split (<= 32x32) to PARTITION_NONE in non-RD mode when an
// above or left neighbor's (ref, fullpel MV) predicts the whole block and
// every sub-block within a quantizer-scaled skip-floor SSE bound.
static bool try_skip_motion_merge_nonrd(const AV2_COMP *cpi,
                                        const TileInfo *tile_info,
                                        const MACROBLOCK *x, int mi_row,
                                        int mi_col, BLOCK_SIZE bsize,
                                        PARTITION_TYPE cur_part,
                                        PARTITION_TREE *ptree) {
  const AV2_COMMON *const cm = &cpi->common;
  const MACROBLOCKD *const xd = &x->e_mbd;
  if (ptree == NULL || xd->tree_type != SHARED_PART ||
      x->in_chroma_split_nonrd) {
    return false;
  }
  // AV2 represents 4-way splits as HORZ -> two VERT children; restrict to
  // <= 32x32 so 64x64 blocks keep <= 32x32 winner TX search.
  const bool is_horz_sq = (cur_part == PARTITION_HORZ) &&
                          (bsize == BLOCK_32X32 || bsize == BLOCK_16X16);
  const bool is_vert_rect = (cur_part == PARTITION_VERT) &&
                            (bsize == BLOCK_32X16 || bsize == BLOCK_16X8);
  if (!is_horz_sq && !is_vert_rect) return false;

  if (!nbr_mv_merge_sse_ok(cpi, tile_info, x, mi_row, mi_col, bsize, is_horz_sq,
                           /*try_zero_mv=*/false, /*whole_shift=*/6,
                           /*sub_shift=*/5)) {
    return false;
  }

  for (int i = 0; i < 4; ++i) {
    av2_free_ptree_recursive(ptree->sub_tree[i]);
    ptree->sub_tree[i] = NULL;
  }
  ptree->partition = PARTITION_NONE;
  if (is_vert_rect) {
    ptree->bsize = bsize;
    const PARTITION_TREE *const parent = ptree->parent;
    set_chroma_ref_info(
        xd->tree_type, mi_row, mi_col, ptree->index, bsize,
        &ptree->chroma_ref_info, parent ? &parent->chroma_ref_info : NULL,
        parent ? parent->bsize : BLOCK_INVALID,
        parent ? parent->partition : PARTITION_NONE,
        cm->seq_params.subsampling_x, cm->seq_params.subsampling_y);
  }
  return true;
}

// Returns true when an interior square single-ref camera inter block
// (32x32 or 16x16) has localized quadrant prediction error exceeding
// qmax_mult * qstep^2 and at least qmin_ratio times the minimum quadrant SSE.
static bool inter_luma_motion_needs_split(const AV2_COMP *cpi, MACROBLOCK *x,
                                          int mi_row, int mi_col,
                                          BLOCK_SIZE bsize,
                                          int64_t whole_sse_bound, bool is_skip,
                                          uint64_t qmax_mult,
                                          uint64_t qmin_ratio) {
  if (is_skip) return false;
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCKD *const xd = &x->e_mbd;
  const int bs_px = block_size_wide[bsize];
  assert(bs_px == block_size_high[bsize]);
  if (mi_row * MI_SIZE + bs_px > cm->height ||
      mi_col * MI_SIZE + bs_px > cm->width) {
    return false;
  }
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  const MV_REFERENCE_FRAME rf = mbmi->ref_frame[0];
  if (has_second_ref(mbmi) || rf < 0 || rf >= INTER_REFS_PER_FRAME) {
    return false;
  }
  const int64_t qstep_px =
      av2_luma_qstep_px_nonrd(x->plane[AVM_PLANE_Y].dequant_QTX[1], xd->bd);
  const uint64_t qmax_thresh = qmax_mult * (uint64_t)(qstep_px * qstep_px);
  if (whole_sse_bound <= (int64_t)qmax_thresh) {
    return false;
  }
  const struct macroblock_plane *const p = &x->plane[AVM_PLANE_Y];
  const struct macroblockd_plane *const pd = &xd->plane[AVM_PLANE_Y];
  uint16_t *pred_buf = pd->dst.buf;
  int pred_stride = pd->dst.stride;
  if (!x->reuse_inter_pred_y) {
    const YV12_BUFFER_CONFIG *const cfg = get_ref_frame_yv12_buf(cm, rf);
    if (cfg == NULL || cfg->y_crop_width != cm->width ||
        cfg->y_crop_height != cm->height) {
      return false;
    }
    set_ref_ptrs(cm, xd, rf, NONE_FRAME);
    av2_setup_pre_planes(xd, 0, cfg, mi_row, mi_col,
                         xd->block_ref_scale_factors[0], 1,
                         &mbmi->chroma_ref_info);
    if (!av2_get_direct_int_mv_pred_nonrd(cm, xd, mbmi, AVM_PLANE_Y, bs_px,
                                          bs_px, &pred_buf, &pred_stride)) {
      struct macroblockd_plane *const planes = xd->plane;
      const BUFFER_SET orig_dst = {
        { planes[0].dst.buf, planes[1].dst.buf, planes[2].dst.buf },
        { planes[0].dst.stride, planes[1].dst.stride, planes[2].dst.stride },
      };
      av2_enc_build_inter_predictor(cm, xd, mi_row, mi_col, &orig_dst, bsize,
                                    AVM_PLANE_Y, AVM_PLANE_Y,
                                    x->tip_unit_hooks);
    }
  }
  const BLOCK_SIZE q_bs = get_partition_subsize(bsize, PARTITION_SPLIT);
  const int hs_px = bs_px >> 1;
  uint64_t qmax = 0;
  uint64_t qmin = UINT64_MAX;
  for (int i = 0; i < 4; ++i) {
    const int rr = (i >> 1) * hs_px;
    const int cc = (i & 1) * hs_px;
    unsigned int sse = 0;
    cpi->fn_ptr[q_bs].vf(p->src.buf + rr * p->src.stride + cc, p->src.stride,
                         pred_buf + rr * pred_stride + cc, pred_stride, &sse);
    qmax = AVMMAX(qmax, (uint64_t)sse);
    qmin = AVMMIN(qmin, (uint64_t)sse);
  }
  return qmax > qmax_thresh && qmax >= qmin * qmin_ratio;
}

// Reuses or allocates the PARTITION_NONE PICK_MODE_CONTEXT on pc_tree with
// refreshed chroma reference info for (mi_row, mi_col, bsize).
static PICK_MODE_CONTEXT *get_or_reset_nonrd_none_pmc(
    const AV2_COMMON *cm, ThreadData *td, const MACROBLOCKD *xd,
    PC_TREE *pc_tree, REGION_TYPE cur_region_type, int mi_row, int mi_col,
    BLOCK_SIZE bsize) {
  const int ss_x = xd->plane[1].subsampling_x;
  const int ss_y = xd->plane[1].subsampling_y;
  PICK_MODE_CONTEXT **const slot =
      is_inter_sdp_chroma(cm, cur_region_type, xd->tree_type)
          ? &pc_tree->none_chroma
          : &pc_tree->none[cur_region_type];
  if (*slot == NULL) {
    *slot = av2_alloc_pmc(cm, xd->tree_type, mi_row, mi_col, bsize, pc_tree,
                          PARTITION_NONE, 0, ss_x, ss_y, &td->shared_coeff_buf);
  } else {
    av2_reset_pmc(*slot);
    set_chroma_ref_info(
        xd->tree_type, mi_row, mi_col, 0, bsize, &(*slot)->chroma_ref_info,
        pc_tree->parent ? &pc_tree->parent->chroma_ref_info : NULL,
        pc_tree->parent ? pc_tree->parent->block_size : BLOCK_INVALID,
        PARTITION_NONE, ss_x, ss_y);
    (*slot)->mic.chroma_ref_info = (*slot)->chroma_ref_info;
  }
  return *slot;
}

// Returns true when ptree is a flat 4-way split: HORZ -> two VERT halves ->
// four PARTITION_NONE leaves.
static bool is_flat_4way_split(const PARTITION_TREE *ptree) {
  if (ptree == NULL || ptree->partition != PARTITION_HORZ) return false;
  for (int r = 0; r < 2; ++r) {
    const PARTITION_TREE *const h = ptree->sub_tree[r];
    if (h == NULL || h->partition != PARTITION_VERT) return false;
    for (int c = 0; c < 2; ++c) {
      if (h->sub_tree[c] == NULL ||
          h->sub_tree[c]->partition != PARTITION_NONE) {
        return false;
      }
    }
  }
  return true;
}

// Verifies normative legality of part at (mi_row, mi_col, bsize) and returns
// its exact signaling bit cost.
static bool is_part_allowed_and_cost(const AV2_COMMON *cm, const MACROBLOCK *x,
                                     REGION_TYPE parent_reg, int mi_row,
                                     int mi_col, BLOCK_SIZE bsize,
                                     const CHROMA_REF_INFO *chroma_ref_info,
                                     PARTITION_TYPE part, int *cost_out) {
  const MACROBLOCKD *const xd = &x->e_mbd;
  const int ss_x = xd->plane[1].subsampling_x;
  const int ss_y = xd->plane[1].subsampling_y;
  bool allowed[ALL_PARTITION_TYPES];
  init_allowed_partitions_for_signaling(allowed, cm, xd->tree_type, parent_reg,
                                        mi_row, mi_col, ss_x, ss_y, bsize,
                                        chroma_ref_info);
  const PARTITION_TYPE derived = av2_get_normative_forced_partition_type(
      &cm->mi_params, xd->tree_type, ss_x, ss_y, mi_row, mi_col, bsize, NULL);
  if (derived != PARTITION_INVALID && allowed[derived] && derived != part) {
    return false;
  }
  if (!allowed[part]) return false;
  int pcost[ALL_PARTITION_TYPES];
  init_partition_costs(cm, x, xd->tree_type, parent_reg, mi_row, mi_col, ss_x,
                       ss_y, bsize, NULL, chroma_ref_info, pcost);
  if (pcost[part] == INT_MAX) return false;
  *cost_out = pcost[part];
  return true;
}

// Allocates or refreshes a child PC_TREE node, sets its chroma ref info, and
// accumulates its partition signaling cost for node_part.
static PC_TREE *prepare_rd_pc_node(
    const AV2_COMMON *cm, MACROBLOCK *x, PC_TREE **slot, PC_TREE *parent,
    const CHROMA_REF_INFO *parent_cri, BLOCK_SIZE parent_bs,
    PARTITION_TYPE parent_part, int idx, int mi_row, int mi_col,
    BLOCK_SIZE bsize, REGION_TYPE region_type, PARTITION_TYPE node_part,
    int *part_cost_acc) {
  const MACROBLOCKD *const xd = &x->e_mbd;
  const int ss_x = xd->plane[1].subsampling_x;
  const int ss_y = xd->plane[1].subsampling_y;
  if (!*slot) {
    *slot = av2_alloc_pc_tree_node(xd->tree_type, mi_row, mi_col, cm->sb_size,
                                   bsize, parent, parent_part, idx, idx == 1,
                                   ss_x, ss_y);
  }
  PC_TREE *const node = *slot;
  node->region_type = region_type;
  node->partitioning = node_part;
  set_chroma_ref_info(xd->tree_type, mi_row, mi_col, idx, bsize,
                      &node->chroma_ref_info, parent_cri, parent_bs,
                      parent_part, ss_x, ss_y);
  int cost = 0;
  if (!is_part_allowed_and_cost(cm, x, region_type, mi_row, mi_col, bsize,
                                &node->chroma_ref_info, node_part, &cost)) {
    return NULL;
  }
  *part_cost_acc += cost;
  return node;
}

// Evaluates a flat 4-way square split (HORZ -> VERT, VERT) against best_rd
// with per-child early exit. Returns true when the 4-way split beats best_rd.
static bool eval_rd_4way(AV2_COMP *cpi, ThreadData *td, TileDataEnc *tile_data,
                         TokenExtra **tp, int mi_row, int mi_col,
                         BLOCK_SIZE bsize, PC_TREE *pc_tree,
                         const PICK_MODE_CONTEXT *ctx_none,
                         REGION_TYPE parent_reg, int rdmult, int64_t best_rd,
                         bool save_mv_bank, const REF_MV_BANK *pre_mv_bank,
                         bool save_warp_bank,
                         const WARP_PARAM_BANK *pre_warp_bank,
                         PICK_MODE_CONTEXT *ctx_child[4]) {
  AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  const TileInfo *const tile_info = &tile_data->tile_info;
  const REGION_TYPE cur_region_type = pc_tree->region_type;
  const BLOCK_SIZE horz_bs = get_partition_subsize(bsize, PARTITION_HORZ);
  const BLOCK_SIZE subsize = get_partition_subsize(bsize, PARTITION_SPLIT);

  int split_part_cost = 0;
  if (!is_part_allowed_and_cost(cm, x, parent_reg, mi_row, mi_col, bsize,
                                &ctx_none->chroma_ref_info, PARTITION_HORZ,
                                &split_part_cost)) {
    return false;
  }
  const int hbh = mi_size_high[bsize] / 2;
  const int hbw = mi_size_wide[bsize] / 2;
  for (int r = 0; r < 2; ++r) {
    const int hr = mi_row + r * hbh;
    PC_TREE *const h_node = prepare_rd_pc_node(
        cm, x, &pc_tree->horizontal[cur_region_type][r], pc_tree,
        &ctx_none->chroma_ref_info, bsize, PARTITION_HORZ, r, hr, mi_col,
        horz_bs, cur_region_type, PARTITION_VERT, &split_part_cost);
    if (!h_node) return false;
    for (int c = 0; c < 2; ++c) {
      const int cc = mi_col + c * hbw;
      PC_TREE *const c_node = prepare_rd_pc_node(
          cm, x, &h_node->vertical[cur_region_type][c], h_node,
          &h_node->chroma_ref_info, horz_bs, PARTITION_VERT, c, hr, cc, subsize,
          cur_region_type, PARTITION_NONE, &split_part_cost);
      if (!c_node) return false;
      ctx_child[(r << 1) | c] = get_or_reset_nonrd_none_pmc(
          cm, td, xd, c_node, cur_region_type, hr, cc, subsize);
    }
  }
  int64_t split_rd = RDCOST(rdmult, split_part_cost, 0);
  if (split_rd >= best_rd) return false;

  const int num_planes = av2_num_planes(cm);
  if (save_mv_bank) xd->ref_mv_bank = *pre_mv_bank;
  if (save_warp_bank) xd->warp_param_bank = *pre_warp_bank;
  RD_SEARCH_MACROBLOCK_CONTEXT x_ctx;
  av2_save_context(x, &x_ctx, mi_row, mi_col, bsize, num_planes);
  set_split_mi_grid(cm, mi_row, mi_col, bsize);

  bool split_better = true;
  int dummy_rate;
  for (int i = 0; i < 4; ++i) {
    const int cr = mi_row + (i >> 1) * hbh;
    const int cc = mi_col + (i & 1) * hbw;
    if (subsize == BLOCK_16X16 && cpi->vaq_refresh) {
      av2_set_offsets(cpi, tile_info, x, cr, cc, subsize,
                      &ctx_child[i]->chroma_ref_info);
      x->mb_energy = av2_log_block_var(cpi, x, subsize
#if CONFIG_MIXED_LOSSLESS_ENCODE
                                       ,
                                       cr, cc
#endif  // CONFIG_MIXED_LOSSLESS_ENCODE
      );
    }
    RD_STATS child_rdc, child_budget;
    av2_invalid_rd_stats(&child_rdc);
    av2_init_rd_stats(&child_budget);
    child_budget.dist = best_rd - split_rd;
    child_budget.rdcost = child_budget.dist;
    pick_sb_modes(cpi, td, tile_data, x, cr, cc, &child_rdc, cur_region_type,
                  pc_tree->sb_root_partition_info, subsize, ctx_child[i],
                  child_budget, SB_SINGLE_PASS, NULL,
                  /*skip_inter_modes_by_none_part=*/false);
    if (child_rdc.rate == INT_MAX || child_rdc.rdcost >= child_budget.rdcost) {
      split_better = false;
      break;
    }
    split_rd += child_rdc.rdcost;
    if (split_rd >= best_rd) {
      split_better = false;
      break;
    }
    if (cpi->sf.inter_sf.prune_ref_frames >= 3) {
      const int ref_type = av2_ref_frame_type(ctx_child[i]->mic.ref_frame);
      av2_update_picked_ref_frames_mask(x, ref_type, subsize, cm->mib_size, cr,
                                        cc);
    }
    if (i < 3) {
      encode_b(cpi, tile_data, td, tp, cr, cc, DRY_RUN_NORMAL, subsize,
               PARTITION_NONE, ctx_child[i], &dummy_rate);
    }
  }
  av2_restore_context(cm, x, &x_ctx, mi_row, mi_col, bsize, num_planes);
  x->reuse_inter_pred_y = 0;
  return split_better;
}

// Square-only RD-cost motion partition refinement for motion_part_refine_rd on
// interior SHARED_PART 32x32 and 16x16 blocks:
//  - RD merge (32x32): when VBP chose a flat 4-way split and a causal neighbor
//    or zero MV passes the skip-floor SSE gate, compares PARTITION_NONE vs.
//    4x16x16 by RD cost (early-accepting NONE when skippable or within the
//    subpel skip-floor cap).
//  - RD split (32x32, 16x16): when VBP chose PARTITION_NONE and the block has
//    high RD cost and localized quadrant motion error, compares PARTITION_NONE
//    vs. a 4-way square split by RD cost with per-child early abort.
static bool try_rd_motion_part_refine(AV2_COMP *cpi, ThreadData *td,
                                      TileDataEnc *tile_data, TokenExtra **tp,
                                      int mi_row, int mi_col, BLOCK_SIZE bsize,
                                      PARTITION_TYPE partition,
                                      PARTITION_TREE *ptree, PC_TREE *pc_tree,
                                      PARTITION_TREE *ptree_luma,
                                      PICK_MODE_CONTEXT *ctx_none) {
  AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  if (ptree == NULL || xd->tree_type != SHARED_PART ||
      (bsize != BLOCK_32X32 && bsize != BLOCK_16X16) ||
      x->in_chroma_split_nonrd || x->force_zeromv_skip_for_sb_nonrd == 2 ||
      cm->features.coded_lossless || cm->features.all_lossless ||
      cm->features.has_lossless_segment) {
    return false;
  }
  const int bs_px = block_size_wide[bsize];
  if (mi_row * MI_SIZE + bs_px > cm->height ||
      mi_col * MI_SIZE + bs_px > cm->width) {
    return false;
  }
  const TileInfo *const tile_info = &tile_data->tile_info;
  const bool is_ge_360p = (int64_t)cm->width * cm->height >= 640 * 360;
  const BLOCK_SIZE subsize = get_partition_subsize(bsize, PARTITION_SPLIT);
  const bool subsize_ok =
      subsize != BLOCK_INVALID &&
      block_size_wide[subsize] >= cpi->oxcf.part_cfg.min_partition_size &&
      is_bsize_geq(subsize, cpi->sf.part_sf.default_min_partition_size) &&
      is_bsize_geq(subsize, cm->mi_params.mi_alloc_bsize);

  const bool is_merge =
      bsize == BLOCK_32X32 &&
      bs_px <= (int)cpi->oxcf.part_cfg.max_partition_size &&
      is_flat_4way_split(ptree) &&
      nbr_mv_merge_sse_ok(cpi, tile_info, x, mi_row, mi_col, bsize,
                          /*is_horz_sq=*/true, /*try_zero_mv=*/true,
                          /*whole_shift=*/5,
                          /*sub_shift=*/is_ge_360p ? 5 : 4);
  const bool is_split = !is_merge && partition == PARTITION_NONE && subsize_ok;
  if (!is_merge && !is_split) return false;

  const REGION_TYPE cur_region_type = pc_tree->region_type;
  const REGION_TYPE parent_reg =
      pc_tree->parent ? pc_tree->parent->region_type : INTRA_REGION;

  int none_part_cost = 0;
  if (is_merge && !is_part_allowed_and_cost(cm, x, parent_reg, mi_row, mi_col,
                                            bsize, &ctx_none->chroma_ref_info,
                                            PARTITION_NONE, &none_part_cost)) {
    return false;
  }

  REF_MV_BANK pre_mv_bank;
  const bool save_mv_bank = cm->seq_params.enable_refmvbank;
  if (save_mv_bank) pre_mv_bank = xd->ref_mv_bank;
  WARP_PARAM_BANK pre_warp_bank;
  const bool save_warp_bank =
      (cm->features.enabled_motion_modes & ~(1 << SIMPLE_TRANSLATION)) != 0;
  if (save_warp_bank) pre_warp_bank = xd->warp_param_bank;

  RD_STATS none_rdc, best_rdc;
  av2_invalid_rd_stats(&none_rdc);
  av2_invalid_rd_stats(&best_rdc);
  pick_sb_modes(cpi, td, tile_data, x, mi_row, mi_col, &none_rdc,
                cur_region_type, pc_tree->sb_root_partition_info, bsize,
                ctx_none, best_rdc, SB_SINGLE_PASS, NULL,
                /*skip_inter_modes_by_none_part=*/false);

  const bool none_valid =
      (none_rdc.rate < INT_MAX && none_rdc.dist < INT64_MAX);
  if (is_merge && !none_valid) {
    if (save_mv_bank) xd->ref_mv_bank = pre_mv_bank;
    if (save_warp_bank) xd->warp_param_bank = pre_warp_bank;
    set_split_mi_grid(cm, mi_row, mi_col, bsize);
    return false;
  }

  const int orig_rdmult = x->rdmult;
  setup_block_rdmult(cpi, x, mi_row, mi_col, bsize, NO_AQ, NULL);
  const int rdmult = x->rdmult;
  const int64_t qstep_px =
      av2_luma_qstep_px_nonrd(x->plane[AVM_PLANE_Y].dequant_QTX[1], xd->bd);

  bool try_4way = false;
  if (is_merge) {
    const int skip_shift = is_ge_360p ? 5 : 6;
    const uint64_t skip_cap =
        ((uint64_t)bs_px * bs_px * (uint64_t)(qstep_px * qstep_px)) >>
        skip_shift;
    const bool subpel_skip_ok = (none_rdc.sse != INT64_MAX) &&
                                ((uint64_t)(none_rdc.sse >> 4) <= skip_cap);
    try_4way = !ctx_none->skippable && !subpel_skip_ok && subsize_ok;
  } else if (none_valid) {
    const MB_MODE_INFO *const mbmi = xd->mi[0];
    const bool is_skip =
        mbmi->skip_txfm[PLANE_TYPE_Y] || ctx_none->skippable ||
        segfeature_active(&cm->seg, mbmi->segment_id, SEG_LVL_SKIP);
    const int64_t eq_bits = none_rdc.rdcost / AVMMAX(1, rdmult);
    int min_bits = (bsize == BLOCK_16X16) ? 160 : 200;
    if (is_ge_360p && qstep_px < 16) {
      min_bits += (int)(16 - qstep_px) * 35;
    }
    const int64_t whole_sse_bound =
        (none_rdc.sse == INT64_MAX) ? INT64_MAX : (none_rdc.sse >> 4);
    if (eq_bits >= min_bits &&
        inter_luma_motion_needs_split(
            cpi, x, mi_row, mi_col, bsize, whole_sse_bound, is_skip,
            (bsize == BLOCK_16X16) ? 24 : 32, /*qmin_ratio=*/2) &&
        is_part_allowed_and_cost(cm, x, parent_reg, mi_row, mi_col, bsize,
                                 &ctx_none->chroma_ref_info, PARTITION_NONE,
                                 &none_part_cost)) {
      try_4way = true;
    }
  }

  if (none_valid && cpi->sf.inter_sf.prune_ref_frames >= 3) {
    const int ref_type = av2_ref_frame_type(ctx_none->mic.ref_frame);
    av2_update_picked_ref_frames_mask(x, ref_type, bsize, cm->mib_size, mi_row,
                                      mi_col);
  }

  if (try_4way) {
    const int64_t none_rd = none_rdc.rdcost + RDCOST(rdmult, none_part_cost, 0);
    REF_MV_BANK none_mv_bank;
    if (save_mv_bank) none_mv_bank = xd->ref_mv_bank;
    WARP_PARAM_BANK none_warp_bank;
    if (save_warp_bank) none_warp_bank = xd->warp_param_bank;

    PICK_MODE_CONTEXT *ctx_4[4];
    if (eval_rd_4way(cpi, td, tile_data, tp, mi_row, mi_col, bsize, pc_tree,
                     ctx_none, parent_reg, rdmult, none_rd, save_mv_bank,
                     &pre_mv_bank, save_warp_bank, &pre_warp_bank, ctx_4)) {
      x->rdmult = orig_rdmult;
      set_split_mi_grid(cm, mi_row, mi_col, bsize);
      if (!is_merge) {
        assert(ptree->sub_tree[0] == NULL);
        build_one_split_tree(cm, xd->tree_type, mi_row, mi_col, bsize, ptree,
                             ptree_luma);
      }
      pc_tree->partitioning = PARTITION_HORZ;
      const int hbh = mi_size_high[bsize] / 2;
      const int hbw = mi_size_wide[bsize] / 2;
      for (int i = 0; i < 4; ++i) {
        int child_rate;
        encode_b(cpi, tile_data, td, tp, mi_row + (i >> 1) * hbh,
                 mi_col + (i & 1) * hbw, OUTPUT_ENABLED, subsize,
                 PARTITION_NONE, ctx_4[i], &child_rate);
      }
      return true;
    }
    if (save_mv_bank) xd->ref_mv_bank = none_mv_bank;
    if (save_warp_bank) xd->warp_param_bank = none_warp_bank;
  }

  x->rdmult = orig_rdmult;
  if (is_merge) {
    for (int i = 0; i < 4; ++i) {
      av2_free_ptree_recursive(ptree->sub_tree[i]);
      ptree->sub_tree[i] = NULL;
    }
    ptree->partition = PARTITION_NONE;
  }
  pc_tree->partitioning = PARTITION_NONE;
  int rate;
  encode_b(cpi, tile_data, td, tp, mi_row, mi_col, OUTPUT_ENABLED, bsize,
           PARTITION_NONE, ctx_none, &rate);
  return true;
}

// Picks modes for a PARTITION_NONE block in non-RD partitioning. Returns true
// when the block should be split for chroma detail (screen) or localized 16x16
// motion error (camera 32x32), restoring the reference MV bank on split and
// deferring winner TX / CCTX selection until PARTITION_NONE is kept.
static bool pick_none_block_nonrd_chroma(
    AV2_COMP *cpi, ThreadData *td, TileDataEnc *tile_data, MACROBLOCK *x,
    int mi_row, int mi_col, RD_STATS *this_rdc, REGION_TYPE region_type,
    int sb_root_partition_info, BLOCK_SIZE bsize, PICK_MODE_CONTEXT *ctx_none,
    RD_STATS best_rdc, const PARTITION_TREE *ptree) {
  AV2_COMMON *const cm = &cpi->common;
  MACROBLOCKD *const xd = &x->e_mbd;
  const bool may_motion_split =
      cpi->sf.rt_sf.motion_part_refine_nonrd && ptree != NULL &&
      !x->in_chroma_split_nonrd && xd->tree_type == SHARED_PART &&
      bsize == BLOCK_32X32 && (int64_t)cm->width * cm->height >= 640 * 360;
  const bool may_split =
      x->force_zeromv_skip_for_sb_nonrd != 2 &&
      (may_motion_split || may_split_on_chroma(cpi, xd, bsize, ptree));
  REF_MV_BANK saved_mv_bank;
  const bool save_mv_bank = may_split && cm->seq_params.enable_refmvbank;
  if (save_mv_bank) {
    saved_mv_bank = xd->ref_mv_bank;
  }

  x->best_pred_sse_y = 0;
  x->best_pred_sse_uv = -1;
  const bool defer_cctx = may_split && cm->seq_params.enable_cctx;
  x->defer_cctx_select_nonrd = defer_cctx;
  x->defer_winner_tx_nonrd = may_split && may_motion_split &&
                             cpi->sf.rt_sf.nonrd_winner_inter_tx_search;
  x->deferred_winner_tx_nonrd = false;
  x->deferred_winner_rdmult_nonrd = -1;

  pick_sb_modes(cpi, td, tile_data, x, mi_row, mi_col, this_rdc, region_type,
                sb_root_partition_info, bsize, ctx_none, best_rdc,
                SB_SINGLE_PASS, NULL,
                /*skip_inter_modes_by_none_part=*/false);
  x->defer_cctx_select_nonrd = false;
  x->defer_winner_tx_nonrd = false;

  if (!may_split) return false;

  // A lossless block uses 4x4 transforms at any size (and disables CCTX).
  const MB_MODE_INFO *const mbmi = xd->mi[0];
  const bool do_split =
      !xd->lossless[mbmi->segment_id] &&
      (may_motion_split
           ? inter_luma_motion_needs_split(
                 cpi, x, mi_row, mi_col, bsize, x->best_pred_sse_y,
                 x->txfm_search_info.skip_txfm, /*qmax_mult=*/32,
                 /*qmin_ratio=*/3)
           : (intra_chroma_detail_needs_split(cpi, x, mi_row, mi_col, bsize) ||
              inter_chroma_residual_needs_split(cpi, x, mi_row, mi_col,
                                                bsize)));
  if (!do_split) {
    if (!xd->lossless[mbmi->segment_id] &&
        x->deferred_winner_rdmult_nonrd >= 0) {
      const int orig_rdmult = x->rdmult;
      x->rdmult = x->deferred_winner_rdmult_nonrd;
      if (x->deferred_winner_tx_nonrd) {
        av2_select_tx_for_winner_inter_nonrd(cpi, x, bsize, NULL, ctx_none);
      }
      if (defer_cctx) {
        av2_select_cctx_for_winner_nonrd(cpi, x, bsize, ctx_none);
      }
      x->rdmult = orig_rdmult;
    }
    return false;
  }

  // Non-RD mode search only selects SIMPLE_TRANSLATION, so warp_param_bank is
  // never modified here.
  assert(!is_inter_block(mbmi, xd->tree_type) ||
         !is_warp_mode(mbmi->motion_mode));
  if (save_mv_bank) {
    xd->ref_mv_bank = saved_mv_bank;
  }
  x->force_zeromv_skip_for_sb_nonrd = 0;
  x->reuse_inter_pred_y = 0;
  return true;
}

/*!\brief Fast non-RD block partition encoding.
 *
 * \ingroup partition_search
 * Encodes a block using pre-calculated partition patterns (e.g. from
 * variance-based partitioning) without executing full Rate-Distortion (RD)
 * searches across all candidate partition types. Recursively traverses basic
 * partition types: PARTITION_NONE, PARTITION_HORZ, PARTITION_VERT, and
 * PARTITION_SPLIT.
 *
 * \param[in]    cpi         Top-level encoder structure
 * \param[in]    td          Pointer to thread data
 * \param[in]    tile_data   Pointer to tile-level encoder data structure
 * \param[in]    mib         Array of MB_MODE_INFO pointers starting from the
 * current block
 * \param[in]    tp          Pointer to the starting token
 * \param[in]    mi_row      Row coordinate of the block (in MI units)
 * \param[in]    mi_col      Column coordinate of the block (in MI units)
 * \param[in]    bsize       Current block size
 * \param[in]    ptree       Pointer to PARTITION_TREE node holding
 * pre-calculated partitions
 * \param[in]    pc_tree     Pointer to PC_TREE node holding picked partition
 * information
 * \param[in]    ptree_luma  Pointer to luma partition tree (used for chroma
 * partition estimation)
 */
void av2_nonrd_use_partition(AV2_COMP *cpi, ThreadData *td,
                             TileDataEnc *tile_data, MB_MODE_INFO **mib,
                             TokenExtra **tp, int mi_row, int mi_col,
                             BLOCK_SIZE bsize, PARTITION_TREE *ptree,
                             PC_TREE *pc_tree, PARTITION_TREE *ptree_luma) {
  AV2_COMMON *const cm = &cpi->common;
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  if (mi_row >= mi_params->mi_rows || mi_col >= mi_params->mi_cols) return;

  TileInfo *const tile_info = &tile_data->tile_info;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  const int ss_x = xd->plane[1].subsampling_x;
  const int ss_y = xd->plane[1].subsampling_y;
  assert(bsize < BLOCK_SIZES_ALL);
  const int hbh = mi_size_high[bsize] / 2;
  const int hbw = mi_size_wide[bsize] / 2;
  PARTITION_TYPE partition =
      get_preset_partition(cm, xd->tree_type, mi_row, mi_col, bsize, ptree);
  if (cpi->sf.rt_sf.motion_part_refine_nonrd &&
      (partition == PARTITION_HORZ || partition == PARTITION_VERT) &&
      try_skip_motion_merge_nonrd(cpi, tile_info, x, mi_row, mi_col, bsize,
                                  partition, ptree)) {
    partition = PARTITION_NONE;
  }
  const BLOCK_SIZE subsize = get_partition_subsize(bsize, partition);
  RD_STATS this_rdc, best_rdc;
  int rate;
  av2_invalid_rd_stats(&this_rdc);
  av2_invalid_rd_stats(&best_rdc);

  if (!frame_is_intra_only(cm))
    pc_tree->region_type = MIXED_INTER_INTRA_REGION;
  else
    pc_tree->region_type = INTRA_REGION;
  REGION_TYPE cur_region_type = pc_tree->region_type;
  PICK_MODE_CONTEXT *ctx_none = get_or_reset_nonrd_none_pmc(
      cm, td, xd, pc_tree, cur_region_type, mi_row, mi_col, bsize);

  pc_tree->partitioning = partition;

  if (bsize == BLOCK_16X16 && cpi->vaq_refresh) {
    av2_set_offsets(cpi, tile_info, x, mi_row, mi_col, bsize,
                    &pc_tree->chroma_ref_info);
    x->mb_energy = av2_log_block_var(cpi, x, bsize
#if CONFIG_MIXED_LOSSLESS_ENCODE
                                     ,
                                     mi_row, mi_col
#endif  // CONFIG_MIXED_LOSSLESS_ENCODE
    );
  }

  if (bsize == cm->sb_size) {
    if (pc_tree)
      pc_tree->is_cfl_allowed_for_this_chroma = CFL_DISALLOWED_FOR_CHROMA;

    xd->is_cfl_allowed_in_sdp =
        is_cfl_allowed_for_sdp(cm, xd, ptree_luma, PARTITION_NONE, bsize);
    ptree->is_cfl_allowed_for_this_chroma_partition = CFL_DISALLOWED_FOR_CHROMA;
  }

  if (partition == PARTITION_NONE) {
    xd->is_cfl_allowed_in_sdp =
        pc_tree->is_cfl_allowed_for_this_chroma |
        ptree->is_cfl_allowed_for_this_chroma_partition |
        is_cfl_allowed_for_sdp(cm, xd, ptree_luma, partition, bsize);

  } else {
    pc_tree->is_cfl_allowed_for_this_chroma =
        ((pc_tree->parent) ? pc_tree->parent->is_cfl_allowed_for_this_chroma
                           : 0) |
        is_cfl_allowed_for_sdp(cm, xd, ptree_luma, partition, bsize);
    ptree->is_cfl_allowed_for_this_chroma_partition = CFL_DISALLOWED_FOR_CHROMA;
  }

  if (cpi->sf.rt_sf.motion_part_refine_rd &&
      try_rd_motion_part_refine(cpi, td, tile_data, tp, mi_row, mi_col, bsize,
                                partition, ptree, pc_tree, ptree_luma,
                                ctx_none)) {
    return;
  }

  switch (partition) {
    case PARTITION_NONE:
      if (pick_none_block_nonrd_chroma(cpi, td, tile_data, x, mi_row, mi_col,
                                       &this_rdc, pc_tree->region_type,
                                       pc_tree->sb_root_partition_info, bsize,
                                       ctx_none, best_rdc, ptree)) {
        assert(ptree->sub_tree[0] == NULL);
        set_split_mi_grid(cm, mi_row, mi_col, bsize);
        build_one_split_tree(cm, xd->tree_type, mi_row, mi_col, bsize, ptree,
                             ptree_luma);
        assert(ptree->partition != PARTITION_NONE);
        const bool saved_chroma_split = x->in_chroma_split_nonrd;
        x->in_chroma_split_nonrd = true;
        av2_nonrd_use_partition(cpi, td, tile_data, mib, tp, mi_row, mi_col,
                                bsize, ptree, pc_tree, ptree_luma);
        x->in_chroma_split_nonrd = saved_chroma_split;
        break;
      }
      encode_b(cpi, tile_data, td, tp, mi_row, mi_col, OUTPUT_ENABLED, subsize,
               partition, ctx_none, &rate);
      // Record picked ref frame in the superblock mask to allow subsequent
      // sub-blocks to prune unselected reference frames in non-RD mode.
      if (cpi->sf.inter_sf.prune_ref_frames >= 3 &&
          !cpi->sf.rt_sf.use_nonrd_pickmode && xd->tree_type != CHROMA_PART) {
        const int ref_type = av2_ref_frame_type(ctx_none->mic.ref_frame);
        av2_update_picked_ref_frames_mask(x, ref_type, bsize, cm->mib_size,
                                          mi_row, mi_col);
      }
      break;
    case PARTITION_HORZ:
      if (!pc_tree->horizontal[cur_region_type][0]) {
        pc_tree->horizontal[cur_region_type][0] = av2_alloc_pc_tree_node(
            xd->tree_type, mi_row, mi_col, cm->sb_size, subsize, pc_tree,
            PARTITION_HORZ, 0, 0, ss_x, ss_y);
      }
      if (!pc_tree->horizontal[cur_region_type][1]) {
        pc_tree->horizontal[cur_region_type][1] = av2_alloc_pc_tree_node(
            xd->tree_type, mi_row + hbh, mi_col, cm->sb_size, subsize, pc_tree,
            PARTITION_HORZ, 1, 1, ss_x, ss_y);
      }

      av2_nonrd_use_partition(cpi, td, tile_data, mib, tp, mi_row, mi_col,
                              subsize, ptree ? ptree->sub_tree[0] : NULL,
                              pc_tree->horizontal[cur_region_type][0],
                              get_partition_subtree_const(ptree_luma, 0));
      if (bsize >= BLOCK_8X8 && mi_row + hbh < mi_params->mi_rows) {
        av2_nonrd_use_partition(
            cpi, td, tile_data, mib + hbh * mi_params->mi_stride, tp,
            mi_row + hbh, mi_col, subsize, ptree ? ptree->sub_tree[1] : NULL,
            pc_tree->horizontal[cur_region_type][1],
            get_partition_subtree_const(ptree_luma, 1));
      }
      break;
    case PARTITION_VERT:
      if (!pc_tree->vertical[cur_region_type][0]) {
        pc_tree->vertical[cur_region_type][0] = av2_alloc_pc_tree_node(
            xd->tree_type, mi_row, mi_col, cm->sb_size, subsize, pc_tree,
            PARTITION_VERT, 0, 0, ss_x, ss_y);
      }
      if (!pc_tree->vertical[cur_region_type][1]) {
        pc_tree->vertical[cur_region_type][1] = av2_alloc_pc_tree_node(
            xd->tree_type, mi_row, mi_col + hbw, cm->sb_size, subsize, pc_tree,
            PARTITION_VERT, 1, 1, ss_x, ss_y);
      }
      av2_nonrd_use_partition(cpi, td, tile_data, mib, tp, mi_row, mi_col,
                              subsize, ptree ? ptree->sub_tree[0] : NULL,
                              pc_tree->vertical[cur_region_type][0],
                              get_partition_subtree_const(ptree_luma, 0));
      if (bsize >= BLOCK_8X8 && mi_col + hbw < mi_params->mi_cols) {
        av2_nonrd_use_partition(cpi, td, tile_data, mib + hbw, tp, mi_row,
                                mi_col + hbw, subsize,
                                ptree ? ptree->sub_tree[1] : NULL,
                                pc_tree->vertical[cur_region_type][1],
                                get_partition_subtree_const(ptree_luma, 1));
      }
      break;
    case PARTITION_SPLIT:
      for (int i = 0; i < SUB_PARTITIONS_SPLIT; i++) {
        int x_idx = (i & 1) * hbw;
        int y_idx = (i >> 1) * hbh;
        int jj = i >> 1, ii = i & 0x01;
        if ((mi_row + y_idx >= mi_params->mi_rows) ||
            (mi_col + x_idx >= mi_params->mi_cols))
          continue;
        if (!pc_tree->split[cur_region_type][i]) {
          pc_tree->split[cur_region_type][i] = av2_alloc_pc_tree_node(
              xd->tree_type, mi_row + y_idx, mi_col + x_idx, cm->sb_size,
              subsize, pc_tree, PARTITION_SPLIT, i, i == 3, ss_x, ss_y);
        }
        av2_nonrd_use_partition(
            cpi, td, tile_data,
            mib + jj * hbh * mi_params->mi_stride + ii * hbw, tp,
            mi_row + y_idx, mi_col + x_idx, subsize,
            ptree ? ptree->sub_tree[i] : NULL,
            pc_tree->split[cur_region_type][i],
            get_partition_subtree_const(ptree_luma, i));
      }
      break;
    case PARTITION_HORZ_4A:
    case PARTITION_HORZ_4B:
    case PARTITION_VERT_4A:
    case PARTITION_VERT_4B:
    case PARTITION_HORZ_3:
    case PARTITION_VERT_3:
    default: assert(0); break;
  }
}

/*!\brief AV2 block partition search (partition estimation and partial search).
*
* \ingroup partition_search
* Encode the block by applying pre-calculated partition patterns that are
* represented by coding block sizes stored in the mbmi array. Minor partition
* adjustments are tested and applied if they lead to lower rd costs. The
* partition types are limited to a basic set: none, horz, vert, and split.
*
* \param[in]    cpi       Top-level encoder structure
* \param[in]    td        Pointer to thread data
* \param[in]    tile_data Pointer to struct holding adaptive
data/contexts/models for the tile during encoding
* \param[in]    mib       Array representing MB_MODE_INFO pointers for mi
blocks starting from the first pixel of the current
block
* \param[in]    tp        Pointer to the starting token
* \param[in]    mi_row    Row coordinate of the block in a step size of
MI_SIZE
* \param[in]    mi_col    Column coordinate of the block in a step size of
MI_SIZE
* \param[in]    bsize     Current block size
* \param[in]    rate      Pointer to the final rate for encoding the current
block
* \param[in]    dist      Pointer to the final distortion of the current block
* \param[in]    do_recon  Whether the reconstruction function needs to be run,
either for finalizing a superblock or providing
reference for future sub-partitions
* \param[in]    ptree     Pointer to the PARTITION_TREE node holding the
pre-calculated partition tree (if any) for the current block
* \param[in]    pc_tree   Pointer to the PC_TREE node holding the picked
partitions and mode info for the current block
* \param[in]    ptree_luma Pointer to the luma partition tree so that the
*                          encoder can estimate the partition type for chroma.
*
* Nothing is returned. The pc_tree struct is modified to store the
* picked partition and modes. The rate and dist are also updated with those
* corresponding to the best partition found.
*/
void av2_rd_use_partition(AV2_COMP *cpi, ThreadData *td, TileDataEnc *tile_data,
                          MB_MODE_INFO **mib, TokenExtra **tp, int mi_row,
                          int mi_col, BLOCK_SIZE bsize, int *rate,
                          int64_t *dist, int do_recon, PARTITION_TREE *ptree,
                          PC_TREE *pc_tree, PARTITION_TREE *ptree_luma) {
  AV2_COMMON *const cm = &cpi->common;
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  const int num_planes = av2_num_planes(cm);
  TileInfo *const tile_info = &tile_data->tile_info;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  const int ss_x = xd->plane[1].subsampling_x;
  const int ss_y = xd->plane[1].subsampling_y;
  assert(bsize < BLOCK_SIZES_ALL);
  const int bs = mi_size_wide[bsize];
  const int hbs = bs / 2;
  const int hbh = mi_size_high[bsize] / 2;
  const int hbw = mi_size_wide[bsize] / 2;
  const int plane_start = get_partition_plane_start(xd->tree_type);
  const int plane_end = get_partition_plane_end(xd->tree_type, num_planes);
  const PARTITION_TYPE partition =
      get_preset_partition(cm, xd->tree_type, mi_row, mi_col, bsize, ptree);
  const BLOCK_SIZE subsize = get_partition_subsize(bsize, partition);
  RD_SEARCH_MACROBLOCK_CONTEXT x_ctx;
  RD_STATS last_part_rdc, invalid_rdc;

  if (!frame_is_intra_only(cm))
    pc_tree->region_type = MIXED_INTER_INTRA_REGION;
  else
    pc_tree->region_type = INTRA_REGION;
  REGION_TYPE cur_region_type = pc_tree->region_type;
  if (is_inter_sdp_chroma(cm, cur_region_type, x->e_mbd.tree_type)) {
    if (pc_tree->none_chroma == NULL) {
      pc_tree->none_chroma =
          av2_alloc_pmc(cm, xd->tree_type, mi_row, mi_col, bsize, pc_tree,
                        PARTITION_NONE, 0, ss_x, ss_y, &td->shared_coeff_buf);
    }
  } else {
    if (pc_tree->none[cur_region_type] == NULL) {
      pc_tree->none[cur_region_type] =
          av2_alloc_pmc(cm, xd->tree_type, mi_row, mi_col, bsize, pc_tree,
                        PARTITION_NONE, 0, ss_x, ss_y, &td->shared_coeff_buf);
    }
  }

  PICK_MODE_CONTEXT *ctx_none =
      is_inter_sdp_chroma(cm, cur_region_type, x->e_mbd.tree_type)
          ? pc_tree->none_chroma
          : pc_tree->none[pc_tree->region_type];

  if (mi_row >= mi_params->mi_rows || mi_col >= mi_params->mi_cols) return;

  av2_invalid_rd_stats(&last_part_rdc);
  av2_invalid_rd_stats(&invalid_rdc);

  pc_tree->partitioning = partition;

  av2_save_context(x, &x_ctx, mi_row, mi_col, bsize, num_planes);

  if (bsize == BLOCK_16X16 && cpi->vaq_refresh) {
    av2_set_offsets(cpi, tile_info, x, mi_row, mi_col, bsize,
                    &pc_tree->chroma_ref_info);
    x->mb_energy = av2_log_block_var(cpi, x, bsize
#if CONFIG_MIXED_LOSSLESS_ENCODE
                                     ,
                                     mi_row, mi_col
#endif  // CONFIG_MIXED_LOSSLESS_ENCODE
    );
  }

  // Save rdmult before it might be changed, so it can be restored later.
  const int orig_rdmult = x->rdmult;
  setup_block_rdmult(cpi, x, mi_row, mi_col, bsize, NO_AQ, NULL);
  if (bsize == cm->sb_size) {
    if (pc_tree)
      pc_tree->is_cfl_allowed_for_this_chroma = CFL_DISALLOWED_FOR_CHROMA;

    xd->is_cfl_allowed_in_sdp =
        is_cfl_allowed_for_sdp(cm, xd, ptree_luma, PARTITION_NONE, bsize);
    ptree->is_cfl_allowed_for_this_chroma_partition = CFL_DISALLOWED_FOR_CHROMA;
  }

  if (partition == PARTITION_NONE) {
    xd->is_cfl_allowed_in_sdp =
        pc_tree->is_cfl_allowed_for_this_chroma |
        ptree->is_cfl_allowed_for_this_chroma_partition |
        is_cfl_allowed_for_sdp(cm, xd, ptree_luma, partition, bsize);

  } else {
    pc_tree->is_cfl_allowed_for_this_chroma =
        ((pc_tree->parent) ? pc_tree->parent->is_cfl_allowed_for_this_chroma
                           : 0) |
        is_cfl_allowed_for_sdp(cm, xd, ptree_luma, partition, bsize);
    ptree->is_cfl_allowed_for_this_chroma_partition = CFL_DISALLOWED_FOR_CHROMA;
  }

  if (!cm->seq_params.enable_cfl_intra && !cm->seq_params.enable_mhccp) {
    xd->is_cfl_allowed_in_sdp = CFL_DISALLOWED_FOR_CHROMA;
  }
  switch (partition) {
    case PARTITION_NONE:
      pick_sb_modes(cpi, td, tile_data, x, mi_row, mi_col, &last_part_rdc,
                    pc_tree->region_type, pc_tree->sb_root_partition_info,
                    bsize, ctx_none, invalid_rdc, SB_SINGLE_PASS, NULL,
                    /*skip_inter_modes_by_none_part=*/false);
      x->reuse_inter_pred_y = 0;
      break;
    case PARTITION_HORZ:
      pc_tree->horizontal[cur_region_type][0] = av2_alloc_pc_tree_node(
          xd->tree_type, mi_row, mi_col, cm->sb_size, subsize, pc_tree,
          PARTITION_HORZ, 0, 0, ss_x, ss_y);
      pc_tree->horizontal[cur_region_type][1] = av2_alloc_pc_tree_node(
          xd->tree_type, mi_row + hbh, mi_col, cm->sb_size, subsize, pc_tree,
          PARTITION_HORZ, 1, 1, ss_x, ss_y);

      av2_rd_use_partition(cpi, td, tile_data, mib, tp, mi_row, mi_col, subsize,
                           &last_part_rdc.rate, &last_part_rdc.dist, 1,
                           ptree ? ptree->sub_tree[0] : NULL,
                           pc_tree->horizontal[cur_region_type][0],
                           get_partition_subtree_const(ptree_luma, 0));
      if (last_part_rdc.rate != INT_MAX && bsize >= BLOCK_8X8 &&
          mi_row + hbs < mi_params->mi_rows) {
        RD_STATS tmp_rdc;
        av2_init_rd_stats(&tmp_rdc);
        av2_rd_use_partition(cpi, td, tile_data,
                             mib + hbh * mi_params->mi_stride, tp, mi_row + hbh,
                             mi_col, subsize, &tmp_rdc.rate, &tmp_rdc.dist, 0,
                             ptree ? ptree->sub_tree[1] : NULL,
                             pc_tree->horizontal[cur_region_type][1],
                             get_partition_subtree_const(ptree_luma, 1));
        if (tmp_rdc.rate == INT_MAX || tmp_rdc.dist == INT64_MAX) {
          av2_invalid_rd_stats(&last_part_rdc);
          break;
        }
        last_part_rdc.rate += tmp_rdc.rate;
        last_part_rdc.dist += tmp_rdc.dist;
        last_part_rdc.rdcost += tmp_rdc.rdcost;
      }
      break;
    case PARTITION_VERT:
      pc_tree->vertical[cur_region_type][0] = av2_alloc_pc_tree_node(
          xd->tree_type, mi_row, mi_col, cm->sb_size, subsize, pc_tree,
          PARTITION_VERT, 0, 0, ss_x, ss_y);
      pc_tree->vertical[cur_region_type][1] = av2_alloc_pc_tree_node(
          xd->tree_type, mi_row, mi_col + hbw, cm->sb_size, subsize, pc_tree,
          PARTITION_VERT, 1, 1, ss_x, ss_y);
      av2_rd_use_partition(cpi, td, tile_data, mib, tp, mi_row, mi_col, subsize,
                           &last_part_rdc.rate, &last_part_rdc.dist, 1,
                           ptree ? ptree->sub_tree[0] : NULL,
                           pc_tree->vertical[cur_region_type][0],
                           get_partition_subtree_const(ptree_luma, 0));
      if (last_part_rdc.rate != INT_MAX && bsize >= BLOCK_8X8 &&
          mi_col + hbs < mi_params->mi_cols) {
        RD_STATS tmp_rdc;
        av2_init_rd_stats(&tmp_rdc);
        av2_rd_use_partition(
            cpi, td, tile_data, mib + hbw, tp, mi_row, mi_col + hbw, subsize,
            &tmp_rdc.rate, &tmp_rdc.dist, 0, ptree ? ptree->sub_tree[1] : NULL,
            pc_tree->vertical[cur_region_type][1],
            get_partition_subtree_const(ptree_luma, 1));
        if (tmp_rdc.rate == INT_MAX || tmp_rdc.dist == INT64_MAX) {
          av2_invalid_rd_stats(&last_part_rdc);
          break;
        }
        last_part_rdc.rate += tmp_rdc.rate;
        last_part_rdc.dist += tmp_rdc.dist;
        last_part_rdc.rdcost += tmp_rdc.rdcost;
      }
      break;
    case PARTITION_SPLIT:
      last_part_rdc.rate = 0;
      last_part_rdc.dist = 0;
      last_part_rdc.rdcost = 0;
      for (int i = 0; i < SUB_PARTITIONS_SPLIT; i++) {
        int x_idx = (i & 1) * hbs;
        int y_idx = (i >> 1) * hbs;
        int jj = i >> 1, ii = i & 0x01;
        RD_STATS tmp_rdc;
        if ((mi_row + y_idx >= mi_params->mi_rows) ||
            (mi_col + x_idx >= mi_params->mi_cols))
          continue;
        pc_tree->split[cur_region_type][i] = av2_alloc_pc_tree_node(
            xd->tree_type, mi_row + y_idx, mi_col + x_idx, cm->sb_size, subsize,
            pc_tree, PARTITION_SPLIT, i, i == 3, ss_x, ss_y);

        av2_init_rd_stats(&tmp_rdc);
        av2_rd_use_partition(cpi, td, tile_data,
                             mib + jj * hbs * mi_params->mi_stride + ii * hbs,
                             tp, mi_row + y_idx, mi_col + x_idx, subsize,
                             &tmp_rdc.rate, &tmp_rdc.dist,
                             i != (SUB_PARTITIONS_SPLIT - 1),
                             ptree ? ptree->sub_tree[i] : NULL,
                             pc_tree->split[cur_region_type][i],
                             get_partition_subtree_const(ptree_luma, i));
        if (tmp_rdc.rate == INT_MAX || tmp_rdc.dist == INT64_MAX) {
          av2_invalid_rd_stats(&last_part_rdc);
          break;
        }
        last_part_rdc.rate += tmp_rdc.rate;
        last_part_rdc.dist += tmp_rdc.dist;
      }
      break;
    case PARTITION_HORZ_4A:
    case PARTITION_HORZ_4B:
    case PARTITION_VERT_4A:
    case PARTITION_VERT_4B:
    case PARTITION_HORZ_3:
    case PARTITION_VERT_3:
      assert(0 && "Cannot handle extended partition types");
    default: assert(0); break;
  }

  if (last_part_rdc.rate < INT_MAX) {
    int partition_cost[ALL_PARTITION_TYPES];
    init_partition_costs(
        cm, x, xd->tree_type,
        (pc_tree->parent ? pc_tree->parent->region_type : INTRA_REGION), mi_row,
        mi_col, ss_x, ss_y, bsize, NULL, &pc_tree->chroma_ref_info,
        partition_cost);
    last_part_rdc.rate += partition_cost[partition];
    last_part_rdc.rdcost =
        RDCOST(x->rdmult, last_part_rdc.rate, last_part_rdc.dist);
  }

  // If last_part is better set the partitioning to that.
  const int plane_type = (xd->tree_type == CHROMA_PART);
  mib[0]->sb_type[plane_type] = bsize;
  if (bsize >= BLOCK_8X8) {
    if (last_part_rdc.rate < INT_MAX && last_part_rdc.dist < INT64_MAX) {
      pc_tree->partitioning = partition;
    } else {
      pc_tree->partitioning = PARTITION_NONE;
    }
  }

  av2_restore_context(cm, x, &x_ctx, mi_row, mi_col, bsize, num_planes);

  // We must have chosen a partitioning and encoding or we'll fail later on.
  // No other opportunities for success.
  if (bsize == cm->sb_size)
    assert(last_part_rdc.rate < INT_MAX && last_part_rdc.dist < INT64_MAX);

  if (do_recon && last_part_rdc.rate < INT_MAX &&
      last_part_rdc.dist < INT64_MAX) {
    if (bsize == cm->sb_size) {
      for (int plane = plane_start; plane < plane_end; plane++) {
        x->cb_offset[plane] = 0;
      }
      av2_reset_ptree_in_sbi(xd->sbi, xd->tree_type);
      encode_sb(cpi, td, tile_data, tp, mi_row, mi_col, OUTPUT_ENABLED, bsize,
                pc_tree, xd->sbi->ptree_root[av2_get_sdp_idx(xd->tree_type)],
                xd->tree_type == CHROMA_PART ? xd->sbi->ptree_root[0] : NULL,
                NULL);
    } else {
      encode_sb(cpi, td, tile_data, tp, mi_row, mi_col, DRY_RUN_NORMAL, bsize,
                pc_tree, NULL,
                (xd->tree_type == CHROMA_PART) ? ptree_luma : NULL, NULL);
    }
  }

  *rate = last_part_rdc.rate;
  *dist = last_part_rdc.dist;
  x->rdmult = orig_rdmult;
}

/*! \brief Contains level banks used for rdopt.*/
typedef struct LevelBanksRDO {
  //! The current level bank, used to restore the level bank in MACROBLOCKD.
  REF_MV_BANK curr_level_bank;
  //! The best level bank from the rdopt process.
  REF_MV_BANK best_level_bank;
  //! The current warp, level bank, used to restore the warp level bank in
  //! MACROBLOCKD.
  WARP_PARAM_BANK curr_level_warp_bank;
  //! The best warp level bank from the rdopt process.
  WARP_PARAM_BANK best_level_warp_bank;
} LevelBanksRDO;

static AVM_INLINE void update_best_level_banks(LevelBanksRDO *level_banks,
                                               const MACROBLOCKD *xd) {
  level_banks->best_level_bank = xd->ref_mv_bank;
  level_banks->best_level_warp_bank = xd->warp_param_bank;
}

static AVM_INLINE void restore_level_banks(MACROBLOCKD *xd,
                                           const LevelBanksRDO *level_banks) {
  xd->ref_mv_bank = level_banks->curr_level_bank;
  xd->warp_param_bank = level_banks->curr_level_warp_bank;
}

static AVM_INLINE PARTITION_TYPE get_forced_partition_type(
    const AV2_COMMON *const cm, MACROBLOCK *x, int mi_row, int mi_col,
    BLOCK_SIZE bsize, const PARTITION_TREE *ptree_luma,
    const PARTITION_TREE *template_tree, REGION_TYPE cur_region_type,
    const bool *partition_allowed) {
  // Partition types forced by bitstream syntax.
  const MACROBLOCKD *xd = &x->e_mbd;
  const bool ss_x = cm->seq_params.subsampling_x;
  const bool ss_y = cm->seq_params.subsampling_y;
  const PARTITION_TYPE derived_partition =
      av2_get_normative_forced_partition_type(&cm->mi_params, xd->tree_type,
                                              ss_x, ss_y, mi_row, mi_col, bsize,
                                              ptree_luma);
  if (derived_partition != PARTITION_INVALID &&
      partition_allowed[derived_partition]) {
    return derived_partition;
  }

  // An intra superblock that found no valid partition is searched again
  // without the dry-pass template. An inter superblock keeps the template on
  // the retry and only resets the pruning (see BEGIN_PARTITION_SEARCH): a
  // free search of a whole superblock costs far more than the retry saves.
  if (x->must_find_valid_partition && frame_is_intra_only(cm)) {
    return PARTITION_INVALID;
  }

  // Partition types forced by speed_features.
  if (template_tree && template_tree->partition != PARTITION_INVALID &&
      partition_allowed[template_tree->partition]) {
    return template_tree->partition;
  }

  if (frame_is_intra_only(cm) && xd->tree_type == CHROMA_PART &&
      x->two_pass.may_consume_dry_pass_info &&
      partition_allowed[PARTITION_NONE]) {
    if (ptree_luma && ptree_luma->partition == PARTITION_NONE) {
      return PARTITION_NONE;
    }
    const int bw = mi_size_wide[bsize];
    const int bh = mi_size_high[bsize];
    const int r_end = AVMMIN(mi_row + bh, cm->mi_params.mi_rows) - 1;
    const int c_end = AVMMIN(mi_col + bw, cm->mi_params.mi_cols) - 1;
    if (r_end >= mi_row && c_end >= mi_col) {
      const MB_MODE_INFO *const mbmi_tl =
          cm->mi_params
              .mi_grid_base[get_mi_grid_idx(&cm->mi_params, mi_row, mi_col)];
      const MB_MODE_INFO *const mbmi_br =
          cm->mi_params
              .mi_grid_base[get_mi_grid_idx(&cm->mi_params, r_end, c_end)];
      if (mbmi_tl && mbmi_br) {
        const BLOCK_SIZE bsize_tl = mbmi_tl->sb_type[PLANE_TYPE_Y];
        const BLOCK_SIZE bsize_br = mbmi_br->sb_type[PLANE_TYPE_Y];
        if (is_bsize_geq(bsize_tl, bsize) && is_bsize_geq(bsize_br, bsize)) {
          return PARTITION_NONE;
        }
      }
    }
  }

  if (should_reuse_mode(x, REUSE_PARTITION_MODE_FLAG) &&
      !is_inter_sdp_chroma(cm, cur_region_type, xd->tree_type)) {
    return av2_get_prev_partition(x, mi_row, mi_col, bsize, cm->sb_size,
                                  (int8_t)cur_region_type);
  }
  return PARTITION_INVALID;
}

#if CONFIG_COLLECT_PARTITION_STATS
static void init_partition_block_timing_stats(
    PartitionTimingStats *part_timing_stats) {
  av2_zero(*part_timing_stats);
}

static INLINE void start_partition_block_timer(
    PartitionTimingStats *part_timing_stats, PARTITION_TYPE partition_type) {
  assert(!part_timing_stats->timer_is_on);
  part_timing_stats->partition_attempts[partition_type] += 1;
  avm_usec_timer_start(&part_timing_stats->timer);
  part_timing_stats->timer_is_on = 1;
}

static INLINE void end_partition_block_timer(
    PartitionTimingStats *part_timing_stats, PARTITION_TYPE partition_type,
    int64_t rdcost) {
  if (part_timing_stats->timer_is_on) {
    avm_usec_timer_mark(&part_timing_stats->timer);
    const int64_t time = avm_usec_timer_elapsed(&part_timing_stats->timer);
    part_timing_stats->partition_times[partition_type] += time;
    part_timing_stats->partition_rdcost[partition_type] = rdcost;
    part_timing_stats->timer_is_on = 0;
  }
}

static INLINE void print_partition_timing_stats_with_rdcost(
    const PartitionTimingStats *part_timing_stats, int bsize, int mi_row,
    int mi_col, const RD_STATS *best_rdc, const char *filename) {
  FILE *f = fopen(filename, "a");
  fprintf(f, "%d,%d,%d,%d,%" PRId64 ",%" PRId64 ",", bsize, mi_row, mi_col,
          best_rdc->rate, best_rdc->dist, best_rdc->rdcost);
  for (int idx = 0; idx < ALL_PARTITION_TYPES; idx++) {
    fprintf(f, "%d,", part_timing_stats->partition_decisions[idx]);
  }
  for (int idx = 0; idx < ALL_PARTITION_TYPES; idx++) {
    fprintf(f, "%d,", part_timing_stats->partition_attempts[idx]);
  }
  for (int idx = 0; idx < ALL_PARTITION_TYPES; idx++) {
    fprintf(f, "%" PRId64 ",", part_timing_stats->partition_times[idx]);
  }
  for (int idx = 0; idx < ALL_PARTITION_TYPES; idx++) {
    if (part_timing_stats->partition_rdcost[idx] == INT64_MAX) {
      fprintf(f, "%d,", -1);
    } else {
      fprintf(f, "%" PRId64 ",", part_timing_stats->partition_rdcost[idx]);
    }
  }
  fprintf(f, "\n");
  fclose(f);
}

static INLINE void print_partition_timing_stats(
    const PartitionTimingStats *part_timing_stats, int bsize, int mi_row,
    int mi_col, const char *filename) {
  FILE *f = fopen(filename, "a");
  fprintf(f, "%d,%d,%d,", bsize, mi_row, mi_col);
  for (int idx = 0; idx < ALL_PARTITION_TYPES; idx++) {
    fprintf(f, "%d,", part_timing_stats->partition_decisions[idx]);
  }
  for (int idx = 0; idx < ALL_PARTITION_TYPES; idx++) {
    fprintf(f, "%d,", part_timing_stats->partition_attempts[idx]);
  }
  for (int idx = 0; idx < ALL_PARTITION_TYPES; idx++) {
    fprintf(f, "%" PRId64 ",", part_timing_stats->partition_times[idx]);
  }
  fprintf(f, "\n");
  fclose(f);
}

#if CONFIG_COLLECT_PARTITION_STATS == 2
static INLINE void accumulate_partition_timing_stats(
    FramePartitionTimingStats *fr_part_timing_stats,
    const PartitionTimingStats *part_timing_stats, const BLOCK_SIZE bsize) {
  int *agg_attempts = fr_part_timing_stats->partition_attempts[bsize];
  int *agg_decisions = fr_part_timing_stats->partition_decisions[bsize];
  int64_t *agg_times = fr_part_timing_stats->partition_times[bsize];
  for (int idx = 0; idx < ALL_PARTITION_TYPES; idx++) {
    agg_attempts[idx] += part_timing_stats->partition_attempts[idx];
    agg_decisions[idx] += part_timing_stats->partition_decisions[idx];
    agg_times[idx] += part_timing_stats->partition_times[idx];
  }
}
#endif  // CONFIG_COLLECT_PARTITION_STATS == 2

#endif  // CONFIG_COLLECT_PARTITION_STATS

static AVM_INLINE void init_allowed_partitions(
    const AV2_COMP *cpi, PartitionSearchState *part_search_state,
    const int bru_skip, const bool *partition_allowed) {
  if (bru_skip) {
    part_search_state->is_block_splittable = false;
    part_search_state->do_rectangular_split = false;
    part_search_state->partition_allowed[PARTITION_NONE] = true;
    part_search_state->partition_allowed[PARTITION_HORZ] = false;
    part_search_state->partition_allowed[PARTITION_VERT] = false;
    part_search_state->found_best_partition = true;
    part_search_state->prune_partition[PARTITION_SPLIT] = false;
    return;
  }

  const AV2_COMMON *cm = &cpi->common;
  const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  const BLOCK_SIZE bsize = blk_params->bsize;
  const bool force_rect_split =
      !(blk_params->has_rows && blk_params->has_cols) ||
      !partition_allowed[PARTITION_NONE];
  const int min_partition_size =
      force_rect_split ? BLOCK_4X4 : blk_params->min_partition_size;
  // At 1080p from speed 2 on screen content, default_min_partition_size is
  // kept at BLOCK_4X4 so <= 8x8 blocks can split to 8x4/4x8/4x4 on sharp text
  // and synthetic edges. Keep BLOCK_8X8 as the floor for extended partitions
  // (HORZ_3..VERT_4B) and for rectangular splits on blocks larger than 8x8,
  // except allow 16x8 and 8x16 to split into leaf 16x4 and 4x16 blocks.
  // Below 2160p, speed 1 keeps the speed-0 BLOCK_4X4 floor on all content (see
  // av2_enc_partition_floor()), so it does not restrict screen content either.
  const bool scc_1080p_sub8x8 = cpi->speed >= 2 &&
                                AVMMIN(cm->width, cm->height) >= 1080 &&
                                av2_is_strong_scc(cpi);
  const int ext_min_partition_size =
      scc_1080p_sub8x8 ? AVMMAX(blk_params->min_partition_size, BLOCK_8X8)
                       : blk_params->min_partition_size;
  const int rect_min_partition_size =
      (scc_1080p_sub8x8 && !force_rect_split &&
       !is_bsize_geq(BLOCK_8X8, bsize) && bsize != BLOCK_16X8 &&
       bsize != BLOCK_8X16)
          ? ext_min_partition_size
          : min_partition_size;

  // Initialize allowed partition types for the partition block.
  part_search_state->is_block_splittable = is_partition_point(bsize);
  part_search_state->do_rectangular_split = true;
  part_search_state->partition_allowed[PARTITION_NONE] =
      partition_allowed[PARTITION_NONE];
  part_search_state->partition_allowed[PARTITION_HORZ] =
      partition_allowed[PARTITION_HORZ] &&
      is_bsize_geq(get_partition_subsize(bsize, PARTITION_HORZ),
                   rect_min_partition_size);
  part_search_state->partition_allowed[PARTITION_VERT] =
      partition_allowed[PARTITION_VERT] &&
      is_bsize_geq(get_partition_subsize(bsize, PARTITION_VERT),
                   rect_min_partition_size);
  const bool allow_ext_3way = !cpi->sf.part_sf.disable_ext_partitions &&
                              (cpi->speed <= 2 || bsize <= BLOCK_32X32);
  part_search_state->partition_allowed[PARTITION_HORZ_3] =
      partition_allowed[PARTITION_HORZ_3] && allow_ext_3way &&
      is_bsize_geq(get_partition_subsize(bsize, PARTITION_HORZ_3),
                   ext_min_partition_size) &&
      is_bsize_geq(get_h_partition_subsize(bsize, 1, PARTITION_HORZ_3),
                   ext_min_partition_size);
  part_search_state->partition_allowed[PARTITION_VERT_3] =
      partition_allowed[PARTITION_VERT_3] && allow_ext_3way &&
      is_bsize_geq(get_partition_subsize(bsize, PARTITION_VERT_3),
                   ext_min_partition_size) &&
      is_bsize_geq(get_h_partition_subsize(bsize, 1, PARTITION_VERT_3),
                   ext_min_partition_size);
  part_search_state->partition_allowed[PARTITION_HORZ_4A] =
      partition_allowed[PARTITION_HORZ_4A] &&
      is_bsize_geq(get_partition_subsize(bsize, PARTITION_HORZ_4A),
                   ext_min_partition_size);
  part_search_state->partition_allowed[PARTITION_HORZ_4B] =
      partition_allowed[PARTITION_HORZ_4B] &&
      is_bsize_geq(get_partition_subsize(bsize, PARTITION_HORZ_4B),
                   ext_min_partition_size);
  part_search_state->partition_allowed[PARTITION_VERT_4A] =
      partition_allowed[PARTITION_VERT_4A] &&
      is_bsize_geq(get_partition_subsize(bsize, PARTITION_VERT_4A),
                   ext_min_partition_size);
  part_search_state->partition_allowed[PARTITION_VERT_4B] =
      partition_allowed[PARTITION_VERT_4B] &&
      is_bsize_geq(get_partition_subsize(bsize, PARTITION_VERT_4B),
                   ext_min_partition_size);
  part_search_state->partition_allowed[PARTITION_SPLIT] =
      partition_allowed[PARTITION_SPLIT] &&
      is_bsize_geq(get_partition_subsize(bsize, PARTITION_SPLIT),
                   blk_params->min_partition_size);

  // Reset the flag indicating whether a partition leading to a rdcost lower
  // than the bound best_rdc has been found.
  part_search_state->found_best_partition = false;

  assert(part_search_state->partition_allowed[PARTITION_NONE] ||
         part_search_state->partition_allowed[PARTITION_VERT] ||
         part_search_state->partition_allowed[PARTITION_HORZ]);

#if CONFIG_COLLECT_PARTITION_STATS
  init_partition_block_timing_stats(&part_search_state->part_timing_stats);
#endif  // CONFIG_COLLECT_PARTITION_STATS
}

static AVM_INLINE bool is_same_block_for_tree(const MB_MODE_INFO *m1,
                                              const MB_MODE_INFO *m2,
                                              TREE_TYPE tree_type) {
  if (!m1 || !m2) return false;

  if (tree_type == CHROMA_PART) {
    int m1_r;
    int m1_c;
    av2_get_chroma_start_location(
        m1, m1->tree_type == SHARED_PART ? SHARED_PART : CHROMA_PART, &m1_r,
        &m1_c);
    int m2_r;
    int m2_c;
    av2_get_chroma_start_location(
        m2, m2->tree_type == SHARED_PART ? SHARED_PART : CHROMA_PART, &m2_r,
        &m2_c);
    return m1_r == m2_r && m1_c == m2_c;
  } else {
    return m1->mi_row_start == m2->mi_row_start &&
           m1->mi_col_start == m2->mi_col_start;
  }
}

// Prunes uneven 4-way partitions by checking partition boundary alignment with
// neighboring top/left blocks. Neighbor boundaries are detected by checking if
// neighboring top/left MI units share the same block ID.
static AVM_INLINE void prune_4way_partitions_with_neighbor_boundaries(
    PartitionSearchState *state, const AV2_COMMON *cm, const MACROBLOCKD *xd,
    int mi_row, int mi_col, BLOCK_SIZE bsize) {
  // Check left neighbor for horizontal boundaries using mi array
  const int mi_height = mi_size_high[bsize];
  const int available_mi_height =
      AVMMIN(mi_height, cm->mi_params.mi_rows - mi_row);
  if (xd->left_available && mi_height >= 8 &&
      available_mi_height == mi_height) {
    bool left_horz_boundaries[MAX_MIB_SIZE] = { false };
    for (int r = 1; r < available_mi_height; r++) {
      const MB_MODE_INFO *m1 = xd->mi[r * xd->mi_stride - 1];
      const MB_MODE_INFO *m2 = xd->mi[(r - 1) * xd->mi_stride - 1];
      if (!is_same_block_for_tree(m1, m2, xd->tree_type)) {
        left_horz_boundaries[r] = true;
      }
    }
    // Prune HORZ 4A/4B partitions.
    if (!left_horz_boundaries[mi_height / 8] &&
        !left_horz_boundaries[3 * mi_height / 8] &&
        !left_horz_boundaries[5 * mi_height / 8] &&
        !left_horz_boundaries[7 * mi_height / 8]) {
      state->prune_partition[PARTITION_HORZ_4A] = true;
      state->prune_partition[PARTITION_HORZ_4B] = true;
    }
  }

  // Check top neighbor for vertical boundaries using mi array
  const int mi_width = mi_size_wide[bsize];
  const int available_mi_width =
      AVMMIN(mi_width, cm->mi_params.mi_cols - mi_col);
  if (xd->up_available && mi_width >= 8 && available_mi_width == mi_width) {
    bool top_vert_boundaries[MAX_MIB_SIZE] = { false };
    for (int c = 1; c < available_mi_width; c++) {
      const MB_MODE_INFO *m1 = xd->mi[-xd->mi_stride + c];
      const MB_MODE_INFO *m2 = xd->mi[-xd->mi_stride + c - 1];
      if (!is_same_block_for_tree(m1, m2, xd->tree_type)) {
        top_vert_boundaries[c] = true;
      }
    }
    // Prune VERT 4A/4B partitions.
    if (!top_vert_boundaries[mi_width / 8] &&
        !top_vert_boundaries[3 * mi_width / 8] &&
        !top_vert_boundaries[5 * mi_width / 8] &&
        !top_vert_boundaries[7 * mi_width / 8]) {
      state->prune_partition[PARTITION_VERT_4A] = true;
      state->prune_partition[PARTITION_VERT_4B] = true;
    }
  }
}

// Initialize state variables of partition search used in
// av2_rd_pick_partition().
static void init_partition_search_state_params(
    MACROBLOCK *x, AV2_COMP *const cpi, PartitionSearchState *part_search_state,
    PC_TREE *pc_tree, const PARTITION_TREE *ptree_luma,
    const PARTITION_TREE *template_tree, int max_recursion_depth, int mi_row,
    int mi_col, BLOCK_SIZE bsize) {
  MACROBLOCKD *const xd = &x->e_mbd;
  const AV2_COMMON *const cm = &cpi->common;
  PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  const CommonModeInfoParams *const mi_params = &cpi->common.mi_params;
  TREE_TYPE tree_type = xd->tree_type;
  assert(pc_tree != NULL);
  assert(bsize < BLOCK_SIZES_ALL);

  // Special case: for INTRA region in inter frame, luma partition tree type
  // needs to be changed to SHARED_PART to match the signaling logic.
  if (!frame_is_intra_only(cm) && xd->tree_type == LUMA_PART &&
      pc_tree->region_type == INTRA_REGION) {
    tree_type = SHARED_PART;
  }

  // The source structure profiles are measured lazily, per block.
  part_search_state->src_var_valid = false;
  part_search_state->src_var_rows = 0;
  part_search_state->src_var_cols = 0;

  // Initialization of block size related parameters.
  blk_params->mi_step = mi_size_wide[bsize] / 2;
  blk_params->mi_step_h = mi_size_high[bsize] / 2;
  blk_params->mi_step_w = mi_size_wide[bsize] / 2;
  blk_params->mi_row = mi_row;
  blk_params->mi_col = mi_col;
  blk_params->mi_row_edge = mi_row + blk_params->mi_step_h;
  blk_params->mi_col_edge = mi_col + blk_params->mi_step_w;
  blk_params->min_partition_size = x->sb_enc.min_partition_size;
  // Check if the partition corresponds to edge block.
  blk_params->has_rows = (blk_params->mi_row_edge < mi_params->mi_rows);
  blk_params->has_cols = (blk_params->mi_col_edge < mi_params->mi_cols);
  blk_params->bsize = bsize;
  blk_params->subsize = get_partition_subsize(bsize, PARTITION_SPLIT);

  // Chroma subsampling.
  part_search_state->ss_x = xd->plane[AVM_PLANE_U].subsampling_x;
  part_search_state->ss_y = xd->plane[AVM_PLANE_U].subsampling_y;

  // Partition cost buffer update
  init_partition_costs(
      cm, x, tree_type,
      (pc_tree->parent ? pc_tree->parent->region_type : INTRA_REGION), mi_row,
      mi_col, part_search_state->ss_x, part_search_state->ss_y, bsize,
      ptree_luma, &pc_tree->chroma_ref_info, part_search_state->partition_cost);

  if (tree_type != CHROMA_PART) {
    const int ctx = get_intra_region_context(bsize);
    part_search_state->region_type_cost = x->mode_costs.region_type_cost[ctx];
  }

  // Initialize the rd cost.
  av2_init_rd_stats(&part_search_state->this_rdc);

  // Initialize RD costs for partition types to 0.
  part_search_state->none_rd = 0;
  av2_zero(part_search_state->split_rd);

  // Initialize partition search flags to defaults.
  part_search_state->terminate_partition_search = false;
  part_search_state->prune_partition[PARTITION_NONE] = false;
  const bool prune_partition = max_recursion_depth == 0;
  for (PARTITION_TYPE partition_type = PARTITION_HORZ;
       partition_type < ALL_PARTITION_TYPES; ++partition_type) {
    part_search_state->prune_partition[partition_type] = prune_partition;
  }

  const bool ss_x = cm->seq_params.subsampling_x;
  const bool ss_y = cm->seq_params.subsampling_y;
  bool partition_allowed[ALL_PARTITION_TYPES];
  init_allowed_partitions_for_signaling(
      partition_allowed, cm, tree_type,
      (pc_tree->parent ? pc_tree->parent->region_type : INTRA_REGION), mi_row,
      mi_col, ss_x, ss_y, bsize, &pc_tree->chroma_ref_info);
  part_search_state->forced_partition = get_forced_partition_type(
      cm, x, mi_row, mi_col, bsize, ptree_luma, template_tree,
      pc_tree->region_type, partition_allowed);
  part_search_state->try_none_with_forced_split = false;
  init_allowed_partitions(
      cpi, part_search_state,
      is_bru_not_active_and_not_on_partial_border(cm, mi_col, mi_row, bsize),
      partition_allowed);
}

#if CONFIG_ML_PART_SPLIT
enum { PRUNE_OTHER = 0, PRUNE_VERT = 1, PRUNE_HORZ = 2, MAX_PRUNE_TYPES = 3 };
#endif

/*!\brief Stores sub-block specific arguments that are passed to
 * av2_rd_pick_partition() in the search for partition.
 */
typedef struct RDO_PICK_SB_ARGS {
  /*!\brief The encoder side partition tree. */
  PC_TREE *pc_tree;

  /*!\brief The luma partition tree. Used by SDP on chroma planes. */
  const PARTITION_TREE *ptree_luma;

  /*!\brief A "template" that the function will follow to skip the partition
   * selection process. */
  const PARTITION_TREE *template_tree;

  /*!\brief The row coordinate of current block in units of mi. */
  int mi_row;

  /*!\brief The col coordinate of current block in units of mi. */
  int mi_col;

  /*!\brief The block_size of the current block. */
  BLOCK_SIZE bsize;

  /*!\brief The partition type used to get the current block. */
  PARTITION_TYPE parent_partition;
} RDO_PICK_SB_ARGS;

/*!\brief Try searching for an encoding for the given subblock.
 *
 * Returns zero if the rdcost is already too high (to tell the caller not to
 * bother searching for encodings of further subblocks).
 */
static AVM_INLINE int rd_try_subblock_partition(
    AV2_COMP *const cpi, ThreadData *td, TileDataEnc *tile_data,
    TokenExtra **tp, RDO_PICK_SB_ARGS *rdo_args, RD_STATS *this_rdc,
    RD_STATS *sum_rdc, RD_STATS best_rdcost, int64_t *none_rd,
    int max_recursion_depth, SB_MULTI_PASS_MODE multi_pass_mode, bool *skippable
#if CONFIG_ML_PART_SPLIT
    ,
    int force_prune_flags[MAX_PRUNE_TYPES]
#endif  // CONFIG_ML_PART_SPLIT
) {
  MACROBLOCK *const x = &td->mb;
  const int mi_row = rdo_args->mi_row;
  const int mi_col = rdo_args->mi_col;
  const BLOCK_SIZE bsize = rdo_args->bsize;

  const int orig_mult = x->rdmult;
  setup_block_rdmult(cpi, x, mi_row, mi_col, bsize, NO_AQ, NULL);
  av2_rd_cost_update(x->rdmult, &best_rdcost);

  RD_STATS rdcost_remaining;
  av2_rd_stats_subtraction(x->rdmult, &best_rdcost, sum_rdc, &rdcost_remaining);

  av2_init_rd_stats(this_rdc);
  // The sub-block's own choice must not reach the rest of this block.
  const bool lite_parent_intra = x->two_pass.dry_pass_lite_parent_intra;
  const bool found = av2_rd_pick_partition(
      cpi, td, tile_data, tp, mi_row, mi_col, bsize, rdo_args->parent_partition,
      this_rdc, rdcost_remaining, rdo_args->pc_tree, rdo_args->ptree_luma,
      rdo_args->template_tree, max_recursion_depth, NULL, none_rd,
      multi_pass_mode
#if CONFIG_ML_PART_SPLIT
      ,
      force_prune_flags
#endif  // CONFIG_ML_PART_SPLIT
  );
  x->two_pass.dry_pass_lite_parent_intra = lite_parent_intra;
  if (!found) {
    av2_invalid_rd_stats(this_rdc);
    av2_invalid_rd_stats(sum_rdc);
    x->rdmult = orig_mult;
    return 0;
  }
  if (this_rdc->rate == INT_MAX) {
    *skippable = false;
    sum_rdc->rdcost = INT64_MAX;
  } else {
    *skippable &= rdo_args->pc_tree->skippable;
    sum_rdc->rate += this_rdc->rate;
    sum_rdc->dist += this_rdc->dist;
    av2_rd_cost_update(x->rdmult, sum_rdc);
  }
  x->rdmult = orig_mult;
  return sum_rdc->rdcost < best_rdcost.rdcost;
}

static const int rect_partition_type[NUM_RECT_PARTS] = { PARTITION_HORZ,
                                                         PARTITION_VERT };

static AVM_INLINE void prune_rect_with_none_rd(
    PartitionSearchState *part_search_state, BLOCK_SIZE bsize, int q_index,
    int bit_depth, int rdmult, int64_t part_none_rd,
    const int *is_not_edge_block) {
  for (RECT_PART_TYPE rect = 0; rect < NUM_RECT_PARTS; ++rect) {
    // Disable pruning on the boundary
    if (!is_not_edge_block[rect]) continue;

    const PARTITION_TYPE partition_type = rect_partition_type[rect];
    if (part_search_state->prune_partition[partition_type]) continue;

    float discount_factor = 1.1f;
    const int q_thresh = 180 + MAXQ_OFFSET * (bit_depth - AVM_BITS_8);
    if (q_index < q_thresh) {
      discount_factor -= 0.025f;
    }
    if (AVMMAX(block_size_wide[bsize], block_size_high[bsize]) < 16) {
      discount_factor -= 0.02f;
    }
    const int part_rate = part_search_state->partition_cost[partition_type];
    const int64_t est_rd = (int64_t)(part_none_rd / discount_factor) +
                           RDCOST(rdmult, part_rate, 0);
    if (est_rd > part_none_rd) {
      part_search_state->prune_partition[partition_type] = true;
    }
  }
}

// Runs the partition MLP on eligible blocks (both dims >= 32px) and prunes the
// less-likely rectangular direction when it confidently predicts NONE. Skipped
// during the retry pass to avoid an infinite loop if pruning is enabled.
static void prune_rect_with_mlp(const AV2_COMP *cpi, MACROBLOCK *x,
                                const BLOCK_SIZE bsize, const int mi_row,
                                const int mi_col, const int num_planes,
                                unsigned int *pb_source_variance,
                                PartitionSearchState *part_search_state) {
  const AV2_COMMON *const cm = &cpi->common;
  const MACROBLOCKD *const xd = &x->e_mbd;

  if (!is_rect_part_allowed(cpi, part_search_state, PARTITION_HORZ) &&
      !is_rect_part_allowed(cpi, part_search_state, PARTITION_VERT))
    return;

  if (*pb_source_variance == UINT_MAX) {
    av2_setup_src_planes(x, cpi->source, mi_row, mi_col, num_planes, NULL);
    *pb_source_variance = av2_high_get_sby_perpixel_variance(
        cpi, &x->plane[AVM_PLANE_Y].src, bsize, xd->bd);
  }
  const int above_part = xd->above_mbmi ? (int)xd->above_mbmi->partition : -1;
  const int left_part = xd->left_mbmi ? (int)xd->left_mbmi->partition : -1;
  const int is_intra = frame_is_intra_only(cm) ? 1 : 0;
  const int bw = (xd->mb_to_right_edge >= 0)
                     ? block_size_wide[bsize]
                     : block_size_wide[bsize] + (xd->mb_to_right_edge - 7) / 8;
  const int bh = (xd->mb_to_bottom_edge >= 0)
                     ? block_size_high[bsize]
                     : block_size_high[bsize] + (xd->mb_to_bottom_edge - 7) / 8;
  // logits[i] is the raw (pre-softmax) score for partition class i:
  // 0=NONE, 1=HORZ, 2=VERT, 3=SPLIT (matching PART_MLP_* constants).
  float logits[4];
  const int pred = av2_partition_mlp_predict(
      x->plane[AVM_PLANE_Y].src.buf, x->plane[AVM_PLANE_Y].src.stride, bw, bh,
      (int)bsize, cm->quant_params.base_qindex - MAXQ_OFFSET * (xd->bd - 8),
      *pb_source_variance, part_search_state->none_rd, above_part, left_part,
      is_intra, logits);

  if (pred == PART_MLP_NONE) {
    const float none_thresh =
        cpi->sf.part_sf.partition_pruning_with_mlp_none_thresh;
    // Prune if the NONE logit exceeds the best non-NONE logit by more than
    // none_thresh. This margin measures how decisively the model prefers NONE
    // over any other partition type.
    float best_non_none_logit = -1e9f;
    for (int ci = 0; ci < 4; ++ci)
      if (ci != PART_MLP_NONE && logits[ci] > best_non_none_logit)
        best_non_none_logit = logits[ci];
    if (logits[PART_MLP_NONE] - best_non_none_logit > none_thresh) {
      if (logits[PART_MLP_HORZ] < logits[PART_MLP_VERT])
        part_search_state->prune_partition[PARTITION_HORZ] = true;
      else
        part_search_state->prune_partition[PARTITION_VERT] = true;
    }
  }
}

// How much stronger the structure along one axis must be than along the other
// before partitions cutting across it are pruned. The plain rectangular
// partitions carry far more of the coding gain than the extended ones, so they
// demand markedly stronger evidence before being dropped.
#define EXT_PART_ANISOTROPY 4
#define RECT_PART_ANISOTROPY 8
// Largest number of samples taken along each axis when profiling a block.
#define PART_PROFILE_SAMPLES 32
static AVM_INLINE uint64_t orientation_anisotropy_for_bsize(BLOCK_SIZE bsize,
                                                            uint64_t base) {
  const int dim = AVMMAX(block_size_wide[bsize], block_size_high[bsize]);
  if (dim >= 64) return base * 4;
  if (dim >= 32) return base * 2;
  return base;
}
static AVM_INLINE uint64_t
orientation_anisotropy_for_frame(const AV2_COMP *const cpi, uint64_t base) {
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int layer_depth = gf_group->layer_depth[gf_group->index];
  if (layer_depth <= 0) return 0;
  if (layer_depth == 1) return base * 4;
  if (layer_depth == 2) return base * 2;
  return base;
}

// Measures how much the source block varies along each axis at partition scale.
//
// Per pixel gradients are a poor guide here: fine texture excites the
// horizontal and the vertical gradient about equally, so on ordinary detailed
// content their ratio stays near one no matter how the block is actually
// structured. What a partition can exploit is variation at the scale of its own
// sub-blocks, and that is exactly what the mean profiles capture. Averaging
// each row collapses the horizontal detail and leaves the top-to-bottom
// structure a horizontal cut could separate; averaging each column leaves the
// left-to-right structure a vertical cut could separate. The variance of the
// two profiles, both normalised to per pixel means so they are directly
// comparable, is the measurement stored here.
//
// The block is sampled on a lattice of at most 32x32 points, so the cost is
// negligible next to a single partition RD trial.
static AVM_INLINE void compute_source_profile_variance(
    const AV2_COMP *const cpi, MACROBLOCK *x, BLOCK_SIZE bsize,
    PartitionSearchState *part_search_state) {
  const AV2_COMMON *const cm = &cpi->common;
  const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  const bool is_inside_frame =
      (blk_params->mi_row + mi_size_high[bsize] <= cm->mi_params.mi_rows) &&
      (blk_params->mi_col + mi_size_wide[bsize] <= cm->mi_params.mi_cols);
  if (!is_inside_frame || !cpi->source) {
    part_search_state->src_var_rows = 0;
    part_search_state->src_var_cols = 0;
    part_search_state->src_var_valid = true;
    return;
  }
  av2_setup_src_planes(x, cpi->source, blk_params->mi_row, blk_params->mi_col,
                       1, NULL);
  const struct buf_2d *const src = &x->plane[AVM_PLANE_Y].src;
  if (!src->buf) {
    part_search_state->src_var_rows = 0;
    part_search_state->src_var_cols = 0;
    part_search_state->src_var_valid = true;
    return;
  }
  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  const int step_x = AVMMAX(1, bw / PART_PROFILE_SAMPLES);
  const int step_y = AVMMAX(1, bh / PART_PROFILE_SAMPLES);
  const int num_x = AVMMIN(PART_PROFILE_SAMPLES, bw / step_x);
  const int num_y = AVMMIN(PART_PROFILE_SAMPLES, bh / step_y);
  if (num_x <= 0 || num_y <= 0) {
    part_search_state->src_var_rows = 0;
    part_search_state->src_var_cols = 0;
    part_search_state->src_var_valid = true;
    return;
  }
  const int stride = src->stride;

  int64_t row_sum[PART_PROFILE_SAMPLES] = { 0 };
  int64_t col_sum[PART_PROFILE_SAMPLES] = { 0 };
  int64_t total = 0;

  for (int si = 0; si < num_y; ++si) {
    const uint16_t *const row = src->buf + (ptrdiff_t)si * step_y * stride;
    for (int sj = 0; sj < num_x; ++sj) {
      const int64_t value = row[sj * step_x];
      row_sum[si] += value;
      col_sum[sj] += value;
    }
    total += row_sum[si];
  }

  const int64_t mean = total / ((int64_t)num_x * num_y);
  int64_t var_rows = 0;
  for (int si = 0; si < num_y; ++si) {
    const int64_t diff = row_sum[si] / num_x - mean;
    var_rows += diff * diff;
  }
  int64_t var_cols = 0;
  for (int sj = 0; sj < num_x; ++sj) {
    const int64_t diff = col_sum[sj] / num_y - mean;
    var_cols += diff * diff;
  }

  // Variation a horizontal cut can separate, and the vertical cut counterpart.
  part_search_state->src_var_rows = (uint64_t)(var_rows / num_y);
  part_search_state->src_var_cols = (uint64_t)(var_cols / num_x);
  part_search_state->src_var_valid = true;
}

// Prunes the partitions whose cuts run across the dominant orientation of the
// source structure.
//
// A vertical cut can only pay off when the block content actually changes from
// left to right, and a horizontal cut only when it changes from top to bottom.
// The two profile variances give a cheap, prediction independent test for
// exactly that. When one direction carries nearly all of the block scale
// variation, the partitions splitting along the other one are spending full RD
// trials on cuts that have nothing to separate, so they are dropped.
//
// `anisotropy` is how many times larger one variance must be than the other
// before the pruning applies; callers pass a higher value for the plain
// rectangular partitions, which are more valuable and therefore need stronger
// evidence than the extended ones. The test is deliberately one sided: when the
// two variances are comparable (including the degenerate all-zero case of a
// flat block) nothing is pruned, so only clearly directional content is
// affected.
static AVM_INLINE void prune_partitions_by_structure_orientation(
    const MACROBLOCK *x, PartitionSearchState *part_search_state,
    const PARTITION_TYPE *horz_parts, const PARTITION_TYPE *vert_parts,
    int num_parts, uint64_t base_anisotropy, const AV2_COMP *const cpi) {
  if (!cpi->sf.part_sf.prune_by_struct_orient) return;
  if (part_search_state->forced_partition != PARTITION_INVALID) return;
  if (x->must_find_valid_partition) return;

  const BLOCK_SIZE bsize = part_search_state->part_blk_params.bsize;
  // Below 16x16 the sampled profiles are too short for the ratio to be
  // meaningful, and the partitions are cheap to evaluate anyway.
  if (block_size_wide[bsize] < 16 || block_size_high[bsize] < 16) return;

  uint64_t anisotropy;
  if (cpi->sf.part_sf.prune_by_struct_orient >= 2) {
    anisotropy = base_anisotropy;
  } else {
    const uint64_t frame_scaled = orientation_anisotropy_for_frame(cpi, 1);
    if (frame_scaled == 0) return;
    anisotropy =
        orientation_anisotropy_for_bsize(bsize, base_anisotropy) * frame_scaled;
  }

  if (!part_search_state->src_var_valid)
    compute_source_profile_variance(cpi, (MACROBLOCK *)x, bsize,
                                    part_search_state);

  const uint64_t var_rows = part_search_state->src_var_rows;
  const uint64_t var_cols = part_search_state->src_var_cols;

  if (var_cols * anisotropy < var_rows) {
    // Structure is essentially top-to-bottom only: nothing for a vertical cut
    // to separate.
    for (int i = 0; i < num_parts; ++i)
      part_search_state->prune_partition[vert_parts[i]] = true;
  } else if (var_rows * anisotropy < var_cols) {
    for (int i = 0; i < num_parts; ++i)
      part_search_state->prune_partition[horz_parts[i]] = true;
  }
}

// Prune rectangular partition types based on mlp. One of the features of mlp is
// partition none rdcost. It is possible that none rd might not be evaluated by
// now if adaptive_partition_search_order is enabled. In this case default none
// rdc which is INT64_MAX is passed to the model where it is mapped to zero.
static void prune_rect_partitions(AV2_COMP *const cpi, ThreadData *td,
                                  PartitionSearchState *part_search_state,
                                  unsigned int *pb_source_variance,
                                  int64_t part_none_rd) {
  // If previous pruning determines terminating partition search,
  // no need to run the pruning logic here.
  if (part_search_state->terminate_partition_search) return;

  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  const int mi_row = blk_params->mi_row, mi_col = blk_params->mi_col;
  const BLOCK_SIZE bsize = blk_params->bsize;

  // Blocks larger than max_partition_size must split down to
  // max_partition_size; av2_prune_partitions_by_max_min_bsize() already chose
  // the required split direction.
  if (!is_bsize_geq(x->sb_enc.max_partition_size, bsize)) return;

  if (cpi->sf.part_sf.partition_pruning_with_mlp &&
      av2_partition_ml_pruning_active(x, part_search_state->forced_partition) &&
      part_search_state->partition_allowed[PARTITION_NONE] &&
      part_search_state->forced_partition == PARTITION_INVALID &&
      block_size_wide[bsize] >= 32 && block_size_high[bsize] >= 32 &&
      bsize <= BLOCK_256X256 && !x->must_find_valid_partition) {
    prune_rect_with_mlp(cpi, x, bsize, mi_row, mi_col, av2_num_planes(cm),
                        pb_source_variance, part_search_state);
  }

  {
    static const PARTITION_TYPE horz[] = { PARTITION_HORZ };
    static const PARTITION_TYPE vert[] = { PARTITION_VERT };
    prune_partitions_by_structure_orientation(x, part_search_state, horz, vert,
                                              1, RECT_PART_ANISOTROPY, cpi);
  }

  if (cpi->sf.part_sf.prune_rect_with_none_rd &&
      part_search_state->forced_partition == PARTITION_INVALID &&
      !frame_is_intra_only(cm) && part_none_rd < INT64_MAX) {
    const int is_not_edge_block[NUM_RECT_PARTS] = { blk_params->has_rows,
                                                    blk_params->has_cols };

    prune_rect_with_none_rd(part_search_state, bsize, x->qindex,
                            cm->seq_params.bit_depth, x->rdmult, part_none_rd,
                            is_not_edge_block);
  }
}

// Quadrant-pair RD estimate ------------------------------------------------
//
// A rectangular half of a square block (H0 / H1 of PARTITION_HORZ, V0 / V1 of
// PARTITION_VERT) can split perpendicularly into two square quadrants:
// (Q00, Q01) / (Q10, Q11) for H0 / H1 -> VERT, (Q00, Q10) / (Q01, Q11) for
// V0 / V1 -> HORZ. The same quadrants were usually evaluated by an earlier
// trial of the square block: PARTITION_SPLIT at 128x128 / 256x256, and the
// HORZ -> (VERT, VERT) path below, where PARTITION_SPLIT does not exist. We
// estimate the RD cost of the perpendicular split from those results and skip
// the split when the estimate cannot beat the best RD cost of the half.
//
// The quadrant nodes of the HORZ -> (VERT, VERT) path are freed when the
// search of the half ends (av2_rd_pick_partition() keeps only the children of
// the best partition), and the pairing differs between the two paths (H0 pairs
// Q00 with Q01, V0 pairs Q00 with Q10), so each half records the RD results of
// its individual quadrants (PC_TREE.perp_split_rd) and the look-ahead reads
// them through the square block.

// The quadrant-pair RD estimation is off for a case when the margin shift
// is this value.
#define QUAD_PAIR_OFF 99

// RD result of quadrant `i` (0: Q00, 1: Q01, 2: Q10, 3: Q11) of the square
// block `sq` from an earlier trial of `sq`, or NULL: the PARTITION_SPLIT child
// at 128x128 / 256x256 (still allocated during the search of `sq`), otherwise
// the record of the PARTITION_HORZ half for its PARTITION_VERT quadrant. See
// PC_TREE.perp_split_rd for the record semantics.
static const RD_STATS *get_quadrant_rd(const AV2_COMMON *cm, const PC_TREE *sq,
                                       int i) {
  const REGION_TYPE r = sq->region_type;
  if (is_square_split_eligible(sq->block_size, cm->sb_size) &&
      av2_is_pc_tree_evaluated(sq->split[r][i])) {
    return &sq->split[r][i]->rd_cost;
  }
  const PC_TREE *h = sq->horizontal[r][i >> 1];
  return h ? &h->perp_split_rd[i & 1] : NULL;
}

// Adds the RD record `rd` of a quadrant (see PC_TREE.perp_split_rd) to the
// estimate of the perpendicular split: an exact result adds its rate and
// distortion, a lower bound adds its rdcost.
static AVM_INLINE void add_quadrant_rd(const RD_STATS *rd, int64_t *rate,
                                       int64_t *dist, int64_t *lb_rdcost) {
  if (rd == NULL) return;
  if (rd->rate == INT_MAX) {
    *lb_rdcost += rd->rdcost;
  } else {
    *rate += rd->rate;
    *dist += rd->dist;
  }
}

// Returns true if `pc_tree` is the first or second half (index 0 / 1) of a
// square block split by `parent_partition` (PARTITION_HORZ / PARTITION_VERT)
// in the same region and `rect_type` is its perpendicular split.
static AVM_INLINE bool is_quadrant_pair_split(const PC_TREE *pc_tree,
                                              PARTITION_TYPE parent_partition,
                                              RECT_PART_TYPE rect_type) {
  const PC_TREE *gp = pc_tree->parent;
  if (!gp || !is_square_block(gp->block_size)) return false;
  if (pc_tree->region_type != gp->region_type) return false;
  if (pc_tree->index < 0 || pc_tree->index > 1) return false;
  return (parent_partition == PARTITION_VERT && rect_type == HORZ) ||
         (parent_partition == PARTITION_HORZ && rect_type == VERT);
}

// Safety margin thresholds of the quad pair as a right shift of the best RD
// cost (0: no margin, QUAD_PAIR_OFF: no pruning). The prior quadrant RD costs
// were measured in the coding order of the earlier trial; the perpendicular
// split codes the same quadrants in a different order (other above-right /
// below-left neighbors, and the second half follows the first half's final
// decision), so their actual RD cost differs slightly. In inter frames the
// first half uses no margin: a split whose estimate cannot even tie the best
// RD cost is skipped. The second half's estimate is less accurate; it uses a
// margin of 1/128 at speed feature level 1 and no margin at level 2. Intra
// frames are more sensitive to the coding order (intra prediction edges): the
// first half uses 1/32 at 128x128 / 256x256 parents and 1/8 below, the second
// half 1/16 at 128x128 / 256x256 parents and is not pruned below. H0 -> VERT
// at 128x128 / 256x256 after PARTITION_SPLIT visits Q00 and Q01 in the same
// order with the same neighbors: no margin in any frame.
static AVM_INLINE int quad_pair_margin_shift(const AV2_COMMON *cm,
                                             const PC_TREE *pc_tree,
                                             PARTITION_TYPE parent_part,
                                             int level) {
  // Indexed by [index != 0][128x128 or 256x256 parent].
  static const int intra_shift[2][2] = { { 3, 5 }, { QUAD_PAIR_OFF, 4 } };
  const int is_large_sq =
      is_square_split_eligible(pc_tree->parent->block_size, cm->sb_size);
  if (pc_tree->index == 0 && parent_part == PARTITION_HORZ && is_large_sq) {
    return 0;
  }
  if (!frame_is_intra_only(cm)) {
    return (pc_tree->index != 0 && level < 2) ? 7 : 0;
  }
  return intra_shift[pc_tree->index != 0][is_large_sq];
}

// Returns true if the estimated RD cost of the perpendicular split,
// `RDCOST(rdmult, est_rate, est_dist) + est_lb_rdcost` (exact priors plus lower
// bounds), cannot beat `best_rdcost` by more than the safety margin
// `best_rdcost >> margin_shift`.
static AVM_INLINE bool is_quad_pair_rd_uncompetitive(
    int rdmult, int64_t est_rate, int64_t est_dist, int64_t est_lb_rdcost,
    int64_t best_rdcost, int margin_shift) {
  if (margin_shift == QUAD_PAIR_OFF) return false;
  const int64_t est_rd = RDCOST(rdmult, est_rate, est_dist) + est_lb_rdcost;
  const int64_t margin = margin_shift ? (best_rdcost >> margin_shift) : 0;
  return best_rdcost <= est_rd - margin;
}

// Rectangular partition types search function.
static void rectangular_partition_search(
    AV2_COMP *const cpi, ThreadData *td, TileDataEnc *tile_data,
    TokenExtra **tp, PC_TREE *pc_tree, RD_SEARCH_MACROBLOCK_CONTEXT *x_ctx,
    PartitionSearchState *part_search_state, RD_STATS *best_rdc,
    SB_MULTI_PASS_MODE multi_pass_mode, const PARTITION_TREE *ptree_luma,
    const PARTITION_TREE *template_tree, int max_recursion_depth,
    LevelBanksRDO *level_banks, PARTITION_TYPE parent_partition
#if CONFIG_ML_PART_SPLIT
    ,
    int next_force_prune_flags[NUM_RECT_PARTS][MAX_PRUNE_TYPES]
#endif  // CONFIG_ML_PART_SPLIT
) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  const int num_planes = av2_num_planes(cm);
  MACROBLOCKD *const xd = &x->e_mbd;
  const int ss_x = xd->plane[AVM_PLANE_U].subsampling_x;
  const int ss_y = xd->plane[AVM_PLANE_U].subsampling_y;
  const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  const int mi_row = blk_params->mi_row, mi_col = blk_params->mi_col;
  const BLOCK_SIZE bsize = blk_params->bsize;

  // Loop over rectangular partition types.
  RD_STATS *sum_rdc = &part_search_state->sum_rdc;
  const int prune_rect_split_by_rd = cpi->sf.part_sf.prune_rect_split_by_rd;
  for (RECT_PART_TYPE rect_type = HORZ; rect_type < NUM_RECT_PARTS;
       ++rect_type) {
    const PARTITION_TYPE partition_type = rect_partition_type[rect_type];
    if (!is_rect_part_allowed(cpi, part_search_state, partition_type)) continue;

    const int part_rate = part_search_state->partition_cost[partition_type];
    if (part_rate == INT_MAX ||
        RDCOST(x->rdmult, part_rate, 0) >= best_rdc->rdcost) {
      continue;
    }

    int sum_rate = part_rate;
    if (pc_tree->region_type == MIXED_INTER_INTRA_REGION && pc_tree->parent &&
        is_extended_sdp_allowed(cpi->common.seq_params.enable_extended_sdp,
                                pc_tree->parent->block_size,
                                parent_partition) &&
        is_bsize_allowed_for_extended_sdp(bsize, partition_type))
      sum_rate += part_search_state->region_type_cost[MIXED_INTER_INTRA_REGION];
    if (prune_rect_split_by_rd &&
        RDCOST(x->rdmult, sum_rate, 0) >= best_rdc->rdcost) {
      continue;
    }

    // Perpendicular split of a rectangular half of a square block: the
    // quadrant results of this trial are recorded in this node for later
    // trials of the square block (see PC_TREE.perp_split_rd).
    const bool quad_pair_split =
        is_quadrant_pair_split(pc_tree, parent_partition, rect_type);
    if (quad_pair_split) av2_zero(pc_tree->perp_split_rd);

    // Quadrant-pair RD look-ahead, stage 1 (before sub_idx 0): estimate the
    // RD cost of the perpendicular split from the records of its two
    // quadrants and skip the trial if it cannot beat best_rdc.
    const RD_STATS *quad_rd[2] = { NULL, NULL };
    int margin_shift = QUAD_PAIR_OFF;
    if (prune_rect_split_by_rd && quad_pair_split &&
        best_rdc->rdcost < INT64_MAX && !x->must_find_valid_partition &&
        part_search_state->forced_partition == PARTITION_INVALID) {
      // Quadrant indices of the half's sub-blocks in coding order.
      const int idx = pc_tree->index;
      const bool vert_then_horz = parent_partition == PARTITION_VERT;
      quad_rd[0] =
          get_quadrant_rd(cm, pc_tree->parent, vert_then_horz ? idx : idx * 2);
      quad_rd[1] = get_quadrant_rd(cm, pc_tree->parent,
                                   vert_then_horz ? idx + 2 : idx * 2 + 1);
      margin_shift = quad_pair_margin_shift(cm, pc_tree, parent_partition,
                                            prune_rect_split_by_rd);
      int64_t est_rate = sum_rate, est_dist = 0, est_lb_rdcost = 0;
      add_quadrant_rd(quad_rd[0], &est_rate, &est_dist, &est_lb_rdcost);
      add_quadrant_rd(quad_rd[1], &est_rate, &est_dist, &est_lb_rdcost);
      if (is_quad_pair_rd_uncompetitive(x->rdmult, est_rate, est_dist,
                                        est_lb_rdcost, best_rdc->rdcost,
                                        margin_shift)) {
        continue;
      }
    }

#if CONFIG_COLLECT_PARTITION_STATS
    PartitionTimingStats *part_timing_stats =
        &part_search_state->part_timing_stats;
    start_partition_block_timer(part_timing_stats, partition_type);
#endif  // CONFIG_COLLECT_PARTITION_STATS

    av2_init_rd_stats(sum_rdc);
    sum_rdc->rate = sum_rate;
    sum_rdc->rdcost = RDCOST(x->rdmult, sum_rdc->rate, 0);

    int num_sub_parts = 0;
    PC_TREE **child_nodes = (PC_TREE **)get_child_pc_trees(
        pc_tree, partition_type, pc_tree->region_type, &num_sub_parts);
    assert(num_sub_parts == 2);

    int mi_rows[4], mi_cols[4];
    BLOCK_SIZE subblock_sizes[4];
    get_partition_subblock_layout(partition_type, bsize, mi_row, mi_col,
                                  subblock_sizes, mi_rows, mi_cols);

    CFL_ALLOWED_FOR_SDP_TYPE is_cfl_allowed_for_this_chroma_partition =
        is_cfl_allowed_for_sdp(cm, xd, ptree_luma, partition_type, bsize);
    const int track_ptree_luma =
        is_luma_chroma_share_same_partition(xd->tree_type, ptree_luma, bsize) &&
        partition_type ==
            sdp_chroma_part_from_luma(bsize, ptree_luma->partition, ss_x, ss_y);
    bool skippable = true;

#if CONFIG_ML_PART_SPLIT
    const bool check_sq_half_redundancy =
        cpi->sf.part_sf.prune_rect_with_split_depth >= 2 &&
        !frame_is_intra_only(cm) && !x->must_find_valid_partition &&
        blk_params->has_rows && blk_params->has_cols &&
        part_search_state->forced_partition == PARTITION_INVALID &&
        is_square_split_eligible(bsize, cm->sb_size) &&
        pc_tree->split[pc_tree->region_type][0] &&
        pc_tree->split[pc_tree->region_type][1] &&
        pc_tree->split[pc_tree->region_type][2] &&
        pc_tree->split[pc_tree->region_type][3];
    bool first_half_split_in_quad = false;
    bool second_half_split_in_quad = false;
    if (check_sq_half_redundancy) {
      PC_TREE *const *split_nodes = pc_tree->split[pc_tree->region_type];
      const bool s0 = split_nodes[0]->partitioning != PARTITION_NONE;
      const bool s1 = split_nodes[1]->partitioning != PARTITION_NONE;
      const bool s2 = split_nodes[2]->partitioning != PARTITION_NONE;
      const bool s3 = split_nodes[3]->partitioning != PARTITION_NONE;
      first_half_split_in_quad = (rect_type == HORZ) ? (s0 || s1) : (s0 || s2);
      second_half_split_in_quad = (rect_type == HORZ) ? (s2 || s3) : (s1 || s3);
    }
#endif

    for (int sub_idx = 0; sub_idx < num_sub_parts; ++sub_idx) {
      // Quadrant-pair RD look-ahead, stage 2 (before sub_idx 1): combine the
      // actual RD cost of sub_idx 0 with the record of the second quadrant
      // and abort the trial if it cannot beat best_rdc.
      if (sub_idx == 1 && quad_rd[1] != NULL && best_rdc->rdcost < INT64_MAX &&
          !x->must_find_valid_partition) {
        int64_t est_rate = sum_rdc->rate, est_dist = sum_rdc->dist;
        int64_t est_lb_rdcost = 0;
        add_quadrant_rd(quad_rd[1], &est_rate, &est_dist, &est_lb_rdcost);
        if (is_quad_pair_rd_uncompetitive(x->rdmult, est_rate, est_dist,
                                          est_lb_rdcost, best_rdc->rdcost,
                                          margin_shift)) {
          av2_invalid_rd_stats(sum_rdc);
          break;
        }
      }
      if (child_nodes[sub_idx]) {
        av2_free_pc_tree_recursive(child_nodes[sub_idx], num_planes, 0, 0);
        child_nodes[sub_idx] = NULL;
      }
      child_nodes[sub_idx] = av2_alloc_pc_tree_node(
          xd->tree_type, mi_rows[sub_idx], mi_cols[sub_idx], cm->sb_size,
          subblock_sizes[sub_idx], pc_tree, partition_type, sub_idx,
          sub_idx == (num_sub_parts - 1), ss_x, ss_y);

      if (bsize == cm->sb_size && pc_tree)
        child_nodes[sub_idx]->is_cfl_allowed_for_this_chroma =
            CFL_DISALLOWED_FOR_CHROMA;
      else
        child_nodes[sub_idx]->is_cfl_allowed_for_this_chroma =
            pc_tree->is_cfl_allowed_for_this_chroma |
            is_cfl_allowed_for_this_chroma_partition;
      const int this_mi_row = mi_rows[sub_idx];
      const int this_mi_col = mi_cols[sub_idx];

      if ((this_mi_row >= cm->mi_params.mi_rows ||
           this_mi_col >= cm->mi_params.mi_cols)) {
        av2_mark_block_as_pseudo_coded(xd, this_mi_row, this_mi_col,
                                       subblock_sizes[sub_idx], cm->sb_size);
        continue;
      }

      RDO_PICK_SB_ARGS rdo_args = {
        child_nodes[sub_idx],
        track_ptree_luma ? get_partition_subtree_const(ptree_luma, sub_idx)
                         : NULL,
        get_partition_subtree_const(template_tree, sub_idx),
        this_mi_row,
        this_mi_col,
        subblock_sizes[sub_idx],
        partition_type
      };
#if CONFIG_ML_PART_SPLIT
      int sub_force_prune_flags[MAX_PRUNE_TYPES] = {
        next_force_prune_flags[rect_type][0],
        next_force_prune_flags[rect_type][1],
        next_force_prune_flags[rect_type][2]
      };
      if (check_sq_half_redundancy) {
        const int perp_prune = (rect_type == HORZ) ? PRUNE_VERT : PRUNE_HORZ;
        if (sub_idx == 0 && second_half_split_in_quad &&
            !first_half_split_in_quad) {
          sub_force_prune_flags[perp_prune] = 1;
        } else if (sub_idx == 1 &&
                   ((child_nodes[0] &&
                     child_nodes[0]->partitioning != PARTITION_NONE) ||
                    (first_half_split_in_quad && !second_half_split_in_quad))) {
          sub_force_prune_flags[perp_prune] = 1;
        }
      }
      // On an 8x8 block, PARTITION_SPLIT does not exist in AV2; splitting into
      // four 4x4 blocks is reached either via:
      //   1. PARTITION_HORZ (two 8x4 sub-blocks, each split by PARTITION_VERT),
      //   2. PARTITION_VERT (two 4x8 sub-blocks, each split by PARTITION_HORZ).
      // At speed >= 1 on screen content, when evaluating the right 4x8
      // sub-block (sub_idx == 1) of 8x8 PARTITION_VERT: if 8x8 PARTITION_HORZ
      // was already searched and the left 4x8 sub-block (child_nodes[0])
      // already split into two 4x4s, prune PARTITION_HORZ on the right 4x8
      // sub-block so it only evaluates unsplit 4x8 ([4x4, 4x4 | 4x8]) and
      // skips re-evaluating four 4x4s ([4x4, 4x4 | 4x4, 4x4]).
      if (cpi->speed >= 1 && av2_is_strong_scc(cpi) && bsize == BLOCK_8X8 &&
          rect_type == VERT && sub_idx == 1 &&
          part_search_state->forced_partition == PARTITION_INVALID &&
          !x->must_find_valid_partition) {
        PC_TREE *const *horz_8x4_nodes =
            pc_tree->horizontal[pc_tree->region_type];
        const bool horz_8x8_searched =
            horz_8x4_nodes[0] != NULL && horz_8x4_nodes[1] != NULL;
        const bool left_4x8_split_to_4x4 =
            child_nodes[0] != NULL &&
            child_nodes[0]->partitioning != PARTITION_NONE;
        if (horz_8x8_searched && left_4x8_split_to_4x4) {
          sub_force_prune_flags[PRUNE_HORZ] = 1;
        }
      }
#endif
      RD_STATS this_rdc;
      // RD budget of this sub-block search (see rd_try_subblock_partition).
      const int64_t sub_rd_budget = best_rdc->rdcost < INT64_MAX
                                        ? best_rdc->rdcost - sum_rdc->rdcost
                                        : INT64_MAX;
      const int sub_ok = rd_try_subblock_partition(
          cpi, td, tile_data, tp, &rdo_args, &this_rdc, sum_rdc, *best_rdc,
          NULL, max_recursion_depth, multi_pass_mode, &skippable
#if CONFIG_ML_PART_SPLIT
          ,
          sub_force_prune_flags
#endif
      );
      // Record the quadrant result for later trials of the square block, even
      // if this trial is then aborted (the quadrant search itself was
      // complete, only the sum exceeded best_rdc). If no partition of the
      // quadrant fits in the remaining RD budget, the budget is a lower bound
      // of its RD cost.
      if (quad_pair_split) {
        RD_STATS *const rec = &pc_tree->perp_split_rd[sub_idx];
        if (this_rdc.rate != INT_MAX &&
            av2_is_pc_tree_evaluated(child_nodes[sub_idx])) {
          *rec = this_rdc;
        } else if (this_rdc.rate == INT_MAX && sub_rd_budget < INT64_MAX &&
                   !x->must_find_valid_partition) {
          av2_invalid_rd_stats(rec);
          rec->rdcost = sub_rd_budget;
        }
      }
      if (!sub_ok) {
        av2_invalid_rd_stats(sum_rdc);
        break;
      }
    }
    // Calculate the total cost and update the best partition.
    av2_rd_cost_update(x->rdmult, sum_rdc);
    if (sum_rdc->rdcost < best_rdc->rdcost) {
      *best_rdc = *sum_rdc;
      update_best_level_banks(level_banks, &x->e_mbd);
      part_search_state->found_best_partition = true;
      pc_tree->partitioning = partition_type;
      pc_tree->skippable = skippable;
    }
#if CONFIG_COLLECT_PARTITION_STATS
    end_partition_block_timer(part_timing_stats, partition_type,
                              sum_rdc->rdcost);
#endif  // CONFIG_COLLECT_PARTITION_STATS
    av2_restore_context(cm, x, x_ctx, mi_row, mi_col, bsize, num_planes);
    restore_level_banks(&x->e_mbd, level_banks);

    // force early terminate after successful rect if found
    if (sum_rdc->rdcost < INT64_MAX &&
        ((!bru_is_sb_active(cm, mi_col, mi_row)) ||
         cm->bridge_frame_info.is_bridge_frame)) {
      part_search_state->terminate_partition_search = true;
      part_search_state->do_rectangular_split = false;
      part_search_state->is_block_splittable = false;
      part_search_state->forced_partition = 0;
      part_search_state->partition_allowed[PARTITION_NONE] = false;
      if (rect_type == HORZ)
        part_search_state->partition_allowed[PARTITION_VERT] = false;
      else
        part_search_state->partition_allowed[PARTITION_HORZ] = false;
      part_search_state->found_best_partition = true;
      part_search_state->prune_partition[PARTITION_SPLIT] = false;
    }

    if (sum_rdc->rdcost < INT64_MAX && skippable && !frame_is_intra_only(cm)) {
      const int right_shift =
          ((2 * (BLOCK_128_MI_SIZE_LOG2)) -
           (mi_size_wide_log2[bsize] + mi_size_high_log2[bsize]));
      const int64_t dist_breakout_thr =
          (right_shift >= 0)
              ? ((cpi->sf.part_sf.partition_search_breakout_dist_thr / 4) >>
                 right_shift)
              : ((cpi->sf.part_sf.partition_search_breakout_dist_thr / 4)
                 << (-right_shift));
      const int rate_breakout_thr =
          (int64_t)25 * cpi->sf.part_sf.partition_search_breakout_rate_thr *
          num_pels_log2_lookup[bsize];
      if (sum_rdc->dist < dist_breakout_thr &&
          sum_rdc->rate < rate_breakout_thr) {
        part_search_state->terminate_partition_search = true;
        break;
      }
    }
  }
}

// Skip other partitions based on PARTITION_NONE rd cost.
static void prune_partitions_after_none(AV2_COMP *const cpi, MACROBLOCK *x,
                                        SIMPLE_MOTION_DATA_TREE *sms_tree,
                                        PICK_MODE_CONTEXT *ctx_none,
                                        PartitionSearchState *part_search_state,
                                        RD_STATS *best_rdc) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCKD *const xd = &x->e_mbd;
  const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  RD_STATS *this_rdc = &part_search_state->this_rdc;
  const BLOCK_SIZE bsize = blk_params->bsize;
  assert(bsize < BLOCK_SIZES_ALL);

  (void)sms_tree;

  if (!frame_is_intra_only(cm) && part_search_state->do_rectangular_split &&
      !xd->lossless[xd->mi[0]->segment_id] && ctx_none->skippable) {
    // Adjust dist breakout threshold according to the partition size.
    const int right_shift =
        ((2 * (BLOCK_128_MI_SIZE_LOG2)) -
         (mi_size_wide_log2[bsize] + mi_size_high_log2[bsize]));
    const int64_t dist_breakout_thr =
        (right_shift >= 0)
            ? (cpi->sf.part_sf.partition_search_breakout_dist_thr >>
               right_shift)
            : (cpi->sf.part_sf.partition_search_breakout_dist_thr
               << (-right_shift));
    const int rate_breakout_thr =
        cpi->sf.part_sf.partition_search_breakout_rate_thr *
        num_pels_log2_lookup[bsize];
    // If all y, u, v transform blocks in this partition are skippable,
    // and the dist & rate are within the thresholds, the partition
    // search is terminated for current branch of the partition search
    // tree. The dist & rate thresholds are set to 0 at speed 0 to
    // disable the early termination at that speed.
    if (best_rdc->dist < dist_breakout_thr &&
        best_rdc->rate < rate_breakout_thr) {
      part_search_state->do_rectangular_split = false;
      // Optionally skip PARTITION_SPLIT as well. A skippable, cheap NONE
      // block rarely gains from a four-way split.
      if (cpi->sf.part_sf.partition_search_breakout_prune_split) {
        part_search_state->prune_partition[PARTITION_SPLIT] = true;
      }
    }
  }

  // Early termination: using simple_motion_search features and the
  // rate, distortion, and rdcost of PARTITION_NONE, a DNN will make a
  // decision on early terminating at PARTITION_NONE.
  bool is_early_term_allowed =
      cpi->sf.part_sf.simple_motion_search_early_term_none &&
      av2_partition_ml_pruning_active(x, part_search_state->forced_partition) &&
      !frame_is_intra_only(cm) && bsize >= BLOCK_16X16 &&
      blk_params->mi_row_edge < mi_params->mi_rows &&
      blk_params->mi_col_edge < mi_params->mi_cols &&
      this_rdc->rdcost < INT64_MAX && this_rdc->rdcost >= 0 &&
      this_rdc->rate < INT_MAX && this_rdc->rate >= 0;
  is_early_term_allowed &= part_search_state->do_rectangular_split && sms_tree;
  if (is_early_term_allowed) {
    av2_simple_motion_search_early_term_none(
        cpi, x, sms_tree, blk_params->mi_row, blk_params->mi_col, bsize,
        this_rdc, &part_search_state->terminate_partition_search);
  }
  // force early terminate after successful none in not active
  if ((!bru_is_sb_active(cm, blk_params->mi_col, blk_params->mi_row)) ||
      cm->bridge_frame_info.is_bridge_frame) {
    part_search_state->terminate_partition_search = true;
    part_search_state->do_rectangular_split = false;
    part_search_state->is_block_splittable = false;
    part_search_state->forced_partition = 0;
    part_search_state->partition_allowed[PARTITION_NONE] = true;
    part_search_state->partition_allowed[PARTITION_HORZ] = false;
    part_search_state->partition_allowed[PARTITION_VERT] = false;
    part_search_state->found_best_partition = true;
    part_search_state->prune_partition[PARTITION_SPLIT] = false;
  }

  // At speed >= 1 on screen content, skip sub-8x8 (8x4, 4x8, 4x4) partition
  // searches when the 8x8 (or 8x4/4x8) PARTITION_NONE candidate is already a
  // zero-residual skip block.
  if (cpi->speed >= 1 && av2_is_strong_scc(cpi) &&
      is_bsize_geq(BLOCK_8X8, bsize) &&
      (ctx_none->skippable ||
       ctx_none->mic.skip_txfm[av2_get_sdp_idx(xd->tree_type)])) {
    part_search_state->terminate_partition_search = true;
    part_search_state->do_rectangular_split = false;
  }
}

static void inter_sdp_copy_luma_mode_info(PC_TREE *pc_tree,
                                          PICK_MODE_CONTEXT *ctx_chroma_none,
                                          MB_MODE_INFO *mbmi) {
  PC_TREE *cur_pc_tree = pc_tree;
  PARTITION_TYPE partition = cur_pc_tree->partitioning;
  while (partition) {
    int num_sub_parts = 0;
    PC_TREE **child_nodes = (PC_TREE **)get_child_pc_trees(
        cur_pc_tree, partition, INTRA_REGION, &num_sub_parts);
    cur_pc_tree = child_nodes[0];
    partition = cur_pc_tree->partitioning;
  }
  ctx_chroma_none->mic = cur_pc_tree->none[INTRA_REGION]->mic;
  *mbmi = cur_pc_tree->none[INTRA_REGION]->mic;
}

static int64_t get_dist_offset_by_deblock(
    AV2_COMP *const cpi, ThreadData *td, TileDataEnc *tile_data, MACROBLOCK *x,
    TokenExtra **tp, PICK_MODE_CONTEXT *ctx_none, RD_STATS *const this_rdc,
    const int mi_col, const int mi_row, const BLOCK_SIZE bsize) {
  AV2_COMMON *const cm = &cpi->common;

  const YV12_BUFFER_CONFIG *curr = &cm->cur_frame->buf;
  const YV12_BUFFER_CONFIG *src = cpi->source;

  const YV12_BUFFER_CONFIG *filtered = &cpi->trial_frame_rst;
  int rate = 0;
  encode_b(cpi, tile_data, td, tp, mi_row, mi_col, DRY_RUN_NORMAL, bsize,
           PARTITION_NONE, ctx_none, &rate);

  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];

  int64_t rec_dist = avm_highbd_get_y_sse_part(src, curr, mi_col * MI_SIZE, bw,
                                               mi_row * MI_SIZE, bh);

  // Only a chroma reference block has its chroma reconstructed and counted in
  // this_rdc->dist.
  if (x->e_mbd.tree_type != LUMA_PART && x->e_mbd.is_chroma_ref) {
    const int sub_x = cm->seq_params.subsampling_x;
    const int sub_y = cm->seq_params.subsampling_y;
    rec_dist += avm_highbd_get_u_sse_part(
        src, curr, mi_col * MI_SIZE >> sub_x, bw >> sub_x,
        mi_row * MI_SIZE >> sub_y, bh >> sub_y);
    rec_dist += avm_highbd_get_v_sse_part(
        src, curr, mi_col * MI_SIZE >> sub_x, bw >> sub_x,
        mi_row * MI_SIZE >> sub_y, bh >> sub_y);
  }

  const int bit_depth = cm->seq_params.bit_depth;
  int dist_normal;  // dist is normalized to 16 * 8_bit_content_distortion
  if (bit_depth <= 10) {
    dist_normal = 1 << ((10 - cm->seq_params.bit_depth) * 2);
    rec_dist = rec_dist * dist_normal;
  } else {
    dist_normal = 1 << ((cm->seq_params.bit_depth - 10) * 2);
    rec_dist = rec_dist / dist_normal;
  }

  if (llabs(this_rdc->dist - rec_dist) < this_rdc->dist / 50) {
    int h_start = mi_col * MI_SIZE;
    int v_start = mi_row * MI_SIZE;
    int area_w = bw;
    int area_h = bh;

    MACROBLOCKD *xd = &x->e_mbd;
    // Extend the area above and to the left to include the pixels modified by
    // deblocking the top and left edges of the block. Do not cross the tile
    // boundary: blocks of another tile may be encoded concurrently by another
    // thread. This can happen for blocks that are not aligned to their size
    // (e.g. H partition subblocks), whose top / left edge may be only 4 pixels
    // away from the tile boundary. Deblocking across tile boundaries is
    // disabled in partition search, so pixels outside the tile would not
    // contribute to the distortion difference anyway.
    if (xd->up_available) {
      const int v_offset =
          AVMMIN(bh == 4 ? 4 : 8, (mi_row - xd->tile.mi_row_start) * MI_SIZE);
      v_start -= v_offset;
      area_h += v_offset;
    }
    if (xd->left_available) {
      const int h_offset =
          AVMMIN(bw == 4 ? 4 : 8, (mi_col - xd->tile.mi_col_start) * MI_SIZE);
      h_start -= h_offset;
      area_w += h_offset;
    }

    const int64_t unfiltered_y_dist =
        avm_highbd_get_y_sse_part(src, curr, h_start, area_w, v_start, area_h);

    uint16_t *curr_data = curr->buffers[0] + v_start * curr->y_stride + h_start;
    uint16_t *filtered_data =
        filtered->buffers[0] + v_start * filtered->y_stride + h_start;
    copy_tile(area_w, area_h, curr_data, curr->y_stride, filtered_data,
              filtered->y_stride);

    const int plane = 0;
    struct macroblockd_plane *pd = xd->plane;
    av2_setup_dst_planes(pd, filtered, mi_row, mi_col, plane, plane + 1, NULL);
    av2_filter_block_plane_vert(cm, xd, plane, &pd[plane], mi_row, mi_col, 1,
                                bsize);

    av2_setup_dst_planes(pd, filtered, mi_row, mi_col, plane, plane + 1, NULL);
    av2_filter_block_plane_horz(cm, xd, plane, &pd[plane], mi_row, mi_col, 1,
                                bsize);

    const int64_t filtered_y_dist = avm_highbd_get_y_sse_part(
        src, filtered, h_start, area_w, v_start, area_h);

    av2_setup_dst_planes(pd, curr, mi_row, mi_col, plane, plane + 1, NULL);

    if (bit_depth <= 10) {
      return dist_normal * (filtered_y_dist - unfiltered_y_dist);
    } else {
      return (filtered_y_dist - unfiltered_y_dist) / dist_normal;
    }
  } else {
    return 0;
  }
}

// PARTITION_NONE search.
// Returns true if the PARTITION_NONE search of this block may skip the inter
// modes selected by is_intermode_selected(): the parent block is at most 32x32
// and its own PARTITION_NONE search chose a mode outside that set (speed
// feature prune_inter_modes_by_none_part).
static bool skip_inter_modes_by_parent_none(const AV2_COMP *const cpi,
                                            const PC_TREE *pc_tree) {
  if (!cpi->sf.part_sf.prune_inter_modes_by_none_part || !pc_tree->parent)
    return false;
  const PICK_MODE_CONTEXT *const parent_none =
      pc_tree->parent->none[pc_tree->parent->region_type];
  return parent_none != NULL && parent_none->rd_stats.rate != INT_MAX &&
         parent_none->mic.sb_type[0] <= BLOCK_32X32 &&
         !is_intermode_selected(parent_none->mic.mode);
}

static void none_partition_search(
    AV2_COMP *const cpi, ThreadData *td, TileDataEnc *tile_data,
    TokenExtra **tp, PC_TREE *pc_tree, SIMPLE_MOTION_DATA_TREE *sms_tree,
    RD_SEARCH_MACROBLOCK_CONTEXT *x_ctx,
    PartitionSearchState *part_search_state, RD_STATS *best_rdc,
    unsigned int *pb_source_variance, int64_t *none_rd, int64_t *part_none_rd,
    LevelBanksRDO *level_banks, const PARTITION_TREE *ptree_luma,
    SB_MULTI_PASS_MODE multi_pass_mode) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  const int num_planes = av2_num_planes(cm);
  MACROBLOCKD *const xd = &x->e_mbd;
  const int ss_x = xd->plane[AVM_PLANE_U].subsampling_x;
  const int ss_y = xd->plane[AVM_PLANE_U].subsampling_y;
  const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  const int mi_row = blk_params->mi_row, mi_col = blk_params->mi_col;
  const BLOCK_SIZE bsize = blk_params->bsize;
  const REGION_TYPE region_type = pc_tree->region_type;
  assert(bsize < BLOCK_SIZES_ALL);

  // Skip the deblock-aware distortion refinement in the fast dry pass, which
  // only ranks shapes. Derived from multi_pass_mode because
  // x->two_pass.apply_dry_pass_shortcuts is not yet set at the rd-bound site
  // below.
  const bool is_fast_dry_pass = av2_two_pass_part_is_fast(&cpi->sf.part_sf) &&
                                multi_pass_mode == SB_DRY_PASS;

  // Check if partition none is allowed.
  const int bw = block_size_wide[bsize];
  const int bh = block_size_high[bsize];
  const int max_partition_aspect_ratio =
      1 << (cm->seq_params.max_pb_aspect_ratio_log2_m1 + 1);
  const bool invalid_aspect_ratio = bw > bh * max_partition_aspect_ratio ||
                                    bh > bw * max_partition_aspect_ratio;
  if (invalid_aspect_ratio) return;

  if (is_part_pruned_by_forced_partition(part_search_state, PARTITION_NONE))
    return;

  // amend none partition allowed
  const bool sdp_inter_chroma_flag =
      is_inter_sdp_chroma(cm, region_type, xd->tree_type);
  const bool allow_none_partition =
      (xd->tree_type == CHROMA_PART && bsize == BLOCK_8X8) ||
      sdp_inter_chroma_flag ||
      (is_bsize_geq(blk_params->min_partition_size, blk_params->bsize) &&
       blk_params->has_rows && blk_params->has_cols);
  if (allow_none_partition)
    part_search_state->partition_allowed[PARTITION_NONE] = true;

  if (!part_search_state->partition_allowed[PARTITION_NONE]) return;
  if (part_search_state->prune_partition[PARTITION_NONE] &&
      !sdp_inter_chroma_flag)
    return;

#if CONFIG_COLLECT_PARTITION_STATS
  // Timer start for partition None.
  PartitionTimingStats *part_timing_stats =
      &part_search_state->part_timing_stats;
  start_partition_block_timer(part_timing_stats, PARTITION_NONE);
#endif  // CONFIG_COLLECT_PARTITION_STATS

  RD_STATS partition_rdcost;
  av2_init_rd_stats(&partition_rdcost);
  if (part_search_state->is_block_splittable && !sdp_inter_chroma_flag) {
    partition_rdcost.rate =
        part_search_state->partition_cost[PARTITION_NONE] < INT_MAX
            ? part_search_state->partition_cost[PARTITION_NONE]
            : 0;
    partition_rdcost.rdcost = RDCOST(x->rdmult, partition_rdcost.rate, 0);
  }

  RD_STATS best_remain_rdcost;
  av2_rd_stats_subtraction(x->rdmult, best_rdc, &partition_rdcost,
                           &best_remain_rdcost);
  if (best_rdc->rdcost != INT64_MAX && !is_fast_dry_pass &&
      cpi->sf.lpf_sf.enable_deblock_for_partition_search &&
      !cpi->is_screen_content_type) {
    // increase the remaining best cost which could have be reduced by deblock
    // filer 1.125 (9/8) is experimental number which is not intensively tested.
    best_remain_rdcost.rate = best_remain_rdcost.rate * 9 / 8;
    best_remain_rdcost.dist = best_remain_rdcost.dist * 9 / 8;
    best_remain_rdcost.rdcost = best_remain_rdcost.rdcost * 9 / 8;
  }

  PICK_MODE_CONTEXT **ctx_none = sdp_inter_chroma_flag
                                     ? &pc_tree->none_chroma
                                     : &pc_tree->none[region_type];
  if (*ctx_none == NULL) {
    *ctx_none =
        av2_alloc_pmc(cm, xd->tree_type, mi_row, mi_col, bsize, pc_tree,
                      PARTITION_NONE, 0, ss_x, ss_y, &td->shared_coeff_buf);
  }

  if (!cm->seq_params.enable_cfl_intra && !cm->seq_params.enable_mhccp)
    xd->is_cfl_allowed_in_sdp = CFL_DISALLOWED_FOR_CHROMA;
  else
    xd->is_cfl_allowed_in_sdp =
        pc_tree->is_cfl_allowed_for_this_chroma |
        is_cfl_allowed_for_sdp(cm, xd, ptree_luma, PARTITION_NONE, bsize);

  if (sdp_inter_chroma_flag) {
    inter_sdp_copy_luma_mode_info(pc_tree, *ctx_none, xd->mi[0]);
  }

  SimpleMotionData *sms_data = av2_get_sms_data_entry(
      x->sms_bufs, mi_row, mi_col, bsize, cm->sb_size, (int8_t)region_type);

  // Skip the SMS mode cache when retrying partition search
  // (must_find_valid_partition). The first pass may have cached
  // PICK_MODE_CONTEXT pointers that become dangling when partition subtrees are
  // freed and rebuilt in the second pass.
  if (!x->must_find_valid_partition)
    av2_set_best_mode_cache(x, sms_data->mode_cache);

  // PARTITION_NONE evaluation and cost update.
  RD_STATS *this_rdc = &part_search_state->this_rdc;
  pick_sb_modes(cpi, td, tile_data, x, mi_row, mi_col, this_rdc, region_type,
                pc_tree->sb_root_partition_info, bsize, *ctx_none,
                best_remain_rdcost, multi_pass_mode, part_search_state,
                skip_inter_modes_by_parent_none(cpi, pc_tree));
  x->reuse_inter_pred_y = 0;

  for (int k = 0; k < NUMBER_OF_CACHED_MODES; k++) {
    x->inter_mode_cache[k] = NULL;
  }
  if (this_rdc->rate != INT_MAX && !sdp_inter_chroma_flag &&
      !x->must_find_valid_partition) {
    av2_add_mode_search_context_to_cache(sms_data, *ctx_none);
  }

  if (!is_fast_dry_pass && cpi->sf.lpf_sf.enable_deblock_for_partition_search &&
      cm->lf.apply_deblocking_filter[0] && this_rdc->rate != INT_MAX &&
      xd->tree_type != CHROMA_PART && !cpi->is_screen_content_type) {
    const int64_t distortion_offset = get_dist_offset_by_deblock(
        cpi, td, tile_data, x, tp, *ctx_none, this_rdc, mi_col, mi_row, bsize);
    this_rdc->dist += distortion_offset;
  }

  av2_rd_cost_update(x->rdmult, this_rdc);

#if CONFIG_COLLECT_PARTITION_STATS
  end_partition_block_timer(part_timing_stats, PARTITION_NONE,
                            this_rdc->rdcost);
#endif  // CONFIG_COLLECT_PARTITION_STATS

  *pb_source_variance = x->source_variance;

  if (this_rdc->rate != INT_MAX) {
    pc_tree->skippable = (*ctx_none)->skippable;

    // Calculate the total cost and update the best partition.
    if (part_search_state->is_block_splittable && !sdp_inter_chroma_flag) {
      this_rdc->rate += partition_rdcost.rate;
      this_rdc->rdcost = RDCOST(x->rdmult, this_rdc->rate, this_rdc->dist);
    }
    *part_none_rd = this_rdc->rdcost;

    if (this_rdc->rdcost < best_rdc->rdcost) {
      *best_rdc = *this_rdc;
      update_best_level_banks(level_banks, &x->e_mbd);
      part_search_state->found_best_partition = true;
      if (!sdp_inter_chroma_flag) {
        pc_tree->partitioning = PARTITION_NONE;
        // Disable split and rectangular partition search based on
        // PARTITION_NONE cost.
        prune_partitions_after_none(cpi, x, sms_tree, *ctx_none,
                                    part_search_state, best_rdc);
      }
    }
    // Record picked ref frame to prune ref frames for other partition types.
    if (cpi->sf.inter_sf.prune_ref_frames && xd->tree_type != CHROMA_PART) {
      const int ref_type = av2_ref_frame_type((*ctx_none)->mic.ref_frame);
      av2_update_picked_ref_frames_mask(x, ref_type, bsize, cm->mib_size,
                                        mi_row, mi_col);
    }
  }

  if (none_rd) *none_rd = this_rdc->rdcost;
  part_search_state->none_rd = this_rdc->rdcost;
  if (region_type == MIXED_INTER_INTRA_REGION || frame_is_intra_only(cm))
    pc_tree->none_rd = *this_rdc;

  if (cpi->sf.part_sf.end_part_search_after_consec_failures && x->is_whole_sb &&
      !frame_is_intra_only(cm) &&
      part_search_state->forced_partition == PARTITION_INVALID &&
      pc_tree->parent && pc_tree->parent->parent &&
      pc_tree->none_rd.rate == INT_MAX &&
      pc_tree->parent->none_rd.rate == INT_MAX &&
      pc_tree->parent->parent->none_rd.rate == INT_MAX &&
      best_rdc->rdcost < INT64_MAX) {
    part_search_state->terminate_partition_search = true;
  }
  av2_restore_context(cm, x, x_ctx, mi_row, mi_col, bsize, num_planes);
  restore_level_banks(&x->e_mbd, level_banks);
}

// Decide early termination by ml based on PARTITION_NONE and PARTITION_SPLIT
// costs.
static void av2_ml_prune_after_split(AV2_COMP *const cpi, MACROBLOCK *x,
                                     SIMPLE_MOTION_DATA_TREE *sms_tree,
                                     PartitionSearchState *part_search_state,
                                     RD_STATS *best_rdc, int64_t part_none_rd,
                                     int64_t part_split_rd) {
  const AV2_COMMON *const cm = &cpi->common;

  // Early termination: using the rd costs of PARTITION_NONE and subblocks
  // from PARTITION_SPLIT to determine an early breakout.
  if (cpi->sf.part_sf.ml_early_term_after_part_split_level &&
      !frame_is_intra_only(cm) &&
      !part_search_state->terminate_partition_search &&
      part_search_state->do_rectangular_split &&
      (part_search_state->partition_allowed[PARTITION_HORZ] ||
       part_search_state->partition_allowed[PARTITION_VERT]) &&
      sms_tree) {
    av2_ml_early_term_after_split(
        cpi, x, sms_tree, best_rdc->rdcost, part_none_rd, part_split_rd,
        part_search_state->split_rd, part_search_state);
  }
}

// PARTITION_SPLIT search.
static void split_partition_search(
    AV2_COMP *const cpi, ThreadData *td, TileDataEnc *tile_data,
    TokenExtra **tp, PC_TREE *pc_tree, SIMPLE_MOTION_DATA_TREE *sms_tree,
    RD_SEARCH_MACROBLOCK_CONTEXT *x_ctx,
    PartitionSearchState *part_search_state, RD_STATS *best_rdc,
    SB_MULTI_PASS_MODE multi_pass_mode, int64_t *part_split_rd,
    LevelBanksRDO *level_banks, const PARTITION_TREE *ptree_luma,
    const PARTITION_TREE *template_tree, int max_recursion_depth) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  const int num_planes = av2_num_planes(cm);
  MACROBLOCKD *const xd = &x->e_mbd;
  const int ss_x = xd->plane[AVM_PLANE_U].subsampling_x;
  const int ss_y = xd->plane[AVM_PLANE_U].subsampling_y;
  const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  const int mi_row = blk_params->mi_row, mi_col = blk_params->mi_col;
  const BLOCK_SIZE bsize = blk_params->bsize;
  assert(bsize < BLOCK_SIZES_ALL);
  (void)sms_tree;

  // Check if partition split is allowed.
  if (part_search_state->terminate_partition_search) return;
  if (!part_search_state->partition_allowed[PARTITION_SPLIT]) return;
  if (!is_square_split_eligible(bsize, cm->sb_size)) return;
  if (is_part_pruned_by_forced_partition(part_search_state, PARTITION_SPLIT))
    return;
  if (part_search_state->prune_partition[PARTITION_SPLIT]) return;
  if (max_recursion_depth < 0) return;

  const int part_rate = part_search_state->partition_cost[PARTITION_SPLIT];
  if (part_rate == INT_MAX ||
      RDCOST(x->rdmult, part_rate, 0) >= best_rdc->rdcost) {
    return;
  }

#if CONFIG_COLLECT_PARTITION_STATS
  PartitionTimingStats *part_timing_stats =
      &part_search_state->part_timing_stats;
  start_partition_block_timer(part_timing_stats, PARTITION_SPLIT);
#endif  // CONFIG_COLLECT_PARTITION_STATS

  // Initialization of this partition RD stats.
  RD_STATS sum_rdc;
  av2_init_rd_stats(&sum_rdc);
  sum_rdc.rate = part_search_state->partition_cost[PARTITION_SPLIT];
  if (pc_tree->region_type == MIXED_INTER_INTRA_REGION && pc_tree->parent &&
      is_extended_sdp_allowed(cpi->common.seq_params.enable_extended_sdp,
                              pc_tree->parent->block_size,
                              pc_tree->parent->partitioning) &&
      is_bsize_allowed_for_extended_sdp(bsize, PARTITION_SPLIT))
    sum_rdc.rate +=
        part_search_state->region_type_cost[MIXED_INTER_INTRA_REGION];
  sum_rdc.rdcost = RDCOST(x->rdmult, sum_rdc.rate, 0);

  PC_TREE **child_nodes = pc_tree->split[pc_tree->region_type];
  assert(child_nodes);
  const BLOCK_SIZE subsize = get_partition_subsize(bsize, PARTITION_SPLIT);
  const CFL_ALLOWED_FOR_SDP_TYPE is_cfl_allowed_for_this_chroma_partition =
      is_cfl_allowed_for_sdp(cm, xd, ptree_luma, PARTITION_SPLIT, bsize);
  const bool track_ptree_luma =
      is_luma_chroma_share_same_partition(xd->tree_type, ptree_luma, bsize);
  bool skippable = true;
#if CONFIG_ML_PART_SPLIT
  int force_prune_flags[MAX_PRUNE_TYPES] = { 0 };
#endif  // CONFIG_ML_PART_SPLIT

  // Recursive partition search on 4 sub-blocks
  for (int sub_idx = 0; sub_idx < SUB_PARTITIONS_SPLIT; ++sub_idx) {
    const int this_mi_col = mi_col + (sub_idx & 1) * blk_params->mi_step;
    const int this_mi_row = mi_row + (sub_idx >> 1) * blk_params->mi_step;

    if (child_nodes[sub_idx]) {
      av2_free_pc_tree_recursive(child_nodes[sub_idx], num_planes, 0, 0);
      child_nodes[sub_idx] = NULL;
    }
    child_nodes[sub_idx] = av2_alloc_pc_tree_node(
        xd->tree_type, this_mi_row, this_mi_col, cm->sb_size, subsize, pc_tree,
        PARTITION_SPLIT, sub_idx, sub_idx == 3, ss_x, ss_y);

    if (bsize == cm->sb_size && pc_tree)
      child_nodes[sub_idx]->is_cfl_allowed_for_this_chroma =
          CFL_DISALLOWED_FOR_CHROMA;
    else
      child_nodes[sub_idx]->is_cfl_allowed_for_this_chroma =
          pc_tree->is_cfl_allowed_for_this_chroma |
          is_cfl_allowed_for_this_chroma_partition;
    if (this_mi_row >= cm->mi_params.mi_rows ||
        this_mi_col >= cm->mi_params.mi_cols) {
      av2_mark_block_as_pseudo_coded(xd, this_mi_row, this_mi_col, subsize,
                                     cm->sb_size);
      continue;
    }

    RDO_PICK_SB_ARGS rdo_args = {
      child_nodes[sub_idx],
      track_ptree_luma ? get_partition_subtree_const(ptree_luma, sub_idx)
                       : NULL,
      get_partition_subtree_const(template_tree, sub_idx),
      this_mi_row,
      this_mi_col,
      subsize,
      PARTITION_SPLIT
    };

    if (!rd_try_subblock_partition(
            cpi, td, tile_data, tp, &rdo_args, &part_search_state->this_rdc,
            &sum_rdc, *best_rdc, &part_search_state->split_rd[sub_idx],
            max_recursion_depth, multi_pass_mode, &skippable
#if CONFIG_ML_PART_SPLIT
            ,
            force_prune_flags
#endif
            )) {
      av2_invalid_rd_stats(&sum_rdc);
      break;
    }
  }

  // Calculate the total cost and update the best partition.
  av2_rd_cost_update(x->rdmult, &sum_rdc);
  *part_split_rd = sum_rdc.rdcost;
  if (sum_rdc.rdcost < best_rdc->rdcost) {
    *best_rdc = sum_rdc;
    update_best_level_banks(level_banks, &x->e_mbd);
    part_search_state->found_best_partition = true;
    pc_tree->partitioning = PARTITION_SPLIT;
    pc_tree->skippable = skippable;
  }
#if CONFIG_COLLECT_PARTITION_STATS
  end_partition_block_timer(part_timing_stats, PARTITION_SPLIT, sum_rdc.rdcost);
#endif  // CONFIG_COLLECT_PARTITION_STATS

  av2_restore_context(cm, x, x_ctx, mi_row, mi_col, bsize, num_planes);
  restore_level_banks(&x->e_mbd, level_banks);

  //  force early terminate after successful split if found
  if (part_search_state->found_best_partition &&
      ((!bru_is_sb_active(cm, mi_col, mi_row)) ||
       cm->bridge_frame_info.is_bridge_frame)) {
    part_search_state->terminate_partition_search = true;
    part_search_state->do_rectangular_split = false;
    part_search_state->forced_partition = 0;
    part_search_state->partition_allowed[PARTITION_NONE] = false;
    part_search_state->partition_allowed[PARTITION_VERT] = false;
    part_search_state->partition_allowed[PARTITION_HORZ] = false;
    part_search_state->prune_partition[PARTITION_SPLIT] = false;
  }
}

/*!\brief Whether the current partition node uses horizontal type partitions. */
static AVM_INLINE bool node_uses_horz(const PC_TREE *pc_tree) {
  assert(pc_tree);
  return pc_tree->partitioning == PARTITION_HORZ ||
         pc_tree->partitioning == PARTITION_HORZ_4A ||
         pc_tree->partitioning == PARTITION_HORZ_4B ||
         pc_tree->partitioning == PARTITION_HORZ_3;
}

/*!\brief Whether the current partition node uses vertical type partitions. */
static AVM_INLINE bool node_uses_vert(const PC_TREE *pc_tree) {
  assert(pc_tree);
  return pc_tree->partitioning == PARTITION_VERT ||
         pc_tree->partitioning == PARTITION_VERT_4A ||
         pc_tree->partitioning == PARTITION_VERT_4B ||
         pc_tree->partitioning == PARTITION_VERT_3;
}

/*!\brief Trace out the partition boundaries using the structure in pc_tree.
 *
 * The results are stored in partition_boundaries. The array
 * partition_boundaries has a stride of MAX_MIB_SIZE, and the units are in mi.
 * The actual values stored is a bitmask, with 1 << HORZ means that there is a
 * horizontal boundary, and 1 << VERT means that there is a vertical boundary.
 * */
static AVM_INLINE void trace_partition_boundary(uint8_t *partition_boundaries,
                                                const PC_TREE *pc_tree,
                                                int mi_row, int mi_col,
                                                BLOCK_SIZE bsize) {
  mi_row &= MAX_MIB_MASK;
  mi_col &= MAX_MIB_MASK;
  const PARTITION_TYPE partition = pc_tree->partitioning;
  const int mi_width = mi_size_wide[bsize];
  const int mi_height = mi_size_high[bsize];

  if (partition == PARTITION_NONE) {
    for (int col = 0; col < mi_width; col++) {
      partition_boundaries[(mi_row + mi_height - 1) * MAX_MIB_SIZE +
                           (mi_col + col)] |= (1 << HORZ);
    }
    for (int row = 0; row < mi_height; row++) {
      partition_boundaries[(mi_row + row) * MAX_MIB_SIZE + mi_col + mi_width -
                           1] |= (1 << VERT);
    }
  } else {
    int num_sub_parts = 0;
    PC_TREE *const *child_nodes = get_child_pc_trees(
        pc_tree, pc_tree->partitioning, pc_tree->region_type, &num_sub_parts);

    int mi_rows[4], mi_cols[4];
    BLOCK_SIZE subblock_sizes[4];
    get_partition_subblock_layout(pc_tree->partitioning, bsize, mi_row, mi_col,
                                  subblock_sizes, mi_rows, mi_cols);
    for (int sub_idx = 0; sub_idx < num_sub_parts; ++sub_idx) {
      trace_partition_boundary(partition_boundaries, child_nodes[sub_idx],
                               mi_rows[sub_idx], mi_cols[sub_idx],
                               subblock_sizes[sub_idx]);
    }
  }
}

/*!\brief Whether any cell in the given row of the boundary map has `bit` set.
 *
 * Scans partition_boundaries[row][col, col + width) for `bit`.
 */
static AVM_INLINE bool is_boundary_bit_set_in_row(
    const uint8_t *partition_boundaries, int row, int col, int width, int bit) {
  for (int c = 0; c < width; c++) {
    if (partition_boundaries[row * MAX_MIB_SIZE + col + c] & bit) return true;
  }
  return false;
}

/*!\brief Whether any cell in the given column of the boundary map has `bit`
 * set.
 *
 * Scans partition_boundaries[row, row + height)[col] for `bit`.
 */
static AVM_INLINE bool is_boundary_bit_set_in_col(
    const uint8_t *partition_boundaries, int row, int col, int height,
    int bit) {
  for (int r = 0; r < height; r++) {
    if (partition_boundaries[(row + r) * MAX_MIB_SIZE + col] & bit) return true;
  }
  return false;
}

/*!\brief Prunes h partitions using the current best partition boundaries.
 *
 * If the H-shaped partitions don't have any overlap with the current best
 * partition boundaries, then they are pruned from the search.
 * */
static AVM_INLINE void prune_part_3_with_partition_boundary(
    PartitionSearchState *part_search_state,
    const uint8_t *partition_boundaries, BLOCK_SIZE bsize, int mi_row,
    int mi_col, bool can_search_horz, bool can_search_vert, int prune_level) {
  const int mi_width = mi_size_wide[bsize];
  const int mi_height = mi_size_high[bsize];
  const int masked_mi_row = mi_row & MAX_MIB_MASK;
  const int masked_mi_col = mi_col & MAX_MIB_MASK;
  if (can_search_horz) {
    const bool keep_horz_3 =
        is_boundary_bit_set_in_row(partition_boundaries,
                                   masked_mi_row + mi_height / 4 - 1,
                                   masked_mi_col, mi_width, 1 << HORZ) ||
        is_boundary_bit_set_in_row(partition_boundaries,
                                   masked_mi_row + 3 * mi_height / 4 - 1,
                                   masked_mi_col, mi_width, 1 << HORZ) ||
        (prune_level < 2 &&
         is_boundary_bit_set_in_col(
             partition_boundaries, masked_mi_row + mi_height / 4,
             masked_mi_col + mi_width / 2 - 1, mi_height / 2, 1 << VERT));
    part_search_state->prune_partition[PARTITION_HORZ_3] |= !keep_horz_3;
  }
  if (can_search_vert) {
    const bool keep_vert_3 =
        is_boundary_bit_set_in_col(partition_boundaries, masked_mi_row,
                                   masked_mi_col + mi_width / 4 - 1, mi_height,
                                   1 << VERT) ||
        is_boundary_bit_set_in_col(partition_boundaries, masked_mi_row,
                                   masked_mi_col + 3 * mi_width / 4 - 1,
                                   mi_height, 1 << VERT) ||
        (prune_level < 2 &&
         is_boundary_bit_set_in_row(
             partition_boundaries, masked_mi_row + mi_height / 2 - 1,
             masked_mi_col + mi_width / 4, mi_width / 2, 1 << HORZ));
    part_search_state->prune_partition[PARTITION_VERT_3] |= !keep_vert_3;
  }
}

/*!\brief Pruning logic for PARTITION_HORZ_3 and PARTITION_VERT_3 based on
 * non-ext partitions search results. */
static AVM_INLINE void prune_ext_partitions_3way(
    AV2_COMP *const cpi, const MACROBLOCK *x, PC_TREE *pc_tree,
    PartitionSearchState *part_search_state, uint8_t *partition_boundaries) {
  const AV2_COMMON *const cm = &cpi->common;
  const PARTITION_SPEED_FEATURES *part_sf = &cpi->sf.part_sf;
  const PARTITION_TYPE forced_partition = part_search_state->forced_partition;
  REGION_TYPE cur_region_type = pc_tree->region_type;

  if (part_search_state->forced_partition != PARTITION_INVALID) {
    return;
  }

  {
    static const PARTITION_TYPE horz3[] = { PARTITION_HORZ_3 };
    static const PARTITION_TYPE vert3[] = { PARTITION_VERT_3 };
    prune_partitions_by_structure_orientation(
        x, part_search_state, horz3, vert3, 1, EXT_PART_ANISOTROPY, cpi);
  }

  const int min_prune_level = frame_is_intra_only(cm) ? 2 : 1;

  // On screen content at speed >= 3, prune 3-way partitions when PARTITION_NONE
  // is already a zero-residual skip block, or prune based on source profile
  // variance dominance (only evaluate the dominant direction; prune both on
  // isotropic content).
  if (cpi->is_screen_content_type && cpi->speed >= 3 &&
      part_search_state->forced_partition == PARTITION_INVALID &&
      !x->must_find_valid_partition &&
      (part_search_state->partition_allowed[PARTITION_HORZ_3] ||
       part_search_state->partition_allowed[PARTITION_VERT_3])) {
    if (part_search_state->found_best_partition &&
        pc_tree->partitioning == PARTITION_NONE && pc_tree->skippable) {
      part_search_state->prune_partition[PARTITION_HORZ_3] = true;
      part_search_state->prune_partition[PARTITION_VERT_3] = true;
    }
    const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
    const BLOCK_SIZE bsize = blk_params->bsize;
    const bool is_inside_frame =
        (blk_params->mi_row + mi_size_high[bsize] <= cm->mi_params.mi_rows) &&
        (blk_params->mi_col + mi_size_wide[bsize] <= cm->mi_params.mi_cols);
    if (is_inside_frame && block_size_wide[bsize] >= 16 &&
        block_size_high[bsize] >= 16) {
      if (!part_search_state->src_var_valid) {
        compute_source_profile_variance(cpi, (MACROBLOCK *)x, bsize,
                                        part_search_state);
      }
      const uint64_t var_rows = part_search_state->src_var_rows;
      const uint64_t var_cols = part_search_state->src_var_cols;
      // Require at least 25% directional dominance to evaluate 3-way
      // partitions.
      if (var_rows * 4 <= var_cols * 5) {
        part_search_state->prune_partition[PARTITION_HORZ_3] = true;
      }
      if (var_cols * 4 <= var_rows * 5) {
        part_search_state->prune_partition[PARTITION_VERT_3] = true;
      }
    }
  }

  // Prune horz 3 with speed features
  if (part_search_state->partition_allowed[PARTITION_HORZ_3] &&
      forced_partition != PARTITION_HORZ_3) {
    if (part_sf->prune_ext_part_with_part_none >= min_prune_level &&
        pc_tree->partitioning == PARTITION_NONE) {
      // Prune if the best partition does not split
      part_search_state->prune_partition[PARTITION_HORZ_3] = true;
    }
    if (part_sf->prune_ext_part_with_part_rect >= min_prune_level) {
      // Prune if the best partition is rect but the subtrees did not further
      // split in horz
      if (pc_tree->partitioning == PARTITION_HORZ &&
          pc_tree->horizontal[cur_region_type][0] &&
          pc_tree->horizontal[cur_region_type][1] &&
          !node_uses_horz(pc_tree->horizontal[cur_region_type][0]) &&
          !node_uses_horz(pc_tree->horizontal[cur_region_type][1])) {
        part_search_state->prune_partition[PARTITION_HORZ_3] = true;
      }
      if (pc_tree->partitioning == PARTITION_VERT &&
          pc_tree->vertical[cur_region_type][0] &&
          pc_tree->vertical[cur_region_type][1] &&
          !node_uses_horz(pc_tree->vertical[cur_region_type][0]) &&
          !node_uses_horz(pc_tree->vertical[cur_region_type][1])) {
        part_search_state->prune_partition[PARTITION_HORZ_3] = true;
      }
    }
  }

  if (part_search_state->partition_allowed[PARTITION_VERT_3] &&
      forced_partition != PARTITION_VERT_3) {
    if (part_sf->prune_ext_part_with_part_none >= min_prune_level &&
        pc_tree->partitioning == PARTITION_NONE) {
      // Prune if the best partition does not split
      part_search_state->prune_partition[PARTITION_VERT_3] = true;
    }
    if (part_sf->prune_ext_part_with_part_rect >= min_prune_level) {
      // Prune if the best partition is rect but the subtrees did not further
      // split in vert
      if (pc_tree->partitioning == PARTITION_VERT &&
          pc_tree->vertical[cur_region_type][0] &&
          pc_tree->vertical[cur_region_type][1] &&
          !node_uses_vert(pc_tree->vertical[cur_region_type][0]) &&
          !node_uses_vert(pc_tree->vertical[cur_region_type][1])) {
        part_search_state->prune_partition[PARTITION_VERT_3] = true;
      }
      if (pc_tree->partitioning == PARTITION_HORZ &&
          pc_tree->horizontal[cur_region_type][0] &&
          pc_tree->horizontal[cur_region_type][1] &&
          !node_uses_vert(pc_tree->horizontal[cur_region_type][0]) &&
          !node_uses_vert(pc_tree->horizontal[cur_region_type][1])) {
        part_search_state->prune_partition[PARTITION_VERT_3] = true;
      }
    }
  }

  const bool can_search_horz =
      part_search_state->partition_allowed[PARTITION_HORZ_3] &&
      !part_search_state->prune_partition[PARTITION_HORZ_3];
  const bool can_search_vert =
      part_search_state->partition_allowed[PARTITION_VERT_3] &&
      !part_search_state->prune_partition[PARTITION_VERT_3];
  const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  const int mi_row = blk_params->mi_row, mi_col = blk_params->mi_col,
            bsize = blk_params->bsize;
  if (part_sf->prune_part_h_with_partition_boundary &&
      (can_search_horz || can_search_vert) &&
      part_search_state->found_best_partition) {
    trace_partition_boundary(partition_boundaries, pc_tree, mi_row, mi_col,
                             bsize);
    prune_part_3_with_partition_boundary(
        part_search_state, partition_boundaries, bsize, mi_row, mi_col,
        can_search_horz, can_search_vert,
        part_sf->prune_part_h_with_partition_boundary);
  }
}

// Early termination of SDP for intra blocks in inter frames
static INLINE void early_termination_inter_sdp(const PC_TREE *pc_tree,
                                               unsigned int *total_count,
                                               unsigned int *inter_mode_count) {
  if (pc_tree == NULL) return;

  REGION_TYPE cur_region_type = pc_tree->region_type;
  if (pc_tree->partitioning == PARTITION_NONE) {
    if (pc_tree->none[cur_region_type] == NULL) return;
    const MB_MODE_INFO *const mi = &(pc_tree->none[cur_region_type])->mic;
    if (mi == NULL) return;
    *total_count += 1;
    if (mi->mode >= NEARMV && mi->mode < MB_MODE_COUNT) *inter_mode_count += 1;
  } else {
    int num_sub_parts = 0;
    PC_TREE *const *child_nodes = get_child_pc_trees(
        pc_tree, pc_tree->partitioning, pc_tree->region_type, &num_sub_parts);
    for (int sub_idx = 0; sub_idx < num_sub_parts; ++sub_idx) {
      early_termination_inter_sdp(child_nodes[sub_idx], total_count,
                                  inter_mode_count);
    }
  }
}

// Search SDP for intra blocks in inter frames
static INLINE void search_intra_region_partitioning(
    AV2_COMP *const cpi, ThreadData *td, TileDataEnc *tile_data,
    TokenExtra **tp, RD_STATS *best_rdc, PC_TREE *pc_tree,
    const PARTITION_TREE *ptree_luma, const PARTITION_TREE *template_tree,
    RD_SEARCH_MACROBLOCK_CONTEXT *x_ctx,
    PartitionSearchState *part_search_state, LevelBanksRDO *level_banks,
    SB_MULTI_PASS_MODE multi_pass_mode, int max_recursion_depth,
    PARTITION_TYPE parent_partition) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  const int num_planes = av2_num_planes(cm);
  MACROBLOCKD *const xd = &x->e_mbd;
  assert(pc_tree != NULL);

  // store the current best partitioning
  PARTITION_TYPE cur_best_partitioning = pc_tree->partitioning;

  // Add one encoder fast method for early terminating inter-sdp
  unsigned int total_count = 0;
  unsigned int inter_mode_count = 0;
  early_termination_inter_sdp(pc_tree, &total_count, &inter_mode_count);
  if (cpi->sf.part_sf.inter_sdp_fast_method_level >= 1) {
    // Optimized fast method (enabled at cpu-used >= 1):
    // Check whether there are at least 1 intra coded blocks under this region
    if (total_count - inter_mode_count < 1) return;
    if (inter_mode_count * 2 > total_count) return;
    // if current best partitioning is partition_none, early skip
    if (cur_best_partitioning == PARTITION_NONE) return;
  } else {
    // Original fast method (used at cpu-used == 0):
    // if over 70% of the coded blocks under this region are inter coded blocks,
    // skip the rdo for inter-sdp
    if (total_count * 7 / 10 < inter_mode_count) return;
  }

  pc_tree->region_type = INTRA_REGION;
  pc_tree->partitioning = PARTITION_NONE;

  RD_STATS *sum_rdc = &part_search_state->sum_rdc;
  av2_init_rd_stats(sum_rdc);
  sum_rdc->rate = part_search_state->region_type_cost[pc_tree->region_type];
  sum_rdc->rdcost = RDCOST(x->rdmult, sum_rdc->rate, 0);

  const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  const int mi_row = blk_params->mi_row, mi_col = blk_params->mi_col;
  const BLOCK_SIZE bsize = blk_params->bsize;
  const bool track_ptree_luma =
      is_luma_chroma_share_same_partition(xd->tree_type, ptree_luma, bsize);
  RDO_PICK_SB_ARGS rdo_args = {
    pc_tree,         track_ptree_luma ? ptree_luma : NULL,
    template_tree,   mi_row,
    mi_col,          bsize,
    parent_partition
  };
  bool skippable = true;
#if CONFIG_ML_PART_SPLIT
  int force_prune_flags[MAX_PRUNE_TYPES] = { 0 };
#endif  // CONFIG_ML_PART_SPLIT

  // Encoder RDO for luma, chroma components in intra region.
  for (int i = 0; i < (cm->seq_params.monochrome ? 1 : 2); ++i) {
    xd->tree_type = LUMA_PART + i;
    if (!rd_try_subblock_partition(cpi, td, tile_data, tp, &rdo_args,
                                   &part_search_state->this_rdc, sum_rdc,
                                   *best_rdc, NULL, max_recursion_depth,
                                   multi_pass_mode, &skippable
#if CONFIG_ML_PART_SPLIT
                                   ,
                                   force_prune_flags
#endif
                                   )) {
      av2_invalid_rd_stats(sum_rdc);
      break;
    }
  }
  // reset tree_type to shared_part
  xd->tree_type = SHARED_PART;
  // compare current rd cost with best rd cost
  if (sum_rdc->rdcost < best_rdc->rdcost) {
    update_best_level_banks(level_banks, &x->e_mbd);
    *best_rdc = *sum_rdc;
    part_search_state->found_best_partition = true;
    pc_tree->region_type = INTRA_REGION;
    pc_tree->skippable = skippable;
  } else {
    // set back to the previous stored region_type and partitioning type
    pc_tree->region_type = MIXED_INTER_INTRA_REGION;
    pc_tree->partitioning = cur_best_partitioning;
  }

  av2_restore_context(cm, x, x_ctx, mi_row, mi_col, bsize, num_planes);
  restore_level_banks(&x->e_mbd, level_banks);
}

static AVM_INLINE bool should_prune_ext_part_4way(
    const AV2_COMMON *cm, const PARTITION_SPEED_FEATURES *part_sf,
    const PC_TREE *pc_tree, const PartitionSearchState *part_search_state,
    bool is_vert) {
  const int cur_region_type = pc_tree->region_type;
  const PARTITION_TYPE part = pc_tree->partitioning;
  const PARTITION_TYPE same_rect = is_vert ? PARTITION_VERT : PARTITION_HORZ;
  const PARTITION_TYPE opp_rect = is_vert ? PARTITION_HORZ : PARTITION_VERT;
  const PARTITION_TYPE same_h = is_vert ? PARTITION_VERT_3 : PARTITION_HORZ_3;
  const PARTITION_TYPE opp_h = is_vert ? PARTITION_HORZ_3 : PARTITION_VERT_3;
  bool (*const node_uses_dir)(const PC_TREE *) =
      is_vert ? node_uses_vert : node_uses_horz;
  PC_TREE *const *const same_rect_sub =
      is_vert ? pc_tree->vertical[cur_region_type]
              : pc_tree->horizontal[cur_region_type];
  PC_TREE *const *const opp_rect_sub =
      is_vert ? pc_tree->horizontal[cur_region_type]
              : pc_tree->vertical[cur_region_type];
  PC_TREE *const *const same_h_sub =
      is_vert ? pc_tree->vertical3[cur_region_type]
              : pc_tree->horizontal3[cur_region_type];
  PC_TREE *const *const opp_h_sub = is_vert
                                        ? pc_tree->horizontal3[cur_region_type]
                                        : pc_tree->vertical3[cur_region_type];

  if (part_sf->prune_ext_part_with_part_none && part == PARTITION_NONE) {
    return true;
  }
  if (part_sf->prune_ext_part_with_part_rect) {
    if (part == same_rect && !node_uses_dir(same_rect_sub[0]) &&
        !node_uses_dir(same_rect_sub[1])) {
      return true;
    }
    if (part == opp_rect && !node_uses_dir(opp_rect_sub[0]) &&
        !node_uses_dir(opp_rect_sub[1])) {
      return true;
    }
  }
  if (part_sf->prune_part_4_with_part_3) {
    if (part == same_h && !node_uses_dir(same_h_sub[0]) &&
        !node_uses_dir(same_h_sub[3])) {
      return true;
    }
    if (part == opp_h && !node_uses_dir(opp_h_sub[1]) &&
        !node_uses_dir(opp_h_sub[2])) {
      return true;
    }
  }
  if (part_sf->prune_part_4_horz_or_vert && part == opp_rect &&
      part_search_state->partition_allowed[same_rect] &&
      (!frame_is_intra_only(cm) ||
       (!node_uses_dir(opp_rect_sub[0]) && !node_uses_dir(opp_rect_sub[1])))) {
    return true;
  }
  return false;
}

/*!\brief Pruning logic for PARTITION_HORZ_4A/B and PARTITION_VERT_4A/B based on
 * non-ext and 3 way partitions search results.*/
static AVM_INLINE void prune_ext_partitions_4way(
    AV2_COMP *const cpi, const MACROBLOCK *x, PC_TREE *pc_tree,
    PartitionSearchState *part_search_state) {
  const AV2_COMMON *const cm = &cpi->common;
  const PARTITION_SPEED_FEATURES *part_sf = &cpi->sf.part_sf;
  const PARTITION_TYPE forced_partition = part_search_state->forced_partition;

  {
    static const PARTITION_TYPE horz4[] = { PARTITION_HORZ_4A,
                                            PARTITION_HORZ_4B };
    static const PARTITION_TYPE vert4[] = { PARTITION_VERT_4A,
                                            PARTITION_VERT_4B };
    prune_partitions_by_structure_orientation(
        x, part_search_state, horz4, vert4, 2, EXT_PART_ANISOTROPY, cpi);
  }

  static const PARTITION_TYPE kFourWayParts[2][2] = {
    { PARTITION_HORZ_4A, PARTITION_HORZ_4B },
    { PARTITION_VERT_4A, PARTITION_VERT_4B },
  };
  for (int is_vert = 0; is_vert < 2; ++is_vert) {
    const PARTITION_TYPE p0 = kFourWayParts[is_vert][0];
    const PARTITION_TYPE p1 = kFourWayParts[is_vert][1];
    const bool check_p0 =
        part_search_state->partition_allowed[p0] && forced_partition != p0;
    const bool check_p1 =
        part_search_state->partition_allowed[p1] && forced_partition != p1;
    if ((check_p0 || check_p1) &&
        should_prune_ext_part_4way(cm, part_sf, pc_tree, part_search_state,
                                   is_vert)) {
      if (check_p0) part_search_state->prune_partition[p0] = true;
      if (check_p1) part_search_state->prune_partition[p1] = true;
    }
  }
}

/*!\brief Performs rdopt on extended partitions */
static void search_extended_partition(
    AV2_COMP *const cpi, ThreadData *td, TileDataEnc *tile_data,
    TokenExtra **tp, RD_STATS *best_rdc, PC_TREE *pc_tree,
    const PARTITION_TREE *ptree_luma, const PARTITION_TREE *template_tree,
    RD_SEARCH_MACROBLOCK_CONTEXT *x_ctx, PartitionSearchState *search_state,
    LevelBanksRDO *level_banks, SB_MULTI_PASS_MODE multi_pass_mode,
    int max_recursion_depth, PARTITION_TYPE partition_type) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  const int num_planes = av2_num_planes(cm);
  MACROBLOCKD *const xd = &x->e_mbd;
  const int ss_x = xd->plane[AVM_PLANE_U].subsampling_x;
  const int ss_y = xd->plane[AVM_PLANE_U].subsampling_y;
  const PartitionBlkParams *blk_params = &search_state->part_blk_params;
  const int mi_row = blk_params->mi_row, mi_col = blk_params->mi_col;
  const BLOCK_SIZE bsize = blk_params->bsize;

  assert(partition_type >= PARTITION_HORZ_3 &&
         partition_type <= PARTITION_VERT_4B);

  if (is_part_pruned_by_forced_partition(search_state, partition_type)) return;
  if (search_state->terminate_partition_search) return;
  if (!is_partition_valid(bsize, partition_type)) return;
  if (!search_state->partition_allowed[partition_type] ||
      search_state->prune_partition[partition_type])
    return;

  const RECT_PART_TYPE rect_type = get_rect_part_type(partition_type);
  const bool is_h_partition =
      partition_type == PARTITION_HORZ_3 || partition_type == PARTITION_VERT_3;
  if (rect_type == HORZ) {
    if (!blk_params->has_rows) return;
    if (!(search_state->do_rectangular_split ||
          av2_active_h_edge(cpi, mi_row, blk_params->mi_step_h)))
      return;
    if (is_h_partition) {
      if (mi_col + (mi_size_wide[bsize] >> 1) >= cm->mi_params.mi_cols) return;
    }
  } else {
    if (!blk_params->has_cols) return;
    if (!(search_state->do_rectangular_split ||
          av2_active_v_edge(cpi, mi_col, blk_params->mi_step_w)))
      return;
    if (is_h_partition) {
      if (mi_row + (mi_size_high[bsize] >> 1) >= cm->mi_params.mi_rows) return;
    }
  }

  const int part_rate = search_state->partition_cost[partition_type];
  if (part_rate == INT_MAX ||
      RDCOST(x->rdmult, part_rate, 0) >= best_rdc->rdcost) {
    return;
  }
#if CONFIG_COLLECT_PARTITION_STATS
  PartitionTimingStats *part_timing_stats = &search_state->part_timing_stats;
  start_partition_block_timer(part_timing_stats, partition_type);
#endif  // CONFIG_COLLECT_PARTITION_STATS
  RD_STATS sum_rdc;
  av2_init_rd_stats(&sum_rdc);
  sum_rdc.rate = search_state->partition_cost[partition_type];
  if (pc_tree->region_type == MIXED_INTER_INTRA_REGION && pc_tree->parent &&
      is_extended_sdp_allowed(cpi->common.seq_params.enable_extended_sdp,
                              pc_tree->parent->block_size,
                              pc_tree->parent->partitioning) &&
      is_bsize_allowed_for_extended_sdp(bsize, partition_type))
    sum_rdc.rate += search_state->region_type_cost[MIXED_INTER_INTRA_REGION];
  sum_rdc.rdcost = RDCOST(x->rdmult, sum_rdc.rate, 0);

  int num_sub_parts = 0;
  PC_TREE **child_nodes = (PC_TREE **)get_child_pc_trees(
      pc_tree, partition_type, pc_tree->region_type, &num_sub_parts);
  assert(num_sub_parts == 4);

  int mi_rows[4], mi_cols[4];
  BLOCK_SIZE subblock_sizes[4];
  get_partition_subblock_layout(partition_type, bsize, mi_row, mi_col,
                                subblock_sizes, mi_rows, mi_cols);

  const bool is_cfl_allowed_for_this_chroma_partition =
      is_cfl_allowed_for_sdp(cm, xd, ptree_luma, partition_type, bsize);
  for (int sub_idx = 0; sub_idx < num_sub_parts; ++sub_idx) {
    if (child_nodes[sub_idx]) {
      av2_free_pc_tree_recursive(child_nodes[sub_idx], num_planes, 0, 0);
      child_nodes[sub_idx] = NULL;
    }
    child_nodes[sub_idx] = av2_alloc_pc_tree_node(
        xd->tree_type, mi_rows[sub_idx], mi_cols[sub_idx], cm->sb_size,
        subblock_sizes[sub_idx], pc_tree, partition_type, sub_idx,
        sub_idx == (num_sub_parts - 1), ss_x, ss_y);

    child_nodes[sub_idx]->is_cfl_allowed_for_this_chroma =
        pc_tree->is_cfl_allowed_for_this_chroma |
        is_cfl_allowed_for_this_chroma_partition;
  }

  const bool track_ptree_luma =
      is_luma_chroma_share_same_partition(xd->tree_type, ptree_luma, bsize);
#if CONFIG_ML_PART_SPLIT
  int force_prune_flags[MAX_PRUNE_TYPES] = { 0 };
#endif  // CONFIG_ML_PART_SPLIT
  bool skippable = true;
  for (int sub_idx = 0; sub_idx < num_sub_parts; ++sub_idx) {
    const int this_mi_row = mi_rows[sub_idx];
    const int this_mi_col = mi_cols[sub_idx];

    if (sub_idx > 0 && (this_mi_row >= cm->mi_params.mi_rows ||
                        this_mi_col >= cm->mi_params.mi_cols)) {
      av2_mark_block_as_pseudo_coded(xd, this_mi_row, this_mi_col,
                                     subblock_sizes[sub_idx], cm->sb_size);
      continue;
    }

    RDO_PICK_SB_ARGS rdo_args = {
      child_nodes[sub_idx],
      track_ptree_luma ? get_partition_subtree_const(ptree_luma, sub_idx)
                       : NULL,
      (template_tree && template_tree->partition == partition_type)
          ? get_partition_subtree_const(template_tree, sub_idx)
          : NULL,
      this_mi_row,
      this_mi_col,
      subblock_sizes[sub_idx],
      partition_type
    };
    if (!rd_try_subblock_partition(cpi, td, tile_data, tp, &rdo_args,
                                   &search_state->this_rdc, &sum_rdc, *best_rdc,
                                   NULL, max_recursion_depth, multi_pass_mode,
                                   &skippable
#if CONFIG_ML_PART_SPLIT
                                   ,
                                   force_prune_flags
#endif
                                   )) {
      av2_invalid_rd_stats(&sum_rdc);
      break;
    }
    if (cpi->sf.part_sf.ext_part_h_subblock_rd_early_term && is_h_partition &&
        !x->must_find_valid_partition && best_rdc->rdcost < INT64_MAX / 16) {
      av2_rd_cost_update(x->rdmult, &sum_rdc);
      if ((sub_idx == 0 && sum_rdc.rdcost > (best_rdc->rdcost * 13) >> 4) ||
          (sub_idx == 1 && sum_rdc.rdcost > (best_rdc->rdcost * 7) >> 3) ||
          (sub_idx == 2 && sum_rdc.rdcost > (best_rdc->rdcost * 31) >> 5)) {
        av2_invalid_rd_stats(&sum_rdc);
        break;
      }
    }
  }

  av2_rd_cost_update(x->rdmult, &sum_rdc);
  if (sum_rdc.rdcost < best_rdc->rdcost) {
    update_best_level_banks(level_banks, &x->e_mbd);
    *best_rdc = sum_rdc;
    search_state->found_best_partition = true;
    pc_tree->partitioning = partition_type;
    pc_tree->skippable = skippable;
  }
#if CONFIG_COLLECT_PARTITION_STATS
  end_partition_block_timer(part_timing_stats, partition_type, sum_rdc.rdcost);
#endif  // CONFIG_COLLECT_PARTITION_STATS
  av2_restore_context(cm, x, x_ctx, mi_row, mi_col, bsize, num_planes);
  restore_level_banks(&x->e_mbd, level_banks);
}

static AVM_INLINE bool try_none_after_rect(
    const MACROBLOCKD *xd, const CommonModeInfoParams *mi_params,
    BLOCK_SIZE bsize, int mi_row, int mi_col) {
  if (!is_partition_point(bsize)) {
    return false;
  }
  const int tree_idx = av2_get_sdp_idx(xd->tree_type);
  // This speed feature is not applicable if either the above or left block is
  // unavailable.
  if (tree_idx == 0 && !(xd->up_available && xd->left_available)) {
    return false;
  }
  if (tree_idx == 1 &&
      !(xd->chroma_up_available && xd->chroma_left_available)) {
    return false;
  }
  // Scan for the maximum and minimum dimension of the above and left blocks.
  const int mi_stride = xd->mi_stride;
  int min_left_dim_log2 = INT_MAX, min_above_dim_log2 = INT_MAX;
  int max_left_dim_log2 = 0, max_above_dim_log2 = 0;
  const int mi_height =
      AVMMIN(mi_size_high[bsize], mi_params->mi_rows - mi_row);
  const int mi_width = AVMMIN(mi_size_wide[bsize], mi_params->mi_cols - mi_col);
  for (int row = 0; row < mi_height;) {
    const MB_MODE_INFO *mi = xd->mi[row * mi_stride - 1];
    const BLOCK_SIZE left_bsize = mi->sb_type[tree_idx];

    min_left_dim_log2 =
        AVMMIN(min_left_dim_log2, mi_size_high_log2[left_bsize]);
    max_left_dim_log2 =
        AVMMAX(max_left_dim_log2, mi_size_high_log2[left_bsize]);
    const int row_step =
        tree_idx == 0
            ? mi_size_high[left_bsize] - AVMMAX(mi_row - mi->mi_row_start, 0)
            : mi_size_high[left_bsize] -
                  AVMMAX(mi_row - mi->chroma_mi_row_start, 0);
    row += row_step;
    assert(row_step > 0);
  }
  for (int col = 0; col < mi_width;) {
    const MB_MODE_INFO *mi = xd->mi[-1 * mi_stride + col];
    const BLOCK_SIZE above_bsize = mi->sb_type[tree_idx];

    min_above_dim_log2 =
        AVMMIN(min_above_dim_log2, mi_size_wide_log2[above_bsize]);
    max_above_dim_log2 =
        AVMMAX(max_above_dim_log2, mi_size_wide_log2[above_bsize]);
    const int col_step =
        tree_idx == 0
            ? mi_size_wide[above_bsize] - AVMMAX(mi_col - mi->mi_col_start, 0)
            : mi_size_wide[above_bsize] -
                  AVMMAX(mi_col - mi->chroma_mi_col_start, 0);
    col += col_step;
    assert(col_step > 0);
  }
  // Delay the search for partition none if the above width and left height
  // are not bigger than the current block dimension AND at least one of the
  // dimensions if smaller than the current block by a factor of 4.
  if ((mi_size_high_log2[bsize] > max_left_dim_log2 + 1 &&
       mi_size_wide_log2[bsize] >= min_above_dim_log2) ||
      (mi_size_wide_log2[bsize] > max_above_dim_log2 + 1 &&
       mi_size_high_log2[bsize] >= min_left_dim_log2)) {
    return true;
  }
  return false;
}

/*!\brief Prune partition none based on split, rect results */
static AVM_INLINE void prune_none_after_rect(
    PartitionSearchState *part_search_state, const PC_TREE *pc_tree) {
  if (!part_search_state->found_best_partition) return;

  const PARTITION_TYPE cur_best_partition = pc_tree->partitioning;
  PC_TREE *const *tree = NULL;
  int num_sub_parts = 0;
  if (cur_best_partition == PARTITION_SPLIT ||
      cur_best_partition == PARTITION_HORZ ||
      cur_best_partition == PARTITION_VERT) {
    tree = get_child_pc_trees(pc_tree, cur_best_partition, pc_tree->region_type,
                              &num_sub_parts);
  } else {
    assert(0 &&
           "Unexpected best partition type in prune_none_with_rect_results.");
  }
  // Give up on PARTITION_NONE if either of the subtrees decided to split
  // further.
  for (int idx = 0; idx < num_sub_parts && tree[idx]; ++idx) {
    part_search_state->prune_partition[PARTITION_NONE] |=
        tree[idx]->partitioning != PARTITION_NONE;
  }
}

/*!\brief Prune partitions based on split and none search results */
static void prune_partitions_after_split(
    const AV2_COMP *const cpi, const MACROBLOCK *const x,
    const PC_TREE *pc_tree, PartitionSearchState *part_search_state,
    int64_t part_none_rd, int64_t part_split_rd) {
  const AV2_COMMON *const cm = &cpi->common;
  const int level = cpi->sf.part_sf.prune_rect_with_split_depth;
  const PartitionBlkParams *blk_params = &part_search_state->part_blk_params;
  if (level && !frame_is_intra_only(cm) &&
      part_search_state->forced_partition == PARTITION_INVALID &&
      pc_tree->split[pc_tree->region_type][0] &&
      pc_tree->split[pc_tree->region_type][1] &&
      pc_tree->split[pc_tree->region_type][2] &&
      pc_tree->split[pc_tree->region_type][3]) {
    const int d0 =
        get_partition_depth(pc_tree->split[pc_tree->region_type][0], 0);
    const int d1 =
        get_partition_depth(pc_tree->split[pc_tree->region_type][1], 0);
    const int d2 =
        get_partition_depth(pc_tree->split[pc_tree->region_type][2], 0);
    const int d3 =
        get_partition_depth(pc_tree->split[pc_tree->region_type][3], 0);
    const int top_min = AVMMIN(d0, d1);
    const int bot_min = AVMMIN(d2, d3);
    const int top_max = AVMMAX(d0, d1);
    const int bot_max = AVMMAX(d2, d3);
    const int left_min = AVMMIN(d0, d2);
    const int right_min = AVMMIN(d1, d3);
    const int left_max = AVMMAX(d0, d2);
    const int right_max = AVMMAX(d1, d3);
    const int min_depth = AVMMIN(top_min, bot_min);
    const int max_depth = AVMMAX(top_max, bot_max);
    const int sum_depth = d0 + d1 + d2 + d3;
    const BLOCK_SIZE bsize = part_search_state->part_blk_params.bsize;

    if (min_depth > 4) {
      part_search_state->prune_partition[PARTITION_HORZ] = true;
      part_search_state->prune_partition[PARTITION_VERT] = true;
    } else if (level >= 2 && !x->must_find_valid_partition &&
               blk_params->has_rows && blk_params->has_cols &&
               is_square_split_eligible(bsize, cm->sb_size)) {
      if (max_depth == 0) {
        if (part_none_rd < INT64_MAX && part_split_rd < INT64_MAX) {
          // The 1/64 margin is subtracted from part_split_rd instead of added
          // to part_none_rd, so the comparison cannot overflow.
          const bool prune_unsplit_rect =
              (level == 2 && bsize != BLOCK_256X256)
                  ? (part_none_rd < part_split_rd - (part_none_rd >> 6))
                  : (part_none_rd <= part_split_rd);
          if (prune_unsplit_rect) {
            part_search_state->prune_partition[PARTITION_HORZ] = true;
            part_search_state->prune_partition[PARTITION_VERT] = true;
          }
        }
      } else {
        bool prune_horz = false;
        bool prune_vert = false;
        if (level == 2) {
          prune_horz = (top_max >= 1 && bot_max >= 1) &&
                       (bsize == BLOCK_256X256 || sum_depth >= 3 ||
                        (top_min >= 1 && bot_min >= 1));
          prune_vert = (left_max >= 1 && right_max >= 1) &&
                       (bsize == BLOCK_256X256 || sum_depth >= 3 ||
                        (left_min >= 1 && right_min >= 1));
        } else if (level == 3) {
          prune_horz = (top_max >= 1 && bot_max >= 1) ||
                       (bsize == BLOCK_256X256 && sum_depth >= 2) ||
                       (AVMMAX(top_max, bot_max) >= 2 && sum_depth >= 3);
          prune_vert = (left_max >= 1 && right_max >= 1) ||
                       (bsize == BLOCK_256X256 && sum_depth >= 2) ||
                       (AVMMAX(left_max, right_max) >= 2 && sum_depth >= 3);
        } else {
          prune_horz = (top_max >= 1 && bot_max >= 1) ||
                       (bsize == BLOCK_256X256 && sum_depth >= 2) ||
                       (sum_depth >= 2 && AVMMAX(top_max, bot_max) >= 2) ||
                       (sum_depth >= 3);
          prune_vert = (left_max >= 1 && right_max >= 1) ||
                       (bsize == BLOCK_256X256 && sum_depth >= 2) ||
                       (sum_depth >= 2 && AVMMAX(left_max, right_max) >= 2) ||
                       (sum_depth >= 3);
        }
        part_search_state->prune_partition[PARTITION_HORZ] |= prune_horz;
        part_search_state->prune_partition[PARTITION_VERT] |= prune_vert;
      }
    }
  }
}

/*!\brief Prune next uneven 4 way partitions based on search results of current
 * / past uneven 4 way partitions. */
static AVM_INLINE void prune_4way_partitions_based_on_4way_search(
    const PARTITION_SPEED_FEATURES *const part_sf, const PC_TREE *const pc_tree,
    PartitionSearchState *const part_search_state,
    PARTITION_TYPE partition_type) {
  if (partition_type == PARTITION_HORZ_4A) {
    if (part_sf->prune_part_4b_with_part_4a) {
      if (part_search_state->partition_allowed[PARTITION_HORZ_4A] &&
          !part_search_state->prune_partition[PARTITION_HORZ_4A] &&
          part_search_state->found_best_partition &&
          pc_tree->partitioning != PARTITION_HORZ_4A) {
        part_search_state->prune_partition[PARTITION_HORZ_4B] = true;
      }
    }
  } else if (partition_type == PARTITION_VERT_4A) {
    if (part_sf->prune_part_4b_with_part_4a) {
      if (part_search_state->partition_allowed[PARTITION_VERT_4A] &&
          !part_search_state->prune_partition[PARTITION_VERT_4A] &&
          part_search_state->found_best_partition &&
          pc_tree->partitioning != PARTITION_VERT_4A) {
        part_search_state->prune_partition[PARTITION_VERT_4B] = true;
      }
    }
  }
}

static AVM_INLINE void set_sms_tree_partitioning(
    SIMPLE_MOTION_DATA_TREE *sms_tree, PARTITION_TYPE partition) {
  if (sms_tree != NULL) sms_tree->partitioning = partition;
}

static AVM_INLINE bool is_intra_child_of_mixed_region(const PC_TREE *pc_tree) {
  return pc_tree->parent && pc_tree->region_type == INTRA_REGION &&
         pc_tree->parent->region_type == MIXED_INTER_INTRA_REGION;
}

static AVM_INLINE void unlock_wet_pass_h_partitions(
    AV2_COMP *const cpi, const TileInfo *const tile_info, MACROBLOCK *const x,
    PC_TREE *pc_tree, const PARTITION_TREE *ptree_luma,
    const PARTITION_TREE *template_tree,
    PartitionSearchState *part_search_state, SB_MULTI_PASS_MODE multi_pass_mode,
    int mi_row, int mi_col, BLOCK_SIZE bsize) {
  const AV2_COMMON *const cm = &cpi->common;
  const MACROBLOCKD *const xd = &x->e_mbd;
  if (multi_pass_mode != SB_WET_PASS || frame_is_intra_only(cm) ||
      cpi->sf.part_sf.two_pass_partition_search != TWO_PASS_PART_FAST) {
    return;
  }
  if (x->must_find_valid_partition ||
      !part_search_state->found_best_partition || !template_tree ||
      template_tree->partition == PARTITION_INVALID) {
    return;
  }
  const PARTITION_TYPE dry_part = part_search_state->forced_partition;
  if (dry_part != PARTITION_HORZ && dry_part != PARTITION_VERT &&
      dry_part != PARTITION_SPLIT) {
    return;
  }
  if (!is_bsize_geq(x->sb_enc.max_partition_size, bsize)) {
    return;
  }
  const bool can_search_h =
      (part_search_state->partition_allowed[PARTITION_HORZ_3] &&
       !part_search_state->prune_partition[PARTITION_HORZ_3]) ||
      (part_search_state->partition_allowed[PARTITION_VERT_3] &&
       !part_search_state->prune_partition[PARTITION_VERT_3]);
  if (!can_search_h ||
      av2_get_normative_forced_partition_type(
          &cm->mi_params, xd->tree_type, cm->seq_params.subsampling_x,
          cm->seq_params.subsampling_y, mi_row, mi_col, bsize,
          ptree_luma) != PARTITION_INVALID) {
    return;
  }
  av2_set_offsets_without_segment_id(cpi, tile_info, x, mi_row, mi_col, bsize,
                                     &pc_tree->chroma_ref_info);
  part_search_state->forced_partition = PARTITION_INVALID;
  for (PARTITION_TYPE p = PARTITION_HORZ_4A; p <= PARTITION_VERT_4B; ++p) {
    part_search_state->prune_partition[p] = true;
  }
  if (dry_part == PARTITION_HORZ) {
    part_search_state->prune_partition[PARTITION_VERT_3] = true;
  } else if (dry_part == PARTITION_VERT) {
    part_search_state->prune_partition[PARTITION_HORZ_3] = true;
  }
}

static AVM_INLINE int get_ext_partitions_recur_depth(
    const PARTITION_SPEED_FEATURES *const part_sf, BLOCK_SIZE bsize,
    int max_recursion_depth, bool uneven_4way) {
  const uint16_t bw = block_size_wide[bsize];
  const uint16_t bh = block_size_high[bsize];
  const int level = part_sf->ext_recur_depth_level;
  int recur_depth_val;

  if (level == 0) {
    recur_depth_val = INT_MAX;
  } else if (level == 1) {
    recur_depth_val = (bw * bh) > 1024 ? 2 : INT_MAX;
  } else {
    assert(level == 2);
    recur_depth_val = 1;
  }
  if (uneven_4way && part_sf->uneven_4way_recur_depth_level &&
      (bw < 64 || bh < 64)) {
    recur_depth_val = 1;
  }

  return AVMMIN(max_recursion_depth - 1, recur_depth_val);
}

#if CONFIG_ML_PART_SPLIT

/*!\brief Applies the partition pruning forced by the parent block. */
static AVM_INLINE void apply_force_prune_flags(
    const int force_prune_flags[MAX_PRUNE_TYPES], bool *prune_partition) {
  prune_partition[PARTITION_NONE] |= force_prune_flags[PRUNE_OTHER];
  prune_partition[PARTITION_HORZ_3] |= force_prune_flags[PRUNE_OTHER];
  prune_partition[PARTITION_VERT_3] |= force_prune_flags[PRUNE_OTHER];
  prune_partition[PARTITION_HORZ_4A] |= force_prune_flags[PRUNE_OTHER];
  prune_partition[PARTITION_VERT_4A] |= force_prune_flags[PRUNE_OTHER];
  prune_partition[PARTITION_HORZ_4B] |= force_prune_flags[PRUNE_OTHER];
  prune_partition[PARTITION_VERT_4B] |= force_prune_flags[PRUNE_OTHER];
  prune_partition[PARTITION_HORZ] |= force_prune_flags[PRUNE_HORZ];
  prune_partition[PARTITION_VERT] |= force_prune_flags[PRUNE_VERT];
}

static void prune_partitions_using_ml_results(
    AV2_COMP *const cpi, ThreadData *td, TileDataEnc *tile_data, int mi_row,
    int mi_col, BLOCK_SIZE bsize, PartitionSearchState *part_search_state,
    int search_none_after_rect, const int force_prune_flags[MAX_PRUNE_TYPES],
    int next_force_prune_flags[NUM_RECT_PARTS][MAX_PRUNE_TYPES]) {
  const AV2_COMMON *const cm = &cpi->common;
  MACROBLOCK *const x = &td->mb;
  TileInfo *const tile_info = &tile_data->tile_info;
  bool *prune_partition = part_search_state->prune_partition;

  // Don't want to run ML in the second stage of the forced split. Want the
  // force split to carry out without interference.
  // Note1: might still be some interference during prune split.
  // Note2: prune split doesn't mean prune both splits on l2, it means
  //        prune either one or both.
  if (!force_prune_flags[PRUNE_OTHER]) {
    bool prune_list[2];
    int ml_result =
        av2_ml_part_split_infer(cpi, x, mi_row, mi_col, bsize, tile_info, td,
                                search_none_after_rect, prune_list);
    if (ml_result == ML_PART_FORCE_NONE || ml_result == ML_PART_FORCE_SPLIT) {
      prune_partition[PARTITION_HORZ_3] = true;
      prune_partition[PARTITION_VERT_3] = true;
      prune_partition[PARTITION_HORZ_4A] = true;
      prune_partition[PARTITION_VERT_4A] = true;
      prune_partition[PARTITION_HORZ_4B] = true;
      prune_partition[PARTITION_VERT_4B] = true;
    }
    if (ml_result == ML_PART_FORCE_NONE) {
      prune_partition[PARTITION_VERT] = true;
      prune_partition[PARTITION_HORZ] = true;
    } else if (ml_result == ML_PART_FORCE_SPLIT) {
      prune_partition[PARTITION_NONE] = true;
      if (is_square_split_eligible(bsize, cm->sb_size)) {
        prune_partition[PARTITION_VERT] = true;
        prune_partition[PARTITION_HORZ] = true;
      } else {
        next_force_prune_flags[HORZ][PRUNE_OTHER] = true;
        next_force_prune_flags[VERT][PRUNE_OTHER] = true;
        next_force_prune_flags[HORZ][PRUNE_HORZ] = true;
        next_force_prune_flags[VERT][PRUNE_VERT] = true;
      }
    } else {
      if (prune_list[PT_NONE]) {
        prune_partition[PARTITION_NONE] = true;
      }
      if (prune_list[PT_SPLIT]) {
        if (is_square_split_eligible(bsize, cm->sb_size)) {
          prune_partition[PARTITION_SPLIT] = true;
        } else {
          next_force_prune_flags[HORZ][PRUNE_VERT] = true;
          next_force_prune_flags[VERT][PRUNE_HORZ] = true;
        }
      }
    }
  }
  const bool intra_two_pass =
      frame_is_intra_only(cm) && av2_two_pass_part_enabled(&cpi->sf.part_sf);
  if (intra_two_pass && part_search_state->partition_allowed[PARTITION_NONE] &&
      prune_partition[PARTITION_NONE]) {
    const bool any_split_viable =
        (part_search_state->partition_allowed[PARTITION_SPLIT] &&
         !prune_partition[PARTITION_SPLIT]) ||
        (part_search_state->partition_allowed[PARTITION_HORZ] &&
         !prune_partition[PARTITION_HORZ]) ||
        (part_search_state->partition_allowed[PARTITION_VERT] &&
         !prune_partition[PARTITION_VERT]);
    if (!any_split_viable) {
      prune_partition[PARTITION_NONE] = false;
    }
  }
}
#endif  // CONFIG_ML_PART_SPLIT

// Returns true if `counterpart_block` can be reused for `pc_tree` without
// re-running partition search:
//   - Both nodes must have the same `region_type`.
//   - In inter frames, INTRA_REGION subtrees depend on the SDP luma partition
//     and are not reused across different luma partition trials.
//   - For CHROMA_PART in intra frames, chroma is only reused when non-SDP; in
//     inter frames, CHROMA_PART can be reused when both `pc_tree` and its
//     parent are index-0 sub-blocks (`Q00`) sharing identical top-left context.
static AVM_INLINE bool can_reuse_counterpart_block(
    const AV2_COMMON *cm, const PC_TREE *pc_tree,
    const PC_TREE *counterpart_block, TREE_TYPE tree_type) {
  if (!counterpart_block ||
      pc_tree->region_type != counterpart_block->region_type) {
    return false;
  }
  if (pc_tree->region_type == INTRA_REGION && !frame_is_intra_only(cm)) {
    return false;
  }
  if (tree_type == CHROMA_PART) {
    return !frame_is_intra_only(cm) && pc_tree->index == 0 &&
           (!pc_tree->parent || pc_tree->parent->index == 0);
  }
  return true;
}

// Wet pass of the fast two-pass search: the dry-pass template forces the
// partition of the parent blocks, so a block that ends with no valid
// partition fails the whole superblock, which is then searched again with the
// pruning off. The failure is certain when PARTITION_NONE is never searched,
// PARTITION_SPLIT found nothing, no extended partition is allowed and the
// pruners removed both rectangular types. Keep the allowed rectangular types
// in that case.
static AVM_INLINE void keep_rect_candidates_in_wet_pass(
    const AV2_COMMON *cm, const MACROBLOCK *x,
    PartitionSearchState *part_search_state) {
  if (!x->two_pass.may_consume_dry_pass_info || frame_is_intra_only(cm)) return;
  if (part_search_state->found_best_partition ||
      part_search_state->terminate_partition_search ||
      part_search_state->forced_partition != PARTITION_INVALID ||
      (part_search_state->partition_allowed[PARTITION_NONE] &&
       !part_search_state->prune_partition[PARTITION_NONE])) {
    return;
  }
  for (PARTITION_TYPE p = PARTITION_HORZ; p <= PARTITION_VERT_4B; ++p) {
    if (part_search_state->partition_allowed[p] &&
        !part_search_state->prune_partition[p]) {
      return;
    }
  }
  part_search_state->prune_partition[PARTITION_HORZ] = false;
  part_search_state->prune_partition[PARTITION_VERT] = false;
}

// Returns true if the revisit check applies to this block. The same block
// (position, size and region type) can be reached from different parent
// partitions in one superblock pass. The rd bound of each search is kept in
// the SimpleMotionData entry of the block. Blocks that must find a valid
// partition, or that use a template or an implied partition, keep the full
// search.
static AVM_INLINE bool use_revisit_check(const AV2_COMP *cpi,
                                         const MACROBLOCK *x,
                                         const PC_TREE *pc_tree,
                                         const PARTITION_TREE *template_tree,
                                         int mi_row, int mi_col,
                                         BLOCK_SIZE bsize) {
  const AV2_COMMON *const cm = &cpi->common;
  return cpi->sf.part_sf.skip_revisit_by_rd_bound && !frame_is_intra_only(cm) &&
         bsize != cm->sb_size && x->e_mbd.tree_type == SHARED_PART &&
         pc_tree->region_type == MIXED_INTER_INTRA_REGION &&
         !x->must_find_valid_partition &&
         (!template_tree || template_tree->partition == PARTITION_INVALID) &&
         bru_is_sb_active(cm, mi_col, mi_row) &&
         !is_partition_implied_at_boundary(&cm->mi_params, mi_row, mi_col,
                                           bsize, NULL);
}

// Updates the rd bound of the block after its search. If a valid partition
// was found, the bound is the best rd cost across all successful searches.
// Otherwise, if no search has succeeded yet, the block cannot fit in
// rd_budget and the bound is the largest failing budget.
static AVM_INLINE void update_prev_rd_bound(SimpleMotionData *sms_data,
                                            bool found, int64_t best_rd,
                                            int64_t rd_budget) {
  if (found) {
    sms_data->prev_rd_bound = sms_data->prev_rd_bound_is_found
                                  ? AVMMIN(best_rd, sms_data->prev_rd_bound)
                                  : best_rd;
    sms_data->prev_rd_bound_is_found = true;
  } else if (!sms_data->has_prev_rd_bound) {
    sms_data->prev_rd_bound = rd_budget;
  } else if (!sms_data->prev_rd_bound_is_found) {
    sms_data->prev_rd_bound = AVMMAX(sms_data->prev_rd_bound, rd_budget);
  }
  sms_data->has_prev_rd_bound = true;
}

// Index of the 256x256 superblock at (mi_row, mi_col) in sb256_none_prev and
// sb256_none_cur.
static AVM_INLINE int get_sb256_map_idx(const AV2_COMP *cpi, int mi_row,
                                        int mi_col) {
  const int row = mi_row >> mi_size_high_log2[BLOCK_256X256];
  const int col = mi_col >> mi_size_wide_log2[BLOCK_256X256];
  assert(row < cpi->sb256_map_rows && col < cpi->sb256_map_stride);
  return row * cpi->sb256_map_stride + col;
}

/*!\brief AV2 block partition search (full search).
 *
 * \ingroup partition_search
 * \callgraph
 * Searches for the best partition pattern for a block based on the
 * rate-distortion cost, and returns a bool value to indicate whether a valid
 * partition pattern is found. The partition can recursively go down to the
 * smallest block size.
 *
 * \param[in]     cpi                 Top-level encoder structure
 * \param[in]     td                  Pointer to thread data
 * \param[in]     tile_data           Pointer to struct holding adaptive
 *                                    data/contexts/models for the tile during
 *                                    encoding
 * \param[in,out] tp                  Pointer to the starting token
 * \param[in]     mi_row              Row coordinate of the block in a step
 *                                    size of MI_SIZE
 * \param[in]     mi_col              Column coordinate of the block in a
 *                                    step size of MI_SIZE
 * \param[in]     bsize               Current block size
 * \param[in]     parent_partition    Partition of the parent block
 * \param[in,out] rd_cost             Pointer to the final rd cost of the
 *                                    block
 * \param[in]     best_rdc            Upper bound of rd cost of a valid
 *                                    partition
 * \param[in,out] pc_tree             Pointer to the PC_TREE node storing the
 *                                    picked partitions and mode info for the
 *                                    current block
 * \param[in]     ptree_luma          Pointer to the luma partition tree so
 *                                    that the encoder can estimate the
 *                                    partition type for chroma.
 * \param[in]     template_tree       A partial tree that contains the
 *                                    partition structure to be used as a
 *                                    template.
 * \param[in]     max_recursion_depth The maximum level of recursion allowed
 * \param[in]     sms_tree            Pointer to struct holding simple motion
 *                                    search data for the current block
 * \param[in,out] none_rd             Pointer to the rd cost in the case of
 *                                    not splitting the current block
 * \param[in]     multi_pass_mode     SB_SINGLE_PASS/SB_DRY_PASS/SB_WET_PASS
 * \param[in]     force_prune_flags   Partition pruning forced by the parent
 *                                    block, from its ML results or from
 *                                    prune_rect_with_split_depth
 *                                    [Only if CONFIG_ML_PART_SPLIT is
 *                                    defined].
 *
 * \return A bool value is returned indicating if a valid partition is found.
 * The pc_tree struct is modified to store the picked partition and modes. The
 * rd_cost struct is also updated with the RD stats corresponding to the best
 * partition found.
 */
bool av2_rd_pick_partition(
    AV2_COMP *const cpi, ThreadData *td, TileDataEnc *tile_data,
    TokenExtra **tp, const int mi_row, const int mi_col, const BLOCK_SIZE bsize,
    const PARTITION_TYPE parent_partition, RD_STATS *rd_cost, RD_STATS best_rdc,
    PC_TREE *pc_tree, const PARTITION_TREE *ptree_luma,
    const PARTITION_TREE *template_tree, const int max_recursion_depth,
    SIMPLE_MOTION_DATA_TREE *sms_tree, int64_t *none_rd,
    const SB_MULTI_PASS_MODE multi_pass_mode
#if CONFIG_ML_PART_SPLIT
    ,
    int force_prune_flags[MAX_PRUNE_TYPES]
#endif  // CONFIG_ML_PART_SPLIT
) {
  const AV2_COMMON *const cm = &cpi->common;
  const int num_planes = av2_num_planes(cm);
  TileInfo *const tile_info = &tile_data->tile_info;
  MACROBLOCK *const x = &td->mb;
  MACROBLOCKD *const xd = &x->e_mbd;
  RD_SEARCH_MACROBLOCK_CONTEXT x_ctx;
  const TokenExtra *const tp_orig = *tp;
  PartitionSearchState part_search_state;

  (void)tp_orig;
  assert(pc_tree != NULL);
  assert(bsize < BLOCK_SIZES_ALL);

  if (frame_is_intra_only(cm)) pc_tree->region_type = INTRA_REGION;
  if (bsize == cm->sb_size)
    pc_tree->is_cfl_allowed_for_this_chroma = CFL_DISALLOWED_FOR_CHROMA;

  int eff_max_recursion_depth = max_recursion_depth;
  // Cap the wet-pass re-split at ~8x8 (short-side driven). Without a cap it
  // recovers a bit of quality but gives back most of the speedup. This only
  // triggers on TWO_PASS_PART_FAST: set_min_none_to_invalid() marks a node
  // invalid either because it is below the 32x32 trust threshold (short side
  // < 32, so the test below fails) or because the fast level re-opened an
  // unsplit block.
  if (template_tree && template_tree->partition == PARTITION_INVALID &&
      AVMMIN(block_size_wide[bsize], block_size_high[bsize]) >= 32) {
    const int floor_px = av2_is_strong_scc(cpi) ? 4 : 8;
    int mind = AVMMIN(block_size_wide[bsize], block_size_high[bsize]);
    int levels = 0;
    while (mind > floor_px) {
      mind >>= 1;
      levels++;
    }
    eff_max_recursion_depth = AVMMIN(eff_max_recursion_depth, levels);
  }

  // Initialization of state variables used in partition search.
  init_partition_search_state_params(
      x, cpi, &part_search_state, pc_tree, ptree_luma, template_tree,
      eff_max_recursion_depth, mi_row, mi_col, bsize);

  if (multi_pass_mode == SB_DRY_PASS && !frame_is_intra_only(cm) &&
      cpi->sf.part_sf.two_pass_partition_search == TWO_PASS_PART_FAST) {
    part_search_state.prune_partition[PARTITION_HORZ_3] = true;
    part_search_state.prune_partition[PARTITION_VERT_3] = true;
  }

  // Intra-frame wet pass: the reduced-tool dry pass over-splits large blocks
  // (it misses tools such as FSC/MRL/DIP/IntraBC that make big blocks cheap).
  // On blocks of at least INTRA_WET_PASS_NONE_MIN_SIDE pixels whose dry-pass
  // shape is a split, also evaluate PARTITION_NONE with the full tool set.
  const PARTITION_TYPE forced_partition = part_search_state.forced_partition;
  if (frame_is_intra_only(cm) && multi_pass_mode == SB_WET_PASS &&
      template_tree && xd->tree_type != CHROMA_PART &&
      forced_partition != PARTITION_INVALID &&
      forced_partition != PARTITION_NONE &&
      AVMMIN(block_size_wide[bsize], block_size_high[bsize]) >=
          INTRA_WET_PASS_NONE_MIN_SIDE &&
      is_bsize_geq(x->sb_enc.max_partition_size, bsize) &&
      part_search_state.partition_allowed[PARTITION_NONE]) {
    part_search_state.try_none_with_forced_split = true;
  }

  set_sms_tree_partitioning(sms_tree, PARTITION_NONE);

  if (best_rdc.rdcost < 0) {
    av2_invalid_rd_stats(rd_cost);
    return part_search_state.found_best_partition;
  }
  // Check whether there is a counterpart pc_tree node with the same size
  // and the same neighboring context at the same location but from a
  // different partition path. If yes directly copy the RDO decision made for
  // the counterpart.
  int bru_blk_active = bru_is_sb_active(cm, mi_col, mi_row);
  if (bru_blk_active) {
    PC_TREE *counterpart_block = av2_look_for_counterpart_block(pc_tree);
    if (can_reuse_counterpart_block(cm, pc_tree, counterpart_block,
                                    xd->tree_type)) {
      if (counterpart_block->rd_cost.rate != INT_MAX) {
        // Fast-encoding criterion: if the counterpart's RD cost already
        // exceeds the remaining RD budget `best_rdc.rdcost` passed down by the
        // parent partition search, `rd_try_subblock_partition` is guaranteed
        // to reject this sub-block. Abort immediately without copying the
        // PC_TREE subtree or running `encode_sb(DRY_RUN_NORMAL)`.
        if (best_rdc.rdcost < INT64_MAX && !x->must_find_valid_partition &&
            av2_calculate_rd_cost(x->rdmult, counterpart_block->rd_cost.rate,
                                  counterpart_block->rd_cost.dist) >
                best_rdc.rdcost) {
          av2_invalid_rd_stats(rd_cost);
          return false;
        }
        av2_copy_pc_tree_recursive(
            xd, cm, pc_tree, counterpart_block, xd->plane[1].subsampling_x,
            xd->plane[1].subsampling_y, &td->shared_coeff_buf, xd->tree_type,
            num_planes);
        *rd_cost = pc_tree->rd_cost;
        assert(bsize != cm->sb_size);
        if (bsize == cm->sb_size) {
          avm_internal_error(xd->error_info, AVM_CODEC_ERROR,
                             "Superblock is already coded?");
        }

        if (!pc_tree->is_last_subblock) {
          encode_sb(cpi, td, tile_data, tp, mi_row, mi_col, DRY_RUN_NORMAL,
                    bsize, pc_tree, NULL,
                    (xd->tree_type == CHROMA_PART) ? ptree_luma : NULL, NULL);
        }
        return true;
      } else {
        av2_invalid_rd_stats(rd_cost);
        return false;
      }
    }
  }

  if (bsize == cm->sb_size && bru_blk_active) x->must_find_valid_partition = 0;

  // Override skipping rectangular partition operations for edge blocks.
  if (none_rd) *none_rd = 0;

  // Skip the search of a block that was already searched in this pass if
  // the earlier search shows that the block cannot fit in the rd budget.
  SimpleMotionData *const sms_data =
      av2_get_sms_data_entry(x->sms_bufs, mi_row, mi_col, bsize, cm->sb_size,
                             (int8_t)pc_tree->region_type);
  const bool check_revisit =
      use_revisit_check(cpi, x, pc_tree, template_tree, mi_row, mi_col, bsize);
  const int64_t rd_budget = best_rdc.rdcost;
  if (check_revisit && sms_data->has_prev_rd_bound &&
      sms_data->prev_rd_bound >= rd_budget) {
    av2_invalid_rd_stats(rd_cost);
    return false;
  }

#if CONFIG_COLLECT_PARTITION_STATS
  // Stats at the current quad tree
  PartitionTimingStats *part_timing_stats =
      &part_search_state.part_timing_stats;

#if CONFIG_COLLECT_PARTITION_STATS == 2
  // Stats aggregated at frame level
  FramePartitionTimingStats *fr_part_timing_stats = &cpi->partition_stats;
#endif  // CONFIG_COLLECT_PARTITION_STATS == 2

#endif  // CONFIG_COLLECT_PARTITION_STATS

#ifndef NDEBUG
  // Nothing should rely on the default value of this array (which is just
  // leftover from encoding the previous block). Setting it to fixed pattern
  // when debugging.
  // bit 0 is blk_skip of each plane.
  // bit 4 is initialization checking bit (1 = uninitialized).
  // See related logic in `set_blk_skip` and `is_blk_skip`.
  for (int i = (xd->tree_type == CHROMA_PART); i < num_planes; ++i) {
    memset(x->txfm_search_info.blk_skip[i], 0x11,
           sizeof(x->txfm_search_info.blk_skip[i]));
  }
#endif  // NDEBUG

  // Set buffers and offsets.
  av2_set_offsets(cpi, tile_info, x, mi_row, mi_col, bsize,
                  &pc_tree->chroma_ref_info);

  if (cpi->sf.part_sf.prune_part_with_neighbor_boundaries &&
      !x->must_find_valid_partition && !frame_is_intra_only(cm)) {
    prune_4way_partitions_with_neighbor_boundaries(&part_search_state, cm, xd,
                                                   mi_row, mi_col, bsize);
  }

  // Save rdmult before it might be changed, so it can be restored later.
  const int orig_rdmult = x->rdmult;
  setup_block_rdmult(cpi, x, mi_row, mi_col, bsize, NO_AQ, NULL);

  // Update rd cost of the bound using the current multiplier.
  av2_rd_cost_update(x->rdmult, &best_rdc);

  if (bsize == BLOCK_16X16 && cpi->vaq_refresh)
    x->mb_energy = av2_log_block_var(cpi, x, bsize
#if CONFIG_MIXED_LOSSLESS_ENCODE
                                     ,
                                     mi_row, mi_col
#endif  // CONFIG_MIXED_LOSSLESS_ENCODE
    );

  av2_save_context(x, &x_ctx, mi_row, mi_col, bsize, num_planes);

  // Non ext partitions search order.
  bool search_none_after_split = false;
  bool search_none_after_rect = false;
  if (part_search_state.forced_partition == PARTITION_INVALID &&
      bru_blk_active) {
    if (cpi->sf.part_sf.adaptive_partition_search_order) {
      search_none_after_rect =
          try_none_after_rect(xd, &cm->mi_params, bsize, mi_row, mi_col);
    }
    // For 256X256, always search the subblocks first.
    search_none_after_split |= bsize == BLOCK_256X256;
  }
  if (!frame_is_intra_only(cm) && pc_tree->region_type == INTRA_REGION) {
    search_none_after_rect &= (xd->tree_type != CHROMA_PART);
  }

  // Pruning: Disable rectangular partitions for inner square blocks when the
  // current block is forced to only use square partitions. Non-square blocks
  // (e.g. boundary BLOCK_256X128 / BLOCK_128X256 produced by HORZ/VERT splits
  // at frame edges) must still be allowed to split into square subblocks.
  const PartitionBlkParams *blk_params = &part_search_state.part_blk_params;
  if (is_square_block(bsize) &&
      is_bsize_gt(bsize, cpi->sf.part_sf.use_square_partition_only_threshold)) {
    part_search_state.partition_allowed[PARTITION_HORZ] &=
        !blk_params->has_rows;
    part_search_state.partition_allowed[PARTITION_VERT] &=
        !blk_params->has_cols;
  }

  LevelBanksRDO level_banks = {
    xd->ref_mv_bank,     /* curr_level_bank*/
    xd->ref_mv_bank,     /* best_level_bank*/
    xd->warp_param_bank, /* curr_level_warp_bank*/
    xd->warp_param_bank, /* best_level_warp_bank*/
  };
  sms_tree = sms_data->old_sms;
  // Pruning: before searching any partition type, using source and simple
  // motion search results to prune out unlikely partitions.
  if (part_search_state.forced_partition == PARTITION_INVALID &&
      is_bsize_gt(bsize, x->sb_enc.min_partition_size)) {
    av2_prune_partitions_before_search(cpi, x, mi_row, mi_col, bsize, sms_tree,
                                       &part_search_state, pc_tree);
  }

  // Partition search
BEGIN_PARTITION_SEARCH:

  // If a valid partition is required, usually when the first round cannot
  // find a valid one under the cost limit after pruning, reset the
  // limitations on partition types.
  if (x->must_find_valid_partition) {
    const bool ss_x = cm->seq_params.subsampling_x;
    const bool ss_y = cm->seq_params.subsampling_y;
    bool partition_allowed[ALL_PARTITION_TYPES];
    init_allowed_partitions_for_signaling(
        partition_allowed, cm, xd->tree_type,
        (pc_tree->parent ? pc_tree->parent->region_type : INTRA_REGION), mi_row,
        mi_col, ss_x, ss_y, bsize, &pc_tree->chroma_ref_info);
    // Inter frames keep the forced partition of the first attempt.
    if (frame_is_intra_only(cm)) {
      part_search_state.forced_partition = get_forced_partition_type(
          cm, x, mi_row, mi_col, bsize, ptree_luma, template_tree,
          pc_tree->region_type, partition_allowed);
      part_search_state.try_none_with_forced_split = false;
    }
    init_allowed_partitions(
        cpi, &part_search_state,
        is_bru_not_active_and_not_on_partial_border(cm, mi_col, mi_row, bsize),
        partition_allowed);
#if CONFIG_ML_PART_SPLIT
    part_search_state.prune_partition[PARTITION_HORZ] = false;
    part_search_state.prune_partition[PARTITION_VERT] = false;
    part_search_state.prune_partition[PARTITION_NONE] = false;
    part_search_state.prune_partition[PARTITION_SPLIT] = false;
#endif  // CONFIG_ML_PART_SPLIT
  }

  // Pruning: eliminating partition types leading to coding block sizes
  // outside the min and max bsize limitations set from the encoder.
  // Applied after BEGIN_PARTITION_SEARCH and the must_find_valid_partition
  // reset so retries still enforce min/max_partition_size.
  av2_prune_partitions_by_max_min_bsize(
      &x->sb_enc, bsize, blk_params->has_rows && blk_params->has_cols,
      &part_search_state);

#if CONFIG_ML_PART_SPLIT
  int next_force_prune_flags[NUM_RECT_PARTS][MAX_PRUNE_TYPES] = { { 0 } };
  // Don't prune if this is the second attempt to find a valid partition or if
  // the block exceeds max_partition_size and must split down to it.
  if (part_search_state.forced_partition == PARTITION_INVALID &&
      !x->must_find_valid_partition && is_partition_point(bsize) &&
      is_bsize_geq(x->sb_enc.max_partition_size, bsize)) {
    const bool intra_two_pass =
        frame_is_intra_only(cm) && av2_two_pass_part_enabled(&cpi->sf.part_sf);
    if (!intra_two_pass ||
        part_search_state.partition_allowed[PARTITION_SPLIT] ||
        part_search_state.partition_allowed[PARTITION_HORZ] ||
        part_search_state.partition_allowed[PARTITION_VERT]) {
      // Pruning: forced by the parent block, from its ML results or from
      // prune_rect_with_split_depth.
      apply_force_prune_flags(force_prune_flags,
                              part_search_state.prune_partition);
      // Pruning: using ML results.
      if (cpi->sf.part_sf.prune_split_with_ml) {
        prune_partitions_using_ml_results(
            cpi, td, tile_data, mi_row, mi_col, bsize, &part_search_state,
            search_none_after_rect, force_prune_flags, next_force_prune_flags);
      }
    }
  }
#endif  // CONFIG_ML_PART_SPLIT
  // Search partition none.
  bool partition_none_allowed =
      part_search_state.partition_allowed[PARTITION_NONE];
  if (is_intra_child_of_mixed_region(pc_tree) && xd->tree_type != CHROMA_PART)
    partition_none_allowed = false;
  unsigned int pb_source_variance = UINT_MAX;
  int64_t part_none_rd = INT64_MAX;
  if (!search_none_after_rect && !search_none_after_split &&
      partition_none_allowed) {
    none_partition_search(cpi, td, tile_data, tp, pc_tree, sms_tree, &x_ctx,
                          &part_search_state, &best_rdc, &pb_source_variance,
                          none_rd, &part_none_rd, &level_banks, ptree_luma,
                          multi_pass_mode);
  }

  if (is_intra_child_of_mixed_region(pc_tree) && xd->tree_type == CHROMA_PART) {
    if (allow_partition_size_bias(cpi))
      apply_partition_size_bias(&best_rdc, bsize,
                                part_search_state.found_best_partition);
    *rd_cost = best_rdc;
    x->rdmult = orig_rdmult;
    return part_search_state.found_best_partition;
  }

  // Search partition split.
  int64_t part_split_rd = INT64_MAX;
  split_partition_search(cpi, td, tile_data, tp, pc_tree, sms_tree, &x_ctx,
                         &part_search_state, &best_rdc, multi_pass_mode,
                         &part_split_rd, &level_banks, ptree_luma,
                         template_tree, eff_max_recursion_depth - 1);
  if (!search_none_after_rect && !search_none_after_split &&
      partition_none_allowed) {
    // Prune partitions based on PARTITION_NONE and PARTITION_SPLIT.
    av2_ml_prune_after_split(cpi, x, sms_tree, &part_search_state, &best_rdc,
                             part_none_rd, part_split_rd);
  }

  // Based on split result, decide if we want to further delay the search to
  // after rect
  if (search_none_after_split && pc_tree->partitioning == PARTITION_SPLIT) {
    for (int idx = 0; idx < SUB_PARTITIONS_SPLIT; idx++) {
      const int depth =
          get_partition_depth(pc_tree->split[pc_tree->region_type][idx], 0);
      if (depth != 0) {
        search_none_after_split = false;
        search_none_after_rect = true;
        break;
      }
    }
  }
  if (part_search_state.forced_partition == PARTITION_INVALID &&
      partition_none_allowed && search_none_after_split) {
    none_partition_search(cpi, td, tile_data, tp, pc_tree, sms_tree, &x_ctx,
                          &part_search_state, &best_rdc, &pb_source_variance,
                          none_rd, &part_none_rd, &level_banks, ptree_luma,
                          multi_pass_mode);
  }

  prune_partitions_after_split(cpi, x, pc_tree, &part_search_state,
                               part_none_rd, part_split_rd);
  // Learned early termination after NONE (+ SPLIT at 128/256): skips the
  // rectangular, late-NONE and extended partition searches of this node.
  if (av2_partition_et_after_none_and_split(
          cpi, x, pc_tree, &part_search_state, &best_rdc, part_none_rd,
          part_split_rd, &pb_source_variance, multi_pass_mode,
          search_none_after_rect, sms_tree, parent_partition)) {
    part_search_state.terminate_partition_search = true;
  }
  prune_rect_partitions(cpi, td, &part_search_state, &pb_source_variance,
                        part_none_rd);
  keep_rect_candidates_in_wet_pass(cm, x, &part_search_state);
  // Search partitions horz and vert.
  rectangular_partition_search(
      cpi, td, tile_data, tp, pc_tree, &x_ctx, &part_search_state, &best_rdc,
      multi_pass_mode, ptree_luma, template_tree, eff_max_recursion_depth - 1,
      &level_banks, parent_partition
#if CONFIG_ML_PART_SPLIT
      ,
      next_force_prune_flags
#endif  // CONFIG_ML_PART_SPLIT
  );
  if (search_none_after_rect && !search_none_after_split &&
      partition_none_allowed) {
    // Prune partitions based on rect results.
    prune_none_after_rect(&part_search_state, pc_tree);
    none_partition_search(cpi, td, tile_data, tp, pc_tree, sms_tree, &x_ctx,
                          &part_search_state, &best_rdc, &pb_source_variance,
                          none_rd, &part_none_rd, &level_banks, ptree_luma,
                          multi_pass_mode);
  }

  // Search extended partitions.
  unlock_wet_pass_h_partitions(cpi, tile_info, x, pc_tree, ptree_luma,
                               template_tree, &part_search_state,
                               multi_pass_mode, mi_row, mi_col, bsize);

  const int ext_recur_depth = get_ext_partitions_recur_depth(
      &cpi->sf.part_sf, bsize, eff_max_recursion_depth, false);
  // Bitmask of (1 << HORZ) | (1 << VERT); must not be bool, which would fold
  // (1 << VERT) into (1 << HORZ).
  uint8_t partition_boundaries[MAX_MIB_SQUARE] = { 0 };

  prune_ext_partitions_3way(cpi, x, pc_tree, &part_search_state,
                            partition_boundaries);
  for (PARTITION_TYPE partition_type = PARTITION_HORZ_3;
       partition_type <= PARTITION_VERT_3; ++partition_type) {
    search_extended_partition(cpi, td, tile_data, tp, &best_rdc, pc_tree,
                              ptree_luma, template_tree, &x_ctx,
                              &part_search_state, &level_banks, multi_pass_mode,
                              ext_recur_depth, partition_type);
  }

  if ((pc_tree->region_type != INTRA_REGION || frame_is_intra_only(cm))) {
    const int uneven_4way_recur_depth = get_ext_partitions_recur_depth(
        &cpi->sf.part_sf, bsize, eff_max_recursion_depth, true);

    prune_ext_partitions_4way(cpi, x, pc_tree, &part_search_state);
    for (PARTITION_TYPE partition_type = PARTITION_HORZ_4A;
         partition_type <= PARTITION_VERT_4B; ++partition_type) {
      search_extended_partition(
          cpi, td, tile_data, tp, &best_rdc, pc_tree, ptree_luma, template_tree,
          &x_ctx, &part_search_state, &level_banks, multi_pass_mode,
          uneven_4way_recur_depth, partition_type);
      prune_4way_partitions_based_on_4way_search(
          &cpi->sf.part_sf, pc_tree, &part_search_state, partition_type);
    }
  }

  // Check if partition search needs to be re-done.
  if (bsize == cm->sb_size && !part_search_state.found_best_partition &&
      ((!frame_is_intra_only(cm) &&
        pc_tree->region_type == MIXED_INTER_INTRA_REGION) ||
       ((frame_is_intra_only(cm) && pc_tree->region_type == INTRA_REGION)))) {
    if (x->must_find_valid_partition) {
      avm_internal_error(
          xd->error_info, AVM_CODEC_ERROR,
          "The same superblock is recoded twice. Infinite loop detected?");
    }
    // Did not find a valid partition, go back and search again, with less
    // constraint on which partition types to search.
    x->must_find_valid_partition = 1;
    av2_set_two_pass_flags(cpi, x, multi_pass_mode, NULL);
#if CONFIG_COLLECT_PARTITION_STATS == 2
    fr_part_timing_stats->partition_redo += 1;
#endif  // CONFIG_COLLECT_PARTITION_STATS == 2
    goto BEGIN_PARTITION_SEARCH;
  }

#if !defined(NDEBUG)
  // Verify that the wet pass honoured the dry-pass template. This only holds
  // when a valid partition was actually found: if the search failed, either
  // because every partition was pruned or because none met the rd limit passed
  // down from the parent, pc_tree->partitioning is still the PARTITION_NONE
  // default from av2_alloc_pc_tree_node() and carries no meaning. That is a
  // legitimate outcome -- the caller invalidates the rd stats and backs off
  // (see rd_try_subblock_partition) -- so it must not trip the check. A real
  // forcing violation still has found_best_partition set and is still caught.
  if (part_search_state.found_best_partition && template_tree &&
      template_tree->partition != PARTITION_INVALID &&
      part_search_state.forced_partition != PARTITION_INVALID &&
      pc_tree->partitioning != part_search_state.forced_partition &&
      !(part_search_state.try_none_with_forced_split &&
        pc_tree->partitioning == PARTITION_NONE)) {
    printf(
        "Mismatch with template at fr: %d, mi: (%d, %d), BLOCK_%dX%d: "
        "template %d, chose %d\n",
        cm->current_frame.display_order_hint, mi_row, mi_col,
        block_size_wide[bsize], block_size_high[bsize],
        (int)template_tree->partition, (int)pc_tree->partitioning);
    fflush(stdout);
    assert(0);
  }
#endif  // !defined(NDEBUG)

  if (frame_is_intra_only(cm)) pc_tree->extended_sdp_allowed_flag = 0;
  if (!frame_is_intra_only(cm) &&
      pc_tree->region_type == MIXED_INTER_INTRA_REGION && pc_tree->parent &&
      cm->seq_params.enable_extended_sdp &&
      pc_tree->extended_sdp_allowed_flag &&
      is_bsize_allowed_for_extended_sdp(bsize, PARTITION_HORZ) &&
      multi_pass_mode != SB_DRY_PASS) {
    // Note that we only try intra region partitioning for SB_SINGLE_PASS
    // (single-pass partition search) or SB_WET_PASS (second pass of 2-pass
    // partition search). So, template tree never contains any partitions with
    // intra region. Hence, we pass NULL for `template_tree` argument below.
    search_intra_region_partitioning(
        cpi, td, tile_data, tp, &best_rdc, pc_tree, ptree_luma,
        NULL /* template_tree */, &x_ctx, &part_search_state, &level_banks,
        multi_pass_mode, ext_recur_depth, parent_partition);

    if (part_search_state.found_best_partition) {
      av2_cache_best_partition(x->sms_bufs, mi_row, mi_col, bsize, cm->sb_size,
                               pc_tree->partitioning,
                               (int8_t)pc_tree->region_type);
      av2_cache_best_partition(x->sms_bufs, mi_row, mi_col, bsize, cm->sb_size,
                               pc_tree->partitioning,
                               (int8_t)(1 - pc_tree->region_type));
    }
  }

  // 256x256 superblocks of inter frames: the dry pass decides whether the
  // superblock is static, the final pass records whether it was coded whole
  // for the next frame.
  if (cpi->sf.part_sf.wet_static_256_nearmv_only && bsize == BLOCK_256X256 &&
      !frame_is_intra_only(cm) && xd->tree_type != CHROMA_PART) {
    const int sb_idx =
        get_sb256_map_idx(cpi, part_search_state.part_blk_params.mi_row,
                          part_search_state.part_blk_params.mi_col);
    const bool is_none = part_search_state.found_best_partition &&
                         pc_tree->partitioning == PARTITION_NONE;
    if (multi_pass_mode == SB_DRY_PASS) {
      // Static superblock: NONE from a predicted MV without residual, and the
      // previous frame coded it whole as well.
      const PICK_MODE_CONTEXT *nctx = pc_tree->none[pc_tree->region_type];
      x->two_pass.dry_static_256 = is_none && nctx && nctx->skippable &&
                                   nctx->mic.mode == NEARMV &&
                                   cpi->sb256_none_prev[sb_idx];
    } else {
      cpi->sb256_none_cur[sb_idx] = is_none;
    }
  }

  // Store the final rd cost
  if (allow_partition_size_bias(cpi))
    apply_partition_size_bias(&best_rdc, bsize,
                              part_search_state.found_best_partition);
  *rd_cost = best_rdc;
  xd->ref_mv_bank = level_banks.best_level_bank;
  xd->warp_param_bank = level_banks.best_level_warp_bank;
  pc_tree->rd_cost = best_rdc;
  if (!part_search_state.found_best_partition) {
    av2_invalid_rd_stats(&pc_tree->rd_cost);
  } else {
    if (xd->tree_type != CHROMA_PART)
      av2_cache_best_partition(x->sms_bufs, mi_row, mi_col, bsize, cm->sb_size,
                               pc_tree->partitioning,
                               (int8_t)pc_tree->region_type);
  }
  if (check_revisit) {
    update_prev_rd_bound(sms_data, part_search_state.found_best_partition,
                         best_rdc.rdcost, rd_budget);
  }

  // Also record the best partition in simple motion data tree because it is
  // necessary for the related speed features.
  set_sms_tree_partitioning(sms_tree, pc_tree->partitioning);

#if CONFIG_COLLECT_PARTITION_STATS
  if (best_rdc.rate < INT_MAX && best_rdc.dist < INT64_MAX) {
    part_timing_stats->partition_decisions[pc_tree->partitioning] += 1;
  }
  // If CONFIG_COLLECT_PARTITION_STATS is 1, then print out the stats for each
  // prediction block.
  print_partition_timing_stats_with_rdcost(
      part_timing_stats, bsize, mi_row, mi_col, &best_rdc, "part_timing.csv");
  const bool print_timing_stats = false;
  if (print_timing_stats) {
    print_partition_timing_stats(part_timing_stats, bsize, mi_row, mi_col,
                                 "part_timing_data.csv");
  }
#if CONFIG_COLLECT_PARTITION_STATS == 2
  // If CONFIG_COLLECTION_PARTITION_STATS is 2, then we print out the stats
  // for the whole clip. So we need to pass the information upstream to the
  // encoder.
  accumulate_partition_timing_stats(fr_part_timing_stats, part_timing_stats,
                                    bsize);
#endif  // CONFIG_COLLECT_PARTITION_STATS == 2
#endif  // CONFIG_COLLECT_PARTITION_STATS

  // Reset the PC_TREE deallocation flag.
  int pc_tree_dealloc = 0;

  // Reconstruct the block only if its pixels / contexts are needed later:
  //  - the superblock root: this is the final encode of the superblock.
  //  - a non-last sub-block: later siblings in the same partition group use
  //    it as their spatial neighbour. The last sub-block (in coding order) has
  //    no such consumer.
  //  - the luma partition of an inter-frame intra region (extended SDP): the
  //    chroma partition that follows reads the co-located luma reconstruction
  //    from the frame buffer for CfL / MHCCP, whatever the block's position in
  //    its parent, and runs before any ancestor re-encodes the region.
  // Note: `is_last_subblock` is set for the root as well, hence the explicit
  // superblock check.
  const bool is_inter_sdp_luma_part = !frame_is_intra_only(cm) &&
                                      xd->tree_type == LUMA_PART &&
                                      is_intra_child_of_mixed_region(pc_tree);
  const bool recon_needed = bsize == cm->sb_size ||
                            !pc_tree->is_last_subblock ||
                            is_inter_sdp_luma_part;
  if (part_search_state.found_best_partition && recon_needed) {
    if (bsize == cm->sb_size) {
      // Encode the superblock.
      const int emit_output = multi_pass_mode != SB_DRY_PASS;
      const RUN_TYPE run_type = emit_output ? OUTPUT_ENABLED : DRY_RUN_NORMAL;
      const int plane_start = (xd->tree_type == CHROMA_PART);
      const int plane_end = (xd->tree_type == LUMA_PART) ? 1 : num_planes;
      for (int plane = plane_start; plane < plane_end; plane++) {
        x->cb_offset[plane] = 0;
      }
      av2_reset_ptree_in_sbi(xd->sbi, xd->tree_type);
      x->cb_offset[xd->tree_type == CHROMA_PART] = 0;

      encode_sb(cpi, td, tile_data, tp, mi_row, mi_col, run_type, bsize,
                pc_tree, xd->sbi->ptree_root[av2_get_sdp_idx(xd->tree_type)],
                xd->tree_type == CHROMA_PART ? xd->sbi->ptree_root[0] : NULL,
                NULL);

      // Dealloc the whole PC_TREE after a superblock is done.
      av2_free_pc_tree_recursive(pc_tree, num_planes, 0, 0);
      pc_tree_dealloc = 1;
    } else {
      // Encode the smaller blocks in DRY_RUN mode.
      encode_sb(cpi, td, tile_data, tp, mi_row, mi_col, DRY_RUN_NORMAL, bsize,
                pc_tree, NULL,
                (xd->tree_type == CHROMA_PART) ? ptree_luma : NULL, NULL);
    }
  }

  int keep_tree = 0;
  keep_tree = should_reuse_mode(x, REUSE_INTER_MODE_IN_INTERFRAME_FLAG |
                                       REUSE_INTRA_MODE_IN_INTERFRAME_FLAG);

  // If the tree still exists (non-superblock), dealloc most nodes, only keep
  // nodes for the best partition and PARTITION_NONE.
  if (!pc_tree_dealloc && !keep_tree) {
    av2_free_pc_tree_recursive(pc_tree, num_planes, 1, 1);
  }

  if (bsize == cm->sb_size) {
    assert(best_rdc.rate < INT_MAX);
    assert(best_rdc.dist < INT64_MAX);
    x->must_find_valid_partition = 0;
  } else {
    assert(tp_orig == *tp);
  }

  // Restore the rd multiplier.
  x->rdmult = orig_rdmult;
  return part_search_state.found_best_partition;
}
