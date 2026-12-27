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

namespace {

void fill_deck(std::vector<size_t>& deck, size_t count, bool shuffle, uint32_t& seed) {
    deck.resize(count);
    std::iota(deck.begin(), deck.end(), size_t{0});
    if (shuffle && deck.size() > 1) {
        std::mt19937 rng(seed++);
        std::shuffle(deck.begin(), deck.end(), rng);
    }
}

size_t advance_deck_pos(std::vector<size_t>& deck, size_t& pos, bool shuffle, uint32_t& seed) {
    if (deck.empty()) return 0;
    ++pos;
    if (pos >= deck.size()) {
        size_t prev = deck.back();
        pos = 0;
        if (shuffle && deck.size() > 1) {
            std::mt19937 rng(seed++);
            std::shuffle(deck.begin(), deck.end(), rng);
            if (deck.front() == prev) {
                std::swap(deck.front(), deck.back());
            }
        }
    }
    return deck[pos];
}

}

struct RadioManager::RuntimeStation {
    core::StationConfig cfg;
    bool is_merge = false;
    bool merged_slot_active = false;
    bool merged_slot_eof = false;
    bool merged_has_started = false;
    SegmentKind segment = SegmentKind::Song;
    std::vector<size_t> order;
    size_t order_pos = 0;
    std::vector<size_t> bumper_order;
    size_t bumper_pos = 0;
    bool bumper_started = false;
    std::vector<size_t> ad_order;
    size_t ad_pos = 0;
    bool ad_started = false;
    int songs_since_bumper = 0;
    int songs_since_ad = 0;
    int ads_remaining_in_break = 0;
    bool bumper_after_break = false;
    bool paused = false;
    double track_pos_sec = 0.0;
    double track_duration_sec = 0.0;
    std::unique_ptr<AudioDecoder> decoder;
    bool decoder_open = false;
    bool pending_flush = false;
    uint32_t rng_seed = 0;

    const core::TrackInfo* current_track() const noexcept {
        if (segment == SegmentKind::Bumper) {
            if (bumper_order.empty() || bumper_pos >= bumper_order.size()) return nullptr;
            return &cfg.bumpers.tracks[bumper_order[bumper_pos]];
        }
        if (segment == SegmentKind::Ad) {
            if (ad_order.empty() || ad_pos >= ad_order.size()) return nullptr;
            return &cfg.ads.tracks[ad_order[ad_pos]];
        }
        if (order.empty() || order_pos >= order.size()) return nullptr;
        return &cfg.tracks[order[order_pos]];
    }

    core::TrackInfo* current_track_mut() noexcept {
        return const_cast<core::TrackInfo*>(current_track());
    }

    float current_gain() const noexcept {
        if (segment == SegmentKind::Bumper) return cfg.volume * cfg.bumpers.volume;
        if (segment == SegmentKind::Ad) return cfg.volume * cfg.ads.volume;
        return cfg.volume;
    }

    double default_duration() const noexcept {
        if (segment == SegmentKind::Bumper) return 8.0;
        if (segment == SegmentKind::Ad) return 30.0;
        return 180.0;
    }

    void fill_hud_labels(std::string& title, std::string& artist) const {
        const core::TrackInfo* t = current_track();
        if (!t) {
            title.clear();
            artist.clear();
            return;
        }
        if (segment == SegmentKind::Bumper) {
            title = !t->title.empty() ? t->title : cfg.bumpers.hud_title;
            artist = !t->artist.empty() ? t->artist : cfg.bumpers.hud_artist;
            return;
        }
        if (segment == SegmentKind::Ad) {
            title = !t->title.empty() ? t->title : cfg.ads.hud_title;
            artist = !t->artist.empty() ? t->artist : cfg.ads.hud_artist;
            return;
        }
        title = t->title;
        artist = t->artist;
    }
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
    merged_configs_ = report.merged_stations;
    streaming_configs_ = report.streaming_stations;
    warnings_ = report.warnings;
    bus_.set_master_boost_db(config_.master_boost_db);

    stations_.clear();
    stations_.reserve(local_configs_.size() + merged_configs_.size());
    uint64_t seed_base = GetTickCount64();

    auto append_station = [&](const core::StationConfig& cfg, bool is_merge, size_t slot) {
        auto rt = std::make_unique<RuntimeStation>();
        rt->cfg = cfg;
        rt->is_merge = is_merge;
        rt->rng_seed = static_cast<uint32_t>(seed_base ^ ((cfg.station_hash ? cfg.station_hash : static_cast<uint32_t>(slot + 1)) * 2654435761u));
        rebuild_order(*rt, false);
        rebuild_interstitial_decks(*rt);
        if (const core::TrackInfo* t = rt->current_track()) {
            rt->track_duration_sec = t->duration_sec > 0.0 ? t->duration_sec : rt->default_duration();
        }
        bus_.set_station_gain(static_cast<int>(slot), rt->current_gain());
        stations_.push_back(std::move(rt));
    };

    for (size_t i = 0; i < local_configs_.size(); ++i) {
        append_station(local_configs_[i], false, i);
    }
    for (size_t i = 0; i < merged_configs_.size(); ++i) {
        append_station(merged_configs_[i], true, local_configs_.size() + i);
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

    auto apply_update = [&](size_t idx, const core::StationConfig& updated, core::StationConfig& cfg_slot) {
        RuntimeStation& rt = *stations_[idx];
        rt.cfg.name = updated.name;
        rt.cfg.shuffle = updated.shuffle;
        rt.cfg.volume = updated.volume;
        rt.cfg.world_genre = updated.world_genre;
        rt.cfg.world_share = updated.world_share;
        rt.cfg.merge_chance = updated.merge_chance;
        rt.cfg.tracks = updated.tracks;
        rt.cfg.bumpers = updated.bumpers;
        rt.cfg.ads = updated.ads;
        cfg_slot = rt.cfg;

        rt.decoder.reset();
        rt.decoder_open = false;
        rt.segment = SegmentKind::Song;
        rt.songs_since_bumper = 0;
        rt.songs_since_ad = 0;
        rt.ads_remaining_in_break = 0;
        rt.bumper_after_break = false;
        rt.track_pos_sec = 0.0;
        rt.pending_flush = true;
        rebuild_order(rt, false);
        rebuild_interstitial_decks(rt);
        bus_.set_station_gain(static_cast<int>(idx), rt.current_gain());
        if (const core::TrackInfo* t = rt.current_track()) {
            rt.track_duration_sec = t->duration_sec > 0.0 ? t->duration_sec : rt.default_duration();
        } else {
            rt.track_duration_sec = 0.0;
        }
    };

    for (size_t i = 0; i < local_configs_.size(); ++i) {
        for (const auto& cand : report.local_stations) {
            if (cand.id == stations_[i]->cfg.id) {
                apply_update(i, cand, local_configs_[i]);
                break;
            }
        }
    }
    for (size_t i = 0; i < merged_configs_.size(); ++i) {
        size_t slot = local_configs_.size() + i;
        for (const auto& cand : report.merged_stations) {
            if (cand.id == stations_[slot]->cfg.id) {
                apply_update(slot, cand, merged_configs_[i]);
                break;
            }
        }
    }
    return report;
}

int RadioManager::station_count() const noexcept {
    return static_cast<int>(local_configs_.size());
}

int RadioManager::merged_count() const noexcept {
    return static_cast<int>(merged_configs_.size());
}

int RadioManager::total_feed_count() const noexcept {
    return static_cast<int>(local_configs_.size() + merged_configs_.size());
}

int RadioManager::find_by_hash(uint32_t station_hash) const noexcept {
    if (station_hash == 0) return -1;
    for (size_t i = 0; i < local_configs_.size(); ++i) {
        if (local_configs_[i].station_hash == station_hash) {
            return static_cast<int>(i);
        }
    }
    for (size_t i = 0; i < merged_configs_.size(); ++i) {
        if (merged_configs_[i].station_hash == station_hash) {
            return static_cast<int>(local_configs_.size() + i);
        }
    }
    return -1;
}

void RadioManager::bind_merged_station(int merged_index, uint32_t stock_station_hash) {
    std::lock_guard lock(state_mutex_);
    if (merged_index < 0 || merged_index >= static_cast<int>(merged_configs_.size())) return;
    merged_configs_[merged_index].station_hash = stock_station_hash;
    size_t slot = local_configs_.size() + static_cast<size_t>(merged_index);
    if (slot < stations_.size()) {
        stations_[slot]->cfg.station_hash = stock_station_hash;
    }
}

void RadioManager::trigger_merged_slot(int feed_index) {
    std::lock_guard lock(state_mutex_);
    if (feed_index < 0 || feed_index >= static_cast<int>(stations_.size())) return;
    RuntimeStation& rt = *stations_[feed_index];
    if (!rt.is_merge || rt.order.empty()) return;

    if (rt.merged_has_started) {
        advance_deck_pos(rt.order, rt.order_pos, rt.cfg.shuffle, rt.rng_seed);
    } else {
        rt.merged_has_started = true;
    }

    bool play_bumper = rt.cfg.bumpers.enabled &&
                       !rt.bumper_order.empty() &&
                       rt.cfg.bumpers.every_songs > 0 &&
                       rt.songs_since_bumper >= rt.cfg.bumpers.every_songs;
    if (play_bumper) {
        rt.songs_since_bumper = 0;
        if (rt.bumper_started) {
            advance_deck_pos(rt.bumper_order, rt.bumper_pos, rt.cfg.bumpers.shuffle, rt.rng_seed);
        } else {
            rt.bumper_started = true;
        }
        rt.segment = SegmentKind::Bumper;
    } else {
        rt.segment = SegmentKind::Song;
    }

    rt.decoder.reset();
    rt.decoder_open = false;
    rt.track_pos_sec = 0.0;
    rt.merged_slot_active = true;
    rt.merged_slot_eof = false;
    rt.pending_flush = false;
    bus_.flush(feed_index);
    bus_.set_station_gain(feed_index, rt.current_gain());
    if (const core::TrackInfo* t = rt.current_track()) {
        rt.track_duration_sec = t->duration_sec > 0.0 ? t->duration_sec : rt.default_duration();
    }
}

void RadioManager::end_merged_slot(int feed_index) {
    std::lock_guard lock(state_mutex_);
    if (feed_index < 0 || feed_index >= static_cast<int>(stations_.size())) return;
    RuntimeStation& rt = *stations_[feed_index];
    if (!rt.is_merge) return;
    rt.merged_slot_active = false;
    rt.merged_slot_eof = false;
    rt.decoder.reset();
    rt.decoder_open = false;
    bus_.flush(feed_index);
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
    rt.segment = SegmentKind::Song;
    rt.ads_remaining_in_break = 0;
    rt.bumper_after_break = false;
    rt.order_pos = (rt.order_pos + 1) % rt.order.size();
    rt.track_pos_sec = 0.0;
    rt.decoder.reset();
    rt.decoder_open = false;
    rt.pending_flush = true;
    bus_.set_station_gain(idx, rt.current_gain());
    const core::TrackInfo& t = rt.cfg.tracks[rt.order[rt.order_pos]];
    rt.track_duration_sec = t.duration_sec > 0.0 ? t.duration_sec : 180.0;
}

void RadioManager::prev_track(int idx) {
    std::lock_guard lock(state_mutex_);
    if (idx < 0 || idx >= static_cast<int>(stations_.size())) return;
    RuntimeStation& rt = *stations_[idx];
    if (rt.order.empty()) return;
    rt.segment = SegmentKind::Song;
    rt.ads_remaining_in_break = 0;
    rt.bumper_after_break = false;
    if (rt.track_pos_sec <= 4.0) {
        rt.order_pos = (rt.order_pos + rt.order.size() - 1) % rt.order.size();
    }
    rt.track_pos_sec = 0.0;
    rt.decoder.reset();
    rt.decoder_open = false;
    rt.pending_flush = true;
    bus_.set_station_gain(idx, rt.current_gain());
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
    if (idx < static_cast<int>(local_configs_.size())) {
        local_configs_[idx].shuffle = rt.cfg.shuffle;
    } else {
        merged_configs_[idx - local_configs_.size()].shuffle = rt.cfg.shuffle;
    }
    rebuild_order(rt, true);
}

void RadioManager::adjust_volume(int idx, float delta) {
    std::lock_guard lock(state_mutex_);
    if (idx < 0 || idx >= static_cast<int>(stations_.size())) return;
    RuntimeStation& rt = *stations_[idx];
    rt.cfg.volume = std::clamp(std::round((rt.cfg.volume + delta) * 100.0f) * 0.01f, 0.0f, 2.0f);
    if (idx < static_cast<int>(local_configs_.size())) {
        local_configs_[idx].volume = rt.cfg.volume;
    } else {
        merged_configs_[idx - local_configs_.size()].volume = rt.cfg.volume;
    }
    bus_.set_station_gain(idx, rt.current_gain());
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
    snap.is_merge = rt.is_merge;
    snap.segment_kind = rt.segment;
    snap.is_interstitial = (rt.segment != SegmentKind::Song);
    snap.shuffle = rt.cfg.shuffle;
    snap.paused = rt.paused;
    snap.volume = rt.cfg.volume;
    snap.station_hash = rt.cfg.station_hash;
    snap.track_count = rt.cfg.tracks.size();
    snap.elapsed_sec = rt.track_pos_sec;
    snap.duration_sec = rt.track_duration_sec;
    snap.is_playing = rt.is_merge
        ? rt.merged_slot_active
        : ((active_player_station_.load(std::memory_order_acquire) == idx) || bus_.was_heard_within(idx, 1500));
    rt.fill_hud_labels(snap.current_title, snap.current_artist);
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
        snap.is_merge = rt.is_merge;
        snap.segment_kind = rt.segment;
        snap.is_interstitial = (rt.segment != SegmentKind::Song);
        snap.shuffle = rt.cfg.shuffle;
        snap.paused = rt.paused;
        snap.volume = rt.cfg.volume;
        snap.station_hash = rt.cfg.station_hash;
        snap.track_count = rt.cfg.tracks.size();
        snap.elapsed_sec = rt.track_pos_sec;
        snap.duration_sec = rt.track_duration_sec;
        snap.is_playing = rt.is_merge
            ? rt.merged_slot_active
            : ((active == static_cast<int>(i)) || bus_.was_heard_within(static_cast<int>(i), 1500));
        rt.fill_hud_labels(snap.current_title, snap.current_artist);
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

    fill_deck(rt.order, rt.cfg.tracks.size(), rt.cfg.shuffle, rt.rng_seed);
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

void RadioManager::rebuild_interstitial_decks(RuntimeStation& rt) {
    fill_deck(rt.bumper_order, rt.cfg.bumpers.tracks.size(), rt.cfg.bumpers.shuffle, rt.rng_seed);
    rt.bumper_pos = 0;
    rt.bumper_started = false;
    fill_deck(rt.ad_order, rt.cfg.ads.tracks.size(), rt.cfg.ads.shuffle, rt.rng_seed);
    rt.ad_pos = 0;
    rt.ad_started = false;
}

void RadioManager::advance_segment(RuntimeStation& rt) {
    if (rt.order.empty()) return;

    if (rt.segment == SegmentKind::Song) {
        ++rt.songs_since_bumper;
        ++rt.songs_since_ad;

        bool ad_due = rt.cfg.ads.enabled &&
                      !rt.ad_order.empty() &&
                      rt.cfg.ads.every_songs > 0 &&
                      rt.songs_since_ad >= rt.cfg.ads.every_songs;
        if (ad_due) {
            rt.songs_since_ad = 0;
            int min_b = std::max(1, rt.cfg.ads.min_per_break);
            int max_b = std::max(min_b, rt.cfg.ads.max_per_break);
            int break_len = min_b;
            if (max_b > min_b) {
                std::mt19937 rng(rt.rng_seed++);
                break_len = min_b + static_cast<int>(rng() % static_cast<uint32_t>(max_b - min_b + 1));
            }
            rt.ads_remaining_in_break = break_len - 1;
            rt.bumper_after_break = rt.cfg.bumpers.enabled && !rt.bumper_order.empty();
            if (rt.ad_started) {
                advance_deck_pos(rt.ad_order, rt.ad_pos, rt.cfg.ads.shuffle, rt.rng_seed);
            } else {
                rt.ad_started = true;
            }
            rt.segment = SegmentKind::Ad;
        } else {
            bool bumper_due = rt.cfg.bumpers.enabled &&
                              !rt.bumper_order.empty() &&
                              rt.cfg.bumpers.every_songs > 0 &&
                              rt.songs_since_bumper >= rt.cfg.bumpers.every_songs;
            if (bumper_due) {
                rt.songs_since_bumper = 0;
                if (rt.bumper_started) {
                    advance_deck_pos(rt.bumper_order, rt.bumper_pos, rt.cfg.bumpers.shuffle, rt.rng_seed);
                } else {
                    rt.bumper_started = true;
                }
                rt.segment = SegmentKind::Bumper;
            } else {
                advance_deck_pos(rt.order, rt.order_pos, rt.cfg.shuffle, rt.rng_seed);
                rt.segment = SegmentKind::Song;
            }
        }
    } else if (rt.segment == SegmentKind::Ad) {
        if (rt.ads_remaining_in_break > 0 && !rt.ad_order.empty()) {
            --rt.ads_remaining_in_break;
            advance_deck_pos(rt.ad_order, rt.ad_pos, rt.cfg.ads.shuffle, rt.rng_seed);
            rt.segment = SegmentKind::Ad;
        } else if (rt.bumper_after_break && !rt.bumper_order.empty()) {
            rt.bumper_after_break = false;
            rt.songs_since_bumper = 0;
            if (rt.bumper_started) {
                advance_deck_pos(rt.bumper_order, rt.bumper_pos, rt.cfg.bumpers.shuffle, rt.rng_seed);
            } else {
                rt.bumper_started = true;
            }
            rt.segment = SegmentKind::Bumper;
        } else {
            rt.bumper_after_break = false;
            advance_deck_pos(rt.order, rt.order_pos, rt.cfg.shuffle, rt.rng_seed);
            rt.segment = SegmentKind::Song;
        }
    } else {
        advance_deck_pos(rt.order, rt.order_pos, rt.cfg.shuffle, rt.rng_seed);
        rt.segment = SegmentKind::Song;
    }

    if (const core::TrackInfo* t = rt.current_track()) {
        rt.track_duration_sec = t->duration_sec > 0.0 ? t->duration_sec : rt.default_duration();
    }
}

bool RadioManager::open_current_segment(int idx, RuntimeStation& rt, double seek_sec) {
    if (rt.order.empty()) return false;

    size_t max_tries = rt.order.size() + 4;
    while (max_tries-- > 0) {
        core::TrackInfo* t = rt.current_track_mut();
        if (t) {
            auto dec = open_file(t->path);
            if (dec) {
                double dur = dec->duration_seconds();
                if (dur > 0.0) {
                    rt.track_duration_sec = dur;
                    t->duration_sec = dur;
                }
                if (rt.segment == SegmentKind::Song && seek_sec > 0.25 && rt.track_duration_sec > 1.0) {
                    double clamped = std::fmod(seek_sec, rt.track_duration_sec);
                    dec->seek_seconds(clamped);
                    rt.track_pos_sec = clamped;
                } else {
                    rt.track_pos_sec = 0.0;
                }
                bus_.set_station_gain(idx, rt.current_gain());
                rt.decoder = std::move(dec);
                rt.decoder_open = true;
                return true;
            }
        }
        if (rt.is_merge) {
            if (rt.segment == SegmentKind::Bumper) {
                rt.segment = SegmentKind::Song;
            } else {
                advance_deck_pos(rt.order, rt.order_pos, rt.cfg.shuffle, rt.rng_seed);
            }
        } else {
            advance_segment(rt);
        }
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
        advance_segment(rt);
    }
}

void RadioManager::step_station(int idx, RuntimeStation& rt, double dt_sec) {
    if (rt.order.empty()) return;

    if (rt.is_merge) {
        if (!rt.merged_slot_active) {
            if (rt.decoder_open) {
                rt.decoder.reset();
                rt.decoder_open = false;
            }
            return;
        }
        if (rt.merged_slot_eof || rt.paused || global_hold_.load(std::memory_order_acquire)) {
            return;
        }
    } else {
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
    }

    if (rt.pending_flush) {
        bus_.flush(idx);
        rt.pending_flush = false;
    }

    if (!rt.decoder_open) {
        double seek = (!rt.is_merge && config_.radio_clock) ? rt.track_pos_sec : 0.0;
        if (!open_current_segment(idx, rt, seek)) {
            if (rt.is_merge) {
                rt.merged_slot_eof = true;
                bus_.set_eof(idx, true);
            }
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

        rt.track_pos_sec = 0.0;
        rt.decoder.reset();
        rt.decoder_open = false;

        if (rt.is_merge) {
            if (rt.segment == SegmentKind::Bumper) {
                rt.segment = SegmentKind::Song;
                if (!open_current_segment(idx, rt, 0.0)) {
                    rt.merged_slot_eof = true;
                    bus_.set_eof(idx, true);
                    break;
                }
                continue;
            }
            ++rt.songs_since_bumper;
            rt.merged_slot_eof = true;
            bus_.set_eof(idx, true);
            break;
        }

        advance_segment(rt);
        if (!open_current_segment(idx, rt, 0.0)) {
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
