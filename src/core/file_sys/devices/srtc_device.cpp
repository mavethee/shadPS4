// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include "common/logging/log.h"
#include "core/file_sys/devices/srtc_device.h"
#include "core/libraries/kernel/orbis_error.h"

namespace Core::Devices {

std::shared_ptr<BaseDevice> SrtcDevice::Create(u32, const char*, s32, u16) {
    return std::make_shared<SrtcDevice>();
}

s32 SrtcDevice::ioctl(u32 cmd, void* args) {
    if (args == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    auto* req = static_cast<TimeArgs*>(args);
    switch (cmd) {
    case GetRawTime:
    case GetTime:
    case GetTimeAlt0:
    case GetTimeAlt1:
    case GetTimeAlt2:
    case GetTimeAlt3: {
        // Guest VSH adds microseconds from 0001-01-01 to 2012-01-01T00:00:00Z.
        constexpr u64 UnixEpoch2012Sec = 1325376000ULL;
        const auto now_sec =
            static_cast<u64>(std::chrono::duration_cast<std::chrono::seconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count());
        req->value = now_sec >= UnixEpoch2012Sec ? now_sec - UnixEpoch2012Sec : 0;
        req->status = 0;
        req->result = ORBIS_OK;
        return ORBIS_OK;
    }
    case SetTime:
    case AdjustTime:
        req->status = 0;
        req->result = ORBIS_OK;
        return ORBIS_OK;
    default:
        LOG_WARNING(Kernel_Fs, "Unhandled /dev/srtc ioctl cmd={:#x}", cmd);
        return ORBIS_KERNEL_ERROR_ENOTTY;
    }
}

} // namespace Core::Devices
