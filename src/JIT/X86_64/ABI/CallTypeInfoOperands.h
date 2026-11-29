// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_TYPE_INFO_OPERANDS_H
#define CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_TYPE_INFO_OPERANDS_H

#include <cstddef>
#include <cstdint>

namespace Cangjie::CHIR {
class FuncCall;
class Function;
class Type;
}

namespace Cangjie::JIT::X86_64 {
class FunctionContext;
class Location;
struct ParameterPlacement;

class CallTypeInfoOperands final {
public:
    CallTypeInfoOperands(FunctionContext& context, const CHIR::FuncCall& call, const CHIR::Function& callee,
        const ParameterPlacement& placement, size_t dispatchScratchSize);
    size_t Stage();
    void Place(bool stackPass);

private:
    bool HasDeadOuter() const;
    bool NeedsStaging() const;
    void StageGenerics();
    void StageOuter();
    void StageThis();
    void StageOne(const CHIR::Type* type, size_t index);
    void PlaceGenerics(bool stackPass);
    void PlaceOuter(bool stackPass);
    void PlaceThis(bool stackPass);
    void PlaceOne(const Location& location, const CHIR::Type* type, bool staged, int32_t offset);

    FunctionContext& context;
    const CHIR::FuncCall& call;
    const CHIR::Function& callee;
    const ParameterPlacement& placement;
    size_t dispatchScratchSize;
    const CHIR::Type* outerType = nullptr;
    const CHIR::Type* thisType = nullptr;
    bool deadOuter = false;
    size_t stagingSize = 0;
};
} // namespace Cangjie::JIT::X86_64

#endif // CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_TYPE_INFO_OPERANDS_H
