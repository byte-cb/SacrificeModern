struct Scene {
    view_projection: mat4x4f, world: mat4x4f, options: vec4f, material: vec4u,
    eye: vec4f, fog: vec4f, fog_color: vec4f, ambient: vec4f, sun_direction: vec4f,
    sun_color: vec4f, view_dir: vec4f, bump: vec4f, detail_light: vec4f,
    windows: array<vec4f, 6>, model_reveal: vec4f, point_options: vec4u, remaster: vec4f, weather: vec4f,
    shadow_matrix: mat4x4f, shadow: vec4f, wind: vec4f,
    grass: vec4f,   // Terrain: start, full, density, 0. Grass draw: camera X/Z, reach, 1.
    contact: vec4f, // Wizard X, height, Z and inverse radius squared (zero disables).
    air: vec4f,     // Snowfall now, the weather batch drawn (ParticleBatch::Weather; 4 is lava), ash, embers.
}
struct TileDetails { slots: array<vec4u, 64> }
@group(0) @binding(0) var<uniform> scene: Scene;
@group(0) @binding(1) var<uniform> tile_details: TileDetails;
struct PointSource { position_range: vec4f, color: vec4f, land_position_range: vec4f, land_color: vec4f }
@group(0) @binding(2) var<storage, read> point_sources: array<PointSource>;
// Remastered soft particles (options.z): a copy of the scene depth (reversed Z, near .1, far 30000).
@group(0) @binding(3) var scene_depth: texture_depth_2d;
fn scene_view_z(d: f32) -> f32 { return 3000 / (0.1 + d * 29999.9); }
// Remastered sun shadows: the shadow map seen from the sun through shadow_matrix; shadow = enabled,
// sampling spread, depth bias, model strength. 3x3 filtered comparisons, fading out at the square's edge.
@group(0) @binding(4) var shadow_map: texture_depth_2d;
@group(0) @binding(5) var shadow_sampler: sampler_comparison;
// Static grass rides height-only land edits: land_lift holds each grid point's rise since the tufts were placed
// (TerrainView::grass_lift), read bilinearly at the tuft's root as TerrainView::lift_at does.
@group(0) @binding(6) var land_lift: texture_2d<f32>;
fn land_lift_at(xz: vec2f) -> f32 {
    let size = vec2i(textureDimensions(land_lift));
    if (size.x < 2 || size.y < 2) { return 0.0; }
    let g = clamp(xz / 10, vec2f(0), vec2f(size - 1));
    let i = min(vec2i(g), size - 2); let f = g - vec2f(i);
    let a = textureLoad(land_lift, i, 0).r; let b = textureLoad(land_lift, i + vec2i(1, 0), 0).r;
    let c = textureLoad(land_lift, i + vec2i(0, 1), 0).r; let d = textureLoad(land_lift, i + 1, 0).r;
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
fn sun_visibility(w: vec3f) -> f32 {
    if (scene.shadow.x <= 0) { return 1.0; }
    let s = scene.shadow_matrix * vec4f(w, 1);
    let uv = s.xy * vec2f(0.5, -0.5) + 0.5;
    let edge = clamp((0.5 - abs(uv - 0.5)) * 10, vec2f(0), vec2f(1));
    let fade = min(edge.x, edge.y);
    if (fade <= 0 || s.z >= 1) { return 1.0; }
    var lit = 0.0;
    for (var y = -1; y <= 1; y++) {
        for (var x = -1; x <= 1; x++) {
            lit += textureSampleCompareLevel(shadow_map, shadow_sampler, uv + vec2f(f32(x), f32(y)) * scene.shadow.y,
                                             s.z - scene.shadow.z);
        }
    }
    return mix(1.0, lit / 9, fade);
}
@group(1) @binding(0) var image_sampler: sampler;
@group(1) @binding(1) var image: texture_2d<f32>;
@group(1) @binding(2) var terrain_tiles: texture_2d_array<f32>;
@group(1) @binding(3) var terrain_details: texture_2d_array<f32>;
@group(1) @binding(4) var terrain_windows: texture_2d_array<f32>;
@group(1) @binding(5) var terrain_edge: texture_2d<f32>;
@group(1) @binding(6) var ground_sampler: sampler;
struct In {
    @location(0) p: vec3f, @location(1) n: vec3f, @location(2) uv: vec2f,
    @location(3) c: vec4f, @location(4) tile: u32,
}
struct Out {
    @builtin(position) p: vec4f, @location(0) n: vec3f, @location(1) uv: vec2f,
    @location(2) c: vec4f, @location(3) @interpolate(flat) tile: u32,
    @location(4) w: vec3f, @location(5) detail: f32, @location(6) light: vec3f, @location(7) point_only: vec3f,
}
// Remastered foliage vertices (widgets.hpp foliage_layer): tile 0x40000000 with the height above the plant's
// root in 1/16 units (bits 8..19) and a per-plant hash (bits 0..7); 0x20000000 when the colour is the
// ground's baked light (the grass layer). Only widget-pass draws carry them.
fn is_foliage(tile: u32) -> bool {
    return scene.remaster.x > 0 && scene.material.w != 0 && (tile & 0xC0000000u) == 0x40000000u;
}
fn foliage_height(tile: u32) -> f32 { return f32((tile >> 8) & 0xfffu) / 16.0; }
// Wind (wind = time, strength, direction X/Z): a lean with slow gusts rolling across the map, plus a sway
// per plant; it grows with height, so roots stay put. `w` is the plant's root.
fn foliage_wind(w: vec3f, tile: u32) -> vec3f {
    let h = foliage_height(tile);
    if (h == 0) { return vec3f(0); }
    let t = scene.wind.x; let phase = dot(w.xz, vec2f(0.13, 0.09)) + f32(tile & 0xffu) * 0.0246;
    let gust = 0.55 + 0.45 * sin(t * 0.6 - dot(w.xz, scene.wind.zw) * 0.035);
    // Narrow travelling ripples ride the broad gust. Wet stems flex less under load.
    let wave = sin(t * 2.35 - dot(w.xz, scene.wind.zw) * 0.36);
    let sway = sin(t * 1.9 + phase) * 0.26 + wave * (0.16 + 0.38 * gust);
    let bend = WIND_BEND * pow(h, 0.6) * scene.wind.y * (1 - 0.18 * scene.weather.x - 0.28 * scene.weather.y);
    var disp = vec3f(scene.wind.z, 0, scene.wind.w) * bend * (gust + sway)
             + vec3f(-scene.wind.w, 0, scene.wind.z) * bend * 0.3 * sin(t * 2.7 + phase * 1.3);
    // All vertices of a plant use its root for contact, so opposing edges stay together.
    if (scene.contact.w > 0) {
        let d = w - scene.contact.xyz;
        let f = saturate(1 - dot(d, d) * scene.contact.w);
        let push = f * f * min(h, 1.25);
        let away = d.xz * (0.54 * push * inverseSqrt(0.40 + dot(d.xz, d.xz)));
        disp += vec3f(away.x, -0.28 * push, away.y);
    }
    disp.y -= 0.18 * dot(disp.xz, disp.xz) / max(h, 0.25);
    return disp;
}
// Remastered static grass (grass = camera X/Z, reach, enabled): the vertex's tuft root is in n, its rank in
// uv.x, and its root-to-tip fraction in uv.y. As TerrainView::grass does on the CPU, tufts thin out past
// FLORA_THIN_START and shrink to their roots as their rank passes the thinning line and at the edge; a shrunk
// tuft is degenerate and draws nothing. Thinned tufts widen by up to FOLIAGE_FILL, so the ground stays covered.
fn grass_vertex(blade: In) -> In {
    var v = blade;
    let root = v.n; let rel = v.p - root; let t = length(root.xz - scene.grass.xy) / scene.grass.z;
    var keep = 1.1;
    if (t >= FLORA_THIN_START) { keep = 1.1 - (t - FLORA_THIN_START) / (1 - FLORA_THIN_START) * (1.1 - FLORA_FAR_KEEP); }
    var g = 0.0;
    if (t < 1) { g = min(1.0, (1 - t) * 5) * saturate((keep - v.uv.x) * 8); }
    let fill = 1 + FOLIAGE_FILL * (1 - min(keep, 1.0));
    v.p = root + rel * g * vec3f(fill, 1, fill);
    let h = u32(f32((v.tile >> 8u) & 0xfffu) * g);
    v.tile = (v.tile & ~0xfff00u) | (h << 8u);
    // Widgets already carry anchor lighting. Cached grass samples the chunk's nearby effects.
    var c = v.c.rgb;
    for (var j = 1u; j <= 3u; j++) {
        if (scene.point_options[j] == 0u) { break; }
        let source = point_sources[scene.point_options[j] - 1u];
        let delta = source.position_range.xyz - root;
        let range = source.position_range.w;
        let attenuation = saturate(1 - dot(delta, delta) / max(range * range, 0.001));
        // The glow tints the blade by its own colour (a fierce one no longer bleaches it), tips most.
        let glow = source.color.rgb * (attenuation * attenuation) * g;
        c += glow * (c * (0.6 + 1.4 * v.uv.y) + 0.03 + 0.12 * v.uv.y);
    }
    // Accent colours are applied only in the cached grass pass. Keep them out of the
    // general model pixel shader and fade them with the same factor as the geometry.
    if ((v.tile & 0x100000u) != 0) { c += vec3f(1.3, 0.24, 0.035) * smoothstep(0.55, 1.0, v.uv.y) * g; }
    if ((v.tile & 0x200000u) != 0) { c += vec3f(0.35, 0.06, 0.19) * smoothstep(0.25, 0.54, rel.y) * g; }
    v.c = vec4f(c, v.c.a);
    v.n = normalize(vec3f(rel.x * 1.4, max(rel.y, 0.25) + 0.45, rel.z * 1.4));
    v.uv = vec2f(0, v.uv.y);
    return v;
}
// Remastered foliage shading: wrapped directional sunlight from the plant's normal, sky/ground hemisphere
// softness, sun shadows and lightning flash, subsurface backlight, sunlit sheen, per-plant tint, and root AO.
fn foliage(colour: vec3f, w: vec3f, normal: vec3f, tile: u32, h: f32, uv_y: f32) -> vec3f {
    var rgb = colour;
    let n = normalize(normal);
    let vis = sun_visibility(w); let sun = select(0.0, 1.0, scene.sun_color.w > 0);
    let baked = (tile & 0x20000000u) != 0;
    let rigid = baked && h == 0;
    let ndl = dot(n, scene.sun_direction.xyz);
    let wrap = saturate((ndl + 0.65) / 1.65);
    let sl = sun_light();
    let sun_luma = dot(sl, vec3f(0.299, 0.587, 0.114));
    let hemi = 0.92 + 0.14 * (n.y * 0.5 + 0.5);
    rgb *= mix(1 - SHADOW_GROUND * shadow_amount() * select(0.65, 1.0, baked), 1.0, vis) * (1 + LIGHTNING_LIGHT * scene.weather.w * vis);
    if (!baked) {
        rgb *= hemi * (0.78 + 0.28 * wrap + FOLIAGE_SUN * vis * sun * sun_luma * (0.35 + 0.95 * wrap));
    } else {
        rgb *= mix(1.0, mix(0.84, 1.18, wrap), vis * sun) * (0.94 + 0.1 * (n.y * 0.5 + 0.5));
    }
    var leaf_up = saturate(h / FOLIAGE_ROOT_HEIGHT);
    if (rigid) { leaf_up = 0.0; } else if (baked) { leaf_up = saturate(uv_y); }
    let vdir = normalize(w - scene.eye.xyz);
    let back = pow(saturate(dot(vdir, scene.sun_direction.xyz)), 4.0) * FOLIAGE_BACKLIGHT * vis * sun * leaf_up;
    rgb += rgb * sl * back * vec3f(1, 1.12, 0.65);
    let hv = normalize(scene.sun_direction.xyz - vdir);
    let sheen = pow(saturate(dot(n, hv)), 18.0) * FOLIAGE_SHEEN * vis * sun * leaf_up;
    // Water darkens the diffuse leaf and sharpens its sky reflection. Snow gathers on upper faces.
    rgb *= 1 - 0.15 * scene.weather.x * leaf_up;
    rgb += sl * sheen * (1 + 2.4 * scene.weather.x) * mix(rgb, vec3f(1, 1, 0.9), 0.35);
    if (scene.weather.y > 0) {
        // Tips and upper faces whiten first; a thin frost mutes the rest.
        // Leaves are two-sided, so their normal may point either way.
        let cover = scene.weather.y * saturate(0.42 + smoothstep(0.1, 0.75, select(abs(n.y), n.y, rigid)) * select(0.3 + 0.7 * leaf_up, 1.0, rigid));
        rgb = mix(rgb, vec3f(0.80, 0.87, 0.96) * (0.42 + 0.46 * mix(1.0, vis, shadow_amount()) * sun_luma), cover * 0.86);
    }
    let k1 = f32(tile & 15u) / 15.0 - 0.5; let k2 = f32((tile >> 4u) & 15u) / 15.0 - 0.5;
    rgb *= (1 + FOLIAGE_TINT * 2 * k1) * (1 + FOLIAGE_TINT * vec3f(k2, -0.4 * k2, -k2));
    if (!baked) { rgb *= mix(FOLIAGE_ROOT, 1.0, leaf_up); }
    else if (!rigid) { rgb *= mix(0.76, 1.0, saturate(uv_y * 1.4)); }
    return rgb;
}
// Light reaching a raindrop or flake (air.y draws) from nearby glows; it has no facing.
fn drop_lighting(position: vec3f) -> vec3f {
    var total = vec3f(0);
    for (var i = 0u; i < scene.point_options.x; i++) {
        let p = point_sources[i].position_range; let delta = p.xyz - position;
        let near = saturate(1 - dot(delta, delta) / max(p.w * p.w, 0.001));
        total += point_sources[i].color.rgb * near * near;
    }
    return total;
}
// MRMINSTANCE::FillVertexBuffer 0x1601d5c0: how much of a model-space height has risen during construction.
fn reveal_alpha(height: f32) -> f32 {
    if (scene.model_reveal.w <= 0 || scene.model_reveal.z == 1) { return 1; }
    let extent = scene.model_reveal.y - scene.model_reveal.x;
    let band = max(extent * 0.25, 5);
    let top = band + scene.model_reveal.y - (band + extent) * clamp(1 - scene.model_reveal.z, 0, 1);
    return clamp((top - height) / band, 0, 1);
}
fn scene_vertex(source: In, root: vec3f) -> Out {
    var o: Out;
    var v = source;
    if (scene.grass.w > 0 && is_foliage(v.tile)) { v = grass_vertex(v); }
    var world = scene.world * vec4f(v.p, 1);
    if (is_foliage(v.tile)) {
        world = vec4f(world.xyz + foliage_wind(root, v.tile), world.w);
        // Settled snow buries the stems.
        world.y -= SNOW_BURY * scene.weather.y * (0.7 + 0.3 * sin(root.x * 0.31 + 1.7 * sin(root.z * 0.23)));
    }
    if (scene.remaster.y > 0) { world = vec4f(v.p + scene.eye.xyz, 1.0); }
    o.p = scene.view_projection * world;
    o.w = world.xyz;
    o.n = normalize((scene.world * vec4f(v.n, 0)).xyz);
    o.uv = v.uv; o.c = v.c; o.tile = v.tile;
    var points = vec3f(0);
    if (scene.material.z == 0 && scene.material.w == 0) {
        let land = scene.material.y == 0 && scene.options.y > 0.5;
        var normal = o.n;
        if (land && v.tile != 0x80000006u) { normal = vec3f(0,1,0); }
        for (var i=0u; i<scene.point_options.x; i++) {
            let source = point_sources[i];
            var position = source.position_range; var color = source.color.rgb;
            if (land) { position=source.land_position_range; color=source.land_color.rgb; }
            let delta = position.xyz-o.w; let d2=dot(delta,delta); let r2=position.w*position.w;
            if (d2<=r2) { points += color*clamp(dot(normal,delta)*inverseSqrt(max(d2,1e-12)),0,1)/(1+3*d2/r2); }
        }
    }
    if (scene.air.y > 0) { points = drop_lighting(o.w); }
    o.light = points;
    o.point_only = points;
    if (scene.material.y != 0 && scene.material.z == 0 && scene.material.w == 0) {
        o.light = clamp(scene.ambient.rgb + scene.sun_color.rgb * max(dot(o.n, scene.sun_direction.xyz), 0) + points, vec3f(0), vec3f(1));
        if (scene.sun_color.w == 0) {
            o.light = clamp(vec3f(0.4 + 0.6 * max(dot(o.n, normalize(vec3f(0.3, 1, -0.5))), 0)) + points,vec3f(0),vec3f(1));
        }
    }
    if (scene.model_reveal.w>0 && scene.model_reveal.z!=1) { o.c.a=floor(reveal_alpha(v.p.y)*255)/255; }
    let delta = scene.detail_light.xyz - o.w;
    let d = length(delta); let range = scene.options.w * 1.25;
    o.detail = 0;
    if (range > 0 && d <= range) {
        o.detail = clamp(1.25 * max(delta.y / max(d, 0.001), 0) / (1 + 3 * d*d / (range*range)), 0, 1);
    }
    if (is_foliage(v.tile)) { o.detail = foliage_height(v.tile); } // Models don't use the detail light.
    return o;
}
@vertex fn vs_main(source: In) -> Out {
    var v = source;
    if (scene.grass.w > 0) {
        let lift = land_lift_at(v.n.xz);
        v.n.y += lift; v.p.y += lift;
        return scene_vertex(v, v.n);
    }
    return scene_vertex(v, v.p);
}
// Remastered instanced flora (widgets.hpp FloraInstance): the model-space vertex placed, turned and sized
// per plant, its albedo lit by the plant's anchor colour, and the foliage layer built as foliage_layer does.
struct Inst {
    @location(5) place: vec4f, @location(6) turn: vec2f, @location(7) c: vec4f, @location(8) hash: u32,
}
fn flora_vertex(v: In, i: Inst) -> In {
    var o = v;
    let m = v.p; let n = v.n; let s = i.place.w;
    o.p = vec3f((m.x * i.turn.x + m.y * i.turn.y) * s + i.place.x, m.z * s + i.place.y,
                i.place.z + (m.y * i.turn.x - m.x * i.turn.y) * s);
    o.n = vec3f(n.x * i.turn.x + n.y * i.turn.y, n.z, n.y * i.turn.x - n.x * i.turn.y);
    o.c = vec4f(v.c.rgb * i.c.rgb, i.c.a);
    var h = u32(clamp(m.z * s * 16, 0, 4095)); var rigid = 0u;
    if (v.tile != 0) { h = 0u; rigid = 0x20000000u; }
    o.tile = 0x40000000u | rigid | (h << 8u) | (i.hash & 0xffu);
    return o;
}
@vertex fn vs_flora(v: In, i: Inst) -> Out { return scene_vertex(flora_vertex(v, i), i.place.xyz); }
// Weather on the sun: a storm (weather.z) overcasts it, dimming it and fading its shadows; a lightning
// flash (weather.w) lights the scene from the sun's side, bringing the shadows back for its moment.
// Snowfall (air.x), ash (air.z) and embers (air.w) overcast it more gently; embers warm it.
fn shadow_amount() -> f32 {
    return saturate(1 - max(max(STORM_SHADOW_FADE * scene.weather.z, SNOW_SHADOW_FADE * scene.air.x),
                            ASH_SHADOW_FADE * max(scene.air.z, 0.4 * scene.air.w)) + LIGHTNING_SHADOW * scene.weather.w);
}
fn sun_light() -> vec3f {
    return scene.sun_color.rgb * (1 - max(max(STORM_SUN_DIM * scene.weather.z, SNOW_SUN_DIM * scene.air.x), ASH_SUN_DIM * max(scene.air.z, 0.4 * scene.air.w)))
         * mix(vec3f(1), vec3f(1.12, 0.84, 0.62), 0.6 * scene.air.w) + vec3f(0.8, 0.87, 1) * LIGHTNING_LIGHT * scene.weather.w;
}
// A flash seen in the sky along `dir`: a glow gathered on the side it lights from (the sun's, raised to the
// shadow map's lowest elevation, so it agrees with the shadows), over a faint flicker everywhere.
fn lightning_glow(dir: vec3f) -> f32 {
    let lit_from = normalize(vec3f(scene.sun_direction.x, max(scene.sun_direction.y, SHADOW_MIN_ELEVATION), scene.sun_direction.z));
    return scene.weather.w * pow(clamp(0.5 + 0.5 * dot(dir, lit_from), 0, 1), LIGHTNING_SKY_FOCUS);
}
// The fog colour under a storm (weather.z): darker and greyer, matching the storm sky's horizon.
fn storm_fog_color() -> vec3f {
    let f = scene.fog_color.rgb * (1 - STORM_FOG_DARKEN * scene.weather.z);
    return mix(f, vec3f(dot(f, vec3f(0.299, 0.587, 0.114))), STORM_FOG_GREY * scene.weather.z);
}
// The rain mist's colour: a blue-grey lit by the scene's light (ambient and the storm-dimmed sun), so it
// reads as pale haze on any map, whatever its fog colour.
fn rain_fog_color() -> vec3f {
    let l = dot(scene.ambient.rgb + scene.sun_color.rgb * (1 - STORM_SUN_DIM * scene.weather.z), vec3f(0.299, 0.587, 0.114));
    return vec3f(0.86, 0.9, 1) * l * RAIN_FOG_LIGHT;
}
// The snow haze: a pale, nearly neutral veil that darkens with the scene. The sky's horizon uses it too.
fn snow_fog_color() -> vec3f {
    let l = dot(scene.ambient.rgb + scene.sun_color.rgb, vec3f(0.299, 0.587, 0.114));
    return vec3f(0.72, 0.78, 0.85) * saturate(0.5 + 0.45 * l);
}
// Smoke in the air: ash (air.z) is a grey-brown pall, embers (air.w) light it orange from below. `up` runs
// from the horizon to overhead; the land's haze uses the horizon's colour.
fn smoke_amount() -> f32 { return saturate(scene.air.z + EMBER_SMOKE * scene.air.w); }
fn smoke_color(up: f32) -> vec3f {
    let heat = scene.air.w / max(scene.air.z + scene.air.w, 0.001);
    let ash = mix(vec3f(0.69, 0.645, 0.59), vec3f(0.38, 0.365, 0.35), up);
    let fire = mix(vec3f(0.84, 0.42, 0.12), vec3f(0.27, 0.155, 0.095), up);
    let l = dot(scene.ambient.rgb + scene.sun_color.rgb, vec3f(0.299, 0.587, 0.114));
    return mix(ash, fire, heat) * saturate(0.28 + 0.42 * l);
}
// Smooth 2D value noise in 0..1 (drawing-only patterns).
fn noise_hash(p: vec2f) -> f32 { return fract(sin(dot(p, vec2f(127.1, 311.7))) * 43758.5453); }
fn value_noise(p: vec2f) -> f32 {
    let i = floor(p); var f = fract(p); f = f * f * (3 - 2 * f);
    return mix(mix(noise_hash(i), noise_hash(i + vec2f(1, 0)), f.x), mix(noise_hash(i + vec2f(0, 1)), noise_hash(i + vec2f(1, 1)), f.x), f.y);
}
// Curtains of heavier and lighter rain drifting around the horizon, around 1. The sky and the land share them.
fn rain_sheets(dir: vec3f) -> f32 {
    let flat_length = length(dir.xz);
    let p = dir.xz / max(flat_length, 0.001); let slide = scene.wind.zw * scene.wind.x;
    let n = 0.62 * value_noise(p * 4.5 + slide * 0.07 + dir.y * vec2f(1.5, -1.1) + 20)
          + 0.38 * value_noise(p * 13 + slide * 0.16 + dir.y * vec2f(3.1, -2.2) + 50);
    return 1 + RAIN_SHEETS * (2.4 * n - 1.2) * saturate(2 * flat_length - 0.6);
}
// Remastered Look (remaster.x): fog that eases in over the map's own range, mist that pools below the
// floor height (remaster.z) with falloff remaster.w, fog lit towards the sun, and rain mist that thickens
// with distance past a clear area around the camera while it rains or hails (weather.z) or snows (air.x), and smoke.
fn remastered_fog(rgb: vec3f, w: vec3f, additive: bool, original: f32) -> vec3f {
    let ray = w - scene.eye.xyz; let dist = length(ray); let dir = ray / max(dist, 0.001);
    let t = max(dist - scene.fog.x, 0) / max(scene.fog.y - scene.fog.x, 0.001);
    var visible = exp(-FOG_EASE * t * t);
    if (scene.fog.w != 0) { visible = original; }
    let f = max(scene.remaster.w, 1); let x = clamp(dir.y * dist / f, -20, 60);
    var g = 1 - 0.5 * x;
    if (abs(x) > 0.001) { g = (1 - exp(-x)) / x; }
    let mist = min(MIST_DENSITY / max(scene.fog.y, 1) * dist * exp(clamp((scene.remaster.z - scene.eye.y) / f, -60, 4)) * g, 40);
    visible *= 1 - MIST_STRENGTH * (1 - exp(-mist));
    var rain = 0.0;
    if (scene.weather.z > 0) { rain = 1 - exp(-scene.weather.z * rain_sheets(dir) * max(dist - RAIN_FOG_START, 0) / RAIN_FOG_DISTANCE); }
    let sun = scene.sun_color.rgb * FOG_SUN_TINT * pow(clamp(dot(dir, scene.sun_direction.xyz), 0, 1), FOG_SUN_FOCUS) * (1 - scene.weather.z);
    let flash = scene.fog_color.rgb * LIGHTNING_FOG * lightning_glow(dir);
    let snow = 1 - exp(-scene.air.x * max(dist - SNOW_FOG_START, 0) / SNOW_FOG_DISTANCE);
    let smoke = 1 - exp(-smoke_amount() * max(dist - SMOKE_FOG_START, 0) / SMOKE_FOG_DISTANCE);
    if (additive) { return rgb * visible * (1 - rain) * (1 - snow) * (1 - smoke); }
    let haze = mix(storm_fog_color() + sun, smoke_color(0), 0.85 * smoke_amount()) + flash; // The map's own haze turns to smoke.
    let clear = mix(mix(haze, rgb, visible), snow_fog_color(), snow);
    return mix(mix(clear, smoke_color(0), smoke), rain_fog_color() + flash, rain);
}
@group(1) @binding(7) var cloud_noise: texture_2d<f32>;
// Adjacent slices are packed into RG by renderer_shared::cloud_noise_image.
fn sky_noise(p: vec3f) -> f32 {
    let cell = floor(p);
    var f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    let uv = (cell.xy + cell.z * vec2f(37.0, 113.0) + f.xy + 0.5) / 256.0;
    let n = textureSampleLevel(cloud_noise, ground_sampler, uv, 0.0).rg;
    return mix(n.x, n.y, f.z);
}
fn cloud_body(p: vec3f) -> f32 {
    return 0.63 * sky_noise(p) + 0.37 * sky_noise(p.zxy * 2.13 + 13.2);
}
fn cloud_profile(height: f32) -> f32 {
    let d = height - 0.46;
    return 0.94 * d * d;
}
// Blend densities only while a front passes. Both light and view rays use the same field.
fn weather_body(fair: vec3f, front: vec3f, cover: f32) -> f32 {
    if (cover >= 1.0) { return cloud_body(front); }
    if (cover <= 0.0) { return cloud_body(fair); }
    return mix(cloud_body(fair), cloud_body(front), cover);
}
fn cloud_detail(p: vec3f, drift: vec3f, weights: vec3f) -> f32 {
    let q = p.yzx * 4.37 - drift * 0.43;
    return 0.21 * weights.x * (sky_noise(q) - 0.5) + 0.105 * weights.y * (sky_noise(q.zxy * 2.17) - 0.5)
         + 0.055 * weights.z * (sky_noise(q * 4.63) - 0.5);
}
fn remastered_sky(w: vec3f) -> vec3f {
    let dir = normalize(w - scene.eye.xyz);
    let storm = scene.weather.z;
    // The sky pass receives falling snow in weather.y. Reuse the cloud volume with a
    // softer, lighter ceiling and leave storm lighting and lightning on their own controls.
    let snow = saturate(scene.weather.y) * (1.0 - storm);
    let smoke = smoke_amount() * (1.0 - storm) * (1.0 - snow);
    let overcast = max(max(smoothstep(0.0, 0.48, storm), smoothstep(0.0, 0.85, snow)), smoothstep(0.0, 0.6, smoke));
    let h = pow(1.0 - abs(dir.y), HORIZON_FOCUS) * HORIZON_HAZE;
    var rain = pow(1.0 - abs(dir.y), 2.0) * RAIN_SKY_HAZE * storm;
    if (storm > 0.0) { rain = saturate(rain * (0.35 + 0.65 * rain_sheets(dir))); }
    let flash = lightning_glow(dir);
    let lit = 1.0 - STORM_SKY_DARKEN * 0.59 * storm + LIGHTNING_SKY_AMBIENT * scene.weather.w + STORM_CLOUD_FLASH * flash;
    let sun = normalize(vec3f(scene.sun_direction.x, max(0.18, scene.sun_direction.y), scene.sun_direction.z));
    let angle = length(dir - sun);
    let direct = saturate(dot(dir, sun));
    // The map's horizon, middle sky and zenith are independent of its ground fog.
    let seed = scene.windows[5].xy;
    let style = scene.windows[5].z;
    let fire = select(0.0, 1.0, style == 2.0);
    let gold = select(0.0, 1.0, style == 1.0);
    let elevation = max(dir.y, 0.0);
    let low = mix(scene.windows[0].rgb, scene.windows[1].rgb, smoothstep(0.0, 0.31 - 0.08 * gold, elevation));
    let gradient = mix(low, scene.windows[2].rgb, smoothstep(0.19, 0.78, elevation));
    // Sample the upper haze on the viewing sphere. Keep it faint and
    // isotropic so clear patches stay open, including straight overhead.
    let high = dir * 4.8 + vec3f(seed.x, 3.4, seed.y)
                - vec3f(scene.wind.z, 0.0, scene.wind.w) * (0.017 * scene.wind.x);
    let curl = cloud_body(high) - 0.5;
    let haze = smoothstep(0.0, 0.36, curl) * scene.windows[4].w;
    let painted = mix(gradient, scene.windows[4].rgb, haze * 0.085);
    // Keep the broken sheet of smaller clouds close to the horizon.
    let skySlope = 0.5 * (dir.y + sqrt(dir.y * dir.y + 0.09));
    let uv = dir.xz / (0.18 + skySlope) + seed - scene.wind.zw * (0.004 * scene.wind.x);
    let ripples = vec3f(uv.x * 8.6, uv.y * 8.6, 9.2) + vec3f(curl, -curl, curl);
    let fine = cloud_body(ripples.zxy * 2.41) - 0.5;
    let waves = cloud_body(ripples) + fine * 0.43 + 0.14 * (sky_noise(ripples * 6.1) - 0.5);
    let mask = smoothstep(0.39, 0.64, waves + 0.54 * curl);
    let edgeLight = smoothstep(0.22, 0.70, cloud_body(ripples + sun * 0.39) - 0.32 * fine);
    let pearl = mix(scene.windows[3].rgb, scene.windows[4].rgb * 1.22, 1.0 - edgeLight * 0.84);
    let altitude = smoothstep(0.015, 0.19, elevation) * (1.0 - smoothstep(0.28, 0.62, elevation));
    let sheetWeight = altitude * mask * (0.32 + 0.41 * gold - 0.16 * fire);
    let layered = mix(painted, pearl, sheetWeight);
    // Looking over the islands, distant cloud banks merge into the world's
    // haze. Project from the view ray so the horizon wraps without a seam.
    let below = max(-dir.y, 0.0);
    // The lower shell curves away continuously even above eye level.
    let seaSlope = 0.5 * (sqrt(dir.y * dir.y + 0.16) - dir.y);
    let seaUV = dir.xz / seaSlope + seed - scene.wind.zw * (0.015 * scene.wind.x);
    let sea = vec3f(seaUV.x, 3.7, seaUV.y);
    let swell = cloud_body(sea * 1.75);
    let foam = cloud_body(sea.zxy * 6.4 + swell * 2.8);
    let billowLight = smoothstep(0.23, 0.82, swell + 0.36 * (foam - 0.5));
    let mist = mix(scene.fog_color.rgb, scene.windows[1].rgb, 0.36);
    let abyss = mix(scene.windows[3].rgb, mist, 0.38 + 0.37 * billowLight);
    let seaLight = mix(abyss, scene.windows[0].rgb, 0.38 * billowLight);
    let under = mix(seaLight, scene.windows[3].rgb * 0.56, smoothstep(0.13, 0.93, below));
    // Pyro: a broken incandescent rim over a deep bed of ash.
    let plume = smoothstep(-0.13, 0.12, dir.y + (swell - 0.5) * 0.14 + (foam - 0.5) * 0.065);
    let cinders = smoothstep(0.52, 0.87, swell + 0.34 * (foam - 0.5));
    let ash = mix(scene.windows[3].rgb * 0.35, scene.windows[2].rgb, billowLight)
               + scene.windows[4].rgb * cinders * (0.37 - 0.26 * below);
    let ember = mix(ash, layered * (0.78 + 0.40 * billowLight), plume);
    let horizon = mix(under, layered, smoothstep(-0.14, 0.055, dir.y));
    let groundSky = mix(horizon, ember, fire * (1.0 - smoothstep(0.09, 0.32, dir.y)));
    let base = groundSky + scene.windows[0].rgb * gold * 0.29 * exp2(-165.0 * (dir.y - 0.075) * (dir.y - 0.075));
    // Storms keep a muted reflection of the world's horizon in the cloud base.
    var stormTint = mix(vec3f(0.50, 0.61, 0.73), gradient, 0.49 + 0.23 * fire);
    let palette = mix(base, stormTint, 0.78 * storm * smoothstep(-0.15, 0.18, dir.y));
    var tint = mix(palette, vec3f(1.0, 1.0, 1.0) * dot(palette, vec3f(0.299, 0.587, 0.114)), STORM_FOG_GREY * 0.65 * storm);
    var light = mix(vec3f(1.0, 0.79, 0.55), scene.sun_color.rgb, 0.52);
    var winter = mix(vec3f(0.78, 0.84, 0.91), vec3f(0.46, 0.54, 0.66), saturate(dir.y));
    winter = mix(winter, gradient, 0.14);
    tint = mix(tint, winter, snow);
    stormTint = mix(stormTint, winter, snow);
    light = mix(light, vec3f(0.91, 0.95, 1.0), snow);
    // Ash and embers hang the same deck as a smoke pall, its folds lit from the horizon.
    let pall = mix(smoke_color(saturate(1.6 * dir.y)), gradient * dot(smoke_color(0.5), vec3f(0.4, 0.4, 0.2)), 0.12);
    tint = mix(tint, pall, smoke);
    stormTint = mix(stormTint, pall, smoke);
    light = mix(light, smoke_color(0.0) * 1.3, smoke);
    var sky = tint;
    var trans = 1.0;
    let deck = mix(smoothstep(-0.035, 0.235, dir.y), smoothstep(-0.12, 0.025, dir.y), overcast);
    if (deck > 0.0) {
        // March a curved deck from base to crown. The effective elevation bounds
        // the path at grazing angles and keeps the horizon continuous.
        let slope = 0.52 * (dir.y + sqrt(dir.y * dir.y + 0.14));
        let ray = vec3f(dir.x / slope, 1.0, dir.z / slope);
        let drift = vec3f(scene.wind.z, 0.0, scene.wind.w) * (0.038 * scene.wind.x);
        let offset = vec3f(seed.x, 0.0, seed.y);
        let shape = vec3f(scene.windows[2].w, 1.0, 1.0);
        let origin = (ray * scene.windows[1].w - drift) * shape + offset;
        let bankRay = ray * shape * (0.31 + 0.52 * scene.windows[3].w);
        // Broad weather cells group smaller billows into banks with open sky between.
        let bank = sky_noise(origin * 0.43 + 7.4) - 0.5;
        // Filter each octave by the distance between successive samples in
        // noise cells. Shallow rays otherwise alias fine detail into stripes.
        let stepSize = 1.0 / 40.0;
        let frequencies = vec3f(1.0, 2.17, 4.63) * (4.37 * stepSize);
        let fairWeights = vec3f(1.0) - smoothstep(vec3f(0.35), vec3f(1.35), frequencies * length(bankRay));
        let rainWeights = vec3f(1.0) - smoothstep(vec3f(0.35), vec3f(1.35), frequencies * length(ray) * 0.72);
        let threshold = scene.windows[0].w + 0.065 * elevation * scene.windows[4].w - 0.24 * bank;
        // A continuous upper deck replaces the open sky behind the lower volume.
        // Its slower drift and broad folds remain visible through breaks in the scud.
        var backdrop = tint;
        var rainOrigin = origin;
        var rainThreshold = threshold;
        var rainBase = 1.0;
        if (overcast > 0.0) {
            let top = ray * 3.6 - drift * 0.68 + 21.3 + offset;
            let fold = cloud_body(top * 0.43);
            let curl = top + vec3f(fold, -fold, fold) * 1.65;
            let billow = cloud_body(curl * 1.62);
            let veil = sky_noise(curl.zxy * 8.5);
            let depth = saturate(0.55 * fold + 0.34 * billow + 0.11 * veil);
            rainBase = 0.64 - 0.48 * depth;
            let ceilingLight = mix(tint, stormTint, 0.58);
            let stratus = ceilingLight * (1.48 - 0.92 * depth + 0.18 * (billow - veil));
            backdrop = mix(tint, stratus, overcast);
            // A lower, faster frontal layer grows in independently of the fair-weather clouds.
            rainOrigin = ray * 1.91 - drift * 1.85 + offset + vec3f(8.7, 17.4, 3.1);
            rainThreshold = 0.46 - 0.075 * storm - 0.16 * (fold - 0.5);
        }
        let cutoff = mix(threshold, rainThreshold, overcast);
        let shadow = tint * mix(vec3f(0.39, 0.44, 0.56), vec3f(0.53, 0.47, 0.49), overcast);
        let bright = mix(tint, light, 0.32 - 0.21 * storm) * (1.20 + 0.66 * pow(direct, 9.0) * (1.0 - overcast));
        var scatter = vec3f(0.0, 0.0, 0.0);
        // Midpoints keep the sampling pattern independent of screen pixels.
        for (var i = 0; i < 40; i++) {
            let height = (f32(i) + 0.5) * stepSize;
            let fair = origin + bankRay * height;
            let front = rainOrigin + ray * (height * 0.72);
            let coarse = weather_body(fair, front, overcast) - cutoff - cloud_profile(height);
            // Join the two layers with a continuous, uneven underside in rain.
            // Even the thinnest part of a front has optical depth above its base.
            let sheet = overcast * smoothstep(rainBase - 0.17, rainBase + 0.16, height);
            if (coarse < -0.19 && sheet <= 0.0) { continue; }
            var detail = cloud_detail(select(fair, front, overcast >= 1.0), drift, select(fairWeights, rainWeights, overcast >= 1.0));
            if (overcast > 0.0 && overcast < 1.0) {
                detail = mix(detail, cloud_detail(front, drift, rainWeights), overcast);
            }
            let billows = smoothstep(-0.035, 0.21, coarse + detail);
            let fill = sheet * (0.85 + detail);
            let density = billows + (1.0 - billows) * fill;
            if (density <= 0.0) { continue; }
            // Short and long optical paths give lobes a silver edge and dark core.
            let nearSun = weather_body(fair + sun * 0.17, front + sun * 0.17, overcast)
                          - cutoff - cloud_profile(height + sun.y * 0.15);
            let farSun = weather_body(fair + sun * 0.49, front + sun * 0.49, overcast)
                         - cutoff - cloud_profile(height + sun.y * 0.44);
            let diffuse = overcast * smoothstep(rainBase - 0.3, rainBase + 0.1, height);
            let illumination = exp2(-9.0 * max(0.0, nearSun + detail * 0.55) - 6.0 * max(0.0, farSun)
                                      - diffuse * (1.05 - 2.0 * detail));
            let source = shadow * (0.78 + height + 0.46 * storm) + bright * (illumination * (0.82 + 0.09 * storm) + 0.13 * height);
            // Shadow colours come from the painted world. Grazing sunlight
            // catches the fine edges, with a warmer glow on the underside.
            let rim = illumination * (1.0 - 0.62 * density);
            let bounce = mix(scene.windows[3].rgb, tint, 0.19 + 0.24 * height);
            let glow = scene.windows[4].rgb * (1.02 + 0.28 * pow(direct, 7.0) + 0.45 * fire);
            let cloud = mix(bounce, glow, 0.64 * illumination + 0.32 * rim) * (1.0 + detail * 0.64);
            let scatterLight = mix(cloud, source, overcast);
            let opacity = 1.0 - exp2(-density * ((11.0 * stepSize) * mix(scene.windows[3].w, 1.0, overcast) / slope));
            scatter += scatterLight * (trans * opacity);
            trans *= 1.0 - opacity;
            if (trans < 0.002) { break; }
        }
        sky = mix(tint, backdrop * trans + scatter, deck * mix(0.88 - 0.18 * scene.windows[4].w, 1.0, overcast));
    }
    // A compact luminous disc, inner corona and diffuse aureole behind the cloud deck.
    let disc = 1.0 - smoothstep(0.031, 0.034, angle);
    let corona = exp2(-36.0 * abs(angle - 0.031));
    let halo = SUN_CORE * pow(direct, SUN_CORE_FOCUS) + SUN_HALO * pow(direct, SUN_HALO_FOCUS);
    let visible = (1.0 - overcast) * (1.0 - overcast);
    sky += light * visible * ((3.8 * disc + 0.69 * corona) * trans + halo * (0.14 + 0.86 * trans));
    // The sun survives as a dull red disc in thin smoke.
    sky += vec3f(0.95, 0.36, 0.14) * smoke * (0.5 * disc + 0.22 * pow(direct, 90.0)) * (0.35 + 0.65 * trans);
    // Diffuse sky light through the snow curtain, strongest at the horizon.
    let luminance = dot(sky, vec3f(0.299, 0.587, 0.114));
    let diffuseSky = vec3f(0.82, 0.90, 1.0) * (0.25 + 0.60 * luminance + 0.08 * direct);
    sky = mix(sky, diffuseSky, snow);
    sky = mix(sky, winter, snow * (1.0 - smoothstep(0.0, 0.33, abs(dir.y))) * 0.78);
    sky = mix(sky, storm_fog_color(), h * mix(1.0, 0.32 + 0.68 * overcast, smoothstep(-0.09, 0.01, dir.y)));
    sky = mix(sky, snow_fog_color(), pow(1.0 - abs(dir.y), 3.0) * SNOW_SKY_HAZE * snow);
    sky = mix(sky, smoke_color(0.0), pow(1.0 - abs(dir.y), 3.0) * SMOKE_SKY_HAZE * smoke);
    return mix(sky, rain_fog_color(), rain) * lit;
}
// Light on settled snow: mostly the sky's, so it stays near white under strongly coloured lamps and suns.
fn snow_light(light: vec3f, keep: f32) -> vec3f {
    let l = dot(light, vec3f(0.299, 0.587, 0.114));
    return mix(vec3f(0.96, 0.98, 1.0) * l, light, keep);
}
// Remastered model lighting per pixel: a soft terminator, sky/ground ambient and a rim on the sun's side.
fn remastered_light(normal: vec3f, points: vec3f, w: vec3f, base: vec3f) -> vec3f {
    var albedo = base;
    let n = normalize(normal); let v = normalize(scene.eye.xyz - w); let ndl = dot(n, scene.sun_direction.xyz);
    var diffuse = clamp((ndl + LIGHT_WRAP) / (1 + LIGHT_WRAP), 0, 1);
    let sky = scene.ambient.rgb * (SKY_AMBIENT_BASE + SKY_AMBIENT_UP * (n.y * 0.5 + 0.5));
    var rim = pow(1 - clamp(dot(n, v), 0, 1), 3) * clamp(0.5 - 0.5 * dot(v, scene.sun_direction.xyz), 0, 1);
    let lit = mix(1 - scene.shadow.w * shadow_amount(), 1.0, sun_visibility(w));
    var spec = vec3f(0);
    if ((scene.material.y & 2u) != 0u) {
        let rough = f32((scene.material.y >> 8u) & 255u) / 255.0;
        let metal = f32((scene.material.y >> 16u) & 255u) / 255.0;
        let gloss = 1 - rough;
        let h = v + scene.sun_direction.xyz;
        let nh = clamp(dot(n,h) * inverseSqrt(max(dot(h,h),1e-6)), 0, 1);
        let lobe = pow(nh, 4 + 124 * gloss * gloss);
        let tint = mix(vec3f(0.14), albedo, metal);
        spec = tint * lobe * gloss * clamp(ndl,0,1) * sun_light() * lit * MODEL_BRIGHTNESS;
        diffuse *= 1 - 0.45 * metal;
        rim *= 0.25 + 0.75 * gloss;
    }
    var light = min((sky + sun_light() * (diffuse + rim * RIM_LIGHT) * lit) * MODEL_BRIGHTNESS + points, vec3f(LIGHT_MAX));
    // Models out in the weather: material.y bit 2 stands still, bit 3 moves. Glows stay as they are.
    if ((scene.material.y & 12u) != 0 && (scene.material.x & 0x7f00u) != 0x2000u && scene.weather.x + scene.weather.y > 0) {
        let mover = (scene.material.y & 8u) != 0;
        let luma = vec3f(0.299, 0.587, 0.114);
        let tone = dot(albedo, luma);
        // Rain soaks every face but the undersides: a darker surface with a film that mirrors the sky.
        let wet = scene.weather.x * saturate(0.7 + 0.6 * n.y);
        let r = reflect(-v, n);
        let film = 0.10 + 0.75 * pow(1 - saturate(dot(n, v)), 3.0);
        let above = vec3f(0.82, 0.91, 1.0) * dot(scene.ambient.rgb + sun_light(), luma);
        let glint = pow(saturate(dot(r, scene.sun_direction.xyz)), 48.0) * (1 - scene.weather.z) * lit;
        albedo *= 1 - WET_MODEL_DARKEN * wet;
        spec += wet * WET_MODEL_SHINE * (0.4 + 1.2 * tone) * (above * film * saturate(0.35 + 0.75 * r.y) + sun_light() * glint * 0.6);
        // Snow takes the flattest faces first, then spreads down the slopes. Dark cracks hold out longest.
        // Creatures shake it off all but their shoulders and backs.
        var uneven = 0.0; var start = 1.35 - 0.8 * scene.weather.y;
        if (!mover) {
            uneven = 0.42 * (value_noise(w.xz * 0.8 + w.y * 0.37) - 0.5) + 0.2 * (value_noise(w.xz * 3.1 - w.y * 1.3) - 0.5);
            start = 0.62 - 0.52 * scene.weather.y;
        }
        let cover = saturate(2.5 * scene.weather.y) * smoothstep(start, start + 0.4, n.y + uneven + select(0.3, 0.1, mover) * (tone - 0.35))
                  * select(SNOW_MODELS, SNOW_MOVERS, mover);
        albedo = mix(albedo, vec3f(0.88, 0.92, 0.97) * (0.9 + 0.16 * tone), cover);
        light = mix(light, snow_light(light, 0.25), cover);
        spec *= 1 - 0.85 * cover;
    }
    return albedo * light + spec;
}
// Snow uses the same surface relief and shadowed light as the exposed ground. `level` is 1 on flat ground,
// where water can stand.
fn remastered_ground(albedo: vec3f, unshadowed: vec3f, w: vec3f, normal: vec3f, roughness: f32, drift: vec2f, level: f32) -> vec3f {
    let vis = sun_visibility(w);
    let light = unshadowed * GROUND_BRIGHTNESS * mix(1 - SHADOW_GROUND * shadow_amount(), 1.0, vis) * (1 + LIGHTNING_LIGHT * scene.weather.w * vis);
    let luma = vec3f(0.299, 0.587, 0.114);
    var ground = albedo * light;
    if (scene.weather.x > 0) {
        let wet = scene.weather.x;
        let to_eye = scene.eye.xyz - w; let dist = length(to_eye); let v = to_eye / max(dist, 0.001);
        // Puddles gather in world-fixed patches of flat, sheltered ground and spread as it soaks.
        let basin = 0.5 * value_noise(w.xz / PUDDLE_SIZE) + 0.28 * value_noise(w.xz / (PUDDLE_SIZE * 0.31) + 7) + 0.3 * drift.x;
        let brim = 1 - PUDDLE_COVER * (0.4 + 0.6 * wet);
        let pool = level * saturate(2 * wet) * smoothstep(brim, brim + 0.07, basin) * (1 - 0.75 * smoothstep(90, 260, dist));
        let n = normalize(mix(vec3f(0, 1, 0), normal, mix(0.28, 0.015, pool)));
        let r = reflect(-v, n); let away = 1 - saturate(dot(n, v));
        // The cloud deck they mirror: broken light and shade in the map's own hue, flaring with lightning.
        let hue = storm_fog_color();
        var storm_sky = rain_fog_color() * 1.6;
        storm_sky = mix(storm_sky, hue * dot(storm_sky, luma) / max(dot(hue, luma), 0.02), 0.5);
        var above = mix(mix(scene.fog_color.rgb, vec3f(0.52, 0.64, 0.82), 0.45), storm_sky, scene.weather.z);
        above *= 0.62 + 0.76 * value_noise(r.xz / max(r.y, 0.12) * 1.3 + scene.wind.zw * scene.wind.x * 0.02) + 1.5 * scene.weather.w;
        let film = wet * (0.03 + 0.34 * away * away * away) * (1.25 - roughness);
        let mirror = 0.16 + 0.70 * away * away * away;
        ground *= 1 - WET_DARKEN * wet * (1 + 0.8 * pool);
        ground = mix(ground, above, saturate(mix(film, mirror, pool) * PUDDLE_SHINE));
        // The sun mirrors in the puddles, and not while the storm overcasts it.
        if (scene.sun_color.w > 0) {
            ground += scene.sun_color.rgb * pow(saturate(dot(r, scene.sun_direction.xyz)), WET_GLOSS) * WET_SHINE
                    * (1.4 - 0.6 * roughness) * wet * vis * (1 - scene.weather.z) * pool;
        }
    }
    if (scene.weather.y <= 0 || drift.x <= 0) { return ground; }
    // Sheltered pockets fill first, then the snow closes over everything but the steep faces.
    let amount = scene.weather.y;
    let brightness = dot(albedo, luma);
    var cover = SNOW_COVER; var powder = drift.y; var lit = light;
    if (scene.bump.x == 4.0) {
        // Keep the blue sky bounce on Stratos. Other worlds have strongly coloured baked light.
        cover *= amount * smoothstep(0.05, 0.81, drift.x + 0.45 * amount);
        powder += 0.42 + 0.59 * brightness;
        lit = mix(light, vec3f(dot(light, luma)), 0.14);
    } else {
        // A deep layer hides the soil's colour and most of its grain.
        cover *= saturate(4 * amount) * smoothstep(0.72 - 0.70 * amount, 1.02 - 0.72 * amount, drift.x);
        powder = mix(0.6, 0.83, amount) + mix(0.4, 0.12, amount) * brightness + drift.y * mix(1.0, 0.5, amount);
        lit = 0.32 + 0.90 * snow_light(light, 0.1);
    }
    return mix(ground, vec3f(0.92, 0.95, 1.0) * powder * lit, cover);
}
// Same integer hash as renderer_shared::hash2d so grass follows the meadow boundaries.
fn land_hash(q: vec2f) -> f32 {
    let a = vec2u(q);
    let h = (a.x * 374761393u) ^ (a.y * 668265263u);
    let k = (h ^ (h >> 13u)) * 1274126177u;
    return f32((k ^ (k >> 16u)) & 65535u) / 65535.0;
}
fn land_field(p: vec2f) -> f32 {
    let i = floor(p);
    let f = smoothstep(vec2f(0), vec2f(1), fract(p));
    return mix(mix(land_hash(i), land_hash(i + vec2f(1,0)), f.x),
               mix(land_hash(i + vec2f(0,1)), land_hash(i + vec2f(1,1)), f.x), f.y);
}
fn ground_sample(uv: vec2f, slot: i32, dx: vec2f, dy: vec2f) -> vec4f {
    return textureSampleGrad(terrain_details, ground_sampler, uv, slot, dx, dy);
}
fn ground_marks(v: Out, dx: vec3f, dy: vec3f, base: vec3f, detail: f32, stain: vec4f, rock: vec4f, stone: vec3f,
                tip: vec3f) -> vec3f {
    var colour = base;
    // A near cell (bit 13) with a scar carries its scar layer (bits 3-12) and base tile (bits 16-23). The scar
    // against its untouched base tile leaves only the marks (burns, craters), never the legacy tile art.
    // Faces above cell level darken by an interpolated weight of damage in adjacent cells instead.
    let scar = (v.tile >> 3u) & 0x3ffu;
    if (scar >= 256u) {
        let cell_uv = 0.0078125 + fract(v.w.xz * 0.1) * 0.984375; // Texels 0.5..63.5, as near tiles.
        let gx = dx.xz * 0.0984375;
        let gy = dy.xz * 0.0984375;
        let marked = textureSampleGrad(terrain_tiles, image_sampler, cell_uv, i32(scar), gx, gy).rgb;
        let clean = textureSampleGrad(terrain_tiles, image_sampler, cell_uv, i32((v.tile >> 16u) & 0xffu), gx, gy).rgb;
        colour *= clamp(marked / max(clean, vec3f(0.03)), vec3f(0.0), vec3f(1.2));
    } else if ((v.tile & 0x2000u) == 0u) {
        let damage: f32 = smoothstep(0.08, 0.72, 1.0 - v.c.a + (stain.r - 0.5) * 0.30);
        colour *= 1.0 - damage * detail * 0.55;
    }
    let radius: f32 = length(v.uv);
    let court: f32 = (1.0 - smoothstep(13.0, 19.0, radius + 3.7 * (stain.r - 0.5))) * detail;
    if (court > 0.0) {
        let spoke: f32 = abs(sin(atan2(v.uv.y, v.uv.x + 0.0001) * 8.0));
        let ring: f32 = min(abs(radius - 7.8), abs(radius - 12.3));
        let joint: f32 = (1.0 - smoothstep(0.03, 0.09, spoke)) * smoothstep(6.7, 7.8, radius);
        let rim: f32 = 1.0 - smoothstep(0.06, 0.24, ring);
        let diamond: f32 = abs(radius - 10.1) + spoke * 1.7;
        let filigree: f32 = 1.0 - smoothstep(0.07, 0.23, abs(diamond - 1.18));
        let jewel: f32 = 1.0 - smoothstep(0.19, 0.68, diamond);
        let inlay: vec3f = mix(stone, vec3f(0.19, 0.29, 0.33), 0.65) * (0.52 + rock.r - joint * 0.33);
        let brass: vec3f = vec3f(0.57, 0.39, 0.16) * (rim + 0.83 * filigree);
        colour = mix(colour, inlay + brass + tip * jewel * 0.86, court);
    }
    return colour;
}
fn ground_material(v: Out, dx: vec3f, dy: vec3f, baked: vec3f) -> vec3f {
    var light = baked;
    let w: vec3f = v.w;
    let n: vec3f = normalize(v.n);
    let style: f32 = scene.bump.x;
    let dist: f32 = distance(scene.eye.xyz, w);
    let detail: f32 = 1.0 - smoothstep(65.0, 245.0, dist);
    // The field and a second, finer band break up the contours of each slope.
    let field: f32 = land_field(w.xz / 47.0);
    let patchiness: f32 = land_field(w.xz / 13.0);
    let region: f32 = field * 0.62 + patchiness * 0.38;
    let warp: vec2f = vec2f(field, patchiness) - vec2f(0.5);
    let p: vec2f = w.xz + warp * 2.4;
    let slope: f32 = 1.0 - abs(n.y);
    let cliff: f32 = smoothstep(0.07, 0.39, slope);
    let elevation: f32 = smoothstep(-30.0, 100.0, w.y - scene.remaster.z);
    let stain: vec4f = ground_sample(p / 47.3, 20, dx.xz / 47.3, dy.xz / 47.3);
    if (style == 4.0) {
        // Stratos. Cross two softly warped scales of powder so no single
        // direction forms long bands when viewed across a hillside.
        let bend: f32 = land_field(w.xz / 5.2);
        let q: vec2f = p + vec2f(1.7 * bend, 2.4 * patchiness);
        let crosswind: vec2f = vec2f(dot(q, vec2f(0.8, 0.6)), dot(q, vec2f(-0.6, 0.8))) + vec2f(4096.0, 4096.0);
        let bank: f32 = land_field(crosswind / vec2f(7.5, 5.4));
        let ripple: f32 = land_field((q + vec2f(bank, bend)) / vec2f(1.65, 2.1));
        let dust: f32 = land_field(crosswind / 0.38) - 0.5;
        let ice: f32 = smoothstep(0.14, 0.48, slope + 0.18 * (region - 0.5) + 0.09 * (bank - 0.5));
        let powder: vec3f = mix(vec3f(0.81, 0.89, 0.99), vec3f(0.99, 0.985, 0.99), region);
        let base: vec3f = mix(powder, vec3f(0.46, 0.69, 0.84), ice);
        // Fade individual crystals before the pixel footprint exceeds their size.
        let footprint: f32 = max(length(dx.xz), length(dy.xz));
        let fine: f32 = 1.0 - smoothstep(0.025, 0.13, footprint);
        let crystal: f32 = land_field(w.xz * 16.0);
        let frost: f32 = fine * ((crystal - 0.5) * 0.105 + 0.34 * smoothstep(0.94, 1.0, crystal));
        let soft: f32 = (bank - 0.5) * 0.068 + (ripple - 0.5) * 0.049;
        let relief: f32 = (soft + dust * 0.052 * (1.0 - smoothstep(0.10, 0.38, footprint))) * detail + frost;
        let slab: vec4f = ground_sample(p / 22.0, 18, dx.xz / 22.0, dy.xz / 22.0);
        var snow: vec3f = base + vec3f(1.0, 0.86, 0.65) * relief;
        let pocket: f32 = region + 0.38 * (land_field(w.xz / 2.8) - 0.5);
        let shelter: f32 = smoothstep(0.94, 0.99, n.y) * smoothstep(20.0, 30.0, length(v.uv)) * smoothstep(0.7, 1.0, v.c.a);
        if (scene.grass.z > 0.0) { snow *= 1.0 - 0.32 * scene.grass.z * smoothstep(scene.grass.x, scene.grass.y, pocket) * shelter * detail; }
        let marked: vec3f = ground_marks(v, dx, dy, snow, detail, stain, slab, vec3f(0.44, 0.49, 0.66), vec3f(0.99, 0.98, 1.0));
        let deposit: f32 = (1.0 - ice) * (0.32 + 0.48 * (1.0 - bank));
        return remastered_ground(marked, light, w, n, 0.85, vec2f(deposit, relief * 0.38), 0.0);
    }
    let variation: f32 = clamp(region + 0.67 * (stain.r - 0.5), 0.0, 1.0);
    // Each world has its own substrate, top layer, highlights and exposed rock.
    var soil: vec3f = vec3f(0.44, 0.29, 0.15);
    var top: vec3f = vec3f(0.24, 0.37, 0.17);
    var tip: vec3f = vec3f(0.56, 0.64, 0.28);
    var stone: vec3f = vec3f(0.39, 0.39, 0.36);
    var cover: f32 = variation + 0.09 - slope * 0.72;
    var scale: f32 = 7.0;
    var seams: f32 = 0.0;
    if (style == 1.0) {
        soil = vec3f(0.62, 0.34, 0.17);
        top = vec3f(0.74, 0.51, 0.27);
        tip = vec3f(0.96, 0.81, 0.51);
        stone = vec3f(0.60, 0.37, 0.26);
        cover = variation - 0.02;
        scale = 12.0;
    } else if (style == 2.0) {
        soil = vec3f(0.42, 0.27, 0.23);
        top = vec3f(0.28, 0.24, 0.27);
        tip = vec3f(0.59, 0.51, 0.51);
        stone = vec3f(0.29, 0.25, 0.28);
        seams = smoothstep(0.41, 0.69, 1.0 - variation + 0.08 * (1.0 - elevation));
    } else if (style == 3.0) {
        soil = vec3f(0.37, 0.15, 0.18);
        top = vec3f(0.56, 0.28, 0.19);
        tip = vec3f(0.84, 0.65, 0.39);
        stone = vec3f(0.38, 0.29, 0.32);
        seams = smoothstep(0.22, 0.63, patchiness);
        scale = 9.0;
    } else if (style == 5.0) {
        soil = vec3f(0.33, 0.45, 0.64);
        top = vec3f(0.55, 0.58, 0.83);
        tip = vec3f(0.93, 0.91, 1.0);
        stone = vec3f(0.51, 0.52, 0.74);
        seams = 0.46;
        scale = 18.0;
    }
    let moss = ground_sample(p / scale, 16, dx.xz / scale, dy.xz / scale);
    let earth: vec4f = ground_sample((p + warp) / 5.3, 17, dx.xz / 5.3, dy.xz / 5.3);
    let vein: vec4f = ground_sample(p / 16.0, 19, dx.xz / 16.0, dy.xz / 16.0);
    var rock: vec4f = ground_sample(p / 22.0, 18, dx.xz / 22.0, dy.xz / 22.0);
    if (cliff > 0.0) {
        // Offset the vertical projections independently so long cliffs have no regular rows.
        let shear: vec2f = vec2f(sin(w.y * 0.057 + field * 4.0), cos(w.y * 0.043 + patchiness * 2.0));
        let offset: vec2f = 6.0 * warp + 3.4 * shear;
        let side: vec4f = ground_sample((w.zy + offset) / 27.1, 18, dx.zy / 27.1, dy.zy / 27.1);
        let front: vec4f = ground_sample((w.xy - offset.yx) / 31.7, 18, dx.xy / 31.7, dy.xy / 31.7);
        rock = mix(rock, mix(front, side, n.x*n.x / max(0.001, dot(n.xz,n.xz))), cliff);
    }
    // Height blends leave earth in the low spaces between stones and cushions of moss.
    let growth: f32 = smoothstep(0.31, 0.63, cover + (moss.r - earth.r) * 0.89);
    let low: vec4f = mix(earth, moss, growth);
    let exposure: f32 = smoothstep(0.35, 0.71, cliff + 0.24 * elevation + 0.17 * (1.0 - region) + (rock.r - low.r) * 0.91);
    let surface: vec4f = mix(mix(low, vein, seams), rock, exposure);
    let leaf: vec4f = ground_sample((p + warp) / 5.8, 21, dx.xz / 5.8, dy.xz / 5.8);
    let leaf_cover: f32 = growth * detail * (1.0 - exposure) * (1.0 - step(1.5, style));
    let sparkle: f32 = (leaf.r - 0.48) * leaf_cover;
    let fleck: f32 = smoothstep(0.23, 0.93, variation + 1.1 * (moss.r - 0.5) + sparkle);
    let canopy: vec3f = mix(top, tip, fleck);
    let ground_tone: vec3f = soil * (0.74 + earth.r * 0.42 + stain.r * 0.15);
    let strata: f32 = sin(w.y * 0.52 + rock.r * 2.4 + field * 8.0 + patchiness * 3.0);
    let mineral: vec3f = stone * (0.97 + (rock.r - 0.5) * (0.25 + 0.37 * detail) + 0.18 * field + strata * 0.07 * detail);
    var colour: vec3f = mix(mix(ground_tone, canopy, growth), mineral, exposure);
    colour *= 0.87 + field * 0.17 + patchiness * 0.10 + (stain.r - 0.5) * 0.39 + sparkle * 0.83;
    // Soft contact shade under groups of tufts. Reconstruct the placement field without
    // a shadow draw or a coverage texture. Keep the stone courts and scars clear.
    if (scene.grass.z > 0.0) {
        let local: f32 = region + 0.38 * (land_field(w.xz / 2.8) - 0.5);
        var density: f32 = scene.grass.z * smoothstep(scene.grass.x, scene.grass.y, local);
        density *= smoothstep(0.69, 0.94, n.y) * smoothstep(0.7, 1.0, v.c.a) * smoothstep(20.0, 30.0, length(v.uv));
        colour *= 1.0 - 0.17 * density * detail;
        if (style == 0.0) {
            // Temper coloured baked light on meadows, retaining the fountain glow.
            let luma: f32 = dot(light, vec3f(0.299, 0.587, 0.114));
            light = mix(light, vec3f(luma), 0.26 * growth * (1.0 - exposure));
            colour = mix(colour, vec3f(0.37, 0.50, 0.21), 0.28 * density * (1.0 - exposure));
        }
    }
    colour = ground_marks(v, dx, dy, colour, detail, stain, rock, stone, tip);
    let softness = 1.0 - 0.63 * (1.0 - cliff) * step(3.5, style);
    // Two scales of broken soil crust. The fine band disappears first as the pixel footprint grows.
    let crust = ground_sample((p + 1.8 * warp) / 8.6, 20, dx.xz / 8.6, dy.xz / 8.6);
    let grit = ground_sample((p.yx - warp) / 3.9, 20, dx.zx / 3.9, dy.zx / 3.9);
    let fine = 1.0 - smoothstep(25.0, 105.0, dist);
    let texture_gain = (1.0 - 0.52 * cliff) * (1.0 - 0.46 * seams);
    let grain = ((crust.r - 0.5) * 0.69 + (grit.r - 0.5) * fine * 0.76) * texture_gain;
    let slope_noise = (crust.gb - vec2f(0.5)) * 0.52 + (grit.bg - vec2f(0.5)) * fine * 0.38;
    let grad = (surface.gb - vec2f(0.5) + slope_noise * texture_gain) * (2.6 * scene.bump.y * detail);
    let normal: vec3f = normalize(n + vec3f(grad.x, 0.0, grad.y));
    let relief: f32 = dot(normal - n, scene.sun_direction.xyz) * 0.85;
    let albedo: vec3f = colour * (0.91 + detail * softness * clamp((surface.r - 0.51) * 0.67 + grain + relief, -0.46, 0.56));
    var deposit = smoothstep(0.54, 0.94, n.y) *
                  (0.32 * field + 0.51 * patchiness + 0.35 * (0.5 - surface.r) + 0.08);
    // A fountain's warmth keeps its stone court partly clear, so the rings stay readable.
    deposit *= 1.0 - 0.68 * (1.0 - smoothstep(11.0, 20.0, length(v.uv)));
    let powder_detail = detail * (0.21 * grain + 0.13 * (moss.r - 0.5) + 0.12 * relief);
    var result = remastered_ground(albedo, light, w, normal, surface.a, vec2f(deposit, powder_detail), smoothstep(0.955, 0.992, n.y));
    let fissure: f32 = (1.0 - smoothstep(0.22, 0.36, vein.r)) * seams * (1.0 - exposure) * detail;
    if (style == 2.0) {
        result += vec3f(1.35, 0.36, 0.045) * fissure;
    } else if (style == 3.0) {
        result *= vec3f(1.0) - vec3f(0.24, 0.65, 0.56) * fissure;
    } else if (style == 5.0) {
        result += vec3f(0.26, 0.46, 0.63) * fissure;
    }
    return result;
}
fn fogged(rgb: vec3f, w: vec3f, additive: bool) -> vec3f {
    if (scene.fog.z <= 0 || scene.material.z != 0) { return rgb; }
    let d = dot(w - scene.eye.xyz, scene.view_dir.xyz);
    var f = clamp((scene.fog.y - d) / max(scene.fog.y - scene.fog.x, 0.001), 0, 1);
    if (scene.fog.w != 0) { f = exp(-d * scene.view_dir.w); }
    if (scene.remaster.x > 0) { return remastered_fog(rgb, w, additive, f); }
    if (additive) { return rgb*f; }
    return mix(scene.fog_color.rgb, rgb, f);
}
// Terrain/material selectors are uniform per draw, but tile layers vary between triangles.
// Explicit gradients keep all samples valid across those nonuniform branches.
// Remastered sun shadow pass: depth seen from the sun; textured materials cut their alpha shapes (foliage).
struct ShadowOut { @builtin(position) p: vec4f, @location(0) uv: vec2f, @location(1) a: f32, @location(2) reveal: f32 }
fn shadow_vertex(v: In) -> ShadowOut {
    var o: ShadowOut;
    o.p = scene.shadow_matrix * (scene.world * vec4f(v.p, 1));
    o.uv = v.uv; o.a = v.c.a; o.reveal = reveal_alpha(v.p.y);
    return o;
}
@vertex fn vs_shadow(v: In) -> ShadowOut { return shadow_vertex(v); }
@vertex fn vs_shadow_flora(v: In, i: Inst) -> ShadowOut { return shadow_vertex(flora_vertex(v, i)); }
@fragment fn ps_shadow(v: ShadowOut) {
    if (scene.options.x > 0.5 && (scene.material.x & 0x10000u) != 0) {
        var a = textureSample(image, image_sampler, v.uv).a;
        if ((scene.material.x & 8u) != 0) { a *= v.a; }
        if (a < 0.5) { discard; }
    }
    if (v.reveal < 0.5) { discard; } // A building under construction casts only the part that has risen.
}
// A 4x4 ordered dither threshold in (0, 1).
const bayer = array<u32, 16>(0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5);
fn bayer4(q: vec2u) -> f32 { var m = bayer; return (f32(m[q.y * 4 + q.x]) + 0.5) / 16; }
@fragment fn ps_main(v: Out) -> @location(0) vec4f {
    let dx = dpdx(v.uv); let dy = dpdy(v.uv);
    let world_dx = dpdx(v.w); let world_dy = dpdy(v.w);
    let wx = world_dx.xz; let wy = world_dy.xz;
    if (scene.remaster.y > 0) { return vec4f(remastered_sky(v.w), 1.0); }
    if (scene.material.y != 0) {
        let flags = scene.material.x;
        var tex = vec4f(1);
        if ((flags & 0x10000u) != 0 && scene.options.x > 0.5) {
            tex = textureSampleGrad(image, image_sampler, v.uv, dx, dy);
        }
        if (scene.options.y > 0.5) { tex = vec4f(vec3f(dot(tex.rgb, vec3f(0.299, 0.587, 0.114))), tex.a); }
        var rgb = v.c.rgb; var alpha = v.c.a;
        if ((flags & 0x10000u) != 0) {
            var diffuse = v.c.rgb;
            if ((flags & 4u) != 0) { diffuse = v.c.aaa; }
            rgb = tex.rgb;
            if ((flags & 1u) != 0) { rgb *= diffuse; }
            else if ((flags & 2u) != 0) { rgb += diffuse; }
            alpha = tex.a;
            if ((flags & 8u) != 0) { alpha *= v.c.a; }
        }
        alpha *= scene.options.w;
        let luma = vec3f(0.299, 0.587, 0.114);
        if (scene.air.y > 3.5) {
            // Remastered molten column (ParticleBatch::Look::lava): the texture's brightness as heat, hottest
            // where the column faces the eye, with bands rising through it; past 1 it feeds the bloom.
            let to_eye = scene.eye.xyz - v.w; let across = length(to_eye.xz); let n = normalize(v.n);
            let facing = mix(1.0, abs(dot(n.xz, to_eye.xz / max(across, 0.001))), saturate(1.5 * across / max(length(to_eye), 0.001)));
            var heat = saturate((dot(tex.rgb, luma) - 0.3) / 0.65);
            heat += LAVA_FLOW * sin(v.w.y * 0.07 - scene.wind.x * 3.1 + 2.3 * n.x) * sin(v.w.y * 0.043 - scene.wind.x * 1.7 + 1.9 * n.z + 1.3);
            heat = saturate(heat * (1 - LAVA_RIM + LAVA_RIM * facing));
            var ramp = mix(vec3f(1.0, 0.72, 0.2), vec3f(1.0, 0.95, 0.78), (heat - 0.75) / 0.25);
            if (heat < 0.4) { ramp = mix(vec3f(0.30, 0.03, 0.01), vec3f(1.0, 0.32, 0.04), heat / 0.4); }
            else if (heat < 0.75) { ramp = mix(vec3f(1.0, 0.32, 0.04), vec3f(1.0, 0.72, 0.2), (heat - 0.4) / 0.35); }
            // Only the hottest core goes past 1: brighter orange would be bleached towards pink by the tone map.
            rgb = ramp * (0.55 + 0.45 * heat) * mix(1.0, LAVA_BRIGHTNESS, heat * heat * heat);
        } else if (scene.air.y > 0) {
            // Ash, rain, hail and snow take the scene's light, a lightning flash and nearby glows.
            let day = dot(scene.ambient.rgb + sun_light(), luma);
            rgb = rgb * min(select(0.42 + 0.62 * day, 0.72 + 0.42 * day, (flags & 0x10000u) != 0), 1.5) + v.light * 0.55;
            if (scene.air.y > 2.5) { rgb = tex.rgb * v.c.rgb * EMBER_GLOW; }
            else if (scene.air.y > 1.5) { rgb = vec3f(0.95, 0.92, 0.87) * v.c.r * min(0.36 + 0.55 * day, 1.15) + v.light * 0.45; } // Grey flakes.
            else { alpha = saturate(alpha * (1 + 0.9 * dot(v.light, luma) + 0.6 * scene.weather.w)); }
        }
        // Remastered plants switching detail level: the near (opaque) pass dissolves each model by its alpha.
        if (scene.material.w == 1u && is_foliage(v.tile) && alpha < 0.999) {
            if (alpha < bayer4(vec2u(v.p.xy) & vec2u(3))) { discard; }
        }
        if ((flags & 0x20000000u) == 0 && alpha < 1.0/255.0) { discard; }
        if (scene.options.z > 0) {
            let size = textureDimensions(scene_depth);
            let at = min(vec2u(v.p.xy), size - 1);
            let fade = clamp((scene_view_z(textureLoad(scene_depth, at, 0)) - scene_view_z(v.p.z)) / SOFT_PARTICLE_RANGE, 0, 1);
            alpha *= fade;
            if ((flags & 0x7f00u) == 0x400u) { rgb *= fade; } // Darkening blends by colour, not alpha.
        }
        if ((flags & 1u) != 0 && scene.material.z == 0 && scene.material.w == 0) {
            if (scene.remaster.x > 0 && scene.sun_color.w > 0) { rgb = remastered_light(v.n, v.point_only, v.w, rgb); }
            else { rgb *= v.light; }
        }
        if (is_foliage(v.tile)) { rgb = foliage(rgb, v.w, v.n, v.tile, v.detail, v.uv.y); }
        return vec4f(fogged(rgb, v.w, (flags & 0x7f00u) == 0x2000u), alpha);
    }
    var layer = 7u;
    if ((v.tile & 0x80000000u) != 0) { layer = v.tile & 7u; }
    if (scene.bump.w == 2) {
        // Glows (spells, souls) keep half of what would pass white, so a fierce one still pools on lit ground.
        let glow = v.c.rgb + v.light;
        let colour = ground_material(v, world_dx, world_dy, min(saturate(glow) + 0.5 * max(glow - 1, vec3f(0)), vec3f(1.6)));
        return vec4f(fogged(colour, v.w, false), 1.0);
    }
    var base: vec4f;
    if (layer == 7u) {
        base = textureSampleGrad(terrain_tiles, image_sampler, v.uv, i32(v.tile & 0xffffu), dx, dy);
    } else if (layer == 6u) {
        base = textureSampleGrad(terrain_edge, image_sampler, v.uv, dx, dy);
    } else {
        let window = scene.windows[layer];
        base = textureSampleGrad(terrain_windows, image_sampler, (v.w.xz-window.xy)*window.z, i32(layer), wx*window.z, wy*window.z);
    }
    let light = saturate(v.c.rgb + v.light);
    var lit = base.rgb * light;
    if (scene.remaster.x > 0) { lit = remastered_ground(base.rgb, light, v.w, vec3f(0, 1, 0), 0.7, vec2f(0), 0.0); }
    var rgb = fogged(lit, v.w, false);
    if (layer == 7u && scene.options.w > 0) {
        let tile = v.tile >> 16u;
        let slot = tile_details.slots[tile >> 2u][tile & 3u] & 255u;
        let dt = textureSampleGrad(terrain_details, image_sampler, v.uv, i32(slot), dx, dy);
        var k = 0.0;
        if (dt.b != 0) {
            // Bump detail maps when bump.w is set, else the detail texture's intensity.
            k = select(dt.a, 1-clamp(4*dot(dt.rgb-vec3f(0.5),scene.bump.rgb-vec3f(0.5)),0,1), scene.bump.w > 0);
        }
        rgb *= 1-k*v.detail;
    }
    return vec4f(rgb,base.a);
}
