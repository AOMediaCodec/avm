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
 * \brief Declares high level functions to search through intra modes.
 */
#ifndef AVM_AV2_ENCODER_INTRA_MODE_SEARCH_H_
#define AVM_AV2_ENCODER_INTRA_MODE_SEARCH_H_

#include "av2/encoder/encoder.h"

#ifdef __cplusplus
extern "C" {
#endif

/*!\cond */
// Size of IntraModeSearchState::seed_dip_model_rd: DIP modes are indexed as
// (transpose << 4) + mode.
#define SEED_DIP_MODEL_RD_COUNT 32
/*!\endcond */

/*! \brief Variables related to intra-mode search during inter frame coding.
 *
 * \ingroup intra_mode_search
 * This is a set of variables used during intra-mode search for inter frames.
 * This includes an histogram of gradient speed features and a cache of uv
 * prediction to avoid repeated search of chroma prediction.
 */
typedef struct IntraModeSearchState {
  /*!
   * \brief The best luma intra-mode found so far
   */
  PREDICTION_MODE best_intra_mode;

  /*!
   * \brief The best mrl index found so far
   */
  int best_mrl_index;
  /*!
   * \brief The best multi_line_mrl flag found so far
   */
  int best_multi_line_mrl;
  /*!
   * \brief The best dpcm mode found for UV block
   */
  int best_dpcm_uv_index;
  /*!
   * \brief The best dpcm direction found for UV block
   */
  int best_dpcm_uv_dir;

  /** \name Speed feature variables
   * Variables to help with pruning some luma intra-modes during inter frame
   * coding process.
   */
  /**@{*/
  /*!
   * \brief Whether to terminate all intra mode search.
   */
  int skip_intra_modes;
  /*!
   * \brief Whether a directional mode is pruned.
   */
  uint8_t directional_mode_skip_mask[INTRA_MODES];
  /*!
   * \brief Whether \ref directional_mode_skip_mask is valid for pruning.
   */
  int dir_mode_skip_mask_ready;
  /**@}*/

  /*!
   * \brief Inter-frame MRL=0 survival mask: directional base modes whose
   * model_rd at (mrl_index=0) survived prune_intra_y_mode. Read at MRL>0
   * call sites to skip unnecessary MRL>0 search. Reset by the caller before
   * each inter-frame intra evaluation. Only used when intra_pruning_with_mlp is
   * enabled.
   */
  uint8_t mrl0_dir_mode_survived[INTRA_MODES];

  /** \name Chroma mode search cache
   * A cache of the best chroma prediction mode to avoid having to search for
   * chroma predictions repeatedly in \ref av2_handle_intra_mode()
   */
  /**@{*/
  int rate_uv_intra;          /*!< \brief Total rate to transmit uv_mode */
  int rate_uv_tokenonly;      /*!< \brief Rate transmit txfm tokens */
  int64_t dist_uvs;           /*!< \brief Distortion of the uv_mode's recon */
  int skip_uvs;               /*!< \brief Whether the uv txfm is skippable */
  UV_PREDICTION_MODE mode_uv; /*!< \brief The best uv mode */
  int8_t uv_angle_delta;      /*!< \brief Angle delta if mode_uv directional */
  int uv_mode_idx;            /*!< \brief UV mode Index */
  /**@}*/

  /*!
   * \brief Keep track of best intra rd for use in compound mode.
   */
  int64_t best_pred_rd[REFERENCE_MODES];

  /** \name seed_intra_model_rd: seeded top-N model-RD pruning
   * In the first (dpcm 0, fsc 0, mrl 0) loop, DC_PRED (y_mode_idx 0) and its
   * DIP modes are first visited by a model-only pass that inserts their
   * model RDs into the top-N model RD list. The regular pass then compares
   * these seeded candidates against that list without inserting them again,
   * so DIP modes that a later DIP or DC model RD would beat are no longer
   * fully searched. Candidates that are not seeded still insert into the
   * list as before.
   */
  /**@{*/
  /*! 0: off, 1: model-only seeding pass, 2: seeded pass. */
  int seed_pass;
  /*! The seeding pass hit the known-rate bound. */
  int seed_abort;
  /*! Seeded model RD by y_mode_idx, INT64_MAX if not seeded. */
  int64_t seed_model_rd[LUMA_MODE_COUNT];
  /*! Seeded model RD by DIP mode, INT64_MAX if not seeded. */
  int64_t seed_dip_model_rd[SEED_DIP_MODEL_RD_COUNT];
  /*! reuse_fsc_model_rd: model RD of the (dpcm 0, fsc 0, mrl 0) candidates by
   * y_mode_idx, INT64_MAX if unknown. */
  int64_t fsc0_model_rd[LUMA_MODE_COUNT];
  /*! Whether fsc0_model_rd is maintained for this block. */
  int reuse_fsc0_model_rd;
  /**@}*/
} IntraModeSearchState;

/*! \brief Holds the rate and distortion information of uv modes and used only
 * when the speed feature 'reuse_uv_mode_rd_info' is enabled.
 */
typedef struct {
  /*!
   * For a given partition block, flag to indicate whether the chroma
   * intra mode in handle_intra_mode() is evaluated or not.
   */
  bool mode_evaluated[LUMA_MODE_COUNT];
  /*!
   * For a given partition block, save the rate corresponds to each
   * chroma intra mode in av2_handle_intra_mode().
   */
  int rate_info[LUMA_MODE_COUNT];
  /*!
   * For a given partition block, save the distortion corresponds
   * to each chroma intra mode in av2_handle_intra_mode().
   */
  int64_t dist_info[LUMA_MODE_COUNT];
  /*!
   * Explicit CfL alpha of the block's first chroma search, reused by its later
   * searches (sf 'reuse_uv_cfl_search').
   */
  bool cfl_alpha_stored;
  /*! Alpha index of the stored explicit CfL alpha. */
  uint8_t cfl_alpha_idx;
  /*! Joint sign of the stored explicit CfL alpha. */
  int8_t cfl_alpha_signs;
  /*! Rate of the stored explicit CfL alpha. */
  int cfl_alpha_rate;
  /*!
   * Best MHCCP direction of the block's first chroma search, the only one its
   * later searches evaluate (sf 'reuse_uv_cfl_search' >= 2).
   */
  bool mhccp_dir_stored;
  /*! The stored MHCCP direction. */
  uint8_t mhccp_dir;
  /*!
   * Smallest chroma RD of the chroma searches so far in this DPCM / FSC loop
   * (sf 'uv_search_rd_bound_alpha16'); INT64_MAX before the first one.
   */
  int64_t min_uv_rd;
} ModeRDInfoUV;

/*!\brief Get mode cost for chroma channels.
 */
int get_uv_mode_cost(MB_MODE_INFO *mbmi, const ModeCosts *mode_costs,
                     MACROBLOCKD *xd, CFL_ALLOWED_TYPE cfl_allowed,
                     int mode_index);

#if CONFIG_DIP_EXT_PRUNING
/*! \brief Holds the rate and distortion information of DIP modes.
 */
typedef struct {
  /*! \brief Combined DIP mode + transpose flag. */
  uint8_t intra_dip_mode;
  /*! \brief Model RD for this DIP mode. */
  int64_t modelrd;
} DIPModeRDInfo;
/*! \brief Number of DIP model RD candidates to consider for full RD search. */
#define TOP_DIP_INTRA_MODEL_COUNT 5
#endif  // CONFIG_DIP_EXT_PRUNING

/*!\brief Evaluate a given intra-mode for inter frames.
 *
 * \ingroup intra_mode_search
 * \callgraph
 * \callergraph
 * This function handles an intra-mode prediction when the current frame is an
 * inter frame. This is the intra-mode counterpart of handle_inter_mode. This
 * function first performs an intra prediction using the mode specified by
 * x->e_mbd.mi[0]->mode, then it searches over *all* available chroma intra
 * predictions by calling av2_rd_pick_intra_sbuv_mode. To avoid repeated
 * computation for chroma mode search, a cache of the best chroma mode and its
 * rd statistics is kept in intra_search_state that is retrieved when
 * av2_handle_intra_mode is called more than once. This function does *not*
 * support palette mode prediction in the luma channel, but it does search for
 * palette mode in the chroma channel.
 *
 * \param[in]    intra_search_state Structure to hold the best luma intra mode
 *                                  and cache chroma prediction for speed up.
 * \param[in]    cpi                Top-level encoder structure.
 * \param[in]    x                  Pointer to structure holding all the data
 *                                  for the current macroblock.
 * \param[in]    bsize              Current partition block size.
 * \param[in]    ref_frame_cost     The entropy cost for signaling that the
 *                                  current ref frame is an intra frame.
 * \param[in]    ctx                Structure to hold the number of 4x4 blks to
 *                                  copy the tx_type and txfm_skip arrays.
 * \param[in]    rd_stats           Struct to keep track of the current
 *                                  intra-mode's rd_stats.
 * \param[in]    rd_stats_y         Struct to keep track of the current
 *                                  intra-mode's rd_stats (luma only).
 * \param[in]    rd_stats_uv        Struct to keep track of the current
 *                                  intra-mode's rd_stats (chroma only).
 * \param[in]    mode_rd_info_uv    Buffer to hold UV modes RD information.
 * \param[in]    best_rd            Best RD seen for this block so far.
 * \param[in]    best_intra_rd      Best intra RD seen for this block so far.
 *
 * \param[in]    best_model_rd      Best model RD seen for this block so far.
 * \param[in]    top_intra_model_rd Top intra model RD seen for this block so
 * far.
 *
 * \return Returns the rdcost of the current intra-mode if it's available,
 * otherwise returns INT64_MAX. The corresponding values in x->e_mbd.mi[0],
 * rd_stats, rd_stats_y/uv, and best_intra_rd are also updated. Moreover, in the
 * first evocation of the function, the chroma intra mode result is cached in
 * intra_search_state to be used in subsequent calls. In the first evaluation
 * with directional mode, a prune_mask computed with histogram of gradient is
 * also stored in intra_search_state.
 */
int64_t av2_handle_intra_mode(IntraModeSearchState *intra_search_state,
                              const AV2_COMP *cpi, MACROBLOCK *x,
                              BLOCK_SIZE bsize, unsigned int ref_frame_cost,
                              const PICK_MODE_CONTEXT *ctx, RD_STATS *rd_stats,
                              RD_STATS *rd_stats_y, RD_STATS *rd_stats_uv,
                              ModeRDInfoUV *mode_rd_info_uv, int64_t best_rd,
                              int64_t *best_intra_rd, int64_t *best_model_rd,
                              int64_t top_intra_model_rd[]);

/*!\brief Compute the MLP-derived intra base-mode mask for the current block.
 *
 * Runs once per block. Output mlp_mode_mask is a bitmap over INTRA_MODES;
 * entries set to 1 are MLP top-K base modes that should be evaluated.
 *
 * If MLP cannot be applied (4x4, 4x8, or 8x4 block, or low confidence),
 * *mlp_fallback is set to 1 and directional_mode_skip_mask is populated by
 * prune_intra_mode_with_hog so the caller can use HOG pruning instead.
 *
 * \param[in]  cpi
 * \param[in]  x
 * \param[in]  bsize
 * \param[out] mlp_mode_mask              Bitmap of base modes selected by MLP.
 * \param[out] mlp_fallback               Set to 1 if MLP cannot be applied.
 * \param[out] directional_mode_skip_mask Filled by HOG when *mlp_fallback==1.
 */
void av2_intra_mlp_compute_mode_mask(
    const AV2_COMP *cpi, MACROBLOCK *x, BLOCK_SIZE bsize,
    uint8_t mlp_mode_mask[INTRA_MODES], int *mlp_fallback,
    uint8_t directional_mode_skip_mask[INTRA_MODES]);

/*!\brief Evaluate luma palette mode for inter frames.
 *
 * \ingroup intra_mode_search
 * \callergraph
 * \callgraph
 * This function handles luma palette mode when the current frame is an
 * inter frame. This is similar to \ref av2_handle_intra_mode(), but is
 * specialized for palette mode. See \ref av2_handle_intra_mode() for the
 * details.
 *
 * \param[in]    intra_search_state Structure to hold the best luma intra mode
 *                                  and cache chroma prediction for speed up.
 * \param[in]    cpi                Top-level encoder structure.
 * \param[in]    x                  Pointer to structure holding all the data
 *                                  for the current macroblock.
 * \param[in]    bsize              Current partition block size.
 * \param[in]    ref_frame_cost     The entropy cost for signaling that the
 *                                  current ref frame is an intra frame.
 * \param[in]    ctx                Structure to hold the number of 4x4 blks to
 *                                  copy the tx_type and txfm_skip arrays.
 * \param[in,out] rd_cost            Struct to keep track of the best RD stats,
 *                                  updated if palette mode is better.
 * \param[in,out] best_rd            Best RD seen for this block so far,
 *                                  updated if palette mode is better.
 * \param[in,out] best_mbmode        Best MB_MODE_INFO seen for this block,
 *                                  updated if palette mode is better.
 * \param[in,out] best_skip2         Best skip2 seen for this block,
 *                                  updated if palette mode is better.
 * \param[in,out] best_mode_skippable Best mode skippable seen for this block,
 *                                  updated if palette mode is better.
 * \param[in]    is_intra_mode_allowed Whether intra mode is allowed for the
 *                                  current block.
 *
 * \return Returns 1 if palette mode is better than best_rd and the state was
 *         updated, 0 otherwise.
 */
int av2_search_palette_mode(IntraModeSearchState *intra_search_state,
                            const AV2_COMP *cpi, MACROBLOCK *x,
                            BLOCK_SIZE bsize, unsigned int ref_frame_cost,
                            PICK_MODE_CONTEXT *ctx, RD_STATS *rd_cost,
                            int64_t *best_rd, MB_MODE_INFO *best_mbmode,
                            int *best_skip2, int *best_mode_skippable,
                            int is_intra_mode_allowed);

/*!\brief Perform intra-mode search on luma channels for intra frames.
 *
 * \ingroup intra_mode_search
 * \callgraph
 * \callergraph
 * This function performs intra-mode search on the luma channel when the
 * current frame is intra-only. This function does not search intrabc mode,
 * but it does search palette and filter_intra.
 *
 * \param[in]    cpi                Top-level encoder structure.
 * \param[in]    td                 Pointer to thread data
 * \param[in]    x                  Pointer to structure holding all the data
 *                                  for the current macroblock.
 * \param[in]    rate               The total rate needed to predict the current
 *                                  chroma block.
 * \param[in]    rate_tokenonly     The rate without the cost of sending the
 *                                  prediction modes.
 *                                  chroma block.
 *                                  after the reconstruction.
 * \param[in]    distortion         The chroma distortion of the best prediction
 *                                  after the reconstruction.
 * \param[in]    skippable          Whether we can skip txfm process.
 * \param[in]    bsize              Current partition block size.
 * \param[in]    best_rd_so_far     Best RD seen for this block so far.
 * \param[in]    ctx                Structure to hold the number of 4x4 blks to
 *                                  copy the tx_type and txfm_skip arrays.
 *
 * \return Returns the rd_cost if this function finds a mode better than
 * best_rd_so_far, otherwise returns INT64_MAX. This also updates the mbmi, the
 * rate and distortion, and the tx_type arrays in ctx.
 */
int64_t av2_rd_pick_intra_sby_mode(const AV2_COMP *const cpi, ThreadData *td,
                                   MACROBLOCK *x, int *rate,
                                   int *rate_tokenonly, int64_t *distortion,
                                   int *skippable, BLOCK_SIZE bsize,
                                   int64_t best_rd_so_far,
                                   PICK_MODE_CONTEXT *ctx);

/*!\brief Perform intra-mode search on chroma channels.
 *
 * \ingroup intra_mode_search
 * \callergraph
 * \callgraph
 * This function performs intra-mode search on the chroma channels. Just like
 * \ref av2_rd_pick_intra_sby_mode(), this function searches over palette mode
 * (filter_intra is not available on chroma planes). Unlike \ref
 * av2_rd_pick_intra_sby_mode() this function is used by both inter and intra
 * frames.
 *
 * \param[in]    cpi                Top-level encoder structure.
 * \param[in]    x                  Pointer to structure holding all the data
 *                                  for the current macroblock.
 * \param[in]    rate               The total rate needed to predict the current
 *                                  chroma block.
 * \param[in]    rate_tokenonly     The rate without the cost of sending the
 *                                  prediction modes.
 *                                  chroma block.
 *                                  after the reconstruction.
 * \param[in]    distortion         The chroma distortion of the best prediction
 *                                  after the reconstruction.
 * \param[in]    skippable          Whether we can skip txfm process.
 * \param[in]    ctx                Structure to hold the number of 4x4 blks to
 *                                  copy the tx_type and txfm_skip arrays.
 * \param[in]    mode_rd_info_uv    Buffer to hold UV modes RD information.
 * \param[in]    bsize              Current partition block size.
 *
 * \return Returns the rd_cost of the best uv mode found. This also updates the
 * mbmi, the rate and distortion, distortion.
 */
int64_t av2_rd_pick_intra_sbuv_mode(const AV2_COMP *const cpi, MACROBLOCK *x,
                                    int *rate, int *rate_tokenonly,
                                    int64_t *distortion, int *skippable,
                                    const PICK_MODE_CONTEXT *ctx,
                                    BLOCK_SIZE bsize,
                                    ModeRDInfoUV *mode_rd_info_uv);

/*! \brief Return the number of colors in src. Used by palette mode.
 */
void av2_count_colors_highbd(const uint16_t *src, int stride, int rows,
                             int cols, int bit_depth, int *val_count,
                             int *val_count_8bit, int *num_color_bins,
                             int *num_colors);
/*! \brief prune luma intra mode    based on the model rd.
 * \param[in]    this_model_rd      model rd for current mode.
 * \param[in]    best_model_rd      Best model RD seen for this block so
 *                                  far.
 * \param[in]    top_intra_model_rd Top intra model RD seen for this
 *                                  block so far.
 * \param[in]    prune_top          Cap on the number of top candidates that
 *                                  get full RD.
 * \param[in]    lossless           True if current block is lossless.
 * \param[in]    use_dpcm_y         True if block is lossless with DPCM mode.
 */
bool prune_intra_y_mode(int64_t this_model_rd, int64_t *best_model_rd,
                        int64_t top_intra_model_rd[], int prune_top,
                        int lossless, uint8_t use_dpcm_y);

/*! \brief Returns the cached intra mode info if intra mode cache reuse is
 * active and the cached mode is an intra mode, or NULL otherwise.
 *
 * The reuse is active when the speed feature
 * intra_sf.reuse_intra_mode_cache_on_revisit is on and the ERP mode reuse flag
 * REUSE_INTRA_MODE_IN_INTERFRAME_FLAG is set. The flag alone does not depend
 * on the speed, and it is set on intra frames too.
 */
static AVM_INLINE const MB_MODE_INFO *get_reusable_intra_mode_cache(
    const MACROBLOCK *x, bool reuse_intra_mode_cache_on_revisit) {
  if (!reuse_intra_mode_cache_on_revisit) return NULL;
  if (!should_reuse_mode(x, REUSE_INTRA_MODE_IN_INTERFRAME_FLAG)) return NULL;
  const MB_MODE_INFO *const cached_mode = x->inter_mode_cache[0];
  return (cached_mode != NULL && !is_inter_mode(cached_mode->mode))
             ? cached_mode
             : NULL;
}

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_ENCODER_INTRA_MODE_SEARCH_H_
