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

#include "av2/encoder/tune_vmaf.h"

#include "avm_dsp/avm_dsp_common.h"
#include "avm_dsp/psnr.h"
#include "avm_ports/system_state.h"
#include "av2/common/resize.h"
#include "av2/encoder/extend.h"
#include "av2/encoder/lookahead.h"
#include "av2/encoder/rdopt.h"
#include "config/avm_scale_rtcd.h"

static const double kBaselineVmaf = 97.42773;

static double get_layer_value(const double *array, int layer) {
  while (array[layer] < 0.0 && layer > 0) layer--;
  return AVMMAX(array[layer], 0.0);
}

static void motion_search(AV2_COMP *cpi, const YV12_BUFFER_CONFIG *src,
                          const YV12_BUFFER_CONFIG *ref,
                          const BLOCK_SIZE block_size, const int mb_row,
                          const int mb_col,
                          const search_site_config *search_site_cfg,
                          FULLPEL_MV *ref_mv) {
  // Block information (ONLY Y-plane is used for motion search).
  const int mb_height = block_size_high[block_size];
  const int mb_width = block_size_wide[block_size];
  const int y_offset = mb_row * mb_height * src->y_stride + mb_col * mb_width;
  const int ref_y_offset =
      mb_row * mb_height * ref->y_stride + mb_col * mb_width;

  // Save input state.
  MACROBLOCK *const mb = &cpi->td.mb;
  MACROBLOCKD *const mbd = &mb->e_mbd;
  const struct buf_2d ori_src_buf = mb->plane[0].src;
  const struct buf_2d ori_pre_buf = mbd->plane[0].pre[0];

  // Parameters used for motion search.
  FULLPEL_MOTION_SEARCH_PARAMS full_ms_params;
  const SEARCH_METHODS search_method = NSTEP;
  const int step_param =
      av2_init_search_range(AVMMAX(src->y_crop_width, src->y_crop_height),
                            cpi->oxcf.tool_cfg.enable_high_motion);

  // Baseline position for motion search (used for rate distortion comparison).
  const MV baseline_mv = kZeroMv;

  // Setup.
  mb->plane[0].src.buf = src->y_buffer + y_offset;
  mb->plane[0].src.stride = src->y_stride;
  mbd->plane[0].pre[0].buf = ref->y_buffer + ref_y_offset;
  mbd->plane[0].pre[0].stride = ref->y_stride;

  // Unused intermediate results for motion search.
  int cost_list[5];

  // Do motion search.
  // Only do full search on the entire block.
  av2_make_default_fullpel_ms_params(&full_ms_params, cpi, mb, block_size,
                                     &baseline_mv, MV_PRECISION_ONE_EIGHTH_PEL,
                                     0, NULL, /*fine_search_interval=*/0);
  full_ms_params.search_method = search_method;
  full_ms_params.search_sites = search_site_cfg;
  av2_full_pixel_search(*ref_mv, &full_ms_params, step_param,
                        cond_cost_list(cpi, cost_list), ref_mv, NULL);

  // Restore input state.
  mb->plane[0].src = ori_src_buf;
  mbd->plane[0].pre[0] = ori_pre_buf;
}

static unsigned int residual_variance(const AV2_COMP *cpi,
                                      const YV12_BUFFER_CONFIG *src,
                                      const YV12_BUFFER_CONFIG *ref,
                                      const BLOCK_SIZE block_size,
                                      const int mb_row, const int mb_col,
                                      FULLPEL_MV ref_mv, unsigned int *sse) {
  const int mb_height = block_size_high[block_size];
  const int mb_width = block_size_wide[block_size];
  const int src_stride = src->y_stride;
  const int ref_stride = ref->y_stride;
  const int src_offset = mb_row * mb_height * src_stride + mb_col * mb_width;
  const int ref_offset = mb_row * mb_height * ref_stride + mb_col * mb_width;
  const int mv_offset = ref_mv.row * ref_stride + ref_mv.col;
  const unsigned int var = cpi->fn_ptr[block_size].vf(
      ref->y_buffer + ref_offset + mv_offset, ref_stride,
      src->y_buffer + src_offset, src_stride, sse);
  return var;
}

static double frame_average_variance(const AV2_COMP *const cpi,
                                     const YV12_BUFFER_CONFIG *const frame) {
  const uint16_t *const y_buffer = frame->y_buffer;
  const int y_stride = frame->y_stride;
  const int width = frame->y_crop_width;
  const int height = frame->y_crop_height;
  const BLOCK_SIZE block_size = BLOCK_64X64;

  const int block_w = mi_size_wide[block_size] * 4;
  const int block_h = mi_size_high[block_size] * 4;
  int row, col;
  const int bit_depth = cpi->td.mb.e_mbd.bd;
  double var = 0.0, var_count = 0.0;

  // Loop through each block.
  for (row = 0; row < height / block_h; ++row) {
    for (col = 0; col < width / block_w; ++col) {
      struct buf_2d buf;
      const int row_offset_y = row * block_h;
      const int col_offset_y = col * block_w;
      buf.buf = (uint16_t *)y_buffer + row_offset_y * y_stride + col_offset_y;
      buf.stride = y_stride;

      var +=
          av2_high_get_sby_perpixel_variance(cpi, &buf, block_size, bit_depth);
      var_count += 1.0;
    }
  }
  if (var_count == 0.0) {
    if (width <= 0 || height <= 0) return 0.0;
    double sum = 0.0;
    double sum_sq = 0.0;
    const double n = (double)width * (double)height;
    for (row = 0; row < height; ++row) {
      const uint16_t *const row_ptr = y_buffer + row * y_stride;
      for (col = 0; col < width; ++col) {
        const double px = (double)row_ptr[col];
        sum += px;
        sum_sq += px * px;
      }
    }
    const double mean = sum / n;
    const double scale = (double)(1 << (2 * (bit_depth - 8)));
    return AVMMAX(sum_sq / n - mean * mean, 0.0) / scale;
  }
  var /= var_count;
  return var;
}

static int residual_frame_average_variance(AV2_COMP *cpi,
                                           const YV12_BUFFER_CONFIG *src,
                                           const YV12_BUFFER_CONFIG *ref,
                                           FULLPEL_MV **mvs,
                                           double *out_variance) {
  if (ref == NULL) {
    *out_variance = frame_average_variance(cpi, src);
    return 0;
  }
  const BLOCK_SIZE block_size = BLOCK_16X16;
  const int frame_height = src->y_crop_height;
  const int frame_width = src->y_crop_width;
  const int mb_height = block_size_high[block_size];
  const int mb_width = block_size_wide[block_size];
  const int mb_rows = (frame_height + mb_height - 1) / mb_height;
  const int mb_cols = (frame_width + mb_width - 1) / mb_width;
  const int num_planes = av2_num_planes(&cpi->common);
  const int mi_h = mi_size_high_log2[block_size];
  const int mi_w = mi_size_wide_log2[block_size];
  assert(num_planes >= 1 && num_planes <= MAX_MB_PLANE);

  bool do_motion_search = false;
  if (*mvs == NULL) {
    do_motion_search = true;
    *mvs = (FULLPEL_MV *)avm_calloc(mb_rows * mb_cols, sizeof(**mvs));
    if (*mvs == NULL) return -1;
  }

  // Save input state.
  MACROBLOCK *const mb = &cpi->td.mb;
  MACROBLOCKD *const mbd = &mb->e_mbd;
  uint16_t *input_buffer[MAX_MB_PLANE];
  for (int i = 0; i < num_planes; i++) {
    input_buffer[i] = mbd->plane[i].pre[0].buf;
  }
  MB_MODE_INFO **input_mb_mode_info = mbd->mi;
  const FullMvLimits ori_mv_limits = mb->mv_limits;
  MB_MODE_INFO tmp_mbmi;
  memset(&tmp_mbmi, 0, sizeof(tmp_mbmi));
  tmp_mbmi.motion_mode = SIMPLE_TRANSLATION;
  MB_MODE_INFO *tmp_mbmi_ptr = &tmp_mbmi;
  mbd->mi = &tmp_mbmi_ptr;

  CommonModeInfoParams ref_mi_params = cpi->common.mi_params;
  ref_mi_params.mi_rows = (frame_height + MI_SIZE - 1) >> MI_SIZE_LOG2;
  ref_mi_params.mi_cols = (frame_width + MI_SIZE - 1) >> MI_SIZE_LOG2;

  const search_site_config *search_site_cfg =
      &cpi->mv_search_params.search_site_cfg[SS_CFG_FPF][NSTEP];
  search_site_config local_search_site_cfg;
  if (do_motion_search && search_site_cfg->stride != ref->y_stride) {
    av2_init_motion_fpf(&local_search_site_cfg,
                        cpi->oxcf.tool_cfg.enable_high_motion, ref->y_stride);
    search_site_cfg = &local_search_site_cfg;
  }

  uint64_t variance = 0;
  // Perform temporal filtering block by block.
  for (int mb_row = 0; mb_row < mb_rows; mb_row++) {
    av2_set_mv_row_limits(&ref_mi_params, &mb->mv_limits, (mb_row << mi_h),
                          (mb_height >> MI_SIZE_LOG2),
                          cpi->oxcf.border_in_pixels);
    for (int mb_col = 0; mb_col < mb_cols; mb_col++) {
      av2_set_mv_col_limits(&ref_mi_params, &mb->mv_limits, (mb_col << mi_w),
                            (mb_width >> MI_SIZE_LOG2),
                            cpi->oxcf.border_in_pixels);
      FULLPEL_MV *ref_mv = &(*mvs)[mb_col + mb_row * mb_cols];
      if (do_motion_search) {
        motion_search(cpi, src, ref, block_size, mb_row, mb_col,
                      search_site_cfg, ref_mv);
      }
      unsigned int mv_sse;
      const unsigned int blk_var = residual_variance(
          cpi, src, ref, block_size, mb_row, mb_col, *ref_mv, &mv_sse);
      variance += blk_var;
    }
  }

  // Restore input state
  for (int i = 0; i < num_planes; i++) {
    mbd->plane[i].pre[0].buf = input_buffer[i];
  }
  mbd->mi = input_mb_mode_info;
  mb->mv_limits = ori_mv_limits;
  *out_variance = (double)variance / (double)(mb_rows * mb_cols);
  return 0;
}

// TODO(sdeng): Add the SIMD implementation.
static AVM_INLINE void highbd_unsharp_rect(const uint16_t *source,
                                           int source_stride,
                                           const uint16_t *blurred,
                                           int blurred_stride, uint16_t *dst,
                                           int dst_stride, int w, int h,
                                           double amount, int bit_depth) {
  const int max_value = (1 << bit_depth) - 1;
  for (int i = 0; i < h; ++i) {
    for (int j = 0; j < w; ++j) {
      const double val =
          (double)source[j] + amount * ((double)source[j] - (double)blurred[j]);
      dst[j] = (uint16_t)clamp((int)(val + 0.5), 0, max_value);
    }
    source += source_stride;
    blurred += blurred_stride;
    dst += dst_stride;
  }
}

static AVM_INLINE void unsharp(const AV2_COMP *const cpi,
                               const YV12_BUFFER_CONFIG *source,
                               const YV12_BUFFER_CONFIG *blurred,
                               const YV12_BUFFER_CONFIG *dst, double amount) {
  const int bit_depth = cpi->td.mb.e_mbd.bd;
  assert(dst->y_crop_width == source->y_crop_width &&
         dst->y_crop_height == source->y_crop_height);
  highbd_unsharp_rect(source->y_buffer, source->y_stride, blurred->y_buffer,
                      blurred->y_stride, dst->y_buffer, dst->y_stride,
                      source->y_crop_width, source->y_crop_height, amount,
                      bit_depth);
}

static AVM_INLINE void extend_y_plane_from_crop(YV12_BUFFER_CONFIG *buf) {
  const int er_y =
      AVMMAX(buf->y_width + buf->border, ALIGN_POWER_OF_TWO(buf->y_width, 6)) -
      buf->y_crop_width;
  const int eb_y = AVMMAX(buf->y_height + buf->border,
                          ALIGN_POWER_OF_TWO(buf->y_height, 6)) -
                   buf->y_crop_height;
  avm_extend_plane_high(buf->y_buffer, buf->y_stride, buf->y_crop_width,
                        buf->y_crop_height, buf->border, buf->border, eb_y,
                        er_y);
}

// 8-tap Gaussian convolution filter with sigma = 1.0, sums to 128,
// all co-efficients must be even.
// Padded with one extra element because AVX2/AVX-512 6-tap convolution reads 8
// int16_t elements starting at filter + 1.
DECLARE_ALIGNED(16, static const int16_t, gauss_filter[9]) = { 0, 8, 30, 52, 30,
                                                               8, 0, 0,  0 };
static AVM_INLINE void gaussian_blur(const int bit_depth,
                                     const YV12_BUFFER_CONFIG *source,
                                     const YV12_BUFFER_CONFIG *dst) {
  const int block_size = BLOCK_128X128;
  const int block_w = mi_size_wide[block_size] * 4;
  const int block_h = mi_size_high[block_size] * 4;
  assert(dst->y_crop_width == source->y_crop_width &&
         dst->y_crop_height == source->y_crop_height);
  const int num_cols = (dst->y_width + block_w - 1) / block_w;
  const int num_rows = (dst->y_height + block_h - 1) / block_h;
  int row, col;

  ConvolveParams conv_params = get_conv_params(0, 0, bit_depth);
  InterpFilterParams filter = { .filter_ptr = gauss_filter,
                                .taps = 8,
                                .interp_filter = EIGHTTAP_REGULAR };

  for (row = 0; row < num_rows; ++row) {
    for (col = 0; col < num_cols; ++col) {
      const int row_offset_y = row * block_h;
      const int col_offset_y = col * block_w;

      uint16_t *src_buf =
          source->y_buffer + row_offset_y * source->y_stride + col_offset_y;
      uint16_t *dst_buf =
          dst->y_buffer + row_offset_y * dst->y_stride + col_offset_y;

      av2_highbd_convolve_2d_sr(src_buf, source->y_stride, dst_buf,
                                dst->y_stride, block_w, block_h, &filter,
                                &filter, 0, 0, &conv_params, bit_depth);
    }
  }
}

static AVM_INLINE double cal_approx_vmaf(const AV2_COMP *const cpi,
                                         double source_variance,
                                         YV12_BUFFER_CONFIG *const source,
                                         YV12_BUFFER_CONFIG *const sharpened) {
  if (source_variance <= 0.0) return 0.0;
  const int bit_depth = cpi->td.mb.e_mbd.bd;
  const bool cal_vmaf_neg =
      cpi->oxcf.tune_cfg.tuning == AVM_TUNE_VMAF_NEG_MAX_GAIN;
  double new_vmaf;

  avm_calc_vmaf(cpi->vmaf_info.vmaf_model, source, sharpened, bit_depth,
                cal_vmaf_neg, &new_vmaf);

  const double sharpened_var = frame_average_variance(cpi, sharpened);
  if (sharpened_var <= 0.0) return 0.0;
  return source_variance / sharpened_var * (new_vmaf - kBaselineVmaf);
}

static double find_best_frame_unsharp_amount_loop(
    const AV2_COMP *const cpi, YV12_BUFFER_CONFIG *const source,
    YV12_BUFFER_CONFIG *const blurred, YV12_BUFFER_CONFIG *const sharpened,
    double best_vmaf, const double baseline_variance,
    const double unsharp_amount_start, const double step_size,
    const int max_loop_count, const double max_amount) {
  const double min_amount = 0.0;
  int loop_count = 0;
  double approx_vmaf = best_vmaf;
  double unsharp_amount = unsharp_amount_start;
  do {
    best_vmaf = approx_vmaf;
    unsharp_amount += step_size;
    if (unsharp_amount > max_amount || unsharp_amount < min_amount) break;
    unsharp(cpi, source, blurred, sharpened, unsharp_amount);
    approx_vmaf = cal_approx_vmaf(cpi, baseline_variance, source, sharpened);

    loop_count++;
  } while (approx_vmaf > best_vmaf && loop_count < max_loop_count);
  unsharp_amount =
      approx_vmaf > best_vmaf ? unsharp_amount : unsharp_amount - step_size;
  return fclamp(unsharp_amount, min_amount, max_amount);
}

static int find_best_frame_unsharp_amount(
    const AV2_COMP *const cpi, YV12_BUFFER_CONFIG *const source,
    YV12_BUFFER_CONFIG *const blurred, const double unsharp_amount_start,
    const double step_size, const int max_loop_count,
    const double max_filter_amount, double *const out_unsharp_amount) {
  const AV2_COMMON *const cm = &cpi->common;
  const int width = source->y_crop_width;
  const int height = source->y_crop_height;
  YV12_BUFFER_CONFIG sharpened;
  memset(&sharpened, 0, sizeof(sharpened));
  if (avm_alloc_frame_buffer(&sharpened, width, height, source->subsampling_x,
                             source->subsampling_y, cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false)) {
    avm_free_frame_buffer(&sharpened);
    return -1;
  }

  const double baseline_variance = frame_average_variance(cpi, source);
  double unsharp_amount;
  if (unsharp_amount_start <= step_size) {
    unsharp_amount = find_best_frame_unsharp_amount_loop(
        cpi, source, blurred, &sharpened, 0.0, baseline_variance, 0.0,
        step_size, max_loop_count, max_filter_amount);
  } else {
    double a0 = unsharp_amount_start - step_size, a1 = unsharp_amount_start;
    double v0, v1;
    unsharp(cpi, source, blurred, &sharpened, a0);
    v0 = cal_approx_vmaf(cpi, baseline_variance, source, &sharpened);
    unsharp(cpi, source, blurred, &sharpened, a1);
    v1 = cal_approx_vmaf(cpi, baseline_variance, source, &sharpened);
    if (fabs(v0 - v1) < 0.01) {
      unsharp_amount = a0;
    } else if (v0 > v1) {
      unsharp_amount = find_best_frame_unsharp_amount_loop(
          cpi, source, blurred, &sharpened, v0, baseline_variance, a0,
          -step_size, max_loop_count, max_filter_amount);
    } else {
      unsharp_amount = find_best_frame_unsharp_amount_loop(
          cpi, source, blurred, &sharpened, v1, baseline_variance, a1,
          step_size, max_loop_count, max_filter_amount);
    }
  }

  avm_free_frame_buffer(&sharpened);
  *out_unsharp_amount = unsharp_amount;
  return 0;
}

int av2_vmaf_copy_source_frame(const AV2_COMP *cpi,
                               const YV12_BUFFER_CONFIG *src,
                               YV12_BUFFER_CONFIG *dst, bool alloc_pyramid) {
  if (avm_realloc_frame_buffer(dst, src->y_crop_width, src->y_crop_height,
                               src->subsampling_x, src->subsampling_y,
                               cpi->oxcf.border_in_pixels,
                               cpi->common.features.byte_alignment, NULL, NULL,
                               NULL, alloc_pyramid)) {
    return -1;
  }
  dst->bit_depth = src->bit_depth;
  dst->color_primaries = src->color_primaries;
  dst->transfer_characteristics = src->transfer_characteristics;
  dst->matrix_coefficients = src->matrix_coefficients;
  dst->monochrome = src->monochrome;
  dst->chroma_sample_position = src->chroma_sample_position;
  dst->color_range = src->color_range;
  dst->render_width = src->render_width;
  dst->render_height = src->render_height;
  dst->flags = src->flags;
  av2_copy_and_extend_frame(src, dst);
  avm_remove_metadata_from_frame_buffer(dst);
  if (src->metadata != NULL && src->metadata->metadata_array != NULL &&
      avm_copy_metadata_to_frame_buffer(dst, src->metadata)) {
    avm_free_frame_buffer(dst);
    return -1;
  }
  return 0;
}

YV12_BUFFER_CONFIG *av2_vmaf_neg_preprocessing(
    AV2_COMP *const cpi, YV12_BUFFER_CONFIG *const source) {
  avm_clear_system_state();
  AV2_COMMON *const cm = &cpi->common;
  const int bit_depth = cpi->td.mb.e_mbd.bd;
  const int width = source->y_crop_width;
  const int height = source->y_crop_height;
  if (!avm_is_vmaf_size_supported(width, height)) return source;

  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int layer_depth =
      AVMMIN(gf_group->layer_depth[gf_group->index], MAX_ARF_LAYERS - 1);
  const double best_frame_unsharp_amount =
      get_layer_value(cpi->vmaf_info.last_frame_unsharp_amount, layer_depth);

  if (best_frame_unsharp_amount <= 0.0) return source;

  YV12_BUFFER_CONFIG *const dst = &cpi->vmaf_info.neg_preprocessed_source;
  if (av2_vmaf_copy_source_frame(cpi, source, dst, cpi->alloc_pyramid)) {
    avm_clear_system_state();
    avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                       "Error allocating vmaf data");
  }

  YV12_BUFFER_CONFIG blurred;
  memset(&blurred, 0, sizeof(blurred));
  if (avm_alloc_frame_buffer(&blurred, width, height, source->subsampling_x,
                             source->subsampling_y, cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false)) {
    avm_free_frame_buffer(&blurred);
    avm_clear_system_state();
    avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                       "Error allocating vmaf data");
  }

  gaussian_blur(bit_depth, dst, &blurred);
  unsharp(cpi, dst, &blurred, dst, best_frame_unsharp_amount);
  extend_y_plane_from_crop(dst);
  avm_free_frame_buffer(&blurred);
  if (dst->y_pyramid) avm_invalidate_pyramid(dst->y_pyramid);
  if (dst->corners) av2_invalidate_corner_list(dst->corners);
  avm_clear_system_state();
  return dst;
}

int av2_vmaf_blk_preprocessing(AV2_COMP *const cpi,
                               YV12_BUFFER_CONFIG *const source) {
  avm_clear_system_state();
  const AV2_COMMON *const cm = &cpi->common;
  const int width = source->y_crop_width;
  const int height = source->y_crop_height;
  if (!avm_is_vmaf_size_supported(width, height)) return 0;
  const int bit_depth = cpi->td.mb.e_mbd.bd;

  int ret = -1;
  double *best_unsharp_amounts = NULL;
  YV12_BUFFER_CONFIG source_extended, blurred, source_block, blurred_block;
  memset(&blurred, 0, sizeof(blurred));
  memset(&source_extended, 0, sizeof(source_extended));
  memset(&source_block, 0, sizeof(source_block));
  memset(&blurred_block, 0, sizeof(blurred_block));

  if (avm_alloc_frame_buffer(&blurred, width, height, source->subsampling_x,
                             source->subsampling_y, cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false) ||
      avm_alloc_frame_buffer(&source_extended, width, height,
                             source->subsampling_x, source->subsampling_y,
                             cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false)) {
    goto cleanup;
  }

  av2_copy_and_extend_frame(source, &source_extended);
  gaussian_blur(bit_depth, &source_extended, &blurred);
  avm_free_frame_buffer(&source_extended);

  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int layer_depth =
      AVMMIN(gf_group->layer_depth[gf_group->index], MAX_ARF_LAYERS - 1);
  const double last_frame_unsharp_amount =
      get_layer_value(cpi->vmaf_info.last_frame_unsharp_amount, layer_depth);

  double best_frame_unsharp_amount = 0.0;
  if (find_best_frame_unsharp_amount(cpi, source, &blurred,
                                     last_frame_unsharp_amount, 0.05, 20, 1.01,
                                     &best_frame_unsharp_amount)) {
    goto cleanup;
  }

  cpi->vmaf_info.last_frame_unsharp_amount[layer_depth] =
      best_frame_unsharp_amount;

  const int block_size = BLOCK_64X64;
  const int block_w = mi_size_wide[block_size] * 4;
  const int block_h = mi_size_high[block_size] * 4;
  const int num_cols = (width + block_w - 1) / block_w;
  const int num_rows = (height + block_h - 1) / block_h;
  best_unsharp_amounts =
      avm_calloc(num_cols * num_rows, sizeof(*best_unsharp_amounts));
  if (!best_unsharp_amounts) {
    goto cleanup;
  }

  if (avm_alloc_frame_buffer(&source_block, block_w, block_h,
                             source->subsampling_x, source->subsampling_y,
                             cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false) ||
      avm_alloc_frame_buffer(&blurred_block, block_w, block_h,
                             source->subsampling_x, source->subsampling_y,
                             cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false)) {
    goto cleanup;
  }

  for (int row = 0; row < num_rows; ++row) {
    for (int col = 0; col < num_cols; ++col) {
      const int row_offset_y = row * block_h;
      const int col_offset_y = col * block_w;
      const int block_width = AVMMIN(width - col_offset_y, block_w);
      const int block_height = AVMMIN(height - row_offset_y, block_h);
      const int index = col + row * num_cols;

      uint16_t *frame_src_buf =
          source->y_buffer + row_offset_y * source->y_stride + col_offset_y;
      uint16_t *frame_blurred_buf =
          blurred.y_buffer + row_offset_y * blurred.y_stride + col_offset_y;
      uint16_t *blurred_dst = blurred_block.y_buffer;
      uint16_t *src_dst = source_block.y_buffer;

      // Copy block from source frame.
      for (int i = 0; i < block_h; ++i) {
        for (int j = 0; j < block_w; ++j) {
          if (i >= block_height || j >= block_width) {
            src_dst[j] = 0;
            blurred_dst[j] = 0;
          } else {
            src_dst[j] = frame_src_buf[j];
            blurred_dst[j] = frame_blurred_buf[j];
          }
        }
        frame_src_buf += source->y_stride;
        frame_blurred_buf += blurred.y_stride;
        src_dst += source_block.y_stride;
        blurred_dst += blurred_block.y_stride;
      }

      if (find_best_frame_unsharp_amount(cpi, &source_block, &blurred_block,
                                         best_frame_unsharp_amount, 0.1, 3, 1.5,
                                         &best_unsharp_amounts[index])) {
        goto cleanup;
      }
    }
  }

  // Apply best blur amounts
  for (int row = 0; row < num_rows; ++row) {
    for (int col = 0; col < num_cols; ++col) {
      const int row_offset_y = row * block_h;
      const int col_offset_y = col * block_w;
      const int block_width = AVMMIN(width - col_offset_y, block_w);
      const int block_height = AVMMIN(height - row_offset_y, block_h);
      const int index = col + row * num_cols;

      uint16_t *src_buf =
          source->y_buffer + row_offset_y * source->y_stride + col_offset_y;
      uint16_t *blurred_buf =
          blurred.y_buffer + row_offset_y * blurred.y_stride + col_offset_y;
      highbd_unsharp_rect(src_buf, source->y_stride, blurred_buf,
                          blurred.y_stride, src_buf, source->y_stride,
                          block_width, block_height,
                          best_unsharp_amounts[index], bit_depth);
    }
  }

  extend_y_plane_from_crop(source);
  ret = 0;

cleanup:
  avm_free_frame_buffer(&source_extended);
  avm_free_frame_buffer(&source_block);
  avm_free_frame_buffer(&blurred_block);
  avm_free_frame_buffer(&blurred);
  avm_free(best_unsharp_amounts);
  avm_clear_system_state();
  return ret;
}

void av2_set_mb_vmaf_rdmult_scaling(AV2_COMP *cpi) {
  AV2_COMMON *cm = &cpi->common;
  const int y_width = cpi->source->y_crop_width;
  const int y_height = cpi->source->y_crop_height;
  const int num_mi_w = mi_size_wide[BLOCK_64X64];
  const int num_mi_h = mi_size_high[BLOCK_64X64];
  const int num_sbs = ((cm->mi_params.mi_rows + num_mi_h - 1) / num_mi_h) *
                      ((cm->mi_params.mi_cols + num_mi_w - 1) / num_mi_w);
  if (!avm_is_vmaf_size_supported(y_width, y_height)) {
    for (int i = 0; i < num_sbs; ++i) {
      cpi->vmaf_info.rdmult_scaling_factors[i] = 1.0;
    }
    return;
  }
  const bool can_downsample =
      avm_is_vmaf_size_supported((y_width + 1) / 2, (y_height + 1) / 2);
  const int resize_factor = can_downsample ? 2 : 1;
  const int resized_block_size = can_downsample ? BLOCK_32X32 : BLOCK_64X64;
  const int bit_depth = cpi->td.mb.e_mbd.bd;

  avm_clear_system_state();
  bool oom = false;
  YV12_BUFFER_CONFIG resized_source, blurred, recon;
  memset(&resized_source, 0, sizeof(resized_source));
  memset(&blurred, 0, sizeof(blurred));
  memset(&recon, 0, sizeof(recon));
  VmafContext *vmaf_context = NULL;
  unsigned int *sses = NULL;

  const int resized_alloc_w = (y_width + resize_factor - 1) / resize_factor;
  const int resized_alloc_h = (y_height + resize_factor - 1) / resize_factor;
  if (avm_alloc_frame_buffer(
          &resized_source, resized_alloc_w, resized_alloc_h,
          cpi->source->subsampling_x, cpi->source->subsampling_y,
          cpi->oxcf.border_in_pixels, cm->features.byte_alignment, false)) {
    oom = true;
    goto cleanup;
  }
  resized_source.monochrome = cpi->source->monochrome;
  if (can_downsample) {
    av2_resize_and_extend_frame_nonnormative(cpi->source, &resized_source,
                                             bit_depth, av2_num_planes(cm));
  } else {
    av2_copy_and_extend_frame(cpi->source, &resized_source);
  }

  const int resized_y_width = resized_source.y_crop_width;
  const int resized_y_height = resized_source.y_crop_height;
  const int resized_block_w = mi_size_wide[resized_block_size] * 4;
  const int resized_block_h = mi_size_high[resized_block_size] * 4;
  const int num_cols =
      (resized_y_width + resized_block_w - 1) / resized_block_w;
  const int num_rows =
      (resized_y_height + resized_block_h - 1) / resized_block_h;
  assert(num_cols == (cm->mi_params.mi_cols + 15) / 16 &&
         num_rows == (cm->mi_params.mi_rows + 15) / 16);

  if (avm_alloc_frame_buffer(
          &blurred, resized_y_width, resized_y_height,
          cpi->source->subsampling_x, cpi->source->subsampling_y,
          cpi->oxcf.border_in_pixels, cm->features.byte_alignment, false) ||
      avm_alloc_frame_buffer(
          &recon, resized_y_width, resized_y_height, cpi->source->subsampling_x,
          cpi->source->subsampling_y, cpi->oxcf.border_in_pixels,
          cm->features.byte_alignment, false)) {
    oom = true;
    goto cleanup;
  }
  gaussian_blur(bit_depth, &resized_source, &blurred);
  avm_yv12_copy_frame(&resized_source, &recon, 1);

  sses = avm_calloc(num_rows * num_cols, sizeof(*sses));
  if (!sses) {
    oom = true;
    goto cleanup;
  }
  const bool cal_vmaf_neg =
      cpi->oxcf.tune_cfg.tuning == AVM_TUNE_VMAF_NEG_MAX_GAIN;
  avm_init_vmaf_context(&vmaf_context, cpi->vmaf_info.vmaf_model, cal_vmaf_neg);

  // Loop through each 'block_size' block.
  for (int row = 0; row < num_rows; ++row) {
    for (int col = 0; col < num_cols; ++col) {
      const int index = row * num_cols + col;
      const int row_offset_y = row * resized_block_h;
      const int col_offset_y = col * resized_block_w;
      const int block_w =
          AVMMIN(resized_y_width - col_offset_y, resized_block_w);
      const int block_h =
          AVMMIN(resized_y_height - row_offset_y, resized_block_h);

      uint16_t *const orig_buf = resized_source.y_buffer +
                                 row_offset_y * resized_source.y_stride +
                                 col_offset_y;
      uint16_t *const blurred_buf =
          blurred.y_buffer + row_offset_y * blurred.y_stride + col_offset_y;

      cpi->fn_ptr[resized_block_size].vf(orig_buf, resized_source.y_stride,
                                         blurred_buf, blurred.y_stride,
                                         &sses[index]);

      uint16_t *const recon_buf =
          recon.y_buffer + row_offset_y * recon.y_stride + col_offset_y;
      // Set recon buf
      highbd_unsharp_rect(blurred_buf, blurred.y_stride, blurred_buf,
                          blurred.y_stride, recon_buf, recon.y_stride, block_w,
                          block_h, 0.0, bit_depth);

      avm_read_vmaf_image(vmaf_context, &resized_source, &recon, bit_depth,
                          index);

      // Restore recon buf
      highbd_unsharp_rect(orig_buf, resized_source.y_stride, orig_buf,
                          resized_source.y_stride, recon_buf, recon.y_stride,
                          block_w, block_h, 0.0, bit_depth);
    }
  }
  avm_flush_vmaf_context(vmaf_context);
  for (int row = 0; row < num_rows; ++row) {
    for (int col = 0; col < num_cols; ++col) {
      const int index = row * num_cols + col;
      const double vmaf = avm_calc_vmaf_at_index(
          vmaf_context, cpi->vmaf_info.vmaf_model, index);
      const double dvmaf = kBaselineVmaf - vmaf;

      const double mse =
          (double)sses[index] / (double)(resized_y_width * resized_y_height);
      double weight;
      const double eps = 0.01 / (num_rows * num_cols);
      if (dvmaf < eps || mse < eps) {
        weight = 1.0;
      } else {
        weight = mse / dvmaf;
      }

      // Normalize it with a data fitted model.
      weight = 6.0 * (1.0 - exp(-0.05 * weight)) + 0.8;
      cpi->vmaf_info.rdmult_scaling_factors[index] = weight;
    }
  }

cleanup:
  avm_free_frame_buffer(&resized_source);
  avm_free_frame_buffer(&blurred);
  avm_free_frame_buffer(&recon);
  if (vmaf_context != NULL) avm_close_vmaf_context(vmaf_context);
  avm_free(sses);
  avm_clear_system_state();
  if (oom) {
    avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                       "Error allocating vmaf data");
  }
}

void av2_set_vmaf_rdmult(const AV2_COMP *const cpi, MACROBLOCK *const x,
                         const BLOCK_SIZE bsize, const int mi_row,
                         const int mi_col, int *const rdmult) {
  const AV2_COMMON *const cm = &cpi->common;

  const int bsize_base = BLOCK_64X64;
  const int num_mi_w = mi_size_wide[bsize_base];
  const int num_mi_h = mi_size_high[bsize_base];
  const int num_cols = (cm->mi_params.mi_cols + num_mi_w - 1) / num_mi_w;
  const int num_rows = (cm->mi_params.mi_rows + num_mi_h - 1) / num_mi_h;
  const int num_bcols = (mi_size_wide[bsize] + num_mi_w - 1) / num_mi_w;
  const int num_brows = (mi_size_high[bsize] + num_mi_h - 1) / num_mi_h;
  int row, col;
  double num_of_mi = 0.0;
  double geom_mean_of_scale = 0.0;

  avm_clear_system_state();
  for (row = mi_row / num_mi_w;
       row < num_rows && row < mi_row / num_mi_w + num_brows; ++row) {
    for (col = mi_col / num_mi_h;
         col < num_cols && col < mi_col / num_mi_h + num_bcols; ++col) {
      const int index = row * num_cols + col;
      geom_mean_of_scale += log(cpi->vmaf_info.rdmult_scaling_factors[index]);
      num_of_mi += 1.0;
    }
  }
  geom_mean_of_scale = exp(geom_mean_of_scale / num_of_mi);

  *rdmult = (int)((double)(*rdmult) * geom_mean_of_scale + 0.5);
  *rdmult = AVMMAX(*rdmult, 0);
  av2_set_error_per_bit(&x->mv_costs, *rdmult);
  avm_clear_system_state();
}

// TODO(sdeng): replace them with the SIMD versions.
static AVM_INLINE double highbd_image_sad_c(const uint16_t *src, int src_stride,
                                            const uint16_t *ref, int ref_stride,
                                            int w, int h) {
  double accum = 0.0;
  int i, j;

  for (i = 0; i < h; ++i) {
    for (j = 0; j < w; ++j) {
      double img1px = src[i * src_stride + j];
      double img2px = ref[i * ref_stride + j];

      accum += fabs(img1px - img2px);
    }
  }

  return accum / (double)(h * w);
}

static int scale_frame_if_needed(const AV2_COMP *const cpi,
                                 const YV12_BUFFER_CONFIG *const src,
                                 int target_w, int target_h,
                                 YV12_BUFFER_CONFIG *const scaled_buf,
                                 const YV12_BUFFER_CONFIG **const out_ptr) {
  if (src == NULL) {
    *out_ptr = NULL;
    return 0;
  }
  if (src->y_crop_width == target_w && src->y_crop_height == target_h) {
    *out_ptr = src;
    return 0;
  }
  const AV2_COMMON *const cm = &cpi->common;
  const int bit_depth = cpi->td.mb.e_mbd.bd;
  if (avm_alloc_frame_buffer(scaled_buf, target_w, target_h, src->subsampling_x,
                             src->subsampling_y, cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false)) {
    return -1;
  }
  scaled_buf->monochrome = src->monochrome;
  av2_resize_and_extend_frame_nonnormative(src, scaled_buf, bit_depth,
                                           av2_num_planes(cm));
  *out_ptr = scaled_buf;
  return 0;
}

static int calc_vmaf_motion_score(const AV2_COMP *const cpi,
                                  const AV2_COMMON *const cm,
                                  const YV12_BUFFER_CONFIG *const cur,
                                  const YV12_BUFFER_CONFIG *const last,
                                  const YV12_BUFFER_CONFIG *const next,
                                  double *const out_motion) {
  if (last == NULL && next == NULL) {
    *out_motion = 0.0;
    return 0;
  }
  const int y_width = cur->y_crop_width;
  const int y_height = cur->y_crop_height;
  YV12_BUFFER_CONFIG blurred_cur, blurred_last, blurred_next;
  YV12_BUFFER_CONFIG scaled_last, scaled_next;
  const YV12_BUFFER_CONFIG *last_scaled = NULL;
  const YV12_BUFFER_CONFIG *next_scaled = NULL;
  const int bit_depth = cpi->td.mb.e_mbd.bd;
  int ret = -1;

  memset(&blurred_cur, 0, sizeof(blurred_cur));
  memset(&blurred_last, 0, sizeof(blurred_last));
  memset(&blurred_next, 0, sizeof(blurred_next));
  memset(&scaled_last, 0, sizeof(scaled_last));
  memset(&scaled_next, 0, sizeof(scaled_next));

  if (scale_frame_if_needed(cpi, last, y_width, y_height, &scaled_last,
                            &last_scaled) ||
      scale_frame_if_needed(cpi, next, y_width, y_height, &scaled_next,
                            &next_scaled) ||
      avm_alloc_frame_buffer(&blurred_cur, y_width, y_height,
                             cur->subsampling_x, cur->subsampling_y,
                             cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false)) {
    goto cleanup;
  }
  gaussian_blur(bit_depth, cur, &blurred_cur);

  double motion1 = 65536.0, motion2 = 65536.0;
  const float scale_factor = 1.0f / (float)(1 << (bit_depth - 8));
  if (last_scaled != NULL) {
    if (avm_alloc_frame_buffer(&blurred_last, y_width, y_height,
                               cur->subsampling_x, cur->subsampling_y,
                               cpi->oxcf.border_in_pixels,
                               cm->features.byte_alignment, false)) {
      goto cleanup;
    }
    gaussian_blur(bit_depth, last_scaled, &blurred_last);
    motion1 = highbd_image_sad_c(blurred_cur.y_buffer, blurred_cur.y_stride,
                                 blurred_last.y_buffer, blurred_last.y_stride,
                                 y_width, y_height) *
              scale_factor;
  }
  if (next_scaled != NULL) {
    if (avm_alloc_frame_buffer(&blurred_next, y_width, y_height,
                               cur->subsampling_x, cur->subsampling_y,
                               cpi->oxcf.border_in_pixels,
                               cm->features.byte_alignment, false)) {
      goto cleanup;
    }
    gaussian_blur(bit_depth, next_scaled, &blurred_next);
    motion2 = highbd_image_sad_c(blurred_cur.y_buffer, blurred_cur.y_stride,
                                 blurred_next.y_buffer, blurred_next.y_stride,
                                 y_width, y_height) *
              scale_factor;
  }

  *out_motion = AVMMIN(motion1, motion2);
  ret = 0;

cleanup:
  avm_free_frame_buffer(&blurred_cur);
  avm_free_frame_buffer(&blurred_last);
  avm_free_frame_buffer(&blurred_next);
  avm_free_frame_buffer(&scaled_last);
  avm_free_frame_buffer(&scaled_next);
  return ret;
}

static AVM_INLINE void get_neighbor_frames(const AV2_COMP *const cpi,
                                           YV12_BUFFER_CONFIG **last,
                                           YV12_BUFFER_CONFIG **next) {
  const AV2_COMMON *const cm = &cpi->common;
  const GF_GROUP *gf_group = &cpi->gf_group;
  const int la_depth =
      cpi->lookahead != NULL
          ? av2_lookahead_depth(cpi->lookahead, cpi->compressor_stage)
          : 0;
  if (cm->immediate_output_picture != 0) {
    struct lookahead_entry *next_entry =
        la_depth > 0
            ? av2_lookahead_peek(cpi->lookahead, 0, cpi->compressor_stage)
            : NULL;
    *next = next_entry != NULL ? &next_entry->img : NULL;
    *last = cpi->last_source;
  } else {
    const int src_index = gf_group->arf_src_offset[gf_group->index];
    struct lookahead_entry *next_entry =
        (src_index + 1 >= 0 && src_index + 1 < la_depth)
            ? av2_lookahead_peek(cpi->lookahead, src_index + 1,
                                 cpi->compressor_stage)
            : NULL;
    *next = next_entry != NULL ? &next_entry->img : NULL;
    if (src_index - 1 < 0 && cm->current_frame.frame_number == 0) {
      // Before any frame has been popped from lookahead (e.g. KFFLT_UPDATE on
      // frame 0), index -1 is an unpopulated ring-buffer slot.
      *last = NULL;
    } else {
      struct lookahead_entry *last_entry =
          (src_index - 1 < la_depth)
              ? av2_lookahead_peek(cpi->lookahead, src_index - 1,
                                   cpi->compressor_stage)
              : NULL;
      *last = last_entry != NULL ? &last_entry->img : NULL;
    }
  }
}

// Calculates the new qindex from the VMAF motion score. This is based on the
// observation: when the motion score becomes higher, the VMAF score of the
// same source and distorted frames would become higher.
int av2_get_vmaf_base_qindex(AV2_COMP *const cpi, int current_qindex) {
  AV2_COMMON *const cm = &cpi->common;
  if (cm->current_frame.frame_number == 0 || cpi->oxcf.pass == 1 ||
      cpi->source == NULL ||
      !avm_is_vmaf_size_supported(cpi->source->y_crop_width,
                                  cpi->source->y_crop_height)) {
    return current_qindex;
  }
  avm_clear_system_state();
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int layer_depth =
      AVMMIN(gf_group->layer_depth[gf_group->index], MAX_ARF_LAYERS - 1);
  const double last_frame_ysse =
      get_layer_value(cpi->vmaf_info.last_frame_ysse, layer_depth);
  const double last_frame_vmaf =
      get_layer_value(cpi->vmaf_info.last_frame_vmaf, layer_depth);
  const int bit_depth = cpi->td.mb.e_mbd.bd;
  const double approx_sse = last_frame_ysse / (double)((1 << (bit_depth - 8)) *
                                                       (1 << (bit_depth - 8)));
  const double approx_dvmaf = kBaselineVmaf - last_frame_vmaf;
  const double sse_threshold =
      0.01 * cpi->source->y_crop_width * cpi->source->y_crop_height;
  const double vmaf_threshold = 0.01;
  if (approx_sse < sse_threshold || approx_dvmaf < vmaf_threshold) {
    avm_clear_system_state();
    return current_qindex;
  }
  YV12_BUFFER_CONFIG *cur_buf = cpi->source;
  if (cm->immediate_output_picture == 0) {
    const int src_index = gf_group->arf_src_offset[gf_group->index];
    const int la_depth =
        cpi->lookahead != NULL
            ? av2_lookahead_depth(cpi->lookahead, cpi->compressor_stage)
            : 0;
    struct lookahead_entry *cur_entry =
        (src_index >= 0 && src_index < la_depth)
            ? av2_lookahead_peek(cpi->lookahead, src_index,
                                 cpi->compressor_stage)
            : NULL;
    if (cur_entry == NULL) {
      avm_clear_system_state();
      return current_qindex;
    }
    cur_buf = &cur_entry->img;
  }

  YV12_BUFFER_CONFIG *next_buf, *last_buf;
  get_neighbor_frames(cpi, &last_buf, &next_buf);
  if (last_buf == NULL && next_buf == NULL) {
    avm_clear_system_state();
    return current_qindex;
  }

  double motion = 0.0;
  if (calc_vmaf_motion_score(cpi, cm, cur_buf, last_buf, next_buf, &motion)) {
    avm_clear_system_state();
    avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                       "Error allocating vmaf data");
  }

  // Get dVMAF through a data fitted model.
  const double dvmaf = 26.11 * (1.0 - exp(-0.06 * motion));
  const double dsse = dvmaf * approx_sse / approx_dvmaf;

  // Clamping beta to address VQ issue (aomedia:3170).
  const double beta = AVMMAX(approx_sse / (dsse + approx_sse), 0.5);
  const int offset = av2_get_deltaq_offset(cpi, current_qindex, beta);
  int qindex = current_qindex + offset;

  const int min_qindex =
      AVMMAX(MINQ, AVMMIN(cpi->rc.best_quality, current_qindex));
  const int max_qindex =
      AVMMIN(MAXQ_FOR_GIVEN_BIT_DEPTH(cm->seq_params.bit_depth),
             AVMMAX(cpi->rc.worst_quality, current_qindex));
  qindex = clamp(qindex, min_qindex, max_qindex);

  avm_clear_system_state();
  return qindex;
}

static AVM_INLINE double cal_approx_score(
    AV2_COMP *const cpi, double src_variance, double new_variance,
    double src_score, const YV12_BUFFER_CONFIG *const src,
    const YV12_BUFFER_CONFIG *const recon_sharpened) {
  if (src_variance <= 0.0 || new_variance <= 0.0) return 0.0;
  double score;
  const uint32_t bit_depth = cpi->td.mb.e_mbd.bd;
  const bool cal_vmaf_neg =
      cpi->oxcf.tune_cfg.tuning == AVM_TUNE_VMAF_NEG_MAX_GAIN;
  avm_calc_vmaf(cpi->vmaf_info.vmaf_model, src, recon_sharpened, bit_depth,
                cal_vmaf_neg, &score);
  return src_variance / new_variance * (score - src_score);
}

static int find_best_frame_unsharp_amount_loop_neg(
    AV2_COMP *const cpi, double src_variance, double base_score,
    const YV12_BUFFER_CONFIG *const src, const YV12_BUFFER_CONFIG *const recon,
    const YV12_BUFFER_CONFIG *const ref, YV12_BUFFER_CONFIG *const src_blurred,
    YV12_BUFFER_CONFIG *const recon_blurred,
    YV12_BUFFER_CONFIG *const src_sharpened,
    YV12_BUFFER_CONFIG *const recon_sharpened, FULLPEL_MV **mvs,
    double best_score, const double unsharp_amount_start,
    const double step_size, const int max_loop_count, const double max_amount,
    double *const out_unsharp_amount) {
  const double min_amount = 0.0;
  int loop_count = 0;
  double approx_score = best_score;
  double unsharp_amount = unsharp_amount_start;

  do {
    best_score = approx_score;
    unsharp_amount += step_size;
    if (unsharp_amount > max_amount || unsharp_amount < min_amount) break;
    unsharp(cpi, recon, recon_blurred, recon_sharpened, unsharp_amount);
    unsharp(cpi, src, src_blurred, src_sharpened, unsharp_amount);
    extend_y_plane_from_crop(src_sharpened);
    double new_variance = 0.0;
    if (residual_frame_average_variance(cpi, src_sharpened, ref, mvs,
                                        &new_variance)) {
      return -1;
    }
    approx_score = cal_approx_score(cpi, src_variance, new_variance, base_score,
                                    src, recon_sharpened);

    loop_count++;
  } while (approx_score > best_score && loop_count < max_loop_count);
  unsharp_amount =
      approx_score > best_score ? unsharp_amount : unsharp_amount - step_size;

  *out_unsharp_amount = fclamp(unsharp_amount, min_amount, max_amount);
  return 0;
}

static int find_best_frame_unsharp_amount_neg(
    AV2_COMP *const cpi, const YV12_BUFFER_CONFIG *const src,
    const YV12_BUFFER_CONFIG *const recon, const YV12_BUFFER_CONFIG *const ref,
    double base_score, const double unsharp_amount_start,
    const double step_size, const int max_loop_count,
    const double max_filter_amount, double *const out_unsharp_amount) {
  int ret = -1;
  FULLPEL_MV *mvs = NULL;
  YV12_BUFFER_CONFIG src_blurred, recon_blurred, src_sharpened, recon_sharpened;
  memset(&recon_sharpened, 0, sizeof(recon_sharpened));
  memset(&src_sharpened, 0, sizeof(src_sharpened));
  memset(&recon_blurred, 0, sizeof(recon_blurred));
  memset(&src_blurred, 0, sizeof(src_blurred));

  double src_variance = 0.0;
  if (residual_frame_average_variance(cpi, src, ref, &mvs, &src_variance)) {
    goto cleanup;
  }

  const AV2_COMMON *const cm = &cpi->common;
  const int width = recon->y_crop_width;
  const int height = recon->y_crop_height;
  const int bit_depth = cpi->td.mb.e_mbd.bd;
  if (avm_alloc_frame_buffer(&recon_sharpened, width, height,
                             src->subsampling_x, src->subsampling_y,
                             cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false) ||
      avm_alloc_frame_buffer(&src_sharpened, width, height, src->subsampling_x,
                             src->subsampling_y, cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false) ||
      avm_alloc_frame_buffer(&recon_blurred, width, height, src->subsampling_x,
                             src->subsampling_y, cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false) ||
      avm_alloc_frame_buffer(&src_blurred, width, height, src->subsampling_x,
                             src->subsampling_y, cpi->oxcf.border_in_pixels,
                             cm->features.byte_alignment, false)) {
    goto cleanup;
  }

  gaussian_blur(bit_depth, recon, &recon_blurred);
  gaussian_blur(bit_depth, src, &src_blurred);

  unsharp(cpi, recon, &recon_blurred, &recon_sharpened, unsharp_amount_start);
  unsharp(cpi, src, &src_blurred, &src_sharpened, unsharp_amount_start);
  extend_y_plane_from_crop(&src_sharpened);
  double variance_start = 0.0;
  if (residual_frame_average_variance(cpi, &src_sharpened, ref, &mvs,
                                      &variance_start)) {
    goto cleanup;
  }
  const double score_start = cal_approx_score(
      cpi, src_variance, variance_start, base_score, src, &recon_sharpened);

  const double unsharp_amount_next = unsharp_amount_start + step_size;
  unsharp(cpi, recon, &recon_blurred, &recon_sharpened, unsharp_amount_next);
  unsharp(cpi, src, &src_blurred, &src_sharpened, unsharp_amount_next);
  extend_y_plane_from_crop(&src_sharpened);
  double variance_next = 0.0;
  if (residual_frame_average_variance(cpi, &src_sharpened, ref, &mvs,
                                      &variance_next)) {
    goto cleanup;
  }
  const double score_next = cal_approx_score(cpi, src_variance, variance_next,
                                             base_score, src, &recon_sharpened);

  double unsharp_amount = 0.0;
  if (score_next > score_start) {
    ret = find_best_frame_unsharp_amount_loop_neg(
        cpi, src_variance, base_score, src, recon, ref, &src_blurred,
        &recon_blurred, &src_sharpened, &recon_sharpened, &mvs, score_next,
        unsharp_amount_next, step_size, max_loop_count, max_filter_amount,
        &unsharp_amount);
  } else {
    ret = find_best_frame_unsharp_amount_loop_neg(
        cpi, src_variance, base_score, src, recon, ref, &src_blurred,
        &recon_blurred, &src_sharpened, &recon_sharpened, &mvs, score_start,
        unsharp_amount_start, -step_size, max_loop_count, max_filter_amount,
        &unsharp_amount);
  }
  if (ret == 0) *out_unsharp_amount = unsharp_amount;

cleanup:
  avm_free_frame_buffer(&recon_sharpened);
  avm_free_frame_buffer(&src_sharpened);
  avm_free_frame_buffer(&recon_blurred);
  avm_free_frame_buffer(&src_blurred);
  avm_free(mvs);
  return ret;
}

void av2_update_vmaf_curve(AV2_COMP *cpi) {
  avm_clear_system_state();
  const YV12_BUFFER_CONFIG *source = cpi->source;
  const YV12_BUFFER_CONFIG *recon =
      cpi->common.cur_frame != NULL ? &cpi->common.cur_frame->buf : NULL;
  if (source == NULL || recon == NULL ||
      !avm_is_vmaf_size_supported(recon->y_crop_width, recon->y_crop_height)) {
    avm_clear_system_state();
    return;
  }
  const int recon_w = recon->y_crop_width;
  const int recon_h = recon->y_crop_height;
  bool oom = false;
  YV12_BUFFER_CONFIG scaled_source, scaled_last;
  memset(&scaled_source, 0, sizeof(scaled_source));
  memset(&scaled_last, 0, sizeof(scaled_last));
  const YV12_BUFFER_CONFIG *source_scaled = NULL;
  if (scale_frame_if_needed(cpi, source, recon_w, recon_h, &scaled_source,
                            &source_scaled)) {
    oom = true;
    goto cleanup;
  }

  const int bit_depth = cpi->td.mb.e_mbd.bd;
  const GF_GROUP *const gf_group = &cpi->gf_group;
  const int layer_depth =
      AVMMIN(gf_group->layer_depth[gf_group->index], MAX_ARF_LAYERS - 1);
  double base_score;
  const bool cal_vmaf_neg =
      cpi->oxcf.tune_cfg.tuning == AVM_TUNE_VMAF_NEG_MAX_GAIN;
  avm_calc_vmaf(cpi->vmaf_info.vmaf_model, source_scaled, recon, bit_depth,
                cal_vmaf_neg, &base_score);
  cpi->vmaf_info.last_frame_vmaf[layer_depth] = base_score;
  cpi->vmaf_info.last_frame_ysse[layer_depth] =
      (double)avm_highbd_get_y_sse(source_scaled, recon);

  if (cpi->oxcf.tune_cfg.tuning == AVM_TUNE_VMAF_NEG_MAX_GAIN) {
    YV12_BUFFER_CONFIG *last, *next;
    get_neighbor_frames(cpi, &last, &next);
    const YV12_BUFFER_CONFIG *last_scaled = NULL;
    if (scale_frame_if_needed(cpi, last, recon_w, recon_h, &scaled_last,
                              &last_scaled)) {
      oom = true;
      goto cleanup;
    }
    double best_unsharp_amount_start =
        get_layer_value(cpi->vmaf_info.last_frame_unsharp_amount, layer_depth);
    const int max_loop_count = 5;
    double best_unsharp_amount = 0.0;
    if (find_best_frame_unsharp_amount_neg(
            cpi, source_scaled, recon, last_scaled, base_score,
            best_unsharp_amount_start, 0.025, max_loop_count, 1.01,
            &best_unsharp_amount)) {
      oom = true;
      goto cleanup;
    }
    cpi->vmaf_info.last_frame_unsharp_amount[layer_depth] = best_unsharp_amount;
  }

cleanup:
  avm_free_frame_buffer(&scaled_source);
  avm_free_frame_buffer(&scaled_last);
  avm_clear_system_state();
  if (oom) {
    avm_internal_error(&cpi->common.error, AVM_CODEC_MEM_ERROR,
                       "Error allocating vmaf data");
  }
}
