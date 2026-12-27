#pragma once

#include <filesystem>
#include <string>

namespace mikavistation::core {

struct TrackTags {
    std::string title;
    std::string artist;
    double duration_sec = 0.0;
};

TrackTags read_audio_tags(const std::filesystem::path& file_path);

}
