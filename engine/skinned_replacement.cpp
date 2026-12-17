#include "sacrifice/skinned_replacement.hpp"
#include "sacrifice/texture_override.hpp"
#include <cmath>
#include <string>

namespace sacrifice {
std::array<double, 16> saxs_gltf_bone(const SaxsMatrix& m, const std::array<float, 3>& root) {
    constexpr std::array<double, 3> sign{-1, 1, 1};
    std::array<double, 16> a{};
    a[15] = 1;
    for (int row = 0; row < 3; ++row) {
        for (int column = 0; column < 3; ++column)
            a[column * 4 + row] = sign[row] * m[column * 3 + row] * sign[column];
        a[12 + row] = sign[row] * (static_cast<double>(m[9 + row]) + root[row]);
    }
    return a;
}

SkinnedReplacement SkinnedReplacement::load(const std::filesystem::path& path, const SaxsModel& model) {
    SkinnedReplacement result{load_skinned_glb_replacement(path), {}};
    for (const auto& name : result.glb.skin.joints) {
        unsigned bone = 0;
        bool valid = name.size() > 4 && name.starts_with("bone");
        for (std::size_t i = 4; valid && i < name.size(); ++i) {
            valid = name[i] >= '0' && name[i] <= '9' && bone < 100000;
            bone = bone * 10 + static_cast<unsigned>(name[i] - '0');
        }
        if (!valid || bone >= model.bones.size())
            throw Error("skin joint '" + name + "' is not one of the body's " + std::to_string(model.bones.size()) +
                        " bones (bone00..)");
        result.joint_bones.push_back(bone);
    }
    return result;
}

void SkinnedReplacement::pose(const SaxsPose& pose, std::vector<Vertex>& vertices) const {
    const auto& skin = glb.skin;
    // Each joint's skin matrix: the game's bone (as glTF) times the file's inverse bind matrix. A bone left
    // non-finite by a zero key quaternion keeps its part at rest rather than tearing the mesh.
    std::vector<std::array<float, 12>> joints(skin.joints.size());
    for (std::size_t j = 0; j < joints.size(); ++j) {
        const auto bone = saxs_gltf_bone(saxs_draw_bone(pose, joint_bones[j]), pose.root);
        const auto& inverse = skin.inverse_binds[j];
        std::array<double, 16> m{};
        bool finite = true;
        for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 4; ++row) {
                double sum = 0;
                for (int k = 0; k < 4; ++k)
                    sum += bone[k * 4 + row] * inverse[column * 4 + k];
                m[column * 4 + row] = sum;
                finite &= std::isfinite(sum);
            }
        auto& out = joints[j];
        for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 3; ++row)
                out[column * 3 + row] = finite ? static_cast<float>(m[column * 4 + row])
                                               : (column == row ? 1.0f : 0.0f);
    }
    const auto& rest = glb.asset.mesh.vertices;
    vertices.resize(rest.size());
    for (std::size_t i = 0; i < rest.size(); ++i) {
        const auto& p = skin.rest_positions[i];
        const auto& n = skin.rest_normals[i];
        float position[3]{}, normal[3]{};
        for (int k = 0; k < 4; ++k) {
            const float w = skin.vertex_weights[i][k];
            if (w == 0)
                continue;
            const auto& m = joints[skin.vertex_joints[i][k]];
            for (int row = 0; row < 3; ++row) {
                position[row] += w * (m[row] * p[0] + m[3 + row] * p[1] + m[6 + row] * p[2] + m[9 + row]);
                normal[row] += w * (m[row] * n[0] + m[3 + row] * n[1] + m[6 + row] * n[2]);
            }
        }
        const float length = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
        auto& v = vertices[i];
        v = rest[i];
        // glTF (x, y, z) is renderer (x, y, -z).
        v.position = {position[0], position[1], -position[2]};
        v.normal = length > 0 ? Vec3{normal[0] / length, normal[1] / length, -normal[2] / length} : Vec3{0, 1, 0};
    }
}

std::filesystem::path character_replacement_path(const std::filesystem::path& game_dir, FourCC tag, FourCC id) {
    return game_dir / "remastered" / "models" / tag.text() /
           texture_override_path({}, tag, id).filename().replace_extension(".glb");
}
} // namespace sacrifice
