#pragma once

#include <cstdint>
#include <string_view>

namespace mikavistation::core {

/** Jenkins one-at-a-time 32-bit hash (ASCII lowercased), used by RAGE for station/genre/text labels. */
constexpr uint32_t joaat32(std::string_view text) noexcept {
    uint32_t hash = 0;
    for (char ch : text) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
        hash += static_cast<uint8_t>(ch);
        hash += (hash << 10);
        hash ^= (hash >> 6);
    }
    hash += (hash << 3);
    hash ^= (hash >> 11);
    hash += (hash << 15);
    return hash;
}

/** Low 64 bits of MurmurHash3 x64-128 (seed 0, lowercased, '\\' -> '/'); keys GTA VI UI textures and VISE pictures. */
constexpr uint64_t ui_texture_key(std::string_view name) noexcept {
    constexpr uint64_t c1 = 0x87C37B91114253D5ull;
    constexpr uint64_t c2 = 0x4CF5AD432745937Full;
    const auto rotl = [](uint64_t x, int r) noexcept { return (x << r) | (x >> (64 - r)); };
    const auto fmix = [](uint64_t k) noexcept {
        k ^= k >> 33;
        k *= 0xFF51AFD7ED558CCDull;
        k ^= k >> 33;
        k *= 0xC4CEB9FE1A85EC53ull;
        k ^= k >> 33;
        return k;
    };
    const auto at = [&](size_t i) noexcept -> uint64_t {
        char c = name[i];
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        } else if (c == '\\') {
            c = '/';
        }
        return static_cast<uint8_t>(c);
    };
    const auto word = [&](size_t i, size_t n) noexcept -> uint64_t {
        uint64_t k = 0;
        for (size_t j = 0; j < n; ++j) {
            k |= at(i + j) << (8 * j);
        }
        return k;
    };
    const size_t len = name.size();
    const size_t blocks = len >> 4;
    uint64_t h1 = 0;
    uint64_t h2 = 0;
    for (size_t b = 0; b < blocks; ++b) {
        uint64_t k1 = word(b * 16, 8);
        uint64_t k2 = word(b * 16 + 8, 8);
        k1 *= c1;
        k1 = rotl(k1, 31);
        k1 *= c2;
        h1 ^= k1;
        h1 = rotl(h1, 27);
        h1 += h2;
        h1 = h1 * 5 + 0x52DCE729u;
        k2 *= c2;
        k2 = rotl(k2, 33);
        k2 *= c1;
        h2 ^= k2;
        h2 = rotl(h2, 31);
        h2 += h1;
        h2 = h2 * 5 + 0x38495AB5u;
    }
    const size_t tail = len - blocks * 16;
    const size_t t = blocks * 16;
    if (tail > 8) {
        uint64_t k2 = word(t + 8, tail - 8);
        k2 *= c2;
        k2 = rotl(k2, 33);
        k2 *= c1;
        h2 ^= k2;
    }
    if (tail > 0) {
        uint64_t k1 = word(t, tail < 8 ? tail : 8);
        k1 *= c1;
        k1 = rotl(k1, 31);
        k1 *= c2;
        h1 ^= k1;
    }
    h1 ^= len;
    h2 ^= len;
    h1 += h2;
    h2 += h1;
    h1 = fmix(h1);
    h2 = fmix(h2);
    h1 += h2;
    return h1;
}

static_assert(ui_texture_key("loading_screen_01") == 0x4139DEC467B6636Bull);
static_assert(ui_texture_key("radio_mudclub") == 0x4565E7460CD71E92ull);

}
