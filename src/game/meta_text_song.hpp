#pragma once

#include "game/game_hooks_common.hpp"
#include "core/station_loader.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mikavistation::game::metadata {

/** Hooks audio metadata lookup (0x4E7E0F0), text dict lookup (0x4FFE10), and song/artist HUD natives (0x4C0BBD0/0x4C0BD00). */
bool install(const std::vector<core::StationConfig>& stations, LogFn log);
void register_merged_station(int feed_index, uint32_t stock_station_hash);
void set_merged_override_active(int feed_index, bool active) noexcept;
std::string lookup_game_text(uint32_t label_hash);
/** Updates station wheel display name via lock-free double-buffered text object swap. */
void set_station_name(int index, std::string_view name);
/** Updates now-playing title/artist text objects and rotates their "%uS"/"%uA" label hashes so the HUD refreshes. */
void set_now_playing(int index, std::string_view title, std::string_view artist);
/** Records the player's 16-byte vehicle handle as fallback when kStationOfRva cannot resolve the entity's station. */
void track_player_vehicle(uint64_t lo, uint64_t hi, int station_index) noexcept;

/** Maps a dummy type-0x36 list returned by detour_meta back to the owning custom station's RadioStationSettings*. */
void* dummy_list_to_settings(uintptr_t list_ptr) noexcept;
/** True if the engine polled kWheelOpenLabel (0x6CE078BD) within window_ms. */
bool wheel_recently_open(uint64_t window_ms) noexcept;

}
