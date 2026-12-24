#include "llvm/CodeGen/XRayCustomRegionFiltering.h"
#include "llvm/ADT/STLExtras.h"

#include "../../compiler-rt/include/xray/xray_custom_region_kind.h"

#include "llvm/ADT/DepthFirstIterator.h"
#include "llvm/ADT/EquivalenceClasses.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/Passes.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/InitializePasses.h"
#include "llvm/Transforms/Utils/XRayCustomRegionInstrumentation.h"

/* Remaining TODO:
 * - write tests that explicitly test removal/non-removal
 * - write a bit of documentation
 * - check if worklist is actually necessary or if one RPO pass suffices
 * - if worklist is necessary, verify that equality of dataflow facts is the
 * right condition to enqueue successors
 */

using namespace llvm;

using Stack = SmallVector<RegionInstanceId, 2>;
using DataflowFact = SmallDenseMap<XRayCustomRegionInfo, Stack>;

static bool assertConvergence(
    const MachineFunction &MF,
    SmallDenseMap<const MachineBasicBlock *, DataflowFact> &ROuts) {
  for (const auto &Block : MF) {
    if (const auto *BB = Block.getBasicBlock()) {
      if (isa<UnreachableInst>(BB->getTerminator())) {
        continue;
      }
    }

    auto CountIncoming = [](const DataflowFact &DF) {
      return count_if(DF,
                      [](const std::pair<XRayCustomRegionInfo, Stack> &Item) {
                        return !Item.second.empty();
                      });
    };

    if (Block.pred_size() > 0) {
      DataflowFact RIn = ROuts[*Block.pred_begin()];

      const auto IncomingCount = CountIncoming(RIn);

      for (const auto *Pred : drop_begin(Block.predecessors(), 1)) {
        const auto &PredRegions = ROuts[Pred];

        assert((IncomingCount == CountIncoming(PredRegions)) &&
               "Incoming edges have different number of open regions");

        for (const auto &[RegionInfo, IncomingInstanceStack] : PredRegions) {
          // since regions are well-formed, we expect all incoming edges to
          // have the same open regions
          auto OwnInstanceStackIt = RIn.find(RegionInfo);

          if (IncomingInstanceStack.empty()) {
            assert((OwnInstanceStackIt == RIn.end() ||
                    OwnInstanceStackIt->second.empty()) &&
                   "Block has an open region instance which a new incoming "
                   "edge does not have");
            continue; // skip this incoming edge
          }

          assert((OwnInstanceStackIt != RIn.end()) &&
                 "Incoming edge has an open region which others don't have");

          const Stack &OwnInstanceStack = OwnInstanceStackIt->second;

          assert((IncomingInstanceStack.size() == OwnInstanceStack.size()) &&
                 "Two incoming region instances with different stack heights");
        }
      }
    }
  }

  return true;
}

static RegionInstanceStorage analyzeRegionInstances(MachineFunction &MF) {
  RegionInstanceStorage InstanceStorage;

  SmallDenseMap<const MachineBasicBlock *, DataflowFact> ROuts;

  // initialize R_out with empty maps for all blocks
  for (const auto &Block : MF) {
    ROuts.insert(std::make_pair(&Block, DataflowFact()));
  }

  // start worklist with RPO for fast convergence
  // since we pop from the back, initialize it with regular PO
  auto PostOrder = post_order(&MF);
  SmallVector<MachineBasicBlock *, 4> Worklist(PostOrder.begin(),
                                               PostOrder.end());
  // remember which block is enqueued
  SmallPtrSet<MachineBasicBlock *, 4> Enqueued(Worklist.begin(),
                                               Worklist.end());

  while (!Worklist.empty()) {
    MachineBasicBlock *Block = Worklist.pop_back_val();
    DataflowFact RIn;

    if (Block->pred_size() > 0) {
      // merge incoming regions

      // ignore reflexive edges by filtering out predecessors == Block
      auto Preds = make_filter_range(
          Block->predecessors(),
          [=](const MachineBasicBlock *Pred) { return Pred != Block; });

      // initialize with incoming regions from first pred
      RIn = ROuts[*Preds.begin()];

      // skip first pred here
      for (const auto *Pred : drop_begin(Preds, 1)) {
        const auto &PredRegions = ROuts[Pred];
        for (const auto &[RegionInfo, IncomingInstanceStack] : PredRegions) {
          auto OwnInstanceStackIt = RIn.find(RegionInfo);

          if (IncomingInstanceStack.empty()) {
            continue; // skip this incoming edge
          }

          if (OwnInstanceStackIt == RIn.end()) {
            // RIn does not already have an open region instance for that
            // region, insert the incoming instance stack
            RIn.insert(std::make_pair(RegionInfo, IncomingInstanceStack));
          } else {
            // RIn already contains this open region instance, join it with the
            // new incoming

            const Stack &OwnInstanceStack = OwnInstanceStackIt->second;
            assert(
                (IncomingInstanceStack.size() == OwnInstanceStack.size()) &&
                "Two incoming region instances with different stack heights");

            for (const auto [OwnInstance, IncomingInstance] :
                 zip(OwnInstanceStack, IncomingInstanceStack)) {
              InstanceStorage.join(OwnInstance, IncomingInstance);
            }
          }
        }
      }
    }

    for (auto &I : *Block) {
      // handle entry/exit of region
      if (I.getOpcode() == TargetOpcode::PATCHABLE_CUSTOM_REGION_ENTER) {
        const auto RegionInfo = XRayCustomRegionInfo::fromRegionInfoGlobal(
            cast<GlobalVariable>(I.getOperand(0).getGlobal()));

        if (RegionInfo.getRegionKind() != INLINED_FUNCTION) {
          continue;
        }

        // new instance of region starts here
        RegionInstanceId NewInstanceId =
            InstanceStorage.newInstance(RegionInfo, &I);

        // create empty stack in RIn if this is the first instance
        auto &InstanceStack = RIn[RegionInfo];
        InstanceStack.push_back(NewInstanceId);
      } else if (I.getOpcode() == TargetOpcode::PATCHABLE_CUSTOM_REGION_EXIT) {
        const auto RegionInfo = XRayCustomRegionInfo::fromRegionInfoGlobal(
            cast<GlobalVariable>(I.getOperand(0).getGlobal()));

        if (RegionInfo.getRegionKind() != INLINED_FUNCTION) {
          continue;
        }

        // instance of region is closed here
        auto InstanceStackIt = RIn.find(RegionInfo);
        assert((InstanceStackIt != RIn.end() &&
                InstanceStackIt->second.size() > 0) &&
               "Exited region that was currently not open");

        // close instance by popping it from the stack for this region
        auto &InstanceStack = InstanceStackIt->second;
        RegionInstanceId ClosedInstanceId = InstanceStack.pop_back_val();
        RegionInstance &ClosedInstance = InstanceStorage[ClosedInstanceId];

        ClosedInstance.ExitProbes.insert(&I); // record exit probe
      } else {
        // add instructions to sets of all currently open regions
        // (does not include probe instructions themselves)
        for (const auto &[_, InstanceStack] : RIn) {
          // for each region, count instruction for every open instance
          for (const RegionInstanceId InstanceId : InstanceStack) {
            RegionInstance &Instance = InstanceStorage[InstanceId];
            Instance.Instructions.insert(&I);
          }
        }
      }
    }

    const auto PrevROut = ROuts.find(Block);
    assert((PrevROut != ROuts.end()) &&
           "Updating R_out for block with no previous R_out");

    bool Changed = PrevROut->second != RIn;
    // update ROut for this block
    PrevROut->second = std::move(RIn);

    if (Changed) {
      // if dataflow facts for this block were changed, enqueue all successors
      for (auto *Succ : Block->successors()) {
        if (Enqueued.insert(Succ).second) {
          // only put into worklist if it isn't already in there
          Worklist.push_back(Succ);
        }
      }
    }
  }

  // verify when DF has converged (only if assertions are on)
  assert(assertConvergence(MF, ROuts));

  return InstanceStorage;
}

static bool filterInlinedRegions(const RegionInstanceStorage &RegionInstances) {
  bool Modified = false;

  RegionInstances.forEachInstance([&Modified](RegionInstance &Instance) {
    const XRayInlinedFunctionInfo IFI =
        Instance.RegionInfo.getInlinedFunctionInfo();

    if (Instance.Instructions.size() < IFI.getInstructionThreshold() &&
        !IFI.alwaysInstrument()) {
      // remove region instance

      Instance.eraseFromParent();
      Modified = true;
    }
  });

  return Modified;
}

namespace llvm {

RegionInstance::RegionInstance(const XRayCustomRegionInfo RegionInfo,
                               MachineInstr *FirstEnter)
    : RegionInfo(RegionInfo), Invalidated(false) {
  EnterProbes.insert(FirstEnter);
}

bool RegionInstance::join(const RegionInstance &Other) {
  assert((RegionInfo == Other.RegionInfo) &&
         "Cannot join two region instance of different regions");

  assert((!Invalidated && !Other.Invalidated) &&
         "Cannot join invalidated region instances");

  // must be bitwise so all unions are always done
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wbitwise-instead-of-logical"
  return set_union(EnterProbes, Other.EnterProbes) |
         set_union(ExitProbes, Other.ExitProbes) |
         set_union(Instructions, Other.Instructions);
#pragma clang diagnostic pop
}

void RegionInstance::eraseFromParent() {
  invalidate();

  for (auto *I : EnterProbes) {
    if (I->shouldUpdateAdditionalCallInfo()) {
      I->getMF()->eraseAdditionalCallInfo(I);
    }
    I->eraseFromParent();
  }

  for (auto *I : ExitProbes) {
    if (I->shouldUpdateAdditionalCallInfo()) {
      I->getMF()->eraseAdditionalCallInfo(I);
    }
    I->eraseFromParent();
  }
}

void RegionInstance::invalidate() {
  assert(
      (!Invalidated) &&
      "Cannot invalidate region instance which has already been invalidated");
  Invalidated = true;
}

RegionInstanceId
RegionInstanceStorage::newInstance(const XRayCustomRegionInfo RegionInfo,
                                   MachineInstr *FirstEnter) {
  const RegionInstanceId Id = Storage.size();
  Storage.emplace_back(RegionInfo, FirstEnter);
  Eq.insert(Id);

  return Id;
}

RegionInstance &RegionInstanceStorage::operator[](const RegionInstanceId Id) {
  const auto Leader = Eq.findLeader(Id);
  const size_t Index = *Leader;
  auto &Instance = Storage[Index];
  assert((!Instance.Invalidated) &&
         "Cannot retrieve invalidated region instance");
  return Instance;
}

const RegionInstance &
RegionInstanceStorage::operator[](const RegionInstanceId Id) const {
  return const_cast<RegionInstanceStorage *>(this)->operator[](Id);
}

void RegionInstanceStorage::join(const RegionInstanceId A,
                                 const RegionInstanceId B) {
  const RegionInstanceId ALeader = Eq.getLeaderValue(A);
  const RegionInstanceId BLeader = Eq.getLeaderValue(B);

  if (ALeader == BLeader) {
    // this can happen in diamond shaped CFGs where one entry probe is
    // followed by one exit probe with branching in between.
    return;
  }

  Storage[ALeader].join(Storage[BLeader]); // join both instances into A

  const auto UnionLeader = Eq.unionSets(A, B);

  Storage[BLeader].invalidate(); // B is no longer valid

  assert(*UnionLeader == ALeader);
}

void RegionInstanceStorage::print(raw_ostream &OS) const {
  forEachInstance([&](const RegionInstance &Instance) {
    const size_t InstructionCount = Instance.Instructions.size();

    OS << Instance.RegionInfo.getRegionName() << ": " << InstructionCount
       << " instructions\n";
  });
}

AnalysisKey XRayInlinedRegionInstanceAnalysis::Key;

XRayInlinedRegionInstanceAnalysis::Result
XRayInlinedRegionInstanceAnalysis::run(
    MachineFunction &MF, [[maybe_unused]] MachineFunctionAnalysisManager &AM) {
  return analyzeRegionInstances(MF);
}

PreservedAnalyses
XRayInlinedRegionInstancePrinter::run(MachineFunction &MF,
                                      MachineFunctionAnalysisManager &AM) {
  AM.getResult<XRayInlinedRegionInstanceAnalysis>(MF).print(OS);
  return PreservedAnalyses::all();
}

PreservedAnalyses
XRayInlinedRegionFilterPass::run(MachineFunction &MF,
                                 MachineFunctionAnalysisManager &AM) {
  auto InstanceAnalysis = AM.getResult<XRayInlinedRegionInstanceAnalysis>(MF);
  return filterInlinedRegions(InstanceAnalysis) ? PreservedAnalyses::none()
                                                : PreservedAnalyses::all();
}
} // namespace llvm

// legacy passes since codegen still uses old pm
namespace {
class XRayInlinedRegionInstanceWrapperPass : public MachineFunctionPass {
public:
  static char ID;

  XRayInlinedRegionInstanceWrapperPass() : MachineFunctionPass(ID) {}

  RegionInstanceStorage &getRegionInstances() { return RegionInstances; }

protected:
  bool runOnMachineFunction(MachineFunction &MF) override {
    RegionInstances = analyzeRegionInstances(MF);
    return false;
  }

  RegionInstanceStorage RegionInstances;
};

class XRayInlinedRegionInstancePrinterLegacy : public MachineFunctionPass {
public:
  static char ID;

  XRayInlinedRegionInstancePrinterLegacy() : MachineFunctionPass(ID) {}

protected:
  bool runOnMachineFunction(MachineFunction &MF) override {
    getAnalysis<XRayInlinedRegionInstanceWrapperPass>()
        .getRegionInstances()
        .print(errs());
    return false;
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<XRayInlinedRegionInstanceWrapperPass>();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
};

class XRayInlinedRegionFilterLegacy : public MachineFunctionPass {
public:
  static char ID;

  XRayInlinedRegionFilterLegacy() : MachineFunctionPass(ID) {}

protected:
  bool runOnMachineFunction(MachineFunction &MF) override {
    auto &InstanceAnalysisPass =
        getAnalysis<XRayInlinedRegionInstanceWrapperPass>();
    return filterInlinedRegions(InstanceAnalysisPass.getRegionInstances());
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<XRayInlinedRegionInstanceWrapperPass>();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
};
} // namespace

INITIALIZE_PASS(XRayInlinedRegionInstanceWrapperPass,
                "xray-inlined-region-instance",
                "Collects instances of inlined XRay custom regions", false,
                true)
char XRayInlinedRegionInstanceWrapperPass::ID = 0;

INITIALIZE_PASS_BEGIN(
    XRayInlinedRegionInstancePrinterLegacy,
    "print-xray-inlined-region-instance",
    "Prints analysis results from xray-inlined-region-instance", false, false)
INITIALIZE_PASS_DEPENDENCY(XRayInlinedRegionInstanceWrapperPass)
INITIALIZE_PASS_END(XRayInlinedRegionInstancePrinterLegacy,
                    "print-xray-inlined-region-instance",
                    "Prints analysis results from xray-inlined-region-instance",
                    false, false)
char XRayInlinedRegionInstancePrinterLegacy::ID = 0;

char XRayInlinedRegionFilterLegacy::ID = 0;
char &llvm::XRayInlinedRegionsFilterID = XRayInlinedRegionFilterLegacy::ID;
INITIALIZE_PASS_BEGIN(
    XRayInlinedRegionFilterLegacy, "xray-inlined-region-filter",
    "Remove XRay custom regions originating from too short functions", false,
    false)
INITIALIZE_PASS_DEPENDENCY(XRayInlinedRegionInstanceWrapperPass)
INITIALIZE_PASS_END(
    XRayInlinedRegionFilterLegacy, "xray-inlined-region-filter",
    "Remove XRay custom regions originating from too short functions", false,
    false)
