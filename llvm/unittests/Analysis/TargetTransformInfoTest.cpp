//===- TargetTransformInfoTest.cpp ----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/Analysis/TargetTransformInfoImpl.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "gtest/gtest.h"

using namespace llvm;

namespace {
struct StoreCostTTI : TargetTransformInfoImplCRTPBase<StoreCostTTI> {
  explicit StoreCostTTI(const DataLayout &DL)
      : TargetTransformInfoImplCRTPBase(DL) {}

  mutable const Instruction *Context = nullptr;

  InstructionCost getMemoryOpCost(unsigned Opcode, Type *Ty, Align Alignment,
                                  unsigned AddressSpace, TTI::TargetCostKind,
                                  TTI::OperandValueInfo,
                                  const Instruction *I) const override {
    Context = I;
    return TTI::TCC_Basic;
  }
};
} // namespace

TEST(TargetTransformInfoTest, StoreWithReplacementOperand) {
  LLVMContext Ctx;
  Module M("test", Ctx);
  IRBuilder<> B(M);
  StoreCostTTI T(M.getDataLayout());
  auto *Ptr = ConstantPointerNull::get(B.getPtrTy());
  std::unique_ptr<Instruction, ValueDeleter> SI(
      B.CreateAlignedStore(B.getInt32(1), Ptr, Align(4)));

  constexpr auto Kind = TargetTransformInfo::TCK_RecipThroughput;
  T.getInstructionCost(SI.get(), {B.getInt32(2), Ptr}, Kind);
  EXPECT_EQ(SI.get(), T.Context);

  // A scalar store is not a valid context for the proposed vector store.
  auto *Vec = Constant::getNullValue(FixedVectorType::get(B.getInt32Ty(), 4));
  T.getInstructionCost(SI.get(), {Vec, Ptr}, Kind);
  EXPECT_EQ(nullptr, T.Context);
}
