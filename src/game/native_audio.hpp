#pragma once

#include "audio/audio_bus.hpp"
#include "game/game_hooks_common.hpp"

#include <cstdint>
#include <vector>

namespace mikavistation::game::native_audio {

struct MergedBinding {
    int feed_index = -1;
    uintptr_t station_ptr = 0;
    uint32_t station_hash = 0;
    int merge_chance = 50;
};

using MergedEventFn = void (*)(int feed_index, bool started);

/**
 * Hooks GTA VI 1.0.2.1 audio record/cache/voice routines and installs a custom XAPU decoder vtable
 * so custom stations play 48 kHz PCM from bus through the game's own 3D/radio mixer.
 */
bool install(audio::AudioBus* bus, LogFn log);
void uninstall();
void register_merged_bindings(const std::vector<MergedBinding>& bindings, MergedEventFn on_event);
bool is_merged_audible(int feed_index) noexcept;
uint32_t pop_merged_skip_request() noexcept;
/** Must run on the game thread each tick: keeps each cloned station's game-allocated track table (+0x3B8) installed. */
void tick();
bool is_active() noexcept;

}
