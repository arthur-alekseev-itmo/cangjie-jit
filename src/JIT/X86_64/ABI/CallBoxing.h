// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_BOXING_H
#define CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_BOXING_H

#include <cstddef>

namespace Cangjie::CHIR {
class FuncCall;
class Function;
class Type;
}

namespace Cangjie::JIT::X86_64 {
class FunctionContext;
class Location;
class RegisterAllocation;
class ValueNumeration;
struct ParameterPlacement;

class CallBoxing final {
public:
    explicit CallBoxing(FunctionContext& context) noexcept : context(context) {}
    static void ReserveStorage(RegisterAllocation& allocation, const ValueNumeration& numeration);
    void InitializeFrame();
    void Prepare(const CHIR::FuncCall& call);
    bool TryPlaceArgument(const CHIR::FuncCall& call, size_t index, const Location& destination);
    bool TryPlaceResultAddress(const CHIR::FuncCall& call, const Location& destination);
    bool TryCompleteResult(const CHIR::FuncCall& call);

private:
    static void ReserveCall(RegisterAllocation& allocation, const CHIR::FuncCall& call,
        const CHIR::Function& callee, const ParameterPlacement& placement);
    void Clear(const CHIR::FuncCall& call);
    void PrepareArguments(const CHIR::FuncCall& call);
    void PrepareResult(const CHIR::FuncCall& call);
    void Allocate(const CHIR::FuncCall& call, const CHIR::Type& type, size_t slot);

    FunctionContext& context;
};
} // namespace Cangjie::JIT::X86_64

#endif // CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_BOXING_H
