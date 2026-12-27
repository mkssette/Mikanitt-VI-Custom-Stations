#include "core/tag_reader.hpp"
#include "core/utf_utils.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <propsys.h>
#include <propkey.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <vector>

namespace mikavistation::core {

namespace {

uint32_t read_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

uint32_t read_le32(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t read_syncsafe(const uint8_t* p) noexcept {
    return ((static_cast<uint32_t>(p[0]) & 0x7Fu) << 21) |
           ((static_cast<uint32_t>(p[1]) & 0x7Fu) << 14) |
           ((static_cast<uint32_t>(p[2]) & 0x7Fu) << 7) |
           (static_cast<uint32_t>(p[3]) & 0x7Fu);
}

std::string decode_id3_text(const uint8_t* data, size_t len) {
    if (len < 2) return {};
    uint8_t enc = data[0];
    const uint8_t* p = data + 1;
    size_t n = len - 1;
    if (enc == 3) {
        while (n > 0 && p[n - 1] == 0) --n;
        return trim_ascii(std::string_view(reinterpret_cast<const char*>(p), n));
    }
    if (enc == 0) {
        while (n > 0 && p[n - 1] == 0) --n;
        std::wstring wide(n, L'\0');
        for (size_t i = 0; i < n; ++i) {
            wide[i] = static_cast<wchar_t>(p[i]);
        }
        return trim_ascii(wide_to_utf8(wide));
    }
    if (enc == 1 || enc == 2) {
        bool big_endian = (enc == 2);
        if (enc == 1 && n >= 2) {
            if (p[0] == 0xFE && p[1] == 0xFF) {
                big_endian = true;
                p += 2;
                n -= 2;
            } else if (p[0] == 0xFF && p[1] == 0xFE) {
                big_endian = false;
                p += 2;
                n -= 2;
            }
        }
        size_t chars = n >> 1;
        std::wstring wide;
        wide.reserve(chars);
        for (size_t i = 0; i < chars; ++i) {
            uint16_t ch = big_endian
                ? static_cast<uint16_t>((static_cast<uint16_t>(p[i * 2]) << 8) | p[i * 2 + 1])
                : static_cast<uint16_t>(p[i * 2] | (static_cast<uint16_t>(p[i * 2 + 1]) << 8));
            if (ch == 0) break;
            wide.push_back(static_cast<wchar_t>(ch));
        }
        return trim_ascii(wide_to_utf8(wide));
    }
    return {};
}

void parse_id3v2(const std::vector<uint8_t>& buf, TrackTags& out) {
    if (buf.size() < 10) return;
    if (buf[0] != 'I' || buf[1] != 'D' || buf[2] != '3') return;
    uint8_t ver = buf[3];
    if (ver < 2 || ver > 4) return;
    uint32_t tag_size = read_syncsafe(buf.data() + 6);
    size_t limit = std::min<size_t>(buf.size(), 10u + static_cast<size_t>(tag_size));
    size_t pos = 10;
    if ((buf[5] & 0x40u) != 0 && pos + 4 <= limit) {
        uint32_t ext = (ver == 4) ? read_syncsafe(buf.data() + pos) : read_be32(buf.data() + pos);
        pos += (ver == 4) ? ext : (ext + 4);
    }
    while (pos < limit) {
        if (buf[pos] == 0) break;
        if (ver == 2) {
            if (pos + 6 > limit) break;
            std::string_view id(reinterpret_cast<const char*>(buf.data() + pos), 3);
            uint32_t sz = (static_cast<uint32_t>(buf[pos + 3]) << 16) |
                          (static_cast<uint32_t>(buf[pos + 4]) << 8) |
                          static_cast<uint32_t>(buf[pos + 5]);
            pos += 6;
            if (sz == 0 || pos + sz > limit) break;
            if (id == "TT2" && out.title.empty()) out.title = decode_id3_text(buf.data() + pos, sz);
            else if (id == "TP1" && out.artist.empty()) out.artist = decode_id3_text(buf.data() + pos, sz);
            pos += sz;
            continue;
        }
        if (pos + 10 > limit) break;
        std::string_view id(reinterpret_cast<const char*>(buf.data() + pos), 4);
        uint32_t sz = (ver == 4) ? read_syncsafe(buf.data() + pos + 4) : read_be32(buf.data() + pos + 4);
        pos += 10;
        if (sz == 0 || pos + sz > limit) break;
        if (id == "TIT2" && out.title.empty()) out.title = decode_id3_text(buf.data() + pos, sz);
        else if (id == "TPE1" && out.artist.empty()) out.artist = decode_id3_text(buf.data() + pos, sz);
        pos += sz;
    }
}

void parse_vorbis_comments(const uint8_t* p, size_t len, TrackTags& out) {
    if (len < 8) return;
    size_t pos = 0;
    uint32_t vendor_len = read_le32(p);
    pos += 4;
    if (pos + vendor_len + 4 > len) return;
    pos += vendor_len;
    uint32_t count = read_le32(p + pos);
    pos += 4;
    for (uint32_t i = 0; i < count && pos + 4 <= len; ++i) {
        uint32_t clen = read_le32(p + pos);
        pos += 4;
        if (pos + clen > len) break;
        std::string_view entry(reinterpret_cast<const char*>(p + pos), clen);
        size_t eq = entry.find('=');
        if (eq != std::string_view::npos) {
            std::string key = ascii_lower(entry.substr(0, eq));
            std::string val = trim_ascii(entry.substr(eq + 1));
            if (key == "title" && out.title.empty()) out.title = std::move(val);
            else if (key == "artist" && out.artist.empty()) out.artist = std::move(val);
        }
        pos += clen;
    }
}

void parse_flac(const std::vector<uint8_t>& buf, TrackTags& out) {
    if (buf.size() < 8) return;
    if (buf[0] != 'f' || buf[1] != 'L' || buf[2] != 'a' || buf[3] != 'C') return;
    size_t pos = 4;
    while (pos + 4 <= buf.size()) {
        bool last = (buf[pos] & 0x80u) != 0;
        uint8_t type = buf[pos] & 0x7Fu;
        uint32_t sz = (static_cast<uint32_t>(buf[pos + 1]) << 16) |
                      (static_cast<uint32_t>(buf[pos + 2]) << 8) |
                      static_cast<uint32_t>(buf[pos + 3]);
        pos += 4;
        if (pos + sz > buf.size()) break;
        if (type == 4) {
            parse_vorbis_comments(buf.data() + pos, sz, out);
            break;
        }
        pos += sz;
        if (last) break;
    }
}

void parse_riff_info(const std::vector<uint8_t>& buf, TrackTags& out) {
    if (buf.size() < 12) return;
    if (std::string_view(reinterpret_cast<const char*>(buf.data()), 4) != "RIFF") return;
    size_t pos = 12;
    while (pos + 8 <= buf.size()) {
        std::string_view id(reinterpret_cast<const char*>(buf.data() + pos), 4);
        uint32_t sz = read_le32(buf.data() + pos + 4);
        pos += 8;
        if (pos + sz > buf.size()) break;
        if (id == "LIST" && sz >= 4 &&
            std::string_view(reinterpret_cast<const char*>(buf.data() + pos), 4) == "INFO") {
            size_t sub = pos + 4;
            size_t end = pos + sz;
            while (sub + 8 <= end) {
                std::string_view fid(reinterpret_cast<const char*>(buf.data() + sub), 4);
                uint32_t fsz = read_le32(buf.data() + sub + 4);
                sub += 8;
                if (sub + fsz > end) break;
                size_t text_len = fsz;
                while (text_len > 0 && buf[sub + text_len - 1] == 0) --text_len;
                std::string val = trim_ascii(std::string_view(reinterpret_cast<const char*>(buf.data() + sub), text_len));
                if (fid == "INAM" && out.title.empty()) out.title = std::move(val);
                else if (fid == "IART" && out.artist.empty()) out.artist = std::move(val);
                sub += fsz + (fsz & 1u);
            }
        }
        pos += sz + (sz & 1u);
    }
}

void read_shell_properties(const std::filesystem::path& file_path, TrackTags& out) {
    IPropertyStore* store = nullptr;
    HRESULT hr = SHGetPropertyStoreFromParsingName(
        file_path.c_str(), nullptr, GPS_DEFAULT, IID_PPV_ARGS(&store));
    if (FAILED(hr) || !store) return;

    auto read_str = [&](const PROPERTYKEY& key) -> std::string {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        std::string result;
        if (SUCCEEDED(store->GetValue(key, &pv))) {
            if (pv.vt == VT_LPWSTR && pv.pwszVal) {
                result = trim_ascii(wide_to_utf8(pv.pwszVal));
            } else if (pv.vt == (VT_VECTOR | VT_LPWSTR) && pv.calpwstr.cElems > 0 && pv.calpwstr.pElems[0]) {
                result = trim_ascii(wide_to_utf8(pv.calpwstr.pElems[0]));
            }
        }
        PropVariantClear(&pv);
        return result;
    };

    if (out.title.empty()) out.title = read_str(PKEY_Title);
    if (out.artist.empty()) out.artist = read_str(PKEY_Music_Artist);
    if (out.artist.empty()) out.artist = read_str(PKEY_Music_AlbumArtist);

    if (out.duration_sec <= 0.0) {
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(store->GetValue(PKEY_Media_Duration, &pv)) && pv.vt == VT_UI8) {
            out.duration_sec = static_cast<double>(pv.uhVal.QuadPart) * 1e-7;
        }
        PropVariantClear(&pv);
    }

    store->Release();
}

void fallback_from_filename(const std::filesystem::path& file_path, TrackTags& out) {
    std::string stem = trim_ascii(wide_to_utf8(file_path.stem().wstring()));
    if (stem.empty()) return;
    size_t dash = stem.find(" - ");
    if (dash != std::string::npos) {
        if (out.artist.empty()) out.artist = trim_ascii(std::string_view(stem).substr(0, dash));
        if (out.title.empty()) out.title = trim_ascii(std::string_view(stem).substr(dash + 3));
        return;
    }
    if (out.title.empty()) out.title = stem;
}

}

TrackTags read_audio_tags(const std::filesystem::path& file_path) {
    TrackTags out;
    std::string ext = ascii_lower(wide_to_utf8(file_path.extension().wstring()));

    std::ifstream f(file_path, std::ios::binary);
    if (f) {
        constexpr size_t kHeadBytes = 262144;
        std::vector<uint8_t> head(kHeadBytes);
        f.read(reinterpret_cast<char*>(head.data()), static_cast<std::streamsize>(head.size()));
        head.resize(static_cast<size_t>(f.gcount()));

        if (ext == ".mp3") {
            parse_id3v2(head, out);
        } else if (ext == ".flac") {
            parse_flac(head, out);
        } else if (ext == ".wav") {
            parse_riff_info(head, out);
        } else if (ext == ".ogg") {
            for (size_t i = 0; i + 7 < head.size(); ++i) {
                if (head[i] == 0x03 && std::string_view(reinterpret_cast<const char*>(head.data() + i + 1), 6) == "vorbis") {
                    parse_vorbis_comments(head.data() + i + 7, head.size() - (i + 7), out);
                    break;
                }
            }
        }
    }

    if (out.title.empty() || out.artist.empty() || out.duration_sec <= 0.0) {
        read_shell_properties(file_path, out);
    }

    if (out.title.empty()) {
        fallback_from_filename(file_path, out);
    }

    return out;
}

}
