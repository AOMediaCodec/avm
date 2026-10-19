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

#include "config/avm_config.h"
#include "config/avm_scale_rtcd.h"

#include "avm/avm_codec.h"
#include "avm_dsp/bitreader_buffer.h"
#include "avm_ports/mem_ops.h"

#include "av2/common/common.h"
#include "av2/common/obu_util.h"
#include "av2/common/timing.h"
#include "av2/decoder/decoder.h"
#include "av2/decoder/decodeframe.h"
#include "av2/decoder/obu.h"
#include "av2/common/scan.h"
#include "av2/common/quant_common.h"

void alloc_qmatrix(struct quantization_matrix_set *qm_set) {
  int num_planes = 3;
  const TX_SIZE fund_tsize[QM_FUND_SIZES] = { TX_8X8, TX_8X4, TX_4X8, TX_4X4 };
  if (qm_set->quantizer_matrix != NULL) {
    return;
  }
  qm_set->quantizer_matrix = (qm_val_t ***)avm_malloc(
      QM_FUND_SIZES * sizeof(qm_val_t **));  // 8x8,8x4,4x8,4x4
  for (int t = 0; t < QM_FUND_SIZES; t++) {
    const TX_SIZE tsize = fund_tsize[t];
    const int width = tx_size_wide[tsize];
    const int height = tx_size_high[tsize];
    qm_set->quantizer_matrix[t] =
        (qm_val_t **)avm_malloc(num_planes * sizeof(qm_val_t *));  // y/u/v
    for (int c = 0; c < num_planes; c++) {
      qm_set->quantizer_matrix[t][c] =
          (qm_val_t *)avm_malloc(width * height * sizeof(qm_val_t));
    }
  }
  qm_set->quantizer_matrix_allocated = true;
}

static void read_qm_data(AV2Decoder *pbi, int obu_tlayer_id, int obu_mlayer_id,
                         int qm_pos, int qm_id, int num_planes,
                         struct avm_read_bit_buffer *rb) {
  pbi->common.error.error_code = AVM_CODEC_OK;
  const TX_SIZE fund_tsize[3] = { TX_8X8, TX_8X4, TX_4X8 };

  struct quantization_matrix_set *qmset = &pbi->qm_list[qm_pos];
  qmset->qm_id = qm_id;
  qmset->qm_tlayer_id = obu_tlayer_id;
  qmset->qm_mlayer_id = obu_mlayer_id;
  qmset->quantizer_matrix_num_planes = num_planes;
  const bool qm_is_predefined_flag = (bool)avm_rb_read_bit(rb);
  if (qm_is_predefined_flag) {
    // Set default index to level = qm_id
    qmset->is_user_defined_qm = false;
    return;
  }

  qmset->is_user_defined_qm = true;
  if (!qmset->quantizer_matrix_allocated) alloc_qmatrix(qmset);

  for (int t = 0; t < 3; t++) {
    const TX_SIZE tsize = fund_tsize[t];
    const int width = tx_size_wide[tsize];
    const int height = tx_size_high[tsize];
    const SCAN_ORDER *s = get_scan(tsize, DCT_DCT);

    for (int c = 0; c < num_planes; c++) {
      if (c > 0) {
        const bool qm_copy_from_previous_plane = avm_rb_read_bit(rb);

        if (qm_copy_from_previous_plane) {
          memcpy(qmset->quantizer_matrix[t][c],
                 qmset->quantizer_matrix[t][c - 1],
                 width * height * sizeof(qm_val_t));
          continue;
        }
      }
      bool qm_8x8_is_symmetric = false;
      if (tsize == TX_8X8) {
        qm_8x8_is_symmetric = avm_rb_read_bit(rb);
      } else if (tsize == TX_4X8) {
        const bool qm_4x8_is_transpose_of_8x4 = avm_rb_read_bit(rb);

        if (qm_4x8_is_transpose_of_8x4) {
          for (int i = 0; i < height; i++) {
            for (int j = 0; j < width; j++) {
              qmset->quantizer_matrix[t][c][i * width + j] =
                  qmset->quantizer_matrix[t - 1][c][j * height + i];
            }
          }
          continue;
        }
      }

      bool coef_repeat_until_end = false;
      qm_val_t prev = 32;
      for (int i = 0; i < tx_size_2d[tsize]; i++) {
        const int pos = s->scan[i];
        if (tsize == TX_8X8 && qm_8x8_is_symmetric) {
          const int row = pos / width;
          const int col = pos % width;
          if (col > row) {
            prev = qmset->quantizer_matrix[t][c][col * width + row];
            qmset->quantizer_matrix[t][c][pos] = prev;
            continue;
          }
        }

        if (!coef_repeat_until_end) {
          const int32_t delta = avm_rb_read_svlc(rb);
          // The valid range of quantization matrix coefficients is 1..255.
          // Therefore the valid range of delta values is -254..254. Because of
          // the % 256 operation, the valid range of delta values can be reduced
          // to -128..127 to shorten the svlc() code.
          if (delta < -128 || delta > 127) {
            avm_internal_error(&pbi->common.error, AVM_CODEC_CORRUPT_FRAME,
                               "Invalid matrix_coef_delta: %d", delta);
          }
          const qm_val_t coef = (prev + delta + 256) % 256;
          if (coef == 0) {
            coef_repeat_until_end = true;
          } else {
            prev = coef;
          }
        }
        qmset->quantizer_matrix[t][c][pos] = prev;
      }
    }
  }

  // Optional 4x4 matrices. Without them, 4x4 downsamples the 8x8 matrix.
  const bool qm_4x4_present = avm_rb_read_bit(rb);
  for (int c = 0; c < num_planes; c++) {
    qm_val_t *mat = qmset->quantizer_matrix[QM_FUND_4X4][c];
    if (!qm_4x4_present) {
      mat[0] = 0;
      continue;
    }
    if (c > 0 && avm_rb_read_bit(rb)) {
      memcpy(mat, qmset->quantizer_matrix[QM_FUND_4X4][c - 1],
             16 * sizeof(qm_val_t));
      continue;
    }
    const SCAN_ORDER *s = get_scan(TX_4X4, DCT_DCT);
    qm_val_t prev = 32;
    for (int i = 0; i < 16; i++) {
      const int32_t delta = avm_rb_read_svlc(rb);
      if (delta < -128 || delta > 127) {
        avm_internal_error(&pbi->common.error, AVM_CODEC_CORRUPT_FRAME,
                           "Invalid matrix_coef_delta: %d", delta);
      }
      prev = (prev + delta + 256) % 256;
      // 0 marks an absent 4x4 matrix, and the 4x4 has no stop symbol.
      if (prev == 0) {
        avm_internal_error(&pbi->common.error, AVM_CODEC_CORRUPT_FRAME,
                           "Invalid 4x4 matrix coefficient: %d", prev);
      }
      mat[s->scan[i]] = prev;
    }
  }
}
void av2_copy_predefined_qmatrices_to_list(AV2Decoder *pbi, int num_planes) {
  for (int qm_pos = 0; qm_pos < NUM_CUSTOM_QMS; qm_pos++) {
    struct quantization_matrix_set *qmset = &pbi->qm_list[qm_pos];

    qmset->qm_id = qm_pos;
    qmset->qm_mlayer_id = -1;
    qmset->qm_tlayer_id = -1;
    qmset->quantizer_matrix_num_planes = num_planes;
    qmset->is_user_defined_qm = false;
  }
}

// acc_qm_id_bitmap is an in/out parameter. The caller should set
// *acc_qm_id_bitmap to 0 before the first call to read_qm_obu(). Each
// read_qm_obu() call updates *acc_qm_id_bitmap by bitwise-ORing the
// qm_id_bitmap from the QM OBU with *acc_qm_id_bitmap.
uint32_t read_qm_obu(AV2Decoder *pbi, int obu_tlayer_id, int obu_mlayer_id,
                     uint32_t *acc_qm_id_bitmap, int *qm_bit_map_zero_signalled,
                     struct avm_read_bit_buffer *rb) {
  // multiple qms in one obu with id
  const uint32_t saved_bit_offset = rb->bit_offset;
  int qm_bit_map = avm_rb_read_literal(rb, NUM_CUSTOM_QMS);
  if (*acc_qm_id_bitmap & (uint32_t)qm_bit_map) {
    avm_internal_error(&pbi->common.error, AVM_CODEC_INVALID_PARAM,
                       "qm_bit_map(%d) overlaps the accumulated qm_bit_map(%d)",
                       qm_bit_map, acc_qm_id_bitmap);
  } else {
    *acc_qm_id_bitmap |= qm_bit_map;
  }
  bool qm_chroma_info_present_flag = avm_rb_read_bit(rb);
  const int num_planes = (qm_chroma_info_present_flag ? 3 : 1);
  if (qm_bit_map == 0) {
    *qm_bit_map_zero_signalled = 1;
    av2_copy_predefined_qmatrices_to_list(pbi, num_planes);
    for (int j = 0; j < NUM_CUSTOM_QMS; j++) pbi->qm_protected[j] = 1;
  } else {
    for (int j = 0; j < NUM_CUSTOM_QMS; j++) {
      if (qm_bit_map & (1 << j)) {
        int qm_id = j;
        int qm_pos = qm_id;
        pbi->qm_protected[qm_id] = 1;
        read_qm_data(pbi, obu_tlayer_id, obu_mlayer_id, qm_pos, qm_id,
                     num_planes, rb);
      }
    }
  }
  if (av2_check_trailing_bits(pbi, rb) != 0) {
    return 0;
  }
  return ((rb->bit_offset - saved_bit_offset + 7) >> 3);
}
