// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "SafepointRecorder.h"

#include "FunctionContext.h"
#include "GlobalContext.h"
#include "../../JitAssert.h"
#include "../../RegisterAllocation/SafepointLiveness.h"
#include "../../Utils/StackFrameUtils.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Value/Value.h"

#include <algorithm>
#include <functional>

namespace Cangjie::JIT::X86_64 {
namespace {
void InsertSlot(std::vector<int32_t>& slots, int32_t offset)
{
    auto position = std::lower_bound(slots.begin(), slots.end(), offset, std::greater<int32_t>());
    if (position == slots.end() || *position != offset) {
        slots.insert(position, offset);
    }
}

size_t InsertGcSlot(SafepointRoots& roots, int32_t offset)
{
    auto& slots = roots.gcRoots.slots;
    auto position = std::lower_bound(slots.begin(), slots.end(), offset, std::greater<int32_t>());
    const auto index = position - slots.begin();
    if (position == slots.end() || *position != offset) {
        slots.insert(position, offset);
        roots.derivedRoots.insert(roots.derivedRoots.begin() + index, FunctionMetadata::Roots{});
    }
    return static_cast<size_t>(index);
}

void AddTemporaryRoot(FunctionContext& context, const CHIR::Value& value, SafepointRoots& roots)
{
    const auto& allocation = context.GetRegisterAllocation();
    const auto id = context.GetValueNumeration().RequireId(&value);
    const auto& type = *value.GetType();
    JIT_ASSERT(roots.gcRoots.registers == 0, "temporary roots use preplanned frame slots");
    if (const auto object = allocation.GetValueObject(id)) {
        auto& layouts = context.GetGlobalContext().GetTypeLayouts();
        for (auto leaf : layouts.Get(*object->type).referenceOffsets) {
            InsertGcSlot(roots, object->offset + static_cast<int32_t>(leaf));
        }
    }
    if (const auto reference = allocation.GetStructReference(id)) {
        const auto index = InsertGcSlot(roots, reference->baseOffset);
        InsertSlot(roots.derivedRoots[index].slots, reference->addressOffset);
        return;
    }
    const auto offset = StackFrameUtils::GetSlotOffset(
        allocation.GetLocation(id).AsStack()->index, allocation.GetStackSlotCount());
    if (type.IsStruct() || type.IsTuple()) {
        InsertSlot(roots.stackRoots.slots, offset);
    } else if (type.IsRef()) {
        InsertGcSlot(roots, offset);
    }
}

void AddCallBoxes(FunctionContext& context, const CHIR::Expression& expression, SafepointRoots& roots)
{
    const auto& allocation = context.GetRegisterAllocation();
    if (const auto slots = allocation.GetCallBoxSlots(expression)) {
        for (auto slot : *slots) {
            if (slot) {
                InsertGcSlot(roots, StackFrameUtils::GetSlotOffset(*slot, allocation.GetStackSlotCount()));
            }
        }
    }
    if (auto slot = allocation.GetCallResultBoxSlot(expression)) {
        InsertGcSlot(roots, StackFrameUtils::GetSlotOffset(*slot, allocation.GetStackSlotCount()));
    }
}
} // namespace

void SafepointRecorder::Record(const CHIR::Expression& expression, const CHIR::Value* temporaryRoot)
{
    const auto offset = context.GetAssembler().offset();
    auto roots = ComputeSafepointLiveness(
        *context.GetFunction(), context.GetValueNumeration(), context.GetRegisterAllocation(),
        context.GetLiveness(), context.GetGlobalContext().GetTypeLayouts(), expression);
    AddCallBoxes(context, expression, roots);
    if (temporaryRoot) {
        AddTemporaryRoot(context, *temporaryRoot, roots);
    }
    if (!context.GetGlobalContext().IsStackGrowthEnabled()) {
        roots.stackRoots = {};
    }
    context.GetMetadata().RecordSafepoint(static_cast<uint32_t>(offset - 4),
        roots.gcRoots.registers, std::move(roots.gcRoots.slots),
        roots.stackRoots.registers, std::move(roots.stackRoots.slots), 0, std::move(roots.derivedRoots));
}
} // namespace Cangjie::JIT::X86_64
