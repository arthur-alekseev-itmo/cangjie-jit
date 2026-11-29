// Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
// This source file is part of the Cangjie project, licensed under Apache-2.0
// with Runtime Library Exception.
//
// See https://cangjie-lang.cn/pages/LICENSE for license information.

#ifndef CANGJIE_JIT_X86_64_DIAGNOSTICS_DEBUG_CONFIG_H
#define CANGJIE_JIT_X86_64_DIAGNOSTICS_DEBUG_CONFIG_H

#include <cstdint>
#include <optional>
#include <string_view>

namespace Cangjie::JIT::X86_64 {
enum FuncPrintMode : uint8_t {
    NONE = 0,
    ASM = 1 << 0,
    ENTRY = 1 << 1,
    REGALLOC = 1 << 2,
    LIVENESS = 1 << 3,
    METADATA = 1 << 4,
    ALL = 0b11111,
};

enum class RuntimeLogMode : uint8_t { OFF, ON };

struct DebugConfig {
    FuncPrintMode func_print_mode = FuncPrintMode::NONE;
    RuntimeLogMode runtime_log_mode = RuntimeLogMode::OFF;
};

FuncPrintMode ParseFuncPrintMode(std::string_view value) noexcept;
} // namespace Cangjie::JIT::X86_64

#endif // CANGJIE_JIT_X86_64_DIAGNOSTICS_DEBUG_CONFIG_H
