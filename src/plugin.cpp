#include "core/hash_utils.hpp"
#include "core/station_loader.hpp"
#include "core/utf_utils.hpp"

#include "audio/audio_bus.hpp"
#include "audio/audio_decoder.hpp"
#include "audio/radio_manager.hpp"

#include "game/game_hooks_common.hpp"
#include "game/meta_text_song.hpp"
#include "game/native_audio.hpp"
#include "game/wheel_inject.hpp"
#include "game/world_mix.hpp"

#include "ui/station_logos.hpp"

#include <vise.hpp>
#include <vise_natives.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kAbi11MinSize = 88; // minimum vise_host_api_v1 struct size for ABI 1.1

const vise_host_api_v1* g_host = nullptr;
vise_handle_t g_tick_handle{};

std::unique_ptr<mikavistation::audio::AudioBus> g_bus;
std::unique_ptr<mikavistation::audio::RadioManager> g_manager;

std::filesystem::path g_data_root;
bool g_hooks_ready = false;
bool g_hooks_failed = false;
bool g_merges_bound = false;
int g_merge_bind_attempts = 0;
double g_merge_bind_timer = 0.0;
double g_genre_timer = 0.0;
double g_song_sync_timer = 0.0;
double g_pause_stall_sec = 0.0;
int32_t g_last_game_timer = -1;
int g_last_active_station = -1;

std::array<std::string, mikavistation::core::kMaxCustomStations> g_last_song_key;

void log_printf(const char* fmt, ...) {
    if (!g_host || !g_host->log || !fmt) return;
    char buf[1024];
    int prefix = std::snprintf(buf, sizeof(buf), "mikanitt-custom-stations: ");
    if (prefix < 0) prefix = 0;
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf + prefix, sizeof(buf) - static_cast<size_t>(prefix), fmt, args);
    va_end(args);
    g_host->log(g_host->ctx, VISE_LOG_INFO, vise::view(buf));
}

// Guard optional vise_host_api_v1 slots added in newer minor ABIs before dereferencing.
bool host_has_slot(size_t end_offset) noexcept {
    return g_host && g_host->size >= end_offset;
}

bool invoke_native(uint64_t hash, vise::NativeCall& call) noexcept {
    if (!g_host || !g_host->invoke_native) return false;
    return g_host->invoke_native(g_host->ctx, hash, &call.ctx) == VISE_OK;
}

vise::NativeHandle get_player_ped() noexcept {
    vise::NativeCall call;
    if (!invoke_native(vise::natives::PLAYER::PLAYER_PED_ID, call)) return {};
    return call.return_handle();
}

vise::NativeHandle get_player_vehicle(vise::NativeHandle ped) noexcept {
    if (!ped.valid()) return {};
    vise::NativeCall call;
    call.push_handle(ped);
    if (!invoke_native(vise::natives::PED::GET_VEHICLE_PED_IS_USING, call)) return {};
    return call.return_handle();
}

uint32_t get_player_radio_hash() noexcept {
    vise::NativeCall call;
    if (!invoke_native(vise::natives::AUDIO::_GET_PLAYER_RADIO_STATION_HASH, call)) return 0;
    return call.return_u32();
}

int32_t get_num_unlocked_stations() noexcept {
    vise::NativeCall call;
    if (!invoke_native(vise::natives::AUDIO::GET_NUM_UNLOCKED_RADIO_STATIONS, call)) return 0;
    return call.return_i32();
}

int32_t get_game_timer() noexcept {
    vise::NativeCall call;
    if (!invoke_native(vise::natives::MISC::GET_GAME_TIMER, call)) return -1;
    return call.return_i32();
}

float get_track_time_remaining(uint32_t station_hash) noexcept {
    if (station_hash == 0) return -1.0f;
    vise::NativeCall call;
    call.push_u32(station_hash);
    if (!invoke_native(vise::natives::AUDIO::_GET_CURRENT_TRACK_TIME_REMAINING, call)) return -1.0f;
    return call.return_f32();
}

void skip_station_forward(uint32_t station_hash, float seconds) noexcept {
    if (station_hash == 0 || seconds <= 0.0f) return;
    vise::NativeCall call;
    call.push_u32(station_hash);
    call.push_f32(seconds);
    invoke_native(vise::natives::AUDIO::_SKIP_RADIO_STATION_FORWARD, call);
}

void on_merged_voice_event(int feed_index, bool started) {
    if (!g_manager) return;
    if (started) {
        g_manager->trigger_merged_slot(feed_index);
    } else {
        g_manager->end_merged_slot(feed_index);
    }
}

uint32_t parse_hex_hash(std::string_view text) noexcept {
    if (text.size() <= 2 || text[0] != '0' || (text[1] != 'x' && text[1] != 'X')) return 0;
    char* end = nullptr;
    unsigned long v = std::strtoul(std::string(text).c_str() + 2, &end, 16);
    if (!end || *end != '\0') return 0;
    return static_cast<uint32_t>(v);
}

void try_bind_merged_stations(bool final_try) {
    if (g_merges_bound || !g_manager) return;

    auto stocks = mikavistation::game::wheel::enumerate_stock_stations();
    if (stocks.empty()) return;

    std::vector<mikavistation::core::StockStationInfo> manifest;
    manifest.reserve(stocks.size());
    int named_wheel = 0;
    int total_wheel = 0;
    for (const auto& st : stocks) {
        std::string resolved = mikavistation::game::metadata::lookup_game_text(st.label_hash);
        if (st.on_wheel) {
            ++total_wheel;
            if (!resolved.empty()) ++named_wheel;
            manifest.push_back({st.hash, st.label_hash, resolved});
        }
    }

    if (!final_try && total_wheel > 0 && named_wheel == 0) {
        return;
    }

    mikavistation::core::write_stock_stations_manifest(g_data_root, manifest);

    const auto& merged = g_manager->merged_configs();
    std::vector<mikavistation::game::native_audio::MergedBinding> bindings;
    int base_slot = g_manager->station_count();

    for (size_t i = 0; i < merged.size(); ++i) {
        const auto& cfg = merged[i];
        if (cfg.tracks.empty()) continue;

        uint32_t hex_h = parse_hex_hash(cfg.target_station);
        uint32_t joaat_h = mikavistation::core::joaat32(cfg.target_station);
        std::string target_lower = mikavistation::core::ascii_lower(cfg.target_station);

        const mikavistation::game::wheel::StockStation* found = nullptr;
        std::string found_name;
        for (const auto& st : stocks) {
            if ((hex_h != 0 && (st.hash == hex_h || st.label_hash == hex_h)) ||
                st.hash == joaat_h || st.label_hash == joaat_h) {
                found = &st;
                found_name = mikavistation::game::metadata::lookup_game_text(st.label_hash);
                break;
            }
            std::string nm = mikavistation::game::metadata::lookup_game_text(st.label_hash);
            if (!nm.empty() && mikavistation::core::ascii_lower(nm) == target_lower) {
                found = &st;
                found_name = nm;
                break;
            }
        }

        if (!found) {
            log_printf("merge target not found: '%s' (see VICustomStations/stock_stations.json)", cfg.target_station.c_str());
            continue;
        }

        int feed_idx = base_slot + static_cast<int>(i);
        g_manager->bind_merged_station(static_cast<int>(i), found->hash);
        mikavistation::game::metadata::register_merged_station(feed_idx, found->hash);

        mikavistation::game::native_audio::MergedBinding b;
        b.feed_index = feed_idx;
        b.station_ptr = found->ptr;
        b.station_hash = found->hash;
        b.merge_chance = cfg.merge_chance;
        bindings.push_back(b);

        log_printf("merged %zu tracks into '%s' (0x%08X, chance=%d%%)",
                   cfg.tracks.size(),
                   found_name.empty() ? cfg.target_station.c_str() : found_name.c_str(),
                   found->hash,
                   cfg.merge_chance);
    }

    mikavistation::game::native_audio::register_merged_bindings(bindings, &on_merged_voice_event);
    g_merges_bound = true;
}

std::filesystem::path self_module_path() {
    HMODULE self = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&self_module_path),
        &self);
    wchar_t buf[MAX_PATH]{};
    DWORD n = GetModuleFileNameW(self, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return std::filesystem::path(buf);
}

// Waits until GTA VI 1.0.2.1 is mapped and stock stations are unlocked, then installs hooks in dependency order.
void try_install_game_hooks() {
    if (g_hooks_ready || g_hooks_failed || !g_manager || !g_bus) return;

    if (host_has_slot(offsetof(vise_host_api_v1, target_image) + sizeof(void*)) && g_host->target_image) {
        vise_target_image_info_v1 img{};
        img.size = sizeof(img);
        if (g_host->target_image(g_host->ctx, &img) == VISE_OK && img.base_address != 0) {
            mikavistation::game::set_game_base_hint(static_cast<uintptr_t>(img.base_address), img.image_size);
        }
    }

    uintptr_t base = mikavistation::game::resolve_game_base(&log_printf);
    if (!base) {
        return;
    }

    // Wait for audio/radio initialization; station list is incomplete while unlocked count is 0.
    if (get_num_unlocked_stations() <= 0) {
        return;
    }

    const auto& locals = g_manager->local_configs();
    const auto& merged = g_manager->merged_configs();
    if (locals.empty() && merged.empty()) {
        g_hooks_ready = true;
        log_printf("no active stations or merges in VICustomStations");
        return;
    }

    // Window hook first so wheel_inject_stations knows whether 112 or 30 wheel slots are available.
    if (!locals.empty()) {
        mikavistation::game::wheel::install_window_hook(&log_printf);
    }

    bool ok_meta = mikavistation::game::metadata::install(locals, &log_printf);
    bool ok_audio = mikavistation::game::native_audio::install(g_bus.get(), &log_printf);
    bool ok_wheel = locals.empty() ? true : mikavistation::game::wheel::inject_stations(locals, &log_printf);
    bool ok_world = locals.empty() ? true : mikavistation::game::world_mix::install(locals, g_manager->global_config().world_mix_enabled, &log_printf);

    if (!ok_meta || !ok_audio || !ok_wheel) {
        g_hooks_failed = true;
        log_printf("native hooks failed (meta=%d audio=%d wheel=%d world=%d)",
                   ok_meta ? 1 : 0, ok_audio ? 1 : 0, ok_wheel ? 1 : 0, ok_world ? 1 : 0);
        return;
    }

    if (!locals.empty()) {
        mikavistation::ui::logos::prepare(locals, &log_printf);
    }
    try_bind_merged_stations(false);
    g_manager->start_worker();
    g_hooks_ready = true;
    log_printf("ready: %d local stations, %zu merges active (%zu streaming on standby)",
               mikavistation::game::wheel::injected_count(),
               merged.size(),
               g_manager->streaming_configs().size());
}

void sync_now_playing_labels(double dt) {
    g_song_sync_timer += dt;
    if (g_song_sync_timer < 0.25 || !g_manager) return;
    g_song_sync_timer = 0.0;

    int standalone_count = std::min(g_manager->station_count(), mikavistation::game::wheel::injected_count());
    for (int i = 0; i < standalone_count; ++i) {
        mikavistation::audio::StationSnapshot snap = g_manager->snapshot(i);
        std::string title = (!snap.is_interstitial && snap.current_title.empty()) ? snap.name : snap.current_title;
        std::string key = (snap.is_interstitial ? "1\x1F" : "0\x1F") + title + "\x1F" + snap.current_artist;
        if (key != g_last_song_key[i]) {
            g_last_song_key[i] = key;
            mikavistation::game::metadata::set_now_playing(i, title, snap.current_artist);
        }
    }

    int base_slot = g_manager->station_count();
    int total_feeds = g_manager->total_feed_count();
    for (int i = base_slot; i < total_feeds; ++i) {
        bool audible = mikavistation::game::native_audio::is_merged_audible(i);
        mikavistation::game::metadata::set_merged_override_active(i, audible);
        if (!audible) continue;
        mikavistation::audio::StationSnapshot snap = g_manager->snapshot(i);
        std::string title = snap.current_title;
        std::string key = (snap.is_interstitial ? "1\x1F" : "0\x1F") + title + "\x1F" + snap.current_artist;
        if (key != g_last_song_key[i]) {
            g_last_song_key[i] = key;
            mikavistation::game::metadata::set_now_playing(i, title, snap.current_artist);
        }
    }
}

// Game script-thread tick: drives hook maintenance, native player/radio sync, and pause detection.
void VISE_CALL on_tick(void*, double dt_seconds) {
    if (!g_manager) return;

    try_install_game_hooks();

    if (g_hooks_ready) {
        mikavistation::game::native_audio::tick();
        if (g_manager->station_count() > 0) {
            mikavistation::ui::logos::tick(dt_seconds, &log_printf);
            g_genre_timer += dt_seconds;
            if (g_genre_timer >= 2.0) {
                g_genre_timer = 0.0;
                mikavistation::game::wheel::keep_genres(g_manager->local_configs(), &log_printf);
            }
        }
        if (!g_merges_bound) {
            g_merge_bind_timer += dt_seconds;
            if (g_merge_bind_timer >= 1.0) {
                g_merge_bind_timer = 0.0;
                ++g_merge_bind_attempts;
                try_bind_merged_stations(g_merge_bind_attempts >= 8);
            }
        }
        uint32_t skip_hash = mikavistation::game::native_audio::pop_merged_skip_request();
        if (skip_hash != 0) {
            float left = get_track_time_remaining(skip_hash);
            if (left > 0.0f && left < 7200.0f) {
                skip_station_forward(skip_hash, left + 0.2f);
            }
        }
        sync_now_playing_labels(dt_seconds);
    }

    vise::NativeHandle ped = get_player_ped();
    vise::NativeHandle veh = get_player_vehicle(ped);
    uint32_t radio_hash = veh.valid() ? get_player_radio_hash() : 0;
    int active_idx = g_manager->find_by_hash(radio_hash);
    g_manager->set_active_player_station(active_idx);
    mikavistation::game::metadata::track_player_vehicle(veh.lo, veh.hi, active_idx);
    g_last_active_station = active_idx;

    int32_t gt = get_game_timer();
    if (gt >= 0) {
        if (gt == g_last_game_timer) {
            g_pause_stall_sec += dt_seconds;
        } else {
            g_pause_stall_sec = 0.0;
            g_last_game_timer = gt;
        }
    }
    bool paused = (g_pause_stall_sec > 0.15) ||
                  (mikavistation::game::query_pause_hud() == mikavistation::game::HudVisibility::Shown);
    g_manager->set_global_hold(paused);
}

}

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info) {
    if (!host || !info) return VISE_ERR_INVALID_ARG;
    if (host->abi_major != VISE_ABI_MAJOR || host->abi_minor < 1 || host->size < kAbi11MinSize) {
        return VISE_ERR_ABI_MISMATCH;
    }
    if (g_host) return VISE_ERR_ALREADY_REGISTERED;

    int32_t has_tick = 0;
    if (!host->query_capability ||
        host->query_capability(host->ctx, vise::view("script_tick"), &has_tick) != VISE_OK ||
        !has_tick) {
        return VISE_ERR_NOT_SUPPORTED;
    }

    info->size = sizeof(*info);
    info->abi_major = VISE_ABI_MAJOR;
    info->abi_minor = std::min<uint16_t>(host->abi_minor, VISE_ABI_MINOR);
    info->name = vise::view("Mikanitt-VI-Custom-Stations");
    info->version = vise::view("0.1.0");
    info->author = vise::view("Mikanitt");

    g_host = host;

    mikavistation::audio::init_decoders();
    mikavistation::game::init_hook_runtime();

    g_bus = std::make_unique<mikavistation::audio::AudioBus>();
    g_manager = std::make_unique<mikavistation::audio::RadioManager>(*g_bus);

    g_data_root = mikavistation::core::resolve_data_root(self_module_path());
    g_manager->initialize(g_data_root);

    for (const auto& warn : g_manager->load_warnings()) {
        log_printf("warning: %s", warn.c_str());
    }

    if (host->register_tick(host->ctx, &on_tick, nullptr, &g_tick_handle) != VISE_OK) {
        g_host = nullptr;
        return VISE_ERR_INTERNAL;
    }

    log_printf("initialized; path=%s; local=%d; streaming=%zu",
               mikavistation::core::wide_to_utf8(g_data_root.wstring()).c_str(),
               g_manager->station_count(),
               g_manager->streaming_configs().size());
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host) {
    if (!g_host || g_host != host) return;

    // Unregister VISE tick and unbind logos on the script thread before stopping workers and MinHook.
    if (vise_handle_valid(g_tick_handle) && host->unregister_tick) {
        host->unregister_tick(host->ctx, g_tick_handle);
        g_tick_handle = {};
    }

    mikavistation::ui::logos::shutdown();
    mikavistation::game::native_audio::uninstall();
    if (g_manager) g_manager->stop_worker();
    mikavistation::game::shutdown_hook_runtime();
    mikavistation::audio::shutdown_decoders();

    g_manager.reset();
    g_bus.reset();
    g_hooks_ready = false;
    g_hooks_failed = false;
    g_merges_bound = false;
    g_merge_bind_attempts = 0;
    g_host = nullptr;
}
