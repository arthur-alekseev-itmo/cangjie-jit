// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "CompileFunctionStub.h"

#include <asmjit/x86.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <vector>
#include <algorithm>
#include <map>

#include "../Context/GlobalContext.h"
#include "../JitAssert.h"
#include "../RuntimeMetadata/FunctionMetadata.h"
#include "../../Runtime/RuntimeError.h"
#include "../Machine/StackFrameUtils.h"
#include "../ABI/SystemVCallingConvention.h"
#include "../RuntimeMetadata/SafepointLiveness.h"
#include "../Memory/StructReference.h"
#include "../Codegen/Function/CompileFunction.h"
#include "cangjie/CHIR/IR/Annotation.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace Cangjie::JIT::X86_64 {
namespace {
using namespace asmjit;
using namespace asmjit::x86;

constexpr size_t RESOLVER_SAVED_BYTES = 184;
constexpr size_t FRAME_ALIGNMENT = 16;
using BaseSlots = std::map<int32_t, StructReference>;


CodeAddress Materialize(const CHIR::Function& function, void* context)
{
    return CompileFunction(*static_cast<GlobalContext*>(context), function).CompileToAddress();
}

// Runs on the generated-code stack with the original arguments saved by the
// resolver stub; a materialization failure is reported and terminates.
CodeAddress ResolveAndPatch(GlobalContext* context, FunctionRecord* record, CodeAddress returnAddress) noexcept
{
    try {
        auto found = context->GetLazyCallSiteRegistry().Find(returnAddress);
        const auto site = found && found->callee == record ? std::optional<LazyCallSite>(*found) : std::nullopt;
        const auto target = context->GetFunctionResolver().Resolve(*record, Materialize, context);
        if (site) {
            auto allocator = context->GetRuntime().allocator();
            JitAllocator::Span span;
            const uint64_t patched = target;
            JIT_ASSERT(allocator->query(span, reinterpret_cast<void*>(site->caller)) == kErrorOk &&
                reinterpret_cast<CodeAddress>(span.rx()) == site->caller,
                "lazy call site lies in a block owned by the JIT allocator");
            JIT_ASSERT(allocator->write(span, site->immediateOffset, &patched, sizeof(patched)) == kErrorOk,
                "lazy call site is patched");
            context->GetLogger().LogCallPatched(record->GetFunction().GetIdentifier(), site->caller,
                site->caller + site->immediateOffset, target);
        }
        return target;
    } catch (const RuntimeError& error) {
        std::fprintf(stderr, "JIT lazy compilation failed: %s\n", FormatRuntimeError(error).c_str());
    } catch (const std::exception& error) {
        std::fprintf(stderr, "JIT lazy compilation failed: %s\n", error.what());
    } catch (...) {
        std::fputs("JIT lazy compilation failed with an unknown exception\n", stderr);
    }
    std::abort();
}

bool IsObjectReference(const CHIR::Type& type)
{
    if (!type.IsRef()) {
        return false;
    }
    auto base = static_cast<const CHIR::RefType&>(type).GetBaseType();
    return base && (base->IsClass() || base->IsRawArray() || base->IsBox());
}

int32_t SavedArgumentOffset(const Location& location)
{
    if (auto reg = location.AsGpRegister()) {
        JIT_ASSERT(reg->index < 6, "address arrives in an integer argument register");
        return -16 - static_cast<int32_t>(reg->index * sizeof(uint64_t));
    }
    auto stack = location.AsIncomingStack();
    JIT_ASSERT(stack, "address arrives in a register or on the stack");
    return StackFrameUtils::GetIncomingArgumentOffset(stack->index);
}

size_t CollectRootSlots(GlobalContext& context, const CHIR::Function& function,
    SafepointRoots& roots, BaseSlots& bases)
{
    const auto placement = SystemVCallingConvention::GetNativeParameterPlacement(function);
    std::map<int32_t, std::vector<int32_t>, std::greater<int32_t>> gc;
    size_t usedBytes = RESOLVER_SAVED_BYTES;
    for (auto parameter : function.GetParams()) {
        const auto type = placement.abiParameterTypes.at(parameter);
        context.GetTypeLayouts().Get(*type);
        if (auto base = placement.basePointerLocations.find(parameter);
            base != placement.basePointerLocations.end()) {
            const auto addressOffset = SavedArgumentOffset(placement.locations.at(parameter));
            const auto baseOffset = -static_cast<int32_t>(usedBytes + sizeof(uint64_t));
            const auto flagOffset = -static_cast<int32_t>(usedBytes + 2 * sizeof(uint64_t));
            usedBytes += 2 * sizeof(uint64_t);
            bases.emplace(SavedArgumentOffset(base->second),
                StructReference(addressOffset, baseOffset, flagOffset));
            gc[baseOffset].push_back(addressOffset);
        } else if (type->IsStruct() || type->IsTuple()) {
            roots.stackRoots.slots.push_back(SavedArgumentOffset(placement.locations.at(parameter)));
        } else if (IsObjectReference(*type)) {
            gc.try_emplace(SavedArgumentOffset(placement.locations.at(parameter)));
        }
    }
    if (placement.sretLocation) {
        roots.stackRoots.slots.push_back(SavedArgumentOffset(*placement.sretLocation));
    }
    std::sort(roots.stackRoots.slots.begin(), roots.stackRoots.slots.end(), std::greater<int32_t>());
    for (auto& [offset, derived] : gc) {
        roots.gcRoots.slots.push_back(offset);
        roots.derivedRoots.push_back({0, std::move(derived)});
    }
    return (usedBytes + FRAME_ALIGNMENT - 1) / FRAME_ALIGNMENT * FRAME_ALIGNMENT;
}

class ResolverStubEmitter final {
public:
    ResolverStubEmitter(Assembler& assembler, const BaseSlots& bases, size_t frameSize)
        : a(assembler), bases(bases), frameSize(frameSize) {}

    void Emit(GlobalContext& context, FunctionRecord& record, uint32_t* safepoint)
    {
        SaveArguments();
        CaptureBases();
        ResolveAndJump(context, record, safepoint);
    }

private:
    void SaveArguments()
    {
        /// Move every register used by calling conv. onto the stack
        a.push(rbp);
        a.mov(rbp, rsp);
        const auto marker = a.newLabel();
        a.call(marker);
        a.bind(marker);
        a.sub(rsp, frameSize - sizeof(uint64_t));
        a.mov(qword_ptr(rbp, -16), rdi);
        a.mov(qword_ptr(rbp, -24), rsi);
        a.mov(qword_ptr(rbp, -32), rdx);
        a.mov(qword_ptr(rbp, -40), rcx);
        a.mov(qword_ptr(rbp, -48), r8);
        a.mov(qword_ptr(rbp, -56), r9);
        a.movdqu(xmmword_ptr(rbp, -72), xmm0);
        a.movdqu(xmmword_ptr(rbp, -88), xmm1);
        a.movdqu(xmmword_ptr(rbp, -104), xmm2);
        a.movdqu(xmmword_ptr(rbp, -120), xmm3);
        a.movdqu(xmmword_ptr(rbp, -136), xmm4);
        a.movdqu(xmmword_ptr(rbp, -152), xmm5);
        a.movdqu(xmmword_ptr(rbp, -168), xmm6);
        a.movdqu(xmmword_ptr(rbp, -184), xmm7);
    }

    // Normalize supplementary owners only after every original argument is saved.
    void CaptureBases()
    {
        for (const auto& [offset, reference] : bases) {
            a.mov(r10, qword_ptr(rbp, offset));
            reference.CaptureBase(a, r10);
        }
    }

    // Reconstruct relocated owners or the global sentinel without disturbing the target in R11.
    void RestoreBases()
    {
        for (const auto& [offset, reference] : bases) {
            reference.LoadAbiBase(a, r10);
            a.mov(qword_ptr(rbp, offset), r10);
        }
    }

    void ResolveAndJump(GlobalContext& context, FunctionRecord& record, uint32_t* safepoint)
    {
        const auto c2nStub = context.GetRuntimeBindings().GetCangjieToNativeStub();

        /// CJ_MCC_C2NStub(ResolveAndPatch, 0, context, record)  does  ResolveAndPatch(context, record)
        a.mov(rdi, reinterpret_cast<uintptr_t>(&context));
        a.mov(rsi, reinterpret_cast<uintptr_t>(&record));
        a.mov(rdx, qword_ptr(rbp, 8));
        a.mov(rax, reinterpret_cast<uintptr_t>(&ResolveAndPatch));
        a.push(rax);
        a.push(0);
        a.mov(rax, reinterpret_cast<uintptr_t>(c2nStub));
        a.call(rax);
        // CJ_MCC_C2NStub removes both stack words before returning.
        *safepoint = static_cast<uint32_t>(a.offset() - 4);
        
        /// Restore arguments, tailcall to compiled function
        a.mov(r11, rax);
        RestoreBases();
        a.mov(rdi, qword_ptr(rbp, -16));
        a.mov(rsi, qword_ptr(rbp, -24));
        a.mov(rdx, qword_ptr(rbp, -32));
        a.mov(rcx, qword_ptr(rbp, -40));
        a.mov(r8, qword_ptr(rbp, -48));
        a.mov(r9, qword_ptr(rbp, -56));
        a.movdqu(xmm0, xmmword_ptr(rbp, -72));
        a.movdqu(xmm1, xmmword_ptr(rbp, -88));
        a.movdqu(xmm2, xmmword_ptr(rbp, -104));
        a.movdqu(xmm3, xmmword_ptr(rbp, -120));
        a.movdqu(xmm4, xmmword_ptr(rbp, -136));
        a.movdqu(xmm5, xmmword_ptr(rbp, -152));
        a.movdqu(xmm6, xmmword_ptr(rbp, -168));
        a.movdqu(xmm7, xmmword_ptr(rbp, -184));
        a.mov(rsp, rbp);
        a.pop(rbp);
        a.jmp(r11);
    }

    Assembler& a;
    const BaseSlots& bases;
    size_t frameSize;
};

void* EmitResolverStubMetadata(GlobalContext& context, CodeHolder& code, Assembler& assembler,
    uint32_t safepoint, uint32_t frameSize, SafepointRoots roots)
{
    auto& runtime = context.GetRuntime();
    const auto offset = assembler.offset();
    const auto codeSize = static_cast<uint32_t>(offset - 4);
    FunctionMetadata metadata(context.IsStackGrowthEnabled());
    metadata.RecordFrame(frameSize, {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX});
    if (!context.IsStackGrowthEnabled()) {
        roots.stackRoots = {};
    }
    metadata.RecordSafepoint(safepoint, 0, std::move(roots.gcRoots.slots),
        0, std::move(roots.stackRoots.slots), 0, std::move(roots.derivedRoots));
    const auto provisional = metadata.Serialize(0x20000000, 0x10000000, codeSize);
    JIT_ASSERT(assembler.align(AlignMode::kData, 4) == kErrorOk, "resolver stub metadata is aligned");
    const auto metadataOffset = assembler.offset();
    JIT_ASSERT(assembler.embed(provisional.descriptor.data(), provisional.descriptor.size()) == kErrorOk,
        "resolver stub metadata is embedded");
    void* allocation = nullptr;
    const auto allocationError = runtime.add(&allocation, &code);
    if (allocationError == kErrorOutOfMemory) {
        throw RuntimeError{RuntimeErrorKind::OutOfMemory, 0, "allocating a resolver stub"};
    }
    JIT_ASSERT(allocationError == kErrorOk, "resolver stub is allocated");
    const auto base = reinterpret_cast<CodeAddress>(allocation);
    const auto finalMetadata = metadata.Serialize(base + metadataOffset, base + 4, codeSize);
    JIT_ASSERT(finalMetadata.descriptor.size() == provisional.descriptor.size(),
        "resolver stub metadata size is address independent");
    JitAllocator::Span span;
    auto allocator = runtime.allocator();
    JIT_ASSERT(allocator->query(span, allocation) == kErrorOk, "resolver stub block is known to the allocator");
    JIT_ASSERT(allocator->write(span, metadataOffset, finalMetadata.descriptor.data(),
        finalMetadata.descriptor.size()) == kErrorOk, "resolver stub metadata is published");
    JIT_ASSERT(allocator->write(span, 0, finalMetadata.prefix.data(), finalMetadata.prefix.size()) == kErrorOk,
        "resolver stub prefix is published");
    return allocation;
}

void* MakeResolverStub(GlobalContext& context, FunctionRecord& record, SafepointRoots roots,
    const BaseSlots& bases, size_t frameSize)
{
    auto& runtime = context.GetRuntime();
    CodeHolder code;
    JIT_ASSERT(code.init(runtime.environment()) == kErrorOk, "resolver stub code holder initializes");
    Assembler assembler(&code);
    JIT_ASSERT(assembler.embedUInt32(0) == kErrorOk, "resolver stub prefix is emitted");

    context.GetLogger().LogResolverStubEmission(code, record.GetFunction().GetIdentifier());

    uint32_t safepoint = 0;
    ResolverStubEmitter(assembler, bases, frameSize).Emit(context, record, &safepoint);
    return EmitResolverStubMetadata(context, code, assembler, safepoint,
        static_cast<uint32_t>(frameSize), std::move(roots));
}
} // namespace

// See ai-docs/jit-function-stub.md for the frame and resolver flow.
CodeAddress CompileFunctionStub::Compile(GlobalContext& context, const CHIR::Function* function)
{
    JIT_ASSERT(function != nullptr, "lazy compilation target is a function");
    auto& record = context.GetFunctionRegistry().GetOrCreate(*function);
    if (record.GetEntryStub() != 0) {
        return record.GetEntryStub();
    }
    SafepointRoots roots{};
    BaseSlots bases;
    const auto frameSize = CollectRootSlots(context, *function, roots, bases);
    void* allocation = MakeResolverStub(context, record, std::move(roots), bases, frameSize);
    const auto entry = reinterpret_cast<CodeAddress>(allocation) + 4;
    record.Initialize(entry);
    context.GetLogger().LogResolverStubCreated(function->GetIdentifier(), entry);
    return entry;
}
} // namespace Cangjie::JIT::X86_64
