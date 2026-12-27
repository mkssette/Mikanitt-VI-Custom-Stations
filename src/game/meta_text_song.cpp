#include "game/meta_text_song.hpp"
#include "core/hash_utils.hpp"
#include "core/utf_utils.hpp"
#include "game/wheel_inject.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>

namespace mikavistation::game::metadata {

namespace {

// GTA VI 1.0.2.1 RVAs
constexpr uintptr_t kMetaLookupRva = 0x4E7E0F0; // audio metadata store lookup (called by _CHANGE_ENTITY_RADIO_STATION)
constexpr uint8_t kMetaPrologue[16] = {
    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x45,
    0x31, 0xC9, 0x44, 0x89, 0xC7, 0x48, 0x89, 0xCB
};
constexpr uint32_t kTypeRadioStationSettings = 0x36u; // weighted station-list metadata type

constexpr uintptr_t kDictLookupRva = 0x4FFE10; // text Swiss-table dictionary lookup: (dict, label_hash) -> GameTextObj*
constexpr uint8_t kDictPrologue[14] = {
    0x56, 0x48, 0x83, 0xEC, 0x20, 0x89, 0xC8, 0xF7,
    0xD0, 0xA9, 0xFF, 0xFF, 0x3F, 0x00
};
constexpr uint32_t kWheelOpenLabel = 0x6CE078BDu; // UI label polled every frame while the radio wheel is open

constexpr uintptr_t kSongTextRva = 0x4C0BBD0;   // AUDIO::_FIND_ENTITY_RADIO_SONG_TEXT impl
constexpr uintptr_t kArtistTextRva = 0x4C0BD00; // AUDIO::_FIND_ENTITY_RADIO_ARTIST_TEXT impl
constexpr uint8_t kSongArtistPrologue[17] = {
    0x56, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B, 0x01,
    0x48, 0x8B, 0x49, 0x08, 0x48, 0x89, 0x44, 0x24, 0x28
};
constexpr uintptr_t kStationOfRva = 0x4C08790; // inner AUDIO::_GET_ENTITY_RADIO_STATION impl (safe while audio lock is held)
constexpr uint8_t kStationOfPrologue[8] = {
    0x56, 0x57, 0x48, 0x83, 0xEC, 0x58, 0x48, 0x89
};

using MetaLookupFn = void*(__fastcall*)(void* store, uint32_t hash, uint32_t type);
using DictLookupFn = void*(__fastcall*)(uint32_t dict, uint32_t hash);
using SongTextFn = uint32_t(__fastcall*)(const uint64_t* entity);
using StationOfFn = uintptr_t(__fastcall*)(uint32_t* station_out, const uint64_t* entity);

struct GameTextObj {
    uint64_t vtable;
    const void* ptr;
};

MetaLookupFn g_orig_meta = nullptr;
DictLookupFn g_orig_dict = nullptr;
SongTextFn g_orig_song[2]{nullptr, nullptr};
StationOfFn g_station_of = nullptr;

uint8_t* g_meta_mem = nullptr;
uint8_t* g_text_mem = nullptr;
uint8_t* g_song_mem = nullptr;

std::atomic<int> g_station_count{0};
std::atomic<int> g_feed_count{0};
std::array<std::atomic<uint32_t>, core::kMaxCustomStations> g_station_hashes{};
std::array<std::atomic<bool>, core::kMaxCustomStations> g_is_merged{};
std::array<std::atomic<bool>, core::kMaxCustomStations> g_merged_override{};
std::array<std::atomic<uint32_t>, core::kMaxCustomStations> g_song_label{};
std::array<std::atomic<uint32_t>, core::kMaxCustomStations> g_artist_label{};
std::array<std::atomic<uint32_t>, core::kMaxCustomStations> g_song_seq{};

std::array<uint8_t, core::kMaxCustomStations> g_name_buf_idx{};
std::array<uint8_t, core::kMaxCustomStations> g_song_buf_idx{};
std::array<uint8_t, core::kMaxCustomStations> g_artist_buf_idx{};

std::atomic<uint64_t> g_text_vtable{0};
std::atomic<int> g_text_kind{0};
std::atomic<uint32_t> g_main_dict{0};
std::atomic<bool> g_main_dict_set{false};
std::atomic<uint64_t> g_wheel_open_ms{0};

std::atomic<uint64_t> g_veh_lo{0};
std::atomic<uint64_t> g_veh_hi{0};
std::atomic<int> g_veh_station{-1};

thread_local bool t_in_song_lookup = false;

// g_text_mem layout: +0x0000 dict trampoline, +0x1000..+0x3FFF GameTextObj arrays, +0x4000+ double-buffered UTF strings.
constexpr size_t kTextBufBytes = 0x400;
constexpr size_t kNameObjOff = 0x1000;
constexpr size_t kSongObjOff = 0x2000;
constexpr size_t kArtistObjOff = 0x3000;
constexpr size_t kNameBufBase = 0x4000;
constexpr size_t kSongBufBase = kNameBufBase + core::kMaxCustomStations * 2 * kTextBufBytes;
constexpr size_t kArtistBufBase = kSongBufBase + core::kMaxCustomStations * 2 * kTextBufBytes;
constexpr size_t kTextMemBytes = kArtistBufBase + core::kMaxCustomStations * 2 * kTextBufBytes;

GameTextObj* name_obj(int i) noexcept {
    return reinterpret_cast<GameTextObj*>(g_text_mem + kNameObjOff + static_cast<size_t>(i) * sizeof(GameTextObj));
}

GameTextObj* song_obj(int i) noexcept {
    return reinterpret_cast<GameTextObj*>(g_text_mem + kSongObjOff + static_cast<size_t>(i) * sizeof(GameTextObj));
}

GameTextObj* artist_obj(int i) noexcept {
    return reinterpret_cast<GameTextObj*>(g_text_mem + kArtistObjOff + static_cast<size_t>(i) * sizeof(GameTextObj));
}

void write_text_buffer(GameTextObj* obj, uint8_t* buf_pair, uint8_t& which, std::string_view utf8) {
    if (!g_text_mem || !obj) return;
    // Write inactive buffer first, then publish via atomic 8-byte pointer swap so game readers never see partial strings.
    which ^= 1u;
    uint8_t* dst = buf_pair + static_cast<size_t>(which) * kTextBufBytes;
    int kind = g_text_kind.load(std::memory_order_acquire);
    if (kind == 2) {
        std::wstring w = core::utf8_to_wide(utf8);
        size_t max_chars = (kTextBufBytes / sizeof(wchar_t)) - 1;
        if (w.size() > max_chars) w.resize(max_chars);
        std::memcpy(dst, w.data(), w.size() * sizeof(wchar_t));
        wchar_t zero = 0;
        std::memcpy(dst + w.size() * sizeof(wchar_t), &zero, sizeof(wchar_t));
    } else {
        size_t n = std::min(utf8.size(), kTextBufBytes - 1);
        std::memcpy(dst, utf8.data(), n);
        dst[n] = 0;
    }
    uint64_t vt = g_text_vtable.load(std::memory_order_acquire);
    if (vt) {
        obj->vtable = vt;
    }
    InterlockedExchange64(
        reinterpret_cast<volatile LONG64*>(&obj->ptr),
        reinterpret_cast<LONG64>(dst));
}

void capture_text_format(void* obj_ptr) noexcept {
    if (g_text_vtable.load(std::memory_order_acquire) != 0 || !obj_ptr) return;
    uintptr_t base = current_game_base();
    if (!base) return;
    GameTextObj sample{};
    if (!seh_read(reinterpret_cast<uintptr_t>(obj_ptr), &sample, sizeof(sample))) return;
    if (sample.vtable < base || sample.vtable >= base + 0x10000000ull) return;
    if (reinterpret_cast<uintptr_t>(sample.ptr) < 0x10000u) return;

    // Borrow a genuine text vtable from the game's first dict hit and sniff UTF-16 (kind=2) vs UTF-8 (kind=1).
    uint8_t probe[16]{};
    if (!seh_read(reinterpret_cast<uintptr_t>(sample.ptr), probe, sizeof(probe))) return;
    int kind = (probe[0] != 0 && probe[1] == 0 && probe[2] != 0 && probe[3] == 0) ? 2 : 1;
    g_text_kind.store(kind, std::memory_order_release);
    g_text_vtable.store(sample.vtable, std::memory_order_release);

    for (int i = 0; i < core::kMaxCustomStations; ++i) {
        name_obj(i)->vtable = sample.vtable;
        song_obj(i)->vtable = sample.vtable;
        artist_obj(i)->vtable = sample.vtable;
    }
}

void* __fastcall detour_meta(void* store, uint32_t hash, uint32_t type) {
    // Type 0x36 is a weighted station list read by kPickListRva; return a zeroed 0x40-byte dummy list here
    // and let world_mix's detour_pick_list resolve it back to the cloned audRadioStation*.
    if (type == kTypeRadioStationSettings && g_meta_mem) {
        int n = g_station_count.load(std::memory_order_acquire);
        for (int i = 0; i < n; ++i) {
            if (g_station_hashes[i].load(std::memory_order_acquire) == hash) {
                return g_meta_mem + 0x100 + static_cast<size_t>(i) * 0x40u;
            }
        }
    }
    return g_orig_meta(store, hash, type);
}

void* __fastcall detour_dict(uint32_t dict, uint32_t hash) {
    if (hash == kWheelOpenLabel) {
        g_wheel_open_ms.store(GetTickCount64(), std::memory_order_release);
    }

    uint64_t vt = g_text_vtable.load(std::memory_order_acquire);
    if (vt && g_text_mem) {
        int st_cnt = g_station_count.load(std::memory_order_acquire);
        int feed_cnt = g_feed_count.load(std::memory_order_acquire);
        for (int i = 0; i < feed_cnt; ++i) {
            if (i < st_cnt && g_station_hashes[i].load(std::memory_order_acquire) == hash) {
                return name_obj(i);
            }
            if (g_song_label[i].load(std::memory_order_acquire) == hash) {
                return song_obj(i);
            }
            if (g_artist_label[i].load(std::memory_order_acquire) == hash) {
                return artist_obj(i);
            }
        }
    }

    void* res = g_orig_dict(dict, hash);
    if (res) {
        if (!g_main_dict_set.load(std::memory_order_acquire)) {
            g_main_dict.store(dict, std::memory_order_release);
            g_main_dict_set.store(true, std::memory_order_release);
        }
        if (!vt) {
            capture_text_format(res);
        }
    }
    return res;
}

uint32_t handle_song_or_artist(int which, const uint64_t* entity) {
    uint32_t orig = g_orig_song[which](entity);
    if (t_in_song_lookup || !entity) return orig;

    t_in_song_lookup = true;
    int match = -1;

    if (g_station_of) {
        uint32_t st_hash = 0;
        g_station_of(&st_hash, entity);
        if (st_hash != 0) {
            int n = g_feed_count.load(std::memory_order_acquire);
            for (int i = 0; i < n; ++i) {
                if (g_station_hashes[i].load(std::memory_order_acquire) == st_hash) {
                    match = i;
                    break;
                }
            }
        }
    }

    if (match < 0) {
        uint64_t vlo = g_veh_lo.load(std::memory_order_acquire);
        uint64_t vhi = g_veh_hi.load(std::memory_order_acquire);
        if ((vlo != 0 || vhi != 0) && entity[0] == vlo && entity[1] == vhi) {
            match = g_veh_station.load(std::memory_order_acquire);
        }
    }

    t_in_song_lookup = false;

    if (match >= 0 && match < core::kMaxCustomStations) {
        if (g_is_merged[match].load(std::memory_order_acquire) &&
            !g_merged_override[match].load(std::memory_order_acquire)) {
            return orig;
        }
        uint32_t lbl = which == 0
            ? g_song_label[match].load(std::memory_order_acquire)
            : g_artist_label[match].load(std::memory_order_acquire);
        if (lbl != 0) return lbl;
    }
    return orig;
}

uint32_t __fastcall detour_song_text(const uint64_t* entity) {
    return handle_song_or_artist(0, entity);
}

uint32_t __fastcall detour_artist_text(const uint64_t* entity) {
    return handle_song_or_artist(1, entity);
}

}

bool install(const std::vector<core::StationConfig>& stations, LogFn log) {
    uintptr_t base = current_game_base();
    if (!base) return false;

    int count = std::min<int>(static_cast<int>(stations.size()), core::kMaxCustomStations);
    for (int i = 0; i < count; ++i) {
        g_station_hashes[i].store(stations[i].station_hash, std::memory_order_release);
        g_is_merged[i].store(false, std::memory_order_release);
        g_merged_override[i].store(false, std::memory_order_release);
    }
    g_station_count.store(count, std::memory_order_release);
    g_feed_count.store(count, std::memory_order_release);

    if (!g_meta_mem) {
        g_meta_mem = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 0x2000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!g_meta_mem) return false;
        if (!write_abs_jump_hook(
                base + kMetaLookupRva,
                16,
                kMetaPrologue,
                sizeof(kMetaPrologue),
                reinterpret_cast<void*>(&detour_meta),
                reinterpret_cast<void**>(&g_orig_meta),
                g_meta_mem,
                "meta_lookup",
                log)) {
            return false;
        }
    }

    if (!g_text_mem) {
        g_text_mem = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, kTextMemBytes, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!g_text_mem) return false;

        // Chain via MinHook if another mod (e.g. translation hook) already patched DictLookup.
        uint8_t head[2]{};
        bool already_hooked = seh_read(base + kDictLookupRva, head, 2) &&
                              (head[0] == 0xE9 || head[0] == 0xE8 ||
                               (head[0] == 0xFF && head[1] == 0x25) ||
                               (head[0] == 0x48 && head[1] == 0xB8) ||
                               (head[0] == 0x49 && head[1] == 0xBB));
        bool dict_ok = false;
        if (already_hooked) {
            dict_ok = install_minhook_checked(
                base + kDictLookupRva,
                nullptr,
                0,
                reinterpret_cast<void*>(&detour_dict),
                reinterpret_cast<void**>(&g_orig_dict),
                "dict_lookup_chain",
                log);
        } else {
            dict_ok = write_abs_jump_hook(
                base + kDictLookupRva,
                14,
                kDictPrologue,
                sizeof(kDictPrologue),
                reinterpret_cast<void*>(&detour_dict),
                reinterpret_cast<void**>(&g_orig_dict),
                g_text_mem,
                "dict_lookup",
                log);
        }
        if (!dict_ok) return false;
    }

    if (!g_song_mem) {
        g_song_mem = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!g_song_mem) return false;

        if (verify_bytes(base + kStationOfRva, kStationOfPrologue, sizeof(kStationOfPrologue))) {
            g_station_of = reinterpret_cast<StationOfFn>(base + kStationOfRva);
        }

        if (!write_abs_jump_hook(
                base + kSongTextRva,
                17,
                kSongArtistPrologue,
                sizeof(kSongArtistPrologue),
                reinterpret_cast<void*>(&detour_song_text),
                reinterpret_cast<void**>(&g_orig_song[0]),
                g_song_mem,
                "song_text",
                log)) {
            return false;
        }
        if (!write_abs_jump_hook(
                base + kArtistTextRva,
                17,
                kSongArtistPrologue,
                sizeof(kSongArtistPrologue),
                reinterpret_cast<void*>(&detour_artist_text),
                reinterpret_cast<void**>(&g_orig_song[1]),
                g_song_mem + 0x40,
                "artist_text",
                log)) {
            return false;
        }
    }

    for (int i = 0; i < count; ++i) {
        set_station_name(i, stations[i].name);
        set_now_playing(i, stations[i].name, "");
    }
    return true;
}

void register_merged_station(int feed_index, uint32_t stock_station_hash) {
    if (feed_index < 0 || feed_index >= core::kMaxCustomStations || stock_station_hash == 0) return;
    g_station_hashes[feed_index].store(stock_station_hash, std::memory_order_release);
    g_is_merged[feed_index].store(true, std::memory_order_release);
    g_merged_override[feed_index].store(false, std::memory_order_release);
    int cur = g_feed_count.load(std::memory_order_acquire);
    while (feed_index + 1 > cur && !g_feed_count.compare_exchange_weak(cur, feed_index + 1, std::memory_order_acq_rel)) {
    }
}

void set_merged_override_active(int feed_index, bool active) noexcept {
    if (feed_index < 0 || feed_index >= core::kMaxCustomStations) return;
    g_merged_override[feed_index].store(active, std::memory_order_release);
}

std::string lookup_game_text(uint32_t label_hash) {
    if (!g_orig_dict || label_hash == 0) return {};

    uint32_t dicts[2] = {g_main_dict.load(std::memory_order_acquire), 0u};
    int dict_n = g_main_dict_set.load(std::memory_order_acquire) && dicts[0] != 0u ? 2 : 1;
    void* obj_ptr = nullptr;
    for (int d = 0; d < dict_n && !obj_ptr; ++d) {
        obj_ptr = g_orig_dict(dicts[d], label_hash);
    }
    if (!obj_ptr) return {};

    GameTextObj sample{};
    if (!seh_read(reinterpret_cast<uintptr_t>(obj_ptr), &sample, sizeof(sample))) return {};
    if (reinterpret_cast<uintptr_t>(sample.ptr) < 0x10000u) return {};

    int kind = g_text_kind.load(std::memory_order_acquire);
    uint8_t raw[256]{};
    if (!seh_read(reinterpret_cast<uintptr_t>(sample.ptr), raw, sizeof(raw))) return {};
    if (kind == 0) {
        kind = (raw[0] != 0 && raw[1] == 0 && raw[2] != 0 && raw[3] == 0) ? 2 : 1;
    }

    if (kind == 2) {
        std::wstring ws;
        ws.reserve(64);
        for (size_t i = 0; i + 1 < sizeof(raw); i += 2) {
            wchar_t ch = 0;
            std::memcpy(&ch, raw + i, 2);
            if (ch == 0) break;
            ws.push_back(ch);
        }
        return core::wide_to_utf8(ws);
    }

    size_t len = 0;
    while (len < sizeof(raw) && raw[len] != 0) ++len;
    return std::string(reinterpret_cast<const char*>(raw), len);
}

void set_station_name(int index, std::string_view name) {
    if (!g_text_mem || index < 0 || index >= core::kMaxCustomStations) return;
    uint8_t* pair = g_text_mem + kNameBufBase + static_cast<size_t>(index) * 2 * kTextBufBytes;
    write_text_buffer(name_obj(index), pair, g_name_buf_idx[index], name);
}

void set_now_playing(int index, std::string_view title, std::string_view artist) {
    if (!g_text_mem || index < 0 || index >= core::kMaxCustomStations) return;

    uint8_t* spair = g_text_mem + kSongBufBase + static_cast<size_t>(index) * 2 * kTextBufBytes;
    uint8_t* apair = g_text_mem + kArtistBufBase + static_cast<size_t>(index) * 2 * kTextBufBytes;
    write_text_buffer(song_obj(index), spair, g_song_buf_idx[index], title);
    write_text_buffer(artist_obj(index), apair, g_artist_buf_idx[index], artist);

    // Rotating IDs in "%uS"/"%uA" format match the engine's track text-label convention and force wheel text refresh.
    uint32_t seq = g_song_seq[index].fetch_add(1, std::memory_order_relaxed) % 10000u;
    uint32_t id = 9900000u + static_cast<uint32_t>(index) * 10000u + seq;
    char sbuf[32];
    char abuf[32];
    std::snprintf(sbuf, sizeof(sbuf), "%uS", id);
    std::snprintf(abuf, sizeof(abuf), "%uA", id);
    g_song_label[index].store(core::joaat32(sbuf), std::memory_order_release);
    g_artist_label[index].store(core::joaat32(abuf), std::memory_order_release);
}

void track_player_vehicle(uint64_t lo, uint64_t hi, int station_index) noexcept {
    g_veh_lo.store(lo, std::memory_order_release);
    g_veh_hi.store(hi, std::memory_order_release);
    g_veh_station.store(station_index, std::memory_order_release);
}

void* dummy_list_to_settings(uintptr_t list_ptr) noexcept {
    if (!g_meta_mem) return nullptr;
    uintptr_t start = reinterpret_cast<uintptr_t>(g_meta_mem + 0x100);
    uintptr_t end = start + static_cast<uintptr_t>(core::kMaxCustomStations) * 0x40u;
    if (list_ptr < start || list_ptr >= end) return nullptr;
    uintptr_t off = list_ptr - start;
    if ((off & 0x3Fu) != 0) return nullptr;
    int idx = static_cast<int>(off >> 6);
    if (idx < 0 || idx >= g_station_count.load(std::memory_order_acquire)) return nullptr;
    return wheel::station_settings(idx);
}

bool wheel_recently_open(uint64_t window_ms) noexcept {
    uint64_t last = g_wheel_open_ms.load(std::memory_order_acquire);
    if (last == 0) return false;
    uint64_t now = GetTickCount64();
    return now >= last && (now - last) <= window_ms;
}

}
