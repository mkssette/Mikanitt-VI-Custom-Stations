#include "audio/audio_bus.hpp"
#include "audio/audio_decoder.hpp"
#include "audio/radio_manager.hpp"
#include "core/tag_reader.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

#define CHECK(expr)                                                                        \
    do {                                                                                   \
        if (!(expr)) {                                                                     \
            std::fprintf(stderr, "CHECK FAILED (%s:%d): %s\n", __FILE__, __LINE__, #expr); \
            std::exit(1);                                                                  \
        }                                                                                  \
    } while (0)

namespace {

void write_sine_wav(const std::filesystem::path& p, unsigned sr, double duration_sec) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    CHECK(f.good());
    const uint16_t ch = 2;
    const uint16_t bps = 16;
    const uint32_t frames = static_cast<uint32_t>(sr * duration_sec);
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

    constexpr double kTwoPi = 6.283185307179586;
    for (uint32_t i = 0; i < frames; ++i) {
        double phase = kTwoPi * 440.0 * (static_cast<double>(i) / static_cast<double>(sr));
        int16_t sample = static_cast<int16_t>(std::sin(phase) * 16000.0);
        f.write(reinterpret_cast<const char*>(&sample), 2);
        f.write(reinterpret_cast<const char*>(&sample), 2);
    }
}

void test_decoder_and_bus() {
    CHECK(mikavistation::audio::init_decoders());
    std::filesystem::path root = std::filesystem::temp_directory_path() / "mika_test_audio";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    std::filesystem::path wav_path = root / "Artist One - Test Tone.wav";
    write_sine_wav(wav_path, 44100, 1.5);

    auto tags = mikavistation::core::read_audio_tags(wav_path);
    CHECK(tags.artist == "Artist One");
    CHECK(tags.title == "Test Tone");

    auto dec = mikavistation::audio::open_file(wav_path);
    CHECK(dec != nullptr);
    CHECK(dec->sample_rate() == 44100);
    CHECK(std::fabs(dec->duration_seconds() - 1.5) < 0.05);

    mikavistation::audio::AudioBus bus;
    bus.set_master_boost_db(0.0f);
    bus.set_station_gain(0, 1.0f);

    int16_t pcm[2048 * 2]{};
    size_t total_in = 0;
    while (true) {
        size_t got = dec->read_pcm_i16(pcm, 2048);
        if (got == 0) break;
        total_in += got;
        bus.push_pcm(0, pcm, got, dec->sample_rate());
    }
    CHECK(total_in >= 66000);

    uint64_t written = bus.written_frames(0);
    CHECK(written >= 70000 && written <= 74000);

    uint64_t cursor = bus.reader_start(0, 48000);
    int16_t out[1024 * 2]{};
    size_t read = bus.peek(0, &cursor, out, 1024);
    CHECK(read == 1024);

    int peak = 0;
    for (size_t i = 0; i < read * 2; ++i) {
        int v = out[i] < 0 ? -out[i] : out[i];
        if (v > peak) peak = v;
    }
    CHECK(peak > 8000);

    CHECK(dec->seek_seconds(0.5));
    size_t after_seek = dec->read_pcm_i16(pcm, 512);
    CHECK(after_seek == 512);

    bus.set_held(0, true);
    size_t held_read = bus.peek(0, &cursor, out, 256);
    CHECK(held_read == 256);
    for (size_t i = 0; i < held_read * 2; ++i) {
        CHECK(out[i] == 0);
    }

    dec.reset();
    mikavistation::audio::shutdown_decoders();
    std::filesystem::remove_all(root, ec);
}

void test_radio_clock_and_controls() {
    CHECK(mikavistation::audio::init_decoders());
    std::filesystem::path root = std::filesystem::temp_directory_path() / "mika_test_manager";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    std::filesystem::path radio_dir = root / "stations" / "TestFM";
    std::filesystem::create_directories(radio_dir / "songs");
    {
        std::ofstream mf(radio_dir / "metadata.json", std::ios::binary | std::ios::trunc);
        mf << R"({"id":"test-fm","name":"Test FM","source":"local","shuffle":false,"volume":1.0})";
    }
    write_sine_wav(radio_dir / "songs" / "01 - Alpha.wav", 48000, 1.0);
    write_sine_wav(radio_dir / "songs" / "02 - Beta.wav", 48000, 1.0);

    mikavistation::audio::AudioBus bus;
    mikavistation::audio::RadioManager mgr(bus);
    CHECK(mgr.initialize(root));
    CHECK(mgr.station_count() == 1);

    auto s0 = mgr.snapshot(0);
    CHECK(s0.current_title == "Alpha");

    mgr.next_track(0);
    auto s1 = mgr.snapshot(0);
    CHECK(s1.current_title == "Beta");

    mgr.adjust_volume(0, -0.3f);
    CHECK(std::fabs(mgr.snapshot(0).volume - 0.7f) < 0.01f);

    mgr.toggle_pause(0);
    CHECK(mgr.snapshot(0).paused);

    mikavistation::audio::shutdown_decoders();
    std::filesystem::remove_all(root, ec);
}

void test_bumpers_ads_and_merge_playback() {
    CHECK(mikavistation::audio::init_decoders());
    std::filesystem::path root = std::filesystem::temp_directory_path() / "mika_test_bumpers_merge";
    std::error_code ec;
    std::filesystem::remove_all(root, ec);

    std::filesystem::path radio_dir = root / "stations" / "BreakFM";
    std::filesystem::create_directories(radio_dir / "songs");
    std::filesystem::create_directories(radio_dir / "bumpers");
    std::filesystem::create_directories(radio_dir / "ads");
    {
        std::ofstream mf(radio_dir / "metadata.json", std::ios::binary | std::ios::trunc);
        mf << R"({
            "id": "break-fm",
            "name": "Break FM",
            "source": "local",
            "shuffle": false,
            "volume": 1.0,
            "bumpers": { "enabled": true, "dir": "bumpers", "every_songs": 1, "shuffle": false, "hud_title": "Break ID" },
            "ads": { "enabled": true, "dir": "ads", "use_shared": false, "every_songs": 2, "min_per_break": 1, "max_per_break": 1, "shuffle": false, "hud_title": "Ad Spot" }
        })";
    }
    write_sine_wav(radio_dir / "songs" / "01 - One.wav", 48000, 0.05);
    write_sine_wav(radio_dir / "songs" / "02 - Two.wav", 48000, 0.05);
    write_sine_wav(radio_dir / "bumpers" / "b1.wav", 48000, 0.05);
    write_sine_wav(radio_dir / "ads" / "a1.wav", 48000, 0.05);

    std::filesystem::path merge_dir = root / "merges" / "BaseMerge";
    std::filesystem::create_directories(merge_dir / "songs");
    {
        std::ofstream mf(merge_dir / "metadata.json", std::ios::binary | std::ios::trunc);
        mf << R"({
            "id": "base-merge",
            "target_station": "The Vault",
            "shuffle": false,
            "merge_chance": 100,
            "bumpers": false,
            "ads": false
        })";
    }
    write_sine_wav(merge_dir / "songs" / "Band - Custom Cut.wav", 48000, 0.05);

    mikavistation::audio::AudioBus bus;
    mikavistation::audio::RadioManager mgr(bus);
    CHECK(mgr.initialize(root));
    CHECK(mgr.station_count() == 1);
    CHECK(mgr.merged_count() == 1);
    CHECK(mgr.total_feed_count() == 2);

    mgr.bind_merged_station(0, 0xCAFEBABEu);
    CHECK(mgr.find_by_hash(0xCAFEBABEu) == 1);

    mgr.set_active_player_station(0);
    mgr.start_worker();

    bool saw_bumper = false;
    bool saw_ad = false;
    uint64_t cur0 = 0;
    int16_t sink[2048 * 2]{};
    for (int iter = 0; iter < 80; ++iter) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        bus.peek(0, &cur0, sink, 2048);
        bus.set_reader_cursor(0, cur0, true);
        auto snap = mgr.snapshot(0);
        if (snap.segment_kind == mikavistation::audio::SegmentKind::Bumper) {
            CHECK(snap.is_interstitial);
            CHECK(snap.current_title == "Break ID");
            saw_bumper = true;
        }
        if (snap.segment_kind == mikavistation::audio::SegmentKind::Ad) {
            CHECK(snap.is_interstitial);
            CHECK(snap.current_title == "Ad Spot");
            saw_ad = true;
        }
        if (saw_bumper && saw_ad) break;
    }
    CHECK(saw_bumper);
    CHECK(saw_ad);

    mgr.trigger_merged_slot(1);
    bool reached_eof = false;
    for (int iter = 0; iter < 60; ++iter) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (bus.is_eof(1)) {
            reached_eof = true;
            break;
        }
    }
    CHECK(reached_eof);
    CHECK(bus.written_frames(1) >= 2000);
    auto msnap = mgr.snapshot(1);
    CHECK(msnap.is_merge);
    CHECK(msnap.current_title == "Custom Cut");
    CHECK(msnap.current_artist == "Band");

    mgr.end_merged_slot(1);
    CHECK(!bus.is_eof(1));

    mgr.stop_worker();
    mikavistation::audio::shutdown_decoders();
    std::filesystem::remove_all(root, ec);
}

}

int main() {
    test_decoder_and_bus();
    test_radio_clock_and_controls();
    test_bumpers_ads_and_merge_playback();
    std::printf("test_audio_pipeline: OK\n");
    return 0;
}
