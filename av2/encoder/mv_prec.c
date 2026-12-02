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

#include "av2/encoder/mv_prec.h"

#include "av2/common/blockd.h"
#include "av2/common/common_data.h"
#include "av2/common/enums.h"
#include "av2/common/pred_common.h"

static void collect_mv_prec_sb(MV_STATS *mv_stats, const AV2_COMP *cpi,
                               int mi_row, int mi_col, BLOCK_SIZE bsize,
                               const PARTITION_TREE *ptree) {
  const AV2_COMMON *const cm = &cpi->common;
  if (ptree == NULL || mi_row >= cm->mi_params.mi_rows ||
      mi_col >= cm->mi_params.mi_cols) {
    return;
  }

  const PARTITION_TYPE part = ptree->partition;
  if (part == PARTITION_NONE) {
    const CommonModeInfoParams *const mi_params = &cm->mi_params;
    const MB_MODE_INFO *const mbmi =
        mi_params->mi_grid_base[mi_row * mi_params->mi_stride + mi_col];
    if (is_inter_block(mbmi, SHARED_PART) &&
        have_newmv_in_inter_mode(mbmi->mode)) {
      const BLOCK_SIZE sb_type = mbmi->sb_type[PLANE_TYPE_Y];
      const int area = block_size_wide[sb_type] * block_size_high[sb_type];
      if (mbmi->pb_mv_precision == mbmi->max_mv_precision) {
        mv_stats->max_prec_pixels += area;
      } else {
        mv_stats->lower_prec_pixels += area;
      }
    }
    return;
  }

  BLOCK_SIZE sub_sizes[4];
  int mi_rows[4], mi_cols[4];
  get_partition_subblock_layout(part, bsize, mi_row, mi_col, sub_sizes, mi_rows,
                                mi_cols);
  const int num_subblocks = get_subblock_count(part);
  for (int i = 0; i < num_subblocks; ++i) {
    collect_mv_prec_sb(mv_stats, cpi, mi_rows[i], mi_cols[i], sub_sizes[i],
                       ptree->sub_tree[i]);
  }
}

void av2_collect_mv_stats(AV2_COMP *cpi) {
  MV_STATS *const mv_stats = &cpi->mv_stats;
  const AV2_COMMON *const cm = &cpi->common;
  const int sb_size_mi = cm->mib_size;
  for (int r = 0; r < cm->mi_params.mi_rows; r += sb_size_mi) {
    for (int c = 0; c < cm->mi_params.mi_cols; c += sb_size_mi) {
      const SB_INFO *const sbi = av2_get_sb_info(cm, r, c);
      collect_mv_prec_sb(mv_stats, cpi, r, c, cm->sb_size, sbi->ptree_root[0]);
    }
  }
  mv_stats->valid = 1;
}

void av2_pick_and_set_high_precision_mv(AV2_COMP *cpi, int qindex) {
  const AV2_COMMON *const cm = &cpi->common;
  const int bd_offset = (cm->seq_params.bit_depth - AVM_BITS_8) * MAXQ_OFFSET;
  const int qindex_8b = AVMMAX(0, qindex - bd_offset);
  int use_hp = qindex_8b < HIGH_PRECISION_MV_QTHRESH;

  if (cpi->sf.hl_sf.high_precision_mv_usage == QTR_ONLY) {
    use_hp = 0;
  } else if (cpi->sf.hl_sf.high_precision_mv_usage == LAST_MV_DATA &&
             av2_frame_allows_smart_mv(cpi) && cpi->mv_stats.valid) {
    const MV_STATS *const mv_stats = &cpi->mv_stats;
    const int total_pixels =
        mv_stats->max_prec_pixels + mv_stats->lower_prec_pixels;
    if (total_pixels > 0) {
      const int max_prec_pct =
          (int)(100LL * mv_stats->max_prec_pixels / total_pixels);
      use_hp = (qindex_8b < HIGH_PRECISION_MV_QTHRESH &&
                max_prec_pct > HIGH_PRECISION_MV_LOW_Q_PCT) ||
               (qindex_8b < HIGH_PRECISION_MV_MID_QTHRESH &&
                max_prec_pct > HIGH_PRECISION_MV_MID_Q_PCT);
    }
  }

  MvSubpelPrecision prec = MV_PRECISION_QTR_PEL + use_hp;
  if (cpi->common.features.cur_frame_force_integer_mv) {
    prec = MV_PRECISION_ONE_PEL;
  }
  av2_set_high_precision_mv(cpi, prec);
  if (cpi->common.features.cur_frame_force_integer_mv) {
    cpi->common.features.use_pb_mv_precision = 0;
  } else {
    cpi->common.features.use_pb_mv_precision =
        cpi->common.seq_params.enable_flex_mvres;
  }
  cpi->common.features.most_probable_fr_mv_precision =
      cpi->common.features.fr_mv_precision;
}
