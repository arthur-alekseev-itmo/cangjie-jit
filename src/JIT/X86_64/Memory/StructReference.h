// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_UTILS_STRUCT_REFERENCE_H
#define CANGJIE_JIT_X86_64_UTILS_STRUCT_REFERENCE_H

#include <cstdint>
#include <asmjit/x86.h>

namespace Cangjie::JIT::X86_64 {
struct StructReference {
    int32_t addressOffset;
    int32_t baseOffset;
    int32_t globalFlagOffset;

    StructReference(int32_t addressOffset, int32_t baseOffset, int32_t globalFlagOffset)
        : addressOffset(addressOffset), baseOffset(baseOffset), globalFlagOffset(globalFlagOffset) {}
    void CaptureBase(asmjit::x86::Assembler& assembler, const asmjit::x86::Gp& base) const;
    void LoadAbiBase(asmjit::x86::Assembler& assembler, const asmjit::x86::Gp& destination) const;
    // Uses R11 as scratch; address slots are managed by the memory emitter.
    void CopyBase(asmjit::x86::Assembler& assembler, const StructReference& source) const;
};
} // namespace Cangjie::JIT::X86_64

#endif // CANGJIE_JIT_X86_64_UTILS_STRUCT_REFERENCE_H
