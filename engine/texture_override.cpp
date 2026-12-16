#include "sacrifice/texture_override.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <format>
#include <zlib.h>

namespace sacrifice {
namespace {
std::uint32_t be32(const std::uint8_t* p) {
    return std::uint32_t{p[0]} << 24 | std::uint32_t{p[1]} << 16 | std::uint32_t{p[2]} << 8 | p[3];
}
void put_be32(std::vector<std::uint8_t>& out, std::uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8)
        out.push_back(static_cast<std::uint8_t>(value >> shift));
}
std::uint8_t paeth(int a, int b, int c) {
    const int p = a + b - c, pa = std::abs(p - a), pb = std::abs(p - b), pc = std::abs(p - c);
    return static_cast<std::uint8_t>(pa <= pb && pa <= pc ? a : pb <= pc ? b : c);
}
} // namespace

std::filesystem::path texture_override_path(const std::filesystem::path& game_dir, FourCC type, FourCC id) {
    const auto name = [](FourCC value, bool mark_capitals) {
        std::string out;
        unsigned capitals = 0, position = 0;
        for (const char c : value.text()) {
            const auto byte = static_cast<unsigned char>(c);
            if (c >= 'A' && c <= 'Z')
                capitals |= 1u << position;
            ++position;
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
                out += c;
            else
                out += std::format("_{:02x}", byte);
        }
        // Windows file names ignore case, and ids such as fbal and FBAL are different resources.
        if (capitals && mark_capitals)
            out += std::format("-{:x}", capitals);
        return out;
    };
    return game_dir / "remastered" / "textures" / name(type, false) / (name(id, true) + ".png");
}

std::optional<Image> texture_override(const std::filesystem::path& game_dir, FourCC type, FourCC id) {
    const auto path = texture_override_path(game_dir, type, id);
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        return std::nullopt;
    try {
        const auto bytes = read_file(path, 256ull * 1024 * 1024);
        std::vector<std::uint8_t> data(bytes.size());
        std::memcpy(data.data(), bytes.data(), bytes.size());
        auto image = decode_png(data);
        log("Remastered texture: " + utf8(path));
        return image;
    } catch (const std::exception& e) {
        log("Remastered texture skipped (" + utf8(path) + "): " + e.what());
        return std::nullopt;
    }
}

Image decode_png(const std::vector<std::uint8_t>& bytes) {
    static constexpr std::array<std::uint8_t, 8> signature{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (bytes.size() < 8 || !std::equal(signature.begin(), signature.end(), bytes.begin()))
        throw Error("Not a PNG file");
    unsigned width = 0, height = 0, depth = 0, colour = 0, interlace = 0;
    std::vector<std::uint8_t> compressed, palette, transparency;
    for (std::size_t at = 8; at + 12 <= bytes.size();) {
        const auto length = be32(&bytes[at]);
        if (length > bytes.size() - at - 12)
            throw Error("Truncated PNG chunk");
        const std::string type(reinterpret_cast<const char*>(&bytes[at + 4]), 4);
        const auto* data = &bytes[at + 8];
        if (type == "IHDR" && length >= 13) {
            width = be32(data);
            height = be32(data + 4);
            depth = data[8];
            colour = data[9];
            interlace = data[12];
        } else if (type == "PLTE") {
            palette.assign(data, data + length);
        } else if (type == "tRNS") {
            transparency.assign(data, data + length);
        } else if (type == "IDAT") {
            compressed.insert(compressed.end(), data, data + length);
        } else if (type == "IEND") {
            break;
        }
        at += 12 + length;
    }
    if (!width || !height || width > 16384 || height > 16384)
        throw Error("Unsupported PNG size");
    if (depth != 8 || interlace)
        throw Error("Only 8-bit, non-interlaced PNG files are supported");
    const unsigned channels = colour == 0 ? 1 : colour == 2 ? 3 : colour == 3 ? 1 : colour == 4 ? 2 : colour == 6 ? 4 : 0;
    if (!channels || (colour == 3 && palette.empty()))
        throw Error("Unsupported PNG colour type");
    const std::size_t stride = static_cast<std::size_t>(width) * channels;
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(height) * (stride + 1));
    z_stream stream{};
    if (inflateInit(&stream) != Z_OK)
        throw Error("PNG inflate failed");
    stream.next_in = compressed.data();
    stream.avail_in = static_cast<uInt>(compressed.size());
    stream.next_out = raw.data();
    stream.avail_out = static_cast<uInt>(raw.size());
    const int status = inflate(&stream, Z_FINISH);
    const auto produced = raw.size() - stream.avail_out;
    inflateEnd(&stream);
    if ((status != Z_STREAM_END && status != Z_BUF_ERROR) || produced != raw.size())
        throw Error("PNG image data is incomplete");
    // Undo the per-row filters in place.
    std::vector<std::uint8_t> previous(stride), row(stride);
    Image image{width, height, std::vector<std::uint32_t>(static_cast<std::size_t>(width) * height)};
    for (unsigned y = 0; y < height; ++y) {
        const auto* line = &raw[y * (stride + 1)];
        const auto filter = line[0];
        for (std::size_t x = 0; x < stride; ++x) {
            const int a = x >= channels ? row[x - channels] : 0, b = previous[x],
                      c = x >= channels ? previous[x - channels] : 0;
            const auto value = line[x + 1];
            row[x] = static_cast<std::uint8_t>(
                filter == 0   ? value
                : filter == 1 ? value + a
                : filter == 2 ? value + b
                : filter == 3 ? value + (a + b) / 2
                : filter == 4 ? value + paeth(a, b, c)
                              : throw Error("Bad PNG filter"));
        }
        for (unsigned x = 0; x < width; ++x) {
            const auto* p = &row[static_cast<std::size_t>(x) * channels];
            std::uint32_t r{}, g{}, b{}, alpha = 255;
            switch (colour) {
            case 0: r = g = b = p[0]; break;
            case 4: r = g = b = p[0]; alpha = p[1]; break;
            case 2: r = p[0]; g = p[1]; b = p[2]; break;
            case 6: r = p[0]; g = p[1]; b = p[2]; alpha = p[3]; break;
            case 3: {
                const std::size_t index = p[0];
                if (index * 3 + 2 < palette.size()) {
                    r = palette[index * 3];
                    g = palette[index * 3 + 1];
                    b = palette[index * 3 + 2];
                }
                alpha = index < transparency.size() ? transparency[index] : 255;
                break;
            }
            }
            image.rgba[static_cast<std::size_t>(y) * width + x] = r | g << 8 | b << 16 | alpha << 24;
        }
        std::swap(previous, row);
    }
    return image;
}

std::vector<std::uint8_t> encode_png(const Image& image) {
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(image.height) * (image.width * 4 + 1));
    for (unsigned y = 0; y < image.height; ++y) {
        raw.push_back(0);
        for (unsigned x = 0; x < image.width; ++x) {
            const auto pixel = image.rgba[static_cast<std::size_t>(y) * image.width + x];
            for (int shift = 0; shift < 32; shift += 8)
                raw.push_back(static_cast<std::uint8_t>(pixel >> shift));
        }
    }
    uLongf size = compressBound(static_cast<uLong>(raw.size()));
    std::vector<std::uint8_t> packed(size);
    if (compress2(packed.data(), &size, raw.data(), static_cast<uLong>(raw.size()), 9) != Z_OK)
        throw Error("PNG compression failed");
    packed.resize(size);
    std::vector<std::uint8_t> png{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    const auto chunk = [&](const char* type, const std::vector<std::uint8_t>& data) {
        put_be32(png, static_cast<std::uint32_t>(data.size()));
        const auto start = png.size();
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), data.begin(), data.end());
        put_be32(png, static_cast<std::uint32_t>(crc32(0, png.data() + start, static_cast<uInt>(png.size() - start))));
    };
    std::vector<std::uint8_t> header;
    put_be32(header, image.width);
    put_be32(header, image.height);
    header.insert(header.end(), {8, 6, 0, 0, 0});
    chunk("IHDR", header);
    chunk("IDAT", packed);
    chunk("IEND", {});
    return png;
}
} // namespace sacrifice
