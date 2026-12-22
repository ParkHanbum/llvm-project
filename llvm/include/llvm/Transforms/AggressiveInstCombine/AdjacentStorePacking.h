//===- AdjacentStorePacking.h - Pack adjacent constant stores ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_AGGRESSIVEINSTCOMBINE_ADJACENTSTOREPACKING_H
#define LLVM_TRANSFORMS_AGGRESSIVEINSTCOMBINE_ADJACENTSTOREPACKING_H

#include "llvm/IR/PassManager.h"

namespace llvm {

/// Combine adjacent stores of integer constants into wider stores.
class AdjacentStorePackingPass
    : public OptionalPassInfoMixin<AdjacentStorePackingPass> {
public:
  LLVM_ABI PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

} // namespace llvm

#endif
