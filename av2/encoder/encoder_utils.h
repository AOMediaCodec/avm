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

#ifndef AVM_AV2_ENCODER_ENCODER_UTILS_H_
#define AVM_AV2_ENCODER_ENCODER_UTILS_H_

#include "config/avm_dsp_rtcd.h"
#include "config/avm_scale_rtcd.h"

#include "av2/encoder/encoder.h"
#include "av2/encoder/encodetxb.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AM_SEGMENT_ID_INACTIVE 7
#define AM_SEGMENT_ID_ACTIVE 0

extern const int av2_default_tx_type_probs[FRAME_UPDATE_TYPES][TX_SIZES_ALL]
                                          [PRIMARY_TX_TYPES];

extern const int av2_default_warped_probs[FRAME_UPDATE_TYPES];

// Mark all inactive blocks as active. Other segmentation features may be set
// so memset cannot be used, instead only inactive blocks should be reset.
static AVM_INLINE void suppress_active_map(AV2_COMP *cpi) {
  unsigned char *const seg_map = cpi->enc_seg.map;
  int i;
  if (cpi->active_map.enabled || cpi->active_map.update)
    for (i = 0;
         i < cpi->common.mi_params.mi_rows * cpi->common.mi_params.mi_cols; ++i)
      if (seg_map[i] == AM_SEGMENT_ID_INACTIVE)
        seg_map[i] = AM_SEGMENT_ID_ACTIVE;
}

static AVM_INLINE void set_mb_mi(CommonModeInfoParams *mi_params, int width,
                                 int height) {
  // Ensure that the decoded width and height are both multiples of
  // 8 luma pixels (note: this may only be a multiple of 4 chroma pixels if
  // subsampling is used).
  // This simplifies the implementation of various experiments,
  // eg. cdef, which operates on units of 8x8 luma pixels.
  const int aligned_width = ALIGN_POWER_OF_TWO(width, 3);
  const int aligned_height = ALIGN_POWER_OF_TWO(height, 3);

  mi_params->mi_cols = aligned_width >> MI_SIZE_LOG2;
  mi_params->mi_rows = aligned_height >> MI_SIZE_LOG2;
  mi_params->mi_stride = calc_mi_size(mi_params->mi_cols);

  mi_params->mb_cols = (mi_params->mi_cols + 2) >> 2;
  mi_params->mb_rows = (mi_params->mi_rows + 2) >> 2;
  mi_params->MBs = mi_params->mb_rows * mi_params->mb_cols;

  const int mi_alloc_size_1d = mi_size_wide[mi_params->mi_alloc_bsize];
  mi_params->mi_alloc_stride =
      (mi_params->mi_stride + mi_alloc_size_1d - 1) / mi_alloc_size_1d;

  assert(mi_size_wide[mi_params->mi_alloc_bsize] ==
         mi_size_high[mi_params->mi_alloc_bsize]);
}

static INLINE void set_sb_size(AV2_COMMON *cm, BLOCK_SIZE sb_size) {
  SequenceHeader *const seq_params = &cm->seq_params;
  seq_params->sb_size = sb_size;
  seq_params->mib_size = mi_size_wide[sb_size];
  seq_params->mib_size_log2 = mi_size_wide_log2[sb_size];

  av2_set_frame_sb_size(cm, sb_size);
}

static AVM_INLINE void enc_free_mi(CommonModeInfoParams *mi_params) {
  avm_free(mi_params->mi_alloc);
  mi_params->mi_alloc = NULL;
  avm_free(mi_params->mi_grid_base);
  mi_params->mi_grid_base = NULL;
  avm_free(mi_params->mi_alloc_sub);
  mi_params->mi_alloc_sub = NULL;
  avm_free(mi_params->submi_grid_base);
  mi_params->submi_grid_base = NULL;
  mi_params->mi_alloc_size = 0;
  mi_params->mi_grid_size = 0;
  avm_free(mi_params->tx_type_map);
  mi_params->tx_type_map = NULL;
  avm_free(mi_params->cctx_type_map);
  mi_params->cctx_type_map = NULL;
  av2_dealloc_txk_skip_array(mi_params);
  av2_dealloc_class_id_array(mi_params);
}

// The smallest block the encoder's partition search may produce: 8x8 at
// realtime speed >= 8 (where VAR_BASED_PARTITION and FIXED_PARTITION never
// partition below 8x8), at 4k, and at 1080p from speed 2 on non-screen
// content; 4x4 otherwise. Shared by enc_set_mb_mi(), which sizes the mode-info
// grid (passing is_scc=true since screen content is detected per-frame), and
// set_good_speed_feature_framesize_dependent().
static AVM_INLINE BLOCK_SIZE av2_enc_partition_floor(int speed, int width,
                                                     int height, bool is_scc,
                                                     bool is_realtime) {
  if (is_realtime && speed >= 8) return BLOCK_8X8;
  const int min_dim = AVMMIN(width, height);
  if (min_dim >= 2160) return BLOCK_8X8;
  if (min_dim >= 1080 && speed >= 2 && !is_scc) return BLOCK_8X8;
  return BLOCK_4X4;
}

static AVM_INLINE void enc_set_mb_mi(CommonModeInfoParams *mi_params, int width,
                                     int height, int speed) {
  mi_params->mi_alloc_bsize = av2_enc_partition_floor(
      speed, width, height, /*is_scc=*/true, /*is_realtime=*/false);

  set_mb_mi(mi_params, width, height);
}

static AVM_INLINE void enc_set_mb_mi_rt(CommonModeInfoParams *mi_params,
                                        int width, int height, int speed) {
  mi_params->mi_alloc_bsize = av2_enc_partition_floor(
      speed, width, height, /*is_scc=*/true, /*is_realtime=*/true);

  set_mb_mi(mi_params, width, height);
}

static AVM_INLINE void stat_stage_set_mb_mi(CommonModeInfoParams *mi_params,
                                            int width, int height, int speed) {
  (void)speed;
  mi_params->mi_alloc_bsize = BLOCK_16X16;

  set_mb_mi(mi_params, width, height);
}

static AVM_INLINE void enc_setup_mi(CommonModeInfoParams *mi_params) {
  const int aligned_mi_rows = calc_mi_size(mi_params->mi_rows);
  const int mi_grid_size = mi_params->mi_stride * aligned_mi_rows;
  const int alloc_size_1d = mi_size_wide[mi_params->mi_alloc_bsize];
  const int alloc_mi_size =
      mi_params->mi_alloc_stride * (aligned_mi_rows / alloc_size_1d);
  assert(alloc_mi_size <= mi_params->mi_alloc_size);
  memset(mi_params->mi_alloc, 0, alloc_mi_size * sizeof(*mi_params->mi_alloc));
  memset(mi_params->mi_grid_base, 0,
         mi_grid_size * sizeof(*mi_params->mi_grid_base));
  memset(mi_params->tx_type_map, 0,
         mi_grid_size * sizeof(*mi_params->tx_type_map));
  memset(mi_params->cctx_type_map, 0,
         mi_grid_size * sizeof(*mi_params->cctx_type_map));
  av2_reset_txk_skip_array_using_mi_params(mi_params);
}

static AVM_INLINE void init_buffer_indices(
    ForceIntegerMVInfo *const force_intpel_info, int *const remapped_ref_idx) {
  for (int fb_idx = 0; fb_idx < INTER_REFS_PER_FRAME; ++fb_idx)
    remapped_ref_idx[fb_idx] = INVALID_IDX;
  force_intpel_info->rate_index = 0;
  force_intpel_info->rate_size = 0;
}

#define HIGHBD_BFP(BT, SDF, SDAF, VF, SVF, SVAF, SDX4DF, JSDAF, JSVAF) \
  cpi->fn_ptr[BT].sdf = SDF;                                           \
  cpi->fn_ptr[BT].sdaf = SDAF;                                         \
  cpi->fn_ptr[BT].vf = VF;                                             \
  cpi->fn_ptr[BT].svf = SVF;                                           \
  cpi->fn_ptr[BT].svaf = SVAF;                                         \
  cpi->fn_ptr[BT].sdx4df = SDX4DF;                                     \
  cpi->fn_ptr[BT].jsdaf = JSDAF;                                       \
  cpi->fn_ptr[BT].jsvaf = JSVAF;

#define HIGHBD_BFP_WRAPPER(WIDTH, HEIGHT, BD)                            \
  HIGHBD_BFP(BLOCK_##WIDTH##X##HEIGHT,                                   \
             avm_highbd_sad##WIDTH##x##HEIGHT##_bits##BD,                \
             avm_highbd_sad##WIDTH##x##HEIGHT##_avg_bits##BD,            \
             avm_highbd_##BD##_variance##WIDTH##x##HEIGHT,               \
             avm_highbd_##BD##_sub_pixel_variance##WIDTH##x##HEIGHT,     \
             avm_highbd_##BD##_sub_pixel_avg_variance##WIDTH##x##HEIGHT, \
             avm_highbd_sad##WIDTH##x##HEIGHT##x4d_bits##BD,             \
             avm_highbd_cwp_sad##WIDTH##x##HEIGHT##_avg_bits##BD,        \
             avm_highbd_##BD##_cwp_sub_pixel_avg_variance##WIDTH##x##HEIGHT)

#define MAKE_BFP_SAD_WRAPPER(fnname)                                       \
  static unsigned int fnname##_bits8(                                      \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr, \
      int ref_stride) {                                                    \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride);            \
  }                                                                        \
  static unsigned int fnname##_bits10(                                     \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr, \
      int ref_stride) {                                                    \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride) >> 2;       \
  }                                                                        \
  static unsigned int fnname##_bits12(                                     \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr, \
      int ref_stride) {                                                    \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride) >> 4;       \
  }

#define MAKE_BFP_SADAVG_WRAPPER(fnname)                                        \
  static unsigned int fnname##_bits8(                                          \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr,     \
      int ref_stride, const uint16_t *second_pred) {                           \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride, second_pred);   \
  }                                                                            \
  static unsigned int fnname##_bits10(                                         \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr,     \
      int ref_stride, const uint16_t *second_pred) {                           \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride, second_pred) >> \
           2;                                                                  \
  }                                                                            \
  static unsigned int fnname##_bits12(                                         \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr,     \
      int ref_stride, const uint16_t *second_pred) {                           \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride, second_pred) >> \
           4;                                                                  \
  }

#define MAKE_BFP_SAD4D_WRAPPER(fnname)                                         \
  static void fnname##_bits8(const uint16_t *src_ptr, int source_stride,       \
                             const uint16_t *const ref_ptr[], int ref_stride,  \
                             unsigned int *sad_array) {                        \
    fnname(src_ptr, source_stride, ref_ptr, ref_stride, sad_array);            \
  }                                                                            \
  static void fnname##_bits10(const uint16_t *src_ptr, int source_stride,      \
                              const uint16_t *const ref_ptr[], int ref_stride, \
                              unsigned int *sad_array) {                       \
    int i;                                                                     \
    fnname(src_ptr, source_stride, ref_ptr, ref_stride, sad_array);            \
    for (i = 0; i < 4; i++) sad_array[i] >>= 2;                                \
  }                                                                            \
  static void fnname##_bits12(const uint16_t *src_ptr, int source_stride,      \
                              const uint16_t *const ref_ptr[], int ref_stride, \
                              unsigned int *sad_array) {                       \
    int i;                                                                     \
    fnname(src_ptr, source_stride, ref_ptr, ref_stride, sad_array);            \
    for (i = 0; i < 4; i++) sad_array[i] >>= 4;                                \
  }

#define MAKE_BFP_JSADAVG_WRAPPER(fnname)                                    \
  static unsigned int fnname##_bits8(                                       \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr,  \
      int ref_stride, const uint16_t *second_pred,                          \
      const CWP_PARAMS *cwp_param) {                                        \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride, second_pred, \
                  cwp_param);                                               \
  }                                                                         \
  static unsigned int fnname##_bits10(                                      \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr,  \
      int ref_stride, const uint16_t *second_pred,                          \
      const CWP_PARAMS *cwp_param) {                                        \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride, second_pred, \
                  cwp_param) >>                                             \
           2;                                                               \
  }                                                                         \
  static unsigned int fnname##_bits12(                                      \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr,  \
      int ref_stride, const uint16_t *second_pred,                          \
      const CWP_PARAMS *cwp_param) {                                        \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride, second_pred, \
                  cwp_param) >>                                             \
           4;                                                               \
  }

MAKE_BFP_SAD_WRAPPER(avm_highbd_sad256x256)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad256x256_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad256x256x4d)

MAKE_BFP_SAD_WRAPPER(avm_highbd_sad256x128)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad256x128_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad256x128x4d)

MAKE_BFP_SAD_WRAPPER(avm_highbd_sad128x256)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad128x256_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad128x256x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad128x128)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad128x128_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad128x128x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad128x64)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad128x64_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad128x64x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad64x128)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad64x128_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad64x128x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad32x16)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad32x16_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad32x16x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad16x32)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad16x32_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad16x32x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad64x32)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad64x32_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad64x32x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad32x64)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad32x64_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad32x64x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad32x32)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad32x32_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad32x32x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad64x64)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad64x64_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad64x64x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad16x16)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad16x16_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad16x16x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad16x8)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad16x8_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad16x8x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad8x16)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad8x16_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad8x16x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad8x8)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad8x8_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad8x8x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad8x4)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad8x4_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad8x4x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad4x8)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad4x8_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad4x8x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad4x4)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad4x4_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad4x4x4d)

MAKE_BFP_SAD_WRAPPER(avm_highbd_sad4x16)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad4x16_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad4x16x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad16x4)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad16x4_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad16x4x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad8x32)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad8x32_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad8x32x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad32x8)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad32x8_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad32x8x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad16x64)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad16x64_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad16x64x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad64x16)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad64x16_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad64x16x4d)

MAKE_BFP_SAD_WRAPPER(avm_highbd_sad64x8)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad64x8_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad64x8x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad8x64)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad8x64_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad8x64x4d)

MAKE_BFP_SAD_WRAPPER(avm_highbd_sad64x4)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad64x4_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad64x4x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad4x64)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad4x64_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad4x64x4d)

MAKE_BFP_SAD_WRAPPER(avm_highbd_sad32x4)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad32x4_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad32x4x4d)
MAKE_BFP_SAD_WRAPPER(avm_highbd_sad4x32)
MAKE_BFP_SADAVG_WRAPPER(avm_highbd_sad4x32_avg)
MAKE_BFP_SAD4D_WRAPPER(avm_highbd_sad4x32x4d)

MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad256x256_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad256x128_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad128x256_avg)

MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad128x128_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad128x64_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad64x128_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad32x16_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad16x32_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad64x32_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad32x64_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad32x32_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad64x64_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad16x16_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad16x8_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad8x16_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad8x8_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad8x4_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad4x8_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad4x4_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad4x16_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad16x4_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad8x32_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad32x8_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad16x64_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad64x16_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad8x64_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad64x8_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad4x64_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad64x4_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad4x32_avg)
MAKE_BFP_JSADAVG_WRAPPER(avm_highbd_cwp_sad32x4_avg)

#define HIGHBD_MBFP(BT, MCSDF, MCSVF) \
  cpi->fn_ptr[BT].msdf = MCSDF;       \
  cpi->fn_ptr[BT].msvf = MCSVF;

#define HIGHBD_MBFP_WRAPPER(WIDTH, HEIGHT, BD)                    \
  HIGHBD_MBFP(BLOCK_##WIDTH##X##HEIGHT,                           \
              avm_highbd_masked_sad##WIDTH##x##HEIGHT##_bits##BD, \
              avm_highbd_##BD##_masked_sub_pixel_variance##WIDTH##x##HEIGHT)

#define MAKE_MBFP_COMPOUND_SAD_WRAPPER(fnname)                             \
  static unsigned int fnname##_bits8(                                      \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr, \
      int ref_stride, const uint16_t *second_pred_ptr, const uint8_t *m,   \
      int m_stride, int invert_mask) {                                     \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride,             \
                  second_pred_ptr, m, m_stride, invert_mask);              \
  }                                                                        \
  static unsigned int fnname##_bits10(                                     \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr, \
      int ref_stride, const uint16_t *second_pred_ptr, const uint8_t *m,   \
      int m_stride, int invert_mask) {                                     \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride,             \
                  second_pred_ptr, m, m_stride, invert_mask) >>            \
           2;                                                              \
  }                                                                        \
  static unsigned int fnname##_bits12(                                     \
      const uint16_t *src_ptr, int source_stride, const uint16_t *ref_ptr, \
      int ref_stride, const uint16_t *second_pred_ptr, const uint8_t *m,   \
      int m_stride, int invert_mask) {                                     \
    return fnname(src_ptr, source_stride, ref_ptr, ref_stride,             \
                  second_pred_ptr, m, m_stride, invert_mask) >>            \
           4;                                                              \
  }

MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad256x256)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad256x128)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad128x256)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad128x128)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad128x64)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad64x128)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad64x64)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad64x32)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad32x64)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad32x32)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad32x16)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad16x32)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad16x16)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad16x8)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad8x16)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad8x8)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad8x4)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad4x8)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad4x4)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad4x16)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad16x4)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad8x32)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad32x8)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad16x64)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad64x16)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad8x64)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad64x8)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad4x64)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad64x4)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad4x32)
MAKE_MBFP_COMPOUND_SAD_WRAPPER(avm_highbd_masked_sad32x4)

#define HIGHBD_SDSFP(BT, SDSF, SDSX4DF) \
  cpi->fn_ptr[BT].sdsf = SDSF;          \
  cpi->fn_ptr[BT].sdsx4df = SDSX4DF;

#define HIGHBD_SDSFP_WRAPPER(WIDTH, HEIGHT, BD)                   \
  HIGHBD_SDSFP(BLOCK_##WIDTH##X##HEIGHT,                          \
               avm_highbd_sad_skip_##WIDTH##x##HEIGHT##_bits##BD, \
               avm_highbd_sad_skip_##WIDTH##x##HEIGHT##x4d##_bits##BD)

#define MAKE_SDSF_SKIP_SAD_WRAPPER(fnname)                                   \
  static unsigned int fnname##_bits8(const uint16_t *src, int src_stride,    \
                                     const uint16_t *ref, int ref_stride) {  \
    return fnname(src, src_stride, ref, ref_stride);                         \
  }                                                                          \
  static unsigned int fnname##_bits10(const uint16_t *src, int src_stride,   \
                                      const uint16_t *ref, int ref_stride) { \
    return fnname(src, src_stride, ref, ref_stride) >> 2;                    \
  }                                                                          \
  static unsigned int fnname##_bits12(const uint16_t *src, int src_stride,   \
                                      const uint16_t *ref, int ref_stride) { \
    return fnname(src, src_stride, ref, ref_stride) >> 4;                    \
  }

#define MAKE_SDSF_SKIP_SAD_4D_WRAPPER(fnname)                                  \
  static void fnname##_bits8(const uint16_t *src_ptr, int source_stride,       \
                             const uint16_t *const ref_ptr[], int ref_stride,  \
                             unsigned int *sad_array) {                        \
    fnname(src_ptr, source_stride, ref_ptr, ref_stride, sad_array);            \
  }                                                                            \
  static void fnname##_bits10(const uint16_t *src_ptr, int source_stride,      \
                              const uint16_t *const ref_ptr[], int ref_stride, \
                              unsigned int *sad_array) {                       \
    int i;                                                                     \
    fnname(src_ptr, source_stride, ref_ptr, ref_stride, sad_array);            \
    for (i = 0; i < 4; i++) sad_array[i] >>= 2;                                \
  }                                                                            \
  static void fnname##_bits12(const uint16_t *src_ptr, int source_stride,      \
                              const uint16_t *const ref_ptr[], int ref_stride, \
                              unsigned int *sad_array) {                       \
    int i;                                                                     \
    fnname(src_ptr, source_stride, ref_ptr, ref_stride, sad_array);            \
    for (i = 0; i < 4; i++) sad_array[i] >>= 4;                                \
  }

MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_256x256)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_256x128)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_128x256)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_128x128)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_128x64)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_64x128)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_64x64)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_64x32)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_64x16)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_32x64)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_32x32)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_32x16)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_32x8)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_16x64)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_16x32)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_16x16)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_16x8)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_8x16)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_8x8)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_4x16)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_4x8)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_8x32)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_8x64)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_64x8)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_4x64)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_64x4)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_4x32)
MAKE_SDSF_SKIP_SAD_WRAPPER(avm_highbd_sad_skip_32x4)

MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_256x256x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_256x128x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_128x256x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_128x128x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_128x64x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_64x128x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_64x64x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_64x32x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_64x16x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_32x64x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_32x32x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_32x16x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_32x8x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_16x64x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_16x32x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_16x16x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_16x8x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_8x16x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_8x8x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_4x16x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_4x8x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_8x32x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_8x64x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_64x8x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_4x64x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_64x4x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_4x32x4d)
MAKE_SDSF_SKIP_SAD_4D_WRAPPER(avm_highbd_sad_skip_32x4x4d)

static AVM_INLINE void highbd_set_var_fns(AV2_COMP *const cpi) {
  AV2_COMMON *const cm = &cpi->common;
  switch (cm->seq_params.bit_depth) {
    case AVM_BITS_8:
      HIGHBD_BFP_WRAPPER(64, 16, 8)
      HIGHBD_BFP_WRAPPER(16, 64, 8)
      HIGHBD_BFP_WRAPPER(32, 8, 8)
      HIGHBD_BFP_WRAPPER(8, 32, 8)
      HIGHBD_BFP_WRAPPER(16, 4, 8)
      HIGHBD_BFP_WRAPPER(4, 16, 8)
      HIGHBD_BFP_WRAPPER(32, 16, 8)
      HIGHBD_BFP_WRAPPER(16, 32, 8)
      HIGHBD_BFP_WRAPPER(64, 32, 8)
      HIGHBD_BFP_WRAPPER(32, 64, 8)
      HIGHBD_BFP_WRAPPER(32, 32, 8)
      HIGHBD_BFP_WRAPPER(64, 64, 8)
      HIGHBD_BFP_WRAPPER(16, 16, 8)
      HIGHBD_BFP_WRAPPER(16, 8, 8)
      HIGHBD_BFP_WRAPPER(8, 16, 8)
      HIGHBD_BFP_WRAPPER(8, 8, 8)
      HIGHBD_BFP_WRAPPER(8, 4, 8)
      HIGHBD_BFP_WRAPPER(4, 8, 8)
      HIGHBD_BFP_WRAPPER(4, 4, 8)
      HIGHBD_BFP_WRAPPER(128, 128, 8)
      HIGHBD_BFP_WRAPPER(128, 64, 8)
      HIGHBD_BFP_WRAPPER(64, 128, 8)
      HIGHBD_BFP_WRAPPER(64, 8, 8)
      HIGHBD_BFP_WRAPPER(8, 64, 8)
      HIGHBD_BFP_WRAPPER(32, 4, 8)
      HIGHBD_BFP_WRAPPER(4, 32, 8)
      HIGHBD_BFP_WRAPPER(64, 4, 8)
      HIGHBD_BFP_WRAPPER(4, 64, 8)
      HIGHBD_BFP_WRAPPER(128, 256, 8)
      HIGHBD_BFP_WRAPPER(256, 128, 8)
      HIGHBD_BFP_WRAPPER(256, 256, 8)

      HIGHBD_MBFP_WRAPPER(256, 256, 8)
      HIGHBD_MBFP_WRAPPER(256, 128, 8)
      HIGHBD_MBFP_WRAPPER(128, 256, 8)
      HIGHBD_MBFP_WRAPPER(128, 128, 8)
      HIGHBD_MBFP_WRAPPER(128, 64, 8)
      HIGHBD_MBFP_WRAPPER(64, 128, 8)
      HIGHBD_MBFP_WRAPPER(64, 64, 8)
      HIGHBD_MBFP_WRAPPER(64, 32, 8)
      HIGHBD_MBFP_WRAPPER(32, 64, 8)
      HIGHBD_MBFP_WRAPPER(32, 32, 8)
      HIGHBD_MBFP_WRAPPER(32, 16, 8)
      HIGHBD_MBFP_WRAPPER(16, 32, 8)
      HIGHBD_MBFP_WRAPPER(16, 16, 8)
      HIGHBD_MBFP_WRAPPER(8, 16, 8)
      HIGHBD_MBFP_WRAPPER(16, 8, 8)
      HIGHBD_MBFP_WRAPPER(8, 8, 8)
      HIGHBD_MBFP_WRAPPER(4, 8, 8)
      HIGHBD_MBFP_WRAPPER(8, 4, 8)
      HIGHBD_MBFP_WRAPPER(4, 4, 8)
      HIGHBD_MBFP_WRAPPER(64, 16, 8)
      HIGHBD_MBFP_WRAPPER(16, 64, 8)
      HIGHBD_MBFP_WRAPPER(32, 8, 8)
      HIGHBD_MBFP_WRAPPER(8, 32, 8)
      HIGHBD_MBFP_WRAPPER(16, 4, 8)
      HIGHBD_MBFP_WRAPPER(4, 16, 8)
      HIGHBD_MBFP_WRAPPER(64, 8, 8)
      HIGHBD_MBFP_WRAPPER(8, 64, 8)
      HIGHBD_MBFP_WRAPPER(32, 4, 8)
      HIGHBD_MBFP_WRAPPER(4, 32, 8)
      HIGHBD_MBFP_WRAPPER(64, 4, 8)
      HIGHBD_MBFP_WRAPPER(4, 64, 8)
      HIGHBD_SDSFP_WRAPPER(256, 256, 8)
      HIGHBD_SDSFP_WRAPPER(256, 128, 8)
      HIGHBD_SDSFP_WRAPPER(128, 256, 8)
      HIGHBD_SDSFP_WRAPPER(128, 128, 8);
      HIGHBD_SDSFP_WRAPPER(128, 64, 8);
      HIGHBD_SDSFP_WRAPPER(64, 128, 8);
      HIGHBD_SDSFP_WRAPPER(64, 64, 8);
      HIGHBD_SDSFP_WRAPPER(64, 32, 8);
      HIGHBD_SDSFP_WRAPPER(64, 16, 8);
      HIGHBD_SDSFP_WRAPPER(32, 64, 8);
      HIGHBD_SDSFP_WRAPPER(32, 32, 8);
      HIGHBD_SDSFP_WRAPPER(32, 16, 8);
      HIGHBD_SDSFP_WRAPPER(32, 8, 8);
      HIGHBD_SDSFP_WRAPPER(16, 64, 8);
      HIGHBD_SDSFP_WRAPPER(16, 32, 8);
      HIGHBD_SDSFP_WRAPPER(16, 16, 8);
      HIGHBD_SDSFP_WRAPPER(16, 8, 8);
      HIGHBD_SDSFP_WRAPPER(8, 16, 8);
      HIGHBD_SDSFP_WRAPPER(8, 8, 8);
      HIGHBD_SDSFP_WRAPPER(4, 16, 8);
      HIGHBD_SDSFP_WRAPPER(4, 8, 8);
      HIGHBD_SDSFP_WRAPPER(8, 32, 8);
      HIGHBD_SDSFP_WRAPPER(64, 8, 8)
      HIGHBD_SDSFP_WRAPPER(8, 64, 8)
      HIGHBD_SDSFP_WRAPPER(32, 4, 8)
      HIGHBD_SDSFP_WRAPPER(4, 32, 8)
      HIGHBD_SDSFP_WRAPPER(64, 4, 8)
      HIGHBD_SDSFP_WRAPPER(4, 64, 8)
      break;

    case AVM_BITS_10:
      HIGHBD_BFP_WRAPPER(64, 16, 10)
      HIGHBD_BFP_WRAPPER(16, 64, 10)
      HIGHBD_BFP_WRAPPER(32, 8, 10)
      HIGHBD_BFP_WRAPPER(8, 32, 10)
      HIGHBD_BFP_WRAPPER(16, 4, 10)
      HIGHBD_BFP_WRAPPER(4, 16, 10)
      HIGHBD_BFP_WRAPPER(32, 16, 10)
      HIGHBD_BFP_WRAPPER(16, 32, 10)
      HIGHBD_BFP_WRAPPER(64, 32, 10)
      HIGHBD_BFP_WRAPPER(32, 64, 10)
      HIGHBD_BFP_WRAPPER(32, 32, 10)
      HIGHBD_BFP_WRAPPER(64, 64, 10)
      HIGHBD_BFP_WRAPPER(16, 16, 10)
      HIGHBD_BFP_WRAPPER(16, 8, 10)
      HIGHBD_BFP_WRAPPER(8, 16, 10)
      HIGHBD_BFP_WRAPPER(8, 8, 10)
      HIGHBD_BFP_WRAPPER(8, 4, 10)
      HIGHBD_BFP_WRAPPER(4, 8, 10)
      HIGHBD_BFP_WRAPPER(4, 4, 10)
      HIGHBD_BFP_WRAPPER(128, 128, 10)
      HIGHBD_BFP_WRAPPER(128, 64, 10)
      HIGHBD_BFP_WRAPPER(64, 128, 10)
      HIGHBD_BFP_WRAPPER(64, 8, 10)
      HIGHBD_BFP_WRAPPER(8, 64, 10)
      HIGHBD_BFP_WRAPPER(32, 4, 10)
      HIGHBD_BFP_WRAPPER(4, 32, 10)
      HIGHBD_BFP_WRAPPER(64, 4, 10)
      HIGHBD_BFP_WRAPPER(4, 64, 10)
      HIGHBD_BFP_WRAPPER(128, 256, 10)
      HIGHBD_BFP_WRAPPER(256, 128, 10)
      HIGHBD_BFP_WRAPPER(256, 256, 10)

      HIGHBD_MBFP_WRAPPER(256, 256, 10)
      HIGHBD_MBFP_WRAPPER(256, 128, 10)
      HIGHBD_MBFP_WRAPPER(128, 256, 10)
      HIGHBD_MBFP_WRAPPER(128, 128, 10)
      HIGHBD_MBFP_WRAPPER(128, 64, 10)
      HIGHBD_MBFP_WRAPPER(64, 128, 10)
      HIGHBD_MBFP_WRAPPER(64, 64, 10)
      HIGHBD_MBFP_WRAPPER(64, 32, 10)
      HIGHBD_MBFP_WRAPPER(32, 64, 10)
      HIGHBD_MBFP_WRAPPER(32, 32, 10)
      HIGHBD_MBFP_WRAPPER(32, 16, 10)
      HIGHBD_MBFP_WRAPPER(16, 32, 10)
      HIGHBD_MBFP_WRAPPER(16, 16, 10)
      HIGHBD_MBFP_WRAPPER(8, 16, 10)
      HIGHBD_MBFP_WRAPPER(16, 8, 10)
      HIGHBD_MBFP_WRAPPER(8, 8, 10)
      HIGHBD_MBFP_WRAPPER(4, 8, 10)
      HIGHBD_MBFP_WRAPPER(8, 4, 10)
      HIGHBD_MBFP_WRAPPER(4, 4, 10)
      HIGHBD_MBFP_WRAPPER(64, 16, 10)
      HIGHBD_MBFP_WRAPPER(16, 64, 10)
      HIGHBD_MBFP_WRAPPER(32, 8, 10)
      HIGHBD_MBFP_WRAPPER(8, 32, 10)
      HIGHBD_MBFP_WRAPPER(16, 4, 10)
      HIGHBD_MBFP_WRAPPER(4, 16, 10)
      HIGHBD_MBFP_WRAPPER(64, 8, 10)
      HIGHBD_MBFP_WRAPPER(8, 64, 10)
      HIGHBD_MBFP_WRAPPER(32, 4, 10)
      HIGHBD_MBFP_WRAPPER(4, 32, 10)
      HIGHBD_MBFP_WRAPPER(64, 4, 10)
      HIGHBD_MBFP_WRAPPER(4, 64, 10)
      HIGHBD_SDSFP_WRAPPER(256, 256, 10)
      HIGHBD_SDSFP_WRAPPER(256, 128, 10)
      HIGHBD_SDSFP_WRAPPER(128, 256, 10)
      HIGHBD_SDSFP_WRAPPER(128, 128, 10);
      HIGHBD_SDSFP_WRAPPER(128, 64, 10);
      HIGHBD_SDSFP_WRAPPER(64, 128, 10);
      HIGHBD_SDSFP_WRAPPER(64, 64, 10);
      HIGHBD_SDSFP_WRAPPER(64, 32, 10);
      HIGHBD_SDSFP_WRAPPER(64, 16, 10);
      HIGHBD_SDSFP_WRAPPER(32, 64, 10);
      HIGHBD_SDSFP_WRAPPER(32, 32, 10);
      HIGHBD_SDSFP_WRAPPER(32, 16, 10);
      HIGHBD_SDSFP_WRAPPER(32, 8, 10);
      HIGHBD_SDSFP_WRAPPER(16, 64, 10);
      HIGHBD_SDSFP_WRAPPER(16, 32, 10);
      HIGHBD_SDSFP_WRAPPER(16, 16, 10);
      HIGHBD_SDSFP_WRAPPER(16, 8, 10);
      HIGHBD_SDSFP_WRAPPER(8, 16, 10);
      HIGHBD_SDSFP_WRAPPER(8, 8, 10);
      HIGHBD_SDSFP_WRAPPER(4, 16, 10);
      HIGHBD_SDSFP_WRAPPER(4, 8, 10);
      HIGHBD_SDSFP_WRAPPER(8, 32, 10);
      HIGHBD_SDSFP_WRAPPER(64, 8, 10)
      HIGHBD_SDSFP_WRAPPER(8, 64, 10)
      HIGHBD_SDSFP_WRAPPER(32, 4, 10)
      HIGHBD_SDSFP_WRAPPER(4, 32, 10)
      HIGHBD_SDSFP_WRAPPER(64, 4, 10)
      HIGHBD_SDSFP_WRAPPER(4, 64, 10)
      break;

    case AVM_BITS_12:
      HIGHBD_BFP_WRAPPER(64, 16, 12)
      HIGHBD_BFP_WRAPPER(16, 64, 12)
      HIGHBD_BFP_WRAPPER(32, 8, 12)
      HIGHBD_BFP_WRAPPER(8, 32, 12)
      HIGHBD_BFP_WRAPPER(16, 4, 12)
      HIGHBD_BFP_WRAPPER(4, 16, 12)
      HIGHBD_BFP_WRAPPER(32, 16, 12)
      HIGHBD_BFP_WRAPPER(16, 32, 12)
      HIGHBD_BFP_WRAPPER(64, 32, 12)
      HIGHBD_BFP_WRAPPER(32, 64, 12)
      HIGHBD_BFP_WRAPPER(32, 32, 12)
      HIGHBD_BFP_WRAPPER(64, 64, 12)
      HIGHBD_BFP_WRAPPER(16, 16, 12)
      HIGHBD_BFP_WRAPPER(16, 8, 12)
      HIGHBD_BFP_WRAPPER(8, 16, 12)
      HIGHBD_BFP_WRAPPER(8, 8, 12)
      HIGHBD_BFP_WRAPPER(8, 4, 12)
      HIGHBD_BFP_WRAPPER(4, 8, 12)
      HIGHBD_BFP_WRAPPER(4, 4, 12)
      HIGHBD_BFP_WRAPPER(128, 128, 12)
      HIGHBD_BFP_WRAPPER(128, 64, 12)
      HIGHBD_BFP_WRAPPER(64, 128, 12)
      HIGHBD_BFP_WRAPPER(64, 8, 12)
      HIGHBD_BFP_WRAPPER(8, 64, 12)
      HIGHBD_BFP_WRAPPER(32, 4, 12)
      HIGHBD_BFP_WRAPPER(4, 32, 12)
      HIGHBD_BFP_WRAPPER(64, 4, 12)
      HIGHBD_BFP_WRAPPER(4, 64, 12)
      HIGHBD_BFP_WRAPPER(128, 256, 12)
      HIGHBD_BFP_WRAPPER(256, 128, 12)
      HIGHBD_BFP_WRAPPER(256, 256, 12)

      HIGHBD_MBFP_WRAPPER(128, 256, 12)
      HIGHBD_MBFP_WRAPPER(256, 128, 12)
      HIGHBD_MBFP_WRAPPER(256, 256, 12)
      HIGHBD_MBFP_WRAPPER(128, 128, 12)
      HIGHBD_MBFP_WRAPPER(128, 64, 12)
      HIGHBD_MBFP_WRAPPER(64, 128, 12)
      HIGHBD_MBFP_WRAPPER(64, 64, 12)
      HIGHBD_MBFP_WRAPPER(64, 32, 12)
      HIGHBD_MBFP_WRAPPER(32, 64, 12)
      HIGHBD_MBFP_WRAPPER(32, 32, 12)
      HIGHBD_MBFP_WRAPPER(32, 16, 12)
      HIGHBD_MBFP_WRAPPER(16, 32, 12)
      HIGHBD_MBFP_WRAPPER(16, 16, 12)
      HIGHBD_MBFP_WRAPPER(8, 16, 12)
      HIGHBD_MBFP_WRAPPER(16, 8, 12)
      HIGHBD_MBFP_WRAPPER(8, 8, 12)
      HIGHBD_MBFP_WRAPPER(4, 8, 12)
      HIGHBD_MBFP_WRAPPER(8, 4, 12)
      HIGHBD_MBFP_WRAPPER(4, 4, 12)
      HIGHBD_MBFP_WRAPPER(64, 16, 12)
      HIGHBD_MBFP_WRAPPER(16, 64, 12)
      HIGHBD_MBFP_WRAPPER(32, 8, 12)
      HIGHBD_MBFP_WRAPPER(8, 32, 12)
      HIGHBD_MBFP_WRAPPER(16, 4, 12)
      HIGHBD_MBFP_WRAPPER(4, 16, 12)
      HIGHBD_MBFP_WRAPPER(64, 8, 12)
      HIGHBD_MBFP_WRAPPER(8, 64, 12)
      HIGHBD_MBFP_WRAPPER(32, 4, 12)
      HIGHBD_MBFP_WRAPPER(4, 32, 12)
      HIGHBD_MBFP_WRAPPER(64, 4, 12)
      HIGHBD_MBFP_WRAPPER(4, 64, 12)
      HIGHBD_SDSFP_WRAPPER(256, 256, 12)
      HIGHBD_SDSFP_WRAPPER(256, 128, 12)
      HIGHBD_SDSFP_WRAPPER(128, 256, 12)
      HIGHBD_SDSFP_WRAPPER(128, 128, 12);
      HIGHBD_SDSFP_WRAPPER(128, 64, 12);
      HIGHBD_SDSFP_WRAPPER(64, 128, 12);
      HIGHBD_SDSFP_WRAPPER(64, 64, 12);
      HIGHBD_SDSFP_WRAPPER(64, 32, 12);
      HIGHBD_SDSFP_WRAPPER(64, 16, 12);
      HIGHBD_SDSFP_WRAPPER(32, 64, 12);
      HIGHBD_SDSFP_WRAPPER(32, 32, 12);
      HIGHBD_SDSFP_WRAPPER(32, 16, 12);
      HIGHBD_SDSFP_WRAPPER(32, 8, 12);
      HIGHBD_SDSFP_WRAPPER(16, 64, 12);
      HIGHBD_SDSFP_WRAPPER(16, 32, 12);
      HIGHBD_SDSFP_WRAPPER(16, 16, 12);
      HIGHBD_SDSFP_WRAPPER(16, 8, 12);
      HIGHBD_SDSFP_WRAPPER(8, 16, 12);
      HIGHBD_SDSFP_WRAPPER(8, 8, 12);
      HIGHBD_SDSFP_WRAPPER(4, 16, 12);
      HIGHBD_SDSFP_WRAPPER(4, 8, 12);
      HIGHBD_SDSFP_WRAPPER(8, 32, 12);
      HIGHBD_SDSFP_WRAPPER(64, 8, 12)
      HIGHBD_SDSFP_WRAPPER(8, 64, 12)
      HIGHBD_SDSFP_WRAPPER(32, 4, 12)
      HIGHBD_SDSFP_WRAPPER(4, 32, 12)
      HIGHBD_SDSFP_WRAPPER(64, 4, 12)
      HIGHBD_SDSFP_WRAPPER(4, 64, 12)
      break;

    default:
      assert(0 &&
             "cm->seq_params.bit_depth should be AVM_BITS_8, "
             "AVM_BITS_10 or AVM_BITS_12");
  }
}

static AVM_INLINE void copy_frame_prob_info(AV2_COMP *cpi) {
  FrameProbInfo *const frame_probs = &cpi->frame_probs;
  if (cpi->sf.tx_sf.tx_type_search.prune_tx_type_using_stats) {
    av2_copy(frame_probs->tx_type_probs, av2_default_tx_type_probs);
  }
  if (cpi->sf.inter_sf.prune_warped_prob_thresh > 0 ||
      cpi->sf.inter_sf.prune_warpmv_prob_thresh > 0) {
    av2_copy(frame_probs->warped_probs, av2_default_warped_probs);
  }
}

static AVM_INLINE int combine_prior_with_tpl_boost(double min_factor,
                                                   double max_factor,
                                                   int prior_boost,
                                                   int tpl_boost,
                                                   int frames_to_key) {
  double factor = sqrt((double)frames_to_key);
  double range = max_factor - min_factor;
  factor = AVMMIN(factor, max_factor);
  factor = AVMMAX(factor, min_factor);
  factor -= min_factor;
  int boost =
      (int)((factor * prior_boost + (range - factor) * tpl_boost) / range);
  return boost;
}

static AVM_INLINE void set_size_independent_vars(AV2_COMP *cpi) {
  int i;
  AV2_COMMON *const cm = &cpi->common;
  for (i = 0; i < INTER_REFS_PER_FRAME; ++i) {
    cm->global_motion[i] = default_warp_params;
  }
  cpi->gm_info.search_done = 0;

  av2_set_speed_features_framesize_independent(cpi, cpi->speed);
  av2_set_rd_speed_thresholds(cpi);
  cm->features.interp_filter = SWITCHABLE;
  cm->features.opfl_refine_type = REFINE_SWITCHABLE;
}

static AVM_INLINE void release_scaled_references(AV2_COMP *cpi) {
  // TODO(isbs): only refresh the necessary frames, rather than all of them
  for (int i = 0; i < INTER_REFS_PER_FRAME; ++i) {
    RefCntBuffer *const buf = cpi->scaled_ref_buf[i];
    if (buf != NULL) {
      --buf->ref_count;
      cpi->scaled_ref_buf[i] = NULL;
    }
  }
}

// Refresh reference frame buffers according to refresh_frame_flags.
static AVM_INLINE void refresh_reference_frames(AV2_COMP *cpi) {
  AV2_COMMON *const cm = &cpi->common;
  const bool observe_decoder_model =
      cpi->level_params.keep_level_stats && !is_stat_generation_stage(cpi);

  // Don't clear is_restricted for bridge frames - they should maintain
  // the restricted status inherited from their reference frame
  if (!cm->bridge_frame_info.is_bridge_frame) {
    cm->cur_frame->is_restricted = false;
  }

  if (!cm->bru.enabled) {
    int first_ref_index;
    const bool clear_multiple_insert_in_one =
        av2_frame_clears_multiple_inserted_in_one(
            cm->current_frame.refresh_frame_flags, cm->current_frame.frame_type,
            &first_ref_index);
    int marked = 0;
    for (int ref_frame = 0; ref_frame < cm->seq_params.ref_frames;
         ref_frame++) {
      if (((cm->current_frame.refresh_frame_flags >> ref_frame) & 1) == 1) {
        if (observe_decoder_model) {
          av2_decoder_model_observe_displaced_output_for_operating_points(
              cpi, ref_frame);
        }
        if (av2_skip_reference_buffer_update(clear_multiple_insert_in_one,
                                             ref_frame, first_ref_index) &&
            marked) {
          if (cm->ref_frame_map[ref_frame] != NULL) {
            --cm->ref_frame_map[ref_frame]->ref_count;
            cm->ref_frame_map[ref_frame] = NULL;
          }
        } else {
          assign_frame_buffer_p(&cm->ref_frame_map[ref_frame], cm->cur_frame);
          marked = 1;
        }
        if (observe_decoder_model) {
          av2_decoder_model_mirror_ref_buffer_for_operating_points(cpi,
                                                                   ref_frame);
        }
      }
    }
  } else if (observe_decoder_model) {
    // bru_swap_common() has already replaced the encoder buffer in place.
    // The model's VBI and private presentation descriptor still identify the
    // displaced decoded generation, so observe its output before mirroring the
    // reference update into the model below.
    for (int ref_frame = 0; ref_frame < cm->seq_params.ref_frames;
         ++ref_frame) {
      if ((cm->current_frame.refresh_frame_flags >> ref_frame) & 1) {
        av2_decoder_model_observe_displaced_output_for_operating_points(
            cpi, ref_frame);
        av2_decoder_model_mirror_ref_buffer_for_operating_points(cpi,
                                                                 ref_frame);
      }
    }
  }

  if (observe_decoder_model) {
    av2_decoder_model_update_buffer_and_finish_frame_decode_for_operating_points(
        cpi);
  }
}

static AVM_INLINE void update_subgop_stats(
    const GF_GROUP *const gf_group, SubGOPStatsEnc *const subgop_stats,
    const OrderHintInfo *const order_hint_info, int key_freq_max,
    unsigned int enable_subgop_stats) {
  (void)key_freq_max;
  if (!enable_subgop_stats) return;
  int max_order_hint = 1 << (order_hint_info->order_hint_bits_minus_1 + 1);
  (void)max_order_hint;
  assert(key_freq_max <= max_order_hint + 1);
  subgop_stats->pyramid_level[subgop_stats->stat_count] =
      gf_group->layer_depth[gf_group->index];
  subgop_stats->is_filtered[subgop_stats->stat_count] =
      gf_group->is_filtered[gf_group->index];
  assert(subgop_stats->stat_count < MAX_SUBGOP_STATS_SIZE);
  subgop_stats->stat_count++;
}

static AVM_INLINE void update_subgop_ref_stats(
    SubGOPStatsEnc *const subgop_stats, unsigned int enable_subgop_stats,
    int ref_frame, int is_valid_ref_frame, int pyramid_level, int disp_order,
    int num_references) {
  if (!enable_subgop_stats) return;
  assert(subgop_stats->stat_count < MAX_SUBGOP_STATS_SIZE);
  int stat_idx = subgop_stats->stat_count - 1;
  subgop_stats->is_valid_ref_frame[stat_idx][ref_frame] = is_valid_ref_frame;
  subgop_stats->ref_frame_pyr_level[stat_idx][ref_frame] = pyramid_level;
  subgop_stats->ref_frame_disp_order[stat_idx][ref_frame] = disp_order;
  subgop_stats->num_references[stat_idx] = num_references;
}

void av2_update_film_grain_parameters(struct AV2_COMP *cpi,
                                      const AV2EncoderConfig *oxcf);

void reset_film_grain_chroma_params(avm_film_grain_t *pars);

void av2_scale_references(AV2_COMP *cpi, const InterpFilter filter,
                          const int phase, const int use_optimized_scaler);

void av2_setup_frame(AV2_COMP *cpi);

// Config-time part of the TWO_PASS_PART_FAST predicate.
// TODO(Yeqing): Extend to intra/key frames and drop the all_intra guard.
static INLINE bool av2_wants_two_pass_partition(const AV2EncoderConfig *oxcf) {
  const int all_intra =
      oxcf->kf_cfg.key_freq_max == 0 && oxcf->kf_cfg.key_freq_min == 0;
  if (oxcf->mode != GOOD || all_intra) return false;
  if (oxcf->speed >= 4) return true;
  if (oxcf->speed == 3) {
    const int is_2160p_or_larger =
        AVMMIN(oxcf->frm_dim_cfg.width, oxcf->frm_dim_cfg.height) >= 2160;
    return is_2160p_or_larger;
  }
  return false;
}

BLOCK_SIZE av2_select_sb_size(const AV2_COMP *const cpi);
void set_ard_active_map(AV2_COMP *cpi);

void av2_apply_active_map(AV2_COMP *cpi);

void av2_determine_sc_tools_with_encoding(AV2_COMP *cpi, const int q_orig);

void av2_set_size_dependent_vars(AV2_COMP *cpi, int *q, int *bottom_index,
                                 int *top_index);

void av2_finalize_encoded_frame(AV2_COMP *const cpi);

int av2_is_integer_mv(const YV12_BUFFER_CONFIG *cur_picture,
                      const YV12_BUFFER_CONFIG *last_picture,
                      ForceIntegerMVInfo *const force_intpel_info);

void av2_set_mb_ssim_rdmult_scaling(AV2_COMP *cpi);

void active_region_detection(AV2_COMP *cpi,
                             const YV12_BUFFER_CONFIG *cur_picture,
                             const YV12_BUFFER_CONFIG *last_picture);

static AVM_INLINE void av2_set_seq_tile_info(SequenceHeader *const seq_params,
                                             const AV2EncoderConfig *oxcf) {
  const TileConfig *const tile_cfg = &oxcf->tile_cfg;
  TileInfoSyntax *tile_params = &seq_params->tile_params;
  CommonTileParams *tiles = &seq_params->tile_params.tile_info;
  // For uniform tile spacing or if resize is disabled we currently do not
  // need to change tiling config per frame, except for dynamic RPR modes where
  // uniform tile columns are scaled down proportionally with frame width. This
  // is an encoder side choice and can be changed later.
  // For BRU, tile info can change from frame-to-frame, so encoder allows tile
  // info to change.
  tile_params->allow_tile_info_change =
      !(oxcf->resize_cfg.resize_mode == RESIZE_NONE ||
        oxcf->tile_cfg.tile_width_count == 0 ||
        oxcf->tile_cfg.tile_height_count == 0) ||
      (oxcf->tool_cfg.enable_bru > 0) ||
      (is_dynamic_resize_mode(oxcf->resize_cfg.resize_mode) &&
       oxcf->tile_cfg.tile_columns > 0);
  int i, start_sb;
  av2_get_seq_tile_limits(tile_params, seq_params->max_frame_height,
                          seq_params->max_frame_width,
                          seq_params->mib_size_log2, seq_params->mib_size_log2,
                          seq_params->seq_max_level_idx, seq_params->seq_tier);

  if (tile_cfg->tile_width_count == 0 || tile_cfg->tile_height_count == 0) {
    tiles->uniform_spacing = 1;
    tiles->log2_cols = AVMMAX(tile_cfg->tile_columns, tiles->min_log2_cols);
    tiles->log2_cols = AVMMIN(tiles->log2_cols, tiles->max_log2_cols);
  } else {
    int sb_cols = tiles->sb_cols;
    int size_sb, j = 0;
    tiles->uniform_spacing = 0;
    for (i = 0, start_sb = 0; start_sb < sb_cols && i < MAX_TILE_COLS; i++) {
      tiles->col_start_sb[i] = start_sb;
      size_sb = tile_cfg->tile_widths[j++];
      if (j >= tile_cfg->tile_width_count) j = 0;
      start_sb += AVMMIN(size_sb, tiles->max_width_sb);
    }
    assert(start_sb >= sb_cols);
    tiles->cols = i;
    tiles->col_start_sb[i] = sb_cols;
  }
  av2_calculate_tile_cols(tiles);

  // configure tile rows
  if (tiles->uniform_spacing) {
    tiles->log2_rows = AVMMAX(tile_cfg->tile_rows, tiles->min_log2_rows);
    tiles->log2_rows = AVMMIN(tiles->log2_rows, tiles->max_log2_rows);
  } else {
    int sb_rows = tiles->sb_rows;
    int size_sb, j = 0;
    for (i = 0, start_sb = 0; start_sb < sb_rows && i < MAX_TILE_ROWS; i++) {
      tiles->row_start_sb[i] = start_sb;
      size_sb = tile_cfg->tile_heights[j++];
      if (j >= tile_cfg->tile_height_count) j = 0;
      start_sb += AVMMIN(size_sb, tiles->max_height_sb);
    }
    assert(start_sb >= sb_rows);
    tiles->rows = i;
    tiles->row_start_sb[i] = sb_rows;
  }
  av2_calculate_tile_rows(tiles);
}

static AVM_INLINE void av2_set_tile_info(AV2_COMMON *const cm,
                                         const TileConfig *const tile_cfg,
                                         RESIZE_MODE resize_mode) {
  const CommonModeInfoParams *const mi_params = &cm->mi_params;
  CommonTileParams *const tiles = &cm->tiles;
  int i, start_sb;

  av2_get_tile_limits(tiles, mi_params->mi_rows, mi_params->mi_cols,
                      cm->mib_size_log2, cm->seq_params.mib_size_log2,
                      cm->seq_params.seq_max_level_idx,
                      cm->seq_params.seq_tier);

  int sb_size_scale = 1;
  // Intra frame force to use SB size as 128x128 when encoder is configured with
  // max SB size as 256x256. Since in non-uniform tile spacing tile size is
  // calculated based on the SB size, the tile size of intra and inter frames do
  // not match. Hence, this scaling factor is used to adjust tile configuration
  // for intra frames to be identical with inter frames.
  if (frame_is_intra_only(cm) && cm->seq_params.sb_size == BLOCK_256X256 &&
      cm->sb_size == BLOCK_128X128)
    sb_size_scale = 2;

  // configure tile columns
  if ((cm->bru.enabled && cm->bru.frame_inactive_flag) ||
      cm->bridge_frame_info.is_bridge_frame) {
    tiles->uniform_spacing = 1;
    tiles->log2_cols = 0;
    tiles->log2_rows = 0;
  } else if (tile_cfg->tile_width_count == 0 ||
             tile_cfg->tile_height_count == 0) {
    tiles->uniform_spacing = 1;
    int req_log2_cols = tile_cfg->tile_columns;
    if (is_dynamic_resize_mode(resize_mode) && req_log2_cols > 0 &&
        (!cm->seq_params.seq_tile_info_present_flag ||
         cm->seq_params.tile_params.allow_tile_info_change) &&
        cm->width > 0 && cm->seq_params.max_frame_width > 0) {
      // Scale uniform tile columns down proportionally with frame width so
      // downscaled frames maintain comparable tile width.
      int w_eff = cm->width;
      while (req_log2_cols > 0 && w_eff * 2 <= cm->seq_params.max_frame_width) {
        req_log2_cols--;
        w_eff *= 2;
      }
    }
    tiles->log2_cols = AVMMAX(req_log2_cols, tiles->min_log2_cols);
    tiles->log2_cols = AVMMIN(tiles->log2_cols, tiles->max_log2_cols);
  } else {
    int sb_cols = tiles->sb_cols;
    int size_sb, j = 0;
    tiles->uniform_spacing = 0;
    for (i = 0, start_sb = 0; start_sb < sb_cols && i < MAX_TILE_COLS; i++) {
      tiles->col_start_sb[i] = start_sb;
      size_sb = tile_cfg->tile_widths[j++] * sb_size_scale;
      if (j >= tile_cfg->tile_width_count) j = 0;
      start_sb += AVMMIN(size_sb, tiles->max_width_sb);
    }
    assert(start_sb >= sb_cols);
    tiles->cols = i;
    tiles->col_start_sb[i] = sb_cols;
  }
  av2_calculate_tile_cols(tiles);

  // configure tile rows
  if (tiles->uniform_spacing) {
    // add BRU condition here, not affect the result but make the code
    // consistent
    if (!cm->bru.enabled || !cm->bru.frame_inactive_flag) {
      tiles->log2_rows = AVMMAX(tile_cfg->tile_rows, tiles->min_log2_rows);
      tiles->log2_rows = AVMMIN(tiles->log2_rows, tiles->max_log2_rows);
    }
  } else {
    int sb_rows = tiles->sb_rows;
    int size_sb, j = 0;
    for (i = 0, start_sb = 0; start_sb < sb_rows && i < MAX_TILE_ROWS; i++) {
      tiles->row_start_sb[i] = start_sb;
      size_sb = tile_cfg->tile_heights[j++] * sb_size_scale;
      if (j >= tile_cfg->tile_height_count) j = 0;
      start_sb += AVMMIN(size_sb, tiles->max_height_sb);
    }
    assert(start_sb >= sb_rows);
    tiles->rows = i;
    tiles->row_start_sb[i] = sb_rows;
  }
  av2_calculate_tile_rows(tiles);
}

void reallocate_sb_size_dependent_buffers(AV2_COMP *cpi);
#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_ENCODER_ENCODER_UTILS_H_
