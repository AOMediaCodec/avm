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

#ifndef AVM_AV2_ENCODER_MCOMP_H_
#define AVM_AV2_ENCODER_MCOMP_H_

#include "av2/common/mv.h"
#include "av2/common/mvref_common.h"
#include "av2/encoder/block.h"
#include "av2/common/reconinter.h"

#include "avm_dsp/variance.h"

#ifdef __cplusplus
extern "C" {
#endif

// The maximum number of steps in a step search given the largest
// allowed initial step
#define MAX_MVSEARCH_STEPS 13
// Enable the use of motion vector in range [-8191, 8191].
#define MAX_FULL_PEL_VAL ((1 << MV_CLASSES) - 1)
// Enable the use of motion vector in range [-2047, 2047] for low motion
#define LOW_MOTION_MAX_FULL_PEL_VAL ((1 << (MV_CLASSES - 2)) - 1)
// Maximum size of the first step in full pel units
#define MAX_FIRST_STEP ((1 << MAX_MVSEARCH_STEPS) - 1)
// Maximum size of the first step in full pel units for low motion
#define LOW_MOTION_MAX_FIRST_STEP ((1 << (MAX_MVSEARCH_STEPS - 2)) - 1)

// Maximum number of neighbors to scan per iteration during
// WARP_CAUSAL refinement
// Note: The elements of warp_search_config.neighbor_mask must be at least
// MAX_WARP_SEARCH_NEIGHBORS many bits wide. So the type may need to be
// widened if this value is increased.
#define MAX_WARP_SEARCH_NEIGHBORS 8

#define SEARCH_RANGE_8P 3
#define SEARCH_GRID_STRIDE_8P (2 * SEARCH_RANGE_8P + 1)
#define SEARCH_GRID_CENTER_8P \
  (SEARCH_RANGE_8P * SEARCH_GRID_STRIDE_8P + SEARCH_RANGE_8P)

// motion search site
typedef struct search_site {
  FULLPEL_MV mv;
  int offset;
} search_site;

typedef struct search_site_config {
  search_site site[MAX_MVSEARCH_STEPS * 2][16 + 1];
  // Number of search steps.
  int num_search_steps;
  int searches_per_step[MAX_MVSEARCH_STEPS * 2];
  int radius[MAX_MVSEARCH_STEPS * 2];
  int stride;
  int enable_high_motion;
} search_site_config;

typedef struct {
  FULLPEL_MV coord;
  int coord_offset;
} search_neighbors;

struct AV2_COMP;
struct SPEED_FEATURES;

typedef struct {
  // The reference mv used to compute the mv cost
  const MV *ref_mv;
  FULLPEL_MV full_ref_mv;
  MV_COST_TYPE mv_cost_type;
  // Stores the entropy table needed to signal an mv. Includes the joint-mv cost
  // and the diff cost.
  const MvCosts *mv_costs;
  MvSubpelPrecision pb_mv_precision;
  int is_adaptive_mvd;
  int is_ibc_cost;
} MV_COST_PARAMS;

int av2_mv_sign_cost(const int sign, const int comp, const MvCosts *mv_costs,
                     int weight, int round_bit, const int is_adaptive_mvd);

int av2_mv_bit_cost(const MV *mv, const MV *ref_mv,
                    const MvSubpelPrecision pb_mv_precision,
                    const MvCosts *mv_costs, int weight,
                    const int is_adaptive_mvd);

int av2_intrabc_mv_bit_cost(const MV *mv, const MV *ref_mv,
                            const IntraBCMvCosts *mv_costs, int weight,
                            MvSubpelPrecision precision);

int av2_get_mvpred_sse(const MV_COST_PARAMS *mv_cost_params,
                       const FULLPEL_MV best_mv,
                       const avm_variance_fn_ptr_t *vfp,
                       const struct buf_2d *src, const struct buf_2d *pre);

// =============================================================================
//  Motion Search
// =============================================================================
typedef struct {
  // The reference buffer
  const struct buf_2d *ref;

  // The source and predictors/mask used by translational search
  const struct buf_2d *src;
  const uint16_t *second_pred;
  const uint8_t *mask;
  int mask_stride;
  int inv_mask;
} MSBuffers;

static INLINE void av2_set_ms_compound_refs(MSBuffers *ms_buffers,
                                            const uint16_t *second_pred,
                                            const uint8_t *mask,
                                            int mask_stride, int invert_mask) {
  ms_buffers->second_pred = second_pred;
  ms_buffers->mask = mask;
  ms_buffers->mask_stride = mask_stride;
  ms_buffers->inv_mask = invert_mask;
}

// =============================================================================
//  Fullpixel Motion Search
// =============================================================================
enum {
  // Search 8-points in the radius grid around center, up to 11 search stages.
  DIAMOND = 0,
  // Search 12-points in the radius/tan_radius grid around center,
  // up to 15 search stages.
  NSTEP = 1,
  // Search maximum 8-points in the radius grid around center,
  // up to 11 search stages. First stage consists of 8 search points
  // and the rest with 6 search points each in hex shape.
  HEX = 2,
  // Search maximum 8-points in the radius grid around center,
  // up to 11 search stages. First stage consists of 4 search
  // points and the rest with 8 search points each.
  BIGDIA = 3,
  // Search 8-points in the square grid around center, up to 11 search stages.
  SQUARE = 4,
  // HEX search with up to 2 stages.
  FAST_HEX = 5,
  // BIGDIA search with up to 2 stages.
  FAST_DIAMOND = 6,
  // BIGDIA search with up to 3 stages.
  FAST_BIGDIA = 7,
  // Total number of search methods.
  NUM_SEARCH_METHODS,
  // Number of distinct search methods.
  NUM_DISTINCT_SEARCH_METHODS = SQUARE + 1,
} UENUM1BYTE(SEARCH_METHODS);

typedef struct warp_search_config {
  int num_neighbors;
  MV neighbors[MAX_WARP_SEARCH_NEIGHBORS];
  // Bitmask which is used to prune the search neighbors at one iteration
  // based on which direction we chose in the previous iteration.
  // See comments in av2_refine_warped_mv for details.
  uint8_t neighbor_mask[MAX_WARP_SEARCH_NEIGHBORS];
} warp_search_config;

// Methods for refining WARP_CAUSAL motion vectors
enum {
  // Search 4 adjacent points in a diamond shape at each iteration
  WARP_SEARCH_DIAMOND,
  // Search 8 adjacent points in a square at each iteration
  WARP_SEARCH_SQUARE,
  WARP_SEARCH_METHODS
} UENUM1BYTE(WARP_SEARCH_METHOD);

struct IntraBcFullpelDvBounds;

// This struct holds fullpixel motion search parameters that should be constant
// during the search
typedef struct {
  BLOCK_SIZE bsize;
  // A function pointer to the simd function for fast computation
  const avm_variance_fn_ptr_t *vfp;

  const MACROBLOCKD *xd;
  int mib_size_log2;
  const AV2_COMMON *cm;
  int mi_row;
  int mi_col;
  MACROBLOCK *x;
  int ref_bv_cnt;
  MSBuffers ms_buffers;

  // WARNING: search_method should be regarded as a private variable and should
  // not be modified directly so it is in sync with search_sites. To modify it,
  // use av2_set_mv_search_method.
  SEARCH_METHODS search_method;
  const search_site_config *search_sites;
  FullMvLimits mv_limits;

  int run_mesh_search;    // Sets mesh search unless it got pruned by
                          // prune_mesh_search.
  int prune_mesh_search;  // Disables mesh search if the best_mv after a normal
                          // search if close to the start_mv.
  int force_mesh_thresh;  // Forces mesh search if the residue variance is
                          // higher than the threshold.
  const struct MESH_PATTERN *mesh_patterns[2];

  // Use maximum search interval of 4 if true. This helps motion search to find
  // the best motion vector for screen content types.
  int fine_search_interval;

  int is_intra_mode;
  const struct IntraBcFullpelDvBounds *ibc_bounds;

  // For calculating mv cost
  MV_COST_PARAMS mv_cost_params;

  // Stores the function used to compute the sad. This can be different from the
  // sdf in vfp (e.g. downsampled sad and not sad) to allow speed up.
  avm_sad_fn_t sdf;
  avm_sad_multi_d_fn_t sdx4df;
} FULLPEL_MOTION_SEARCH_PARAMS;

void av2_make_default_fullpel_ms_params(
    FULLPEL_MOTION_SEARCH_PARAMS *ms_params, const struct AV2_COMP *cpi,
    const MACROBLOCK *x, BLOCK_SIZE bsize, const MV *ref_mv,
    const MvSubpelPrecision pb_mv_precision, const int is_ibc_cost,
    const search_site_config search_sites[NUM_DISTINCT_SEARCH_METHODS],
    int fine_search_interval);

// Sets up configs for fullpixel diamond search method.
void av2_init_dsmotion_compensation(search_site_config *cfg,
                                    int enable_high_motion, int stride);
// Sets up configs for firstpass motion search.
void av2_init_motion_fpf(search_site_config *cfg, int enable_high_motion,
                         int stride);
// Sets up configs for all other types of motion search method.
void av2_init_motion_compensation_nstep(search_site_config *cfg,
                                        int enable_high_motion, int stride);
// Sets up configs for BIGDIA / FAST_DIAMOND / FAST_BIGDIA
// motion search method.
void av2_init_motion_compensation_bigdia(search_site_config *cfg,
                                         int enable_high_motion, int stride);
// Sets up configs for HEX or FAST_HEX motion search method.
void av2_init_motion_compensation_hex(search_site_config *cfg,
                                      int enable_high_motion, int stride);
// Sets up configs for SQUARE motion search method.
void av2_init_motion_compensation_square(search_site_config *cfg,
                                         int enable_high_motion, int stride);

// Mv beyond the range do not produce new/different prediction block.
static INLINE void av2_set_mv_search_method(
    FULLPEL_MOTION_SEARCH_PARAMS *ms_params,
    const search_site_config search_sites[NUM_DISTINCT_SEARCH_METHODS],
    SEARCH_METHODS search_method) {
  // Array to inform which all search methods are having
  // same candidates and different in number of search steps.
  static const SEARCH_METHODS search_method_lookup[NUM_SEARCH_METHODS] = {
    DIAMOND,  // DIAMOND
    NSTEP,    // NSTEP
    HEX,      // HEX
    BIGDIA,   // BIGDIA
    SQUARE,   // SQUARE
    HEX,      // FAST_HEX
    BIGDIA,   // FAST_DIAMOND
    BIGDIA    // FAST_BIGDIA
  };

  ms_params->search_method = search_method;
  if (search_sites && search_method < NUM_SEARCH_METHODS) {
    ms_params->search_sites =
        &search_sites[search_method_lookup[ms_params->search_method]];
  }
}

// Set up limit values for MV components.
// Mv beyond the range do not produce new/different prediction block.
static INLINE void av2_set_mv_row_limits(
    const CommonModeInfoParams *const mi_params, FullMvLimits *mv_limits,
    int mi_row, int mi_height, int border) {
  const int min1 = -(mi_row * MI_SIZE + border - 2 * AVM_INTERP_EXTEND);
  const int min2 = -(((mi_row + mi_height) * MI_SIZE) + 2 * AVM_INTERP_EXTEND);
  mv_limits->row_min = AVMMAX(min1, min2);
  const int max1 = (mi_params->mi_rows - mi_row - mi_height) * MI_SIZE +
                   border - 2 * AVM_INTERP_EXTEND;
  const int max2 =
      (mi_params->mi_rows - mi_row) * MI_SIZE + 2 * AVM_INTERP_EXTEND;
  mv_limits->row_max = AVMMIN(max1, max2);
}

static INLINE void av2_set_mv_col_limits(
    const CommonModeInfoParams *const mi_params, FullMvLimits *mv_limits,
    int mi_col, int mi_width, int border) {
  const int min1 = -(mi_col * MI_SIZE + border - 2 * AVM_INTERP_EXTEND);
  const int min2 = -(((mi_col + mi_width) * MI_SIZE) + 2 * AVM_INTERP_EXTEND);
  mv_limits->col_min = AVMMAX(min1, min2);
  const int max1 = (mi_params->mi_cols - mi_col - mi_width) * MI_SIZE + border -
                   2 * AVM_INTERP_EXTEND;
  const int max2 =
      (mi_params->mi_cols - mi_col) * MI_SIZE + 2 * AVM_INTERP_EXTEND;
  mv_limits->col_max = AVMMIN(max1, max2);
}

static INLINE void av2_set_mv_limits(
    const CommonModeInfoParams *const mi_params, FullMvLimits *mv_limits,
    int mi_row, int mi_col, int mi_height, int mi_width, int border) {
  av2_set_mv_row_limits(mi_params, mv_limits, mi_row, mi_height, border);
  av2_set_mv_col_limits(mi_params, mv_limits, mi_col, mi_width, border);
}

void av2_set_mv_search_range(FullMvLimits *mv_limits, const MV *mv,
                             MvSubpelPrecision pb_mv_precision);

#define OMVS_AVG_POOLING 1
#define OMVS_RANGE_THR 2
#define OMVS_BIG_STEP 4
#define OMVS_SAD_THR 8

// Obtain the bits of upshift for the MVD derived by optical flow based MV
// search. The purpose for upscaling the MVD is to increase the search range and
// obtain a new search point not covered by the traditional local search.
static INLINE int get_opfl_mv_upshift_bits(const MB_MODE_INFO *mbmi) {
  if (mbmi->mode == NEWMV || mbmi->mode == WARP_NEWMV || mbmi->mode == WARPMV)
    return 3;
  return 0;
}

int get_opfl_mv_iterations(const struct AV2_COMP *cpi,
                           const MB_MODE_INFO *mbmi);

int av2_init_search_range(int size, int enable_high_motion);

int av2_refining_search_8p_c(const FULLPEL_MOTION_SEARCH_PARAMS *ms_params,
                             const FULLPEL_MV start_mv, FULLPEL_MV *best_mv);
int av2_refining_search_8p_c_low_precision(
    const FULLPEL_MOTION_SEARCH_PARAMS *ms_params, const FULLPEL_MV start_mv,
    FULLPEL_MV *best_mv, int fast_mv_refinement);

int av2_full_pixel_search(const FULLPEL_MV start_mv,
                          const FULLPEL_MOTION_SEARCH_PARAMS *ms_params,
                          const int step_param, int *cost_list,
                          FULLPEL_MV *best_mv, FULLPEL_MV *second_best_mv);

int av2_intrabc_hash_search(const struct AV2_COMP *cpi, const MACROBLOCKD *xd,
                            const FULLPEL_MOTION_SEARCH_PARAMS *ms_params,
                            IntraBCHashInfo *intrabc_hash_info,
                            FULLPEL_MV *best_mv);

static INLINE int av2_is_fullmv_in_range(const FullMvLimits *mv_limits,
                                         FULLPEL_MV mv,
                                         MvSubpelPrecision pb_mv_precision) {
  if (pb_mv_precision < MV_PRECISION_ONE_PEL) {
    if (mv.col & ((1 << (MV_PRECISION_ONE_PEL - pb_mv_precision)) - 1))
      return 0;
    if (mv.row & ((1 << (MV_PRECISION_ONE_PEL - pb_mv_precision)) - 1))
      return 0;
  }

  return (mv.col >= mv_limits->col_min) && (mv.col <= mv_limits->col_max) &&
         (mv.row >= mv_limits->row_min) && (mv.row <= mv_limits->row_max);
}
// =============================================================================
//  Subpixel Motion Search
// =============================================================================
enum {
  EIGHTH_PEL,
  QUARTER_PEL,
  HALF_PEL,
  FULL_PEL
} UENUM1BYTE(SUBPEL_FORCE_STOP);

typedef struct {
  const avm_variance_fn_ptr_t *vfp;
  SUBPEL_SEARCH_TYPE subpel_search_type;
  // Source and reference buffers
  MSBuffers ms_buffers;
  int w, h;
} SUBPEL_SEARCH_VAR_PARAMS;

// This struct holds subpixel motion search parameters that should be constant
// during the search
typedef struct {
  // High level motion search settings
  const int *cost_list;
  SUBPEL_FORCE_STOP forced_stop;
  int iters_per_step;
  SubpelMvLimits mv_limits;

  // For calculating mv cost
  MV_COST_PARAMS mv_cost_params;

  // Distortion calculation params
  SUBPEL_SEARCH_VAR_PARAMS var_params;
} SUBPEL_MOTION_SEARCH_PARAMS;

#define MAX_COMP_MV_STATS 128

typedef struct {
  int8_t ref_frame_type;
  int ref_mv_idx_type;
  MvSubpelPrecision mv_precision;
  int_mv mv[2];
} NEW_NEWMV_STATS;

typedef struct {
  int8_t ref_frame_type;
  int_mv start_mv;
  int_mv ref_mv;
  MvSubpelPrecision mv_precision;
  int_mv mv[2];
} NEAR_NEWMV_STATS;

typedef struct {
  int8_t ref_frame_type;
  int ref_mv_idx_type;
  MvSubpelPrecision mv_precision;
  int_mv mv;
} NEW_NEARMV_STATS;

typedef struct {
  int8_t ref_frame_type;
  int_mv start_mv;
  int_mv ref_mv;
  int_mv mv[2];
} NEAR_NEWMV_AMVD_STATS;

typedef struct {
  int8_t ref_frame_type;
  int ref_mv_idx_type;
  int_mv ref_mv[2];
  int_mv mv[2];
} NEW_NEWMV_AMVD_STATS;
typedef struct {
  int8_t ref_frame_type;
  int ref_mv_idx_type;
  int_mv mv;
} NEW_NEARMV_AMVD_STATS;

typedef struct {
  int8_t ref_frame_type;
  int ref_mv_idx_type;
  MvSubpelPrecision mv_precision;
  int joint_newmv_scale_idx;
  int8_t cwp_idx;
  int_mv mv[2];
} JOINT_NEWMV_STATS;

typedef struct {
  int8_t ref_frame_type;
  int ref_mv_idx_type;
  int joint_amvd_scale_idx;
  int8_t cwp_idx;
  int_mv mv[2];
} JOINT_AMVDNEWMV_STATS;

int opfl_refine_fullpel_mv_one_sided(
    const struct AV2_COMP *cpi, MACROBLOCK *x, MACROBLOCKD *xd,
    const FULLPEL_MOTION_SEARCH_PARAMS *ms_params, MB_MODE_INFO *mbmi,
    const FULLPEL_MV *const smv, int_mv *mv_refined, BLOCK_SIZE bsize);

// motion search for joint MVD coding
int joint_mvd_search(const AV2_COMMON *const cm, MACROBLOCKD *xd,
                     SUBPEL_MOTION_SEARCH_PARAMS *ms_params, MV ref_mv,
                     MV *start_mv, MV *bestmv, int *distortion,
                     unsigned int *sse1, int ref_idx, MV *other_mv,
                     MV *best_other_mv, uint16_t *second_pred,
                     InterPredParams *inter_pred_params,
                     JointMvdPredCache *pred_cache,
                     int_mv *last_mv_search_list);

// motion search for 2/4/8 pel precision for joint MVD coding
int low_precision_joint_mvd_search(const AV2_COMMON *const cm, MACROBLOCKD *xd,
                                   SUBPEL_MOTION_SEARCH_PARAMS *ms_params,
                                   MV ref_mv, MV *start_mv, MV *bestmv,
                                   int *distortion, unsigned int *sse1,
                                   int ref_idx, MV *other_mv, MV *best_other_mv,
                                   uint16_t *second_pred,
                                   InterPredParams *inter_pred_params,
                                   JointMvdPredCache *pred_cache);

// motion search for near_new and new_near mode when adaptive MVD resolution is
// applied
int adaptive_mvd_search(const AV2_COMMON *const cm, MACROBLOCKD *xd,
                        SUBPEL_MOTION_SEARCH_PARAMS *ms_params, MV start_mv,
                        MV *bestmv, int *distortion, unsigned int *sse1);
void av2_amvd_joint_motion_search(const struct AV2_COMP *cpi, MACROBLOCK *x,
                                  BLOCK_SIZE bsize, int_mv *cur_mv,
                                  const uint8_t *mask, int mask_stride,
                                  int *rate_mv);
int av2_joint_amvd_motion_search(const AV2_COMMON *const cm, MACROBLOCKD *xd,
                                 SUBPEL_MOTION_SEARCH_PARAMS *ms_params,
                                 const MV *start_mv, MV *bestmv,
                                 int *distortion, unsigned int *sse1,
                                 int ref_idx, MV *other_mv, MV *best_other_mv,
                                 uint16_t *second_pred,
                                 InterPredParams *inter_pred_params,
                                 JointMvdPredCache *pred_cache);

void av2_make_default_subpel_ms_params(SUBPEL_MOTION_SEARCH_PARAMS *ms_params,
                                       const struct AV2_COMP *cpi,
                                       const MACROBLOCK *x, BLOCK_SIZE bsize,
                                       const MV *ref_mv,
                                       const MvSubpelPrecision pb_mv_precision,
                                       const int is_ibc_cost,
                                       const int *cost_list);

typedef int(fractional_mv_step_fp)(MACROBLOCKD *xd, const AV2_COMMON *const cm,
                                   const SUBPEL_MOTION_SEARCH_PARAMS *ms_params,
                                   MV start_mv, MV *bestmv, int *distortion,
                                   unsigned int *sse1,
                                   int_mv *last_mv_search_list);

extern fractional_mv_step_fp av2_find_best_sub_pixel_tree;
extern fractional_mv_step_fp av2_find_best_sub_pixel_tree_pruned;
extern fractional_mv_step_fp av2_find_best_sub_pixel_tree_pruned_more;
extern fractional_mv_step_fp av2_find_best_sub_pixel_tree_pruned_evenmore;
extern fractional_mv_step_fp av2_return_max_sub_pixel_mv;
extern fractional_mv_step_fp av2_return_min_sub_pixel_mv;

int upsampled_pref_error(MACROBLOCKD *xd, const AV2_COMMON *cm,
                         const MV *this_mv,
                         const SUBPEL_SEARCH_VAR_PARAMS *var_params,
                         unsigned int *sse);
int av2_find_best_sub_pixel_intraBC_dv(
    MACROBLOCKD *xd, const AV2_COMMON *const cm,
    const SUBPEL_MOTION_SEARCH_PARAMS *ms_params, MV start_mv, MV *bestmv,
    int *distortion, unsigned int *sse1, FullMvLimits *full_pel_mv_limits,
    BLOCK_SIZE bsize);
// Refinement of MVs
int av2_refine_low_precision_intraBC_dv(
    MACROBLOCKD *xd, const AV2_COMMON *const cm,
    const SUBPEL_MOTION_SEARCH_PARAMS *ms_params, MV start_mv, MV *bestmv,
    int *distortion, unsigned int *sse1, FullMvLimits *full_pel_mv_limits,
    BLOCK_SIZE bsize);

// Struct to store coding info for fast warp search
typedef struct {
  WarpedMotionParams prev_wm_params;
  int is_valid;
  int step_size;
  MB_MODE_INFO mbmi_stats;
} warp_mode_info;

typedef struct {
  warp_mode_info warp_param_info[WARP_STATS_BUFFER_SIZE];
  int model_count;
  int model_start_idx;
} warp_mode_info_array;

void reset_warp_stats_buffer(warp_mode_info_array *warp_stats);
void update_warp_stats_buffer(const warp_mode_info *const this_warp_stats,
                              warp_mode_info_array *warp_stats);

unsigned int av2_refine_warped_mv(MACROBLOCKD *xd, const AV2_COMMON *const cm,
                                  const SUBPEL_MOTION_SEARCH_PARAMS *ms_params,
                                  BLOCK_SIZE bsize, const int *pts0,
                                  const int *pts_inref0, int total_samples,
                                  int8_t ref, WARP_SEARCH_METHOD search_method,
                                  int num_iterations,
                                  bool warp_mv_refine_early_term);
uint8_t need_mv_adjustment(MACROBLOCKD *xd, const AV2_COMMON *const cm,
                           MACROBLOCK *const x, MB_MODE_INFO *mbmi,
                           BLOCK_SIZE bsize, MV *mv_diffs, MV *ref_mvs,
                           MvSubpelPrecision pb_mv_precision,
                           int *num_signaled_mvd, int *start_signaled_mvd_idx,
                           int *num_nonzero_mvd);

// Returns 1 if able to select a good model, 0 if not
int av2_pick_warp_delta(
    const AV2_COMMON *const cm, MACROBLOCKD *xd, MB_MODE_INFO *mbmi,
    const SUBPEL_MOTION_SEARCH_PARAMS *ms_params, const ModeCosts *mode_costs,
    warp_mode_info_array *prev_best_models, WARP_CANDIDATE *warp_param_stack,
    const int fast_decoupled_search, bool early_term_warp_delta_refine);

int av2_refine_mv_for_base_param_warp_model(
    const AV2_COMMON *const cm, MACROBLOCKD *xd, MB_MODE_INFO *mbmi,
    const MB_MODE_INFO_EXT *mbmi_ext,
    const SUBPEL_MOTION_SEARCH_PARAMS *ms_params,
    WARP_SEARCH_METHOD search_method, int num_iterations,
    bool warp_mv_refine_early_term);

int av2_refine_mv_for_warp_extend(const AV2_COMMON *cm, MACROBLOCKD *xd,
                                  const SUBPEL_MOTION_SEARCH_PARAMS *ms_params,
                                  bool neighbor_is_above, BLOCK_SIZE bsize,
                                  const WarpedMotionParams *neighbor_params,
                                  WARP_SEARCH_METHOD search_method,
                                  int num_iterations,
                                  bool warp_mv_refine_early_term,
                                  uint64_t max_start_sse);

static INLINE void av2_set_fractional_mv(int_mv *fractional_best_mv) {
  for (int z = 0; z < 3; z++) {
    fractional_best_mv[z].as_int = INVALID_MV;
  }
}

static INLINE int is_valid_sign_mvd_single(const MV mvd,
                                           MvSubpelPrecision precision,
                                           const int is_adaptive_mvd,
                                           int th_for_num_nonzero) {
  (void)is_adaptive_mvd;
  int num_nonzero_mvd_comp = (mvd.row != 0) + (mvd.col != 0);
  if (num_nonzero_mvd_comp < th_for_num_nonzero) return 1;
  int precision_shift = MV_PRECISION_ONE_EIGHTH_PEL - precision;
  int last_sign = -1;
  int sum_mvd = 0;
  for (int comp = 0; comp < 2; comp++) {
    int this_mvd_comp = comp == 0 ? mvd.row : mvd.col;
    if (abs(this_mvd_comp) > MV_MAX) return 0;
    if (this_mvd_comp) {
      last_sign = (this_mvd_comp < 0);
      sum_mvd += (abs(this_mvd_comp) >> precision_shift);
    }
  }

  return (last_sign == (sum_mvd & 0x1));
}

// This function convert the mv value to the target precision
static INLINE int av2_lower_mv_limit(const int mv, const int shift) {
  int out = ((abs(mv) >> shift) << shift);
  return out * (mv < 0 ? -1 : 1);
}

static INLINE void av2_set_subpel_mv_search_range(
    SubpelMvLimits *subpel_limits, const FullMvLimits *mv_limits,
    const MV *ref_mv, MvSubpelPrecision pb_mv_precision) {
  //  We have to make sure the generated mv_limits
  //  are compatible with target precision.
  MV low_prec_ref_mv = *ref_mv;
  if (pb_mv_precision < MV_PRECISION_HALF_PEL)
    lower_mv_precision(&low_prec_ref_mv, pb_mv_precision);
  // sub_pel_prec_shift is the number of LSBs need to be 0 to make the
  // mv/mv_limit compatible
  const int sub_pel_prec_shift =
      (MV_PRECISION_ONE_EIGHTH_PEL - pb_mv_precision);

  const int max_mv =
      av2_lower_mv_limit(GET_MV_SUBPEL(MAX_FULL_PEL_VAL), sub_pel_prec_shift);

  int col_min =
      av2_lower_mv_limit(GET_MV_SUBPEL(mv_limits->col_min), sub_pel_prec_shift);
  int col_max =
      av2_lower_mv_limit(GET_MV_SUBPEL(mv_limits->col_max), sub_pel_prec_shift);
  int row_min =
      av2_lower_mv_limit(GET_MV_SUBPEL(mv_limits->row_min), sub_pel_prec_shift);
  int row_max =
      av2_lower_mv_limit(GET_MV_SUBPEL(mv_limits->row_max), sub_pel_prec_shift);

  int minc = AVMMAX(col_min, low_prec_ref_mv.col - max_mv);
  int maxc = AVMMIN(col_max, low_prec_ref_mv.col + max_mv);
  int minr = AVMMAX(row_min, low_prec_ref_mv.row - max_mv);
  int maxr = AVMMIN(row_max, low_prec_ref_mv.row + max_mv);

  maxc = AVMMAX(minc, maxc);
  maxr = AVMMAX(minr, maxr);

  subpel_limits->col_min = AVMMAX(MV_LOW + (1 << sub_pel_prec_shift), minc);
  subpel_limits->col_max = AVMMIN(MV_UPP - (1 << sub_pel_prec_shift), maxc);
  subpel_limits->row_min = AVMMAX(MV_LOW + (1 << sub_pel_prec_shift), minr);
  subpel_limits->row_max = AVMMIN(MV_UPP - (1 << sub_pel_prec_shift), maxr);
}

static INLINE int av2_is_subpelmv_in_range(const SubpelMvLimits *mv_limits,
                                           MV mv) {
  return (mv.col >= mv_limits->col_min) && (mv.col <= mv_limits->col_max) &&
         (mv.row >= mv_limits->row_min) && (mv.row <= mv_limits->row_max);
}

void get_default_ref_bv(int_mv *cur_ref_bv,
                        const FULLPEL_MOTION_SEARCH_PARAMS *fullms_params);
static INLINE void init_mv_cost_params(MV_COST_PARAMS *mv_cost_params,
                                       const MvCosts *mv_costs,
                                       int is_adaptive_mvd, const MV *ref_mv,
                                       MvSubpelPrecision pb_mv_precision,
                                       const int is_ibc_cost) {
  mv_cost_params->ref_mv = ref_mv;
  mv_cost_params->full_ref_mv = get_fullmv_from_mv(ref_mv);
  mv_cost_params->mv_cost_type = MV_COST_ENTROPY;

  mv_cost_params->mv_costs = mv_costs;
  mv_cost_params->pb_mv_precision = pb_mv_precision;

  mv_cost_params->is_adaptive_mvd = is_adaptive_mvd;

  mv_cost_params->is_ibc_cost = is_ibc_cost;
}

// Encoder-side IntraBC DV check. On top of the normative av2_is_dv_valid() it
// applies, when row-mt is active, the limit of what the row-mt wavefront
// guarantees to be reconstructed (the decoder is sequential and has no such
// limit, so every DV accepted here is also legal for the decoder).
//
// av2_row_mt_sync_read() with sync_range == 1 starts SB (r, c) of a tile only
// once SB c + 1 of row r - 1 is finished, and that SB itself started only after
// SB c + 2 of row r - 2 was finished, etc. Hence rows above are guaranteed
// reconstructed up to (excluding) SB column c + d + 1 for the row at distance
// d >= 1; SB row r itself is covered by the normative rules (previous SBs of
// the same thread / is_mi_coded within the SB).
static INLINE int rowmt_dv_ready(const MV dv, const MACROBLOCKD *xd, int mi_row,
                                 int mi_col, BLOCK_SIZE bsize,
                                 int mib_size_log2) {
  const TileInfo *const tile = &xd->tile;
  const int sb_log2 = MI_SIZE_LOG2 + mib_size_log2;
  const int off_col = dv.col & 7, off_row = dv.row & 7;
  // Source area in tile-relative luma pixels. The right/bottom edges include
  // the sub-pel interpolation border and 2 more pixels for a possible
  // half-pel chroma position (1 chroma pixel, 4:2:0).
  const int y_top = (mi_row - tile->mi_row_start) * MI_SIZE + (dv.row >> 3) -
                    (off_row ? IBC_TOP_INTERP_BORDER : 0);
  const int y_bot = (mi_row - tile->mi_row_start) * MI_SIZE +
                    block_size_high[bsize] + (dv.row >> 3) +
                    (off_row ? IBC_BOTTOM_INTERP_BORDER : 0) + 2;
  const int x_right = (mi_col - tile->mi_col_start) * MI_SIZE +
                      block_size_wide[bsize] + (dv.col >> 3) +
                      (off_col ? IBC_RIGHT_INTERP_BORDER : 0) + 2;
  const int cur_sb_row = (mi_row - tile->mi_row_start) >> mib_size_log2;
  const int cur_sb_col = (mi_col - tile->mi_col_start) >> mib_size_log2;
  if ((y_top >> sb_log2) >= cur_sb_row) return 1;
  // The part of the source closest to the current SB row binds.
  const int src_sb_row = AVMMIN((y_bot - 1) >> sb_log2, cur_sb_row - 1);
  const int d = cur_sb_row - src_sb_row;
  return x_right <= ((cur_sb_col + d + 1) << sb_log2);
}

static INLINE int av2_enc_is_dv_valid(const MV dv, const AV2_COMMON *cm,
                                      const MACROBLOCKD *xd, int mi_row,
                                      int mi_col, BLOCK_SIZE bsize,
                                      int mib_size_log2) {
  const MACROBLOCK *const x =
      (const MACROBLOCK *)((const char *)xd - offsetof(MACROBLOCK, e_mbd));
  // rowmt_dv_ready() is cheaper than av2_is_dv_valid(), so it runs first. It
  // only checks what av2_is_dv_valid() does not: a source outside the tile can
  // give any result there, as av2_is_dv_valid() rejects it anyway.
  if (x->rowmt_ibc_restrict &&
      !rowmt_dv_ready(dv, xd, mi_row, mi_col, bsize, mib_size_log2))
    return 0;
  return av2_is_dv_valid(dv, cm, xd, mi_row, mi_col, bsize, mib_size_log2);
}

// Block-invariant bounds precomputed once per block so full-pel IntraBC
// search can validate each candidate DV without re-deriving tile,
// row-MT, BRU, chroma-base, and wavefront geometry on every site.
typedef struct IntraBcFullpelDvBounds {
  // Outer valid (dr, dc) box: tile + sub-8x8 chroma limits, further tightened
  // when only local or only global IntraBC is active.
  FullMvLimits bounds;
  // Local IntraBC box (only needed separately when both local & global run).
  FullMvLimits local_bounds;

  uint8_t use_local;
  uint8_t use_global;
  uint8_t rowmt_ibc_restrict;
  uint8_t sb_size_log2;
  uint8_t local_num_left_sb;
  // For 256x256 SBs, (curr_quad - prev_quad) in 128x128-quadrant units.
  int8_t local_256_prev_col_off;
  int8_t local_256_prev_row_off;
  int rowmt_dr_thresh;
  int rowmt_bot_y_m1;
  int rowmt_cur_sb_row_m1;
  int rowmt_dc_max_base;

  int local_act_top_y;
  int local_act_left_x;
  int local_bw;
  int local_bh;
  int local_is_mi_coded_stride;
  const unsigned char *local_is_mi_coded_map;

  // Global IntraBC linear wavefront limit:
  //   dc < global_dc_limit_row0 - global_dc_limit_step * src_sb_row.
  int global_dr_max;
  int global_bot_y_m1;
  int global_dc_limit_row0;
  int global_dc_limit_step;

#ifndef NDEBUG
  // Block context retained in debug builds for parity assertion.
  const AV2_COMMON *cm;
  const MACROBLOCKD *xd;
  int mi_row;
  int mi_col;
  BLOCK_SIZE bsize;
  int mib_size_log2;
#endif
} IntraBcFullpelDvBounds;

void av2_init_intrabc_fullpel_dv_bounds(IntraBcFullpelDvBounds *b,
                                        const AV2_COMMON *cm,
                                        const MACROBLOCKD *xd, int mi_row,
                                        int mi_col, BLOCK_SIZE bsize,
                                        int mib_size_log2);

// Matches the circular-buffer occupancy portion of av2_is_dv_in_local_range()
// (mvref_common.h) for full-pel DVs already inside b->local_bounds
// (is_mi_coded lookup and collocated-slot non-overlap). Force-inlined so
// full-pel search loops do not emit out-of-line calls.
static AVM_FORCE_INLINE int is_local_dv_coded(const IntraBcFullpelDvBounds *b,
                                              int dr, int dc) {
  const int act_left_x = b->local_act_left_x;
  const int act_top_y = b->local_act_top_y;
  const int src_left_x = act_left_x + dc;
  const int src_top_y = act_top_y + dr;
  const int src_right_x = src_left_x + b->local_bw - 1;
  const int src_bottom_y = src_top_y + b->local_bh - 1;
  const int sb_size_log2 = b->sb_size_log2;

  int tl_same_ref = -1;
  int br_same_ref;
  int src_colo_left_x = src_left_x;
  int src_colo_top_y = src_top_y;
  int src_colo_right_x = src_right_x;
  int src_colo_bottom_y = src_bottom_y;
  // Matches 64x64/128x128 SB wraparound in av2_is_dv_in_local_range()
  // (mvref_common.h).
  if (sb_size_log2 <= (mi_size_wide_log2[BLOCK_128X128] + MI_SIZE_LOG2)) {
    const int sb_off =
        (act_left_x >> sb_size_log2) - (src_left_x >> sb_size_log2);
    br_same_ref = (src_right_x >> sb_size_log2) == (act_left_x >> sb_size_log2);
    if (sb_off == 0) {
      tl_same_ref = 1;
    } else if (sb_off == b->local_num_left_sb) {
      tl_same_ref = 0;
      src_colo_left_x += sb_off * (1 << sb_size_log2);
      src_colo_right_x += sb_off * (1 << sb_size_log2);
    }
  } else {
    assert(sb_size_log2 == (mi_size_wide_log2[BLOCK_256X256] + MI_SIZE_LOG2));
    // Matches the 256x256 4-quadrant (Q0..Q3) wraparound tree in
    // av2_is_dv_in_local_range() (mvref_common.h).
    const int ref_log2 = mi_size_wide_log2[BLOCK_128X128] + MI_SIZE_LOG2;
    const int off_l = (act_left_x >> ref_log2) - (src_left_x >> ref_log2);
    const int off_r = (act_left_x >> ref_log2) - (src_right_x >> ref_log2);
    const int off_t = (act_top_y >> ref_log2) - (src_top_y >> ref_log2);
    const int off_b = (act_top_y >> ref_log2) - (src_bottom_y >> ref_log2);
    src_colo_left_x += off_l * (1 << ref_log2);
    src_colo_right_x += off_l * (1 << ref_log2);
    src_colo_top_y += off_t * (1 << ref_log2);
    src_colo_bottom_y += off_t * (1 << ref_log2);
    if ((off_l | off_r | off_t | off_b) == 0) {
      tl_same_ref = 1;
      br_same_ref = 1;
    } else {
      // A reference starting in the previous 128x128 quadrant may cross into
      // the current quadrant only across a shared edge, never diagonally.
      const int px = b->local_256_prev_col_off;
      const int py = b->local_256_prev_row_off;
      if (off_l != px || off_t != py ||
          (off_r != px && !(px == 1 && py == 0 && off_r == 0)) ||
          (off_b != py && !(px == 0 && py == 1 && off_b == 0))) {
        return 0;
      }
      tl_same_ref = 0;
      br_same_ref = (off_r == 0 && off_b == 0);
    }
  }

  // Matches the is_mi_coded_map and is_two_blk_overlap() checks at the end
  // of av2_is_dv_in_local_range() (mvref_common.h).
  const int sb_mi_mask = (1 << (sb_size_log2 - MI_SIZE_LOG2)) - 1;
  const int stride = b->local_is_mi_coded_stride;
  const unsigned char *const coded = b->local_is_mi_coded_map;
  if (tl_same_ref >= 0) {
    const int lt_pos =
        ((src_colo_top_y >> MI_SIZE_LOG2) & sb_mi_mask) * stride +
        ((src_colo_left_x >> MI_SIZE_LOG2) & sb_mi_mask);
    if (tl_same_ref == 1) {
      if (coded[lt_pos] == 0) return 0;
    } else {
      if (coded[lt_pos] != 0) return 0;
      if (is_two_blk_overlap(src_colo_left_x, src_colo_right_x, src_colo_top_y,
                             src_colo_bottom_y, act_left_x,
                             act_left_x + b->local_bw - 1, act_top_y,
                             act_top_y + b->local_bh - 1)) {
        return 0;
      }
    }
  }
  if (br_same_ref == 1) {
    const int br_pos = ((src_bottom_y >> MI_SIZE_LOG2) & sb_mi_mask) * stride +
                       ((src_right_x >> MI_SIZE_LOG2) & sb_mi_mask);
    if (coded[br_pos] == 0) return 0;
    assert(src_right_x < act_left_x || src_bottom_y < act_top_y);
  }
  return 1;
}

// Fast full-pel equivalent of av2_enc_is_dv_valid() (mcomp.h) using bounds
// precomputed by av2_init_intrabc_fullpel_dv_bounds(). Zero sub-pel borders
// are assumed so callers pass FULLPEL_MV directly without GET_MV_SUBPEL().
static AVM_FORCE_INLINE int av2_is_fullpel_dv_valid_fast(
    const IntraBcFullpelDvBounds *b, FULLPEL_MV dv) {
  const int dr = dv.row;
  const int dc = dv.col;
  int valid = 0;
  // 1. Matches tile + sub-8x8 chroma bounds in av2_is_dv_valid()
  //    (mvref_common.h) and row-MT sync bounds in rowmt_dv_ready() (mcomp.h).
  if (av2_is_fullmv_in_range(&b->bounds, dv, MV_PRECISION_ONE_PEL) &&
      (!b->rowmt_ibc_restrict || dr >= b->rowmt_dr_thresh ||
       dc <= b->rowmt_dc_max_base -
                 (AVMMIN((b->rowmt_bot_y_m1 + dr) >> b->sb_size_log2,
                         b->rowmt_cur_sb_row_m1)
                  << b->sb_size_log2))) {
    // 2. Matches av2_is_dv_in_local_range() (mvref_common.h): local range box,
    //    uncoded bottom-right rejection, and circular-buffer occupancy.
    if (b->use_local &&
        (!b->use_global ||
         av2_is_fullmv_in_range(&b->local_bounds, dv, MV_PRECISION_ONE_PEL)) &&
        (dc + b->local_bw <= 0 || dr + b->local_bh <= 0)) {
      valid = is_local_dv_coded(b, dr, dc);
    }
    // 3. Matches combined global raster-delay and wavefront checks in
    //    av2_is_dv_valid() (mvref_common.h).
    if (!valid && b->use_global && dr <= b->global_dr_max) {
      const int src_sb_row = (b->global_bot_y_m1 + dr) >> b->sb_size_log2;
      valid =
          dc < b->global_dc_limit_row0 - b->global_dc_limit_step * src_sb_row;
    }
  }
  assert(valid == av2_enc_is_dv_valid(get_mv_from_fullmv(&dv), b->cm, b->xd,
                                      b->mi_row, b->mi_col, b->bsize,
                                      b->mib_size_log2));
  return valid;
}

// Check if the MV is valid for IBC mode
static INLINE int is_sub_pel_bv_valid(const MV dv, const AV2_COMMON *cm,
                                      const MACROBLOCKD *xd, int mi_row,
                                      int mi_col, BLOCK_SIZE bsize,
                                      const SubpelMvLimits *sub_pel_mv_limits,
                                      const FullMvLimits *full_pel_mv_limits,
                                      MvSubpelPrecision pb_mv_precision) {
  return av2_is_fullmv_in_range(full_pel_mv_limits, get_fullmv_from_mv(&dv),
                                pb_mv_precision) &&
         av2_is_subpelmv_in_range(sub_pel_mv_limits, dv) &&
         av2_enc_is_dv_valid(dv, cm, xd, mi_row, mi_col, bsize,
                             cm->mib_size_log2);
}

// Returns the cost for signaling the index of compound weighted prediction
int av2_get_cwp_idx_cost(int8_t cwp_idx, const AV2_COMMON *const cm,
                         const MACROBLOCK *x);

// Returns the cost of using the current mv during the motion search
int av2_get_mv_err_cost(const MV *mv, const MV_COST_PARAMS *mv_cost_params);

// Set the reference MV for the motion search
void av2_init_ref_mv(MV_COST_PARAMS *mv_cost_params, const MV *ref_mv);

// Compute the cost for signalling the intrabc DRL index
int av2_get_intrabc_drl_idx_cost(int max_ref_bv_num, int intrabc_drl_idx);

// Compute the cost for signalling the intrabc mode and intrabc DRL index. This
// is only used during the motion search
int av2_get_ref_bv_rate_cost(int intrabc_mode, int intrabc_drl_idx,
                             int max_bvp_drl_bits, MACROBLOCK *x,
                             int errorperbit, int ref_bv_cnt);

// Pick the best reference BV for the current BV
int av2_pick_ref_bv(FULLPEL_MV *best_full_mv, int max_bvp_drl_bits,
                    const FULLPEL_MOTION_SEARCH_PARAMS *fullms_params);

unsigned int av2_int_pro_motion_estimation(
    const struct AV2_COMP *cpi, MACROBLOCK *x, BLOCK_SIZE bsize, int mi_row,
    int mi_col, const MV *ref_mv, unsigned int *y_sad_zero,
    int me_search_size_col, int me_search_size_row);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_ENCODER_MCOMP_H_
