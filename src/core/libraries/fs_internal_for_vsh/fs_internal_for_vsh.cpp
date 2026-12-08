// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <filesystem>
#include <string_view>

#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/file_sys/devices/ext_storage_device.h"
#include "core/file_sys/fs.h"
#include "core/libraries/fs_internal_for_vsh/fs_internal_for_vsh.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/libs.h"

namespace Libraries::FsInternalForVsh {

namespace {

constexpr u32 IOCTL_DIOCGSECTORSIZE = 0x40046480;
constexpr u64 VIRTUAL_EXT_HDD_ID = 1;

} // namespace

s32 PS4_SYSV_ABI sceFsCheckFormat(s32 fd, void* buf, u64 buf_size, u32* out_format) {
    if (out_format == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (buf == nullptr || buf_size < 0x1000) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (file->m_guest_name == "/dev/es0.crypt") {
        // SceShellCore::checkFsFormat maps bits 0x3 to UFS (format type 3).
        *out_format = 1;
        return ORBIS_OK;
    }
    *out_format = 0;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsExternalStorageVerifyMetadata(const char* dev_path, s32 unit, u32 flags,
                                                    u64* out_id) {
    if (dev_path == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (unit != -1 && (flags & 1u) == 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (mnt->GetExternalStoragePaths().empty()) {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    const std::string_view path{dev_path};
    if (path != "/dev/da1" && path != "/dev/es0.crypt") {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    if ((flags & 1u) != 0) {
        Core::Devices::ExtStorageDevice::SetDecrypted(true);
    }
    if (out_id != nullptr) {
        *out_id = VIRTUAL_EXT_HDD_ID;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsExternalStorageGetRawDevice(const char* crypt_dev, char* out_raw,
                                                  u64 out_size) {
    if (crypt_dev == nullptr || out_raw == nullptr || out_size < 4) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const std::string_view dev{crypt_dev};
    if (dev != "es0.crypt" && dev != "/dev/es0.crypt") {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    std::memcpy(out_raw, "da1", 4);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsExternalStorageDeconfigure(const char* crypt_dev, s32 flags) {
    if (crypt_dev == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    Core::Devices::ExtStorageDevice::SetDecrypted(false);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsUfsCheckCleanFlag(const char* dev_path) {
    if (dev_path == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const std::string_view path{dev_path};
    if (path == "/dev/es0.crypt") {
        return 1;
    }
    return ORBIS_KERNEL_ERROR_ENOENT;
}

s32 PS4_SYSV_ABI sceFsGetDeviceSectorsize(s32 fd) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr || file->type != Core::FileSys::FileType::Device || !file->device) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    u32 sector_size = 0;
    const s32 ret = file->device->ioctl(IOCTL_DIOCGSECTORSIZE, &sector_size);
    if (ret < 0) {
        return ret;
    }
    if (sector_size == 0 || sector_size > 0x20000) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return static_cast<s32>(sector_size);
}

s64 PS4_SYSV_ABI sceFsDeviceAlignedPread(u64 sector_size, s32 fd, void* buf, u64 size, s64 offset) {
    if (sector_size == 0 || sector_size > 0x20000) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return Kernel::sceKernelPread(fd, buf, size, offset);
}

s64 PS4_SYSV_ABI sceFsDeviceAlignedPwrite(u64 sector_size, s32 fd, const void* buf, u64 size,
                                          s64 offset) {
    if (sector_size == 0 || sector_size > 0x20000) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return Kernel::sceKernelPwrite(fd, const_cast<void*>(buf), size, offset);
}

s32 PS4_SYSV_ABI sceFsInitMountGamePkgOpt(OrbisFsMountGamePkgOpt* opt) {
    if (opt == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    std::memset(opt, 0, sizeof(*opt));
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsMountGamePkg(const OrbisFsMountGamePkgOpt* opt, const char* mount_point,
                                   const void* eekpfs, u32 unk1, u32 unk2) {
    if (opt == nullptr || opt->pkg_path == nullptr || mount_point == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const auto pkg_path = Core::FileSys::MntPoints::SanitizeGuestPath(opt->pkg_path);
    const auto mp = Core::FileSys::MntPoints::SanitizeGuestPath(mount_point);
    if (!pkg_path || !mp || pkg_path->empty() || mp->empty()) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    std::string_view src_dir{*pkg_path};
    if (src_dir.ends_with("/app.pkg")) {
        src_dir.remove_suffix(8);
    } else if (src_dir.ends_with("/pfs_image.dat")) {
        src_dir.remove_suffix(14);
    } else {
        LOG_WARNING(Kernel_Fs, "sceFsMountGamePkg unsupported pkg_path='{}' -> '{}'", *pkg_path,
                    *mp);
        return ORBIS_KERNEL_ERROR_ENOENT;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const auto host_dir = mnt->GetHostPath(src_dir);
    std::error_code ec;
    if (host_dir.empty() || !std::filesystem::is_directory(host_dir, ec)) {
        LOG_ERROR(Kernel_Fs, "sceFsMountGamePkg source dir missing for '{}' -> '{}' (host='{}')",
                  *pkg_path, *mp, host_dir.string());
        return ORBIS_KERNEL_ERROR_ENOENT;
    }

    const auto mp_host = mnt->GetHostPath(*mp);
    if (!mp_host.empty()) {
        std::filesystem::create_directories(mp_host, ec);
    }

    mnt->Mount(host_dir, *mp, /*read_only=*/true);
    Core::FileSys::ClearVirtualPkgVerifyAllowance();
    LOG_INFO(Kernel_Fs, "sceFsMountGamePkg '{}' -> '{}' (host='{}', flags={:#x})", *pkg_path, *mp,
             host_dir.string(), opt->mount_flags);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsInitUmountGamePkgOpt(u32* opt) {
    if (opt == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    *opt = 1;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsUmountGamePkg(const u32* opt, const char* mount_point, u32 unk, u8 flag) {
    if (mount_point == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const auto mp = Core::FileSys::MntPoints::SanitizeGuestPath(mount_point);
    if (!mp || mp->empty()) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    mnt->UnmountSubtree(*mp);
    LOG_INFO(Kernel_Fs, "sceFsUmountGamePkg '{}'", *mp);
    return ORBIS_OK;
}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("OvTzQTvO2eA", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsCheckFormat);
    LIB_FUNCTION("y9cCHa8L64A", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsExternalStorageVerifyMetadata);
    LIB_FUNCTION("n-0NbCX8yFc", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsExternalStorageGetRawDevice);
    LIB_FUNCTION("gxvn6JGDhBw", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsExternalStorageDeconfigure);
    LIB_FUNCTION("fz18fmDwFBM", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsUfsCheckCleanFlag);
    LIB_FUNCTION("oOq3dgLo2N8", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsGetDeviceSectorsize);
    LIB_FUNCTION("1b2I4GGnkw4", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsDeviceAlignedPread);
    LIB_FUNCTION("l6aA787njwE", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsDeviceAlignedPwrite);
    LIB_FUNCTION("9MJD0zGyRgA", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsInitMountGamePkgOpt);
    LIB_FUNCTION("FtGP5aXKFQU", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsMountGamePkg);
    LIB_FUNCTION("Gp+41FTXklM", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsInitUmountGamePkgOpt);
    LIB_FUNCTION("UQTSykySQ40", "libSceFsInternalForVsh", 1, "libSceFsInternalForVsh",
                 sceFsUmountGamePkg);
}

} // namespace Libraries::FsInternalForVsh
