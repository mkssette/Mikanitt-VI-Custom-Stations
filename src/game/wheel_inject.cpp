#include "game/wheel_inject.hpp"
#include "core/hash_utils.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <array>
#include <atomic>
#include <cstring>
#include <unordered_set>

namespace mikavistation::game::wheel {

namespace {

// GTA VI 1.0.2.1 RVAs
constexpr uintptr_t kRadioPtrRva = 0x0AB5CDF8;   // audRadioAudioEntity* global
constexpr uintptr_t kListWindowFnRva = 0x5BA9920; // UI list-view slice window setter (called from +0x230E4C0)
constexpr uint8_t kListWindowPrologue[10] = {
    0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x40
};

// audRadioAudioEntity field offsets
constexpr size_t kOffTab = 0x008;    // UIEntry* (0x18-byte entries: hash, label, logo_key, pad)
constexpr size_t kOffTabCnt = 0x010; // u16 UI table count (+0x012: u16 capacity)
constexpr size_t kOffList = 0x040;   // audRadioStation*[256] (wheel stations first, then off-wheel)
constexpr size_t kOffCount = 0x840;  // u32 total stations (~141 stock, hard limit < 255)
constexpr size_t kOffWheel = 0x964;  // u32 stations visible on the wheel (22 stock)
constexpr size_t kOffChange = 0x978; // u8 dirty flag to trigger wheel UI refresh
constexpr size_t kOffCur = 0xF60;    // audRadioStation* currently tuned

// audRadioStation layout and clone block offsets
constexpr size_t kStSize = 0x668;        // station struct size (1.0.2.1)
constexpr size_t kStAllocBytes = 0x10000; // 64 KiB RW block; zeroed tail prevents OOB reads past settings
constexpr size_t kAsOff = 0x700;         // cloned RadioStationSettings placed inside the clone block
constexpr size_t kAsMax = 0x400;         // max bytes scanned for settings metadata record
constexpr size_t kOffStAsset = 0x360;    // RadioStationSettings* (+0x08 = u32 station hash)
constexpr size_t kOffStGenre = 0x380;    // radio genre metadata object ptr

constexpr uint32_t kDefaultIconDonor = 0x914C61B6u; // fallback stock station icon if no logo key is bound yet

using ListWindowFn = void(__fastcall*)(void* self, uint32_t start, uint32_t window, uint8_t c, uint32_t d);

ListWindowFn g_orig_list_window = nullptr;
std::atomic<bool> g_window_hooked{false};
std::atomic<int> g_injected_count{0};

std::array<uintptr_t, core::kMaxCustomStations> g_stations{};
std::array<uint32_t, core::kMaxCustomStations> g_hashes{};
std::array<uint64_t, core::kMaxCustomStations> g_logos{};
std::array<uintptr_t, core::kMaxCustomStations> g_genres{};
uintptr_t g_template_station = 0;
uintptr_t g_template_genre = 0;
void* g_relocated_tab = nullptr;

uintptr_t get_radio_obj() noexcept {
    uintptr_t base = current_game_base();
    if (!base) return 0;
    uint64_t obj = 0;
    if (!seh_read_u64(base + kRadioPtrRva, obj) || obj < 0x10000ull) return 0;
    return static_cast<uintptr_t>(obj);
}

void __fastcall detour_list_window(void* self, uint32_t start, uint32_t window, uint8_t c, uint32_t d) {
    // Only widen list views whose item count (self+0x128) matches the radio wheel count; raise cap at self+0x218.
    uintptr_t radio = get_radio_obj();
    if (radio && self) {
        uint32_t wheel = 0;
        uint32_t list_count = 0;
        if (seh_read_u32(radio + kOffWheel, wheel) &&
            wheel > kEntriesNoHook && wheel <= kWindowExpanded &&
            seh_read_u32(reinterpret_cast<uintptr_t>(self) + 0x128, list_count) &&
            list_count == wheel) {
            uint32_t cap = 0;
            if (seh_read_u32(reinterpret_cast<uintptr_t>(self) + 0x218, cap) && cap == kEntriesNoHook) {
                uint32_t expanded = kWindowExpanded;
                seh_write(reinterpret_cast<uintptr_t>(self) + 0x218, &expanded, sizeof(expanded));
            }
            if (window == kEntriesNoHook) {
                window = kWindowExpanded;
            }
        }
    }
    g_orig_list_window(self, start, window, c, d);
}

uint64_t find_donor_logo(uintptr_t radio, uint32_t station_hash) noexcept {
    uint64_t tab = 0;
    uint16_t cnt = 0;
    if (!seh_read_u64(radio + kOffTab, tab) || !seh_read_u16(radio + kOffTabCnt, cnt)) return 0;
    if (tab < 0x10000ull || cnt > 1024) return 0;
    for (uint16_t i = 0; i < cnt; ++i) {
        uint32_t h = 0;
        if (seh_read_u32(static_cast<uintptr_t>(tab + i * 0x18u), h) && h == station_hash) {
            uint64_t code = 0;
            seh_read_u64(static_cast<uintptr_t>(tab + i * 0x18u + 8u), code);
            return code;
        }
    }
    return 0;
}

bool upsert_ui_record(uintptr_t radio, uint32_t station_hash, uint32_t label_hash, uint64_t logo_code) {
    uint64_t tab = 0;
    uint16_t cnt = 0;
    uint16_t cap = 0;
    if (!seh_read_u64(radio + kOffTab, tab) ||
        !seh_read_u16(radio + kOffTabCnt, cnt) ||
        !seh_read_u16(radio + kOffTabCnt + 2, cap)) {
        return false;
    }
    if (tab < 0x10000ull || cnt > 1024) return false;

    uint64_t eff_logo = logo_code ? logo_code : find_donor_logo(radio, kDefaultIconDonor);

    for (uint16_t i = 0; i < cnt; ++i) {
        uint32_t h = 0;
        uintptr_t entry = static_cast<uintptr_t>(tab + i * 0x18u);
        if (seh_read_u32(entry, h) && h == station_hash) {
            seh_write(entry + 4, &label_hash, 4);
            seh_write(entry + 8, &eff_logo, 8);
            return true;
        }
    }

    struct UiEntry {
        uint32_t hash;
        uint32_t label;
        uint64_t logo;
        uint64_t zero;
    };
    UiEntry rec{station_hash, label_hash, eff_logo, 0};

    if (cap > cnt && cap < 1024) {
        uintptr_t dst = static_cast<uintptr_t>(tab + cnt * 0x18u);
        seh_write(dst, &rec, sizeof(rec));
        uint16_t next_cnt = static_cast<uint16_t>(cnt + 1);
        seh_write(radio + kOffTabCnt, &next_cnt, 2);
        return true;
    }

    // Relocate UI table into plugin RW memory when the stock buffer is full.
    if (!g_relocated_tab) {
        g_relocated_tab = VirtualAlloc(nullptr, 0x4000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_relocated_tab) return false;
    }
    if (cnt > 0 && !seh_read(static_cast<uintptr_t>(tab), g_relocated_tab, cnt * 0x18u)) {
        return false;
    }
    std::memcpy(static_cast<uint8_t*>(g_relocated_tab) + cnt * 0x18u, &rec, sizeof(rec));
    uint64_t new_tab = reinterpret_cast<uint64_t>(g_relocated_tab);
    uint16_t next_cnt = static_cast<uint16_t>(cnt + 1);
    seh_write(radio + kOffTab, &new_tab, 8);
    seh_write(radio + kOffTabCnt, &next_cnt, 2);
    if (cap >= cnt && cap < 1024) {
        seh_write(radio + kOffTabCnt + 2, &next_cnt, 2);
    }
    return true;
}

// Scans +-16 KiB around a known genre metadata ptr for a type-0x15 genre record matching genre_hash (+0x08).
uintptr_t find_genre_object(uintptr_t seed_addr, uint32_t genre_hash) noexcept {
    if (seed_addr < 0x10000u || genre_hash == 0) return 0;
    uintptr_t start = (seed_addr > 0x4000u) ? ((seed_addr - 0x4000u) & ~uintptr_t{0xFFFu}) : 0x10000u;
    uint8_t page[0x1000];
    for (uintptr_t off = 0; off < 0x8000u; off += 0x1000u) {
        uintptr_t paddr = start + off;
        if (!seh_read(paddr, page, sizeof(page))) continue;
        for (size_t k = 0; k + 12 <= sizeof(page); k += 4) {
            if (page[k] == 0x15 &&
                page[k + 2] == 0xAA && page[k + 3] == 0xAA && page[k + 4] == 0xAA &&
                page[k + 5] == 0 && page[k + 6] == 0 && page[k + 7] == 0) {
                uint32_t h = 0;
                std::memcpy(&h, page + k + 8, 4);
                if (h == genre_hash) {
                    return paddr + k;
                }
            }
        }
    }
    return 0;
}

uintptr_t resolve_genre_ptr(uintptr_t radio, uint32_t wheel_cnt, std::string_view genre_name) noexcept {
    if (genre_name.empty() || genre_name == "none" || genre_name == "any") return 0;
    std::string full = "radio_genre_";
    full.append(genre_name);
    uint32_t gh = core::joaat32(full);

    if (g_template_genre) {
        uintptr_t found = find_genre_object(g_template_genre, gh);
        if (found) return found;
    }
    for (uint32_t i = 0; i < wheel_cnt && i < 64; ++i) {
        uint64_t s = 0;
        uint64_t gp = 0;
        if (seh_read_u64(radio + kOffList + i * 8u, s) && s > 0x10000ull &&
            seh_read_u64(static_cast<uintptr_t>(s + kOffStGenre), gp) && gp > 0x10000ull) {
            uintptr_t found = find_genre_object(static_cast<uintptr_t>(gp), gh);
            if (found) return found;
        }
    }
    return 0;
}

uintptr_t clone_station(uintptr_t tpl, uint32_t station_hash, uintptr_t genre_ptr) {
    uint8_t* mem = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, kStAllocBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!mem) return 0;

    if (!seh_read(tpl, mem, kStSize)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        return 0;
    }

    // Rebase internal self-pointers within [tpl, tpl + kStSize) onto the cloned block.
    uintptr_t clone = reinterpret_cast<uintptr_t>(mem);
    for (size_t k = 0; k + 8 <= kStSize; k += 8) {
        uint64_t v = 0;
        std::memcpy(&v, mem + k, 8);
        if (v >= tpl && v < tpl + kStSize) {
            uint64_t rebased = clone + (v - tpl);
            std::memcpy(mem + k, &rebased, 8);
        }
    }

    // Reset inline track queue (+0x014 count, +0x020..+0x11F storage) and playback/slot state.
    uint32_t z32 = 0;
    uint64_t z64 = 0;
    std::memcpy(mem + 0x014, &z32, 4);
    std::memset(mem + 0x020, 0, 0x100);
    uint32_t ten = 10;
    std::memcpy(mem + 0x120, &ten, 4);
    std::memcpy(mem + 0x124, &z64, 8);
    std::memcpy(mem + 0x12C, &z32, 4);

    uint64_t ffff = 0xFFFFFFFFull;
    uint64_t s7f = 0x7Full;
    std::memcpy(mem + 0x330, &ffff, 8);
    std::memcpy(mem + 0x338, &z32, 4);
    std::memcpy(mem + 0x340, &s7f, 8);
    std::memcpy(mem + 0x348, &s7f, 8);
    std::memset(mem + 0x350, 0, 0x10);

    uint64_t tpl_asset = 0;
    if (!seh_read_u64(tpl + kOffStAsset, tpl_asset) || tpl_asset < 0x10000ull) {
        VirtualFree(mem, 0, MEM_RELEASE);
        return 0;
    }

    uint8_t as_buf[kAsMax]{};
    if (!seh_read(static_cast<uintptr_t>(tpl_asset), as_buf, kAsMax)) {
        VirtualFree(mem, 0, MEM_RELEASE);
        return 0;
    }
    // Truncate before the next metadata record header (type 0x10, 0xA0 0xAA 0xAA marker).
    size_t alen = kAsMax;
    for (size_t k = 12; k + 5 <= kAsMax; ++k) {
        if (as_buf[k] == 0x10 && as_buf[k + 2] == 0xA0 && as_buf[k + 3] == 0xAA && as_buf[k + 4] == 0xAA) {
            alen = k;
            break;
        }
    }
    // Stamp station hash at +0x08 and clear stock track-list refs (+0x38..alen) so no stock audio plays.
    std::memcpy(as_buf + 0x08, &station_hash, 4);
    std::memset(as_buf + 0x38, 0, 4);
    if (alen > 0x48) {
        std::memset(as_buf + 0x3C, 0, 4);
        std::memset(as_buf + 0x40, 0, alen - 0x40);
    }
    std::memcpy(mem + kAsOff, as_buf, alen);

    uint64_t new_asset = clone + kAsOff;
    std::memcpy(mem + kOffStAsset, &new_asset, 8);
    std::memset(mem + 0x368, 0, 0x38);
    uint64_t gp = genre_ptr;
    std::memcpy(mem + kOffStGenre, &gp, 8);

    // +0x3A0 = -1.0 (double), clear runtime track/bag counts (+0x3C0/+0x3D8), +0x61C = no physical wave slot.
    uint64_t neg_one = 0xBFF0000000000000ull;
    std::memcpy(mem + 0x3A0, &neg_one, 8);
    std::memcpy(mem + 0x3C0, &z64, 8);
    std::memcpy(mem + 0x3D8, &z64, 8);
    std::memset(mem + 0x3E7, 0, 0x60A - 0x3E7);
    uint32_t no_slot = 0xFFFFFFFFu;
    std::memcpy(mem + 0x61C, &no_slot, 4);

    return clone;
}

}

bool install_window_hook(LogFn log) {
    if (g_window_hooked.load(std::memory_order_acquire)) return true;
    uintptr_t base = current_game_base();
    if (!base) return false;
    bool ok = install_minhook_checked(
        base + kListWindowFnRva,
        kListWindowPrologue,
        sizeof(kListWindowPrologue),
        reinterpret_cast<void*>(&detour_list_window),
        reinterpret_cast<void**>(&g_orig_list_window),
        "wheel_window",
        log);
    if (ok) {
        g_window_hooked.store(true, std::memory_order_release);
    }
    return ok;
}

int available_slots() noexcept {
    return g_window_hooked.load(std::memory_order_acquire) ? core::kMaxCustomStations : kMaxNoHook;
}

bool inject_stations(const std::vector<core::StationConfig>& stations, LogFn log) {
    if (g_injected_count.load(std::memory_order_acquire) > 0) return true;
    if (stations.empty()) return false;

    uintptr_t radio = get_radio_obj();
    if (!radio) return false;

    uint32_t count = 0;
    uint32_t wheel = 0;
    uint64_t cur = 0;
    if (!seh_read_u32(radio + kOffCount, count) ||
        !seh_read_u32(radio + kOffWheel, wheel) ||
        !seh_read_u64(radio + kOffCur, cur)) {
        return false;
    }
    if (count < 100 || count > 250 || wheel < 5 || wheel > count) {
        return false;
    }

    // Pick an idle wheel station whose 4 internal self-pointers confirm the 1.0.2.1 audRadioStation layout.
    uintptr_t tpl = 0;
    for (uint32_t i = 1; i < wheel; ++i) {
        uint64_t s = 0;
        if (!seh_read_u64(radio + kOffList + i * 8u, s) || s < 0x10000ull || s == cur) continue;
        uint64_t p0 = 0, p18 = 0, p190 = 0, p268 = 0;
        if (seh_read_u64(static_cast<uintptr_t>(s), p0) && p0 == s &&
            seh_read_u64(static_cast<uintptr_t>(s + 0x18), p18) && p18 == s + 0x20 &&
            seh_read_u64(static_cast<uintptr_t>(s + 0x190), p190) && p190 == s + 0x198 &&
            seh_read_u64(static_cast<uintptr_t>(s + 0x268), p268) && p268 == s + 0x270) {
            tpl = static_cast<uintptr_t>(s);
            break;
        }
    }
    if (!tpl) {
        if (log) log("wheel_inject: no valid template station found");
        return false;
    }
    g_template_station = tpl;
    uint64_t tgenre = 0;
    if (seh_read_u64(tpl + kOffStGenre, tgenre)) {
        g_template_genre = static_cast<uintptr_t>(tgenre);
    }

    int max_slots = available_slots();
    int to_add = static_cast<int>(stations.size());
    if (to_add > max_slots) to_add = max_slots;
    if (static_cast<int>(count) + to_add >= 255) {
        to_add = 254 - static_cast<int>(count);
    }
    if (to_add <= 0) return false;

    int injected = 0;
    for (int i = 0; i < to_add; ++i) {
        const core::StationConfig& st = stations[i];
        uintptr_t gp = resolve_genre_ptr(radio, wheel, st.world_genre);
        uintptr_t clone = clone_station(tpl, st.station_hash, gp);
        if (!clone) break;

        // Insert at list[wheel] and shift off-wheel stations up by one so wheel stations stay contiguous.
        for (uint32_t k = count; k > wheel; --k) {
            uint64_t prev = 0;
            seh_read_u64(radio + kOffList + (k - 1) * 8u, prev);
            seh_write(radio + kOffList + k * 8u, &prev, 8);
        }
        uint64_t ptr64 = static_cast<uint64_t>(clone);
        seh_write(radio + kOffList + wheel * 8u, &ptr64, 8);
        ++count;
        ++wheel;
        seh_write(radio + kOffCount, &count, 4);
        seh_write(radio + kOffWheel, &wheel, 4);
        uint8_t dirty = 1;
        seh_write(radio + kOffChange, &dirty, 1);

        upsert_ui_record(radio, st.station_hash, st.station_hash, st.logo_key);

        g_stations[injected] = clone;
        g_hashes[injected] = st.station_hash;
        g_logos[injected] = st.logo_key;
        g_genres[injected] = gp;
        ++injected;
    }

    g_injected_count.store(injected, std::memory_order_release);
    if (log) log("wheel_inject: %d stations injected into wheel (wheel total=%u)", injected, wheel);
    return injected > 0;
}

void keep_genres(const std::vector<core::StationConfig>& stations, LogFn) {
    int n = g_injected_count.load(std::memory_order_acquire);
    if (n <= 0) return;
    uintptr_t radio = get_radio_obj();
    if (!radio) return;
    uint32_t wheel = 0;
    if (!seh_read_u32(radio + kOffWheel, wheel)) return;

    for (int i = 0; i < n && i < static_cast<int>(stations.size()); ++i) {
        uintptr_t st_ptr = g_stations[i];
        if (!st_ptr) continue;
        uintptr_t want = resolve_genre_ptr(radio, wheel, stations[i].world_genre);
        g_genres[i] = want;
        uint64_t cur = 0;
        if (seh_read_u64(st_ptr + kOffStGenre, cur) && cur != want) {
            uint64_t v = want;
            seh_write(st_ptr + kOffStGenre, &v, 8);
        }
    }
}

void update_logo(int index, uint64_t asset_key, LogFn) {
    int n = g_injected_count.load(std::memory_order_acquire);
    if (index < 0 || index >= n) return;
    uintptr_t radio = get_radio_obj();
    if (!radio) return;
    g_logos[index] = asset_key;
    upsert_ui_record(radio, g_hashes[index], g_hashes[index], asset_key);
}

int injected_count() noexcept {
    return g_injected_count.load(std::memory_order_acquire);
}

uintptr_t station_ptr(int index) noexcept {
    if (index < 0 || index >= g_injected_count.load(std::memory_order_acquire)) return 0;
    return g_stations[index];
}

void* station_settings(int index) noexcept {
    uintptr_t ptr = station_ptr(index);
    if (!ptr) return nullptr;
    return reinterpret_cast<void*>(ptr + kAsOff);
}

uint32_t station_hash(uintptr_t station_ptr) noexcept {
    if (station_ptr < 0x10000u) return 0;
    uint64_t asset = 0;
    if (!seh_read_u64(station_ptr + kOffStAsset, asset) || asset < 0x10000ull) return 0;
    uint32_t h = 0;
    seh_read_u32(static_cast<uintptr_t>(asset + 0x08), h);
    return h;
}

bool station_on_wheel(uintptr_t station_ptr) noexcept {
    if (station_ptr < 0x10000u) return false;
    uintptr_t radio = get_radio_obj();
    if (!radio) return false;
    uint32_t wheel = 0;
    if (!seh_read_u32(radio + kOffWheel, wheel) || wheel > 256) return false;
    for (uint32_t i = 0; i < wheel; ++i) {
        uint64_t s = 0;
        if (seh_read_u64(radio + kOffList + i * 8u, s) && s == station_ptr) return true;
    }
    return false;
}

uintptr_t station_by_settings(void* settings) noexcept {
    if (!settings) return 0;
    uintptr_t target = reinterpret_cast<uintptr_t>(settings);
    int n = g_injected_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        if (g_stations[i] && g_stations[i] + kAsOff == target) {
            return g_stations[i];
        }
    }
    return 0;
}

uintptr_t template_station() noexcept {
    return g_template_station;
}

int index_of_ptr(uintptr_t station_ptr) noexcept {
    if (!station_ptr) return -1;
    int n = g_injected_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        if (g_stations[i] == station_ptr) return i;
    }
    return -1;
}

std::vector<StockStation> enumerate_stock_stations() {
    std::vector<StockStation> out;
    uintptr_t radio = get_radio_obj();
    if (!radio) return out;

    uint32_t count = 0;
    uint32_t wheel = 0;
    if (!seh_read_u32(radio + kOffCount, count) || !seh_read_u32(radio + kOffWheel, wheel)) {
        return out;
    }
    if (count == 0 || count > 256) return out;

    uint64_t tab = 0;
    uint16_t tab_cnt = 0;
    bool has_tab = seh_read_u64(radio + kOffTab, tab) &&
                   seh_read_u16(radio + kOffTabCnt, tab_cnt) &&
                   tab >= 0x10000ull && tab_cnt <= 1024;

    auto find_label = [&](uint32_t st_hash) noexcept -> uint32_t {
        if (!has_tab) return st_hash;
        for (uint16_t i = 0; i < tab_cnt; ++i) {
            uint32_t h = 0;
            uintptr_t entry = static_cast<uintptr_t>(tab + i * 0x18u);
            if (seh_read_u32(entry, h) && h == st_hash) {
                uint32_t lbl = 0;
                if (seh_read_u32(entry + 4, lbl) && lbl != 0) return lbl;
                return st_hash;
            }
        }
        return st_hash;
    };

    std::unordered_set<uint32_t> seen;
    out.reserve(wheel);
    for (uint32_t i = 0; i < count; ++i) {
        uint64_t s = 0;
        if (!seh_read_u64(radio + kOffList + i * 8u, s) || s < 0x10000ull) continue;
        uintptr_t ptr = static_cast<uintptr_t>(s);
        if (index_of_ptr(ptr) >= 0) continue;
        uint32_t h = station_hash(ptr);
        if (h == 0 || !seen.insert(h).second) continue;

        StockStation info;
        info.ptr = ptr;
        info.hash = h;
        info.label_hash = find_label(h);
        info.on_wheel = (i < wheel);
        out.push_back(info);
    }
    return out;
}

}
