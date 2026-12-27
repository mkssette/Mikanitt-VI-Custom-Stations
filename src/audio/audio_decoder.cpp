#include "audio/audio_decoder.hpp"
#include "core/utf_utils.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"

#define STB_VORBIS_HEADER_ONLY
#include "stb_vorbis.c"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <io.h>
#include <vector>

namespace mikavistation::audio {

namespace {

std::atomic<bool> g_mf_ready{false};

FILE* open_shared_file(const std::filesystem::path& path) {
    HANDLE h = CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    int fd = _open_osfhandle(reinterpret_cast<intptr_t>(h), _O_RDONLY | _O_BINARY);
    if (fd == -1) {
        CloseHandle(h);
        return nullptr;
    }
    FILE* f = _fdopen(fd, "rb");
    if (!f) {
        _close(fd);
        return nullptr;
    }
    return f;
}

size_t file_read_cb(void* user, void* out, size_t bytes) {
    return std::fread(out, 1, bytes, static_cast<FILE*>(user));
}

template <typename TOrigin>
int map_seek_origin(TOrigin origin) noexcept {
    switch (origin) {
        case 0: return SEEK_SET;
        case 1: return SEEK_CUR;
        default: return SEEK_END;
    }
}

void upmix_or_downmix_i16(const int16_t* src, size_t frames, unsigned channels, int16_t* dst) noexcept {
    if (channels == 2) {
        std::memcpy(dst, src, frames * 2 * sizeof(int16_t));
        return;
    }
    if (channels == 1) {
        for (size_t i = 0; i < frames; ++i) {
            int16_t s = src[i];
            dst[i * 2] = s;
            dst[i * 2 + 1] = s;
        }
        return;
    }
    for (size_t i = 0; i < frames; ++i) {
        dst[i * 2] = src[i * channels];
        dst[i * 2 + 1] = src[i * channels + 1];
    }
}

class Mp3Decoder final : public AudioDecoder {
public:
    ~Mp3Decoder() override {
        if (ready_) drmp3_uninit(&mp3_);
        if (file_) std::fclose(file_);
    }

    bool open(const std::filesystem::path& path) {
        file_ = open_shared_file(path);
        if (!file_) return false;
        auto seek_cb = [](void* user, int offset, drmp3_seek_origin origin) -> drmp3_bool32 {
            return _fseeki64(static_cast<FILE*>(user), offset, map_seek_origin(origin)) == 0 ? DRMP3_TRUE : DRMP3_FALSE;
        };
        auto tell_cb = [](void* user, drmp3_int64* cursor) -> drmp3_bool32 {
            long long pos = _ftelli64(static_cast<FILE*>(user));
            if (pos < 0) return DRMP3_FALSE;
            *cursor = pos;
            return DRMP3_TRUE;
        };
        if (!drmp3_init(&mp3_, file_read_cb, seek_cb, tell_cb, nullptr, file_, nullptr)) {
            return false;
        }
        ready_ = true;
        rate_ = mp3_.sampleRate;
        channels_ = mp3_.channels;
        if (rate_ == 0 || channels_ == 0) return false;
        uint64_t total = drmp3_get_pcm_frame_count(&mp3_);
        duration_ = total > 0 ? static_cast<double>(total) / static_cast<double>(rate_) : 0.0;
        return true;
    }

    size_t read_pcm_i16(int16_t* stereo_out, size_t max_frames) override {
        if (!ready_ || max_frames == 0) return 0;
        if (channels_ == 2) {
            return static_cast<size_t>(drmp3_read_pcm_frames_s16(&mp3_, max_frames, stereo_out));
        }
        scratch_.resize(max_frames * channels_);
        size_t got = static_cast<size_t>(drmp3_read_pcm_frames_s16(&mp3_, max_frames, scratch_.data()));
        upmix_or_downmix_i16(scratch_.data(), got, channels_, stereo_out);
        return got;
    }

    bool seek_seconds(double seconds) override {
        if (!ready_ || rate_ == 0) return false;
        if (seconds < 0.0) seconds = 0.0;
        if (!seek_table_built_) {
            seek_points_.resize(1024);
            drmp3_uint32 count = static_cast<drmp3_uint32>(seek_points_.size());
            if (drmp3_calculate_seek_points(&mp3_, &count, seek_points_.data()) && count > 0) {
                seek_points_.resize(count);
                drmp3_bind_seek_table(&mp3_, count, seek_points_.data());
            }
            seek_table_built_ = true;
        }
        uint64_t target = static_cast<uint64_t>(seconds * static_cast<double>(rate_));
        return drmp3_seek_to_pcm_frame(&mp3_, target) == DRMP3_TRUE;
    }

    unsigned sample_rate() const noexcept override { return rate_; }
    double duration_seconds() const noexcept override { return duration_; }

private:
    FILE* file_ = nullptr;
    drmp3 mp3_{};
    bool ready_ = false;
    bool seek_table_built_ = false;
    std::vector<drmp3_seek_point> seek_points_;
    std::vector<int16_t> scratch_;
    unsigned rate_ = 0;
    unsigned channels_ = 0;
    double duration_ = 0.0;
};

class WavDecoder final : public AudioDecoder {
public:
    ~WavDecoder() override {
        if (ready_) drwav_uninit(&wav_);
        if (file_) std::fclose(file_);
    }

    bool open(const std::filesystem::path& path) {
        file_ = open_shared_file(path);
        if (!file_) return false;
        auto seek_cb = [](void* user, int offset, drwav_seek_origin origin) -> drwav_bool32 {
            return _fseeki64(static_cast<FILE*>(user), offset, map_seek_origin(origin)) == 0 ? DRWAV_TRUE : DRWAV_FALSE;
        };
        auto tell_cb = [](void* user, drwav_int64* cursor) -> drwav_bool32 {
            long long pos = _ftelli64(static_cast<FILE*>(user));
            if (pos < 0) return DRWAV_FALSE;
            *cursor = pos;
            return DRWAV_TRUE;
        };
        if (!drwav_init(&wav_, file_read_cb, seek_cb, tell_cb, file_, nullptr)) {
            return false;
        }
        ready_ = true;
        rate_ = wav_.sampleRate;
        channels_ = wav_.channels;
        if (rate_ == 0 || channels_ == 0) return false;
        duration_ = wav_.totalPCMFrameCount > 0
            ? static_cast<double>(wav_.totalPCMFrameCount) / static_cast<double>(rate_)
            : 0.0;
        return true;
    }

    size_t read_pcm_i16(int16_t* stereo_out, size_t max_frames) override {
        if (!ready_ || max_frames == 0) return 0;
        if (channels_ == 2) {
            return static_cast<size_t>(drwav_read_pcm_frames_s16(&wav_, max_frames, stereo_out));
        }
        scratch_.resize(max_frames * channels_);
        size_t got = static_cast<size_t>(drwav_read_pcm_frames_s16(&wav_, max_frames, scratch_.data()));
        upmix_or_downmix_i16(scratch_.data(), got, channels_, stereo_out);
        return got;
    }

    bool seek_seconds(double seconds) override {
        if (!ready_ || rate_ == 0) return false;
        if (seconds < 0.0) seconds = 0.0;
        uint64_t target = static_cast<uint64_t>(seconds * static_cast<double>(rate_));
        return drwav_seek_to_pcm_frame(&wav_, target) == DRWAV_TRUE;
    }

    unsigned sample_rate() const noexcept override { return rate_; }
    double duration_seconds() const noexcept override { return duration_; }

private:
    FILE* file_ = nullptr;
    drwav wav_{};
    bool ready_ = false;
    std::vector<int16_t> scratch_;
    unsigned rate_ = 0;
    unsigned channels_ = 0;
    double duration_ = 0.0;
};

class FlacDecoder final : public AudioDecoder {
public:
    ~FlacDecoder() override {
        if (flac_) drflac_close(flac_);
        if (file_) std::fclose(file_);
    }

    bool open(const std::filesystem::path& path) {
        file_ = open_shared_file(path);
        if (!file_) return false;
        auto seek_cb = [](void* user, int offset, drflac_seek_origin origin) -> drflac_bool32 {
            return _fseeki64(static_cast<FILE*>(user), offset, map_seek_origin(origin)) == 0 ? DRFLAC_TRUE : DRFLAC_FALSE;
        };
        auto tell_cb = [](void* user, drflac_int64* cursor) -> drflac_bool32 {
            long long pos = _ftelli64(static_cast<FILE*>(user));
            if (pos < 0) return DRFLAC_FALSE;
            *cursor = pos;
            return DRFLAC_TRUE;
        };
        flac_ = drflac_open(file_read_cb, seek_cb, tell_cb, file_, nullptr);
        if (!flac_) return false;
        rate_ = flac_->sampleRate;
        channels_ = flac_->channels;
        if (rate_ == 0 || channels_ == 0) return false;
        duration_ = flac_->totalPCMFrameCount > 0
            ? static_cast<double>(flac_->totalPCMFrameCount) / static_cast<double>(rate_)
            : 0.0;
        return true;
    }

    size_t read_pcm_i16(int16_t* stereo_out, size_t max_frames) override {
        if (!flac_ || max_frames == 0) return 0;
        if (channels_ == 2) {
            return static_cast<size_t>(drflac_read_pcm_frames_s16(flac_, max_frames, stereo_out));
        }
        scratch_.resize(max_frames * channels_);
        size_t got = static_cast<size_t>(drflac_read_pcm_frames_s16(flac_, max_frames, scratch_.data()));
        upmix_or_downmix_i16(scratch_.data(), got, channels_, stereo_out);
        return got;
    }

    bool seek_seconds(double seconds) override {
        if (!flac_ || rate_ == 0) return false;
        if (seconds < 0.0) seconds = 0.0;
        uint64_t target = static_cast<uint64_t>(seconds * static_cast<double>(rate_));
        return drflac_seek_to_pcm_frame(flac_, target) == DRFLAC_TRUE;
    }

    unsigned sample_rate() const noexcept override { return rate_; }
    double duration_seconds() const noexcept override { return duration_; }

private:
    FILE* file_ = nullptr;
    drflac* flac_ = nullptr;
    std::vector<int16_t> scratch_;
    unsigned rate_ = 0;
    unsigned channels_ = 0;
    double duration_ = 0.0;
};

class OggDecoder final : public AudioDecoder {
public:
    ~OggDecoder() override {
        if (vorbis_) stb_vorbis_close(vorbis_);
        if (file_) std::fclose(file_);
    }

    bool open(const std::filesystem::path& path) {
        file_ = open_shared_file(path);
        if (!file_) return false;
        int err = 0;
        vorbis_ = stb_vorbis_open_file(file_, 0, &err, nullptr);
        if (!vorbis_) return false;
        stb_vorbis_info info = stb_vorbis_get_info(vorbis_);
        rate_ = info.sample_rate;
        channels_ = info.channels;
        if (rate_ == 0 || channels_ == 0) return false;
        duration_ = static_cast<double>(stb_vorbis_stream_length_in_seconds(vorbis_));
        return true;
    }

    size_t read_pcm_i16(int16_t* stereo_out, size_t max_frames) override {
        if (!vorbis_ || max_frames == 0) return 0;
        int got = stb_vorbis_get_samples_short_interleaved(
            vorbis_, 2, stereo_out, static_cast<int>(max_frames * 2));
        return got > 0 ? static_cast<size_t>(got) : 0;
    }

    bool seek_seconds(double seconds) override {
        if (!vorbis_ || rate_ == 0) return false;
        if (seconds < 0.0) seconds = 0.0;
        unsigned int target = static_cast<unsigned int>(seconds * static_cast<double>(rate_));
        return stb_vorbis_seek(vorbis_, target) != 0;
    }

    unsigned sample_rate() const noexcept override { return rate_; }
    double duration_seconds() const noexcept override { return duration_; }

private:
    FILE* file_ = nullptr;
    stb_vorbis* vorbis_ = nullptr;
    unsigned rate_ = 0;
    unsigned channels_ = 0;
    double duration_ = 0.0;
};

class MfDecoder final : public AudioDecoder {
public:
    ~MfDecoder() override {
        if (reader_) reader_->Release();
    }

    bool open(const std::filesystem::path& path) {
        if (!g_mf_ready.load(std::memory_order_acquire)) return false;

        HRESULT hr = MFCreateSourceReaderFromURL(path.c_str(), nullptr, &reader_);
        if (FAILED(hr) || !reader_) return false;

        reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        hr = reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), TRUE);
        if (FAILED(hr)) return false;

        IMFMediaType* partial = nullptr;
        hr = MFCreateMediaType(&partial);
        if (FAILED(hr) || !partial) return false;
        partial->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        partial->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        partial->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        hr = reader_->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, partial);
        partial->Release();
        if (FAILED(hr)) return false;

        IMFMediaType* current = nullptr;
        hr = reader_->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &current);
        if (FAILED(hr) || !current) return false;
        UINT32 sr = 0;
        UINT32 ch = 0;
        current->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
        current->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
        current->Release();
        if (sr == 0 || ch == 0) return false;
        rate_ = sr;
        channels_ = ch;

        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(reader_->GetPresentationAttribute(
                static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &pv)) &&
            pv.vt == VT_UI8) {
            duration_ = static_cast<double>(pv.uhVal.QuadPart) * 1e-7;
        }
        PropVariantClear(&pv);
        return true;
    }

    size_t read_pcm_i16(int16_t* stereo_out, size_t max_frames) override {
        if (!reader_ || max_frames == 0) return 0;
        size_t written = 0;
        while (written < max_frames) {
            if (pending_pos_ < pending_.size()) {
                size_t avail = (pending_.size() - pending_pos_) >> 1;
                size_t take = std::min(avail, max_frames - written);
                std::memcpy(stereo_out + written * 2, pending_.data() + pending_pos_, take * 2 * sizeof(int16_t));
                pending_pos_ += take * 2;
                written += take;
                if (pending_pos_ >= pending_.size()) {
                    pending_.clear();
                    pending_pos_ = 0;
                }
                continue;
            }
            if (eof_) break;

            DWORD flags = 0;
            IMFSample* sample = nullptr;
            HRESULT hr = reader_->ReadSample(
                static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, nullptr, &flags, nullptr, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
                if (sample) sample->Release();
                eof_ = true;
                break;
            }
            if (!sample) continue;

            IMFMediaBuffer* buf = nullptr;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                BYTE* data = nullptr;
                DWORD len = 0;
                if (SUCCEEDED(buf->Lock(&data, nullptr, &len)) && data && len > 0) {
                    size_t sample_count = len / sizeof(int16_t);
                    size_t frames = sample_count / channels_;
                    pending_.resize(frames * 2);
                    pending_pos_ = 0;
                    upmix_or_downmix_i16(reinterpret_cast<const int16_t*>(data), frames, channels_, pending_.data());
                    buf->Unlock();
                }
                buf->Release();
            }
            sample->Release();
        }
        return written;
    }

    bool seek_seconds(double seconds) override {
        if (!reader_) return false;
        if (seconds < 0.0) seconds = 0.0;
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_I8;
        pv.hVal.QuadPart = static_cast<LONGLONG>(seconds * 1e7);
        HRESULT hr = reader_->SetCurrentPosition(GUID_NULL, pv);
        PropVariantClear(&pv);
        if (FAILED(hr)) return false;
        pending_.clear();
        pending_pos_ = 0;
        eof_ = false;
        return true;
    }

    unsigned sample_rate() const noexcept override { return rate_; }
    double duration_seconds() const noexcept override { return duration_; }

private:
    IMFSourceReader* reader_ = nullptr;
    unsigned rate_ = 0;
    unsigned channels_ = 0;
    double duration_ = 0.0;
    std::vector<int16_t> pending_;
    size_t pending_pos_ = 0;
    bool eof_ = false;
};

}

bool init_decoders() {
    if (g_mf_ready.load(std::memory_order_acquire)) return true;
    HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (SUCCEEDED(hr)) {
        g_mf_ready.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

void shutdown_decoders() {
    if (g_mf_ready.exchange(false, std::memory_order_acq_rel)) {
        MFShutdown();
    }
}

std::unique_ptr<AudioDecoder> open_file(const std::filesystem::path& path) {
    std::string ext = core::ascii_lower(core::wide_to_utf8(path.extension().wstring()));
    if (ext == ".mp3") {
        auto d = std::make_unique<Mp3Decoder>();
        if (d->open(path)) return d;
    } else if (ext == ".wav") {
        auto d = std::make_unique<WavDecoder>();
        if (d->open(path)) return d;
    } else if (ext == ".flac") {
        auto d = std::make_unique<FlacDecoder>();
        if (d->open(path)) return d;
    } else if (ext == ".ogg") {
        auto d = std::make_unique<OggDecoder>();
        if (d->open(path)) return d;
    }
    auto mf = std::make_unique<MfDecoder>();
    if (mf->open(path)) return mf;
    return nullptr;
}

}
