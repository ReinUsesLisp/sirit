/* sirit fused optimization backend: rebuilds sirit's streamed output as SPIRV-Tools IR,
 * runs optimization passes on that IR, and encodes SPIR-V once at the end.
 *
 * Operand kinds (id / literal / string) are recorded by sirit while emitting, so no grammar
 * table inference is needed. The pre-optimization module is first encoded to SPIR-V words
 * and parsed back through the official BuildModule to get the same def-use / module
 * invariants as the binary parser before running the optimization pipeline.
 */

#include <cstdlib>
#include <cstdio>
#include <memory>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "sirit/sirit.h"

#include "source/opt/basic_block.h"
#include "source/opt/function.h"
#include "source/operand.h"
#include "source/opt/instruction.h"
#include "source/opt/ir_context.h"
#include "source/opt/module.h"
#include "source/opt/build_module.h"
#include "source/util/string_utils.h"

#include "fused_passes.h"

#include "common_types.h"
#include "stream.h"

namespace Sirit {

namespace {

struct RawInst {
    spv::Op op{spv::Op::OpNop};
    u32 type_id{};
    u32 result_id{};
    std::vector<std::pair<spv_operand_type_t, std::vector<u32>>> operands;
};

/// Turns a word buffer (plus the word classification recorded while emitting) into raw
/// instructions. No grammar lookup, no validation: the words are already correct by
/// construction.
void Decode(std::span<const u32> words, const std::vector<WordKind>& kinds,
            const std::vector<u32>& starts, std::vector<RawInst>& out) {
    const size_t count = words.size();
    size_t start_index = 0;
    size_t i = 0;
    while (i < count) {
        const u32 word0 = words[i];
        const u32 num_words = word0 >> 16;
        if (num_words == 0 || i + num_words > count) {
            break;
        }
        RawInst inst;
        inst.op = static_cast<spv::Op>(word0 & 0xffffu);

        size_t header = 0;
        while (header < 3 && header < num_words && i + header < count &&
               kinds[i + header] == WordKind::Header) {
            ++header;
        }
        if (header == 3) {
            inst.type_id = words[i + 1];
            inst.result_id = words[i + 2];
        } else if (header == 2) {
            inst.result_id = words[i + 1];
        } else if (inst.op == spv::Op::OpLabel && num_words >= 2) {
            // AddLabel writes the label id as a plain literal word; it is the block id, not an
            // operand.
            inst.result_id = words[i + 1];
            header = 2;
        }

        const size_t body = i + (header == 0 ? 1 : header);
        const size_t end = i + num_words;

        while (start_index < starts.size() && starts[start_index] < body) {
            ++start_index;
        }
        while (start_index < starts.size() && starts[start_index] < end) {
            const u32 first = starts[start_index];
            const u32 limit =
                (start_index + 1 < starts.size()) ? starts[start_index + 1] : static_cast<u32>(end);
            const u32 last = limit < end ? limit : static_cast<u32>(end);
            const WordKind kind = kinds[first];
            spv_operand_type_t type = SPV_OPERAND_TYPE_LITERAL_INTEGER;
            switch (kind) {
            case WordKind::Id:
                type = SPV_OPERAND_TYPE_ID;
                break;
            case WordKind::String:
                type = SPV_OPERAND_TYPE_LITERAL_STRING;
                break;
            default:
                type = (last - first) > 1 ? SPV_OPERAND_TYPE_TYPED_LITERAL_NUMBER
                                           : SPV_OPERAND_TYPE_LITERAL_INTEGER;
                break;
            }
            inst.operands.emplace_back(
                type, std::vector<u32>(words.begin() + first, words.begin() + last));
            ++start_index;
        }
        out.push_back(std::move(inst));
        i = end;
    }
}

std::unique_ptr<spvtools::opt::Instruction> Make(spvtools::opt::IRContext* ctx, const RawInst& raw) {
    spvtools::opt::Instruction::OperandList operands;
    operands.reserve(raw.operands.size());
    for (const auto& operand : raw.operands) {
        operands.emplace_back(operand.first, operand.second.begin(), operand.second.end());
    }
    return std::make_unique<spvtools::opt::Instruction>(ctx, raw.op, raw.type_id, raw.result_id,
                                                       operands);
}

/// Writes one instruction as SPIR-V words straight from the IR.
///
/// spirv-tools' `Instruction::ToBinary` re-derives the operand pattern from the grammar tables
/// because it must handle text->binary conversion. On this path every operand already holds its
/// final words (they came from sirit, or from a pass that built them), so a plain concatenation is
/// exact - and it keeps the grammar/encoder out of the fused library.
void AppendInst(std::vector<u32>& out, const spvtools::opt::Instruction& inst, u32& max_id) {
    u32 num_words = 1;
    const u32 type_id = inst.type_id();
    const u32 result_id = inst.result_id();
    if (type_id != 0) {
        ++num_words;
    }
    if (result_id != 0) {
        ++num_words;
    }
    for (uint32_t i = 0; i < inst.NumInOperands(); ++i) {
        num_words += static_cast<u32>(inst.GetInOperand(i).words.size());
    }

    out.push_back(static_cast<u32>(inst.opcode()) | (num_words << 16));
    if (type_id != 0) {
        out.push_back(type_id);
        max_id = std::max(max_id, type_id);
    }
    if (result_id != 0) {
        out.push_back(result_id);
        max_id = std::max(max_id, result_id);
    }
    for (uint32_t i = 0; i < inst.NumInOperands(); ++i) {
        const spvtools::opt::Operand& operand = inst.GetInOperand(i);
        for (const u32 word : operand.words) {
            out.push_back(word);
        }
        if (spvIsIdType(operand.type)) {
            for (const u32 word : operand.words) {
                max_id = std::max(max_id, word);
            }
        }
    }
}

void EncodeModule(spvtools::opt::Module* module, const spvtools::opt::ModuleHeader& header,
                  std::vector<u32>& out) {
    out.clear();
    out.reserve(16);
    out.push_back(header.magic_number);
    out.push_back(header.version);
    out.push_back(header.generator);
    out.push_back(header.bound);
    out.push_back(header.schema);

    u32 max_id = 0;
    module->ForEachInst(
        [&out, &max_id](spvtools::opt::Instruction* inst) { AppendInst(out, *inst, max_id); },
        /*run_on_debug_line_insts=*/true);

    out[3] = std::max(header.bound, max_id + 1);
}

/// Diagnostics from the passes. The fused backend keeps its own errors and stays quiet here:
/// pass-level messages are advisory (e.g. "loop not unrolled") and must not abort the module.
void Message(spv_message_level_t, const char*, const spv_position_t&, const char*) {}

} // namespace

std::vector<u32> Module::AssembleOptimized(OptimizationLevel level,
                                           OptimizationStats* out_stats) const {
    using spvtools::opt::BasicBlock;
    using spvtools::opt::Function;
    using spvtools::opt::IRContext;
    using spvtools::opt::Instruction;
    using spvtools::opt::ModuleHeader;
    using spvtools::opt::Pass;

    std::vector<RawInst> ext_imports;
    std::vector<RawInst> entry_points_ir;
    std::vector<RawInst> modes_ir;
    std::vector<RawInst> debug_ir;
    std::vector<RawInst> annotations_ir;
    std::vector<RawInst> declarations_ir;
    std::vector<RawInst> globals_ir;
    std::vector<RawInst> code_ir;

    Decode(ext_inst_imports->Words(), ext_inst_imports->Kinds(), ext_inst_imports->OperandStarts(),
           ext_imports);
    Decode(entry_points->Words(), entry_points->Kinds(), entry_points->OperandStarts(),
           entry_points_ir);
    Decode(execution_modes->Words(), execution_modes->Kinds(),
           execution_modes->OperandStarts(), modes_ir);
    Decode(debug->Words(), debug->Kinds(), debug->OperandStarts(), debug_ir);
    Decode(annotations->Words(), annotations->Kinds(), annotations->OperandStarts(),
           annotations_ir);
    Decode(declarations->GetStream().Words(), declarations->GetStream().Kinds(),
           declarations->GetStream().OperandStarts(), declarations_ir);
    Decode(global_variables->Words(), global_variables->Kinds(), global_variables->OperandStarts(),
           globals_ir);
    Decode(code->Words(), code->Kinds(), code->OperandStarts(), code_ir);

    // Diagnostics (XVK13_FUSED_CHECK=<file>): list every Id operand whose defining instruction
    // is absent from the decoded buckets. Such a def is invisible to the in-memory def-use
    // manager and crashes folding/elimination passes that dereference GetDef().
    if (const char* check_path = std::getenv("XVK13_FUSED_CHECK")) {
        std::set<u32> defs;
        const auto collect_defs = [&](const std::vector<RawInst>& bucket) {
            for (const RawInst& r : bucket) {
                if (r.result_id != 0) defs.insert(r.result_id);
            }
        };
        collect_defs(ext_imports);
        collect_defs(entry_points_ir);
        collect_defs(modes_ir);
        collect_defs(debug_ir);
        collect_defs(annotations_ir);
        collect_defs(declarations_ir);
        collect_defs(globals_ir);
        collect_defs(code_ir);
        FILE* cf = std::fopen(check_path, "a");
        if (cf) {
            const auto check_bucket = [&](const char* name, const std::vector<RawInst>& bucket) {
                for (const RawInst& r : bucket) {
                    for (const auto& [type, words] : r.operands) {
                        if (type != SPV_OPERAND_TYPE_ID) continue;
                        for (u32 id : words) {
                            if (id != 0 && !defs.count(id)) {
                                std::fprintf(cf, "MISSING_DEF bucket=%s op=0x%04x result=%u missing_id=%u\n",
                                             name, static_cast<unsigned>(r.op), r.result_id, id);
                            }
                        }
                    }
                }
            };
            check_bucket("ext_imports", ext_imports);
            check_bucket("entry_points", entry_points_ir);
            check_bucket("modes", modes_ir);
            check_bucket("debug", debug_ir);
            check_bucket("annotations", annotations_ir);
            check_bucket("declarations", declarations_ir);
            check_bucket("globals", globals_ir);
            check_bucket("code", code_ir);
            std::fclose(cf);
        }
    }

    ModuleHeader header{};
    header.magic_number = spv::MagicNumber;
    header.version = version;
    header.generator = GENERATOR_MAGIC_NUMBER;
    header.bound = bound + 1;
    header.schema = 0;

    IRContext ctx(SPV_ENV_UNIVERSAL_1_3, Message);
    ctx.module()->SetHeader(header);
    ctx.module()->SetIdBound(header.bound);

    // Capabilities and extensions live in Module members, not in a stream.
    for (const spv::Capability capability : capabilities) {
        const u32 word = static_cast<u32>(capability);
        spvtools::opt::Instruction::OperandList operands;
        operands.emplace_back(SPV_OPERAND_TYPE_CAPABILITY, &word, &word + 1);
        ctx.AddCapability(std::make_unique<Instruction>(&ctx, spv::Op::OpCapability, 0u, 0u,
                                                        operands));
    }
    for (const std::string& extension : extensions) {
        const std::vector<u32> words = spvtools::utils::MakeVector(extension);
        spvtools::opt::Instruction::OperandList operands;
        operands.emplace_back(SPV_OPERAND_TYPE_LITERAL_STRING, words.begin(), words.end());
        ctx.AddExtension(std::make_unique<Instruction>(&ctx, spv::Op::OpExtension, 0u, 0u,
                                                       operands));
    }

    const auto add_all = [&](std::vector<RawInst>& source,
                             void (IRContext::*adder)(std::unique_ptr<Instruction>&&)) {
        for (const RawInst& raw : source) {
            (ctx.*adder)(Make(&ctx, raw));
        }
    };

    add_all(ext_imports, &IRContext::AddExtInstImport);
    add_all(entry_points_ir, &IRContext::AddEntryPoint);
    add_all(modes_ir, &IRContext::AddExecutionMode);
    add_all(debug_ir, &IRContext::AddDebug2Inst);
    add_all(annotations_ir, &IRContext::AddAnnotationInst);
    add_all(declarations_ir, &IRContext::AddType);
    add_all(globals_ir, &IRContext::AddGlobalValue);

    // Memory model sits between OpExtInstImport and OpEntryPoint in the logical layout, but the
    // module keeps it in its own slot, so ordering is restored at encode time.
    spvtools::opt::Instruction::OperandList memory_operands;
    const std::vector<u32> addressing{static_cast<u32>(addressing_model)};
    const std::vector<u32> memory{static_cast<u32>(memory_model)};
    memory_operands.emplace_back(SPV_OPERAND_TYPE_ADDRESSING_MODEL, addressing.begin(),
                                 addressing.end());
    memory_operands.emplace_back(SPV_OPERAND_TYPE_MEMORY_MODEL, memory.begin(), memory.end());
    ctx.SetMemoryModel(std::make_unique<Instruction>(&ctx, spv::Op::OpMemoryModel, 0u, 0u,
                                                     memory_operands));

    // Code section: functions, parameters, blocks.
    std::unique_ptr<Function> function;
    BasicBlock* block = nullptr;
    size_t blocks_in_function = 0;

    for (const RawInst& raw : code_ir) {
        switch (raw.op) {
        case spv::Op::OpFunction:
            function = std::make_unique<Function>(Make(&ctx, raw));
            block = nullptr;
            blocks_in_function = 0;
            break;
        case spv::Op::OpFunctionParameter:
            if (function != nullptr) {
                function->AddParameter(Make(&ctx, raw));
            }
            break;
        case spv::Op::OpLabel: {
            if (function == nullptr) {
                break;
            }
            auto label = Make(&ctx, raw);
            auto new_block = std::make_unique<BasicBlock>(std::move(label));
            block = new_block.get();
            function->AddBasicBlock(std::move(new_block));
            ++blocks_in_function;
            break;
        }
        case spv::Op::OpFunctionEnd: {
            if (function == nullptr) {
                break;
            }
            function->SetFunctionEnd(Make(&ctx, raw));
            if (blocks_in_function == 0) {
                ctx.AddFunctionDeclaration(std::move(function));
            } else {
                ctx.AddFunction(std::move(function));
            }
            function.reset();
            block = nullptr;
            blocks_in_function = 0;
            break;
        }
        default:
            if (block == nullptr) {
                // Instruction emitted outside a block: drop it instead of dereferencing null.
                break;
            }
            block->AddInstruction(Make(&ctx, raw));
            break;
        }
    }

    std::vector<u32> ir_words;
    EncodeModule(ctx.module(), header, ir_words);
    if (out_stats) {
        out_stats->ir_words = ir_words.size();
    }

    // Debug aid: SIRIT_FUSED_DUMP_IR=<file> writes the pre-pass module, so it can be compared
    // against what spirv-val / spirv-opt make of the very same words.
    if (const char* dump_path = std::getenv("SIRIT_FUSED_DUMP_IR")) {
        if (FILE* dump = std::fopen(dump_path, "wb")) {
            std::fwrite(ir_words.data(), sizeof(u32), ir_words.size(), dump);
            std::fclose(dump);
        }
    }

    // Diagnostic (XVK13_FUSED_CHECK): compare ids visible to module traversal against ids
    // registered in the def-use manager. A module id absent from def-use is an orphan the passes
    // cannot resolve.
    if (const char* chk2 = std::getenv("XVK13_FUSED_CHECK")) {
        std::set<u32> module_ids;
        ctx.module()->ForEachInst([&module_ids](Instruction* inst) {
            if (inst->result_id() != 0) module_ids.insert(inst->result_id());
        });
        auto* def_use = ctx.get_def_use_mgr();
        const auto& defs = def_use->id_to_defs();
        FILE* cf2 = std::fopen(chk2, "a");
        if (cf2) {
            std::fprintf(cf2, "DIAG module_ids=%zu defuse_ids=%zu\n", module_ids.size(),
                          defs.size());
            for (u32 id : module_ids) {
                if (!defs.count(id)) {
                    Instruction* in = nullptr;
                    ctx.module()->ForEachInst([&](Instruction* i) {
                        if (i->result_id() == id) in = i;
                    });
                    std::fprintf(cf2, "ORPHAN_REG id=%u op=0x%04x\n", id,
                                 in ? static_cast<unsigned>(in->opcode()) : 0u);
                }
            }
            std::fclose(cf2);
        }
    }

    // Parse the encoded pre-pass binary back through the canonical SPIR-V Tools
    // loader. The hand-built IRContext above only feeds EncodeModule and the
    // diagnostic; the pass pipeline always runs on the parsed context, which
    // carries the same use/def invariants the binary-parse path (v1 fused) had.
    std::unique_ptr<IRContext> parsed = spvtools::BuildModule(
        SPV_ENV_UNIVERSAL_1_3, Message, ir_words.data(), ir_words.size(),
        /*extra_line_tracking=*/false);

    if (const char* chk3 = std::getenv("XVK13_FUSED_CHECK")) {
        auto snapshot = [](IRContext* c, std::map<u32, unsigned>& by_id,
                           size_t& count) {
            by_id.clear();
            count = 0;
            c->module()->ForEachInst([&](Instruction* inst) {
                ++count;
                if (inst->result_id() != 0) {
                    by_id[inst->result_id()] = static_cast<unsigned>(inst->opcode());
                }
            });
        };
        std::map<u32, unsigned> mem_ids, par_ids;
        size_t mem_n = 0, par_n = 0;
        snapshot(&ctx, mem_ids, mem_n);
        if (parsed) snapshot(parsed.get(), par_ids, par_n);
        FILE* cf3 = std::fopen(chk3, "a");
        if (cf3) {
            std::fprintf(cf3, "PARSE mem_inst=%zu par_inst=%zu mem_ids=%zu par_ids=%zu\n",
                          mem_n, par_n, mem_ids.size(), par_ids.size());
            for (const auto& [id, op] : mem_ids) {
                auto it = par_ids.find(id);
                if (it == par_ids.end()) {
                    std::fprintf(cf3, "MEM_ONLY id=%u op=0x%04x\n", id, op);
                } else if (it->second != op) {
                    std::fprintf(cf3, "OP_MISMATCH id=%u mem=0x%04x par=0x%04x\n", id, op,
                                 it->second);
                }
            }
            for (const auto& [id, op] : par_ids) {
                if (!mem_ids.count(id)) {
                    std::fprintf(cf3, "PAR_ONLY id=%u op=0x%04x\n", id, op);
                }
            }
            std::fclose(cf3);
        }
    }

    // If parsing failed, fall back to the unoptimized pre-pass words rather than
    // running passes on a half-built context.
    if (!parsed) {
        if (out_stats) {
            out_stats->output_words = ir_words.size();
        }
        return ir_words;
    }

    if (level != OptimizationLevel::None) {
        sirit_fused::PassRunner pass_runner;
        if (level == OptimizationLevel::Size) {
            sirit_fused::AddSizePasses(pass_runner);
        } else {
            sirit_fused::AddPerformancePasses(pass_runner);
        }
        if (pass_runner.Run(parsed.get()) == Pass::Status::Failure) {
            if (out_stats) {
                out_stats->output_words = ir_words.size();
            }
            return ir_words;
        }
    }

    std::vector<u32> words;
    EncodeModule(parsed->module(), header, words);

    if (out_stats) {
        out_stats->output_words = words.size();
    }
    return words;
}

} // namespace Sirit
