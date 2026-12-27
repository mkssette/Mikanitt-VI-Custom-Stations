#pragma once

#include "game/game_hooks_common.hpp"
#include "core/station_loader.hpp"

#include <vector>

namespace mikavistation::game::world_mix {

/**
 * Hooks GTA VI 1.0.2.1 station picker and emitter routines (NPC cars, shops, clubs) via atomic rel5 jumps.
 * Also resolves dummy type-0x36 lists from meta_text_song so tuning custom stations by name works.
 */
bool install(const std::vector<core::StationConfig>& stations, bool enabled, LogFn log);
void update(const std::vector<core::StationConfig>& stations, bool enabled);

}
