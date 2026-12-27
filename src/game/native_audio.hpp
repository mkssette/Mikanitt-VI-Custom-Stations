#pragma once

#include "audio/audio_bus.hpp"
#include "game/game_hooks_common.hpp"

namespace mikavistation::game::native_audio {

/**
 * Hooks GTA VI 1.0.2.1 audio record/cache/voice routines and installs a custom XAPU decoder vtable
 * so custom stations play 48 kHz PCM from bus through the game's own 3D/radio mixer.
 */
bool install(audio::AudioBus* bus, LogFn log);
void uninstall();
/** Must run on the game thread each tick: keeps each cloned station's game-allocated track table (+0x3B8) installed. */
void tick();
bool is_active() noexcept;

}
