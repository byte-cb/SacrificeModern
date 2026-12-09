#include "building_export.hpp"
#include "sacrifice/assets.hpp"
#include "sacrifice/building.hpp"
#include <cmath>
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
        const auto& vertices = asset.mesh.vertices;
        if (vertices.empty() || asset.mesh.indices.empty()) {
            meshes_[id.value] = std::nullopt;
            return std::nullopt;
        }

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
        meshes_[id.value] = index;
        report.push_back({{"model", id.text()},
                          {"vertices", vertices.size()},
                          {"triangles", asset.mesh.indices.size() / 3},
                          {"frames", asset.geometry.frames.size()},
                          {"materials", groups.size()}});
        return index;
    }

    json report = json::array();

  private:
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
    const auto id = FourCC::from_text(args.resource);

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
        throw Error("No BLDG or MRMC resource named " + args.resource);
    }
    if (exporter.report.empty())
        throw Error(args.resource + " has no model geometry to export");
    const auto root_node = gltf.push("nodes", {{"name", args.resource}, {"children", children}});
    gltf.push("scenes", {{"name", args.resource}, {"nodes", json::array({root_node})}});
    const auto images = gltf.document["images"].size();
    gltf.write(args.output);

    json summary = {{"output", utf8(args.output)}, {kind, args.resource}, {"meshes", exporter.report},
                    {"textures", images}};
    if (kind == "building")
        summary["parts"] = parts;
    std::cout << summary.dump(2) << '\n';
    return 0;
}
} // namespace sacrifice
