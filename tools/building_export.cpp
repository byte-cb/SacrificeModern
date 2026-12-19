#include "building_export.hpp"
#include "sacrifice/assets.hpp"
#include "sacrifice/building.hpp"
#include "sacrifice/creature.hpp"
#include "sacrifice/creature_actor.hpp"
#include "sacrifice/scene.hpp"
#include "sacrifice/skinned_replacement.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <numbers>
#include <optional>
#include <zlib.h>

namespace sacrifice {
namespace {
using nlohmann::json;
using Buffer = std::vector<std::uint8_t>;

void put_be32(Buffer& out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}
void png_chunk(Buffer& png, const char* type, const Buffer& data) {
    put_be32(png, static_cast<std::uint32_t>(data.size()));
    const auto start = png.size();
    png.insert(png.end(), type, type + 4);
    png.insert(png.end(), data.begin(), data.end());
    put_be32(png, static_cast<std::uint32_t>(
                      crc32(0, png.data() + start, static_cast<uInt>(png.size() - start))));
}
// Decoded images keep red in the low byte, so each pixel's bytes are already in PNG RGBA order.
Buffer encode_png(const Image& image) {
    Buffer raw;
    raw.reserve((static_cast<std::size_t>(image.width) * 4 + 1) * image.height);
    for (unsigned y = 0; y < image.height; ++y) {
        raw.push_back(0); // Filter: none.
        for (unsigned x = 0; x < image.width; ++x) {
            const auto pixel = image.rgba[static_cast<std::size_t>(y) * image.width + x];
            for (int shift = 0; shift < 32; shift += 8)
                raw.push_back(static_cast<std::uint8_t>(pixel >> shift));
        }
    }
    uLongf size = compressBound(static_cast<uLong>(raw.size()));
    Buffer compressed(size);
    if (compress2(compressed.data(), &size, raw.data(), static_cast<uLong>(raw.size()), 9) != Z_OK)
        throw Error("PNG compression failed");
    compressed.resize(size);
    Buffer png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    Buffer header;
    put_be32(header, image.width);
    put_be32(header, image.height);
    header.insert(header.end(), {8, 6, 0, 0, 0}); // 8-bit RGBA, no interlace.
    png_chunk(png, "IHDR", header);
    png_chunk(png, "IDAT", compressed);
    png_chunk(png, "IEND", {});
    return png;
}

// Decoded MRM vertices are in renderer space (X right, Y up, Z forward: the game's X, Z, Y), which is
// left-handed. glTF is right-handed Y-up, so Z is mirrored; Blender's importer then restores the game's own
// Z-up coordinates. A mirror also turns every triangle over, so the exporter reverses each triangle's order.
std::array<float, 3> gltf_point(Vec3 renderer) {
    return {renderer.x, renderer.y, -renderer.z};
}
std::array<float, 3> gltf_normal(Vec3 renderer) {
    const float length = std::sqrt(renderer.x * renderer.x + renderer.y * renderer.y + renderer.z * renderer.z);
    if (!(length > 1e-6f))
        return {0, 1, 0};
    return {renderer.x / length, renderer.y / length, -renderer.z / length};
}

constexpr int array_buffer = 34962, element_array_buffer = 34963;
constexpr int unsigned_byte = 5121, unsigned_int = 5125, float_type = 5126;

class Gltf {
  public:
    json document = {{"asset", {{"version", "2.0"}, {"generator", "SacrificeModern sacrifice_tools"}}},
                     {"scene", 0},
                     {"scenes", json::array()},
                     {"nodes", json::array()},
                     {"meshes", json::array()},
                     {"materials", json::array()},
                     {"textures", json::array()},
                     {"images", json::array()},
                     {"samplers", json::array()},
                     {"accessors", json::array()},
                     {"bufferViews", json::array()},
                     {"buffers", json::array()}};
    Buffer binary;

    std::size_t view(const void* data, std::size_t bytes, std::optional<int> target) {
        binary.resize((binary.size() + 3) & ~std::size_t{3}, 0);
        const auto offset = binary.size();
        const auto* begin = static_cast<const std::uint8_t*>(data);
        binary.insert(binary.end(), begin, begin + bytes);
        json entry = {{"buffer", 0}, {"byteOffset", offset}, {"byteLength", bytes}};
        if (target)
            entry["target"] = *target;
        return push("bufferViews", std::move(entry));
    }
    std::size_t vec3(const std::vector<std::array<float, 3>>& values, bool bounds = false) {
        json accessor = {{"bufferView", view(values.data(), values.size() * 12, array_buffer)},
                         {"componentType", float_type},
                         {"count", values.size()},
                         {"type", "VEC3"}};
        if (bounds) {
            std::array<float, 3> low{values[0]}, high{values[0]};
            for (const auto& value : values)
                for (int i = 0; i < 3; ++i) {
                    low[i] = std::min(low[i], value[i]);
                    high[i] = std::max(high[i], value[i]);
                }
            accessor["min"] = low;
            accessor["max"] = high;
        }
        return push("accessors", std::move(accessor));
    }
    std::size_t vec2(const std::vector<std::array<float, 2>>& values) {
        return push("accessors", {{"bufferView", view(values.data(), values.size() * 8, array_buffer)},
                                  {"componentType", float_type},
                                  {"count", values.size()},
                                  {"type", "VEC2"}});
    }
    std::size_t colors(const std::vector<std::uint32_t>& values) {
        return push("accessors", {{"bufferView", view(values.data(), values.size() * 4, array_buffer)},
                                  {"componentType", unsigned_byte},
                                  {"normalized", true},
                                  {"count", values.size()},
                                  {"type", "VEC4"}});
    }
    // Tightly packed floats: SCALAR, VEC3, VEC4 or MAT4 (animation keys, weights, inverse bind matrices).
    std::size_t floats(const std::vector<float>& values, const char* type, std::size_t components,
                       bool bounds = false, std::optional<int> target = std::nullopt) {
        json accessor = {{"bufferView", view(values.data(), values.size() * 4, target)},
                         {"componentType", float_type},
                         {"count", values.size() / components},
                         {"type", type}};
        if (bounds && !values.empty()) {
            std::vector<float> low(values.begin(), values.begin() + components), high = low;
            for (std::size_t i = 0; i < values.size(); ++i) {
                low[i % components] = std::min(low[i % components], values[i]);
                high[i % components] = std::max(high[i % components], values[i]);
            }
            accessor["min"] = low;
            accessor["max"] = high;
        }
        return push("accessors", std::move(accessor));
    }
    std::size_t joints(const std::vector<std::array<std::uint16_t, 4>>& values) {
        return push("accessors", {{"bufferView", view(values.data(), values.size() * 8, array_buffer)},
                                  {"componentType", 5123},
                                  {"count", values.size()},
                                  {"type", "VEC4"}});
    }
    std::size_t indices(const std::vector<std::uint32_t>& values) {
        return push("accessors",
                    {{"bufferView", view(values.data(), values.size() * 4, element_array_buffer)},
                     {"componentType", unsigned_int},
                     {"count", values.size()},
                     {"type", "SCALAR"}});
    }
    std::size_t push(const char* array, json value) {
        auto& list = document[array];
        list.push_back(std::move(value));
        return list.size() - 1;
    }
    void write(const std::filesystem::path& path) {
        binary.resize((binary.size() + 3) & ~std::size_t{3}, 0);
        document["buffers"].push_back({{"byteLength", binary.size()}});
        for (auto it = document.begin(); it != document.end();)
            it = it->is_array() && it->empty() ? document.erase(it) : std::next(it);
        auto text = document.dump();
        text.resize((text.size() + 3) & ~std::size_t{3}, ' ');
        Buffer file;
        const auto put_le32 = [&](std::size_t value) {
            for (int shift = 0; shift < 32; shift += 8)
                file.push_back(static_cast<std::uint8_t>(value >> shift));
        };
        put_le32(0x46546C67); // "glTF"
        put_le32(2);
        put_le32(12 + 8 + text.size() + 8 + binary.size());
        put_le32(text.size());
        put_le32(0x4E4F534A); // "JSON"
        file.insert(file.end(), text.begin(), text.end());
        put_le32(binary.size());
        put_le32(0x004E4942); // "BIN\0"
        file.insert(file.end(), binary.begin(), binary.end());
        std::ofstream out(path, std::ios::binary);
        if (!out || !out.write(reinterpret_cast<const char*>(file.data()), file.size()))
            throw Error("Cannot write " + utf8(path));
    }
};

class Exporter {
  public:
    Exporter(const ResourceCatalog& catalog, Gltf& gltf) : catalog_(catalog), gltf_(gltf) {}

    // One glTF mesh per MRM model id, shared by every part that uses it.
    std::optional<std::size_t> mesh(FourCC id) {
        if (auto found = meshes_.find(id.value); found != meshes_.end())
            return found->second;
        const auto folder = catalog_.find_chunk(FourCC::from_text("MRMC"), id);
        const auto location =
            folder ? catalog_.find_chunk(FourCC::from_text("MRMM"), id, *folder) : std::nullopt;
        if (!location)
            throw Error("missing MRMC:" + id.text());
        const auto asset = ModelAsset::load(catalog_, *location);
        const auto index = mesh(id, asset);
        meshes_[id.value] = index;
        return index;
    }

    // Writes an already decoded model (an MRM, or a posed SAXS character) as one glTF mesh named after id.
    std::optional<std::size_t> mesh(FourCC id, const ModelAsset& asset) {
        const auto& vertices = asset.mesh.vertices;
        if (vertices.empty() || asset.mesh.indices.empty())
            return std::nullopt;

        std::vector<std::array<float, 3>> positions, normals;
        std::vector<std::array<float, 2>> uvs;
        std::vector<std::uint32_t> colors;
        bool tinted = false;
        for (const auto& v : vertices) {
            positions.push_back(gltf_point(v.position));
            normals.push_back(gltf_normal(v.normal));
            uvs.push_back({v.uv.x, v.uv.y});
            colors.push_back(v.color);
            tinted |= v.color != 0xffffffffu;
        }
        json attributes = {{"POSITION", gltf_.vec3(positions, true)},
                           {"NORMAL", gltf_.vec3(normals)},
                           {"TEXCOORD_0", gltf_.vec2(uvs)}};
        if (tinted)
            attributes["COLOR_0"] = gltf_.colors(colors);

        // Extra MRM frames (vertex animation) become morph targets relative to frame zero.
        json targets = json::array(), target_names = json::array();
        for (std::size_t f = 1; f < asset.geometry.frames.size(); ++f) {
            const auto& frame = asset.geometry.frames[f];
            std::vector<std::array<float, 3>> moved(frame.size()), turned(frame.size());
            for (std::size_t i = 0; i < frame.size(); ++i) {
                const auto p = gltf_point(frame[i].position);
                const auto n = gltf_normal(frame[i].normal);
                for (int k = 0; k < 3; ++k) {
                    moved[i][k] = p[k] - positions[i][k];
                    turned[i][k] = n[k] - normals[i][k];
                }
            }
            targets.push_back({{"POSITION", gltf_.vec3(moved, true)}, {"NORMAL", gltf_.vec3(turned)}});
            target_names.push_back("frame " + std::to_string(f));
        }

        std::map<std::uint32_t, std::vector<std::uint32_t>> groups;
        for (std::size_t t = 0; t < asset.mesh.triangle_materials.size(); ++t) {
            auto& list = groups[asset.mesh.triangle_materials[t]];
            const auto* triangle = &asset.mesh.indices[3 * t];
            list.insert(list.end(), {triangle[0], triangle[2], triangle[1]});
        }
        json primitives = json::array();
        for (const auto& [material, list] : groups) {
            json primitive = {{"attributes", attributes},
                              {"indices", gltf_.indices(list)},
                              {"material", this->material(id, asset, material)},
                              {"mode", 4}};
            if (!targets.empty())
                primitive["targets"] = targets;
            primitives.push_back(std::move(primitive));
        }
        json mesh = {{"name", id.text()}, {"primitives", std::move(primitives)}};
        if (!targets.empty())
            mesh["extras"] = {{"targetNames", target_names}};
        const auto index = gltf_.push("meshes", std::move(mesh));
        report.push_back({{"model", id.text()},
                          {"vertices", vertices.size()},
                          {"triangles", asset.mesh.indices.size() / 3},
                          {"frames", asset.geometry.frames.size()},
                          {"materials", groups.size()}});
        return index;
    }

    json report = json::array();

    std::size_t material(FourCC model, const ModelAsset& asset, std::uint32_t index) {
        const auto flags = index < asset.mesh.materials.size() ? asset.mesh.materials[index].flags : 0u;
        const auto* texture = index < asset.textures.size() && asset.textures[index] ? &*asset.textures[index]
                                                                                    : nullptr;
        json pbr = {{"baseColorFactor", {1, 1, 1, 1}}, {"metallicFactor", 0}, {"roughnessFactor", 1}};
        std::string name = model.text() + "_" + std::to_string(index);
        std::string alpha = "OPAQUE";
        if (texture) {
            pbr["baseColorTexture"] = {{"index", this->texture(*texture)}};
            name = model.text() + "_" + asset.mesh.materials[index].texture.text();
            // Colour keys leave only fully clear or solid texels; anything in between needs blending.
            bool clear = false, partial = false;
            for (const auto pixel : texture->image.rgba) {
                const auto a = pixel >> 24;
                clear |= a == 0;
                partial |= a != 0 && a != 255;
            }
            alpha = partial ? "BLEND" : clear ? "MASK" : "OPAQUE";
        }
        json entry = {{"name", name},
                      {"pbrMetallicRoughness", std::move(pbr)},
                      {"alphaMode", alpha},
                      {"doubleSided", (flags & 0x08000000) != 0},
                      {"extras", {{"sacrifice_flags", flags}}}};
        if (alpha == "MASK")
            entry["alphaCutoff"] = 0.5;
        return gltf_.push("materials", std::move(entry));
    }

  private:
    std::size_t texture(const ModelAsset::Texture& texture) {
        const auto key = std::pair{texture.source.archive, texture.source.record};
        if (auto found = textures_.find(key); found != textures_.end())
            return found->second;
        if (!sampler_)
            sampler_ = gltf_.push("samplers", {{"magFilter", 9729}, {"minFilter", 9987}, {"wrapS", 10497},
                                               {"wrapT", 10497}});
        const auto png = encode_png(texture.image);
        const auto& archive = catalog_.archive(texture.source);
        const auto image = gltf_.push("images", {{"name", archive.records()[texture.source.record].path},
                                                 {"mimeType", "image/png"},
                                                 {"bufferView", gltf_.view(png.data(), png.size(), {})}});
        const auto index = gltf_.push("textures", {{"source", image}, {"sampler", *sampler_}});
        textures_.emplace(key, index);
        return index;
    }

    const ResourceCatalog& catalog_;
    Gltf& gltf_;
    std::map<std::uint32_t, std::optional<std::size_t>> meshes_;
    std::map<std::pair<std::size_t, std::size_t>, std::size_t> textures_;
    std::optional<std::size_t> sampler_;
};

// glTF rotation about +Y by `radians`; with Z mirrored this is the game's counter-clockwise turn about Z.
json yaw_rotation(float radians) {
    return {0.0f, std::sin(radians / 2), 0.0f, std::cos(radians / 2)};
}

// Writes one BLDG building (or lone MRMC model) to `output` and returns its summary.
json write_building(const ResourceCatalog& catalog, FourCC id, const std::filesystem::path& output) {
    const auto label = id.text();
    Gltf gltf;
    Exporter exporter(catalog, gltf);
    json children = json::array(), parts = json::array();
    std::string kind;
    if (const auto location = catalog.find_chunk(FourCC::from_text("BLDG"), id)) {
        kind = "building";
        const auto building = Building::decode(catalog.read(*location));
        for (const auto& part : building.parts) {
            const auto model = part.model_at(0, building.flags);
            json node = {{"name", part.name.text()},
                         // Game offsets are Z-up (x, y, height); glTF is (x, height, -y).
                         {"translation", {part.offset.x, part.offset.z, -part.offset.y}},
                         {"extras", {{"model", model.value ? model.text() : ""}, {"angle_degrees", part.angle}}}};
            if (part.angle != 0)
                node["rotation"] = yaw_rotation(part.angle * std::numbers::pi_v<float> / 180);
            if (model.value)
                if (const auto mesh = exporter.mesh(model))
                    node["mesh"] = *mesh;
            parts.push_back({{"part", part.name.text()},
                             {"model", model.value ? model.text() : ""},
                             {"offset", {part.offset.x, part.offset.y, part.offset.z}},
                             {"angle", part.angle}});
            children.push_back(gltf.push("nodes", std::move(node)));
        }
    } else if (catalog.find_chunk(FourCC::from_text("MRMC"), id)) {
        kind = "model";
        json node = {{"name", id.text()}};
        if (const auto mesh = exporter.mesh(id))
            node["mesh"] = *mesh;
        children.push_back(gltf.push("nodes", std::move(node)));
    } else {
        throw Error("No BLDG or MRMC resource named " + label);
    }
    if (exporter.report.empty())
        throw Error(label + " has no model geometry to export");
    const auto root_node = gltf.push("nodes", {{"name", label}, {"children", children}});
    gltf.push("scenes", {{"name", label}, {"nodes", json::array({root_node})}});
    const auto images = gltf.document["images"].size();
    gltf.write(output);

    json summary = {{"output", utf8(output)}, {kind, label}, {"meshes", exporter.report},
                    {"textures", images}};
    if (kind == "building")
        summary["parts"] = parts;
    return summary;
}

// Altars (0x1407), manaliths (0x55a0) and shrines (0x15a6) are the only stock definitions with this flag.
constexpr std::uint32_t ritual_building_flag = 0x1000;

// The flags do not tell trees from other scenery, but their ids do: a family prefix and a digit, or ptre.
bool tree_id(std::string_view id) {
    if (id == "ptre")
        return true;
    constexpr std::array<std::string_view, 6> families{"cat", "jcc", "pct", "plm", "pyt", "stt"};
    return id.size() == 4 && id[3] >= '0' && id[3] <= '9' && std::ranges::find(families, id.substr(0, 3)) != families.end();
}
} // namespace

int export_building(const Arguments& args, const std::filesystem::path& root) {
    if (args.resource.size() != 4)
        throw Error("--resource must be a four-character building or model id, such as alt1");
    if (args.output.empty())
        throw Error("--output is required");
    ResourceCatalog catalog(root);
    if (!args.file.empty())
        catalog.mount(args.file); // Mounted first, so a map's own buildings win over the stock ones.
    catalog.mount_game();
    std::cout << write_building(catalog, FourCC::from_text(args.resource), args.output).dump(2) << '\n';
    return 0;
}
int export_buildings(const Arguments& args, const std::filesystem::path& root) {
    if (args.output.empty())
        throw Error("--output is required");
    ResourceCatalog catalog(root);
    if (!args.file.empty())
        catalog.mount(args.file);
    catalog.mount_game();
    const auto type = FourCC::from_text("BLDG");
    std::vector<FourCC> ids; // Archive order; a repeated id resolves to its first definition, as in the game.
    for (const auto& archive : catalog.archives())
        for (const auto& record : archive.records())
            if (record.tag == type && std::ranges::find(ids, record.name) == ids.end())
                ids.push_back(record.name);

    std::filesystem::create_directories(args.output);
    unsigned written = 0, separate = 0, templates = 0, failed = 0;
    for (const auto id : ids) {
        try {
            const auto location = catalog.find_chunk(type, id);
            if (!location) {
                ++templates; // wadex.wad's editor templates (ALTR, TREE, HUT_, ...): the game's lookup prunes them.
                continue;
            }
            const auto building = Building::decode(catalog.read(*location));
            if (std::ranges::none_of(building.parts, [&](const Building::Part& part) {
                    return part.model_at(0, building.flags).value != 0;
                })) {
                ++templates; // Nothing to draw.
                continue;
            }
            if ((building.flags & ritual_building_flag) || tree_id(id.text())) {
                ++separate;
                continue;
            }
            const auto path = args.output / (id.text() + ".glb");
            const auto summary = write_building(catalog, id, path);
            std::size_t triangles = 0;
            for (const auto& mesh : summary["meshes"])
                triangles += mesh["triangles"].get<std::size_t>();
            std::string name;
            if (const auto text = catalog.find(FourCC::from_text("TEXT"), id)) {
                const auto bytes = catalog.read(*text);
                const auto* first = reinterpret_cast<const char*>(bytes.data());
                name.assign(first, std::find(first, first + bytes.size(), '\0'));
            }
            std::cout << std::format("{}  {} part(s), {} triangles in {} mesh(es), {} texture(s){}\n", id.text(),
                                     building.parts.size(), triangles, summary["meshes"].size(),
                                     summary["textures"].get<std::size_t>(), name.empty() ? "" : "  " + name);
            ++written;
        } catch (const std::exception& error) {
            std::cerr << id.text() << ": " << error.what() << '\n';
            ++failed;
        }
    }
    std::cout << std::format("{} buildings written to {}; skipped {} altars, manaliths, shrines and trees and {} "
                             "templates; {} failed\n",
                             written, utf8(args.output), separate, templates, failed);
    return failed ? 1 : 0;
}

namespace {
// Column-major 4x4, as glTF stores matrices.
using Affine = std::array<double, 16>;
Affine identity_affine() {
    Affine m{};
    m[0] = m[5] = m[10] = m[15] = 1;
    return m;
}
Affine multiply(const Affine& a, const Affine& b) {
    Affine r{};
    for (int column = 0; column < 4; ++column)
        for (int row = 0; row < 4; ++row)
            for (int k = 0; k < 4; ++k)
                r[column * 4 + row] += a[k * 4 + row] * b[column * 4 + k];
    return r;
}
// Rigid inverse (bone matrices are rotations from normalized quaternions plus a translation).
Affine inverse_rigid(const Affine& m) {
    Affine r = identity_affine();
    for (int row = 0; row < 3; ++row)
        for (int column = 0; column < 3; ++column)
            r[column * 4 + row] = m[row * 4 + column];
    for (int row = 0; row < 3; ++row)
        r[12 + row] = -(r[row] * m[12] + r[4 + row] * m[13] + r[8 + row] * m[14]);
    return r;
}
// A bone's glTF global matrix (see saxs_gltf_bone), shared with the game's skinned replacements.
Affine gltf_bone(const SaxsMatrix& m, const std::array<float, 3>& root) { return saxs_gltf_bone(m, root); }
std::array<double, 3> sxcore_point(const SaxsMatrix& m, const std::array<float, 3>& p) {
    std::array<double, 3> out{};
    for (int i = 0; i < 3; ++i)
        out[i] = static_cast<double>(p[0]) * m[i] + static_cast<double>(p[1]) * m[3 + i] +
                 static_cast<double>(p[2]) * m[6 + i] + m[9 + i];
    return out;
}
std::array<double, 4> quaternion(const Affine& m) {
    const auto at = [&](int row, int column) { return m[column * 4 + row]; };
    const double trace = at(0, 0) + at(1, 1) + at(2, 2);
    std::array<double, 4> q{}; // x, y, z, w
    if (trace > 0) {
        const double s = std::sqrt(trace + 1) * 2;
        q = {(at(2, 1) - at(1, 2)) / s, (at(0, 2) - at(2, 0)) / s, (at(1, 0) - at(0, 1)) / s, s / 4};
    } else if (at(0, 0) > at(1, 1) && at(0, 0) > at(2, 2)) {
        const double s = std::sqrt(1 + at(0, 0) - at(1, 1) - at(2, 2)) * 2;
        q = {s / 4, (at(0, 1) + at(1, 0)) / s, (at(0, 2) + at(2, 0)) / s, (at(2, 1) - at(1, 2)) / s};
    } else if (at(1, 1) > at(2, 2)) {
        const double s = std::sqrt(1 + at(1, 1) - at(0, 0) - at(2, 2)) * 2;
        q = {(at(0, 1) + at(1, 0)) / s, s / 4, (at(1, 2) + at(2, 1)) / s, (at(0, 2) - at(2, 0)) / s};
    } else {
        const double s = std::sqrt(1 + at(2, 2) - at(0, 0) - at(1, 1)) * 2;
        q = {(at(0, 2) + at(2, 0)) / s, (at(1, 2) + at(2, 1)) / s, s / 4, (at(1, 0) - at(0, 1)) / s};
    }
    const double length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (auto& v : q)
        v /= length;
    return q;
}
bool finite_affine(const Affine& m) {
    return std::ranges::all_of(m, [](double v) { return std::isfinite(v); });
}
// Each bone's glTF local matrix (relative to its parent bone; the root's includes the root offset).
std::vector<Affine> local_bones(const SaxsModel& model, const SaxsPose& pose) {
    std::vector<Affine> global, local;
    for (unsigned b = 0; b < model.bones.size(); ++b) {
        global.push_back(gltf_bone(pose.bones[b], pose.root));
        const auto parent = model.bones[b].parent;
        local.push_back(parent == 0xffff ? global.back() : multiply(inverse_rigid(global[parent]), global.back()));
    }
    return local;
}
} // namespace

int export_character(const Arguments& args, const std::filesystem::path& root) {
    if (args.resource.size() != 4)
        throw Error("--resource must be a four-character WIZD or CRE8 id, such as cwe2");
    if (args.output.empty())
        throw Error("--output is required");
    ResourceCatalog catalog(root);
    catalog.mount_game();
    const auto id = FourCC::from_text(args.resource);
    auto tag = FourCC::from_text("WIZD");
    if (!catalog.find_chunk(tag, id))
        tag = FourCC::from_text("CRE8");
    const auto definition_chunk = catalog.find_chunk(tag, id);
    if (!definition_chunk)
        throw Error("No WIZD or CRE8 resource named " + args.resource);
    const auto definition = CreatureDefinition::decode(catalog.read(*definition_chunk));
    const auto scene_model = SceneModel::load_character(catalog, id, tag);
    const auto& character = *scene_model.character;
    const auto& body = *character.body;
    const auto& model = body.model;
    const auto& topology = *character.topology;
    const auto& rules = *character.rules;
    const auto bone_count = model.bones.size();
    if (bone_count == 0 || bone_count > SaxsModel::maximum_bones)
        throw Error("Unexpected SAXS bone count");

    // The clips the game can play on this body (0x455210 needs a matching bone count), in slot order.
    std::vector<std::pair<std::shared_ptr<const CreatureClip>, std::vector<unsigned>>> clips;
    for (unsigned slot = 0; slot < rules.clips.size(); ++slot) {
        const auto& clip = rules.clips[slot];
        if (!clip || clip->animation.bones != bone_count || clip->animation.frames.empty())
            continue;
        auto found = std::ranges::find_if(clips, [&](const auto& entry) { return entry.first == clip; });
        if (found == clips.end())
            clips.push_back({clip, {slot}});
        else
            found->second.push_back(slot);
    }
    // The clip the game first shows (SceneModel::make_character).
    std::shared_ptr<const CreatureClip> initial;
    if (const auto state = rules.fsm.resolve(rules.fsm.initial))
        if (const auto slot = rules.fsm.at(*state).animation; slot >= 0 && rules.clips[slot] &&
                                                               rules.clips[slot]->animation.bones == bone_count)
            initial = rules.clips[slot];
    if (!initial && !clips.empty())
        initial = clips.front().first;

    // glTF skinning gives every vertex one rest position, while SAXS blends up to three bone-local source points.
    // They agree exactly when the sources meet at one point in the rest pose. Use whichever candidate pose
    // (the serialized bone offsets, or the initial clip's first frame) brings them closest together.
    const auto spread = [&](const SaxsPose& pose) {
        double worst = 0;
        for (const auto& v : topology.vertices) {
            std::vector<std::array<double, 3>> points;
            for (const auto source : v.sources)
                if (source >= 0) {
                    const auto& s = model.vertices.at(source);
                    points.push_back(sxcore_point(pose.bones[s.bone], s.position));
                }
            for (const auto& a : points)
                for (const auto& b : points)
                    worst = std::max(worst, std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]));
        }
        return worst;
    };
    const auto offsets_pose = saxs_bind_pose(model);
    const auto offsets_spread = spread(offsets_pose);
    std::optional<SaxsPose> clip_pose;
    double clip_spread = std::numeric_limits<double>::infinity();
    if (initial) {
        clip_pose = saxs_pose(model, initial->animation, 0);
        clip_spread = spread(*clip_pose);
    }
    // How far glTF skinning from a rest pose lands from the game's own vertex, over every frame of every clip.
    struct Accuracy {
        double max{}, mean{};
        std::size_t over{}, samples{};
    };
    const auto accuracy = [&](const SaxsPose& rest_pose) {
        std::vector<Affine> rest_inverse;
        for (unsigned b = 0; b < bone_count; ++b)
            rest_inverse.push_back(inverse_rigid(gltf_bone(rest_pose.bones[b], rest_pose.root)));
        // Rest positions (glTF frame) and normalized joint weights, as written below.
        std::vector<std::array<double, 3>> rest_points;
        for (const auto& v : topology.vertices) {
            std::array<double, 3> point{};
            double sum = 0;
            for (const auto source : v.sources)
                if (source >= 0) {
                    const auto& s = model.vertices.at(source);
                    const auto q = sxcore_point(rest_pose.bones[s.bone], s.position);
                    for (int i = 0; i < 3; ++i)
                        point[i] += q[i] * s.weight;
                    sum += s.weight;
                }
            rest_points.push_back({-(point[0] + rest_pose.root[0]), point[1] + rest_pose.root[1],
                                   point[2] + rest_pose.root[2]});
        }
        Accuracy result;
        double total = 0;
        for (const auto& [clip, slots] : clips) {
            for (std::size_t f = 0; f < clip->animation.frames.size(); ++f) {
                const auto pose = saxs_pose(model, clip->animation, static_cast<float>(f));
                std::vector<Affine> skin;
                bool finite = true;
                for (unsigned b = 0; b < bone_count; ++b) {
                    skin.push_back(multiply(gltf_bone(pose.bones[b], pose.root), rest_inverse[b]));
                    finite &= finite_affine(skin.back());
                }
                if (!finite)
                    continue;
                for (std::size_t i = 0; i < topology.vertices.size(); ++i) {
                    const auto& v = topology.vertices[i];
                    std::array<double, 3> game{}, skinned{};
                    double sum = 0;
                    for (const auto source : v.sources)
                        if (source >= 0)
                            sum += model.vertices.at(source).weight;
                    for (const auto source : v.sources) {
                        if (source < 0)
                            continue;
                        const auto& s = model.vertices.at(source);
                        const auto q = sxcore_point(pose.bones[s.bone], s.position);
                        const auto& m = skin[s.bone];
                        const auto& r = rest_points[i];
                        for (int k = 0; k < 3; ++k) {
                            game[k] += q[k] * s.weight;
                            skinned[k] += (m[k] * r[0] + m[4 + k] * r[1] + m[8 + k] * r[2] + m[12 + k]) *
                                          (s.weight / sum);
                        }
                    }
                    game = {-(game[0] + pose.root[0]), game[1] + pose.root[1], game[2] + pose.root[2]};
                    const double error =
                        std::hypot(game[0] - skinned[0], game[1] - skinned[1], game[2] - skinned[2]);
                    result.max = std::max(result.max, error);
                    total += error;
                    result.over += error > 0.02;
                    ++result.samples;
                }
            }
        }
        result.mean = result.samples ? total / result.samples : 0;
        return result;
    };
    // Prefer the serialized bone offsets (a neutral pose to model on) unless the initial clip's first frame
    // reproduces the animations noticeably better.
    const auto offsets_accuracy = accuracy(offsets_pose);
    std::optional<Accuracy> clip_accuracy;
    if (clip_pose)
        clip_accuracy = accuracy(*clip_pose);
    const bool rest_from_clip = clip_accuracy && clip_accuracy->max + 0.005 < offsets_accuracy.max;
    const auto& rest = rest_from_clip ? *clip_pose : offsets_pose;
    const auto& rest_accuracy = rest_from_clip ? *clip_accuracy : offsets_accuracy;

    Gltf gltf;
    Exporter exporter(catalog, gltf);

    // Skeleton: one node per bone, children under their parent bone.
    const auto rest_local = local_bones(model, rest);
    std::vector<Affine> rest_global;
    const auto first_joint = gltf.document["nodes"].size();
    for (unsigned b = 0; b < bone_count; ++b) {
        const auto parent = model.bones[b].parent;
        rest_global.push_back(parent == 0xffff ? rest_local[b] : multiply(rest_global[parent], rest_local[b]));
        const auto q = quaternion(rest_local[b]);
        gltf.push("nodes", {{"name", std::format("bone{:02}", b)},
                            {"translation", {rest_local[b][12], rest_local[b][13], rest_local[b][14]}},
                            {"rotation", {q[0], q[1], q[2], q[3]}}});
    }
    std::vector<std::size_t> skeleton_roots;
    for (unsigned b = 0; b < bone_count; ++b) {
        const auto parent = model.bones[b].parent;
        if (parent == 0xffff)
            skeleton_roots.push_back(first_joint + b);
        else
            gltf.document["nodes"][first_joint + parent]["children"].push_back(first_joint + b);
    }
    std::vector<float> inverse_binds;
    json joint_nodes = json::array();
    for (unsigned b = 0; b < bone_count; ++b) {
        for (const auto v : inverse_rigid(rest_global[b]))
            inverse_binds.push_back(static_cast<float>(v));
        joint_nodes.push_back(first_joint + b);
    }

    // Skinned mesh in the rest pose.
    std::vector<std::array<float, 3>> positions, normals;
    std::vector<std::array<float, 2>> uvs;
    std::vector<std::array<std::uint16_t, 4>> joints;
    std::vector<float> weights;
    double low_sum = 2, high_sum = 0;
    for (const auto& v : topology.vertices) {
        std::array<double, 3> position{};
        std::array<std::uint16_t, 4> joint{};
        std::array<float, 4> weight{};
        double sum = 0;
        unsigned used = 0;
        for (const auto source : v.sources) {
            if (source < 0)
                continue;
            const auto& s = model.vertices.at(source);
            const auto point = sxcore_point(rest.bones[s.bone], s.position);
            for (int i = 0; i < 3; ++i)
                position[i] += point[i] * s.weight;
            sum += s.weight;
            unsigned slot = 0;
            while (slot < used && joint[slot] != s.bone)
                ++slot;
            if (slot == used)
                joint[used++] = static_cast<std::uint16_t>(s.bone);
            weight[slot] += s.weight;
        }
        low_sum = std::min(low_sum, sum);
        high_sum = std::max(high_sum, sum);
        for (auto& w : weight)
            w = sum > 0 ? static_cast<float>(w / sum) : 0;
        positions.push_back({static_cast<float>(-(position[0] + rest.root[0])),
                             static_cast<float>(position[1] + rest.root[1]),
                             static_cast<float>(position[2] + rest.root[2])});
        const auto& first = model.vertices.at(v.sources[0]);
        const auto& m = rest.bones[first.bone];
        std::array<double, 3> n{};
        for (int i = 0; i < 3; ++i)
            n[i] = first.normal[0] * m[i] + first.normal[1] * m[3 + i] + first.normal[2] * m[6 + i];
        const double length = std::hypot(n[0], n[1], n[2]);
        normals.push_back(length > 1e-9 ? std::array<float, 3>{static_cast<float>(-n[0] / length),
                                                               static_cast<float>(n[1] / length),
                                                               static_cast<float>(n[2] / length)}
                                        : std::array<float, 3>{0, 1, 0});
        uvs.push_back({v.u, v.v});
        joints.push_back(joint);
        weights.insert(weights.end(), weight.begin(), weight.end());
    }
    json attributes = {{"POSITION", gltf.vec3(positions, true)},
                       {"NORMAL", gltf.vec3(normals)},
                       {"TEXCOORD_0", gltf.vec2(uvs)},
                       {"JOINTS_0", gltf.joints(joints)},
                       {"WEIGHTS_0", gltf.floats(weights, "VEC4", 4, false, array_buffer)}};
    std::map<std::uint32_t, std::vector<std::uint32_t>> groups;
    for (const auto& triangle : topology.triangles) {
        const auto& t = triangle.vertices;
        groups[triangle.part].insert(groups[triangle.part].end(), {t[0], t[2], t[1]}); // The mirror turns faces over.
    }
    json primitives = json::array();
    for (const auto& [part, list] : groups)
        primitives.push_back({{"attributes", attributes},
                              {"indices", gltf.indices(list)},
                              {"material", exporter.material(definition.body, scene_model.asset, part)},
                              {"mode", 4}});
    const auto mesh = gltf.push("meshes", {{"name", definition.body.text()}, {"primitives", std::move(primitives)}});
    const auto skin = gltf.push("skins", {{"name", definition.body.text()},
                                          {"joints", joint_nodes},
                                          {"skeleton", skeleton_roots.front()},
                                          {"inverseBindMatrices", gltf.floats(inverse_binds, "MAT4", 16)}});
    const auto mesh_node = gltf.push("nodes", {{"name", definition.body.text()}, {"mesh", mesh}, {"skin", skin}});

    // One animation per clip: per-frame keys at the clip's own frame rate. The game holds bone rotations for a
    // whole frame and moves only the root between frames; keys land on frames, so they match where it matters.
    json animations_report = json::array();
    std::size_t zero_keys = 0;
    for (const auto& [clip, slots] : clips) {
        const auto& animation = clip->animation;
        const auto frames = animation.frames.size();
        const double rate = clip->sequence.framerate;
        std::vector<float> times;
        std::vector<std::vector<float>> rotations(bone_count);
        std::vector<float> root_translations;
        std::vector<std::array<double, 4>> previous(bone_count, {0, 0, 0, 1});
        for (std::size_t f = 0; f < frames; ++f) {
            times.push_back(static_cast<float>(f / rate));
            const auto local = local_bones(model, saxs_pose(model, animation, static_cast<float>(f)));
            for (unsigned b = 0; b < bone_count; ++b) {
                auto q = previous[b];
                if (finite_affine(local[b])) {
                    q = quaternion(local[b]);
                    // Keep neighbouring keys on the same hemisphere so interpolation takes the short way.
                    if (f > 0 && q[0] * previous[b][0] + q[1] * previous[b][1] + q[2] * previous[b][2] +
                                         q[3] * previous[b][3] <
                                     0)
                        for (auto& v : q)
                            v = -v;
                } else
                    ++zero_keys; // A zero quaternion (the game skips those triangles); hold the last key.
                previous[b] = q;
                for (const auto v : q)
                    rotations[b].push_back(static_cast<float>(v));
                if (model.bones[b].parent == 0xffff)
                    for (int i = 0; i < 3; ++i)
                        root_translations.push_back(static_cast<float>(finite_affine(local[b]) ? local[b][12 + i] : 0));
            }
        }
        const auto input = gltf.floats(times, "SCALAR", 1, true);
        json samplers = json::array(), channels = json::array();
        for (unsigned b = 0; b < bone_count; ++b) {
            samplers.push_back({{"input", input},
                                {"output", gltf.floats(rotations[b], "VEC4", 4)},
                                {"interpolation", "LINEAR"}});
            channels.push_back({{"sampler", samplers.size() - 1},
                                {"target", {{"node", first_joint + b}, {"path", "rotation"}}}});
        }
        for (unsigned b = 0, r = 0; b < bone_count; ++b) {
            if (model.bones[b].parent != 0xffff)
                continue;
            std::vector<float> values;
            for (std::size_t f = 0; f < frames; ++f)
                for (int i = 0; i < 3; ++i)
                    values.push_back(root_translations[(f * skeleton_roots.size() + r) * 3 + i]);
            samplers.push_back(
                {{"input", input}, {"output", gltf.floats(values, "VEC3", 3)}, {"interpolation", "LINEAR"}});
            channels.push_back({{"sampler", samplers.size() - 1},
                                {"target", {{"node", first_joint + b}, {"path", "translation"}}}});
            ++r;
        }
        gltf.push("animations", {{"name", clip->id.text()},
                                 {"samplers", std::move(samplers)},
                                 {"channels", std::move(channels)},
                                 {"extras", {{"slots", slots}, {"framerate", clip->sequence.framerate}}}});
        animations_report.push_back({{"clip", clip->id.text()},
                                     {"frames", frames},
                                     {"framerate", clip->sequence.framerate},
                                     {"slots", slots}});
    }

    json scene_nodes = json::array({mesh_node});
    for (const auto node : skeleton_roots)
        scene_nodes.push_back(node);
    const auto top = gltf.push("nodes", {{"name", args.resource},
                                         {"children", scene_nodes},
                                         {"extras", {{"definition", tag.text() + ":" + id.text()},
                                                     {"body", definition.body.text()},
                                                     {"rest_pose", rest_from_clip ? initial->id.text() + " frame 0"
                                                                                  : "bone offsets"}}}});
    gltf.push("scenes", {{"name", args.resource}, {"nodes", json::array({top})}});
    const auto images = gltf.document["images"].size();
    gltf.write(args.output);
    std::cout << json{{"output", utf8(args.output)},
                      {tag == FourCC::from_text("WIZD") ? "wizard" : "creature", args.resource},
                      {"body", definition.body.text()},
                      {"bones", bone_count},
                      {"vertices", positions.size()},
                      {"triangles", topology.triangles.size()},
                      {"textures", images},
                      {"rest_pose", rest_from_clip ? initial->id.text() + " frame 0" : "bone offsets"},
                      {"source_spread", {{"bone_offsets", offsets_spread}, {"initial_frame0", clip_spread}}},
                      {"animation_error", {{"max", rest_accuracy.max},
                                           {"mean", rest_accuracy.mean},
                                           {"share_over_0.02", rest_accuracy.samples ? static_cast<double>(rest_accuracy.over) / rest_accuracy.samples : 0.0}}},
                      {"weight_sum", {low_sum, high_sum}},
                      {"zero_rotation_keys", zero_keys},
                      {"animations", animations_report}}
                     .dump(2)
              << '\n';
    return 0;
}
} // namespace sacrifice
