#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace mikavistation::audio {

class AudioDecoder {
public:
    virtual ~AudioDecoder() = default;
    virtual size_t read_pcm_i16(int16_t* stereo_out, size_t max_frames) = 0;
    virtual bool seek_seconds(double seconds) = 0;
    virtual unsigned sample_rate() const noexcept = 0;
    virtual double duration_seconds() const noexcept = 0;
};

bool init_decoders();
void shutdown_decoders();
std::unique_ptr<AudioDecoder> open_file(const std::filesystem::path& path);

}
