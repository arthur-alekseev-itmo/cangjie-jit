// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "FunctionAbiEmitter.h"

#include <algorithm>
#include <limits>
#include <vector>

#include "FunctionContext.h"
#include "GlobalContext.h"
#include "../../JitAssert.h"
#include "../../Utils/MemoryUtils.h"
#include "../../Utils/RegisterUtils.h"
#include "../../Utils/StackFrameUtils.h"
#include "../../Utils/SystemVCallingConvention.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Type/CustomTypeDef.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace Cangjie::JIT::X86_64 {
namespace {
namespace x86 = asmjit::x86;

bool IsAggregate(const CHIR::Type& type)
{
    return type.IsStruct() || type.IsTuple();
}

bool IsManagedReference(const CHIR::Type& type)
{
    const auto base = type.IsRef() ? static_cast<const CHIR::RefType&>(type).GetBaseType() : &type;
    return base && (base->IsClass() || base->IsRawArray() || base->IsBox());
}

int32_t BoxOffset(const RegisterAllocation& allocation, size_t slot)
{
    return StackFrameUtils::GetSlotOffset(slot, allocation.GetStackSlotCount());
}

size_t ArgumentStart(const CHIR::FuncCall& expression)
{
    switch (expression.GetExprKind()) {
        case CHIR::ExprKind::APPLY: case CHIR::ExprKind::TRY_APPLY:
        case CHIR::ExprKind::INVOKE: case CHIR::ExprKind::TRY_INVOKE:
            return 1;
        case CHIR::ExprKind::INVOKESTATIC: case CHIR::ExprKind::TRY_INVOKESTATIC:
            return 2;
        default: JIT_FAIL("managed ABI requires a direct or dynamic call");
    }
}

const CHIR::Value* GetArgument(const CHIR::FuncCall& expression, size_t index)
{
    const auto operand = ArgumentStart(expression) + index;
    JIT_ASSERT(operand < expression.GetSuccessorIndex(0), "call argument index is in range");
    return expression.GetOperand(operand);
}

Location AsOutgoingLocation(const Location& location)
{
    if (const auto stack = location.AsIncomingStack()) {
        return Location::Stack(stack->index, Location::StackBase::Rsp);
    }
    return location;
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
        const auto type = GetArgument(expression, i)->GetType();
        JIT_ASSERT(MatchesType(context, *type, *placement.abiParameterTypes.at(parameters[i])),
            "Call argument does not match its instantiated ABI type");
        layouts.Get(*type);
    }
}

void AllocateBox(FunctionContext& context, const CHIR::FuncCall& expression, const CHIR::Type& type, size_t slot)
{
    const auto& layout = context.GetGlobalContext().GetTypeLayouts().Get(type);
    auto& a = context.GetAssembler();

    /// Emits CJ_MCC_NewObject(type info of type, size)
    context.GetTypeInfoEmitter().LoadTypeInfo(type, x86::rdi);
    a.mov(x86::esi, static_cast<uint32_t>((layout.size + 15) & ~size_t{7}));
    a.long_().mov(x86::r11, asmjit::imm(reinterpret_cast<uintptr_t>(
        context.GetGlobalContext().GetRuntimeBindings().GetNewObject())));
    a.call(x86::r11);

    context.GetSafepointRecorder().Record(expression);
    a.mov(x86::qword_ptr(x86::rbp, BoxOffset(context.GetRegisterAllocation(), slot)), x86::rax);
    for (const auto offset : layout.referenceOffsets) {
        a.mov(x86::qword_ptr(x86::rax, static_cast<int32_t>(sizeof(uint64_t) + offset)), 0);
    }
}

void PrepareBoxes(FunctionContext& context, const CHIR::FuncCall& expression)
{
    const auto& allocation = context.GetRegisterAllocation();
    if (const auto slots = allocation.GetCallBoxSlots(expression)) {
        for (size_t i = 0; i < slots->size(); ++i) {
            if (const auto slot = (*slots)[i]) {
                const auto& argument = GetArgument(expression, i);
                AllocateBox(context, expression, *argument->GetType(), *slot);
                context.GetMemoryEmitter().CopyToBox(*argument, BoxOffset(allocation, *slot), expression);
            }
        }
    }
    if (const auto slot = allocation.GetCallResultBoxSlot(expression)) {
        const auto& type = *expression.GetResult()->GetType();
        if (!IsManagedReference(type)) {
            AllocateBox(context, expression, type, *slot);
        }
    }
}

void ClearBoxes(FunctionContext& context, const CHIR::FuncCall& expression)
{
    const auto& allocation = context.GetRegisterAllocation();
    auto& a = context.GetAssembler();
    if (const auto slots = allocation.GetCallBoxSlots(expression)) {
        for (const auto slot : *slots) {
            if (slot) {
                a.mov(x86::qword_ptr(x86::rbp, BoxOffset(allocation, *slot)), 0);
            }
        }
    }
    if (const auto slot = allocation.GetCallResultBoxSlot(expression)) {
        a.mov(x86::qword_ptr(x86::rbp, BoxOffset(allocation, *slot)), 0);
    }
}

bool HasDeadOuterTypeInfo(const CHIR::FuncCall& expression, const CHIR::Function& callee)
{
    const auto kind = expression.GetExprKind();
    if ((kind != CHIR::ExprKind::APPLY && kind != CHIR::ExprKind::TRY_APPLY) ||
        callee.IsImportedFunc() || callee.IsInExtend() || callee.TestAttr(CHIR::Attribute::STATIC)) {
        return false;
    }
    const auto parent = callee.GetParentCustomTypeDef();
    if (!parent || !parent->IsStruct() || !parent->GetGenericTypeParams().empty() ||
        (!callee.IsConstructor() && !callee.IsMemberFunc())) {
        return false;
    }
    const auto& arguments = expression.GetInstantiatedTypeArgs();
    return arguments.size() == callee.GetGenericTypeParams().size() &&
        std::none_of(arguments.begin(), arguments.end(), [](const CHIR::Type* type) {
            return !type || type->IsGenericRelated();
        });
}

bool NeedsDynamicTypeInfo(const CHIR::Type* type)
{
    return type && !type->IsGeneric() && !type->IsThis() && type->IsGenericRelated();
}

// Dynamic TI helpers may clobber argument registers, so stage all TI before placement.
size_t StageTypeInfos(FunctionContext& context, const CHIR::FuncCall& expression,
    const ParameterPlacement& placement, const CHIR::Type* outer, const CHIR::Type* thisType,
    bool deadOuter, bool dispatch)
{
    const auto& arguments = expression.GetInstantiatedTypeArgs();
    const bool dynamic = std::any_of(arguments.begin(), arguments.end(), NeedsDynamicTypeInfo) ||
        NeedsDynamicTypeInfo(outer) || NeedsDynamicTypeInfo(thisType);
    if (!dynamic) {
        return 0;
    }
    const auto count = arguments.size() + (!dispatch && placement.outerTypeInfoLocation ? 1 : 0) +
        (!dispatch && placement.thisTypeInfoLocation ? 1 : 0);
    JIT_ASSERT(count <= (static_cast<size_t>(std::numeric_limits<int32_t>::max()) - 15) / sizeof(uint64_t),
        "staged type information fits the call scratch area");
    const auto size = (count * sizeof(uint64_t) + 15) & ~size_t{15};
    auto& a = context.GetAssembler();
    a.sub(x86::rsp, size);
    size_t index = 0;
    const auto stage = [&](const CHIR::Type* type) {
        if (type) {
            context.GetTypeInfoEmitter().LoadTypeInfo(*type, x86::rax);
        } else {
            a.xor_(x86::eax, x86::eax);
        }
        a.mov(x86::qword_ptr(x86::rsp, static_cast<int32_t>(index++ * sizeof(uint64_t))), x86::rax);
    };
    for (const auto type : arguments) {
        JIT_ASSERT(type, "instantiated generic type information is present");
        stage(type);
    }
    if (!dispatch && placement.outerTypeInfoLocation) {
        JIT_ASSERT(outer || deadOuter, "outer type information has a type or is provably dead");
        stage(outer);
    }
    if (!dispatch && placement.thisTypeInfoLocation) {
        JIT_ASSERT(thisType, "static this type information is present");
        stage(thisType);
    }
    return size;
}

void PlaceTypeInfo(FunctionContext& context, const Location& location, const CHIR::Type* type,
    bool staged, int32_t offset)
{
    auto& a = context.GetAssembler();
    if (staged) {
        a.mov(x86::rax, x86::qword_ptr(x86::rsp, offset));
    } else if (type) {
        context.GetTypeInfoEmitter().LoadTypeInfo(*type, x86::rax);
    } else {
        a.xor_(x86::eax, x86::eax);
    }
    MemoryUtils::MoveAddress(context, AsOutgoingLocation(location), RegisterUtils::ToLocation(x86::rax), x86::r11);
}

// Complete every stack operand before assigning any register argument, including hidden operands.
void PlaceOperands(FunctionContext& context, const CHIR::FuncCall& expression, const CHIR::Function& callee,
    const ParameterPlacement& placement, const CHIR::Type* outer, const CHIR::Type* thisType,
    size_t typeScratchSize, size_t dispatchScratchSize, bool stackPass)
{
    const auto selected = [stackPass](const Location& location) {
        return (location.AsIncomingStack() != nullptr) == stackPass;
    };
    const auto& parameters = callee.GetParams();
    for (size_t i = 0; i < parameters.size(); ++i) {
        const auto& value = GetArgument(expression, i);
        const auto& destination = placement.locations.at(parameters[i]);
        if (selected(destination)) {
            const auto source = context.GetValueLocation(value);
            const auto slots = context.GetRegisterAllocation().GetCallBoxSlots(expression);
            if (slots && (*slots)[i]) {
                context.GetAssembler().mov(x86::rax, x86::qword_ptr(x86::rbp,
                    BoxOffset(context.GetRegisterAllocation(), *(*slots)[i])));
                MemoryUtils::MoveAddress(context, AsOutgoingLocation(destination), RegisterUtils::ToLocation(x86::rax), x86::r11);
            } else if (IsAggregate(*value->GetType()) || placement.abiParameterTypes.at(parameters[i])->IsGeneric()) {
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
    const auto& types = expression.GetInstantiatedTypeArgs();
    for (size_t i = 0; i < types.size(); ++i) {
        const auto& location = placement.genericTypeInfoLocations[i];
        if (selected(location)) {
            PlaceTypeInfo(context, location, types[i], typeScratchSize != 0,
                static_cast<int32_t>(placement.stackSize + i * sizeof(uint64_t)));
        }
    }
    const auto dispatchOffset = placement.stackSize + typeScratchSize;
    size_t typeIndex = types.size();
    if (placement.outerTypeInfoLocation) {
        if (selected(*placement.outerTypeInfoLocation)) {
            PlaceTypeInfo(context, *placement.outerTypeInfoLocation, outer,
                dispatchScratchSize || typeScratchSize,
                static_cast<int32_t>(dispatchScratchSize ? dispatchOffset + 8 :
                    placement.stackSize + typeIndex * sizeof(uint64_t)));
        }
        ++typeIndex;
    }
    if (placement.thisTypeInfoLocation && selected(*placement.thisTypeInfoLocation)) {
        PlaceTypeInfo(context, *placement.thisTypeInfoLocation, thisType,
            dispatchScratchSize || typeScratchSize,
            static_cast<int32_t>(dispatchScratchSize ? dispatchOffset + 16 :
                placement.stackSize + typeIndex * sizeof(uint64_t)));
    }
    if (placement.indirectReturn) {
        JIT_ASSERT(placement.sretLocation, "indirect return has an ABI address operand");
        if (selected(*placement.sretLocation)) {
            if (const auto slot = context.GetRegisterAllocation().GetCallResultBoxSlot(expression)) {
                context.GetAssembler().lea(x86::rax, x86::ptr(x86::rbp,
                    BoxOffset(context.GetRegisterAllocation(), *slot)));
                MemoryUtils::MoveAddress(context, AsOutgoingLocation(*placement.sretLocation),
                    RegisterUtils::ToLocation(x86::rax), x86::r11);
            } else {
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

void FunctionAbiEmitter::ReserveCallStorage(RegisterAllocation& allocation, const ValueNumeration& numeration)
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
        const auto& call = static_cast<const CHIR::FuncCall&>(*expression);
        const auto& parameters = callee->GetParams();
        std::vector<bool> arguments(parameters.size(), false);
        for (size_t i = 0; i < parameters.size(); ++i) {
            arguments[i] = placement.abiParameterTypes.at(parameters[i])->IsGeneric() &&
                !IsManagedReference(*GetArgument(call, i)->GetType());
        }
        allocation.ReserveCallBoxSlots(call, arguments, placement.abiReturnType->IsGeneric());
    }
}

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
    const bool deadOuter = HasDeadOuterTypeInfo(expression, callee);
    const CHIR::Type* outer = nullptr;
    const CHIR::Type* thisType = nullptr;
    if (!dispatchScratchSize) {
        if (placement.outerTypeInfoLocation && !deadOuter) {
            outer = static_cast<const CHIR::ApplyBase&>(expression).GetInstParentCustomTyOfCallee(
                context.GetGlobalContext().GetCHIRBuilder());
            JIT_ASSERT(outer, "direct call has instantiated outer type information");
        }
        if (placement.thisTypeInfoLocation) {
            thisType = expression.GetThisType();
            JIT_ASSERT(thisType, "direct static call has this type information");
        }
    }
    // A repeated execution must not publish dead box pointers from an earlier iteration.
    ClearBoxes(context, expression);
    if (placement.indirectReturn) {
        context.GetMemoryEmitter().PrepareResult(*expression.GetResult());
    }
    PrepareBoxes(context, expression);
    const auto scratch = StageTypeInfos(context, expression, placement, outer, thisType,
        deadOuter, dispatchScratchSize != 0);
    context.GetAssembler().sub(x86::rsp, placement.stackSize);
    PlaceOperands(context, expression, callee, placement, outer, thisType, scratch, dispatchScratchSize, true);
    PlaceOperands(context, expression, callee, placement, outer, thisType, scratch, dispatchScratchSize, false);
    return placement.stackSize + scratch + dispatchScratchSize;
}

void FunctionAbiEmitter::CompleteCall(const CHIR::FuncCall& expression, const ParameterPlacement& placement,
    size_t stackAdjustment)
{
    context.GetAssembler().add(x86::rsp, stackAdjustment);
    if (const auto slot = context.GetRegisterAllocation().GetCallResultBoxSlot(expression)) {
        const auto offset = BoxOffset(context.GetRegisterAllocation(), *slot);
        const auto result = expression.GetResult();
        if (IsManagedReference(*result->GetType())) {
            context.GetAssembler().mov(x86::rax, x86::qword_ptr(x86::rbp, offset));
            MemoryUtils::MoveAddress(context, *context.GetValueLocation(result),
                RegisterUtils::ToLocation(x86::rax), x86::r11);
        } else {
            context.GetMemoryEmitter().CopyFromBox(*result, offset, expression);
        }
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
