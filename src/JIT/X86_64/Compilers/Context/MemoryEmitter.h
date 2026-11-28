// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_MEMORY_EMITTER_H
#define CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_MEMORY_EMITTER_H

#include <cstdint>
#include <asmjit/x86.h>

namespace Cangjie::CHIR {
class Expression;
class Type;
class Value;
}

namespace Cangjie::JIT::X86_64 {
class FunctionContext;

class MemoryEmitter final {
public:
    explicit MemoryEmitter(FunctionContext& context) noexcept : context(context) {}
    void InitializeFrame();
    void Compile(const CHIR::Expression& expression);
    void LoadAddress(const CHIR::Value& value, const asmjit::x86::Gp& destination);
    void Copy(const CHIR::Type& type, const CHIR::Value& destination, const CHIR::Value& source,
        const CHIR::Expression& expression);
    void PrepareResult(const CHIR::Value& result);
    void CopyToBox(const CHIR::Value& source, int32_t boxOffset, const CHIR::Expression& expression);
    void CopyFromBox(const CHIR::Value& result, int32_t boxOffset, const CHIR::Expression& expression);

private:
    FunctionContext& context;
};
} // namespace Cangjie::JIT::X86_64

#endif // CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_MEMORY_EMITTER_H
