#pragma once

#include <memory>
#include <vector>

#include "source/opt/pass.h"

namespace spvtools {
namespace opt {
class IRContext;
} // namespace opt
} // namespace spvtools

namespace sirit_fused {

/// Minimal pass runner matching PassManager::Run for the fused path: no print-all
/// disassembly, no post-pass validation, no timer report. Keeping our own pass list avoids
/// linking PassManager::Run, which unconditionally references SpirvTools/validator.
class PassRunner {
public:
    void AddPass(std::unique_ptr<spvtools::opt::Pass> pass) {
        passes_.push_back(std::move(pass));
    }

    spvtools::opt::Pass::Status Run(spvtools::opt::IRContext* context);

private:
    std::vector<std::unique_ptr<spvtools::opt::Pass>> passes_;
};

/// Pass pipeline equivalent to `spirv-opt -O` (SPIRV-Tools RegisterPerformancePasses).
void AddPerformancePasses(PassRunner& pass_manager);

/// Pass pipeline equivalent to `spirv-opt -Os` (SPIRV-Tools RegisterSizePasses).
void AddSizePasses(PassRunner& pass_manager);

} // namespace sirit_fused
