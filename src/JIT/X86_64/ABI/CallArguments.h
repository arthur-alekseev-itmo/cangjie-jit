// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_ARGUMENTS_H
#define CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_ARGUMENTS_H

#include "../JitAssert.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"

namespace Cangjie::JIT::X86_64 {
inline const CHIR::Value* GetCallArgument(const CHIR::FuncCall& expression, size_t index)
{
    size_t start;
    switch (expression.GetExprKind()) {
        case CHIR::ExprKind::APPLY: case CHIR::ExprKind::TRY_APPLY:
        case CHIR::ExprKind::INVOKE: case CHIR::ExprKind::TRY_INVOKE:
            start = 1;
            break;
        case CHIR::ExprKind::INVOKESTATIC: case CHIR::ExprKind::TRY_INVOKESTATIC:
            start = 2;
            break;
        default: JIT_FAIL("managed ABI requires a direct or dynamic call");
    }
    const auto operand = start + index;
    JIT_ASSERT(operand < expression.GetSuccessorIndex(0), "call argument index is in range");
    return expression.GetOperand(operand);
}
} // namespace Cangjie::JIT::X86_64

#endif // CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_ARGUMENTS_H
