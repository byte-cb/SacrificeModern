#pragma once
#include "assets.hpp"

namespace sacrifice {
// A two-sided shell centred on the eye by the vertex shader. All six faces
// share one opaque, untextured material and the same continuous direction field.
inline ModelAsset procedural_sky() {
    ModelAsset sky;
    auto& mesh = sky.mesh;
    for (unsigned i = 0; i < 8; ++i)
        mesh.vertices.push_back({{i & 1 ? 64.f : -64.f, i & 2 ? 64.f : -64.f, i & 4 ? 64.f : -64.f},
                                 {0, 1, 0}});
    mesh.indices = {0, 1, 3, 0, 3, 2, 4, 5, 7, 4, 7, 6,
                    0, 1, 5, 0, 5, 4, 2, 3, 7, 2, 7, 6,
                    0, 2, 6, 0, 6, 4, 1, 3, 7, 1, 7, 5};
    mesh.materials.push_back({0x0e000001u, {}});
    mesh.triangle_materials.resize(12);
    sky.textures.resize(1);
    return sky;
}
} // namespace sacrifice
