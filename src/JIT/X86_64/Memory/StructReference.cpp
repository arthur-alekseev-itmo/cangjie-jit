// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#include "StructReference.h"

namespace Cangjie::JIT::X86_64 {
void StructReference::CaptureBase(asmjit::x86::Assembler& assembler, const asmjit::x86::Gp& base) const
{
    // Preserve the ABI sentinel separately so GC never sees 0x1 as an object.
    using namespace asmjit::x86;
    auto ordinary = assembler.newLabel();
    auto done = assembler.newLabel();
    assembler.cmp(base, 1);
    assembler.jne(ordinary);
    assembler.mov(qword_ptr(rbp, baseOffset), 0);
    assembler.mov(qword_ptr(rbp, globalFlagOffset), 1);
    assembler.jmp(done);
    assembler.bind(ordinary);
    assembler.mov(qword_ptr(rbp, baseOffset), base);
    assembler.mov(qword_ptr(rbp, globalFlagOffset), 0);
    assembler.bind(done);
}

void StructReference::LoadAbiBase(asmjit::x86::Assembler& assembler, const asmjit::x86::Gp& destination) const
{
    // Reload the GC-updated base rather than retaining an original incoming pointer.
    using namespace asmjit::x86;
    auto done = assembler.newLabel();
    assembler.mov(destination, qword_ptr(rbp, baseOffset));
    assembler.cmp(qword_ptr(rbp, globalFlagOffset), 0);
    assembler.je(done);
    assembler.mov(destination, 1);
    assembler.bind(done);
}

void StructReference::CopyBase(asmjit::x86::Assembler& assembler, const StructReference& source) const
{
    // Propagate provenance without reconstructing a sentinel in a GC-visible slot.
    using namespace asmjit::x86;
    assembler.mov(r11, qword_ptr(rbp, source.baseOffset));
    assembler.mov(qword_ptr(rbp, baseOffset), r11);
    assembler.mov(r11, qword_ptr(rbp, source.globalFlagOffset));
    assembler.mov(qword_ptr(rbp, globalFlagOffset), r11);
}
} // namespace Cangjie::JIT::X86_64
