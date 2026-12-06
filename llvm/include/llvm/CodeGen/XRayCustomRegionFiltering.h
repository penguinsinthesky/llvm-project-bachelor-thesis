#ifndef LLVM_XRAYCUSTOMREGIONFILTERING_H
#define LLVM_XRAYCUSTOMREGIONFILTERING_H

#include "llvm/ADT/EquivalenceClasses.h"
#include "llvm/CodeGen/MachineFunctionAnalysisManager.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Transforms/Utils/XRayCustomRegionInstrumentation.h"

namespace llvm {

typedef unsigned RegionInstanceId;

struct RegionInstance {
  XRayCustomRegionInfo RegionInfo;
  SmallPtrSet<MachineInstr *, 2> EnterProbes;
  SmallPtrSet<MachineInstr *, 2> ExitProbes;
  SmallPtrSet<const MachineInstr *, 16> Instructions;

  explicit RegionInstance(XRayCustomRegionInfo RegionInfo,
                          MachineInstr *FirstEnter);

  bool join(const RegionInstance &Other);

  void eraseFromParent();

private:
  bool Invalidated;

  void invalidate();

  friend class RegionInstanceStorage;
};

class RegionInstanceStorage {
public:
  RegionInstanceId newInstance(XRayCustomRegionInfo RegionInfo,
                               MachineInstr *FirstEnter);

  RegionInstance &operator[](RegionInstanceId Id);

  const RegionInstance &operator[](RegionInstanceId Id) const;

  void join(RegionInstanceId A, RegionInstanceId B);

  template <typename FuncT> void forEachInstance(FuncT Consumer) {
    for (auto *I : Eq) {
      if (!I->isLeader()) {
        continue;
      }

      const RegionInstanceId Index = I->getData();
      RegionInstance &Instance = Storage[Index];
      assert(!Instance.Invalidated && "Invalidated region cannot be leader");
      Consumer(Instance);
    }
  }

  template <typename FuncT> void forEachInstance(FuncT Consumer) const {
    const_cast<RegionInstanceStorage *>(this)->forEachInstance(Consumer);
  }

  void print(raw_ostream &OS) const;

private:
  EquivalenceClasses<RegionInstanceId> Eq;
  SmallVector<RegionInstance, 4> Storage;
};

class XRayInlinedRegionInstanceAnalysis
    : public AnalysisInfoMixin<XRayInlinedRegionInstanceAnalysis> {
public:
  using Result = RegionInstanceStorage;

  static AnalysisKey Key;

  XRayInlinedRegionInstanceAnalysis() = default;

  Result run(MachineFunction &MF, MachineFunctionAnalysisManager &AM);
};

class XRayInlinedRegionInstancePrinter
    : public RequiredPassInfoMixin<XRayInlinedRegionInstancePrinter> {
  raw_ostream &OS;

public:
  explicit XRayInlinedRegionInstancePrinter(raw_ostream &OS) : OS(OS) {}

  PreservedAnalyses run(MachineFunction &MF,
                        MachineFunctionAnalysisManager &AM);
};

class XRayInlinedRegionFilterPass
    : public RequiredPassInfoMixin<XRayInlinedRegionFilterPass> {
public:
  XRayInlinedRegionFilterPass() = default;

  PreservedAnalyses run(MachineFunction &MF,
                        MachineFunctionAnalysisManager &AM);
};

} // namespace llvm

#endif // LLVM_XRAYCUSTOMREGIONFILTERING_H
