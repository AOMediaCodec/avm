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

#include "avm_dsp/vmaf.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

#include <libvmaf/libvmaf.h>
#include "avm_dsp/blend.h"
#include "avm_ports/system_state.h"

static void vmaf_fatal_error(const char *message) {
  fprintf(stderr, "Fatal error: %s\n", message);
  exit(EXIT_FAILURE);
}

void avm_init_vmaf_model(VmafModel **vmaf_model, const char *model_path) {
  if (*vmaf_model != NULL) return;
  if (model_path == NULL) {
    vmaf_fatal_error("VMAF model path is NULL.");
  }
  VmafModelConfig model_cfg = { 0 };
  model_cfg.flags = VMAF_MODEL_FLAG_DISABLE_CLIP;
  model_cfg.name = "vmaf";

  int err = -1;
  FILE *f = fopen(model_path, "rb");
  if (f != NULL) {
    fclose(f);
    err = vmaf_model_load_from_path(vmaf_model, &model_cfg, model_path);
  } else if (strcmp(model_path, "/usr/local/share/model/vmaf_v0.6.1.json") ==
             0) {
    err = vmaf_model_load(vmaf_model, &model_cfg, "vmaf_v0.6.1");
  } else if (strchr(model_path, '/') == NULL &&
             strchr(model_path, '\\') == NULL) {
    err = vmaf_model_load(vmaf_model, &model_cfg, model_path);
  }
  if (err != 0) {
    vmaf_fatal_error("Failed to load VMAF model.");
  }
}

void avm_close_vmaf_model(VmafModel *vmaf_model) {
  if (vmaf_model != NULL) vmaf_model_destroy(vmaf_model);
}

static void copy_picture(const int bit_depth, const YV12_BUFFER_CONFIG *src,
                         VmafPicture *dst) {
  const int width = (int)dst->w[0];
  const int height = (int)dst->h[0];
  assert(width <= src->y_width && height <= src->y_height);

  uint16_t *src_ptr = src->y_buffer;

  if (bit_depth > 8) {
    uint16_t *dst_ptr = dst->data[0];

    for (int row = 0; row < height; ++row) {
      memcpy(dst_ptr, src_ptr, width * sizeof(dst_ptr[0]));
      src_ptr += src->y_stride;
      dst_ptr += dst->stride[0] / 2;
    }
  } else {
    uint8_t *dst_ptr = (uint8_t *)dst->data[0];

    for (int row = 0; row < height; ++row) {
      for (int col = 0; col < width; ++col) {
        dst_ptr[col] = (uint8_t)src_ptr[col];
      }
      src_ptr += src->y_stride;
      dst_ptr += dst->stride[0];
    }
  }
}

static void overload_model_feature(VmafModel *vmaf_model,
                                   const char *feature_name, const char *key,
                                   const char *val) {
  VmafFeatureDictionary *dict = NULL;
  if (vmaf_feature_dictionary_set(&dict, key, val)) {
    vmaf_fatal_error("Failed to set VMAF feature dictionary.");
  }
  // Note: vmaf_model_feature_overload() frees |dict| internally and is a no-op
  // (returning 0) if |feature_name| is not used by |vmaf_model|.
  if (vmaf_model_feature_overload(vmaf_model, feature_name, dict)) {
    vmaf_fatal_error("Failed to overload VMAF model feature.");
  }
}

void avm_init_vmaf_context(VmafContext **vmaf_context, VmafModel *vmaf_model,
                           bool cal_vmaf_neg) {
  // TODO(sdeng): make them CLI arguments.
  VmafConfiguration cfg = { 0 };
  cfg.log_level = VMAF_LOG_LEVEL_NONE;

  if (vmaf_init(vmaf_context, cfg)) {
    vmaf_fatal_error("Failed to init VMAF context.");
  }

  if (cal_vmaf_neg) {
    overload_model_feature(vmaf_model, "vif", "vif_enhn_gain_limit", "1.0");
    overload_model_feature(vmaf_model, "float_vif", "vif_enhn_gain_limit",
                           "1.0");
    overload_model_feature(vmaf_model, "adm", "adm_enhn_gain_limit", "1.0");
    overload_model_feature(vmaf_model, "float_adm", "adm_enhn_gain_limit",
                           "1.0");
  }

  overload_model_feature(vmaf_model, "motion", "motion_force_zero", "true");
  overload_model_feature(vmaf_model, "float_motion", "motion_force_zero",
                         "true");

  if (vmaf_use_features_from_model(*vmaf_context, vmaf_model)) {
    vmaf_fatal_error("Failed to load feature extractors from VMAF model.");
  }
}

void avm_close_vmaf_context(VmafContext *vmaf_context) {
  if (vmaf_close(vmaf_context)) {
    vmaf_fatal_error("Failed to close VMAF context.");
  }
}

void avm_calc_vmaf(VmafModel *vmaf_model, const YV12_BUFFER_CONFIG *source,
                   const YV12_BUFFER_CONFIG *distorted, int bit_depth,
                   bool cal_vmaf_neg, double *vmaf) {
  const int width = source->y_crop_width;
  const int height = source->y_crop_height;
  assert(distorted->y_crop_width == width &&
         distorted->y_crop_height == height);
  if (!avm_is_vmaf_size_supported(width, height)) {
    *vmaf = 0.0;
    return;
  }

  VmafContext *vmaf_context;
  avm_init_vmaf_context(&vmaf_context, vmaf_model, cal_vmaf_neg);
  const int frame_index = 0;
  VmafPicture ref, dist;
  if (vmaf_picture_alloc(&ref, VMAF_PIX_FMT_YUV420P, bit_depth, width,
                         height) ||
      vmaf_picture_alloc(&dist, VMAF_PIX_FMT_YUV420P, bit_depth, width,
                         height)) {
    vmaf_fatal_error("Failed to alloc VMAF pictures.");
  }
  copy_picture(bit_depth, source, &ref);
  copy_picture(bit_depth, distorted, &dist);
  if (vmaf_read_pictures(vmaf_context, &ref, &dist,
                         /*picture index=*/frame_index)) {
    vmaf_fatal_error("Failed to read VMAF pictures.");
  }

  if (vmaf_read_pictures(vmaf_context, NULL, NULL, 0)) {
    vmaf_fatal_error("Failed to flush context.");
  }

  vmaf_picture_unref(&ref);
  vmaf_picture_unref(&dist);

  if (vmaf_score_at_index(vmaf_context, vmaf_model, vmaf, frame_index)) {
    vmaf_fatal_error("Failed to calc VMAF scores.");
  }
  avm_close_vmaf_context(vmaf_context);
}

void avm_read_vmaf_image(VmafContext *vmaf_context,
                         const YV12_BUFFER_CONFIG *source,
                         const YV12_BUFFER_CONFIG *distorted, int bit_depth,
                         int frame_index) {
  const int width = source->y_crop_width;
  const int height = source->y_crop_height;
  assert(distorted->y_crop_width == width &&
         distorted->y_crop_height == height);
  VmafPicture ref, dist;
  if (vmaf_picture_alloc(&ref, VMAF_PIX_FMT_YUV420P, bit_depth, width,
                         height) ||
      vmaf_picture_alloc(&dist, VMAF_PIX_FMT_YUV420P, bit_depth, width,
                         height)) {
    vmaf_fatal_error("Failed to alloc VMAF pictures.");
  }
  copy_picture(bit_depth, source, &ref);
  copy_picture(bit_depth, distorted, &dist);
  if (vmaf_read_pictures(vmaf_context, &ref, &dist,
                         /*picture index=*/frame_index)) {
    vmaf_fatal_error("Failed to read VMAF pictures.");
  }

  vmaf_picture_unref(&ref);
  vmaf_picture_unref(&dist);
}

double avm_calc_vmaf_at_index(VmafContext *vmaf_context, VmafModel *vmaf_model,
                              int frame_index) {
  double vmaf;
  if (vmaf_score_at_index(vmaf_context, vmaf_model, &vmaf, frame_index)) {
    vmaf_fatal_error("Failed to calc VMAF scores.");
  }
  return vmaf;
}

void avm_flush_vmaf_context(VmafContext *vmaf_context) {
  if (vmaf_read_pictures(vmaf_context, NULL, NULL, 0)) {
    vmaf_fatal_error("Failed to flush context.");
  }
}
