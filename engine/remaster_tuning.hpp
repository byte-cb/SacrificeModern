#pragma once
// Remastered Look tuning: every adjustable value in one place. Edit a value and rebuild; both the desktop
// and the browser builds read these. The shader values are added to the HLSL and WGSL sources as constants
// when the renderers start (see shader_constants below). Each comment gives a sensible range as [min, max]
// and what raising the value does. Nothing here affects the simulation.
#include <array>
#include <format>
#include <string>
#include <utility>

namespace sacrifice::tuning {
// ---- Christmas decorations (option 'fest', off by default) ----
inline constexpr float festive_props = 1.0f;    // [0, 3]     Presents and candy canes around each base.
inline constexpr float festive_spread = 9.0f;   // [2, 30]    How far out from a base its props may stand.
inline constexpr float festive_tree_share = .65f; // [0, 1]   Share of a map's own trees with lights.
inline constexpr float festive_bulb_spacing = 1.4f; // [.5, 5] World distance between bulbs on a string.
inline constexpr float festive_bulb_size = .17f; // [.05, .6] Size of a bulb.
inline constexpr float festive_halo = .28f;     // [0, 1]     Opacity of the soft glow drawn around each bulb.
inline constexpr float festive_halo_size = 3.2f; // [1, 10]   Size of that glow, times the bulb's.
inline constexpr float festive_bulb_lift = .4f; // [0, 2]    How far a bulb is drawn off its surface, towards the eye.
inline constexpr float festive_sag = .7f;       // [0, 3]     How far a building's string sags between fixings.
inline constexpr float festive_open_rings = 2;  // [1, 7]     Height per ring of lights on open frames, such as manaliths.
inline constexpr float festive_twinkle = 1.8f;  // [0, 10]    Speed of the twinkle.
inline constexpr int festive_tree_bulbs = 90;   // [0, 300]   Most bulbs on one tree.
inline constexpr int festive_building_bulbs = 320; // [0, 500] Most bulbs on one building part.
inline constexpr int festive_bulb_limit = 8000; // [0, 40000] Most sprites (bulbs and their glows) drawn at once.
inline constexpr float festive_range = 150.0f;  // [40, 500]  Distance at which the lights have faded out.
inline constexpr int festive_light_count = 8;   // [0, 32]    Soft lights cast by the nearest trees and lamp posts.
inline constexpr float festive_light = .7f;     // [0, 4]     Strength of those lights.

// ---- Bloom (glow around bright light) ----
inline constexpr float bloom_strength = .16f;   // [0, 1]     Overall glow amount.
inline constexpr float bloom_threshold = 1.05f; // [.5, 2]    Brightness (linear) where glow starts.
inline constexpr float bloom_knee = .45f;       // [0, 1]     Softness of the start of the glow.

// ---- Colour grade and tone ----
inline constexpr float exposure = 1.05f;        // [.5, 2]    Overall brightness before tone mapping.
inline constexpr float saturation = 1.0f;       // [0, 2]     1 keeps the original colour intensity.
inline constexpr float contrast = .12f;         // [0, 1]     Blend towards an S-curve.
inline constexpr float vignette = .22f;         // [0, 1]     Darkening at the screen corners.
inline constexpr float shadow_tint = .12f;      // [0, .5]    Dark tones lean to the world's ambient hue.
inline constexpr float light_tint = .08f;       // [0, .5]    Bright tones lean to the world's sun hue.

// ---- Ambient occlusion (contact shading) ----
inline constexpr float ao_radius = 3.0f;        // [.5, 10]   World radius searched for occluders.
inline constexpr float ao_strength = 1.2f;      // [0, 4]     Darkening amount.
inline constexpr float ao_bias = .15f;          // [0, .5]    Ignores nearly flat surroundings (less noise).

// ---- Fog, mist and sky ----
inline constexpr float fog_ease = 3.0f;         // [1, 6]     Fog falloff over the map's fog range; higher
                                                //            clears near ground and thickens far ground.
inline constexpr float mist_strength = .45f;    // [0, 1]     Most low-ground mist can hide.
inline constexpr float mist_density = 1.4f;     // [0, 5]     How quickly the mist builds with distance.
inline constexpr float mist_floor = 1.0f / 6;   // [0, 1]     Mist floor as a fraction of the map's height range.
inline constexpr float mist_falloff = .2f;      // [.05, 1]   Mist thinning height, fraction of the range.
inline constexpr float fog_sun_tint = .45f;     // [0, 1.5]   Sun colour in fog when looking towards the sun.
inline constexpr float fog_sun_focus = 8.0f;    // [1, 64]    Narrowness of that sun-lit fog.
inline constexpr float horizon_haze = .35f;     // [0, 1]     Sky fades into the fog colour at the horizon.
inline constexpr float horizon_focus = 6.0f;    // [1, 16]    Narrowness of the horizon haze band.
inline constexpr float sun_core = .4f;          // [0, 2]     Bright glow right around the sun.
inline constexpr float sun_core_focus = 48.0f;  // [8, 512]   Size of that glow (higher is smaller).
inline constexpr float sun_halo = .12f;         // [0, 1]     Wide halo around the sun.
inline constexpr float sun_halo_focus = 6.0f;   // [1, 32]    Size of the halo (higher is smaller).

// ---- Soft particles ----
inline constexpr float soft_particle_range = 1.5f; // [.1, 10] World distance over which smoke, glows and
                                                   //          spell sprites fade into the surface behind.

// ---- Sun shadows ----
inline constexpr float shadow_strength = .6f;   // [0, 1]     Sunlight removed from models in shadow.
inline constexpr float shadow_ground = .5f;     // [0, .9]    Ground darkening in shadow.
inline constexpr float ground_brightness = 1.2f; // [.5, 2]   Overall ground (terrain) lighting.
inline constexpr float bump_relief = .45f;      // [0, 1]     Sunlight on remastered surface normals.
inline constexpr float terrain_shadows = 0;     // [0, 1]     1: hills cast sun shadows too. Off, since the
                                                //            original's ground lighting already shades them and
                                                //            low suns stretch them into hard, faceted shapes.
inline constexpr float shadow_range = 160.0f;   // [30, 400]  Half-width of the shadowed square around the view;
                                                //            larger reaches further but blurs the shadows.
inline constexpr float shadow_map_size = 2048;  // [512, 4096] Shadow map resolution (texels per side).
inline constexpr float shadow_bias = .15f;      // [0, 2]     World distance that hides self-shadow speckle;
                                                //            too high detaches shadows from their casters.
inline constexpr float shadow_softness = 1.0f;  // [.5, 4]    Shadow edge blur, in shadow-map texels.
inline constexpr float shadow_min_elevation = .35f; // [0, 1] Lowest sun height used, so shadows of a low
                                                    //        sun do not stretch across the map.

// ---- Model lighting ----
inline constexpr float light_wrap = .25f;       // [0, 1]     Softens the lit/shadow edge on models.
inline constexpr float sky_ambient_base = 1.0f; // [0, 1.5]   Ambient on downward-facing surfaces.
inline constexpr float sky_ambient_up = .35f;   // [0, 1]     Extra ambient on upward-facing surfaces.
inline constexpr float rim_light = .35f;        // [0, 1.5]   Sunlit rim on edges away from the sun.
inline constexpr float light_max = 1.6f;        // [1, 3]     Brightest a model can be lit.
inline constexpr float model_brightness = 1.15f; // [.5, 2]   Overall model (creature, building) lighting.
inline constexpr float point_light_peak = 2.0f; // [1, 20]    Strongest channel of a nearby glow (spells, souls); a
                                                //            fiercer one keeps its hue instead of bleaching white.

// ---- Spell glows (Volcano) ----
inline constexpr float lava_light = 1.4f;       // [.5, 4]    Strength of the eruption's own glow (originally 20,
                                                //            which turns everything in reach white).
inline constexpr float lava_glow = 1.2f;        // [0, 2]     A wide, dim glow from the eruption that warms the land.
inline constexpr float lava_glow_range = 480.0f; // [200, 1000] Reach of that wide glow.
inline constexpr float lava_pulse = .07f;       // [0, .3]    How far those glows swell and dim, over seconds (the
                                                //            original re-rolls 20% of its light every tick).
inline constexpr float lava_brightness = 2.0f;  // [1, 5]     The lava column's hottest core (past 1 it blooms).
inline constexpr float lava_rim = .45f;         // [0, 1]     How much darker and redder its sides are than its core.
inline constexpr float lava_flow = .18f;        // [0, .5]    Bright bands rising through the column.

// ---- Weather ----
inline constexpr float weather_density = 2.0f;  // [1, 4]     Base copies per drop. Rain adds one, snow two.
inline constexpr float rain_opacity = 3.8f;     // [1, 8]     Rain streak opacity, times the original's.
inline constexpr float rain_width = .62f;      // [.2, 6]    Rain streak width, times the original's.
inline constexpr float rain_length = .92f;      // [.5, 4]    Rain streak length, times the original's.
inline constexpr int rain_far_count = 3200;     // [0, 8000]  Fine distant streaks, beyond the simulated drops.
inline constexpr float rain_far_opacity = .62f; // [0, 1]     Their opacity.
inline constexpr float rain_sheets = .7f;       // [0, 1]     How unevenly the rain mist drifts past, in broad curtains.
inline constexpr int snow_far_count = 3000;     // [0, 8000]  Small distant flakes, beyond the simulated ones.
inline constexpr float snow_far_opacity = .95f; // [0, 1]     Their opacity.
inline constexpr float gust_strength = 1.0f;    // [0, 1.2]   Gusts rolling through falling rain, hail and snow.
inline constexpr float wet_darken = .3f;        // [0, .6]    Ground darkening when fully wet.
inline constexpr float wet_shine = .5f;         // [0, 2]     Sun glint on wet ground (puddles), once the sky clears.
inline constexpr float wet_gloss = 140.0f;      // [4, 512]   Tightness of the glint (higher is smaller, sharper).
inline constexpr float puddle_size = 9.0f;      // [2, 40]    World size of the wet patches that catch the glint.
inline constexpr float puddle_cover = .28f;     // [0, 1]     Share of flat, low ground that puddles when soaked.
inline constexpr float puddle_shine = .85f;     // [0, 1]     Sky mirrored by puddles and wet soil.
inline constexpr float wet_rise_seconds = 20.0f;   // [1, 120]  Time for heavy rain to soak the ground.
inline constexpr float wet_dry_seconds = 60.0f;    // [1, 600]  Time for the ground to dry.
inline constexpr float wet_model_darken = .22f; // [0, .6]    Darkening of soaked trees, buildings and creatures.
inline constexpr float wet_model_shine = 1.1f;  // [0, 2]     Sky and sun reflected by them while wet.
inline constexpr float snow_cover = .97f;       // [0, 1]     Most ground snow can cover.
inline constexpr float snow_models = .95f;      // [0, 1]     Most snow on the upward faces of trees and buildings.
inline constexpr float snow_movers = .4f;       // [0, 1]     The same on creatures and wizards (a dusting).
inline constexpr float snow_bury = .42f;        // [0, 1]     How deep settled snow buries grass and flowers.
inline constexpr float snow_shadow_fade = .7f;  // [0, 1]     Sun shadows faded while snow falls (overcast).
inline constexpr float snow_sun_dim = .2f;      // [0, 1]     Direct sunlight on models dimmed while snow falls.
inline constexpr float snow_fog_distance = 620.0f; // [100, 3000] Snow haze: distance it hides about two thirds of
                                                   //  the view in full snowfall (lower is thicker).
inline constexpr float snow_fog_start = 30.0f;  // [0, 200]   Clear distance around the camera before it starts.
inline constexpr float snow_sky_haze = .85f;    // [0, 1]     Horizon hidden in the same haze.
inline constexpr float snow_rise_seconds = 90.0f;  // [1, 600]  Time for heavy snow to settle.
inline constexpr float snow_melt_seconds = 120.0f; // [1, 600]  Time for settled snow to melt.
inline constexpr float ember_size = 1.2f;       // [.5, 4]    Ember size, times the original's.
inline constexpr float ember_halo = .3f;        // [0, 1]     Opacity of the soft glow drawn around each ember.
inline constexpr float ember_halo_size = 2.2f;  // [1, 10]    Size of that glow, times the ember's.
inline constexpr float ember_glow = 2.6f;       // [1, 4]     Brightness of an ember (past 1 it feeds the bloom).
inline constexpr float ember_warmth = .9f;      // [0, 1]     Warm cast over the view while embers fall.
inline constexpr float ember_smoke = .6f;       // [0, 1]     Smoke in the sky and air under embers, next to ash.
inline constexpr int ember_far_count = 2200;    // [0, 8000]  Small distant embers, beyond the simulated ones.
inline constexpr int ash_far_count = 3000;      // [0, 8000]  Small distant ash flakes, beyond the simulated ones.
inline constexpr float ash_sun_dim = .4f;       // [0, 1]     Direct sunlight on models dimmed under ash.
inline constexpr float ash_shadow_fade = .75f;  // [0, 1]     Sun shadows faded under ash.
inline constexpr float smoke_fog_distance = 560.0f; // [100, 3000] Ash and ember smoke: distance it hides about two
                                                   //  thirds of the view (lower is thicker).
inline constexpr float smoke_fog_start = 25.0f; // [0, 200]   Clear distance around the camera before it starts.
inline constexpr float smoke_sky_haze = .9f;    // [0, 1]     Horizon hidden in the same smoke.
inline constexpr float ash_desaturate = .3f;    // [0, 1]     Colour drained while ash falls.
inline constexpr float ash_dim = .12f;          // [0, .5]    Light dimmed while ash falls.
inline constexpr float lightning_flash = .15f;  // [0, 3]     Extra exposure (everywhere) during a lightning flash.
inline constexpr float lightning_light = 1.5f;  // [0, 4]     Extra light on sunlit surfaces during a flash; it
                                                //            lights the scene from the sun's side, casting shadows.
inline constexpr float lightning_shadow = 1.5f; // [0, 2]     How far a flash brings back the shadows a storm faded.
inline constexpr float terrain_detail_range = 220.0f; // [88, 400] Distance the land keeps full-detail
                                                     //  cells (the original's 88, shrunk while moving).
inline constexpr float storm_shadow_fade = .85f; // [0, 1]    Shadows faded under heavy rain or hail (overcast).
inline constexpr float storm_sun_dim = .35f;    // [0, 1]     Direct sunlight on models dimmed under heavy rain or hail.
inline constexpr float storm_dim = .2f;         // [0, .6]    Light dimmed under heavy rain or hail.
inline constexpr float storm_desaturate = .2f;  // [0, 1]     Colour drained under heavy rain or hail.
inline constexpr float storm_sky_darken = .45f; // [0, .9]    Sky darkening under heavy rain or hail.
inline constexpr float storm_fog_darken = .35f; // [0, .9]    Fog darkening under heavy rain or hail.
inline constexpr float rain_fog_distance = 400.0f; // [100, 3000] Rain mist: distance it hides about two thirds
                                                   //  of the view at full rain or hail (lower is thicker).
inline constexpr float rain_fog_light = .4f;       // [0, 2]    Rain mist brightness, times the scene's light
                                                   //           (rain scatters light, so it is paler than the land).
inline constexpr float rain_fog_start = 20.0f;     // [0, 200]  Clear distance around the camera before it starts.
inline constexpr float rain_sky_haze = .9f;        // [0, 1]    Horizon hidden in the rain mist, so far land melts
                                                   //           into the sky.
inline constexpr float storm_fog_grey = .6f;       // [0, 1]    Colour drained from fog and sky under rain or hail.
inline constexpr float storm_cloud_flash = 1.6f;   // [0, 4]   Sky brightening during a lightning flash, at its
                                                   //          brightest on the sun's side (where the flash lights from).
inline constexpr float lightning_sky_focus = 3.0f; // [1, 12]  How tightly that glow gathers on the sun's side.
inline constexpr float lightning_sky_ambient = .08f; // [0, .5] Faint flicker over the whole sky during a flash.
inline constexpr float lightning_fog = .45f;       // [0, 2]   Distant fog lit by the flash on the sun's side.
inline constexpr float splash_share = 1.0f;     // [0, 1]     Share of the drawn raindrops that splash where they
                                                //            hit the ground (within 50 of the camera).
inline constexpr float splash_count = 160.0f;   // [0, 1000]  Far splashes (beyond the drops) per circle of
                                                //            splash_radius, at full rain.
inline constexpr float splash_radius = 65.0f;   // [5, 120]   Radius of the far splash area ahead of the camera.
inline constexpr float splash_size = .45f;      // [.1, 2]    Widest a splash ring grows.
inline constexpr float splash_seconds = .4f;    // [.1, 2]    Life of one splash.
inline constexpr float splash_opacity = .8f;    // [0, 1]     Splash opacity at its start.

// Vegetation (plants, trees and the grass layer).
inline constexpr float wind_strength = .35f;    // [0, 1]     Calm-weather wind: how much plants sway.
inline constexpr float wind_storm = .65f;       // [0, 2]     Wind added under heavy rain or hail.
inline constexpr float wind_bend = .14f;        // [0, .5]    Sway at full wind, per unit of plant height (tapered).
inline constexpr float foliage_sun = .25f;      // [0, 1]     Extra sunlight on sunlit plants (shadowed ones miss it).
inline constexpr float foliage_backlight = .35f; // [0, 1.5]  Glow of leaves and grass looking towards the sun.
inline constexpr float foliage_sheen = .12f;    // [0, 1]     Sunlit specular sheen on curved blades and leaves.
inline constexpr float foliage_tint = .12f;     // [0, .4]    Per-plant colour variation (hue and brightness).
inline constexpr float foliage_root = .55f;     // [0, 1]     Brightness at a plant's root (darker in its own shade).
inline constexpr float foliage_root_height = 1.5f; // [.1, 10] Height over which that root shade lifts.
inline constexpr float widget_min_range = 100.0f; // [20, 200] Shortest plant draw range (before the scale),
                                                 //           the same for every plant kind and view detail.
inline constexpr float widget_range_scale = 1.5f; // [1, 3]   Plant draw range, times the original's.
inline constexpr float widget_copies = 1.0f;    // [0, 6]     Extra drawing-only copies of each small plant.
inline constexpr float widget_copy_max_height = 3.0f; // [0, 20] Tallest plant model that gets copies (not trees).
inline constexpr float widget_copy_spread = 2.5f; // [.5, 10] How far from its plant a copy is placed.
inline constexpr float grass_density = 1.5f;    // [0, 4]     Grass tufts (three blades each) per square unit on the
                                                //            lushest ground.
inline constexpr float grass_lod_distance = 82.f; // Simplify blades only when the whole chunk is distant.
inline constexpr float grass_range = 150.0f;    // [20, 200]  Distance the grass layer reaches (thinned like the plants,
                                                //            by flora_thin_start and flora_far_keep).
inline constexpr float grass_height = .85f;     // [.2, 2]    Average blade height.
inline constexpr float clutter_density = .06f;  // [0, .5]    Ground clutter (flowers, mushrooms, pebbles, twigs)
                                                //            per square unit, within the grass range.
inline constexpr float clutter_size = 1.8f;     // [.3, 3]    Clutter scale (about one unit across).
inline constexpr float grass_width = .18f;      // [.02, .4]  Average blade width at the root.
// Distance detail for the new plants (fractions of their draw range), as open-world games thin foliage:
inline constexpr float flora_thin_start = .4f;  // [0, 1]     Plants start thinning out (shrinking away) here.
inline constexpr float flora_far_keep = .4f;    // [0, 1]     Share of plants still drawn at the range's edge.
inline constexpr float flora_lod_start = .3f;   // [0, 1]     Plants switch to their low-detail models here,
inline constexpr float flora_lod_band = .1f;    // [.01, .5]  dissolving from one to the other over this band.
inline constexpr float flora_shadows = 0.0f;    // [0, 1]     1: the new plants cast sun shadows. Off: thin blades are
                                                //            narrower than a shadow-map texel, so they barely showed.
inline constexpr float foliage_fill = .5f;      // [0, 1]     Thinned plants and grass grow up to this much wider
                                                //            (plants: bigger), so thinning keeps the coverage.

// ---- Title screen (the front-end tunnel, logo and menu buttons; desktop only) ----
inline constexpr int tunnel_side_detail = 3;    // [1, 6]     Wall points per original side; smoother rings.
inline constexpr int tunnel_ring_detail = 2;    // [1, 4]     Wall rows per original ring gap; smoother bends.
inline constexpr float tunnel_brightness = 1.1f; // [.5, 2]   Overall tunnel wall brightness.
inline constexpr float tunnel_glow = 2.2f;      // [0, 6]     Extra brightness of the light pulse travelling down
                                                //            the tunnel; above about .5 it blooms.
inline constexpr float tunnel_haze = .3f;       // [0, 1]     Coloured haze filling the depths instead of black.
inline constexpr std::array<float, 3> tunnel_haze_colour{.03f, .16f, .19f}; // Its colour (gamma-encoded RGB).
inline constexpr int title_sparks = 80;         // [0, 300]   Glowing motes drifting towards the viewer.
inline constexpr float spark_size = .05f;       // [.01, .2]  Their size, in tunnel units (the tunnel is 3 to 6 wide).
inline constexpr float spark_glow = 2.5f;       // [0, 6]     Their brightness; above about 1 they bloom.
inline constexpr int logo_detail = 3;           // [1, 6]     Logo wave grid subdivisions; smoother waving.
inline constexpr float logo_glow = 1.15f;       // [1, 2]     Logo brightness; its fiery highlights bloom.
inline constexpr float button_glow = .5f;       // [0, 1]     Warm glow over a hovered menu button.
inline constexpr float button_fade = 7.0f;      // [1, 30]    How quickly that glow fades in and out (per second).
inline constexpr float menu_text_size = 1.0f;   // [.8, 1.3]  TrueType menu text size, times the original's.

// The shader-side values, as constants named in upper case in both shading languages.
inline std::string shader_constants(bool wgsl) {
    static constexpr std::array<std::pair<const char*, float>, 77> values{{
        {"FOLIAGE_FILL", foliage_fill},
        {"FLORA_THIN_START", flora_thin_start},
        {"FLORA_FAR_KEEP", flora_far_keep},
        {"AO_BIAS", ao_bias},
        {"FOG_EASE", fog_ease},
        {"MIST_STRENGTH", mist_strength},
        {"MIST_DENSITY", mist_density},
        {"FOG_SUN_TINT", fog_sun_tint},
        {"FOG_SUN_FOCUS", fog_sun_focus},
        {"HORIZON_HAZE", horizon_haze},
        {"HORIZON_FOCUS", horizon_focus},
        {"SUN_CORE", sun_core},
        {"SUN_CORE_FOCUS", sun_core_focus},
        {"SUN_HALO", sun_halo},
        {"SUN_HALO_FOCUS", sun_halo_focus},
        {"LIGHT_WRAP", light_wrap},
        {"SKY_AMBIENT_BASE", sky_ambient_base},
        {"SKY_AMBIENT_UP", sky_ambient_up},
        {"RIM_LIGHT", rim_light},
        {"LIGHT_MAX", light_max},
        {"MODEL_BRIGHTNESS", model_brightness},
        {"WET_DARKEN", wet_darken},
        {"WET_SHINE", wet_shine},
        {"WET_GLOSS", wet_gloss},
        {"PUDDLE_SIZE", puddle_size},
        {"PUDDLE_COVER", puddle_cover},
        {"PUDDLE_SHINE", puddle_shine},
        {"RAIN_SHEETS", rain_sheets},
        {"SNOW_COVER", snow_cover},
        {"WET_MODEL_DARKEN", wet_model_darken},
        {"WET_MODEL_SHINE", wet_model_shine},
        {"SNOW_MODELS", snow_models},
        {"SNOW_MOVERS", snow_movers},
        {"SNOW_BURY", snow_bury},
        {"SNOW_SHADOW_FADE", snow_shadow_fade},
        {"SNOW_SUN_DIM", snow_sun_dim},
        {"SNOW_FOG_DISTANCE", snow_fog_distance},
        {"SNOW_FOG_START", snow_fog_start},
        {"SNOW_SKY_HAZE", snow_sky_haze},
        {"ASH_DESATURATE", ash_desaturate},
        {"ASH_DIM", ash_dim},
        {"ASH_SUN_DIM", ash_sun_dim},
        {"ASH_SHADOW_FADE", ash_shadow_fade},
        {"EMBER_SMOKE", ember_smoke},
        {"EMBER_GLOW", ember_glow},
        {"LAVA_BRIGHTNESS", lava_brightness},
        {"LAVA_RIM", lava_rim},
        {"LAVA_FLOW", lava_flow},
        {"SMOKE_FOG_DISTANCE", smoke_fog_distance},
        {"SMOKE_FOG_START", smoke_fog_start},
        {"SMOKE_SKY_HAZE", smoke_sky_haze},
        {"STORM_SKY_DARKEN", storm_sky_darken},
        {"STORM_FOG_DARKEN", storm_fog_darken},
        {"STORM_CLOUD_FLASH", storm_cloud_flash},
        {"RAIN_FOG_DISTANCE", rain_fog_distance},
        {"RAIN_FOG_START", rain_fog_start},
        {"RAIN_FOG_LIGHT", rain_fog_light},
        {"RAIN_SKY_HAZE", rain_sky_haze},
        {"STORM_FOG_GREY", storm_fog_grey},
        {"LIGHTNING_SKY_FOCUS", lightning_sky_focus},
        {"LIGHTNING_SKY_AMBIENT", lightning_sky_ambient},
        {"LIGHTNING_FOG", lightning_fog},
        {"SHADOW_MIN_ELEVATION", shadow_min_elevation},
        {"SOFT_PARTICLE_RANGE", soft_particle_range},
        {"SHADOW_GROUND", shadow_ground},
        {"GROUND_BRIGHTNESS", ground_brightness},
        {"LIGHTNING_LIGHT", lightning_light},
        {"LIGHTNING_SHADOW", lightning_shadow},
        {"STORM_SHADOW_FADE", storm_shadow_fade},
        {"STORM_SUN_DIM", storm_sun_dim},
        {"WIND_BEND", wind_bend},
        {"FOLIAGE_SUN", foliage_sun},
        {"FOLIAGE_BACKLIGHT", foliage_backlight},
        {"FOLIAGE_SHEEN", foliage_sheen},
        {"FOLIAGE_TINT", foliage_tint},
        {"FOLIAGE_ROOT", foliage_root},
        {"FOLIAGE_ROOT_HEIGHT", foliage_root_height},
    }};
    std::string text;
    for (const auto& [name, value] : values)
        text += wgsl ? std::format("const {}: f32 = {:.6f};\n", name, value)
                     : std::format("static const float {}={:.6f};\n", name, value);
    return text;
}
} // namespace sacrifice::tuning
