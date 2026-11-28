// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_FUNCTION_ABI_EMITTER_H
#define CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_FUNCTION_ABI_EMITTER_H

#include <cstddef>

namespace Cangjie::CHIR {
class FuncCall;
class Function;
class Expression;
}

namespace Cangjie::JIT::X86_64 {
class FunctionContext;
class RegisterAllocation;
class ValueNumeration;
struct ParameterPlacement;

class FunctionAbiEmitter final {
public:
    explicit FunctionAbiEmitter(FunctionContext& context) noexcept : context(context) {}

    static void ReserveCallStorage(RegisterAllocation& allocation, const ValueNumeration& numeration);
    void SaveIncoming(const ParameterPlacement& placement);
    size_t PrepareCall(const CHIR::FuncCall& expression, const CHIR::Function& callee,
        const ParameterPlacement& placement, size_t dispatchScratchSize);
    void CompleteCall(const CHIR::FuncCall& expression, const ParameterPlacement& placement,
        size_t stackAdjustment);
    void SaveReturn(const ParameterPlacement& placement);

private:
    FunctionContext& context;
};
} // namespace Cangjie::JIT::X86_64

#endif // CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_FUNCTION_ABI_EMITTER_H
