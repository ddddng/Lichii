// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <optional>
#include <vector>
#include "common/common_types.h"

namespace FrontendCommon {

enum ModInstallResult {
    Cancelled,
    Failed,
    Success,
};

std::vector<std::filesystem::path> GetModFolder(const std::string& root);

/// Copies the mod in `path` to the game's mod folder. A mod of the same name is replaced once the
/// copy is complete, and stays installed if anything fails.
ModInstallResult InstallMod(const std::filesystem::path &path, const u64 program_id, const bool copy = true);
}
