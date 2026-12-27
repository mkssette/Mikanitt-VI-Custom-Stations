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
#include <filesystem>
#include <memory>
#include <string>

namespace {

constexpr uint32_t kAbi11MinSize = 88; // minimum vise_host_api_v1 struct size for ABI 1.1

const vise_host_api_v1* g_host = nullptr;
vise_handle_t g_tick_handle{};

std::unique_ptr<mikavistation::audio::AudioBus> g_bus;
std::unique_ptr<mikavistation::audio::RadioManager> g_manager;

std::filesystem::path g_data_root;
bool g_hooks_ready = false;
bool g_hooks_failed = false;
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

bool is_ped_on_phone(vise::NativeHandle ped) noexcept {
    if (!ped.valid()) return false;
    vise::NativeCall call;
    call.push_handle(ped);
    if (!invoke_native(vise::natives::PED::IS_PED_RUNNING_MOBILE_PHONE_TASK, call)) return false;
    return call.return_bool();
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
    if (locals.empty()) {
        g_hooks_ready = true;
        log_printf("no active local stations in VICustomStations/stations");
        return;
    }

    // Window hook first so wheel_inject_stations knows whether 112 or 30 wheel slots are available.
    mikavistation::game::wheel::install_window_hook(&log_printf);

    bool ok_meta = mikavistation::game::metadata::install(locals, &log_printf);
    bool ok_audio = mikavistation::game::native_audio::install(g_bus.get(), &log_printf);
    bool ok_wheel = mikavistation::game::wheel::inject_stations(locals, &log_printf);
    bool ok_world = mikavistation::game::world_mix::install(locals, g_manager->global_config().world_mix_enabled, &log_printf);

    if (!ok_meta || !ok_audio || !ok_wheel) {
        g_hooks_failed = true;
        log_printf("native hooks failed (meta=%d audio=%d wheel=%d world=%d)",
                   ok_meta ? 1 : 0, ok_audio ? 1 : 0, ok_wheel ? 1 : 0, ok_world ? 1 : 0);
        return;
    }

    mikavistation::ui::logos::prepare(locals, &log_printf);
    g_manager->start_worker();
    g_hooks_ready = true;
    log_printf("ready: %d local stations active (%zu streaming on standby)",
               mikavistation::game::wheel::injected_count(),
               g_manager->streaming_configs().size());
}

void sync_now_playing_labels(double dt) {
    g_song_sync_timer += dt;
    if (g_song_sync_timer < 0.25 || !g_manager) return;
    g_song_sync_timer = 0.0;

    int count = std::min(g_manager->station_count(), mikavistation::game::wheel::injected_count());
    for (int i = 0; i < count; ++i) {
        mikavistation::audio::StationSnapshot snap = g_manager->snapshot(i);
        std::string key = snap.current_title + "\x1F" + snap.current_artist;
        if (key != g_last_song_key[i]) {
            g_last_song_key[i] = key;
            std::string title = snap.current_title.empty() ? snap.name : snap.current_title;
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
        mikavistation::ui::logos::tick(dt_seconds, &log_printf);

        g_genre_timer += dt_seconds;
        if (g_genre_timer >= 2.0) {
            g_genre_timer = 0.0;
            mikavistation::game::wheel::keep_genres(g_manager->local_configs(), &log_printf);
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

    // Hold playback when game timer stalls (pause/loading), pause HUD is visible, or player is on phone.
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
                  (mikavistation::game::query_pause_hud() == mikavistation::game::HudVisibility::Shown) ||
                  is_ped_on_phone(ped);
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
    g_host = nullptr;
}
