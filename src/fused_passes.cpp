/* sirit-opt fused backend: the optimization pipelines, expressed directly as pass objects running
 * on the IR that sirit builds.
 *
 * This replaces spirv-tools' optimizer.cpp inside the fused library. spirv-tools declares the
 * `CreateXxxPass()` helpers as static members of `Optimizer` and implements them in
 * optimizer.cpp, which drags in build_module.h / ir_loader / the binary parser. Here we construct
 * the pass objects ourselves, so the fused library only ever links the passes it actually runs.
 *
 * The two lists mirror `RegisterPerformancePasses` (`spirv-opt -O`) and `RegisterSizePasses`
 * (`spirv-opt -Os`) one to one. Note `CreateLocalMultiStoreElimPass()` is `SSARewritePass` upstream.
 */

#include <cstdlib>
#include <memory>
#include <string>
#include <utility>

#include "source/opt/passes.h"
#include "source/opt/ir_context.h"
#include "source/opt/module.h"
#if defined(SIRIT_FUSED_LEAN)
#include "source/opcode.h"
#include "source/opt/instruction.h"
#endif

#include "fused_passes.h"

#if defined(SIRIT_FUSED_LEAN)
namespace spvtools::opt {
// The fused library only uses PrettyPrint for diagnostic messages.  The full
// implementation calls spvInstructionBinaryToText, which pulls in the binary
// disassembler and text parser; keep the diagnostic readable without that chain.
std::string Instruction::PrettyPrint(uint32_t) const {
    return spvOpcodeString(opcode_);
}
} // namespace spvtools::opt
#endif

namespace sirit_fused {

spvtools::opt::Pass::Status PassRunner::Run(spvtools::opt::IRContext* context) {
    using spvtools::opt::Pass;
    auto status = Pass::Status::SuccessWithoutChange;
    for (auto& pass : passes_) {
        const auto one_status = pass->Run(context);
        if (one_status == Pass::Status::Failure) {
            return one_status;
        }
        if (one_status == Pass::Status::SuccessWithChange) {
            status = one_status;
        }
        pass.reset(nullptr);
    }
    if (status == Pass::Status::SuccessWithChange) {
        context->module()->SetIdBound(context->module()->ComputeIdBound());
    }
    passes_.clear();
    return status;
}

namespace {

template <typename T, typename... Args>
std::unique_ptr<spvtools::opt::Pass> Make(Args&&... args) {
    return std::make_unique<T>(std::forward<Args>(args)...);
}

// Debug-only knob: SIRIT_FUSED_MAXPASS=<n> stops the pipeline after n passes.
int MaxPasses() {
    static const int limit = [] {
        const char* env = std::getenv("SIRIT_FUSED_MAXPASS");
        return env ? std::atoi(env) : 1000000;
    }();
    return limit;
}

} // namespace

void AddPerformancePasses(PassRunner& pm) {
    using namespace spvtools::opt;
    constexpr bool keep_interface = false;
    int added = 0;
    auto add = [&pm, &added](std::unique_ptr<spvtools::opt::Pass> pass) {
        if (added < MaxPasses()) {
            pm.AddPass(std::move(pass));
        }
        ++added;
    };

    add(Make<WrapOpKill>());
    add(Make<DeadBranchElimPass>());
    add(Make<MergeReturnPass>());
    add(Make<InlineExhaustivePass>());
    add(Make<EliminateDeadFunctionsPass>());
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<PrivateToLocalPass>());
    add(Make<LocalSingleBlockLoadStoreElimPass>());
    add(Make<LocalSingleStoreElimPass>());
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<ScalarReplacementPass>());
    add(Make<LocalAccessChainConvertPass>());
    add(Make<LocalSingleBlockLoadStoreElimPass>());
    add(Make<LocalSingleStoreElimPass>());
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<SSARewritePass>());
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<CCPPass>());
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<LoopUnroller>(true, 0));
    add(Make<DeadBranchElimPass>());
    add(Make<RedundancyEliminationPass>());
    add(Make<CombineAccessChains>());
    add(Make<SimplificationPass>());
    add(Make<ScalarReplacementPass>());
    add(Make<LocalAccessChainConvertPass>());
    add(Make<LocalSingleBlockLoadStoreElimPass>());
    add(Make<LocalSingleStoreElimPass>());
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<SSARewritePass>());
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<VectorDCE>());
    add(Make<DeadInsertElimPass>());
    add(Make<DeadBranchElimPass>());
    add(Make<SimplificationPass>());
    add(Make<IfConversion>());
    add(Make<CopyPropagateArrays>());
    add(Make<ReduceLoadSize>(0.9));
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<BlockMergePass>());
    add(Make<RedundancyEliminationPass>());
    add(Make<DeadBranchElimPass>());
    add(Make<BlockMergePass>());
    add(Make<SimplificationPass>());
}

void AddSizePasses(PassRunner& pm) {
    using namespace spvtools::opt;
    constexpr bool keep_interface = false;
    int added = 0;
    auto add = [&pm, &added](std::unique_ptr<spvtools::opt::Pass> pass) {
        if (added < MaxPasses()) {
            pm.AddPass(std::move(pass));
        }
        ++added;
    };

    add(Make<WrapOpKill>());
    add(Make<DeadBranchElimPass>());
    add(Make<MergeReturnPass>());
    add(Make<InlineExhaustivePass>());
    add(Make<EliminateDeadFunctionsPass>());
    add(Make<PrivateToLocalPass>());
    add(Make<ScalarReplacementPass>(0));
    add(Make<SSARewritePass>());
    add(Make<CCPPass>());
    add(Make<LoopUnroller>(true, 0));
    add(Make<DeadBranchElimPass>());
    add(Make<SimplificationPass>());
    add(Make<ScalarReplacementPass>(0));
    add(Make<LocalSingleStoreElimPass>());
    add(Make<IfConversion>());
    add(Make<SimplificationPass>());
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<DeadBranchElimPass>());
    add(Make<BlockMergePass>());
    add(Make<LocalAccessChainConvertPass>());
    add(Make<LocalSingleBlockLoadStoreElimPass>());
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<CopyPropagateArrays>());
    add(Make<VectorDCE>());
    add(Make<DeadInsertElimPass>());
    add(Make<EliminateDeadMembersPass>());
    add(Make<LocalSingleStoreElimPass>());
    add(Make<BlockMergePass>());
    add(Make<SSARewritePass>());
    add(Make<RedundancyEliminationPass>());
    add(Make<SimplificationPass>());
    add(Make<AggressiveDCEPass>(keep_interface, false));
    add(Make<CFGCleanupPass>());
}

} // namespace sirit_fused
