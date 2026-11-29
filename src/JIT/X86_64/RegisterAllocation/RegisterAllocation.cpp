// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "RegisterAllocation.h"

#include <ostream>
#include <utility>
#include <algorithm>
#include <limits>

#include "../Machine/StackFrameUtils.h"

#include "../JitAssert.h"
namespace Cangjie::JIT::X86_64 {
namespace {
constexpr size_t REGISTER_TYPE_COUNT = static_cast<size_t>(GPRegisterType::COUNT);
constexpr size_t OPERAND_WIDTH_COUNT = static_cast<size_t>(OperandWidth::COUNT);

constexpr const char* REGISTER_NAMES[REGISTER_TYPE_COUNT][OPERAND_WIDTH_COUNT] = {
    {"AL", "AX", "EAX", "RAX"},
    {"BL", "BX", "EBX", "RBX"},
    {"CL", "CX", "ECX", "RCX"},
    {"DL", "DX", "EDX", "RDX"},
    {"SIL", "SI", "ESI", "RSI"},
    {"DIL", "DI", "EDI", "RDI"},
    {"BPL", "BP", "EBP", "RBP"},
    {"SPL", "SP", "ESP", "RSP"},
    {"R8B", "R8W", "R8D", "R8"},
    {"R9B", "R9W", "R9D", "R9"},
    {"R10B", "R10W", "R10D", "R10"},
    {"R11B", "R11W", "R11D", "R11"},
    {"R12B", "R12W", "R12D", "R12"},
    {"R13B", "R13W", "R13D", "R13"},
    {"R14B", "R14W", "R14D", "R14"},
    {"R15B", "R15W", "R15D", "R15"},
};

const char* GetRegisterName(GPRegisterType type, OperandWidth width) noexcept
{
    const auto registerIndex = static_cast<size_t>(type);
    const auto widthIndex = static_cast<size_t>(width);
    if (registerIndex >= REGISTER_TYPE_COUNT || widthIndex >= OPERAND_WIDTH_COUNT) {
        return "UNKNOWN";
    }
    return REGISTER_NAMES[registerIndex][widthIndex];
}

void DumpLocation(const Location& location, std::ostream& output)
{
    if (auto stack = location.AsStack(); stack != nullptr) {
        output << "STACK(" << stack->index << ')';
        return;
    }
    if (auto reg = location.AsGpRegister(); reg != nullptr) {
        output << "REG(" << reg->index << ", " << GetRegisterName(reg->type, reg->width) << ')';
        return;
    }

    if (auto reg = location.AsSimdRegister()) {
        output << "XMM(" << reg->index << ')';
        return;
    }
    auto stack = location.AsIncomingStack();
    JIT_ASSERT(stack != nullptr, "location is a stack, register or incoming stack slot");
    output << "INCOMING_STACK(" << stack->index << ')';
}
} // namespace

RegisterAllocation::RegisterAllocation(std::vector<Location> locations, size_t stackSlotCount,
    std::unordered_map<ValueNumeration::Id, FrameObject> valueObjects,
    std::unordered_map<ValueNumeration::Id, FrameObject> allocationObjects, std::optional<size_t> sretSlot,
    std::unordered_map<ValueNumeration::Id, StructReference> structReferences) noexcept
    : locations(std::move(locations)), valueObjects(std::move(valueObjects)),
      allocationObjects(std::move(allocationObjects)), sretSlot(sretSlot),
      structReferences(std::move(structReferences)), stackSlotCount(stackSlotCount)
{
}

const Location& RegisterAllocation::GetLocation(ValueNumeration::Id valueId) const noexcept
{
    JIT_ASSERT(static_cast<size_t>(valueId) < locations.size(), "value is allocated");
    return locations[valueId];
}

size_t RegisterAllocation::GetLocationCount() const noexcept
{
    return locations.size();
}

size_t RegisterAllocation::GetStackSlotCount() const noexcept
{
    return stackSlotCount;
}

size_t RegisterAllocation::ReserveStackSlots(size_t count) noexcept
{
    const auto first = stackSlotCount;
    stackSlotCount += count;
    return first;
}

FrameObject RegisterAllocation::ReserveFrameObject(const CHIR::Type& type, const TypeLayout& layout)
{
    constexpr size_t WORD = sizeof(uint64_t);
    JIT_ASSERT(layout.alignment && (layout.alignment & (layout.alignment - 1)) == 0 &&
        layout.alignment <= 16, "JIT unsupported layout: frame alignment exceeds x86-64 stack alignment");
    const auto bytes = std::max(layout.size, WORD);
    JIT_ASSERT(bytes < static_cast<size_t>(std::numeric_limits<int32_t>::max()),
        "JIT unsupported layout: frame object too large");
    const auto words = (bytes + WORD - 1) / WORD;
    JIT_ASSERT(stackSlotCount < static_cast<size_t>(std::numeric_limits<int32_t>::max()) / WORD - words - 2,
        "JIT unsupported layout: frame too large");
    auto count = stackSlotCount + words;
    // Slots descend from RBP-16; align the lowest address, not the first slot.
    while (((count + 1) * WORD) % layout.alignment != 0) {
        ++count;
    }
    stackSlotCount = count;
    return {StackFrameUtils::GetSlotOffset(count - 1, count), layout.size, layout.alignment, &type};
}

const FrameObject* RegisterAllocation::GetValueObject(ValueNumeration::Id valueId) const noexcept
{
    auto found = valueObjects.find(valueId);
    return found == valueObjects.end() ? nullptr : &found->second;
}

const FrameObject* RegisterAllocation::GetAllocationObject(ValueNumeration::Id valueId) const noexcept
{
    auto found = allocationObjects.find(valueId);
    return found == allocationObjects.end() ? nullptr : &found->second;
}

std::optional<size_t> RegisterAllocation::GetSRetSlot() const noexcept
{
    return sretSlot;
}

const StructReference* RegisterAllocation::GetStructReference(ValueNumeration::Id valueId) const noexcept
{
    auto found = structReferences.find(valueId);
    return found == structReferences.end() ? nullptr : &found->second;
}

void RegisterAllocation::ReserveCallBoxSlots(
    const CHIR::Expression& expression, const std::vector<bool>& arguments, bool result)
{
    if (std::any_of(arguments.begin(), arguments.end(), [](bool boxed) { return boxed; })) {
        auto& slots = callBoxSlots[&expression];
        slots.resize(arguments.size());
        for (size_t i = 0; i < arguments.size(); ++i) {
            if (arguments[i]) {
                slots[i] = ReserveStackSlots(1);
            }
        }
    }
    if (result) {
        callResultBoxSlots.emplace(&expression, ReserveStackSlots(1));
    }
}

const std::vector<std::optional<size_t>>* RegisterAllocation::GetCallBoxSlots(
    const CHIR::Expression& expression) const noexcept
{
    const auto found = callBoxSlots.find(&expression);
    return found == callBoxSlots.end() ? nullptr : &found->second;
}

std::optional<size_t> RegisterAllocation::GetCallResultBoxSlot(const CHIR::Expression& expression) const noexcept
{
    const auto found = callResultBoxSlots.find(&expression);
    return found == callResultBoxSlots.end() ? std::nullopt : std::optional<size_t>(found->second);
}

void RegisterAllocation::Dump(std::ostream& output) const
{
    output << "RegisterAllocation(values=" << locations.size() << ", stackSlots=" << stackSlotCount << ")\n";
    for (size_t index = 0; index < locations.size(); ++index) {
        output << index << ": ";
        DumpLocation(locations[index], output);
        output << '\n';
    }
}

} // namespace Cangjie::JIT::X86_64
