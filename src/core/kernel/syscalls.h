// SPDX-FileCopyrightText: Copyright 2026-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Core {

class Proc;

struct SyscallRegs {
    u64 rsp;
    u64 rip;
    u64 rax;
    u64 rdi;
    u64 rsi;
    u64 rdx;
    u64 r10;
    u64 r8;
    u64 r9;
    u64 rcx;
    u64 rflags;
};

extern "C" void DispatchGuestSyscall(SyscallRegs* regs);
bool IsSystemProcess(const Proc& proc) noexcept;
bool TryGetGuestThreadName(s32 tid, char* out_name, size_t max_len);
void ExitCurrentLleThreadIfActive();
void TerminateLleProcessThreads(Proc& proc);

} // namespace Core
