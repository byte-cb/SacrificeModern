#pragma once
#include "sacrifice/player.hpp"
#include "sacrifice/renderer.hpp"
#include "sacrifice/world_snapshot.hpp"
#include "webgpu_context.hpp"

namespace sacrifice {
class SceneMatch;
struct SkirmishSlot;
struct Character;
// The browser's scene renderer: the same looks, geometry and passes as the D3D11 one (renderer.cpp).
class WebSceneRenderer {
  public:
    explicit WebSceneRenderer(WebGpuContext& gpu);
    ~WebSceneRenderer();
    void load(const ResourceCatalog& catalog, const Archive& map, std::span<const SkirmishSlot> slots = {},
              bool campaign = false, std::optional<std::uint32_t> seed = {}, const Character* character = nullptr);
    void advance(float seconds, bool single_step = false);
    void options(const GameOptions& options, float fps);
    void reload_replacements(); // After the catalog's replacement model switches changed.
    SceneMatch* simulation();
    void prepare(const Camera& camera, unsigned width, unsigned height);
    void render(WGPUCommandEncoder encoder, WGPUTextureView target);
    const Terrain& terrain() const;
    const TerrainMaterials& materials() const;
    // What a saved game keeps of this view's land. After restoring into it, `land_replaced` uploads it all.
    WorldSnapshot::Host snapshot_host(PlayerControl* player);
    void land_replaced();
    void order_markers(std::span<const PlayerControl::Marker> markers);
    // The remastered title screen (Renderer::draw_backdrop), which needs no map: begin, draw, then render.
    void begin_backdrop(unsigned width, unsigned height, std::array<float, 3> clear);
    void draw_backdrop(const BackdropDraw& draw); // `texture` is a WGPUTextureView that outlives the renderer.
    void render_backdrop(WGPUCommandEncoder encoder, WGPUTextureView target);
    std::shared_ptr<WebGpuContext::Texture> upload_mipmapped(const Image& image);
    // Draws the unit HUDs this player sees (unit_hud_batches) in the next prepared frame.
    void unit_huds(const PlayerControl& player);
    // Averages since the last reset. CPU times and counts only: WebGPU's timestamp queries are optional.
    RenderTimings timings(bool reset);
    Camera initial_camera() const;
    std::size_t model_count() const;
    std::size_t triangle_count() const;
    std::size_t unresolved_count() const;
    std::size_t particle_count() const;
    std::size_t animated_count() const;
    std::uint32_t ticks() const;
    bool paused{}, effects{true};
    bool models{true}, widgets{true}, environment{true};
    bool christmas{}; // ?christmas: the decorations show whatever the option says.
    int terrain_detail{2}; // 0 off, 1 detail textures, 2 bump detail maps.

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace sacrifice
