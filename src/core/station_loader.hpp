#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mikavistation::core {

inline constexpr int kMaxCustomStations = 90;

enum class SourceKind : uint8_t {
    Local,
    Spotify,
    AppleMusic,
    YouTubeMusic
};

struct TrackInfo {
    std::filesystem::path path;
    std::string title;
    std::string artist;
    double duration_sec = 0.0;
};

struct InterstitialConfig {
    bool enabled = true;
    std::string dir;
    int every_songs = 0;
    int min_per_break = 1;
    int max_per_break = 1;
    bool shuffle = true;
    bool use_shared = false;
    float volume = 1.0f;
    std::string hud_title;
    std::string hud_artist;
    std::vector<TrackInfo> tracks;
};

struct StockStationInfo {
    uint32_t hash = 0;
    uint32_t label_hash = 0;
    std::string name;
};

struct StationConfig {
    std::string id;
    std::string folder_name;
    std::string name;
    SourceKind source = SourceKind::Local;
    bool enabled = true;
    bool coming_soon = false;
    bool shuffle = true;
    float volume = 1.0f;
    std::string world_genre = "none";
    int world_share = 0;
    std::string target_station;
    int merge_chance = 50;
    uint32_t station_hash = 0;
    uint64_t logo_key = 0;
    std::filesystem::path folder_path;
    std::filesystem::path logo_path;
    std::filesystem::path songs_path;
    std::vector<TrackInfo> tracks;
    InterstitialConfig bumpers;
    InterstitialConfig ads;

    bool is_merge() const noexcept { return !target_station.empty(); }
};

struct GlobalConfig {
    std::string overlay_key = "F8";
    std::string next_track_key = "PGUP";
    std::string prev_track_key = "PGDN";
    std::string pause_key = "PAUSE";
    float master_boost_db = 0.0f;
    bool radio_clock = true;
    bool world_mix_enabled = true;
};

struct LoadReport {
    GlobalConfig config;
    std::vector<StationConfig> local_stations;
    std::vector<StationConfig> merged_stations;
    std::vector<StationConfig> streaming_stations;
    std::vector<std::string> warnings;
};

bool is_supported_audio_extension(std::string_view ext_lower) noexcept;
const char* source_kind_label(SourceKind kind) noexcept;
uint32_t parse_vk_name(std::string_view name, uint32_t fallback_vk) noexcept;
std::filesystem::path resolve_data_root(const std::filesystem::path& module_path);
LoadReport load_all_stations(const std::filesystem::path& data_root);
bool save_global_config(const std::filesystem::path& data_root, const GlobalConfig& config);
bool write_stock_stations_manifest(const std::filesystem::path& data_root, const std::vector<StockStationInfo>& stations);

}
