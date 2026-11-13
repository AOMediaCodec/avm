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

#ifndef AVM_COMMON_ATLAS_COMPOSE_H_
#define AVM_COMMON_ATLAS_COMPOSE_H_

#include "avm/avm_image.h"
#include "avm/avmdx.h"

#ifdef __cplusplus
extern "C" {
#endif

// Composes the decoded frames of one temporal unit onto one canvas, using a
// MULTISTREAM_ATLAS (mode 3) or MULTISTREAM_ALPHA_ATLAS (mode 4) atlas, in the
// way of the informative composition process of Annex D.
//
//   atlas   - the atlas as reported by AV2D_GET_ATLAS_INFO: canvas size, and
//             per segment the position, the size and the alpha flag, plus the
//             background colour.
//   seg_src - atlas->num_segments entries; seg_src[i] is the frame to draw in
//             segment i (the caller chooses it, for example the previous
//             frame of the xlayer when it has none in this temporal unit). A
//             NULL entry leaves the segment as it is (the background, or an
//             earlier segment).
//   canvas  - allocated by the caller at the atlas size; its bit depth is the
//             bit depth of the composite. It is overwritten completely.
//
// The steps are: fill the canvas with the background colour; for each segment,
// in order, resample the frame to the segment size (bilinear), scale it to the
// canvas bit depth, and draw it clipped to the canvas, later segments over
// earlier ones. In mode 4 a segment flagged as alpha is a matte for the
// following texture segment, and the texture is blended as
//   out = Round2( ( alphaMax - a ) * out + a * texture, bitdepthAlpha )
//   with alphaMax = 1 << bitdepthAlpha, a taken from the luma of the matte at
//   the co-located position (alphaMax where the matte does not cover).
// The background is the signalled colour converted with BT.709 limited range;
// when none is signalled it is video black (Y = 16, U = V = 128, scaled to the
// bit depth).
//
// All images need a high bit depth format (16-bit storage). The frames must
// have the chroma format of the canvas. The matte uses its own bit depth.
//
// Returns 0 on success and -1 on a wrong atlas mode, a bad argument, a chroma
// format mismatch, a last segment flagged as alpha, or an allocation failure.
int atlas_compose_frame(const avm_atlas_info_t *atlas,
                        const avm_image_t *const *seg_src, avm_image_t *canvas);

// Returns a new image of w x h luma samples with the contents of `src`
// resampled to that size (the same bilinear filter as in the composition), and
// the format, bit depth and colour fields of `src`. The caller frees it with
// avm_img_free(). Returns NULL for a non-positive size, an image that is not
// in a high bit depth format, or an allocation failure.
avm_image_t *atlas_resample_image(const avm_image_t *src, int w, int h);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_COMMON_ATLAS_COMPOSE_H_
