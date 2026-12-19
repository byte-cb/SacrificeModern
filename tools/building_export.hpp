#pragma once
#include "sacrifice/core.hpp"
#include <filesystem>

namespace sacrifice {
// Writes a BLDG building (or, when no building has that id, a single MRMC model) as a binary glTF 2.0 file that
// Blender and other DCC tools import directly. Each building part becomes a node with its offset and rotation;
// models shared by several parts share one mesh. Only the intact (state 0) models are written, at full detail;
// extra MRM animation frames become morph targets (Blender shape keys).
int export_building(const Arguments& args, const std::filesystem::path& root);
// Writes every building as <output>/<id>.glb through export_building's writer. Skips altars, manaliths, shrines and
// trees (exported on their own) and the editor templates, which have no model.
int export_buildings(const Arguments& args, const std::filesystem::path& root);
// Writes a WIZD wizard (or CRE8 creature) body as binary glTF, in the same frame as export_building: a skinned mesh
// (one material per body part), its bone skeleton, and one animation per clip the body can play (named by clip id,
// keyed per frame at the clip's frame rate). The rest pose is the serialized bone offsets, unless the initial clip's
// first frame reproduces the game's vertex blending better; the report gives the worst skinning error over all frames.
int export_character(const Arguments& args, const std::filesystem::path& root);
} // namespace sacrifice
