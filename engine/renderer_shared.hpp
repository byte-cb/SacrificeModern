#pragma once
#include "remaster_tuning.hpp"
#include "sacrifice/renderer.hpp"
#include <DirectXMath.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <unordered_map>
#include <utility>
namespace sacrifice::renderer_shared {
// A wrapped 256-square lattice. Green holds the next Z slice at the same XY,
// so one bilinear fetch and a lerp give a smooth 3D sample on either backend.
inline Image cloud_noise_image() {
    Image image{256, 256, {}};
    image.rgba.resize(256 * 256);
    std::uint32_t state = 0x7a319e57u;
    for (auto& pixel : image.rgba) {
        state = state * 1664525u + 1013904223u;
        pixel = state >> 24;
    }
    for (unsigned y = 0; y < 256; ++y)
        for (unsigned x = 0; x < 256; ++x) {
            const auto next = ((y + 113) & 255) * 256 + ((x + 37) & 255);
            image.rgba[y * 256 + x] |= (image.rgba[next] & 255u) << 8;
        }
    return image;
}

struct ParticleRange {
    const ParticleBatch* batch;
    unsigned first, count;
    float depth{};
    bool sorted{};
};
struct ParticleGeometry {
    std::vector<Vertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<ParticleRange> ranges;
};
ParticleGeometry expand_particles(std::span<const ParticleBatch> batches, const Camera& camera, Vec3 right,
                                  Vec3 up, Vec3 forward, float near_plane);
constexpr float detail_range = 88.0f;
// Remastered sun shadows. Casters are opaque or alpha-blended (alpha-tested in the shadow pass) materials
// that write depth; additive glows, overlays and depth-ignoring primitives cast none.
inline bool casts_shadow(std::uint32_t flags) {
    const auto mode = flags & 0x7f00;
    return (mode == 0 || mode == 0x1000) && !(flags & 0x06000000);
}
constexpr float shadow_depth = 1500; // Light-space depth reach either side of the focus.
enum class Biome : std::uint8_t { meadow, steppe, ash, blight, frost, ether };
inline Biome biome_for(FourCC id) {
    constexpr const char* worlds[]{"prsc", "JA_A", "PY_A", "char", "ST_A", "ethr"};
    for (unsigned i = 0; i < std::size(worlds); ++i)
        if (id == FourCC::from_text(worlds[i]))
            return static_cast<Biome>(i);
    return Biome::meadow;
}
// The remaster reuses the classic bump constant for the world style and relief strength.
inline DirectX::XMFLOAT4 ground_style(FourCC id) {
    return {static_cast<float>(biome_for(id)), tuning::bump_relief, 0, 2};
}
struct MeadowProfile {
    float start, full, density; // Noise thresholds and fraction of the full candidate budget.
    float height, width, lean, twist, wind;
    Vec3 base, tip;
};
inline const MeadowProfile& meadow_profile(Biome biome) {
    static constexpr MeadowProfile profiles[]{
        // Persephone: broad overlapping fans, pale spring tips.
        {.34f,.67f,1.f, 1.04f,1.14f,1.08f,.36f,1.f, {.32f,.53f,.21f},{.58f,.69f,.22f}},
        // James: long straw with narrow, wind-swept tips.
        {.40f,.74f,.32f, 1.27f,.78f,.79f,.18f,1.35f, {.60f,.39f,.13f},{.98f,.80f,.37f}},
        // Pyro: short, stiff carbon spikes in isolated patches.
        {.52f,.78f,.14f, .74f,1.06f,.46f,.10f,.18f, {.16f,.12f,.14f},{.42f,.22f,.13f}},
        // Charnel: hooked, twisted burgundy blades.
        {.39f,.72f,.28f, 1.13f,1.05f,1.28f,.78f,.67f, {.42f,.13f,.29f},{.84f,.30f,.47f}},
        // Stratos: low, tightly folded silver-blue fans.
        {.53f,.80f,.19f, .80f,.85f,.60f,.22f,.46f, {.28f,.47f,.66f},{.79f,.97f,1.f}},
        {.5f,1.f,0.f, 1,1,1,0,1, {},{}},
    };
    return profiles[static_cast<unsigned>(biome)];
}
// The sun's view: an orthographic square of 2 x shadow_range around a ground point ahead of the camera,
// snapped to whole shadow-map texels so the shadow edges do not crawl as the camera moves. `sun` points
// towards the sun (renderer space); `ground` is the terrain height under the camera.
inline DirectX::XMMATRIX sun_shadow_matrix(DirectX::XMFLOAT4 sun, const Camera& camera, float ground) {
    using namespace DirectX;
    const auto towards =
        XMVector3Normalize(XMVectorSet(sun.x, std::max(sun.y, tuning::shadow_min_elevation), sun.z, 0));
    const auto up = std::abs(XMVectorGetY(towards)) > .99f ? XMVectorSet(0, 0, 1, 0) : XMVectorSet(0, 1, 0, 0);
    const auto view = XMMatrixLookToLH(XMVectorZero(), XMVectorNegate(towards), up);
    const float range = tuning::shadow_range, ahead = range * .5f;
    const auto focus = XMVectorSet(camera.position.x + std::sin(camera.yaw) * ahead, ground,
                                   camera.position.z + std::cos(camera.yaw) * ahead, 1);
    XMFLOAT3 f{};
    XMStoreFloat3(&f, XMVector3TransformCoord(focus, view));
    const float texel = 2 * range / tuning::shadow_map_size;
    f.x = std::floor(f.x / texel) * texel;
    f.y = std::floor(f.y / texel) * texel;
    return view * XMMatrixOrthographicOffCenterLH(f.x - range, f.x + range, f.y - range, f.y + range,
                                                  f.z - shadow_depth, f.z + shadow_depth);
}
// The shaders' shadow vector: enabled, sampling spread (texture units), depth bias, model strength.
inline DirectX::XMFLOAT4 shadow_constants() {
    return {1, tuning::shadow_softness / tuning::shadow_map_size, tuning::shadow_bias / (2 * shadow_depth),
            tuning::shadow_strength};
}
// Remastered plant wind: time in seconds (match ticks, so it stops with the game), strength (calm wind plus
// the storm) and a fixed direction in renderer X/Z.
inline DirectX::XMFLOAT4 wind_constants(const WeatherLook& weather) {
    const float seconds = weather.tick == UINT64_MAX ? 0.0f : static_cast<float>(weather.tick % 216000) / 60.0f;
    return {seconds, tuning::wind_strength + tuning::wind_storm * weather.storm, .8f, .6f};
}
// Remastered soft particles: blended camera-facing sprites fade where they meet the surface behind them.
// Opaque, depth-ignoring, ground-aligned (generator-aligned) and mesh primitives (rain, splashes, rings)
// keep their hard edges.
inline bool soft_particles(const ParticleBatch& batch, std::uint32_t flags) {
    if ((flags & 0x7f00) == 0 || (flags & 0x04000000) || batch.crisp || !batch.mesh.vertices.empty())
        return false;
    for (const auto& quad : batch.quads)
        if (quad.generator_aligned)
            return false;
    return true;
}
// Remastered Look fog constants: enabled, sky layer (0), and the mist floor and falloff as fractions of the
// map's height range (remaster_tuning.hpp).
struct RemasterFog {
    float enabled, sky, floor, falloff;
};
inline RemasterFog remaster_constants(const Terrain* terrain) {
    if (!terrain || !(terrain->maximum > terrain->minimum))
        return {1, 0, 0, 40};
    const float span = terrain->maximum - terrain->minimum;
    const float falloff = span * tuning::mist_falloff;
    return {1, 0, terrain->minimum + span * tuning::mist_floor, falloff > 10 ? falloff : 10.0f};
}
// Effect materials keep the native word. No spell uses blend mode 0x800 (their 436281352 and 302063624 are
// 0x1a012008 and 0x12012008, additive), and it has no equivalent here: D3D11 would draw it opaque and WebGPU
// rejects it, so an effect that asked for it would draw additively. The native decoder (3d_d3d:0x1800a500) makes 0x800 a multiply (ZERO,
// SRCCOLOR) with texture-only colour, but its textures (rift, rif3) are opaque and mostly black, so a literal
// multiply draws dark squares; additive was kept deliberately (2026-11-11).
constexpr std::uint32_t effect_flags(std::uint32_t flags) {
    return (flags & 0x7f00) == 0x800 ? (flags & ~0x7f00u) | 0x2000 : flags;
}
struct MaterialRange {
    std::uint32_t flags{};
    unsigned first{}, count{};
    // Scene.material.y is 0 for land, 1 for legacy models, or 3 plus two UNORM8 factors.
    std::uint32_t surface{1};
};
std::vector<MaterialRange> group_model(const ModelAsset& model, Mesh& grouped);
// The original detail slots are used exclusively by classic terrain.
inline std::array<std::uint32_t, 256> terrain_slots(const TerrainMaterials& materials) {
    std::array<std::uint32_t, 256> slots{};
    std::ranges::copy(materials.tile_details, slots.begin());
    return slots;
}
std::vector<std::vector<std::uint32_t>> detail_mips(const TerrainMaterials& materials);
// Backends upload changed window_pixels and lod_faces after update().
// A glow's colour for the light buffers: its colour times its intensity. The Remastered Look keeps the hue
// but caps the strongest channel at tuning::point_light_peak, so a fierce glow tints instead of bleaching.
inline Vec3 point_colour(const PointLight& light, bool remastered) {
    Vec3 c{light.color.x * light.intensity, light.color.y * light.intensity, light.color.z * light.intensity};
    const float peak = std::max({c.x, c.y, c.z});
    if (remastered && peak > tuning::point_light_peak) {
        const float k = tuning::point_light_peak / peak;
        c = {c.x * k, c.y * k, c.z * k};
    }
    return c;
}
struct TerrainView {
    // Land view LOD (TerrainLod): per-layer tile mips 32..1 texels for composing the texture windows, the
    // per-cell tile layer, the six composites, and the per-cell draw layer.
    std::vector<std::array<std::vector<std::uint32_t>, 6>> tile_mips;
    std::optional<TerrainLod> lod;
    std::vector<std::uint16_t> cell_tiles;
    std::array<TerrainLod::Window, 6> composed{};
    bool composed_valid{};
    // Remastered Look: full-detail range (detail_range in the original), held steady while the camera moves.
    float range{detail_range};
    // Land view mesh: per grid point attributes (size + 1 across), base tiles for the detail pass, and the
    // per-frame face vertices.
    std::vector<Vertex> lod_grid;
    std::vector<std::uint8_t> cell_bases;
    std::vector<Vertex> lod_faces;
    // ILANDVIEW rebuild state (constructor 0x16043250): frame counter (view+88), last build (+28, -20 so the
    // first build gets the full range), the decaying range measure (+32), the ramped range (+36), and the
    // camera saved at the last build (+40).
    struct LandState {
        int counter{}, last{-20};
        float motion{1e6f}, range{64};
        bool built{};
        float eye[3]{}, forward[3]{}, up[3]{};
    } land;
    std::array<std::vector<std::uint32_t>, 6> window_pixels;
    std::array<bool, 6> window_dirty{};
    FourCC ground_tileset{};
    void reset(const Terrain& terrain);
    // Copies the tile layers' mips. `full` rebuilds every layer and drops all cached grass and windows (a new
    // tile set); otherwise only the scar layers (256 and up) whose mips changed are copied, and only the
    // cells whose layer changed, or whose scar layer was redrawn, lose their grass and window texels.
    // Returns the layers it rewrote, for the backend's texture array.
    std::vector<std::size_t> update_tiles(const TerrainMaterials& materials, const Terrain& terrain,
                                          bool full = true);
    // After the match edits the land (heights, holes, tiles; Match::terrain_revision): re-reads it and redoes
    // only what changed points touch (the LOD, those grid vertices, nearby grass cells, the land faces).
    // False when there is no LOD or the map size changed; reset() is needed then.
    bool refresh(const Terrain& terrain);
    // Static grass chunk keys (cy * 65536 + cx) whose cells changed; backends caching chunks drop these.
    std::vector<std::int64_t> take_dirty_grass_chunks() { return std::exchange(dirty_grass_chunks_, {}); }
    // Remastered grass layer (drawing only): blades on grassy ground within tuning::grass_range of the camera,
    // as triangles (foliage vertices with the ground's baked light). Empty without a land view.
    void grass(const Terrain& terrain, const Camera& camera, std::vector<Vertex>& vertices,
               std::vector<std::uint32_t>& indices);
    // Static grass: one chunk of grass_chunk_cells x grass_chunk_cells map cells, every tuft and
    // clutter item at full size. Each vertex carries its root in `normal` and its thinning rank (0..1) in
    // uv.x, and the vertex shader thins and shrinks it with distance as grass() does on the CPU.
    // Tufts are sorted by rank, and `rank_indices[k]` counts the indices of those ranked below k / 16, so a
    // far chunk draws only the prefix that can still show (grass_keep).
    static constexpr int grass_chunk_cells = 4;
    // Distant blades share the near vertices but omit the bend. Clutter keeps its full silhouette.
    struct FarGrass {
        std::vector<std::uint32_t> indices;
        std::array<unsigned, 17> ranks{};
    };
    void grass_chunk(const Terrain& terrain, int chunk_x, int chunk_y, std::vector<Vertex>& vertices,
                     std::vector<std::uint32_t>& indices, std::array<unsigned, 17>& rank_indices, FarGrass* far_mesh = nullptr);
    // The thinning line at a distance (a fraction of the grass reach): tufts ranked below it show. The same
    // curve as the plants' (flora_thin_start, flora_far_keep); grass_vertex matches it.
    static float grass_keep(float t) {
        const float start = tuning::flora_thin_start;
        return t < start ? 1.1f : 1.1f - (t - start) / (1 - start) * (1.1f - tuning::flora_far_keep);
    }
    // Static grass follows height-only land edits (a Volcano's mound, dents) on the GPU instead of
    // being rebuilt: grass_lift holds, per grid point (size + 1 across), how far the ground has risen since the
    // grass layer was placed (reset()). Tufts are placed at the ground minus the lift there, and the grass
    // vertex shader adds the current lift back. Changes to baked light or tiles still rebuild the grass.
    bool grass_follows_land{};
    std::vector<float> grass_lift;
    float grass_lift_low{}, grass_lift_high{}; // Range of grass_lift, 0 included, to widen culling boxes.
    std::array<int, 4> grass_lift_dirty{0, 0, -1, -1}; // Grid rectangle [x0, x1] x [y0, y1] to upload.
    float lift_at(float x, float y) const; // Bilinear grass_lift at map point (x, y), as the shader reads it.
    bool grass_ready() const { return lod && !lod_grid.empty() && !cell_tiles.empty() && tuning::grass_density > 0; }
    int grass_size() const { return lod ? static_cast<int>(lod->size) : 0; } // Map cells across.
    // Bumped whenever cached grass is invalid (terrain, tiles or clearings changed).
    unsigned grass_generation() const { return grass_generation_; }
    // Map X, Y and radius kept bare of grass and clutter (MapScene::clearings); kept across terrain resets.
    // The scene is re-sent every frame, so only a real change drops the cached grass.
    void set_clearings(std::vector<Vec3> clearings) {
        if (std::ranges::equal(clearings, clearings_, [](Vec3 a, Vec3 b) {
                return a.x == b.x && a.y == b.y && a.z == b.z;
            }))
            return;
        clearings_ = std::move(clearings);
        land.built = false;
        grass_cells_.clear();
        ++grass_generation_;
    }
    bool update(const Camera& camera, float half_width, float half_height, bool edges, bool procedural = false);

  private:
    void compose_window(unsigned slot, const TerrainLod::Window& window);
    struct Blade {
        float x, y, z, height, width, angle, lean_x, lean_z;
        std::uint32_t root, tip;
        std::uint8_t hash, rank;
        std::uint8_t clutter; // 0: a grass tuft; else 1 + the clutter model (flora.hpp), `height` its scale.
        Biome biome;
    };
    std::unordered_map<std::int64_t, std::vector<Blade>> grass_cells_; // Per map cell, built on demand.
    bool procedural_mesh_{};
    std::vector<Vec3> clearings_;
    float clearing(float x, float y) const; // 0 inside a clearing, rising to 1 just outside.
    unsigned grass_generation_{};
    std::vector<std::int64_t> dirty_grass_chunks_;
    std::array<bool, 6> recompose_{};                  // Windows to compose again at the next rebuild.
    std::vector<std::vector<std::uint32_t>> scar_top_; // Scar layers' full-size mip, to spot redrawn scars.
    std::vector<Terrain::ScarMarks> scar_marks_;       // Terrain::scar_marks when the tiles were last read.
    std::vector<float> grass_base_; // Grid point heights the grass layer was placed on (reset()).
    std::vector<std::uint16_t> land_heights_;          // Terrain heights and light the view was built from.
    std::vector<std::uint32_t> land_light_;
    // Drops the grass of map cells [x0, x1] x [y0, y1] and rebuilds the faces over them; `layers` (their
    // tiles changed) also composes the texture windows over them again.
    void invalidate_cells(int x0, int y0, int x1, int y1, bool layers);
    // Re-reads cell layers from `terrain`; `redrawn` marks scar layers whose texels changed. Returns the
    // changed cells' bounds (x0, y0, x1, y1), x1 < x0 when none changed.
    std::array<int, 4> refresh_cells(const Terrain& terrain, const std::vector<bool>& redrawn);
    const std::vector<Blade>& grass_cell(const Terrain& terrain, int cx, int cy);

    // One tuft or clutter item scaled by `grow`; `encode` stores the root and rank for the shader.
    static void emit_blade(const Blade& blade, float grow, bool encode, std::vector<Vertex>& vertices,
                           std::vector<std::uint32_t>& indices);
};
} // namespace sacrifice::renderer_shared
