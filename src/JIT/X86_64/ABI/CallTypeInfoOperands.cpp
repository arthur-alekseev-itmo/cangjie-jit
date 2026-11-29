// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "CallTypeInfoOperands.h"

#include <algorithm>
#include <limits>

#include "CallLocations.h"
#include "DispatchScratch.h"
#include "../Context/FunctionContext.h"
#include "../Context/GlobalContext.h"
#include "../JitAssert.h"
#include "../Machine/MemoryUtils.h"
#include "../Machine/RegisterUtils.h"
#include "SystemVCallingConvention.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Type/CustomTypeDef.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace Cangjie::JIT::X86_64 {
namespace {
namespace x86 = asmjit::x86;

bool NeedsDynamicTypeInfo(const CHIR::Type* type)
{
    return type && !type->IsGeneric() && !type->IsThis() && type->IsGenericRelated();
}

bool Selected(const Location& location, bool stackPass)
{
    return (location.AsIncomingStack() != nullptr) == stackPass;
}
} // namespace

CallTypeInfoOperands::CallTypeInfoOperands(FunctionContext& context, const CHIR::FuncCall& call,
    const CHIR::Function& callee, const ParameterPlacement& placement, size_t dispatchScratchSize)
    : context(context), call(call), callee(callee), placement(placement), dispatchScratchSize(dispatchScratchSize)
{
    deadOuter = HasDeadOuter();
    if (dispatchScratchSize) {
        return;
    }
    if (placement.outerTypeInfoLocation && !deadOuter) {
        outerType = static_cast<const CHIR::ApplyBase&>(call).GetInstParentCustomTyOfCallee(
            context.GetGlobalContext().GetCHIRBuilder());
        JIT_ASSERT(outerType, "direct call has instantiated outer type information");
    }
    if (placement.thisTypeInfoLocation) {
        thisType = call.GetThisType();
        JIT_ASSERT(thisType, "direct static call has this type information");
    }
}

bool CallTypeInfoOperands::HasDeadOuter() const
{
    const auto kind = call.GetExprKind();
    if ((kind != CHIR::ExprKind::APPLY && kind != CHIR::ExprKind::TRY_APPLY) ||
        callee.IsImportedFunc() || callee.IsInExtend() || callee.TestAttr(CHIR::Attribute::STATIC)) {
        return false;
    }
    const auto parent = callee.GetParentCustomTypeDef();
    if (!parent || !parent->IsStruct() || !parent->GetGenericTypeParams().empty() ||
        (!callee.IsConstructor() && !callee.IsMemberFunc())) {
        return false;
    }
    const auto& arguments = call.GetInstantiatedTypeArgs();
    return arguments.size() == callee.GetGenericTypeParams().size() &&
        std::none_of(arguments.begin(), arguments.end(), [](const CHIR::Type* type) {
            return !type || type->IsGenericRelated();
        });
}

bool CallTypeInfoOperands::NeedsStaging() const
{
    const auto& arguments = call.GetInstantiatedTypeArgs();
    return std::any_of(arguments.begin(), arguments.end(), NeedsDynamicTypeInfo) ||
        NeedsDynamicTypeInfo(outerType) || NeedsDynamicTypeInfo(thisType);
}

size_t CallTypeInfoOperands::Stage()
{
    if (!NeedsStaging()) {
        return 0;
    }
    const auto count = call.GetInstantiatedTypeArgs().size() +
        (!dispatchScratchSize && placement.outerTypeInfoLocation ? 1 : 0) +
        (!dispatchScratchSize && placement.thisTypeInfoLocation ? 1 : 0);
    JIT_ASSERT(count <= (static_cast<size_t>(std::numeric_limits<int32_t>::max()) - 15) / sizeof(uint64_t),
        "staged type information fits the call scratch area");
    stagingSize = (count * sizeof(uint64_t) + 15) & ~size_t{15};
    context.GetAssembler().sub(x86::rsp, stagingSize);
    StageGenerics();
    StageOuter();
    StageThis();
    return stagingSize;
}

void CallTypeInfoOperands::StageGenerics()
{
    const auto& arguments = call.GetInstantiatedTypeArgs();
    for (size_t i = 0; i < arguments.size(); ++i) {
        JIT_ASSERT(arguments[i], "instantiated generic type information is present");
        StageOne(arguments[i], i);
    }
}

void CallTypeInfoOperands::StageOuter()
{
    if (dispatchScratchSize || !placement.outerTypeInfoLocation) {
        return;
    }
    JIT_ASSERT(outerType || deadOuter, "outer type information has a type or is provably dead");
    StageOne(outerType, call.GetInstantiatedTypeArgs().size());
}

void CallTypeInfoOperands::StageThis()
{
    if (dispatchScratchSize || !placement.thisTypeInfoLocation) {
        return;
    }
    JIT_ASSERT(thisType, "static this type information is present");
    const auto index = call.GetInstantiatedTypeArgs().size() + (placement.outerTypeInfoLocation ? 1 : 0);
    StageOne(thisType, index);
}

void CallTypeInfoOperands::StageOne(const CHIR::Type* type, size_t index)
{
    auto& assembler = context.GetAssembler();
    if (type) {
        context.GetTypeInfoEmitter().LoadTypeInfo(*type, x86::rax);
    } else {
        assembler.xor_(x86::eax, x86::eax);
    }
    assembler.mov(x86::qword_ptr(x86::rsp, static_cast<int32_t>(index * sizeof(uint64_t))), x86::rax);
}

void CallTypeInfoOperands::Place(bool stackPass)
{
    PlaceGenerics(stackPass);
    PlaceOuter(stackPass);
    PlaceThis(stackPass);
}

void CallTypeInfoOperands::PlaceGenerics(bool stackPass)
{
    const auto& arguments = call.GetInstantiatedTypeArgs();
    for (size_t i = 0; i < arguments.size(); ++i) {
        const auto& location = placement.genericTypeInfoLocations[i];
        if (!Selected(location, stackPass)) {
            continue;
        }
        PlaceOne(location, arguments[i], stagingSize != 0,
            static_cast<int32_t>(placement.stackSize + i * sizeof(uint64_t)));
    }
}

void CallTypeInfoOperands::PlaceOuter(bool stackPass)
{
    if (!placement.outerTypeInfoLocation || !Selected(*placement.outerTypeInfoLocation, stackPass)) {
        return;
    }
    const auto offset = dispatchScratchSize
        ? placement.stackSize + stagingSize + static_cast<size_t>(DispatchScratch::OUTER_TYPE_INFO)
        : placement.stackSize + call.GetInstantiatedTypeArgs().size() * sizeof(uint64_t);
    PlaceOne(*placement.outerTypeInfoLocation, outerType, dispatchScratchSize || stagingSize,
        static_cast<int32_t>(offset));
}

void CallTypeInfoOperands::PlaceThis(bool stackPass)
{
    if (!placement.thisTypeInfoLocation || !Selected(*placement.thisTypeInfoLocation, stackPass)) {
        return;
    }
    const auto index = call.GetInstantiatedTypeArgs().size() + (placement.outerTypeInfoLocation ? 1 : 0);
    const auto offset = dispatchScratchSize
        ? placement.stackSize + stagingSize + static_cast<size_t>(DispatchScratch::THIS_TYPE_INFO)
        : placement.stackSize + index * sizeof(uint64_t);
    PlaceOne(*placement.thisTypeInfoLocation, thisType, dispatchScratchSize || stagingSize,
        static_cast<int32_t>(offset));
}

void CallTypeInfoOperands::PlaceOne(const Location& location, const CHIR::Type* type, bool staged, int32_t offset)
{
    auto& assembler = context.GetAssembler();
    if (staged) {
        assembler.mov(x86::rax, x86::qword_ptr(x86::rsp, offset));
    } else if (type) {
        context.GetTypeInfoEmitter().LoadTypeInfo(*type, x86::rax);
    } else {
        assembler.xor_(x86::eax, x86::eax);
    }
    MemoryUtils::MoveAddress(context, AsOutgoingLocation(location), RegisterUtils::ToLocation(x86::rax), x86::r11);
}
} // namespace Cangjie::JIT::X86_64
