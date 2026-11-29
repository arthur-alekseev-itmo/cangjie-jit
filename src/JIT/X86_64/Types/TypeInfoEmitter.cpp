// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "TypeInfoEmitter.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "../Context/FunctionContext.h"
#include "../Context/GlobalContext.h"
#include "../JitAssert.h"
#include "../../Runtime/RuntimeError.h"
#include "../Machine/MemoryUtils.h"
#include "../Machine/RegisterUtils.h"
#include "TypeUtils.h"
#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Type/ExtendDef.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"
#include "cangjie/Mangle/CHIRTypeManglingUtils.h"

namespace Cangjie::JIT::X86_64 {
namespace {
bool FindGenericPathIn(const CHIR::Type& type, const CHIR::Type& generic, std::vector<size_t>& path)
{
    if (&type == &generic) {
        return true;
    }
    const auto* base = &TypeUtils::StripRefs(type);
    const auto args = base->GetTypeArgs();
    for (size_t i = 0; i < args.size(); ++i) {
        JIT_ASSERT(args[i] != nullptr, "type argument is present");
        path.push_back(i);
        if (FindGenericPathIn(*args[i], generic, path)) {
            return true;
        }
        path.pop_back();
    }
    return false;
}

std::vector<size_t> FindGenericPath(const CHIR::Type& type, const CHIR::Type& generic)
{
    std::vector<size_t> path;
    const bool found = FindGenericPathIn(type, generic, path);
    JIT_ASSERT(found, "generic parameter occurs in the extended type");
    return path;
}


struct TypeTemplateInfo {
    MapleRuntime::TypeTemplate* typeTemplate;
    TypeInfoCreationFunction create;
    std::vector<CHIR::Type*> arguments;
};


std::vector<CHIR::Type*> GetTypeArguments(FunctionContext& context, const CHIR::Type& type)
{
    auto arguments = type.GetTypeArgs();
    if (type.IsClass() || type.IsStruct() || type.IsEnum()) {
        auto& custom = static_cast<const CHIR::CustomType&>(type);
        if (!custom.IsAutoEnvBase()) {
            return arguments;
        }

        auto customBase = &custom;
        auto& builder = context.GetGlobalContext().GetCHIRBuilder();
        if (customBase->IsAutoEnvInstBase()) {
            customBase = const_cast<CHIR::ClassType*>(static_cast<const CHIR::ClassType*>(customBase))->GetSuperClassTy(&builder);
        }

        auto args = customBase->GetGenericArgs();
        JIT_ASSERT(!args.empty(), "closure environment type has generic arguments");
        std::vector<CHIR::Type*> parameters(args.begin(), args.end() - 1);
        return {builder.GetType<CHIR::FuncType>(parameters, args.back())};
    }

    if (type.IsCFunc() && !arguments.empty()) {
        std::rotate(arguments.begin(), arguments.end() - 1, arguments.end());
    }

    return arguments;
}

std::string GetTypeName(FunctionContext& context, const CHIR::Type& type)
{
    if (type.IsClass() || type.IsStruct() || type.IsEnum()) {
        auto& custom = static_cast<const CHIR::CustomType&>(type);
        auto def = custom.GetCustomTypeDef();
        JIT_ASSERT(def != nullptr, "custom type has a definition");
        Require(context.GetGlobalContext().GetRuntimeBindings().EnsurePackage(def->GetPackageName()));
        const auto& package = def->GetGenericDecl() ? def->GetGenericDecl()->GetPackageName() : def->GetPackageName();
        return package + ":" + CHIR::GetCustomTypeIdentifier(custom) + ".tt";
    }

    if (type.IsAutoEnvBase())
        return "Closure.tt";

    if (type.IsTuple())
        return "Tuple.tt";

    if(type.IsRawArray())
        return "RawArray.tt";

    if (type.IsCPointer())
        return "CPointer.tt";

    if (type.IsBox())
        return "Box.tt";

    if (type.IsFunc())
        return "CFunc.tt";
    
    JIT_FAIL("type template is not supported for this type");
}

TypeTemplateInfo PrepareTypeTemplate(FunctionContext& context, const CHIR::Type& type)
{
    auto& bindings = context.GetGlobalContext().GetRuntimeBindings();
    auto create = bindings.GetCreateTypeInfo();
    auto arguments = GetTypeArguments(context, type);
    auto name = GetTypeName(context, type);
    auto typeTemplate = static_cast<MapleRuntime::TypeTemplate*>(Require(bindings.Resolve(name)));

    return TypeTemplateInfo {
        .typeTemplate = typeTemplate,
        .create = create,
        .arguments = std::move(arguments)
    };
}

MapleRuntime::TypeInfo* ResolveConcreteTypeInfo(FunctionContext& context, const CHIR::Type& input)
{
    const CHIR::Type* type = &TypeUtils::StripRefs(input);
    const bool isCustom = type->IsClass() || type->IsStruct() || type->IsEnum();
    auto custom = isCustom ? static_cast<const CHIR::CustomType*>(type) : nullptr;
    auto& bindings = context.GetGlobalContext().GetRuntimeBindings();

    if (custom && !custom->IsAutoEnvBase()) {
        auto def = custom->GetCustomTypeDef();
        JIT_ASSERT(def != nullptr, "custom type has a definition");
        Require(bindings.EnsurePackage(def->GetPackageName()));
    }

    if (!custom || !custom->IsAutoEnvBase()) {
        const auto name = CHIR::GetTypeQualifiedName(*type, true);
        if (auto found = bindings.GetTypeByName()(name.c_str())) {
            return found;
        }
    }

    auto prepared = PrepareTypeTemplate(context, *type);
    std::vector<MapleRuntime::TypeInfo*> infos;
    infos.reserve(prepared.arguments.size());
    for (auto arg : prepared.arguments) {
        infos.push_back(ResolveConcreteTypeInfo(context, *arg));
    }
    return prepared.create(prepared.typeTemplate, static_cast<uint32_t>(infos.size()), infos.data());
}
}

MapleRuntime::TypeInfo* TypeInfoEmitter::GetConcreteTypeInfo(const CHIR::Type& type)
{
    return ResolveConcreteTypeInfo(context, type);
}


void TypeInfoEmitter::StoreTypeInfos(const std::vector<const CHIR::Type*>& types, int32_t rspOffset)
{
    auto& assembler = context.GetAssembler();
    for (size_t i = 0; i < types.size(); ++i) {
        JIT_ASSERT(types[i] != nullptr, "staged type is present");
        LoadTypeInfo(*types[i], asmjit::x86::rax);
        const auto offset = rspOffset + static_cast<int32_t>(i * sizeof(uint64_t));
        assembler.mov(asmjit::x86::qword_ptr(asmjit::x86::rsp, offset), asmjit::x86::rax);
    }
}

bool TypeInfoEmitter::TryEmitParentTypeInfo(const CHIR::Type& type, const asmjit::x86::Gp& target)
{
    const auto function = context.GetFunction();
    const auto parent = function->GetParentCustomTypeDef();
    if (!parent || parent->GetGenericTypeParams().empty()) {
        return false;
    }

    const auto parentType = parent->IsExtend()
        ? static_cast<const CHIR::ExtendDef*>(parent)->GetExtendedType() : parent->GetType();

    if (&type != parentType) {
        return false;
    }

    const auto typeInfoOffset = context.GetHiddenTypeInfoOffset(function->GetGenericTypeParams().size());
    const auto typeInfoLocation = asmjit::x86::qword_ptr(asmjit::x86::rbp, typeInfoOffset);
    context.GetAssembler().mov(target, typeInfoLocation);
    return true;
}

bool TypeInfoEmitter::TryEmitGenericTypeInfo(const CHIR::Type& type, const asmjit::x86::Gp& target)
{
    if (!type.IsGeneric()) {
        return false;
    }
    const auto function = context.GetFunction();
    const auto& generics = function->GetGenericTypeParams();
    auto& assembler = context.GetAssembler();

    for (size_t i = 0; i < generics.size(); ++i) {
        if (generics[i] == &type) {
            assembler.mov(target, asmjit::x86::qword_ptr(asmjit::x86::rbp, context.GetHiddenTypeInfoOffset(i)));
            return true;
        }
    }

    const auto parent = function->GetParentCustomTypeDef();
    if (!parent) {
        JIT_FAIL("generic type information is not available in this function");
    }

    const auto& outerGenerics = parent->GetGenericTypeParams();
    for (size_t i = 0; i < outerGenerics.size(); ++i) {
        if (outerGenerics[i] != &type) {
            continue;
        }

        std::vector<size_t> path;
        if (parent->IsExtend()) {
            const auto parentType = static_cast<const CHIR::ExtendDef*>(parent)->GetExtendedType();
            path = FindGenericPath(*parentType, type);
        } else {
            path.push_back(i);
        }

        const auto typeInfoOffset = context.GetHiddenTypeInfoOffset(generics.size()); 
        assembler.mov(target, asmjit::x86::qword_ptr(asmjit::x86::rbp, typeInfoOffset));

        for (const auto index : path) {
            assembler.mov(target, asmjit::x86::qword_ptr(target, 48));
            assembler.mov(target, asmjit::x86::qword_ptr(target, static_cast<int32_t>(index * sizeof(uint64_t))));
        }
        return true;
    }

    return true;
}

bool TypeInfoEmitter::TryEmitThisTypeInfo(const CHIR::Type& type, const asmjit::x86::Gp& target)
{
    if (!type.IsThis()) {
        return false;
    }
    const auto function = context.GetFunction();
    auto& assembler = context.GetAssembler();

    if (function->TestAttr(CHIR::Attribute::STATIC)) {
        const auto index = function->GetGenericTypeParams().size() + (function->GetParentCustomTypeDef() ? 1U : 0U);
        assembler.mov(target, asmjit::x86::qword_ptr(asmjit::x86::rbp, context.GetHiddenTypeInfoOffset(index)));
        return true;
    }

    const auto& parameters = function->GetParams();
    auto location = context.GetValueLocation(parameters.front());
    const auto targetLocation = RegisterUtils::ToLocation(target);

    MemoryUtils::Move(context, targetLocation, *location, *parameters.front()->GetType(), asmjit::x86::r11);
    assembler.mov(target, asmjit::x86::qword_ptr(target));
    assembler.shl(target, 16);
    assembler.shr(target, 16);
    return true;
}

bool TypeInfoEmitter::TryEmitInstantiatedTypeInfo(const CHIR::Type& type, const asmjit::x86::Gp& target)
{
    if (!type.IsGenericRelated()) {
        return false;
    }
    auto& assembler = context.GetAssembler();
    auto prepared = PrepareTypeTemplate(context, type);
    const auto& arguments = prepared.arguments;
    const auto stackSize = static_cast<uint32_t>((arguments.size() * sizeof(uint64_t) + 15) & ~size_t{15});

    assembler.sub(asmjit::x86::rsp, stackSize);
    for (size_t i = 0; i < arguments.size(); ++i) {
        JIT_ASSERT(arguments[i] != nullptr, "type template argument is present");
        LoadTypeInfo(*arguments[i], asmjit::x86::rax);
        assembler.mov(asmjit::x86::qword_ptr(asmjit::x86::rsp, static_cast<int32_t>(i * sizeof(uint64_t))),
            asmjit::x86::rax);
    }
    assembler.long_().mov(asmjit::x86::rdi, asmjit::imm(reinterpret_cast<uintptr_t>(prepared.typeTemplate)));
    assembler.mov(asmjit::x86::esi, static_cast<uint32_t>(arguments.size()));
    assembler.mov(asmjit::x86::rdx, asmjit::x86::rsp);
    assembler.long_().mov(asmjit::x86::r11, asmjit::imm(reinterpret_cast<uintptr_t>(prepared.create)));
    // Native CodeGen emits llvm.cj.get.type.info as a nounwind, readonly intrinsic.
    assembler.call(asmjit::x86::r11);
    assembler.add(asmjit::x86::rsp, stackSize);
    if (target != asmjit::x86::rax) {
        assembler.mov(target, asmjit::x86::rax);
    }
    return true;
}

bool TypeInfoEmitter::TryEmitConcreteTypeInfo(const CHIR::Type& type, const asmjit::x86::Gp& target)
{
    if (type.IsGeneric() || type.IsThis() || type.IsGenericRelated()) {
        return false;
    }
    auto info = GetConcreteTypeInfo(type);
    JIT_ASSERT(info != nullptr, "concrete type information is available");
    context.GetAssembler().long_().mov(target, asmjit::imm(reinterpret_cast<uintptr_t>(info)));
    return true;
}

void TypeInfoEmitter::LoadTypeInfo(const CHIR::Type& input, const asmjit::x86::Gp& target)
{
    const auto& type = TypeUtils::StripRefs(input);
    if (TryEmitParentTypeInfo(type, target)) {
        return;
    }
    if (TryEmitGenericTypeInfo(type, target)) {
        return;
    }
    if (TryEmitThisTypeInfo(type, target)) {
        return;
    }
    if (TryEmitInstantiatedTypeInfo(type, target)) {
        return;
    }
    if (TryEmitConcreteTypeInfo(type, target)) {
        return;
    }

    JIT_FAIL("type information is not available for this type");
}
} // namespace Cangjie::JIT::X86_64
