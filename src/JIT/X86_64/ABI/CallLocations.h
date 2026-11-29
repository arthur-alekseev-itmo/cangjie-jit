// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_LOCATIONS_H
#define CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_LOCATIONS_H

#include "../Machine/Location.h"

namespace Cangjie::JIT::X86_64 {
inline Location AsOutgoingLocation(const Location& location)
{
    if (const auto stack = location.AsIncomingStack()) {
        return Location::Stack(stack->index, Location::StackBase::Rsp);
    }
    return location;
}
} // namespace Cangjie::JIT::X86_64

#endif // CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_CALL_LOCATIONS_H
