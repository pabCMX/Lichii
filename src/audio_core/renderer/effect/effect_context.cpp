// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <mutex>
#include <unordered_set>

#include "audio_core/renderer/effect/effect_context.h"

namespace AudioCore::Renderer {

namespace {
std::mutex new_states_mutex;
std::unordered_set<const EffectInfoBase*> new_states;
std::atomic<size_t> new_state_count{};
} // Anonymous namespace

void MarkEffectStateNew(const EffectInfoBase& effect) {
    std::scoped_lock lock{new_states_mutex};
    if (new_states.insert(&effect).second) {
        new_state_count.fetch_add(1, std::memory_order_relaxed);
    }
}

bool IsEffectStateNew(const EffectInfoBase& effect) {
    if (new_state_count.load(std::memory_order_relaxed) == 0) {
        return false;
    }
    std::scoped_lock lock{new_states_mutex};
    return new_states.contains(&effect);
}

void ClearEffectStateNew(const EffectInfoBase& effect) {
    if (new_state_count.load(std::memory_order_relaxed) == 0) {
        return;
    }
    std::scoped_lock lock{new_states_mutex};
    if (new_states.erase(&effect) != 0) {
        new_state_count.fetch_sub(1, std::memory_order_relaxed);
    }
}

void EffectContext::Initialize(std::span<EffectInfoBase> effect_infos_, const u32 effect_count_,
                               std::span<EffectResultState> result_states_cpu_,
                               std::span<EffectResultState> result_states_dsp_,
                               const size_t dsp_state_count_) {
    effect_infos = effect_infos_;
    effect_count = effect_count_;
    result_states_cpu = result_states_cpu_;
    result_states_dsp = result_states_dsp_;
    dsp_state_count = dsp_state_count_;
}

EffectInfoBase& EffectContext::GetInfo(const u32 index) {
    return effect_infos[index];
}

EffectResultState& EffectContext::GetResultState(const u32 index) {
    return result_states_cpu[index];
}

EffectResultState& EffectContext::GetDspSharedResultState(const u32 index) {
    return result_states_dsp[index];
}

u32 EffectContext::GetCount() const {
    return effect_count;
}

void EffectContext::UpdateStateByDspShared() {
    for (size_t i = 0; i < dsp_state_count; i++) {
        effect_infos[i].UpdateResultState(result_states_cpu[i], result_states_dsp[i]);
    }
}

} // namespace AudioCore::Renderer
