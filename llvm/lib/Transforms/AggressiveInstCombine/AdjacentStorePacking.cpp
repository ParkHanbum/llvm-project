//===- AdjacentStorePacking.cpp - Pack adjacent constant stores -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/AggressiveInstCombine/AdjacentStorePacking.h"
#include "AggressiveInstCombineInternal.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/ValueHandle.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/Local.h"
#include <algorithm>

using namespace llvm;

#define DEBUG_TYPE "adjacent-store-packing"

STATISTIC(NumStorePacks, "Number of adjacent integer store packs formed");
STATISTIC(NumStoresPackedAway, "Net number of stores removed by packing");

static cl::opt<unsigned> MaxStorePackScan(
    "adjacent-store-packing-max-scan", cl::init(64), cl::Hidden,
    cl::desc(
        "Maximum number of intervening instructions to scan per store pack"));

namespace {
/// Combine adjacent stores of integer constants in a single basic block.
/// Use a fresh packer per block to keep the alias cache local to it.
class AdjacentStorePacker {
public:
  AdjacentStorePacker(const DataLayout &DL, TargetTransformInfo &TTI,
                      AliasAnalysis &AA, AssumptionCache &AC, DominatorTree &DT)
      : DL(DL), TTI(TTI), BatchAA(AA), AC(AC), DT(DT) {}

  /// Return true if any stores in BB were combined.
  bool run(BasicBlock &BB);

private:
  /// A simple store of an integer constant and its byte offset from the base.
  struct StoreAtOffset {
    StoreInst *Store;
    int64_t Offset;

    unsigned sizeInBytes(const DataLayout &DL) const {
      return DL.getTypeStoreSize(Store->getValueOperand()->getType())
          .getFixedValue();
    }
  };

  struct StorePack {
    // Parts are in address order. InsertBefore is last in program order.
    ArrayRef<StoreAtOffset> Parts;
    unsigned Bytes;
    StoreInst *InsertBefore = nullptr;

    Align getAlignment() const {
      return std::max(Parts.front().Store->getAlign(), Align(Bytes));
    }
  };

  using StoreMap = SmallMapVector<Value *, SmallVector<StoreAtOffset, 4>, 4>;

  StoreMap collectStores(BasicBlock &BB) const;
  SmallVector<StorePack, 4> selectStorePacks(StoreMap &StoresByBase);
  std::optional<StorePack> findBestStorePack(ArrayRef<StoreAtOffset> Remaining);
  std::optional<StorePack> extendStorePack(const StorePack &Pack,
                                           const StoreAtOffset &Part) const;
  InstructionCost getStorePackSavings(const StorePack &Pack) const;
  StoreInst *getStorePackInsertionPoint(ArrayRef<StoreAtOffset> Parts);
  void emitStorePack(const StorePack &Pack) const;

  const DataLayout &DL;
  TargetTransformInfo &TTI;
  BatchAAResults BatchAA;
  AssumptionCache &AC;
  DominatorTree &DT;
};
} // namespace

// Return the last store in program order if the others can sink to it.
StoreInst *
AdjacentStorePacker::getStorePackInsertionPoint(ArrayRef<StoreAtOffset> Parts) {
  auto Stores = llvm::map_range(Parts, &StoreAtOffset::Store);
  auto [First, Last] = std::minmax_element(
      Stores.begin(), Stores.end(),
      [](StoreInst *A, StoreInst *B) { return A->comesBefore(B); });

  SmallVector<MemoryLocation, 4> Written;
  Written.push_back(MemoryLocation::get(*First).getWithoutAATags());
  unsigned ScanLength = 0;
  for (Instruction &I :
       make_range(std::next((*First)->getIterator()), (*Last)->getIterator())) {
    if (isa<DbgInfoIntrinsic>(I))
      continue;
    if (++ScanLength > MaxStorePackScan || I.isAtomic() || I.maySynchronize() ||
        I.isLifetimeStartOrEnd() ||
        !isGuaranteedToTransferExecutionToSuccessor(&I))
      return nullptr;
    if (!I.mayReadOrWriteMemory())
      continue;
    // Pack members cover disjoint bytes. Only intervening accesses outside
    // the pack need to be checked against the stores seen so far.
    if (auto *SI = dyn_cast<StoreInst>(&I);
        SI && llvm::is_contained(Stores, SI)) {
      Written.push_back(MemoryLocation::get(SI).getWithoutAATags());
      continue;
    }
    for (const MemoryLocation &Loc : Written)
      if (isModOrRefSet(BatchAA.getModRefInfo(&I, Loc)))
        return nullptr;
  }
  return *Last;
}

// The packed value is a constant, so only the store costs contribute.
InstructionCost
AdjacentStorePacker::getStorePackSavings(const StorePack &Pack) const {
  constexpr auto Kind = TTI::TCK_RecipThroughput;
  InstructionCost OldCost = 0;
  for (const StoreAtOffset &Part : Pack.Parts)
    OldCost += TTI.getInstructionCost(Part.Store, Kind);

  auto *Start = Pack.Parts.front().Store;
  auto *Ty = IntegerType::get(Start->getContext(), 8 * Pack.Bytes);
  unsigned AS = Start->getPointerAddressSpace();
  return OldCost - TTI.getMemoryOpCost(Instruction::Store, Ty,
                                       Pack.getAlignment(), AS, Kind);
}

// Extend the pack by one store in address order.
std::optional<AdjacentStorePacker::StorePack>
AdjacentStorePacker::extendStorePack(const StorePack &Pack,
                                     const StoreAtOffset &Part) const {
  int64_t StartOffset = Pack.Parts.front().Offset;
  // Use unsigned subtraction so even distant signed offsets are safe.
  if (uint64_t(Part.Offset) - uint64_t(StartOffset) != Pack.Bytes)
    return std::nullopt;

  unsigned Bytes = Pack.Bytes + Part.sizeInBytes(DL);
  if (!DL.fitsInLegalInteger(8 * Bytes))
    return std::nullopt;

  return StorePack{ArrayRef(Pack.Parts.begin(), &Part + 1), Bytes};
}

// Find the pack starting at Remaining.front() with the greatest estimated
// savings. Prefer a wider pack when two candidates save the same cost.
std::optional<AdjacentStorePacker::StorePack>
AdjacentStorePacker::findBestStorePack(ArrayRef<StoreAtOffset> Remaining) {
  auto Unexamined = Remaining;
  const StoreAtOffset &Start = Unexamined.consume_front();
  StorePack Candidate{Start, Start.sizeInBytes(DL)};
  std::optional<StorePack> Best;
  InstructionCost BestSavings = 0;

  while (!Unexamined.empty()) {
    const StoreAtOffset &Part = Unexamined.consume_front();
    auto Next = extendStorePack(Candidate, Part);
    if (!Next)
      break;
    Candidate = *Next;
    if (!isPowerOf2_32(Candidate.Bytes))
      continue;

    Align Alignment(Candidate.Bytes);
    if (Start.Store->getAlign() < Alignment &&
        getKnownAlignment(Start.Store->getPointerOperand(), DL, Start.Store,
                          &AC, &DT) < Alignment)
      break;

    InstructionCost Savings = getStorePackSavings(Candidate);
    if (!Savings.isValid() || Savings < BestSavings)
      continue;

    StoreInst *InsertBefore = getStorePackInsertionPoint(Candidate.Parts);
    if (!InsertBefore)
      break;

    Best = StorePack{Candidate.Parts, Candidate.Bytes, InsertBefore};
    BestSavings = Savings;
  }
  return Best;
}

SmallVector<AdjacentStorePacker::StorePack, 4>
AdjacentStorePacker::selectStorePacks(StoreMap &StoresByBase) {
  SmallVector<StorePack, 4> Packs;
  for (auto &[Base, Stores] : StoresByBase) {
    if (Stores.size() < 2)
      continue;

    // For stores in program order A, B, C, D, sorting by address gives:
    //
    // Byte offset: 0     1     2     3     4     5
    // Stores:      |  D  |  A  |     B     |  C  |
    // Type:          i8    i8       i16      i8
    //
    // Remaining = [D, A, B, C]. D comes first by address but executes
    // last, so if [D, A, B] wins, its four-byte store goes at D.
    llvm::stable_sort(Stores, [](const auto &A, const auto &B) {
      return A.Offset < B.Offset;
    });

    ArrayRef<StoreAtOffset> Remaining = Stores;
    while (Remaining.size() > 1) {
      auto Best = findBestStorePack(Remaining);
      if (!Best) {
        // No pack starts at the first store. Skip only that store, since
        // a later store may still start a valid pack.
        //
        // For example, A overlaps B, but B and C can still be packed.
        //
        // Byte offset: 2       4       6       8
        //              |------ A ------|
        //                      |-- B --|-- C --|
        Remaining = Remaining.drop_front();
        continue;
      }

      Packs.push_back(*Best);
      Remaining = Remaining.drop_front(Best->Parts.size());
    }
  }
  return Packs;
}

AdjacentStorePacker::StoreMap
AdjacentStorePacker::collectStores(BasicBlock &BB) const {
  StoreMap StoresByBase;
  for (Instruction &I : BB) {
    auto *Store = dyn_cast<StoreInst>(&I);
    if (!Store || !Store->isSimple() ||
        Store->getMetadata(LLVMContext::MD_nontemporal))
      continue;

    auto *C = dyn_cast<ConstantInt>(Store->getValueOperand());
    if (!C || !DL.typeSizeEqualsStoreSize(C->getType()) ||
        C->getBitWidth() >= 64)
      continue;

    Value *Ptr = Store->getPointerOperand();
    int64_t Offset;
    Value *Base = GetPointerBaseWithConstantOffset(Ptr, Offset, DL,
                                                   /*AllowNonInbounds=*/false);
    if (Base->getType() == Ptr->getType() && !Base->isSwiftError())
      StoresByBase[Base].push_back({Store, Offset});
  }
  return StoresByBase;
}

void AdjacentStorePacker::emitStorePack(const StorePack &Pack) const {
  APInt Packed = APInt::getZeroWidth();
  for (const StoreAtOffset &Part : Pack.Parts) {
    const APInt &V =
        cast<ConstantInt>(Part.Store->getValueOperand())->getValue();
    Packed = DL.isLittleEndian() ? V.concat(Packed) : Packed.concat(V);
  }

  IRBuilder<> B(Pack.InsertBefore);
  Value *Ptr = Pack.Parts.front().Store->getPointerOperand();
  auto *Store =
      B.CreateAlignedStore(B.getInt(Packed), Ptr, Pack.getAlignment());

  // Only the first address is needed by the new store.
  SmallVector<WeakTrackingVH, 4> DeadPtrs;
  for (const StoreAtOffset &Part : drop_begin(Pack.Parts))
    DeadPtrs.emplace_back(Part.Store->getPointerOperand());
  replacePartStores(Pack.Parts, Store);
  RecursivelyDeleteTriviallyDeadInstructionsPermissive(DeadPtrs);
  ++NumStorePacks;
  NumStoresPackedAway += Pack.Parts.size() - 1;
}

bool AdjacentStorePacker::run(BasicBlock &BB) {
  // StorePack::Parts refers to this storage until all packs have been emitted.
  StoreMap StoresByBase = collectStores(BB);
  auto Packs = selectStorePacks(StoresByBase);

  // Finish alias queries on the original accesses before replacing any pack.
  for (const auto &Pack : Packs)
    emitStorePack(Pack);
  return !Packs.empty();
}

PreservedAnalyses AdjacentStorePackingPass::run(Function &F,
                                                FunctionAnalysisManager &AM) {
  // Materializing a wider immediate can increase code size.
  if (F.hasOptSize())
    return PreservedAnalyses::all();

  const DataLayout &DL = F.getDataLayout();
  auto &AC = AM.getResult<AssumptionAnalysis>(F);
  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  auto &TTI = AM.getResult<TargetIRAnalysis>(F);
  auto &AA = AM.getResult<AAManager>(F);
  bool Changed = false;
  for (BasicBlock &BB : F)
    if (DT.isReachableFromEntry(&BB))
      Changed |= AdjacentStorePacker(DL, TTI, AA, AC, DT).run(BB);

  if (!Changed)
    return PreservedAnalyses::all();

  PreservedAnalyses PA;
  PA.preserveSet<CFGAnalyses>();
  return PA;
}
