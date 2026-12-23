#include "renderer_shared.hpp"
#include "sacrifice/scene.hpp"
#include "sacrifice/flora.hpp"
#include "sacrifice/widgets.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <format>
#include <ranges>
namespace sacrifice {
void Camera::update(const InputState& input, float dt) {
    if (input.looking) {
        yaw += input.mouse_x * 0.003f;
        pitch = std::clamp(pitch - input.mouse_y * 0.003f, -1.5f, 1.5f);
    }
    float step = speed * dt * (input.keys[16] ? 3.0f : 1.0f);
    float forward = (input.keys['W'] ? 1.0f : 0) - (input.keys['S'] ? 1.0f : 0),
          right = (input.keys['D'] ? 1.0f : 0) - (input.keys['A'] ? 1.0f : 0);
    position.x += (std::sin(yaw) * forward + std::cos(yaw) * right) * step;
    position.z += (std::cos(yaw) * forward - std::sin(yaw) * right) * step;
    position.y += ((input.keys['E'] ? 1.0f : 0) - (input.keys['Q'] ? 1.0f : 0)) * step;
}
std::vector<std::string> describe_timings(const RenderTimings& t) {
    std::vector<std::string> lines;
    lines.push_back(std::format("CPU draw {:.2f} ms (plants {:.2f}, grass {:.2f}), end {:.2f}", t.cpu_draw,
                                t.cpu_widgets, t.cpu_grass, t.cpu_end));
    if (t.gpu) {
        lines.push_back(std::format("GPU {:.2f} ms: shadow {:.2f}, land {:.2f}, models {:.2f}", t.gpu_total,
                                    t.gpu_shadow, t.gpu_land, t.gpu_models));
        lines.push_back(std::format("    foliage {:.2f}, effects {:.2f}, post+UI {:.2f}, other {:.2f}",
                                    t.gpu_foliage, t.gpu_effects, t.gpu_post, t.gpu_other));
    }
    lines.push_back(std::format("plants {:.0f}k tris, grass {:.0f}k tris, shadow casters {:.0f}",
                                t.widget_triangles / 1000, t.grass_triangles / 1000, t.casters));
    return lines;
}
namespace renderer_shared {
ParticleGeometry expand_particles(std::span<const ParticleBatch> batches, const Camera& camera, Vec3 r,
                                  Vec3 u, Vec3 f, float near_plane) {
    std::size_t vertices{}, indices{};
    for (const auto& batch : batches) {
        vertices += batch.quads.size() * 4 + batch.mesh.vertices.size();
        indices += batch.quads.size() * 6 + batch.mesh.indices.size();
    }
    ParticleGeometry geometry;
    if (!vertices)
        return geometry;
    geometry.vertices.resize(vertices);
    auto* out = geometry.vertices.data();
    std::vector<ParticleRange> ranges;
    unsigned written = 0;
    std::vector<std::uint32_t> effect_indices;
    effect_indices.reserve(indices);
    std::vector<float> effect_depths;
    effect_depths.reserve(vertices);
    const auto view_depth = [&](const Vec3& at) {
        return (at.x - camera.position.x) * f.x + (at.y - camera.position.y) * f.y +
               (at.z - camera.position.z) * f.z;
    };
    for (const auto& batch : batches) {
        const auto first = static_cast<unsigned>(effect_indices.size());
        for (const auto& q : batch.quads) {
            const Vec3 at{q.center.x, q.center.z, q.center.y};
            const float depth = (at.x - camera.position.x) * f.x + (at.y - camera.position.y) * f.y +
                                (at.z - camera.position.z) * f.z;
            if (depth <= near_plane || depth * 0.5f < q.size)
                continue;
            const Vec3 quad_right =
                           q.generator_aligned ? Vec3{q.right.x, q.right.z, q.right.y} : Vec3{r.x, r.y, r.z},
                       quad_up = q.generator_aligned ? Vec3{q.up.x, q.up.z, q.up.y} : Vec3{u.x, u.y, u.z};
            const Vec3 rx{quad_right.x * q.size, quad_right.y * q.size, quad_right.z * q.size},
                uy{quad_up.x * q.size, quad_up.y * q.size, quad_up.z * q.size};
            const Vec3 corners[4]{{at.x - rx.x + uy.x, at.y - rx.y + uy.y, at.z - rx.z + uy.z},
                                  {at.x + rx.x + uy.x, at.y + rx.y + uy.y, at.z + rx.z + uy.z},
                                  {at.x - rx.x - uy.x, at.y - rx.y - uy.y, at.z - rx.z - uy.z},
                                  {at.x + rx.x - uy.x, at.y + rx.y - uy.y, at.z + rx.z - uy.z}};
            for (unsigned i = 0; i < 4; ++i) {
                out[written + i] = {corners[i],
                                    {0, 1, 0},
                                    {i & 1 ? q.uv1.x : q.uv0.x, i & 2 ? q.uv1.y : q.uv0.y},
                                    q.color,
                                    0xffffffffu};
                effect_depths.push_back(view_depth(corners[i]));
            }
            effect_indices.insert(effect_indices.end(),
                                  {written, written + 1, written + 2, written + 1, written + 3, written + 2});
            written += 4;
        }
        std::ranges::copy(batch.mesh.vertices, out + written);
        for (const auto& vertex : batch.mesh.vertices)
            effect_depths.push_back(view_depth(vertex.position));
        for (const auto index : batch.mesh.indices)
            effect_indices.push_back(index + written);
        written += static_cast<unsigned>(batch.mesh.vertices.size());
        if (effect_indices.size() > first) {
            // World transparency does not write depth. Sort its triangles across
            // material/host boundaries, so a returning funnel covers dust behind
            // it instead of the trail's later submission painting over the funnel.
            const bool sorted =
                (batch.flags & 0x7f00) && (batch.flags & 0x02000000) && !(batch.flags & 0x04000000) &&
                batch.weather == ParticleBatch::Weather::none;
            if (sorted) {
                for (unsigned i = first; i < effect_indices.size(); i += 3) {
                    float depth = 0;
                    for (unsigned corner = 0; corner < 3; ++corner)
                        depth += effect_depths[effect_indices[i + corner]];
                    ranges.push_back({&batch, i, 3, depth / 3, true});
                }
            } else
                ranges.push_back({&batch, first, static_cast<unsigned>(effect_indices.size() - first)});
        }
    }
    // Opaque, depth-writing effects (spike and vine walls, land blocks) draw before every blended one, so a
    // translucent effect drawn earlier (a tornado) cannot be painted over by spikes standing behind it.
    std::ranges::stable_partition(ranges, [](const ParticleRange& range) {
        const auto flags = range.batch->flags;
        return !(flags & 0x7f00) && !(flags & 0x06000000);
    });
    // Other depth-writing effects and screen overlays keep their submission order and
    // form boundaries between sortable world-effect runs.
    for (std::size_t first = 0; first < ranges.size();) {
        if (!ranges[first].sorted) {
            ++first;
            continue;
        }
        auto end = first + 1;
        while (end < ranges.size() && ranges[end].sorted)
            ++end;
        std::stable_sort(ranges.begin() + first, ranges.begin() + end,
                         [](const ParticleRange& a, const ParticleRange& b) { return a.depth > b.depth; });
        first = end;
    }
    std::vector<std::uint32_t> ordered_indices;
    ordered_indices.reserve(effect_indices.size());
    std::vector<ParticleRange> draws;
    for (const auto& range : ranges) {
        const auto first = static_cast<unsigned>(ordered_indices.size());
        ordered_indices.insert(ordered_indices.end(), effect_indices.begin() + range.first,
                               effect_indices.begin() + range.first + range.count);
        if (!draws.empty() && draws.back().batch == range.batch)
            draws.back().count += range.count;
        else
            draws.push_back({range.batch, first, range.count});
    }
    geometry.vertices.resize(written);
    geometry.indices = std::move(ordered_indices);
    geometry.ranges = std::move(draws);
    return geometry;
}
void TerrainView::compose_window(unsigned slot, const TerrainLod::Window& window) {
    std::vector<std::uint32_t> pixels(256 * 256);
    const unsigned size = lod->size, texels = window.texels, mip = 6 - std::countr_zero(texels);
    for (unsigned cy = 0; cy < window.cells; ++cy)
        for (unsigned cx = 0; cx < window.cells; ++cx) {
            const auto tile = cell_tiles[static_cast<std::size_t>(window.y + cy) * size + window.x + cx];
            if (tile >= tile_mips.size())
                continue;
            const auto& source = tile_mips[tile][mip - 1];
            for (unsigned ty = 0; ty < texels; ++ty)
                std::copy_n(source.begin() + ty * texels, texels,
                            pixels.begin() + (cy * texels + ty) * 256 + cx * texels);
        }
    window_pixels[slot] = std::move(pixels);
    window_dirty[slot] = true;
}
void TerrainView::reset(const Terrain& terrain) {
    lod = TerrainLod::build(terrain);
    if (!lod->size) {
        lod.reset();
        return;
    }
    scar_marks_ = terrain.scar_marks;
    cell_tiles.resize(static_cast<std::size_t>(terrain.width) * terrain.height);
    for (std::size_t cell = 0; cell < cell_tiles.size(); ++cell)
        cell_tiles[cell] = static_cast<std::uint16_t>(
            !terrain.scar_layers.empty() && terrain.scar_layers[cell] ? terrain.scar_layers[cell]
                                                                      : terrain.tiles[cell]);
    cell_bases = terrain.tiles;
    land_heights_ = terrain.heights;
    land_light_ = terrain.lightmap;
    const auto grid = terrain.mesh(false);
    const unsigned size = lod->size, pitch = size + 1;
    lod_grid.resize(static_cast<std::size_t>(pitch) * pitch);
    for (unsigned y = 0; y <= size; ++y)
        for (unsigned x = 0; x <= size; ++x) {
            auto v =
                grid.vertices[static_cast<std::size_t>(std::min(y, size - 1)) * size + std::min(x, size - 1)];
            v.position = {x * 10.0f, terrain.at(x, y), y * 10.0f};
            lod_grid[static_cast<std::size_t>(y) * pitch + x] = v;
        }
    grass_base_.resize(lod_grid.size());
    std::ranges::transform(lod_grid, grass_base_.begin(), [](const Vertex& v) { return v.position.y; });
    grass_lift.assign(lod_grid.size(), 0.0f);
    grass_lift_low = grass_lift_high = 0;
    grass_lift_dirty = {0, 0, static_cast<int>(size), static_cast<int>(size)};
    composed_valid = false;
    land = {};
    grass_cells_.clear();
    ++grass_generation_;
}
float TerrainView::lift_at(float x, float y) const {
    if (!grass_follows_land || !lod || grass_lift.size() != lod_grid.size())
        return 0;
    const int pitch = static_cast<int>(lod->size) + 1;
    const float gx = std::clamp(x / 10, 0.0f, static_cast<float>(pitch - 1)),
                gy = std::clamp(y / 10, 0.0f, static_cast<float>(pitch - 1));
    const int x0 = std::min(static_cast<int>(gx), pitch - 2), y0 = std::min(static_cast<int>(gy), pitch - 2);
    const float fx = gx - x0, fy = gy - y0;
    const auto at = [&](int px, int py) { return grass_lift[static_cast<std::size_t>(py) * pitch + px]; };
    return std::lerp(std::lerp(at(x0, y0), at(x0 + 1, y0), fx), std::lerp(at(x0, y0 + 1), at(x0 + 1, y0 + 1), fx), fy);
}
std::vector<std::size_t> TerrainView::update_tiles(const TerrainMaterials& materials, const Terrain& terrain,
                                                   bool full) {
    full = full || ground_tileset != materials.tileset;
    ground_tileset = materials.tileset;
    scar_marks_ = terrain.scar_marks;
    const auto layers = 256 + materials.scars.size();
    // Scar layers are only ever added within one tile set; fewer layers means a new one.
    full = full || tile_mips.size() < 256 || layers < tile_mips.size();
    const auto source_of = [&](std::size_t tile) -> const TerrainTile* {
        return tile < 256 ? (materials.tiles[tile] ? &*materials.tiles[tile] : nullptr) : &materials.scars[tile - 256];
    };
    std::vector<std::size_t> changed;
    std::vector<bool> redrawn(layers);
    if (full) {
        tile_mips.assign(layers, {});
        scar_top_.clear();
    } else
        tile_mips.resize(layers);
    scar_top_.resize(layers - 256);
    for (std::size_t tile = full ? 0 : 256; tile < layers; ++tile) {
        const auto* source = source_of(tile);
        auto& mips = tile_mips[tile];
        if (!full && source && !mips[0].empty() && scar_top_[tile - 256] == source->mipmaps[0].rgba &&
            std::ranges::all_of(std::views::iota(1u, 7u),
                                [&](unsigned level) { return mips[level - 1] == source->mipmaps[level].rgba; }))
            continue;
        for (unsigned level = 1; level < 7; ++level)
            mips[level - 1] = source ? source->mipmaps[level].rgba
                                     : std::vector<std::uint32_t>((64u >> level) * (64u >> level), 0xff000000u);
        if (tile >= 256)
            scar_top_[tile - 256] = source->mipmaps[0].rgba;
        changed.push_back(tile);
        redrawn[tile] = true;
    }
    if (full) {
        composed_valid = false;
        land = {};
        grass_cells_.clear();
        dirty_grass_chunks_.clear();
        ++grass_generation_;
        if (lod && terrain.tiles.size() == cell_tiles.size()) {
            for (std::size_t cell = 0; cell < cell_tiles.size(); ++cell)
                cell_tiles[cell] = static_cast<std::uint16_t>(
                    !terrain.scar_layers.empty() && terrain.scar_layers[cell] ? terrain.scar_layers[cell]
                                                                              : terrain.tiles[cell]);
            cell_bases = terrain.tiles;
        }
        return changed;
    }
    if (lod && terrain.tiles.size() == cell_tiles.size()) {
        const auto [x0, y0, x1, y1] = refresh_cells(terrain, redrawn);
        if (x1 >= x0)
            invalidate_cells(x0 - 1, y0 - 1, x1 + 1, y1 + 1, true); // Grass blends the neighbouring cells' tiles.
    }
    return changed;
}
std::array<int, 4> TerrainView::refresh_cells(const Terrain& terrain, const std::vector<bool>& redrawn) {
    const int size = static_cast<int>(lod->size);
    std::array<int, 4> bounds{size, size, -1, -1};
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x) {
            const auto cell = static_cast<std::size_t>(y) * size + x;
            const auto layer = static_cast<std::uint16_t>(
                !terrain.scar_layers.empty() && terrain.scar_layers[cell] ? terrain.scar_layers[cell]
                                                                          : terrain.tiles[cell]);
            if (layer == cell_tiles[cell] && terrain.tiles[cell] == cell_bases[cell] &&
                !(layer < redrawn.size() && redrawn[layer]))
                continue;
            cell_tiles[cell] = layer;
            cell_bases[cell] = terrain.tiles[cell];
            bounds = {std::min(bounds[0], x), std::min(bounds[1], y), std::max(bounds[2], x), std::max(bounds[3], y)};
        }
    return bounds;
}
void TerrainView::invalidate_cells(int x0, int y0, int x1, int y1, bool layers) {
    const int size = static_cast<int>(lod->size);
    x0 = std::max(x0, 0);
    y0 = std::max(y0, 0);
    x1 = std::min(x1, size - 1);
    y1 = std::min(y1, size - 1);
    if (x1 < x0 || y1 < y0)
        return;
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x)
            grass_cells_.erase(static_cast<std::int64_t>(y) * 65536 + x);
    constexpr int cells = grass_chunk_cells;
    for (int y = y0 / cells; y <= y1 / cells; ++y)
        for (int x = x0 / cells; x <= x1 / cells; ++x)
            dirty_grass_chunks_.push_back(static_cast<std::int64_t>(y) * 65536 + x);
    if (dirty_grass_chunks_.size() > 4096) { // Nobody drained the list (no grass is drawn).
        dirty_grass_chunks_.clear();
        ++grass_generation_;
    }
    for (unsigned i = 0; layers && i < 6; ++i) { // Window texels only show the cells' layers.
        const auto& w = composed[i];
        const int wx1 = w.x + static_cast<int>(w.cells) - 1, wy1 = w.y + static_cast<int>(w.cells) - 1;
        recompose_[i] = recompose_[i] || (x0 <= wx1 && w.x <= x1 && y0 <= wy1 && w.y <= y1);
    }
    land = {}; // Rebuild the faces (they carry the cells' layers and the grid's heights), as reset() does.
}
bool TerrainView::refresh(const Terrain& terrain) {
    if (!lod || terrain.width != lod->size || terrain.height != lod->size || lod_grid.empty() ||
        terrain.tiles.size() != cell_tiles.size() || terrain.lightmap.size() != cell_tiles.size())
        return false;
    const int size = static_cast<int>(lod->size), pitch = size + 1;
    const auto grid_point = [&](int x, int y) { // As reset() fills lod_grid.
        auto v = terrain.grid_vertex(static_cast<unsigned>(std::min(x, size - 1)),
                                     static_cast<unsigned>(std::min(y, size - 1)));
        v.position = {x * 10.0f, terrain.at(static_cast<unsigned>(x), static_cast<unsigned>(y)), y * 10.0f};
        return v;
    };
    if (land_heights_.size() != terrain.heights.size() || land_light_.size() != terrain.lightmap.size())
        return false;
    // Changed grid points: a changed height sample (with its hole bit) or baked light.
    int x0 = pitch, y0 = pitch, x1 = -1, y1 = -1;
    bool light_changed = false;
    const auto touch = [&](int x, int y) {
        x0 = std::min(x0, x);
        y0 = std::min(y0, y);
        x1 = std::max(x1, x);
        y1 = std::max(y1, y);
    };
    for (int y = 0; y < size; ++y)
        for (int x = 0; x < size; ++x) {
            const auto sample = static_cast<std::size_t>(y) * size + x;
            if (terrain.heights[sample] != land_heights_[sample]) {
                touch(x, y);
                // Terrain::raw: the extra column reads the next row's first sample, the extra row row 0.
                if (!x)
                    touch(size, y ? y - 1 : size);
                if (!y)
                    touch(x, size);
                if (!x && !y)
                    touch(size, size - 1);
            }
            if (terrain.lightmap[sample] != land_light_[sample]) {
                light_changed = true;
                touch(x, y);
                touch(x == size - 1 ? size : x, y == size - 1 ? size : y); // Copied into the extra row/column.
            }
        }
    land_heights_ = terrain.heights;
    land_light_ = terrain.lightmap;
    if (x1 >= x0) {
        lod->update(terrain, x0, y0, x1, y1);
        // Normals read the neighbouring samples; the last row and column repeat the ones before them.
        const int gx1 = std::min(x1 + 1, size), gy1 = std::min(y1 + 1, size);
        for (int y = std::max(y0 - 1, 0); y <= gy1; ++y)
            for (int x = std::max(x0 - 1, 0); x <= gx1; ++x)
                lod_grid[static_cast<std::size_t>(y) * pitch + x] = grid_point(x, y);
        if (gx1 == size - 1)
            for (int y = std::max(y0 - 1, 0); y <= gy1; ++y)
                lod_grid[static_cast<std::size_t>(y) * pitch + size] = grid_point(size, y);
        if (gy1 == size - 1)
            for (int x = std::max(x0 - 1, 0); x <= gx1; ++x)
                lod_grid[static_cast<std::size_t>(size) * pitch + x] = grid_point(x, size);
        if (grass_follows_land && grass_lift.size() == lod_grid.size()) {
            // Lift the placed grass with the ground; only new baked light needs it placed again.
            const int lx0 = std::max(x0 - 1, 0), ly0 = std::max(y0 - 1, 0);
            for (int y = ly0; y <= gy1; ++y)
                for (int x = lx0; x <= gx1; ++x) {
                    const auto i = static_cast<std::size_t>(y) * pitch + x;
                    grass_lift[i] = lod_grid[i].position.y - grass_base_[i];
                }
            for (int y = ly0; gx1 == size - 1 && y <= gy1; ++y) {
                const auto i = static_cast<std::size_t>(y) * pitch + size;
                grass_lift[i] = lod_grid[i].position.y - grass_base_[i];
            }
            for (int x = lx0; gy1 == size - 1 && x <= gx1; ++x) {
                const auto i = static_cast<std::size_t>(size) * pitch + x;
                grass_lift[i] = lod_grid[i].position.y - grass_base_[i];
            }
            const auto [low, high] = std::ranges::minmax(grass_lift);
            grass_lift_low = std::min(low, 0.0f);
            grass_lift_high = std::max(high, 0.0f);
            auto& d = grass_lift_dirty;
            const std::array<int, 4> r{lx0, ly0, std::min(gx1 + 1, size), std::min(gy1 + 1, size)};
            d = d[2] < d[0] ? r
                            : std::array<int, 4>{std::min(d[0], r[0]), std::min(d[1], r[1]), std::max(d[2], r[2]),
                                                 std::max(d[3], r[3])};
        }
        if (!grass_follows_land || light_changed)
            // A point reaches the cells on both sides of it, and grass blends one cell further.
            invalidate_cells(x0 - 2, y0 - 2, x1 + 1, y1 + 1, false);
        else
            land = {}; // The faces carry the grid's heights.
    }
    const auto [cx0, cy0, cx1, cy1] = refresh_cells(terrain, {});
    if (cx1 >= cx0)
        invalidate_cells(cx0 - 1, cy0 - 1, cx1 + 1, cy1 + 1, true);
    return true;
}
namespace {
Vec3 unpack_rgb(std::uint32_t c) {
    return {(c & 255) / 255.0f, (c >> 8 & 255) / 255.0f, (c >> 16 & 255) / 255.0f};
}
std::uint32_t pack_rgb(Vec3 c) {
    const auto byte = [](float v) { return static_cast<std::uint32_t>(std::clamp(v, 0.0f, 1.0f) * 255 + .5f); };
    return 0xff000000u | byte(c.x) | byte(c.y) << 8 | byte(c.z) << 16;
}
float smooth(float low, float high, float v) {
    const float t = std::clamp((v - low) / (high - low), 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
float hash2d(int x, int y) {
    auto h = static_cast<std::uint32_t>(x) * 374761393u ^ static_cast<std::uint32_t>(y) * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return ((h ^ (h >> 16)) & 0xffffu) / 65535.0f;
}
float value_noise(float x, float y) {
    const int x0 = static_cast<int>(std::floor(x)), y0 = static_cast<int>(std::floor(y));
    float fx = x - x0, fy = y - y0;
    fx = fx * fx * (3 - 2 * fx);
    fy = fy * fy * (3 - 2 * fy);
    const float a = hash2d(x0, y0), b = hash2d(x0 + 1, y0), c = hash2d(x0, y0 + 1), d = hash2d(x0 + 1, y0 + 1);
    return (a * (1 - fx) + b * fx) * (1 - fy) + (c * (1 - fx) + d * fx) * fy;
}
std::uint32_t mix_rgb(std::uint32_t a, std::uint32_t b, float t) {
    const auto ch = [&](int s) {
        const float va = static_cast<float>(a >> s & 255), vb = static_cast<float>(b >> s & 255);
        return static_cast<std::uint32_t>(std::clamp(va + (vb - va) * t, 0.0f, 255.0f) + .5f) << s;
    };
    return 0xff000000u | ch(0) | ch(8) | ch(16);
}
} // namespace
float TerrainView::clearing(float x, float y) const {
    float open = 1;
    for (const auto& c : clearings_) {
        const float d = std::sqrt((x - c.x) * (x - c.x) + (y - c.y) * (y - c.y));
        open = std::min(open, std::clamp((d - c.z) / 10, 0.0f, 1.0f));
    }
    return open;
}
// Match the broad vegetation bands of ground_material in both shaders. No tile pixels or palette.
float vegetation_field(float x, float y) {
    return .62f * value_noise(x / 47, y / 47) + .38f * value_noise(x / 13, y / 13);
}
const std::vector<TerrainView::Blade>& TerrainView::grass_cell(const Terrain& terrain, int cx, int cy) {
    const auto key = static_cast<std::int64_t>(cy) * 65536 + cx;
    if (const auto found = grass_cells_.find(key); found != grass_cells_.end())
        return found->second;
    auto& blades = grass_cells_[key];
    const int size = static_cast<int>(lod->size);
    const unsigned pitch = lod->size + 1;
    const auto biome = biome_for(ground_tileset);
    const auto& profile = meadow_profile(biome);
    if (profile.density == 0)
        return blades;
    const auto vegetation = [&](float x, float y) {
        // Blend slope across the cell and break up the broad meadow bands at tuft scale.
        // Keep the fine field in sync with ground_material's contact shading.
        const auto corner = static_cast<unsigned>(cy) * pitch + cx;
        const float u = x / 10 - cx, v = y / 10 - cy;
        const auto up = [&](unsigned i) { return std::lerp(lod_grid[i].normal.y, lod_grid[i + 1].normal.y, u); };
        const float slope = std::lerp(up(corner), up(corner + pitch), v);
        const float flat = biome == Biome::frost ? smooth(.94f, .99f, slope) : smooth(.69f, .94f, slope);
        const float patch = value_noise(x / 2.8f, y / 2.8f);
        const float field = vegetation_field(x, y) + .38f * (patch - .5f);
        return flat * smooth(profile.start, profile.full, field);
    };
    const auto light_at = [&](float x, float y) { // Bilinear baked ground light at map point (x, y).
        const float gx = std::clamp(x / 10, 0.0f, static_cast<float>(size)), gy = std::clamp(y / 10, 0.0f, static_cast<float>(size));
        const auto x0 = std::min(static_cast<unsigned>(gx), lod->size - 1), y0 = std::min(static_cast<unsigned>(gy), lod->size - 1);
        const float fx = gx - x0, fy = gy - y0;
        const auto at = [&](unsigned px, unsigned py) { return unpack_rgb(lod_grid[py * pitch + px].color); };
        const auto a = at(x0, y0), b = at(x0 + 1, y0), c = at(x0, y0 + 1), d = at(x0 + 1, y0 + 1);
        const auto mix = [&](float p, float q, float r, float t) { return (p * (1 - fx) + q * fx) * (1 - fy) + (r * (1 - fx) + t * fx) * fy; };
        return Vec3{mix(a.x, b.x, c.x, d.x), mix(a.y, b.y, c.y, d.y), mix(a.z, b.z, c.z, d.z)};
    };
    // Scale the candidate count before sampling terrain and noise on sparse maps.
    const unsigned candidates = static_cast<unsigned>(tuning::grass_density * 100 * profile.density + .5f);
    for (unsigned i = 0; i < candidates; ++i) {
        auto hash = static_cast<unsigned>(cx) * 0x9e3779b9u ^ static_cast<unsigned>(cy) * 0x85ebca77u ^ (i + 1) * 0xc2b2ae3du;
        const auto next = [&] {
            hash ^= hash >> 15;
            hash *= 0x2c1b3c6du;
            hash ^= hash >> 12;
            hash *= 0x297a2d39u;
            hash ^= hash >> 15;
            return (hash & 0xffff) / 65535.0f;
        };
        const float x = (cx + next()) * 10, y = (cy + next()) * 10;
        const float density = vegetation(x, y);
        // Scars thin and shorten the grass only where they mark the ground, not over their whole cells.
        const float unscarred = terrain.scar_cover(x, y);
        if (next() >= density * clearing(x, y) * unscarred)
            continue;
        float ground = terrain_height(terrain, x, y);
        if (ground == 0 && terrain_height(terrain, x, y, true) != 0)
            continue; // A hole.
        ground -= lift_at(x, y); // The shader lifts it back with the land.
        auto light = light_at(x, y);
        // Retain cool pigments under the intensely coloured light in Charnel and Pyro.
        const float grey = .299f * light.x + .587f * light.y + .114f * light.z;
        const float neutral = biome == Biome::meadow ? .12f : .52f;
        light = {std::lerp(light.x, grey, neutral), std::lerp(light.y, grey, neutral), std::lerp(light.z, grey, neutral)};
        const float warmth = value_noise(x * .085f + 13.7f, y * .085f - 7.3f) - .5f;
        const float shade = .86f + .28f * next();
        // Vary the warmth of the blade and brighten its tip.
        const float k = tuning::ground_brightness * shade;
        const auto tint = [&](Vec3 colour, float brightness) {
            return Vec3{colour.x * light.x * brightness * (1 + .38f * warmth),
                        colour.y * light.y * brightness * (1 + .09f * warmth),
                        colour.z * light.z * brightness * (1 - .30f * warmth)};
        };
        const Vec3 root = tint(profile.base, .80f * k);
        const Vec3 tip = tint(profile.tip, k);
        Blade blade{};
        blade.biome = biome;
        blade.x = x;
        blade.y = ground;
        blade.z = y;
        blade.height = tuning::grass_height * profile.height * (.52f + .86f * next()) * (.57f + .58f * density) *
                       (.5f + .5f * unscarred);
        blade.width = tuning::grass_width * profile.width * (.75f + .55f * next());
        blade.angle = next() * 6.2831853f;
        const float lean = next() * 6.2831853f, amount = blade.height * (.22f + .38f * next());
        blade.lean_x = std::cos(lean) * amount;
        blade.lean_z = std::sin(lean) * amount;
        blade.root = pack_rgb(root);
        blade.tip = pack_rgb(tip);
        blade.hash = static_cast<std::uint8_t>(hash >> 24);
        blade.rank = static_cast<std::uint8_t>(next() * 255);
        blades.push_back(blade);
    }
    // Ground clutter (Remastered option 4): flowers and mushrooms in lush grass, twigs and pebbles on dry
    // or bare ground, by the local grassiness. Each takes the ground's light, mostly as brightness.
    const unsigned scattered = static_cast<unsigned>(tuning::clutter_density * 100 + .5f);
    for (unsigned i = 0; i < scattered; ++i) {
        auto hash = static_cast<unsigned>(cx) * 0x7feb352du ^ static_cast<unsigned>(cy) * 0x846ca68bu ^ (i + 1) * 0x9e3779b9u;
        const auto next = [&] {
            hash ^= hash >> 16;
            hash *= 0x7feb352du;
            hash ^= hash >> 15;
            hash *= 0x846ca68bu;
            hash ^= hash >> 16;
            return (hash & 0xffff) / 65535.0f;
        };
        const float x = (cx + next()) * 10, y = (cy + next()) * 10;
        if (terrain.scar_cover(x, y) < .5f || clearing(x, y) < 1)
            continue; // Nothing on scar marks or around fountains and altars.
        const float lush = vegetation(x, y);
        const auto c = profile.base;
        const float pick = next();
        unsigned model;
        const unsigned variant = hash & 1;
        if (biome == Biome::frost) {
            if (lush < .32f || pick > .48f * lush)
                continue;
            model = (pick < .14f ? clutter::snowdrop : clutter::ice) + variant;
        } else if (biome == Biome::ash) {
            if (pick < .12f * lush)
                model = clutter::charred + variant;
            else if (pick < .43f)
                model = clutter::pebbles + hash % clutter::pebble_count;
            else
                continue;
        } else if (biome == Biome::blight && lush > .28f) {
            if (pick > .55f)
                continue;
            model = (pick < .16f * lush ? clutter::fungus : clutter::twigs) + variant;
        } else if (biome == Biome::steppe && lush > .2f) {
            if (pick > .64f)
                continue;
            model = pick < .14f * lush ? clutter::thorn + variant
                  : pick < .18f ? clutter::flowers + 2 + variant
                  : pick < .4f ? clutter::pebbles + variant : clutter::twigs + variant;
        } else if (biome == Biome::meadow && lush > .5f) {
            // Independent bloom pockets. Neighbours share a petal colour but vary in shape.
            const float bloom = value_noise(x / 6 + 31, y / 6 + 17);
            if (pick < .94f * smooth(.25f, .61f, bloom)) {
                const float hue = value_noise(x / 14 + 7, y / 14 + 23);
                const unsigned family = hue < .32f ? 3 : hue < .51f ? 0 : hue < .68f ? 1 : 2;
                model = clutter::flowers + 2 * family + (next() < .5f);
            } else if (pick < .13f)
                model = clutter::fern + variant;
            else if (pick < .62f)
                continue;
            else if (pick < .74f)
                model = clutter::mushrooms + static_cast<unsigned>(next() * clutter::mushroom_count) % clutter::mushroom_count;
            else if (pick < .9f)
                model = clutter::pebbles + static_cast<unsigned>(next() * clutter::pebble_count) % clutter::pebble_count;
            else
                model = clutter::twigs + static_cast<unsigned>(next() * clutter::twig_count) % clutter::twig_count;
        } else if (biome == Biome::meadow && lush > .05f)
            model = pick < .2f ? clutter::flowers + 2 + static_cast<unsigned>(next() * 2) % 2 // Yellow.
                  : pick < .6f ? clutter::pebbles + static_cast<unsigned>(next() * clutter::pebble_count) % clutter::pebble_count
                               : clutter::twigs + static_cast<unsigned>(next() * clutter::twig_count) % clutter::twig_count;
        else if (pick > .5f)
            continue;
        else
            model = pick < .35f
                        ? clutter::pebbles + static_cast<unsigned>(next() * clutter::pebble_count) % clutter::pebble_count
                        : clutter::twigs + static_cast<unsigned>(next() * clutter::twig_count) % clutter::twig_count;
        float ground = terrain_height(terrain, x, y);
        if (ground == 0 && terrain_height(terrain, x, y, true) != 0)
            continue;
        ground -= lift_at(x, y);
        auto light = light_at(x, y);
        const float l = light.x * .299f + light.y * .587f + light.z * .114f, k = tuning::ground_brightness;
        light = {(l + (light.x - l) * .35f) * k, (l + (light.y - l) * .35f) * k, (l + (light.z - l) * .35f) * k};
        if (model >= clutter::pebbles && model < clutter::pebbles + clutter::pebble_count) // Stones take the ground's hue.
            light = {light.x * (.6f + .8f * c.x), light.y * (.6f + .8f * c.y), light.z * (.6f + .8f * c.z)};
        Blade item{};
        item.biome = biome;
        item.x = x;
        item.y = ground;
        item.z = y;
        const bool stone = model >= clutter::pebbles && model < clutter::pebbles + clutter::pebble_count;
        const bool flower = model >= clutter::flowers && model < clutter::flowers + clutter::flower_count;
        item.height = tuning::clutter_size * (stone ? .55f : flower ? 1.22f : 1.0f) * (.7f + .6f * next());
        item.angle = next() * 6.2831853f;
        item.root = pack_rgb(light);
        item.hash = static_cast<std::uint8_t>(hash >> 24);
        item.rank = static_cast<std::uint8_t>(next() * 255);
        item.clutter = static_cast<std::uint8_t>(model + 1);
        blades.push_back(item);
    }
    return blades;
}
void TerrainView::emit_blade(const Blade& blade, float grow, bool encode, std::vector<Vertex>& vertices,
                             std::vector<std::uint32_t>& indices) {
    // Bit 20 marks occasional hot tips, bit 21 marks the caps of luminous fungus.
    const unsigned glow = blade.biome == Biome::ash && !blade.clutter && blade.hash < 48 ? 1u << 20
                        : blade.clutter == clutter::fungus + 1 || blade.clutter == clutter::fungus + 2 ? 1u << 21 : 0;
    const auto layer = [&](float h) { return foliage_layer(h, blade.hash, true) | glow; };
    const Vec3 root = encode ? Vec3{blade.x, blade.y, blade.z} : Vec3{0, 1, 0};
    const float rank_x = encode ? blade.rank / 255.0f : 0.0f;
    if (blade.clutter) {
        const auto& model = clutter::models()[blade.clutter - 1];
        const float scale = blade.height * grow, c = std::cos(blade.angle), s = std::sin(blade.angle);
        const auto base = static_cast<std::uint32_t>(vertices.size());
        for (const auto& point : model.points) {
            const auto v = point.position, n = point.normal;
            const auto channel = [&](int shift) {
                return std::min(255u, ((blade.root >> shift & 255) * (point.color >> shift & 255) + 127) / 255) << shift;
            };
            const Vec3 vn = encode ? root : Vec3{n.x * c + n.y * s, n.z, n.y * c - n.x * s};
            const float up = model.rigid ? 1.0f : std::clamp(v.z * 2.5f, 0.0f, 1.0f);
            vertices.push_back({{blade.x + (v.x * c + v.y * s) * scale, blade.y + v.z * scale,
                                 blade.z + (v.y * c - v.x * s) * scale},
                                vn, {rank_x, up}, 0xff000000u | channel(0) | channel(8) | channel(16),
                                layer(model.rigid ? 0 : v.z * scale)});
        }
        for (const auto& triangle : model.triangles)
            indices.insert(indices.end(), {base + triangle[0], base + triangle[1], base + triangle[2]});
        return;
    }
    // A tuft of three curved two-segment blades fanning out from a small clump around the root.
    const auto& profile = meadow_profile(blade.biome);
    // Light and dark edges give the folded blade a highlight without more geometry.
    const auto bright = mix_rgb(blade.root, blade.tip, .72f);
    const auto dark = mix_rgb(blade.root, blade.tip, .39f);
    static constexpr std::array<float, 3> height_scale{1.0f, .82f, .64f};
    static constexpr std::array<float, 3> spread_scale{.04f, .11f, .13f};
    for (int k = 0; k < 3; ++k) {
        // Reuse the tuft seed for asymmetric fans and curved, twisted ribbons at fixed vertex count.
        const float shape = ((blade.hash >> (2 * k)) & 3) / 3.f;
        const float angle = blade.angle + k * 2.0943951f + (shape - .5f) * .96f;
        const float height = blade.height * grow * height_scale[k] * (1.10f - .29f * shape);
        const float ca = std::cos(angle), sa = std::sin(angle);
        const float hw = blade.width * (.48f + .15f * shape), mhw = hw * .64f;
        const float ox = ca * spread_scale[k], oz = sa * spread_scale[k];
        const float out_lean = height * ((k == 0 ? .16f : .36f) + .62f * shape);
        const float lx = (blade.lean_x * .6f + ca * out_lean) * grow * profile.lean;
        const float lz = (blade.lean_z * .6f + sa * out_lean) * grow * profile.lean;
        const float bx = blade.x + ox, bz = blade.z + oz;
        const float by = blade.y - .03f; // Slightly rooted so blades never float on slopes.
        const float mx = bx + lx * .25f, my = by + height * (.55f + .16f * shape), mz = bz + lz * .25f;
        const float tx = bx + lx, ty = by + height, tz = bz + lz;
        // Side vector perpendicular to the blade's lean/facing.
        const float sx = -sa * hw, sz = ca * hw;
        const float twist = (blade.hash & 128) ? profile.twist : -profile.twist;
        const float msx = (-sa + ca * twist) * mhw, msz = (ca + sa * twist) * mhw;
        const Vec3 bn = encode ? root : Vec3{ca * .35f, .94f, sa * .35f};
        const auto base = static_cast<std::uint32_t>(vertices.size());
        vertices.push_back({{bx - sx, by, bz - sz}, bn, {rank_x, 0.0f}, blade.root, layer(0)});
        vertices.push_back({{bx + sx, by, bz + sz}, bn, {rank_x, 0.0f}, blade.root, layer(0)});
        vertices.push_back({{mx - msx, my, mz - msz}, bn, {rank_x, .54f}, twist > 0 ? bright : dark, layer(my - by)});
        vertices.push_back({{mx + msx, my, mz + msz}, bn, {rank_x, .54f}, twist > 0 ? dark : bright, layer(my - by)});
        vertices.push_back({{tx, ty, tz}, bn, {rank_x, 1.0f}, blade.tip, layer(height)});
        indices.insert(indices.end(), {base, base + 1, base + 3, base, base + 3, base + 2, base + 2, base + 3, base + 4});
    }
}
void TerrainView::grass_chunk(const Terrain& terrain, int chunk_x, int chunk_y, std::vector<Vertex>& vertices,
                              std::vector<std::uint32_t>& indices, std::array<unsigned, 17>& rank_indices, FarGrass* far_mesh) {
    if (far_mesh) {
        far_mesh->indices.clear();
        far_mesh->ranks.fill(0);
    }
    vertices.clear();
    indices.clear();
    rank_indices.fill(0);
    if (!grass_ready())
        return;
    const int size = static_cast<int>(lod->size);
    std::vector<Blade> blades;
    for (int cy = chunk_y * grass_chunk_cells; cy < std::min(size, (chunk_y + 1) * grass_chunk_cells); ++cy)
        for (int cx = chunk_x * grass_chunk_cells; cx < std::min(size, (chunk_x + 1) * grass_chunk_cells); ++cx) {
            const auto& cell = grass_cell(terrain, cx, cy);
            blades.insert(blades.end(), cell.begin(), cell.end());
            grass_cells_.erase(static_cast<std::int64_t>(cy) * 65536 + cx); // Kept on the GPU instead.
        }
    std::ranges::stable_sort(blades, {}, &Blade::rank);
    unsigned bucket = 1;
    const auto record_rank = [&] {
        rank_indices[bucket] = static_cast<unsigned>(indices.size());
        if (far_mesh)
            far_mesh->ranks[bucket] = static_cast<unsigned>(far_mesh->indices.size());
    };
    for (const auto& blade : blades) {
        for (; bucket <= 16 && blade.rank / 255.0f >= bucket / 16.0f; ++bucket)
            record_rank();
        const auto first = indices.size();
        const auto base = static_cast<unsigned>(vertices.size());
        emit_blade(blade, 1, true, vertices, indices);
        if (!far_mesh)
            continue;
        auto& distant = far_mesh->indices;
        if (blade.clutter)
            distant.insert(distant.end(), indices.begin() + first, indices.end());
        else // Each five-vertex blade in emit_blade starts with two roots and ends at the tip.
            for (auto v = base; v < vertices.size(); v += 5)
                distant.insert(distant.end(), {v, v + 1, v + 4});
    }
    for (; bucket <= 16; ++bucket)
        record_rank();
}
void TerrainView::grass(const Terrain& terrain, const Camera& camera, std::vector<Vertex>& vertices,
                        std::vector<std::uint32_t>& indices) {
    vertices.clear();
    indices.clear();
    if (!grass_ready())
        return;
    const float reach = tuning::grass_range;
    const float ex = camera.position.x, ez = camera.position.z;
    const float fx = std::sin(camera.yaw), fz = std::cos(camera.yaw);
    // Forget cells well out of reach, so the cache stays the size of the view.
    for (auto it = grass_cells_.begin(); it != grass_cells_.end();) {
        const float x = (static_cast<float>(it->first % 65536) + .5f) * 10 - ex,
                    z = (static_cast<float>(it->first / 65536) + .5f) * 10 - ez;
        it = x * x + z * z > reach * reach * 4 ? grass_cells_.erase(it) : std::next(it);
    }
    const int size = static_cast<int>(lod->size);
    const int x0 = std::max(0, static_cast<int>(std::floor((ex - reach) / 10))),
              x1 = std::min(size - 1, static_cast<int>(std::floor((ex + reach) / 10))),
              y0 = std::max(0, static_cast<int>(std::floor((ez - reach) / 10))),
              y1 = std::min(size - 1, static_cast<int>(std::floor((ez + reach) / 10)));
    for (int cy = y0; cy <= y1; ++cy)
        for (int cx = x0; cx <= x1; ++cx) {
            const float dx = (cx + .5f) * 10 - ex, dz = (cy + .5f) * 10 - ez;
            if (dx * dx + dz * dz > (reach + 8) * (reach + 8))
                continue;
            if (dx * fx + dz * fz < -10 && dx * dx + dz * dz > 400)
                continue; // Behind the camera.
            for (const auto& blade : grass_cell(terrain, cx, cy)) {
                const float bx = blade.x - ex, bz = blade.z - ez;
                const float t = std::sqrt(bx * bx + bz * bz) / reach;
                // Thinned past flora_thin_start of the reach, and shrinking away at the edge: each tuft shrinks to nothing as
                // its rank passes the thinning line, rather than popping.
                if (t >= 1)
                    continue;
                const float keep = grass_keep(t);
                const float thin = std::clamp((keep - blade.rank / 255.0f) * 8, 0.0f, 1.0f);
                if (thin <= 0)
                    continue;
                const float grow = std::min(1.0f, (1 - t) * 5) * thin;
                emit_blade(blade, grow, false, vertices, indices);
            }
        }
}
namespace {
// Periodic height fields. Each world combines these with its own colour, scale and coverage.
// R = relief height, GB = signed surface gradient, A = roughness. All channels filter linearly.
std::vector<std::uint32_t> ground_surface(unsigned kind) {
    const auto hash = [](unsigned x, unsigned y, unsigned seed) {
        unsigned h = x * 1597334677u ^ y * 3812015801u ^ seed * 2798796415u;
        h = (h ^ (h >> 16)) * 0x7feb352du;
        h = (h ^ (h >> 15)) * 0x846ca68bu;
        return static_cast<float>((h ^ (h >> 16)) & 65535) / 65535.f;
    };
    const auto smooth = [](float t) {
        t = std::clamp(t, 0.f, 1.f);
        return t * t * (3 - 2 * t);
    };
    std::vector<float> height(256 * 256), roughness(height.size());
    for (int y = 0; y < 256; ++y)
        for (int x = 0; x < 256; ++x) {
            const auto noise = [&](int period, unsigned seed) {
                const int u = x / period, v = y / period, mask = 256 / period - 1;
                const auto at = [&](int i, int j) { return hash(i & mask, j & mask, seed); };
                const float f = smooth(float(x % period) / period);
                return std::lerp(std::lerp(at(u, v), at(u + 1, v), f),
                                 std::lerp(at(u, v + 1), at(u + 1, v + 1), f),
                                 smooth(float(y % period) / period));
            };
            const float broad = noise(32, 1), tuft = noise(8, 2), grain = noise(2, 3);
            const int k = y * 256 + x;
            if (kind == 5) {
                height[k] = .34f + .16f * tuft + .08f * grain;
                roughness[k] = .8f;
                continue;
            }
            if (kind == 4) {
                // Broken, winding creases in a granular bed. A sum of noise bands keeps the
                // contours irregular without the repeated centres of a cellular height field.
                const float grit = hash(x, y, 31), flecks = noise(4, 32);
                const float bed = .32f * noise(16, 33) + .28f * tuft + .21f * flecks + .19f * grain;
                const float fracture = std::abs(.57f * noise(32, 34) + .26f * noise(8, 35) +
                                                .12f * flecks + .05f * grain - .5f);
                const float crack = smooth(1 - 17 * fracture) * smooth(2 * broad);
                height[k] = std::clamp(.53f + 1.18f * (bed - .5f) + .19f * (grit - .5f) - .31f * crack,
                                       0.f, 1.f);
                roughness[k] = .7f + .25f * grain;
                continue;
            }
            if (kind < 2) {
                // Skew the grain along a diagonal. Integer wrapping keeps opposite edges seamless.
                const float row = x + 2.f * y + 9 * noise(16, 15);
                const auto streak_at = [&](int j) {
                    return std::lerp(hash(x / 8, j & 63, 10), hash((x / 8 + 1) & 31, j & 63, 10),
                                     smooth(float(x % 8) / 8));
                };
                const int band = int(row / 4);
                const float streak = std::lerp(streak_at(band), streak_at(band + 1), smooth(row / 4 - band));
                if (kind == 0) {
                    // Irregular overlapping patches instead of a round mound at every cell centre.
                    const float cover = .48f * noise(16, 11) + .32f * tuft + .2f * noise(4, 12);
                    height[k] = .25f + .15f * broad + .21f * smooth((cover - .24f) * 2) +
                                .09f * streak + .07f * grain;
                    roughness[k] = .9f;
                } else {
                    height[k] = .30f + .12f * broad + .09f * tuft + .08f * streak + .07f * grain +
                                .035f * hash(x, y, 13);
                    roughness[k] = .92f;
                }
                continue;
            }
            const int count = kind == 2 ? 8 : 16;
            const float u = x * count / 256.f + .34f * broad + .08f * tuft;
            const float v = y * count / 256.f + .34f * noise(32, 4) + .08f * noise(8, 5);
            float first = 10, second = 10, tone = 0;
            for (int j = int(v) - 1; j <= int(v) + 1; ++j)
                for (int i = int(u) - 1; i <= int(u) + 1; ++i) {
                    const auto cell = [&](unsigned s) { return hash(i & (count - 1), j & (count - 1), s); };
                    const float dx = u - i - .1f - .8f * cell(6), dy = v - j - .1f - .8f * cell(7);
                    const float d = dx * dx + dy * dy;
                    if (d < first) {
                        second = first;
                        first = d;
                        tone = cell(8);
                    } else
                        second = std::min(second, d);
                }
            const float edge = std::sqrt(second) - std::sqrt(first);
            const float sand = .4f * broad + .35f * tuft + .25f * grain;
            if (kind == 2) {
                // Weathered rock. Interrupt the regular network of cracks with softer deposits.
                const float slab = .24f * sand + smooth(edge * 5) * (.32f + .25f * tone) + .13f * edge;
                height[k] = std::lerp(slab, .36f + .29f * sand, .64f * smooth((broad - .32f) * 2));
                roughness[k] = .8f - .3f * tone;
            } else {
                // Keep deep branching seams for the volcanic emission mask, with intermittent gaps.
                height[k] = .32f * sand + .42f * smooth(edge * 10) + .12f * tone +
                            .19f * smooth((noise(16, 14) - .52f) * 3);
                roughness[k] = .5f + .35f * tuft;
            }
        }
    if (kind == 5) {
        // Short tapered strokes in loose fans, with a darker edge that survives minification.
        for (unsigned fan = 0; fan < 610; ++fan) {
            const float x = 256 * hash(fan, 0, 40), y = 256 * hash(fan, 0, 41);
            const float direction = hash(fan, 0, 42) * 6.2831853f;
            for (unsigned blade = 0; blade < 5; ++blade) {
                const auto random = [&](unsigned seed) { return hash(fan, blade, seed); };
                const float angle = direction + (random(43) - .5f) * 2.8f;
                const float c = std::cos(angle), s = std::sin(angle), length = 3 + random(44) * 8;
                const float bend = 5 * (random(45) - .5f), width = .65f + random(46) * 1.15f;
                const float tone = .18f + random(47) * .32f;
                for (int j = -12; j <= 12; ++j)
                    for (int i = -12; i <= 12; ++i) {
                        const float u = (i * c + j * s) / length;
                        if (u < 0 || u >= 1)
                            continue;
                        const float v = (j * c - i * s + bend * u * u) / width;
                        const float stroke = smooth(4 * u * (1 - u) - std::abs(v) * .64f);
                        const int k = ((int(y) + j) & 255) * 256 + ((int(x) + i) & 255);
                        height[k] = std::lerp(height[k], .39f + tone + .13f * v, stroke);
                    }
            }
        }
    }
    if (kind == 1) {
        // Sparse pockets of gravel. Stamp rotated, chipped facets into the soil before differentiating
        // it, wrapping all footprints so even clusters crossing a texture edge have continuous normals.
        for (unsigned group = 0; group < 17; ++group) {
            const float cx = 256 * hash(group, 0, 20), cy = 256 * hash(group, 0, 21);
            const unsigned count = 2 + static_cast<unsigned>(5 * hash(group, 0, 22));
            for (unsigned chip = 0; chip < count; ++chip) {
                const auto random = [&](unsigned seed) { return hash(group, chip, seed); };
                const int x = int(cx + 34 * (random(23) - .5f)), y = int(cy + 22 * (random(24) - .5f));
                const float angle = 6.2831853f * random(25), c = std::cos(angle), s = std::sin(angle);
                const float length = 1.6f + 3.9f * random(26), width = length * (.4f + .42f * random(27));
                const float rise = .065f + .095f * random(28);
                for (int j = -7; j <= 7; ++j)
                    for (int i = -7; i <= 7; ++i) {
                        const float u = (i * c + j * s) / length, v = (j * c - i * s) / width;
                        const float rim = std::max({std::abs(u), std::abs(v), .84f * u + .66f * v,
                                                    -.72f * u - .87f * v, .53f * u - .74f * v});
                        const float facet = smooth((1 - rim) * 1.65f) * (1 - .25f * u);
                        const int k = ((y + j) & 255) * 256 + ((x + i) & 255);
                        height[k] = std::min(1.f, height[k] + rise * facet);
                        roughness[k] = std::min(roughness[k], .92f - .22f * facet);
                    }
            }
        }
    }
    std::vector<std::uint32_t> pixels(height.size());
    const auto pack = [](float f) { return static_cast<unsigned>(std::clamp(f, 0.f, 1.f) * 255 + .5f); };
    for (int y = 0; y < 256; ++y)
        for (int x = 0; x < 256; ++x) {
            const auto h = [&](int i, int j) { return height[(j & 255) * 256 + (i & 255)]; };
            const int k = y * 256 + x;
            pixels[k] = pack(height[k]) | pack(.5f + h(x - 1, y) - h(x + 1, y)) << 8 |
                        pack(.5f + h(x, y - 1) - h(x, y + 1)) << 16 | pack(roughness[k]) << 24;
        }
    return pixels;
}
} // namespace
std::vector<std::vector<std::uint32_t>> detail_mips(const TerrainMaterials& materials) {
    std::vector<std::vector<std::uint32_t>> levels;
    // Keep DT00..15 in the original slots for live classic/remastered switching.
    for (unsigned slot = 0; slot < materials.details.size() + 6; ++slot) {
        std::vector<std::uint32_t> level(256 * 256);
        if (slot >= materials.details.size())
            level = ground_surface(slot - static_cast<unsigned>(materials.details.size()));
        else if (const auto& detail = materials.details[slot]; !detail.empty()) {
            // 3d_d3d.dll 0x1800c8d0 (X1R5G5B5 bump maps): per texel, cross((sx, 0, dx / 255), (0, sy, dy /
            // 255)) with sx = sy = 1 / (255 x scale) over the next texel's index differences (zero past the
            // last column and row), normalized and packed at n x 15.5 + 16 per channel.
            const float step = 1.0f / (255.0f * materials.detail_bump_scale);
            for (unsigned y = 0; y < 256; ++y)
                for (unsigned x = 0; x < 256; ++x) {
                    const auto at = [&](unsigned u, unsigned v) {
                        return static_cast<int>(detail[v * 256 + u]);
                    };
                    const float dx = x < 255 ? (at(x + 1, y) - at(x, y)) * 0.0039215689f : 0,
                                dy = y < 255 ? (at(x, y + 1) - at(x, y)) * 0.0039215689f : 0;
                    float n[3]{-dx * step, -step * dy, step * step};
                    const float length = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                    std::uint32_t texel = static_cast<std::uint32_t>(at(x, y)) << 24;
                    for (unsigned c = 0; c < 3; ++c) {
                        const auto five = static_cast<unsigned>(n[c] / length * 15.5f + 16.0f);
                        texel |= (five * 255 + 15) / 31 << (8 * c);
                    }
                    level[y * 256 + x] = texel;
                }
        }
        for (unsigned size = 256;; size /= 2) {
            levels.push_back(level);
            if (size == 1)
                break;
            std::vector<std::uint32_t> next(size / 2 * (size / 2));
            for (unsigned y = 0; y < size / 2; ++y)
                for (unsigned x = 0; x < size / 2; ++x) {
                    const auto* row = &level[2 * y * size + 2 * x];
                    std::uint32_t texel = 0;
                    for (unsigned c = 0; c < 32; c += 8)
                        texel |= ((row[0] >> c & 255) + (row[1] >> c & 255) + (row[size] >> c & 255) +
                                  (row[size + 1] >> c & 255) + 2) /
                                     4
                                 << c;
                    next[y * (size / 2) + x] = texel;
                }
            level = std::move(next);
        }
    }
    return levels;
}
bool TerrainView::update(const Camera& camera, float half_width, float half_height, bool edges, bool procedural) {
    if (procedural_mesh_ != procedural) {
        procedural_mesh_ = procedural;
        composed_valid = false;
    }
    window_dirty.fill(false);
    if (!lod)
        return false;
    // sub_1603B500 per frame: the window update (sub_160465C0) advances the frame counter; when
    // ILANDVIEW::NewMeshNeeded 0x1603b680 asks, the windows are repositioned (update with -1, counting
    // again) and sub_16038BD0 rebuilds the mesh. Map coordinates: X/Y horizontal, Z u
    auto& s = land;
    const float sin_yaw = std::sin(camera.yaw), cos_yaw = std::cos(camera.yaw),
                sin_pitch = std::sin(camera.pitch), cos_pitch = std::cos(camera.pitch);
    const float at[3]{camera.position.x, camera.position.z, camera.position.y},
        forward[3]{sin_yaw * cos_pitch, cos_yaw * cos_pitch, sin_pitch},
        up[3]{-sin_yaw * sin_pitch, -cos_yaw * sin_pitch, cos_pitch};
    const auto dot = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    ++s.counter;
    bool rebuild = !s.built || !composed_valid;
    if (!rebuild && s.counter - s.last > 20) {
        // The ramped range is grown back once the decaying measure passes 0.5.
        const float r = s.range < range ? s.range / range : range / s.range;
        s.motion = (1 - r) * (s.motion - (1 - r) + 1);
        rebuild = s.motion > 0.5f;
    }
    if (!rebuild) {
        const float moved[3]{at[0] - s.eye[0], at[1] - s.eye[1], at[2] - s.eye[2]};
        rebuild = dot(moved, moved) >= 100 || dot(up, s.up) * dot(forward, s.forward) < 0.984f;
    }
    if (rebuild) {
        ++s.counter;
        // sub_16038BD0: a rebuild within 20 frames of the last one shrinks the range.
        const int frames = s.counter - s.last;
        s.range = range;
        if (frames < 20 && range <= detail_range) // The Remastered Look keeps its range while moving.
            s.range = static_cast<float>((std::sqrt(frames * 0.050000001) * 0.75 + 0.25) * s.range);
        s.last = s.counter;
        s.motion = 0;
        s.built = true;
        std::copy_n(at, 3, s.eye);
        std::copy_n(forward, 3, s.forward);
        std::copy_n(up, 3, s.up);
        const auto land = lod->classify({{cos_yaw, -sin_yaw, 0},
                                         {forward[0], forward[1], forward[2]},
                                         {up[0], up[1], up[2]},
                                         {at[0], at[1], at[2]},
                                         half_width,
                                         half_height},
                                        s.range);
        for (unsigned i = 0; i < 6; ++i) {
            const auto& w = land.windows[i];
            if (!procedural && (!composed_valid || recompose_[i] || w.x != composed[i].x || w.y != composed[i].y))
                compose_window(i, w);
            composed[i] = w;
        }
        recompose_.fill(false);
        composed_valid = true;
        const unsigned pitch = lod->size + 1;
        lod_faces.clear();
        for (const auto& t : land.triangles) {
            // Our mesh winds faces the other way round from the land view's.
            const std::array<std::uint32_t, 3> order{t.points[0], t.points[2], t.points[1]};
            unsigned cx = pitch, cy = pitch;
            for (const auto point : order) {
                cx = std::min(cx, point % pitch);
                cy = std::min(cy, point / pitch);
            }
            const auto cell = static_cast<std::size_t>(cy) * lod->size + cx;
            // New ground uses local coordinates around actual buildings. Only reuse the presence
            // of damage in adjacent cells, never the bitmap of a scar or the tile beneath it.
            Vec3 centre{};
            if (procedural && !clearings_.empty() && t.layer == TerrainLod::near_tiles) {
                float best = 35 * 35;
                for (const auto& c : clearings_) {
                    const float x = cx * 10.f + 5 - c.x, y = cy * 10.f + 5 - c.y;
                    if (x * x + y * y < best) {
                        centre = c;
                        best = x * x + y * y;
                    }
                }
            }
            for (const auto point : order) {
                auto v = lod_grid[point];
                if (procedural) {
                    // Near cells flag bit 13 and, when scarred, carry the scar layer and base tile for
                    // ground_marks; the shaders keep the marks and drop the tile art.
                    v.texture_layer = 0x80000007u;
                    if (t.layer == TerrainLod::near_tiles) {
                        v.texture_layer |= 0x2000u;
                        if (cell_tiles[cell] >= 256)
                            v.texture_layer |= (cell_tiles[cell] & 0x3ffu) << 3 |
                                               static_cast<std::uint32_t>(cell_bases[cell] & 0xffu) << 16;
                    }
                    v.uv = centre.z > 0 ? Vec2{v.position.x - centre.x, v.position.z - centre.y} : Vec2{64, 64};
                    const unsigned x = point % pitch, y = point / pitch;
                    unsigned damage = 0;
                    for (unsigned j = y ? y - 1 : 0; j <= y && j < lod->size; ++j)
                        for (unsigned i = x ? x - 1 : 0; i <= x && i < lod->size; ++i)
                            if (const auto layer = cell_tiles[j * lod->size + i]; layer >= 256)
                                damage += layer - 256u < scar_marks_.size() // The quadrant at this point.
                                              ? scar_marks_[layer - 256].quadrants[(i < x) + 2 * (j < y)]
                                              : 255u;
                    v.color = (v.color & 0xffffffu) | ((255 - std::min(damage, 1020u) * 60 / 255) << 24);
                } else if (t.layer == TerrainLod::near_tiles) {
                    // 0x1603a070: texels 0.5..63.5 of the cell's tile.
                    constexpr float lo = 0.0078125f, hi = 1 - lo;
                    v.uv = {point % pitch > cx ? hi : lo, point / pitch > cy ? hi : lo};
                    v.texture_layer = cell_tiles[cell] | static_cast<std::uint32_t>(cell_bases[cell]) << 16;
                } else
                    v.texture_layer = 0x80000000u | t.layer;
                lod_faces.push_back(v);
            }
        }
        if (edges)
            for (const auto& [first, second] : land.edges) {
                // sub_1603A3B0: a 50-unit skirt below each unshared edge whose outward horizontal normal
                // (cross(p0 - p1, up)) faces away from the eye, textured with EDGE at texels
                // 1/256..255/256.
                const auto& a = lod_grid[first].position;
                const auto& b = lod_grid[second].position;
                const float nx = a.z - b.z, nz = -(a.x - b.x);
                if (nx * (a.x - camera.position.x) + nz * (a.z - camera.position.z) <= 0)
                    continue;
                const float length = std::sqrt(nx * nx + nz * nz);
                constexpr float lo = 1.0f / 256, hi = 255.0f / 256;
                const auto corner = [&](const Vec3& q, float drop, Vec2 uv, std::uint32_t light) {
                    Vertex v;
                    v.position = {q.x, q.y - drop, q.z};
                    v.normal = {nx / length, 0, nz / length};
                    // 0x1603ac40's first lightmap pass includes batch 6 (EDGE).
                    // World XY is constant down the skirt, so both rows share the endpoint light.
                    v.color = light;
                    v.uv = procedural ? Vec2{64, 64} : uv;
                    v.texture_layer = 0x80000006u;
                    return v;
                };
                const auto ca = lod_grid[first].color, edge_b = lod_grid[second].color;
                const auto v0 = corner(a, 0, {lo, lo}, ca), v1 = corner(b, 0, {hi, lo}, edge_b),
                           v2 = corner(a, 50, {lo, hi}, ca), v3 = corner(b, 50, {hi, hi}, edge_b);
                lod_faces.insert(lod_faces.end(), {v0, v1, v2, v1, v3, v2});
            }
    }
    return rebuild;
}
std::vector<MaterialRange> group_model(const ModelAsset& model, Mesh& grouped) {
    if (model.mesh.indices.size() % 3 ||
        model.mesh.triangle_materials.size() != model.mesh.indices.size() / 3 ||
        model.textures.size() != model.mesh.materials.size())
        throw Error("Inconsistent model material arrays");
    grouped = model.mesh;
    grouped.indices.clear();
    std::vector<MaterialRange> result;
    for (std::size_t i = 0; i < model.mesh.materials.size(); ++i) {
        MaterialRange range{model.mesh.materials[i].flags, static_cast<unsigned>(grouped.indices.size()), 0};
        const auto& surface = model.mesh.materials[i];
        if (surface.roughness >= 0) {
            const auto unorm = [](float f) {
                return static_cast<std::uint32_t>(std::clamp(f, 0.0f, 1.0f) * 255.0f + 0.5f);
            };
            range.surface = 3u | (unorm(surface.roughness) << 8) | (unorm(surface.metallic) << 16);
        }
        for (std::size_t triangle = 0; triangle < model.mesh.triangle_materials.size(); ++triangle)
            if (model.mesh.triangle_materials[triangle] == i) {
                const auto start = model.mesh.indices.begin() + triangle * 3;
                grouped.indices.insert(grouped.indices.end(), start, start + 3);
            }
        range.count = static_cast<unsigned>(grouped.indices.size()) - range.first;
        result.push_back(range);
    }
    if (grouped.indices.size() != model.mesh.indices.size())
        throw Error("Invalid triangle material index");
    return result;
}
} // namespace renderer_shared
} // namespace sacrifice
