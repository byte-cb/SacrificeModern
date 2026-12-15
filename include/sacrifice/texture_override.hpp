#pragma once
#include "assets.hpp"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <vector>

namespace sacrifice {
// Remastered Look replacement art (a modern addition): <game>/remastered/textures/<TYPE>/<id>.png replaces
// a resource's image for drawing only. The native header keeps its sizes, so a replacement may have any
// resolution with the original's aspect. Ids keep their case; characters a file name cannot hold are written
// as _xx (hexadecimal). Nothing here is read with the option off, and the game data is never changed.
std::filesystem::path texture_override_path(const std::filesystem::path& game_dir, FourCC type, FourCC id);
std::optional<Image> texture_override(const std::filesystem::path& game_dir, FourCC type, FourCC id);
// 8-bit, non-interlaced PNG (greyscale, RGB, palette, with or without alpha). Throws on anything else.
Image decode_png(const std::vector<std::uint8_t>& bytes);
std::vector<std::uint8_t> encode_png(const Image& image);
} // namespace sacrifice
