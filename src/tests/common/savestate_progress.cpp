// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "common/savestate/progress.h"

using Common::SaveState::Progress;

TEST_CASE("Progress moves through the steps and the pieces of a pass", "[savestate]") {
    Progress progress;
    progress.Step(10);
    CHECK(progress.Percent() == 0);
    progress.Step(90);
    CHECK(progress.Percent() == 10);
    progress.Pieces(4);
    progress.PieceDone();
    CHECK(progress.Percent() == 30);
    progress.PieceDone();
    progress.PieceDone();
    progress.PieceDone();
    CHECK(progress.Percent() == 90);
    // A second pass in the same step does not move it back.
    progress.Pieces(2);
    progress.PieceDone();
    CHECK(progress.Percent() == 90);
    progress.Step(100);
    CHECK(progress.Percent() == 90);
    progress.Done();
    CHECK(progress.Percent() == 100);
}
