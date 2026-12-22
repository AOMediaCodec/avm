#
# Copyright (c) 2021, Alliance for Open Media. All rights reserved
#
# This source code is subject to the terms of the BSD 3-Clause Clear License and
# the Alliance for Open Media Patent License 1.0. If the BSD 3-Clause Clear
# License was not distributed with this source code in the LICENSE file, you can
# obtain it at aomedia.org/license/software-license/bsd-3-c-c/.  If the Alliance
# for Open Media Patent License 1.0 was not distributed with this source code in
# the PATENTS file, you can obtain it at aomedia.org/license/patent-license/.
#
if(AVM_AVM_MEM_AVM_MEM_CMAKE_)
  return()
endif() # AVM_AVM_MEM_AVM_MEM_CMAKE_
set(AVM_AVM_MEM_AVM_MEM_CMAKE_ 1)

list(APPEND AVM_MEM_SOURCES "${AVM_ROOT}/avm_mem/avm_mem.c"
     "${AVM_ROOT}/avm_mem/avm_mem.h"
     "${AVM_ROOT}/avm_mem/include/avm_mem_intrnl.h")

# Creates the avm_mem build target and makes libavm depend on it. The libavm
# target must exist before this function is called.
function(setup_avm_mem_targets)
  add_library(avm_mem OBJECT ${AVM_MEM_SOURCES})
  list(APPEND AVM_LIB_TARGETS avm_mem)
  target_sources(avm PRIVATE $<TARGET_OBJECTS:avm_mem>)
  if(BUILD_SHARED_LIBS)
    target_sources(avm_static PRIVATE $<TARGET_OBJECTS:avm_mem>)
  endif()
  if(HAVE_SSE2)
    set(AVM_MEM_INTRIN_SSE2 "${AVM_ROOT}/avm_mem/x86/avm_mem_sse2.c")
    add_intrinsics_object_library("-msse2" "sse2" "avm_mem"
                                  "AVM_MEM_INTRIN_SSE2")
  endif()
  if(HAVE_AVX2)
    set(AVM_MEM_INTRIN_AVX2 "${AVM_ROOT}/avm_mem/x86/avm_mem_avx2.c")
    add_intrinsics_object_library("-mavx2" "avx2" "avm_mem"
                                  "AVM_MEM_INTRIN_AVX2")
  endif()
  set(AVM_LIB_TARGETS
      ${AVM_LIB_TARGETS}
      PARENT_SCOPE)
endfunction()
