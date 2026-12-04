// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/nx2_frames_ahead.h"

namespace {
using Service::Nx2FramesAhead;
namespace Titles = Service::Nx2FramesAheadTitles;
constexpr int Unset = -1;
constexpr u64 OtherTitle = 0x0100000000010000ULL;
} // namespace

TEST_CASE("NX2 Fortune's Weave presents a frame ahead by default", "[core][nx2_frames_ahead]") {
    REQUIRE(Nx2FramesAhead(Unset, Titles::FireEmblemFortunesWeave) == 1);
}

TEST_CASE("NX2 frames-ahead defaults of the other titles are unchanged",
          "[core][nx2_frames_ahead]") {
    REQUIRE(Nx2FramesAhead(Unset, Titles::OcarinaOfTime) == 1);
    REQUIRE(Nx2FramesAhead(Unset, Titles::DonkeyKongBananza) == 0);
    REQUIRE(Nx2FramesAhead(Unset, Titles::SplatoonRaiders) == 0);
    // Every other title keeps the adaptive wait.
    REQUIRE(Nx2FramesAhead(Unset, OtherTitle) == -1);
    REQUIRE(Nx2FramesAhead(Unset, 0) == -1);
}

TEST_CASE("NX2 EDEN_NX2_FRAMES_AHEAD overrides every title", "[core][nx2_frames_ahead]") {
    for (const u64 title : {Titles::FireEmblemFortunesWeave, Titles::OcarinaOfTime,
                            Titles::DonkeyKongBananza, Titles::SplatoonRaiders, OtherTitle}) {
        REQUIRE(Nx2FramesAhead(0, title) == 0);
        REQUIRE(Nx2FramesAhead(1, title) == 1);
    }
}
