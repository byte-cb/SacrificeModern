#pragma once
#include "assets.hpp"
#include <algorithm>
#include <string_view>

namespace sacrifice {
// BLDG header and 48-byte part records, copied by 0x4651f0 and instantiated by 0x457cb0.
struct Building {
    struct Part {
        FourCC name, model;
        std::array<FourCC, 3> models;
        std::uint32_t properties{}; // +16, retained for remaining spell/attachment callers.
        Vec3 offset;
        float angle{};
        FourCC start_spell, spell_40, destroyed_spell; // +36/+40/+44.
        FourCC model_at(unsigned state, std::uint32_t building_flags) const;
    };
    std::uint32_t flags{};
    // +4: 8x8 LAND tile indices (rows of increasing Y), stamped by 0x44cfa0 for sign-bit definitions.
    std::array<std::uint8_t, 64> footprint{};
    std::int32_t maximum_health{};
    float threshold_fraction{}, threshold_complement{}, regeneration_seconds{}, mana_rate{};
    std::array<float, 6> parameters{}; // +88..108, attachment/effect parameters.
    FourCC property, sound;            // +112/+116; +116 is the persistent sound id in 0x465910.
    FourCC primary;
    std::vector<Part> parts;
    unsigned primary_part() const; // First matching part, otherwise part zero (0x457c80).
    static Building decode(ByteView data);
    // Altars (0x1407), manaliths (0x55a0) and shrines (0x15a6) are the only stock definitions with this flag.
    static constexpr std::uint32_t ritual_flag = 0x1000;
    static constexpr std::uint32_t fountain_flag = 0x10; // Accepts a manalith's reservation (0x464ff0).
    // The flags do not tell trees from other scenery, but their ids do: a family prefix and a digit, or ptre.
    static bool tree_id(std::string_view id) {
        if (id == "ptre")
            return true;
        constexpr std::array<std::string_view, 6> families{"cat", "jcc", "pct", "plm", "pyt", "stt"};
        return id.size() == 4 && id[3] >= '0' && id[3] <= '9' &&
               std::ranges::find(families, id.substr(0, 3)) != families.end();
    }
};
} // namespace sacrifice
