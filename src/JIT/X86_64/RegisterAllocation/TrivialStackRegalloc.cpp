// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "TrivialStackRegalloc.h"

#include <utility>
#include <vector>

#include "../JitAssert.h"
#include "InterferenceGraph.h"
#include "../Utils/StackFrameUtils.h"
#include "../Utils/SystemVCallingConvention.h"
#include "../Utils/TypeLayouts.h"
#include "../Compilers/Context/FunctionAbiEmitter.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "ValueNumeration.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace Cangjie::JIT::X86_64 {

RegisterAllocation TrivialStackRegalloc::Allocate(
    const CHIR::Function& function, TypeLayouts& layouts, const ValueNumeration& numeration,
    const InterferenceGraph& interferenceGraph) const
{
    const auto valueCount = numeration.GetValueCount();
    JIT_ASSERT(interferenceGraph.GetNodeCount() == valueCount,
        "interference graph covers every numbered value");
    (void)interferenceGraph;

    std::vector<Location> locations;
    locations.reserve(valueCount);
    std::unordered_map<ValueNumeration::Id, FrameObject> valueObjects;
    std::unordered_map<ValueNumeration::Id, FrameObject> allocationObjects;
    std::unordered_map<ValueNumeration::Id, StructReference> structReferences;
    RegisterAllocation frame({}, valueCount);
    const auto placement = SystemVCallingConvention::GetNativeParameterPlacement(function);
    const auto sretSlot = placement.indirectReturn
        ? std::optional<size_t>(frame.ReserveStackSlots(1)) : std::nullopt;
    if (function.GetReturnType()->IsStruct() || function.GetReturnType()->IsTuple()) {
        layouts.Get(*function.GetReturnType());
    }
    for (ValueNumeration::Id valueId = 0; valueId < valueCount; ++valueId) {
        locations.push_back(Location::Stack(static_cast<Location::Index>(valueId)));
        auto value = numeration.GetValue(valueId);
        auto type = value->GetType();
        JIT_ASSERT(type, "frame planning requires resolved value types");
        if (type->IsRef()) {
            auto base = static_cast<const CHIR::RefType*>(type)->GetBaseType();
            if (base && !base->IsClass() && !base->IsRawArray() && !base->IsBox()) {
                layouts.Get(*base);
                const auto sideSlots = frame.ReserveStackSlots(2);
                structReferences.emplace(valueId, StructReference(
                    StackFrameUtils::GetSlotOffset(valueId, frame.GetStackSlotCount()),
                    StackFrameUtils::GetSlotOffset(sideSlots, frame.GetStackSlotCount()),
                    StackFrameUtils::GetSlotOffset(sideSlots + 1, frame.GetStackSlotCount())));
            }
        }
        if (!value->IsLocalVar()) {
            if (type->IsStruct() || type->IsTuple()) {
                layouts.Get(*type);
            }
            continue;
        }
        auto local = static_cast<const CHIR::LocalVar*>(value);
        auto expression = local->GetExpr();
        if (expression && expression->GetExprKind() == CHIR::ExprKind::ALLOCATE) {
            auto allocatedType = static_cast<const CHIR::Allocate*>(expression)->GetType();
            const bool sretAllocation = placement.indirectReturn && local == function.GetReturnValue() &&
                (allocatedType->IsStruct() || allocatedType->IsTuple());
            if (!allocatedType->IsClass() && !sretAllocation) {
                allocationObjects.emplace(valueId, frame.ReserveFrameObject(*allocatedType, layouts.Get(*allocatedType)));
            }
        } else if (type->IsStruct() || type->IsTuple() || type->IsUnit() || type->IsNothing()) {
            valueObjects.emplace(valueId, frame.ReserveFrameObject(*type, layouts.Get(*type)));
        }
    }
    RegisterAllocation allocation(std::move(locations), frame.GetStackSlotCount(), std::move(valueObjects),
        std::move(allocationObjects), sretSlot, std::move(structReferences));
    FunctionAbiEmitter::ReserveCallStorage(allocation, numeration);
    return allocation;
}

} // namespace Cangjie::JIT::X86_64
