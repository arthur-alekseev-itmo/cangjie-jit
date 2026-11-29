// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "MemoryUtils.h"
#include "../Compilers/Context/GlobalContext.h"

#include "RegisterUtils.h"
#include "StackFrameUtils.h"
#include "TypeUtils.h"

#include "../Compilers/Context/FunctionContext.h"
#include "../Location.h"
#include "cangjie/CHIR/IR/Type/Type.h"

namespace Cangjie::JIT::X86_64 {
namespace {
namespace x86 = asmjit::x86;

size_t GetMoveWidth(const CHIR::Type& type, const Location& source)
{
    const size_t width = TypeUtils::TypeWidth(type);
    if (width) {
        return width;
    }
    if (const auto reg = source.AsGpRegister()) {
        return 8U << static_cast<unsigned>(reg->width);
    }
    if (const auto simd = source.AsSimdRegister()) {
        return 8U << static_cast<unsigned>(simd->width);
    }
    return 0;
}

bool IsRedundantStackMove(const Location& destination, const Location& source, bool floating, size_t width)
{
    if (!floating && width && width != 64) {
        return false;
    }
    const auto to = destination.AsStack();
    const auto from = source.AsStack();
    return to && from && from->index == to->index && from->base == to->base;
}

x86::Mem GetMemoryOperand(FunctionContext& context, const Location& location)
{
    if (const auto stack = location.AsIncomingStack()) {
        return x86::qword_ptr(x86::rbp, StackFrameUtils::GetIncomingArgumentOffset(stack->index));
    }
    const auto stack = location.AsStack();
    if (stack->base == Location::StackBase::Rsp) {
        return x86::qword_ptr(x86::rsp, static_cast<int32_t>(stack->index * sizeof(uint64_t)));
    }
    const auto offset = StackFrameUtils::GetSlotOffset(
        stack->index, context.GetRegisterAllocation().GetStackSlotCount());
    return x86::qword_ptr(x86::rbp, offset);
}

void NormalizeMoveInteger(FunctionContext& context, const CHIR::Type& type, bool floating,
    size_t width, const x86::Gp& reg)
{
    if (floating || !width || width == 64) {
        return;
    }
    TypeUtils::NormalizeInteger(context.GetAssembler(), reg, width, type.IsSignedInteger());
}

bool TryMoveRegisters(FunctionContext& context, const Location& destination, const Location& source,
    const CHIR::Type& type, bool floating, size_t width)
{
    auto& assembler = context.GetAssembler();
    const auto gpFrom = source.AsGpRegister();
    const auto gpTo = destination.AsGpRegister();
    if (gpFrom && gpTo) {
        const auto sourceRegister = RegisterUtils::Get64BitRegister(gpFrom->type);
        const auto destinationRegister = RegisterUtils::Get64BitRegister(gpTo->type);
        if (sourceRegister.id() != destinationRegister.id()) {
            assembler.mov(destinationRegister, sourceRegister);
        }
        NormalizeMoveInteger(context, type, floating, width, destinationRegister);
        return true;
    }

    const auto simdFrom = source.AsSimdRegister();
    const auto simdTo = destination.AsSimdRegister();
    if (!simdFrom || !simdTo) {
        return false;
    }

    const auto sourceRegister = RegisterUtils::GetArgumentSimdRegister(simdFrom->index);
    const auto destinationRegister = RegisterUtils::GetArgumentSimdRegister(simdTo->index);
    if (sourceRegister.id() == destinationRegister.id()) {
        return true;
    }
    if (width == 64) {
        assembler.movsd(destinationRegister, sourceRegister);
        return true;
    }
    assembler.movss(destinationRegister, sourceRegister);
    return true;
}

void LoadMoveSource(FunctionContext& context, const Location& source, size_t width, const x86::Gp& scratch)
{
    auto& assembler = context.GetAssembler();
    if (const auto from = source.AsGpRegister()) {
        const auto sourceRegister = RegisterUtils::Get64BitRegister(from->type);
        if (sourceRegister.id() != scratch.id()) {
            assembler.mov(scratch, sourceRegister);
        }
        return;
    }
    if (const auto from = source.AsSimdRegister()) {
        const auto sourceRegister = RegisterUtils::GetArgumentSimdRegister(from->index);
        if (width == 64) {
            assembler.movq(scratch, sourceRegister);
            return;
        }
        assembler.movd(scratch.r32(), sourceRegister);
        return;
    }
    assembler.mov(scratch, GetMemoryOperand(context, source));
}

void StoreMoveDestination(FunctionContext& context, const Location& destination, size_t width, const x86::Gp& scratch)
{
    auto& assembler = context.GetAssembler();
    if (const auto to = destination.AsGpRegister()) {
        const auto destinationRegister = RegisterUtils::Get64BitRegister(to->type);
        if (destinationRegister.id() != scratch.id()) {
            assembler.mov(destinationRegister, scratch);
        }
        return;
    }
    if (const auto to = destination.AsSimdRegister()) {
        const auto destinationRegister = RegisterUtils::GetArgumentSimdRegister(to->index);
        if (width == 64) {
            assembler.movq(destinationRegister, scratch);
            return;
        }
        assembler.movd(destinationRegister, scratch.r32());
        return;
    }
    assembler.mov(GetMemoryOperand(context, destination), scratch);
}
} // namespace

void MemoryUtils::Move(FunctionContext& context, const Location& destination, const Location& source,
    const CHIR::Type& type, const asmjit::x86::Gp& scratch)
{
    const size_t width = GetMoveWidth(type, source);
    const bool floating = TypeUtils::IsFloatingRepresentation(type);
    if (IsRedundantStackMove(destination, source, floating, width)) {
        return;
    }
    if (TryMoveRegisters(context, destination, source, type, floating, width)) {
        return;
    }
    LoadMoveSource(context, source, width, scratch);
    NormalizeMoveInteger(context, type, floating, width, scratch);
    StoreMoveDestination(context, destination, width, scratch);
}

void MemoryUtils::MoveAddress(FunctionContext& context, const Location& destination, const Location& source,
    const asmjit::x86::Gp& scratch)
{
    Move(context, destination, source, *context.GetGlobalContext().GetCHIRBuilder().GetUInt64Ty(), scratch);
}

void MemoryUtils::StoreConstant(FunctionContext& context, uint64_t bits, const Location& destination,
    const CHIR::Type& type, const asmjit::x86::Gp& scratch)
{
    context.GetAssembler().mov(scratch, asmjit::imm(bits));
    Move(context, destination, RegisterUtils::ToLocation(scratch), type, scratch);
}
} // namespace Cangjie::JIT::X86_64
