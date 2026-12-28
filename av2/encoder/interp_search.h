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

#ifndef AVM_AV2_ENCODER_INTERP_FILTER_SEARCH_H_
#define AVM_AV2_ENCODER_INTERP_FILTER_SEARCH_H_

#include "av2/encoder/block.h"
#include "av2/encoder/encoder.h"
#include "av2/encoder/rdopt_utils.h"

#ifdef __cplusplus
extern "C" {
#endif

/*!\cond */
#define MAX_INTERP_FILTER_STATS 128

typedef struct {
  InterpFilter interp_fltr;
  int_mv mv[2];
  int8_t ref_frames[2];
  COMPOUND_TYPE comp_type;
  uint8_t bawp_flag[2];
  uint8_t cwp_idx;
  int64_t rd;
  unsigned int pred_sse;
} INTERPOLATION_FILTER_STATS;

// Holds the best fast (model-based, pre-tx) and full (post-tx) RD seen for a
// given (mode, refs) tuple across all motion modes, ref_mv_idx, MV precisions,
// jmvd, bawp and refinemv variants. Used as input to mode-pruning heuristics.
typedef struct InterModeRdPair {
  int64_t fast_rd;
  int64_t full_rd;
} InterModeRdPair;

// Number of slots in the use_amvd dimension of the inter-mode RD tables.
// mbmi->use_amvd is 0 or 1, so this dimension has size 2.
#define NUM_USE_AMVD_OPTIONS 2
/*!\endcond */

/*! \brief Dry-pass caps for the two-pass partition search. */
typedef struct {
  /*! \brief Highest rank of inter reference searched (0-based). */
  int ref_rank_cap;
  /*! \brief Highest rank kept for same-ref compound on single-sided frames
   * (both-sides frames drop same-ref compound entirely). */
  int same_ref_compound_rank_cap;
  /*! \brief Max ref MV candidates per reference. */
  int ref_mv_set_cap;
  /*! \brief Max WARP_DELTA reference candidates. */
  int warp_ref_idx_cap;
  /*! \brief Max WARP_DELTA precisions. */
  int warp_precision_cap;
  /*! \brief Max WARPMV-with-MVD choices. */
  int warpmv_with_mvd_cap;
  /*! \brief Max WARP inter-intra choices. */
  int warp_inter_intra_cap;
  /*! \brief Max CWP indices (1 => CWP_EQUAL only). */
  int cwp_loop_cap;
  /*! \brief Max jmvd scale index (0 => scale_mode 0 only). */
  int jmvd_scale_cap;
  /*! \brief Max BAWP flag (0 => BAWP off). */
  int bawp_cap;
  /*! \brief Max refinemv loop index (0 => refinemv_flag 0 only). */
  int refinemv_cap;
  /*! \brief Max dpcm index (0 => DPCM off). */
  int intra_dpcm_cap;
  /*! \brief Max fsc mode index (0 => FSC off). */
  int intra_fsc_cap;
  /*! \brief Max intra MRL index (0 => nearest reference line only). */
  int intra_mrl_cap;
  /*! \brief Bitmask of allowed MOTION_MODE values (default:
   * SIMPLE_TRANSLATION). */
  uint32_t motion_mode_mask;
  /*! \brief Bitmask of allowed COMPOUND_TYPE values (default: AVERAGE|WEDGE).
   */
  uint32_t compound_type_mask;
  /*! \brief Bitmask of allowed PREDICTION_MODE values in the dry pass. */
  uint32_t inter_mode_mask;
  /*! \brief Number of top MV precisions searched, from the highest. */
  int precisions_from_top;
  /*! \brief Cap on most-probable intra Y modes. */
  int intra_mpm_cap;
} DryPassCfg;

/*!\brief Candidate fields an interpolation filter stats entry does not
 * record. Together with the stats key they tell that a search was for the same
 * candidate as the BAWP option that follows it in
 * handle_single_inter_prediction(), apart from the chroma BAWP flag. */
typedef struct {
  /*! \brief Prediction mode. */
  int mode;
  /*! \brief Reference MV indices. */
  int ref_mv_idx[2];
  /*! \brief MV precision. */
  int pb_mv_precision;
  /*! \brief Motion mode. */
  int motion_mode;
  /*! \brief Whether inter-intra is used. */
  int interintra;
  /*! \brief AMVD flag. */
  int use_amvd;
  /*! \brief Refinemv flag. */
  int refinemv_flag;
  /*! \brief CWP index. */
  int cwp_idx;
  /*! \brief Skip mode. */
  int skip_mode;
} INTERP_STATS_CAND;

/*!\brief Miscellaneous arguments for inter mode search.
 */
typedef struct {
  /*!
   * Pointer to the first member in a 2D array which holds
   * single reference mode motion vectors to be used as a starting
   * point in the mv search for compound modes. Each array is length REF_FRAMES,
   * meaning there is a slot for a single reference motion vector for
   * each possible reference frame. The 2D array consists of N of these arrays,
   * where N is the length of the reference mv stack computed for the single
   * reference case for that particular reference frame.
   */
  int_mv (*single_newmv)[MAX_REF_MV_SEARCH][SINGLE_REF_FRAMES];
  /*!
   * Pointer to the first array of a 2D array with the same setup as
   * single_newmv array above. This is a 2D array to hold the rate
   * corresponding to each of the single reference mode motion vectors
   * held in single_newmv.
   */
  int (*single_newmv_rate)[MAX_REF_MV_SEARCH][SINGLE_REF_FRAMES];
  /*!
   * Pointer to the first array of a 2D array with the same setup as
   * single_newmv array above. This is a 2D array to hold a 0 or 1
   * validity value corresponding to each of the single reference mode motion
   * vectors held in single_newmv.
   */
  int (*single_newmv_valid)[MAX_REF_MV_SEARCH][SINGLE_REF_FRAMES];

  /*!
   * Pointer to the first array in a 3D array of predicted rate-distortion.
   * The dimensions of this structure are:
   * (number of possible inter modes) X
   * (number of reference MVs) X
   * (number of reference frames).
   */
  int64_t (*modelled_rd)[MAX_REF_MV_SEARCH][SINGLE_REF_FRAMES];

  /*!
   * Holds an estimated entropy cost for picking the current reference frame.
   * This is used to compute an rd estimate.
   */
  int ref_frame_cost;
  /*!
   * Holds an estimated entropy cost for picking single or compound
   * reference. This is used to compute an rd estimate.
   */
  int single_comp_cost;
  /*!
   * Pointer to the first element in a 3D array holding rd's of
   * SIMPLE_TRANSLATION used to prune out the motion mode search in single ref
   * modes used to determine compound ref modes. The full structure is:
   * (number of inter modes) X (length of refmv list) X (number of ref frames)
   */
  int64_t (*simple_rd)[MAX_REF_MV_SEARCH][SINGLE_REF_FRAMES];

  /*!
   * Pointer to a 3D array storing the best fast/full RD per single-ref inter
   * mode, use_amvd option, and reference frame. The aggregation is the
   * minimum across all motion modes, ref_mv_idx, MV precisions, bawp,
   * refinemv and jmvd tuples for a given (mode, use_amvd, ref). Indexed by
   * [mode_idx][use_amvd][ref_frame_idx] where
   * mode_idx = mode - SINGLE_INTER_MODE_START.
   */
  InterModeRdPair (*single_inter_rd)[NUM_USE_AMVD_OPTIONS][SINGLE_REF_FRAMES];

  /*!
   * An integer value 0 or 1 which indicates whether or not to skip the motion
   * mode search and default to SIMPLE_TRANSLATION as a speed feature.
   */
  int skip_motion_mode;
  /*!
   * A pointer to the first element in an array of INTERINTRA_MODE types. This
   * contains the best inter_intra mode for each reference frame.
   */
  INTERINTRA_MODE *inter_intra_mode;
  /*!
   * Array of saved interpolation filter stats collected to avoid repeating
   * an interpolation filter search when the mv and ref_frame are the same
   * as a previous search.
   */
  INTERPOLATION_FILTER_STATS interp_filter_stats[MAX_INTERP_FILTER_STATS];
  /*!
   * Index of the last set of saved stats in the interp_filter_stats array.
   */
  int interp_filter_stats_idx;
  /*!
   * Saved MV information for opfl off case.
   */
  NEW_NEWMV_STATS new_newmv_stats[MAX_COMP_MV_STATS];
  int new_newmv_stats_idx;

  NEAR_NEWMV_STATS near_newmv_stats[MAX_COMP_MV_STATS];
  int near_newmv_stats_idx;

  NEW_NEARMV_STATS new_nearmv_stats[MAX_COMP_MV_STATS];
  int new_nearmv_stats_idx;

  JOINT_NEWMV_STATS joint_newmv_stats[MAX_COMP_MV_STATS];
  int joint_newmv_stats_idx;

  JOINT_AMVDNEWMV_STATS joint_amvdnewmv_stats[MAX_COMP_MV_STATS];
  int joint_amvdnewmv_stats_idx;

  NEW_NEWMV_AMVD_STATS new_newmv_amvd_stats[MAX_COMP_MV_STATS];
  int new_newmv_amvd_stats_idx;

  NEW_NEARMV_AMVD_STATS new_nearmv_amvd_stats[MAX_COMP_MV_STATS];
  int new_nearmv_amvd_stats_idx;

  NEAR_NEWMV_AMVD_STATS near_newmv_amvd_stats[MAX_COMP_MV_STATS];
  int near_newmv_amvd_stats_idx;

  /*! \brief Dry-pass caps, or NULL outside a dry pass. */
  const DryPassCfg *dry_pass_cfg;
  /*! \brief Index of the interp_filter_stats entry the last interpolation
   * filter search saved, or -1 if that search saved none. */
  int last_saved_interp_stats_idx;
  /*! \brief The candidate that search was for (the fields outside the
   * stats entry). */
  INTERP_STATS_CAND last_saved_interp_cand;
  /*! \brief best model RD among the transform-searched trials
   * of the current handle_inter_mode() call (one (mode, refs) group). */
  int64_t grp_best_model_rd;
  /*! \brief best (luma model RD + mode rate) of the
   * interpolation filter searches of the block. */
  int64_t best_cand_model_rd;
  /*! \brief mode rate of the current candidate. */
  int cand_mode_rate;
  /*! \brief Whether the current candidate is NEAREST-like with DRL index 0. */
  int cand_like_nearest;
  /*! \brief Whether the inter candidate funnel must not prune the current
   * candidate: NEAREST-like with DRL index 0, or kept by
   * motion_mode_is_prune_exempt(). */
  int cand_funnel_exempt;
} HandleInterModeArgs;

/*!\cond */

int av2_find_interp_filter_match(
    MB_MODE_INFO *const mbmi, const AV2_COMP *const cpi,
    const InterpFilter assign_filter, const int need_search,
    INTERPOLATION_FILTER_STATS *interp_filter_stats, MACROBLOCKD *xd,
    int interp_filter_stats_idx);

int64_t av2_interpolation_filter_search(
    MACROBLOCK *const x, const AV2_COMP *const cpi,
    const TileDataEnc *tile_data, BLOCK_SIZE bsize,
    const BUFFER_SET *const tmp_dst, const BUFFER_SET *const orig_dst,
    int64_t *const rd, int *const switchable_rate, int *skip_build_pred,
    HandleInterModeArgs *args, int64_t ref_best_rd);

/*!\endcond */
#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_ENCODER_INTERP_FILTER_SEARCH_H_
