#pragma once
#include "character.hpp"
#include "storage.hpp"
#include "world_snapshot.hpp"

namespace sacrifice {
// Named saved games, as native saves\games\<name>.sac (0x4a7940). Like the native
// one the payload is a snapshot of every match object, but in the port's own format, so it keeps its own
// extension and folder. Version 1 files (a recording that was played back) are no longer read.
struct WorldSave {
    static constexpr int version = 2;
    nlohmann::json setup, world;
    // Native name rule 0x4a7920: 1..15 characters. The port also rejects characters a file name
    // cannot carry.
    static constexpr std::size_t name_limit = 15;
    static constexpr std::string_view quick_name = "Quicksave"; // F1/F2, 0x4a56a0 / 0x4a5710.
    static constexpr unsigned thumbnail_size = 128;              // 0x4a7610: 128x128, 16-bit.
    static bool valid_name(std::string_view name);
    static std::filesystem::path directory();
    static std::filesystem::path path(std::string_view name, const std::filesystem::path& folder = directory());
    // Saved names in case-insensitive order (FindFirstFile over saves\games\*.sac, 0x4a7960).
    static std::vector<std::string> names(const std::filesystem::path& folder = directory());
    static bool exists(std::string_view name, const std::filesystem::path& folder = directory());
    static std::optional<WorldSave> read(std::string_view name, const std::filesystem::path& folder = directory());
    void write(std::string_view name, const std::filesystem::path& folder = directory()) const;
    static void remove(std::string_view name, const std::filesystem::path& folder = directory()); // 0x4a78e0
    // The description lines of 0x4a5830 'desc': header +60 (profile), +28 (game type), +92 (map) and +24
    // (time, "%x  %I:%M %p").
    struct Header {
        std::string profile, game_type, map;
        std::int64_t time{};
    };
    Header header() const;
    void header(const Header& value);
    // 0x4a7a70: the header as a save is written: the map path with backslashes and time(nullptr).
    void stamp(std::string profile, std::string game_type);
    // 0x4a76f0 / 0x4a7680: the 128x128 scene captured when the game menu opens, stored as RGB565.
    std::optional<Image> thumbnail() const;
    void thumbnail(const Image& image);
    static Image scale_thumbnail(const Image& frame);
    std::filesystem::path mission(const std::filesystem::path& root) const;
    static nlohmann::json map(const std::filesystem::path& root, const std::filesystem::path& path);
    static WorldSave capture(const std::filesystem::path& root, const std::filesystem::path& path,
                             SceneMatch& scene, std::span<const SkirmishSlot> slots,
                             const std::optional<Character>& starting_character,
                             const std::optional<std::string>& campaign_pending = std::nullopt,
                             const WorldSnapshot::Host& host = {});
    // Into a match just built from this save's mission, seed and slots (WorldSnapshot::restore).
    void restore(SceneMatch& scene, const WorldSnapshot::Host& host = {}) const;
    static nlohmann::json point(Vec3 point);
    std::vector<SkirmishSlot> slots() const;
    std::optional<Character> character() const;
};
} // namespace sacrifice
