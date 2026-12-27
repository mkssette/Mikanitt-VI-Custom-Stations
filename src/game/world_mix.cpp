#include "game/world_mix.hpp"
#include "core/hash_utils.hpp"
#include "game/meta_text_song.hpp"
#include "game/wheel_inject.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

namespace mikavistation::game::world_mix {

namespace {

// GTA VI 1.0.2.1 station picker and emitter hook RVAs (first 5 bytes are whole non-RIP-relative instructions)
constexpr uintptr_t kPickGenreRva = 0x195F6C0; // pick_for_genre(radio*, genre*) - driver taste
constexpr uintptr_t kPickListRva = 0x7AF4E0;   // pick_from_list(radio*, weighted_list*, flag) - venue list & name tune
constexpr uintptr_t kByHashRva = 0x9C9040;     // station_by_hash(radio*, hash) - fixed hash or 0xEBE23568 ("any")
constexpr uintptr_t kTuneRva = 0x2432680;      // tune(emitter*, station*, list*, genre*) - captures emitter context
constexpr uintptr_t kPlaceRva = 0x7ABB80;      // place_setup(out*, settings*) - venue/interior radio selection
constexpr uintptr_t kSpeakerRva = 0x892B10;    // speaker_pick(speaker*, id) - world static speaker
constexpr uintptr_t kRoomRva = 0x896770;       // room_pick(place*, id) - interior room radio

constexpr uint8_t kPickGenrePro[8] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53};
constexpr uint8_t kPickListPro[8] = {0x55, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41};
constexpr uint8_t kByHashPro[9] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x81, 0xFA, 0x68, 0x35};
constexpr uint8_t kTunePro[9] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x28};
constexpr uint8_t kPlacePro[9] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x48};
constexpr uint8_t kSpeakerPro[15] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xC8, 0x02, 0x00, 0x00};
constexpr uint8_t kRoomPro[14] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xC0, 0x02, 0x00, 0x00};

// Mission/entity memory offsets (1.0.2.1)
constexpr uintptr_t kMissionRunningRva = 0x9E40E38; // u8 mission flag (MISC::SET_MISSION_FLAG)
constexpr uintptr_t kRadioRva = 0xAB5CDF8;          // audRadioAudioEntity*
constexpr size_t kRadioYourCar = 0xF90;             // player vehicle entity* inside audRadioAudioEntity
constexpr size_t kEmitterOwner = 0x3E8;             // owning entity* on audio emitter
constexpr size_t kEntityType = 0x30;                // u8 entity type (2 = vehicle)
constexpr size_t kEntityFlags = 0xE8;               // u32 entity flags ((flags & 0x380000) == 0x180000 => mission vehicle)
constexpr uint8_t kTypeVehicle = 2;

// Caller return-address RVAs used to distinguish scripted/player/venue picks from ambient traffic
constexpr uintptr_t kScriptCarRet = 0x4C0E4E6;
constexpr uintptr_t kScriptObjRet = 0x4C0E493;
constexpr uintptr_t kScriptPlaceRet = 0x4C0E59F;
constexpr uintptr_t kYourCarHiddenRet = 0x1905E26;
constexpr uintptr_t kOverrideStationRet = 0x1976FA6;
constexpr uintptr_t kOverridePlaceRet = 0x4C0597A;

constexpr uint32_t kMudClubHash = 0xFD094486u; // Thrillbilly Mud Club Radio; never replaced by world mix

using PickGenreFn = uint64_t(__fastcall*)(uint64_t radio_obj, uint64_t genre);
using PickListFn = uint64_t(__fastcall*)(uint64_t radio_obj, uint64_t list, uint64_t flag);
using ByHashFn = uint64_t(__fastcall*)(uint64_t radio_obj, uint32_t hash);
using TuneFn = uint64_t(__fastcall*)(uint64_t emitter, uint64_t station, uint64_t list, uint64_t genre);
using PlaceFn = uint64_t(__fastcall*)(uint64_t out, uint64_t settings);
using SpeakerFn = uint64_t(__fastcall*)(uint64_t speaker, uint32_t id);
using RoomFn = uint64_t(__fastcall*)(uint64_t place, uint32_t id);

struct WorldPick {
    bool script = false;
    bool car = false;
    bool yours = false;
    bool mission = false;
    bool open_place = false;
    uint64_t who = 0;

    bool stays() const noexcept {
        return (script && !open_place) || (car && (yours || mission));
    }
};

struct StationMixRule {
    uint32_t genre_hash = 0;
    uint8_t mode = 0;
    uint16_t share_bp = 0;
};

struct RollCacheEntry {
    uint64_t key = 0;
    uint64_t ms = 0;
    int pick = -1;
};

PickGenreFn g_orig_pick_genre = nullptr;
PickListFn g_orig_pick_list = nullptr;
ByHashFn g_orig_by_hash = nullptr;
TuneFn g_orig_tune = nullptr;
PlaceFn g_orig_place = nullptr;
SpeakerFn g_orig_speaker = nullptr;
RoomFn g_orig_room = nullptr;

uint8_t* g_hook_page = nullptr;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_enabled{false};
std::atomic<int> g_rule_count{0};
std::array<StationMixRule, core::kMaxCustomStations> g_rules{};
std::array<RollCacheEntry, 64> g_cache{};
std::atomic<uint32_t> g_cache_pos{0};

thread_local WorldPick t_pick{};
thread_local bool t_in_place = false;

uint64_t mix64(uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

bool is_mission_running() noexcept {
    uintptr_t base = current_game_base();
    if (!base) return false;
    uint8_t flag = 0;
    return seh_read_u8(base + kMissionRunningRva, flag) && flag != 0;
}

uint32_t station_genre_hash_of(uintptr_t station_ptr) noexcept {
    if (station_ptr < 0x10000u) return 0;
    uint64_t gptr = 0;
    if (!seh_read_u64(station_ptr + 0x380, gptr) || gptr < 0x10000ull) return 0;
    uint32_t gh = 0;
    seh_read_u32(static_cast<uintptr_t>(gptr + 8), gh);
    return gh;
}

int pick_custom_station(uint64_t who, uint64_t what, uintptr_t stock_st, uint32_t req_genre_hash) noexcept {
    if (!g_enabled.load(std::memory_order_acquire) || is_mission_running()) return -1;
    int n = std::min(g_rule_count.load(std::memory_order_acquire), wheel::injected_count());
    if (n <= 0) return -1;

    // Deterministic per-emitter roll cached for 2 s because venue emitters re-query every frame.
    uint64_t key = mix64(who * 31ull + mix64(what) + mix64(stock_st));
    uint64_t now = GetTickCount64();
    for (const auto& e : g_cache) {
        if (e.key == key && now >= e.ms && (now - e.ms) < 2000ull) {
            return e.pick;
        }
    }

    uint32_t effective_genre = req_genre_hash ? req_genre_hash : station_genre_hash_of(stock_st);
    uint32_t shares[core::kMaxCustomStations]{};
    uint32_t total_bp = 0;
    for (int i = 0; i < n; ++i) {
        const StationMixRule& r = g_rules[i];
        if (r.mode == 0 || r.share_bp == 0) continue;
        if (r.mode == 2 && effective_genre != 0 && r.genre_hash != effective_genre) continue;
        uintptr_t sp = wheel::station_ptr(i);
        if (!sp || !wheel::station_on_wheel(sp)) continue;
        shares[i] = r.share_bp;
        total_bp += r.share_bp;
    }

    int chosen = -1;
    if (total_bp > 0) {
        uint32_t scale_den = total_bp > 10000u ? total_bp : 10000u;
        uint32_t roll = static_cast<uint32_t>(mix64(key ^ 0x51A7104ull) % scale_den);
        uint32_t acc = 0;
        for (int i = 0; i < n; ++i) {
            if (shares[i] == 0) continue;
            acc += shares[i];
            if (roll < acc) {
                chosen = i;
                break;
            }
        }
    }

    uint32_t slot = g_cache_pos.fetch_add(1, std::memory_order_relaxed) & 63u;
    g_cache[slot] = RollCacheEntry{key, now, chosen};
    return chosen;
}

uint64_t apply_mix(uint64_t st, uint64_t what, uint32_t req_genre, const WorldPick& whose) noexcept {
    if (!st || whose.stays()) return st;
    if (wheel::station_hash(static_cast<uintptr_t>(st)) == kMudClubHash) return st;

    int existing = wheel::index_of_ptr(static_cast<uintptr_t>(st));
    if (existing >= 0) {
        if (g_rules[existing].mode == 0) return 0;
        return st;
    }

    int pick = pick_custom_station(whose.who, what, static_cast<uintptr_t>(st), req_genre);
    if (pick >= 0) {
        uintptr_t ours = wheel::station_ptr(pick);
        if (ours && wheel::station_on_wheel(ours)) {
            return static_cast<uint64_t>(ours);
        }
    }
    return st;
}

uint64_t __fastcall detour_pick_genre(uint64_t radio_obj, uint64_t genre) {
    uint64_t st = g_orig_pick_genre(radio_obj, genre);
    uint32_t gh = 0;
    if (genre > 0x10000ull) seh_read_u32(static_cast<uintptr_t>(genre + 8), gh);
    return apply_mix(st, genre, gh, t_pick);
}

uint64_t __fastcall detour_pick_list(uint64_t radio_obj, uint64_t list, uint64_t flag) {
    // Intercept dummy type-0x36 lists emitted by detour_meta so _CHANGE_ENTITY_RADIO_STATION tunes our cloned station.
    void* own_settings = metadata::dummy_list_to_settings(static_cast<uintptr_t>(list));
    if (own_settings) {
        uintptr_t ours = wheel::station_by_settings(own_settings);
        if (ours && wheel::station_on_wheel(ours)) {
            return static_cast<uint64_t>(ours);
        }
        return 0;
    }

    uintptr_t base = current_game_base();
    uintptr_t ret_rva = base ? (reinterpret_cast<uintptr_t>(_ReturnAddress()) - base) : 0;
    WorldPick whose = t_pick;
    if (ret_rva == kScriptObjRet) whose.script = true;
    else if (ret_rva == kYourCarHiddenRet) {
        whose.car = true;
        whose.yours = true;
    } else if (ret_rva == kScriptPlaceRet) {
        whose.open_place = true;
    }

    uint64_t st = g_orig_pick_list(radio_obj, list, flag);
    return apply_mix(st, list, 0, whose);
}

uint64_t __fastcall detour_by_hash(uint64_t radio_obj, uint32_t hash) {
    uint64_t st = g_orig_by_hash(radio_obj, hash);
    uintptr_t base = current_game_base();
    uintptr_t ret_rva = base ? (reinterpret_cast<uintptr_t>(_ReturnAddress()) - base) : 0;
    if (ret_rva == kOverrideStationRet && st) {
        void* frames[8]{};
        USHORT cnt = CaptureStackBackTrace(0, 8, frames, nullptr);
        for (USHORT i = 0; i < cnt; ++i) {
            if (reinterpret_cast<uintptr_t>(frames[i]) - base == kOverridePlaceRet) {
                WorldPick wp{};
                wp.open_place = true;
                wp.who = hash;
                return apply_mix(st, hash, 0, wp);
            }
        }
    }
    return st;
}

uint64_t __fastcall detour_tune(uint64_t emitter, uint64_t station, uint64_t list, uint64_t genre) {
    WorldPick saved = t_pick;
    WorldPick p{};
    p.who = emitter;

    uintptr_t base = current_game_base();
    uintptr_t ret_rva = base ? (reinterpret_cast<uintptr_t>(_ReturnAddress()) - base) : 0;
    if (ret_rva == kScriptCarRet) p.script = true;

    uint64_t owner = 0;
    if (emitter > 0x10000ull && seh_read_u64(static_cast<uintptr_t>(emitter + kEmitterOwner), owner) && owner > 0x10000ull) {
        uint8_t etype = 0;
        if (seh_read_u8(static_cast<uintptr_t>(owner + kEntityType), etype) && etype == kTypeVehicle) {
            p.car = true;
            uint64_t radio_obj = 0;
            uint64_t your_car = 0;
            if (base && seh_read_u64(base + kRadioRva, radio_obj) && radio_obj > 0x10000ull &&
                seh_read_u64(static_cast<uintptr_t>(radio_obj + kRadioYourCar), your_car) && your_car == owner) {
                p.yours = true;
            }
            uint32_t eflags = 0;
            if (seh_read_u32(static_cast<uintptr_t>(owner + kEntityFlags), eflags) &&
                (eflags & 0x380000u) == 0x180000u && is_mission_running()) {
                p.mission = true;
            }
        }
    }

    t_pick = p;
    uint64_t res = g_orig_tune(emitter, station, list, genre);
    t_pick = saved;
    return res;
}

uint64_t __fastcall detour_place(uint64_t out, uint64_t settings) {
    bool prev = t_in_place;
    t_in_place = true;
    uint64_t res = g_orig_place(out, settings);
    t_in_place = prev;

    if (out > 0x10000ull && !prev) {
        uint64_t chosen = 0;
        if (seh_read_u64(static_cast<uintptr_t>(out), chosen) && chosen > 0x10000ull) {
            WorldPick wp{};
            wp.open_place = true;
            wp.who = settings;
            uint64_t replaced = apply_mix(chosen, settings, 0, wp);
            if (replaced != chosen && replaced != 0) {
                seh_write(static_cast<uintptr_t>(out), &replaced, 8);
            }
        }
    }
    return res;
}

uint64_t __fastcall detour_speaker(uint64_t speaker, uint32_t id) {
    WorldPick saved = t_pick;
    WorldPick wp{};
    wp.open_place = true;
    wp.who = speaker;
    t_pick = wp;
    uint64_t res = g_orig_speaker(speaker, id);
    t_pick = saved;
    return res;
}

uint64_t __fastcall detour_room(uint64_t place, uint32_t id) {
    WorldPick saved = t_pick;
    WorldPick wp{};
    wp.open_place = true;
    wp.who = place;
    t_pick = wp;
    uint64_t res = g_orig_room(place, id);
    t_pick = saved;
    return res;
}

void rebuild_rules(const std::vector<core::StationConfig>& stations, bool enabled) {
    int count = std::min<int>(static_cast<int>(stations.size()), core::kMaxCustomStations);
    for (int i = 0; i < count; ++i) {
        StationMixRule r{};
        const core::StationConfig& st = stations[i];
        if (st.world_share > 0) {
            r.share_bp = static_cast<uint16_t>(std::clamp(st.world_share, 0, 100) * 100);
            if (st.world_genre == "any" || st.world_genre == "all") {
                r.mode = 1;
            } else if (!st.world_genre.empty() && st.world_genre != "none") {
                r.mode = 2;
                r.genre_hash = core::joaat32("radio_genre_" + st.world_genre);
            }
        }
        g_rules[i] = r;
    }
    g_rule_count.store(count, std::memory_order_release);
    g_enabled.store(enabled, std::memory_order_release);
}

}

bool install(const std::vector<core::StationConfig>& stations, bool enabled, LogFn log) {
    rebuild_rules(stations, enabled);
    if (g_installed.load(std::memory_order_acquire)) return true;

    uintptr_t base = current_game_base();
    if (!base) return false;

    g_hook_page = static_cast<uint8_t*>(alloc_near_page(base, 0x1000));
    if (!g_hook_page) {
        if (log) log("world_mix: no nearby page within +-2GB");
        return false;
    }

    // 7 rel5 hooks laid out at 64-byte strides (each slot holds a 19B trampoline + 14B abs-jmp stub).
    bool ok =
        write_rel5_hook(base + kPickListRva, kPickListPro, sizeof(kPickListPro), reinterpret_cast<void*>(&detour_pick_list), reinterpret_cast<void**>(&g_orig_pick_list), g_hook_page + 0, "pick_list", log) &&
        write_rel5_hook(base + kPickGenreRva, kPickGenrePro, sizeof(kPickGenrePro), reinterpret_cast<void*>(&detour_pick_genre), reinterpret_cast<void**>(&g_orig_pick_genre), g_hook_page + 64, "pick_genre", log) &&
        write_rel5_hook(base + kByHashRva, kByHashPro, sizeof(kByHashPro), reinterpret_cast<void*>(&detour_by_hash), reinterpret_cast<void**>(&g_orig_by_hash), g_hook_page + 128, "by_hash", log) &&
        write_rel5_hook(base + kTuneRva, kTunePro, sizeof(kTunePro), reinterpret_cast<void*>(&detour_tune), reinterpret_cast<void**>(&g_orig_tune), g_hook_page + 192, "tune", log) &&
        write_rel5_hook(base + kPlaceRva, kPlacePro, sizeof(kPlacePro), reinterpret_cast<void*>(&detour_place), reinterpret_cast<void**>(&g_orig_place), g_hook_page + 256, "place", log) &&
        write_rel5_hook(base + kSpeakerRva, kSpeakerPro, sizeof(kSpeakerPro), reinterpret_cast<void*>(&detour_speaker), reinterpret_cast<void**>(&g_orig_speaker), g_hook_page + 320, "speaker", log) &&
        write_rel5_hook(base + kRoomRva, kRoomPro, sizeof(kRoomPro), reinterpret_cast<void*>(&detour_room), reinterpret_cast<void**>(&g_orig_room), g_hook_page + 384, "room", log);

    if (ok) {
        g_installed.store(true, std::memory_order_release);
        if (log) log("world_mix: NPC and world-speaker hooks installed");
    }
    return ok;
}

void update(const std::vector<core::StationConfig>& stations, bool enabled) {
    rebuild_rules(stations, enabled);
}

}
