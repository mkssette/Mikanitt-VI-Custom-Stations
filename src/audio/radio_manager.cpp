#include "audio/radio_manager.hpp"
#include "audio/audio_decoder.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <numeric>
#include <random>

namespace mikavistation::audio {

struct RadioManager::RuntimeStation {
    core::StationConfig cfg;
    std::vector<size_t> order;
    size_t order_pos = 0;
    bool paused = false;
    double track_pos_sec = 0.0;
    double track_duration_sec = 0.0;
    std::unique_ptr<AudioDecoder> decoder;
    bool decoder_open = false;
    bool pending_flush = false;
    uint32_t rng_seed = 0;
};

RadioManager::RadioManager(AudioBus& bus) : bus_(bus) {}

RadioManager::~RadioManager() {
    stop_worker();
}

bool RadioManager::initialize(const std::filesystem::path& data_root) {
    data_root_ = data_root;
    core::LoadReport report = core::load_all_stations(data_root_);

    std::lock_guard lock(state_mutex_);
    config_ = report.config;
    local_configs_ = report.local_stations;
    streaming_configs_ = report.streaming_stations;
    warnings_ = report.warnings;
    bus_.set_master_boost_db(config_.master_boost_db);

    stations_.clear();
    stations_.reserve(local_configs_.size());
    uint64_t seed_base = GetTickCount64();
    for (size_t i = 0; i < local_configs_.size(); ++i) {
        auto rt = std::make_unique<RuntimeStation>();
        rt->cfg = local_configs_[i];
        rt->rng_seed = static_cast<uint32_t>(seed_base ^ (rt->cfg.station_hash * 2654435761u));
        rebuild_order(*rt, false);
        if (!rt->order.empty()) {
            const core::TrackInfo& t = rt->cfg.tracks[rt->order[0]];
            rt->track_duration_sec = t.duration_sec > 0.0 ? t.duration_sec : 180.0;
        }
        bus_.set_station_gain(static_cast<int>(i), rt->cfg.volume);
        stations_.push_back(std::move(rt));
    }
    return true;
}

void RadioManager::start_worker() {
    if (running_.exchange(true, std::memory_order_acq_rel)) return;
    worker_ = std::thread(&RadioManager::worker_loop, this);
}

void RadioManager::stop_worker() {
    if (!running_.exchange(false, std::memory_order_acq_rel)) return;
    if (worker_.joinable()) {
        worker_.join();
    }
    std::lock_guard lock(state_mutex_);
    for (auto& rt : stations_) {
        if (rt) {
            rt->decoder.reset();
            rt->decoder_open = false;
        }
    }
}

core::LoadReport RadioManager::reload_playlists() {
    core::LoadReport report = core::load_all_stations(data_root_);

    std::lock_guard lock(state_mutex_);
    config_ = report.config;
    streaming_configs_ = report.streaming_stations;
    warnings_ = report.warnings;
    bus_.set_master_boost_db(config_.master_boost_db);

    for (size_t i = 0; i < stations_.size(); ++i) {
        RuntimeStation& rt = *stations_[i];
        const core::StationConfig* updated = nullptr;
        for (const auto& cand : report.local_stations) {
            if (cand.id == rt.cfg.id) {
                updated = &cand;
                break;
            }
        }
        if (!updated) continue;

        rt.cfg.name = updated->name;
        rt.cfg.shuffle = updated->shuffle;
        rt.cfg.volume = updated->volume;
        rt.cfg.world_genre = updated->world_genre;
        rt.cfg.world_share = updated->world_share;
        rt.cfg.tracks = updated->tracks;
        local_configs_[i] = rt.cfg;
        bus_.set_station_gain(static_cast<int>(i), rt.cfg.volume);

        rt.decoder.reset();
        rt.decoder_open = false;
        rt.track_pos_sec = 0.0;
        rt.pending_flush = true;
        rebuild_order(rt, false);
        if (!rt.order.empty()) {
            const core::TrackInfo& t = rt.cfg.tracks[rt.order[0]];
            rt.track_duration_sec = t.duration_sec > 0.0 ? t.duration_sec : 180.0;
        } else {
            rt.track_duration_sec = 0.0;
        }
    }
    return report;
}

int RadioManager::station_count() const noexcept {
    return static_cast<int>(local_configs_.size());
}

int RadioManager::find_by_hash(uint32_t station_hash) const noexcept {
    if (station_hash == 0) return -1;
    for (size_t i = 0; i < local_configs_.size(); ++i) {
        if (local_configs_[i].station_hash == station_hash) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void RadioManager::set_active_player_station(int index) noexcept {
    active_player_station_.store(index, std::memory_order_release);
}

int RadioManager::active_player_station() const noexcept {
    return active_player_station_.load(std::memory_order_acquire);
}

void RadioManager::set_global_hold(bool held) noexcept {
    global_hold_.store(held, std::memory_order_release);
    std::lock_guard lock(state_mutex_);
    for (size_t i = 0; i < stations_.size(); ++i) {
        bus_.set_held(static_cast<int>(i), held || stations_[i]->paused);
    }
}

void RadioManager::next_track(int idx) {
    std::lock_guard lock(state_mutex_);
    if (idx < 0 || idx >= static_cast<int>(stations_.size())) return;
    RuntimeStation& rt = *stations_[idx];
    if (rt.order.empty()) return;
    rt.order_pos = (rt.order_pos + 1) % rt.order.size();
    rt.track_pos_sec = 0.0;
    rt.decoder.reset();
    rt.decoder_open = false;
    rt.pending_flush = true;
    const core::TrackInfo& t = rt.cfg.tracks[rt.order[rt.order_pos]];
    rt.track_duration_sec = t.duration_sec > 0.0 ? t.duration_sec : 180.0;
}

void RadioManager::prev_track(int idx) {
    std::lock_guard lock(state_mutex_);
    if (idx < 0 || idx >= static_cast<int>(stations_.size())) return;
    RuntimeStation& rt = *stations_[idx];
    if (rt.order.empty()) return;
    if (rt.track_pos_sec <= 4.0) {
        rt.order_pos = (rt.order_pos + rt.order.size() - 1) % rt.order.size();
    }
    rt.track_pos_sec = 0.0;
    rt.decoder.reset();
    rt.decoder_open = false;
    rt.pending_flush = true;
    const core::TrackInfo& t = rt.cfg.tracks[rt.order[rt.order_pos]];
    rt.track_duration_sec = t.duration_sec > 0.0 ? t.duration_sec : 180.0;
}

void RadioManager::toggle_pause(int idx) {
    std::lock_guard lock(state_mutex_);
    if (idx < 0 || idx >= static_cast<int>(stations_.size())) return;
    RuntimeStation& rt = *stations_[idx];
    rt.paused = !rt.paused;
    bus_.set_held(idx, rt.paused || global_hold_.load(std::memory_order_acquire));
}

void RadioManager::toggle_shuffle(int idx) {
    std::lock_guard lock(state_mutex_);
    if (idx < 0 || idx >= static_cast<int>(stations_.size())) return;
    RuntimeStation& rt = *stations_[idx];
    rt.cfg.shuffle = !rt.cfg.shuffle;
    local_configs_[idx].shuffle = rt.cfg.shuffle;
    rebuild_order(rt, true);
}

void RadioManager::adjust_volume(int idx, float delta) {
    std::lock_guard lock(state_mutex_);
    if (idx < 0 || idx >= static_cast<int>(stations_.size())) return;
    RuntimeStation& rt = *stations_[idx];
    rt.cfg.volume = std::clamp(std::round((rt.cfg.volume + delta) * 100.0f) * 0.01f, 0.0f, 2.0f);
    local_configs_[idx].volume = rt.cfg.volume;
    bus_.set_station_gain(idx, rt.cfg.volume);
}

StationSnapshot RadioManager::snapshot(int idx) const {
    std::lock_guard lock(state_mutex_);
    StationSnapshot snap;
    if (idx < 0 || idx >= static_cast<int>(stations_.size())) return snap;
    const RuntimeStation& rt = *stations_[idx];
    snap.id = rt.cfg.id;
    snap.name = rt.cfg.name;
    snap.source = rt.cfg.source;
    snap.coming_soon = rt.cfg.coming_soon;
    snap.shuffle = rt.cfg.shuffle;
    snap.paused = rt.paused;
    snap.volume = rt.cfg.volume;
    snap.station_hash = rt.cfg.station_hash;
    snap.track_count = rt.cfg.tracks.size();
    snap.elapsed_sec = rt.track_pos_sec;
    snap.duration_sec = rt.track_duration_sec;
    snap.is_playing = (active_player_station_.load(std::memory_order_acquire) == idx) ||
                      bus_.was_heard_within(idx, 1500);
    if (!rt.order.empty() && rt.order_pos < rt.order.size()) {
        const core::TrackInfo& t = rt.cfg.tracks[rt.order[rt.order_pos]];
        snap.current_title = t.title;
        snap.current_artist = t.artist;
    }
    return snap;
}

std::vector<StationSnapshot> RadioManager::all_snapshots() const {
    std::lock_guard lock(state_mutex_);
    std::vector<StationSnapshot> out;
    out.reserve(stations_.size() + streaming_configs_.size());
    int active = active_player_station_.load(std::memory_order_acquire);
    for (size_t i = 0; i < stations_.size(); ++i) {
        const RuntimeStation& rt = *stations_[i];
        StationSnapshot snap;
        snap.id = rt.cfg.id;
        snap.name = rt.cfg.name;
        snap.source = rt.cfg.source;
        snap.coming_soon = false;
        snap.shuffle = rt.cfg.shuffle;
        snap.paused = rt.paused;
        snap.volume = rt.cfg.volume;
        snap.station_hash = rt.cfg.station_hash;
        snap.track_count = rt.cfg.tracks.size();
        snap.elapsed_sec = rt.track_pos_sec;
        snap.duration_sec = rt.track_duration_sec;
        snap.is_playing = (active == static_cast<int>(i)) || bus_.was_heard_within(static_cast<int>(i), 1500);
        if (!rt.order.empty() && rt.order_pos < rt.order.size()) {
            const core::TrackInfo& t = rt.cfg.tracks[rt.order[rt.order_pos]];
            snap.current_title = t.title;
            snap.current_artist = t.artist;
        }
        out.push_back(std::move(snap));
    }
    for (const auto& sc : streaming_configs_) {
        StationSnapshot snap;
        snap.id = sc.id;
        snap.name = sc.name;
        snap.source = sc.source;
        snap.coming_soon = true;
        out.push_back(std::move(snap));
    }
    return out;
}

void RadioManager::rebuild_order(RuntimeStation& rt, bool keep_current) {
    size_t prev_track = 0;
    bool had_track = keep_current && !rt.order.empty() && rt.order_pos < rt.order.size();
    if (had_track) prev_track = rt.order[rt.order_pos];

    rt.order.resize(rt.cfg.tracks.size());
    std::iota(rt.order.begin(), rt.order.end(), size_t{0});
    if (rt.cfg.shuffle && rt.order.size() > 1) {
        std::mt19937 rng(rt.rng_seed++);
        std::shuffle(rt.order.begin(), rt.order.end(), rng);
    }
    rt.order_pos = 0;
    if (had_track) {
        for (size_t i = 0; i < rt.order.size(); ++i) {
            if (rt.order[i] == prev_track) {
                rt.order_pos = i;
                break;
            }
        }
    }
}

bool RadioManager::open_track_at(int idx, RuntimeStation& rt, double seek_sec) {
    if (rt.order.empty()) return false;
    size_t tries = rt.order.size();
    while (tries-- > 0) {
        const core::TrackInfo& t = rt.cfg.tracks[rt.order[rt.order_pos]];
        auto dec = open_file(t.path);
        if (dec) {
            double dur = dec->duration_seconds();
            if (dur > 0.0) {
                rt.track_duration_sec = dur;
                rt.cfg.tracks[rt.order[rt.order_pos]].duration_sec = dur;
            }
            if (seek_sec > 0.25 && rt.track_duration_sec > 1.0) {
                double clamped = std::fmod(seek_sec, rt.track_duration_sec);
                dec->seek_seconds(clamped);
                rt.track_pos_sec = clamped;
            } else {
                rt.track_pos_sec = 0.0;
            }
            rt.decoder = std::move(dec);
            rt.decoder_open = true;
            return true;
        }
        rt.order_pos = (rt.order_pos + 1) % rt.order.size();
        seek_sec = 0.0;
    }
    bus_.flush(idx);
    return false;
}

void RadioManager::advance_virtual_clock(RuntimeStation& rt, double dt_sec) {
    if (rt.order.empty() || rt.paused || !config_.radio_clock) return;
    rt.track_pos_sec += dt_sec;
    int guard = 0;
    while (rt.track_duration_sec > 0.0 && rt.track_pos_sec >= rt.track_duration_sec && guard++ < 16) {
        rt.track_pos_sec -= rt.track_duration_sec;
        rt.order_pos = (rt.order_pos + 1) % rt.order.size();
        const core::TrackInfo& t = rt.cfg.tracks[rt.order[rt.order_pos]];
        rt.track_duration_sec = t.duration_sec > 0.0 ? t.duration_sec : 180.0;
    }
}

void RadioManager::step_station(int idx, RuntimeStation& rt, double dt_sec) {
    if (rt.order.empty()) return;

    bool active = (active_player_station_.load(std::memory_order_acquire) == idx) ||
                  bus_.was_heard_within(idx, 5000);
    if (!active) {
        if (rt.decoder_open) {
            rt.decoder.reset();
            rt.decoder_open = false;
        }
        advance_virtual_clock(rt, dt_sec);
        return;
    }

    if (rt.paused || global_hold_.load(std::memory_order_acquire)) {
        return;
    }

    if (rt.pending_flush) {
        bus_.flush(idx);
        rt.pending_flush = false;
    }

    if (!rt.decoder_open) {
        if (!open_track_at(idx, rt, config_.radio_clock ? rt.track_pos_sec : 0.0)) {
            return;
        }
    }

    long long depth = bus_.reader_depth(idx);
    constexpr long long kTargetLeadFrames = kBusSampleRate * 2;
    if (depth >= kTargetLeadFrames) {
        return;
    }

    constexpr size_t kChunkFrames = 2048;
    int16_t pcm[kChunkFrames * 2];
    int bursts = (depth < 0 || depth < static_cast<long long>(kBusSampleRate)) ? 4 : 2;
    while (bursts-- > 0 && rt.decoder) {
        size_t got = rt.decoder->read_pcm_i16(pcm, kChunkFrames);
        if (got > 0) {
            unsigned sr = rt.decoder->sample_rate();
            bus_.push_pcm(idx, pcm, got, sr);
            rt.track_pos_sec += static_cast<double>(got) / static_cast<double>(sr);
            continue;
        }
        rt.order_pos = (rt.order_pos + 1) % rt.order.size();
        rt.track_pos_sec = 0.0;
        rt.decoder.reset();
        rt.decoder_open = false;
        if (!open_track_at(idx, rt, 0.0)) {
            break;
        }
    }
}

void RadioManager::worker_loop() {
    auto prev = std::chrono::steady_clock::now();
    while (running_.load(std::memory_order_acquire)) {
        auto now = std::chrono::steady_clock::now();
        double dt = std::chrono::duration<double>(now - prev).count();
        prev = now;
        if (dt < 0.0) dt = 0.0;
        if (dt > 0.5) dt = 0.5;

        {
            std::lock_guard lock(state_mutex_);
            for (size_t i = 0; i < stations_.size(); ++i) {
                step_station(static_cast<int>(i), *stations_[i], dt);
            }
        }
        Sleep(15);
    }
}

}
