// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "MemoryEmitter.h"

#include <limits>
#include <optional>

#include "FunctionContext.h"
#include "GlobalContext.h"
#include "../../JitAssert.h"
#include "../../Utils/MemoryUtils.h"
#include "../../Utils/RegisterUtils.h"
#include "../../Utils/StackFrameUtils.h"
#include "../../Utils/TypeUtils.h"
#include "../../../Runtime/RuntimeError.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace Cangjie::JIT::X86_64 {
namespace {
namespace x86 = asmjit::x86;

// An addressed operand denotes payload memory; otherwise it denotes an SSA scalar slot.
struct Operand {
    const CHIR::Value& value;
    size_t offset = 0;
    bool addressed = true;
    std::optional<int32_t> boxOffset;
};

enum class Storage { Stack, Managed, Global, Interior };

bool IsAggregate(const CHIR::Type& type)
{
    return type.IsStruct() || type.IsTuple();
}

bool IsManagedReference(const CHIR::Type& type)
{
    const auto base = type.IsRef() ? static_cast<const CHIR::RefType&>(type).GetBaseType() : &type;
    return base && (base->IsClass() || base->IsRawArray() || base->IsBox());
}

const CHIR::Type& Referent(const CHIR::Value& value)
{
    auto type = value.GetType();
    JIT_ASSERT(type && type->IsRef(), "memory location has a reference type");
    auto base = static_cast<const CHIR::RefType*>(type)->GetBaseType();
    JIT_ASSERT(base, "memory location has a resolved referent");
    return *base;
}

const StructReference* Reference(FunctionContext& context, const CHIR::Value& value)
{
    const auto id = context.GetValueNumeration().GetId(&value);
    return id ? context.GetRegisterAllocation().GetStructReference(*id) : nullptr;
}

Storage GetStorage(FunctionContext& context, const Operand& operand)
{
    if (operand.boxOffset) {
        return Storage::Managed;
    }
    if (!operand.addressed || IsAggregate(*operand.value.GetType())) {
        return Storage::Stack;
    }
    if (operand.value.IsGlobalVar()) {
        return Storage::Global;
    }
    const auto id = context.GetValueNumeration().GetId(&operand.value);
    if (id && context.GetRegisterAllocation().GetAllocationObject(*id)) {
        return Storage::Stack;
    }
    if (Reference(context, operand.value)) {
        return Storage::Interior;
    }
    const auto& type = Referent(operand.value);
    JIT_ASSERT(type.IsClass() || type.IsRawArray() || type.IsBox(),
        "address provenance requires an object or a saved interior base");
    return Storage::Managed;
}

int32_t Displacement(size_t offset)
{
    JIT_ASSERT(offset <= static_cast<size_t>(std::numeric_limits<int32_t>::max()), "field offset fits x86 displacement");
    return static_cast<int32_t>(offset);
}

void ClearReferences(FunctionContext& context, const FrameObject& object)
{
    // A reused payload may contain dead references from an earlier loop iteration.
    const auto& layout = context.GetGlobalContext().GetTypeLayouts().Get(*object.type);
    for (const auto offset : layout.referenceOffsets) {
        context.GetAssembler().mov(x86::qword_ptr(x86::rbp, object.offset + Displacement(offset)), 0);
    }
}

void ExposeResult(FunctionContext& context, const CHIR::Value& result, const FrameObject& object)
{
    context.GetAssembler().lea(x86::rax, x86::ptr(x86::rbp, object.offset));
    MemoryUtils::MoveAddress(context, *context.GetValueLocation(&result), RegisterUtils::ToLocation(x86::rax), x86::r11);
}

void LoadOperandAddress(FunctionContext& context, const Operand& operand, const x86::Gp& destination)
{
    if (operand.boxOffset) {
        context.GetAssembler().mov(destination, x86::qword_ptr(x86::rbp, *operand.boxOffset));
    } else {
        context.GetMemoryEmitter().LoadAddress(operand.value, destination);
    }
    if (operand.offset) {
        context.GetAssembler().add(destination, Displacement(operand.offset));
    }
}

void LoadOwner(FunctionContext& context, const Operand& operand, const x86::Gp& destination)
{
    const auto storage = GetStorage(context, operand);
    if (operand.boxOffset) {
        context.GetAssembler().mov(destination, x86::qword_ptr(x86::rbp, *operand.boxOffset));
        return;
    }
    if (storage == Storage::Interior) {
        Reference(context, operand.value)->LoadAbiBase(context.GetAssembler(), destination);
    } else if (storage == Storage::Managed) {
        context.GetMemoryEmitter().LoadAddress(operand.value, destination);
    } else {
        context.GetAssembler().mov(destination, storage == Storage::Global ? 1 : 0);
    }
}

void SaveScalar(FunctionContext& context, const CHIR::Value& result)
{
    MemoryUtils::Move(context, *context.GetValueLocation(&result), RegisterUtils::ToLocation(x86::rax),
        *result.GetType(), x86::r11);
}

// Packed fields must never be read or written using their pointer-sized SSA slots' width.
void LoadScalar(FunctionContext& context, const Operand& source, const CHIR::Type& type)
{
    if (!source.addressed) {
        MemoryUtils::Move(context, RegisterUtils::ToLocation(x86::rax),
            *context.GetValueLocation(&source.value), type, x86::r11);
        return;
    }
    LoadOperandAddress(context, source, x86::rcx);
    auto& a = context.GetAssembler();
    const auto size = context.GetGlobalContext().GetTypeLayouts().Get(type).size;
    switch (size) {
        case 0: a.xor_(x86::eax, x86::eax); return;
        case 1: a.movzx(x86::eax, x86::byte_ptr(x86::rcx)); break;
        case 2: a.movzx(x86::eax, x86::word_ptr(x86::rcx)); break;
        case 4: a.mov(x86::eax, x86::dword_ptr(x86::rcx)); break;
        case 8: a.mov(x86::rax, x86::qword_ptr(x86::rcx)); break;
        default: JIT_FAIL("scalar load requires a scalar storage layout");
    }
    TypeUtils::NormalizeInteger(a, x86::rax, size * 8, type.IsSignedInteger());
}

void StoreScalar(FunctionContext& context, const Operand& destination, const CHIR::Type& type)
{
    if (!destination.addressed) {
        SaveScalar(context, destination.value);
        return;
    }
    LoadOperandAddress(context, destination, x86::rcx);
    auto& a = context.GetAssembler();
    switch (context.GetGlobalContext().GetTypeLayouts().Get(type).size) {
        case 0: return;
        case 1: a.mov(x86::byte_ptr(x86::rcx), x86::al); break;
        case 2: a.mov(x86::word_ptr(x86::rcx), x86::ax); break;
        case 4: a.mov(x86::dword_ptr(x86::rcx), x86::eax); break;
        case 8: a.mov(x86::qword_ptr(x86::rcx), x86::rax); break;
        default: JIT_FAIL("scalar store requires a scalar storage layout");
    }
}

// Inline memmove keeps stack-value copies allocation-free and restores DF on every path.
void CopyBytes(FunctionContext& context, const Operand& destination, const Operand& source, size_t size)
{
    if (!size || (&destination.value == &source.value && destination.offset == source.offset)) {
        return;
    }
    LoadOperandAddress(context, source, x86::rsi);
    LoadOperandAddress(context, destination, x86::rdi);
    auto& a = context.GetAssembler();
    const auto forward = a.newLabel();
    const auto done = a.newLabel();
    a.mov(x86::rcx, size);
    a.cmp(x86::rdi, x86::rsi);
    a.jbe(forward);
    a.lea(x86::rax, x86::ptr(x86::rsi, Displacement(size)));
    a.cmp(x86::rdi, x86::rax);
    a.jae(forward);
    a.lea(x86::rsi, x86::ptr(x86::rsi, Displacement(size - 1)));
    a.lea(x86::rdi, x86::ptr(x86::rdi, Displacement(size - 1)));
    a.std();
    a.rep().movsb();
    a.cld();
    a.jmp(done);
    a.bind(forward);
    a.cld();
    a.rep().movsb();
    a.bind(done);
}

const CHIR::Value* TemporaryResult(const CHIR::Expression& expression)
{
    const auto result = expression.GetResult();
    if (!result) {
        return nullptr;
    }
    const auto type = result->GetType();
    return IsAggregate(*type) || IsManagedReference(*type) ? result : nullptr;
}

void CallBarrier(FunctionContext& context, void* address, const CHIR::Expression& expression)
{
    auto& a = context.GetAssembler();
    a.long_().mov(x86::r11, asmjit::imm(reinterpret_cast<uintptr_t>(address)));
    a.call(x86::r11);
    context.GetSafepointRecorder().Record(expression, TemporaryResult(expression));
}

// Reload both addresses and owners for each leaf: any preceding barrier may have moved them.
void ReadReference(FunctionContext& context, const Operand& source, const CHIR::Type& type,
    const CHIR::Expression& expression)
{
    const auto storage = GetStorage(context, source);
    if (storage == Storage::Stack) {
        LoadScalar(context, source, type);
        return;
    }
    auto& a = context.GetAssembler();
    auto& bindings = context.GetGlobalContext().GetRuntimeBindings();
    const auto global = a.newLabel();
    const auto raw = a.newLabel();
    const auto done = a.newLabel();
    LoadOwner(context, source, x86::rdi);
    LoadOperandAddress(context, source, x86::rsi);
    a.cmp(x86::rdi, 1);
    a.je(global);
    a.test(x86::rdi, x86::rdi);
    a.je(raw);
    CallBarrier(context, bindings.GetReadRefField(), expression);
    a.jmp(done);
    a.bind(global);
    a.mov(x86::rdi, x86::rsi);
    CallBarrier(context, bindings.GetReadStaticRef(), expression);
    a.jmp(done);
    a.bind(raw);
    a.mov(x86::rax, x86::qword_ptr(x86::rsi));
    a.bind(done);
}

void WriteReference(FunctionContext& context, const Operand& destination, const CHIR::Type& type,
    const CHIR::Expression& expression)
{
    const auto storage = GetStorage(context, destination);
    if (storage == Storage::Stack) {
        StoreScalar(context, destination, type);
        return;
    }
    auto& a = context.GetAssembler();
    auto& bindings = context.GetGlobalContext().GetRuntimeBindings();
    const auto global = a.newLabel();
    const auto raw = a.newLabel();
    const auto done = a.newLabel();
    LoadOwner(context, destination, x86::rsi);
    LoadOperandAddress(context, destination, x86::rdx);
    a.mov(x86::rdi, x86::rax);
    a.cmp(x86::rsi, 1);
    a.je(global);
    a.test(x86::rsi, x86::rsi);
    a.je(raw);
    const bool maybeLocal = !destination.boxOffset &&
        (storage == Storage::Interior || Referent(destination.value).IsLocalRegion());
    CallBarrier(context, maybeLocal ? bindings.GetMaybeLocalWriteRef() : bindings.GetWriteRefField(), expression);
    a.jmp(done);
    a.bind(global);
    a.mov(x86::rsi, x86::rdx);
    CallBarrier(context, bindings.GetWriteStaticRef(), expression);
    a.jmp(done);
    a.bind(raw);
    a.mov(x86::qword_ptr(x86::rdx), x86::rdi);
    a.bind(done);
}

void Transfer(FunctionContext& context, const CHIR::Type& type, const Operand& destination,
    const Operand& source, const CHIR::Expression& expression)
{
    const auto& layout = context.GetGlobalContext().GetTypeLayouts().Get(type);
    if (!IsAggregate(type)) {
        if (layout.referenceOffsets.empty()) {
            LoadScalar(context, source, type);
            StoreScalar(context, destination, type);
        } else {
            JIT_ASSERT(GetStorage(context, source) == Storage::Stack || GetStorage(context, destination) == Storage::Stack,
                "reference transfer requires a materialized SSA source or stack destination");
            ReadReference(context, source, type, expression);
            WriteReference(context, destination, type, expression);
        }
        return;
    }
    const bool sourceStack = GetStorage(context, source) == Storage::Stack;
    const bool destinationStack = GetStorage(context, destination) == Storage::Stack;
    if (layout.referenceOffsets.empty() || (sourceStack && destinationStack)) {
        CopyBytes(context, destination, source, layout.size);
        return;
    }
    JIT_ASSERT(sourceStack || destinationStack, "heap aggregate copies require a materialized stack snapshot");
    // Managed leaves are pointer-width, regardless of the containing aggregate's representation.
    const auto pointerType = context.GetGlobalContext().GetCHIRBuilder().GetUInt64Ty();
    size_t copied = 0;
    for (const auto offset : layout.referenceOffsets) {
        CopyBytes(context, {destination.value, destination.offset + copied, destination.addressed, destination.boxOffset},
            {source.value, source.offset + copied, source.addressed, source.boxOffset}, offset - copied);
        const Operand sourceLeaf{source.value, source.offset + offset, source.addressed, source.boxOffset};
        const Operand destinationLeaf{destination.value, destination.offset + offset,
            destination.addressed, destination.boxOffset};
        ReadReference(context, sourceLeaf, *pointerType, expression);
        WriteReference(context, destinationLeaf, *pointerType, expression);
        copied = offset + sizeof(uint64_t);
    }
    CopyBytes(context, {destination.value, destination.offset + copied, destination.addressed, destination.boxOffset},
        {source.value, source.offset + copied, source.addressed, source.boxOffset}, layout.size - copied);
}

void SetReferenceBase(FunctionContext& context, const CHIR::Value& result, const CHIR::Value& source)
{
    const auto destination = Reference(context, result);
    JIT_ASSERT(destination, "interior reference has preplanned owner state");
    if (const auto original = Reference(context, source)) {
        destination->CopyBase(context.GetAssembler(), *original);
        return;
    }
    const Operand operand{source};
    LoadOwner(context, operand, x86::rax);
    destination->CaptureBase(context.GetAssembler(), x86::rax);
}

void CompileReference(FunctionContext& context, const CHIR::Expression& expression, const CHIR::Value& base,
    const FieldLayout& field)
{
    auto result = expression.GetResult();
    JIT_ASSERT(result && &Referent(*result) == field.type, "field reference has the exact instantiated field type");
    LoadOperandAddress(context, {base, field.offset}, x86::rax);
    MemoryUtils::MoveAddress(context, *context.GetValueLocation(result), RegisterUtils::ToLocation(x86::rax), x86::r11);
    SetReferenceBase(context, *result, base);
}

void CompileSnapshot(FunctionContext& context, const CHIR::Expression& expression, const CHIR::Value& result,
    const Operand& source)
{
    const auto& type = *result.GetType();
    const auto& allocation = context.GetRegisterAllocation();
    const auto& numeration = context.GetValueNumeration();
    const auto sourceId = numeration.GetId(&source.value);
    const auto sourceObject = sourceId ? allocation.GetValueObject(*sourceId) : nullptr;
    const bool mayAlias = GetStorage(context, source) == Storage::Interior ||
        (IsAggregate(*source.value.GetType()) && (!sourceObject || &source.value == &result));
    auto& a = context.GetAssembler();
    const auto independent = a.newLabel();
    const auto done = a.newLabel();
    const bool guard = IsAggregate(type) && mayAlias &&
        !context.GetGlobalContext().GetTypeLayouts().Get(type).referenceOffsets.empty();
    if (guard) {
        const auto object = allocation.GetValueObject(numeration.RequireId(&result));
        JIT_ASSERT(object, "aggregate snapshot owns result storage");
        LoadOperandAddress(context, source, x86::rsi);
        ExposeResult(context, result, *object);
        a.lea(x86::rcx, x86::ptr(x86::rax, Displacement(object->size)));
        a.cmp(x86::rsi, x86::rcx);
        a.jae(independent);
        a.lea(x86::rcx, x86::ptr(x86::rsi, Displacement(object->size)));
        a.cmp(x86::rcx, x86::rax);
        a.jbe(independent);
        // Overlap proves the source is stack memory: retain it and use one complete memmove.
        CopyBytes(context, {result}, source, object->size);
        a.jmp(done);
        a.bind(independent);
    }
    context.GetMemoryEmitter().PrepareResult(result);
    Transfer(context, type, {result, 0, IsAggregate(type)}, source, expression);
    if (guard) {
        a.bind(done);
    }
}

void CompileField(FunctionContext& context, const CHIR::Expression& expression, const CHIR::Value& base,
    const FieldLayout& field)
{
    const auto result = expression.GetResult();
    JIT_ASSERT(result && result->GetType() == field.type, "field load has the exact instantiated field type");
    CompileSnapshot(context, expression, *result, {base, field.offset});
}

void CompileStoreField(FunctionContext& context, const CHIR::Expression& expression, const CHIR::Value& base,
    const CHIR::Value& value, const FieldLayout& field)
{
    JIT_ASSERT(value.GetType() == field.type, "field store has the exact instantiated field type");
    Transfer(context, *field.type, {base, field.offset}, {value, 0, IsAggregate(*field.type)}, expression);
}

void CompileAllocate(FunctionContext& context, const CHIR::Allocate& expression)
{
    const auto result = expression.GetResult();
    JIT_ASSERT(result && &Referent(*result) == expression.GetType(), "allocation has the exact referent type");
    auto& a = context.GetAssembler();
    const auto& allocation = context.GetRegisterAllocation();
    const auto object = allocation.GetAllocationObject(context.GetValueNumeration().RequireId(result));
    if (object) {
        ClearReferences(context, *object);
        a.lea(x86::rax, x86::ptr(x86::rbp, object->offset));
    } else {
        JIT_ASSERT(result == context.GetFunction()->GetReturnValue() && allocation.GetSRetSlot(),
            "allocation without local storage is the indirect return buffer");
        a.mov(x86::rax, x86::qword_ptr(x86::rbp, StackFrameUtils::GetSlotOffset(
            *allocation.GetSRetSlot(), allocation.GetStackSlotCount())));
    }
    MemoryUtils::MoveAddress(context, *context.GetValueLocation(result), RegisterUtils::ToLocation(x86::rax), x86::r11);
}

void CompileTuple(FunctionContext& context, const CHIR::Tuple& expression)
{
    const auto result = expression.GetResult();
    context.GetMemoryEmitter().PrepareResult(*result);
    const auto& layout = context.GetGlobalContext().GetTypeLayouts().Get(*result->GetType());
    const auto elements = expression.GetElementValues();
    JIT_ASSERT(elements.size() == layout.fields.size(), "tuple elements match their layout");
    for (size_t i = 0; i < elements.size(); ++i) {
        const auto& field = layout.fields[i];
        JIT_ASSERT(elements[i]->GetType() == field.type, "tuple element has the exact instantiated type");
        Transfer(context, *field.type, {*result, field.offset},
            {*elements[i], 0, IsAggregate(*field.type)}, expression);
    }
}
} // namespace

void MemoryEmitter::InitializeFrame()
{
    auto& a = context.GetAssembler();
    const auto& allocation = context.GetRegisterAllocation();
    const auto& numeration = context.GetValueNumeration();
    for (ValueNumeration::Id id = 0; id < numeration.GetValueCount(); ++id) {
        const auto value = numeration.GetValue(id);
        if (value->IsLocalVar() && static_cast<const CHIR::LocalVar*>(value)->GetExpr()) {
            const auto expression = static_cast<const CHIR::LocalVar*>(value)->GetExpr();
            if (const auto slots = allocation.GetCallBoxSlots(*expression)) {
                for (const auto slot : *slots) {
                    if (slot) {
                        a.mov(x86::qword_ptr(x86::rbp, StackFrameUtils::GetSlotOffset(
                            *slot, allocation.GetStackSlotCount())), 0);
                    }
                }
            }
            if (const auto slot = allocation.GetCallResultBoxSlot(*expression)) {
                a.mov(x86::qword_ptr(x86::rbp, StackFrameUtils::GetSlotOffset(
                    *slot, allocation.GetStackSlotCount())), 0);
            }
        }
        if (const auto object = allocation.GetAllocationObject(id)) {
            ClearReferences(context, *object);
        }
        if (const auto reference = allocation.GetStructReference(id)) {
            a.mov(x86::qword_ptr(x86::rbp, reference->addressOffset), 0);
            a.mov(x86::qword_ptr(x86::rbp, reference->baseOffset), 0);
            a.mov(x86::qword_ptr(x86::rbp, reference->globalFlagOffset), 0);
        }
        if (IsAggregate(*value->GetType()) && allocation.GetValueObject(id)) {
            PrepareResult(*value);
        } else if (IsManagedReference(*value->GetType())) {
            // Barrier results may be temporary roots before their first leaf has been returned.
            a.xor_(x86::eax, x86::eax);
            MemoryUtils::MoveAddress(context, *context.GetValueLocation(value), RegisterUtils::ToLocation(x86::rax), x86::r11);
        }
    }
}

void MemoryEmitter::LoadAddress(const CHIR::Value& value, const x86::Gp& destination)
{
    if (value.IsGlobalVar()) {
        JIT_ASSERT(value.IsImportedVar(), "package-local global storage is not supported");
        auto& bindings = context.GetGlobalContext().GetRuntimeBindings();
        Require(bindings.EnsurePackage(static_cast<const CHIR::GlobalVar&>(value).GetPackageName()));
        auto address = bindings.Resolve(value.GetIdentifierWithoutPrefix());
        Require(address);
        context.GetAssembler().mov(destination, asmjit::imm(reinterpret_cast<uintptr_t>(address.Value())));
        return;
    }
    MemoryUtils::MoveAddress(context, RegisterUtils::ToLocation(destination), *context.GetValueLocation(&value), x86::r11);
}

void MemoryEmitter::Copy(const CHIR::Type& type, const CHIR::Value& destination, const CHIR::Value& source,
    const CHIR::Expression& expression)
{
    const bool directDestination = destination.GetType() == &type;
    JIT_ASSERT(source.GetType() == &type && (directDestination || &Referent(destination) == &type),
        "typed copy requires matching instantiated source and destination types");
    if (directDestination && IsAggregate(type)) {
        CompileSnapshot(context, expression, destination, {source});
    } else {
        Transfer(context, type, {destination, 0, IsAggregate(type) || !directDestination},
            {source, 0, IsAggregate(type)}, expression);
    }
}

void MemoryEmitter::CopyToBox(
    const CHIR::Value& source, int32_t boxOffset, const CHIR::Expression& expression)
{
    const auto& type = *source.GetType();
    Transfer(context, type, {source, sizeof(uint64_t), true, boxOffset},
        {source, 0, IsAggregate(type)}, expression);
}

void MemoryEmitter::CopyFromBox(
    const CHIR::Value& result, int32_t boxOffset, const CHIR::Expression& expression)
{
    const auto& type = *result.GetType();
    Transfer(context, type, {result, 0, IsAggregate(type)},
        {result, sizeof(uint64_t), true, boxOffset}, expression);
}

void MemoryEmitter::PrepareResult(const CHIR::Value& result)
{
    if (IsManagedReference(*result.GetType())) {
        context.GetAssembler().xor_(x86::eax, x86::eax);
        SaveScalar(context, result);
        return;
    }
    if (!IsAggregate(*result.GetType()) && !result.GetType()->IsUnit() && !result.GetType()->IsNothing()) {
        return;
    }
    const auto object = context.GetRegisterAllocation().GetValueObject(context.GetValueNumeration().RequireId(&result));
    JIT_ASSERT(object, "aggregate-producing expression owns preplanned result storage");
    ClearReferences(context, *object);
    ExposeResult(context, result, *object);
}

void MemoryEmitter::Compile(const CHIR::Expression& expression)
{
    auto& layouts = context.GetGlobalContext().GetTypeLayouts();
    switch (expression.GetExprKind()) {
        case CHIR::ExprKind::ALLOCATE:
            CompileAllocate(context, static_cast<const CHIR::Allocate&>(expression));
            break;
        case CHIR::ExprKind::LOAD: {
            const auto& load = static_cast<const CHIR::Load&>(expression);
            const auto result = load.GetResult();
            JIT_ASSERT(result && &Referent(*load.GetLocation()) == result->GetType(),
                "load has the exact instantiated referent type");
            CompileSnapshot(context, expression, *result, {*load.GetLocation()});
            break;
        }
        case CHIR::ExprKind::STORE: {
            const auto& store = static_cast<const CHIR::Store&>(expression);
            Copy(*store.GetValue()->GetType(), *store.GetLocation(), *store.GetValue(), expression);
            break;
        }
        case CHIR::ExprKind::TUPLE:
            CompileTuple(context, static_cast<const CHIR::Tuple&>(expression));
            break;
        case CHIR::ExprKind::FIELD: {
            const auto& field = static_cast<const CHIR::Field&>(expression);
            CompileField(context, expression, *field.GetBase(), layouts.ResolveField(*field.GetBase()->GetType(), field.GetPath()));
            break;
        }
        case CHIR::ExprKind::FIELD_BY_NAME: {
            const auto& field = static_cast<const CHIR::FieldByName&>(expression);
            CompileField(context, expression, *field.GetBase(), layouts.ResolveField(*field.GetBase()->GetType(), field.GetNames()));
            break;
        }
        case CHIR::ExprKind::GET_ELEMENT_REF: {
            const auto& field = static_cast<const CHIR::GetElementRef&>(expression);
            CompileReference(context, expression, *field.GetBase(), layouts.ResolveField(*field.GetBase()->GetType(), field.GetPath()));
            break;
        }
        case CHIR::ExprKind::GET_ELEMENT_BY_NAME: {
            const auto& field = static_cast<const CHIR::GetElementByName&>(expression);
            CompileReference(context, expression, *field.GetLocation(), layouts.ResolveField(*field.GetLocation()->GetType(), field.GetNames()));
            break;
        }
        case CHIR::ExprKind::STORE_ELEMENT_REF: {
            const auto& field = static_cast<const CHIR::StoreElementRef&>(expression);
            CompileStoreField(context, expression, *field.GetBase(), *field.GetValue(),
                layouts.ResolveField(*field.GetBase()->GetType(), field.GetPath()));
            break;
        }
        case CHIR::ExprKind::STORE_ELEMENT_BY_NAME: {
            const auto& field = static_cast<const CHIR::StoreElementByName&>(expression);
            CompileStoreField(context, expression, *field.GetLocation(), *field.GetValue(),
                layouts.ResolveField(*field.GetLocation()->GetType(), field.GetNames()));
            break;
        }
        default: JIT_FAIL("unsupported memory expression");
    }
}
} // namespace Cangjie::JIT::X86_64
