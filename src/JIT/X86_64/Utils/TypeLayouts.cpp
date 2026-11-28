// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "TypeLayouts.h"

#include <algorithm>
#include <cstdint>
#include <utility>

#include "TypeUtils.h"
#include "../JitAssert.h"
#include "cangjie/CHIR/IR/Type/CustomTypeDef.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/Utils/CastingTemplate.h"

namespace Cangjie::JIT::X86_64 {
namespace {
constexpr size_t OBJECT_HEADER_SIZE = sizeof(uint64_t);

size_t Align(size_t size, size_t alignment)
{
    return (size + alignment - 1) & ~(alignment - 1);
}


const CHIR::Type& StripReference(const CHIR::Type& type)
{
    if (type.IsRef()) {
        auto base = static_cast<const CHIR::RefType&>(type).GetBaseType();
        return *base;
    }
    return type;
}
} // namespace

TypeLayout TypeLayouts::CalculateClassLikeLayout(CHIR::Type& type) {
    auto& structTy = static_cast<CHIR::CustomType&>(type);
    TypeLayout result;
    const auto members = structTy.GetInstantiatedMemberTys(builder);
    const auto declarations = structTy.GetCustomTypeDef()->GetAllInstanceVars();
    JIT_ASSERT(members.size() == declarations.size(), "Member declaration and type count differs");
    for (size_t i = 0; i < members.size(); ++i) {
        const auto& member = Get(*members[i]);
        result.size = Align(result.size, member.alignment);
        result.fields.push_back({members[i], result.size, declarations[i].name});
        for (auto offset : member.referenceOffsets) {
            result.referenceOffsets.push_back(result.size + offset);
        }
        result.size += member.size;
        result.alignment = std::max(result.alignment, member.alignment);
    }
    result.size = Align(result.size, result.alignment);
    return result;
}

TypeLayout TypeLayouts::CalculateTupleLayout(const CHIR::Type& type) {
    const auto& tupleTy = static_cast<const CHIR::TupleType&>(type);
    TypeLayout result;
    const auto members = tupleTy.GetElementTypes();
    for (size_t i = 0; i < members.size(); ++i) {
        const auto& member = Get(*members[i]);
        result.size = Align(result.size, member.alignment);
        result.fields.push_back({members[i], result.size, std::to_string(i)});
        for (auto offset : member.referenceOffsets) {
            result.referenceOffsets.push_back(result.size + offset);
        }
        result.size += member.size;
        result.alignment = std::max(result.alignment, member.alignment);
    }
    result.size = Align(result.size, result.alignment);
    return result;
}

const TypeLayout& TypeLayouts::Get(const CHIR::Type& type)
{
    if (auto found = layouts.find(&type); found != layouts.end()) {
        return found->second;
    }

    TypeLayout result = GetImpl(type);
    return layouts.emplace(&type, std::move(result)).first->second;
}

TypeLayout TypeLayouts::GetImpl(const CHIR::Type& type) {
    if (type.IsUnit() || type.IsNothing() || type.IsVoid()) {
        return TypeLayout();
    }

    if (type.IsTuple()) {
        return CalculateTupleLayout(type);
    }

    if (type.IsStruct()) {
        return CalculateClassLikeLayout(const_cast<CHIR::Type&>(type));
    }
    
    if (type.IsRef() || type.IsClass() || type.IsRawArray() || type.IsBox()) {
        auto result = TypeLayout {
            .size = sizeof(uint64_t),
            .alignment = sizeof(uint64_t)
        };
        const auto& base = StripReference(type);
        if (base.IsClass() || base.IsRawArray() || base.IsBox()) {
            result.referenceOffsets.push_back(0);
        }
        return result;
    }

    const auto width = TypeUtils::TypeWidth(type);
    return TypeLayout {
        .size = width / 8,
        .alignment = width / 8
    };
}

const TypeLayout& TypeLayouts::GetFieldLayout(const CHIR::Type& type, TypeLayout& classPayload)
{
    if (type.IsClass()) {
        classPayload = CalculateClassLikeLayout(const_cast<CHIR::Type&>(type));
        return classPayload;
    }
    return Get(type);
}

FieldLayout TypeLayouts::ResolveField(const CHIR::Type& type, const std::vector<uint64_t>& path)
{
    const CHIR::Type* current = &StripReference(type);
    size_t offset = current->IsClass() ? OBJECT_HEADER_SIZE : 0;
    std::string name;
    for (auto index : path) {
        TypeLayout classPayload;
        const auto& layout = GetFieldLayout(*current, classPayload);
        const auto& field = layout.fields[index];
        auto semantic = CHIR::GetFieldOfType(const_cast<CHIR::Type&>(*current), index, builder);
        offset += field.offset;
        current = semantic;
        name = field.name;
    }
    return {current, offset, std::move(name)};
}


FieldLayout TypeLayouts::ResolveField(const CHIR::Type& type, const std::vector<std::string>& path)
{
    const CHIR::Type* current = &StripReference(type);
    std::vector<uint64_t> indices;
    indices.reserve(path.size());
    for (const auto& name : path) {
        TypeLayout classPayload;
        const auto& layout = GetFieldLayout(*current, classPayload);
        const auto found = std::find_if(layout.fields.begin(), layout.fields.end(),
            [&](const FieldLayout& field) { return field.name == name; });
        indices.push_back(static_cast<uint64_t>(found - layout.fields.begin()));
        current = found->type;
    }
    return ResolveField(type, indices);
}
} // namespace Cangjie::JIT::X86_64
