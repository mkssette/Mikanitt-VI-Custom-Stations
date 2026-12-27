#pragma once

#include "core/station_loader.hpp"

#include <cstddef>
#include <cstdint>

namespace mikavistation::audio {

inline constexpr unsigned kBusSampleRate = 48000;

class AudioBus {
public:
    AudioBus();
    ~AudioBus();

    void reset_all();
    void set_master_boost_db(float db) noexcept;
    void set_station_gain(int station, float gain) noexcept;
    void set_held(int station, bool held) noexcept;
    void set_eof(int station, bool eof) noexcept;
    bool is_eof(int station) const noexcept;

    void push_pcm(int station, const int16_t* stereo, size_t frames, unsigned src_rate);
    void flush(int station);

    uint64_t reader_start(int station, unsigned lead_frames) const noexcept;
    size_t peek(int station, uint64_t* cursor, int16_t* out, size_t max_frames) noexcept;
    void set_reader_cursor(int station, uint64_t cursor, bool active) noexcept;
    long long reader_depth(int station) const noexcept;
    long long reader_ahead(int station, uint64_t cursor) const noexcept;

    void note_heard(int station) noexcept;
    bool was_heard_within(int station, uint64_t ms) const noexcept;
    uint64_t written_frames(int station) const noexcept;

private:
    struct Impl;
    Impl* impl_;
};

}
