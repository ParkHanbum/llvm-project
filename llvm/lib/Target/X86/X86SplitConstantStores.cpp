//===- X86SplitConstantStores.cpp - Split constant vector stores ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A constant pool load and an XMM store can overlap other loads and stores.
// Once the surrounding instructions are known, two scalar stores may use a
// less contended resource or shorten a critical load-to-store dependency.
//
//===----------------------------------------------------------------------===//

#include "X86.h"
#include "X86InstrInfo.h"
#include "X86Subtarget.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/CodeGen/MachineConstantPool.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/MachineTraceMetrics.h"
#include "llvm/CodeGen/TargetSchedule.h"
#include "llvm/IR/Constants.h"
#include "llvm/InitializePasses.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/MathExtras.h"

using namespace llvm;

#define DEBUG_TYPE "x86-split-constant-stores"

namespace {
struct ScalarStore {
  int64_t Value = 0;
  Register Reg;

  unsigned getStoreOpcode() const {
    return isInt<32>(Value) ? X86::MOV64mi32 : X86::MOV64mr;
  }

  unsigned getMaterializationOpcode() const {
    if (Reg || isInt<32>(Value))
      return 0;
    return isUInt<32>(Value) ? X86::MOV32ri64 : X86::MOV64ri;
  }
};

class X86SplitConstantStoresLegacy : public MachineFunctionPass {
public:
  static char ID;
  X86SplitConstantStoresLegacy() : MachineFunctionPass(ID) {}

  StringRef getPassName() const override { return "X86 Split Constant Stores"; }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    AU.addPreserved<MachineTraceMetricsWrapperPass>();
    AU.addRequired<MachineTraceMetricsWrapperPass>();
    MachineFunctionPass::getAnalysisUsage(AU);
  }

  bool runOnMachineFunction(MachineFunction &MF) override;
};
} // end anonymous namespace

char X86SplitConstantStoresLegacy::ID = 0;
INITIALIZE_PASS_BEGIN(X86SplitConstantStoresLegacy, DEBUG_TYPE,
                      "X86 Split Constant Stores", false, false)
INITIALIZE_PASS_DEPENDENCY(MachineTraceMetricsWrapperPass)
INITIALIZE_PASS_END(X86SplitConstantStoresLegacy, DEBUG_TYPE,
                    "X86 Split Constant Stores", false, false)

FunctionPass *llvm::createX86SplitConstantStoresLegacyPass() {
  return new X86SplitConstantStoresLegacy();
}

static bool isSimpleAccess(const MachineInstr &MI) {
  if (MI.isBundled() || !MI.hasOneMemOperand() || MI.getPreInstrSymbol() ||
      MI.getPostInstrSymbol())
    return false;
  const MachineMemOperand &MMO = **MI.memoperands_begin();
  return MMO.getSize() == LocationSize::precise(16) && !MMO.isVolatile() &&
         !MMO.isAtomic() && !MMO.isNonTemporal() && MMO.getAddrSpace() == 0;
}

// Match a plain RIP-relative pool load with one unmasked XMM store in
// the same block. Both scalar displacements must be encodable.
static MachineInstr *getConstantLoad(MachineInstr &Store,
                                     MachineRegisterInfo &MRI) {
  if (!Store.mayStore() || Store.getNumOperands() != X86::AddrNumOperands + 1 ||
      !isSimpleAccess(Store))
    return nullptr;
  const MachineOperand &Src = Store.getOperand(X86::AddrNumOperands);
  if (!Src.isReg() || !Src.getReg().isVirtual() || Src.getSubReg() ||
      Src.isUndef() || !MRI.hasOneNonDBGUse(Src.getReg()))
    return nullptr;

  MachineInstr *Load = MRI.getVRegDef(Src.getReg());
  if (!Load || Load->getParent() != Store.getParent() ||
      !X86::isVectorLoadStorePair(Load->getOpcode(), Store.getOpcode()) ||
      !isSimpleAccess(*Load) || Load->getOperand(0).getSubReg())
    return nullptr;

  const MachineOperand &Base = Load->getOperand(1 + X86::AddrBaseReg);
  const MachineOperand &CPI = Load->getOperand(1 + X86::AddrDisp);
  if (!CPI.isCPI() || CPI.getTargetFlags() || !Base.isReg() ||
      Base.getReg() != X86::RIP ||
      Load->getOperand(1 + X86::AddrSegmentReg).getReg() ||
      Store.getOperand(X86::AddrSegmentReg).getReg())
    return nullptr;

  const MachineOperand &Disp = Store.getOperand(X86::AddrDisp);
  if (!Disp.isImm() || !isInt<32>(Disp.getImm()) ||
      !isInt<32>(Disp.getImm() + 8))
    return nullptr;
  return Load;
}

// The constant pool may represent the two i64s as a vector of bytes. Read
// fully defined integer elements in X86 byte order, independent of the host.
static bool getStoreValues(const MachineInstr &Load, ScalarStore (&Stores)[2]) {
  const auto *C =
      dyn_cast_or_null<ConstantDataVector>(X86::getConstantFromPool(Load, 1));
  if (!C || !C->getElementType()->isIntegerTy() ||
      C->getType()->getPrimitiveSizeInBits() != 128)
    return false;

  APInt Bits(128, 0);
  unsigned Width = C->getElementType()->getIntegerBitWidth();
  for (unsigned I = 0; I != C->getNumElements(); ++I)
    Bits.insertBits(C->getElementAsInteger(I), I * Width, Width);
  Stores[0].Value = Bits.extractBits(64, 0).getSExtValue();
  Stores[1].Value = Bits.extractBits(64, 64).getSExtValue();
  return true;
}

static bool shouldSplit(MachineInstr &Load, MachineInstr &Store,
                        ArrayRef<ScalarStore> Stores, const X86InstrInfo &TII,
                        const TargetSchedModel &Model,
                        MachineTraceMetrics &Traces) {
  const MCSchedClassDesc *Remove[] = {Model.resolveSchedClass(&Load),
                                      Model.resolveSchedClass(&Store)};
  SmallVector<const MCSchedClassDesc *, 4> Add;
  auto AddOpcode = [&](unsigned Opc) {
    unsigned SC = TII.get(Opc).getSchedClass();
    Add.push_back(Model.getMCSchedModel()->getSchedClassDesc(SC));
  };
  for (auto [I, S] : enumerate(Stores)) {
    // Equal halves share a single materialization.
    if (unsigned Opc = S.getMaterializationOpcode();
        Opc && (I == 0 || S.Value != Stores[0].Value))
      AddOpcode(Opc);
    AddOpcode(S.getStoreOpcode());
  }
  auto Invalid = [](const MCSchedClassDesc *SC) {
    return !SC || !SC->isValid() || SC->isVariant();
  };
  if (any_of(Add, Invalid) || any_of(Remove, Invalid))
    return false;

  auto *E = Traces.getEnsemble(MachineTraceStrategy::TS_MinInstrCount);
  auto Trace = E->getTrace(Store.getParent());
  unsigned Before = Trace.getResourceLength();
  unsigned After = Trace.getResourceLength({}, Add, Remove);
  LLVM_DEBUG(dbgs() << "X86 constant store resources " << Before << " -> "
                    << After << '\n');
  if (After != Before)
    return After < Before;

  // On a tie, keep the vector store unless we can remove a critical load
  // without adding any instructions. A store waiting for its address may
  // hide the entire latency of the load.
  return Add.size() == 2 && !Trace.getInstrSlack(Load) &&
         !Trace.getInstrSlack(Store) &&
         Trace.getInstrCycles(Store).Depth > Trace.getInstrCycles(Load).Depth;
}

static void emitStores(MachineInstr &Store, ArrayRef<ScalarStore> Stores,
                       const X86InstrInfo &TII) {
  MachineBasicBlock &MBB = *Store.getParent();
  MachineFunction &MF = *MBB.getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const MachineMemOperand *MMO = *Store.memoperands_begin();
  Register FirstReg;
  for (auto [I, S] : enumerate(Stores)) {
    Register Reg = S.Reg;
    if (I && S.Value == Stores[0].Value) {
      Reg = FirstReg;
    } else if (unsigned Opc = S.getMaterializationOpcode()) {
      Reg = MRI.createVirtualRegister(&X86::GR64RegClass);
      BuildMI(MBB, Store, Store.getDebugLoc(), TII.get(Opc), Reg)
          .addImm(S.Value);
    } else if (Reg) {
      MRI.clearKillFlags(Reg);
    }

    if (!I)
      FirstReg = Reg;
    int64_t Offset = I * 8;
    auto MIB =
        BuildMI(MBB, Store, Store.getDebugLoc(), TII.get(S.getStoreOpcode()));
    for (unsigned J = 0; J != X86::AddrNumOperands; ++J) {
      MachineOperand MO = Store.getOperand(J);
      if (J == X86::AddrDisp)
        MO.setImm(MO.getImm() + Offset);
      if (I == 0 && MO.isReg())
        MO.setIsKill(false);
      MIB.add(MO);
    }
    if (Reg)
      MIB.addReg(Reg);
    else
      MIB.addImm(S.Value);
    MIB.addMemOperand(MF.getMachineMemOperand(MMO, Offset, 8));
  }
}

static bool splitConstantStores(MachineFunction &MF,
                                MachineTraceMetrics &Traces) {
  const auto &ST = MF.getSubtarget<X86Subtarget>();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  if (!ST.is64Bit() || !ST.hasSSE2() || !MRI.isSSA() ||
      MF.getFunction().hasOptSize() || MF.getConstantPool()->isEmpty())
    return false;

  TargetSchedModel Model;
  Model.init(&ST);
  if (!Model.hasInstrSchedModel())
    return false;

  const X86InstrInfo &TII = *ST.getInstrInfo();
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    // Reuse already materialized constants in this block. Avoid extending
    // their live ranges across a call.
    SmallDenseMap<int64_t, Register, 4> Available;
    for (MachineInstr &Store : make_early_inc_range(MBB)) {
      if (Store.isCall())
        Available.clear();
      if (Store.getOpcode() == X86::MOV64ri ||
          Store.getOpcode() == X86::MOV32ri64) {
        const MachineOperand &Dst = Store.getOperand(0);
        const MachineOperand &Imm = Store.getOperand(1);
        if (Imm.isImm() && !Imm.getTargetFlags() && !Dst.isDead() &&
            Dst.getReg().isVirtual() && !Dst.getSubReg()) {
          int64_t Value = Imm.getImm();
          if (Store.getOpcode() == X86::MOV32ri64)
            Value = static_cast<uint32_t>(Value);
          Available[Value] = Dst.getReg();
        }
        continue;
      }

      MachineInstr *Load = getConstantLoad(Store, MRI);
      if (!Load)
        continue;
      ScalarStore Stores[2];
      if (!getStoreValues(*Load, Stores))
        continue;
      for (ScalarStore &S : Stores)
        if (!isInt<32>(S.Value))
          S.Reg = Available.lookup(S.Value);
      if (!shouldSplit(*Load, Store, Stores, TII, Model, Traces))
        continue;

      Traces.invalidate(&MBB);
      emitStores(Store, Stores, TII);
      MRI.markUsesInDebugValueAsUndef(Load->getOperand(0).getReg());
      Store.eraseFromParent();
      Load->eraseFromParent();
      Changed = true;
    }
  }
  // A pool entry can still have loads elsewhere in the function.
  if (Changed)
    MF.getConstantPool()->removeUnusedConstants(MF);
  return Changed;
}

bool X86SplitConstantStoresLegacy::runOnMachineFunction(MachineFunction &MF) {
  if (skipFunction(MF.getFunction()))
    return false;
  auto &Traces = getAnalysis<MachineTraceMetricsWrapperPass>().getMTM();
  return splitConstantStores(MF, Traces);
}

PreservedAnalyses
X86SplitConstantStoresPass::run(MachineFunction &MF,
                                MachineFunctionAnalysisManager &MFAM) {
  if (!splitConstantStores(MF, MFAM.getResult<MachineTraceMetricsAnalysis>(MF)))
    return PreservedAnalyses::all();
  auto PA = getMachineFunctionPassPreservedAnalyses();
  PA.preserveSet<CFGAnalyses>();
  PA.preserve<MachineTraceMetricsAnalysis>();
  return PA;
}
