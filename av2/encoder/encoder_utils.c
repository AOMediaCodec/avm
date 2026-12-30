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

#include "avm_ports/system_state.h"

#include "av2/encoder/bitstream.h"
#include "av2/encoder/encodeframe.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/encoder_alloc.h"
#include "av2/encoder/encodetxb.h"
#include "av2/encoder/encoder_utils.h"
#include "av2/encoder/grain_test_vectors.h"
#include "av2/encoder/mv_prec.h"
#include "av2/encoder/rc_utils.h"
#include "av2/encoder/rdopt.h"
#include "av2/encoder/segmentation.h"
#include "av2/encoder/encodeframe_utils.h"
#include "av2/common/ccso.h"
#if CONFIG_TUNE_VMAF
#include "av2/encoder/tune_vmaf.h"
#endif

#if CONFIG_DIP_EXT_PRUNING
#include "av2/encoder/intra_dip_mode_prune_tflite.h"
#endif  // CONFIG_DIP_EXT_PRUNING

#define MIN_BOOST_COMBINE_FACTOR 4.0
#define MAX_BOOST_COMBINE_FACTOR 12.0
// TODO(urvang): Augment array for FLEX_PARTITION: used in speed >= 4.

const int av2_default_tx_type_probs
    [FRAME_UPDATE_TYPES][TX_SIZES_ALL][PRIMARY_TX_TYPES] = {
      { { 221, 189, 214, 292, 0, 0, 0, 0, 0, 2, 38, 68, 0, 0, 0, 0 },
        { 262, 203, 216, 239, 0, 0, 0, 0, 0, 1, 37, 66, 0, 0, 0, 0 },
        { 315, 231, 239, 226, 0, 0, 0, 0, 0, 13, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 222, 188, 214, 287, 0, 0, 0, 0, 0, 2, 50, 61, 0, 0, 0, 0 },
        { 256, 182, 205, 282, 0, 0, 0, 0, 0, 2, 21, 76, 0, 0, 0, 0 },
        { 281, 214, 217, 222, 0, 0, 0, 0, 0, 1, 48, 41, 0, 0, 0, 0 },
        { 263, 194, 225, 225, 0, 0, 0, 0, 0, 2, 15, 100, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 170, 192, 242, 293, 0, 0, 0, 0, 0, 1, 68, 58, 0, 0, 0, 0 },
        { 199, 210, 213, 291, 0, 0, 0, 0, 0, 1, 14, 96, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } },
      { { 106, 69, 107, 278, 9, 15, 20, 45, 49, 23, 23, 88, 36, 74, 25, 57 },
        { 105, 72, 81, 98, 45, 49, 47, 50, 56, 72, 30, 81, 33, 95, 27, 83 },
        { 211, 105, 109, 120, 57, 62, 43, 49, 52, 58, 42, 116, 0, 0, 0, 0 },
        { 1008, 0, 0, 0, 0, 0, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 131, 57, 98, 172, 19, 40, 37, 64, 69, 22, 41, 52, 51, 77, 35, 59 },
        { 176, 83, 93, 202, 22, 24, 28, 47, 50, 16, 12, 93, 26, 76, 17, 59 },
        { 136, 72, 89, 95, 46, 59, 47, 56, 61, 68, 35, 51, 32, 82, 26, 69 },
        { 122, 80, 87, 105, 49, 47, 46, 46, 57, 52, 13, 90, 19, 103, 15, 93 },
        { 1009, 0, 0, 0, 0, 0, 0, 0, 0, 15, 0, 0, 0, 0, 0, 0 },
        { 1011, 0, 0, 0, 0, 0, 0, 0, 0, 13, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 202, 20, 84, 114, 14, 60, 41, 79, 99, 21, 41, 15, 50, 84, 34, 66 },
        { 196, 44, 23, 72, 30, 22, 28, 57, 67, 13, 4, 165, 15, 148, 9, 131 },
        { 882, 0, 0, 0, 0, 0, 0, 0, 0, 142, 0, 0, 0, 0, 0, 0 },
        { 840, 0, 0, 0, 0, 0, 0, 0, 0, 184, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } },
      { { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 } },
      { { 213, 110, 141, 269, 12, 16, 15, 19, 21, 11, 38, 68, 22, 29, 16, 24 },
        { 216, 119, 128, 143, 38, 41, 26, 30, 31, 30, 42, 70, 23, 36, 19, 32 },
        { 367, 149, 154, 154, 38, 35, 17, 21, 21, 10, 22, 36, 0, 0, 0, 0 },
        { 1022, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 219, 96, 127, 191, 21, 40, 25, 32, 34, 18, 45, 45, 33, 39, 26, 33 },
        { 296, 99, 122, 198, 23, 21, 19, 24, 25, 13, 20, 64, 23, 32, 18, 27 },
        { 275, 128, 142, 143, 35, 48, 23, 30, 29, 18, 42, 36, 18, 23, 14, 20 },
        { 239, 132, 166, 175, 36, 27, 19, 21, 24, 14, 13, 85, 9, 31, 8, 25 },
        { 1022, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0 },
        { 1022, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 309, 25, 79, 59, 25, 80, 34, 53, 61, 25, 49, 23, 43, 64, 36, 59 },
        { 270, 57, 40, 54, 50, 42, 41, 53, 56, 28, 17, 81, 45, 86, 34, 70 },
        { 1005, 0, 0, 0, 0, 0, 0, 0, 0, 19, 0, 0, 0, 0, 0, 0 },
        { 992, 0, 0, 0, 0, 0, 0, 0, 0, 32, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } },
      { { 133, 63, 55, 83, 57, 87, 58, 72, 68, 16, 24, 35, 29, 105, 25, 114 },
        { 131, 75, 74, 60, 71, 77, 65, 66, 73, 33, 21, 79, 20, 83, 18, 78 },
        { 276, 95, 82, 58, 86, 93, 63, 60, 64, 17, 38, 92, 0, 0, 0, 0 },
        { 1006, 0, 0, 0, 0, 0, 0, 0, 0, 18, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 147, 49, 75, 78, 50, 97, 60, 67, 76, 17, 42, 35, 31, 93, 27, 80 },
        { 157, 49, 58, 75, 61, 52, 56, 67, 69, 12, 15, 79, 24, 119, 11, 120 },
        { 178, 69, 83, 77, 69, 85, 72, 77, 77, 20, 35, 40, 25, 48, 23, 46 },
        { 174, 55, 64, 57, 73, 68, 62, 61, 75, 15, 12, 90, 17, 99, 16, 86 },
        { 1008, 0, 0, 0, 0, 0, 0, 0, 0, 16, 0, 0, 0, 0, 0, 0 },
        { 1018, 0, 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 266, 31, 63, 64, 21, 52, 39, 54, 63, 30, 52, 31, 48, 89, 46, 75 },
        { 272, 26, 32, 44, 29, 31, 32, 53, 51, 13, 13, 88, 22, 153, 16, 149 },
        { 923, 0, 0, 0, 0, 0, 0, 0, 0, 101, 0, 0, 0, 0, 0, 0 },
        { 969, 0, 0, 0, 0, 0, 0, 0, 0, 55, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } },
      { { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 },
        { 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64 } },
      { { 158, 92, 125, 298, 12, 15, 20, 29, 31, 12, 29, 67, 34, 44, 23, 35 },
        { 147, 94, 103, 123, 45, 48, 38, 41, 46, 48, 37, 78, 33, 63, 27, 53 },
        { 268, 126, 125, 136, 54, 53, 31, 38, 38, 33, 35, 87, 0, 0, 0, 0 },
        { 1018, 0, 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 159, 72, 103, 194, 20, 35, 37, 50, 56, 21, 39, 40, 51, 61, 38, 48 },
        { 259, 86, 95, 188, 32, 20, 25, 34, 37, 13, 12, 85, 25, 53, 17, 43 },
        { 189, 99, 113, 123, 45, 59, 37, 46, 48, 44, 39, 41, 31, 47, 26, 37 },
        { 175, 110, 113, 128, 58, 38, 33, 33, 43, 29, 13, 100, 14, 68, 12, 57 },
        { 1017, 0, 0, 0, 0, 0, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0 },
        { 1019, 0, 0, 0, 0, 0, 0, 0, 0, 5, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 208, 22, 84, 101, 21, 59, 44, 70, 90, 25, 59, 13, 64, 67, 49, 48 },
        { 277, 52, 32, 63, 43, 26, 33, 48, 54, 11, 6, 130, 18, 119, 11, 101 },
        { 963, 0, 0, 0, 0, 0, 0, 0, 0, 61, 0, 0, 0, 0, 0, 0 },
        { 979, 0, 0, 0, 0, 0, 0, 0, 0, 45, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        { 1024, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } }
    };

const int av2_default_warped_probs[FRAME_UPDATE_TYPES] = { 64, 64, 64, 64,
                                                           64, 64, 64 };

// Film grain random seed for the first keyframe (excluded from the table to
// avoid possible repetition).
#define FGS_KEYFRAME_SEED 25

#define FGS_SEED_TABLE_SIZE 30

// A table of random seeds for non-keyframe output pictures.
// Consecutive frames may use successive entries; the table wraps around.
// The values in the table have been selected based on visual
// inspection and should usually provide better visual quality than
// randomly assigned random_seed values. These values affect how the
// film grain synthesis template is generated.
static const uint16_t fgs_seed_table[FGS_SEED_TABLE_SIZE] = {
  87,   206,  441,  1088, 1249, 1256, 1400, 1401, 1458, 1491,
  2154, 2415, 2469, 2545, 2904, 2992, 3172, 3318, 3462, 3534,
  3652, 3841, 4028, 4423, 4448, 4555, 4620, 4660, 4773, 4835
};

// Advance the film grain seed to the next table entry and store it in
// cm->film_grain_params.random_seed ready for the following output picture.
static void set_and_advance_fgs_seed(AV2_COMP *cpi) {
  AV2_COMMON *const cm = &cpi->common;
  if (cm->cur_frame->display_order_hint != cpi->fgs_prev_doh)
    cpi->fgs_seed_idx = (cpi->fgs_seed_idx + 1) % FGS_SEED_TABLE_SIZE;
  cpi->fgs_prev_doh = cm->cur_frame->display_order_hint;
  cm->cur_frame->film_grain_params.random_seed =
      fgs_seed_table[cpi->fgs_seed_idx];
}

/* Convert cpi->active_map to BRU active map (SB-by-SB) */
void set_ard_active_map(AV2_COMP *cpi) {
  struct segmentation *const seg = &cpi->common.seg;
  const unsigned char *const active_map = cpi->active_map.map;
  const int mi_rows = cpi->common.mi_params.mi_rows;
  const int mi_cols = cpi->common.mi_params.mi_cols;
  BruInfo *bru_info = &cpi->common.bru;
  if (cpi->common.seq_params.enable_bru) {
    if (cpi->active_map.update) {
      const int unit_rows = cpi->common.bru.unit_rows;
      const int unit_cols = cpi->common.bru.unit_cols;
      if (cpi->active_map.enabled) {
        const int unit_size = cpi->common.seq_params.mib_size;
        uint8_t *const active_mode_map = bru_info->active_mode_map;

        // outer loops for superblock
        bru_info->blocks_skipped = 0;
        for (int r = 0, mi_row = 0, unit_idx = 0; r < unit_rows;
             r++, mi_row += unit_size) {
          for (int c = 0, mi_col = 0; c < unit_cols;
               c++, unit_idx++, mi_col += unit_size) {
            assert(mi_row <= mi_rows);
            assert(mi_col <= mi_cols);

            // compute number of source pixels within current superblock
            // compute number of MI rows and columns in current superblock
            const int mi_rows_in_sb = AVMMIN(unit_size, mi_rows - mi_row);
            const int mi_cols_in_sb = AVMMIN(unit_size, mi_cols - mi_col);
            const int mi_offset = (r * unit_size) * mi_cols + c * unit_size;

            // UNIT is active if any MI within it is active
            bool is_unit_active = false;
            for (int rr = 0; rr < mi_rows_in_sb; rr++) {
              for (int cc = 0; cc < mi_cols_in_sb; cc++) {
                if (active_map[mi_offset + rr * mi_cols + cc] ==
                    AM_SEGMENT_ID_ACTIVE)
                  is_unit_active = true;
              }
            }

            if (is_unit_active) {
              active_mode_map[unit_idx] = 3;
            } else {
              active_mode_map[unit_idx] = 0;
              bru_info->blocks_skipped++;
            }
          }
        }
      } else {
        memset(bru_info->active_mode_map, 2, bru_info->total_units);
      }
    }
    av2_disable_segmentation(seg);
    cpi->active_map.update = 0;
    return;
  }
}

void av2_apply_active_map(AV2_COMP *cpi) {
  struct segmentation *const seg = &cpi->common.seg;
  unsigned char *const seg_map = cpi->enc_seg.map;
  const unsigned char *const active_map = cpi->active_map.map;
  int i;

  assert(AM_SEGMENT_ID_ACTIVE == CR_SEGMENT_ID_BASE);

  if (frame_is_intra_only(&cpi->common)) {
    cpi->active_map.enabled = 0;
    cpi->active_map.update = 1;
  }

  if (cpi->active_map.update) {
    if (cpi->active_map.enabled) {
      for (i = 0;
           i < cpi->common.mi_params.mi_rows * cpi->common.mi_params.mi_cols;
           ++i)
        if (seg_map[i] == AM_SEGMENT_ID_ACTIVE) seg_map[i] = active_map[i];
      av2_enable_segmentation(seg);
      av2_enable_segfeature(seg, AM_SEGMENT_ID_INACTIVE, SEG_LVL_SKIP);
    } else {
      av2_disable_segfeature(seg, AM_SEGMENT_ID_INACTIVE, SEG_LVL_SKIP);
      if (seg->enabled) {
        seg->update_data = 1;
        seg->update_map = 1;
      }
    }
    cpi->active_map.update = 0;
  }
}

void av2_gop_bit_allocation(const AV2_COMP *cpi, RATE_CONTROL *const rc,
                            GF_GROUP *gf_group, int is_key_frame, int use_arf,
                            int64_t gf_group_bits);

static void process_tpl_stats_frame(AV2_COMP *cpi) {
  GF_GROUP *const gf_group = &cpi->gf_group;
  AV2_COMMON *const cm = &cpi->common;

  assert(IMPLIES(gf_group->size > 0, gf_group->index < gf_group->size));

  const int tpl_idx = gf_group->index;
  if (tpl_idx >= MAX_TPL_FRAME_IDX) return;
  TplParams *const tpl_data = &cpi->tpl_data;
  TplDepFrame *tpl_frame = &tpl_data->tpl_frame[tpl_idx];
  TplDepStats *tpl_stats = tpl_frame->tpl_stats_ptr;

  if (tpl_frame->is_valid) {
    int tpl_stride = tpl_frame->stride;
    int64_t intra_cost_base = 0;
    int64_t mc_dep_cost_base = 0;
    const int step = 1 << tpl_data->tpl_stats_block_mis_log2;
    const int row_step = step;
    const int col_step_sr = step;
    const int mi_cols_sr = av2_pixels_to_mi(cm->width);

    for (int row = 0; row < cm->mi_params.mi_rows; row += row_step) {
      for (int col = 0; col < mi_cols_sr; col += col_step_sr) {
        TplDepStats *this_stats = &tpl_stats[av2_tpl_ptr_pos(
            row, col, tpl_stride, tpl_data->tpl_stats_block_mis_log2)];
        int64_t mc_dep_delta =
            RDCOST(tpl_frame->base_rdmult, this_stats->mc_dep_rate,
                   this_stats->mc_dep_dist);
        intra_cost_base += (this_stats->recrf_dist << RDDIV_BITS);
        mc_dep_cost_base +=
            (this_stats->recrf_dist << RDDIV_BITS) + mc_dep_delta;
      }
    }

    if (mc_dep_cost_base <= 0 || intra_cost_base <= 0) {
      tpl_frame->is_valid = 0;
      cpi->rd.r0_gf_index = -1;
    } else {
      avm_clear_system_state();
      cpi->rd.r0 = (double)intra_cost_base / mc_dep_cost_base;
      cpi->rd.r0_gf_index = tpl_idx;
      if (is_frame_tpl_eligible(gf_group, gf_group->index)) {
        const int prior_gfu_boost = cpi->rc.gfu_boost;
        if (cpi->lap_enabled) {
          double min_boost_factor = sqrt(cpi->rc.baseline_gf_interval);
          const int gfu_boost = get_gfu_boost_from_r0_lap(
              min_boost_factor, MAX_GFUBOOST_FACTOR, cpi->rd.r0,
              cpi->rc.num_stats_required_for_gfu_boost);
          cpi->rc.gfu_boost = combine_prior_with_tpl_boost(
              min_boost_factor, MAX_BOOST_COMBINE_FACTOR, cpi->rc.gfu_boost,
              gfu_boost, cpi->rc.num_stats_used_for_gfu_boost);
        } else {
          const int gfu_boost = (int)(200.0 / AVMMAX(cpi->rd.r0, 1e-6));
          cpi->rc.gfu_boost = combine_prior_with_tpl_boost(
              MIN_BOOST_COMBINE_FACTOR, MAX_BOOST_COMBINE_FACTOR,
              cpi->rc.gfu_boost, gfu_boost, cpi->rc.frames_to_key);
        }
        // Upward-only TPL GOP bit reallocation: when TPL determines an ARF has
        // higher long-horizon propagation than the first-pass prior (e.g., last
        // GOP before a scene cut where forward_frames==0 floored prior boost to
        // 50 * b_frames), update the GOP bit allocation upward so the ARF
        // receives its true R-D share. Avoid lowering allocations downward
        // because AV2's 200.0 / r0 constant under-estimates high-motion priors.
        const FRAME_UPDATE_TYPE ut = gf_group->update_type[gf_group->index];
        if (is_stat_consumption_stage(cpi) &&
            (ut == ARF_UPDATE || ut == GF_UPDATE) &&
            cpi->rc.gf_group_bits > 0 && cpi->rc.gfu_boost > prior_gfu_boost) {
          const int is_kf_gop = (gf_group->update_type[0] == KF_UPDATE ||
                                 gf_group->update_type[0] == KFFLT_UPDATE);
          av2_gop_bit_allocation(cpi, &cpi->rc, gf_group, is_kf_gop,
                                 gf_group->arf_index != -1,
                                 cpi->rc.gf_group_bits);
          cpi->rc.base_frame_target = gf_group->bit_allocation[gf_group->index];
          av2_set_target_rate(cpi, cm->width, cm->height);
        }
      }
      avm_clear_system_state();
    }
  }
}

void av2_set_size_dependent_vars(AV2_COMP *cpi, int *q, int *bottom_index,
                                 int *top_index) {
  AV2_COMMON *const cm = &cpi->common;

  // Setup variables that depend on the dimensions of the frame.
  av2_set_speed_features_framesize_dependent(cpi, cpi->speed);

  GF_GROUP *gf_group = &cpi->gf_group;
  cpi->rd.r0_gf_index = -1;
  if (cpi->oxcf.algo_cfg.enable_tpl_model &&
      is_frame_tpl_eligible(gf_group, gf_group->index)) {
    process_tpl_stats_frame(cpi);
    av2_tpl_rdmult_setup(cpi);
  } else if (cpi->oxcf.algo_cfg.enable_tpl_model &&
             cpi->oxcf.q_cfg.deltaq_mode == DELTA_Q_OBJECTIVE &&
             cpi->oxcf.q_cfg.aq_mode == NO_AQ &&
             gf_group->index < MAX_TPL_FRAME_IDX &&
             gf_group->update_type[gf_group->index] == INTNL_ARF_UPDATE &&
             cpi->tpl_data.tpl_frame[gf_group->index].is_valid) {
    // Frame-normalized cross-SB TPL rdmult scaling on internal ARFs (L2..L5)
    // without writing delta-q syntax bits (pure encoder-only RDO modulation,
    // read-only inside row-MT encoding).
    process_tpl_stats_frame(cpi);
    av2_tpl_rdmult_setup(cpi);
    const int mi_cols_sr = av2_pixels_to_mi(cm->width);
    const int num_mi_w = mi_size_wide[BLOCK_16X16];
    const int num_mi_h = mi_size_high[BLOCK_16X16];
    const int num_cols = (mi_cols_sr + num_mi_w - 1) / num_mi_w;
    const int num_rows = (cm->mi_params.mi_rows + num_mi_h - 1) / num_mi_h;
    const int nblks = num_rows * num_cols;
    if (cpi->tpl_data.tpl_frame[gf_group->index].is_valid && nblks > 0 &&
        cpi->tpl_rdmult_scaling_factors != NULL &&
        cpi->tpl_sb_rdmult_scaling_factors != NULL) {
      avm_clear_system_state();
      double log_sum = 0.0;
      for (int idx = 0; idx < nblks; ++idx) {
        log_sum += log(AVMMAX(cpi->tpl_rdmult_scaling_factors[idx], 1e-4));
      }
      const double inv_gmean = exp(-log_sum / (double)nblks);
      for (int idx = 0; idx < nblks; ++idx) {
        const double sc = cpi->tpl_rdmult_scaling_factors[idx] * inv_gmean;
        cpi->tpl_sb_rdmult_scaling_factors[idx] = fclamp(sc, 0.5, 2.0);
      }
      avm_clear_system_state();
    }
  }

  if (cm->bridge_frame_info.is_bridge_frame) {
    *q = cm->quant_params.base_qindex;
  } else {
    // Decide q and q bounds.
    *q = av2_rc_pick_q_and_bounds(cpi, &cpi->rc, cm->width, cm->height,
                                  cpi->gf_group.index, bottom_index, top_index);
  }
  // Prevent subsequent GOP pre-scans (e.g. in scale.c) from reusing this
  // frame's r0 as if it were computed for another gf_index.
  cpi->rd.r0_gf_index = -1;

  if (cpi->oxcf.rc_cfg.over_shoot_pct == 0) {
    *top_index = cpi->rc.worst_quality;
  }
  if (cpi->oxcf.rc_cfg.under_shoot_pct == 0) {
    *bottom_index = cpi->rc.best_quality;
  }
}

void reset_film_grain_chroma_params(avm_film_grain_t *pars) {
  pars->fgm_points[2] = 0;
  pars->cr_mult = 0;
  pars->cr_luma_mult = 0;
  memset(pars->fgm_scaling_points_2, 0, sizeof(pars->fgm_scaling_points_2));
  memset(pars->ar_coeffs_cr, 0, sizeof(pars->ar_coeffs_cr));
  pars->fgm_points[1] = 0;
  pars->cb_mult = 0;
  pars->cb_luma_mult = 0;
  pars->fgm_scale_from_channel0_flag = 0;
  memset(pars->fgm_scaling_points_1, 0, sizeof(pars->fgm_scaling_points_1));
  memset(pars->ar_coeffs_cb, 0, sizeof(pars->ar_coeffs_cb));
}

void av2_update_film_grain_parameters(struct AV2_COMP *cpi,
                                      const AV2EncoderConfig *oxcf) {
  AV2_COMMON *const cm = &cpi->common;
  cpi->oxcf = *oxcf;
  const TuneCfg *const tune_cfg = &oxcf->tune_cfg;

  if (cpi->film_grain_table) {
    avm_film_grain_table_free(cpi->film_grain_table);
    avm_free(cpi->film_grain_table);
    cpi->film_grain_table = NULL;
  }

  if (tune_cfg->film_grain_test_vector) {
    cm->seq_params.film_grain_params_present = 1;
    if (cm->current_frame.frame_type == KEY_FRAME) {
      memcpy(&cm->film_grain_params,
             film_grain_test_vectors + tune_cfg->film_grain_test_vector - 1,
             sizeof(cm->film_grain_params));
      if (oxcf->tool_cfg.enable_monochrome)
        reset_film_grain_chroma_params(&cm->film_grain_params);
      cm->film_grain_params.bit_depth = cm->seq_params.bit_depth;
      if (cm->ci_params_encoder.color_info.full_range_flag ==
          AVM_CR_FULL_RANGE) {
        cm->film_grain_params.clip_to_restricted_range = 0;
      }
      if (cm->ci_params_per_layer[cm->mlayer_id]
                  .color_info.matrix_coefficients == AVM_CICP_MC_IDENTITY ||
          cm->ci_params_per_layer[cm->mlayer_id]
                  .color_info.matrix_coefficients == AVM_CICP_MC_SMPTE_YCGCO ||
          cm->ci_params_per_layer[cm->mlayer_id]
                  .color_info.matrix_coefficients == AVM_CICP_MC_YCGCO_RE ||
          cm->ci_params_per_layer[cm->mlayer_id]
                  .color_info.matrix_coefficients == AVM_CICP_MC_YCGCO_RO)
        cm->film_grain_params.mc_identity = 1;
      else
        cm->film_grain_params.mc_identity = 0;
    }
  } else if (tune_cfg->film_grain_table_filename) {
    cm->seq_params.film_grain_params_present = 1;

    cpi->film_grain_table = avm_malloc(sizeof(*cpi->film_grain_table));
    memset(cpi->film_grain_table, 0, sizeof(avm_film_grain_table_t));

    avm_film_grain_table_read(cpi->film_grain_table,
                              tune_cfg->film_grain_table_filename, &cm->error);
  } else {
#if CONFIG_DENOISE
    cm->seq_params.film_grain_params_present = (cpi->oxcf.noise_level > 0);
#else
    cm->seq_params.film_grain_params_present = 0;
#endif
    memset(&cm->film_grain_params, 0, sizeof(cm->film_grain_params));
    cm->film_grain_params.block_size = tune_cfg->film_grain_block_size;
  }
}

void av2_scale_references(AV2_COMP *cpi, const InterpFilter filter,
                          const int phase, const int use_optimized_scaler) {
  AV2_COMMON *cm = &cpi->common;
  const int num_planes = av2_num_planes(cm);
  MV_REFERENCE_FRAME ref_frame;

  for (ref_frame = 0; ref_frame < INTER_REFS_PER_FRAME; ++ref_frame) {
    // Need to convert from AVM_REFFRAME to index into ref_mask (subtract 1).
    if (cm->ref_frame_flags & (1 << ref_frame)) {
      BufferPool *const pool = cm->buffer_pool;
      const YV12_BUFFER_CONFIG *const ref =
          get_ref_frame_yv12_buf(cm, ref_frame);

      if (ref == NULL) {
        cpi->scaled_ref_buf[ref_frame] = NULL;
        continue;
      }

      if (ref->y_crop_width != cm->width || ref->y_crop_height != cm->height) {
        // Replace the reference buffer with a copy having a thicker border,
        // if the reference buffer is higher resolution than the current
        // frame, and the border is thin.
        if ((ref->y_crop_width > cm->width ||
             ref->y_crop_height > cm->height) &&
            ref->border < AVM_BORDER_IN_PIXELS) {
          RefCntBuffer *ref_fb = get_ref_frame_buf(cm, ref_frame);
          if (avm_yv12_realloc_with_new_border(
                  &ref_fb->buf, AVM_BORDER_IN_PIXELS,
                  cm->features.byte_alignment, num_planes,
                  cpi->alloc_pyramid) != 0) {
            avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                               "Failed to allocate frame buffer");
          }
        }
        int force_scaling = 0;
        RefCntBuffer *new_fb = cpi->scaled_ref_buf[ref_frame];
        if (new_fb == NULL) {
          check_ref_count_status_enc(cpi);
          const int new_fb_idx = get_free_fb(cm);
          if (new_fb_idx == INVALID_IDX) {
            avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                               "Unable to find free frame buffer");
          }
          force_scaling = 1;
          new_fb = &pool->frame_bufs[new_fb_idx];
        }

        if (force_scaling || new_fb->buf.y_crop_width != cm->width ||
            new_fb->buf.y_crop_height != cm->height) {
          if (avm_realloc_frame_buffer(
                  &new_fb->buf, cm->width, cm->height,
                  cm->seq_params.subsampling_x, cm->seq_params.subsampling_y,
                  AVM_BORDER_IN_PIXELS, cm->features.byte_alignment, NULL, NULL,
                  NULL, cpi->alloc_pyramid)) {
            if (force_scaling) {
              // Release the reference acquired in the get_free_fb() call above.
              --new_fb->ref_count;
            }
            avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                               "Failed to allocate frame buffer");
          }
#if CONFIG_LANCZOS_RESAMPLE
          if (!av2_try_resize_lanczos_and_extend_frame(
                  ref, &new_fb->buf, (int)cm->seq_params.bit_depth,
                  num_planes)) {
#endif  // CONFIG_LANCZOS_RESAMPLE
            if (use_optimized_scaler && cm->seq_params.bit_depth == AVM_BITS_8)
              av2_resize_and_extend_frame(ref, &new_fb->buf, filter, phase,
                                          num_planes);
            else
              av2_resize_and_extend_frame_nonnormative(
                  ref, &new_fb->buf, (int)cm->seq_params.bit_depth, num_planes);
#if CONFIG_LANCZOS_RESAMPLE
          }
#endif  // CONFIG_LANCZOS_RESAMPLE
          cpi->scaled_ref_buf[ref_frame] = new_fb;
          alloc_frame_mvs(cm, new_fb);
        }
      } else {
        RefCntBuffer *buf = get_ref_frame_buf(cm, ref_frame);
        buf->buf.y_crop_width = ref->y_crop_width;
        buf->buf.y_crop_height = ref->y_crop_height;
        cpi->scaled_ref_buf[ref_frame] = buf;
        ++buf->ref_count;
      }
    } else {
      if (!has_no_stats_stage(cpi)) cpi->scaled_ref_buf[ref_frame] = NULL;
    }
  }
}

BLOCK_SIZE av2_select_sb_size(const AV2_COMP *const cpi) {
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;

  if (oxcf->tool_cfg.superblock_size == AVM_SUPERBLOCK_SIZE_64X64)
    return BLOCK_64X64;
  if (oxcf->tool_cfg.superblock_size == AVM_SUPERBLOCK_SIZE_128X128)
    return BLOCK_128X128;
  if (oxcf->tool_cfg.superblock_size == AVM_SUPERBLOCK_SIZE_256X256)
    return BLOCK_256X256;

  assert(oxcf->tool_cfg.superblock_size == AVM_SUPERBLOCK_SIZE_DYNAMIC);

  const int short_side =
      AVMMIN(oxcf->frm_dim_cfg.width, oxcf->frm_dim_cfg.height);
  BLOCK_SIZE chosen;
  if (oxcf->mode == GOOD && oxcf->speed >= 8) {
    // At GOOD speed >= 8, cap superblock size consistently across resize and
    // non-resize (and regardless of two-pass partition search) to limit
    // partition search cost: 128x128 at >= 720p, 64x64 below 720p.
    chosen = short_side >= 720 ? BLOCK_128X128 : BLOCK_64X64;
  } else if (oxcf->mode == REALTIME && oxcf->speed >= 9) {
    // At REALTIME speed >= 9, use 64x64 superblocks at <= 720p and 128x128
    // above 720p consistently across resize and non-resize.
    chosen = short_side > 720 ? BLOCK_128X128 : BLOCK_64X64;
  } else if (oxcf->resize_cfg.resize_mode != RESIZE_NONE) {
    // Use the configured size (top resolution) on resize so superblock size
    // stays constant across frames and passes, while matching the RESIZE_NONE
    // speed heuristic at the top resolution.
    if (oxcf->speed >= 3 && !av2_wants_two_pass_partition(oxcf)) {
      chosen = short_side > 480 ? BLOCK_128X128 : BLOCK_64X64;
    } else {
      chosen = short_side >= 720  ? BLOCK_256X256
               : short_side > 480 ? BLOCK_128X128
                                  : BLOCK_64X64;
    }
  } else if (oxcf->speed >= 3 && !av2_wants_two_pass_partition(oxcf)) {
    // TODO(any): Possibly could improve this with a heuristic.
    // When resize is on, 'cm->width / height' can change between calls, so we
    // don't apply this heuristic there. Things break if superblock size
    // changes between the first pass and second pass encoding, which is why
    // this heuristic is not configured as a speed-feature. For speeds < 8,
    // two-pass partition search prefers a larger superblock, so the small-SB
    // heuristic is guarded on the same predicate.
    const AV2_COMMON *const cm = &cpi->common;
    chosen = AVMMIN(cm->width, cm->height) > 480 ? BLOCK_128X128 : BLOCK_64X64;
  } else {
    chosen = short_side >= 720 ? BLOCK_256X256 : BLOCK_128X128;
  }

  // Never choose an SB larger than the shortest side of the frame. This
  // avoids a known issue where two-pass partition on multi-layer content
  // produces a malformed OBU when the SB spans a small frame.
  while (chosen != BLOCK_64X64 && block_size_wide[chosen] > short_side) {
    chosen = (chosen == BLOCK_256X256) ? BLOCK_128X128 : BLOCK_64X64;
  }
  return chosen;
}

void reallocate_sb_size_dependent_buffers(AV2_COMP *cpi) {
  // Note: this is heavier than it needs to be. We can avoid reallocating some
  // of the buffers.
  AV2_COMMON *const cm = &cpi->common;
  const int num_planes = av2_num_planes(cm);

  av2_set_tile_info(cm, &cpi->oxcf.tile_cfg, cpi->oxcf.resize_cfg.resize_mode);
  av2_free_context_buffers(cm);
  av2_free_shared_coeff_buffer(&cpi->td.shared_coeff_buf);
  av2_free_sms_tree(&cpi->td);
  av2_free_sms_bufs(&cpi->td);
#if CONFIG_ML_PART_SPLIT
  av2_part_prune_tflite_close(&(cpi->td.partition_model));
#endif  // CONFIG_ML_PART_SPLIT
#if CONFIG_DIP_EXT_PRUNING
  intra_dip_mode_prune_close(&(cpi->td.dip_pruning_model));
#endif  // CONFIG_DIP_EXT_PRUNING
  av2_free_pmc(cpi->td.firstpass_ctx, num_planes);
  cpi->td.firstpass_ctx = NULL;
  alloc_compressor_data(cpi);
  alloc_mb_mode_info_buffers(cpi);
  if (av2_alloc_above_context_buffers(&cm->above_contexts, cm->tiles.rows,
                                      cm->mi_params.mi_cols, num_planes)) {
    avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                       "Failed to allocate context buffers");
  }

  const int old_restoration_unit_size = cm->rst_info[0].restoration_unit_size;

  const SequenceHeader *const seq_params = &cm->seq_params;
  const int frame_width = cm->width;
  const int frame_height = cm->height;

  set_restoration_unit_size(cm, frame_width, frame_height,
                            seq_params->subsampling_x,
                            seq_params->subsampling_y, cm->rst_info);
  if (old_restoration_unit_size != cm->rst_info[0].restoration_unit_size) {
    for (int i = 0; i < num_planes; ++i)
      cm->rst_info[i].frame_restoration_type = RESTORE_NONE;

    av2_alloc_restoration_buffers(cm);
  }
}

void av2_setup_frame(AV2_COMP *cpi) {
  AV2_COMMON *const cm = &cpi->common;
  // Set up entropy context depending on frame type. The decoder mandates
  // the use of the default context, index 0, for keyframes and inter
  // frames where the s-frame or intra_only flag is set. For
  // other inter-frames the encoder currently uses only two contexts;
  // context 1 for ALTREF frames and context 0 for the others.

  if (frame_is_intra_only(cm) || frame_is_sframe(cm) ||
      cpi->ext_flags.use_primary_ref_none) {
    av2_setup_past_independence(cm);
  }

  const BLOCK_SIZE old_sb_size = cm->sb_size;
  if ((cm->current_frame.frame_type == KEY_FRAME &&
       cm->immediate_output_picture) ||
      frame_is_sframe(cm)) {
    if (!cpi->seq_params_locked) {
      set_sb_size(cm, av2_select_sb_size(cpi));
    }
  } else {
    const RefCntBuffer *const primary_ref_buf =
        get_primary_ref_frame_buf(cm, cm->features.primary_ref_frame);
    if (primary_ref_buf == NULL) {
      av2_setup_past_independence(cm);
      cm->seg.update_map = 1;
      cm->seg.update_data = 1;
    } else if (cm->features.cross_frame_context ==
               CROSS_FRAME_CONTEXT_DISABLED) {
      av2_set_default_frame_contexts(cm);
    } else {
      *cm->fc = primary_ref_buf->frame_context;
      int ref_frame_used = PRIMARY_REF_NONE;
      int map_idx = INVALID_IDX;
      get_secondary_reference_frame_idx(cm, &ref_frame_used, &map_idx);
      avg_primary_secondary_references(cm, ref_frame_used, map_idx);
    }
  }
  av2_set_frame_sb_size(cm, cm->seq_params.sb_size);
  cpi->td.sb_size = cm->sb_size;
  av2_set_tile_info(cm, &cpi->oxcf.tile_cfg, cpi->oxcf.resize_cfg.resize_mode);
  if (cm->sb_size != old_sb_size) {
    // Reallocate sb_size-dependent buffers if the sb_size has changed.
    reallocate_sb_size_dependent_buffers(cpi);
  } else if (cpi->alloc_width < cm->width || cpi->alloc_height < cm->height) {
    av2_free_context_buffers(cm);
    av2_free_shared_coeff_buffer(&cpi->td.shared_coeff_buf);
    av2_free_sms_tree(&cpi->td);
    av2_free_sms_bufs(&cpi->td);
#if CONFIG_ML_PART_SPLIT
    av2_part_prune_tflite_close(&(cpi->td.partition_model));
#endif  // CONFIG_ML_PART_SPLIT
#if CONFIG_DIP_EXT_PRUNING
    intra_dip_mode_prune_close(&(cpi->td.dip_pruning_model));
#endif  // CONFIG_DIP_EXT_PRUNING
    av2_free_pmc(cpi->td.firstpass_ctx, av2_num_planes(cm));
    cpi->td.firstpass_ctx = NULL;
    alloc_compressor_data(cpi);
    alloc_mb_mode_info_buffers(cpi);
    if (av2_alloc_above_context_buffers(&cm->above_contexts, cm->tiles.rows,
                                        cm->mi_params.mi_cols,
                                        av2_num_planes(cm))) {
      avm_internal_error(&cm->error, AVM_CODEC_MEM_ERROR,
                         "Failed to allocate context buffers");
    }
  }

  av2_zero(cm->cur_frame->interp_filter_selected);
  cm->prev_frame =
      get_primary_ref_frame_buf(cm, cm->features.derived_primary_ref_frame);
  cpi->vaq_refresh = 0;
}

#define STRICT_PSNR_DIFF_THRESH 0.88

// Encode key frame with/without screen content tools to determine whether
// screen content tools should be enabled for this key frame group or not.
// The first encoding is without screen content tools.
// The second encoding is with screen content tools.
// We compare the psnr and frame size to make the decision.
static void screen_content_tools_determination(
    AV2_COMP *cpi, const int orig_allow_sc, const int orig_allow_intrabc,
    const SccFrameLevel orig_scc_type, const bool gate_by_kf_trial,
    const int pass, int *projected_size_pass, PSNR_STATS *psnr) {
  AV2_COMMON *const cm = &cpi->common;
  FeatureFlags *const features = &cm->features;
  projected_size_pass[pass] = cpi->rc.projected_frame_size;

  const uint32_t in_bit_depth = cpi->oxcf.input_cfg.input_bit_depth;
  const uint32_t bit_depth = cpi->td.mb.e_mbd.bd;
  const YV12_BUFFER_CONFIG *b =
      cpi->common.show_existing_frame
          ? &cpi->common.ref_frame_map[cm->sef_ref_fb_idx]->buf
          : &cpi->common.cur_frame->buf;
  avm_calc_highbd_psnr(cpi->source, b, &psnr[pass], bit_depth, in_bit_depth,
                       is_lossless_requested(&cpi->oxcf.rc_cfg));

  if (pass != 1) return;

  const bool use_hbd_psnr = (cpi->b_calculate_psnr == 2);
  const double psnr_diff = use_hbd_psnr
                               ? psnr[1].psnr_hbd[0] - psnr[0].psnr_hbd[0]
                               : psnr[1].psnr[0] - psnr[0].psnr[0];
  // Calculate % of palette mode to be chosen in a frame from mode decision.
  const double palette_ratio =
      (double)cpi->palette_pixel_num / (double)(cm->height * cm->width);
  const int psnr_diff_is_large = (psnr_diff > STRICT_PSNR_DIFF_THRESH);
  // Under palette gating, raise the ratio_is_large bar from >= 0.01% palette
  // pixels to >= 1.5% with > 4 dB/ratio gain, or >= 2.0% with >= 0.05 dB gain
  // (alongside psnr_diff > 0.88 dB above).
  // Note: These two conditions are intentionally separated because combining
  // them can cause division by zero under some compiler configurations (e.g.
  // clang-16 + address sanitizer) when palette_ratio == 0.0.
  const double min_palette_ratio = gate_by_kf_trial ? 0.015 : 0.0001;
  int ratio_is_large = (palette_ratio >= min_palette_ratio);
  if (ratio_is_large) {
    ratio_is_large =
        ((psnr_diff / palette_ratio) > 4) ||
        (gate_by_kf_trial && palette_ratio >= 0.02 && psnr_diff >= 0.05);
  }
  const int is_sc_encoding_much_better = (psnr_diff_is_large || ratio_is_large);
  if (is_sc_encoding_much_better) {
    // Use screen content tools, if we get coding gain.
    features->allow_screen_content_tools = 1;
    features->allow_intrabc = cpi->intrabc_used || orig_allow_intrabc;
    cpi->is_screen_content_type = SCC_FRAME_WEAK;
    cpi->kf_scc_level = GOP_SCC_TRIAL_PASSED;
  } else {
    // Use original screen content decision.
    features->allow_screen_content_tools = orig_allow_sc;
    features->allow_intrabc = orig_allow_intrabc;
    cpi->is_screen_content_type = orig_scc_type;
    cpi->kf_scc_level =
        orig_allow_sc
            ? (gate_by_kf_trial ? GOP_SCC_WEAK_NO_PAL : GOP_SCC_TRIAL_PASSED)
            : GOP_SCC_NONE;
  }
}

// Set some encoding parameters to make the encoding process fast.
// A fixed block partition size, and a large q is used.
static void set_encoding_params_for_screen_content(AV2_COMP *cpi,
                                                   const int pass) {
  AV2_COMMON *const cm = &cpi->common;
  if (pass == 0) {
    // In the first pass, encode without screen content tools.
    // Use a high q, and a fixed block size for fast encoding.
    cm->features.allow_screen_content_tools = 0;
    cm->features.allow_intrabc = 0;
    cpi->is_screen_content_type = SCC_FRAME_NONE;
    cpi->sf.part_sf.partition_search_type = FIXED_PARTITION;
    cpi->sf.part_sf.fixed_partition_size = BLOCK_32X32;
    return;
  }
  assert(pass == 1);
  // In the second pass, encode with screen content tools.
  // Use a high q, and a fixed block size for fast encoding.
  cm->features.allow_screen_content_tools = 1;
  // TODO(chengchen): turn intrabc on could lead to data race issue.
  // cm->allow_intrabc = 1;
  cpi->is_screen_content_type = SCC_FRAME_WEAK;
  cpi->sf.part_sf.partition_search_type = FIXED_PARTITION;
  cpi->sf.part_sf.fixed_partition_size = BLOCK_32X32;
}

// Determines whether to use screen content tools for the key frame group.
// Updates cm->features.allow_screen_content_tools, cm->features.allow_intrabc,
// cpi->is_screen_content_type, and cpi->kf_scc_level.
void av2_determine_sc_tools_with_encoding(AV2_COMP *cpi, const int q_orig) {
  AV2_COMMON *const cm = &cpi->common;
  const AV2EncoderConfig *const oxcf = &cpi->oxcf;
  const QuantizationCfg *const q_cfg = &oxcf->q_cfg;
  // Variables to help determine if we should allow screen content tools.
  int projected_size_pass[3] = { 0 };
  PSNR_STATS psnr[3];
  const int is_key_frame = cm->current_frame.frame_type == KEY_FRAME;
  // Inter frames reuse the preceding keyframe's cpi->kf_scc_level.
  if (!is_key_frame) return;
  if (cpi->sf.intra_sf.disable_palette) {
    if (cpi->kf_scc_level == GOP_SCC_TRIAL_CAND) {
      cpi->kf_scc_level = GOP_SCC_NONE;
    }
    return;
  }
  const int orig_allow_sc = cm->features.allow_screen_content_tools;
  const int orig_allow_intrabc = cm->features.allow_intrabc;
  const SccFrameLevel orig_scc_type = cpi->is_screen_content_type;
  const bool gate_by_kf_trial = av2_gate_palette_by_kf_trial(cpi, q_orig);
  // Trust the stricter per-frame check in av2_set_screen_content_options()
  // without running the trial; <= 2% low-color keyframes fast-reject below.
  if (av2_is_strong_scc(cpi)) {
    cpi->kf_scc_level = GOP_SCC_STRONG;
    return;
  }
  const bool allow_sc_kf_trial =
      (cm->seq_params.force_screen_content_tools == 2) &&
      (cpi->kf_scc_level >= GOP_SCC_TRIAL_CAND);
  if (gate_by_kf_trial && !allow_sc_kf_trial) {
    cpi->kf_scc_level = orig_allow_sc ? GOP_SCC_WEAK_NO_PAL : GOP_SCC_NONE;
    return;
  }
  // When gate_by_kf_trial is true, still run the trial on keyframes that only
  // passed the looser allow_screen_content_tools check.
  if (oxcf->kf_cfg.fwd_kf_enabled ||
      (!gate_by_kf_trial && orig_scc_type != SCC_FRAME_NONE)) {
    cpi->kf_scc_level = orig_allow_sc ? GOP_SCC_TRIAL_PASSED : GOP_SCC_NONE;
    return;
  }

  // TODO(chengchen): multiple encoding for the lossless mode is time consuming.
  // Find a better way to determine whether screen content tools should be used
  // for lossless coding.
  // Use a high q and a fixed partition to do quick encoding.
  const int q_for_screen_content_quick_run =
      is_lossless_requested(&oxcf->rc_cfg) ? q_orig : AVMMAX(q_orig, 200);
  // Save full speed/winner-mode state so q >= 200 overrides from
  // av2_set_speed_features_qindex_dependent() (e.g., predict_dc_level) do not
  // leak when q_orig is lower.
  const SPEED_FEATURES sf_orig = cpi->sf;
  const WinnerModeParams winner_mode_params_orig = cpi->winner_mode_params;

  // Setup necessary params for encoding, including frame source, etc.
  avm_clear_system_state();

  cpi->source =
      av2_scale_if_required(cm, cpi->unscaled_source, &cpi->scaled_source,
                            cm->features.interp_filter, 0, false);
  if (cpi->unscaled_last_source != NULL) {
    cpi->last_source = av2_scale_if_required(
        cm, cpi->unscaled_last_source, &cpi->scaled_last_source,
        cm->features.interp_filter, 0, false);
  }

  if (cm->seg.enabled) {
    if (!cm->seg.update_data && cm->prev_frame) {
      segfeatures_copy(&cm->seg, &cm->prev_frame->seg);
      cm->seg.enabled = cm->prev_frame->seg.enabled;
    } else {
      av2_calculate_segdata(&cm->seg);
    }
  } else {
    memset(&cm->seg, 0, sizeof(cm->seg));
  }
  // When cm->seg.enabled is false, cm->seg.enable_ext_seg is reset as 0,
  // and whoever using cm->seg.enable_ext_seg later causes mismatch.
  // Hence setting this before segfeatures_copy().
  cm->seg.enable_ext_seg = cm->seq_params.enable_ext_seg;
  segfeatures_copy(&cm->cur_frame->seg, &cm->seg);
  cm->cur_frame->seg.enabled = cm->seg.enabled;

  // The two encoding passes aim to help determine whether to use screen
  // content tools, with a high q and fixed partition.
  // Enable palette during pass 1 so the trial can measure its coding gain.
  cpi->kf_scc_level = GOP_SCC_TRIAL_PASSED;
  for (int pass = 0; pass < 2; ++pass) {
    set_encoding_params_for_screen_content(cpi, pass);
    av2_set_quantizer(cpi, q_cfg->qm_minlevel, q_cfg->qm_maxlevel,
                      q_for_screen_content_quick_run,
                      q_cfg->enable_chroma_deltaq);
    av2_set_speed_features_qindex_dependent(cpi, oxcf->speed);

    av2_setup_frame(cpi);

    av2_set_lossless(cpi);
    cm->features.tcq_mode = 0;
    av2_enc_setup_ph_frame(cpi);
    av2_init_quantizer(&cm->seq_params, &cpi->enc_quant_dequant_params, cm);

    // transform / motion compensation build reconstruction frame
    av2_encode_frame(cpi);
    // Screen content decision
    screen_content_tools_determination(cpi, orig_allow_sc, orig_allow_intrabc,
                                       orig_scc_type, gate_by_kf_trial, pass,
                                       projected_size_pass, psnr);
  }
  assert(is_key_frame);
  if (gate_by_kf_trial) {
    cpi->sf = sf_orig;
    cpi->winner_mode_params = winner_mode_params_orig;
  } else {
    // Set partition speed feature back.
    cpi->sf.part_sf.partition_search_type =
        sf_orig.part_sf.partition_search_type;
    cpi->sf.part_sf.fixed_partition_size = sf_orig.part_sf.fixed_partition_size;
  }
}

static void fix_interp_filter(InterpFilter *const interp_filter,
                              const FRAME_COUNTS *const counts) {
  if (*interp_filter == SWITCHABLE) {
    // Check to see if only one of the filters is actually used
    int count[SWITCHABLE_FILTERS] = { 0 };
    int num_filters_used = 0;
    for (int i = 0; i < SWITCHABLE_FILTERS; ++i) {
      for (int j = 0; j < SWITCHABLE_FILTER_CONTEXTS; ++j)
        count[i] += counts->switchable_interp[j][i];
      num_filters_used += (count[i] > 0);
    }
    if (num_filters_used == 1) {
      // Only one filter is used. So set the filter at frame level
      for (int i = 0; i < SWITCHABLE_FILTERS; ++i) {
        if (count[i]) {
          if (i == EIGHTTAP_REGULAR) *interp_filter = i;
          break;
        }
      }
    }
  }
}
void direct_existing_frames_to_current(AV2_COMP *const cpi) {
  AV2_COMMON *const cm = &cpi->common;
  cm->immediate_output_picture = 1;
  cm->cur_frame->implicit_output_picture = 1;
  cm->cur_frame->frame_output_done = 0;
  // copy from current_frame
  cm->cur_frame->order_hint = cm->current_frame.order_hint;
  cm->cur_frame->display_order_hint = cm->current_frame.display_order_hint;
  cm->cur_frame->absolute_poc = cm->current_frame.absolute_poc;
  cm->cur_frame->pyramid_level = cm->current_frame.pyramid_level;
  cm->cur_frame->tlayer_id = cm->current_frame.tlayer_id;
  cm->cur_frame->mlayer_id = cm->current_frame.mlayer_id;
  RefCntBuffer *const frame_to_show = cm->ref_frame_map[cm->sef_ref_fb_idx];

  if (frame_to_show == NULL) {
    avm_internal_error(&cm->error, AVM_CODEC_UNSUP_BITSTREAM,
                       "Buffer does not contain a reconstructed frame");
  }
  cm->cur_frame->frame_type = frame_to_show->frame_type;
}

void av2_finalize_encoded_frame(AV2_COMP *const cpi) {
  AV2_COMMON *const cm = &cpi->common;
  cm->cur_frame->allow_direct_use = cm->allow_direct_use;

  if (!cm->seq_params.single_picture_header_flag && cm->show_existing_frame &&
      !cm->derive_sef_order_hint) {
    direct_existing_frames_to_current(cpi);
  } else if (cm->show_existing_frame && cm->derive_sef_order_hint) {
    RefCntBuffer *const frame_to_show = cm->ref_frame_map[cm->sef_ref_fb_idx];

    if (frame_to_show == NULL) {
      avm_internal_error(&cm->error, AVM_CODEC_UNSUP_BITSTREAM,
                         "Buffer does not contain a reconstructed frame");
    }
    assign_frame_buffer_p(&cm->cur_frame, frame_to_show);
  }
  if (!cm->show_existing_frame && cm->seq_params.film_grain_params_present &&
      (cm->immediate_output_picture || cm->implicit_output_picture)) {
    // Keyframes start a new seed cycle; other frames use the seed that was
    // prepared by the previous call to advance_fgm_seed().
    if (cm->current_frame.cm_obu_type == OBU_CLOSED_LOOP_KEY) {
      cm->film_grain_params.random_seed = FGS_KEYFRAME_SEED;
      cpi->fgs_seed_idx = 0;
      cpi->fgs_prev_doh = cm->cur_frame->display_order_hint;
    }
    // Copy the current frame's film grain params to its RefCntBuffer slot.
    cm->cur_frame->film_grain_params = cm->film_grain_params;
    set_and_advance_fgs_seed(cpi);
  } else if (cm->show_existing_frame &&
             cm->seq_params.film_grain_params_present) {
    cm->cur_frame->film_grain_params =
        cm->ref_frame_map[cm->sef_ref_fb_idx]->film_grain_params;
    cm->cur_frame->fgm_id = cm->ref_frame_map[cm->sef_ref_fb_idx]->fgm_id;
    cm->fgm_id =
        cm->cur_frame
            ->fgm_id;  // Prevent stale cm->fgm_id overwriting SEF value
    // Prepare the random seed for the next output picture.
    set_and_advance_fgs_seed(cpi);
  }
  // Initialise all tiles' contexts from the global frame context
  for (int tile_col = 0; tile_col < cm->tiles.cols; tile_col++) {
    for (int tile_row = 0; tile_row < cm->tiles.rows; tile_row++) {
      const int tile_idx = tile_row * cm->tiles.cols + tile_col;
      cpi->tile_data[tile_idx].tctx = *cm->fc;
    }
  }

  fix_interp_filter(&cm->features.interp_filter, cpi->td.counts);
}

int av2_is_integer_mv(const YV12_BUFFER_CONFIG *cur_picture,
                      const YV12_BUFFER_CONFIG *last_picture,
                      ForceIntegerMVInfo *const force_intpel_info) {
  avm_clear_system_state();
  // check use hash ME
  int k;

  const int block_size = FORCE_INT_MV_DECISION_BLOCK_SIZE;
  const double threshold_current = 0.8;
  const double threshold_average = 0.95;
  const int max_history_size = 32;
  int T = 0;  // total block
  int C = 0;  // match with collocated block
  int S = 0;  // smooth region but not match with collocated block

  const int pic_width = cur_picture->y_width;
  const int pic_height = cur_picture->y_height;
  for (int i = 0; i + block_size <= pic_height; i += block_size) {
    for (int j = 0; j + block_size <= pic_width; j += block_size) {
      const int x_pos = j;
      const int y_pos = i;
      int match = 1;
      T++;

      // check whether collocated block match with current
      uint16_t *p_cur = cur_picture->y_buffer;
      uint16_t *p_ref = last_picture->y_buffer;
      int stride_cur = cur_picture->y_stride;
      int stride_ref = last_picture->y_stride;
      p_cur += (y_pos * stride_cur + x_pos);
      p_ref += (y_pos * stride_ref + x_pos);

      for (int tmpY = 0; tmpY < block_size && match; tmpY++) {
        for (int tmpX = 0; tmpX < block_size && match; tmpX++) {
          if (p_cur[tmpX] != p_ref[tmpX]) {
            match = 0;
          }
        }
        p_cur += stride_cur;
        p_ref += stride_ref;
      }

      if (match) {
        C++;
        continue;
      }

      if (av2_hash_is_horizontal_perfect(cur_picture, block_size, x_pos,
                                         y_pos) ||
          av2_hash_is_vertical_perfect(cur_picture, block_size, x_pos, y_pos)) {
        S++;
        continue;
      }
    }
  }

  assert(T > 0);
  double cs_rate = ((double)(C + S)) / ((double)(T));

  force_intpel_info->cs_rate_array[force_intpel_info->rate_index] = cs_rate;

  force_intpel_info->rate_index =
      (force_intpel_info->rate_index + 1) % max_history_size;
  force_intpel_info->rate_size++;
  force_intpel_info->rate_size =
      AVMMIN(force_intpel_info->rate_size, max_history_size);

  if (cs_rate < threshold_current) {
    return 0;
  }

  if (C == T) {
    return 1;
  }

  double cs_average = 0.0;

  for (k = 0; k < force_intpel_info->rate_size; k++) {
    cs_average += force_intpel_info->cs_rate_array[k];
  }
  cs_average /= force_intpel_info->rate_size;

  if (cs_average < threshold_average) {
    return 0;
  }

  if ((T - C - S) < 0) {
    return 1;
  }

  if (cs_average > 1.01) {
    return 1;
  }

  return 0;
}

void av2_set_mb_ssim_rdmult_scaling(AV2_COMP *cpi) {
  const CommonModeInfoParams *const mi_params = &cpi->common.mi_params;
  ThreadData *td = &cpi->td;
  MACROBLOCK *x = &td->mb;
  MACROBLOCKD *xd = &x->e_mbd;
  uint16_t *y_buffer = cpi->source->y_buffer;
  const int y_stride = cpi->source->y_stride;
  const int block_size = BLOCK_16X16;

  const int num_mi_w = mi_size_wide[block_size];
  const int num_mi_h = mi_size_high[block_size];
  const int num_cols = (mi_params->mi_cols + num_mi_w - 1) / num_mi_w;
  const int num_rows = (mi_params->mi_rows + num_mi_h - 1) / num_mi_h;
  double log_sum = 0.0;

  // Loop through each 16x16 block.
  for (int row = 0; row < num_rows; ++row) {
    for (int col = 0; col < num_cols; ++col) {
      double var = 0.0, num_of_var = 0.0;
      const int index = row * num_cols + col;

      // Loop through each 8x8 block.
      for (int mi_row = row * num_mi_h;
           mi_row < mi_params->mi_rows && mi_row < (row + 1) * num_mi_h;
           mi_row += 2) {
        for (int mi_col = col * num_mi_w;
             mi_col < mi_params->mi_cols && mi_col < (col + 1) * num_mi_w;
             mi_col += 2) {
          struct buf_2d buf;
          const int row_offset_y = mi_row << 2;
          const int col_offset_y = mi_col << 2;

          buf.buf = y_buffer + row_offset_y * y_stride + col_offset_y;
          buf.stride = y_stride;

          var +=
              av2_high_get_sby_perpixel_variance(cpi, &buf, BLOCK_8X8, xd->bd);

          num_of_var += 1.0;
        }
      }
      var = var / num_of_var;

      // Curve fitting with an exponential model on all 16x16 blocks from the
      // midres dataset.
      var = 67.035434 * (1 - exp(-0.0021489 * var)) + 17.492222;
      cpi->ssim_rdmult_scaling_factors[index] = var;
      log_sum += log(var);
    }
  }
  log_sum = exp(log_sum / (double)(num_rows * num_cols));

  for (int row = 0; row < num_rows; ++row) {
    for (int col = 0; col < num_cols; ++col) {
      const int index = row * num_cols + col;
      cpi->ssim_rdmult_scaling_factors[index] /= log_sum;
    }
  }
}

/* Active region detection and clustering */
void active_region_detection(AV2_COMP *cpi,
                             const YV12_BUFFER_CONFIG *cur_picture,
                             const YV12_BUFFER_CONFIG *last_picture) {
  AV2_COMMON *const cm = &cpi->common;
  unsigned char *const active_map = cpi->active_map.map;
  const int mi_rows = cpi->common.mi_params.mi_rows;
  const int mi_cols = cpi->common.mi_params.mi_cols;
  const int num_comps = cm->seq_params.monochrome ? 1 : 3;
  BruInfo *bru_info = &cm->bru;

  // Local ARD queue variables (moved from global cpi->enc_act_sb_queue)
  ARD_Queue *act_sb_queue[MAX_ACTIVE_REGION];
  // Initialize all queue pointers to NULL
  for (int i = 0; i < MAX_ACTIVE_REGION; i++) {
    act_sb_queue[i] = NULL;
  }

  if (cur_picture == NULL || last_picture == NULL) {
    cpi->active_map.update = 0;
    cpi->active_map.enabled = 0;
    memset(active_map, AM_SEGMENT_ID_ACTIVE, mi_rows * mi_cols);
    bru_info->blocks_skipped = 0;
    return;
  }

  cpi->active_map.update = 1;
  cpi->active_map.enabled = 1;
  memset(active_map, AM_SEGMENT_ID_INACTIVE, mi_rows * mi_cols);

  // compute active map based upon pixel-wise comparison
  for (int comp = 0; comp < num_comps; comp++) {
    const int uv_flag = (comp > 0);
    const int plane_width = cur_picture->widths[uv_flag];
    const int plane_height = cur_picture->heights[uv_flag];
    const int stride = cur_picture->strides[uv_flag];
    uint16_t *cur_buffer = cur_picture->buffers[comp];
    uint16_t *last_buffer = last_picture->buffers[comp];
    const int comp_mi_width =
        uv_flag ? (MI_SIZE >> cur_picture->subsampling_x) : MI_SIZE;
    const int comp_mi_height =
        uv_flag ? (MI_SIZE >> cur_picture->subsampling_y) : MI_SIZE;

    for (int r_mi = 0, mi_idx = 0; r_mi < mi_rows; r_mi++) {
      for (int c_mi = 0; c_mi < mi_cols; c_mi++, mi_idx++) {
        bool is_active = true;

        // only check if block is not active: once active always active
        if (active_map[mi_idx] == AM_SEGMENT_ID_INACTIVE) {
          int x_pos = c_mi * comp_mi_width;
          int y_pos = r_mi * comp_mi_height;
          uint16_t *cur_ptr = cur_buffer + y_pos * stride + x_pos;
          uint16_t *last_ptr = last_buffer + y_pos * stride + x_pos;
          int block_width = AVMMIN(comp_mi_width, plane_width - x_pos);
          int block_height = AVMMIN(comp_mi_height, plane_height - y_pos);

          is_active = false;
          for (int r = 0; r < block_height; r++) {
            for (int c = 0; c < block_width; c++) {
              if (cur_ptr[c] != last_ptr[c]) {
                is_active = true;
                goto next_block;
              }
            }
            cur_ptr += stride;
            last_ptr += stride;
          }
        }
      next_block:
        active_map[mi_idx] =
            is_active ? AM_SEGMENT_ID_ACTIVE : AM_SEGMENT_ID_INACTIVE;
        continue;
      }
    }
  }
  set_ard_active_map(cpi);
  // in set_ard_active_map, active region is set to '11' and inactive region is
  // set to '00' in cluster_active_regions, the rect regions are xor with '1'
  // such that active region become '10', extended active region is '01' the
  // inactive region (outside rects) are still '00'
  cluster_active_regions(bru_info->active_mode_map, bru_info->active_region,
                         bru_info->active_sb_in_region, act_sb_queue,
                         cm->bru.unit_cols, cm->bru.unit_rows,
                         &bru_info->num_active_regions, MAX_ACTIVE_REGION, 0);

  // Clean up local ARD queues after clustering is complete
  for (uint32_t r = 0; r < bru_info->num_active_regions; r++) {
    ARD_Queue *q = act_sb_queue[r];
    if (q == NULL) continue;
    // make sure every queue is empty
    while (!ard_is_queue_empty(q)) {
      ard_dequeue(q);
    }
    // after cleanup, free the ARD_Queue structure
    avm_free(q);
    act_sb_queue[r] = NULL;
  }
}
