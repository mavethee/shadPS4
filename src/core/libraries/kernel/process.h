// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include <string_view>
#include <vector>
#include "common/types.h"

namespace Libraries {
struct HleModuleDefinition;
}
namespace Core {
struct LibraryInfo;
s32 IsGuestNeoMode();
s32 GetGuestCompiledSdkVersion();
struct Proc;
} // namespace Core

namespace Libraries::Kernel {

static constexpr u64 ORBIS_DBG_MAX_NAME_LENGTH = 256;

struct OrbisModuleInfoForUnwind {
    u64 st_size;
    std::array<char, ORBIS_DBG_MAX_NAME_LENGTH> name;
    VAddr eh_frame_hdr_addr;
    VAddr eh_frame_addr;
    u64 eh_frame_size;
    VAddr seg0_addr;
    u64 seg0_size;
};

s32 PS4_SYSV_ABI sceKernelIsNeoMode();

s32 PS4_SYSV_ABI sceKernelHasNeoMode();

s32 PS4_SYSV_ABI sceKernelIsAuthenticNeo();

s32 PS4_SYSV_ABI sceKernelSwitchToNeoMode(u32 flags);

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver);
s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersionByPid(s32 pid, s32* ver);
s32 PS4_SYSV_ABI sceKernelLoadStartModule(const char* moduleFileName, u64 args, const void* argp,
                                          u32 flags, const void* pOpt, s32* pRes);
s32 PS4_SYSV_ABI sceKernelLoadStartModuleForSysmodule(const char* moduleFileName, u64 args,
                                                      const void* argp, u32 flags, const void* pOpt,
                                                      s32* pRes);

s32 PS4_SYSV_ABI sceKernelGetModuleInfoForUnwind(VAddr addr, s32 flags,
                                                 OrbisModuleInfoForUnwind* info);

s32 PS4_SYSV_ABI sceKernelStopUnloadModule(s32 handle, u64 args, const void* argp, u32 flags,
                                           const void* pOpt, s32* pRes);

s32 PS4_SYSV_ABI exit(s32 status);
s32 PS4_SYSV_ABI posix_getppid();
s32 PS4_SYSV_ABI posix_waitpid(s32 pid, s32* status, s32 options);
s32 PS4_SYSV_ABI posix_wait(s32* status);
s32 PS4_SYSV_ABI posix_wait3(s32* status, s32 options, void* rusage);
s32 PS4_SYSV_ABI posix_wait4(s32 pid, s32* status, s32 options, void* rusage);
s32 PS4_SYSV_ABI posix_execve(const char* path, char* const argv[], char* const envp[]);
s32 PS4_SYSV_ABI posix_execv(const char* path, char* const argv[]);
s32 PS4_SYSV_ABI posix_execvp(const char* file, char* const argv[]);
s32 PS4_SYSV_ABI posix_rfork_thread(s32 flags, void* stack, s32 PS4_SYSV_ABI (*func)(void*),
                                    void* arg);
s32 PS4_SYSV_ABI posix_kill(s32 pid, s32 sig);
u32 PS4_SYSV_ABI posix_getuid();
u32 PS4_SYSV_ABI posix_geteuid();
u32 PS4_SYSV_ABI posix_getgid();
u32 PS4_SYSV_ABI posix_getegid();
s32 PS4_SYSV_ABI posix_setuid(u32 uid);
s32 PS4_SYSV_ABI posix_seteuid(u32 euid);
s32 PS4_SYSV_ABI posix_setreuid(u32 ruid, u32 euid);
s32 PS4_SYSV_ABI posix_setegid(u32 egid);
s32 PS4_SYSV_ABI posix_setregid(u32 rgid, u32 egid);
s32 PS4_SYSV_ABI posix_getgroups(u32 gidsetsize, u32* gidset);
s32 PS4_SYSV_ABI posix_setgroups(s32 gidsetsize, const u32* gidset);
const char* PS4_SYSV_ABI posix_getlogin();
s32 PS4_SYSV_ABI posix_getlogin_r(char* namebuf, s32 namelen);
s32 PS4_SYSV_ABI posix_setlogin(const char* namebuf);
s32 PS4_SYSV_ABI posix_setpgid(s32 pid, s32 pgid);
s32 PS4_SYSV_ABI posix_getsid(s32 pid);
s32 PS4_SYSV_ABI posix_getpriority(s32 which, s32 who);
s32 PS4_SYSV_ABI posix_setpriority(s32 which, s32 who, s32 prio);
s32 PS4_SYSV_ABI sceKernelSetProcessName(const char* name);
s32 PS4_SYSV_ABI sceKernelGetProcessName(s32 pid, char* name);

s32 SpawnGuestProcess(const std::string& guest_path, const std::vector<std::string>& args,
                      s32 app_id, s32 process_type, bool is_primary_process, s32* out_pid,
                      std::string_view sandbox_root = {});
void OnProcessExit(s32 pid);
void FinalizeExitedChildProcess(Core::Proc& proc);
void TerminateChildProcess(Core::Proc& proc, s32 exit_code, s32 term_sig = 0);

[[noreturn]] void HleProcessEntry(VAddr stack_base);
void RegisterProcess(HleModuleDefinition& module);

} // namespace Libraries::Kernel
