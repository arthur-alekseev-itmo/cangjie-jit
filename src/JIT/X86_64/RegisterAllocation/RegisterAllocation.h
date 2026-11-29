// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_REGISTER_ALLOCATION_REGISTER_ALLOCATION_H
#define CANGJIE_JIT_X86_64_REGISTER_ALLOCATION_REGISTER_ALLOCATION_H

#include <cstddef>
#include <iosfwd>
#include <optional>
#include <unordered_map>
#include <vector>

#include "../Machine/Location.h"
#include "../Analysis/ValueNumeration.h"
#include "../Memory/StructReference.h"
#include "../Types/TypeLayouts.h"

namespace Cangjie::CHIR {
class Expression;
}

namespace Cangjie::JIT::X86_64 {

struct FrameObject {
    int32_t offset;
    size_t size;
    size_t alignment;
    const CHIR::Type* type;
};

class RegisterAllocation final {
public:
    RegisterAllocation(std::vector<Location> locations, size_t stackSlotCount,
        std::unordered_map<ValueNumeration::Id, FrameObject> valueObjects = {},
        std::unordered_map<ValueNumeration::Id, FrameObject> allocationObjects = {},
        std::optional<size_t> sretSlot = {},
        std::unordered_map<ValueNumeration::Id, StructReference> structReferences = {}) noexcept;

    const Location& GetLocation(ValueNumeration::Id valueId) const noexcept;
    size_t GetLocationCount() const noexcept;
    size_t ReserveStackSlots(size_t count) noexcept;
    size_t GetStackSlotCount() const noexcept;
    FrameObject ReserveFrameObject(const CHIR::Type& type, const TypeLayout& layout);
    const FrameObject* GetValueObject(ValueNumeration::Id valueId) const noexcept;
    const FrameObject* GetAllocationObject(ValueNumeration::Id valueId) const noexcept;
    std::optional<size_t> GetSRetSlot() const noexcept;
    const StructReference* GetStructReference(ValueNumeration::Id valueId) const noexcept;
    void ReserveCallBoxSlots(const CHIR::Expression& expression, const std::vector<bool>& arguments, bool result);
    const std::vector<std::optional<size_t>>* GetCallBoxSlots(const CHIR::Expression& expression) const noexcept;
    std::optional<size_t> GetCallResultBoxSlot(const CHIR::Expression& expression) const noexcept;
    void Dump(std::ostream& output) const;

private:
    std::vector<Location> locations;
    std::unordered_map<ValueNumeration::Id, FrameObject> valueObjects;
    std::unordered_map<ValueNumeration::Id, FrameObject> allocationObjects;
    std::optional<size_t> sretSlot;
    std::unordered_map<ValueNumeration::Id, StructReference> structReferences;
    std::unordered_map<const CHIR::Expression*, std::vector<std::optional<size_t>>> callBoxSlots;
    std::unordered_map<const CHIR::Expression*, size_t> callResultBoxSlots;
    size_t stackSlotCount;
};

} // namespace Cangjie::JIT::X86_64

#endif // CANGJIE_JIT_X86_64_REGISTER_ALLOCATION_REGISTER_ALLOCATION_H
