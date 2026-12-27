#pragma once

#include "game/game_hooks_common.hpp"
#include "core/station_loader.hpp"

#include <vector>

namespace mikavistation::ui::logos {

/** Resizes station logos (and bundled fallback) to square JPEGs inside VISE's scripts folder. */
bool prepare(const std::vector<core::StationConfig>& stations, game::LogFn log);
/** Polls VISE GameUI every 0.25 s to load prepared JPEGs and bind them to each station's UI asset_key. */
void tick(double dt_seconds, game::LogFn log);
/** Unbinds and releases VISE pictures (must run on the game/script thread) and removes temp JPEGs. */
void shutdown();

}
