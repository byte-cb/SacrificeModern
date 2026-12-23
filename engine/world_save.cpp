#include "sacrifice/world_save.hpp"
#include "sacrifice/compat.hpp"
#include <algorithm>
#include <cctype>
#include <ctime>
#include <utility>
#include <zlib.h>

namespace sacrifice {
using Json = nlohmann::json;
namespace {
constexpr std::size_t limit = 256u * 1024 * 1024;
std::string hex(std::span<const std::uint8_t> bytes) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (auto byte : bytes) {
        result += digits[byte >> 4];
        result += digits[byte & 15];
    }
    return result;
}
std::vector<std::uint8_t> unhex(const std::string& value) {
    if (value.size() % 2 || value.size() > limit * 2)
        throw Error("Invalid world save data length");
    const auto digit = [](char c) -> unsigned {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        throw Error("Invalid world save data");
    };
    std::vector<std::uint8_t> result(value.size() / 2);
    for (std::size_t i = 0; i < result.size(); ++i)
        result[i] = static_cast<std::uint8_t>(digit(value[i * 2]) * 16 + digit(value[i * 2 + 1]));
    return result;
}
// The snapshot as deflated CBOR; the surrounding document stays readable JSON.
Json pack(const Json& snapshot) {
    const auto plain = Json::to_cbor(snapshot);
    if (plain.size() > limit)
        throw Error("World save exceeds storage limit");
    auto length = compressBound(static_cast<uLong>(plain.size()));
    std::vector<std::uint8_t> compressed(length);
    if (compress2(compressed.data(), &length, plain.data(), static_cast<uLong>(plain.size()), 6) != Z_OK)
        throw Error("Cannot compress the world save");
    compressed.resize(length);
    return {{"bytes", plain.size()}, {"data", hex(compressed)}};
}
Json unpack(const Json& world) {
    const auto size = world.at("bytes").get<std::size_t>();
    if (size > limit)
        throw Error("World save exceeds storage limit");
    const auto compressed = unhex(world.at("data").get<std::string>());
    std::vector<std::uint8_t> plain(std::max<std::size_t>(size, 1));
    auto length = static_cast<uLongf>(plain.size());
    if (uncompress(plain.data(), &length, compressed.data(), static_cast<uLong>(compressed.size())) != Z_OK ||
        length != size)
        throw Error("Corrupt world save");
    plain.resize(size);
    return Json::from_cbor(plain);
}
std::uint32_t checksum(const std::filesystem::path& path) {
    const auto bytes = read_file(path);
    return static_cast<std::uint32_t>(
        crc32(0, reinterpret_cast<const Bytef*>(bytes.data()), static_cast<uInt>(bytes.size())));
}
} // namespace
bool WorldSave::valid_name(std::string_view name) {
    if (name.empty() || name.size() > name_limit || name.front() == ' ' || name.back() == ' ' || name.back() == '.')
        return false;
    for (const auto c : name)
        if (static_cast<unsigned char>(c) < 32 || std::string_view("\\/:*?\"<>|").find(c) != std::string_view::npos)
            return false;
    return true;
}
std::filesystem::path WorldSave::directory() {
    return application_data() / "saves/games";
}
std::filesystem::path WorldSave::path(std::string_view name, const std::filesystem::path& folder) {
    if (!valid_name(name))
        throw Error("Invalid saved game name");
    return folder / std::filesystem::path(std::u8string(name.begin(), name.end()) + u8".sacsave.json");
}
std::vector<std::string> WorldSave::names(const std::filesystem::path& folder) {
    std::error_code error;
    // The first build kept one continuation at saves/World/quick.sacsave.json; it becomes "Quicksave".
    if (folder == directory()) {
        const auto legacy = application_data() / "saves/World/quick.sacsave.json";
        if (std::filesystem::exists(legacy, error) && !std::filesystem::exists(path(quick_name, folder), error)) {
            std::filesystem::create_directories(folder, error);
            std::filesystem::rename(legacy, path(quick_name, folder), error);
        }
    }
    std::vector<std::string> result;
    if (!std::filesystem::is_directory(folder, error))
        return result;
    constexpr std::string_view suffix = ".sacsave.json";
    for (const auto& entry : std::filesystem::directory_iterator(folder, error)) {
        if (!entry.is_regular_file(error))
            continue;
        const auto file = utf8(entry.path().filename());
        if (file.size() <= suffix.size() ||
            !ascii_iequals(std::string_view(file).substr(file.size() - suffix.size()), suffix))
            continue;
        if (auto name = file.substr(0, file.size() - suffix.size()); valid_name(name))
            result.push_back(std::move(name));
    }
    std::ranges::sort(result, [](const std::string& a, const std::string& b) {
        return std::ranges::lexicographical_compare(a, b, [](char x, char y) {
            return std::tolower(static_cast<unsigned char>(x)) < std::tolower(static_cast<unsigned char>(y));
        });
    });
    return result;
}
bool WorldSave::exists(std::string_view name, const std::filesystem::path& folder) {
    std::error_code error;
    return valid_name(name) && std::filesystem::is_regular_file(path(name, folder), error);
}
void WorldSave::remove(std::string_view name, const std::filesystem::path& folder) {
    if (!valid_name(name))
        return;
    std::error_code error;
    std::filesystem::remove(path(name, folder), error);
}
WorldSave::Header WorldSave::header() const {
    Header result;
    if (const auto found = setup.find("header"); found != setup.end() && found->is_object()) {
        result.profile = found->value("profile", std::string{});
        result.game_type = found->value("game_type", std::string{});
        result.map = found->value("map", std::string{});
        result.time = found->value("time", std::int64_t{});
    }
    if (result.map.empty() && setup.contains("map"))
        result.map = setup.at("map").at("path").get<std::string>();
    return result;
}
void WorldSave::header(const Header& value) {
    setup["header"] = {{"profile", value.profile}, {"game_type", value.game_type}, {"map", value.map},
                       {"time", value.time}};
}
void WorldSave::stamp(std::string profile, std::string game_type) {
    auto map = setup.at("map").at("path").get<std::string>();
    std::ranges::replace(map, '/', '\\');
    header({std::move(profile), std::move(game_type), std::move(map), static_cast<std::int64_t>(std::time(nullptr))});
}
Image WorldSave::scale_thumbnail(const Image& frame) {
    // The native thumbnail is a 128x128 render of the whole view; the sgam/lgam 'thmb' widget stretches it
    // back over its 170x128 rectangle. Box-filter the captured frame down to the same square.
    Image result{thumbnail_size, thumbnail_size, std::vector<std::uint32_t>(thumbnail_size * thumbnail_size)};
    if (!frame.width || !frame.height || frame.rgba.size() < std::size_t{frame.width} * frame.height)
        return result;
    for (unsigned y = 0; y < thumbnail_size; ++y)
        for (unsigned x = 0; x < thumbnail_size; ++x) {
            const unsigned x0 = x * frame.width / thumbnail_size;
            const unsigned x1 = std::max(x0 + 1, (x + 1) * frame.width / thumbnail_size);
            const unsigned y0 = y * frame.height / thumbnail_size;
            const unsigned y1 = std::max(y0 + 1, (y + 1) * frame.height / thumbnail_size);
            std::array<std::uint64_t, 3> sum{};
            for (unsigned v = y0; v < y1; ++v)
                for (unsigned u = x0; u < x1; ++u) {
                    const auto p = frame.rgba[std::size_t{v} * frame.width + u];
                    sum[0] += p & 0xff, sum[1] += (p >> 8) & 0xff, sum[2] += (p >> 16) & 0xff;
                }
            const auto count = std::uint64_t{x1 - x0} * (y1 - y0);
            result.rgba[std::size_t{y} * thumbnail_size + x] =
                static_cast<std::uint32_t>(sum[0] / count) | static_cast<std::uint32_t>(sum[1] / count) << 8 |
                static_cast<std::uint32_t>(sum[2] / count) << 16 | 0xff000000u;
        }
    return result;
}
void WorldSave::thumbnail(const Image& image) {
    const auto scaled =
        image.width == thumbnail_size && image.height == thumbnail_size ? image : scale_thumbnail(image);
    std::vector<std::uint8_t> bytes;
    bytes.reserve(scaled.rgba.size() * 2);
    for (const auto p : scaled.rgba) { // RGB565, as the native 16-bit surface.
        const auto value =
            static_cast<std::uint16_t>(((p & 0xf8) << 8) | (((p >> 8) & 0xfc) << 3) | ((p >> 19) & 0x1f));
        bytes.push_back(static_cast<std::uint8_t>(value));
        bytes.push_back(static_cast<std::uint8_t>(value >> 8));
    }
    setup["thumbnail"] = hex(bytes);
}
std::optional<Image> WorldSave::thumbnail() const {
    const auto found = setup.find("thumbnail");
    if (found == setup.end() || !found->is_string())
        return {};
    const auto bytes = unhex(found->get<std::string>());
    if (bytes.size() != thumbnail_size * thumbnail_size * 2)
        return {};
    Image result{thumbnail_size, thumbnail_size, {}};
    result.rgba.reserve(thumbnail_size * thumbnail_size);
    for (std::size_t i = 0; i < bytes.size(); i += 2) {
        const unsigned v = bytes[i] | bytes[i + 1] << 8;
        const unsigned r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
        result.rgba.push_back((r << 3 | r >> 2) | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2) << 16 | 0xff000000u);
    }
    return result;
}
WorldSave WorldSave::capture(const std::filesystem::path& root, const std::filesystem::path& path,
                             SceneMatch& scene, std::span<const SkirmishSlot> slots,
                             const std::optional<Character>& starting_character,
                             const std::optional<std::string>& campaign_pending,
                             const WorldSnapshot::Host& host) {
    auto players = Json::array();
    for (const auto& slot : slots)
        players.push_back({static_cast<unsigned>(slot.kind), slot.wizard.value, slot.god, slot.team});
    Json character;
    if (starting_character) {
        const auto bytes = starting_character->encode();
        character =
            std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(bytes.data()),
                                      reinterpret_cast<const std::uint8_t*>(bytes.data() + bytes.size()));
    }
    WorldSave save{{{"map", map(root, path)},
                    {"seed", scene.initial_random_state},
                    {"slots", players},
                    {"character", character}},
                   pack(WorldSnapshot::save(scene, host))};
    if (scene.match().campaign_god)
        save.setup["campaign_god"] = *scene.match().campaign_god;
    if (campaign_pending)
        save.setup["campaign_pending"] = *campaign_pending;
    return save;
}
void WorldSave::restore(SceneMatch& scene, const WorldSnapshot::Host& host) const {
    WorldSnapshot::restore(scene, unpack(world), host);
}
Json WorldSave::point(Vec3 p) {
    return {p.x, p.y, p.z};
}
std::vector<SkirmishSlot> WorldSave::slots() const {
    std::vector<SkirmishSlot> result;
    for (const auto& slot : setup.at("slots")) {
        const auto kind = slot.at(0).get<unsigned>();
        if (kind > static_cast<unsigned>(SkirmishSlot::Kind::observer) || result.size() >= 5)
            throw Error("Invalid saved player slot");
        result.push_back({static_cast<SkirmishSlot::Kind>(kind), FourCC{slot.at(1).get<std::uint32_t>()},
                          slot.at(2).get<std::uint8_t>(), slot.at(3).get<std::uint8_t>()});
    }
    return result;
}
std::optional<Character> WorldSave::character() const {
    if (setup.at("character").is_null())
        return {};
    const auto bytes = setup.at("character").get<std::vector<std::uint8_t>>();
    return Character::decode({reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()});
}
std::optional<WorldSave> WorldSave::read(std::string_view name, const std::filesystem::path& folder) {
    if (!valid_name(name))
        return {};
    const auto data = DocumentStore(path(name, folder), "sacrifice.world", version).read();
    if (!data)
        return {};
    return WorldSave{data->at("setup"), data->at("world")};
}
void WorldSave::write(std::string_view name, const std::filesystem::path& folder) const {
    DocumentStore(path(name, folder), "sacrifice.world", version).write({{"setup", setup}, {"world", world}});
}
Json WorldSave::map(const std::filesystem::path& root, const std::filesystem::path& path) {
    const auto relative = std::filesystem::relative(path, root);
    for (const auto& part : relative)
        if (part == "..")
            throw Error("World save map is outside the game directory");
    return {{"path", relative.generic_string()}, {"crc", checksum(path)}};
}
std::filesystem::path WorldSave::mission(const std::filesystem::path& root) const {
    const auto relative = std::filesystem::path(setup.at("map").at("path").get<std::string>());
    if (relative.empty() || relative.is_absolute() || relative.has_root_name() ||
        relative.extension() != ".scp")
        throw Error("Invalid world save map path");
    for (const auto& part : relative)
        if (part == "..")
            throw Error("Invalid world save map path");
    const auto path = root / relative;
    if (checksum(path) != setup.at("map").at("crc").get<std::uint32_t>())
        throw Error("The installed map differs from the saved map");
    return path;
}
} // namespace sacrifice
