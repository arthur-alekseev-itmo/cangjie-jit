// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "FunctionAbiEmitter.h"

#include "CallArguments.h"
#include "CallBoxing.h"
#include "CallLocations.h"
#include "CallTypeInfoOperands.h"
#include "../Context/FunctionContext.h"
#include "../Context/GlobalContext.h"
#include "../JitAssert.h"
#include "../Machine/MemoryUtils.h"
#include "../Machine/RegisterUtils.h"
#include "../Machine/StackFrameUtils.h"
#include "SystemVCallingConvention.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace Cangjie::JIT::X86_64 {
namespace {
namespace x86 = asmjit::x86;

bool IsAggregate(const CHIR::Type& type)
{
    return type.IsStruct() || type.IsTuple();
}

bool MatchesType(FunctionContext& context, const CHIR::Type& actual, const CHIR::Type& expected)
{
    auto& builder = context.GetGlobalContext().GetCHIRBuilder();
    if (&actual == &expected) {
        return true;
    }

    if (expected.IsGenericRelated() && actual.IsEqualOrInstantiatedTypeOf(expected, builder)) {
        return true;
    }

    return actual.IsRef() && expected.IsRef() && actual.IsEqualOrSubTypeOf(expected, builder);
}

void ValidateCall(FunctionContext& context, const CHIR::FuncCall& expression,
    const CHIR::Function& callee, const ParameterPlacement& placement)
{
    const auto& parameters = callee.GetParams();
    JIT_ASSERT(expression.GetResult() && expression.GetResult()->GetType() && placement.abiReturnType,
        "Call has unresolved result and ABI types");
    const auto& resultType = *expression.GetResult()->GetType();
    JIT_ASSERT(MatchesType(context, resultType, *placement.abiReturnType),
        "Call result does not match its instantiated ABI type");
    auto& layouts = context.GetGlobalContext().GetTypeLayouts();
    layouts.Get(resultType);
    for (size_t i = 0; i < parameters.size(); ++i) {
        const auto type = GetCallArgument(expression, i)->GetType();
        JIT_ASSERT(MatchesType(context, *type, *placement.abiParameterTypes.at(parameters[i])),
            "Call argument does not match its instantiated ABI type");
        layouts.Get(*type);
    }
}

// Complete every stack operand before assigning any register argument, including hidden operands.
void PlaceOperands(FunctionContext& context, const CHIR::FuncCall& expression, const CHIR::Function& callee,
    const ParameterPlacement& placement, CallTypeInfoOperands& typeInfos, bool stackPass)
{
    const auto selected = [stackPass](const Location& location) {
        return (location.AsIncomingStack() != nullptr) == stackPass;
    };
    const auto& parameters = callee.GetParams();
    for (size_t i = 0; i < parameters.size(); ++i) {
        const auto& value = GetCallArgument(expression, i);
        const auto& destination = placement.locations.at(parameters[i]);
        if (selected(destination) &&
            !CallBoxing(context).TryPlaceArgument(expression, i, AsOutgoingLocation(destination))) {
            const auto source = context.GetValueLocation(value);
            if (IsAggregate(*value->GetType()) || placement.abiParameterTypes.at(parameters[i])->IsGeneric()) {
                MemoryUtils::MoveAddress(context, AsOutgoingLocation(destination), *source, x86::r11);
            } else {
                MemoryUtils::Move(context, AsOutgoingLocation(destination), *source,
                    *placement.abiParameterTypes.at(parameters[i]), x86::r11);
            }
        }
        const auto base = placement.basePointerLocations.find(parameters[i]);
        if (base != placement.basePointerLocations.end() && selected(base->second)) {
            const auto id = context.GetValueNumeration().RequireId(value);
            const auto reference = context.GetRegisterAllocation().GetStructReference(id);
            JIT_ASSERT(reference, "interior argument has normalized owner state");
            reference->LoadAbiBase(context.GetAssembler(), x86::rax);
            MemoryUtils::MoveAddress(context, AsOutgoingLocation(base->second), RegisterUtils::ToLocation(x86::rax), x86::r11);
        }
    }
    typeInfos.Place(stackPass);
    if (placement.indirectReturn) {
        JIT_ASSERT(placement.sretLocation, "indirect return has an ABI address operand");
        if (selected(*placement.sretLocation)) {
            if (!CallBoxing(context).TryPlaceResultAddress(expression, AsOutgoingLocation(*placement.sretLocation))) {
                MemoryUtils::MoveAddress(context, AsOutgoingLocation(*placement.sretLocation),
                    *context.GetValueLocation(expression.GetResult()), x86::r11);
            }
        }
    }
}

// Incoming hidden values are pointer words, independent of their semantic CHIR types.
void SaveIncomingWord(FunctionContext& context, const Location& source, int32_t offset)
{
    MemoryUtils::MoveAddress(context, RegisterUtils::ToLocation(x86::rax), source, x86::r11);
    context.GetAssembler().mov(x86::qword_ptr(x86::rbp, offset), x86::rax);
}
} // namespace


void FunctionAbiEmitter::SaveIncoming(const ParameterPlacement& placement)
{
    const auto& function = *context.GetFunction();
    const auto& allocation = context.GetRegisterAllocation();
    for (const auto parameter : function.GetParams()) {
        const auto& destination = *context.GetValueLocation(parameter);
        const auto& source = placement.locations.at(parameter);
        const auto type = placement.abiParameterTypes.at(parameter);
        if (IsAggregate(*parameter->GetType())) {
            MemoryUtils::MoveAddress(context, destination, source, x86::rax);
        } else {
            MemoryUtils::Move(context, destination, source, *type, x86::rax);
        }
    }
    if (placement.indirectReturn) {
        const auto slot = allocation.GetSRetSlot();
        JIT_ASSERT(slot && placement.sretLocation, "indirect entry has reserved sret storage");
        SaveIncomingWord(context, *placement.sretLocation,
            StackFrameUtils::GetSlotOffset(*slot, allocation.GetStackSlotCount()));
    }
    size_t index = 0;
    for (const auto& location : placement.genericTypeInfoLocations) {
        SaveIncomingWord(context, location, context.GetHiddenTypeInfoOffset(index++));
    }
    if (placement.outerTypeInfoLocation) {
        SaveIncomingWord(context, *placement.outerTypeInfoLocation, context.GetHiddenTypeInfoOffset(index++));
    }
    if (placement.thisTypeInfoLocation) {
        SaveIncomingWord(context, *placement.thisTypeInfoLocation, context.GetHiddenTypeInfoOffset(index++));
    }
    // All original operands are safe before normalization; only RAX/R11 are scratch.
    for (const auto& [parameter, location] : placement.basePointerLocations) {
        const auto reference = allocation.GetStructReference(context.GetValueNumeration().RequireId(parameter));
        JIT_ASSERT(reference, "incoming struct reference owns base state");
        MemoryUtils::MoveAddress(context, RegisterUtils::ToLocation(x86::rax), location, x86::r11);
        reference->CaptureBase(context.GetAssembler(), x86::rax);
    }
}

size_t FunctionAbiEmitter::PrepareCall(const CHIR::FuncCall& expression, const CHIR::Function& callee,
    const ParameterPlacement& placement, size_t dispatchScratchSize)
{
    ValidateCall(context, expression, callee, placement);
    JIT_ASSERT(expression.GetInstantiatedTypeArgs().size() == placement.genericTypeInfoLocations.size(),
        "instantiated generic arguments match the ABI placement");
    CallTypeInfoOperands typeInfos(context, expression, callee, placement, dispatchScratchSize);
    if (placement.indirectReturn) {
        context.GetMemoryEmitter().PrepareResult(*expression.GetResult());
    }
    CallBoxing(context).Prepare(expression);
    const auto scratch = typeInfos.Stage();
    context.GetAssembler().sub(x86::rsp, placement.stackSize);
    PlaceOperands(context, expression, callee, placement, typeInfos, true);
    PlaceOperands(context, expression, callee, placement, typeInfos, false);
    return placement.stackSize + scratch + dispatchScratchSize;
}

void FunctionAbiEmitter::CompleteCall(const CHIR::FuncCall& expression, const ParameterPlacement& placement,
    size_t stackAdjustment)
{
    context.GetAssembler().add(x86::rsp, stackAdjustment);
    if (CallBoxing(context).TryCompleteResult(expression)) {
        return;
    }
    if (placement.indirectReturn || !placement.returnLocation) {
        return;
    }
    MemoryUtils::Move(context, *context.GetValueLocation(expression.GetResult()), *placement.returnLocation,
        *placement.abiReturnType, x86::r11);
}

void FunctionAbiEmitter::SaveReturn(const ParameterPlacement& placement)
{
    if (placement.indirectReturn || !placement.returnLocation) {
        return;
    }
    const auto result = context.GetFunction()->GetReturnValue();
    JIT_ASSERT(result, "direct-return function has return storage");
    const auto& allocation = context.GetRegisterAllocation();
    const auto object = allocation.GetAllocationObject(context.GetValueNumeration().RequireId(result));
    JIT_ASSERT(object, "direct-return function has a sized return allocation");
    auto& a = context.GetAssembler();
    switch (context.GetGlobalContext().GetTypeLayouts().Get(*placement.abiReturnType).size) {
        case 1: a.movzx(x86::eax, x86::byte_ptr(x86::rbp, object->offset)); break;
        case 2: a.movzx(x86::eax, x86::word_ptr(x86::rbp, object->offset)); break;
        case 4: a.mov(x86::eax, x86::dword_ptr(x86::rbp, object->offset)); break;
        case 8: a.mov(x86::rax, x86::qword_ptr(x86::rbp, object->offset)); break;
        default: JIT_FAIL("direct return requires a supported scalar layout");
    }
    MemoryUtils::Move(context, *placement.returnLocation, RegisterUtils::ToLocation(x86::rax),
        *placement.abiReturnType, x86::r11);
}
} // namespace Cangjie::JIT::X86_64
