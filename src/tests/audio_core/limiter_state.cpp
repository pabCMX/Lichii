// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/renderer/command/command_buffer.h"
#include "audio_core/renderer/command/command_processing_time_estimator.h"
#include "audio_core/renderer/effect/effect_context.h"
#include "audio_core/renderer/memory/memory_pool_info.h"
#include "common/scope_exit.h"

TEST_CASE("A restored limiter waits for an enabled command with a state buffer",
          "[audio][savestate]") {
    using namespace AudioCore::Renderer;
    struct Limiter : LightLimiterInfo {
        using EffectInfoBase::enabled;
    } effect;
    LightLimiterInfo::State state{};
    MemoryPoolInfo pool{MemoryPoolInfo::Location::DSP};
    pool.SetCpuAddress(AudioCore::CpuAddr(&state), sizeof(state));
    CommandProcessingTimeEstimatorVersion5 estimator{240, 6};
    alignas(16) std::array<u8, 4096> storage{};
    CommandBuffer buffer{.command_list = storage, .memory_pool = &pool, .time_estimator = &estimator};
    MarkEffectStateNew(effect);
    SCOPE_EXIT {
        ClearEffectStateNew(effect);
    };

    const auto generate = [&](u16 channels) {
        LightLimiterInfo::ParameterVersion1 parameter{};
        parameter.channel_count = channels;
        parameter.state = EffectInfoBase::ParameterState::Updated;
        auto* command = reinterpret_cast<LightLimiterVersion1Command*>(storage.data() + buffer.size);
        buffer.GenerateLightLimiterCommand(1, 0, parameter, state, effect, 0);
        return command->parameter.state;
    };
    effect.enabled = true;
    generate(2);
    CHECK(IsEffectStateNew(effect));
    pool.SetDspAddress(AudioCore::CpuAddr(&state));
    generate(0);
    CHECK(IsEffectStateNew(effect));
    effect.enabled = false;
    generate(2);
    CHECK(IsEffectStateNew(effect));
    effect.enabled = true;
    CHECK(generate(2) == EffectInfoBase::ParameterState::Initialized);
    CHECK_FALSE(IsEffectStateNew(effect));
    CHECK(generate(2) == EffectInfoBase::ParameterState::Updated);
}
