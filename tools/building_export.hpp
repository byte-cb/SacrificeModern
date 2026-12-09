#pragma once
#include "sacrifice/core.hpp"
#include <filesystem>

namespace sacrifice {
// Writes a BLDG building (or, when no building has that id, a single MRMC model) as a binary glTF 2.0 file that
// Blender and other DCC tools import directly. Each building part becomes a node with its offset and rotation;
// models shared by several parts share one mesh. Only the intact (state 0) models are written, at full detail;
// extra MRM animation frames become morph targets (Blender shape keys).
int export_building(const Arguments& args, const std::filesystem::path& root);
} // namespace sacrifice
