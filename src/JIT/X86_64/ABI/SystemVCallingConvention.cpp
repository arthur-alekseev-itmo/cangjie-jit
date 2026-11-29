// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "SystemVCallingConvention.h"

#include "../Machine/StackFrameUtils.h"

#include <array>
#include <utility>

#include "cangjie/CHIR/IR/Expression/Expression.h"
#include "cangjie/CHIR/IR/Annotation.h"
#include "cangjie/CHIR/IR/Type/Type.h"
#include "cangjie/CHIR/IR/Value/Value.h"

namespace Cangjie::JIT::X86_64 {
namespace {
using Type = CHIR::Type;
constexpr std::array<GPRegisterType, 6> INTEGER_REGISTERS = {GPRegisterType::RDI, GPRegisterType::RSI,
    GPRegisterType::RDX, GPRegisterType::RCX, GPRegisterType::R8, GPRegisterType::R9};
constexpr size_t SIMD_REGISTER_COUNT = 8;

enum class ArgumentClass { INTEGER, SIMD };

ArgumentClass Classify(const Type& type, bool isC)
{
    switch (type.GetTypeKind()) {
        case Type::TYPE_FLOAT16:
            return isC ? ArgumentClass::INTEGER : ArgumentClass::SIMD;
        case Type::TYPE_FLOAT32: case Type::TYPE_FLOAT64:
            return ArgumentClass::SIMD;
        default:
            return ArgumentClass::INTEGER;
    }
}

OperandWidth Width(const Type& type)
{
    switch (type.GetTypeKind()) {
        case Type::TYPE_INT8: case Type::TYPE_UINT8: case Type::TYPE_BOOLEAN:
        case Type::TYPE_BOXTYPE:
            return OperandWidth::BYTE;
        case Type::TYPE_INT16: case Type::TYPE_UINT16: case Type::TYPE_FLOAT16:
            return OperandWidth::WORD;
        case Type::TYPE_INT32: case Type::TYPE_UINT32: case Type::TYPE_RUNE: case Type::TYPE_FLOAT32:
            return OperandWidth::DWORD;
        default:
            return OperandWidth::QWORD;
    }
}

bool HasIndirectReturn(const Type& type, bool isC)
{
    switch (type.GetTypeKind()) {
        case Type::TYPE_UNIT: case Type::TYPE_NOTHING:
            return !isC;
        case Type::TYPE_GENERIC: case Type::TYPE_STRUCT: case Type::TYPE_TUPLE: case Type::TYPE_VARRAY:
            return !isC;
        default:
            return false;
    }
}

Location TryPlaceOnGpRegister(OperandWidth width, size_t& integerIndex, size_t& stackIndex)
{
    if (integerIndex >= INTEGER_REGISTERS.size()) {
        return Location::IncomingStack(stackIndex++);
    }
    const size_t index = integerIndex++;
    return Location::GpRegister(index, INTEGER_REGISTERS[index], width);
}

Location TryPlaceOnSIMDRegister(OperandWidth width, size_t& simdIndex, size_t& stackIndex)
{
    if (simdIndex >= SIMD_REGISTER_COUNT) {
        return Location::IncomingStack(stackIndex++);
    }
    return Location::SimdRegister(simdIndex++, width);
}

void PlaceResult(ParameterPlacement& placement, const Type& type, bool isC,
    size_t& integerIndex, size_t& stackIndex)
{
    placement.abiReturnType = &type;
    placement.indirectReturn = HasIndirectReturn(type, isC);
    if (placement.indirectReturn) {
        placement.sretLocation = TryPlaceOnGpRegister(OperandWidth::QWORD, integerIndex, stackIndex);
        return;
    }
    if (type.IsVoid() || (isC && (type.IsUnit() || type.IsNothing()))) {
        return;
    }
    if (Classify(type, isC) == ArgumentClass::SIMD) {
        placement.returnLocation = Location::SimdRegister(0, Width(type));
        return;
    }
    placement.returnLocation = Location::GpRegister(0, GPRegisterType::RAX, Width(type));
}

void PlaceExplicitParameters(ParameterPlacement& placement, const CHIR::Function& function,
    const CHIR::FuncType& functionType, bool allowBasePointer,
    size_t& integerIndex, size_t& simdIndex, size_t& stackIndex)
{
    const bool isC = functionType.IsCFunc();
    const auto parameterTypes = functionType.GetParamTypes();
    const auto& parameters = function.GetParams();
    placement.locations.reserve(parameters.size());
    placement.abiParameterTypes.reserve(parameters.size());
    for (size_t i = 0; i < parameters.size(); ++i) {
        auto parameter = parameters[i];
        auto type = parameterTypes[i];
        placement.abiParameterTypes.emplace(parameter, type);
        const auto location = Classify(*type, isC) == ArgumentClass::SIMD
            ? TryPlaceOnSIMDRegister(Width(*type), simdIndex, stackIndex)
            : TryPlaceOnGpRegister(Width(*type), integerIndex, stackIndex);
        placement.locations.emplace(parameter, location);
        if (isC || !allowBasePointer || !type->IsRef()) {
            continue;
        }
        const auto& args = type->GetTypeArgs();
        if (args.empty() || !args[0] || (!args[0]->IsStruct() && !args[0]->IsTuple())) {
            continue;
        }
        const auto resultLocation = TryPlaceOnGpRegister(OperandWidth::QWORD, integerIndex, stackIndex);
        placement.basePointerLocations.emplace(parameter, resultLocation);
    }
}

void PlaceHiddenTypeInfo(ParameterPlacement& placement, const CHIR::Function& function,
    size_t genericCount, bool isStatic, bool isC, size_t& integerIndex, size_t& stackIndex)
{
    if (isC) {
        return;
    }
    placement.genericTypeInfoLocations.reserve(genericCount);

    for (size_t i = 0; i < genericCount; ++i) {
        const auto location = TryPlaceOnGpRegister(OperandWidth::QWORD, integerIndex, stackIndex);
        placement.genericTypeInfoLocations.emplace_back(location);
    }

    if (function.GetParentCustomTypeDef()) {
        placement.outerTypeInfoLocation = TryPlaceOnGpRegister(OperandWidth::QWORD, integerIndex, stackIndex);
    }

    if (isStatic) {
        placement.thisTypeInfoLocation = TryPlaceOnGpRegister(OperandWidth::QWORD, integerIndex, stackIndex);
    }
}

ParameterPlacement FinishPlacement(ParameterPlacement placement, size_t stackIndex)
{
    placement.stackSize = StackFrameUtils::GetFrameSize(stackIndex);
    return placement;
}

ParameterPlacement ComputePlacement(const CHIR::Function& function,
    const CHIR::FuncType* functionType, size_t genericCount, bool isStatic, bool allowBasePointer)
{
    size_t integerIndex = 0;
    size_t simdIndex = 0;
    size_t stackIndex = 0;
    ParameterPlacement placement;
    PlaceResult(placement, *functionType->GetReturnType(), functionType->IsCFunc(), integerIndex, stackIndex);
    PlaceExplicitParameters(placement, function, *functionType, allowBasePointer, integerIndex, simdIndex, stackIndex);
    PlaceHiddenTypeInfo(placement, function, genericCount, isStatic, functionType->IsCFunc(), integerIndex, stackIndex);
    return FinishPlacement(std::move(placement), stackIndex);
}
} // namespace

ParameterPlacement SystemVCallingConvention::GetNativeParameterPlacement(const CHIR::Function& function)
{
    auto overrideType = function.Get<CHIR::OverrideSrcFuncType>();
    auto functionType = overrideType ? overrideType : function.GetFuncType();
    const auto& generics = function.GetGenericTypeParams();
    return ComputePlacement(function, functionType, generics.size(), function.TestAttr(CHIR::Attribute::STATIC), true);
}

ParameterPlacement SystemVCallingConvention::GetVirtualParameterPlacement(
    const CHIR::DynamicDispatch& expression, bool isStatic)
{
    return ComputePlacement(*expression.GetCallee(), expression.GetMethodType(),
        expression.GetInstantiatedTypeArgs().size(), isStatic, !isStatic);
}

} // namespace Cangjie::JIT::X86_64
