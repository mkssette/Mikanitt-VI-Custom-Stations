#include "core/station_loader.hpp"
#include "core/hash_utils.hpp"
#include "core/json_lite.hpp"
#include "core/tag_reader.hpp"
#include "core/utf_utils.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <unordered_set>

namespace mikavistation::core {

namespace {

bool read_text_file(const std::filesystem::path& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

SourceKind parse_source_kind(std::string_view raw) noexcept {
    std::string lower = ascii_lower(trim_ascii(raw));
    if (lower == "spotify") return SourceKind::Spotify;
    if (lower == "apple_music" || lower == "apple-music" || lower == "applemusic") return SourceKind::AppleMusic;
    if (lower == "youtube_music" || lower == "youtube-music" || lower == "youtubemusic" || lower == "ytmusic") {
        return SourceKind::YouTubeMusic;
    }
    return SourceKind::Local;
}

std::string sanitize_id(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_') {
            out.push_back(c);
        } else if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else if (c == ' ') {
            out.push_back('-');
        }
    }
    return out;
}

std::vector<TrackInfo> scan_audio_directory(const std::filesystem::path& dir, bool keep_tags) {
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec)) {
        return {};
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        std::string ext = ascii_lower(wide_to_utf8(entry.path().extension().wstring()));
        if (is_supported_audio_extension(ext)) {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end());

    std::vector<TrackInfo> tracks;
    tracks.reserve(files.size());
    for (const auto& file : files) {
        TrackTags tags = read_audio_tags(file);
        TrackInfo info;
        info.path = file;
        if (keep_tags) {
            info.title = std::move(tags.title);
            info.artist = std::move(tags.artist);
        }
        info.duration_sec = tags.duration_sec;
        tracks.push_back(std::move(info));
    }
    return tracks;
}

std::vector<TrackInfo> load_track_list(
    const JsonValue& list_val,
    const std::filesystem::path& primary_dir,
    const std::filesystem::path& station_dir,
    const std::string& station_name,
    bool inherit_tags,
    std::vector<std::string>& warnings) {
    std::vector<TrackInfo> out;
    std::error_code ec;
    for (const JsonValue& item : list_val.arr_val) {
        std::string file_rel;
        std::string title_ov;
        std::string artist_ov;
        if (item.is_string()) {
            file_rel = trim_ascii(item.str_val);
        } else if (item.is_object()) {
            file_rel = trim_ascii(item.get_string("file", ""));
            title_ov = trim_ascii(item.get_string("title", ""));
            artist_ov = trim_ascii(item.get_string("artist", ""));
        }
        if (file_rel.empty()) continue;
        std::filesystem::path tp = primary_dir / utf8_to_wide(file_rel);
        if (!std::filesystem::exists(tp, ec)) {
            tp = station_dir / utf8_to_wide(file_rel);
        }
        if (!std::filesystem::exists(tp, ec) || !std::filesystem::is_regular_file(tp, ec)) {
            warnings.push_back("Track not found in " + station_name + ": " + file_rel);
            continue;
        }
        TrackTags tags = read_audio_tags(tp);
        TrackInfo ti;
        ti.path = tp;
        if (!title_ov.empty()) {
            ti.title = std::move(title_ov);
        } else if (inherit_tags) {
            ti.title = std::move(tags.title);
        }
        if (!artist_ov.empty()) {
            ti.artist = std::move(artist_ov);
        } else if (inherit_tags) {
            ti.artist = std::move(tags.artist);
        }
        ti.duration_sec = tags.duration_sec;
        out.push_back(std::move(ti));
    }
    return out;
}

void load_interstitial(
    const JsonValue& station_obj,
    std::string_view key,
    const std::filesystem::path& station_dir,
    const std::string& station_name,
    const std::vector<TrackInfo>& shared_pool,
    InterstitialConfig& cfg,
    std::vector<std::string>& warnings) {
    const JsonValue* val = station_obj.find(key);
    const JsonValue* explicit_files = nullptr;
    if (val) {
        if (val->is_bool()) {
            cfg.enabled = val->bool_val;
        } else if (val->is_object()) {
            cfg.enabled = val->get_bool("enabled", cfg.enabled);
            cfg.dir = trim_ascii(val->get_string("dir", cfg.dir));
            cfg.every_songs = std::clamp(val->get_int("every_songs", cfg.every_songs), 0, 100);
            cfg.min_per_break = std::clamp(val->get_int("min_per_break", cfg.min_per_break), 1, 10);
            cfg.max_per_break = std::clamp(val->get_int("max_per_break", cfg.max_per_break), cfg.min_per_break, 10);
            cfg.shuffle = val->get_bool("shuffle", cfg.shuffle);
            cfg.use_shared = val->get_bool("use_shared", cfg.use_shared);
            cfg.volume = std::clamp(static_cast<float>(val->get_number("volume", cfg.volume)), 0.0f, 2.0f);
            cfg.hud_title = trim_ascii(val->get_string("hud_title", cfg.hud_title));
            cfg.hud_artist = trim_ascii(val->get_string("hud_artist", cfg.hud_artist));
            explicit_files = val->find("files");
            if (!explicit_files) explicit_files = val->find("tracks");
        }
    }

    if (!cfg.enabled) return;

    std::filesystem::path folder = cfg.dir.empty() ? station_dir : (station_dir / utf8_to_wide(cfg.dir));
    if (explicit_files && explicit_files->is_array() && !explicit_files->arr_val.empty()) {
        cfg.tracks = load_track_list(*explicit_files, folder, station_dir, station_name, false, warnings);
    } else if (!cfg.dir.empty()) {
        cfg.tracks = scan_audio_directory(folder, false);
    }

    if (cfg.use_shared && !shared_pool.empty()) {
        std::unordered_set<std::wstring> seen;
        seen.reserve(cfg.tracks.size());
        for (const auto& t : cfg.tracks) {
            seen.insert(t.path.wstring());
        }
        for (const auto& t : shared_pool) {
            if (seen.insert(t.path.wstring()).second) {
                cfg.tracks.push_back(t);
            }
        }
    }
}

void init_interstitial_defaults(StationConfig& st, bool is_merge) {
    st.bumpers.enabled = true;
    st.bumpers.dir = "bumpers";
    st.bumpers.every_songs = 2;
    st.bumpers.min_per_break = 1;
    st.bumpers.max_per_break = 1;
    st.bumpers.shuffle = true;
    st.bumpers.use_shared = false;
    st.bumpers.volume = 1.0f;

    st.ads.enabled = !is_merge;
    st.ads.dir = "ads";
    st.ads.every_songs = 4;
    st.ads.min_per_break = 1;
    st.ads.max_per_break = 2;
    st.ads.shuffle = true;
    st.ads.use_shared = !is_merge;
    st.ads.volume = 1.0f;
}

bool parse_station_folder(
    const std::filesystem::path& dir,
    bool force_merge,
    const std::vector<TrackInfo>& shared_ads,
    std::unordered_set<uint32_t>& used_hashes,
    LoadReport& report) {
    std::error_code ec;
    std::filesystem::path meta_path = dir / "metadata.json";
    if (!std::filesystem::exists(meta_path, ec)) {
        return false;
    }
    std::string text;
    if (!read_text_file(meta_path, text)) {
        report.warnings.push_back("Failed to read " + wide_to_utf8(meta_path.wstring()));
        return false;
    }
    JsonParseResult parsed = json_parse(text);
    if (!parsed.ok || !parsed.value.is_object()) {
        report.warnings.push_back("Invalid metadata.json in " + wide_to_utf8(dir.filename().wstring()) +
                                  " (line " + std::to_string(parsed.line) + ")");
        return false;
    }
    const JsonValue& obj = parsed.value;

    StationConfig st;
    st.folder_path = dir;
    st.folder_name = wide_to_utf8(dir.filename().wstring());
    st.id = sanitize_id(obj.get_string("id", st.folder_name));
    if (st.id.empty()) st.id = sanitize_id(st.folder_name);
    if (st.id.empty()) st.id = "station";
    st.name = trim_ascii(obj.get_string("name", st.folder_name));
    if (st.name.empty()) st.name = st.folder_name;
    st.source = parse_source_kind(obj.get_string("source", "local"));
    st.enabled = obj.get_bool("enabled", true);
    st.coming_soon = (st.source != SourceKind::Local);
    st.shuffle = obj.get_bool("shuffle", true);
    st.volume = std::clamp(static_cast<float>(obj.get_number("volume", 1.0)), 0.0f, 2.0f);
    st.world_genre = ascii_lower(trim_ascii(obj.get_string("world_genre", "none")));
    st.world_share = std::clamp(obj.get_int("world_share", 0), 0, 100);
    st.target_station = trim_ascii(obj.get_string("target_station", ""));
    if (force_merge && st.target_station.empty()) {
        st.target_station = st.name;
    }
    st.merge_chance = std::clamp(obj.get_int("merge_chance", 50), 0, 100);

    std::string logo_rel = trim_ascii(obj.get_string("logo", "logo.png"));
    if (!logo_rel.empty()) {
        std::filesystem::path candidate = dir / utf8_to_wide(logo_rel);
        if (std::filesystem::exists(candidate, ec) && std::filesystem::is_regular_file(candidate, ec)) {
            st.logo_path = candidate;
        }
    }

    std::string songs_rel = trim_ascii(obj.get_string("songs_dir", "songs"));
    st.songs_path = songs_rel.empty() ? (dir / "songs") : (dir / utf8_to_wide(songs_rel));

    init_interstitial_defaults(st, st.is_merge());

    if (!st.is_merge()) {
        std::string hash_seed = "MIKA_RADIO_" + st.id;
        uint32_t hash = joaat32(hash_seed);
        int suffix = 2;
        while (hash == 0 || used_hashes.contains(hash)) {
            hash = joaat32(hash_seed + "_" + std::to_string(suffix++));
        }
        used_hashes.insert(hash);
        st.station_hash = hash;
        st.logo_key = ui_texture_key("mika-radio-" + st.id);
    }

    if (st.coming_soon) {
        report.streaming_stations.push_back(std::move(st));
        return true;
    }
    if (!st.enabled) {
        return true;
    }

    size_t total_loaded = report.local_stations.size() + report.merged_stations.size();
    if (static_cast<int>(total_loaded) >= kMaxCustomStations) {
        report.warnings.push_back("90-station limit reached; skipped " + st.name);
        return true;
    }

    const JsonValue* tracks_val = obj.find("tracks");
    if (tracks_val && tracks_val->is_array() && !tracks_val->arr_val.empty()) {
        st.tracks = load_track_list(*tracks_val, st.songs_path, dir, st.name, true, report.warnings);
    } else {
        st.tracks = scan_audio_directory(st.songs_path, true);
    }

    static const std::vector<TrackInfo> kNoShared;
    load_interstitial(obj, "bumpers", dir, st.name, kNoShared, st.bumpers, report.warnings);
    load_interstitial(obj, "ads", dir, st.name, shared_ads, st.ads, report.warnings);

    if (st.is_merge()) {
        report.merged_stations.push_back(std::move(st));
    } else {
        report.local_stations.push_back(std::move(st));
    }
    return true;
}

void load_global_config(const std::filesystem::path& data_root, GlobalConfig& cfg, std::vector<std::string>& warnings) {
    std::filesystem::path cfg_path = data_root / "config.json";
    std::error_code ec;
    if (!std::filesystem::exists(cfg_path, ec)) return;

    std::string text;
    if (!read_text_file(cfg_path, text)) {
        warnings.push_back("Failed to read config.json");
        return;
    }
    JsonParseResult parsed = json_parse(text);
    if (!parsed.ok || !parsed.value.is_object()) {
        warnings.push_back("Invalid config.json at line " + std::to_string(parsed.line));
        return;
    }
    const JsonValue& obj = parsed.value;
    cfg.overlay_key = obj.get_string("overlay_key", cfg.overlay_key);
    cfg.next_track_key = obj.get_string("next_track_key", cfg.next_track_key);
    cfg.prev_track_key = obj.get_string("prev_track_key", cfg.prev_track_key);
    cfg.pause_key = obj.get_string("pause_key", cfg.pause_key);
    cfg.master_boost_db = std::clamp(static_cast<float>(obj.get_number("master_boost_db", cfg.master_boost_db)), -12.0f, 12.0f);
    cfg.radio_clock = obj.get_bool("radio_clock", cfg.radio_clock);
    cfg.world_mix_enabled = obj.get_bool("world_mix_enabled", cfg.world_mix_enabled);
}

}

bool is_supported_audio_extension(std::string_view ext_lower) noexcept {
    return ext_lower == ".mp3" || ext_lower == ".wav" || ext_lower == ".flac" ||
           ext_lower == ".ogg" || ext_lower == ".m4a" || ext_lower == ".aac" ||
           ext_lower == ".mp4" || ext_lower == ".wma";
}

const char* source_kind_label(SourceKind kind) noexcept {
    switch (kind) {
        case SourceKind::Local: return "Local";
        case SourceKind::Spotify: return "Spotify";
        case SourceKind::AppleMusic: return "Apple Music";
        case SourceKind::YouTubeMusic: return "YouTube Music";
    }
    return "Local";
}

uint32_t parse_vk_name(std::string_view name, uint32_t fallback_vk) noexcept {
    std::string k = ascii_lower(trim_ascii(name));
    if (k.empty()) return fallback_vk;
    if (k == "none" || k == "off") return 0;
    if (k.size() == 1) {
        char c = k[0];
        if (c >= 'a' && c <= 'z') return static_cast<uint32_t>('A' + (c - 'a'));
        if (c >= '0' && c <= '9') return static_cast<uint32_t>(c);
        if (c == '[') return VK_OEM_4;
        if (c == ']') return VK_OEM_6;
        if (c == '=') return VK_OEM_PLUS;
        if (c == '-') return VK_OEM_MINUS;
    }
    if (k.size() >= 2 && k[0] == 'f') {
        int n = std::atoi(k.c_str() + 1);
        if (n >= 1 && n <= 24) return static_cast<uint32_t>(VK_F1 + (n - 1));
    }
    if (k == "pgup" || k == "pageup") return VK_PRIOR;
    if (k == "pgdn" || k == "pagedown") return VK_NEXT;
    if (k == "home") return VK_HOME;
    if (k == "end") return VK_END;
    if (k == "insert" || k == "ins") return VK_INSERT;
    if (k == "delete" || k == "del") return VK_DELETE;
    if (k == "pause") return VK_PAUSE;
    if (k == "space") return VK_SPACE;
    if (k == "tab") return VK_TAB;
    if (k == "esc" || k == "escape") return VK_ESCAPE;
    if (k.size() > 2 && k[0] == '0' && k[1] == 'x') {
        unsigned long v = std::strtoul(k.c_str() + 2, nullptr, 16);
        if (v > 0 && v < 256) return static_cast<uint32_t>(v);
    }
    return fallback_vk;
}

std::filesystem::path resolve_data_root(const std::filesystem::path& module_path) {
    std::filesystem::path parent = module_path.parent_path();
    std::string dir_name = ascii_lower(wide_to_utf8(parent.filename().wstring()));
    if (dir_name == "plugins") {
        parent = parent.parent_path();
    }
    return parent / "VICustomStations";
}

void bootstrap_default_station(const std::filesystem::path& radios_dir) {
    std::error_code ec;
    std::filesystem::path st_dir = radios_dir / "Kanitt-VI-Radio";
    std::filesystem::create_directories(st_dir / "songs", ec);
    std::filesystem::create_directories(st_dir / "bumpers", ec);
    std::filesystem::create_directories(st_dir / "ads", ec);

    std::filesystem::path meta_path = st_dir / "metadata.json";
    if (std::filesystem::exists(meta_path, ec)) return;

    constexpr std::string_view kDefaultMeta =
        "{\n"
        "  \"id\": \"kanitt_vi_radio\",\n"
        "  \"name\": \"Kanitt VI Radio\",\n"
        "  \"source\": \"local\",\n"
        "  \"enabled\": true,\n"
        "  \"shuffle\": true,\n"
        "  \"volume\": 1.0,\n"
        "  \"world_genre\": \"none\",\n"
        "  \"world_share\": 0,\n"
        "  \"logo\": \"logo.png\",\n"
        "  \"songs_dir\": \"songs\",\n"
        "  \"bumpers\": {\n"
        "    \"enabled\": true,\n"
        "    \"dir\": \"bumpers\",\n"
        "    \"every_songs\": 2,\n"
        "    \"shuffle\": true,\n"
        "    \"volume\": 1.0,\n"
        "    \"hud_title\": \"\",\n"
        "    \"hud_artist\": \"\"\n"
        "  },\n"
        "  \"ads\": {\n"
        "    \"enabled\": true,\n"
        "    \"dir\": \"ads\",\n"
        "    \"use_shared\": true,\n"
        "    \"every_songs\": 4,\n"
        "    \"min_per_break\": 1,\n"
        "    \"max_per_break\": 2,\n"
        "    \"shuffle\": true,\n"
        "    \"volume\": 1.0,\n"
        "    \"hud_title\": \"\",\n"
        "    \"hud_artist\": \"\"\n"
        "  }\n"
        "}\n";

    std::ofstream f(meta_path, std::ios::binary | std::ios::trunc);
    if (f) {
        f.write(kDefaultMeta.data(), static_cast<std::streamsize>(kDefaultMeta.size()));
    }
}

LoadReport load_all_stations(const std::filesystem::path& data_root) {
    LoadReport report;
    std::error_code ec;
    std::filesystem::path radios_dir = data_root / "stations";
    std::filesystem::path merges_dir = data_root / "merges";
    std::filesystem::path shared_ads_dir = data_root / "ads";
    std::filesystem::create_directories(radios_dir, ec);
    std::filesystem::create_directories(merges_dir, ec);
    std::filesystem::create_directories(shared_ads_dir, ec);

    load_global_config(data_root, report.config, report.warnings);
    std::vector<TrackInfo> shared_ads = scan_audio_directory(shared_ads_dir, false);

    auto list_subdirs = [&](const std::filesystem::path& parent) {
        std::vector<std::filesystem::path> dirs;
        for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
            if (ec) break;
            if (entry.is_directory(ec)) {
                dirs.push_back(entry.path());
            }
        }
        std::sort(dirs.begin(), dirs.end());
        return dirs;
    };

    std::vector<std::filesystem::path> station_dirs = list_subdirs(radios_dir);
    std::vector<std::filesystem::path> merge_dirs = list_subdirs(merges_dir);
    if (station_dirs.empty() && merge_dirs.empty()) {
        bootstrap_default_station(radios_dir);
        station_dirs = list_subdirs(radios_dir);
    }

    std::unordered_set<uint32_t> used_hashes;
    for (const auto& dir : station_dirs) {
        parse_station_folder(dir, false, shared_ads, used_hashes, report);
    }
    for (const auto& dir : merge_dirs) {
        parse_station_folder(dir, true, shared_ads, used_hashes, report);
    }

    return report;
}

bool write_stock_stations_manifest(const std::filesystem::path& data_root, const std::vector<StockStationInfo>& stations) {
    std::error_code ec;
    std::filesystem::create_directories(data_root, ec);

    JsonValue arr = JsonValue::make_array();
    arr.arr_val.reserve(stations.size());
    for (const auto& st : stations) {
        JsonValue item = JsonValue::make_object();
        item.obj_val.emplace_back("name", JsonValue::make_string(st.name));
        char hbuf[16];
        std::snprintf(hbuf, sizeof(hbuf), "0x%08X", st.hash);
        item.obj_val.emplace_back("hash", JsonValue::make_string(hbuf));
        arr.arr_val.push_back(std::move(item));
    }

    JsonValue root = JsonValue::make_object();
    root.obj_val.emplace_back("stations", std::move(arr));

    std::ofstream f(data_root / "stock_stations.json", std::ios::binary | std::ios::trunc);
    if (!f) return false;
    std::string out = json_stringify(root, 2);
    f.write(out.data(), static_cast<std::streamsize>(out.size()));
    return f.good();
}

bool save_global_config(const std::filesystem::path& data_root, const GlobalConfig& cfg) {
    std::error_code ec;
    std::filesystem::create_directories(data_root, ec);

    JsonValue root = JsonValue::make_object();
    root.obj_val.emplace_back("overlay_key", JsonValue::make_string(cfg.overlay_key));
    root.obj_val.emplace_back("next_track_key", JsonValue::make_string(cfg.next_track_key));
    root.obj_val.emplace_back("prev_track_key", JsonValue::make_string(cfg.prev_track_key));
    root.obj_val.emplace_back("pause_key", JsonValue::make_string(cfg.pause_key));
    root.obj_val.emplace_back("master_boost_db", JsonValue::make_number(std::round(cfg.master_boost_db * 1000.0) * 0.001));
    root.obj_val.emplace_back("radio_clock", JsonValue::make_bool(cfg.radio_clock));
    root.obj_val.emplace_back("world_mix_enabled", JsonValue::make_bool(cfg.world_mix_enabled));

    std::ofstream f(data_root / "config.json", std::ios::binary | std::ios::trunc);
    if (!f) return false;
    std::string out = json_stringify(root, 2);
    f.write(out.data(), static_cast<std::streamsize>(out.size()));
    return f.good();
}

}
