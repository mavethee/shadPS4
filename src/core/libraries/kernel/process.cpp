// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/cpu_patches.h"
#include "core/emulator_settings.h"
#include "core/file_format/psf.h"
#include "core/file_sys/devices/dipsw_device.h"
#include "core/file_sys/fs.h"
#include "core/libraries/app_content/app_content.h"
#include "core/libraries/audio/audioout.h"
#include "core/libraries/kernel/equeue.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/ipmi.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/libraries/libs.h"
#include "core/libraries/pad/pad.h"
#include "core/libraries/videoout/video_out.h"
#include "core/memory/dynlib.h"
#include "core/memory/kern_dynlib.h"
#include "core/memory/kernel.h"
#include "core/memory/self.h"

namespace Libraries::Kernel {

static std::atomic<s32> g_neo_mode{-1};
static std::atomic<s32> g_application_focus_app_id{0};
static std::atomic<s32> g_controller_focus_app_id{0};
static std::mutex g_metadata_mutex;
static std::optional<s32> g_active_metadata_app_id;
static Common::ElfInfo::MetadataSnapshot g_vsh_elf_snapshot{};
static PSF g_vsh_psf_snapshot{};
static std::mutex g_title_updater_mutex;
static std::function<void()> g_title_updater;

static void NotifyWindowTitleChanged() {
    std::function<void()> cb;
    {
        std::scoped_lock lk{g_title_updater_mutex};
        cb = g_title_updater;
    }
    if (cb) {
        cb();
    }
}

static s32 FindFallbackFocusAppId(s32 excluding_app_id) {
    s32 fallback = 0;
    for (const auto& proc : Core::ListProcs()) {
        if (!proc || proc->exited || proc->app_id == excluding_app_id) {
            continue;
        }
        if (proc->process_name.find("SceShellUI") != std::string::npos) {
            return proc->app_id;
        }
        if (fallback == 0 && proc->pid != Core::PrimaryProc().pid) {
            fallback = proc->app_id;
        }
    }
    return fallback;
}

static void LoadChildProcessMetadata(Core::Proc& child, const std::string& guest_path) {
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    std::vector<std::string> candidates;
    if (!child.sandbox_root.empty()) {
        candidates.push_back(child.sandbox_root + "/app0/sce_sys/param.sfo");
        candidates.push_back(child.sandbox_root + "/sce_sys/param.sfo");
    } else if (!guest_path.empty() && guest_path.front() == '/') {
        const auto pos = guest_path.rfind('/');
        if (pos != std::string::npos && pos > 0) {
            candidates.push_back(guest_path.substr(0, pos) + "/sce_sys/param.sfo");
        }
    }

    PSF psf;
    bool loaded_psf = false;
    std::string loaded_psf_dir;
    for (const auto& candidate : candidates) {
        if (auto handle = mnt->Open(candidate, false)) {
            if (psf.Open(handle)) {
                loaded_psf = true;
                const auto pos = candidate.rfind('/');
                if (pos != std::string::npos) {
                    loaded_psf_dir = candidate.substr(0, pos);
                }
                break;
            }
        }
    }
    if (!loaded_psf) {
        return;
    }

    std::string serial;
    if (const auto content_id = psf.GetString("CONTENT_ID");
        content_id.has_value() && content_id->size() >= 16) {
        serial = std::string(content_id->substr(7, 9));
    } else if (const auto title_id = psf.GetString("TITLE_ID")) {
        serial = std::string(*title_id);
    }
    if (!serial.empty()) {
        child.cusa_name = serial;
    }

    const u32 raw_fw = static_cast<u32>(psf.GetInteger("SYSTEM_VER").value_or(0x4700000));
    child.firmware_ver = raw_fw & 0xFFF00000;
    if (const auto raw_attrs = psf.GetInteger("ATTRIBUTE")) {
        child.psf_attributes.raw = static_cast<u32>(*raw_attrs);
    }
    child.has_psf_metadata = true;

    if (child.process_type != ORBIS_KERNEL_PROCESS_TYPE_BIG_APP) {
        return;
    }

    std::scoped_lock lk{g_metadata_mutex};
    if (!g_active_metadata_app_id.has_value()) {
        g_vsh_elf_snapshot = Common::ElfInfo::Instance().SaveMetadata();
        g_vsh_psf_snapshot = *Common::Singleton<PSF>::Instance();
    }
    g_active_metadata_app_id = child.app_id;
    *Common::Singleton<PSF>::Instance() = psf;

    auto meta = Common::ElfInfo::Instance().SaveMetadata();
    meta.initialized = true;
    if (!serial.empty()) {
        meta.game_serial = serial;
    }
    meta.title = std::string(psf.GetString("TITLE").value_or("Unknown title"));
    meta.app_ver = std::string(psf.GetString("APP_VER").value_or("Unknown version"));
    meta.firmware_ver = child.firmware_ver;
    meta.raw_firmware_ver = raw_fw;
    meta.sdk_ver = child.compiled_sdk_version != 0
                       ? child.compiled_sdk_version
                       : Common::ElfInfo::ParsePubtoolSdkVer(
                             psf.GetString("PUBTOOLINFO").value_or(""), raw_fw);
    meta.psf_attributes = child.psf_attributes;
    if (!loaded_psf_dir.empty()) {
        if (auto splash = mnt->ReadFile(loaded_psf_dir + "/pic1.png")) {
            meta.splash_data = std::move(*splash);
        }
        const auto app0_pos = loaded_psf_dir.rfind("/sce_sys");
        if (app0_pos != std::string::npos) {
            bool is_read_only = false;
            const auto host_app0 =
                mnt->GetHostPath(loaded_psf_dir.substr(0, app0_pos), &is_read_only);
            if (!host_app0.empty()) {
                meta.game_folder = host_app0;
            }
        }
    }
    Common::ElfInfo::Instance().RestoreMetadata(meta);
    g_neo_mode.store(-1, std::memory_order_relaxed);
    NotifyWindowTitleChanged();
}

s32 PS4_SYSV_ABI sceKernelIsInSandbox() {
    return 1;
}

s32 PS4_SYSV_ABI sceKernelHasNeoMode() {
    return EmulatorSettings.IsNeo();
}

s32 PS4_SYSV_ABI sceKernelIsAuthenticNeo() {
    return EmulatorSettings.IsNeo();
}

s32 PS4_SYSV_ABI sceKernelIsNeoMode() {
    if (g_neo_mode.load(std::memory_order_relaxed) == -1) {
        const auto* proc = Core::TryCurProc();
        const bool supports_neo =
            (proc != nullptr && proc->has_psf_metadata)
                ? proc->psf_attributes.support_neo_mode.Value() != 0
                : Common::ElfInfo::Instance().GetPSFAttributes().support_neo_mode.Value() != 0;
        g_neo_mode.store((EmulatorSettings.IsNeo() && supports_neo) ? 1 : 0,
                         std::memory_order_relaxed);
    }
    return g_neo_mode.load(std::memory_order_relaxed);
}

s32 PS4_SYSV_ABI sceKernelSwitchToNeoMode(u32 flags) {
    LOG_INFO(Lib_Kernel, "called with flags: {:#x}", flags);
    if (!EmulatorSettings.IsNeo()) {
        return ORBIS_KERNEL_ERROR_ENODEV;
    }
    g_neo_mode.store(1, std::memory_order_relaxed);
    Core::UpdateGuestTscMultiplier();
    return 0;
}

s32 PS4_SYSV_ABI sceKernelIsDevkit() {
    LOG_INFO(Lib_Kernel, "called, isDevkit: {}", EmulatorSettings.IsDevKit());
    return EmulatorSettings.IsDevKit();
}

s32 PS4_SYSV_ABI sceKernelIsProspero() {
    LOG_INFO(Lib_Kernel, "called: returning false");
    return 0;
}

s32 PS4_SYSV_ABI sceKernelIsCEX() {
    return !sceKernelIsDevkit();
}

s32 PS4_SYSV_ABI sceKernelGetMainSocId() {
    // These hardcoded values are based on hardware observations.
    // Different models of PS4/PS4 Pro likely return slightly different values.
    LOG_DEBUG(Lib_Kernel, "called");
    if (EmulatorSettings.IsNeo()) {
        return 0x740f30;
    }
    return 0x710f10;
}

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver) {
    if (!ver) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const auto* proc = Core::TryCurProc();
    const u32 sdk = proc != nullptr ? proc->compiled_sdk_version : 0;
    *ver = sdk != 0 ? static_cast<s32>(sdk) : Common::ElfInfo::Instance().CompiledSdkVer();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersionByPid(s32 pid, s32* ver) {
    const auto proc = Core::FindProc(pid);
    if (!proc) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    if (ver != nullptr) {
        const u32 sdk = proc->compiled_sdk_version;
        *ver = sdk != 0 ? static_cast<s32>(sdk) : Common::ElfInfo::Instance().CompiledSdkVer();
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersionByPath(const char* path, s32* ver) {
    if (ver == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (sceKernelIsInSandbox() == 1 && !EmulatorSettings.IsDevKit()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    if (path == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    auto& dl = Core::CurProc().p_dynlib;
    const s32 handle = dl.FindHandleByPath(path);
    if (handle >= 0) {
        if (const auto* module = dl.FindObjByHandle(handle)) {
            *ver = static_cast<s32>(module->sdk_version);
            return ORBIS_OK;
        }
    }
    return ORBIS_KERNEL_ERROR_ENOENT;
}

s32 PS4_SYSV_ABI sceKernelInternalMemoryGetModuleSegmentInfo(u64* seg_info) {
    if (seg_info != nullptr) {
        seg_info[0] = 0;
        seg_info[1] = 0;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetCpumode() {
    LOG_DEBUG(Lib_Kernel, "called");
    const auto* proc = Core::TryCurProc();
    const auto& attrs = (proc != nullptr && proc->has_psf_metadata)
                            ? proc->psf_attributes
                            : Common::ElfInfo::Instance().GetPSFAttributes();
    u32 is_cpu6 = attrs.six_cpu_mode.Value();
    u32 is_cpu7 = attrs.seven_cpu_mode.Value();
    if (is_cpu6 == 1 && is_cpu7 == 1) {
        return 2;
    }
    if (is_cpu7 == 1) {
        return 5;
    }
    return 0;
}

s32 PS4_SYSV_ABI sceKernelGetCurrentCpu() {
    LOG_DEBUG(Lib_Kernel, "called");
    return 0;
}

void* PS4_SYSV_ABI sceKernelGetProcParam() {
    return Core::CurProc().p_dynlib.GetProcParam();
}

static s32 LoadStartModuleChecked(const char* moduleFileName, u64 args, const void* argp, u32 flags,
                                  u32 allowed_flags, const void* pOpt, s32* pRes) {
    if (moduleFileName == nullptr || (flags & ~allowed_flags) != 0 || pOpt != nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    LOG_INFO(Lib_Kernel, "called filename = {}, args = {}, flags = {:#x}", moduleFileName, args,
             flags);

    if (std::filesystem::path(moduleFileName).filename() == "libSceComposite.sprx" &&
        Libraries::IsCompositeHleEnabled()) {
        if (pRes != nullptr) {
            *pRes = ORBIS_OK;
        }
        return Core::CurProc().next_sysmodule_stub_handle++;
    }

    s32 err = ORBIS_OK;
    const s32 handle = Core::CurProc().p_dynlib.LoadStartModule(moduleFileName, args, argp, pRes,
                                                                &err, false, flags);
    return handle != -1 ? handle : err;
}

s32 PS4_SYSV_ABI sceKernelLoadStartModule(const char* moduleFileName, u64 args, const void* argp,
                                          u32 flags, const void* pOpt, s32* pRes) {
    return LoadStartModuleChecked(moduleFileName, args, argp, flags, 0, pOpt, pRes);
}

s32 PS4_SYSV_ABI sceKernelLoadStartModuleInternalForMono(const char* moduleFileName, u64 args,
                                                         const void* argp, u32 flags,
                                                         const void* pOpt, s32* pRes) {
    // Mono passes 0x20000 when loading ahead-of-time compiled .dll.sprx images.
    return LoadStartModuleChecked(moduleFileName, args, argp, flags, 0x20000, pOpt, pRes);
}

s32 PS4_SYSV_ABI sceKernelStopUnloadModule(s32 handle, u64 args, const void* argp, u32 flags,
                                           const void* pOpt, s32* pRes) {
    if (handle == 0 || flags != 0 || pOpt != nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return Core::CurProc().p_dynlib.StopUnloadModule(handle, args, argp, pRes);
}

s32 PS4_SYSV_ABI sceKernelDlsym(s32 handle, const char* symbol, void** addrp) {
    return Core::SysDynlibDlsym(Core::CurProc(), handle, symbol, addrp);
}

s32 PS4_SYSV_ABI sceKernelGetModuleInfoForUnwind(VAddr addr, s32 flags,
                                                 OrbisModuleInfoForUnwind* info) {
    if (flags != 1 && flags != 2) {
        if (info != nullptr) {
            std::memset(info, 0, sizeof(OrbisModuleInfoForUnwind));
        }
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (!info) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (info->st_size < sizeof(OrbisModuleInfoForUnwind)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    LOG_INFO(Lib_Kernel, "called addr = {:#x}, flags = {:#x}", addr, flags);
    auto* module = Core::CurProc().p_dynlib.GetLibByAddr(addr, flags);
    if (!module) {
        std::memset(info, 0, sizeof(OrbisModuleInfoForUnwind));
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    const auto mod_info = module->GetModuleInfoEx();

    std::memset(info, 0, sizeof(OrbisModuleInfoForUnwind));
    info->name = mod_info.name;
    info->eh_frame_hdr_addr = mod_info.eh_frame_hdr_addr;
    info->eh_frame_addr = mod_info.eh_frame_addr;
    info->eh_frame_size = mod_info.eh_frame_size;
    info->seg0_addr = mod_info.segments[0].address;
    info->seg0_size = mod_info.segments[0].size;
    return ORBIS_OK;
}

static Core::OrbisKernelModuleInfo MakeSyntheticLibKernelInfo() {
    Core::OrbisKernelModuleInfo info{};
    constexpr std::string_view kName = "libkernel.sprx";
    std::memcpy(info.name.data(), kName.data(), kName.size());
    info.num_segments = 2;
    return info;
}

static Core::OrbisKernelModuleInfoEx MakeSyntheticLibKernelInfoEx() {
    Core::OrbisKernelModuleInfoEx info{};
    constexpr std::string_view kName = "libkernel.sprx";
    std::memcpy(info.name.data(), kName.data(), kName.size());
    info.id = Core::DynlibsInfo::LibKernelHandle;
    info.segment_count = 2;
    info.ref_count = 1;
    return info;
}

s32 PS4_SYSV_ABI sceKernelGetModuleInfoFromAddr(VAddr addr, s32 flags,
                                                Core::OrbisKernelModuleInfoEx* info) {
    if (info == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (flags != 1 && flags != 2) {
        std::memset(info, 0, sizeof(Core::OrbisKernelModuleInfoEx));
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    LOG_DEBUG(Lib_Kernel,
              "called addr = {:#x}, flags = {:#x}, caller = {:p}, info = {:p}, st_size = {:#x}",
              addr, flags, reinterpret_cast<void*>(Core::g_guest_caller_address),
              static_cast<void*>(info), info->st_size);
    auto& dl = Core::CurProc().p_dynlib;
    auto* module = dl.GetLibByAddr(addr, flags);
    if (!module) {
        if (flags == 1) {
            for (const auto& rec : dl.hle_symbols.GetSymbols()) {
                if (rec.virtual_address == addr &&
                    (rec.symbol.module == "libkernel" || rec.symbol.library == "libkernel")) {
                    *info = MakeSyntheticLibKernelInfoEx();
                    return ORBIS_OK;
                }
            }
        }
        std::memset(info, 0, sizeof(Core::OrbisKernelModuleInfoEx));
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    *info = module->GetModuleInfoEx();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetModuleInfo(s32 handle, Core::OrbisKernelModuleInfo* info) {
    if (info == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (info->st_size != sizeof(Core::OrbisKernelModuleInfo)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (handle == Core::DynlibsInfo::LibKernelHandle) {
        *info = MakeSyntheticLibKernelInfo();
        return ORBIS_OK;
    }

    auto* module = Core::CurProc().p_dynlib.FindObjByHandle(handle);
    if (module == nullptr) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    *info = module->GetModuleInfo();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetModuleInfo2(s32 handle, Core::OrbisKernelModuleInfo* info) {
    if (info == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (info->st_size != sizeof(Core::OrbisKernelModuleInfo)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (handle == Core::DynlibsInfo::LibKernelHandle) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }

    auto* module = Core::CurProc().p_dynlib.FindObjByHandle(handle);
    if (module == nullptr) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    if (module->IsSystemLib()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    *info = module->GetModuleInfo();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetModuleInfoInternal(s32 handle, Core::OrbisKernelModuleInfoEx* info) {
    if (info == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (info->st_size != sizeof(Core::OrbisKernelModuleInfoEx)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (handle == Core::DynlibsInfo::LibKernelHandle) {
        *info = MakeSyntheticLibKernelInfoEx();
        return ORBIS_OK;
    }

    auto* module = Core::CurProc().p_dynlib.FindObjByHandle(handle);
    if (module == nullptr) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    *info = module->GetModuleInfoEx();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetModuleList2(s32* handles, u64 num_array, u64* out_count) {
    if (out_count == nullptr || (handles == nullptr && num_array > 0)) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    auto& dl = Core::CurProc().p_dynlib;
    std::shared_lock lk{dl.sx_bind};
    std::vector<s32> matched;
    for (const auto& module : dl.objects) {
        if (!module.IsSystemLib()) {
            matched.push_back(module.id);
        }
    }

    if (matched.size() > num_array) {
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    for (size_t i = 0; i < matched.size(); ++i) {
        handles[i] = matched[i];
    }
    *out_count = matched.size();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetModuleListInternal(s32* handles, u64 num_array, u64* out_count) {
    if (out_count == nullptr || (handles == nullptr && num_array > 0)) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    auto& dl = Core::CurProc().p_dynlib;
    std::shared_lock lk{dl.sx_bind};
    std::vector<s32> matched;
    matched.reserve(dl.obj_count + 1);
    size_t idx = 0;
    for (const auto& module : dl.objects) {
        matched.push_back(module.id);
        if (idx++ == 0) {
            matched.push_back(Core::DynlibsInfo::LibKernelHandle);
        }
    }

    if (matched.size() > num_array) {
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    for (size_t i = 0; i < matched.size(); ++i) {
        handles[i] = matched[i];
    }
    *out_count = matched.size();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetModuleList(s32* handles, u64 num_array, u64* out_count) {
    s32 sdk_ver = 0;
    if (sceKernelGetCompiledSdkVersion(&sdk_ver) == ORBIS_OK &&
        sdk_ver >= static_cast<s32>(Common::ElfInfo::FW_500)) {
        return sceKernelGetModuleList2(handles, num_array, out_count);
    }
    return sceKernelGetModuleListInternal(handles, num_array, out_count);
}

s32 PS4_SYSV_ABI sceKernelIsModuleLoaded(const char* name) {
    if (name == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    return Core::CurProc().p_dynlib.FindByGuestOrBaseName(name) != -1 ? ORBIS_OK
                                                                      : ORBIS_KERNEL_ERROR_ESRCH;
}

s32 PS4_SYSV_ABI sceKernelGetExecutableModuleHandle() {
    return 0;
}

u32 PS4_SYSV_ABI posix_getuid() {
    return 1;
}

namespace {

bool GuestExecutableExists(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    std::error_code ec;
    if (path.front() == '/') {
        return (mnt->Exists(path) && !mnt->IsDirectory(path)) ||
               std::filesystem::is_regular_file(path, ec);
    }
    return std::filesystem::is_regular_file(path, ec);
}

std::vector<std::string> CollectExecArgv(const std::string& fallback_arg0, char* const argv[]) {
    std::vector<std::string> args;
    if (argv != nullptr) {
        for (int i = 0; i < 64 && argv[i] != nullptr; ++i) {
            args.emplace_back(argv[i]);
        }
    }
    if (args.empty() && !fallback_arg0.empty()) {
        args.push_back(fallback_arg0);
    }
    return args;
}

struct RforkTrampolineArgs {
    s32 child_pid;
    s32 PS4_SYSV_ABI (*func)(void*);
    void* arg;
};

void* PS4_SYSV_ABI RforkTrampoline(void* raw) {
    auto* ctx = static_cast<RforkTrampolineArgs*>(raw);
    const s32 child_pid = ctx->child_pid;
    auto* func = ctx->func;
    void* arg = ctx->arg;
    delete ctx;

    const s32 status = func(arg);
    Core::MarkProcExited(child_pid, status);
    const auto proc = Core::FindProc(child_pid);
    OnProcessExit(child_pid, proc ? proc->app_id : 0);
    return nullptr;
}

s32 RunExecInProcess(const std::string& resolved_path, const std::vector<std::string>& args) {
    if (!GuestExecutableExists(resolved_path)) {
        SetPosixErrno(POSIX_ENOENT);
        return -1;
    }
    auto& cur = Core::CurProc();
    if (cur.pid == Core::PrimaryProc().pid || cur.p_dynlib.libprogram != nullptr) {
        LOG_WARNING(Lib_Kernel, "execve({}, pid={}) on running image unsupported", resolved_path,
                    cur.pid);
        SetPosixErrno(POSIX_ENOSYS);
        return -1;
    }
    cur.process_name = std::filesystem::path(resolved_path).filename().string();
    cur.p_dynlib.hle_symbols = Core::PrimaryProc().p_dynlib.hle_symbols;
    if (cur.p_dynlib.ProcInitializeStep1(resolved_path) != 0 ||
        cur.p_dynlib.ProcInitializeStep2() != 0) {
        SetPosixErrno(POSIX_ENOEXEC);
        return -1;
    }
    Core::ExecSelfImgact(cur, args);
    posix_pthread_exit(nullptr);
    return 0;
}

} // namespace

s32 SpawnGuestProcess(const std::string& guest_path, const std::vector<std::string>& args,
                      s32 app_id, s32 process_type, s32* out_pid, std::string_view sandbox_root) {
    std::string normalized_sandbox{sandbox_root};
    while (normalized_sandbox.size() > 1 && normalized_sandbox.ends_with('/')) {
        normalized_sandbox.pop_back();
    }
    const std::string check_path =
        (!normalized_sandbox.empty() && !guest_path.empty() && guest_path.front() == '/')
            ? (normalized_sandbox + guest_path)
            : guest_path;
    if (!GuestExecutableExists(check_path)) {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    auto& parent = Core::CurProc();
    const s32 resolved_app_id = app_id != 0 ? app_id : parent.app_id;
    std::string proc_name = std::filesystem::path(guest_path).filename().string();
    auto child = Core::CreateProc(parent.pid, resolved_app_id, process_type, std::move(proc_name));
    child->p_dynlib.is_system_proc = (process_type == ORBIS_KERNEL_PROCESS_TYPE_SYSTEM);
    child->p_dynlib.hle_symbols = Core::PrimaryProc().p_dynlib.hle_symbols;
    child->cusa_name =
        parent.cusa_name.empty() ? Common::ElfInfo::Instance().GameSerial() : parent.cusa_name;
    constexpr std::string_view sandbox_prefix = "/mnt/sandbox/";
    if (normalized_sandbox.starts_with(sandbox_prefix)) {
        const std::string_view leaf =
            std::string_view{normalized_sandbox}.substr(sandbox_prefix.size());
        const size_t sep = leaf.find('_');
        if (sep == 9) {
            child->cusa_name = std::string{leaf.substr(0, sep)};
        }
    }
    child->sandbox_root = std::move(normalized_sandbox);

    {
        Core::ScopedCurProc proc_scope{child.get()};
        if (child->p_dynlib.ProcInitializeStep1(guest_path) != 0 ||
            child->p_dynlib.ProcInitializeStep2() != 0) {
            Core::MarkProcExited(child->pid, -1);
            FinalizeExitedChildProcess(*child);
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
    }

    const auto* proc_param = child->p_dynlib.GetProcParam();
    if (proc_param != nullptr && proc_param->sdk_version != 0) {
        child->compiled_sdk_version = static_cast<u32>(proc_param->sdk_version);
    } else {
        child->compiled_sdk_version = parent.compiled_sdk_version;
    }
    LoadChildProcessMetadata(*child, guest_path);

    std::vector<std::string> launch_args = args;
    if (launch_args.empty()) {
        launch_args.push_back(guest_path);
    }
    Core::ExecSelfImgact(*child, launch_args);
    if (out_pid != nullptr) {
        *out_pid = child->pid;
    }
    return ORBIS_OK;
}

void SetApplicationFocusAppId(s32 app_id) {
    g_application_focus_app_id.store(app_id, std::memory_order_relaxed);
    NotifyWindowTitleChanged();
}

s32 GetApplicationFocusAppId() {
    return g_application_focus_app_id.load(std::memory_order_relaxed);
}

void SetControllerFocusAppId(s32 app_id) {
    g_controller_focus_app_id.store(app_id, std::memory_order_relaxed);
}

s32 GetControllerFocusAppId() {
    return g_controller_focus_app_id.load(std::memory_order_relaxed);
}

s32 PS4_SYSV_ABI sceApplicationSetApplicationFocus(s32 app_id) {
    LOG_INFO(Lib_Kernel, "called, app_id = {:#x}", app_id);
    SetApplicationFocusAppId(app_id);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceApplicationSetControllerFocus(s32 app_id) {
    LOG_INFO(Lib_Kernel, "called, app_id = {:#x}", app_id);
    SetControllerFocusAppId(app_id);
    return ORBIS_OK;
}

void SetApplicationNeoMode(bool enabled) {
    g_neo_mode.store(enabled ? 1 : 0, std::memory_order_relaxed);
    Core::UpdateGuestTscMultiplier();
}

void RegisterWindowTitleUpdater(std::function<void()> callback) {
    std::scoped_lock lk{g_title_updater_mutex};
    g_title_updater = std::move(callback);
}

void OnProcessExit(s32 pid, s32 app_id) {
    CleanupProcessIpmi(pid);
    Libraries::VideoOut::CleanupProcessVideoOut(pid);
    Libraries::Pad::CleanupProcessPad(pid);
    Libraries::AudioOut::CleanupProcessAudioOut(pid);
    Libraries::AppContent::CleanupProcessAppContent(pid);
    CleanupProcessEqueues(pid);
    WakeProcessSemaphores(pid);
    WakeProcessEventFlags(pid);
    if (app_id == 0) {
        return;
    }
    for (const auto& proc : Core::ListProcs()) {
        if (proc && !proc->exited && proc->pid != pid && proc->app_id == app_id) {
            return;
        }
    }
    const s32 fallback = FindFallbackFocusAppId(app_id);
    if (g_application_focus_app_id.load(std::memory_order_relaxed) == app_id) {
        g_application_focus_app_id.store(fallback, std::memory_order_relaxed);
    }
    if (g_controller_focus_app_id.load(std::memory_order_relaxed) == app_id) {
        g_controller_focus_app_id.store(fallback, std::memory_order_relaxed);
    }
    bool metadata_restored = false;
    {
        std::scoped_lock lk{g_metadata_mutex};
        if (g_active_metadata_app_id == app_id) {
            Common::ElfInfo::Instance().RestoreMetadata(g_vsh_elf_snapshot);
            *Common::Singleton<PSF>::Instance() = g_vsh_psf_snapshot;
            g_active_metadata_app_id.reset();
            g_neo_mode.store(-1, std::memory_order_relaxed);
            Core::UpdateGuestTscMultiplier();
            metadata_restored = true;
        }
    }
    if (metadata_restored || fallback != 0) {
        NotifyWindowTitleChanged();
    }
}

void FinalizeExitedChildProcess(Core::Proc& proc) {
    if (proc.pid == Core::PrimaryProc().pid ||
        proc.resources_cleaned.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    proc.p_dynlib.SetSkipGuestHeapFree(true);
    ThrState::Instance()->CollectForProcess(&proc);
    CleanupProcessSemaphores(proc.pid);
    CleanupProcessEventFlags(proc.pid);
    CleanupProcessFiles(proc.pid);
    proc.p_dynlib.StopUnloadAll();
    Core::Memory::Instance()->ReleaseProcessMemory(proc.pid);
}

void TerminateChildProcess(Core::Proc& proc, s32 exit_code) {
    if (proc.pid == Core::PrimaryProc().pid) {
        return;
    }
    proc.terminating.store(true, std::memory_order_release);
    Core::MarkProcExited(proc.pid, exit_code);
    OnProcessExit(proc.pid, proc.app_id);
    const bool self_exit = g_curhostthread != nullptr && g_curhostthread->owner_proc == &proc;
    TerminateProcessThreads(proc, self_exit);
    if (!self_exit) {
        FinalizeExitedChildProcess(proc);
    }
}

s32 PS4_SYSV_ABI exit(s32 status) {
    auto& proc = Core::CurProc();
    if (proc.pid == Core::PrimaryProc().pid) {
        UNREACHABLE_MSG("Exiting with status code {}", status);
    }
    TerminateChildProcess(proc, status);
    posix_pthread_exit(reinterpret_cast<void*>(static_cast<intptr_t>(status)));
    return 0;
}

s32 PS4_SYSV_ABI posix_waitpid(s32 pid, s32* status, s32 options) {
    const s32 rc = Core::ReapChildProc(Core::CurProc().pid, pid, options, status);
    if (rc < 0) {
        SetPosixErrno(POSIX_ECHILD);
        return -1;
    }
    return rc;
}

s32 PS4_SYSV_ABI posix_wait(s32* status) {
    return posix_waitpid(-1, status, 0);
}

s32 PS4_SYSV_ABI posix_execve(const char* path, char* const argv[], char* const envp[]) {
    if (path == nullptr) {
        SetPosixErrno(POSIX_EFAULT);
        return -1;
    }
    const std::string target{path};
    return RunExecInProcess(target, CollectExecArgv(target, argv));
}

s32 PS4_SYSV_ABI posix_execv(const char* path, char* const argv[]) {
    return posix_execve(path, argv, nullptr);
}

s32 PS4_SYSV_ABI posix_execvp(const char* file, char* const argv[]) {
    if (file == nullptr) {
        SetPosixErrno(POSIX_EFAULT);
        return -1;
    }
    std::string target{file};
    if (!target.contains('/') && !GuestExecutableExists(target)) {
        const std::string app_candidate = fmt::format("/app0/{}", target);
        if (GuestExecutableExists(app_candidate)) {
            target = app_candidate;
        }
    }
    return RunExecInProcess(target, CollectExecArgv(file, argv));
}

s32 PS4_SYSV_ABI posix_rfork_thread(s32 flags, void* stack, s32 PS4_SYSV_ABI (*func)(void*),
                                    void* arg) {
    if (func == nullptr) {
        SetPosixErrno(POSIX_EINVAL);
        return -1;
    }
    auto& parent = Core::CurProc();
    auto child =
        Core::CreateProc(parent.pid, parent.app_id, parent.process_type, parent.process_name);
    child->cusa_name = parent.cusa_name;
    child->compiled_sdk_version = parent.compiled_sdk_version;

    auto* trampoline_args = new RforkTrampolineArgs{child->pid, func, arg};
    PthreadAttrT attr{};
    posix_pthread_attr_init(&attr);
    posix_pthread_attr_setdetachstate(&attr, 1);

    PthreadT thread{};
    s32 err = 0;
    {
        Core::ScopedCurProc proc_scope{child.get()};
        const std::string thr_name = fmt::format("rfork{}", child->pid);
        err = posix_pthread_create_name_np(&thread, &attr, RforkTrampoline, trampoline_args,
                                           thr_name.c_str());
    }
    posix_pthread_attr_destroy(&attr);
    if (err != 0) {
        delete trampoline_args;
        Core::MarkProcExited(child->pid, -1);
        SetPosixErrno(err);
        return -1;
    }
    return child->pid;
}

constexpr s32 ORBIS_KERNEL_ERROR_MDBG_UNAVAILABLE = static_cast<s32>(0x8001ffff);

s32 PS4_SYSV_ABI sceKernelSetProcessName(const char* name) {
    if (name == nullptr) {
        return ORBIS_OK;
    }
    if (std::strlen(name) >= 32) {
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }
    Core::CurProc().process_name = name;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetProcessName(s32 pid, char* name) {
    if (pid >= 100000) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    if (name == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const auto proc =
        (pid == -1 || pid == 0) ? Core::FindProc(Core::CurProc().pid) : Core::FindProc(pid);
    if (!proc) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    const size_t len = std::min<size_t>(proc->process_name.size(), 31);
    std::memcpy(name, proc->process_name.data(), len);
    name[len] = '\0';
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetThreadName(u32 tid, char* name) {
    return ORBIS_KERNEL_ERROR_ESRCH;
}

s32 PS4_SYSV_ABI sceKernelSetProcessProperty(const char* prop_name, u64 prop_data, size_t prop_size,
                                             u64 unk1, u64 unk2) {
    if (prop_name == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    // Retail mdbg_service rejects process property updates with 0x8001ffff.
    return ORBIS_KERNEL_ERROR_MDBG_UNAVAILABLE;
}

s32 PS4_SYSV_ABI sceKernelSetProcessPropertyString(const char* prop_name, const char* prop_value) {
    if (prop_name == nullptr || prop_value == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return ORBIS_KERNEL_ERROR_MDBG_UNAVAILABLE;
}

struct OrbisKernelResourceLimit {
    u32 type;
    u32 flags;
    u64 limit;
    u64 reserved;
};
static_assert(sizeof(OrbisKernelResourceLimit) == 0x18);

s32 PS4_SYSV_ABI sceKernelGetResourceLimit(s32 process_type, OrbisKernelResourceLimit* out_limits,
                                           s32* in_out_count) {
    if (out_limits == nullptr || in_out_count == nullptr || *in_out_count <= 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    constexpr std::array<u32, 11> ResourceTypes = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    const s32 count = std::min<s32>(*in_out_count, static_cast<s32>(ResourceTypes.size()));
    for (s32 i = 0; i < count; ++i) {
        out_limits[i] = OrbisKernelResourceLimit{
            .type = ResourceTypes[static_cast<size_t>(i)],
            .flags = 0,
            .limit = 0x100000000ULL,
            .reserved = 0,
        };
    }
    *in_out_count = count;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelCreateBudget(s64* out_budget_id, const char* name, s32 process_type,
                                       u64 unk, s32 count, const OrbisKernelResourceLimit* limits) {
    if (out_budget_id == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    static std::atomic<s64> next_budget_id{1};
    *out_budget_id = next_budget_id.fetch_add(1, std::memory_order_relaxed);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetBudget(s64* out_budget_id) {
    if (out_budget_id == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    *out_budget_id = 0;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelDeleteBudget(s64 budget_id) {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelCheckDipsw(u32 index) {
    if (index > 0xffff) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return Core::Devices::DipswDevice::CheckBit(static_cast<u16>(index));
}

s32 PS4_SYSV_ABI sceKernelIsDevelopmentMode() {
    return Core::Devices::DipswDevice::CheckBit(0) > 0 ? 1 : 0;
}

s32 PS4_SYSV_ABI sceKernelIsAssistMode() {
    if (Core::Devices::DipswDevice::CheckBit(2) > 0) {
        return 1;
    }
    return Core::FileSys::ConsumeVirtualPkgVerifyAllowance() ? 1 : 0;
}

void RegisterProcess(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("8UVYwy0F2Hk", "libkernel", 1, "libkernel", sceKernelSetProcessName);
    LIB_FUNCTION("fUJRLEbJOuQ", "libkernel", 1, "libkernel", sceKernelGetProcessName);
    LIB_FUNCTION("4vkZwDJbMx0", "libkernel", 1, "libkernel", sceKernelGetThreadName);
    LIB_FUNCTION("-W4xI5aVI8w", "libkernel", 1, "libkernel", sceKernelSetProcessProperty);
    LIB_FUNCTION("-W4xI5aVI8w", "libkernel_psmkit", 1, "libkernel", sceKernelSetProcessProperty);
    LIB_FUNCTION("U5HG6wD4smU", "libkernel", 1, "libkernel", sceKernelSetProcessPropertyString);
    LIB_FUNCTION("S2-4Sh3qnm8", "libkernel", 1, "libkernel", sceKernelGetResourceLimit);
    LIB_FUNCTION("BVafm-M0GNw", "libkernel", 1, "libkernel", sceKernelCreateBudget);
    LIB_FUNCTION("OX9wtyjVAJY", "libkernel", 1, "libkernel", sceKernelGetBudget);
    LIB_FUNCTION("vs+KPSoE7AM", "libkernel", 1, "libkernel", sceKernelDeleteBudget);
    LIB_FUNCTION("xeu-pV8wkKs", "libkernel", 1, "libkernel", sceKernelIsInSandbox);
    LIB_FUNCTION("WB66evu8bsU", "libkernel", 1, "libkernel", sceKernelGetCompiledSdkVersion);
    LIB_FUNCTION("8BrtU9maWG4", "libkernel", 1, "libkernel", sceKernelGetCompiledSdkVersionByPid);
    LIB_FUNCTION("jgYD8N1DILg", "libkernel", 1, "libkernel", sceKernelGetCompiledSdkVersionByPath);
    LIB_FUNCTION("-YTW+qXc3CQ", "libkernel", 1, "libkernel",
                 sceKernelInternalMemoryGetModuleSegmentInfo);
    LIB_FUNCTION("WslcK1FQcGI", "libkernel", 1, "libkernel", sceKernelIsNeoMode);
    LIB_FUNCTION("rNRtm1uioyY", "libkernel", 1, "libkernel", sceKernelHasNeoMode);
    LIB_FUNCTION("cbn9Di01j0k", "libkernel", 1, "libkernel", sceKernelIsAuthenticNeo);
    LIB_FUNCTION("+DVcq4YF6Xg", "libkernel", 1, "libkernel", sceKernelSwitchToNeoMode);
    LIB_FUNCTION("QNjGUdj1HPM", "libkernel", 1, "libkernel", sceKernelIsDevkit);
    LIB_FUNCTION("mpxAdqW7dKY", "libkernel", 1, "libkernel", sceKernelIsProspero);
    LIB_FUNCTION("mpxAdqW7dKY", "libkernel_cpumode_platform", 1, "libkernel", sceKernelIsProspero);
    LIB_FUNCTION("8aCOCGoRkUI", "libkernel", 1, "libkernel", sceKernelIsCEX);
    LIB_FUNCTION("0vTn5IDMU9A", "libkernel", 1, "libkernel", sceKernelGetMainSocId);
    LIB_FUNCTION("VOx8NGmHXTs", "libkernel", 1, "libkernel", sceKernelGetCpumode);
    LIB_FUNCTION("g0VTBxfJyu0", "libkernel", 1, "libkernel", sceKernelGetCurrentCpu);
    LIB_FUNCTION("959qrazPIrg", "libkernel", 1, "libkernel", sceKernelGetProcParam);
    LIB_FUNCTION("wzvqT4UqKX8", "libkernel", 1, "libkernel", sceKernelLoadStartModule);
    LIB_FUNCTION("Y1nEpkCieOY", "libkernel", 1, "libkernel",
                 sceKernelLoadStartModuleInternalForMono);
    LIB_FUNCTION("QKd0qM58Qes", "libkernel", 1, "libkernel", sceKernelStopUnloadModule);
    LIB_FUNCTION("LwG8g3niqwA", "libkernel", 1, "libkernel", sceKernelDlsym);
    LIB_FUNCTION("RpQJJVKTiFM", "libkernel", 1, "libkernel", sceKernelGetModuleInfoForUnwind);
    LIB_FUNCTION("f7KBOafysXo", "libkernel", 1, "libkernel", sceKernelGetModuleInfoFromAddr);
    LIB_FUNCTION("f7KBOafysXo", "libkernel_psmkit", 1, "libkernel", sceKernelGetModuleInfoFromAddr);
    LIB_FUNCTION("kUpgrXIrz7Q", "libkernel", 1, "libkernel", sceKernelGetModuleInfo);
    LIB_FUNCTION("QgsKEUfkqMA", "libkernel_module_info", 1, "libkernel", sceKernelGetModuleInfo2);
    LIB_FUNCTION("HZO7xOos4xc", "libkernel", 1, "libkernel", sceKernelGetModuleInfoInternal);
    LIB_FUNCTION("IuxnUuXk6Bg", "libkernel", 1, "libkernel", sceKernelGetModuleList);
    LIB_FUNCTION("u+mlUkWpU3Y", "libkernel", 1, "libkernel", sceKernelGetModuleListInternal);
    LIB_FUNCTION("ZzzC3ZGVAkc", "libkernel_module_info", 1, "libkernel", sceKernelGetModuleList2);
    LIB_FUNCTION("21+rb7xOlJk", "libkernel_module_load_check", 1, "libkernel",
                 sceKernelIsModuleLoaded);
    LIB_FUNCTION("wJABa1X4+ec", "libkernel", 1, "libkernel", sceKernelGetExecutableModuleHandle);
    LIB_FUNCTION("wJABa1X4+ec", "libkernel_jvm", 1, "libkernel",
                 sceKernelGetExecutableModuleHandle);
    LIB_FUNCTION("kg4x8Prhfxw", "libkernel", 1, "libkernel", posix_getuid);
    LIB_FUNCTION("6Z83sYWFlA8", "libkernel", 1, "libkernel", exit);
    LIB_FUNCTION("dTnYqqLIQ6c", "libkernel", 1, "libkernel", posix_waitpid);
    LIB_FUNCTION("ldVb3lc75PE", "libkernel", 1, "libkernel", posix_wait);
    LIB_FUNCTION("kdguLiAheLI", "libkernel", 1, "libkernel", posix_execve);
    LIB_FUNCTION("-3nj+K1elI0", "libkernel", 1, "libkernel", posix_execve);
    LIB_FUNCTION("KaK52lYTBIs", "libkernel", 1, "libkernel", posix_execv);
    LIB_FUNCTION("0NJDcQ2B8vE", "libkernel", 1, "libkernel", posix_execvp);
    LIB_FUNCTION("bSDxEpGzmUE", "libkernel", 1, "libkernel", posix_rfork_thread);
    LIB_FUNCTION("JSNgID8Bupk", "libSceDipsw", 1, "libSceDipsw", sceKernelCheckDipsw);
    LIB_FUNCTION("UtO0OHMCgmI", "libSceDipsw", 1, "libSceDipsw", sceKernelIsDevelopmentMode);
    LIB_FUNCTION("PKg59uLpHNI", "libSceDipsw", 1, "libSceDipsw", sceKernelIsAssistMode);
    LIB_FUNCTION("S5pL+zLvJPI", "libSceSysCore", 1, "libSceSysCore",
                 sceApplicationSetApplicationFocus);
    LIB_FUNCTION("bn3xT3DX1o8", "libSceSysCore", 1, "libSceSysCore",
                 sceApplicationSetControllerFocus);
}

} // namespace Libraries::Kernel
