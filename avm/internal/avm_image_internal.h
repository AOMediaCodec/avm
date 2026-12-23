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

/*!\file
 * \brief Describes the internal functions associated with the avm image
 * descriptor.
 *
 */
#ifndef AVM_AVM_INTERNAL_AVM_IMAGE_INTERNAL_H_
#define AVM_AVM_INTERNAL_AVM_IMAGE_INTERNAL_H_

#include <string.h>

#include "config/avm_config.h"
#include "avm/avm_image.h"

#ifdef __cplusplus
extern "C" {
#endif

/*!\brief Array of avm_metadata structs for an image. */
struct avm_metadata_array {
  size_t sz;                       /* Number of metadata structs in the list */
  avm_metadata_t **metadata_array; /* Array of metadata structs */
};

/*!\brief Alloc memory for avm_metadata_array struct.
 *
 * Allocate memory for avm_metadata_array struct.
 * If sz is 0 the avm_metadata_array struct's internal buffer list will be
 * NULL, but the avm_metadata_array struct itself will still be allocated.
 * Returns a pointer to the allocated struct or NULL on failure.
 *
 * \param[in]    sz       Size of internal metadata list buffer
 */
avm_metadata_array_t *avm_img_metadata_array_alloc(size_t sz);

/*!\brief Free metadata array struct.
 *
 * Free metadata array struct and all metadata structs inside.
 *
 * \param[in]    arr       Metadata array struct pointer
 */
void avm_img_metadata_array_free(avm_metadata_array_t *arr);

typedef void *(*avm_alloc_img_data_cb_fn_t)(void *priv, size_t size);

/*!\brief Open a descriptor, allocating storage for the underlying image by
 * using the provided callback function.
 *
 * Returns a descriptor for storing an image of the given format. The storage
 * for the image is allocated by using the provided callback function. Unlike
 * avm_img_alloc(), the returned descriptor does not own the storage for the
 * image. The caller is responsible for freeing the storage for the image.
 *
 * Note: If the callback function is invoked and succeeds,
 * avm_img_alloc_with_cb() is guaranteed to succeed. Therefore, if
 * avm_img_alloc_with_cb() fails, the caller is assured that no storage was
 * allocated.
 *
 * \param[in]    img       Pointer to storage for descriptor. If this parameter
 *                         is NULL, the storage for the descriptor will be
 *                         allocated on the heap.
 * \param[in]    fmt       Format for the image
 * \param[in]    d_w       Width of the image
 * \param[in]    d_h       Height of the image
 * \param[in]    align     Alignment, in bytes, of the image buffer and
 *                         each row in the image (stride).
 * \param[in]    alloc_cb  Callback function used to allocate storage for the
 *                         image.
 * \param[in]    cb_priv   The first argument ('priv') for the callback
 *                         function.
 *
 * \return Returns a pointer to the initialized image descriptor. If the img
 *         parameter is non-null, the value of the img parameter will be
 *         returned.
 */
avm_image_t *avm_img_alloc_with_cb(avm_image_t *img, avm_img_fmt_t fmt,
                                   unsigned int d_w, unsigned int d_h,
                                   unsigned int align,
                                   avm_alloc_img_data_cb_fn_t alloc_cb,
                                   void *cb_priv);

typedef void (*avm_img_upshift_plane_fn_t)(uint8_t *dst, ptrdiff_t dst_stride,
                                           const uint8_t *src,
                                           ptrdiff_t src_stride, int width,
                                           int height, int input_shift);

avm_img_upshift_plane_fn_t avm_select_upshift_plane_fn(int is_highbd);

void avm_img_upshift(avm_image_t *dst, const avm_image_t *src, int input_shift);

static AVM_INLINE void avm_img_zero_plane_u16(uint8_t *dst,
                                              ptrdiff_t dst_stride, int width,
                                              int height) {
  if (width <= 0 || height <= 0) return;
  const size_t row_bytes = (size_t)width * sizeof(uint16_t);
  for (int y = 0; y < height; ++y) {
    memset(dst, 0, row_bytes);
    dst += dst_stride;
  }
}

static AVM_INLINE void avm_img_copy_plane_u16(uint8_t *dst,
                                              ptrdiff_t dst_stride,
                                              const uint8_t *src,
                                              ptrdiff_t src_stride, int width,
                                              int height) {
  if (width <= 0 || height <= 0) return;
  const size_t row_bytes = (size_t)width * sizeof(uint16_t);
  for (int y = 0; y < height; ++y) {
    if (dst != src) {
      memcpy(dst, src, row_bytes);
    }
    src += src_stride;
    dst += dst_stride;
  }
}

static AVM_INLINE void avm_lowbd_upshift_tail(uint8_t *dst, const uint8_t *src,
                                              int x, int width,
                                              int input_shift) {
  for (; x < width; ++x) {
    const uint16_t v = (uint16_t)((uint32_t)src[x] << input_shift);
    memcpy(dst + (size_t)x * sizeof(uint16_t), &v, sizeof(v));
  }
}

static AVM_INLINE void avm_highbd_upshift_tail(uint8_t *dst, const uint8_t *src,
                                               int x, int width,
                                               int input_shift) {
  for (; x < width; ++x) {
    uint16_t s;
    memcpy(&s, src + (size_t)x * sizeof(uint16_t), sizeof(s));
    const uint16_t d = (uint16_t)((uint32_t)s << input_shift);
    memcpy(dst + (size_t)x * sizeof(uint16_t), &d, sizeof(d));
  }
}

void avm_lowbd_img_upshift_plane_c(uint8_t *dst, ptrdiff_t dst_stride,
                                   const uint8_t *src, ptrdiff_t src_stride,
                                   int width, int height, int input_shift);
void avm_highbd_img_upshift_plane_c(uint8_t *dst, ptrdiff_t dst_stride,
                                    const uint8_t *src, ptrdiff_t src_stride,
                                    int width, int height, int input_shift);
#if HAVE_SSE2
void avm_lowbd_img_upshift_plane_sse2(uint8_t *dst, ptrdiff_t dst_stride,
                                      const uint8_t *src, ptrdiff_t src_stride,
                                      int width, int height, int input_shift);
void avm_highbd_img_upshift_plane_sse2(uint8_t *dst, ptrdiff_t dst_stride,
                                       const uint8_t *src, ptrdiff_t src_stride,
                                       int width, int height, int input_shift);
#endif
#if HAVE_AVX2
void avm_lowbd_img_upshift_plane_avx2(uint8_t *dst, ptrdiff_t dst_stride,
                                      const uint8_t *src, ptrdiff_t src_stride,
                                      int width, int height, int input_shift);
void avm_highbd_img_upshift_plane_avx2(uint8_t *dst, ptrdiff_t dst_stride,
                                       const uint8_t *src, ptrdiff_t src_stride,
                                       int width, int height, int input_shift);
#endif

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AVM_INTERNAL_AVM_IMAGE_INTERNAL_H_
