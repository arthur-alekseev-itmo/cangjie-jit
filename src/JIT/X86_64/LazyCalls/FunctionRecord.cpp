// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "FunctionRecord.h"

#include "../JitAssert.h"

namespace Cangjie::JIT::X86_64 {
FunctionRecord::FunctionRecord(const CHIR::Function& function) noexcept : function(function)
{
}

void FunctionRecord::Initialize(CodeAddress newEntryStub)
{
    JIT_CHECKED(newEntryStub != 0);
    JIT_ASSERT(entryStub == 0 && compiledTarget == 0 && state == FunctionState::UNCOMPILED);
    entryStub = newEntryStub;
}

const CHIR::Function& FunctionRecord::GetFunction() const noexcept
{
    return function;
}

CodeAddress FunctionRecord::GetEntryStub() const noexcept
{
    return entryStub;
}

CodeAddress FunctionRecord::GetCompiledTarget() const noexcept
{
    return compiledTarget;
}

FunctionState FunctionRecord::GetState() const noexcept
{
    return state;
}

void FunctionRecord::BeginCompilation()
{
    JIT_ASSERT(entryStub != 0 && compiledTarget == 0 && state == FunctionState::UNCOMPILED);
    state = FunctionState::COMPILING;
}

CodeAddress FunctionRecord::CompleteCompilation(CodeAddress target)
{
    JIT_ASSERT(state == FunctionState::COMPILING);
    JIT_CHECKED(target != 0 && target != entryStub);
    compiledTarget = target;
    state = FunctionState::READY;
    return target;
}
} // namespace Cangjie::JIT::X86_64
