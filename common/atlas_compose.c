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

// This composer was written from scratch. It follows Annex D of the
// specification for the alpha blending and the background. The Annex D
// implementation in https://github.com/debargha/avm/tree/av2-enc-1
// (av2/decoder/annexD.c) differs in the two points marked "specification"
// below:
//  - alphaMax is ( 1 << bitdepthAlpha ) - 1 (specification; annexD.c has no
//    minus 1), and the blend is
//    Round2( ( alphaMax - a ) * canvas + a * texture, bitdepthAlpha ).
//    Because the weights add up to alphaMax and the division is by
//    1 << bitdepthAlpha, a fully opaque matte darkens the texture by one step
//    (255 * 200 / 256 rounds to 199 at 8 bits); this is what the text gives.
//  - The matte is read from its own luma plane at the co-located luma
//    position (also for chroma), keeps its own bit depth, and counts as
//    alphaMax (opaque) where it does not cover the texture.
//  - The texture is scaled to the canvas bit depth before the blend (a left
//    shift to go up, a rounded right shift to go down).
//  - A signalled background colour is converted with BT.709 limited range;
//    with none signalled the background is red = green = blue = 16, as the
//    specification infers (specification; annexD.c uses video black, Y = 16,
//    U = V = 128), converted the same way (Y is about 30 at 8 bits).
//  - The background fills the whole canvas first; segments are drawn in
//    order, later ones over earlier ones, clipped to the canvas; an alpha
//    segment pairs with the next segment; a missing matte skips the texture;
//    a last segment flagged as alpha is an error.
// Differences from the implementation at the URL above: the resampling is a
// bilinear filter written here, and for odd segment sizes the chroma extent is
// rounded up.

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "common/atlas_compose.h"

#define ATLAS_MODE_MULTISTREAM 3
#define ATLAS_MODE_MULTISTREAM_ALPHA 4
#define MAX_ATLAS_SEGMENTS 256

#define MIN_INT(a, b) ((a) < (b) ? (a) : (b))

static uint16_t *row_ptr(const avm_image_t *img, int plane, int row) {
  return (uint16_t *)(img->planes[plane] + (ptrdiff_t)row * img->stride[plane]);
}

static int num_planes(const avm_image_t *img) {
  return img->monochrome ? 1 : 3;
}

// A segment (or the whole canvas) in luma samples.
typedef struct {
  int x, y, w, h;
} Rect;

static Rect segment_rect(const avm_atlas_info_t *atlas, int i) {
  Rect r = { atlas->segments[i].pos_x, atlas->segments[i].pos_y,
             atlas->segments[i].width, atlas->segments[i].height };
  return r;
}

// Size in samples of a plane that covers `luma` luma samples.
static int plane_size(int luma, int shift) { return (luma + shift) >> shift; }

// BT.709 limited-range conversion of an 8-bit R'G'B' colour to Y'CbCr at the
// given bit depth.
static void rgb_to_yuv(int r, int g, int b, int bd, uint16_t *y, uint16_t *u,
                       uint16_t *v) {
  const double yf = 0.2126 * r + 0.7152 * g + 0.0722 * b;
  const double uf = -0.114572 * r - 0.385428 * g + 0.5 * b;
  const double vf = 0.5 * r - 0.454153 * g - 0.045847 * b;
  const double scale = (double)(1 << (bd - 8));
  const int maxv = (1 << bd) - 1;
  int yy = (int)lround((16.0 + yf * 219.0 / 255.0) * scale);
  int uu = (int)lround((128.0 + uf * 224.0 / 255.0) * scale);
  int vv = (int)lround((128.0 + vf * 224.0 / 255.0) * scale);
  *y = (uint16_t)(yy < 0 ? 0 : (yy > maxv ? maxv : yy));
  *u = (uint16_t)(uu < 0 ? 0 : (uu > maxv ? maxv : uu));
  *v = (uint16_t)(vv < 0 ? 0 : (vv > maxv ? maxv : vv));
}

// Scales a sample from `from` bits to `to` bits: a left shift to go up, a
// rounded right shift to go down.
static int scale_sample(int val, int from, int to) {
  if (from == to) return val;
  if (to > from) return val << (to - from);
  const int s = from - to;
  return (val + (1 << (s - 1))) >> s;
}

// Bilinear resampling of plane `plane` of `src` to dw x dh samples, with the
// sample centres aligned. The result is a tightly packed array that the
// caller frees; NULL on allocation failure.
static uint16_t *resample_plane(const avm_image_t *src, int plane, int dw,
                                int dh) {
  const int sw = avm_img_plane_width(src, plane);
  const int sh = avm_img_plane_height(src, plane);
  uint16_t *out = (uint16_t *)malloc((size_t)dw * dh * sizeof(*out));
  if (!out) return NULL;
  if (sw == dw && sh == dh) {
    for (int y = 0; y < dh; y++)
      memcpy(out + (size_t)y * dw, row_ptr(src, plane, y), dw * sizeof(*out));
    return out;
  }
  int *x0 = (int *)malloc((size_t)dw * 3 * sizeof(int));
  if (!x0) {
    free(out);
    return NULL;
  }
  int *x1 = x0 + dw;
  int *wx = x1 + dw;  // weight of x1, in 1/256
  for (int x = 0; x < dw; x++) {
    double f = ((x + 0.5) * sw) / dw - 0.5;
    if (f < 0) f = 0;
    int i0 = (int)f;
    if (i0 > sw - 1) i0 = sw - 1;
    x0[x] = i0;
    x1[x] = i0 + 1 < sw ? i0 + 1 : i0;
    wx[x] = (int)lround((f - i0) * 256.0);
  }
  for (int y = 0; y < dh; y++) {
    double f = ((y + 0.5) * sh) / dh - 0.5;
    if (f < 0) f = 0;
    int j0 = (int)f;
    if (j0 > sh - 1) j0 = sh - 1;
    const int j1 = j0 + 1 < sh ? j0 + 1 : j0;
    const int wy = (int)lround((f - j0) * 256.0);
    const uint16_t *r0 = row_ptr(src, plane, j0);
    const uint16_t *r1 = row_ptr(src, plane, j1);
    for (int x = 0; x < dw; x++) {
      const int top = r0[x0[x]] * (256 - wx[x]) + r0[x1[x]] * wx[x];
      const int bot = r1[x0[x]] * (256 - wx[x]) + r1[x1[x]] * wx[x];
      out[(size_t)y * dw + x] =
          (uint16_t)((top * (256 - wy) + bot * wy + (1 << 15)) >> 16);
    }
  }
  free(x0);
  return out;
}

// The frame has the chroma format of the canvas and a high bit depth format.
static int format_matches(const avm_image_t *img, const avm_image_t *canvas) {
  return (img->fmt & AVM_IMG_FMT_HIGHBITDEPTH) &&
         img->x_chroma_shift == canvas->x_chroma_shift &&
         img->y_chroma_shift == canvas->y_chroma_shift &&
         !img->monochrome == !canvas->monochrome && img->bit_depth >= 8 &&
         img->bit_depth <= 16;
}

// Draws `tex` into segment `seg` of the canvas. When `matte` is not NULL it is
// the alpha matte, covering the rectangle `mr`, and the texture is blended.
static int draw_segment(const Rect *seg, const avm_image_t *tex,
                        const avm_image_t *matte, const Rect *mr,
                        avm_image_t *canvas) {
  if (seg->w <= 0 || seg->h <= 0) return 0;
  if (seg->x >= (int)canvas->d_w || seg->y >= (int)canvas->d_h) return 0;
  if (seg->x < 0 || seg->y < 0) return 0;

  const int cbd = (int)canvas->bit_depth;
  const int tbd = (int)tex->bit_depth;
  uint16_t *alpha = NULL;
  int abd = 0, alpha_max = 0;
  if (matte) {
    if (mr->w <= 0 || mr->h <= 0) return -1;
    alpha = resample_plane(matte, 0, mr->w, mr->h);
    if (!alpha) return -1;
    abd = (int)matte->bit_depth;
    alpha_max = (1 << abd) - 1;
  }

  int rc = 0;
  for (int p = 0; p < num_planes(canvas) && rc == 0; p++) {
    const int sx = p ? canvas->x_chroma_shift : 0;
    const int sy = p ? canvas->y_chroma_shift : 0;
    const int pw = plane_size(seg->w, sx), ph = plane_size(seg->h, sy);
    const int dx = seg->x >> sx, dy = seg->y >> sy;
    const int cw = avm_img_plane_width(canvas, p);
    const int ch = avm_img_plane_height(canvas, p);
    const int w = MIN_INT(pw, cw - dx), h = MIN_INT(ph, ch - dy);
    uint16_t *src = resample_plane(tex, p, pw, ph);
    if (!src) {
      rc = -1;
      break;
    }
    for (int y = 0; y < h; y++) {
      uint16_t *dst = row_ptr(canvas, p, dy + y) + dx;
      const uint16_t *s = src + (size_t)y * pw;
      for (int x = 0; x < w; x++) {
        const int v = scale_sample(s[x], tbd, cbd);
        if (!alpha) {
          dst[x] = (uint16_t)v;
          continue;
        }
        // Matte sample at the co-located luma position.
        const int ax = ((x << sx) + seg->x) - mr->x;
        const int ay = ((y << sy) + seg->y) - mr->y;
        const int64_t a = (ax >= 0 && ax < mr->w && ay >= 0 && ay < mr->h)
                              ? alpha[(size_t)ay * mr->w + ax]
                              : alpha_max;
        const int64_t t = (alpha_max - a) * dst[x] + a * v;
        dst[x] = (uint16_t)((t + ((int64_t)1 << (abd - 1))) >> abd);
      }
    }
    free(src);
  }
  free(alpha);
  return rc;
}

int atlas_compose_frame(const avm_atlas_info_t *atlas,
                        const avm_image_t *const *seg_src,
                        avm_image_t *canvas) {
  if (!atlas || !seg_src || !canvas) return -1;
  if (atlas->atlas_segment_mode_idc != ATLAS_MODE_MULTISTREAM &&
      atlas->atlas_segment_mode_idc != ATLAS_MODE_MULTISTREAM_ALPHA)
    return -1;
  const int n = atlas->num_segments;
  if (n < 0 || n > MAX_ATLAS_SEGMENTS) return -1;
  if (!(canvas->fmt & AVM_IMG_FMT_HIGHBITDEPTH) || canvas->bit_depth < 8 ||
      canvas->bit_depth > 16)
    return -1;
  for (int i = 0; i < n; i++) {
    // An alpha frame only supplies a weight (its plane 0 is read), so it may
    // be monochrome whatever the format of the canvas.
    const int is_alpha =
        atlas->atlas_segment_mode_idc == ATLAS_MODE_MULTISTREAM_ALPHA &&
        atlas->segments[i].alpha_segment_flag;
    if (seg_src[i] && !is_alpha && !format_matches(seg_src[i], canvas))
      return -1;
  }

  // Background colour and fill.
  const int bd = (int)canvas->bit_depth;
  uint16_t bg[3];
  if (atlas->background_present) {
    rgb_to_yuv(atlas->background_red, atlas->background_green,
               atlas->background_blue, bd, &bg[0], &bg[1], &bg[2]);
  } else {
    // Not signalled: the specification infers red = green = blue = 16.
    rgb_to_yuv(16, 16, 16, bd, &bg[0], &bg[1], &bg[2]);
  }
  for (int p = 0; p < num_planes(canvas); p++) {
    const int w = avm_img_plane_width(canvas, p);
    const int h = avm_img_plane_height(canvas, p);
    for (int y = 0; y < h; y++) {
      uint16_t *row = row_ptr(canvas, p, y);
      for (int x = 0; x < w; x++) row[x] = bg[p];
    }
  }

  // Segments in order; later ones are drawn over earlier ones.
  const int alpha_mode =
      atlas->atlas_segment_mode_idc == ATLAS_MODE_MULTISTREAM_ALPHA;
  for (int i = 0; i < n; i++) {
    const avm_image_t *matte = NULL;
    Rect mr = { 0, 0, 0, 0 };
    if (alpha_mode && atlas->segments[i].alpha_segment_flag) {
      // The matte of the next (texture) segment; a last segment cannot be one.
      if (i + 1 >= n) return -1;
      matte = seg_src[i];
      mr = segment_rect(atlas, i);
      i++;
      if (!matte) continue;  // no matte frame: leave the canvas as it is
    }
    if (!seg_src[i]) continue;  // no frame for this segment
    const Rect seg = segment_rect(atlas, i);
    if (draw_segment(&seg, seg_src[i], matte, &mr, canvas) != 0) return -1;
  }
  return 0;
}

avm_image_t *atlas_resample_image(const avm_image_t *src, int w, int h) {
  if (!src || w <= 0 || h <= 0 || !(src->fmt & AVM_IMG_FMT_HIGHBITDEPTH))
    return NULL;
  avm_image_t *dst = avm_img_alloc(NULL, src->fmt, w, h, 32);
  if (!dst) return NULL;
  dst->bit_depth = src->bit_depth;
  dst->monochrome = src->monochrome;
  dst->csp = src->csp;
  dst->range = src->range;
  dst->cp = src->cp;
  dst->tc = src->tc;
  dst->mc = src->mc;
  dst->xlayer_id = src->xlayer_id;
  dst->mlayer_id = src->mlayer_id;
  for (int p = 0; p < 3; p++) {
    if (!src->planes[p] || !dst->planes[p]) continue;
    const int dw = avm_img_plane_width(dst, p);
    const int dh = avm_img_plane_height(dst, p);
    uint16_t *tmp = resample_plane(src, p, dw, dh);
    if (!tmp) {
      avm_img_free(dst);
      return NULL;
    }
    for (int y = 0; y < dh; y++)
      memcpy(row_ptr(dst, p, y), tmp + (size_t)y * dw, dw * sizeof(*tmp));
    free(tmp);
  }
  return dst;
}
