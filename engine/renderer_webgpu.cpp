#include "renderer_webgpu.hpp"
#include "post_process.hpp"
#include "renderer_shared.hpp"
#include "sky_profile.hpp"
#include "sacrifice/festive.hpp"
#include "sacrifice/procedural_sky.hpp"
#include "sacrifice/gameplay_hud.hpp"
#include "sacrifice/gameplay_input.hpp"
#include "sacrifice/media.hpp"
#include "sacrifice/player_visuals.hpp"
#include "sacrifice/presentation_audio.hpp"
#include "sacrifice/soul_actor.hpp"
#include "sacrifice/scene_effects.hpp"
#include "sacrifice/scene_match.hpp"
#include "sacrifice/scene_updates.hpp"
#include "sacrifice/skinned_replacement.hpp"
#include "sacrifice/spell_actor.hpp"
#include "sacrifice/widgets.hpp"
#include "sacrifice/wizard_control.hpp"
#include "scene_shader.hpp"
#include <DirectXMath.h>
#include <algorithm>
#include <bit>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <unordered_map>
#include <utility>

namespace sacrifice {
namespace {
using namespace DirectX;
template <class T, void (*Release)(T)> struct Handle {
    T value{};
    Handle() = default;
    Handle(T v) : value(v) {}
    ~Handle() {
        if (value)
            Release(value);
    }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, nullptr)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (value)
            Release(value);
        value = std::exchange(other.value, nullptr);
        return *this;
    }
    operator T() const {
        return value;
    }
};
using Buffer = Handle<WGPUBuffer, wgpuBufferRelease>;
using Group = Handle<WGPUBindGroup, wgpuBindGroupRelease>;
using Layout = Handle<WGPUBindGroupLayout, wgpuBindGroupLayoutRelease>;
using Pipeline = Handle<WGPURenderPipeline, wgpuRenderPipelineRelease>;
using Sampler = Handle<WGPUSampler, wgpuSamplerRelease>;
using Texture = std::shared_ptr<WebGpuContext::Texture>;
struct Constants {
    XMFLOAT4X4 view_projection, world;
    XMFLOAT4 options{};
    XMUINT4 material{};
    XMFLOAT4 eye{}, fog{}, fog_color{}, ambient{}, sun_direction{}, sun_color{}, view_dir{};
    XMFLOAT4 bump{}, detail_light{}, windows[6]{}, model_reveal{};
    XMUINT4 point_options{};
    XMFLOAT4 remaster{}; // Remastered Look: enabled, sky layer, mist floor height and falloff.
    XMFLOAT4 weather{};  // Remastered weather: ground wetness, settled snow, storm, lightning flash.
    XMFLOAT4X4 shadow_matrix{}; // Remastered sun shadows: world to shadow map.
    XMFLOAT4 shadow{};          // Enabled, sampling spread, depth bias, model strength.
    XMFLOAT4 wind{};            // Remastered plant wind: time (s), strength, direction X/Z.
    XMFLOAT4 grass{};           // Terrain: start, full, density, 0. Grass draw: camera X/Z, reach, 1.
    XMFLOAT4 contact{};         // Wizard X, height, Z and inverse radius squared (zero disables).
    XMFLOAT4 air{};             // Snowfall now, the weather batch drawn (ParticleBatch::Weather), ash, embers.
};
static_assert(sizeof(Constants) == 608 && offsetof(Constants, windows) == 304);
static_assert(sizeof(FloraInstance) == 32 && offsetof(FloraInstance, colour) == 24);
static_assert(sizeof(Vertex) == 40 && offsetof(Vertex, texture_layer) == 36);
constexpr std::size_t constant_stride = 768; // WebGPU dynamic uniform offsets are multiples of 256.
XMFLOAT4 unpack_color(std::uint32_t color) {
    return {float(color >> 16 & 255) / 255, float(color >> 8 & 255) / 255, float(color & 255) / 255, 1};
}
XMFLOAT4X4 identity() {
    XMFLOAT4X4 result;
    XMStoreFloat4x4(&result, XMMatrixIdentity());
    return result;
}
// Adds the milliseconds of its scope to a running total (RenderTimings).
struct CpuTimer {
    double& total;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    explicit CpuTimer(double& sum) : total(sum) {}
    ~CpuTimer() { total += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count(); }
};
} // namespace
struct WebSceneRenderer::Impl {
    WebGpuContext& gpu;
    Terrain terrain;
    MapScene scene;
    TerrainMaterials materials;
    const ResourceCatalog* catalog{};
    CrtRandom random;
    std::unique_ptr<SceneMatch> simulation;
    SkyState sky_state;
    SkyTextures sky_textures;
    std::array<std::unique_ptr<VideoClip>, 5> sky_videos;
    std::array<double, 5> sky_video_time{};
    std::uint64_t sky_uploaded{UINT64_MAX};
    std::size_t applied_tiles{}, animated{};
    std::uint64_t land_revision{};
    bool land_replaced{};
    std::map<FourCC, std::optional<Scar>> scars;
    struct EffectImage {
        TextureHeader header;
        Texture texture;
        Group group;
    };
    std::map<FourCC, EffectImage> effect_images;
    std::vector<ParticleBatch> effect_batches;
    std::vector<PlayerControl::Marker> order_markers;
    std::vector<PointLight> lights;
    renderer_shared::TerrainView land;
    Layout frame_layout, material_layout;
    Handle<WGPUPipelineLayout, wgpuPipelineLayoutRelease> pipeline_layout;
    Handle<WGPUShaderModule, wgpuShaderModuleRelease> shader;
    Sampler clamp, wrap, ground_wrap; // The remastered ground always filters at its best.
    Buffer uniform, slots, land_vertices, fallback_indices;
    // Remastered static grass (TerrainView::grass_chunk): chunks built once near the camera, kept while in reach.
    struct GrassChunk {
        Buffer vertices, indices;
        unsigned index_count{}, far_count{};
        bool compact{};                                      // 16-bit indices.
        std::array<unsigned, 17> rank_indices{}, far_ranks{}; // TerrainView::grass_chunk.
        float low{}, high{};                                 // Height range of its vertices, for culling.
    };
    std::unordered_map<std::int64_t, GrassChunk> grass_chunks;
    unsigned grass_chunk_generation{~0u};
    std::vector<Vertex> grass_vertex_data;
    std::vector<std::uint32_t> grass_index_data;
    renderer_shared::TerrainView::FarGrass distant_grass;
    std::vector<std::uint16_t> compact_indices;
    Texture land_lift; // TerrainView::grass_lift, for the grass vertex shader.
    unsigned lift_pitch{};
    Buffer point_buffer, effect_vertices, effect_indices;
    std::size_t point_capacity{}, effect_vertex_capacity{}, effect_index_capacity{}, particle_count{};
    struct PointSource {
        XMFLOAT4 position_range, color, land_position_range, land_color;
    };
    std::vector<PointSource> points;
    bool frame_dirty{};
    unsigned fallback_count{};
    Group frame_group, land_group;
    // Remastered sun shadows: the map, a stand-in bound in its place while the map is drawn, the comparison
    // sampler and the frame group that holds the stand-in. `shadows` is set per frame by prepare.
    Texture shadow_map, shadow_stand_in;
    Sampler shadow_sampler;
    Group shadow_frame_group;
    bool shadows{};
    Texture tiles, details, windows, edge, white, depth, cloud_noise;
    std::size_t uniform_capacity{}, land_capacity{};
    unsigned width{}, height{};
    bool has_edge{};
    int texture_filter{1};
    RenderDetail detail;
    RenderDetailControl detail_control;
    // 0x47fbb0 view shake, fed from the match's requests at the last drawn eye (port option 'shak').
    CameraShake shake;
    CrtRandom shake_random;
    bool shake_enabled{true};
    Vec3 shake_eye;
    // Remastered look (post_process.hpp): the half-float scene target, its bloom chain and the passes.
    bool remastered{};
    WeatherLook weather;
    Texture hdr;
    std::vector<Texture> bloom;
    std::vector<std::pair<unsigned, unsigned>> bloom_size;
    Handle<WGPUShaderModule, wgpuShaderModuleRelease> post_shader;
    Layout post_layout;
    Handle<WGPUPipelineLayout, wgpuPipelineLayoutRelease> post_pipeline_layout;
    Pipeline post_down, post_up, post_ao, post_composite;
    Texture ao;
    float view_tan[2]{1, 1}; // The last frame's horizontal and vertical half-angle tangents.
    Sampler post_sampler;
    Buffer post_uniform;
    std::vector<Group> post_groups; // First downsample, downsamples, upsamples, composite.
    static constexpr std::size_t post_stride = 256;
    Texture color_target(unsigned w, unsigned h) {
        auto descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
        descriptor.usage = WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding;
        descriptor.size = {w, h, 1};
        descriptor.format = WGPUTextureFormat_RGBA16Float;
        auto result = std::make_shared<WebGpuContext::Texture>();
        result->texture = wgpuDeviceCreateTexture(gpu.device(), &descriptor);
        result->view = wgpuTextureCreateView(result->texture, nullptr);
        return result;
    }
    Pipeline post_pipeline(const char* entry, WGPUTextureFormat format, bool additive) {
        auto blend = WGPU_BLEND_STATE_INIT;
        blend.color.srcFactor = blend.color.dstFactor = WGPUBlendFactor_One;
        blend.alpha.srcFactor = blend.alpha.dstFactor = WGPUBlendFactor_One;
        auto color = WGPU_COLOR_TARGET_STATE_INIT;
        color.format = format;
        color.blend = additive ? &blend : nullptr;
        auto fragment = WGPU_FRAGMENT_STATE_INIT;
        fragment.module = post_shader;
        fragment.entryPoint = {entry, std::strlen(entry)};
        fragment.targetCount = 1;
        fragment.targets = &color;
        auto descriptor = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
        descriptor.layout = post_pipeline_layout;
        descriptor.vertex.module = post_shader;
        descriptor.vertex.entryPoint = {"vs_post", 7};
        descriptor.primitive.topology = WGPUPrimitiveTopology_TriangleList;
        descriptor.fragment = &fragment;
        return Pipeline(wgpuDeviceCreateRenderPipeline(gpu.device(), &descriptor));
    }
    void create_post() {
        auto source = WGPU_SHADER_SOURCE_WGSL_INIT;
        static const auto code = tuning::shader_constants(true) + post::wgsl; // remaster_tuning.hpp values.
        source.code = {code.data(), code.size()};
        auto module = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
        module.nextInChain = &source.chain;
        post_shader = wgpuDeviceCreateShaderModule(gpu.device(), &module);
        WGPUBindGroupLayoutEntry entries[6]{};
        for (unsigned i = 0; i < 6; ++i) {
            entries[i].binding = i;
            entries[i].visibility = WGPUShaderStage_Fragment;
        }
        entries[0].buffer.type = WGPUBufferBindingType_Uniform;
        entries[0].buffer.minBindingSize = sizeof(post::Constants);
        entries[1].sampler.type = WGPUSamplerBindingType_Filtering;
        for (unsigned i = 2; i < 6; ++i) {
            entries[i].texture.sampleType = i == 4 ? WGPUTextureSampleType_Depth : WGPUTextureSampleType_Float;
            entries[i].texture.viewDimension = WGPUTextureViewDimension_2D;
        }
        auto layout = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
        layout.entryCount = 6;
        layout.entries = entries;
        post_layout = wgpuDeviceCreateBindGroupLayout(gpu.device(), &layout);
        const WGPUBindGroupLayout layouts[]{post_layout};
        auto pipeline = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
        pipeline.bindGroupLayoutCount = 1;
        pipeline.bindGroupLayouts = layouts;
        post_pipeline_layout = wgpuDeviceCreatePipelineLayout(gpu.device(), &pipeline);
        post_down = post_pipeline("ps_down", WGPUTextureFormat_RGBA16Float, false);
        post_up = post_pipeline("ps_up", WGPUTextureFormat_RGBA16Float, true);
        post_ao = post_pipeline("ps_ao", WGPUTextureFormat_RGBA16Float, false);
        post_composite = post_pipeline("ps_composite", gpu.format(), false);
        auto sampler = WGPU_SAMPLER_DESCRIPTOR_INIT;
        sampler.magFilter = sampler.minFilter = WGPUFilterMode_Linear;
        sampler.addressModeU = sampler.addressModeV = sampler.addressModeW = WGPUAddressMode_ClampToEdge;
        post_sampler = wgpuDeviceCreateSampler(gpu.device(), &sampler);
    }
    // Size-dependent targets and the per-pass bind groups (rebuilt on resize).
    void resize_post(unsigned w, unsigned h) {
        hdr = color_target(w, h);
        ao = color_target(w, h);
        const auto levels = post::bloom_levels(w, h);
        bloom.clear();
        bloom_size.clear();
        for (unsigned i = 0; i < levels; ++i) {
            bloom_size.emplace_back(post::level_size(w, i), post::level_size(h, i));
            bloom.push_back(color_target(bloom_size.back().first, bloom_size.back().second));
        }
        const std::size_t passes = levels ? 2 * levels + 1 : 0;
        post_uniform = buffer(std::max<std::size_t>(passes, 1) * post_stride, WGPUBufferUsage_Uniform);
        post_groups.clear();
        const auto group = [&](std::size_t pass, WGPUTextureView a, WGPUTextureView b,
                               WGPUTextureView occluded = nullptr) {
            WGPUBindGroupEntry entries[6]{};
            for (unsigned i = 0; i < 6; ++i)
                entries[i].binding = i;
            entries[0].buffer = post_uniform;
            entries[0].offset = pass * post_stride;
            entries[0].size = sizeof(post::Constants);
            entries[1].sampler = post_sampler;
            entries[2].textureView = a;
            entries[3].textureView = b;
            entries[4].textureView = depth->view;
            entries[5].textureView = occluded ? occluded : white->view;
            auto descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
            descriptor.layout = post_layout;
            descriptor.entryCount = 6;
            descriptor.entries = entries;
            post_groups.emplace_back(wgpuDeviceCreateBindGroup(gpu.device(), &descriptor));
        };
        if (!levels)
            return;
        group(0, hdr->view, white->view);
        for (unsigned i = 1; i < levels; ++i)
            group(i, bloom[i - 1]->view, white->view);
        for (unsigned i = levels - 1; i > 0; --i)
            group(post_groups.size(), bloom[i]->view, white->view);
        group(post_groups.size(), white->view, white->view);
        group(post_groups.size(), hdr->view, bloom[0]->view, ao->view);
    }
    void write_post(const Environment* environment) {
        const auto levels = static_cast<unsigned>(bloom.size());
        if (!levels)
            return;
        std::vector<std::byte> data((2 * levels + 1) * post_stride);
        std::size_t pass = 0;
        const auto put = [&](const post::Constants& c) {
            std::memcpy(data.data() + pass++ * post_stride, &c, sizeof(c));
        };
        put(post::downsample(width, height, true));
        for (unsigned i = 1; i < levels; ++i)
            put(post::downsample(bloom_size[i - 1].first, bloom_size[i - 1].second, false));
        for (unsigned i = levels - 1; i > 0; --i)
            put(post::upsample(bloom_size[i].first, bloom_size[i].second));
        put(post::occlusion(width, height, view_tan[0], view_tan[1]));
        put(post::look(environment, levels, width, height, weather));
        wgpuQueueWriteBuffer(gpu.queue(), post_uniform, 0, data.data(), data.size());
    }
    // The window-sized depth and post targets.
    void resize(unsigned w, unsigned h) {
        if (width == w && height == h)
            return;
        width = w;
        height = h;
        auto descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
        // Readable by the remaster passes, and copied for the soft particles.
        descriptor.usage =
            WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopySrc;
        descriptor.size = {w, h, 1};
        descriptor.format = WGPUTextureFormat_Depth32Float;
        depth = std::make_shared<WebGpuContext::Texture>();
        depth->texture = wgpuDeviceCreateTexture(gpu.device(), &descriptor);
        depth->view = wgpuTextureCreateView(depth->texture, nullptr);
        descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
        depth_copy = std::make_shared<WebGpuContext::Texture>();
        depth_copy->texture = wgpuDeviceCreateTexture(gpu.device(), &descriptor);
        depth_copy->view = wgpuTextureCreateView(depth_copy->texture, nullptr);
        frame_dirty = true; // The frame group holds the depth copy.
        resize_post(w, h);
    }
    // Bloom down the chain, back up additively, then the composite onto the canvas.
    void post_chain(WGPUCommandEncoder encoder, WGPUTextureView target) {
        const auto post_pass = [&](WGPUTextureView out, WGPURenderPipeline pipeline, std::size_t group, bool load) {
            auto attachment = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
            attachment.view = out;
            attachment.loadOp = load ? WGPULoadOp_Load : WGPULoadOp_Clear;
            attachment.storeOp = WGPUStoreOp_Store;
            attachment.clearValue = {0, 0, 0, 1};
            auto post_descriptor = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
            post_descriptor.colorAttachmentCount = 1;
            post_descriptor.colorAttachments = &attachment;
            const auto encoder_pass = wgpuCommandEncoderBeginRenderPass(encoder, &post_descriptor);
            wgpuRenderPassEncoderSetPipeline(encoder_pass, pipeline);
            wgpuRenderPassEncoderSetBindGroup(encoder_pass, 0, post_groups[group], 0, nullptr);
            wgpuRenderPassEncoderDraw(encoder_pass, 3, 1, 0, 0);
            wgpuRenderPassEncoderEnd(encoder_pass);
            wgpuRenderPassEncoderRelease(encoder_pass);
        };
        const auto levels = bloom.size();
        std::size_t group = 0;
        for (std::size_t i = 0; i < levels; ++i)
            post_pass(bloom[i]->view, post_down, group++, false);
        for (std::size_t i = levels - 1; i > 0; --i)
            post_pass(bloom[i - 1]->view, post_up, group++, true);
        post_pass(ao->view, post_ao, group++, false);
        post_pass(target, post_composite, group, false);
    }
    // Vertex: position, normal, texture coordinates, colour, texture layer.
    static void vertex_attributes(WGPUVertexAttribute (&attributes)[5]) {
        const WGPUVertexFormat formats[]{WGPUVertexFormat_Float32x3, WGPUVertexFormat_Float32x3,
                                         WGPUVertexFormat_Float32x2, WGPUVertexFormat_Unorm8x4,
                                         WGPUVertexFormat_Uint32};
        const unsigned offsets[]{0, 12, 24, 32, 36};
        for (unsigned i = 0; i < 5; ++i) {
            attributes[i].format = formats[i];
            attributes[i].offset = offsets[i];
            attributes[i].shaderLocation = i;
        }
    }
    // Remastered title screen (Renderer::draw_backdrop): triangles drawn into the scene target without a map.
    struct Backdrop {
        unsigned first{}, count{};
        bool additive{};
        WGPUBindGroup group{};
    };
    std::vector<Backdrop> backdrops;
    std::vector<Vertex> backdrop_data;
    std::vector<std::byte> backdrop_views;
    std::map<std::pair<WGPUTextureView, bool>, Group> backdrop_groups;
    std::array<float, 3> backdrop_clear{};
    Handle<WGPUShaderModule, wgpuShaderModuleRelease> backdrop_shader;
    Layout backdrop_layout;
    Handle<WGPUPipelineLayout, wgpuPipelineLayoutRelease> backdrop_pipeline_layout;
    std::array<Pipeline, 2> backdrop_pipelines; // Blended, additive.
    Sampler ground_clamp;
    Buffer backdrop_vertices, backdrop_uniform;
    std::size_t backdrop_vertex_bytes{};
    static constexpr std::size_t backdrop_limit = 64; // Draws per frame.
    void create_backdrop() {
        static constexpr std::string_view code = R"(
@group(0) @binding(0) var<uniform> view: vec4f;
@group(0) @binding(1) var image: texture_2d<f32>;
@group(0) @binding(2) var wrap: sampler;
struct BV { @builtin(position) p: vec4f, @location(0) uv: vec2f, @location(1) c: vec4f, @location(2) g: vec3f, @location(3) h: vec3f };
@vertex fn vs_backdrop(@location(0) p: vec3f, @location(1) n: vec3f, @location(2) uv: vec2f, @location(3) c: vec4f, @location(4) l: u32) -> BV {
  var o: BV;
  if (view.x > 0) { o.p = vec4f(p.x / view.x, p.y / view.y, p.z - 0.05, p.z); }
  else { o.p = vec4f(p.x * view.z - 1, 1 - p.y * view.w, 0, 1); }
  o.uv = uv; o.c = c; o.g = n;
  o.h = vec3f(f32(l & 255), f32((l >> 8) & 255), f32((l >> 16) & 255)) / 255;
  return o;
}
@fragment fn ps_backdrop(v: BV) -> @location(0) vec4f {
  let t = textureSample(image, wrap, v.uv) * v.c;
  return vec4f(t.rgb * v.g + v.h, t.a);
}
)";
        auto source = WGPU_SHADER_SOURCE_WGSL_INIT;
        source.code = {code.data(), code.size()};
        auto module = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
        module.nextInChain = &source.chain;
        backdrop_shader = wgpuDeviceCreateShaderModule(gpu.device(), &module);
        WGPUBindGroupLayoutEntry entries[3]{};
        entries[0].visibility = WGPUShaderStage_Vertex;
        entries[0].buffer.type = WGPUBufferBindingType_Uniform;
        entries[0].buffer.hasDynamicOffset = true;
        entries[0].buffer.minBindingSize = 16;
        entries[1].binding = 1;
        entries[1].visibility = WGPUShaderStage_Fragment;
        entries[1].texture.sampleType = WGPUTextureSampleType_Float;
        entries[1].texture.viewDimension = WGPUTextureViewDimension_2D;
        entries[2].binding = 2;
        entries[2].visibility = WGPUShaderStage_Fragment;
        entries[2].sampler.type = WGPUSamplerBindingType_Filtering;
        auto layout = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
        layout.entryCount = 3;
        layout.entries = entries;
        backdrop_layout = wgpuDeviceCreateBindGroupLayout(gpu.device(), &layout);
        const WGPUBindGroupLayout layouts[]{backdrop_layout};
        auto pipeline_layout = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
        pipeline_layout.bindGroupLayoutCount = 1;
        pipeline_layout.bindGroupLayouts = layouts;
        backdrop_pipeline_layout = wgpuDeviceCreatePipelineLayout(gpu.device(), &pipeline_layout);
        WGPUVertexAttribute attributes[5]{};
        vertex_attributes(attributes);
        auto vertices = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
        vertices.arrayStride = sizeof(Vertex);
        vertices.attributeCount = 5;
        vertices.attributes = attributes;
        for (unsigned additive = 0; additive < 2; ++additive) {
            auto blend = WGPU_BLEND_STATE_INIT;
            blend.color.srcFactor = WGPUBlendFactor_SrcAlpha;
            blend.alpha.srcFactor = WGPUBlendFactor_One;
            blend.color.dstFactor = blend.alpha.dstFactor =
                additive ? WGPUBlendFactor_One : WGPUBlendFactor_OneMinusSrcAlpha;
            auto color = WGPU_COLOR_TARGET_STATE_INIT;
            color.format = WGPUTextureFormat_RGBA16Float;
            color.blend = &blend;
            auto fragment = WGPU_FRAGMENT_STATE_INIT;
            fragment.module = backdrop_shader;
            fragment.entryPoint = {"ps_backdrop", 11};
            fragment.targetCount = 1;
            fragment.targets = &color;
            auto descriptor = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
            descriptor.layout = backdrop_pipeline_layout;
            descriptor.vertex.module = backdrop_shader;
            descriptor.vertex.entryPoint = {"vs_backdrop", 11};
            descriptor.vertex.bufferCount = 1;
            descriptor.vertex.buffers = &vertices;
            descriptor.primitive.topology = WGPUPrimitiveTopology_TriangleList;
            descriptor.fragment = &fragment;
            backdrop_pipelines[additive] = wgpuDeviceCreateRenderPipeline(gpu.device(), &descriptor);
        }
        ground_clamp = image_sampler(2, false);
        backdrop_uniform = buffer(backdrop_limit * post_stride, WGPUBufferUsage_Uniform);
    }
    WGPUBindGroup backdrop_group(WGPUTextureView view, bool clamped) {
        auto& found = backdrop_groups[{view, clamped}];
        if (!found.value) {
            WGPUBindGroupEntry entries[3]{};
            entries[0].buffer = backdrop_uniform;
            entries[0].size = 16;
            entries[1].binding = 1;
            entries[1].textureView = view;
            entries[2].binding = 2;
            entries[2].sampler = clamped ? ground_clamp : ground_wrap;
            auto descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
            descriptor.layout = backdrop_layout;
            descriptor.entryCount = 3;
            descriptor.entries = entries;
            found = wgpuDeviceCreateBindGroup(gpu.device(), &descriptor);
        }
        return found;
    }
    struct Material {
        renderer_shared::MaterialRange range;
        Group group;
        Texture texture;
    };
    // MRMINSTANCE automatic detail (UpdateLod 0x1601cf30): one placement's vertex count and face list.
    struct Lod {
        unsigned vertices{};
        int pending{};
        Buffer indices;
        std::vector<renderer_shared::MaterialRange> ranges;
    };
    struct Model {
        Buffer vertices, indices;
        std::vector<Material> materials;
        std::vector<XMFLOAT4X4> worlds;
        std::vector<bool> visible;
        std::vector<float> reveal, opacity;
        std::vector<bool> reveal_blend;
        Texture texture_override;
        bool grayscale{};
        float reveal_min{}, reveal_max{};
        std::uint64_t revision{UINT64_MAX};
        float frame{-1};
        // MRM models only: MODEL::SetDetailLevel 0x1601ae10 radius and the model-space box.
        std::shared_ptr<const MrmGeometry> mrm;
        float detail_radius{};
        XMFLOAT3 box_min{}, box_max{};
        std::vector<Lod> lods;
        // Remastered replacements (no MRM data): drawn only where their box can show or cast a shadow.
        bool bounded{};
        std::uint8_t look_mode{};  // 0 = always, 1 = classic look only, 2 = remastered look only.
        std::uint32_t exposure{};  // Remastered weather on the model (material.y bits): 4 still, 8 moving, 0 none.
        void bound(std::span<const Vertex> points) {
            box_min = {FLT_MAX, FLT_MAX, FLT_MAX};
            box_max = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
            for (const auto& v : points) {
                box_min = {std::min(box_min.x, v.position.x), std::min(box_min.y, v.position.y),
                           std::min(box_min.z, v.position.z)};
                box_max = {std::max(box_max.x, v.position.x), std::max(box_max.y, v.position.y),
                           std::max(box_max.z, v.position.z)};
            }
        }
        std::vector<Mesh::Material> signatures;
        std::vector<std::uint32_t> topology, triangle_materials;
        std::shared_ptr<const WidgetField> field;
        std::vector<WidgetField::Sample> plant_samples; // Dropped when the land changes.
        // Remastered instanced flora: the field's models (uploaded on first use) and the instance stream.
        Buffer flora_vertices, flora_indices, flora_instances;
        std::vector<FloraMesh::Range> flora_models;
        std::size_t flora_instance_bytes{};
        std::uint32_t fade_flags{};
        bool screen_oriented{};
        bool soul{}; // Drawn after the other scene models (see render()).
        std::size_t vertex_bytes{}, index_bytes{};
    };
    std::vector<Model> models;
    std::vector<std::size_t> scene_models;
    std::vector<std::size_t> scene_twins; // Each scene model's Remastered Look replacement (SIZE_MAX when none).
    std::vector<Vertex> skinned_vertices;
    FestiveDecor decor;             // Christmas decorations: props of their own beside the map's scene.
    std::vector<Model> decorations; // Its props, uploaded when first switched on.
    bool festive{}, decorated{};
    std::optional<Model> sky;
    std::map<std::uint32_t, Pipeline> pipelines;
    struct Draw {
        WGPUBuffer vertices{}, indices{};
        WGPUBindGroup group{};
        std::uint32_t flags{};
        unsigned first{}, count{};
        bool indexed{};
        Constants constants;
        bool shadowless{};  // Casts no sun shadow (faded models and the remastered grass layer).
        bool shadow_only{}; // Off screen, but its sun shadow can show.
        bool compact{};     // 16-bit indices.
        // Instanced flora: the FloraInstance stream and range, and the model's base vertex.
        WGPUBuffer instances{};
        unsigned instance_first{}, instance_count{1};
        int base_vertex{};
    };
    std::vector<Draw> draws;
    // The frame's view, for detail levels and culling. `planes` are its side planes (left, right, bottom, top)
    // in renderer space, normals inwards and unit length.
    struct Viewpoint {
        XMMATRIX view, view_projection, sun;
        XMVECTOR eye, direction;
        std::array<std::array<float, 4>, 4> planes{};
        float near_plane{}, width{}, height{};
    };
    // This frame's unit HUDs: whose view to build them for (unit_huds), their buffers and where they start.
    const PlayerControl* hud_player{};
    Buffer hud_vertices, hud_indices;
    std::size_t hud_vertex_bytes{}, hud_index_bytes{}, first_hud_draw{};
    // Frame timing (WebSceneRenderer::timings).
    double cpu_draw{}, cpu_widgets{}, cpu_grass{}, stat_widget_triangles{}, stat_grass_triangles{}, caster_count{};
    unsigned timed_frames{};
    std::vector<std::byte> constants;
    // Remastered soft particles: the depth copy the particle draws read, and where those draws start (the
    // scene pass splits there so the copy can be taken).
    std::shared_ptr<WebGpuContext::Texture> depth_copy;
    std::size_t first_particle_draw{};
    explicit Impl(WebGpuContext& context) : gpu(context) {
        land.grass_follows_land = true;
        auto source = WGPU_SHADER_SOURCE_WGSL_INIT;
        static const auto code = tuning::shader_constants(true) + web_scene_shader;
        source.code = {code.data(), code.size()};
        auto descriptor = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
        descriptor.nextInChain = &source.chain;
        shader = wgpuDeviceCreateShaderModule(gpu.device(), &descriptor);
        WGPUBindGroupLayoutEntry frame[7]{};
        for (unsigned i = 0; i < 3; ++i) {
            auto& entry = frame[i];
            entry.visibility = WGPUShaderStage_Vertex | WGPUShaderStage_Fragment;
            entry.buffer.type = WGPUBufferBindingType_Uniform;
        }
        frame[0].binding = 0;
        frame[0].buffer.hasDynamicOffset = true;
        frame[0].buffer.minBindingSize = sizeof(Constants);
        frame[1].binding = 1;
        frame[1].buffer.minBindingSize = 1024;
        frame[2].binding = 2;
        frame[2].visibility = WGPUShaderStage_Vertex;
        frame[2].buffer.type = WGPUBufferBindingType_ReadOnlyStorage;
        frame[2].buffer.minBindingSize = 64;
        frame[3].binding = 3;
        frame[3].visibility = WGPUShaderStage_Fragment;
        frame[3].texture.sampleType = WGPUTextureSampleType_Depth;
        frame[3].texture.viewDimension = WGPUTextureViewDimension_2D;
        frame[4] = frame[3];
        frame[4].binding = 4;
        frame[5].binding = 5;
        frame[5].visibility = WGPUShaderStage_Fragment;
        frame[5].sampler.type = WGPUSamplerBindingType_Comparison;
        frame[6].binding = 6;
        frame[6].visibility = WGPUShaderStage_Vertex;
        frame[6].texture.sampleType = WGPUTextureSampleType_UnfilterableFloat;
        frame[6].texture.viewDimension = WGPUTextureViewDimension_2D;
        auto layout = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
        layout.entryCount = 7;
        layout.entries = frame;
        frame_layout = wgpuDeviceCreateBindGroupLayout(gpu.device(), &layout);
        WGPUBindGroupLayoutEntry material[8]{};
        for (unsigned i = 0; i < 6; ++i) {
            material[i].binding = i;
            material[i].visibility = WGPUShaderStage_Fragment;
        }
        material[0].sampler.type = WGPUSamplerBindingType_Filtering;
        for (unsigned i = 1; i < 6; ++i) {
            material[i].texture.sampleType = WGPUTextureSampleType_Float;
            material[i].texture.viewDimension =
                i >= 2 && i <= 4 ? WGPUTextureViewDimension_2DArray : WGPUTextureViewDimension_2D;
        }
        material[6].binding = 6;
        material[6].visibility = WGPUShaderStage_Fragment;
        material[6].sampler.type = WGPUSamplerBindingType_Filtering;
        material[7] = material[1];
        material[7].binding = 7;
        layout.entryCount = 8;
        layout.entries = material;
        material_layout = wgpuDeviceCreateBindGroupLayout(gpu.device(), &layout);
        const WGPUBindGroupLayout layouts[]{frame_layout, material_layout};
        auto pipeline = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
        pipeline.bindGroupLayoutCount = 2;
        pipeline.bindGroupLayouts = layouts;
        pipeline_layout = wgpuDeviceCreatePipelineLayout(gpu.device(), &pipeline);
        const auto depth_texture = [&](unsigned size, WGPUTextureUsage usage) {
            auto descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
            descriptor.usage = usage;
            descriptor.size = {size, size, 1};
            descriptor.format = WGPUTextureFormat_Depth32Float;
            auto texture = std::make_shared<WebGpuContext::Texture>();
            texture->texture = wgpuDeviceCreateTexture(gpu.device(), &descriptor);
            texture->view = wgpuTextureCreateView(texture->texture, nullptr);
            return texture;
        };
        shadow_map = depth_texture(static_cast<unsigned>(tuning::shadow_map_size),
                                   WGPUTextureUsage_RenderAttachment | WGPUTextureUsage_TextureBinding);
        shadow_stand_in = depth_texture(1, WGPUTextureUsage_TextureBinding);
        {
            auto compare = WGPU_SAMPLER_DESCRIPTOR_INIT;
            compare.magFilter = compare.minFilter = WGPUFilterMode_Linear;
            compare.addressModeU = compare.addressModeV = compare.addressModeW = WGPUAddressMode_ClampToEdge;
            compare.compare = WGPUCompareFunction_LessEqual;
            shadow_sampler = wgpuDeviceCreateSampler(gpu.device(), &compare);
        }
        clamp = image_sampler(1, false);
        wrap = image_sampler(1, true);
        ground_wrap = image_sampler(2, true);
        create_lift(1);
        white = gpu.upload({1, 1, {0xffffffff}});
        cloud_noise = gpu.upload(renderer_shared::cloud_noise_image());
        create_post();
        point_capacity = 1;
        point_buffer = buffer(64, WGPUBufferUsage_Storage);
    }
    // The 'tfil' levels as Direct3D: 0 nearest, 1 trilinear, 2 anisotropic.
    Sampler image_sampler(int level, bool repeat) {
        auto sampler = WGPU_SAMPLER_DESCRIPTOR_INIT;
        sampler.magFilter = sampler.minFilter = level ? WGPUFilterMode_Linear : WGPUFilterMode_Nearest;
        sampler.mipmapFilter = level ? WGPUMipmapFilterMode_Linear : WGPUMipmapFilterMode_Nearest;
        sampler.maxAnisotropy = level == 2 ? 8 : 1;
        sampler.addressModeU = sampler.addressModeV = sampler.addressModeW =
            repeat ? WGPUAddressMode_Repeat : WGPUAddressMode_ClampToEdge;
        return wgpuDeviceCreateSampler(gpu.device(), &sampler);
    }
    void create_lift(unsigned pitch) {
        auto descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
        descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
        descriptor.size = {pitch, pitch, 1};
        descriptor.format = WGPUTextureFormat_R32Float;
        land_lift = std::make_shared<WebGpuContext::Texture>();
        land_lift->texture = wgpuDeviceCreateTexture(gpu.device(), &descriptor);
        land_lift->view = wgpuTextureCreateView(land_lift->texture, nullptr);
        lift_pitch = pitch;
        frame_dirty = true;
    }
    // Writes `bytes` into a buffer that grows (by half again) when they no longer fit.
    void stream(Buffer& target, std::size_t& capacity, WGPUBufferUsage usage, const void* data, std::size_t bytes) {
        if (!bytes)
            return;
        if (bytes > capacity || !target.value) {
            capacity = bytes * 3 / 2;
            target = buffer(capacity, usage);
        }
        wgpuQueueWriteBuffer(gpu.queue(), target, 0, data, bytes);
    }
    Buffer buffer(std::size_t size, WGPUBufferUsage usage, const void* data = nullptr) {
        auto descriptor = WGPU_BUFFER_DESCRIPTOR_INIT;
        descriptor.size = (std::max(size, std::size_t{4}) + 3) & ~std::size_t{3};
        descriptor.usage = usage | WGPUBufferUsage_CopyDst;
        Buffer result = wgpuDeviceCreateBuffer(gpu.device(), &descriptor);
        if (data && size)
            wgpuQueueWriteBuffer(gpu.queue(), result, 0, data, size);
        return result;
    }
    void write_texture(const Texture& texture, unsigned layer, unsigned mip, unsigned size,
                       const std::vector<std::uint32_t>& pixels) {
        auto destination = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        destination.texture = texture->texture;
        destination.mipLevel = mip;
        destination.origin.z = layer;
        auto layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
        layout.bytesPerRow = size * 4;
        layout.rowsPerImage = size;
        const WGPUExtent3D extent{size, size, 1};
        wgpuQueueWriteTexture(gpu.queue(), &destination, pixels.data(), pixels.size() * 4, &layout, &extent);
    }
    Texture array_texture(unsigned size, unsigned layers, unsigned mips) {
        auto descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
        descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
        descriptor.dimension = WGPUTextureDimension_2D;
        descriptor.size = {size, size, layers};
        descriptor.format = WGPUTextureFormat_RGBA8Unorm;
        descriptor.mipLevelCount = mips;
        auto result = std::make_shared<WebGpuContext::Texture>();
        result->texture = wgpuDeviceCreateTexture(gpu.device(), &descriptor);
        auto view = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
        view.dimension = WGPUTextureViewDimension_2DArray;
        result->view = wgpuTextureCreateView(result->texture, &view);
        return result;
    }
    Group group(const Texture& image, bool repeat) {
        WGPUBindGroupEntry entries[8]{};
        for (unsigned i = 0; i < 6; ++i)
            entries[i].binding = i;
        entries[0].sampler = repeat ? wrap.value : clamp.value;
        entries[1].textureView = image->view;
        entries[2].textureView = tiles->view;
        entries[3].textureView = details->view;
        entries[4].textureView = windows->view;
        entries[5].textureView = edge->view;
        entries[6].binding = 6;
        entries[6].sampler = ground_wrap.value;
        entries[7].binding = 7;
        entries[7].textureView = cloud_noise->view;
        auto descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        descriptor.layout = material_layout;
        descriptor.entryCount = 8;
        descriptor.entries = entries;
        return wgpuDeviceCreateBindGroup(gpu.device(), &descriptor);
    }
    Model model(const ModelAsset& source) {
        Mesh mesh;
        const auto ranges = renderer_shared::group_model(source, mesh);
        Model result;
        result.vertex_bytes = mesh.vertices.size() * sizeof(Vertex);
        result.index_bytes = mesh.indices.size() * 4;
        result.vertices = buffer(result.vertex_bytes, WGPUBufferUsage_Vertex, mesh.vertices.data());
        result.indices = buffer(result.index_bytes, WGPUBufferUsage_Index, mesh.indices.data());
        result.signatures = source.mesh.materials;
        result.topology = source.mesh.indices;
        result.triangle_materials = source.mesh.triangle_materials;
        result.reveal_min = source.geometry.bounds.minimum.z;
        result.reveal_max = source.geometry.bounds.maximum.z;
        for (std::size_t i = 0; i < ranges.size(); ++i) {
            auto texture = source.textures[i] ? model_texture(*source.textures[i]) : white;
            result.materials.push_back({ranges[i], group(texture, true), texture});
        }
        return result;
    }
    // A scene model's draw batch, with its automatic detail (as Renderer::append_scene).
    Model scene_model(const SceneModel& source, const ModelAsset& asset) {
        auto result = model(asset);
        result.look_mode = source.look_mode;
        result.field = source.widget_field;
        result.fade_flags = source.widget_fade_flags;
        result.screen_oriented = source.screen_oriented;
        result.soul = source.soul.has_value();
        if (source.character || source.summon)
            result.exposure = 8;
        else if (!source.soul && !source.spell_visual && !source.screen_oriented && !source.widget_field)
            result.exposure = 4;
        const auto& geometry = asset.geometry;
        if (!geometry.frames.empty() && !source.soul && !source.screen_oriented && source.widget_range == 0 &&
            geometry.minimum_vertices < geometry.frames[0].size()) {
            result.mrm = std::make_shared<const MrmGeometry>(geometry);
            result.bound(geometry.frames[0]);
            // SetDetailLevel takes the serialized class box at MRMDATA+44, not the posed vertex box.
            const auto& box = geometry.bounds;
            result.detail_radius = std::sqrt(std::min(
                0.4f * std::max({box.maximum.x - box.minimum.x, box.maximum.y - box.minimum.y, box.maximum.z - box.minimum.z}),
                10.0f));
        }
        return result;
    }
    Texture model_texture(const ModelAsset::Texture& source) {
        const auto& image = source.image;
        if (!image.width || !image.height || image.rgba.size() != std::size_t(image.width) * image.height)
            throw Error("Invalid WebGPU model texture");
        const unsigned mips =
            source.header.flags & 0x18 ? 1u : std::bit_width(std::max(image.width, image.height));
        auto descriptor = WGPU_TEXTURE_DESCRIPTOR_INIT;
        descriptor.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
        descriptor.dimension = WGPUTextureDimension_2D;
        descriptor.format = WGPUTextureFormat_RGBA8Unorm;
        descriptor.size = {image.width, image.height, 1};
        descriptor.mipLevelCount = mips;
        auto result = std::make_shared<WebGpuContext::Texture>();
        result->texture = wgpuDeviceCreateTexture(gpu.device(), &descriptor);
        Image level = image;
        for (unsigned mip = 0; mip < mips; ++mip) {
            auto destination = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
            destination.texture = result->texture;
            destination.mipLevel = mip;
            auto layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
            layout.bytesPerRow = level.width * 4;
            layout.rowsPerImage = level.height;
            const WGPUExtent3D extent{level.width, level.height, 1};
            wgpuQueueWriteTexture(gpu.queue(), &destination, level.rgba.data(), level.rgba.size() * 4,
                                  &layout, &extent);
            if (mip + 1 == mips)
                break;
            Image next{std::max(1u, level.width / 2), std::max(1u, level.height / 2), {}};
            next.rgba.resize(std::size_t(next.width) * next.height);
            for (unsigned y = 0; y < next.height; ++y)
                for (unsigned x = 0; x < next.width; ++x) {
                    std::uint32_t color{};
                    for (unsigned c = 0; c < 32; c += 8) {
                        unsigned sum{};
                        for (unsigned dy = 0; dy < 2; ++dy)
                            for (unsigned dx = 0; dx < 2; ++dx)
                                sum += level.rgba[std::min(2 * y + dy, level.height - 1) * level.width +
                                                  std::min(2 * x + dx, level.width - 1)] >>
                                           c &
                                       255;
                        color |= ((sum + 2) / 4) << c;
                    }
                    next.rgba[y * next.width + x] = color;
                }
            level = std::move(next);
        }
        result->view = wgpuTextureCreateView(result->texture, nullptr);
        return result;
    }
    // `half_float` draws onto the remastered scene target, `flora` reads the instance stream.
    WGPURenderPipeline pipeline(std::uint32_t flags, bool half_float, bool flora = false, bool shadow = false) {
        // Bit 0 keys the half-float target's variant, bit 1 instanced flora and bit 2 the sun shadow pass.
        const auto key = (shadow ? 4u : (flags & (0x7f00u | 0x0e000000u)) | (half_float ? 1u : 0u)) | (flora ? 2u : 0u);
        if (const auto found = pipelines.find(key); found != pipelines.end())
            return found->second;
        const auto mode = flags & 0x7f00;
        if (mode && mode != 0x400 && mode != 0x1000 && mode != 0x2000)
            throw Error("Unsupported WebGPU material blend mode");
        WGPUVertexAttribute attributes[5]{};
        vertex_attributes(attributes);
        WGPUVertexBufferLayout buffers[]{WGPU_VERTEX_BUFFER_LAYOUT_INIT, WGPU_VERTEX_BUFFER_LAYOUT_INIT};
        buffers[0].arrayStride = sizeof(Vertex);
        buffers[0].attributeCount = 5;
        buffers[0].attributes = attributes;
        // FloraInstance: position and size, cosine and sine, colour, hash.
        WGPUVertexAttribute instance[4]{};
        const WGPUVertexFormat instance_formats[]{WGPUVertexFormat_Float32x4, WGPUVertexFormat_Float32x2,
                                                  WGPUVertexFormat_Unorm8x4, WGPUVertexFormat_Uint32};
        const unsigned instance_offsets[]{0, 16, 24, 28};
        for (unsigned i = 0; i < 4; ++i) {
            instance[i].format = instance_formats[i];
            instance[i].offset = instance_offsets[i];
            instance[i].shaderLocation = 5 + i;
        }
        buffers[1].stepMode = WGPUVertexStepMode_Instance;
        buffers[1].arrayStride = sizeof(FloraInstance);
        buffers[1].attributeCount = 4;
        buffers[1].attributes = instance;
        auto blend = WGPU_BLEND_STATE_INIT;
        blend.color.srcFactor = WGPUBlendFactor_SrcAlpha;
        blend.color.dstFactor = mode == 0x2000 ? WGPUBlendFactor_One : WGPUBlendFactor_OneMinusSrcAlpha;
        blend.alpha.srcFactor = WGPUBlendFactor_One;
        blend.alpha.dstFactor = blend.color.dstFactor;
        if (mode == 0x400) {
            blend.color.srcFactor = blend.alpha.srcFactor = WGPUBlendFactor_Zero;
            blend.color.dstFactor = WGPUBlendFactor_OneMinusSrc;
            blend.alpha.dstFactor = WGPUBlendFactor_One;
        }
        auto color = WGPU_COLOR_TARGET_STATE_INIT;
        color.format = half_float ? WGPUTextureFormat_RGBA16Float : gpu.format();
        color.blend = mode ? &blend : nullptr;
        auto fragment = WGPU_FRAGMENT_STATE_INIT;
        fragment.module = shader;
        fragment.entryPoint = shadow ? WGPUStringView{"ps_shadow", 9} : WGPUStringView{"ps_main", 7};
        fragment.targetCount = shadow ? 0 : 1;
        fragment.targets = &color;
        auto depth_state = WGPU_DEPTH_STENCIL_STATE_INIT;
        depth_state.format = WGPUTextureFormat_Depth32Float;
        depth_state.depthWriteEnabled = flags & 0x06000000 ? WGPUOptionalBool_False : WGPUOptionalBool_True;
        depth_state.depthCompare =
            flags & 0x04000000 ? WGPUCompareFunction_Always : WGPUCompareFunction_GreaterEqual;
        if (shadow) { // Ordinary depth (near 0) from the sun, biased along steep slopes.
            depth_state.depthWriteEnabled = WGPUOptionalBool_True;
            depth_state.depthCompare = WGPUCompareFunction_LessEqual;
            depth_state.depthBiasSlopeScale = 1.5f;
        }
        auto descriptor = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
        descriptor.layout = pipeline_layout;
        descriptor.vertex.module = shader;
        const char* entry_point = shadow ? (flora ? "vs_shadow_flora" : "vs_shadow") : flora ? "vs_flora" : "vs_main";
        descriptor.vertex.entryPoint = {entry_point, std::strlen(entry_point)};
        descriptor.vertex.bufferCount = flora ? 2 : 1;
        descriptor.vertex.buffers = buffers;
        descriptor.primitive.topology = WGPUPrimitiveTopology_TriangleList;
        // Both backends classify winding in framebuffer coordinates. Match D3D's clockwise fronts.
        descriptor.primitive.frontFace = WGPUFrontFace_CW;
        descriptor.primitive.cullMode = shadow || flags & 0x08000000 ? WGPUCullMode_None : WGPUCullMode_Back;
        descriptor.depthStencil = &depth_state;
        descriptor.fragment = &fragment;
        auto [entry, inserted] =
            pipelines.emplace(key, Pipeline(wgpuDeviceCreateRenderPipeline(gpu.device(), &descriptor)));
        return entry->second;
    }
    // Where a remastered replacement's placed box can show: on screen (not wholly outside a side plane or behind
    // the camera), and in the sun's shadowed square.
    struct Reach {
        bool seen{true}, shadowed{true};
    };
    Reach replacement_reach(const Model& model, FXMMATRIX world, const Viewpoint& at) const {
        constexpr float margin = 1.5f, square = 1.05f;
        std::array<int, 5> outside{};
        XMFLOAT2 low{FLT_MAX, FLT_MAX}, high{-FLT_MAX, -FLT_MAX};
        for (unsigned corner = 0; corner < 8; ++corner) {
            const auto placed = XMVector3TransformCoord(box_corner(model, corner), world);
            XMFLOAT3 p;
            XMStoreFloat3(&p, placed);
            for (int k = 0; k < 4; ++k) {
                const auto& plane = at.planes[k];
                outside[k] += plane[0] * p.x + plane[1] * p.y + plane[2] * p.z + plane[3] < -margin;
            }
            outside[4] += XMVectorGetX(XMVector3Dot(XMVectorSubtract(placed, at.eye), at.direction)) < -margin;
            if (shadows) {
                XMFLOAT3 sun;
                XMStoreFloat3(&sun, XMVector3TransformCoord(placed, at.sun));
                low = {std::min(low.x, sun.x), std::min(low.y, sun.y)};
                high = {std::max(high.x, sun.x), std::max(high.y, sun.y)};
            }
        }
        return {std::ranges::find(outside, 8) == outside.end(),
                shadows && low.x <= square && high.x >= -square && low.y <= square && high.y >= -square};
    }
    static XMVECTOR box_corner(const Model& model, unsigned corner) {
        return XMVectorSet(corner & 1 ? model.box_max.x : model.box_min.x, corner & 2 ? model.box_max.y : model.box_min.y,
                           corner & 4 ? model.box_max.z : model.box_min.z, 1);
    }
    // MODEL::IsInView 0x1601af40: the placed box's corners in view space give the nearest depth and, from those in
    // front of the near plane, a screen rectangle; under 3 pixels either way the model is not drawn. Then the
    // placement's detail follows MRMINSTANCE::Draw 0x1601d7f0 and UpdateLod, as in the D3D11 renderer.
    Reach update_detail(Model& model, std::size_t placement, FXMMATRIX world, const Viewpoint& at) {
        float nearest = FLT_MAX, left = FLT_MAX, top = FLT_MAX, right = -FLT_MAX, bottom = -FLT_MAX;
        for (unsigned corner = 0; corner < 8; ++corner) {
            const auto placed = XMVector3TransformCoord(box_corner(model, corner), world);
            const float depth = XMVectorGetZ(XMVector3TransformCoord(placed, at.view));
            nearest = std::min(nearest, depth);
            if (depth < at.near_plane)
                continue;
            const auto screen = XMVector3TransformCoord(placed, at.view_projection);
            const float x = (XMVectorGetX(screen) * .5f + .5f) * at.width, y = (.5f - XMVectorGetY(screen) * .5f) * at.height;
            left = std::min(left, x);
            right = std::max(right, x);
            top = std::min(top, y);
            bottom = std::max(bottom, y);
        }
        // Off screen (behind the camera, say), a model near the sun's shadowed square still casts.
        Reach result{right - left >= 3 && bottom - top >= 3, shadows};
        if (!result.seen) {
            const float dx = XMVectorGetX(world.r[3]) - XMVectorGetX(at.eye),
                        dz = XMVectorGetZ(world.r[3]) - XMVectorGetZ(at.eye), reach = tuning::shadow_range * 1.5f;
            result.shadowed = shadows && dx * dx + dz * dz <= reach * reach;
            if (!result.shadowed)
                return result;
            nearest = std::sqrt(dx * dx + dz * dz);
        }
        const auto& geometry = *model.mrm;
        const auto maximum = static_cast<unsigned>(geometry.frames[0].size());
        const auto target = geometry.minimum_vertices +
                            static_cast<unsigned>((maximum - geometry.minimum_vertices) *
                                                  detail.quality(nearest, model.detail_radius));
        auto& lod = model.lods[placement];
        if (lod.vertices) {
            lod.pending += static_cast<int>(target) - static_cast<int>(lod.vertices);
            if (std::abs(lod.pending) < 16)
                return result;
        }
        lod.pending = 0;
        lod.vertices = target;
        std::vector<std::vector<std::uint32_t>> groups(model.materials.size());
        for (const auto face : geometry.active_faces(target)) {
            const auto& f = geometry.faces[face];
            auto& group = groups.at(f.material);
            group.insert(group.end(), {f.vertices[0], f.vertices[2], f.vertices[1]});
        }
        std::vector<std::uint32_t> indices;
        lod.ranges.resize(groups.size());
        for (std::size_t m = 0; m < groups.size(); ++m) {
            lod.ranges[m] = model.materials[m].range;
            lod.ranges[m].first = static_cast<unsigned>(indices.size());
            lod.ranges[m].count = static_cast<unsigned>(groups[m].size());
            indices.insert(indices.end(), groups[m].begin(), groups[m].end());
        }
        if (!lod.indices.value)
            lod.indices = buffer(geometry.faces.size() * 12, WGPUBufferUsage_Index);
        if (!indices.empty())
            wgpuQueueWriteBuffer(gpu.queue(), lod.indices, 0, indices.data(), indices.size() * 4);
        return result;
    }
    // Every visible placement of a model. The sky passes no viewpoint: it is unlit and never culled.
    void append(Model& model, Constants base, const Viewpoint* at) {
        const auto exposure = remastered && at ? model.exposure : 0;
        model.reveal_blend.resize(model.worlds.size());
        if (model.mrm && model.lods.size() < model.worlds.size())
            model.lods.resize(model.worlds.size());
        for (std::size_t i = 0; i < model.worlds.size(); ++i) {
            if (!model.visible.empty() && !model.visible[i])
                continue;
            base.world = model.worlds[i];
            const float reveal = i < model.reveal.size() ? model.reveal[i] : 1;
            const float opacity = i < model.opacity.size() ? model.opacity[i] : 1;
            if (reveal != 1)
                model.reveal_blend[i] = true; // FillVertexBuffer leaves material +204 set after reveal.
            base.model_reveal = {model.reveal_min, model.reveal_max, reveal,
                                 model.reveal_blend[i] ? 1.f : 0.f};
            Reach reach;
            const auto world = XMLoadFloat4x4(&model.worlds[i]);
            const bool detailed = at && model.mrm;
            if (detailed)
                reach = update_detail(model, i, world, *at);
            else if (at && model.bounded)
                reach = replacement_reach(model, world, *at);
            if (!reach.seen && !reach.shadowed)
                continue;
            for (std::size_t m = 0; m < model.materials.size(); ++m) {
                const auto& material = model.materials[m];
                const auto& range = detailed ? model.lods[i].ranges[m] : material.range;
                if (!range.count || (!reach.seen && opacity < 1))
                    continue;
                auto flags = range.flags;
                if (base.model_reveal.w > 0)
                    flags |= flags & 0x2000 ? 8 : 0x1008;
                if (opacity < 1)
                    flags = (flags & ~0x7f00u) | 0x1008;
                base.material = {flags, range.surface | exposure, at ? 0u : 1u, 0};
                base.options = {model.texture_override || material.texture != white ? 1.f : 0.f,
                                model.grayscale ? 1.f : 0.f, 0, opacity};
                Draw draw{model.vertices, detailed ? model.lods[i].indices.value : model.indices.value,
                          model.texture_override ? effect_group(model.texture_override->view) : material.group.value,
                          flags, range.first, range.count, true, base};
                draw.shadowless = opacity < 1 || !reach.shadowed;
                draw.shadow_only = !reach.seen;
                draws.push_back(draw);
            }
        }
    }
    // Remastered instanced flora (WidgetField::Frame::instances): per model, the near plants opaque, then the
    // fade band blended.
    void append_flora(Model& model, const WidgetField::Frame& frame, Constants base) {
        if (!model.flora_vertices.value) {
            const auto mesh = model.field->flora_mesh();
            if (mesh.indices.empty())
                return;
            model.flora_vertices = buffer(mesh.vertices.size() * sizeof(Vertex), WGPUBufferUsage_Vertex, mesh.vertices.data());
            model.flora_indices = buffer(mesh.indices.size() * 4, WGPUBufferUsage_Index, mesh.indices.data());
            model.flora_models = mesh.models;
        }
        stream(model.flora_instances, model.flora_instance_bytes, WGPUBufferUsage_Vertex, frame.instances.data(),
               frame.instances.size() * sizeof(FloraInstance));
        base.model_reveal = {0, 0, 1, 0};
        base.options = {0, 0, 0, 1};
        for (unsigned pass = 1; pass <= 2; ++pass) {
            const std::uint32_t flags = pass == 1 ? 0x08000001u : 0x08001009u;
            base.material = {flags, 1, 0, pass};
            for (std::size_t m = 0; m < frame.models.size() && m < model.flora_models.size(); ++m) {
                const auto& group = frame.models[m];
                const auto& range = model.flora_models[m];
                const unsigned count = pass == 1 ? group.near_count : group.fading_count;
                if (!count || !range.index_count)
                    continue;
                Draw draw{model.flora_vertices, model.flora_indices, land_group, flags,
                          range.first_index, range.index_count, true, base};
                draw.shadowless = tuning::flora_shadows <= 0;
                draw.instances = model.flora_instances;
                draw.instance_first = pass == 1 ? group.first : group.first + group.near_count;
                draw.instance_count = count;
                draw.base_vertex = range.base_vertex;
                draws.push_back(draw);
            }
        }
    }
    // Remastered grass layer: two-sided untextured foliage triangles in the widget pass, in cached chunks that the
    // vertex shader thins and shrinks with distance. It casts no shadow.
    void append_grass(const Camera& camera, Constants base, const Viewpoint& at) {
        const CpuTimer timer{cpu_grass};
        if (!land.grass_ready())
            return;
        if (grass_chunk_generation != land.grass_generation()) {
            grass_chunks.clear();
            grass_chunk_generation = land.grass_generation();
        }
        for (const auto key : land.take_dirty_grass_chunks()) // Land edits (Bore, scars) rebuild only their chunks.
            grass_chunks.erase(key);
        upload_lift();
        constexpr int cells = renderer_shared::TerrainView::grass_chunk_cells;
        const float reach = tuning::grass_range, span = cells * 10.0f;
        const float ex = camera.position.x, ez = camera.position.z;
        const float fx = std::sin(camera.yaw), fz = std::cos(camera.yaw);
        const int chunks = (land.grass_size() + cells - 1) / cells;
        // Forget chunks well out of reach, so the cache stays the size of the view.
        std::erase_if(grass_chunks, [&](const auto& entry) {
            const float x = (static_cast<float>(entry.first % 65536) + .5f) * span - ex,
                        z = (static_cast<float>(entry.first / 65536) + .5f) * span - ez, keep = reach * 2 + span;
            return x * x + z * z > keep * keep;
        });
        const int x0 = std::max(0, static_cast<int>(std::floor((ex - reach) / span))),
                  x1 = std::min(chunks - 1, static_cast<int>(std::floor((ex + reach) / span))),
                  y0 = std::max(0, static_cast<int>(std::floor((ez - reach) / span))),
                  y1 = std::min(chunks - 1, static_cast<int>(std::floor((ez + reach) / span)));
        constexpr std::uint32_t flags = 0x08000000u | 1;
        base.world = identity();
        base.model_reveal = {0, 0, 1, 0};
        base.options = {0, 0, 0, 1};
        base.material = {flags, 1, 0, 1};
        base.grass = {ex, ez, reach, 1};
        for (int cy = y0; cy <= y1; ++cy)
            for (int cx = x0; cx <= x1; ++cx) {
                // Nearest point of the chunk to the camera; beyond the reach nothing in it shows.
                const float lx = cx * span, lz = cy * span;
                const float nx = std::clamp(ex, lx, lx + span) - ex, nz = std::clamp(ez, lz, lz + span) - ez;
                const float nearest = std::sqrt(nx * nx + nz * nz);
                if (nearest >= reach)
                    continue;
                bool ahead = nearest < 20;
                for (int k = 0; k < 4 && !ahead; ++k)
                    ahead = (lx + (k & 1) * span - ex) * fx + (lz + (k >> 1) * span - ez) * fz >= -10;
                if (!ahead)
                    continue; // Behind the camera.
                const auto& chunk = grass_chunk(cx, cy);
                if (!chunk.index_count)
                    continue;
                // The box rides the land's lift (land_lift) like its tufts.
                float low = chunk.low, high = chunk.high;
                if (land.grass_lift_low < 0 || land.grass_lift_high > 0) {
                    float down = 0, up = 0;
                    const int pitch = land.grass_size() + 1;
                    for (int gy = cy * cells; gy <= std::min((cy + 1) * cells, pitch - 1); ++gy)
                        for (int gx = cx * cells; gx <= std::min((cx + 1) * cells, pitch - 1); ++gx) {
                            const float lift = land.grass_lift[static_cast<std::size_t>(gy) * pitch + gx];
                            down = std::min(down, lift);
                            up = std::max(up, lift);
                        }
                    low += down;
                    high += up;
                }
                // Skipped when the box (widened for wind and fill) is outside a side plane.
                if (std::ranges::any_of(at.planes, [&](const auto& plane) {
                        const float x = plane[0] >= 0 ? lx + span : lx, y = plane[1] >= 0 ? high : low,
                                    z = plane[2] >= 0 ? lz + span : lz;
                        return plane[0] * x + plane[1] * y + plane[2] * z + plane[3] < -1.5f;
                    }))
                    continue;
                // Only tufts ranked below the thinning line at the chunk's nearest point can show.
                const float keep = renderer_shared::TerrainView::grass_keep(nearest / reach);
                const bool distant = nearest >= tuning::grass_lod_distance;
                const auto& ranks = distant ? chunk.far_ranks : chunk.rank_indices;
                const unsigned count = keep >= 1 ? (distant ? chunk.far_count : chunk.index_count)
                                                 : ranks[std::clamp(static_cast<int>(std::ceil(keep * 16)), 0, 16)];
                if (!count)
                    continue;
                // The three strongest glows reaching the chunk's box; zero ends the one-based list.
                unsigned lit[3]{};
                float strengths[3]{};
                for (unsigned i = 0; i < points.size(); ++i) {
                    const auto& light = points[i].position_range;
                    const auto& colour = points[i].color;
                    const float dx = light.x - std::clamp(light.x, lx, lx + span),
                                dy = light.y - std::clamp(light.y, low, high),
                                dz = light.z - std::clamp(light.z, lz, lz + span);
                    const float share = 1 - (dx * dx + dy * dy + dz * dz) / (light.w * light.w);
                    if (share <= 0)
                        continue;
                    float strength = std::max({colour.x, colour.y, colour.z}) * share * share;
                    unsigned index = i + 1;
                    for (unsigned slot = 0; slot < 3; ++slot)
                        if (strength > strengths[slot]) {
                            std::swap(strength, strengths[slot]);
                            std::swap(index, lit[slot]);
                        }
                }
                base.point_options.y = lit[0];
                base.point_options.z = lit[1];
                base.point_options.w = lit[2];
                stat_grass_triangles += count / 3.0;
                Draw draw{chunk.vertices, chunk.indices, land_group, flags, distant ? chunk.index_count : 0, count, true, base};
                draw.shadowless = true;
                draw.compact = chunk.compact;
                draws.push_back(draw);
            }
    }
    const GrassChunk& grass_chunk(int cx, int cy) {
        const auto [found, inserted] = grass_chunks.try_emplace(static_cast<std::int64_t>(cy) * 65536 + cx);
        auto& chunk = found->second;
        if (!inserted)
            return chunk;
        land.grass_chunk(terrain, cx, cy, grass_vertex_data, grass_index_data, chunk.rank_indices, &distant_grass);
        if (grass_index_data.empty())
            return chunk;
        chunk.vertices = buffer(grass_vertex_data.size() * sizeof(Vertex), WGPUBufferUsage_Vertex, grass_vertex_data.data());
        // Both detail levels share one buffer and one vertex stream.
        chunk.index_count = static_cast<unsigned>(grass_index_data.size());
        chunk.far_count = static_cast<unsigned>(distant_grass.indices.size());
        chunk.far_ranks = distant_grass.ranks;
        auto& all = grass_index_data;
        all.insert(all.end(), distant_grass.indices.begin(), distant_grass.indices.end());
        chunk.compact = grass_vertex_data.size() <= UINT16_MAX;
        if (chunk.compact) {
            compact_indices.assign(all.begin(), all.end());
            compact_indices.resize((all.size() + 1) & ~std::size_t{1}); // Buffer writes are multiples of 4 bytes.
            chunk.indices = buffer(compact_indices.size() * 2, WGPUBufferUsage_Index, compact_indices.data());
        } else
            chunk.indices = buffer(all.size() * 4, WGPUBufferUsage_Index, all.data());
        chunk.low = FLT_MAX;
        chunk.high = -FLT_MAX;
        for (const auto& vertex : grass_vertex_data) {
            chunk.low = std::min(chunk.low, vertex.position.y);
            chunk.high = std::max(chunk.high, vertex.position.y);
        }
        return chunk;
    }
    // Uploads the ground that rose or sank since the grass was placed (TerrainView::grass_lift).
    void upload_lift() {
        auto& d = land.grass_lift_dirty;
        if (d[2] < d[0] || d[3] < d[1])
            return;
        const auto pitch = static_cast<unsigned>(land.grass_size() + 1);
        if (lift_pitch != pitch) {
            create_lift(pitch);
            d = {0, 0, static_cast<int>(pitch) - 1, static_cast<int>(pitch) - 1};
        }
        auto destination = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        destination.texture = land_lift->texture;
        destination.origin = {static_cast<unsigned>(d[0]), static_cast<unsigned>(d[1]), 0};
        const WGPUExtent3D extent{static_cast<unsigned>(d[2] - d[0] + 1), static_cast<unsigned>(d[3] - d[1] + 1), 1};
        auto layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
        layout.offset = (static_cast<std::size_t>(d[1]) * pitch + d[0]) * sizeof(float);
        layout.bytesPerRow = pitch * sizeof(float);
        layout.rowsPerImage = extent.height;
        wgpuQueueWriteTexture(gpu.queue(), &destination, land.grass_lift.data(), land.grass_lift.size() * sizeof(float),
                              &layout, &extent);
        d = {0, 0, -1, -1};
    }
    // The land changed: the plants look their ground heights up again.
    void drop_plant_samples() {
        for (auto& model : models)
            model.plant_samples.clear();
    }
    EffectImage& effect_image(FourCC id) {
        auto [entry, inserted] = effect_images.try_emplace(id);
        if (inserted && id.value >= effect_land_edge) {
            if (scene.environment)
                if (const auto edge = load_edge_texture(*catalog, *scene.environment, terrain.tileset)) {
                    entry->second.header = edge->header;
                    entry->second.texture = gpu.upload(edge->image);
                    entry->second.group = group(entry->second.texture, true);
                }
        } else if (inserted && id.value >= effect_land_tile) {
            const auto cell = id.value - effect_land_tile;
            if (cell < terrain.tiles.size()) {
                const auto layer = !terrain.scar_layers.empty() && terrain.scar_layers[cell]
                                       ? terrain.scar_layers[cell]
                                       : terrain.tiles[cell];
                const auto* tile = layer < 256 ? (materials.tiles[layer] ? &*materials.tiles[layer] : nullptr)
                                   : layer - 256 < materials.scars.size() ? &materials.scars[layer - 256]
                                                                          : nullptr;
                if (tile) {
                    auto& header = entry->second.header;
                    header.width = header.frame_width = tile->mipmaps[0].width;
                    header.height = header.frame_height = tile->mipmaps[0].height;
                    header.frames = 1;
                    entry->second.texture = gpu.upload(tile->mipmaps[0]);
                    entry->second.group = group(entry->second.texture, true);
                }
            }
        } else if (inserted && id.value) {
            if (const auto location = catalog->find_chunk(FourCC::from_text("TXTR"), id)) {
                entry->second.header = decode_texture_header(catalog->read(*location));
                entry->second.texture = gpu.upload(load_texture(*catalog, *location));
                entry->second.group = group(entry->second.texture, true);
            }
        }
        return entry->second;
    }
    WGPUBindGroup effect_group(WGPUTextureView view) const {
        if (!view)
            return land_group;
        for (const auto& [id, image] : effect_images)
            if (image.texture && image.texture->view == view)
                return image.group;
        throw Error("Effect texture owner is missing");
    }
    static XMFLOAT4X4 world(const ObjectMotion& motion, float scale = 1) {
        const auto& m = motion.orientation;
        const auto& v = motion.position;
        return {m[0] * scale, m[2] * scale, m[1] * scale, 0, m[6] * scale, m[8] * scale, m[7] * scale, 0,
                m[3] * scale, m[5] * scale, m[4] * scale, 0, v.x,          v.z,          v.y,          1};
    }
    void update_mesh(Model& model, const Mesh& mesh) {
        if (mesh.materials != model.signatures)
            throw Error("Dynamic WebGPU model materials changed");
        const auto bytes = mesh.vertices.size() * sizeof(Vertex);
        if (bytes > model.vertex_bytes) {
            model.vertex_bytes = bytes * 2;
            model.vertices = buffer(model.vertex_bytes, WGPUBufferUsage_Vertex);
        }
        if (bytes)
            wgpuQueueWriteBuffer(gpu.queue(), model.vertices, 0, mesh.vertices.data(), bytes);
        if (model.topology != mesh.indices || model.triangle_materials != mesh.triangle_materials) {
            ModelAsset source;
            source.mesh = mesh;
            source.textures.resize(mesh.materials.size());
            Mesh grouped;
            const auto ranges = renderer_shared::group_model(source, grouped);
            const auto index_bytes = grouped.indices.size() * 4;
            if (index_bytes > model.index_bytes) {
                model.index_bytes = index_bytes * 2;
                model.indices = buffer(model.index_bytes, WGPUBufferUsage_Index);
            }
            if (index_bytes)
                wgpuQueueWriteBuffer(gpu.queue(), model.indices, 0, grouped.indices.data(), index_bytes);
            for (std::size_t i = 0; i < ranges.size(); ++i)
                model.materials[i].range = ranges[i];
            model.topology = mesh.indices;
            model.triangle_materials = mesh.triangle_materials;
        }
    }
    void filter(int value) {
        if (texture_filter == value)
            return;
        texture_filter = value;
        clamp = image_sampler(value, false);
        wrap = image_sampler(value, true);
        land_group = group(white, false);
        const auto rebind = [&](Model& model) {
            for (auto& material : model.materials)
                material.group = group(material.texture, true);
        };
        for (auto& model : models)
            rebind(model);
        if (sky)
            rebind(*sky);
        for (auto& [id, image] : effect_images)
            if (image.texture)
                image.group = group(image.texture, true);
    }
    // As the desktop's sync_decorations.
    void sync_decorations(const Camera& camera) {
        if (!festive || !remastered) {
            if (std::exchange(decorated, false))
                for (auto& model : decorations)
                    model.worlds.clear();
            return;
        }
        if (decorations.empty()) {
            decor.load();
            for (const auto& source : decor.models()) {
                decorations.push_back(scene_model(source, source.asset));
                decorations.back().bound(source.asset.mesh.vertices);
                decorations.back().bounded = true;
            }
        }
        const auto& match = simulation->match();
        const bool moved = decor.update(scene, match);
        if (!std::exchange(decorated, true) || moved)
            for (std::size_t i = 0; i < decorations.size(); ++i) {
                auto& model = decorations[i];
                model.worlds.clear();
                for (const auto& placement : decor.placements()[i])
                    model.worlds.push_back(placed_world(placement));
                model.reveal.assign(model.worlds.size(), 1);
                model.reveal_blend.assign(model.worlds.size(), false);
                model.opacity.assign(model.worlds.size(), 1);
            }
        decor.append(scene, match, camera,
                     [&](FourCC id) {
                         const auto& image = effect_image(id);
                         return EffectTexture{image.header, image.texture ? image.texture->view : nullptr};
                     },
                     effect_batches, lights);
    }
    static XMFLOAT4X4 placed_world(const Placement& placement) {
        const float k = placement.scale, c = std::cos(placement.yaw) * k, s = std::sin(placement.yaw) * k;
        const auto& at = placement.position;
        return {c, 0, s, 0, 0, k, 0, 0, -s, 0, c, 0, at.x, at.y, at.z, 1};
    }
    void sync_models() {
        simulation->prepare_models();
        animated = 0;
        scene_models.resize(std::max(scene_models.size(), scene.models.size()), SIZE_MAX);
        scene_twins.resize(scene_models.size(), SIZE_MAX);
        for (std::size_t i = 0; i < scene.models.size(); ++i) {
            auto& source = scene.models[i];
            if (scene_models[i] == SIZE_MAX) {
                if (source.asset.mesh.indices.empty() && !source.widget_field && !source.character &&
                    !source.summon)
                    continue;
                scene_models[i] = models.size();
                models.push_back(scene_model(source, source.asset));
            }
            if (scene_twins[i] == SIZE_MAX) {
                // A replacement model gets its own batch for the Remastered Look; the original then draws only in
                // the Classic Look. Both share the placements.
                const auto* replacement = source.look_mode ? nullptr
                    : source.character ? (source.character->remastered ? &source.character->remastered->glb.asset : nullptr)
                    : source.summon || source.soul || source.widget_field ? nullptr : source.remastered_asset.get();
                if (replacement && !replacement->mesh.indices.empty()) {
                    models[scene_models[i]].look_mode = 1;
                    auto twin = scene_model(source, *replacement);
                    twin.bound(replacement->mesh.vertices); // A skinned one is fitted again to each pose.
                    twin.bounded = true;
                    twin.look_mode = 2;
                    scene_twins[i] = models.size();
                    models.push_back(std::move(twin));
                }
            }
            auto& target = models[scene_models[i]];
            target.visible = source.visible;
            target.reveal = source.reveal;
            target.worlds.clear();
            for (const auto& placement : source.placements)
                target.worlds.push_back(placed_world(placement));
            target.opacity.assign(target.worlds.size(), 1);
            target.texture_override.reset();
            target.grayscale = false;
            if (source.character) {
                auto& character = *source.character;
                auto* actor = character.object;
                target.visible.assign(1, actor && !(actor->state_flags & MatchObject::removed_flag));
                if (actor) {
                    target.worlds.assign(1, world(simulation->match().presented(*actor)));
                    target.opacity.assign(
                        1, static_cast<unsigned>((1.0 - double(actor->fade) * actor->fade) * 255) / 255.f);
                    target.grayscale = actor->grayscale;
                    if (actor->texture_override.value)
                        target.texture_override = effect_image(actor->texture_override).texture;
                    if (actor->clip() && target.revision != actor->pose_revision()) {
                        const auto& body = *character.body;
                        update_mesh(target, saxs_mesh(body.model, body.descriptor, *character.topology,
                                                      actor->model_pose()));
                        target.revision = actor->pose_revision();
                    }
                    // The replacement is skinned only while it is drawn; switching looks re-skins the current pose.
                    if (scene_twins[i] != SIZE_MAX && remastered && actor->clip() &&
                        models[scene_twins[i]].revision != actor->pose_revision()) {
                        auto& twin = models[scene_twins[i]];
                        SaxsPose scratch;
                        character.remastered->pose(actor->replacement_pose(scratch), skinned_vertices);
                        twin.bound(skinned_vertices);
                        wgpuQueueWriteBuffer(gpu.queue(), twin.vertices, 0, skinned_vertices.data(),
                                             std::min(twin.vertex_bytes, skinned_vertices.size() * sizeof(Vertex)));
                        twin.revision = actor->pose_revision();
                    }
                    ++animated;
                }
            }
            if (source.soul && !source.asset.textures.empty()) {
                // Drawn between ticks like the other objects; a bundle's ring offset rides along.
                if (const auto* soul = source.soul_object; soul && !target.worlds.empty()) {
                    const auto shown = simulation->match().presented(*soul).position;
                    const auto& now = soul->motion.position;
                    auto& w = target.worlds.front();
                    w._41 += shown.x - now.x;
                    w._42 += shown.z - now.z;
                    w._43 += shown.y - now.y;
                }
                auto mesh = soul_mesh(*source.soul, source.asset.textures.front()->header);
                // FLAG generates geometry only; its instance retains the soul material and texture.
                mesh.materials = source.asset.mesh.materials;
                update_mesh(target, mesh);
                ++animated;
            }
            if (source.spell_visual) {
                const auto* spell = source.spell_visual->object;
                target.visible.assign(1, spell && !(spell->state_flags & MatchObject::removed_flag));
                if (spell) {
                    target.worlds.assign(1, world(simulation->match().presented(*spell), spell->model_scale));
                    if (spell->effect == SpellActor::Effect::death)
                        target.opacity.assign(1, std::clamp(spell->cast_alpha * 2, 0.f, 1.f));
                    const auto& geometry = source.asset.geometry;
                    if (!geometry.frames.empty() && target.frame != spell->model_frame) {
                        const float frame =
                            std::clamp(spell->model_frame, 0.f, float(geometry.frames.size() - 1));
                        const auto from = static_cast<unsigned>(frame);
                        update_mesh(target,
                                    geometry.sample(from,
                                                    std::min(from + 1, unsigned(geometry.frames.size() - 1)),
                                                    frame - from));
                        target.frame = spell->model_frame;
                    }
                    ++animated;
                }
            }
            if (source.summon) {
                auto& summon = *source.summon;
                const auto* spell = summon.object;
                const bool echo = spell && spell->effect == SpellActor::Effect::speedup_echo;
                target.visible.assign(1, spell && !(spell->state_flags & MatchObject::removed_flag) &&
                                             (!echo || !spell->echo.hidden));
                if (spell) {
                    target.worlds.assign(1, world(simulation->match().presented(*spell)));
                    target.opacity.assign(1, std::clamp(int(spell->cast_alpha * 255), 0, 255) / 255.f);
                    const auto* clip = echo ? spell->echo.clip.get() : summon.clip.get();
                    const auto revision = echo ? spell->echo.revision : 1;
                    if (clip && target.revision != revision) {
                        const auto& body = *summon.body;
                        update_mesh(target, saxs_mesh(body.model, body.descriptor, *summon.topology,
                                                      saxs_pose(body.model, clip->animation,
                                                                echo ? float(spell->echo.frame) : 0)));
                        target.revision = revision;
                    }
                    ++animated;
                }
            }
        }
        for (const auto& spawn : scene.spawns)
            if (spawn.kind == MapScene::Spawn::Kind::building && spawn.object) {
                const auto& actor = static_cast<const BuildingActor&>(*spawn.object);
                for (unsigned state = 0; state < 3; ++state)
                    if (spawn.state_models[state] != SIZE_MAX) {
                        const auto mapped = scene_models[spawn.state_models[state]];
                        if (mapped != SIZE_MAX)
                            models[mapped].worlds.at(spawn.state_placements[state]) =
                                world(simulation->match().presented(actor), actor.model_scale);
                    }
            }
        for (std::size_t i = 0; i < scene_twins.size(); ++i)
            if (scene_twins[i] != SIZE_MAX) {
                const auto& original = models[scene_models[i]];
                auto& twin = models[scene_twins[i]];
                twin.worlds = original.worlds;
                twin.visible = original.visible;
                twin.reveal = original.reveal;
                twin.opacity = original.opacity;
                twin.texture_override = original.texture_override;
                twin.grayscale = original.grayscale;
            }
        if (!remastered && sky && sky_uploaded != simulation->match().clock().total) {
            const auto mesh = sky_mesh(*scene.environment, sky_textures, sky_state);
            const auto bytes = mesh.vertices.size() * sizeof(Vertex);
            if (bytes <= sky->vertex_bytes && bytes)
                wgpuQueueWriteBuffer(gpu.queue(), sky->vertices, 0, mesh.vertices.data(), bytes);
            sky_uploaded = simulation->match().clock().total;
        }
    }
};
WebSceneRenderer::WebSceneRenderer(WebGpuContext& gpu) : impl_(std::make_unique<Impl>(gpu)) {}
WebSceneRenderer::~WebSceneRenderer() = default;
void WebSceneRenderer::load(const ResourceCatalog& catalog, const Archive& map,
                            std::span<const SkirmishSlot> session, bool campaign,
                            std::optional<std::uint32_t> seed, const Character* character) {
    auto& p = *impl_;
    p.catalog = &catalog;
    p.terrain = Terrain::load(map);
    p.materials = TerrainMaterials::load(catalog, p.terrain.tileset);
    auto& materials = p.materials;
    materials.create_tile_map(p.terrain);
    materials.validate(p.terrain);
    p.scene = MapScene::compose(catalog, map, p.terrain);
    p.land.set_clearings(p.scene.clearings);
    apply_scars(catalog, map, p.terrain, materials, p.scene.unresolved);
    std::vector<SkirmishSlot> players;
    if (campaign)
        players = {{SkirmishSlot::Kind::local, FourCC::from_text("cwe2"), 1}};
    else if (!session.empty())
        players.assign(session.begin(), session.end());
    else if (!p.scene.wizards) { // As the desktop: slot 1 is the player, every other listed slot a computer.
        for (unsigned slot = 1; slot <= 5; ++slot)
            if (std::ranges::any_of(p.scene.sides, [&](const SideDefinition& side) {
                    const auto nibble = side.flags & 0xf ? side.flags & 0xf : (side.flags & 0x20 ? 1u : 0u);
                    return nibble == slot;
                }))
                players.resize(slot, {SkirmishSlot::Kind::computer, FourCC::from_text("cwd0"), 0});
        if (!players.empty())
            players.front() = {SkirmishSlot::Kind::local, FourCC::from_text("cwe2"), 1};
    }
    if (seed)
        p.random.state = *seed;
    p.simulation = std::make_unique<SceneMatch>(p.scene, p.terrain, p.random, &materials, &catalog, players,
                                                campaign, character);
    for (const auto& change : p.simulation->tile_changes()) {
        materials.release_scar(p.terrain, change.cell);
        p.terrain.tiles.at(change.cell) = change.tile;
    }
    p.applied_tiles = p.simulation->tile_changes().size();
    p.land_revision = p.simulation->match().terrain_revision;
    bake_terrain_lighting(p.terrain, materials, p.scene, map, catalog);
    p.land.update_tiles(materials, {});
    p.land.reset(p.terrain);
    p.fallback_count = 0;
    if (!p.land.lod) {
        const auto mesh = p.terrain.mesh(true);
        p.land_vertices =
            p.buffer(mesh.vertices.size() * sizeof(Vertex), WGPUBufferUsage_Vertex, mesh.vertices.data());
        p.fallback_indices = p.buffer(mesh.indices.size() * 4, WGPUBufferUsage_Index, mesh.indices.data());
        p.fallback_count = static_cast<unsigned>(mesh.indices.size());
    }
    const unsigned layers = 256 + static_cast<unsigned>(materials.scars.size());
    p.tiles = p.array_texture(64, 256 + materials.scar_limit, 7);
    for (unsigned tile = 0; tile < layers; ++tile)
        for (unsigned mip = 0; mip < 7; ++mip) {
            const auto* source = tile < 256 ? (materials.tiles[tile] ? &*materials.tiles[tile] : nullptr)
                                            : &materials.scars[tile - 256];
            const auto size = 64u >> mip;
            p.write_texture(p.tiles, tile, mip, size,
                            source ? source->mipmaps[mip].rgba
                                   : std::vector<std::uint32_t>(size * size, 0xff000000));
        }
    const auto mips = renderer_shared::detail_mips(materials);
    p.details = p.array_texture(256, static_cast<unsigned>(mips.size() / 9), 9);
    for (unsigned i = 0; i < mips.size(); ++i)
        p.write_texture(p.details, i / 9, i % 9, 256u >> (i % 9), mips[i]);
    const auto slots = renderer_shared::terrain_slots(materials);
    p.slots = p.buffer(sizeof(slots), WGPUBufferUsage_Uniform, slots.data());
    p.windows = p.array_texture(256, 6, 1);
    p.edge = p.white;
    p.has_edge = false;
    if (p.scene.environment)
        if (const auto edge = load_edge_texture(catalog, *p.scene.environment, p.terrain.tileset)) {
            p.edge = p.model_texture(*edge);
            p.has_edge = true;
        }
    p.land_group = p.group(p.white, false);
    p.models.clear();
    p.scene_models.clear();
    p.scene_twins.clear();
    p.decor.reset();
    p.sky.reset();
    p.sky_textures = {};
    p.sky_videos = {};
    p.sky_video_time = {};
    p.sky_uploaded = UINT64_MAX;
    p.sync_models();
}
void WebSceneRenderer::reload_replacements() {
    auto& p = *impl_;
    if (!p.simulation)
        return;
    p.simulation->reload_replacements();
    for (std::size_t i = 0; i < p.scene_twins.size(); ++i)
        if (auto& twin = p.scene_twins[i]; twin != SIZE_MAX) {
            p.models[twin] = {}; // No placements: nothing to draw. sync_models adds the new ones.
            p.models[p.scene_models[i]].look_mode = p.scene.models[i].look_mode;
            twin = SIZE_MAX;
        }
    p.decor.reset(); // Its lights follow the drawn models.
}
void WebSceneRenderer::options(const GameOptions& options, float fps) {
    auto& p = *impl_;
    p.detail = p.detail_control.update(fps, options.detail_target(),
                                       options.value(FourCC::from_text("gdet")), ticks() <= 10);
    widgets = options.value(FourCC::from_text("widj")) != 0;
    terrain_detail = options.value(FourCC::from_text("bmap")) ? 2 : options.value(FourCC::from_text("dmap")) ? 1 : 0;
    p.filter(options.value(FourCC::from_text("tfil")));
    auto& match = p.simulation->match();
    match.projectile_friendly_fire = options.value(FourCC::from_text("ffir")) != 0;
    match.interpolate = options.value(FourCC::from_text("smth")) != 0;
    p.shake_enabled = options.value(FourCC::from_text("shak")) != 0;
    const bool remastered = options.value(FourCC::from_text("rmst")) != 0;
    if (p.remastered != remastered) {
        p.remastered = remastered;
        p.sky.reset();
        p.sky_textures = {};
        p.sky_videos = {};
        p.sky_video_time = {};
        p.sky_uploaded = UINT64_MAX;
    }
    p.festive = christmas || options.value(FourCC::from_text("fest")) != 0;
    match.friendly_damage_scale = static_cast<std::uint8_t>(options.value(FourCC::from_text("fdam")));
}
void WebSceneRenderer::advance(float seconds, bool single_step) {
    auto& p = *impl_;
    if (!p.simulation || (paused && !single_step))
        return;
    auto& match = p.simulation->match();
    const int ticks = single_step ? match.tick(1) : match.advance(seconds * 60);
    p.sky_state.advance(ticks);
    for (unsigned slot = 0; slot < 5; ++slot) {
        auto& clip = p.sky_videos[slot];
        if (!clip)
            continue;
        Image image;
        if (!advance_movie(clip, discover_game_dir({}) / p.scene.environment->sky_videos[slot],
                           p.sky_video_time[slot], seconds, image))
            continue;
        if (p.sky)
            for (unsigned material = 0; material < p.sky->signatures.size(); ++material)
                if (p.sky->signatures[material].texture.value == 0x736b7930u + slot)
                    p.gpu.update(*p.sky->materials[material].texture, image);
    }
    // Audio queues are consumed by the frontend after the tick.
    if (p.shake_enabled)
        for (const auto& request : match.shake_requests)
            p.shake.request(p.shake_eye, request.position, request.amplitude, request.radius);
    match.shake_requests.clear();
    p.shake.update(ticks);
    for (const auto& object : match.objects()) {
        if (auto* actor = dynamic_cast<CreatureActor*>(object.get())) {
            actor->spell_requests.clear();
            actor->death_requests.clear();
            actor->fall_damage.clear();
            std::erase_if(actor->combat_requests, [](const auto& request) {
                return request.kind != CreatureActor::CombatRequest::Kind::sound &&
                       request.kind != CreatureActor::CombatRequest::Kind::idle_sound;
            });
            actor->burn_requests.clear();
            actor->order_requests.clear();
            actor->credit_requests.clear();
            actor->level_requests.clear();
            actor->grant_requests.clear();
            actor->cast_visual_requests.clear();
        }
        if (auto* building = dynamic_cast<BuildingActor*>(object.get())) {
            building->death_requests.clear();
        }
    }
    const bool replaced = std::exchange(p.land_replaced, false);
    const bool changed =
        apply_terrain_changes(*p.catalog, *p.simulation, p.terrain, p.materials, p.applied_tiles, p.scars) ||
        replaced;
    if (changed) {
        // Only the scar layers whose texels changed are written again (the array holds the whole pool).
        for (const auto tile : p.land.update_tiles(p.materials, p.terrain, false))
            for (unsigned mip = 0; mip < 7; ++mip) {
                const auto* source = tile < 256
                                         ? (p.materials.tiles[tile] ? &*p.materials.tiles[tile] : nullptr)
                                         : &p.materials.scars[tile - 256];
                if (source)
                    p.write_texture(p.tiles, static_cast<unsigned>(tile), mip, 64u >> mip, source->mipmaps[mip].rgba);
            }
        // Falling land blocks look their cells' textures up again (scars move layers).
        std::erase_if(p.effect_images, [](const auto& entry) {
            return entry.first.value >= effect_land_tile && entry.first.value < effect_land_edge;
        });
    }
    if (changed || p.land_revision != match.terrain_revision) {
        p.land_revision = match.terrain_revision;
        p.drop_plant_samples();
        if (!p.land.refresh(p.terrain))
            p.land.reset(p.terrain);
        if (!p.land.lod) {
            const auto mesh = p.terrain.mesh(true);
            p.land_vertices =
                p.buffer(mesh.vertices.size() * sizeof(Vertex), WGPUBufferUsage_Vertex, mesh.vertices.data());
            p.fallback_indices =
                p.buffer(mesh.indices.size() * 4, WGPUBufferUsage_Index, mesh.indices.data());
            p.fallback_count = static_cast<unsigned>(mesh.indices.size());
        }
    }
}
void WebSceneRenderer::prepare(const Camera& camera, unsigned width, unsigned height) {
    auto& p = *impl_;
    p.draws.clear();
    p.shadows = false;
    const auto* hud_player = std::exchange(p.hud_player, nullptr);
    if (!width || !height)
        return;
    const CpuTimer draw_timer{p.cpu_draw};
    ++p.timed_frames;
    // Options are applied after load. Build only the selected sky on first draw
    // and rebuild it when the player switches looks.
    if (p.scene.environment && !p.sky) {
        ModelAsset sky;
        if (p.remastered) {
            sky = procedural_sky();
        } else {
            std::array<Image, 5> frames;
            for (unsigned slot = 0; slot < 5; ++slot)
                if (!p.scene.environment->sky_videos[slot].empty()) {
                    p.sky_videos[slot] = std::make_unique<VideoClip>(discover_game_dir({}) /
                                                                     p.scene.environment->sky_videos[slot]);
                    p.sky_videos[slot]->next(frames[slot]);
                }
            p.sky_textures = load_sky_textures(*p.catalog, *p.scene.environment, p.terrain.tileset, frames);
            for (unsigned slot = 0; slot < 5; ++slot)
                if (p.sky_videos[slot] && p.sky_textures[slot])
                    p.sky_textures[slot]->header.flags |= 0x18;
            sky = build_sky(*p.scene.environment, p.sky_textures, p.sky_state);
        }
        if (!sky.mesh.indices.empty()) {
            p.sky = p.model(sky);
            p.sky->worlds.push_back(identity());
        }
    }
    p.sync_models();
    p.effect_batches.clear();
    p.lights.clear();
    if (effects && !p.remastered) // The Remastered Look's sun shadows replace the native blob shadows.
        append_creature_shadows(p.simulation->match(), camera, p.detail, p.effect_batches);
    if (p.remastered)
        update_weather_look(p.weather, p.simulation->match());
    else
        p.weather = {};
    p.sync_decorations(camera); // Before the effects, so smoke and spells cover the bulbs.
    if (effects)
        append_match_effects(
            p.simulation->match(), camera,
            [&](FourCC id) {
                const auto& image = p.effect_image(id);
                return EffectTexture{image.header, image.texture ? image.texture->view : nullptr};
            },
            p.effect_batches, p.lights, p.remastered);
    if (effects && !p.order_markers.empty()) {
        const auto& image = p.effect_image(FourCC::from_text("aura"));
        if (image.texture)
            for (const auto& marker : p.order_markers) {
                ParticleBatch batch;
                batch.flags = 0x1a012009;
                batch.texture = image.texture->view;
                batch.mesh = order_marker_mesh(marker, image.header,
                                               {camera.position.x, camera.position.z, camera.position.y});
                p.effect_batches.push_back(std::move(batch));
            }
    }
    const auto eye = XMVectorSet(camera.position.x, camera.position.y, camera.position.z, 1);
    const auto direction = XMVectorSet(std::sin(camera.yaw) * std::cos(camera.pitch), std::sin(camera.pitch),
                                       std::cos(camera.yaw) * std::cos(camera.pitch), 0);
    const auto view = XMMatrixLookToLH(eye, direction, XMVectorSet(0, 1, 0, 0));
    const float aspect = float(height) / width, half_width = 45 * std::min(1.f, .75f / aspect),
                half_height = 45 * std::min(aspect, .75f);
    const float near = .1f, tw = std::tan(XMConvertToRadians(half_width)) * near,
                th = std::tan(XMConvertToRadians(half_height)) * near;
    p.view_tan[0] = tw / near;
    p.view_tan[1] = th / near;
    p.shake_eye = {camera.position.x, camera.position.z, camera.position.y};
    auto centre = camera.centre_offset;
    if (p.shake_enabled) {
        const auto shake = p.shake.offset(p.shake_random);
        centre = {centre.x + shake.x, centre.y + shake.y};
    } else
        p.shake = {};
    // The view centre moves by whole pixels, as in the D3D11 renderer.
    const float sx = centre.x * 2 * tw / float(width), sy = centre.y * 2 * th / float(height);
    // Reversed-Z float depth as in the D3D11 renderer (z' = w - z: 1 at the near plane, 0 at the far plane).
    const auto projection = XMMatrixPerspectiveOffCenterLH(-tw - sx, tw - sx, -th + sy, th + sy, near, 30000) *
                            XMMATRIX(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, 0, 0, 0, 1, 1);
    Constants c{};
    // WGSL matrices consume the stored row vectors as columns: M * v equals D3D's v * M.
    XMStoreFloat4x4(&c.view_projection, view * projection);
    c.world = identity();
    c.eye = {camera.position.x, camera.position.y, camera.position.z, 1};
    auto& points = p.points;
    points.clear();
    for (const auto& light : p.lights) {
        if (!light.enabled || !(light.outer > 0) || !(light.intensity > 0))
            continue;
        const auto land = light.for_terrain(
            static_cast<float>(terrain_true_height(p.terrain, light.position.x, light.position.y)));
        const auto position = [](const PointLight& l) {
            return XMFLOAT4{l.position.x, l.position.z, l.position.y, l.outer};
        };
        const auto color = [&p](const PointLight& l) {
            const auto c = renderer_shared::point_colour(l, p.remastered);
            return XMFLOAT4{c.x, c.y, c.z, 0};
        };
        points.push_back({position(light), color(light), position(land), color(land)});
    }
    if (points.size() > p.point_capacity) {
        p.point_capacity = std::max(points.size(), p.point_capacity * 2);
        p.point_buffer = p.buffer(p.point_capacity * sizeof(Impl::PointSource), WGPUBufferUsage_Storage);
        p.frame_dirty = true;
    }
    if (!points.empty())
        wgpuQueueWriteBuffer(p.gpu.queue(), p.point_buffer, 0, points.data(),
                             points.size() * sizeof(Impl::PointSource));
    c.point_options.x = static_cast<unsigned>(points.size());
    XMStoreFloat4(&c.view_dir, XMVector3Normalize(direction));
    if (environment && p.scene.environment) {
        auto e = *p.scene.environment;
        p.simulation->match().weather.fog(e.fog_start, e.fog_end, e.fog_color);
        c.fog = {e.fog_start, e.fog_end, 1, e.fog_mode ? 1.f : 0.f};
        c.view_dir.w = e.fog_density;
        c.fog_color = unpack_color(e.fog_color);
        c.ambient = {e.ambient.x * e.ambient_intensity, e.ambient.y * e.ambient_intensity,
                     e.ambient.z * e.ambient_intensity, 1};
        XMStoreFloat4(&c.sun_direction, XMVector3Normalize(XMVectorSet(e.sun_direction.x, e.sun_direction.z,
                                                                       e.sun_direction.y, 0)));
        c.sun_color = {e.sun_color.x * e.sun_intensity, e.sun_color.y * e.sun_intensity,
                       e.sun_color.z * e.sun_intensity, 1};
        if (p.remastered) {
            const auto fog = renderer_shared::remaster_constants(&p.terrain);
            c.remaster = {fog.enabled, fog.sky, fog.floor, fog.falloff};
            c.weather = {p.weather.wet, p.weather.snow, p.weather.storm, p.weather.flash};
            c.air = {p.weather.snowfall, 0, p.weather.ash, p.weather.ember};
            c.wind = renderer_shared::wind_constants(p.weather);
            const auto& profile = renderer_shared::meadow_profile(renderer_shared::biome_for(p.land.ground_tileset));
            c.wind.y *= profile.wind;
            if (widgets && tuning::grass_density > 0)
                c.grass = {profile.start, profile.full, profile.density, 0};
            // The local wizard parts the grass and plants around it (Renderer::set_foliage_contact).
            const auto& match = p.simulation->match();
            const auto* wizard = match.local_side ? dynamic_cast<const CreatureActor*>(match.local_side->wizard()) : nullptr;
            if (wizard && wizard->alive()) {
                constexpr float radius = 3.8f;
                const auto position = match.presented(*wizard).position;
                c.contact = {position.x, position.z, position.y, 1.f / (radius * radius)};
            }
            const float ground = terrain_height(p.terrain, camera.position.x, camera.position.z);
            XMStoreFloat4x4(&c.shadow_matrix, renderer_shared::sun_shadow_matrix(c.sun_direction, camera, ground));
            c.shadow = renderer_shared::shadow_constants();
            p.shadows = true;
        }
        if (p.sky) {
            auto sky = c;
            if (p.remastered) {
                renderer_shared::sky_profile(sky.windows, p.terrain.tileset, e.map_id);
                sky.remaster.y = 1;
                sky.weather.y = p.weather.snowfall;
            }
            p.append(*p.sky, sky, nullptr);
        }
    }
    p.land.range = p.remastered ? tuning::terrain_detail_range : renderer_shared::detail_range;
    if (p.land.update(camera, half_width, half_height, p.remastered || p.has_edge, p.remastered)) {
        const auto bytes = p.land.lod_faces.size() * sizeof(Vertex);
        if (bytes > p.land_capacity) {
            p.land_capacity = bytes * 2;
            p.land_vertices = p.buffer(p.land_capacity, WGPUBufferUsage_Vertex);
        }
        if (bytes)
            wgpuQueueWriteBuffer(p.gpu.queue(), p.land_vertices, 0, p.land.lod_faces.data(), bytes);
    }
    for (unsigned i = 0; i < 6; ++i) {
        const auto& w = p.land.composed[i];
        c.windows[i] = {w.x * 10.f, w.y * 10.f, w.cells ? 1.f / (w.cells * 10.f) : 0, 0};
        if (p.land.window_dirty[i])
            p.write_texture(p.windows, i, 0, 256, p.land.window_pixels[i]);
    }
    c.windows[0].w = p.land.lod ? 1.f : 0.f;
    c.windows[5].w = float(p.terrain.width);
    // The Remastered Look's wider full-detail mesh keeps the original's detail texture fade.
    const float range = std::min(p.land.land.range, renderer_shared::detail_range);
    c.options = {0, 1, 0, terrain_detail ? range : 0};
    float x = std::cos(camera.yaw) * .5f - std::sin(camera.yaw) * std::cos(camera.pitch);
    float y = -std::sin(camera.yaw) * .5f - std::cos(camera.yaw) * std::cos(camera.pitch);
    if (const float length = std::sqrt(x * x + y * y); length != 0) {
        x *= .70709997f / length;
        y *= .70709997f / length;
    }
    const auto byte = [](float f) { return float(int(f * 127.5f + 128)) / 255; };
    c.bump = {byte(x), byte(y), 218.f / 255, terrain_detail == 2 ? 1.f : 0.f};
    if (p.remastered)
        c.bump = renderer_shared::ground_style(p.land.ground_tileset);
    const float ground = terrain_height(p.terrain, camera.position.x, camera.position.z);
    c.detail_light = {camera.position.x, std::max(camera.position.y, ground + range * .5f), camera.position.z,
                      1};
    if (!p.land.lod_faces.empty())
        p.draws.push_back({p.land_vertices, nullptr, p.land_group, 0x08000000, 0,
                           static_cast<unsigned>(p.land.lod_faces.size()), false, c});
    if (p.fallback_count)
        p.draws.push_back(
            {p.land_vertices, p.fallback_indices, p.land_group, 0x08000000, 0, p.fallback_count, true, c});
    c.options = {};
    Impl::Viewpoint viewpoint{view, view * projection, XMLoadFloat4x4(&c.shadow_matrix), eye, XMVector3Normalize(direction)};
    viewpoint.near_plane = near;
    viewpoint.width = static_cast<float>(width);
    viewpoint.height = static_cast<float>(height);
    // Gribb and Hartmann, row-vector form: column 4 plus or minus column 1 or 2.
    for (int i = 0; i < 4; ++i) {
        const auto& m = c.view_projection;
        auto& plane = viewpoint.planes[i];
        for (int k = 0; k < 4; ++k)
            plane[k] = m.m[k][3] + (i % 2 ? -1.0f : 1.0f) * m.m[k][i / 2];
        const float length = std::sqrt(plane[0] * plane[0] + plane[1] * plane[1] + plane[2] * plane[2]);
        for (auto& value : plane)
            value /= std::max(length, 1e-6f);
    }
    const auto right = XMVector3Normalize(XMVector3Cross(XMVectorSet(0, 1, 0, 0), direction));
    const auto up = XMVector3Cross(direction, right);
    // Souls blend without writing depth, so they draw after every model that does; otherwise vegetation
    // or buildings behind a soul, drawn later, would cover it.
    for (const bool souls : {false, true}) {
        if (!models)
            break;
        if (souls && widgets && p.remastered && tuning::grass_density > 0)
            p.append_grass(camera, c, viewpoint);
        if (!souls && p.decorated)
            for (auto& model : p.decorations)
                p.append(model, c, &viewpoint);
        for (auto& model : p.models) {
            if (model.soul != souls || (model.look_mode == 1 && p.remastered) || (model.look_mode == 2 && !p.remastered))
                continue;
            if (!model.field) {
                if (model.screen_oriented)
                    for (auto& world : model.worlds) {
                        const auto old = XMLoadFloat4x4(&world);
                        XMStoreFloat4x4(&world, XMMATRIX(right, up, XMVector3Normalize(direction), old.r[3]));
                    }
                p.append(model, c, &viewpoint);
                continue;
            }
            if (!widgets || model.materials.empty())
                continue;
            const CpuTimer widget_timer{p.cpu_widgets};
            WidgetField::Extras extras{tuning::widget_range_scale, static_cast<unsigned>(tuning::widget_copies),
                                       tuning::widget_copy_max_height, tuning::widget_copy_spread, true, true,
                                       tuning::widget_min_range, true, true};
            extras.samples = &model.plant_samples;
            // Map space swaps the renderer's Y (height) and Z (map Y).
            for (int i = 0; i < 4; ++i) {
                const auto& plane = viewpoint.planes[i];
                extras.frustum[i] = {plane[0], plane[2], plane[1], plane[3]};
            }
            const auto frame =
                model.field->draw(p.terrain, {camera.position.x, camera.position.z, camera.position.y},
                                  {std::sin(camera.yaw) * std::cos(camera.pitch),
                                   std::cos(camera.yaw) * std::cos(camera.pitch), std::sin(camera.pitch)},
                                  p.detail.minimum, p.lights, p.remastered ? &extras : nullptr);
            p.stat_widget_triangles += static_cast<double>(frame.triangles);
            if (!frame.instances.empty()) {
                p.append_flora(model, frame, c);
                continue;
            }
            if (frame.indices.empty())
                continue;
            p.stream(model.vertices, model.vertex_bytes, WGPUBufferUsage_Vertex, frame.vertices.data(),
                     frame.vertices.size() * sizeof(Vertex));
            p.stream(model.indices, model.index_bytes, WGPUBufferUsage_Index, frame.indices.data(), frame.indices.size() * 4);
            auto base = c;
            base.model_reveal = {0, 0, 1, 0};
            base.options = {1, 0, 0, 1};
            const auto push = [&](unsigned pass, unsigned first, unsigned count, std::uint32_t flags) {
                if (!count)
                    return;
                base.material = {flags, 1, 0, pass};
                p.draws.push_back({model.vertices, model.indices, model.materials[0].group, flags, first, count, true, base});
            };
            push(1, 0, frame.near_indices, model.materials[0].range.flags);
            push(2, frame.near_indices, static_cast<unsigned>(frame.indices.size()) - frame.near_indices, model.fade_flags);
        }
    }
    XMFLOAT3 r{}, u{}, f{};
    XMStoreFloat3(&r, right);
    XMStoreFloat3(&u, up);
    XMStoreFloat3(&f, XMVector3Normalize(direction));
    // Effect batches as draws: `soft` lets blended sprites fade where they meet the scene behind them.
    c.world = identity();
    c.model_reveal = {};
    const auto push_effects = [&](std::span<const ParticleBatch> batches, Buffer& vertices, std::size_t& vertex_bytes,
                                  Buffer& indices, std::size_t& index_bytes, bool soft) {
        const auto geometry = renderer_shared::expand_particles(batches, camera, {r.x, r.y, r.z}, {u.x, u.y, u.z},
                                                                {f.x, f.y, f.z}, near);
        p.stream(vertices, vertex_bytes, WGPUBufferUsage_Vertex, geometry.vertices.data(),
                 geometry.vertices.size() * sizeof(Vertex));
        p.stream(indices, index_bytes, WGPUBufferUsage_Index, geometry.indices.data(), geometry.indices.size() * 4);
        for (const auto& range : geometry.ranges) {
            const auto flags = renderer_shared::effect_flags(range.batch->flags);
            c.options = {range.batch->texture ? 1.f : 0.f, 0,
                         soft && renderer_shared::soft_particles(*range.batch, flags) ? 1.f : 0.f, 1};
            c.air.y = !p.remastered                                    ? 0.f
                      : range.batch->look == ParticleBatch::Look::lava ? 4.f
                                                                       : static_cast<float>(range.batch->weather);
            c.material = {flags, 1, 1, 0}; // Unlit and unfogged like the sky: particle colours are final.
            p.draws.push_back({vertices, indices, p.effect_group(static_cast<WGPUTextureView>(range.batch->texture)),
                               flags | 0x08000000u, range.first, range.count, true, c});
        }
        return geometry.indices.size() / 3;
    };
    p.first_particle_draw = p.draws.size();
    p.particle_count = push_effects(p.effect_batches, p.effect_vertices, p.effect_vertex_capacity, p.effect_indices,
                                    p.effect_index_capacity, p.remastered);
    // Unit HUDs draw after the remastered post passes (render), so its occlusion, grade and tone map leave them
    // as plain as the original's; they still test against this frame's depth.
    p.first_hud_draw = p.draws.size();
    if (hud_player) {
        const auto& arrow = p.effect_image(FourCC::from_text("sarr"));
        const auto huds = unit_hud_batches(*hud_player, p.simulation->match(),
                                           GameplayView(camera.position, camera.yaw, camera.pitch, width, height),
                                           {arrow.header, arrow.texture ? arrow.texture->view : nullptr});
        push_effects(huds, p.hud_vertices, p.hud_vertex_bytes, p.hud_indices, p.hud_index_bytes, false);
    }
    p.resize(width, height);
    const auto bytes = p.draws.size() * constant_stride;
    if (bytes > p.uniform_capacity || !p.uniform.value) {
        p.uniform_capacity = std::max(bytes * 2, constant_stride);
        p.uniform = p.buffer(p.uniform_capacity, WGPUBufferUsage_Uniform);
        p.frame_dirty = true;
    }
    if (p.frame_dirty || !p.frame_group.value) {
        WGPUBindGroupEntry entries[7]{};
        entries[0].binding = 0;
        entries[0].buffer = p.uniform;
        entries[0].size = sizeof(Constants);
        entries[1].binding = 1;
        entries[1].buffer = p.slots;
        entries[1].size = 1024;
        entries[2].binding = 2;
        entries[2].buffer = p.point_buffer;
        entries[2].size = p.point_capacity * 64;
        entries[3].binding = 3;
        entries[3].textureView = p.depth_copy->view;
        entries[4].binding = 4;
        entries[4].textureView = p.shadow_map->view;
        entries[5].binding = 5;
        entries[5].sampler = p.shadow_sampler;
        entries[6].binding = 6;
        entries[6].textureView = p.land_lift->view;
        auto descriptor = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
        descriptor.layout = p.frame_layout;
        descriptor.entryCount = 7;
        descriptor.entries = entries;
        p.frame_group = wgpuDeviceCreateBindGroup(p.gpu.device(), &descriptor);
        // The shadow pass cannot bind the map it draws into.
        entries[4].textureView = p.shadow_stand_in->view;
        p.shadow_frame_group = wgpuDeviceCreateBindGroup(p.gpu.device(), &descriptor);
        p.frame_dirty = false;
    }
    p.constants.resize(bytes);
    for (std::size_t i = 0; i < p.draws.size(); ++i)
        std::memcpy(p.constants.data() + i * constant_stride, &p.draws[i].constants, sizeof(Constants));
    if (bytes)
        wgpuQueueWriteBuffer(p.gpu.queue(), p.uniform, 0, p.constants.data(), bytes);
    if (p.remastered)
        p.write_post(environment && p.scene.environment ? &*p.scene.environment : nullptr);
}
void WebSceneRenderer::render(WGPUCommandEncoder encoder, WGPUTextureView target) {
    auto& p = *impl_;
    const CpuTimer draw_timer{p.cpu_draw};
    // One draw with its pipeline bound; `i` places its constants.
    const auto submit = [&p](WGPURenderPassEncoder pass, std::size_t i, WGPUBindGroup frame) {
        const auto& draw = p.draws[i];
        const auto offset = static_cast<std::uint32_t>(i * constant_stride);
        wgpuRenderPassEncoderSetBindGroup(pass, 0, frame, 1, &offset);
        wgpuRenderPassEncoderSetBindGroup(pass, 1, draw.group, 0, nullptr);
        wgpuRenderPassEncoderSetVertexBuffer(pass, 0, draw.vertices, 0, WGPU_WHOLE_SIZE);
        if (draw.instances)
            wgpuRenderPassEncoderSetVertexBuffer(pass, 1, draw.instances, 0, WGPU_WHOLE_SIZE);
        if (draw.indexed) {
            wgpuRenderPassEncoderSetIndexBuffer(pass, draw.indices,
                                                draw.compact ? WGPUIndexFormat_Uint16 : WGPUIndexFormat_Uint32, 0,
                                                WGPU_WHOLE_SIZE);
            wgpuRenderPassEncoderDrawIndexed(pass, draw.count, draw.instance_count, draw.first, draw.base_vertex,
                                             draw.instance_first);
        } else
            wgpuRenderPassEncoderDraw(pass, draw.count, 1, draw.first, 0);
    };
    if (p.shadows) {
        // Remastered sun shadows: the scene's casters (not the sky, unlit layers or particles) from the sun.
        auto shadow_depth = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
        shadow_depth.view = p.shadow_map->view;
        shadow_depth.depthLoadOp = WGPULoadOp_Clear;
        shadow_depth.depthStoreOp = WGPUStoreOp_Store;
        shadow_depth.depthClearValue = 1;
        auto shadow_descriptor = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
        shadow_descriptor.depthStencilAttachment = &shadow_depth;
        const auto pass = wgpuCommandEncoderBeginRenderPass(encoder, &shadow_descriptor);
        const auto casters = std::min(p.first_particle_draw, p.draws.size());
        for (std::size_t i = 0; i < casters; ++i) {
            const auto& draw = p.draws[i];
            if (!renderer_shared::casts_shadow(draw.flags) || draw.constants.material.z != 0 || draw.shadowless ||
                (draw.constants.material.y == 0 && tuning::terrain_shadows <= 0)) // Land.
                continue;
            wgpuRenderPassEncoderSetPipeline(pass, p.pipeline(0, false, draw.instances != nullptr, true));
            submit(pass, i, p.shadow_frame_group);
            ++p.caster_count;
        }
        wgpuRenderPassEncoderEnd(pass);
        wgpuRenderPassEncoderRelease(pass);
    }
    const bool remastered = p.remastered && !p.bloom.empty();
    auto color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    color.view = remastered ? p.hdr->view : target;
    color.loadOp = WGPULoadOp_Clear;
    color.storeOp = WGPUStoreOp_Store;
    const auto clear = environment && p.scene.environment ? unpack_color(p.scene.environment->sky_color)
                                                          : XMFLOAT4(.015, .02, .03, 1);
    color.clearValue = {clear.x, clear.y, clear.z, clear.w};
    auto depth = WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
    depth.view = p.depth->view;
    depth.depthLoadOp = WGPULoadOp_Clear;
    depth.depthStoreOp = WGPUStoreOp_Store;
    depth.depthClearValue = 0;
    auto descriptor = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    descriptor.colorAttachmentCount = 1;
    descriptor.colorAttachments = &color;
    descriptor.depthStencilAttachment = &depth;
    // Remastered: the scene pass ends before the particles, the depth is copied for the soft particles to
    // read, and a second pass continues on the same targets.
    const auto scene_end = std::min(p.first_hud_draw, p.draws.size());
    const auto split = remastered ? std::min(p.first_particle_draw, scene_end) : p.draws.size();
    const auto draw_range = [&](std::size_t from, std::size_t to, bool half_float) {
        const auto pass = wgpuCommandEncoderBeginRenderPass(encoder, &descriptor);
        for (std::size_t i = from; i < to; ++i) {
            const auto& draw = p.draws[i];
            if (draw.shadow_only)
                continue;
            wgpuRenderPassEncoderSetPipeline(pass, p.pipeline(draw.flags, half_float, draw.instances != nullptr));
            submit(pass, i, p.frame_group);
        }
        wgpuRenderPassEncoderEnd(pass);
        wgpuRenderPassEncoderRelease(pass);
    };
    draw_range(0, split, remastered);
    if (split < scene_end) {
        auto from = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        from.texture = p.depth->texture;
        auto to = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
        to.texture = p.depth_copy->texture;
        const WGPUExtent3D size{p.width, p.height, 1};
        wgpuCommandEncoderCopyTextureToTexture(encoder, &from, &to, &size);
        color.loadOp = WGPULoadOp_Load;
        depth.depthLoadOp = WGPULoadOp_Load;
        draw_range(split, scene_end, true);
    }
    if (!remastered)
        return;
    p.post_chain(encoder, target);
    if (scene_end < p.draws.size()) {
        color.view = target;
        color.loadOp = WGPULoadOp_Load;
        depth.depthLoadOp = WGPULoadOp_Load;
        draw_range(scene_end, p.draws.size(), false);
    }
}
const Terrain& WebSceneRenderer::terrain() const {
    return impl_->terrain;
}
const TerrainMaterials& WebSceneRenderer::materials() const {
    return impl_->materials;
}
WorldSnapshot::Host WebSceneRenderer::snapshot_host(PlayerControl* player) {
    return {player, &impl_->materials, &impl_->applied_tiles};
}
void WebSceneRenderer::land_replaced() {
    impl_->land_replaced = true;
}
void WebSceneRenderer::order_markers(std::span<const PlayerControl::Marker> markers) {
    impl_->order_markers.assign(markers.begin(), markers.end());
}
void WebSceneRenderer::begin_backdrop(unsigned width, unsigned height, std::array<float, 3> clear) {
    auto& p = *impl_;
    if (!p.backdrop_shader.value)
        p.create_backdrop();
    p.resize(width, height);
    p.backdrops.clear();
    p.backdrop_data.clear();
    p.backdrop_views.clear();
    p.backdrop_clear = clear;
}
void WebSceneRenderer::draw_backdrop(const BackdropDraw& draw) {
    auto& p = *impl_;
    if (!draw.mesh || draw.mesh->indices.empty() || p.backdrops.size() == Impl::backdrop_limit)
        return;
    const auto first = static_cast<unsigned>(p.backdrop_data.size());
    for (const auto index : draw.mesh->indices)
        p.backdrop_data.push_back(draw.mesh->vertices[index]);
    const float view[4]{draw.tan_width, draw.tan_height, 2.0f / static_cast<float>(p.width),
                        2.0f / static_cast<float>(p.height)};
    p.backdrop_views.resize((p.backdrops.size() + 1) * Impl::post_stride);
    std::memcpy(p.backdrop_views.data() + p.backdrops.size() * Impl::post_stride, view, sizeof(view));
    p.backdrops.push_back({first, static_cast<unsigned>(draw.mesh->indices.size()), draw.additive,
                           p.backdrop_group(draw.texture ? static_cast<WGPUTextureView>(draw.texture) : p.white->view,
                                            draw.clamp)});
}
void WebSceneRenderer::render_backdrop(WGPUCommandEncoder encoder, WGPUTextureView target) {
    auto& p = *impl_;
    if (p.bloom.empty())
        return;
    p.weather = {}; // The post passes run without a world: neutral grade, no fog.
    p.write_post(nullptr);
    p.stream(p.backdrop_vertices, p.backdrop_vertex_bytes, WGPUBufferUsage_Vertex, p.backdrop_data.data(),
             p.backdrop_data.size() * sizeof(Vertex));
    if (!p.backdrop_views.empty())
        wgpuQueueWriteBuffer(p.gpu.queue(), p.backdrop_uniform, 0, p.backdrop_views.data(), p.backdrop_views.size());
    auto color = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    color.view = p.hdr->view;
    color.loadOp = WGPULoadOp_Clear;
    color.storeOp = WGPUStoreOp_Store;
    color.clearValue = {p.backdrop_clear[0], p.backdrop_clear[1], p.backdrop_clear[2], 1};
    auto descriptor = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    descriptor.colorAttachmentCount = 1;
    descriptor.colorAttachments = &color;
    const auto pass = wgpuCommandEncoderBeginRenderPass(encoder, &descriptor);
    for (std::size_t i = 0; i < p.backdrops.size(); ++i) {
        const auto& draw = p.backdrops[i];
        const auto offset = static_cast<std::uint32_t>(i * Impl::post_stride);
        wgpuRenderPassEncoderSetPipeline(pass, p.backdrop_pipelines[draw.additive]);
        wgpuRenderPassEncoderSetBindGroup(pass, 0, draw.group, 1, &offset);
        wgpuRenderPassEncoderSetVertexBuffer(pass, 0, p.backdrop_vertices, 0, WGPU_WHOLE_SIZE);
        wgpuRenderPassEncoderDraw(pass, draw.count, 1, draw.first, 0);
    }
    wgpuRenderPassEncoderEnd(pass);
    wgpuRenderPassEncoderRelease(pass);
    p.post_chain(encoder, target);
}
std::shared_ptr<WebGpuContext::Texture> WebSceneRenderer::upload_mipmapped(const Image& image) {
    ModelAsset::Texture source;
    source.image = image;
    return impl_->model_texture(source);
}
void WebSceneRenderer::unit_huds(const PlayerControl& player) {
    impl_->hud_player = &player;
}
RenderTimings WebSceneRenderer::timings(bool reset) {
    auto& p = *impl_;
    const double n = std::max(p.timed_frames, 1u);
    RenderTimings result;
    result.frames = p.timed_frames;
    result.cpu_draw = static_cast<float>(p.cpu_draw / n);
    result.cpu_widgets = static_cast<float>(p.cpu_widgets / n);
    result.cpu_grass = static_cast<float>(p.cpu_grass / n);
    result.widget_triangles = static_cast<float>(p.stat_widget_triangles / n);
    result.grass_triangles = static_cast<float>(p.stat_grass_triangles / n);
    result.casters = static_cast<float>(p.caster_count / n);
    if (reset) {
        p.cpu_draw = p.cpu_widgets = p.cpu_grass = 0;
        p.stat_widget_triangles = p.stat_grass_triangles = p.caster_count = 0;
        p.timed_frames = 0;
    }
    return result;
}
Camera WebSceneRenderer::initial_camera() const {
    const auto& p = *impl_;
    Vec3 anchor{p.terrain.width * 5.f, p.terrain.height * 5.f, 0};
    if (!p.scene.building_groups.empty())
        anchor = p.scene.building_groups.front().position;
    Camera result;
    result.position = {anchor.x, terrain_height(p.terrain, anchor.x, anchor.y) + 65, anchor.y - 160};
    result.pitch = -.15f;
    return result;
}
std::size_t WebSceneRenderer::model_count() const {
    return impl_->models.size();
}
std::size_t WebSceneRenderer::triangle_count() const {
    std::size_t total{};
    for (const auto& draw : impl_->draws)
        total += std::size_t{draw.count / 3} * draw.instance_count;
    return total;
}
std::size_t WebSceneRenderer::unresolved_count() const {
    return impl_->scene.unresolved.size();
}
SceneMatch* WebSceneRenderer::simulation() {
    return impl_->simulation.get();
}
std::size_t WebSceneRenderer::particle_count() const {
    return impl_->particle_count;
}
std::size_t WebSceneRenderer::animated_count() const {
    return impl_->animated;
}
std::uint32_t WebSceneRenderer::ticks() const {
    return impl_->simulation ? impl_->simulation->match().clock().match : 0;
}
} // namespace sacrifice
