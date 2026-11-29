// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "CompileFunction.h"

#include <utility>
#include <algorithm>
#include <array>

#include "../../Analysis/LivenessAnalysis.h"
#include "../../Analysis/LivenessInterferenceGraphBuilder.h"
#include "../../RegisterAllocation/TrivialStackRegalloc.h"
#include "../../Analysis/ValueNumeration.h"
#include "../../ABI/SystemVCallingConvention.h"
#include "../../Machine/StackFrameUtils.h"
#include "../../JitAssert.h"
#include "../../../Runtime/RuntimeError.h"
#include "CompileBlock.h"
#include "../../ABI/CallBoxing.h"
#include "../../Context/GlobalContext.h"
#include "../../Context/FunctionContext.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace Cangjie::JIT::X86_64 {
namespace {
constexpr int32_t STACK_GUARD_TLS_OFFSET = 5 * sizeof(uint64_t);
constexpr uint32_t ENTRY_CHECK_FRAME_SIZE = 2 * sizeof(uint64_t);
constexpr uint32_t ENTRY_CHECK_ADJUSTED_SIZE = ENTRY_CHECK_FRAME_SIZE + 2 * sizeof(uint64_t);
constexpr std::array<uint32_t, 6> ARGUMENT_REGISTER_BITS = {5, 4, 1, 2, 8, 9};

FunctionMetadata::Roots CollectEntryStackRoots(const CHIR::Function& function,
    const ParameterPlacement& placement)
{
    FunctionMetadata::Roots roots;
    const auto add = [&](const Location& location) {
        if (const auto reg = location.AsGpRegister()) {
            JIT_ASSERT(reg->index < ARGUMENT_REGISTER_BITS.size(), "entry address uses an argument register");
            roots.registers |= uint32_t{1} << ARGUMENT_REGISTER_BITS[reg->index];
        } else {
            const auto stack = location.AsIncomingStack();
            JIT_ASSERT(stack, "entry address uses a register or incoming stack slot");
            roots.slots.push_back(StackFrameUtils::GetIncomingArgumentOffset(stack->index));
        }
    };
    for (const auto parameter : function.GetParams()) {
        const auto type = placement.abiParameterTypes.at(parameter);
        if (type->IsRef() || type->IsStruct() || type->IsTuple()) {
            add(placement.locations.at(parameter));
        }
        if (const auto base = placement.basePointerLocations.find(parameter);
            base != placement.basePointerLocations.end()) {
            add(base->second);
        }
    }
    if (placement.sretLocation) {
        add(*placement.sretLocation);
    }
    std::sort(roots.slots.begin(), roots.slots.end(), std::greater<int32_t>());
    return roots;
}
} // namespace

CompileFunction::CompileFunction(GlobalContext& globalContext, const CHIR::Function& function) noexcept
    : globalContext(globalContext), function(function)
{
}


CodeAddress CompileFunction::CompileToAddress() const
{
    globalContext.GetLogger().LogFunctionCompilationBegin(function.GetIdentifier());
    const auto address = CompileToAddressImpl();
    globalContext.GetLogger().LogFunctionCompilationEnd(function.GetIdentifier(), true, {});
    return address;
}

void CompileFunction::PrintDebugInfo(const FunctionContext& context) const
{
    globalContext.GetLogger().LogRegisterAllocation(
        function.GetIdentifier(), context.GetValueNumeration(), context.GetRegisterAllocation());
    globalContext.GetLogger().LogLiveness(function.GetIdentifier(), context.GetLiveness(), context.GetValueNumeration());
}

CodeAddress CompileFunction::CompileToAddressImpl() const
{
    // A function that passed frontend compilation always has these.
    JIT_ASSERT(function.GetBody() && function.GetBody()->GetEntryBlock() && function.GetReturnType() &&
        function.GetFuncType(), "compiled function has body, entry block, return and function type");
    auto valueNumeration = ValueNumerator(function).Run();
    auto liveness = LivenessAnalysis::Analyze(function, valueNumeration);
    auto registerAllocation = TrivialStackRegalloc().Allocate(
        function, globalContext.GetTypeLayouts(), valueNumeration,
        LivenessInterferenceGraphBuilder().Build(function, valueNumeration, liveness));
    FunctionContext context(globalContext, &function, std::move(valueNumeration), std::move(liveness),
        std::move(registerAllocation));
    context.Prepare();
    PrintDebugInfo(context);
    Compile(context);
    const auto error = context.GetError();
    if (error == asmjit::kErrorOutOfMemory) {
        throw RuntimeError{RuntimeErrorKind::OutOfMemory, 0, "emitting " + function.GetIdentifier()};
    }
    JIT_ASSERT(error == asmjit::kErrorOk, asmjit::DebugUtils::errorAsString(error));
    return Publish(context);
}

CodeAddress CompileFunction::Publish(FunctionContext& context) const
{
    constexpr size_t PREFIX_SIZE = sizeof(uint32_t);
    const auto offset = context.GetAssembler().offset();
    // The four-byte metadata prefix and the prologue are always emitted.
    JIT_ASSERT(offset > PREFIX_SIZE && offset - PREFIX_SIZE <= UINT32_MAX, "emitted code has a valid size");
    const auto codeSize = static_cast<uint32_t>(offset - PREFIX_SIZE);
    const auto frameSize = StackFrameUtils::GetFrameSize(context.GetRegisterAllocation().GetStackSlotCount() + 1);
    auto& assembler = context.GetAssembler();
    context.GetMetadata().RecordFrame(frameSize,
        {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX});
    constexpr uintptr_t PROVISIONAL_CODE = 0x10000000;
    constexpr uintptr_t PROVISIONAL_METADATA = 0x20000000;
    auto provisional = context.GetMetadata().Serialize(PROVISIONAL_METADATA, PROVISIONAL_CODE, codeSize);
    assembler.align(asmjit::AlignMode::kData, 4);
    const auto metadataOffset = assembler.offset();
    const auto& descriptor = provisional.descriptor;
    assembler.embed(descriptor.data(), descriptor.size());
    JIT_ASSERT(context.GetError() == asmjit::kErrorOk, "metadata embedding succeeded");
    void* address = nullptr;
    const auto allocationError = globalContext.GetRuntime().add(&address, &context.GetCode());
    if (allocationError == asmjit::kErrorOutOfMemory) {
        throw RuntimeError{RuntimeErrorKind::OutOfMemory, 0, "allocating executable code"};
    }
    JIT_ASSERT(allocationError == asmjit::kErrorOk, "allocating executable code");
    const auto base = reinterpret_cast<CodeAddress>(address);
    auto metadata = context.GetMetadata().Serialize(base + metadataOffset, base + PREFIX_SIZE, codeSize);
    JIT_ASSERT(metadata.descriptor.size() == descriptor.size(), "metadata size is address independent");
    asmjit::JitAllocator::Span span;
    auto allocator = globalContext.GetRuntime().allocator();
    const auto writeError = allocator->query(span, reinterpret_cast<void*>(base)) != asmjit::kErrorOk ||
        allocator->write(span, metadataOffset, metadata.descriptor.data(), metadata.descriptor.size()) ||
        allocator->write(span, 0, metadata.prefix.data(), metadata.prefix.size());
    if (writeError) {
        globalContext.GetRuntime().release(reinterpret_cast<void*>(base));
        JIT_FAIL("failed to publish JIT metadata");
    }
    globalContext.GetLazyCallSiteRegistry().Register(
        base, context.GetCode().codeSize(), context.GetLazyCallSites());
    globalContext.GetLogger().LogFunctionCreated(function.GetIdentifier(), base + PREFIX_SIZE, codeSize,
        frameSize, base + metadataOffset, metadata.descriptor.size());
    return base + PREFIX_SIZE;
}

// Check the prospective frame before allocating it or initializing any payload.
// StackGrowStub preserves every incoming GP/SIMD operand and relocates the
// argument addresses described at its return PC; RAX/R11 are not ABI operands.
void CompileFunction::MakePrologue(FunctionContext& context, const ParameterPlacement& placement) const
{
    const auto slots = context.GetRegisterAllocation().GetStackSlotCount();
    const auto size = StackFrameUtils::GetFrameSize(slots + 1);
    auto& assembler = context.GetAssembler();
    const auto marker = assembler.newLabel();
    assembler.push(asmjit::x86::rbp);
    assembler.mov(asmjit::x86::rbp, asmjit::x86::rsp);
    assembler.call(marker);
    assembler.bind(marker);
    const auto frameReady = assembler.newLabel();
    assembler.lea(asmjit::x86::rax, asmjit::x86::ptr(asmjit::x86::rbp, -static_cast<int32_t>(size)));
    assembler.cmp(asmjit::x86::rax, asmjit::x86::qword_ptr(asmjit::x86::r15, STACK_GUARD_TLS_OFFSET));
    assembler.ja(frameReady);
    // Only the marker exists so far. Keep the grow call aligned without
    // touching the potentially out-of-bounds full frame.
    assembler.sub(asmjit::x86::rsp, ENTRY_CHECK_FRAME_SIZE - sizeof(uint64_t));
    assembler.mov(asmjit::x86::rax, ENTRY_CHECK_ADJUSTED_SIZE);
    assembler.mov(asmjit::x86::r11,
        reinterpret_cast<uintptr_t>(globalContext.GetRuntimeBindings().GetStackGrowStub()));
    assembler.call(asmjit::x86::r11);
    // This runtime stub never enters a saferegion or collects. Heap leaves
    // remain owned by the caller; only incoming stack addresses need fixing.
    // In particular, supplementary base 1 is not published as a GC root.
    auto roots = globalContext.IsStackGrowthEnabled()
        ? CollectEntryStackRoots(function, placement) : FunctionMetadata::Roots{};
    context.GetMetadata().RecordSafepoint(static_cast<uint32_t>(assembler.offset() - sizeof(uint32_t)),
        0, {}, roots.registers, std::move(roots.slots), 0, {});
    assembler.add(asmjit::x86::rsp, ENTRY_CHECK_FRAME_SIZE - sizeof(uint64_t));
    assembler.bind(frameReady);
    if (size > sizeof(uint64_t)) {
        assembler.sub(asmjit::x86::rsp, size - sizeof(uint64_t));
    }
}

/// Function epilogue:
/// L<epiloge_label>:
///   mov rsp rbp
///   pop rbp
///   ret
void CompileFunction::MakeEpilogue(FunctionContext& context, const ParameterPlacement& placement) const
{
    auto& assembler = context.GetAssembler();
    assembler.bind(context.GetEpilogueLabel());
    context.GetFunctionAbiEmitter().SaveReturn(placement);
    assembler.mov(asmjit::x86::rsp, asmjit::x86::rbp);
    assembler.pop(asmjit::x86::rbp);
    assembler.ret();
}



void CompileFunction::Compile(FunctionContext& context) const
{
    const auto placements = SystemVCallingConvention::GetNativeParameterPlacement(function);
    // Runtime metadata discovery reads a relative descriptor pointer here.
    context.GetAssembler().embedUInt32(0);
    MakePrologue(context, placements);
    CallBoxing(context).InitializeFrame();
    context.GetMemoryEmitter().InitializeFrame();
    context.GetFunctionAbiEmitter().SaveIncoming(placements);
    auto& assembler = context.GetAssembler();
    assembler.jmp(context.GetBlockLabel(function.GetBody()->GetEntryBlock()));
    for (auto block : function.GetBody()->GetBlocks()) {
        CompileBlock::Compile(context, *block);
    }
    MakeEpilogue(context, placements);
}


} // namespace Cangjie::JIT::X86_64
