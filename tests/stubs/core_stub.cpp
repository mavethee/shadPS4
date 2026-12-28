// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/kernel/process.h"
#include "emulator.h"

namespace Core {

Emulator::Emulator() {}
Emulator::~Emulator() {}
void Emulator::Shutdown() {}

VAddr LookupProcessHleImportOverride(const VAddr*) noexcept {
    return 0;
}

} // namespace Core
