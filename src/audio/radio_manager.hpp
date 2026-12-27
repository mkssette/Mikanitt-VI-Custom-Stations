#pragma once

#include "audio/audio_bus.hpp"
#include "core/station_loader.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mikavistation::audio {

enum class SegmentKind : uint8_t {
    Song,
    Bumper,
    Ad
};

struct StationSnapshot {
    std::string id;
    std::string name;
    core::SourceKind source = core::SourceKind::Local;
    bool coming_soon = false;
    bool is_merge = false;
    bool is_interstitial = false;
    SegmentKind segment_kind = SegmentKind::Song;
    bool shuffle = true;
    bool paused = false;
    float volume = 1.0f;
    uint32_t station_hash = 0;
    size_t track_count = 0;
    std::string current_title;
    std::string current_artist;
    double elapsed_sec = 0.0;
    double duration_sec = 0.0;
    bool is_playing = false;
};

class RadioManager {
public:
    explicit RadioManager(AudioBus& bus);
    ~RadioManager();

    bool initialize(const std::filesystem::path& data_root);
    void start_worker();
    void stop_worker();

    core::LoadReport reload_playlists();

    int station_count() const noexcept;
    int merged_count() const noexcept;
    int total_feed_count() const noexcept;
    int find_by_hash(uint32_t station_hash) const noexcept;
    const std::vector<core::StationConfig>& local_configs() const noexcept { return local_configs_; }
    const std::vector<core::StationConfig>& merged_configs() const noexcept { return merged_configs_; }
    const std::vector<core::StationConfig>& streaming_configs() const noexcept { return streaming_configs_; }
    const core::GlobalConfig& global_config() const noexcept { return config_; }
    const std::vector<std::string>& load_warnings() const noexcept { return warnings_; }

    void bind_merged_station(int merged_index, uint32_t stock_station_hash);
    void trigger_merged_slot(int feed_index);
    void end_merged_slot(int feed_index);

    void set_active_player_station(int index) noexcept;
    int active_player_station() const noexcept;
    void set_global_hold(bool held) noexcept;

    void next_track(int station_index);
    void prev_track(int station_index);
    void toggle_pause(int station_index);
    void toggle_shuffle(int station_index);
    void adjust_volume(int station_index, float delta);

    StationSnapshot snapshot(int station_index) const;
    std::vector<StationSnapshot> all_snapshots() const;

private:
    struct RuntimeStation;
    void worker_loop();
    void step_station(int idx, RuntimeStation& rt, double dt_sec);
    void rebuild_order(RuntimeStation& rt, bool keep_current);
    void rebuild_interstitial_decks(RuntimeStation& rt);
    bool open_current_segment(int idx, RuntimeStation& rt, double seek_sec);
    void advance_segment(RuntimeStation& rt);
    void advance_virtual_clock(RuntimeStation& rt, double dt_sec);

    AudioBus& bus_;
    std::filesystem::path data_root_;
    core::GlobalConfig config_;
    std::vector<core::StationConfig> local_configs_;
    std::vector<core::StationConfig> merged_configs_;
    std::vector<core::StationConfig> streaming_configs_;
    std::vector<std::string> warnings_;
    std::vector<std::unique_ptr<RuntimeStation>> stations_;

    mutable std::mutex state_mutex_;
    std::atomic<int> active_player_station_{-1};
    std::atomic<bool> global_hold_{false};
    std::atomic<bool> running_{false};
    std::thread worker_;
};

}
