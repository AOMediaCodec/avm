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

#ifndef AVM_AV2_ENCODER_SPEED_FEATURES_H_
#define AVM_AV2_ENCODER_SPEED_FEATURES_H_

#include "av2/common/enums.h"
#include "av2/encoder/enc_enums.h"
#include "av2/encoder/mcomp.h"
#include "av2/encoder/encodemb.h"

#ifdef __cplusplus
extern "C" {
#endif

/*! @file */

/*!\cond */
#define MAX_MESH_STEP 4

typedef struct MESH_PATTERN {
  int range;
  int interval;
} MESH_PATTERN;

enum {
  INTER_ALL = (1 << NEARMV) | (1 << GLOBALMV) | (1 << NEWMV) |
              (1 << WARP_NEWMV) | (1 << NEAR_NEARMV) | (1 << NEW_NEWMV) |
              (1 << NEAR_NEWMV) | (1 << NEW_NEARMV) | (1 << GLOBAL_GLOBALMV),
  INTER_NEAR_GLOBAL = (1 << NEARMV) | (1 << GLOBALMV) | (1 << GLOBAL_GLOBALMV) |
                      (1 << NEW_NEARMV) | (1 << NEAR_NEWMV) |
                      (1 << NEAR_NEARMV),
};

/* This enumeration defines when the rate control recode loop will be
 * enabled.
 */
enum {
  /*
   * No recodes allowed
   */
  DISALLOW_RECODE = 0,
  /*
   * Recode KF's exceeding maximum frame bandwidth
   */
  ALLOW_RECODE_KFMAXBW = 1,
  /*
   * Allow recode only for KF/ARF/GF frames
   */
  ALLOW_RECODE_KFARFGF = 2,
  /*
   * Allow recode for all frame types based on bitrate constraints.
   */
  ALLOW_RECODE = 3,
} UENUM1BYTE(RECODE_LOOP_TYPE);

enum {
  SUBPEL_TREE = 0,
  SUBPEL_TREE_PRUNED = 1,           // Prunes 1/2-pel searches
  SUBPEL_TREE_PRUNED_MORE = 2,      // Prunes 1/2-pel searches more aggressively
  SUBPEL_TREE_PRUNED_EVENMORE = 3,  // Prunes 1/2- and 1/4-pel searches
  // Other methods to come
} UENUM1BYTE(SUBPEL_SEARCH_METHODS);

enum {
  // Try the full image with different values.
  LPF_PICK_FROM_FULL_IMAGE,
  // Try a small portion of the image with different values.
  LPF_PICK_FROM_SUBIMAGE,
  // Estimate the level based on quantizer and frame type
  LPF_PICK_FROM_Q,
  // Pick 0 to disable LPF if LPF was enabled last frame
  LPF_PICK_MINIMAL_LPF
} UENUM1BYTE(LPF_PICK_METHOD);
/*!\endcond */

/*!\enum CDEF_PICK_METHOD
 * \brief This enumeration defines a variety of CDEF pick methods
 */
typedef enum {
  CDEF_FULL_SEARCH,      /**< Full search */
  CDEF_FAST_SEARCH_LVL1, /**< Search among a subset of all possible filters. */
  CDEF_FAST_SEARCH_LVL2, /**< Search reduced subset of filters than Level 1. */
  CDEF_FAST_SEARCH_LVL3, /**< Search reduced subset of secondary filters than
                              Level 2. */
  CDEF_PICK_FROM_Q,      /**< Estimate filter strength based on quantizer. */
  CDEF_PICK_METHODS
} CDEF_PICK_METHOD;

/*!\cond */

enum {
  // No tx type pruning
  TX_TYPE_PRUNE_0 = 0,
  // adaptively prunes the least perspective tx types out of all 16
  // (tuned to provide negligible quality loss)
  TX_TYPE_PRUNE_1 = 1,
  // similar, but applies much more aggressive pruning to get better speed-up
  TX_TYPE_PRUNE_2 = 2,
  TX_TYPE_PRUNE_3 = 3,
  // More aggressive pruning based on tx type score and allowed tx count
  TX_TYPE_PRUNE_4 = 4,
  TX_TYPE_PRUNE_5 = 5,
} UENUM1BYTE(TX_TYPE_PRUNE_MODE);

enum {
  // Turns off multi-winner mode. So we will do txfm search on either all modes
  // if winner mode is off, or we will only on txfm search on a single winner
  // mode.
  MULTI_WINNER_MODE_OFF = 0,

  // Limits the number of winner modes to at most 2
  MULTI_WINNER_MODE_FAST = 1,

  // Uses the default number of winner modes, which is 3 for intra mode, and 1
  // for inter mode.
  MULTI_WINNER_MODE_DEFAULT = 2,
} UENUM1BYTE(MULTI_WINNER_MODE_TYPE);

typedef struct {
  TX_TYPE_PRUNE_MODE prune_2d_txfm_mode;

  // prune two least frequently chosen transforms for each intra mode
  int use_reduced_intra_txset;

  // Use a skip flag prediction model to detect blocks with skip = 1 early
  // and avoid doing full TX type search for such blocks.
  int use_skip_flag_prediction;

  // skip remaining transform type search when we found the rdcost of skip is
  // better than applying transform
  int skip_tx_search;
  // adaptively enable skip tx search based on block size
  bool eob_adapt_skip_tx_search;
  // Maximum block size used for skip tx search
  int skip_tx_search_max_eob;

  // Disable inter IST
  bool disable_inter_ist;

  // Prune tx type search using previous frame stats.
  int prune_tx_type_using_stats;

  // Flag used to control the winner mode processing for tx type pruning for
  // inter blocks. It enables further tx type mode pruning based on ML model for
  // mode evaluation and disables tx type mode pruning for winner mode
  // processing.
  int winner_mode_tx_type_pruning;
} TX_TYPE_SEARCH;

enum {
  // Search partitions using RD criterion
  SEARCH_PARTITION,

  // Always use a fixed size partition
  FIXED_PARTITION,

  // Partition using source variance for realtime mode.
  VAR_BASED_PARTITION
} UENUM1BYTE(PARTITION_SEARCH_TYPE);

enum {
  NOT_IN_USE,
  DIRECT_PRED,
  RELAXED_PRED,
  ADAPT_PRED
} UENUM1BYTE(MAX_PART_PRED_MODE);

enum {
  LAST_MV_DATA,
  CURRENT_Q,
  QTR_ONLY,
} UENUM1BYTE(MV_PREC_LOGIC);

enum {
  // No reaction to rate control on a detected slide/scene change.
  NO_DETECTION = 0,

  // Set to larger Q based only on the detected slide/scene change and
  // current/past Q.
  FAST_DETECTION_MAXQ = 1,
} UENUM1BYTE(OVERSHOOT_DETECTION_CBR);

/*!\endcond */
/*! \brief Used with \ref MACROBLOCK::reuse_inter_mode_cache_type to determine
 * whether partition mode is reused. */
#define REUSE_PARTITION_MODE_FLAG (1 << 0)

/*! \brief Used with \ref MACROBLOCK::reuse_inter_mode_cache_type to determine
 * whether the intra prediction_mode is reused. */
#define REUSE_INTRA_MODE_IN_INTERFRAME_FLAG (1 << 1)

/*! \brief Used with \ref MACROBLOCK::reuse_inter_mode_cache_type to determine
 * whether the inter prediction_mode and ref frame are reused. */
#define REUSE_INTER_MODE_IN_INTERFRAME_FLAG (1 << 2)

/*! \brief Used with \ref MACROBLOCK::reuse_inter_mode_cache_type to signal
 * reuse of inter and intra prediction_modes, as well as ref frame. */
#define REUSE_INTERFRAME_FLAG \
  (REUSE_INTRA_MODE_IN_INTERFRAME_FLAG | REUSE_INTER_MODE_IN_INTERFRAME_FLAG)

/*!\brief Returns the ERP reuse flags the encoder applies for \c flag.
 *
 * Stop-gap to prevent unbounded memory allocation. The mode cache holds
 * pointers into the partition tree, so with mode reuse the encoder keeps the
 * whole tree of a superblock (keep_tree in av2_rd_pick_partition()). Without
 * partition reuse, every revisit of a block searches its whole subtree again,
 * so the kept tree grows with the search. Mode reuse therefore turns on
 * partition reuse. Caching the modes by value, so the tree can be freed, is
 * potentially a better solution and would make this unnecessary.
 */
static INLINE int av2_get_erp_reuse_mode_flag(int flag) {
  if (flag & REUSE_INTERFRAME_FLAG) flag |= REUSE_PARTITION_MODE_FLAG;
  return flag;
}

/*!
 * \brief Sequence/frame level speed vs quality features
 */
typedef struct HIGH_LEVEL_SPEED_FEATURES {
  /*!\cond */
  // Frame level coding parameter update
  int frame_parameter_update;

  /*!\endcond */
  /*!
   * Cases and frame types for which the recode loop is enabled.
   */
  RECODE_LOOP_TYPE recode_loop;

  /*!
   * Controls the tolerance vs target rate used in deciding whether to
   * recode a frame. It has no meaning if recode is disabled.
   */
  int recode_tolerance;

  /*!\cond */
  // Determine how motion vector precision is chosen. The possibilities are:
  // LAST_MV_DATA: use the mv data from the last coded frame
  // CURRENT_Q: use the current q as a threshold
  // QTR_ONLY: use quarter pel precision only.
  MV_PREC_LOGIC high_precision_mv_usage;

  /*!
   * disallow references at different scale
   */
  bool disable_unequal_scale_refs;
  /*!\endcond */

  /*!
   * Stop the TIP direct output search of a frame once the TIP frame is built
   * with the zero global offset, if the direct output is unlikely to have a
   * lower RD cost than the normally coded frame. See
   * compute_tip_direct_output_mode_RD().
   */
  bool early_term_tip_direct_output_search;

  /*!
   * Margin of the early termination of the TIP direct output search, in
   * percent: the zero-offset TIP distortion is divided by 1 + margin / 100 to
   * allow for the gain of the offset and interpolation filter searches. A
   * smaller margin stops more searches.
   */
  int tip_direct_output_early_term_margin_pct;

  /*!
   * If > 0, the TIP direct output search ranks the global offsets on one band
   * of 16 luma rows out of this many, without the TIP frame loop filter. Only
   * the best offset is built on the whole frame, where the interpolation
   * filter is chosen.
   * 0: every offset and filter is built on the whole frame.
   */
  int tip_direct_output_rank_band_period;

  /*!
   * Run the full-frame TIP work (the TIP frame build, its loop filter and the
   * SSE of the TIP searches) on the encoder worker threads when there are
   * several. The output is the same with or without it.
   * 0: single thread.
   * This switch exists only to A/B test the multithreaded path against the
   * single-threaded one while the encoder baseline is still changing, because
   * the fixed cost of multithreading can cancel its gain for light stages. Once
   * av2-enc is stable the multithreaded stage is re-evaluated: the switch is
   * removed if multithreading helps, and the multithreaded code is removed if
   * it does not.
   */
  int enable_tip_mt;

  /*!
   * TIP-first: if > 0, a frame whose pyramid level last ended as TIP direct
   * output runs the TIP direct output search before its normal encode. It is
   * coded as TIP direct output without the normal encode if its TIP RD cost is
   * at least tip_first_margin_pct percent below the normal-coding RD cost of
   * the last frame of that level whose normal encode ran, if that frame had the
   * same qindex; both costs use the rdmult of the current frame. At most this
   * many frames in a row per level skip the normal encode.
   */
  int tip_first_max_run;

  /*!
   * Margin of the TIP-first decision, in percent (see tip_first_max_run). A
   * negative margin also skips the normal encode when the TIP RD cost is up to
   * that many percent above the normal-coding RD cost.
   */
  int tip_first_margin_pct;

  /*!
   * TIP-first on a pyramid level without a frame whose normal encode ran yet
   * (the first GOP after a key frame): if 1, a frame coded right after a frame
   * one level shallower that ended as TIP direct output runs the TIP direct
   * output search first and is coded as TIP direct output without its normal
   * encode.
   */
  int tip_first_follow_parent;
} HIGH_LEVEL_SPEED_FEATURES;

/*!\cond */
typedef struct TPL_SPEED_FEATURES {
  // Prune the intra modes search by tpl.
  // If set to 0, we will search all intra modes from DC_PRED to PAETH_PRED.
  // If set to 1, we only search DC_PRED, V_PRED, and H_PRED.
  int prune_intra_modes;
  // This parameter controls which step in the n-step process we start at.
  int reduce_first_step_size;
  // Skip motion estimation based on the precision of center MVs and the
  // difference between center MVs.
  // If set to 0, motion estimation is skipped for duplicate center MVs
  // (default). If set to 1, motion estimation is skipped for duplicate
  // full-pixel center MVs. If set to 2, motion estimation is skipped if the
  // difference between center MVs is less than the threshold.
  int skip_alike_starting_mv;

  // When to stop subpel search.
  SUBPEL_FORCE_STOP subpel_force_stop;

  // Which search method to use.
  SEARCH_METHODS search_method;

  // Prune starting mvs in TPL based on sad scores.
  int prune_starting_mv;

  // Not run TPL for filtered Key frame.
  int disable_filtered_key_tpl;

  // Prune reference frames in TPL.
  int prune_ref_frames_in_tpl;
} TPL_SPEED_FEATURES;

typedef struct GLOBAL_MOTION_SPEED_FEATURES {
  int max_ref_frames;

  // During global motion estimation, prune remaining reference frames in a
  // given direction(past/future), if the evaluated ref_frame in that direction
  // yields gm_type as INVALID/TRANSLATION/IDENTITY
  int prune_ref_frame_for_gm_search;

  // Downsampling pyramid level to use for global motion estimation
  int downsample_level;

  // Number of refinement steps to apply after initial model generation
  int num_refinement_steps;

  // Disable global motion estimation based on stats of previous frames in the
  // GF group
  int disable_gm_search_based_on_stats;
} GLOBAL_MOTION_SPEED_FEATURES;

// Levels for the two-pass superblock partition search. In both enabled levels
// the first ("dry") pass works out a rough partition shape down to 16x16, and
// the second ("wet") pass codes the superblock for real while trusting the
// dry-pass shape for blocks of 32x32 and larger.
enum {
  TWO_PASS_PART_OFF = 0,
  // The dry pass runs the full tool set, and the wet pass trusts every shape
  // of 32x32 and larger, including blocks the dry pass left unsplit.
  TWO_PASS_PART_CONSERVATIVE = 1,
  // The dry pass runs a reduced tool set (see DryPassCfg), and the wet pass
  // re-searches unsplit blocks up to 128 px and narrows the mode pool on the
  // shapes it reuses.
  TWO_PASS_PART_FAST = 2,
};

typedef struct PARTITION_SPEED_FEATURES {
  PARTITION_SEARCH_TYPE partition_search_type;

  // Used if partition_search_type = FIXED_PARTITION
  BLOCK_SIZE fixed_partition_size;

  // Use a ML model to adaptively terminate partition search after trying
  // PARTITION_SPLIT. Can take values 0 - 2, 0 meaning not being enabled, and
  // 1 - 2 increasing aggressiveness in order.
  int ml_early_term_after_part_split_level;

  // Use square partition only beyond this block size.
  BLOCK_SIZE use_square_partition_only_threshold;

  // Sets min and max square partition levels for this superblock based on
  // motion vector and prediction error distribution produced from 16x16
  // simple motion search
  MAX_PART_PRED_MODE auto_max_partition_based_on_simple_motion;

  // Min and max square partition size we enable (block_size) as per auto
  // min max, but also used by adjust partitioning, and pick_partitioning.
  BLOCK_SIZE default_min_partition_size;
  BLOCK_SIZE default_max_partition_size;

  // Partition search early breakout thresholds.
  int64_t partition_search_breakout_dist_thr;
  int partition_search_breakout_rate_thr;

  // When the PARTITION_NONE breakout happens also skip the PARTITION_SPLIT
  // search of the block. Without this flag the breakout only skips the
  // rectangular and extended partitions.
  int partition_search_breakout_prune_split;

  // Thresholds for ML based partition search breakout.

  // Allow skipping partition search for still image frame
  int allow_partition_search_skip;

  // The aggressiveness of pruning with simple_motion_search.
  // Currently 0 is the lowest, and 2 the highest.
  int simple_motion_search_prune_agg;

  // Perform simple_motion_search on each possible subblock and use it to prune
  // PARTITION_HORZ and PARTITION_VERT.

  // Perform simple motion search before none_partition to decide if we
  // want to remove all partitions other than PARTITION_SPLIT. If set to 0, this
  // model is disabled. If set to 1, the model attempts to perform
  // PARTITION_SPLIT only. If set to 2, the model also attempts to prune
  // PARTITION_SPLIT.
  int simple_motion_search_split;

  // Use features from simple_motion_search to terminate prediction block
  // partition after PARTITION_NONE
  int simple_motion_search_early_term_none;

  // Controls whether to reduce the number of motion search steps. If this is 0,
  // then simple_motion_search has the same number of steps as
  // single_motion_search (assuming no other speed features). Otherwise, reduce
  // the number of steps by the value contained in this variable.
  int simple_motion_search_reduce_search_steps;

  // Also run the simple_motion_search_split model in the dry pass of the fast
  // two-pass partition search. The model uses simple motion search features
  // only, so it does not depend on the reduced tool set of the dry pass. When
  // it removes PARTITION_NONE at a node, the dry pass does not search the
  // large block and its rectangular partitions.
  int dry_pass_simple_motion_search_split;

  // Use CNN with luma pixels on source frame on each of the 64x64 subblock to
  // perform split/no_split decision on intra-frames.

  // Prunes PARTITION_3 if PARTITION_NONE is used instead of PARTITION_HORZ|VERT
  int prune_rect_with_none_rd;

  // Prunes extended partitions if PARTITION_NONE is used instead of
  // PARTITION_HORZ|VERT.
  // 0: disabled
  // 1: enabled on inter frames for H partitions (and all frames for 4-way)
  // 2: enabled on all frames (including intra-only/keyframes)
  int prune_ext_part_with_part_none;

  // Prunes extended partitions if rect sub-partitions don't further split in
  // the same direction.
  // 0: disabled
  // 1: enabled on inter frames for H partitions (and all frames for 4-way)
  // 2: enabled on all frames (including intra-only/keyframes)
  int prune_ext_part_with_part_rect;

  // Prunes PARTITION_HORZ_4A/4B if vertical is the best partition, and
  // Prunes PARTITION_VERT_4A/4B if horizontal is the best partition.
  int prune_part_4_horz_or_vert;

  // Prunes PARTITION_HORZ_4A/4B based on PARTITION_HORZ_3 search result, and
  // Prunes PARTITION_VERT_4A/4B based on PARTITION_VERT_3 search result.
  int prune_part_4_with_part_3;

  // Prunes PARTITION_HORZ/VERT_4B based on PARTITION_HORZ/VERT_4A result.
  int prune_part_4b_with_part_4a;

  // Two-pass superblock partition search level: one of TWO_PASS_PART_OFF,
  // TWO_PASS_PART_CONSERVATIVE or TWO_PASS_PART_FAST. Decided once per frame in
  // set_two_pass_partition_level(); read through av2_two_pass_part_enabled()
  // and av2_two_pass_part_is_fast().
  int two_pass_partition_search;

  // Two-pass search only: the wet pass keeps dry-pass unsplit blocks whose
  // longest side is at least this many pixels and that were coded as inter
  // skip, instead of re-searching them. 0 disables.
  int wet_pass_keep_skip_none_min_side;

  // Fast two-pass search on inter frames: override for the wet-pass re-split
  // cutoff in pixels (0 disables re-splitting). -1 uses the default
  // qindex-based schedule.
  int inter_two_pass_resplit_max_side;

  // Two-pass search: on kept dry-pass skip blocks, the wet pass searches only
  // the dry pass's reference frames and TIP, with no intra.
  int wet_pass_reuse_dry_refs_on_skip;

  // Two-pass search: lighter dry-pass mode search on blocks the wet pass
  // searches again. 1: NEARMV and NEWMV only. 2: also no intra, unless the
  // enclosing block chose intra.
  int dry_pass_lite_below_trust;

  // Controls two-pass superblock partition search on intra-only/key frames:
  // TWO_PASS_PART_OFF (0), TWO_PASS_PART_CONSERVATIVE (1), or
  // TWO_PASS_PART_FAST (2).
  int intra_two_pass_partition_search;

  // Maximum 8-bit-equivalent base qindex at which
  // intra_two_pass_partition_search is applied. The dry pass loses more at
  // high qindex, where larger blocks win on tools the dry pass skips.
  int intra_two_pass_max_qindex;

  // Prunes rect partition with ml model

  // End partition search if the grandparent, parent, and current block all
  // failed PARTITION_NONE
  int end_part_search_after_consec_failures;

  // The ext_recur_depth_level sets recursion depth allowed for ext partitions:
  // If set to 0, recursion depth is set to INT_MAX.
  // If set to 1, recursion depth is set 2 if block area > 1024 else it is set
  // to INT_MAX. If set to 2, recursion depth is set to 1.
  int ext_recur_depth_level;

  // Reduce the recursion depth for uneven 4way partitions based on block size
  int uneven_4way_recur_depth_level;

  // Prune rectangular partitions and redundant half-splits at square-split-
  // eligible block sizes (256x256 and 128x128) based on PARTITION_SPLIT child
  // depths and PARTITION_NONE vs PARTITION_SPLIT RD comparison.
  // 0: disabled
  // 1: prune HORZ and VERT only when min_depth > 4 (default for >= 720p)
  // 2: conservative directional half-pair depth (1080p and above, at speed 3,
  //    at speed 4 below 2160p, and at speed 2 on the frames the faster pass
  //    selects)
  // 3: moderate directional half-pair depth (1080p and above, speed 5 and
  //    higher)
  int prune_rect_with_split_depth;

  // Two-pass search: when the dry pass settles a 256x256 superblock as a
  // NEARMV block without residual and the previous frame coded it whole too,
  // the wet pass re-evaluates only NEARMV on that block.
  int wet_static_256_nearmv_only;

  // prune inter mode in binary partitions based on none part
  int prune_inter_modes_by_none_part;

  // Search horizontal and vertical split before PARTITION_NONE if the neighbor
  // blocks are much smaller than the current block size.
  int adaptive_partition_search_order;

  // Prune h partition types if their resulting boundary does not agree with
  // the current best partition's boundary after searching NONE, HORZ, and VERT.
  // 0: disabled
  // 1: keep HORZ_3/VERT_3 if 1/4, 3/4, or center 1/2 orthogonal boundary aligns
  // 2: keep HORZ_3/VERT_3 only if 1/4 or 3/4 boundary aligns
  int prune_part_h_with_partition_boundary;

  // Early terminate H partition search after evaluating each subblock if
  // the partial cumulative RD cost already exceeds a subblock-dependent
  // fraction of the best RD cost found so far.
  int ext_part_h_subblock_rd_early_term;

  // Controls the early termination fast method for inter-SDP (search of intra
  // region partitioning in inter frames).
  // 0: Use the original fast method that early-terminates inter-SDP when more
  //    than 70% of the coded blocks under this region are inter coded.
  // 1: Use the optimized fast method that additionally requires at least one
  //    intra coded block, prunes when inter ratio exceeds 50%, and early skips
  //    when current best partitioning is PARTITION_NONE.
  int inter_sdp_fast_method_level;
  // Prune partition types if they don't align with neighbor block boundaries.
  int prune_part_with_neighbor_boundaries;
  // In inter frames, skip the search of a block that was already searched
  // in the current superblock pass from a different parent partition (same
  // position, size and region type), if the earlier search shows that the
  // block cannot fit in the rd budget of the current search: the best rd
  // cost that it found, or the rd budget under which it found no valid
  // partition, is not smaller than the current rd budget.
  int skip_revisit_by_rd_bound;
#if CONFIG_ML_PART_SPLIT
  int prune_split_with_ml;
  int prune_split_ml_level;
  int prune_split_ml_level_inter;
  int prune_none_with_ml;
  int remove_qp_restriction_with_ml;
#endif  // CONFIG_ML_PART_SPLIT

  // Prune rectangular partition search using an MLP that predicts the
  // winning partition type (NONE/HORZ/VERT/SPLIT) from block features.
  int partition_pruning_with_mlp;

  // Unified SMS pre-screener: MLP trained on SMS motion-search
  // features. 0=off, 1=on.
  int sms_unified_prune_horz;
  int sms_unified_prune_vert;

  // Logit margin (winner logit - best non-NONE logit) required to prune rect
  // partitions when the MLP predicts NONE.
  float partition_pruning_with_mlp_none_thresh;

  bool disable_ext_partitions;
  bool disable_uneven_4way_partitions;
  bool disable_extended_sdp;

  // Prune rectangular and extended partitions based on structure orientation
  // of the source signal.
  // 0: disabled
  // 1: standard (size-graded anisotropy with GOP temporal layer protection)
  // 2: unblunted (prunes across all GOP temporal layers); read by
  //    prune_partitions_by_structure_orientation() but not selected by any
  //    speed
  int prune_by_struct_orient;

  // Learned early termination after PARTITION_NONE (and PARTITION_SPLIT at
  // 128x128 / 256x256): an MLP trained on the AV2 partition tree predicts the
  // probability that any later partition type (HORZ/VERT, late NONE, extended
  // types) improves the node. The remaining search is skipped when that
  // probability, in units of 1/1000, is below this threshold. 0: disabled.
  int ml_post_none_early_term_thresh;

  // Quadrant-pair RD estimate in rectangular_partition_search(): before a
  // rectangular half of a square block tests its perpendicular split into two
  // square quadrants, estimate the RD cost of that split from the same
  // quadrants as evaluated by an earlier trial of the square block
  // and skip the split if the estimate cannot beat the best RD cost.
  // Intra frames always use safety margins.
  // 0: off.
  // 1: the second half of the square block keeps a safety margin of 1/128 in
  //    inter frames.
  // 2: no margin in inter frames.
  int prune_rect_split_by_rd;
} PARTITION_SPEED_FEATURES;

// True when the two-pass superblock partition search runs at all.
static INLINE bool av2_two_pass_part_enabled(
    const PARTITION_SPEED_FEATURES *part_sf) {
  return part_sf->two_pass_partition_search != TWO_PASS_PART_OFF;
}

// True when the two-pass search runs in its faster regime: a reduced-tool dry
// pass, a wet pass that re-searches unsplit blocks, and a narrowed mode pool on
// reused shapes.
static INLINE bool av2_two_pass_part_is_fast(
    const PARTITION_SPEED_FEATURES *part_sf) {
  return part_sf->two_pass_partition_search >= TWO_PASS_PART_FAST;
}

typedef struct MV_SPEED_FEATURES {
  // Motion search method (Diamond, NSTEP, Hex, Big Diamond, etc).
  SEARCH_METHODS search_method;

  // Enable the use of faster, less accurate mv search method on bsize >=
  // BLOCK_32X32.
  // TODO(chiyotsai@google.com): Take the clip's resolution and mv activity into
  // account.
  int use_bsize_dependent_search_method;

  // If this is set to 1, we limit the motion search range to 2 times the
  // largest motion vector found in the last frame.
  int auto_mv_step_size;

  // Subpel_search_method can only be subpel_tree which does a subpixel
  // logarithmic search that keeps stepping at 1/2 pixel units until
  // you stop getting a gain, and then goes on to 1/4 and repeats
  // the same process. Along the way it skips many diagonals.
  SUBPEL_SEARCH_METHODS subpel_search_method;

  // Maximum number of steps in logarithmic subpel search before giving up.
  int subpel_iters_per_step;

  // When to stop subpel search.
  SUBPEL_FORCE_STOP subpel_force_stop;

  // When to stop subpel search in simple motion search.
  SUBPEL_FORCE_STOP simple_motion_subpel_force_stop;

  // The type of interpolation filter used in motion search.
  SUBPEL_SEARCH_TYPE subpel_search_type;

  // Threshold for allowing exhaustive motion search.
  int exhaustive_searches_thresh;

  // Pattern to be used for any exhaustive mesh searches (except intraBC ME).
  MESH_PATTERN mesh_patterns[MAX_MESH_STEP];

  // Pattern to be used for exhaustive mesh searches of intraBC ME.
  MESH_PATTERN intrabc_mesh_patterns[MAX_MESH_STEP];

  // Reduce single motion search range based on MV result of prior ref_mv_idx.
  int reduce_search_range;

  // When set, skip the second-best full-pel candidate's subpel refinement in
  // the single-ref NEWMV search.
  int skip_second_best_subpel;

  // Predictively reuse single-ref NEWMV results across the DRL.
  //   0: off
  //   1: reuse when reference MVs are within one full pel.
  int predict_repeated_newmv;

  // Cap the DRL depth that runs a fresh single-ref NEWMV motion search;
  // beyond the cap, reuse the nearest searched result.
  //   0: off (no cap).
  //   K: search ref_mv_idx 0..K-1, reuse for ref_mv_idx >= K.
  int newmv_drl_search_limit;

  // Prune mesh search.
  int prune_mesh_search;

  // Use the rd cost around the best FULLPEL_MV to speed up subpel search
  int use_fullpel_costlist;

  // Accurate full pixel motion search based on TPL stats.
  int full_pixel_search_level;

  // Whether to downsample the rows in sad calculation during motion search.
  // This is only active when there are at least 16 rows.
  int use_downsampled_sad;

  // Method to use for refining WARP_CAUSAL motion vectors
  WARP_SEARCH_METHOD warp_search_method;

  // Method to use for refining WARP_CAUSAL motion vectors on secondary
  // reference frames during coarse inter-mode search
  WARP_SEARCH_METHOD warp_search_method_sec_ref;

  // Maximum number of iterations in WARP_CAUSAL refinement search
  int warp_search_iters;

  // Early-terminate warp MV refinement when the RD improvement over the
  // previous iteration is less than ~5%.
  // For speeds 1 and 2, enabled for frames with pyramid_level >= 3.
  // For speed 3, enabled for every frame that is not boosted.
  // For speed >= 4, enabled for all frames.
  bool warp_mv_refine_early_term;

  // Use faster motion search settings for partition blocks with at least one
  // dimension that's >= 256
  int fast_motion_estimation_on_block_256;

  // Use fast motion vector search algorithms for allowed mv precisions.
  // Subpel mvs can use diamond search. Full pel mvs can use existing
  // fast search algorithms if they are called through
  // av2_single_motion_search() function
  int fast_mv_search;
} MV_SPEED_FEATURES;

/*!\cond */
// Staged inter candidate funnel. Each gate compares a cheap luma model RD with
// the best one seen so far and skips a costly stage when the candidate is more
// than the given percentage worse. 0 / false disables a gate. No gate prunes
// an anchor candidate: a NEAREST-like mode with DRL index 0, or a candidate
// that motion_mode_is_prune_exempt() keeps (top-ranked refs, first DRL index,
// default side info). Lossless blocks are not gated. The fields are listed in
// the order the gates run for a candidate.
typedef struct INTER_CAND_FUNNEL {
  // Skip the COMPOUND_AVERAGE luma transform RD estimate when its model RD,
  // with the full candidate rate, is this many percent above the block's best.
  // Without that estimate the whole compound candidate is dropped, as with
  // txfm_rd_gate_level. Also applies in the dry pass.
  int comp_avg_model_rd_pct;
  // Keep the default interpolation filter, without the switchable search, when
  // the default-filter model RD plus the mode rate is this many percent above
  // the block's best. The result is still saved in the filter stats. The dry
  // pass keeps the default filter anyway, so this never runs there.
  int interp_filter_model_rd_pct;
  // Drop the candidate after the interpolation filter search, before the
  // chroma prediction, motion mode search and transform search, when it is
  // this many percent above the block's best. Not with dry-pass shortcuts.
  int cand_model_rd_pct;
  // Skip the transform search of a motion mode trial whose model RD is this
  // many percent above the best one of the motion mode prune pool (the
  // block's best when share_motion_mode_prune_pool is on), after the
  // count-based top-K. Not with dry-pass shortcuts.
  int motion_mode_model_rd_pct;
  // Within one handle_inter_mode() (mode, refs) group, run the transform
  // search of a motion mode trial only if its model RD improves on the
  // group's best transform-searched trial. Not with dry-pass shortcuts.
  bool group_gate;
} INTER_CAND_FUNNEL;
/*!\endcond */

typedef struct INTER_MODE_SPEED_FEATURES {
  // 2-pass inter mode model estimation where the preliminary pass skips
  // transform search and uses a model to estimate rd, while the final pass
  // computes the full transform search. Two types of models are supported:
  // 0: not used
  // 1: used with online dynamic rd model
  // 2: used with static rd model
  int inter_mode_rd_model_estimation;

  // Bypass transform search based on skip rd
  int txfm_rd_gate_level;

  // This variable is used to cap the maximum number of times we skip testing a
  // mode to be evaluated. A high value means we will be faster.
  int adaptive_rd_thresh;

  // Aggressively prune inter modes when best mode is skippable.
  int prune_inter_modes_if_skippable;
  // Enable six param warp in winner mode
  int enable_six_param_warp_in_winner_mode;

  // Enable six parameter warp in winner mode only for frames above a pyramid
  // level threshold, which falls as the speed rises: level 3 from speed 2,
  // level 2 from speed 5, and from speed 6 every non-boosted frame (boosted
  // frames keep level 2). At speed 7 it is on for all frames.
  int enable_six_param_warp_in_winner_mode_by_tid;

  // Disable the 4 parameter warp delta refinement during initial mode search
  // and enable the same during motion mode evaluation for winner candidates.
  // For speed 3, enabled for frames with pyramid_level >= 4.
  // For speed >= 4, enabled for all frames.
  int enable_four_param_warp_in_winner_mode;

  // Disable the interintra motion mode evaluation during initial mode search
  // and enable the same during motion mode evaluation for winner candidates.
  // Enabled for speed >= 1.
  int enable_interintra_in_winner_mode;

  // Drop less likely to be picked reference frames in the RD search.
  // Has five levels for now: 0, 1, 2, 3 and 4, where higher levels prune more
  // aggressively than lower ones. (0 means no pruning).
  int selective_ref_frame;

  // Enable fast warp delta search for 4 param and 6 param models
  int fast_warp_delta_decoupled_search;

  // Early terminate warp delta refinement when RD cost improvements diminish.
  bool early_term_warp_delta_refine;

  // When 1, prune single-ref NEWMV / WARP_NEWMV for a given ref frame
  // when the best RD seen so far for that ref (taken from a prior mode
  // such as NEARMV, NEWMV[amvd=0], or WARPMV) is far from the best RD
  // across all refs. 0 disables this pruning. Enabled at speed >= 3.
  int prune_newmv_modes_using_prior_rd;

  // When 1, the top_motion_mode_model_rd[] pool used by
  // prune_motion_mode() is shared across all prediction modes for the
  // block (more aggressive pruning, faster, slight coding loss). When 0,
  // each prediction mode keeps its own pool (slower, no coding loss).
  // Enabled at speed >= 3.
  int share_motion_mode_prune_pool;

  // Number of candidates in the motion mode prune pool that get a full
  // transform search when the block searches the full mode pool (not in the
  // dry pass, and not in a wet pass that reuses the dry-pass partition).
  // 0 means TOP_MOTION_MODE_MODEL_COUNT.
  int full_pool_inter_mode_prune_top;

  // Number of candidates in the motion mode prune pool that get a full
  // transform search in the fast two-pass dry pass. 0 uses the default (2).
  int dry_pass_inter_mode_prune_top;

  // Number of candidates in the motion mode prune pool that get a full
  // transform search in the fast two-pass wet pass when reusing the dry-pass
  // partition. 0 uses the default (4).
  int wet_pass_inter_mode_prune_top;

  // Prune reference frames.
  // 0 implies no pruning
  // 1 implies prune for extended partition
  // 2 implies prune horiz, vert and extended partition
  // 3: prune for all sub-blocks (< sb_size) based on superblock mask gated
  //    by best_mode_skippable
  int prune_ref_frames;

  // Skip reference MV setup (setup_buffer_ref_mvs_inter and compound
  // av2_find_mv_refs) and WARPMV evaluation for reference frames pruned by
  // skip_ref_frame_mask.
  bool prune_ref_setup_and_warpmv;

  // Propagate filtered parent picked_ref_frames_mask to rectangular sub-blocks
  // when has_searched_rect_subblock() is false:
  // 0: No pruning
  // 1: Prune for bsize > BLOCK_LARGEST (requiring >= 1 single reference)
  // 2: Level 1 + prune for 1:2 rectangular blocks (requiring >= 2 single
  //    references)
  int prune_subblock_ref_frames;

  // When set to N>0, this flag limits the maximum number of compound
  // reference frame combinations evaluated in the RD search. For all compound
  // modes, same reference compound is restricted to (0,0). For non-NEAR_NEARMV
  // and non-NEAR_NEARMV_OPTFLOW modes, the evaluation is limited to top N
  // compound reference combinations in priority order.
  int reduce_comp_refs;

  // Reduce max DRL reference MVs signaled for frames at a higher pyramid level
  // 0: default (DEF_MAX_DRL_REFMVS - 1)
  // 1: reduce by 1 (DEF_MAX_DRL_REFMVS - 2)
  int reduce_max_drl_refmvs;
  // Number of top MV precisions searched in the dry pass (0: default, 3).
  // Dry pass: top-1 MV precision on non-boosted frames at pyramid level >= 2.
  int dry_pass_mv_prec_from_top;

  // Max reference MV candidates per reference searched in the dry pass
  // (0: default, 2).
  int dry_pass_ref_mv_set_cap;

  // Leave skip mode to the wet pass: the dry pass of the two-pass partition
  // search does not run rd_pick_skip_mode().
  bool disable_skip_mode_in_dry_pass;

  // Prune reference frames for ALTREF
  int alt_ref_search_fp;

  // Disable switchable subblock refine MV at the block level
  int disable_switchable_refinemv;

  // flag to skip NEWMV mode in drl if the motion search result is the same
  int skip_repeated_newmv;

  // Flag to skip the evaluation of intrabc mode in inter frame:
  // 0: Do not skip
  // 1: Skip intrabc evaluation in inter frame completely
  // 2: Skip intrabc evaluation in inter frame unless block size <= 16x16
  //    and block source_variance is above threshold.
  int skip_eval_intrabc_in_inter_frame;

  // flag to early terminate jmvd scaling factors
  int early_terminate_jmvd_scale_factor;

  // Skip the current ref_mv in NEW_MV mode if we have already encountered
  // another ref_mv in the drl such that:
  //  1. The other drl has the same fullpel_mv during the SIMPLE_TRANSLATION
  //     search process as the current fullpel_mv.
  //  2. The rate needed to encode the current fullpel_mv is larger than that
  //     for the other ref_mv.
  int skip_repeated_full_newmv;

  // This speed feature checks duplicate ref MVs among NEARMV and GLOBALMV and
  // skips GLOBALMV if a duplicate is found
  // TODO(any): Instead of skipping repeated ref mv, use the recalculated
  // rd-cost based on mode rate and skip the mode evaluation
  int skip_repeated_ref_mv;

  // Flag used to control the ref_best_rd based gating for chroma
  int perform_best_rd_based_gating_for_chroma;

  // Reuse the inter_intra_mode search result for other single ref modes
  int reuse_inter_intra_mode;

  // prune wedge and compound segment approximate rd evaluation based on
  // compound average modeled rd
  int prune_comp_type_by_model_rd;

  // prune wedge and compound segment approximate rd evaluation based on
  // compound average rd/ref_best_rd
  int prune_comp_type_by_comp_avg;

  // Skip some ref frames in compound motion search by single motion search
  // result. Has three levels for now: 0 referring to no skipping, and 1 - 3
  // increasing aggressiveness of skipping in order.
  // Note: The search order might affect the result. It assumes that the single
  // reference modes are searched before compound modes. It is better to search
  // same single inter mode as a group.
  int prune_comp_search_by_single_result;

  // If 1 we iterate finding a best reference for 2 ref frames together - via
  // a log search that iterates 4 times (check around mv for last for best
  // error of combined predictor then check around mv for alt). If 0 we
  // we just use the best motion vector found for each frame by itself.
  BLOCK_SIZE comp_inter_joint_search_thresh;

  // Instead of performing a full MV search, do a simple translation first
  // and only perform a full MV search on the motion vectors that performed
  // well.
  int prune_mode_search_simple_translation;

  // Only search compound modes with at least one "good" reference frame.
  // A reference frame is good if, after looking at its performance among
  // the single reference modes, it is one of the two best performers.
  int prune_compound_using_single_ref;

  // skip amvd for new near and near new modes for both regular
  // and opfl modes by tid
  int skip_amvd_new_near_near_new_modes;

  // Skip the NEW_NEARMV and NEAR_NEWMV modes in the inter-mode search.
  int skip_near_new_mv_modes;

  // Top-ref0 / top-ref1 cutoffs used inside the prune_compound_using_single_ref
  // pruning. Compound pairs with refs[0] <
  // skip_compound_prune_top_refs_num_ref0 AND refs[1] <
  // skip_compound_prune_top_refs_num_ref1 are exempt from the single-ref-cutoff
  // pruning. Enabled at speed >= 1.
  // TODO (Yeqing Wu): need to be tuned for speed > 2.
  int skip_compound_prune_top_refs_num_ref0;
  int skip_compound_prune_top_refs_num_ref1;

  // Skip refinemv_loop == 1 for ref-pairs other than (0, 1). Enabled at
  // speed >= 1.
  int prune_refinemv_by_ref_idx;

  // Skip INTERINTRA motion mode when ref_frame[0] > 1. Enabled at
  // speed >= 1.
  int prune_interintra_by_ref_idx;

  // Disable INTERINTRA motion mode and warp interintra search.
  bool disable_interintra;

  // Skip WARP_DELTA motion mode by reference index: level 1 skips it when
  // ref_frame[0] > 2, level 2 when ref_frame[0] > 1. Level 1 from speed 3,
  // level 2 from speed 5.
  int prune_warp_delta_by_ref_idx;

  // Two-stage pruning of WARP_DELTA sub-modes in motion_mode_rd():
  // - WARPMV: evaluates warpmv_with_mvd_flag == 0 first across warp_ref_idx
  //   and gates warpmv_with_mvd_flag == 1 using Stage-1 RD/skip_txfm,
  //   translational MVD improvement, and pyramid level.
  // - WARP_NEWMV: evaluates warp_precision_idx == 0 first and gates
  //   warp_precision_idx == 1 and warp_ref_idx >= 2.
  // 0: off; 1..4: increasing pruning aggressiveness.
  int prune_warp_delta_modes;

  // Skip WARP_EXTEND motion mode when the luma SSE of its unrefined warped
  // prediction exceeds this percentage of the luma SSE of the translational
  // prediction at the same MV. 0: off. 60 at speed 6 (0 there on screen
  // content) and 80 at speed 7.
  int prune_warp_extend_sse_pct;

  // Skip extended compound mode when ref frame corresponding to NEWMV does not
  // have NEWMV as single mode winner.
  // 0 : no pruning
  // 1 : prune extended compound mode (less aggressiveness)
  // 2 : prune extended compound mode (high aggressiveness)
  int prune_comp_using_best_single_mode_ref;

  // Based on previous ref_mv_idx search result, prune the following search.
  int prune_ref_mv_idx_search;

  // The ref_mv_idx pre-screening mask (ref_mv_idx_to_search()) is computed
  // lazily for each MV precision that is actually evaluated. When this flag is
  // set, the mask uses the best RD found so far in handle_inter_mode() (i.e.
  // updated by the previously evaluated MV precisions) instead of the RD
  // threshold at the entry of handle_inter_mode().
  bool ref_mv_idx_mask_use_best_rd;

  // Prune/gate motion mode evaluation based on token based rd
  // during transform search for inter blocks
  // Values are 0 (not used) , 1 - 3 with progressively increasing
  // aggressiveness
  int prune_motion_mode_level;

  // Prune the MVD sign derivation parity adjustment search. The adjusted MV
  // is only needed for the candidate that is finally coded, so the search is
  // skipped for candidates that cannot win.
  // 0 : no pruning
  // 1 : do not adjust the MV in the dry pass of the two-pass partition search
  // 2 : level 1, and skip the adjustment of candidates whose model rd is far
  //     from the best motion mode model rds seen so far
  int mvd_sign_derive_prune_level;

  // Prune warped motion search using previous frame stats.
  int prune_warped_prob_thresh;

  // Prune warpmv with mvd search using previous frame stats.
  int prune_warpmv_prob_thresh;

  // Skip the WARPMV and WARP_NEWMV inter modes in the partition search dry
  // pass (the wet pass is unchanged) on frames at pyramid level >= this value.
  // 0: off
  int dry_pass_skip_warp_min_pyr_level;

  // Prune TIP_FRAME evaluation in the partition search dry pass (the wet pass
  // is unchanged):
  // 0: off (search both NEARMV and NEWMV on TIP_FRAME at all block sizes)
  // 1: skip NEWMV on TIP_FRAME (keep NEARMV on TIP_FRAME at all block sizes)
  int dry_pass_prune_tip;

  // Only enable wedge search if the variance is above this threshold.
  unsigned int disable_wedge_search_var_thresh;

  // Select each inter-inter wedge mask's lower-SSE polarity directly via an
  // exact algebraic identity on the squared-residual differences, rather than
  // evaluating blended SSE for both signs (differs from exhaustive two-sign
  // search only in fixed-point right-shift rounding to fit 16-bit SIMD lanes).
  int fast_wedge_sign_estimate;

  // Whether to prune wedge search based on predictor difference
  int prune_wedge_pred_diff_based;

  // Skip wedge search when the lowest possible wedge prediction mode error is
  // comparable to the best single prediction error. 0 disables the gate.
  // Estimate of upper bound on wedge gain: (sse_better - sse_ideal) /
  // sse_better, where sse_better = min(sse(e0), sse(e1)) is the error of the
  // best single predictor and sse_ideal = sse(min(|e0|, |e1|)) is the error of
  // the best per-pixel choice. If sse_ideal is already near sse_better then
  // further improvement may not be possible from wedge mode.
  int wedge_error_bound_thresh;

  // Skip the interinter wedge search when even the best wedge mask is distant
  // from sse_ideal. 0 disables the gate.
  int wedge_mask_thresh;

  // The number of candidates to be evaluated in interinter wedge compound mode.
  // 0 evaluates every mask.
  int wedge_num_candidates;

  // Enable/disable ME for interinter wedge search.
  int disable_interinter_wedge_newmv_search;

  // Disable interinter_wedge
  int disable_interinter_wedge;

  // Disable one-sided compound at the speed >= 6 preset.
  bool disable_onesided_comp;

  // Enable skip mode in wet pass for low delay configuration
  bool enable_skip_mode_wet_pass_ld;

  // Whether to override and disable sb level coeff cost updates, if
  // cpi->oxcf.cost_upd_freq.coeff = COST_UPD_SB (i.e. set at SB level)
  int disable_sb_level_coeff_cost_upd;

  // Whether to override and disable sb level mv cost updates, if
  // cpi->oxcf.cost_upd_freq.coeff = COST_UPD_SB (i.e. set at SB level)
  int disable_sb_level_mv_cost_upd;

  // Prune inter modes based on tpl stats
  // 0 : no pruning
  // 1 - 3 indicate increasing aggressiveness in order.
  int prune_inter_modes_based_on_tpl;

  // Model based breakout after interpolation filter search
  // 0: no breakout
  // 1: use model based rd breakout
  int model_based_post_interp_filter_breakout;

  // skip temporary predictions for opfl modes
  int skip_temporary_pred_for_opfl;
  // Prune OPFL modes in the inter mode search.
  // 0: off.
  // 1: skip all OPFL modes when one reference is more than twice as far
  //    from the current frame as the other.
  // 2: level 1, and also skip NEAR_NEWMV_OPTFLOW, NEW_NEARMV_OPTFLOW and
  //    JOINT_NEWMV_OPTFLOW (rarely chosen at high speeds).
  // 3: skip all OPFL modes.
  int prune_opfl;
  // Enable warp inter intra in winner mode.
  int enable_warp_inter_intra_in_winner;
  // Prune the CWP weight search.
  // 0: search the top 2 weights (ranked by the masked-compound model RD cost)
  //    for every candidate.
  // 1: search only the top weight, and no CWP weights (CWP_EQUAL only) for
  //    JOINT_NEWMV modes or for candidates with a non-zero ref_mv_idx.
  int prune_cwp_search;

  // Enable/disable masked compound.
  int disable_masked_comp;

  // flag to skip inter mode evaluation based on rate cost.
  int skip_mode_eval_based_on_rate_cost;

  // Under ERP, determines whether to reuse partition mode and prediction mode
  // if a block with the same (mi_row, mi_col, bsize) is visited more than one
  // by the encoder.
  int reuse_erp_mode_flag;

  // When set, enable enhanced inter mode cache reuse logic in
  // skip_inter_mode_with_cached_mode(). It allows additional cache hits based
  // on matching reference frames against single-ref/compound cached modes,
  // which can avoid skipping useful inter modes during cache-based pruning.
  // 0: original cache reuse logic.
  // 1: enhanced cache reuse logic (more modes are searched).
  int enable_enhanced_inter_mode_cache_reuse;

  // Prune AMVD evaluation for NEWMV and compound NEWMV modes:
  // 0: off
  // 1: on frames at pyramid_level >= 4, skip AMVD for NEWMV, NEW_NEWMV, and
  //    NEW_NEWMV_OPTFLOW when the current best mode is not the same mode
  // 2: level 1, plus skip compound AMVD unless both references have index < 2,
  //    at least one reference matches the current best mode, and the single-ref
  //    NEWMV MVD is nonzero; also skip single-ref NEWMV AMVD for ref index >= 2
  //    at pyramid_level >= 2 when the current best mode is not NEWMV, and reuse
  //    single-ref NEWMV for non-AMVD NEAR_NEWMV / NEW_NEARMV evaluation
  int prune_amvd_newmv;

  // Prune AMVD at speed >= 7: disables compound mode AMVD search entirely and
  // disables all AMVD for pyramid level >= 3 (non-reference B-frames).
  bool prune_amvd;

  // Prune further evaluation of compound mode using estimated RD Cost of best
  // compound type chosen.
  int prune_comp_mode_eval_using_est_rd;

  // Prune the evaluation of ref_mv_idx > 0 for WARP_NEWMV modes based on RD
  // Cost of ref_mv_idx = 0 and best mode so far.
  bool prune_warp_newmv_ref_mv_idx;
  // Histogram based frame level on/off decision for BAWP
  // 0: no frame level on/off decision
  // 1: enable histogram based frame level on/off
  int enable_fast_bawp;

  // GOP-level BAWP pruning: turn the frame-level BAWP flag off on frames at
  // pyramid level >= 3 when, on the GOP's level-1 and level-2 frames, BAWP
  // covered on average at most half of the BAWP-eligible area.
  // 0: off
  // 1: on
  int prune_bawp_by_gop_usage;

  // Disable BAWP by sequence level flag.
  // 0: off
  // 1: on
  int disable_bawp;

  // Disable frame-level BAWP on non-boosted frames.
  // 0: off
  // 1: on
  int disable_bawp_non_boosted;

  // Limit the maximum number of reference MVs searched based on block area for
  // larger blocks (32x64 / 64x32 / 64x64 and above). Not applied on boosted
  // frames (key/golden/arf).
  // 0: off
  // 1: cap ref_set[0] for single-DRL compound prediction modes
  // 2: cap ref_set[] for all inter modes (single-ref, single-DRL compound,
  //    and dual-DRL compound)
  int limit_max_ref_mv_idx_lvl;

  // Prune the DRL candidates in ref_mv_idx_to_search(). Modes without NEARMV
  // search the lowest-index candidate in the dry pass and the two lowest-index
  // candidates in the wet pass. NEARMV modes on blocks larger than 64 pixels
  // without scaled references search the candidate with the lowest valid
  // simple translation RD cost, or the lowest-index one when none is valid.
  int prune_drl_candidates;

  // Maximum number of ref_mv_idx candidates searched for single-reference
  // modes (excluding WARPMV) in the full (non-dry) pass. 0: no cap.
  int limit_single_ref_mv_idx;

  // Skip WARP_NEWMV when no single_newmv candidate is available instead of
  // running a full motion search.
  int reuse_mv_for_warp_newmv;

  // Skip the AMVD (use_amvd = 1) loop iteration in the partition-search dry
  // pass. Evaluated only when apply_dry_pass_shortcuts is also true.
  // Both conditions must hold for the skip to take effect (see
  // get_num_amvd_modes()). Enabled for speed >= 4.
  bool skip_amvd_search_in_dry_pass;

  // Learned budget for the inter mode candidates of the full-tool search.
  // Before each (prediction mode, reference frame pair) candidate, a small
  // MLP predicts the chance that the candidate wins the block; the candidate
  // is skipped when the chance is below a threshold. The gate acts only after
  // the block has a valid mode.
  // 0: off.
  // 1: never skips single-reference NEWMV.
  // 2-5: thresholds from low to high (more candidates skipped).
  int inter_cand_gate_level;
  // Staged inter candidate funnel, see INTER_CAND_FUNNEL. Off by default.
  INTER_CAND_FUNNEL inter_cand_funnel;

  /*!
   * Turn off TIP in the sequence header.
   */
  int disable_tip;
} INTER_MODE_SPEED_FEATURES;

typedef struct INTERP_FILTER_SPEED_FEATURES {
  // Save results of av2_interpolation_filter_search for a block
  // Check mv and ref_frames before search, if they are very close with previous
  // saved results, filter search can be skipped.
  int use_interp_filter;

  // Skip model RD evaluation of chroma planes during interpolation filter
  // search. Enabled for speed >= 1.
  int skip_model_rd_uv;

  // Use a fixed EIGHTTAP_REGULAR frame interpolation filter instead of
  // SWITCHABLE per-block filter search.
  bool disable_switchable_interp_filter;
} INTERP_FILTER_SPEED_FEATURES;

typedef struct INTRA_MODE_SPEED_FEATURES {
  // Controls skipping intra mode evaluation in inter frames:
  // 0: No skipping.
  // 1: Break out of the intra mode loop when RD exceeds 1.5x best RD (and in
  //    REALTIME mode, skip pre-loop on transform-skip with low distortion).
  // 2: In GOOD mode, also skip intra modes pre-loop and return early when no
  //    neighbor uses intra prediction and the inter winner is optical flow,
  //    NEAR_NEARMV, or transform-skip without NEWMV or warped motion; in
  //    REALTIME mode, skip pre-loop on transform-skip.
  // 3: In GOOD mode, extend level 2 to allow any transform-skip inter winner
  //    when no neighbor uses intra prediction.
  // 4: In GOOD mode, extend level 3 to skip on any transform-skip inter winner
  //    regardless of neighbor modes.
  // 5: In GOOD mode, in addition to the features at level 4, early terminate
  //    intra mode search when the best intra rd cost for the FIRST_MODE_COUNT
  //    modes is larger than the inter cost by 5%.
  int skip_intra_in_interframe;

  // variance threshold for intra mode gating when inter turned out to be skip
  // in inter frame prediction
  unsigned int src_var_thresh_intra_skip;

  // Prune intra mode candidates based on source block histogram of gradient.
  int intra_pruning_with_hog;

  // TODO(anyone): tune intra_pruning_with_hog_thresh for various speeds.
  float intra_pruning_with_hog_thresh;

  // Prune intra mode candidates using an MLP trained on source pixels and
  // neighbor context. Enabled at speed >= 1.
  int intra_pruning_with_mlp;

  // Enable/disable smooth intra modes.
  int disable_smooth_intra;

  // prune palette search
  // 0: No pruning
  // 1: Perform coarse search to prune the palette colors. For winner colors,
  // neighbors are also evaluated using a finer search.
  // 2: Perform 2 way palette search from max colors to min colors (and min
  // colors to remaining colors) and terminate the search if current number of
  // palette colors is not the winner.
  int prune_palette_search_level;
  // Disable palette for speed >= 6 preset when it is not screen content.
  bool disable_palette;
  // Frame-level luma palette search gate computed in
  // av2_set_speed_features_qindex_dependent().
  bool allow_palette_luma;
  // Reuse chroma mode rate and distortion info during intra modes evaluation
  // in inter frames.
  // False: No reuse
  // True: Reuse UV mode RD info.
  bool reuse_uv_mode_rd_info;

  // Rank the chroma intra modes (CFL, MHCCP and the UV mode list) without the
  // cross-chroma-component transform (CCTX) search, i.e. with CCTX_NONE for all
  // transform blocks, then re-evaluate only the winning mode with the CCTX
  // search. Not applied when the CCTX search is already skipped (dry pass),
  // when CCTX is not allowed, or for lossless blocks.
  // False: Full CCTX search for every chroma mode candidate
  // True: CCTX search only for the winning chroma mode
  bool uv_mode_rank_skip_cctx;

  // The chroma search of the intra candidates in inter frames, called once per
  // luma candidate in av2_handle_intra_mode().
  // uv_search_luma_bound: skip a candidate's chroma search when its luma RD
  // alone exceeds the best RD of the block.
  bool uv_search_luma_bound;
  // uv_search_rd_bound_alpha16: if > 0, also skip a later candidate's chroma
  // search when its luma RD plus uv_search_rd_bound_alpha16 / 16 of the
  // smallest chroma RD of the earlier chroma searches in the same DPCM / FSC
  // loop exceeds the best RD.
  int uv_search_rd_bound_alpha16;
  // reuse_uv_cfl_search: the later chroma searches of a block reuse the
  // explicit CfL alpha of its first search (1), and also its best MHCCP
  // direction (2). 0: off. The values are kept in ModeRDInfoUV, so this acts
  // only with reuse_uv_mode_rd_info.
  int reuse_uv_cfl_search;

  // Use model RD cost of DIP modes to build top N model RD cost table for
  // better pruning. This logic is applied to mixed inter intra regions.
  // False: Do not use model RD cost of DIP modes
  // True: Use model RD cost of DIP modes
  bool include_dip_for_top_n_model_rd_pruning;

  bool skip_intra_dip_search;

  // Number of top intra mode candidates to keep during model RD pruning.
  int intra_mode_prune_top;

  // Number of top intra mode candidates to keep during model RD pruning on
  // inter frames in the fast two-pass wet pass when reusing the dry-pass
  // partition. 0 uses the default (2).
  int wet_pass_intra_mode_prune_top;

  // Number of IntraBC block vector candidates (one per search region and
  // direction) that get a transform RD evaluation, taken in order of their
  // block vector search cost. The block vector search itself still covers
  // every region and direction.
  // -1: Evaluate all candidates
  int intrabc_max_rd_cands;

  // Skip the quarter-pel RD evaluation of a new IntraBC block vector at an
  // integer position. Its 1-pel evaluation, which refines around the same
  // position, still runs.
  bool intrabc_skip_int_qtr_rd;

  // On a block that the partition search revisits in the same superblock pass,
  // restrict the search to the cached intra mode of the block and DC
  // prediction, and skip the FSC, MRL, palette, DIP and IntraBC searches
  // that the cached mode does not use.
  // False: Full intra search on revisited blocks.
  // True: Restricted intra search on revisited blocks.
  bool reuse_intra_mode_cache_on_revisit;
} INTRA_MODE_SPEED_FEATURES;

typedef struct TX_SPEED_FEATURES {
  TX_TYPE_SEARCH tx_type_search;

  // Transform size search method:
  // - USE_FULL_RD: Search transform partitions using the full allowed
  //   transform-type set (TX_MODE_SELECT).
  // - USE_FAST_RD: Search transform partitions with a relaxed RD breakout
  //   threshold on inter blocks and restrict luma transform types to DCT_DCT,
  //   H_DCT, and V_DCT (TX_MODE_SELECT).
  // - USE_LARGESTALL: Use only the largest transform size for each block
  //   without partition search (TX_MODE_LARGEST).
  TX_SIZE_SEARCH_METHOD tx_size_search_method;

  // Prune transform type evaluation when target rdcost is low as
  // compared to best rdcost and based on eob.
  // 0: no pruning
  // 1,4,5: pruning based on best rd
  // 2,3: pruning based on eob and best rd
  int adaptive_tx_type_search_idx;
  // Prune transform partition type evaluation when target rdcost is low as
  // compared to TX_PARTITION_NONE and based on the transform size.
  int adaptive_tx_partition_type_search_idx;

  // Prune level for tx_size_type search for inter based on rd model
  // 0: no pruning
  // 1-2: progressively increasing aggressiveness of pruning
  int model_based_prune_tx_search_level;

  /*!
   * Reuse the winning transform type of an identical earlier transform block to
   * narrow the transform type and IST search (av2/encoder/tx_cache.h).
   */
  int use_tx_result_cache;

  // Prune RD evaluation of secondary transform using the SSE of secondary
  // transform output.
  bool prune_tx_rd_eval_sec_tx_sse;

  // On inter frames, use the largest txfm size for block_sizes smaller than
  // or equal to BLOCK_16X16.
  bool use_largest_tx_size_for_small_bsize;

  // Restrict transform partition type search:
  // 0: no restriction
  // 1: prune HORZ4/VERT4 unless HORZ/VERT is best
  // 2: prune HORZ5/VERT5 unless HORZ4/VERT4 is best
  // 3: disallow all but NONE and SPLIT.
  int restrict_tx_partition_type_search;

  // Prune RD evaluation of transform block using RD Cost of NONE transform
  // partition of inter modes that are evaluated so far
  bool prune_inter_tx_part_rd_eval;

  // Enable txfm partition search
  bool enable_tx_partition;

  // Skip the full pixel-domain distortion calculation for a tx candidate when
  // a lightweight transform-domain RD estimate is already worse than best_rd
  // and ref_best_rd. Avoids the more expensive pixel-domain reconstruction path
  // for candidates that are unlikely to improve the best RD.
  bool skip_pixel_dist_calc_using_tx_dist;

  // Enable adaptive tx search level
  bool enable_adaptive_tx_search_level;
  // Apply the increased quantizer deadzone to every trellis-quantized block,
  // not only to the TCQ ones.
  bool enable_trellis_deadzone_boost;
  // Enable adaptive TCQ threshold:
  bool enable_tcq_deadzone_boost;

  // Base qindex upper bound for applying the adaptive TCQ threshold
  int adaptive_tcq_threshold_qidx;

  // Delay the trellis (TCQ) start position at the RD-search call sites by
  // pruning trailing level-1 coefficients that are isolated by a long zero run
  // before the trellis runs. Enabled for speed >= 5.
  bool delay_trellis_start;

  // Skip IST/STX cascade for intra-luma candidates whose primary transform
  // quantizes to zero. Extends the intra-luma pre-skip / post-trellis gates
  // from eob == 1 to also cover eob == 0 (stx > 0 only, so skip-coded
  // non-DCT winners survive) and adds a pre-quant L-infinity gate that
  // predicts eob == 0 from the post-primary coefficients to skip
  // av2_quant + trellis + cost_coeffs.
  bool prune_intra_ist_stx_by_zero_eob;

  // Prune transform partition type search by the analysis of signal
  // stationarity along horizontal and vertical axis.
  bool prune_tx_part_stationarity;

  // Skip cctx search at dry pass
  bool disable_cctx_dry_pass;

  // Enable the early-exit pre-RD pruning gate inside the tx-type search loop.
  // When enabled, a lightweight RD cost estimate is computed before the full
  // trellis / av2_optimize_b path and the candidate is skipped when this
  // exceeds the current best by more than the margin.
  // 0: no pruning.
  // 1: margin is fixed.
  // 2: margin is function of qindex.
  int prune_tx_search_by_pre_rd;

  // Skip the IST trials of inter DCT_DCT if its primary trial (stx == 0) RD
  // is already worse than ref_best_rd (or the skip RD when ref_best_rd is not
  // available).
  bool prune_inter_ist_by_dct_rd;
} TX_SPEED_FEATURES;

typedef struct RD_CALC_SPEED_FEATURES {
  // Use regular scaler quant instead of trellis coded quant
  bool disable_tcq;

  // Whether to compute distortion in the image domain (slower but
  // more accurate), or in the transform domain (faster but less accurate).
  // 0: use image domain
  // 1: use transform domain in tx_type search, and use image domain for
  // RD_STATS
  // 2: use transform domain
  int tx_domain_dist_level;

  // Transform domain distortion threshold level
  int tx_domain_dist_thres_level;

  // Trellis (dynamic programming) optimization of quantized values
  TRELLIS_OPT_TYPE optimize_coefficients;

  // Use hash table to store macroblock RD search results
  // to avoid repeated search on the same residue signal.
  int use_mb_rd_hash;

  // Flag used to control the extent of coeff R-D optimization (0..5).
  int perform_coeff_opt;

  // Enable coeff R-D optimization based on SATD values.
  // 0    : Do not disable coeff R-D opt.
  // 1, 2 : Disable coeff R-D opt with progressively increasing aggressiveness.
  int perform_coeff_opt_based_on_satd;

  // Apply the mse / qstep^2 based coeff R-D optimization threshold to TCQ
  // blocks as well, instead of always optimizing their coefficients.
  bool enable_tcq_coeff_opt_threshold;
} RD_CALC_SPEED_FEATURES;

typedef struct WINNER_MODE_SPEED_FEATURES {
  // Disable transform partition splits in rough mode and enable them in winner
  // mode (mixed inter/intra regions only):
  // 0: off
  // 1: disable multiway (4-, 5-way) tx partition in rough mode, enable in
  //    winner mode
  // 2: same as 1 for inter blocks; for intra blocks, evaluate only
  //    TX_PARTITION_NONE and TX_PARTITION_SPLIT in rough mode, and search all
  //    tx partitions in winner mode
  // 3: same as 2, but intra blocks evaluate only TX_PARTITION_NONE in rough
  //    mode
  // 4: same as 3, and inter blocks also evaluate only TX_PARTITION_NONE in
  //    rough mode, deferring allowed tx splits to winner mode
  int disable_multiway_tx_part_in_rough_mode;

  // Flag used to control the winner mode processing for use transform
  // domain distortion
  int enable_winner_mode_for_use_tx_domain_dist;

  // Flag used to enable processing of multiple winner modes
  MULTI_WINNER_MODE_TYPE multi_winner_mode_type;

  // Motion mode for winner candidates:
  // 0: speed feature OFF
  // 1 / 2 : Use configured number of winner candidates
  int motion_mode_for_winner_cand;

  // Early DC only txfm block prediction
  // 0: speed feature OFF
  // 1 / 2 : Use the configured level for different modes
  int dc_blk_pred_level;
} WINNER_MODE_SPEED_FEATURES;

typedef struct LOOP_FILTER_SPEED_FEATURES {
  // This feature controls how the loop filter level is determined.
  LPF_PICK_METHOD lpf_pick;

  // Control how the CDEF strength is determined.
  CDEF_PICK_METHOD cdef_pick_method;

  // Disable loop restoration for Chroma plane
  int disable_loop_restoration_chroma;

  // Disable loop restoration filter at frame level without changing
  // sequence-level enable_restoration.
  // 0: off
  // 1: on
  int disable_lr_frame;

  // Disable CCSO search and filtering at frame level.
  // 0: off
  // 1: on
  int disable_ccso_frame;

  // Disable loop-filter sub-PU at frame level.
  // 0: off
  // 1: on
  int disable_lf_sub_pu;

  // Number of refinement steps for WIENER_NONSEP tool
  int wienerns_refine_iters;

  // enable deblock for block partition search
  int enable_deblock_for_partition_search;

  // If set, trim the RU-size candidate set by pyramid_level in
  // av2_pick_filter_restoration() (see pickrst.c). Default 0 = full search.
  int reduce_lr_unit_size_by_pyr;

  // Sub-flag of reduce_lr_unit_size_by_pyr. If set, also drop the smallest RU
  // size at deep pyramid levels. Default 0 keeps the smallest size available.
  int reduce_lr_unit_size_by_pyr_drop_low;

  // If set, skip the rounding refinement of the WIENER_NONSEP frame-level
  // filters (optimize_frame_filters_with_rounding() in pickrst.c) and keep the
  // filters found by the class-count search.
  int skip_wienerns_frame_filter_rounding;

  // If set, use fast search for WIENER_NONSEP frame-level filters: 1 iteration
  // with all RUs, bypassing percentage subsets and qsort.
  int wienerns_fast_frame_filter_opt;

  // If set, the number of classes of the WIENER_NONSEP frame-level filters is
  // picked by evaluating every class-count candidate in the statistics domain
  // (distortion from the accumulated A, b and the filter taps) instead of
  // filtering the frame once per candidate. Only the winning class count is
  // then evaluated by actually filtering, as before.
  int wienerns_stat_class_search;

  // If set, the merge candidates of the per-RU WIENER_NONSEP filter search
  // (search_wienerns_visitor() in pickrst.c) are evaluated in the statistics
  // domain (SSE predicted from the RU statistics and calibrated with the SSE of
  // the RU's own filter) instead of filtering every RU that shares the filter.
  // The merged filter is the solved filter without further refinement.
  int wienerns_stat_merge_eval;

  // With reduce_lr_unit_size_by_pyr: the pyramid level from which the largest
  // LR unit size is dropped from the search.
  int reduce_lr_unit_size_drop_high_level;

  // Switches for the multithreaded CDEF and CCSO encoder stages. They exist
  // only to A/B test each multithreaded path against its single-threaded path
  // while the encoder baseline is still changing, because the fixed cost of
  // multithreading can cancel its gain for light stages. Once av2-enc is stable
  // each multithreaded stage is re-evaluated: the switch is removed where
  // multithreading helps, and the multithreaded code of the stage is removed
  // where it does not. The output is the same with or without them.

  // Run the CDEF strength search and the CDEF filtering on the encoder worker
  // threads when there are several. 0: single thread.
  int enable_cdef_mt;

  // Run the sample passes of the CCSO search (pickccso.c) and the CCSO
  // filtering on the encoder worker threads when there are several.
  // 0: single thread.
  int enable_ccso_mt;

  // Prune the QP-model candidates of the GDF frame search in gdf_optimizer().
  // 0: search all GDF_RDO_QP_NUM candidates; 1: search only the two
  // highest-index candidates; 2: search only the highest-index candidate.
  int gdf_prune_qp_cands;

  // If set, the CCSO band-offset-only search gathers its per-block class
  // statistics once per plane at the finest band count and derives every
  // coarser band count by summing adjacent bins, instead of one pixel pass per
  // (scale_idx, max_band_log2) candidate. Bit-exact.
  int ccso_reuse_bo_class_stats;

  // If set, the LR search runs on several threads. Turned off when there is
  // only one thread or when BRU is enabled.
  int enable_lr_mt;

  // If set, the GDF search and filter run on several threads. Turned off when
  // there is only one thread or when BRU is enabled.
  int enable_gdf_mt;

  // Terminate ranked order ccso param search if 'n' consecutive passes did not
  // improve rdcost. If count is 0, then search defaults to exhaustive.
  int ccso_terminate_search_luma_pass_count;
  int ccso_terminate_search_chroma_pass_count;

  // Bit mask of the edge offset max_band_log2 values that the CCSO search
  // evaluates for every edge offset pass. The band offset passes are not
  // affected.
  int ccso_eo_band_mask;

  // If set, the CCSO search computes the distortion of every filter unit from
  // the class statistics instead of filtering the plane.
  int ccso_dist_from_stats;

  // On an inter frame with at least this percent of its area coded without a
  // residual, turn CDEF off without searching it. 0: off.
  int skip_cdef_min_skip_area_pct;

  // The same for CCSO and loop restoration.
  int skip_ccso_lr_min_skip_area_pct;

  // Skip the deblocking loop filter on low-SAD cyclic-refresh screen-content
  // inter frames.
  bool skip_lpf_on_low_sad_screen;
} LOOP_FILTER_SPEED_FEATURES;

typedef struct REALTIME_SPEED_FEATURES {
  // Use non-rd partition instead of rd partition.
  int use_nonrd_partition;

  // Prune intra mode search in inter frames:
  // 0: Search all intra modes
  // 1: Test only DC, V, and H modes
  // 2: Test only DC mode
  int prune_intra_mode_in_interframe;

  // Compute source sad metrics for superblock.
  int source_metrics_sb;

  // Disable searching for the best primary_ref_frame by trial-packing the
  // bitstream across candidate reference frames.
  int disable_primary_ref_frame_search;

  // Check for scene/content change detection on every frame before encoding.
  int check_scene_detection;

  // Flag to indicate process for handling overshoot on slide/scene change,
  // for real-time CBR mode.
  OVERSHOOT_DETECTION_CBR overshoot_detection_cbr;

  // Estimate superblock motion for variance-based partitioning:
  // 0: Disabled (always use zero MV)
  // 1: Use integral projection motion estimation and neighbor MV evaluation
  int estimate_motion_for_var_based_partition;

  // Prune IntraBC evaluation on keyframes (intra-only frames) to blocks with
  // bsize <= BLOCK_16X16 and source_variance above threshold, and cap
  // the IntraBC hash table block size to 16x16.
  int prune_intrabc_on_keyframe;

  // Enable Backward Reference Update (BRU) for 1-pass CBR screen content
  // (when --enable-bru=1 and --tune-content=1 at speed >= 7):
  // 0: Disabled
  // 1: Enabled
  int rtc_enable_bru;

  // Retain one DPB slot as a non-boosted long-term reference refreshed
  // periodically in realtime mode with implicit reference mapping (at
  // speed >= 7):
  // 0: Disabled
  // 1: Enabled
  int rtc_use_lt_ref;

  // Use non-RD mode decision (av2_nonrd_pick_inter_mode_sb and
  // av2_nonrd_pick_intra_mode):
  // 0: Disabled (use full RD pickmode)
  // 1: Enabled
  int use_nonrd_pickmode;

  // Hybrid intra mode search on intra frames when use_nonrd_pickmode is set:
  // false: Always use av2_nonrd_pick_intra_mode
  // true: Use pruned RD intra search on < 16x16 blocks and non-RD intra search
  //       otherwise.
  bool hybrid_intra_pickmode_nonrd;

  // Preserve zero-motion-search secondary-reference candidates (DRL-0
  // non-NEWMV on skipped blocks, skipping Hadamard YRD) and tighten kZeroSad
  // early-termination bounds in non-RD inter mode search:
  // 0: Disabled
  // 1: Enabled
  int nonrd_preserve_sec_ref_zeromv;

  // Gate per-candidate chroma predictor construction and RD modeling in
  // non-RD pickmode using superblock and coding-block U/V SAD sensitivity:
  // 0: Disabled (evaluate U/V on every candidate)
  // 1: Standard sensitivity gating (recheck unchecked U/V on whole-block skip)
  // 2: Apply 4:2:0 luma-to-chroma SAD scaling across all camera variance/motion
  //    regimes and populate unchecked U/V RD stats on non-skipped winning inter
  //    modes before intra comparison
  int use_color_sensitivity_nonrd;

  // Skip NEWMV motion search on stationary or spatially flat screen-content
  // blocks in non-RD inter mode search:
  // 0: Disabled
  // 1: Enabled
  int skip_newmv_flat_blocks_screen_nonrd;

  // Splits square blocks in 4:2:0 when a local chroma area would lose detail
  // in the chroma transforms of the block. Only used for non-RD partitioning
  // and screen content at speed >= 8:
  // 0: Disabled
  // 1: Split 16x16..256x256 blocks
  // 2: Split 32x32..256x256 blocks
  int split_for_chroma_detail;

  // Motion-aware non-RD partition refinement for camera inter frames at
  // speed >= 8: biases variance-based partitioning away from 16x16->8x8
  // splits, re-merges <= 32x32 blocks matched by a causal neighbor MV within a
  // quantizer-scaled skip-floor SSE bound, and on >= 360p selectively splits
  // coded 32x32 inter blocks with localized 16x16 prediction error.
  bool motion_part_refine_nonrd;

  // Relax inter-frame variance-based partitioning split thresholds (1.5x on
  // 128x128..32x32 levels, 2x on 16x16->8x8, and disable 16x16->8x8 splits at
  // qindex >= 135 on >= 720p).
  bool relax_vbp_inter_thresholds;

  // Post-pickmode luma TX partition and primary TX type search (with
  // chroma-inherited TX guard) for winning <= 32x32 inter blocks in non-RD
  // mode search:
  // 0: Disabled
  // 1: Enabled
  int nonrd_winner_inter_tx_search;

  // Frame-level reduced inter TX set override in non-RD mode when CLI
  // reduced_tx_type_set == 0 and enable_flip_idtx is enabled:
  // 0: Disabled (use CLI reduced_tx_type_set)
  // 1..3: Override features->reduced_tx_set_used to this value
  int nonrd_reduced_inter_tx_set;

  // Prune high-AC-variance inter candidates in search_filter_ref_nonrd() and
  // before av2_block_yrd_nonrd() in non-RD inter mode search:
  // 0: Disabled
  // 1: Enabled
  int nonrd_prune_inter_ac_var;

  // Enable simple compound averaging prediction (NEAR_NEARMV with
  // COMPOUND_AVERAGE / CWP_EQUAL, no motion search) on >= 256-pixel blocks in
  // non-RD inter mode search on non-screen content:
  // 0: Disabled (single-reference only)
  // 1: Enabled
  int use_comp_ref_nonrd;

  // Enable lightweight one-sided compound averaging prediction (NEAR_NEARMV
  // with COMPOUND_AVERAGE / CWP_EQUAL, no motion search) in RD inter mode
  // search on realtime non-screen content:
  // 0: Disabled (single-reference only when frame_parameter_update == 0)
  // 1: Enabled
  int use_comp_ref_rd;

  // Use fast non-RD luma palette evaluation (Hadamard DCT_DCT YRD, header-RD
  // breakout, capped k-means iterations, and tighter block/distortion gating).
  bool fast_nonrd_palette_search;

  // Cap subpel motion search precision on screen content in non-RD pickmode
  // (FULL_PEL on >= 16x16 or SB-ME blocks, HALF_PEL on smaller blocks).
  bool fast_screen_me_nonrd;

  // Relax skip distortion thresholds and enable early termination/breakout on
  // low-SAD skippable NEARMV/GLOBALMV candidates for screen content in non-RD
  // inter mode search.
  bool aggressive_skip_screen_nonrd;

  // Use FAST_DIAMOND full-pel search and cap subpel refinement at HALF_PEL on
  // >= 32x32 (and >= 16x16 high-SAD) camera blocks in non-RD motion search
  // when flexible MV resolution is disabled.
  bool fast_camera_me_nonrd;

  // Restrict non-RD NEWMV search to the primary reference and x->vbp_ref_frame,
  // and raise the low-SAD NEWMV early-skip distortion threshold (kLowSad on
  // camera, kVeryLowSad on screen).
  bool prune_sec_ref_newmv_nonrd;

  // Prune inter-frame intra evaluation in non-RD pickmode: tighten inter-win
  // skip bounds (including > 16x16 and <= kMedSad camera blocks), keep only
  // DC_PRED on camera inter frames, and skip SMOOTH_PRED on screen inter
  // frames.
  bool prune_inter_intra_nonrd;
} REALTIME_SPEED_FEATURES;

typedef struct LC_DEC_SPEED_FEATURES {
  // Bias towards large partitions.
  int enable_partition_size_bias;

  // Only allow CDEF when the improvement is significant.
  // 0: no bias for CDEF use.
  // 1: bias against CDEF during RD decision.
  int bias_against_cdef;

  // In LC mode, mostly WIENER_NONSEP is used. Here enable less LR is used
  // based on rd cost..
  // 0: this feature is disabled.
  // 1: Enable less LR during RD decision.
  int use_less_lr;

  // Skip the loop filter when the percentage of SSE improvement over the
  // unfiltered frame is lower than a threshold.
  // 0: no loop filter skipping.
  // 1: loop filter skipping based on a threshold.
  int skip_loop_filter_based_on_error;

  // Skip the plane level CCSO when the adjusted unfiltered_cost is lower than
  // filtered_cost.
  // 0: no rdcost adjustment.
  // 1: apply an adjustment to rdcost.
  int skip_plane_ccso;
} LC_DEC_SPEED_FEATURES;

typedef struct FLEXMV_PRECISION_SPEED_FEATURES {
  // Do not search 8-pel precision
  int do_not_search_8_pel_precision;

  // Do not search 4-pel precision
  int do_not_search_4_pel_precision;

  // enable early termination than 4-pel precision
  int terminate_early_4_pel_precision;

  // Skip similar ref mvs.
  int skip_similar_ref_mv;

  // Skip RDO of the repeated newMV for lower precisions.
  int skip_repeated_newmv_low_prec;

  // Fast refinement of MV for low precision. 1 means fast refinement is enabled
  int fast_mv_refinement;

  // fast motion search
  int fast_motion_search_low_precision;

  // Prune the evaluation of current MV precision based on best MV precision
  // chosen so far.
  int prune_mv_prec_using_best_mv_prec_so_far;
  // Enable prune mv precision using best mv precision but restrict pruning one
  // pel
  int prune_non_one_pel_mv_using_best_mv_prec;
} FLEXMV_PRECISION_SPEED_FEATURES;

/*!\endcond */

/*!
 * \brief Top level speed vs quality trade off data structure.
 */
typedef struct SPEED_FEATURES {
  /*!
   * Sequence/frame level speed features:
   */
  HIGH_LEVEL_SPEED_FEATURES hl_sf;

  /*!
   * Speed features related to how tpl's searches are done.
   */
  TPL_SPEED_FEATURES tpl_sf;

  /*!
   * Global motion speed features:
   */
  GLOBAL_MOTION_SPEED_FEATURES gm_sf;

  /*!
   * Partition search speed features:
   */
  PARTITION_SPEED_FEATURES part_sf;

  /*!
   * Motion search speed features:
   */
  MV_SPEED_FEATURES mv_sf;

  /*!
   * Inter mode search speed features:
   */
  INTER_MODE_SPEED_FEATURES inter_sf;

  /*!
   * Interpolation filter search speed features:
   */
  INTERP_FILTER_SPEED_FEATURES interp_sf;

  /*!
   * Intra mode search speed features:
   */
  INTRA_MODE_SPEED_FEATURES intra_sf;

  /*!
   * Transform size/type search speed features:
   */
  TX_SPEED_FEATURES tx_sf;

  /*!
   * RD calculation speed features:
   */
  RD_CALC_SPEED_FEATURES rd_sf;

  /*!
   * Two-pass mode evaluation features:
   */
  WINNER_MODE_SPEED_FEATURES winner_mode_sf;

  /*!
   * In-loop filter speed features:
   */
  LOOP_FILTER_SPEED_FEATURES lpf_sf;
  /*!
   * flexible MV precisions speed features:
   */
  FLEXMV_PRECISION_SPEED_FEATURES flexmv_sf;

  /*!
   * Realtime mode speed features:
   */
  REALTIME_SPEED_FEATURES rt_sf;

  /*!
   * Low complexity decode mode speed features:
   */
  LC_DEC_SPEED_FEATURES lc_sf;
} SPEED_FEATURES;
/*!\cond */

struct AV2_COMP;

/*!\endcond */
/*!\brief Frame size independent speed vs quality trade off flags
 *
 *\ingroup speed_features
 *
 * \param[in]    cpi     Top - level encoder instance structure
 * \param[in]    speed   Speed setting passed in from the command  line
 *
 * No return value but configures the various speed trade off flags based
 * on the passed in speed setting. (Higher speed gives lower quality).
 */
void av2_set_speed_features_framesize_independent(struct AV2_COMP *cpi,
                                                  int speed);

/*!\brief Frame size dependent speed vs quality trade off flags
 *
 *\ingroup speed_features
 *
 * \param[in]    cpi     Top - level encoder instance structure
 * \param[in]    speed   Speed setting passed in from the command  line
 *
 * No return value but configures the various speed trade off flags based
 * on the passed in speed setting and frame size. (Higher speed corresponds
 * to lower quality).
 */
void av2_set_speed_features_framesize_dependent(struct AV2_COMP *cpi,
                                                int speed);
/*!\brief Q index dependent speed vs quality trade off flags
 *
 *\ingroup speed_features
 *
 * \param[in]    cpi     Top - level encoder instance structure
 * \param[in]    speed   Speed setting passed in from the command  line
 *
 * No return value but configures the various speed trade off flags based
 * on the passed in speed setting and current frame's Q index.
 * (Higher speed corresponds to lower quality).
 */
void av2_set_speed_features_qindex_dependent(struct AV2_COMP *cpi, int speed);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // AVM_AV2_ENCODER_SPEED_FEATURES_H_
