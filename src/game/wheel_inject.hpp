#pragma once

#include "game/game_hooks_common.hpp"
#include "core/station_loader.hpp"

#include <cstdint>
#include <vector>

namespace mikavistation::game::wheel {

// Stock wheel list view clamps to 30 entries (22 game stations + 8 custom); window hook lifts it to 112.
inline constexpr uint32_t kWindowExpanded = 112;
inline constexpr uint32_t kEntriesNoHook = 30;
inline constexpr int kMaxNoHook = 8;

/** Hooks the wheel list-view window function (0x5BA9920) to expand visible entries from 30 to 112. */
bool install_window_hook(LogFn log);
int available_slots() noexcept;

/** Clones an idle stock station per custom config, inserts them into audRadioAudioEntity, and populates UI records. */
bool inject_stations(const std::vector<core::StationConfig>& stations, LogFn log);
/** Re-applies each custom station's genre ptr (+0x380) if overwritten by the engine. */
void keep_genres(const std::vector<core::StationConfig>& stations, LogFn log);
/** Updates the logo asset key (+0x08) in audRadioAudioEntity's UI table for station index. */
void update_logo(int index, uint64_t asset_key, LogFn log);

struct StockStation {
    uintptr_t ptr = 0;
    uint32_t hash = 0;
    uint32_t label_hash = 0;
    bool on_wheel = false;
};

int injected_count() noexcept;
uintptr_t station_ptr(int index) noexcept;
/** Returns the cloned RadioStationSettings pointer (clone + 0x700) for station index, or null. */
void* station_settings(int index) noexcept;
uint32_t station_hash(uintptr_t station_ptr) noexcept;
bool station_on_wheel(uintptr_t station_ptr) noexcept;
uintptr_t station_by_settings(void* settings) noexcept;
uintptr_t template_station() noexcept;
int index_of_ptr(uintptr_t station_ptr) noexcept;
std::vector<StockStation> enumerate_stock_stations();

}
