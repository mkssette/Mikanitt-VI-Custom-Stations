#include "game/native_audio.hpp"
#include "game/wheel_inject.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>

namespace mikavistation::game::native_audio {

namespace {

// GTA VI 1.0.2.1 audio vtables, globals, and hook target RVAs
constexpr uintptr_t kPlayerVtRva = 0x61DA120;  // track player vtable (slot 0 verified against kPlayerVt0Rva)
constexpr uintptr_t kPlayerVt0Rva = 0x807B80;
constexpr uintptr_t kXApuDecVtRva = 0x65F4730; // XAPU stream decoder vtable (slot 5 == kDecPumpRva, swapped per voice)
constexpr uintptr_t kSlotTableRva = 0xA9246E8; // global wave-slot array ptr (stride 0x868)

constexpr uintptr_t kVoiceStartRva = 0x7FC70;    // voice start: hijacks decoder vtable on our synthetic song IDs
constexpr uintptr_t kDecPumpRva = 0x4E641F0;     // decoder vtable[5] pump: replaced by detour_dec_pump
constexpr uintptr_t kRingWriteRva = 0x4E64F00;   // commits stereo s16 PCM frames into the voice's internal ring
constexpr uintptr_t kCacheGetRva = 0x11CA840;    // streaming block cache lookup: key = (block << 32) | song_id
constexpr uintptr_t kTrackStartRva = 0x245BA80;  // radio track player start
constexpr uintptr_t kIdNameRva = 0x4E66290;      // audio metadata id -> name hash
constexpr uintptr_t kIdRefRva = 0x4DD3330;       // audio metadata id -> (chunk << 24 | offset) ref
constexpr uintptr_t kRefRecRva = 0x4DD3390;      // audio metadata ref -> record ptr (0xFE chunk = ours)
constexpr uintptr_t kIdRecRva = 0x4E7E150;       // audio metadata id -> record ptr
constexpr uintptr_t kBagCheckRva = 0xD6AEB0;     // station category shuffle-bag check (+0x3D0)
constexpr uintptr_t kStoreRva = 0x4DDB100;
constexpr uintptr_t kAllocRva = 0x4F97130;       // 16-byte aligned game heap alloc (freed by engine station clear 0x2430EE0)

constexpr uint8_t kVoiceStartPro[12] = {0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x68, 0x8B, 0x81, 0x14, 0x01};
constexpr uint8_t kDecPumpPro[12] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28};
constexpr uint8_t kRingWritePro[12] = {0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x58, 0x45, 0x85, 0xC0, 0x0F};
constexpr uint8_t kCacheGetPro[12] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48};
constexpr uint8_t kTrackStartPro[12] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53};
constexpr uint8_t kIdNamePro[12] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x83, 0xF9, 0xFD, 0x77, 0x2C, 0xB8};
constexpr uint8_t kIdRefPro[12] = {0x56, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x89, 0xD6, 0x48, 0x8D, 0x54, 0x24};
constexpr uint8_t kRefRecPro[12] = {0x8D, 0x42, 0x02, 0x83, 0xF8, 0x03, 0x73, 0x03, 0x31, 0xC0, 0xC3, 0x0F};
constexpr uint8_t kIdRecPro[12] = {0x56, 0x48, 0x83, 0xEC, 0x40, 0x44, 0x88, 0x4C, 0x24, 0x28, 0x44, 0x89};
constexpr uint8_t kBagCheckPro[12] = {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x38, 0x48, 0x85, 0xD2};
constexpr uint8_t kStorePro[12] = {0x48, 0x63, 0xC1, 0x48, 0x8D, 0x15, 0x96, 0x32, 0x87, 0x02, 0x48, 0x8B};
constexpr uint8_t kAllocPro[12] = {0xBA, 0x10, 0x00, 0x00, 0x00, 0xE9, 0x36, 0x50, 0xE0, 0xFF, 0xCC, 0xCC};

// Synthetic audio metadata ranges (chunk 0xFE refs, store 2 IDs) so custom stations never collide with stock assets.
constexpr uint32_t kCategory = 0x2BE42A81u;       // primary music show category key
constexpr uint32_t kOtherCategory = 0xF2E0DEB8u;  // secondary empty category key
constexpr uint32_t kShowCategoryId = 0x002000B2u;
constexpr uint32_t kBuckets = 11;                 // stock hash-table bucket count at station +0x3B8 / +0x3D0
constexpr uint32_t kBlocks = 0xA5;                // 165 virtual 512 KiB stream blocks per synthetic ADAT song
constexpr uint32_t kSongBase = 0xFF7Eu;           // synthetic 16-bit song IDs: 0xFF7E + station_idx
constexpr uint32_t kIdBase = 0x002FFE94u;         // 4 contiguous IDs per station: list, track, sound, wave
constexpr uint32_t kNameBase = 0x5C0570DEu;

// Record byte offsets within each station's 4 KiB synthetic metadata page (g_rec_pages + (idx << 12)).
constexpr uint32_t kPartSound = 0x100; // type 0x08 streaming sound
constexpr uint32_t kPartWave = 0x119;  // embedded type 0x0C wave part inside sound
constexpr uint32_t kPartList = 0x200;  // type 0x02 track list
constexpr uint32_t kPartTrack = 0x240; // type 0x0F track
constexpr uint32_t kPartShow = 0x300;  // type 0x11 show

constexpr size_t kMaxVoices = 128;

using CacheGetFn = void*(__fastcall*)(void* cache, uint64_t key, uint32_t a3, uint32_t a4, uint8_t prio);
using IdNameFn = bool(__fastcall*)(uint32_t id, uint32_t* name);
using IdRefFn = void(__fastcall*)(uint32_t id, uint32_t* ref);
using RefRecFn = uint8_t*(__fastcall*)(void* store, uint32_t ref);
using IdRecFn = uint8_t*(__fastcall*)(void* store, uint32_t id, uint32_t type, uint8_t flag);
using BagCheckFn = void*(__fastcall*)(void* station, uint8_t* track);
using TrackStartFn = uint64_t(__fastcall*)(void* player, uint64_t sound_id, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8);
using VoiceStartFn = uint64_t(__fastcall*)(void* voice, void* a2, void* a3, void* a4);
using RingWriteFn = uint32_t(__fastcall*)(void* ring, const void* data, uint32_t bytes, uint32_t section, uint8_t commit);
using Fn4 = uint64_t(__fastcall*)(void* dec, void* a2, void* a3, void* a4);
using StoreFn = void*(__fastcall*)(int store_idx);
using AllocFn = uint8_t*(__fastcall*)(size_t n);

struct StationIds {
    uint16_t song;
    uint32_t list;
    uint32_t track;
    uint32_t sound;
    uint32_t wave;
    uint32_t sound_name;
    uint32_t wave_name;
    uint32_t track_name;
    uint32_t list_name;
};

struct ActiveVoice {
    void* dec = nullptr;
    void* voice = nullptr;
    int station = -1;
    uint64_t cursor = 0;
    uint32_t total = 0;
    bool primed = false;
    bool is_merged = false;
    uint32_t stock_hash = 0;
    bool eof_signaled = false;
    uint64_t eof_ms = 0;
    bool skip_sent = false;
};

struct PendingMerged {
    uint16_t song_id = 0;
    int feed_index = -1;
    uint32_t stock_hash = 0;
    int merge_chance = 0;
    uint64_t ts_ms = 0;
};

struct alignas(16) CacheBlock {
    uint8_t bytes[0xB0];
};

audio::AudioBus* g_bus = nullptr;
std::atomic<bool> g_installed{false};
std::atomic<bool> g_reader_running{false};
std::thread g_reader_thread;

CacheGetFn g_orig_cache_get = nullptr;
IdNameFn g_orig_id_name = nullptr;
IdRefFn g_orig_id_ref = nullptr;
RefRecFn g_orig_ref_rec = nullptr;
IdRecFn g_orig_id_rec = nullptr;
BagCheckFn g_orig_bag_check = nullptr;
TrackStartFn g_orig_track_start = nullptr;
VoiceStartFn g_orig_voice_start = nullptr;
RingWriteFn g_ring_write = nullptr;
StoreFn g_store_fn = nullptr;
AllocFn g_game_alloc = nullptr;

std::mutex g_merged_mutex;
std::array<MergedBinding, core::kMaxCustomStations> g_merged_bindings{};
std::atomic<int> g_merged_count{0};
MergedEventFn g_merged_event = nullptr;
std::array<PendingMerged, 32> g_pending_merged{};
size_t g_pending_pos = 0;
std::array<std::atomic<bool>, core::kMaxCustomStations> g_merged_audible{};
std::atomic<uint32_t> g_pending_skip_hash{0};
std::atomic<uint32_t> g_merge_rng{0x9E3779B9u};

uint64_t g_my_dec_vt[64]{};
Fn4 g_orig_dec_dtor = nullptr;
uintptr_t g_orig_dec_vt_addr = 0;

std::array<StationIds, core::kMaxCustomStations> g_ids{};
uint8_t* g_rec_pages = nullptr;
uint8_t* g_hdr_buf = nullptr;
uint8_t* g_blk_data = nullptr;
CacheBlock* g_hdr_blks = nullptr;
CacheBlock* g_data_blks = nullptr;

std::array<uintptr_t, core::kMaxCustomStations> g_table_installed{};
std::array<bool, core::kMaxCustomStations> g_bag_cloned{};

std::mutex g_voices_mutex;
std::array<ActiveVoice, kMaxVoices> g_voices{};

// Encodes a metadata ref in unused chunk 0xFE: [31:24]=0xFE, [23:12]=station idx, [11:0]=part offset.
uint32_t ref_of(int idx, uint32_t part) noexcept {
    return 0xFE000000u | (static_cast<uint32_t>(idx) << 12) | (part & 0xFFFu);
}

uint8_t* rec_page(int idx) noexcept {
    return g_rec_pages + (static_cast<size_t>(idx) << 12);
}

bool build_synthetic_assets() {
    g_rec_pages = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, static_cast<size_t>(core::kMaxCustomStations) * 0x1000u, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_hdr_buf = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x6000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_blk_data = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 0x80000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_hdr_blks = static_cast<CacheBlock*>(
        VirtualAlloc(nullptr, sizeof(CacheBlock) * core::kMaxCustomStations, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    g_data_blks = static_cast<CacheBlock*>(
        VirtualAlloc(nullptr, sizeof(CacheBlock) * core::kMaxCustomStations * kBlocks, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    if (!g_rec_pages || !g_hdr_buf || !g_blk_data || !g_hdr_blks || !g_data_blks) {
        return false;
    }

    // Synthetic ADAT ("TADA"/0x54414441) header + 0xA5 seek entries (stride 0x2CA600 samples) served from RAM.
    const uint32_t hdr_head[18] = {
        0x54414441u, 0xFF250001u, 0x00000002u, 0x00000048u,
        0x00030000u, 0x04408737u, 0x00000000u, 0xE38FAA84u,
        0x60000000u, 0x29B3F224u, 0xC00002DCu, 0x48000001u,
        0x00002290u, 0x55524100u, 0x40000048u, 0xA3000029u,
        0x000002F8u, 0xBD000000u
    };
    std::memcpy(g_hdr_buf, hdr_head, sizeof(hdr_head));
    for (uint32_t b = 0; b < kBlocks; ++b) {
        uint32_t off = b * 0x2CA600u;
        std::memcpy(g_hdr_buf + 0x48 + b * 4, &off, 4);
    }
    const uint32_t hdr_tail[7] = {
        kBlocks, 0x80000u, 1u, 0x09B3F224u, 0x1CB0D940u, 0xBB80FF9Au, 0xFFFF020Bu
    };
    std::memcpy(g_hdr_buf + 0x2DC, hdr_tail, sizeof(hdr_tail));

    uint32_t* bh = reinterpret_cast<uint32_t*>(g_blk_data);
    bh[0] = 0xFFFFFFFFu;
    bh[1] = 0xFEu;
    bh[3] = 0x2CA600u;
    for (uint32_t i = 0; i < 0xFEu; ++i) {
        bh[6 + i] = i * (0x2CA600u / 0xFEu);
    }

    const uint8_t sound_tpl[0x2E] = {
        0x08, 0x0B, 0x00, 0x01, 0x02, 0xAA, 0xAA, 0xAA,
        0xAA, 0xAA, 0xA8, 0xAA, 0xAA, 0x00, 0x00, 0x43,
        0x82, 0x4C, 0x00, 0x0C, 0x01, 0x00, 0x00, 0x00,
        0x00, 0x0C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x24,
        0xF2, 0xB3, 0x69, 0x00, 0x00, 0x02, 0x23, 0xB4,
        0x12, 0x00, 0x24, 0xB4, 0x12, 0x00
    };

    for (int i = 0; i < core::kMaxCustomStations; ++i) {
        uint32_t a = static_cast<uint32_t>(i) * 4u;
        StationIds& k = g_ids[i];
        k.song = static_cast<uint16_t>(kSongBase + i);
        k.list = kIdBase + a;
        k.track = kIdBase + a + 1;
        k.sound = kIdBase + a + 2;
        k.wave = kIdBase + a + 3;
        k.sound_name = kNameBase + a;
        k.wave_name = kNameBase + a + 1;
        k.track_name = kNameBase + a + 2;
        k.list_name = kNameBase + a + 3;

        uint8_t* page = rec_page(i);

        uint8_t* snd = page + kPartSound;
        std::memcpy(snd, sound_tpl, sizeof(sound_tpl));
        std::memcpy(snd + 0x15, &k.wave, 4);
        std::memcpy(snd + 0x1B, &k.song, 2);

        uint8_t* lst = page + kPartList;
        uint32_t l0 = 0xAAAAAA02u, l1 = 0xAAu, l2 = 1u;
        std::memcpy(lst + 0x00, &l0, 4);
        std::memcpy(lst + 0x04, &l1, 4);
        std::memcpy(lst + 0x08, &l2, 4);
        std::memcpy(lst + 0x0C, &k.track, 4);

        uint8_t* trk = page + kPartTrack;
        uint32_t t0 = 0xAAAAAA0Fu, t1 = 0xAAu, t4 = 0xFFFFFFFFu;
        std::memcpy(trk + 0x00, &t0, 4);
        std::memcpy(trk + 0x04, &t1, 4);
        std::memcpy(trk + 0x08, &k.track_name, 4);
        std::memcpy(trk + 0x0C, &k.sound, 4);
        std::memcpy(trk + 0x10, &t4, 4);

        uint8_t* shw = page + kPartShow;
        uint32_t s0 = 0xAA800011u, s1 = 0xAAu, s2 = kShowCategoryId, s4 = 0x00000A00u;
        std::memcpy(shw + 0x00, &s0, 4);
        std::memcpy(shw + 0x04, &s1, 4);
        std::memcpy(shw + 0x08, &s2, 4);
        std::memcpy(shw + 0x10, &s4, 4);
        std::memcpy(shw + 0x44, &k.list, 4);

        // Cache block (0xB0 B): +0x04 key ((block<<32)|song), +0x0C state=4 (loaded), +0x8C refcount, +0xA0 data ptr.
        uint8_t* hb = g_hdr_blks[i].bytes;
        uint32_t f0 = 0x00C00000u;
        uint64_t hkey = (0xFFFFFFFFull << 32) | k.song;
        uint32_t loaded = 4u;
        uint32_t v80 = 0x80u;
        uint32_t v10 = 0x10u;
        uint32_t neg1 = 0xFFFFFFFFu;
        uint32_t hsz = 0x6000u;
        uint32_t rc = 0x100000u;
        uint64_t hptr = reinterpret_cast<uint64_t>(g_hdr_buf);
        uint32_t tail_flag = 0x080081FFu;
        std::memcpy(hb + 0x00, &f0, 4);
        std::memcpy(hb + 0x04, &hkey, 8);
        std::memcpy(hb + 0x0C, &loaded, 4);
        std::memcpy(hb + 0x10, &v80, 4);
        std::memcpy(hb + 0x18, &v10, 4);
        std::memcpy(hb + 0x20, &neg1, 4);
        std::memcpy(hb + 0x30, &hsz, 4);
        std::memcpy(hb + 0x38, &hsz, 4);
        std::memcpy(hb + 0x50, &hsz, 4);
        std::memcpy(hb + 0x58, &hsz, 4);
        std::memcpy(hb + 0x70, &neg1, 4);
        std::memcpy(hb + 0x80, &neg1, 4);
        std::memcpy(hb + 0x84, &neg1, 4);
        std::memcpy(hb + 0x8C, &rc, 4);
        std::memcpy(hb + 0x94, &hsz, 4);
        std::memcpy(hb + 0xA0, &hptr, 8);
        std::memcpy(hb + 0xA8, &tail_flag, 4);

        for (uint32_t b = 0; b < kBlocks; ++b) {
            uint8_t* db = g_data_blks[static_cast<size_t>(i) * kBlocks + b].bytes;
            uint64_t dkey = (static_cast<uint64_t>(b) << 32) | k.song;
            uint32_t off2290 = 0x2290u;
            uint32_t dsz = 0x80000u;
            uint64_t dptr = reinterpret_cast<uint64_t>(g_blk_data);
            std::memcpy(db + 0x04, &dkey, 8);
            std::memcpy(db + 0x0C, &loaded, 4);
            std::memcpy(db + 0x8C, &rc, 4);
            std::memcpy(db + 0x90, &off2290, 4);
            std::memcpy(db + 0x98, &dsz, 4);
            std::memcpy(db + 0xA0, &dptr, 8);
        }
    }
    return true;
}

bool decode_our_id(uint32_t id, int& out_idx, int& out_kind) noexcept {
    if (id < kIdBase) return false;
    uint32_t delta = id - kIdBase;
    uint32_t idx = delta >> 2;
    if (idx >= static_cast<uint32_t>(core::kMaxCustomStations)) return false;
    out_idx = static_cast<int>(idx);
    out_kind = static_cast<int>(delta & 3u);
    return true;
}

uint32_t part_for_kind(int kind) noexcept {
    switch (kind) {
        case 0: return kPartList;
        case 1: return kPartTrack;
        case 2: return kPartSound;
        default: return kPartWave;
    }
}

void* __fastcall detour_cache_get(void* cache, uint64_t key, uint32_t a3, uint32_t a4, uint8_t prio) {
    uint32_t song = static_cast<uint32_t>(key & 0xFFFFFFFFu);
    uint32_t blk = static_cast<uint32_t>(key >> 32);
    if (song >= kSongBase && song < kSongBase + static_cast<uint32_t>(core::kMaxCustomStations)) {
        int idx = static_cast<int>(song - kSongBase);
        uint32_t rc = 0x100000u;
        if (blk == 0xFFFFFFFFu) {
            std::memcpy(g_hdr_blks[idx].bytes + 0x8C, &rc, 4);
            return g_hdr_blks[idx].bytes;
        }
        if (blk < kBlocks) {
            uint8_t* db = g_data_blks[static_cast<size_t>(idx) * kBlocks + blk].bytes;
            std::memcpy(db + 0x8C, &rc, 4);
            return db;
        }
    }
    return g_orig_cache_get(cache, key, a3, a4, prio);
}

bool __fastcall detour_id_name(uint32_t id, uint32_t* name) {
    int idx = 0, kind = 0;
    if (decode_our_id(id, idx, kind) && name) {
        const StationIds& k = g_ids[idx];
        switch (kind) {
            case 0: *name = k.list_name; break;
            case 1: *name = k.track_name; break;
            case 2: *name = k.sound_name; break;
            default: *name = k.wave_name; break;
        }
        return true;
    }
    return g_orig_id_name(id, name);
}

void __fastcall detour_id_ref(uint32_t id, uint32_t* ref) {
    int idx = 0, kind = 0;
    if (decode_our_id(id, idx, kind) && ref) {
        *ref = ref_of(idx, part_for_kind(kind));
        return;
    }
    g_orig_id_ref(id, ref);
}

uint8_t* __fastcall detour_ref_rec(void* store, uint32_t ref) {
    if ((ref >> 24) == 0xFEu && g_rec_pages) {
        int idx = static_cast<int>((ref >> 12) & 0xFFFu);
        uint32_t part = ref & 0xFFFu;
        if (idx >= 0 && idx < core::kMaxCustomStations && part < 0xF00u) {
            return rec_page(idx) + part;
        }
    }
    return g_orig_ref_rec(store, ref);
}

uint8_t* __fastcall detour_id_rec(void* store, uint32_t id, uint32_t type, uint8_t flag) {
    int idx = 0, kind = 0;
    if (decode_our_id(id, idx, kind) && g_rec_pages) {
        return rec_page(idx) + part_for_kind(kind);
    }
    return g_orig_id_rec(store, id, type, flag);
}

// Builds station+0x3B8 track table using the game's allocator so engine teardown (0x2430EE0) can free it safely.
bool install_station_track_table(int idx, uintptr_t st_ptr) {
    if (!g_game_alloc || !g_rec_pages) return false;
    uint8_t* buckets = g_game_alloc(sizeof(uint64_t) * kBuckets);
    uint8_t* node_a = g_game_alloc(0x18);
    uint8_t* val_a = g_game_alloc(0x28);
    uint8_t* entries_a = g_game_alloc(0x10);
    uint8_t* node_b = g_game_alloc(0x18);
    uint8_t* val_b = g_game_alloc(0x28);
    if (!buckets || !node_a || !val_a || !entries_a || !node_b || !val_b) return false;

    std::memset(buckets, 0, sizeof(uint64_t) * kBuckets);
    std::memset(node_a, 0, 0x18);
    std::memset(val_a, 0, 0x28);
    std::memset(entries_a, 0, 0x10);
    std::memset(node_b, 0, 0x18);
    std::memset(val_b, 0, 0x28);

    uint64_t show_ptr = reinterpret_cast<uint64_t>(rec_page(idx) + kPartShow);
    std::memcpy(entries_a, &show_ptr, 8);

    uint32_t one = 1u;
    uint64_t eptr = reinterpret_cast<uint64_t>(entries_a);
    std::memcpy(val_a + 0x00, &one, 4);
    std::memcpy(val_a + 0x04, &one, 4);
    std::memcpy(val_a + 0x08, &eptr, 8);

    uint32_t key_a = kCategory;
    uint64_t va_ptr = reinterpret_cast<uint64_t>(val_a);
    std::memcpy(node_a + 0x00, &key_a, 4);
    std::memcpy(node_a + 0x08, &va_ptr, 8);

    uint32_t key_b = kOtherCategory;
    uint64_t vb_ptr = reinterpret_cast<uint64_t>(val_b);
    std::memcpy(node_b + 0x00, &key_b, 4);
    std::memcpy(node_b + 0x08, &vb_ptr, 8);

    uint64_t* bslots = reinterpret_cast<uint64_t*>(buckets);
    uint32_t ba = key_a % kBuckets;
    uint32_t bb = key_b % kBuckets;
    bslots[ba] = reinterpret_cast<uint64_t>(node_a);
    if (bb == ba) {
        uint64_t nb_ptr = reinterpret_cast<uint64_t>(node_b);
        std::memcpy(node_a + 0x10, &nb_ptr, 8);
    } else {
        bslots[bb] = reinterpret_cast<uint64_t>(node_b);
    }

    uint64_t bptr = reinterpret_cast<uint64_t>(buckets);
    uint32_t bcnt = kBuckets;
    uint32_t ncnt = 2u;
    seh_write(st_ptr + 0x3B8, &bptr, 8);
    seh_write(st_ptr + 0x3C0, &bcnt, 4);
    seh_write(st_ptr + 0x3C8, &ncnt, 4);
    g_table_installed[idx] = bptr;
    return true;
}

// Deep-copies the template station's +0x3D0 shuffle bag in game heap and rebases ring/used slot pointers.
bool clone_shuffle_bag_for_station(int idx, uintptr_t st_ptr) {
    if (!g_game_alloc) return false;
    uintptr_t tpl = wheel::template_station();
    if (!tpl) return false;

    uint64_t src_buckets = 0;
    uint32_t src_bcnt = 0;
    if (!seh_read_u64(tpl + 0x3D0, src_buckets) || !seh_read_u32(tpl + 0x3D8, src_bcnt)) return false;
    if (src_buckets < 0x10000ull || src_bcnt == 0 || src_bcnt > 64) return false;

    uint64_t found_val = 0;
    for (uint32_t b = 0; b < src_bcnt && !found_val; ++b) {
        uint64_t node = 0;
        seh_read_u64(static_cast<uintptr_t>(src_buckets + b * 8u), node);
        int guard = 0;
        while (node > 0x10000ull && guard++ < 32) {
            uint32_t key = 0;
            uint64_t vptr = 0;
            uint64_t next = 0;
            if (!seh_read_u32(static_cast<uintptr_t>(node), key) ||
                !seh_read_u64(static_cast<uintptr_t>(node + 8), vptr) ||
                !seh_read_u64(static_cast<uintptr_t>(node + 16), next)) {
                break;
            }
            if (key == kCategory && vptr > 0x10000ull) {
                found_val = vptr;
                break;
            }
            node = next;
        }
    }
    if (!found_val) return false;

    uint8_t src_val[0x68]{};
    if (!seh_read(static_cast<uintptr_t>(found_val), src_val, sizeof(src_val))) return false;

    uint32_t cap = 0, ring = 0, cap2 = 0;
    uint64_t storage = 0, ring_ptrs = 0, used_ptrs = 0;
    std::memcpy(&cap, src_val + 0x04, 4);
    std::memcpy(&storage, src_val + 0x08, 8);
    std::memcpy(&ring, src_val + 0x10, 4);
    std::memcpy(&ring_ptrs, src_val + 0x20, 8);
    std::memcpy(&cap2, src_val + 0x28, 4);
    std::memcpy(&used_ptrs, src_val + 0x30, 8);
    if (cap == 0 || cap > 2048 || ring > 2048 || cap2 > 2048) return false;

    uint8_t* new_buckets = g_game_alloc(sizeof(uint64_t) * kBuckets);
    uint8_t* new_node = g_game_alloc(0x18);
    uint8_t* new_val = g_game_alloc(0x68);
    uint8_t* new_storage = g_game_alloc(static_cast<size_t>(cap) * 0x10u);
    uint8_t* new_ring = ring ? g_game_alloc(static_cast<size_t>(ring) * 8u) : nullptr;
    uint8_t* new_used = cap2 ? g_game_alloc(static_cast<size_t>(cap2) * 8u) : nullptr;
    if (!new_buckets || !new_node || !new_val || !new_storage) return false;

    std::memset(new_buckets, 0, sizeof(uint64_t) * kBuckets);
    std::memset(new_node, 0, 0x18);
    std::memcpy(new_val, src_val, sizeof(src_val));
    if (storage > 0x10000ull) {
        seh_read(static_cast<uintptr_t>(storage), new_storage, static_cast<size_t>(cap) * 0x10u);
    }

    auto rebase_ptrs = [&](uint8_t* dst, uint64_t src, uint32_t count) {
        if (!dst || !count || src < 0x10000ull) return;
        seh_read(static_cast<uintptr_t>(src), dst, static_cast<size_t>(count) * 8u);
        uint64_t* arr = reinterpret_cast<uint64_t*>(dst);
        uint64_t end = storage + static_cast<uint64_t>(cap) * 0x10u;
        for (uint32_t i = 0; i < count; ++i) {
            if (arr[i] >= storage && arr[i] < end) {
                arr[i] = reinterpret_cast<uint64_t>(new_storage) + (arr[i] - storage);
            }
        }
    };
    rebase_ptrs(new_ring, ring_ptrs, ring);
    rebase_ptrs(new_used, used_ptrs, cap2);

    uint64_t ns_ptr = reinterpret_cast<uint64_t>(new_storage);
    uint64_t nr_ptr = reinterpret_cast<uint64_t>(new_ring);
    uint64_t nu_ptr = reinterpret_cast<uint64_t>(new_used);
    std::memcpy(new_val + 0x08, &ns_ptr, 8);
    std::memcpy(new_val + 0x20, &nr_ptr, 8);
    std::memcpy(new_val + 0x30, &nu_ptr, 8);

    uint32_t key = kCategory;
    uint64_t nv_ptr = reinterpret_cast<uint64_t>(new_val);
    std::memcpy(new_node + 0x00, &key, 4);
    std::memcpy(new_node + 0x08, &nv_ptr, 8);
    reinterpret_cast<uint64_t*>(new_buckets)[key % kBuckets] = reinterpret_cast<uint64_t>(new_node);

    uint64_t nb_ptr = reinterpret_cast<uint64_t>(new_buckets);
    uint32_t bcnt = kBuckets;
    uint32_t ncnt = 1u;
    seh_write(st_ptr + 0x3D0, &nb_ptr, 8);
    seh_write(st_ptr + 0x3D8, &bcnt, 4);
    seh_write(st_ptr + 0x3E0, &ncnt, 4);
    g_bag_cloned[idx] = true;
    return true;
}

void* __fastcall detour_bag_check(void* station, uint8_t* track) {
    int idx = wheel::index_of_ptr(reinterpret_cast<uintptr_t>(station));
    if (idx >= 0 && !g_bag_cloned[idx]) {
        clone_shuffle_bag_for_station(idx, reinterpret_cast<uintptr_t>(station));
    }
    return g_orig_bag_check(station, track);
}

uintptr_t station_ptr_of_player(void* player) noexcept {
    if (!player) return 0;
    uintptr_t base = current_game_base();
    if (!base) return 0;
    uintptr_t p = reinterpret_cast<uintptr_t>(player);
    uint64_t vt = 0;
    if (!seh_read_u64(p, vt) || vt != static_cast<uint64_t>(base + kPlayerVtRva)) return 0;
    uint64_t slot = 0;
    if (!seh_read_u64(p + 0x78, slot) || slot < 0x10000ull) return 0;
    uint64_t st = 0;
    if (!seh_read_u64(static_cast<uintptr_t>(slot), st) || st < 0x10000ull) return 0;
    return static_cast<uintptr_t>(st);
}

uint16_t resolve_song_id_from_sound(uint32_t sound_id) noexcept {
    if (!g_orig_id_ref || !g_orig_ref_rec || !g_store_fn || sound_id == 0) return 0;
    uint32_t ref = 0xFFFFFFFFu;
    g_orig_id_ref(sound_id, &ref);
    if (ref == 0xFFFFFFFFu || ref == 0xFFFFFFFEu || (ref >> 24) == 0xFEu) return 0;
    void* store = g_store_fn(1);
    if (!store) return 0;
    uint8_t* rec = g_orig_ref_rec(store, ref);
    if (!rec) return 0;

    uint8_t buf[0x20]{};
    if (!seh_read(reinterpret_cast<uintptr_t>(rec), buf, sizeof(buf))) return 0;
    if (buf[0] == 0x08 && buf[0x19] == 0x0C) {
        uint16_t song = 0;
        std::memcpy(&song, buf + 0x1B, 2);
        return song;
    }
    if (buf[0] == 0x08 && buf[0x13] == 0x0C && buf[0x14] >= 1) {
        uint32_t wave_id = 0;
        std::memcpy(&wave_id, buf + 0x15, 4);
        if (wave_id != 0) {
            uint32_t wref = 0xFFFFFFFFu;
            g_orig_id_ref(wave_id, &wref);
            if (wref != 0xFFFFFFFFu && wref != 0xFFFFFFFEu && (wref >> 24) != 0xFEu) {
                uint8_t* wrec = g_orig_ref_rec(store, wref);
                uint8_t wbuf[8]{};
                if (wrec && seh_read(reinterpret_cast<uintptr_t>(wrec), wbuf, sizeof(wbuf)) && wbuf[0] == 0x0C) {
                    uint16_t song = 0;
                    std::memcpy(&song, wbuf + 2, 2);
                    return song;
                }
            }
        }
    }
    return 0;
}

uint32_t next_merge_rand() noexcept {
    uint32_t x = g_merge_rng.load(std::memory_order_relaxed);
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_merge_rng.store(x, std::memory_order_relaxed);
    return x;
}

uint64_t __fastcall detour_track_start(
    void* player, uint64_t sound_id, uint64_t a3, uint64_t a4,
    uint64_t a5, uint64_t a6, uint64_t a7, uint64_t a8) {
    if (g_merged_count.load(std::memory_order_acquire) > 0 && player) {
        uintptr_t st_ptr = station_ptr_of_player(player);
        if (st_ptr) {
            MergedBinding matched{};
            {
                std::lock_guard lock(g_merged_mutex);
                int n = g_merged_count.load(std::memory_order_relaxed);
                for (int i = 0; i < n; ++i) {
                    if (g_merged_bindings[i].station_ptr == st_ptr) {
                        matched = g_merged_bindings[i];
                        break;
                    }
                }
            }
            if (matched.feed_index >= 0 && matched.merge_chance > 0) {
                uint16_t sid = resolve_song_id_from_sound(static_cast<uint32_t>(sound_id));
                if (sid != 0) {
                    std::lock_guard lock(g_merged_mutex);
                    PendingMerged& slot = g_pending_merged[g_pending_pos++ & 31u];
                    slot.song_id = sid;
                    slot.feed_index = matched.feed_index;
                    slot.stock_hash = matched.station_hash;
                    slot.merge_chance = matched.merge_chance;
                    slot.ts_ms = GetTickCount64();
                }
            }
        }
    }
    return g_orig_track_start(player, sound_id, a3, a4, a5, a6, a7, a8);
}

uint64_t __fastcall detour_dec_dtor(void* dec, void* a2, void* a3, void* a4) {
    bool was_merged = false;
    int merged_st = -1;
    {
        std::lock_guard lock(g_voices_mutex);
        for (auto& v : g_voices) {
            if (v.dec == dec) {
                was_merged = v.is_merged;
                merged_st = v.station;
                v = ActiveVoice{};
                break;
            }
        }
    }
    if (was_merged && merged_st >= 0 && merged_st < core::kMaxCustomStations) {
        g_merged_audible[merged_st].store(false, std::memory_order_release);
        if (g_merged_event) {
            g_merged_event(merged_st, false);
        }
    }
    return g_orig_dec_dtor(dec, a2, a3, a4);
}

uint64_t __fastcall detour_dec_pump(void* dec, void*, void*, void*) {
    if (!g_bus || !g_ring_write || !dec) return 0;

    int st = -1;
    void* voice = nullptr;
    uint64_t cursor = 0;
    uint32_t total = 0;
    bool primed = false;
    bool is_merged = false;
    uint32_t stock_hash = 0;
    bool eof_signaled = false;
    uint64_t eof_ms = 0;
    bool skip_sent = false;

    {
        std::lock_guard lock(g_voices_mutex);
        for (const auto& v : g_voices) {
            if (v.dec == dec) {
                st = v.station;
                voice = v.voice;
                cursor = v.cursor;
                total = v.total;
                primed = v.primed;
                is_merged = v.is_merged;
                stock_hash = v.stock_hash;
                eof_signaled = v.eof_signaled;
                eof_ms = v.eof_ms;
                skip_sent = v.skip_sent;
                break;
            }
        }
    }
    if (st < 0 || st >= core::kMaxCustomStations) return 0;

    g_bus->note_heard(st);

    bool merged_done = is_merged && g_bus->is_eof(st) && (!primed || g_bus->reader_ahead(st, cursor) <= 0);

    // Wrap voice sample cursor (+0xAC) by a whole block multiple (0x2CA600) before end-of-song so the stream never stops.
    if (voice && total > 96000u * 40u) {
        if (merged_done) {
            seh_write(reinterpret_cast<uintptr_t>(voice) + 0xAC, &total, 4);
            uint64_t now = GetTickCount64();
            if (!eof_signaled) {
                eof_signaled = true;
                eof_ms = now;
            } else if (!skip_sent && stock_hash != 0 && now >= eof_ms && (now - eof_ms) >= 1200ull) {
                skip_sent = true;
                g_pending_skip_hash.store(stock_hash, std::memory_order_release);
            }
        } else {
            uint32_t ac = 0;
            uint32_t margin = is_merged ? (96000u * 15u) : (96000u * 20u);
            if (seh_read_u32(reinterpret_cast<uintptr_t>(voice) + 0xAC, ac) &&
                ac + margin >= total) {
                uint32_t wrapped = 0;
                if (is_merged) {
                    wrapped = total >> 2;
                } else {
                    uint32_t half = ((total / 2u) / 0x2CA600u) * 0x2CA600u;
                    wrapped = (half > 0 && ac >= half) ? (ac - half) : ac;
                }
                if (wrapped < ac) {
                    seh_write(reinterpret_cast<uintptr_t>(voice) + 0xAC, &wrapped, 4);
                }
            }
        }
    }

    // Decoder PCM ring at dec+0x100: +0x0C byte capacity, +0x38 -> state ptr whose +0x08 holds queued byte fill.
    uintptr_t ring = reinterpret_cast<uintptr_t>(dec) + 0x100;
    uint32_t cap = 0;
    uint64_t arr = 0;
    int32_t fill = 0;
    if (!seh_read_u32(ring + 0x0C, cap) ||
        !seh_read_u64(ring + 0x38, arr) || arr < 0x10000ull ||
        !seh_read(static_cast<uintptr_t>(arr + 8), &fill, sizeof(fill))) {
        return 0;
    }
    if (cap <= 0x400 || fill < 0 || static_cast<uint32_t>(fill) + 0x400 >= cap) return 0;

    uint32_t space = (cap - static_cast<uint32_t>(fill) - 0x400u) & ~3u;
    if (space > 0x5A00u) space = 0x5A00u;
    size_t max_frames = space >> 2;
    if (max_frames == 0) return 0;

    constexpr unsigned kCushionFrames = 14400;
    constexpr long long kFloorFrames = 2400;

    if (!primed) {
        cursor = g_bus->reader_start(st, kCushionFrames);
        primed = true;
    }

    long long ahead = g_bus->reader_ahead(st, cursor);
    int16_t pcm[0x5A00 / 2]{};
    size_t got = 0;
    if (!merged_done) {
        bool allow_drain = is_merged && g_bus->is_eof(st) && ahead > 0;
        if (ahead >= kFloorFrames || allow_drain) {
            got = g_bus->peek(st, &cursor, pcm, max_frames);
        }
    }

    if (got > 0) {
        if (is_merged) {
            g_merged_audible[st].store(true, std::memory_order_release);
        }
        g_ring_write(reinterpret_cast<void*>(ring), pcm, static_cast<uint32_t>(got * 4), 0, 1);
    } else {
        size_t silent_frames = std::min<size_t>(max_frames, 1024);
        g_ring_write(reinterpret_cast<void*>(ring), pcm, static_cast<uint32_t>(silent_frames * 4), 0, 1);
    }

    {
        std::lock_guard lock(g_voices_mutex);
        for (auto& v : g_voices) {
            if (v.dec == dec) {
                v.cursor = cursor;
                v.primed = primed;
                v.eof_signaled = eof_signaled;
                v.eof_ms = eof_ms;
                v.skip_sent = skip_sent;
                break;
            }
        }
    }
    return 0;
}

void hijack_voice_if_ours(void* voice) {
    // voice+0x60 = decoder*, +0x114 bit 27 = streamed voice flag, +0x68 = wave slot index.
    if (!voice || !g_orig_dec_vt_addr) return;
    uintptr_t vaddr = reinterpret_cast<uintptr_t>(voice);
    uint64_t dec = 0;
    uint32_t flags = 0;
    uint16_t sid = 0xFFFFu;
    if (!seh_read_u64(vaddr + 0x60, dec) || dec < 0x10000ull) return;
    if (!seh_read_u32(vaddr + 0x114, flags) || ((flags >> 27) & 1u) == 0) return;
    if (!seh_read_u16(vaddr + 0x68, sid) || sid == 0xFFFFu) return;

    uintptr_t base = current_game_base();
    uint64_t slot_table = 0;
    if (!seh_read_u64(base + kSlotTableRva, slot_table) || slot_table < 0x10000ull) return;

    // Resolve wave slot -> header block (+0xC0) -> song ID (+0x04); if in [kSongBase..), swap decoder vtable.
    uintptr_t slot = static_cast<uintptr_t>(slot_table + static_cast<uint64_t>(sid) * 0x868u);
    uint64_t hb = 0;
    if (!seh_read_u64(slot + 0xC0, hb) || hb < 0x10000ull) return;

    uint32_t song = 0;
    if (!seh_read_u32(static_cast<uintptr_t>(hb + 4), song)) return;

    uint32_t total = 0;
    uint64_t hdr = 0;
    if (seh_read_u64(slot + 0xD0, hdr) && hdr > 0x10000ull) {
        uint32_t hs4 = 0;
        if (seh_read_u32(static_cast<uintptr_t>(hdr + 16), hs4) && hs4 > 96000u * 40u) {
            total = hs4;
        }
    }

    int st_idx = -1;
    bool is_merged = false;
    uint32_t stock_hash = 0;

    if (song >= kSongBase && song < kSongBase + static_cast<uint32_t>(core::kMaxCustomStations)) {
        st_idx = static_cast<int>(song - kSongBase);
    } else if (g_merged_count.load(std::memory_order_acquire) > 0 && song <= 0xFFFFu) {
        PendingMerged cand{};
        uint64_t now = GetTickCount64();
        {
            std::lock_guard lock(g_merged_mutex);
            for (auto& pm : g_pending_merged) {
                if (pm.song_id == static_cast<uint16_t>(song) && pm.feed_index >= 0 &&
                    now >= pm.ts_ms && (now - pm.ts_ms) <= 15000ull) {
                    cand = pm;
                    pm.song_id = 0;
                    pm.feed_index = -1;
                    break;
                }
            }
        }
        if (cand.feed_index < 0 || total < 96000u * 95u) return;

        bool already_active = false;
        {
            std::lock_guard lock(g_voices_mutex);
            for (const auto& v : g_voices) {
                if (v.dec && v.is_merged && v.station == cand.feed_index) {
                    already_active = true;
                    break;
                }
            }
        }
        if (already_active) return;

        int roll = static_cast<int>(next_merge_rand() % 100u);
        if (roll >= cand.merge_chance) return;

        st_idx = cand.feed_index;
        is_merged = true;
        stock_hash = cand.stock_hash;
    } else {
        return;
    }

    uint64_t cur_vt = 0;
    if (!seh_read_u64(static_cast<uintptr_t>(dec), cur_vt)) return;
    if (cur_vt != static_cast<uint64_t>(g_orig_dec_vt_addr) &&
        cur_vt != reinterpret_cast<uint64_t>(&g_my_dec_vt[1])) {
        return;
    }

    if (is_merged && g_merged_event) {
        g_merged_audible[st_idx].store(false, std::memory_order_release);
        g_merged_event(st_idx, true);
    }

    uint64_t new_vt = reinterpret_cast<uint64_t>(&g_my_dec_vt[1]);
    seh_write(static_cast<uintptr_t>(dec), &new_vt, 8);

    std::lock_guard lock(g_voices_mutex);
    ActiveVoice* target = nullptr;
    for (auto& v : g_voices) {
        if (v.dec == reinterpret_cast<void*>(dec)) {
            target = &v;
            break;
        }
        if (!target && !v.dec) {
            target = &v;
        }
    }
    if (target) {
        *target = ActiveVoice{};
        target->dec = reinterpret_cast<void*>(dec);
        target->voice = voice;
        target->station = st_idx;
        target->total = total;
        target->is_merged = is_merged;
        target->stock_hash = stock_hash;
    }
}

uint64_t __fastcall detour_voice_start(void* voice, void* a2, void* a3, void* a4) {
    uint64_t r = g_orig_voice_start(voice, a2, a3, a4);
    hijack_voice_if_ours(voice);
    return r;
}

void reader_loop() {
    while (g_reader_running.load(std::memory_order_acquire)) {
        if (g_bus) {
            std::array<uint64_t, core::kMaxCustomStations> slowest{};
            std::array<bool, core::kMaxCustomStations> has_voice{};
            {
                std::lock_guard lock(g_voices_mutex);
                for (const auto& v : g_voices) {
                    if (!v.dec || !v.primed || v.station < 0 || v.station >= core::kMaxCustomStations) continue;
                    if (!has_voice[v.station] || v.cursor < slowest[v.station]) {
                        slowest[v.station] = v.cursor;
                        has_voice[v.station] = true;
                    }
                }
            }
            for (int i = 0; i < core::kMaxCustomStations; ++i) {
                g_bus->set_reader_cursor(i, slowest[i], has_voice[i]);
            }
        }
        Sleep(10);
    }
}

}

bool install(audio::AudioBus* bus, LogFn log) {
    if (g_installed.load(std::memory_order_acquire)) return true;
    uintptr_t base = current_game_base();
    if (!base || !bus) return false;
    g_bus = bus;

    uint64_t pvt0 = 0;
    uint64_t dvt5 = 0;
    if (!seh_read_u64(base + kPlayerVtRva, pvt0) || pvt0 != static_cast<uint64_t>(base + kPlayerVt0Rva)) {
        if (log) log("native_audio: player vtable mismatch");
        return false;
    }
    if (!seh_read_u64(base + kXApuDecVtRva + 5 * 8, dvt5) || dvt5 != static_cast<uint64_t>(base + kDecPumpRva)) {
        if (log) log("native_audio: decoder vtable mismatch");
        return false;
    }
    if (!verify_bytes(base + kDecPumpRva, kDecPumpPro, sizeof(kDecPumpPro)) ||
        !verify_bytes(base + kRingWriteRva, kRingWritePro, sizeof(kRingWritePro)) ||
        !verify_bytes(base + kAllocRva, kAllocPro, sizeof(kAllocPro))) {
        if (log) log("native_audio: decoder/ring/alloc prologue mismatch");
        return false;
    }

    g_ring_write = reinterpret_cast<RingWriteFn>(base + kRingWriteRva);
    g_game_alloc = reinterpret_cast<AllocFn>(base + kAllocRva);
    if (verify_bytes(base + kStoreRva, kStorePro, sizeof(kStorePro))) {
        g_store_fn = reinterpret_cast<StoreFn>(base + kStoreRva);
    }
    g_orig_dec_vt_addr = base + kXApuDecVtRva;
    g_merge_rng.store(static_cast<uint32_t>(GetTickCount64() ^ 0x9E3779B9u) | 1u, std::memory_order_relaxed);

    // Copy RTTI slot (vt-8) + vtable entries; g_my_dec_vt[1] becomes the new vtable pointer with dtor[0] and pump[5] hooked.
    if (!seh_read(g_orig_dec_vt_addr - 8, g_my_dec_vt, sizeof(g_my_dec_vt))) {
        return false;
    }
    g_orig_dec_dtor = reinterpret_cast<Fn4>(g_my_dec_vt[1 + 0]);
    g_my_dec_vt[1 + 0] = reinterpret_cast<uint64_t>(&detour_dec_dtor);
    g_my_dec_vt[1 + 5] = reinterpret_cast<uint64_t>(&detour_dec_pump);

    if (!build_synthetic_assets()) {
        if (log) log("native_audio: failed allocating synthetic buffers");
        return false;
    }

    bool ok =
        install_minhook_checked(base + kCacheGetRva, kCacheGetPro, sizeof(kCacheGetPro), reinterpret_cast<void*>(&detour_cache_get), reinterpret_cast<void**>(&g_orig_cache_get), "cache_get", log) &&
        install_minhook_checked(base + kIdNameRva, kIdNamePro, sizeof(kIdNamePro), reinterpret_cast<void*>(&detour_id_name), reinterpret_cast<void**>(&g_orig_id_name), "id_name", log) &&
        install_minhook_checked(base + kIdRefRva, kIdRefPro, sizeof(kIdRefPro), reinterpret_cast<void*>(&detour_id_ref), reinterpret_cast<void**>(&g_orig_id_ref), "id_ref", log) &&
        install_minhook_checked(base + kRefRecRva, kRefRecPro, sizeof(kRefRecPro), reinterpret_cast<void*>(&detour_ref_rec), reinterpret_cast<void**>(&g_orig_ref_rec), "ref_rec", log) &&
        install_minhook_checked(base + kIdRecRva, kIdRecPro, sizeof(kIdRecPro), reinterpret_cast<void*>(&detour_id_rec), reinterpret_cast<void**>(&g_orig_id_rec), "id_rec", log) &&
        install_minhook_checked(base + kBagCheckRva, kBagCheckPro, sizeof(kBagCheckPro), reinterpret_cast<void*>(&detour_bag_check), reinterpret_cast<void**>(&g_orig_bag_check), "bag_check", log) &&
        install_minhook_checked(base + kTrackStartRva, kTrackStartPro, sizeof(kTrackStartPro), reinterpret_cast<void*>(&detour_track_start), reinterpret_cast<void**>(&g_orig_track_start), "track_start", log) &&
        install_minhook_checked(base + kVoiceStartRva, kVoiceStartPro, sizeof(kVoiceStartPro), reinterpret_cast<void*>(&detour_voice_start), reinterpret_cast<void**>(&g_orig_voice_start), "voice_start", log);

    if (!ok) {
        if (log) log("native_audio: failed installing native hooks");
        return false;
    }

    g_reader_running.store(true, std::memory_order_release);
    g_reader_thread = std::thread(reader_loop);
    g_installed.store(true, std::memory_order_release);
    if (log) log("native_audio: 1.0.2.1 native engine active (%d feeds)", core::kMaxCustomStations);
    return true;
}

void uninstall() {
    if (g_reader_running.exchange(false, std::memory_order_acq_rel)) {
        if (g_reader_thread.joinable()) g_reader_thread.join();
    }
    g_merged_count.store(0, std::memory_order_release);
    g_merged_event = nullptr;
    g_installed.store(false, std::memory_order_release);
}

void register_merged_bindings(const std::vector<MergedBinding>& bindings, MergedEventFn on_event) {
    std::lock_guard lock(g_merged_mutex);
    int n = std::min<int>(static_cast<int>(bindings.size()), core::kMaxCustomStations);
    for (int i = 0; i < n; ++i) {
        g_merged_bindings[i] = bindings[i];
    }
    g_merged_event = on_event;
    g_merged_count.store(n, std::memory_order_release);
}

bool is_merged_audible(int feed_index) noexcept {
    if (feed_index < 0 || feed_index >= core::kMaxCustomStations) return false;
    return g_merged_audible[feed_index].load(std::memory_order_acquire);
}

uint32_t pop_merged_skip_request() noexcept {
    return g_pending_skip_hash.exchange(0, std::memory_order_acq_rel);
}

void tick() {
    if (!g_installed.load(std::memory_order_acquire)) return;
    int n = wheel::injected_count();
    for (int i = 0; i < n; ++i) {
        uintptr_t st = wheel::station_ptr(i);
        if (!st) continue;
        uint64_t cur_tbl = 0;
        if (seh_read_u64(st + 0x3B8, cur_tbl) && cur_tbl != g_table_installed[i]) {
            install_station_track_table(i, st);
        }
    }
}

bool is_active() noexcept {
    return g_installed.load(std::memory_order_acquire);
}

}
