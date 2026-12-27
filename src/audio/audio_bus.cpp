#include "audio/audio_bus.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>

namespace mikavistation::audio {

namespace {

constexpr size_t kRingFrames = kBusSampleRate * 8;
constexpr float kLimiterCeiling = 0.95f;
constexpr float kLimiterRelease = 0.999917f;

uint64_t now_ms() noexcept {
    return GetTickCount64();
}

float catmull_rom(float p0, float p1, float p2, float p3, float t) noexcept {
    float t2 = t * t;
    float t3 = t2 * t;
    return 0.5f * ((2.0f * p1) +
                   (-p0 + p2) * t +
                   (2.0f * p0 - 5.0f * p1 + 4.0f * p2 - p3) * t2 +
                   (-p0 + 3.0f * p1 - 3.0f * p2 + p3) * t3);
}

int16_t float_to_i16(float v) noexcept {
    if (v >= 1.0f) return 32767;
    if (v <= -1.0f) return -32768;
    return static_cast<int16_t>(std::lrintf(v * 32767.0f));
}

struct StationRing {
    std::mutex mutex;
    std::vector<int16_t> samples;
    std::atomic<uint64_t> write_pos{0};
    std::atomic<uint64_t> valid_start{0};
    std::atomic<uint64_t> active_cursor{0};
    std::atomic<bool> reader_active{false};
    std::atomic<bool> held{false};
    std::atomic<bool> eof{false};
    std::atomic<float> gain{1.0f};
    std::atomic<uint64_t> last_heard_ms{0};

    float hist_l[4]{0.0f, 0.0f, 0.0f, 0.0f};
    float hist_r[4]{0.0f, 0.0f, 0.0f, 0.0f};
    double frac = 0.0;
    unsigned last_rate = 0;
    float limiter_env = 1.0f;

    void ensure_allocated() {
        if (samples.empty()) {
            samples.assign(kRingFrames * 2, 0);
        }
    }

    void reset_resampler() noexcept {
        std::memset(hist_l, 0, sizeof(hist_l));
        std::memset(hist_r, 0, sizeof(hist_r));
        frac = 0.0;
        last_rate = 0;
        limiter_env = 1.0f;
    }
};

}

struct AudioBus::Impl {
    std::array<StationRing, core::kMaxCustomStations> rings;
    std::atomic<float> master_linear{1.0f};
};

AudioBus::AudioBus() : impl_(new Impl()) {}
AudioBus::~AudioBus() { delete impl_; }

void AudioBus::reset_all() {
    for (auto& ring : impl_->rings) {
        std::lock_guard lock(ring.mutex);
        ring.samples.clear();
        ring.write_pos.store(0, std::memory_order_release);
        ring.valid_start.store(0, std::memory_order_release);
        ring.active_cursor.store(0, std::memory_order_release);
        ring.reader_active.store(false, std::memory_order_release);
        ring.held.store(false, std::memory_order_release);
        ring.eof.store(false, std::memory_order_release);
        ring.last_heard_ms.store(0, std::memory_order_release);
        ring.reset_resampler();
    }
}

void AudioBus::set_master_boost_db(float db) noexcept {
    db = std::clamp(db, -12.0f, 12.0f);
    impl_->master_linear.store(std::pow(10.0f, db * 0.05f), std::memory_order_release);
}

void AudioBus::set_station_gain(int station, float gain) noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return;
    impl_->rings[station].gain.store(std::clamp(gain, 0.0f, 2.5f), std::memory_order_release);
}

void AudioBus::set_held(int station, bool held) noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return;
    impl_->rings[station].held.store(held, std::memory_order_release);
}

void AudioBus::set_eof(int station, bool eof) noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return;
    impl_->rings[station].eof.store(eof, std::memory_order_release);
}

bool AudioBus::is_eof(int station) const noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return false;
    return impl_->rings[station].eof.load(std::memory_order_acquire);
}

void AudioBus::push_pcm(int station, const int16_t* stereo, size_t frames, unsigned src_rate) {
    if (station < 0 || station >= core::kMaxCustomStations || !stereo || frames == 0 || src_rate == 0) return;

    StationRing& ring = impl_->rings[station];
    std::lock_guard lock(ring.mutex);
    ring.ensure_allocated();

    if (ring.last_rate != src_rate) {
        ring.reset_resampler();
        ring.last_rate = src_rate;
    }

    const float total_gain = ring.gain.load(std::memory_order_acquire) *
                             impl_->master_linear.load(std::memory_order_acquire);
    uint64_t wp = ring.write_pos.load(std::memory_order_relaxed);
    constexpr float kInv32768 = 1.0f / 32768.0f;

    auto emit_frame = [&](float l, float r) {
        l *= total_gain;
        r *= total_gain;
        float peak = std::max(std::fabs(l), std::fabs(r));
        if (peak > kLimiterCeiling) {
            float needed = kLimiterCeiling / peak;
            if (needed < ring.limiter_env) ring.limiter_env = needed;
        } else {
            ring.limiter_env = 1.0f - (1.0f - ring.limiter_env) * kLimiterRelease;
        }
        size_t idx = static_cast<size_t>(wp % kRingFrames) * 2;
        ring.samples[idx] = float_to_i16(l * ring.limiter_env);
        ring.samples[idx + 1] = float_to_i16(r * ring.limiter_env);
        ++wp;
    };

    if (src_rate == kBusSampleRate) {
        for (size_t i = 0; i < frames; ++i) {
            emit_frame(stereo[i * 2] * kInv32768, stereo[i * 2 + 1] * kInv32768);
        }
    } else {
        const double step = static_cast<double>(src_rate) / static_cast<double>(kBusSampleRate);
        for (size_t i = 0; i < frames; ++i) {
            ring.hist_l[0] = ring.hist_l[1];
            ring.hist_l[1] = ring.hist_l[2];
            ring.hist_l[2] = ring.hist_l[3];
            ring.hist_l[3] = stereo[i * 2] * kInv32768;

            ring.hist_r[0] = ring.hist_r[1];
            ring.hist_r[1] = ring.hist_r[2];
            ring.hist_r[2] = ring.hist_r[3];
            ring.hist_r[3] = stereo[i * 2 + 1] * kInv32768;

            while (ring.frac < 1.0) {
                float t = static_cast<float>(ring.frac);
                float l = catmull_rom(ring.hist_l[0], ring.hist_l[1], ring.hist_l[2], ring.hist_l[3], t);
                float r = catmull_rom(ring.hist_r[0], ring.hist_r[1], ring.hist_r[2], ring.hist_r[3], t);
                emit_frame(l, r);
                ring.frac += step;
            }
            ring.frac -= 1.0;
        }
    }

    ring.write_pos.store(wp, std::memory_order_release);
}

void AudioBus::flush(int station) {
    if (station < 0 || station >= core::kMaxCustomStations) return;
    StationRing& ring = impl_->rings[station];
    std::lock_guard lock(ring.mutex);
    uint64_t wp = ring.write_pos.load(std::memory_order_acquire);
    ring.valid_start.store(wp, std::memory_order_release);
    ring.eof.store(false, std::memory_order_release);
    ring.reset_resampler();
}

uint64_t AudioBus::reader_start(int station, unsigned lead_frames) const noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return 0;
    const StationRing& ring = impl_->rings[station];
    uint64_t wp = ring.write_pos.load(std::memory_order_acquire);
    uint64_t vs = ring.valid_start.load(std::memory_order_acquire);
    uint64_t desired = wp > lead_frames ? (wp - lead_frames) : 0;
    if (desired < vs) desired = vs;
    if (wp > kRingFrames && desired < wp - (kRingFrames - 4096)) {
        desired = wp - (kRingFrames - 4096);
    }
    return desired;
}

size_t AudioBus::peek(int station, uint64_t* cursor, int16_t* out, size_t max_frames) noexcept {
    if (station < 0 || station >= core::kMaxCustomStations || !cursor || !out || max_frames == 0) return 0;
    StationRing& ring = impl_->rings[station];
    if (ring.held.load(std::memory_order_acquire)) {
        std::memset(out, 0, max_frames * 2 * sizeof(int16_t));
        return max_frames;
    }

    std::lock_guard lock(ring.mutex);
    if (ring.samples.empty()) return 0;

    uint64_t wp = ring.write_pos.load(std::memory_order_acquire);
    uint64_t vs = ring.valid_start.load(std::memory_order_acquire);
    uint64_t cur = *cursor;
    uint64_t floor_pos = wp > (kRingFrames - 2048) ? (wp - (kRingFrames - 2048)) : 0;
    if (vs > floor_pos) floor_pos = vs;
    if (cur < floor_pos) {
        cur = wp > 14400 ? std::max(floor_pos, wp - 14400) : floor_pos;
    }
    if (cur >= wp) {
        *cursor = wp;
        return 0;
    }

    size_t avail = static_cast<size_t>(std::min<uint64_t>(wp - cur, max_frames));
    for (size_t i = 0; i < avail; ++i) {
        size_t idx = static_cast<size_t>((cur + i) % kRingFrames) * 2;
        out[i * 2] = ring.samples[idx];
        out[i * 2 + 1] = ring.samples[idx + 1];
    }
    *cursor = cur + avail;
    return avail;
}

void AudioBus::set_reader_cursor(int station, uint64_t cursor, bool active) noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return;
    StationRing& ring = impl_->rings[station];
    ring.active_cursor.store(cursor, std::memory_order_release);
    ring.reader_active.store(active, std::memory_order_release);
}

long long AudioBus::reader_depth(int station) const noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return -1;
    const StationRing& ring = impl_->rings[station];
    if (!ring.reader_active.load(std::memory_order_acquire)) return -1;
    uint64_t wp = ring.write_pos.load(std::memory_order_acquire);
    uint64_t cur = ring.active_cursor.load(std::memory_order_acquire);
    if (cur > wp) return 0;
    return static_cast<long long>(wp - cur);
}

long long AudioBus::reader_ahead(int station, uint64_t cursor) const noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return 0;
    const StationRing& ring = impl_->rings[station];
    uint64_t wp = ring.write_pos.load(std::memory_order_acquire);
    uint64_t vs = ring.valid_start.load(std::memory_order_acquire);
    uint64_t eff = std::max(cursor, vs);
    if (eff >= wp) return 0;
    return static_cast<long long>(wp - eff);
}

void AudioBus::note_heard(int station) noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return;
    impl_->rings[station].last_heard_ms.store(now_ms(), std::memory_order_release);
}

bool AudioBus::was_heard_within(int station, uint64_t ms) const noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return false;
    uint64_t last = impl_->rings[station].last_heard_ms.load(std::memory_order_acquire);
    if (last == 0) return false;
    uint64_t cur = now_ms();
    return cur >= last && (cur - last) <= ms;
}

uint64_t AudioBus::written_frames(int station) const noexcept {
    if (station < 0 || station >= core::kMaxCustomStations) return 0;
    return impl_->rings[station].write_pos.load(std::memory_order_acquire);
}

}
