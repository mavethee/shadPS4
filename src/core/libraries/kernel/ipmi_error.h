// SPDX-FileCopyrightText: Copyright 2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

constexpr s32 ORBIS_IPMIMGR_ERROR_ERROR = static_cast<s32>(0x800e0000U);
constexpr s32 ORBIS_IPMIMGR_ERROR_ILLEGAL_SIZE = static_cast<s32>(0x800e0001U);
constexpr s32 ORBIS_IPMIMGR_ERROR_COPYIN = static_cast<s32>(0x800e0020U);
constexpr s32 ORBIS_IPMIMGR_ERROR_COPYOUT = static_cast<s32>(0x800e0021U);
constexpr s32 ORBIS_IPMIMGR_ERROR_REGISTER_HANDLER = static_cast<s32>(0x800e0040U);
