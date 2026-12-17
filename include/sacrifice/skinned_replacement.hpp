#pragma once
#include "mesh_import.hpp"
#include "saxs.hpp"
#include <array>
#include <filesystem>
#include <vector>

namespace sacrifice {
// glTF global matrix (column-major) of a SAXS bone in export-character's frame. saxs_mesh draws SXCore point p of a
// bone as renderer (-(p+r).x, (p+r).y, -(p+r).z), and glTF stores renderer (x, y, z) as (x, y, -z): together
// glTF = C (p M + r) with C = diag(-1, 1, 1), so the bone's matrix is T(C r) C A C, A being the row-vector SXCore
// matrix as a column matrix. Conjugating by the mirror keeps every bone a proper rotation.
std::array<double, 16> saxs_gltf_bone(const SaxsMatrix& bone, const std::array<float, 3>& root);

// A Remastered Look replacement for a SAXS character body: a skinned .glb with export-character's skeleton (joints
// named boneNN after the SAXS bone they follow), posed every frame from the game's own bone matrices, so every clip,
// blend and scale the game plays drives it. The mesh, its UVs and textures may be remodelled freely.
struct SkinnedReplacement {
    SkinnedGlb glb;
    std::vector<unsigned> joint_bones; // The SAXS bone of each skin joint.
    // Throws when a joint names no bone of `model`.
    static SkinnedReplacement load(const std::filesystem::path& path, const SaxsModel& model);
    // Skins the mesh for `pose` into renderer-space vertices in the asset's vertex order (UVs and colours kept).
    void pose(const SaxsPose& pose, std::vector<Vertex>& vertices) const;
};

// <game>/remastered/models/<CRE8|WIZD>/<id>.glb, named like the replacement textures.
std::filesystem::path character_replacement_path(const std::filesystem::path& game_dir, FourCC tag, FourCC id);
} // namespace sacrifice
