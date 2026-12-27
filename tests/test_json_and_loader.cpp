#include "core/hash_utils.hpp"
#include "core/json_lite.hpp"
#include "core/station_loader.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#define CHECK(expr)                                                                        \
    do {                                                                                   \
        if (!(expr)) {                                                                     \
            std::fprintf(stderr, "CHECK FAILED (%s:%d): %s\n", __FILE__, __LINE__, #expr); \
            std::exit(1);                                                                  \
        }                                                                                  \
    } while (0)

namespace {

void write_file(const std::filesystem::path& p, const std::string& content) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    CHECK(f.good());
    f.write(content.data(), static_cast<std::streamsize>(content.size()));
}

void write_minimal_wav(const std::filesystem::path& p) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    CHECK(f.good());
    const uint32_t sr = 44100;
    const uint16_t ch = 2;
    const uint16_t bps = 16;
    const uint32_t frames = 441;
    const uint32_t data_bytes = frames * ch * (bps / 8);
    const uint32_t riff_size = 36 + data_bytes;
    const uint32_t fmt_size = 16;
    const uint16_t pcm = 1;
    const uint32_t byte_rate = sr * ch * (bps / 8);
    const uint16_t block_align = ch * (bps / 8);

    f.write("RIFF", 4);
    f.write(reinterpret_cast<const char*>(&riff_size), 4);
    f.write("WAVEfmt ", 8);
    f.write(reinterpret_cast<const char*>(&fmt_size), 4);
    f.write(reinterpret_cast<const char*>(&pcm), 2);
    f.write(reinterpret_cast<const char*>(&ch), 2);
    f.write(reinterpret_cast<const char*>(&sr), 4);
    f.write(reinterpret_cast<const char*>(&byte_rate), 4);
    f.write(reinterpret_cast<const char*>(&block_align), 2);
    f.write(reinterpret_cast<const char*>(&bps), 2);
    f.write("data", 4);
    f.write(reinterpret_cast<const char*>(&data_bytes), 4);
    for (uint32_t i = 0; i < frames * ch; ++i) {
        int16_t s = 0;
        f.write(reinterpret_cast<const char*>(&s), 2);
    }
}

void test_json_parser() {
    auto ok = mikavistation::core::json_parse(R"({
        "name": "Vocaloid \u30E9\u30B8\u30AA",
        "enabled": true,
        "volume": 1.25,
        "tracks": ["a.mp3", {"file": "b.wav", "title": "Track B"}],
        "empty": null
    })");
    CHECK(ok.ok);
    CHECK(ok.value.is_object());
    CHECK(ok.value.get_bool("enabled", false) == true);
    CHECK(std::fabs(ok.value.get_number("volume", 0.0) - 1.25) < 0.001);
    CHECK(ok.value.find("tracks")->arr_val.size() == 2);
    CHECK(ok.value.find("empty")->is_null());

    std::string dumped = mikavistation::core::json_stringify(ok.value, 2);
    auto reparsed = mikavistation::core::json_parse(dumped);
    CHECK(reparsed.ok);
    CHECK(reparsed.value.get_string("name") == ok.value.get_string("name"));

    auto bad = mikavistation::core::json_parse("{ \"a\": [1, 2, }");
    CHECK(!bad.ok);
    CHECK(!bad.error.empty());
}

void test_station_loader() {
    std::filesystem::path root = std::filesystem::temp_directory_path() / "mika_test_stations";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    write_file(root / "config.json", R"({
        "overlay_key": "F9",
        "master_boost_db": 2.5,
        "radio_clock": true,
        "world_mix_enabled": true
    })");

    write_file(root / "stations" / "VocaloidRadio" / "metadata.json", R"({
        "id": "vocaloid-radio",
        "name": "Vocaloid Radio",
        "source": "local",
        "enabled": true,
        "shuffle": false,
        "volume": 0.85,
        "world_genre": "electronic",
        "world_share": 20,
        "bumpers": {
            "enabled": true,
            "dir": "bumpers",
            "every_songs": 1,
            "volume": 0.9,
            "hud_title": "Station ID"
        },
        "ads": {
            "enabled": true,
            "dir": "ads",
            "use_shared": true,
            "every_songs": 2,
            "min_per_break": 1,
            "max_per_break": 2
        }
    })");
    write_minimal_wav(root / "stations" / "VocaloidRadio" / "songs" / "Miku - World is Mine.wav");
    write_minimal_wav(root / "stations" / "VocaloidRadio" / "bumpers" / "id_01.wav");
    write_minimal_wav(root / "stations" / "VocaloidRadio" / "ads" / "local_ad.wav");
    write_minimal_wav(root / "ads" / "shared_ad.wav");

    write_file(root / "merges" / "VaultMix" / "metadata.json", R"({
        "id": "vault-mix",
        "target_station": "The Vault",
        "enabled": true,
        "shuffle": false,
        "merge_chance": 75,
        "bumpers": true,
        "ads": false
    })");
    write_minimal_wav(root / "merges" / "VaultMix" / "songs" / "Artist - Merged Track.wav");
    write_minimal_wav(root / "merges" / "VaultMix" / "bumpers" / "merge_id.wav");

    write_file(root / "stations" / "SpotifyMix" / "metadata.json", R"({
        "id": "spotify-mix",
        "name": "Spotify Mix",
        "source": "spotify",
        "enabled": true
    })");

    write_file(root / "stations" / "BrokenRadio" / "metadata.json", "{ broken json");

    auto report = mikavistation::core::load_all_stations(root);
    CHECK(report.config.overlay_key == "F9");
    CHECK(std::fabs(report.config.master_boost_db - 2.5f) < 0.001f);
    CHECK(report.local_stations.size() == 1);
    CHECK(report.merged_stations.size() == 1);
    CHECK(report.streaming_stations.size() == 1);
    CHECK(report.warnings.size() == 1);

    const auto& st = report.local_stations[0];
    CHECK(st.id == "vocaloid-radio");
    CHECK(st.name == "Vocaloid Radio");
    CHECK(st.source == mikavistation::core::SourceKind::Local);
    CHECK(!st.coming_soon);
    CHECK(!st.shuffle);
    CHECK(st.world_share == 20);
    CHECK(st.station_hash == mikavistation::core::joaat32("MIKA_RADIO_vocaloid-radio"));
    CHECK(st.tracks.size() == 1);
    CHECK(st.tracks[0].artist == "Miku");
    CHECK(st.tracks[0].title == "World is Mine");
    CHECK(st.bumpers.enabled);
    CHECK(st.bumpers.every_songs == 1);
    CHECK(st.bumpers.hud_title == "Station ID");
    CHECK(st.bumpers.tracks.size() == 1);
    CHECK(st.bumpers.tracks[0].title.empty());
    CHECK(st.ads.enabled);
    CHECK(st.ads.every_songs == 2);
    CHECK(st.ads.tracks.size() == 2);

    const auto& mg = report.merged_stations[0];
    CHECK(mg.is_merge());
    CHECK(mg.target_station == "The Vault");
    CHECK(mg.merge_chance == 75);
    CHECK(mg.tracks.size() == 1);
    CHECK(mg.bumpers.enabled);
    CHECK(mg.bumpers.tracks.size() == 1);
    CHECK(!mg.ads.enabled);

    CHECK(mikavistation::core::write_stock_stations_manifest(root, {{0x12345678u, 0x12345678u, "The Vault"}}));
    CHECK(std::filesystem::exists(root / "stock_stations.json"));

    const auto& sp = report.streaming_stations[0];
    CHECK(sp.source == mikavistation::core::SourceKind::Spotify);
    CHECK(sp.coming_soon);

    CHECK(mikavistation::core::parse_vk_name("F8", 0) == 0x77);
    CHECK(mikavistation::core::parse_vk_name("PGUP", 0) == 0x21);

    std::filesystem::remove_all(root, ec);
}

void test_default_station_bootstrap() {
    std::filesystem::path root = std::filesystem::temp_directory_path() / "mika_test_bootstrap";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    auto report = mikavistation::core::load_all_stations(root);
    CHECK(report.local_stations.size() == 1);
    CHECK(report.local_stations[0].id == "kanitt_vi_radio");
    CHECK(report.local_stations[0].name == "Kanitt VI Radio");
    CHECK(std::filesystem::exists(root / "stations" / "Kanitt-VI-Radio" / "metadata.json"));
    CHECK(std::filesystem::is_directory(root / "stations" / "Kanitt-VI-Radio" / "songs"));
    CHECK(std::filesystem::is_directory(root / "stations" / "Kanitt-VI-Radio" / "bumpers"));
    CHECK(std::filesystem::is_directory(root / "stations" / "Kanitt-VI-Radio" / "ads"));

    std::filesystem::remove_all(root, ec);
}

}

int main() {
    test_json_parser();
    test_station_loader();
    test_default_station_bootstrap();
    std::printf("test_json_and_loader: OK\n");
    return 0;
}
