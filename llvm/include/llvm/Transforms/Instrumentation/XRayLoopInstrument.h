#ifndef LLVM_XRAYLOOPINSTRUMENT_H
#define LLVM_XRAYLOOPINSTRUMENT_H

#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Transforms/Scalar/LoopPassManager.h"

namespace llvm {

/**
 * Pass that instruments loop bodies of loops with the llvm.loop.xray.instrument
 * metadata.
 */
class XRayLoopInstrumentPass
    : public RequiredPassInfoMixin<XRayLoopInstrumentPass> {
public:
  PreservedAnalyses run(Loop &L, LoopAnalysisManager &,
                        LoopStandardAnalysisResults &, LPMUpdater &);
};

} // namespace llvm

#endif // LLVM_XRAYLOOPINSTRUMENT_H
