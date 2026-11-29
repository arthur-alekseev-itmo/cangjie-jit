// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "CompileConstant.h"

#include "../../JitAssert.h"
#include "../../Machine/MemoryUtils.h"
#include "../../../Runtime/RuntimeError.h"
#include "../../Context/FunctionContext.h"
#include "../../Context/GlobalContext.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Value/LiteralValue.h"
#include "cangjie/CHIR/IR/Value/Value.h"
#include "cangjie/CHIR/IR/Type/Type.h"

#include <cstdint>
#include <cstring>

namespace Cangjie::JIT::X86_64 {
namespace {
uint64_t GetLiteralBits(const CHIR::LiteralValue& literal)
{
    if (literal.IsBoolLiteral()) {
        return static_cast<const CHIR::BoolLiteral&>(literal).GetVal() ? 1 : 0;
    }
    if (literal.IsIntLiteral()) {
        return static_cast<const CHIR::IntLiteral&>(literal).GetUnsignedVal();
    }
    if (literal.IsRuneLiteral()) {
        return static_cast<uint32_t>(static_cast<const CHIR::RuneLiteral&>(literal).GetVal());
    }
    if (literal.IsNullLiteral()) {
        return 0;
    }
    if (literal.IsFloatLiteral()) {
        auto type = literal.GetType();
        if (type && type->GetTypeKind() == CHIR::Type::TYPE_FLOAT32) {
            const float value = static_cast<float>(static_cast<const CHIR::FloatLiteral&>(literal).GetVal());
            uint32_t bits;
            std::memcpy(&bits, &value, sizeof(bits));
            return bits;
        }
        if (type && type->GetTypeKind() == CHIR::Type::TYPE_FLOAT64) {
            const auto value = static_cast<const CHIR::FloatLiteral&>(literal).GetVal();
            uint64_t bits;
            std::memcpy(&bits, &value, sizeof(bits));
            return bits;
        }
    }
    JIT_FAIL("unsupported literal operand");
}

uintptr_t GetGlobalAddress(FunctionContext& context, const CHIR::Value& value)
{
    JIT_ASSERT(value.IsImportedVar(), "package-local global storage is not supported");
    auto& bindings = context.GetGlobalContext().GetRuntimeBindings();
    Require(bindings.EnsurePackage(static_cast<const CHIR::GlobalVar&>(value).GetPackageName()));
    auto resolved = bindings.Resolve(value.GetIdentifierWithoutPrefix());
    Require(resolved);
    return reinterpret_cast<uintptr_t>(resolved.Value());
}

void MaterializeString(FunctionContext& context, const CHIR::StringLiteral& literal, const CHIR::Value& result)
{
    // The pool owns the native String record and its immortal RawArray for the JIT's lifetime.
    const auto address = context.GetGlobalContext().GetStringLiteralPool().GetOrCreate(literal.GetVal());
    const auto& layout = context.GetGlobalContext().GetTypeLayouts().Get(*result.GetType());
    JIT_ASSERT(result.GetType()->IsStruct() && layout.size == 2 * sizeof(uint64_t),
        "string literal layout matches the native pool record");
    context.GetMemoryEmitter().PrepareResult(result);
    context.GetMemoryEmitter().LoadAddress(result, asmjit::x86::rcx);
    auto& assembler = context.GetAssembler();
    for (size_t offset = 0; offset < layout.size; offset += sizeof(uint64_t)) {
        uint64_t word;
        std::memcpy(&word, static_cast<const uint8_t*>(address) + offset, sizeof(word));
        assembler.mov(asmjit::x86::rax, asmjit::imm(word));
        assembler.mov(asmjit::x86::qword_ptr(asmjit::x86::rcx, static_cast<int32_t>(offset)), asmjit::x86::rax);
    }
}

void CopyReferenceBase(FunctionContext& context, const CHIR::Value& result, const CHIR::Value& source)
{
    const auto& numeration = context.GetValueNumeration();
    const auto& allocation = context.GetRegisterAllocation();
    const auto target = allocation.GetStructReference(numeration.RequireId(&result));
    if (!target) {
        return;
    }
    if (source.IsGlobalVar()) {
        context.GetAssembler().mov(asmjit::x86::rax, 1);
        target->CaptureBase(context.GetAssembler(), asmjit::x86::rax);
        return;
    }
    const auto sourceId = numeration.GetId(&source);
    const auto original = sourceId ? allocation.GetStructReference(*sourceId) : nullptr;
    JIT_ASSERT(original, "reference constant preserves its source owner");
    target->CopyBase(context.GetAssembler(), *original);
}
} // namespace

void CompileConstant::Compile(FunctionContext& context, const CHIR::Constant& expression)
{
    auto value = expression.GetValue();
    auto result = expression.GetResult();
    JIT_ASSERT(value && result && result->GetType(), "constant has a value and a typed result");
    auto destination = context.GetValueLocation(result);
    if (value->IsUnitLiteral()) {
        MemoryUtils::StoreConstant(context, 0, *destination, *result->GetType(), asmjit::x86::rax);
        return;
    }
    if (value->IsStringLiteral()) {
        MaterializeString(context, static_cast<const CHIR::StringLiteral&>(*value), *result);
        return;
    }
    if (value->IsLiteral()) {
        const auto bits = GetLiteralBits(static_cast<const CHIR::LiteralValue&>(*value));
        MemoryUtils::StoreConstant(context, bits, *destination, *result->GetType(), asmjit::x86::rax);
        return;
    }
    if (value->IsGlobalVar()) {
        const auto address = GetGlobalAddress(context, *value);
        MemoryUtils::StoreConstant(context, address, *destination, *result->GetType(), asmjit::x86::rax);
        CopyReferenceBase(context, *result, *value);
        return;
    }
    if (result->GetType()->IsStruct() || result->GetType()->IsTuple()) {
        context.GetMemoryEmitter().Copy(*result->GetType(), *result, *value, expression);
        return;
    }
    auto source = context.GetValueLocation(value);
    MemoryUtils::Move(context, *destination, *source, *result->GetType(), asmjit::x86::r11);
    if (result->GetType()->IsRef()) {
        CopyReferenceBase(context, *result, *value);
    }
}
} // namespace Cangjie::JIT::X86_64
