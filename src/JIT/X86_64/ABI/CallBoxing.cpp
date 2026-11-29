// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "CallBoxing.h"

#include <vector>

#include "CallArguments.h"
#include "../Context/FunctionContext.h"
#include "../Context/GlobalContext.h"
#include "../Machine/MemoryUtils.h"
#include "../Machine/RegisterUtils.h"
#include "../Machine/StackFrameUtils.h"
#include "SystemVCallingConvention.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace Cangjie::JIT::X86_64 {
namespace {
namespace x86 = asmjit::x86;

bool IsManagedReference(const CHIR::Type& type)
{
    const auto base = type.IsRef() ? static_cast<const CHIR::RefType&>(type).GetBaseType() : &type;
    return base && (base->IsClass() || base->IsRawArray() || base->IsBox());
}

int32_t BoxOffset(const RegisterAllocation& allocation, size_t slot)
{
    return StackFrameUtils::GetSlotOffset(slot, allocation.GetStackSlotCount());
}
} // namespace

void CallBoxing::ReserveStorage(RegisterAllocation& allocation, const ValueNumeration& numeration)
{
    for (ValueNumeration::Id id = 0; id < numeration.GetValueCount(); ++id) {
        const auto value = numeration.GetValue(id);
        if (!value->IsLocalVar()) {
            continue;
        }
        const auto expression = static_cast<const CHIR::LocalVar*>(value)->GetExpr();
        if (!expression) {
            continue;
        }
        const CHIR::Function* callee = nullptr;
        ParameterPlacement placement;
        switch (expression->GetExprKind()) {
            case CHIR::ExprKind::APPLY: case CHIR::ExprKind::TRY_APPLY: {
                const auto target = static_cast<const CHIR::ApplyBase*>(expression)->GetCallee();
                if (!target->IsFunc()) {
                    continue;
                }
                callee = static_cast<const CHIR::Function*>(target);
                placement = SystemVCallingConvention::GetNativeParameterPlacement(*callee);
                break;
            }
            case CHIR::ExprKind::INVOKE: case CHIR::ExprKind::TRY_INVOKE:
            case CHIR::ExprKind::INVOKESTATIC: case CHIR::ExprKind::TRY_INVOKESTATIC: {
                const auto dispatch = static_cast<const CHIR::DynamicDispatch*>(expression);
                callee = dispatch->GetCallee();
                const bool isStatic = expression->GetExprKind() == CHIR::ExprKind::INVOKESTATIC ||
                    expression->GetExprKind() == CHIR::ExprKind::TRY_INVOKESTATIC;
                placement = SystemVCallingConvention::GetVirtualParameterPlacement(*dispatch, isStatic);
                break;
            }
            default: continue;
        }
        ReserveCall(allocation, static_cast<const CHIR::FuncCall&>(*expression), *callee, placement);
    }
}

void CallBoxing::ReserveCall(RegisterAllocation& allocation, const CHIR::FuncCall& call,
    const CHIR::Function& callee, const ParameterPlacement& placement)
{
    const auto& parameters = callee.GetParams();
    std::vector<bool> arguments(parameters.size(), false);
    for (size_t i = 0; i < parameters.size(); ++i) {
        arguments[i] = placement.abiParameterTypes.at(parameters[i])->IsGeneric() &&
            !IsManagedReference(*GetCallArgument(call, i)->GetType());
    }
    allocation.ReserveCallBoxSlots(call, arguments, placement.abiReturnType->IsGeneric());
}

void CallBoxing::InitializeFrame()
{
    const auto& allocation = context.GetRegisterAllocation();
    const auto& numeration = context.GetValueNumeration();
    for (ValueNumeration::Id id = 0; id < numeration.GetValueCount(); ++id) {
        const auto value = numeration.GetValue(id);
        if (!value->IsLocalVar()) {
            continue;
        }
        const auto expression = static_cast<const CHIR::LocalVar*>(value)->GetExpr();
        if (!expression || (!allocation.GetCallBoxSlots(*expression) && !allocation.GetCallResultBoxSlot(*expression))) {
            continue;
        }
        Clear(static_cast<const CHIR::FuncCall&>(*expression));
    }
}

void CallBoxing::Prepare(const CHIR::FuncCall& call)
{
    Clear(call);
    PrepareArguments(call);
    PrepareResult(call);
}

void CallBoxing::Clear(const CHIR::FuncCall& call)
{
    const auto& allocation = context.GetRegisterAllocation();
    auto& assembler = context.GetAssembler();
    if (const auto slots = allocation.GetCallBoxSlots(call)) {
        for (const auto slot : *slots) {
            if (slot) {
                assembler.mov(x86::qword_ptr(x86::rbp, BoxOffset(allocation, *slot)), 0);
            }
        }
    }
    if (const auto slot = allocation.GetCallResultBoxSlot(call)) {
        assembler.mov(x86::qword_ptr(x86::rbp, BoxOffset(allocation, *slot)), 0);
    }
}

void CallBoxing::PrepareArguments(const CHIR::FuncCall& call)
{
    const auto& allocation = context.GetRegisterAllocation();
    const auto slots = allocation.GetCallBoxSlots(call);
    if (!slots) {
        return;
    }
    for (size_t i = 0; i < slots->size(); ++i) {
        const auto slot = (*slots)[i];
        if (!slot) {
            continue;
        }
        const auto argument = GetCallArgument(call, i);
        Allocate(call, *argument->GetType(), *slot);
        context.GetMemoryEmitter().CopyToBox(*argument, BoxOffset(allocation, *slot), call);
    }
}

void CallBoxing::PrepareResult(const CHIR::FuncCall& call)
{
    const auto slot = context.GetRegisterAllocation().GetCallResultBoxSlot(call);
    const auto& type = *call.GetResult()->GetType();
    if (!slot || IsManagedReference(type)) {
        return;
    }
    Allocate(call, type, *slot);
}

void CallBoxing::Allocate(const CHIR::FuncCall& call, const CHIR::Type& type, size_t slot)
{
    const auto& layout = context.GetGlobalContext().GetTypeLayouts().Get(type);
    auto& assembler = context.GetAssembler();
    context.GetTypeInfoEmitter().LoadTypeInfo(type, x86::rdi);
    // Allocate a runtime box using its concrete TypeInfo and aligned size.
    assembler.mov(x86::esi, static_cast<uint32_t>((layout.size + 15) & ~size_t{7}));
    assembler.long_().mov(x86::r11, asmjit::imm(reinterpret_cast<uintptr_t>(
        context.GetGlobalContext().GetRuntimeBindings().GetNewObject())));
    assembler.call(x86::r11);
    context.GetSafepointRecorder().Record(call);
    assembler.mov(x86::qword_ptr(x86::rbp, BoxOffset(context.GetRegisterAllocation(), slot)), x86::rax);
    for (const auto offset : layout.referenceOffsets) {
        assembler.mov(x86::qword_ptr(x86::rax, static_cast<int32_t>(sizeof(uint64_t) + offset)), 0);
    }
}

bool CallBoxing::TryPlaceArgument(const CHIR::FuncCall& call, size_t index, const Location& destination)
{
    const auto& allocation = context.GetRegisterAllocation();
    const auto slots = allocation.GetCallBoxSlots(call);
    if (!slots || !(*slots)[index]) {
        return false;
    }
    context.GetAssembler().mov(x86::rax, x86::qword_ptr(x86::rbp, BoxOffset(allocation, *(*slots)[index])));
    MemoryUtils::MoveAddress(context, destination, RegisterUtils::ToLocation(x86::rax), x86::r11);
    return true;
}

bool CallBoxing::TryPlaceResultAddress(const CHIR::FuncCall& call, const Location& destination)
{
    const auto& allocation = context.GetRegisterAllocation();
    const auto slot = allocation.GetCallResultBoxSlot(call);
    if (!slot) {
        return false;
    }
    context.GetAssembler().lea(x86::rax, x86::ptr(x86::rbp, BoxOffset(allocation, *slot)));
    MemoryUtils::MoveAddress(context, destination, RegisterUtils::ToLocation(x86::rax), x86::r11);
    return true;
}

bool CallBoxing::TryCompleteResult(const CHIR::FuncCall& call)
{
    const auto& allocation = context.GetRegisterAllocation();
    const auto slot = allocation.GetCallResultBoxSlot(call);
    if (!slot) {
        return false;
    }
    const auto offset = BoxOffset(allocation, *slot);
    const auto result = call.GetResult();
    if (!IsManagedReference(*result->GetType())) {
        context.GetMemoryEmitter().CopyFromBox(*result, offset, call);
        return true;
    }
    context.GetAssembler().mov(x86::rax, x86::qword_ptr(x86::rbp, offset));
    MemoryUtils::MoveAddress(context, *context.GetValueLocation(result), RegisterUtils::ToLocation(x86::rax), x86::r11);
    return true;
}
} // namespace Cangjie::JIT::X86_64
