// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_DISPATCH_SCRATCH_H
#define CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_DISPATCH_SCRATCH_H

#include <cstdint>

namespace Cangjie::JIT::X86_64::DispatchScratch {
constexpr int32_t TARGET = 0;
constexpr int32_t OUTER_TYPE_INFO = 8;
constexpr int32_t THIS_TYPE_INFO = 16;
constexpr int32_t INTRO_TYPE_INFO = 24;
constexpr int32_t VTABLE = 32;
constexpr uint32_t SIZE = 48;
} // namespace Cangjie::JIT::X86_64::DispatchScratch

#endif // CANGJIE_JIT_X86_64_COMPILERS_CONTEXT_DISPATCH_SCRATCH_H
