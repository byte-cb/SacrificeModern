#include "sacrifice/creature_actor.hpp"
#include "sacrifice/side.hpp"
#include "sacrifice/soul_actor.hpp"
#include "sacrifice/spell_actor.hpp"
#include "sacrifice/spell_combat.hpp"
#include "sacrifice/spell_data.hpp"
#include <algorithm>
#include <cmath>

namespace sacrifice {
namespace {
int remove_spell(SpellActor& spell) {
    spell.state_flags |= MatchObject::removed_flag;
    return -2;
}
CreatureActor* living_unit(MatchObject* object) {
    auto* actor = dynamic_cast<CreatureActor*>(object);
    return actor && (actor->kind_flags & 5) && actor->alive() ? actor : nullptr;
}
double distance_squared(Vec3 a, Vec3 b) {
    const double dx = static_cast<double>(a.x) - b.x, dy = static_cast<double>(a.y) - b.y,
                 dz = static_cast<double>(a.z) - b.z;
    return dx * dx + dy * dy + dz * dz;
}
void aim_point(SpellActor& spell) {
    if (spell.effect_target)
        spell_target_point(spell.motion.position, spell.effect_target);
    else if (spell.owner && spell.owner->source_motion())
        spell.motion.position = spell.owner->source_motion()->position;
    else
        spell.motion.position = spell.point;
}
void attach_hit(Match& match, SpellActor& spell, MatchObject* victim, Vec3 point) {
    auto& hit = SpellActor::launch_sacrifice_host(match, spell, SpellActor::Effect::spell_hit);
    hit.effect_target = victim;
    hit.motion.position = point;
    hit.run(match, 0);
}
int hit_amount(const SpellActor& spell, int fallback) {
    return spell.data && spell.data->amount ? spell.data->amount : fallback;
}
int hit_type(const SpellActor& spell, int fallback) {
    return spell.data && spell.data->damage_type ? spell.data->damage_type : fallback;
}
void strike(Match& match, SpellActor& spell, MatchObject* victim, Vec3 point, bool splash,
            int fallback_amount, int fallback_type) {
    const int type = hit_type(spell, fallback_type);
    const int amount = hit_amount(spell, fallback_amount);
    if (splash)
        spell_damage(match, &spell, victim, type, amount, spell.data->radius, point);
    else
        spell_damage(match, &spell, victim, type, amount, spell.data->radius);
    attach_hit(match, spell, victim, point);
}
template <typename Fn> void visit_foes(Match& match, MatchObject* source, Fn&& fn) {
    const auto visit = [&](MatchObject& object) {
        auto* actor = living_unit(&object);
        if (!actor || actor == source)
            return 0;
        if (!actor->enemy(source))
            return 0;
        fn(*actor);
        return 0;
    };
    match.visit_group(0, 5, visit);
    match.visit_group(1, 5, visit);
}
int run_klappon_rock(Match& match, SpellActor& spell, int ticks) {
    // KlapponStart 0x41ada0 assigns KlapponRun / BoulderSquatSpawn 0x41acf0.
    if (!spell.stage) {
        // 0x412440:64-69: max(duration * 60, int(range / (speed * 0.7071)) + 30).
        const int lifetime = static_cast<int>(std::max(
            static_cast<double>(spell.data->duration) * 60.0,
            static_cast<double>(static_cast<int>(static_cast<double>(spell.data->range) /
                                                 (static_cast<double>(spell.data->speed) * 0.7071)) +
                                30)));
        spell.start_creature_projectile(match, lifetime, FourCC::from_text("roks"));
        const auto angular = [&] {
            return static_cast<float>((match.random().next() - 0x4000) * .00000152587890625);
        };
        spell.motion.angular_velocity = {angular(), angular(), angular()};
        spell.motion.flags |= 0x38;
        spell.motion.collision_mask =
            (spell.motion.collision_mask & ~0x20000u) | 0x80000u; // 0x412440 + 0x41ada0: 0x194015.
        spell.friendly_ignore_time = 0; // 0x412440 does not call 0x474fb0(2.0).
        // 0x4380A0(emission 1, life .5) -> 0x438050: tRT1 (default 'dust') body-sized trail.
        SpellActor::launch_model_trail(
            match, spell, 0x0a011008,
            FourCC{static_cast<unsigned>(spell.data->integer(FourCC::from_text("tRT1"), FourCC::from_text("dust").value))},
            1, .5f);
    }
    if (const int flying = spell.fly_creature_projectile(match, ticks))
        return flying;
    // KlapponRun stage 32: 0x439270 shatter and 0x44D7E0 damage only; no 0x438FF0 hit burst.
    SpellActor::launch_rock_shatter(match, spell);
    spell_damage(match, &spell, spell.impact_target, hit_type(spell, 51), hit_amount(spell, 120), spell.data->radius);
    return remove_spell(spell);
}
int run_klappon_fire(Match& match, SpellActor& spell, int ticks) {
    // KlapponFireStart 0x41afc0 / KlapponFireRun 0x41aea0: ballistic spin, mask 0x114015, no 0x474fb0.
    if (!spell.stage) {
        spell.start_creature_projectile(match, 1200, {}, 1, true);
        const auto angular = [&] {
            return static_cast<float>((match.random().next() - 0x4000) * .0000152587890625);
        };
        spell.motion.orientation = {1, 0, 0, 0, 1, 0, 0, 0, 1}; // 0x41afc0:1110 sub_410bc0(0.0).
        spell.motion.angular_velocity = {angular(), angular(), angular()};
        spell.motion.flags |= 0x3du;
        spell.motion.collision_mask =
            (spell.motion.collision_mask & ~0x20000u) | 0x114015u; // 0x41afc0:1132 (0x41b1a9).
        spell.friendly_ignore_time = 0; // 0x41afc0 does not call 0x474fb0.
        auto& p = spell.particles(match);
        spell.particle_material(match, p, 0x1a012008,
                                FourCC{static_cast<unsigned>(spell.data->integer(
                                    FourCC::from_text("ttex"), FourCC::from_text("firy").value))});
        const float size = .5f, life = 2.f; // flt_4CB0C4 / flt_4CB0C8.
        p.set_property(131, &size, &life);
        const float prop7_lo = .25f, prop7_hi = .5f; // flt_4CB0CC / flt_4CB0D0.
        p.set_property(7, &prop7_lo, &prop7_hi);
        const float low[3]{-.05f, 0, 0}, high[3]{.05f, 0, 0};
        p.set_property(3, low, high);
        spell.emission = 2;
    }
    if (const int flying = spell.fly_creature_projectile(match, ticks))
        return flying;
    auto* victim = spell.impact_target;
    // Contact only: 0x44D7E0 when victim != nullptr, then INERT_RunFire; no 0x438FF0 hit burst or burn.
    if (victim)
        spell_damage(match, &spell, victim, hit_type(spell, 35), hit_amount(spell, 160), spell.data->radius);
    SpellActor::launch_inert_fire(match, spell, FourCC::from_text("firy"), .35f, 2, .75f, 2, .5f);
    spell.emission = 0;
    spell.stage = 240;
    return 1;
}
int run_death_klappon(Match& match, SpellActor& spell, int ticks) {
    // DeathKlapponStart 0x413a50 assigns InsectSwarmRun 0x4315a0 stage 4: 0x438FF0 + 0x44D7E0.
    if (!spell.host.initialized) {
        spell.start_creature_projectile(match, 800);
        spell.motion.collision_mask = 0x114015;
        spell.friendly_ignore_time = 0;
        auto& p = spell.particles(match);
        spell.particle_material(match, p, 0x0a011008,
                                FourCC{static_cast<unsigned>(spell.data->integer(
                                    FourCC::from_text("ttex"), FourCC::from_text("fb_g").value))});
        static constexpr float swarm[8]{.1f, .2f, .2f, .2f, .2f, .05f, .05f, .1f};
        const float count = std::bit_cast<float>(spell.data->integer(FourCC::from_text("inum"), 32));
        p.set_position(spell.motion.position, &spell.motion.position);
        p.set_property(136, &count, swarm);
        spell.host.initialized = true;
        spell.flight_remaining = 800;
        spell.generic.collision_radius = .2f;
        spell.stage = 3; // Native DeathKlapponStart rebinds to the ballistic InsectSwarmRun stage.
    }
    return spell.run_insect_swarm(match, ticks);
}
// 0x416a50: shared GunheadFuse/GunheadTorch emitter. ttyp 'flam' uses the flame preset at rate 1;
// otherwise a small rising spark preset at rate .5.
void gunhead_flame(Match& match, SpellActor& spell) {
    auto& p = spell.particles(match);
    spell.particle_material(match, p,
                            spell.data->integer(FourCC::from_text("iadd"), 1) ? 0x1a012008 : 0x1a010401,
                            FourCC{static_cast<unsigned>(spell.data->integer(
                                FourCC::from_text("tptx"), FourCC::from_text("firy").value))});
    const bool flame = spell.data->integer(FourCC::from_text("ttyp"), FourCC::from_text("flam").value) ==
                       static_cast<int>(FourCC::from_text("flam").value);
    const float fire[]{.3f, 1, .5f}, size = .15f, life = .5f;
    if (flame)
        p.set_property(128, fire, fire);
    else {
        p.set_property(131, &size, &life);
        const float low[]{-.02f, -.02f, 0}, high[]{.02f, .02f, .075f}; // 0x4cb04c / 0x4cb058.
        p.set_property(3, low, high);
    }
    spell.emission = flame ? 1.f : .5f;
}
int run_fuse(Match& match, SpellActor& spell, int ticks) {
    // GunheadFuseRun 0x416c90 remaining 150 then 0x416C30 at the caster.
    if (!spell.stage) {
        gunhead_flame(match, spell);
        spell.remaining = 150;
        spell.stage = 1;
        spell.sound_event(match, 1);
    }
    if (spell.stage == 240) {
        spell.age += ticks;
        auto& p = spell.particle_systems.front();
        p.advance(spell.age, 0);
        return p.alive() ? 1 : remove_spell(spell);
    }
    auto* caster = dynamic_cast<CreatureActor*>(spell.owner);
    if (!caster || (caster->state_flags & 0x10)) {
        spell.stop_sound_event(1);
        spell.emission = 0;
        spell.stage = 240;
        return 1;
    }
    spell.remaining -= ticks;
    Vec3 from = caster->motion.position, to = from;
    const float t = std::max(0.f, spell.remaining / 60.f);
    const Vec3 offset{0, .5f, -.5f};
    caster->write_bone_point(from, 11, nullptr, t > .5f ? &offset : nullptr);
    caster->write_bone_point(to, t <= .5f ? 10 : 11);
    const float factor = t <= .5f ? t * 2 : t * 2 - 1;
    spell.motion.position = {to.x + (from.x - to.x) * factor, to.y + (from.y - to.y) * factor,
                             to.z + (from.z - to.z) * factor};
    spell.age += ticks;
    auto& p = spell.particle_systems.front();
    p.set_position(spell.motion.position);
    p.advance(spell.age, spell.emission);
    if (!(caster->state_flags & 0x20000000))
        return 1;
    // 0x416C30 launches a aimed beam (or a counted gatling burst), not an explosion at the caster.
    auto& shot = SpellActor::launch_sacrifice_host(match, spell, SpellActor::Effect::gunhead_lightning);
    shot.effect_target = spell.effect_target;
    shot.point = spell.point;
    if (spell.allegiance)
        spell.allegiance->attach(shot);
    shot.run(match, 0);
    spell.stop_sound_event(1);
    spell.emission = 0;
    spell.stage = 240;
    return 1;
}
int run_torch(Match& match, SpellActor& spell, int ticks) {
    // GunheadTorchRun 0x416b60: follow caster bone 6.
    if (!spell.stage) {
        gunhead_flame(match, spell);
        spell.stage = 1;
    }
    auto* caster = dynamic_cast<CreatureActor*>(spell.owner);
    const bool active = caster && caster->alive();
    if (active) {
        spell.motion.position = caster->motion.position;
        const Vec3 offset{0, -1, 0};
        caster->write_bone_point(spell.motion.position, 6, nullptr, &offset);
    }
    auto& p = spell.particle_systems.front();
    p.set_position(spell.motion.position);
    spell.age += ticks;
    p.advance(spell.age, active ? spell.emission : 0.f);
    return active || p.alive() ? 1 : remove_spell(spell);
}
int run_gunhead_lightning(Match& match, SpellActor& spell, int ticks) {
    const bool gatling = spell.data->integer(FourCC::from_text("tmov"), 0) ==
                         static_cast<int>(FourCC::from_text("gatl").value);
    if (gatling && !spell.stage) {
        if (auto* caster = dynamic_cast<CreatureActor*>(spell.owner))
            caster->write_reference_point(spell.motion.position, 0, true);
        spell_target_point(spell.point, spell.effect_target); // 0x4176f0:133 captures target point once.
        spell.motion.orientation = spell_orientation({spell.point.x - spell.motion.position.x,
                                                      spell.point.y - spell.motion.position.y,
                                                      spell.point.z - spell.motion.position.z}); // 0x438ad0.
        auto& line = spell.crossline;
        line.enabled = line.muzzle = true;
        line.texture = FourCC{static_cast<unsigned>(
            spell.data->integer(FourCC::from_text("tMFL"), FourCC::from_text("mfls").value))};
        line.material = spell.data->integer(FourCC::from_text("iMF+"), 1) ? 0x1a012008 : 0x0a011008;
        spell.friendly_ignore_time = match.projectile_friendly_fire ? 30.f : 0.f; // 0x4176f0:138.
        spell.rate = spell.data->count;
        spell.age = 0;
        // 0x4176f0:140 uses one shared 0x438FF0(self, 0, pos, 0) spark host reused by 0x417590.
        // Created lazily on first shot so an empty host is not retired by run_spell_hit on tick 1.
        spell.stack.clear();
        spell.stage = 1;
        spell.sound_event(match, 2);
    }
    if (!spell.stage) {
        spell_target_point(spell.point, spell.effect_target);
        spell.ability.origin = spell.motion.position;
        spell.rate = spell.data->count;
        spell.age = 0;
        // 0x416e90: 0x4355A0(spell, length, deviation 0.5, iadd ? 2 : 1 strands, iadd ? 1 : 4). Neither
        // flag set traces a replacement target, so Rend keeps the selected soul beside other creatures.
        const bool additive = spell.data->integer(FourCC::from_text("iadd"), 1) != 0;
        spell.start_beam(match, spell.motion.position, spell.point, .5f, additive ? 2 : 1, additive ? 1u : 4u);
        spell.stage = 1;
    }
    if (gatling && spell.stage == 1) {
        if (!spell.owner || (spell.owner->state_flags & MatchObject::removed_flag))
            spell.rate = 0;
        if (auto* caster = dynamic_cast<CreatureActor*>(spell.owner))
            caster->write_reference_point(spell.motion.position, 0, true);
        // MUZZLE square at the gun, facing the captured target point (fMFz only bounds the native primitive).
        spell.crossline.points = {{spell.motion.position, spell.data->real(FourCC::from_text("fMFx"), 2), false},
                                  {spell.point, 0, false}};
        const auto frames =
            std::max(match.texture_frames ? match.texture_frames(spell.crossline.texture) : 1u, 1u);
        spell.crossline.frame = std::fmod(spell.crossline.frame + ticks * .5f, static_cast<float>(frames));
        // 0x4176f0:163-171 integer shot accumulator.
        const int accum = static_cast<int>(spell.age) + ticks;
        const int shots = std::min(static_cast<int>(spell.rate), static_cast<int>(accum * (2.0 / 3.0)));
        spell.age = static_cast<float>(static_cast<int>(accum - shots * 1.5));
        for (int shot_index = 0; shot_index < shots; ++shot_index) {
            --spell.rate;
            if (auto* caster = dynamic_cast<CreatureActor*>(spell.owner))
                caster->write_reference_point(spell.motion.position, 0, true);
            Vec3 endpoint = spell.point;
            // 0x417590 scatters around the facing fixed at the first shot, wherever the muzzle has moved.
            Vec3 direction{spell.motion.orientation[3], spell.motion.orientation[4],
                           spell.motion.orientation[5]};
            if (auto* caster = dynamic_cast<CreatureActor*>(spell.owner))
                spell_scatter(direction, caster->stats.current[8], match.random());
            const float length = std::sqrt(direction.x * direction.x + direction.y * direction.y +
                                           direction.z * direction.z),
                        scale = length > 0 ? spell.data->range * 1.5f / length : 0;
            endpoint = {spell.motion.position.x + direction.x * scale,
                        spell.motion.position.y + direction.y * scale,
                        spell.motion.position.z + direction.z * scale};
            auto* hit = spell_trace_ray(match, spell, spell.motion.position, endpoint);
            // 0x417590: 0x438f10 emits 4 sparks on the shared host before checking friendly fire.
            auto* hit_host = !spell.stack.empty()
                                 ? dynamic_cast<SpellActor*>(match.resolve(spell.stack.front()))
                                 : nullptr;
            if (!hit_host || (hit_host->state_flags & MatchObject::removed_flag)) {
                auto& created = SpellActor::launch_sacrifice_host(match, spell, SpellActor::Effect::spell_hit);
                created.effect_target = nullptr;
                created.motion.position = endpoint;
                auto& sparks = created.particles(match);
                const int blend = spell.data->integer(FourCC::from_text("iSP+"), 1);
                created.particle_material(match, sparks,
                                          blend == 2 ? 0x1a010401 : blend ? 0x1a012008 : 0x0a011008,
                                          FourCC{static_cast<unsigned>(spell.data->integer(
                                              FourCC::from_text("tSPK"), FourCC::from_text("sprk").value))});
                const float size = spell.data->real(FourCC::from_text("fSPs"), 2);
                const float life[2]{1.5f, spell.data->real(FourCC::from_text("fSPa"), 0)};
                const float bounds[6]{-size, -size, -size, size, size, size};
                sparks.set_property(140, life, bounds);
                created.stage = 1;
                spell.stack.assign(1, created.reference());
                hit_host = &created;
            }
            hit_host->motion.position = endpoint;
            auto& sparks = hit_host->particles(match);
            sparks.set_position(endpoint, &endpoint);
            for (int spark = 0; spark < 4; ++spark)
                sparks.emit(hit_host->host.time, 1);
            if (hit &&
                (spell.friendly_ignore_time <= 0.f || hit == spell.effect_target ||
                 hit->allegiance != spell.allegiance))
                spell_damage(match, &spell, hit, spell.data->damage_type, spell.data->amount, spell.data->radius,
                             endpoint);
        }
        if (spell.rate <= 0) {
            spell.stop_sound_event(2);
            return remove_spell(spell);
        }
        return 1;
    }
    const int state = spell.advance_beam(match, ticks);
    // 0x416e90: stage 1 → 16 once the beam connects. 0x441C30's last argument (0x18) is a network sync
    // mask, not a delay, so stage 16 strikes on the next call. Rend first validates and collects the soul
    // in stage 16 and strikes from stage 32 on the call after.
    if (gatling)
        return state ? 1 : remove_spell(spell);
    const auto hit = FourCC{static_cast<unsigned>(
        spell.data->integer(FourCC::from_text("thit"), FourCC::from_text("damg").value))};
    if (spell.stage == 1) {
        if (state == 2 || state == 0)
            spell.stage = 16;
        return state ? 1 : remove_spell(spell);
    }
    if (spell.stage == 16 && hit == FourCC::from_text("rend")) {
        auto* soul = dynamic_cast<SoulActor*>(spell.effect_target);
        if (soul && spell.allegiance && (soul->eligible_sides & spell.allegiance->identity)) {
            soul->collect(match, nullptr);
            spell.stage = 32;
        } else
            spell.stage = 240;
        return state ? 1 : remove_spell(spell);
    }
    if (spell.stage == 16 || spell.stage == 32) {
        auto* victim = spell.effect_target;
        if (hit == FourCC::from_text("rend")) {
            victim = nullptr;
            match.shake(spell.ability.destination, 16, 100);
        }
        spell.sound_event(match, 4);
        spell_damage(match, &spell, victim, spell.data->damage_type, spell.data->amount, spell.data->radius,
                     spell.ability.destination);
        auto& wave = SpellActor::launch_shockwave(match, spell, spell.data->spread_limit * 1.25f);
        wave.motion.position = spell.ability.destination;
        match.scar_requests.push_back({FourCC::from_text("scar"), spell.ability.destination, // 0x44CB50.
                                      match.clock().match, ++match.terrain_revision});
        attach_hit(match, spell, victim, spell.ability.destination);
        if (hit == FourCC::from_text("mana"))
            if (auto* target = living_unit(victim))
                target->change_mana_fixed(-32768 * target->maximum_mana);
        spell.stage = 240;
    }
    return state ? 1 : remove_spell(spell);
}
int run_firewalk(Match& match, SpellActor& spell, int ticks) {
    auto* caster = dynamic_cast<CreatureActor*>(spell.owner);
    auto& p = spell.particles(match);
    if (!spell.stage) {
        spell.particle_material(match, p, 0x1a012008, "firy");
        const float flame[]{.6f, 2, 2};
        p.set_property(128, flame, flame);
        const float low[]{-.5f, -.5f, 0}, high[]{.5f, .5f, 0};
        p.set_property(2, low, high);
        spell.emission = 1.5f;
        spell.stage = 1;
        spell.sound_event(match, 1);
    }
    if (!caster || !caster->alive() || (caster->state_flags & 0x10))
        spell.stage = 240;
    const auto firewalk_burst = [&](CreatureActor& actor) {
        // 0x417aa0:1060,1079 -> 0x4397A0(0.75, spell, 0x1a012008, 'firy', caster, 2.0, 0.5, 1.0, 1.0).
        const auto& m = actor.motion;
        const Vec3 centre{m.position.x + (m.box_min.x + m.box_max.x) * .5f,
                          m.position.y + (m.box_min.y + m.box_max.y) * .5f,
                          m.position.z + (m.box_min.z + m.box_max.z) * .5f};
        const Vec3 half{(m.box_max.x - m.box_min.x) * .5f, (m.box_max.y - m.box_min.y) * .5f,
                        (m.box_max.z - m.box_min.z) * .5f};
        SpellActor::launch_dust_splatter(match, spell, 0x1a012008, FourCC::from_text("firy"), centre, half,
                                         2.f, .5f);
    };
    bool reset_prev = false;
    Vec3 reset_origin{};
    if (spell.stage == 1) {
        const Vec3 offset{0, -1, 0};
        caster->write_bone_point(spell.motion.position, 6, nullptr, &offset);
        if (caster->state_flags & 0x20000000) {
            spell.ability.origin = caster->motion.position;
            if (spell.effect_target)
                spell_target_point(spell.point, spell.effect_target);
            const Vec3 d{spell.point.x - spell.ability.origin.x, spell.point.y - spell.ability.origin.y,
                         spell.point.z - spell.ability.origin.z};
            const float distance = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z),
                        scale = distance > 0 ? std::min(distance * .5f, 15.f) / distance : 0;
            spell.motion.velocity = {d.x * scale, d.y * scale, d.z * scale};
            spell.age = 0;
            spell.stage = 17;
            spell.stop_sound_event(1);
            spell.sound_event(match, 2);
            caster->fsm().event(55);
            firewalk_burst(*caster);
        }
    }
    if (spell.stage == 17) {
        // 0x4178c0:2622-2666: clamp at 0.5 and reset previous position on returning tick so flame jumps cleanly.
        const bool returning = spell.age >= .5f;
        const bool was_half = spell.age == .5f;
        const float t = returning ? spell.age * 2 - 1 : 1 - spell.age * 2;
        const Vec3 from = returning ? Vec3{spell.point.x - spell.motion.velocity.x,
                                           spell.point.y - spell.motion.velocity.y,
                                           spell.point.z - spell.motion.velocity.z}
                                    : Vec3{spell.ability.origin.x + spell.motion.velocity.x,
                                           spell.ability.origin.y + spell.motion.velocity.y,
                                           spell.ability.origin.z + spell.motion.velocity.z},
                   to = returning ? spell.point : spell.ability.origin;
        if (was_half) {
            reset_prev = true;
            reset_origin = from;
        }
        spell.motion.position = {from.x + (to.x - from.x) * t, from.y + (to.y - from.y) * t,
                                 from.z + (to.z - from.z) * t};
        spell.emission = std::sqrt(std::max(0.f, t)) * 1.5f;
        if (match.terrain)
            spell.motion.position.z = static_cast<float>(
                terrain_true_height(*match.terrain, spell.motion.position.x, spell.motion.position.y)); // 0x44ecb0.
        if (!returning) {
            spell.age = std::min(.5f, spell.age + ticks / 60.f);
        } else {
            spell.age += ticks / 60.f;
            if (spell.age >= 1.f) {
                spell.age = 1.f;
                if (match.terrain)
                    spell.point.z = static_cast<float>(
                        terrain_true_height(*match.terrain, spell.point.x, spell.point.y)); // 0x417aa0:1068.
                spell.motion.position = spell.point;
                spell.sound_event(match, 2); // 0x417aa0:1072.
                caster->orders.clear();
                caster->motion.position = spell.motion.position;
                caster->fsm().event(2);
                firewalk_burst(*caster);
                spell.stage = 240;
            }
        }
    }
    if (reset_prev)
        p.set_position(reset_origin, &reset_origin);
    p.set_position(spell.motion.position);
    spell.host.time += ticks;
    p.advance(spell.host.time, spell.stage == 240 ? 0 : spell.emission);
    return spell.stage == 240 && !p.alive() ? remove_spell(spell) : 1;
}
} // namespace
int SpellActor::run_klappon(Match& match, int ticks) {
    if (!data)
        throw Error("Creature klappon ability requires its SPEL definition");
    switch (effect) {
    case Effect::klappon:
        return run_klappon_rock(match, *this, ticks);
    case Effect::klappon_fire:
        return run_klappon_fire(match, *this, ticks);
    case Effect::death_klappon:
        return run_death_klappon(match, *this, ticks);
    case Effect::gunhead_fuse:
        return run_fuse(match, *this, ticks);
    case Effect::gunhead_lightning:
        return run_gunhead_lightning(match, *this, ticks);
    case Effect::gunhead_torch:
        return run_torch(match, *this, ticks);
    case Effect::firewalk:
        return run_firewalk(match, *this, ticks);
    default:
        throw Error("Invalid creature klappon ability");
    }
}
} // namespace sacrifice
