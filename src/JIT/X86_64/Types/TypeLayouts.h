// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_UTILS_TYPE_LAYOUTS_H
#define CANGJIE_JIT_X86_64_UTILS_TYPE_LAYOUTS_H

#include "cangjie/CHIR/IR/Type/CustomTypeDef.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace Cangjie::CHIR {
class Type;
class CHIRBuilder;
}

namespace Cangjie::JIT::X86_64 {
struct FieldLayout {
    const CHIR::Type* type;
    size_t offset;
    std::string name;
};

struct TypeLayout {
    size_t size = 0;
    size_t alignment = 1;
    std::vector<FieldLayout> fields;
    std::vector<size_t> referenceOffsets;
};

class TypeLayouts final {
public:
    explicit TypeLayouts(CHIR::CHIRBuilder& builder) : builder(builder) {}
    const TypeLayout& Get(const CHIR::Type& type);
    FieldLayout ResolveField(const CHIR::Type& type, const std::vector<uint64_t>& path);
    FieldLayout ResolveField(const CHIR::Type& type, const std::vector<std::string>& path);

private:
    TypeLayout CalculateTupleLayout(const CHIR::Type& tupleTy);
    TypeLayout CalculateClassLikeLayout(CHIR::Type& type);
    const TypeLayout& GetFieldLayout(const CHIR::Type& type, TypeLayout& classPayload);
    TypeLayout GetImpl(const CHIR::Type& type);
    CHIR::CHIRBuilder& builder;
    std::unordered_map<const CHIR::Type*, TypeLayout> layouts;
};
} // namespace Cangjie::JIT::X86_64

#endif // CANGJIE_JIT_X86_64_UTILS_TYPE_LAYOUTS_H
