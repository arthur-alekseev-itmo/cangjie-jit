// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "SafepointLiveness.h"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../Analysis/Liveness.h"
#include "../JitAssert.h"
#include "../Machine/StackFrameUtils.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace Cangjie::JIT::X86_64 {
namespace {
using Id = ValueNumeration::Id;
using Bits = std::vector<unsigned char>;

bool IsObjectType(const CHIR::Type& type)
{
    if (!type.IsRef()) {
        return false;
    }
    auto base = static_cast<const CHIR::RefType&>(type).GetBaseType();
    return base && (base->IsClass() || base->IsRawArray() || base->IsBox());
}

std::optional<Id> GetExceptionalResult(const CHIR::Block& predecessor, const CHIR::Block& successor,
    const ValueNumeration& numbers)
{
    const auto count = predecessor.GetExpressionsNum();
    if (count == 0) {
        return std::nullopt;
    }
    auto expression = predecessor.GetExpressionByIdx(count - 1);
    if (expression->GetSuccessAndErrorBlocks().second != &successor) {
        return std::nullopt;
    }
    auto result = expression->GetResult();
    return result ? numbers.GetId(result) : std::nullopt;
}

// Forward must-initialization, intersecting incoming edges.
Bits ComputeInitializedAtBlock(const std::vector<CHIR::Block*>& blocks,
    const std::vector<std::vector<size_t>>& predecessors, const std::vector<unsigned char>& reachable,
    const std::vector<size_t>& work, size_t entry, size_t target, const ValueNumeration& numbers)
{
    const size_t count = numbers.GetValueCount();
    std::vector<Bits> initializedIn(blocks.size(), Bits(count, 1)), initializedOut = initializedIn;
    Bits parameters(count);
    for (Id id = numbers.GetParameterOffset(); id < numbers.GetLocalOffset(); ++id) {
        parameters[id] = 1;
    }
    bool changed;
    do {
        changed = false;
        for (const auto block : work) {
            Bits before(count, 1);
            if (block == entry) {
                before = parameters;
            } else {
                for (const auto pred : predecessors[block]) {
                    if (!reachable[pred]) {
                        continue;
                    }
                    for (size_t id = 0; id < count; ++id) {
                        before[id] &= initializedOut[pred][id];
                    }
                    if (const auto result = GetExceptionalResult(*blocks[pred], *blocks[block], numbers)) {
                        before[*result] = 0;
                    }
                }
            }
            Bits after = before;
            for (size_t i = 0; i < blocks[block]->GetExpressionsNum(); ++i) {
                if (auto result = blocks[block]->GetExpressionByIdx(i)->GetResult()) {
                    if (const auto id = numbers.GetId(result)) {
                        after[*id] = 1;
                    }
                }
            }
            if (before != initializedIn[block] || after != initializedOut[block]) {
                initializedIn[block] = std::move(before);
                initializedOut[block] = std::move(after);
                changed = true;
            }
        }
    } while (changed);
    return std::move(initializedIn[target]);
}

using RootOffsets = std::map<int32_t, std::vector<int32_t>, std::greater<int32_t>>;

void SortUnique(std::vector<int32_t>& offsets)
{
    std::sort(offsets.begin(), offsets.end(), std::greater<int32_t>());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
}

int32_t ValueOffset(const RegisterAllocation& allocation, Id id)
{
    return StackFrameUtils::GetSlotOffset(
        allocation.GetLocation(id).AsStack()->index, allocation.GetStackSlotCount());
}

void AddLeaves(const FrameObject* object, TypeLayouts& layouts, RootOffsets& roots)
{
    if (object) {
        for (auto leaf : layouts.Get(*object->type).referenceOffsets) {
            roots.try_emplace(object->offset + static_cast<int32_t>(leaf));
        }
    }
}

// Follow interior/alias chains to retain the payload even when its allocation SSA id is dead.
void RetainStackOwner(Id id, const ValueNumeration& numbers, const RegisterAllocation& allocation,
    TypeLayouts& layouts, const Bits& initialized, RootOffsets& roots, std::unordered_set<Id>& seen)
{
    JIT_ASSERT(initialized[id] && seen.insert(id).second,
        "uninitialized or cyclic reference provenance at safepoint");
    AddLeaves(allocation.GetAllocationObject(id), layouts, roots);
    AddLeaves(allocation.GetValueObject(id), layouts, roots);
    auto value = numbers.GetValue(id);
    auto expression = value->IsLocalVar() ? static_cast<const CHIR::LocalVar*>(value)->GetExpr() : nullptr;
    if (!expression) {
        return;
    }
    const auto kind = expression->GetExprKind();
    if (kind == CHIR::ExprKind::GET_ELEMENT_REF || kind == CHIR::ExprKind::GET_ELEMENT_BY_NAME ||
        kind == CHIR::ExprKind::CONSTANT) {
        if (auto base = numbers.GetId(expression->GetOperand(0))) {
            RetainStackOwner(*base, numbers, allocation, layouts, initialized, roots, seen);
        }
    }
}

Bits InitializedBefore(const CHIR::Function& function, const ValueNumeration& numbers,
    const RegisterAllocation& allocation, const Liveness& liveness, const CHIR::Expression& target)
{
    auto body = function.GetBody();
    const size_t count = numbers.GetValueCount();
    JIT_ASSERT(body != nullptr && allocation.GetLocationCount() == count,
        "safepoint liveness runs on a complete allocation");
    // The analysis relies on a value's slot retaining its value after its last
    // ordinary use, e.g. when it is the base of a live derived pointer.
    std::unordered_set<size_t> slots;
    for (Id id = 0; id < count; ++id) {
        auto slot = allocation.GetLocation(id).AsStack();
        JIT_ASSERT(slot != nullptr && slots.insert(slot->index).second,
            "safepoint liveness requires distinct stack locations");
    }
    const auto& blocks = liveness.GetBlocks();
    // GetBlockIndex asserts that the block belongs to the analyzed function.
    const auto entry = liveness.GetBlockIndex(body->GetEntryBlock());
    std::vector<std::vector<size_t>> successors(blocks.size()), predecessors(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i) {
        for (auto successor : blocks[i]->GetSuccessors()) {
            const auto found = liveness.GetBlockIndex(successor);
            successors[i].push_back(found);
            predecessors[found].push_back(i);
        }
    }
    std::vector<unsigned char> reachable(blocks.size());
    std::vector<size_t> work{entry};
    reachable[entry] = 1;
    for (size_t n = 0; n < work.size(); ++n) {
        for (auto next : successors[work[n]]) {
            if (!reachable[next]) {
                reachable[next] = 1;
                work.push_back(next);
            }
        }
    }
    const auto targetBlock = liveness.GetBlockIndex(target.GetParentBlock());
    JIT_ASSERT(reachable[targetBlock], "safepoint is in a reachable block");
    for (auto b : work) {
        for (auto expr : blocks[b]->GetExpressions()) {
            auto result = expr->GetResult();
            JIT_ASSERT(!result || numbers.GetId(result),
                "expression result is missing from value numeration");
            for (size_t operand = 0; operand < expr->GetNumOfNonSuccessorOperands(); ++operand) {
                auto value = expr->GetOperand(operand);
                JIT_ASSERT(!(value && (value->IsLocalVar() || value->IsParameter()) && !numbers.GetId(value)),
                    "expression operand is missing from value numeration");
            }
        }
    }

    const size_t b = targetBlock;
    Bits initialized = ComputeInitializedAtBlock(blocks, predecessors, reachable, work, entry, b, numbers);
    JIT_ASSERT(liveness.ContainsExpression(target), "safepoint expression belongs to its block");
    const auto expressions = blocks[b]->GetExpressions();
    for (auto expr : expressions) {
        if (expr == &target) {
            break;
        }
        if (auto result = expr->GetResult()) {
            if (auto id = numbers.GetId(result)) {
                initialized[*id] = 1;
            }
        }
    }
    // Ensure a try-result is not used on the exception edge. Such a value is
    // uninitialized even though the ordinary transfer kills the definition.
    const auto branches = target.GetSuccessAndErrorBlocks();
    if (branches.second && target.GetResult()) {
        const auto id = numbers.GetId(target.GetResult());
        JIT_ASSERT(!(id && Liveness::Contains(liveness.GetLiveIn(branches.second), *id)),
            "try result is not live on its exception edge");
    }
    return initialized;
}

void AddLiveValue(Id id, const ValueNumeration& numbers, const RegisterAllocation& allocation,
    TypeLayouts& layouts, const Bits& initialized, RootOffsets& roots, std::vector<int32_t>& stack)
{
    JIT_ASSERT(initialized[id], "live safepoint value is initialized");
    auto value = numbers.GetValue(id);
    const auto& type = *value->GetType();
    auto expression = value->IsLocalVar() ? static_cast<const CHIR::LocalVar*>(value)->GetExpr() : nullptr;
    if (expression && expression->GetExprKind() == CHIR::ExprKind::GET_EXCEPTION) {
        return; // The runtime ExceptionWrapper is unmanaged.
    }
    if (const auto reference = allocation.GetStructReference(id)) {
        roots[reference->baseOffset].push_back(reference->addressOffset);
        std::unordered_set<Id> seen;
        RetainStackOwner(id, numbers, allocation, layouts, initialized, roots, seen);
        return;
    }
    if (type.IsStruct() || type.IsTuple()) {
        std::unordered_set<Id> seen;
        RetainStackOwner(id, numbers, allocation, layouts, initialized, roots, seen);
        stack.push_back(ValueOffset(allocation, id));
        return;
    }
    if (IsObjectType(type)) {
        auto base = static_cast<const CHIR::RefType&>(type).GetBaseType();
        if (type.IsLocalRegion() || base->IsLocalRegion()) {
            const bool allocatedHere = expression &&
                (expression->GetExprKind() == CHIR::ExprKind::ALLOCATE ||
                    expression->GetExprKind() == CHIR::ExprKind::TRY_ALLOCATE);
            JIT_ASSERT(base->IsClass() && (base->IsMustLocalRegion() || allocatedHere),
                "live maybe-local reference cannot be represented as a GC root");
            return;
        }
        roots.try_emplace(ValueOffset(allocation, id));
        return;
    }
    JIT_ASSERT(!type.IsRef(), "interior reference has preplanned owner state");
    layouts.Get(type);
}
} // namespace

SafepointRoots ComputeSafepointLiveness(const CHIR::Function& function,
    const ValueNumeration& numbers, const RegisterAllocation& allocation, const Liveness& liveness,
    TypeLayouts& layouts, const CHIR::Expression& target)
{
    const auto initialized = InitializedBefore(function, numbers, allocation, liveness, target);
    const auto& live = liveness.GetLiveBefore(target);
    RootOffsets roots;
    FunctionMetadata::Roots gc{0, {}}, stack{0, {}};
    for (Id id = 0; id < numbers.GetValueCount(); ++id) {
        if (Liveness::Contains(live, id)) {
            AddLiveValue(id, numbers, allocation, layouts, initialized, roots, stack.slots);
        }
    }
    if (auto sret = allocation.GetSRetSlot()) {
        stack.slots.push_back(StackFrameUtils::GetSlotOffset(*sret, allocation.GetStackSlotCount()));
    }
    SortUnique(stack.slots);
    FunctionMetadata::DerivedRoots derived;
    for (auto& [offset, addresses] : roots) {
        gc.slots.push_back(offset);
        SortUnique(addresses);
        derived.push_back({0, std::move(addresses)});
    }
    return {std::move(gc), std::move(stack), std::move(derived)};
}
} // namespace Cangjie::JIT::X86_64
