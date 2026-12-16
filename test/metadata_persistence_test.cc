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

#include <cstring>

#include "third_party/googletest/src/googletest/include/gtest/gtest.h"

#include "av2/decoder/decoder.h"
#include "av2/decoder/obu.h"
#include "avm/avm_image.h"
#include "avm_mem/avm_mem.h"

namespace {

class MetadataPersistenceTest : public ::testing::Test {
 protected:
  void SetUp() override {
    pbi_ = static_cast<AV2Decoder *>(avm_memalign(32, sizeof(AV2Decoder)));
    ASSERT_NE(pbi_, nullptr);
    memset(pbi_, 0, sizeof(*pbi_));
    memset(&img_, 0, sizeof(img_));
  }

  void TearDown() override {
    avm_img_remove_metadata(&img_);
    for (int x = 0; x < MAX_NUM_XLAYERS; x++) {
      for (int t = 0; t < NUM_OBU_METADATA_TYPES; t++) {
        for (int m = 0; m < MAX_NUM_MLAYERS; m++) {
          for (int tl = 0; tl < MAX_NUM_TLAYERS; tl++) {
            avm_img_metadata_free(pbi_->persistent_metadata[x][t][m][tl]);
          }
        }
      }
    }
    avm_free(pbi_);
  }

  // Persists a candidate on xlayer 0, originating from embedded layer
  // 'mlayer_id', temporal layer 'tlayer_id'. 'mlayer_map_byte', when
  // layer_idc is AVM_LAYER_VALUES, is the muh_mlayer_map byte for xlayer 0
  // (bit m set means the unit is explicitly targeted at embedded layer m).
  void Persist(OBU_METADATA_TYPE type, int mlayer_id, int tlayer_id,
               avm_metadata_layer_t layer_idc, uint8_t mlayer_map_byte,
               avm_metadata_persistence_t persistence_idc,
               const uint8_t *payload, size_t payload_sz) {
    avm_metadata_t src;
    memset(&src, 0, sizeof(src));
    src.type = type;
    src.payload = const_cast<uint8_t *>(payload);
    src.sz = payload_sz;
    src.mlayer_id = static_cast<uint8_t>(mlayer_id);
    src.tlayer_id = static_cast<uint8_t>(tlayer_id);
    src.layer_idc = layer_idc;
    src.mlayer_map[0] = mlayer_map_byte;
    src.persistence_idc = persistence_idc;
    avm_store_persistent_metadata(pbi_, /*obu_xlayer_id=*/0, &src);
  }

  // Returns the payload byte of the metadata entry of 'type' attached to
  // img_ by ApplyTo(), or -1 if none was attached.
  int AttachedPayloadByte(OBU_METADATA_TYPE type) const {
    if (!img_.metadata) return -1;
    for (uint32_t i = 0; i < img_.metadata->sz; i++) {
      const avm_metadata_t *const m = img_.metadata->metadata_array[i];
      if (m->type == static_cast<uint32_t>(type)) return m->payload[0];
    }
    return -1;
  }

  void ApplyTo(int mlayer_id, int tlayer_id, int xlayer_id) {
    avm_img_remove_metadata(&img_);
    img_.mlayer_id = mlayer_id;
    img_.tlayer_id = tlayer_id;
    img_.xlayer_id = xlayer_id;
    avm_apply_persistent_metadata_to_img(pbi_, &img_);
  }

  AV2Decoder *pbi_;
  avm_image_t img_;
};

// Reproduces the exact counterexample from the review: k = 0, mlayer_map
// has bit 1 set but bit 2 clear. The unit must apply to m = 1 (explicitly
// targeted) but not to m = 2 (not targeted), even though embedded layer 2
// transitively depends on embedded layer 0 through layer 1 with a
// non-transitively-closed MlayerDependencyMap (M2->M1->M0, M2->M0 = 0).
TEST_F(MetadataPersistenceTest, MlayerMapBitMSetAndUnset) {
  SequenceHeader *const seq = &pbi_->common.seq_params;
  seq->mlayer_dependency_present_flag = 1;
  seq->max_mlayer_id = 2;
  seq->mlayer_dependency_map[1][0] = 1;
  seq->mlayer_dependency_map[2][1] = 1;
  ASSERT_EQ(seq->mlayer_dependency_map[2][0], 0);  // Not transitively closed.

  const uint8_t payload[1] = { 0xAA };
  Persist(OBU_METADATA_TYPE_HDR_CLL, /*mlayer_id=*/0, /*tlayer_id=*/0,
          AVM_LAYER_VALUES, /*mlayer_map_byte=*/0x02 /* bit 1 only */,
          AVM_BASIC_PERSISTENCE, payload, sizeof(payload));

  ApplyTo(/*mlayer_id=*/1, /*tlayer_id=*/0, /*xlayer_id=*/0);
  EXPECT_EQ(AttachedPayloadByte(OBU_METADATA_TYPE_HDR_CLL), 0xAA)
      << "bit 1 is set; the unit must apply to m = 1";

  ApplyTo(/*mlayer_id=*/0, /*tlayer_id=*/0, /*xlayer_id=*/0);
  EXPECT_EQ(AttachedPayloadByte(OBU_METADATA_TYPE_HDR_CLL), -1)
      << "bit 0 is clear; the unit must not apply to its own source layer "
         "m = k = 0 either";

  ApplyTo(/*mlayer_id=*/2, /*tlayer_id=*/0, /*xlayer_id=*/0);
  EXPECT_EQ(AttachedPayloadByte(OBU_METADATA_TYPE_HDR_CLL), -1)
      << "bit 2 is clear; the unit must not apply to m = 2, even though m = "
         "2 transitively depends on k = 0 through m = 1";
}

// A unit with layer_idc == AVM_LAYER_CURRENT applies only to its own source
// layer (Temporal persistence, m == k); it must not persist to a higher
// embedded layer m > k via Multi-layer persistence, even when that layer
// transitively depends on k, because Multi-layer persistence requires
// muh_layer_idc == LAYER_VALUES specifically (spec 6.16.3).
TEST_F(MetadataPersistenceTest, LayerCurrentDoesNotPersistToHigherLayers) {
  SequenceHeader *const seq = &pbi_->common.seq_params;
  seq->mlayer_dependency_present_flag = 1;
  seq->max_mlayer_id = 1;
  seq->mlayer_dependency_map[1][0] = 1;  // M1 depends directly on M0.

  const uint8_t payload[1] = { 0xDD };
  Persist(OBU_METADATA_TYPE_HDR_CLL, /*mlayer_id=*/0, /*tlayer_id=*/0,
          AVM_LAYER_CURRENT, /*mlayer_map_byte=*/0, AVM_BASIC_PERSISTENCE,
          payload, sizeof(payload));

  ApplyTo(/*mlayer_id=*/0, /*tlayer_id=*/0, /*xlayer_id=*/0);
  EXPECT_EQ(AttachedPayloadByte(OBU_METADATA_TYPE_HDR_CLL), 0xDD)
      << "LAYER_CURRENT applies to its own source layer via Temporal "
         "persistence";

  ApplyTo(/*mlayer_id=*/1, /*tlayer_id=*/0, /*xlayer_id=*/0);
  EXPECT_EQ(AttachedPayloadByte(OBU_METADATA_TYPE_HDR_CLL), -1)
      << "LAYER_CURRENT must not persist to m = 1 even though M1 depends on "
         "M0; only LAYER_VALUES gates Multi-layer persistence";
}

// Combined persistence (m > k) must evaluate temporal dependency against
// the TARGET layer m's own TlayerDependencyMap, not the source layer k's,
// when multi_tlayer_dependency_map_present_flag allows them to differ.
TEST_F(MetadataPersistenceTest, CombinedPersistenceUsesTargetLayersTlayerMap) {
  SequenceHeader *const seq = &pbi_->common.seq_params;
  seq->multi_tlayer_dependency_map_present_flag = 1;
  seq->tlayer_dependency_present_flag = 1;
  seq->max_tlayer_id = 2;
  seq->mlayer_dependency_present_flag = 1;
  seq->max_mlayer_id = 2;
  seq->mlayer_dependency_map[2][0] = 1;  // M2 depends directly on M0.

  // Embedded layer 0 (the source layer k): tlayer 2 has no dependency path
  // to tlayer 0 at all.
  // Embedded layer 2 (the target layer m): tlayer 2 depends on tlayer 1,
  // which depends on tlayer 0 (non-transitively-closed: T2->T0 = 0 direct).
  seq->tlayer_dependency_map[2][1][0] = 1;
  seq->tlayer_dependency_map[2][2][1] = 1;

  const uint8_t payload[1] = { 0xBB };
  Persist(OBU_METADATA_TYPE_HDR_MDCV, /*mlayer_id=*/0, /*tlayer_id=*/0,
          AVM_LAYER_VALUES, /*mlayer_map_byte=*/0x04 /* bit 2 */,
          AVM_BASIC_PERSISTENCE, payload, sizeof(payload));

  ApplyTo(/*mlayer_id=*/2, /*tlayer_id=*/2, /*xlayer_id=*/0);
  EXPECT_EQ(AttachedPayloadByte(OBU_METADATA_TYPE_HDR_MDCV), 0xBB)
      << "m = 2's own TlayerDependencyMap transitively connects tlayer 2 to "
         "tlayer 0; using k = 0's map (which has no such path) would wrongly "
         "refuse this";
}

// muh_cancel_flag must clear a BASIC_PERSISTENCE entry but must not affect
// a GLOBAL_PERSISTENCE entry of the same type, per AV2 spec 6.16.3.
TEST_F(MetadataPersistenceTest, CancelFlagSkipsGlobalPersistence) {
  const uint8_t basic_payload[1] = { 0x11 };
  Persist(OBU_METADATA_TYPE_HDR_CLL, /*mlayer_id=*/0, /*tlayer_id=*/0,
          AVM_LAYER_UNSPECIFIED, /*mlayer_map_byte=*/0, AVM_BASIC_PERSISTENCE,
          basic_payload, sizeof(basic_payload));
  ASSERT_NE(pbi_->persistent_metadata[0][OBU_METADATA_TYPE_HDR_CLL][0][0],
            nullptr);
  avm_clear_persistent_metadata(pbi_, /*obu_xlayer_id=*/0,
                                OBU_METADATA_TYPE_HDR_CLL);
  EXPECT_EQ(pbi_->persistent_metadata[0][OBU_METADATA_TYPE_HDR_CLL][0][0],
            nullptr)
      << "BASIC_PERSISTENCE must be cleared by muh_cancel_flag";

  const uint8_t global_payload[1] = { 0x22 };
  Persist(OBU_METADATA_TYPE_HDR_MDCV, /*mlayer_id=*/0, /*tlayer_id=*/0,
          AVM_LAYER_UNSPECIFIED, /*mlayer_map_byte=*/0, AVM_GLOBAL_PERSISTENCE,
          global_payload, sizeof(global_payload));
  ASSERT_NE(pbi_->persistent_metadata[0][OBU_METADATA_TYPE_HDR_MDCV][0][0],
            nullptr);
  avm_clear_persistent_metadata(pbi_, /*obu_xlayer_id=*/0,
                                OBU_METADATA_TYPE_HDR_MDCV);
  EXPECT_NE(pbi_->persistent_metadata[0][OBU_METADATA_TYPE_HDR_MDCV][0][0],
            nullptr)
      << "GLOBAL_PERSISTENCE must not be affected by muh_cancel_flag";
}

// A later unit persisted from an intermediate embedded layer must not
// clobber an earlier unit from a lower layer that still applies to layers
// the later unit does not reach; among applicable candidates for a layer
// both reach, the most recently signaled one wins.
TEST_F(MetadataPersistenceTest, IntermediateLayerOverrideDoesNotClobberLower) {
  SequenceHeader *const seq = &pbi_->common.seq_params;
  seq->mlayer_dependency_present_flag = 1;
  seq->max_mlayer_id = 2;
  seq->mlayer_dependency_map[1][0] = 1;
  seq->mlayer_dependency_map[2][1] = 1;

  // A: persisted from embedded layer 0, explicitly reaching its own layer
  // (m = 0) and m = 1, m = 2 via Temporal/Multi-layer persistence.
  const uint8_t payload_a[1] = { 0xA0 };
  Persist(OBU_METADATA_TYPE_HDR_CLL, /*mlayer_id=*/0, /*tlayer_id=*/0,
          AVM_LAYER_VALUES, /*mlayer_map_byte=*/0x07 /* bits 0, 1, 2 */,
          AVM_BASIC_PERSISTENCE, payload_a, sizeof(payload_a));

  // B: a later override from the intermediate embedded layer 1, explicitly
  // reaching m = 2 but not m = 0.
  const uint8_t payload_b[1] = { 0xB0 };
  Persist(OBU_METADATA_TYPE_HDR_CLL, /*mlayer_id=*/1, /*tlayer_id=*/0,
          AVM_LAYER_VALUES, /*mlayer_map_byte=*/0x04 /* bit 2 */,
          AVM_BASIC_PERSISTENCE, payload_b, sizeof(payload_b));

  ApplyTo(/*mlayer_id=*/0, /*tlayer_id=*/0, /*xlayer_id=*/0);
  EXPECT_EQ(AttachedPayloadByte(OBU_METADATA_TYPE_HDR_CLL), 0xA0)
      << "B does not reach m = 0; A must still apply there, not be "
         "clobbered by B overwriting a single shared slot";

  ApplyTo(/*mlayer_id=*/2, /*tlayer_id=*/0, /*xlayer_id=*/0);
  EXPECT_EQ(AttachedPayloadByte(OBU_METADATA_TYPE_HDR_CLL), 0xB0)
      << "both A and B reach m = 2; the most recently signaled one (B) "
         "must win";
}

// Temporal persistence (m == k) must evaluate the source layer's own
// TlayerDependencyMap transitively, not just directly: T2 depends directly
// on T1, T1 on T0, but T2 has no direct edge to T0.
TEST_F(MetadataPersistenceTest, TemporalPersistenceIsTransitive) {
  SequenceHeader *const seq = &pbi_->common.seq_params;
  seq->tlayer_dependency_present_flag = 1;
  seq->max_tlayer_id = 2;
  seq->tlayer_dependency_map[0][1][0] = 1;
  seq->tlayer_dependency_map[0][2][1] = 1;
  ASSERT_EQ(seq->tlayer_dependency_map[0][2][0], 0);  // Not transitively
                                                      // closed.

  const uint8_t payload[1] = { 0xCC };
  Persist(OBU_METADATA_TYPE_HDR_MDCV, /*mlayer_id=*/0, /*tlayer_id=*/0,
          AVM_LAYER_UNSPECIFIED, /*mlayer_map_byte=*/0, AVM_BASIC_PERSISTENCE,
          payload, sizeof(payload));

  ApplyTo(/*mlayer_id=*/0, /*tlayer_id=*/2, /*xlayer_id=*/0);
  EXPECT_EQ(AttachedPayloadByte(OBU_METADATA_TYPE_HDR_MDCV), 0xCC)
      << "tlayer 2 transitively depends on tlayer 0 through tlayer 1";

  ApplyTo(/*mlayer_id=*/0, /*tlayer_id=*/1, /*xlayer_id=*/0);
  EXPECT_EQ(AttachedPayloadByte(OBU_METADATA_TYPE_HDR_MDCV), 0xCC)
      << "tlayer 1 depends directly on tlayer 0";
}

}  // namespace
