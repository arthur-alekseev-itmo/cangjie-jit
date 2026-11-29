// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "CompileInvoke.h"


#include "../../ABI/DispatchScratch.h"
#include "../../Context/FunctionContext.h"
#include "../../Context/GlobalContext.h"
#include "../../Machine/MemoryUtils.h"
#include "../../Machine/RegisterUtils.h"
#include "../../ABI/SystemVCallingConvention.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Expression/Terminator.h"
#include "cangjie/CHIR/IR/Type/ClassDef.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"
#include "../../JitAssert.h"
#include "cangjie/CHIR/Utils/Utils.h"

namespace Cangjie::JIT::X86_64 {
namespace {
namespace x86 = asmjit::x86;



void EmitTarget(FunctionContext& context, const CHIR::DynamicDispatch& expression,
    const CHIR::Value* receiver, bool isStatic)
{
    auto& a = context.GetAssembler();
    auto receiverType = receiver ? receiver->GetType() : nullptr;
    const CHIR::Type* objectType = receiverType && receiverType->IsRef()
        ? static_cast<const CHIR::RefType*>(receiverType)->GetBaseType() : nullptr;
    const bool autoEnv = !isStatic && objectType && objectType->IsAutoEnv();
    auto receiverLocation = context.GetValueLocation(receiver);
    JIT_ASSERT(receiverType != nullptr, "invoke has a receiver type");
    MemoryUtils::Move(context, RegisterUtils::ToLocation(x86::rax), *receiverLocation,
        *receiverType, x86::r11);
    if (!isStatic) {
        JIT_ASSERT(objectType != nullptr && objectType->IsClass(),
            "virtual invoke receiver is a class reference");
        if (autoEnv) {
            const auto index = CHIR::GetMethodIdxInAutoEnvObject(expression.GetMethodName());
            a.mov(x86::r11, x86::qword_ptr(x86::rax, static_cast<int32_t>(8 + index * sizeof(uint64_t))));
            a.mov(x86::qword_ptr(x86::rsp, DispatchScratch::TARGET), x86::r11);
        }
        a.mov(x86::rax, x86::qword_ptr(x86::rax));
        a.shl(x86::rax, 16);
        a.shr(x86::rax, 16);
    }
    a.mov(x86::qword_ptr(x86::rsp, DispatchScratch::THIS_TYPE_INFO), x86::rax);
    if (autoEnv) {
        a.mov(x86::qword_ptr(x86::rsp, DispatchScratch::OUTER_TYPE_INFO), x86::rax);
        return;
    }

    auto& bindings = context.GetGlobalContext().GetRuntimeBindings();
    auto intro = expression.GetInstSrcParentCustomTypeOfMethod(context.GetGlobalContext().GetCHIRBuilder());
    JIT_ASSERT(intro != nullptr, "invoke has a defining class");
    const auto def = intro->GetClassDef();
    JIT_ASSERT(def != nullptr, "invoke has a defining class");
    context.GetTypeInfoEmitter().LoadTypeInfo(*intro, x86::rax);
    a.mov(x86::qword_ptr(x86::rsp, DispatchScratch::INTRO_TYPE_INFO), x86::rax);
    auto outerLookup = bindings.GetMethodOuterTypeInfo();
    const auto index = expression.GetVirtualMethodOffset();
    if (def->IsInterface()) {
        auto mtable = bindings.GetMethodTable();
        a.mov(x86::rdi, x86::qword_ptr(x86::rsp, DispatchScratch::THIS_TYPE_INFO));
        a.mov(x86::rsi, x86::qword_ptr(x86::rsp, DispatchScratch::INTRO_TYPE_INFO));
        a.long_().mov(x86::r11, asmjit::imm(reinterpret_cast<uintptr_t>(mtable)));
        a.call(x86::r11);
        a.mov(x86::rax, x86::qword_ptr(x86::rax, static_cast<int32_t>(index * sizeof(uint64_t))));
    } else {
        size_t depth = 0;
        for (auto current = def; current; current = current->GetSuperClassDef()) {
            ++depth;
        }
        auto update = bindings.GetUpdateVTable();
        // x86-64 native TypeInfo.vExtensionDataStart and ExtensionData.funcTable.
        constexpr int32_t VTABLE_OFFSET = 72;
        constexpr int32_t FUNCTION_TABLE_OFFSET = 32;
        a.mov(x86::rdi, x86::qword_ptr(x86::rsp, DispatchScratch::THIS_TYPE_INFO));
        a.mov(x86::rdx, x86::qword_ptr(x86::rdi, VTABLE_OFFSET));
        a.mov(x86::rdx, x86::qword_ptr(x86::rdx, static_cast<int32_t>((depth - 1) * sizeof(uint64_t))));
        a.mov(x86::qword_ptr(x86::rsp, DispatchScratch::VTABLE), x86::rdx);
        a.mov(x86::rsi, x86::qword_ptr(x86::rsp, DispatchScratch::INTRO_TYPE_INFO));
        a.long_().mov(x86::r11, asmjit::imm(reinterpret_cast<uintptr_t>(update)));
        a.call(x86::r11);
        a.mov(x86::rax, x86::qword_ptr(x86::rsp, DispatchScratch::VTABLE));
        a.mov(x86::rax, x86::qword_ptr(x86::rax, FUNCTION_TABLE_OFFSET));
        a.mov(x86::rax, x86::qword_ptr(x86::rax, static_cast<int32_t>(index * sizeof(uint64_t))));
    }
    a.mov(x86::qword_ptr(x86::rsp, DispatchScratch::TARGET), x86::rax);
    a.mov(x86::rdi, x86::qword_ptr(x86::rsp, DispatchScratch::THIS_TYPE_INFO));
    a.mov(x86::rsi, x86::qword_ptr(x86::rsp, DispatchScratch::INTRO_TYPE_INFO));
    a.long_().mov(x86::rdx, asmjit::imm(index));
    a.long_().mov(x86::r11, asmjit::imm(reinterpret_cast<uintptr_t>(outerLookup)));
    a.call(x86::r11);
    a.mov(x86::qword_ptr(x86::rsp, DispatchScratch::OUTER_TYPE_INFO), x86::rax);
}


void CompileCall(FunctionContext& context, const CHIR::DynamicDispatch& expression,
    const CHIR::Value* receiver, bool isStatic, const CHIR::Block* normal, const CHIR::Block* unwind)
{
    auto callee = expression.GetCallee();
    auto returnType = expression.GetMethodType() ? expression.GetMethodType()->GetReturnType() : nullptr;
    auto result = expression.GetResult();
    JIT_ASSERT(callee && returnType && result && result->GetType(),
        "invoke has a callee, a return type and a result");
    const auto placement = SystemVCallingConvention::GetVirtualParameterPlacement(expression, isStatic);
    auto& assembler = context.GetAssembler();
    assembler.sub(x86::rsp, DispatchScratch::SIZE);
    EmitTarget(context, expression, receiver, isStatic);
    const auto stackAdjustment =
        context.GetFunctionAbiEmitter().PrepareCall(expression, *callee, placement, DispatchScratch::SIZE);
    assembler.mov(x86::r11, x86::qword_ptr(x86::rsp,
        static_cast<int32_t>(stackAdjustment - DispatchScratch::SIZE + static_cast<size_t>(DispatchScratch::TARGET))));
    const auto callStart = assembler.offset();
    assembler.call(x86::r11);
    const auto callEnd = assembler.offset();
    context.GetSafepointRecorder().Record(expression, placement.indirectReturn ? expression.GetResult() : nullptr);
    context.GetFunctionAbiEmitter().CompleteCall(expression, placement, stackAdjustment);
    if (normal && unwind) {
        assembler.jmp(context.GetBlockLabel(normal));
        context.GetExceptionLandingEmitter().Emit(*unwind, callStart, callEnd);
    }
}
} // namespace

void CompileInvoke::Compile(FunctionContext& context, const CHIR::Invoke& expression)
{
    CompileCall(context, expression, expression.GetObject(), false, nullptr, nullptr);
}

void CompileInvoke::Compile(FunctionContext& context, const CHIR::TryInvoke& expression)
{
    JIT_ASSERT(expression.GetSuccessBlock() && expression.GetErrorBlock(),
        "try invoke has success and error destinations");
    CompileCall(context, expression, expression.GetObject(), false, expression.GetSuccessBlock(), expression.GetErrorBlock());
}

void CompileInvoke::Compile(FunctionContext& context, const CHIR::InvokeStatic& expression)
{
    CompileCall(context, expression, expression.GetRTTIValue(), true, nullptr, nullptr);
}

void CompileInvoke::Compile(FunctionContext& context, const CHIR::TryInvokeStatic& expression)
{
    JIT_ASSERT(expression.GetSuccessBlock() && expression.GetErrorBlock(),
        "try invoke has success and error destinations");
    CompileCall(context, expression, expression.GetRTTIValue(), true, expression.GetSuccessBlock(), expression.GetErrorBlock());
}
} // namespace Cangjie::JIT::X86_64
