#include "sacrifice/festive.hpp"
#include "remaster_tuning.hpp"
#include "sacrifice/building_actor.hpp"
#include "sacrifice/mesh_import.hpp"
#include <algorithm>
#include <array>
#include <cfloat>
#include <cmath>
#include <format>
#include <numbers>
#include <optional>
#include <utility>

namespace sacrifice {
namespace {
constexpr float turn = 2 * std::numbers::pi_v<float>;

enum Prop { tree_tall, tree_wide, present_red, present_green, present_blue, candy_cane, snowman, lamp };
struct PropModel {
    const char* file;
    float radius; // Ground kept clear around it.
};
constexpr std::array<PropModel, 8> props{{{"tree_tall", 4.0f},
                                          {"tree_wide", 3.4f},
                                          {"present_red", .8f},
                                          {"present_green", .9f},
                                          {"present_blue", .6f},
                                          {"candy_cane", .6f},
                                          {"snowman", 1.3f},
                                          {"lamp", .6f}}};
constexpr float lantern_height = 4.8f; // Of the lamp post model.
// A mana fountain stands in the middle of a round picture of tiles of this radius; the props keep off it.
constexpr float fountain_tiles = 14;

// Dwellings and other places someone would hang lights on. Rocks, bones, ruins, idols and crystals stay bare,
// as does anything unknown in a custom map, unless it is a tree or an altar, manalith or shrine.
bool lit_building(std::string_view id) {
    constexpr std::array<std::string_view, 25> ids{"jhut", "jfor", "jwg1", "jmrq", "jwel", "cht1", "cht2",
                                                   "ctc_", "mas2", "hut1", "silo", "pch2", "pch3", "pcwm",
                                                   "pyft", "pht1", "pht2", "pwhr", "sig1", "sfor", "sht1",
                                                   "stst", "jtar", "parc", "sarc"};
    return std::ranges::find(ids, id) != ids.end();
}
// The same numbers for the same place on every run; the match's random stream is never touched.
struct Hash {
    std::uint32_t state;
    explicit Hash(Vec3 at, std::uint32_t salt = 0)
        : state(static_cast<std::uint32_t>(std::lround(at.x)) * 374761393u ^
                static_cast<std::uint32_t>(std::lround(at.y)) * 668265263u ^ salt * 2246822519u) {}
    float operator()() { // [0, 1)
        state += 0x9e3779b9u;
        auto h = state;
        h = (h ^ (h >> 16)) * 0x85ebca6bu;
        h = (h ^ (h >> 13)) * 0xc2b2ae35u;
        return static_cast<float>((h ^ (h >> 16)) >> 8) / 16777216.f;
    }
};
std::uint32_t bulb_color(unsigned index) {
    // Red, green, gold, blue, gold: five, so that distant strings, which skip every second or third bulb,
    // still show every colour.
    constexpr std::array<std::uint32_t, 5> colors{0x2838ffu, 0x48dc38u, 0x40b8ffu, 0xff7038u, 0x40b8ffu};
    return colors[index % colors.size()];
}

// Rays from around a model towards its upright axis find where a string of lights lies on its surface.
class Surface {
  public:
    explicit Surface(const ModelAsset& asset) : asset_(asset) {
        low = {FLT_MAX, FLT_MAX, FLT_MAX};
        high = {-FLT_MAX, -FLT_MAX, -FLT_MAX};
        for (const auto& v : asset.mesh.vertices) {
            low = {std::min(low.x, v.position.x), std::min(low.y, v.position.y),
                   std::min(low.z, v.position.z)};
            high = {std::max(high.x, v.position.x), std::max(high.y, v.position.y),
                    std::max(high.z, v.position.z)};
        }
        x = (low.x + high.x) / 2;
        z = (low.z + high.z) / 2;
        reach = std::hypot(high.x - low.x, high.z - low.z) / 2 + 1;
    }
    float height() const {
        return high.y - low.y;
    }
    // Distance from the axis of the outermost surface at this height and bearing; none if there is only air
    // on this side. Cut-out leaves count only where their texture is opaque.
    std::optional<float> radius(float y, float angle) const {
        const float dx = std::cos(angle), dz = std::sin(angle);
        const auto& mesh = asset_.mesh;
        float best = 0;
        for (std::size_t t = 0; t < mesh.indices.size() / 3; ++t) {
            const auto& a = mesh.vertices[mesh.indices[t * 3]];
            const auto& b = mesh.vertices[mesh.indices[t * 3 + 1]];
            const auto& c = mesh.vertices[mesh.indices[t * 3 + 2]];
            if (std::min({a.position.y, b.position.y, c.position.y}) > y ||
                std::max({a.position.y, b.position.y, c.position.y}) < y)
                continue;
            // In the ray's upright plane: `across` is the signed distance from it, `out` the distance along
            // it.
            const auto across = [&](const Vertex& v) {
                return (v.position.z - z) * dx - (v.position.x - x) * dz;
            };
            const auto out = [&](const Vertex& v) {
                return (v.position.x - x) * dx + (v.position.z - z) * dz;
            };
            const float ax = across(a), ay = a.position.y - y, bx = across(b), by = b.position.y - y,
                        cx = across(c), cy = c.position.y - y;
            const float u = bx * cy - cx * by, v = cx * ay - ax * cy, w = ax * by - bx * ay, sum = u + v + w;
            if ((u < 0 || v < 0 || w < 0) && (u > 0 || v > 0 || w > 0))
                continue;
            if (std::abs(sum) < 1e-9f)
                continue;
            const float distance = (u * out(a) + v * out(b) + w * out(c)) / sum;
            if (distance <= best)
                continue;
            if (opaque(t, {(u * a.uv.x + v * b.uv.x + w * c.uv.x) / sum,
                           (u * a.uv.y + v * b.uv.y + w * c.uv.y) / sum}))
                best = distance;
        }
        return best > .15f ? std::optional{best} : std::nullopt;
    }
    Vec3 low, high;
    float x{}, z{}, reach{};

  private:
    bool opaque(std::size_t triangle, Vec2 uv) const {
        const auto material =
            triangle < asset_.mesh.triangle_materials.size() ? asset_.mesh.triangle_materials[triangle] : 0;
        if (material >= asset_.textures.size() || !asset_.textures[material])
            return true;
        const auto& image = asset_.textures[material]->image;
        if (!image.width || !image.height || !std::isfinite(uv.x) || !std::isfinite(uv.y))
            return true;
        const auto texel = [](float at, unsigned size) {
            return std::min(static_cast<unsigned>((at - std::floor(at)) * static_cast<float>(size)),
                            size - 1);
        };
        return image.rgba[std::size_t(texel(uv.y, image.height)) * image.width + texel(uv.x, image.width)] >>
               24 >= 128;
    }
    const ModelAsset& asset_;
};
} // namespace

bool FestiveDecor::Site::operator==(const Site& other) const {
    return position.x == other.position.x && position.y == other.position.y && radius == other.radius &&
           building == other.building;
}
void FestiveDecor::load() {
    if (std::exchange(loaded_, true))
        return;
    const auto folder = shipped_assets() / "christmas";
    for (std::size_t i = 0; i < props.size(); ++i) {
        const auto path = folder / (std::string(props[i].file) + ".glb");
        try {
            std::error_code error;
            if (!std::filesystem::is_regular_file(path, error))
                throw Error("not found");
            SceneModel model;
            model.asset = load_glb_replacement(path);
            model.look_mode = 2;
            models_.push_back(std::move(model));
            kinds_.push_back(static_cast<int>(i));
        } catch (const std::exception& e) {
            log("Christmas model " + utf8(path) + ": " + e.what());
        }
    }
    placements_.resize(models_.size());
    prop_strings_.resize(models_.size());
}
void FestiveDecor::reset() {
    for (auto& list : placements_)
        list.clear();
    sites_.clear();
    strings_.clear();
    arranged_ = false;
}
bool FestiveDecor::update(const MapScene& scene, const Match& match) {
    if (!match.terrain)
        return false;
    std::vector<Site> sites;
    for (const auto& group : scene.building_groups) {
        const bool ritual = group.definition.flags & Building::ritual_flag;
        if ((!ritual && !(group.definition.flags & Building::fountain_flag)) ||
            group.definition.parts.empty())
            continue;
        const auto first = group.first_spawn;
        const auto* primary = first + group.definition.primary_part() < scene.spawns.size()
                                  ? dynamic_cast<const BuildingActor*>(
                                        scene.spawns[first + group.definition.primary_part()].object)
                                  : nullptr;
        if (!primary || primary->state_flags & MatchObject::removed_flag || primary->stage() == 2 ||
            primary->reveal < 1)
            continue;
        Site site{group.position, 0, ritual};
        for (std::size_t i = first; i < std::min(first + group.definition.parts.size(), scene.spawns.size());
             ++i) {
            const auto& spawn = scene.spawns[i];
            if (spawn.state_models[0] == SIZE_MAX)
                continue;
            const auto& box = scene.models[spawn.state_models[0]].asset.geometry.bounds;
            const auto& at = spawn.placement.position;
            site.radius =
                std::max(site.radius, std::hypot(at.x - site.position.x, at.z - site.position.y) +
                                          std::max({std::abs(box.minimum.x), std::abs(box.maximum.x),
                                                    std::abs(box.minimum.y), std::abs(box.maximum.y)}));
        }
        site.radius = std::clamp(site.radius, 4.f, 40.f);
        // A manalith or shrine stands on its fountain: one group of props, not two.
        const auto same = std::ranges::find_if(sites, [&](const Site& other) {
            return std::hypot(other.position.x - site.position.x, other.position.y - site.position.y) < 12;
        });
        if (same == sites.end())
            sites.push_back(site);
        else if (ritual && !same->building)
            *same = site;
    }
    if (arranged_ && sites == sites_ && match.terrain_revision == land_revision_)
        return false;
    const bool first = !std::exchange(arranged_, true);
    sites_ = std::move(sites);
    land_revision_ = match.terrain_revision;
    arrange(scene, match);
    if (first) { // Hang every string now rather than when it first comes into view.
        std::size_t count{}, strings{}, bulbs{};
        for (const auto& list : placements_)
            count += list.size();
        for (const auto& spawn : scene.spawns) {
            if (spawn.kind != MapScene::Spawn::Kind::building ||
                spawn.building_group >= scene.building_groups.size() || spawn.state_models[0] == SIZE_MAX)
                continue;
            const auto& group = scene.building_groups[spawn.building_group];
            const auto id = group.id.text();
            const bool tree = Building::tree_id(id);
            if (!tree && !(group.definition.flags & Building::ritual_flag) && !lit_building(id))
                continue;
            ++strings;
            bulbs += string(scene.models[spawn.state_models[0]], tree).size();
        }
        log(std::format("Christmas decorations: {} props at {} places, {} strings of lights with {} bulbs",
                        count, sites_.size(), strings, bulbs));
    }
    return true;
}
void FestiveDecor::arrange(const MapScene& scene, const Match& match) {
    const auto& terrain = *match.terrain;
    for (auto& list : placements_)
        list.clear();
    struct Obstacle { // An upright box, or a circle when it has no size.
        float x, y, c, s;
        Vec2 low, high;
        float margin;
    };
    std::vector<Obstacle> obstacles;
    for (const auto& spawn : scene.spawns) {
        const auto& at = spawn.placement.position;
        if (spawn.kind != MapScene::Spawn::Kind::building) {
            obstacles.push_back({at.x, at.z, 1, 0, {}, {}, 3});
            continue;
        }
        const auto* actor = dynamic_cast<const BuildingActor*>(spawn.object);
        if (!actor || actor->state_flags & MatchObject::removed_flag)
            continue;
        const auto model = spawn.state_models[std::min(actor->stage(), 2u)];
        if (model == SIZE_MAX)
            continue;
        const auto& box = scene.models[model].asset.geometry.bounds;
        // Some maps place a whole distant landscape as one building; its box says nothing about the ground
        // here.
        if (std::max(box.maximum.x - box.minimum.x, box.maximum.y - box.minimum.y) > 120)
            continue;
        // Under the outer branches of a tree is fine, but not against its trunk.
        const float k = spawn.building_group < scene.building_groups.size() &&
                                Building::tree_id(scene.building_groups[spawn.building_group].id.text())
                            ? .6f
                            : 1.f;
        obstacles.push_back({at.x,
                             at.z,
                             std::cos(spawn.placement.yaw),
                             std::sin(spawn.placement.yaw),
                             {box.minimum.x * k, box.minimum.y * k},
                             {box.maximum.x * k, box.maximum.y * k},
                             .8f});
    }
    for (const auto& marker : scene.markers)
        obstacles.push_back({marker.position.x, marker.position.y, 1, 0, {}, {}, 4});
    // The ground height for a prop, if it can stand there: level, solid ground clear of everything else.
    const auto ground = [&](float x, float y, float radius) -> std::optional<float> {
        float low = FLT_MAX, high = -FLT_MAX;
        for (const auto [dx, dy] :
             std::array<std::pair<float, float>, 5>{{{0, 0}, {1, 0}, {-1, 0}, {0, 1}, {0, -1}}}) {
            TerrainPlane plane;
            const float px = x + dx * radius, py = y + dy * radius;
            if (!terrain_plane(terrain, px, py, plane) || !plane.solid)
                return std::nullopt;
            const auto height = static_cast<float>(plane.height(px, py));
            low = std::min(low, height);
            high = std::max(high, height);
        }
        if (high - low > .35f + .45f * radius)
            return std::nullopt;
        for (const auto& o : obstacles) {
            const float px = x - o.x, py = y - o.y, lx = px * o.c + py * o.s, ly = py * o.c - px * o.s;
            const float gx = std::max({o.low.x - lx, lx - o.high.x, 0.f}),
                        gy = std::max({o.low.y - ly, ly - o.high.y, 0.f});
            const float clear = radius + o.margin;
            if (gx * gx + gy * gy < clear * clear)
                return std::nullopt;
        }
        return low;
    };
    const auto slot = [&](int prop) {
        const auto found = std::ranges::find(kinds_, prop);
        return found == kinds_.end() ? SIZE_MAX : static_cast<std::size_t>(found - kinds_.begin());
    };
    // Tries bearings around a point, moving out, until the prop fits; a crowded place simply gets fewer.
    const auto place = [&](int prop, Vec3 centre, float inner, float outer, float bearing, Hash& random,
                           bool facing = false) -> std::optional<Vec3> {
        const auto index = slot(prop);
        const float scale = .9f + .25f * random(),
                    radius = props[static_cast<std::size_t>(prop)].radius * scale, yaw = random() * turn;
        if (index == SIZE_MAX)
            return std::nullopt;
        constexpr int tries = 24;
        for (int i = 0; i < tries; ++i) {
            const float angle =
                            bearing + (i % 2 ? -1.f : 1.f) * static_cast<float>((i + 1) / 2) * turn / tries,
                        out = inner + radius + (outer - inner) * (static_cast<float>(i) + random()) / tries,
                        x = centre.x + std::cos(angle) * out, y = centre.y + std::sin(angle) * out;
            const auto height = ground(x, y, radius);
            if (!height)
                continue;
            // The snowman looks away from what it stands by.
            placements_[index].push_back(
                {{x, *height, y}, facing ? std::atan2(std::cos(angle), -std::sin(angle)) : yaw, scale});
            obstacles.push_back({x, y, 1, 0, {}, {}, radius});
            return Vec3{x, y, *height};
        }
        return std::nullopt;
    };
    for (const auto& site : sites_) {
        Hash random(site.position);
        const float start = random() * turn, edge = site.radius + 1,
                    inner = site.building ? edge : std::max(edge, fountain_tiles),
                    outer = inner + tuning::festive_spread;
        const auto presents = [&](std::optional<Vec3> tree, float clear, int count) {
            for (int i = 0; tree && i < count; ++i)
                place(present_red + static_cast<int>(random() * 3), *tree, clear, clear + 2.5f,
                      random() * turn, random);
        };
        const auto scaled = [](int count) {
            return static_cast<int>(static_cast<float>(count) * tuning::festive_props + .5f);
        };
        if (site.building) {
            presents(place(tree_tall, site.position, inner, outer, start, random), 4.4f, scaled(4));
            place(lamp, site.position, inner, outer, start + turn * .2f, random);
            place(snowman, site.position, inner, outer, start + turn * .35f, random, true);
            presents(place(tree_wide, site.position, inner, outer, start + turn * .55f, random), 3.8f,
                     scaled(3));
            place(lamp, site.position, inner, outer, start + turn * .75f, random);
            for (int i = 0; i < scaled(4); ++i)
                place(candy_cane, site.position, inner, outer,
                      start + turn * (.1f + .25f * static_cast<float>(i)), random);
        } else {
            presents(place(tree_wide, site.position, inner, outer, start, random), 3.8f, scaled(2));
            place(random() < .5f ? snowman : lamp, site.position, inner, outer, start + turn * .5f, random,
                  true);
            for (int i = 0; i < scaled(2); ++i)
                place(candy_cane, site.position, inner, outer,
                      start + turn * (.25f + .5f * static_cast<float>(i)), random);
        }
    }
}
// A spiral of bulbs up a tree, or level swags around a building, resting on the surface the game draws.
FestiveDecor::String FestiveDecor::hang_lights(const ModelAsset& asset, bool tree) {
    String result;
    if (asset.mesh.indices.empty())
        return result;
    const Surface surface(asset);
    const float height = surface.height(), spacing = tuning::festive_bulb_spacing;
    if (height < 1.5f)
        return result;
    const auto limit =
        static_cast<std::size_t>(tree ? tuning::festive_tree_bulbs : tuning::festive_building_bulbs);
    const auto hang = [&](float y, float angle) -> std::optional<float> {
        const auto radius = surface.radius(surface.low.y + y, angle);
        if (radius && result.size() < limit) {
            const auto n = static_cast<unsigned>(result.size());
            const float out = *radius + .08f;
            result.push_back(
                {{surface.x + std::cos(angle) * out, surface.low.y + y, surface.z + std::sin(angle) * out},
                 bulb_color(n),
                 static_cast<float>(n * 7 % 23) / 23 * turn});
        }
        return radius;
    };
    if (tree) {
        const float bottom = height * .22f, top = height * .95f, rise = std::max(2.f, height * .12f);
        float radius = surface.reach * .5f;
        // Bounded as well by angle, since a gap in the leaves hangs no bulb.
        float angle = 0;
        for (float y = bottom; y < top && result.size() < limit;) {
            if (const auto found = hang(y, angle))
                radius = .5f * radius + .5f * *found;
            const float step = std::clamp(spacing / std::max(radius, .5f), .1f, 1.2f);
            angle += step;
            y += rise * step / turn;
        }
        return result;
    }
    // Returns the share of the way round that had a wall to hang from.
    const auto rings = [&](int levels) {
        unsigned rays = 0;
        for (int level = 0; level < levels; ++level) {
            const float y =
                height *
                (levels == 1 ? .55f : .3f + .5f * static_cast<float>(level) / static_cast<float>(levels - 1));
            float radius = surface.reach * .7f;
            constexpr float swag =
                7; // Bulbs from one fixing point to the next; the string sags between them.
            float along = 0;
            for (float angle = static_cast<float>(level) * .4f, end = angle + turn; angle < end; ++along) {
                const float u = std::fmod(along, swag) / swag;
                if (const auto found = hang(y - tuning::festive_sag * 4 * u * (1 - u), angle))
                    radius = .3f * radius + .7f * *found;
                angle += std::clamp(spacing / std::max(radius, .5f), .04f, .8f);
                ++rays;
            }
        }
        return static_cast<float>(result.size()) / static_cast<float>(std::max(rays, 1u));
    };
    const int levels = std::clamp(static_cast<int>(height / 7 + .5f), 1, 4);
    // An open frame, such as a manalith's legs, leaves most of each ring empty: hang more, closer together.
    if (rings(levels) < .6f && height > 5) {
        result.clear();
        rings(std::clamp(static_cast<int>(height / tuning::festive_open_rings), levels, 8));
    }
    return result;
}
const FestiveDecor::String& FestiveDecor::string(const SceneModel& model, bool tree) {
    const auto [found, inserted] = strings_.try_emplace({model.id, tree});
    if (inserted)
        found->second = hang_lights(model.remastered_asset ? *model.remastered_asset : model.asset, tree);
    return found->second;
}
void FestiveDecor::append(const MapScene& scene, const Match& match, const Camera& camera,
                          const EffectTextureResolver& texture_for, std::vector<ParticleBatch>& batches,
                          std::vector<PointLight>& lights) {
    const auto dot = texture_for(FourCC::from_text("snow")); // A plain white dot with a soft edge.
    if (!dot.view)
        return;
    const Vec3 eye{camera.position.x, camera.position.z, camera.position.y},
        forward{std::sin(camera.yaw) * std::cos(camera.pitch), std::cos(camera.yaw) * std::cos(camera.pitch),
                std::sin(camera.pitch)};
    const float range = tuning::festive_range;
    // Match time, so the twinkle stops while the game is paused.
    const float time = (static_cast<float>(match.clock().match) - (1 - match.presentation_blend())) / 60.f;
    struct Hung { // A string's drawn transform, as rows of model axes in map space.
        const String* string;
        Vec3 right, up, ahead, origin;
        float distance, phase;
    };
    std::vector<Hung> hung;
    const auto offer = [&](const String& string, const Vec3& right, const Vec3& up, const Vec3& ahead,
                           const Vec3& origin, float reach) {
        const Vec3 to{origin.x - eye.x, origin.y - eye.y, origin.z - eye.z};
        const float distance = std::sqrt(to.x * to.x + to.y * to.y + to.z * to.z),
                    depth = to.x * forward.x + to.y * forward.y + to.z * forward.z;
        if (!string.empty() && distance < range + reach && depth > -reach)
            hung.push_back({&string, right, up, ahead, origin, distance, Hash(origin)() * turn});
    };
    for (const auto& spawn : scene.spawns) {
        if (spawn.kind != MapScene::Spawn::Kind::building ||
            spawn.building_group >= scene.building_groups.size())
            continue;
        const auto* actor = dynamic_cast<const BuildingActor*>(spawn.object);
        if (!actor || actor->state_flags & MatchObject::removed_flag || actor->stage() >= 2 ||
            actor->reveal < 1)
            continue;
        const auto& at = actor->motion.position;
        if (std::hypot(at.x - eye.x, at.y - eye.y) > range + 60)
            continue;
        const auto index = spawn.state_models[actor->stage()];
        if (index == SIZE_MAX)
            continue;
        const auto& group = scene.building_groups[spawn.building_group];
        const auto id = group.id.text();
        const bool tree = Building::tree_id(id);
        if (tree ? Hash(group.position, 1)() >= tuning::festive_tree_share
                 : !(group.definition.flags & Building::ritual_flag) && !lit_building(id))
            continue;
        const auto shown = match.presented(*actor);
        const auto& m = shown.orientation;
        const float k = actor->model_scale;
        offer(string(scene.models[index], tree), {m[0] * k, m[1] * k, m[2] * k},
              {m[6] * k, m[7] * k, m[8] * k}, {m[3] * k, m[4] * k, m[5] * k}, shown.position, 30);
    }
    struct Glow {
        Vec3 position;
        float distance;
        bool lamp;
    };
    std::vector<Glow> glows;
    ParticleBatch batch{
        0x8011008u | 0x02000000u, dot.view, {}, {}}; // Blended, reading depth without writing it.
    batch.weather = ParticleBatch::Weather::embers;  // Glows in its own colour, past white into the bloom.
    batch.crisp = true;
    const Vec2 uv{
        static_cast<float>(dot.header.frame_width) / static_cast<float>(std::max(dot.header.width, 1u)),
        static_cast<float>(dot.header.frame_height) / static_cast<float>(std::max(dot.header.height, 1u))};
    const auto bulb = [&](Vec3 at, float size, std::uint32_t color, float brightness) {
        const float depth =
            (at.x - eye.x) * forward.x + (at.y - eye.y) * forward.y + (at.z - eye.z) * forward.z;
        if (depth < .5f)
            return;
        const float fade = std::clamp((range - depth) / 25, 0.f, 1.f), shown = std::max(size, depth * .0022f);
        const auto alpha = [&](float value) {
            return static_cast<std::uint32_t>(std::clamp(255 * value * brightness * fade, 0.f, 255.f)) << 24;
        };
        if (!alpha(1))
            return;
        // Drawn a little towards the eye, so the round glow is not cut by the surface the bulb rests on.
        const float nearer = 1 - std::min(tuning::festive_bulb_lift / depth, .5f);
        at = {eye.x + (at.x - eye.x) * nearer, eye.y + (at.y - eye.y) * nearer,
              eye.z + (at.z - eye.z) * nearer};
        if (depth < 100)
            batch.quads.push_back(
                {at, shown * tuning::festive_halo_size, color | alpha(tuning::festive_halo), {}, uv});
        batch.quads.push_back({at, shown, color, {}, uv});
        batch.quads.back().color |= alpha(1);
    };
    for (std::size_t i = 0; i < models_.size(); ++i) {
        const auto kind = static_cast<Prop>(kinds_[i]);
        if (kind != tree_tall && kind != tree_wide && kind != lamp)
            continue;
        if (kind != lamp && prop_strings_[i].empty())
            prop_strings_[i] = hang_lights(models_[i].asset, true);
        for (const auto& p : placements_[i]) {
            const float c = std::cos(p.yaw) * p.scale, s = std::sin(p.yaw) * p.scale;
            const Vec3 origin{p.position.x, p.position.z, p.position.y};
            const float distance = std::hypot(origin.x - eye.x, origin.y - eye.y, origin.z - eye.z);
            if (distance > range)
                continue;
            const float lift = (kind == lamp ? lantern_height : 5.f) * p.scale;
            glows.push_back({{origin.x, origin.y, origin.z + lift}, distance, kind == lamp});
            if (kind == lamp)
                bulb(glows.back().position, .55f, 0x58b0ffu, .8f);
            else
                offer(prop_strings_[i], {c, s, 0}, {0, 0, p.scale}, {-s, c, 0}, origin, 14);
        }
    }
    // Nearest first, so the cap on bulbs falls on the farthest.
    std::ranges::sort(hung, {}, &Hung::distance);
    const auto limit = static_cast<std::size_t>(tuning::festive_bulb_limit);
    for (const auto& h : hung) {
        const std::size_t stride = h.distance < 60 ? 1 : h.distance < 105 ? 2 : 3;
        for (std::size_t n = 0; n < h.string->size() && batch.quads.size() < limit; n += stride) {
            const auto& b = (*h.string)[n];
            const auto& p = b.position;
            const Vec3 at{h.origin.x + p.x * h.right.x + p.y * h.up.x + p.z * h.ahead.x,
                          h.origin.y + p.x * h.right.y + p.y * h.up.y + p.z * h.ahead.y,
                          h.origin.z + p.x * h.right.z + p.y * h.up.z + p.z * h.ahead.z};
            const float wave = std::sin(time * tuning::festive_twinkle + b.phase + h.phase);
            bulb(at, tuning::festive_bulb_size, b.color, .72f + .28f * wave);
        }
    }
    if (!batch.quads.empty())
        batches.push_back(std::move(batch));
    std::ranges::sort(glows, {}, &Glow::distance);
    if (glows.size() > static_cast<std::size_t>(tuning::festive_light_count))
        glows.resize(static_cast<std::size_t>(tuning::festive_light_count));
    for (const auto& glow : glows)
        lights.push_back({true, glow.position, glow.lamp ? Vec3{1, .7f, .35f} : Vec3{1, .62f, .38f},
                          tuning::festive_light * std::clamp((range - glow.distance) / 40, 0.f, 1.f), 1,
                          glow.lamp ? 20.f : 16.f});
}
} // namespace sacrifice
