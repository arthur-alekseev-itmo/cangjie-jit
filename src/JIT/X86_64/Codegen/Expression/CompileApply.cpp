// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "CompileApply.h"

#include "../../Context/FunctionContext.h"
#include "../../Context/GlobalContext.h"
#include "../../LazyCalls/CompileFunctionStub.h"
#include "../../ABI/SystemVCallingConvention.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Expression/Terminator.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "../../JitAssert.h"
#include "cangjie/CHIR/IR/Value/Value.h"


namespace Cangjie::JIT::X86_64 {
namespace {
namespace x86 = asmjit::x86;


const CHIR::Function* ValidateCall(const CHIR::ApplyBase& expression)
{
    auto calleeValue = expression.GetCallee();
    JIT_ASSERT(calleeValue != nullptr && calleeValue->IsFunc(), "apply calls a function");
    auto callee = static_cast<const CHIR::Function*>(calleeValue);
    auto functionType = callee->GetFuncType();
    JIT_ASSERT(functionType && !functionType->HasVarArg() && !callee->IsCFunc(),
        "apply has a managed non-variadic callee");
    JIT_ASSERT(expression.GetSuccessorIndex(0) == callee->GetParams().size() + 1,
        "apply carries one operand per parameter plus the callee");
    return callee;
}


CodeAddress ResolveAddress(FunctionContext& context, const CHIR::Function& callee)
{
    auto& global = context.GetGlobalContext();
    if (callee.IsImportedFunc()) {
        auto& bindings = global.GetRuntimeBindings();
        Require(bindings.EnsurePackage(callee.GetPackageName()));
        auto symbol = bindings.Resolve(callee.GetIdentifierWithoutPrefix());
        Require(symbol);
        return reinterpret_cast<CodeAddress>(symbol.Value());
    }
    auto& record = global.GetFunctionRegistry().GetOrCreate(callee);
    return record.GetState() == FunctionState::READY
        ? record.GetCompiledTarget() : CompileFunctionStub::Compile(global, &callee);
}


void EmitCall(FunctionContext& context, const CHIR::ApplyBase& expression, const CHIR::Function& callee,
    CodeAddress target, const ParameterPlacement& placement, size_t stackAdjustment,
    const CHIR::Block* normal, const CHIR::Block* unwind)
{
    auto& assembler = context.GetAssembler();
    const auto instructionOffset = assembler.offset();
    assembler.long_().mov(x86::r11, asmjit::imm(target));
    const auto callStart = assembler.offset();
    assembler.call(x86::r11);
    const auto callEnd = assembler.offset();
    context.GetSafepointRecorder().Record(expression, placement.indirectReturn ? expression.GetResult() : nullptr);
    if (!callee.IsImportedFunc()) {
        auto& record = context.GetGlobalContext().GetFunctionRegistry().GetOrCreate(callee);
        if (target == record.GetEntryStub()) {
            // mov r11, imm64 (10 bytes) plus call r11 (3 bytes).
            JIT_ASSERT(assembler.offset() - instructionOffset == 13,
                "lazy call site uses the patchable 13-byte encoding");
            context.GetLazyCallSites().push_back({instructionOffset + 2, assembler.offset(), &record});
        }
    }
    context.GetFunctionAbiEmitter().CompleteCall(expression, placement, stackAdjustment);
    if (normal && unwind) {
        assembler.jmp(context.GetBlockLabel(normal));
        context.GetExceptionLandingEmitter().Emit(*unwind, callStart, callEnd);
    }
}


void CompileCall(FunctionContext& context, const CHIR::ApplyBase& expression,
    const CHIR::Block* normal, const CHIR::Block* unwind)
{
    const auto callee = ValidateCall(expression);
    const auto placements = SystemVCallingConvention::GetNativeParameterPlacement(*callee);
    const CodeAddress target = ResolveAddress(context, *callee);
    JIT_ASSERT(target != 0, "call resolves to a target");
    const auto stackAdjustment = context.GetFunctionAbiEmitter().PrepareCall(expression, *callee, placements, 0);
    EmitCall(context, expression, *callee, target, placements, stackAdjustment, normal, unwind);
}
} // namespace

void CompileApply::Compile(FunctionContext& context, const CHIR::Apply& expression)
{
    CompileCall(context, expression, nullptr, nullptr);
}

void CompileApply::Compile(FunctionContext& context, const CHIR::TryApply& expression)
{
    JIT_ASSERT(expression.GetSuccessBlock() && expression.GetErrorBlock(),
        "try apply has success and error destinations");
    CompileCall(context, expression, expression.GetSuccessBlock(), expression.GetErrorBlock());
}
} // namespace Cangjie::JIT::X86_64
