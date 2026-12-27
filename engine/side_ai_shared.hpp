#pragma once
// Helpers shared by the original side controller (side_ai.cpp) and its cunning level (side_ai_cunning.cpp).
#include "sacrifice/building_actor.hpp"
#include "sacrifice/creature_actor.hpp"
#include "sacrifice/side.hpp"
#include "sacrifice/side_ai.hpp"
#include <cmath>

namespace sacrifice {
inline const FourCC doctor_id = FourCC::from_text("sacd"); // 1935762276: scorers weigh sacrifice doctors heavily.
// Native falloff used throughout the agent helpers: 1 inside `inner`, linear to 0 at `outer`.
inline double falloff(double distance, double inner, double outer) {
    if (distance <= inner)
        return 1;
    return distance < outer ? (outer - distance) / (outer - inner) : 0;
}
inline double distance_squared(Vec3 a, Vec3 b) {
    const double x = static_cast<double>(a.x) - b.x, y = static_cast<double>(a.y) - b.y,
                 z = static_cast<double>(a.z) - b.z;
    return x * x + y * y + z * z;
}
inline double distance(Vec3 a, Vec3 b) {
    return std::sqrt(distance_squared(a, b));
}
inline Vec3 position_of(const MatchObject& object) {
    const auto* motion = object.source_motion();
    return motion ? motion->position : Vec3{};
}
// 0x4654e0 == 'sacu': the altar's ritual (+1112 victim, +1120 action) is a desecration.
inline bool desecrating(const MatchObject* altar) {
    const auto* building = dynamic_cast<const BuildingActor*>(altar);
    return building && building->ritual.victim && building->ritual.action == FourCC::from_text("sacu");
}
// Wizard +2972: the home altar of the side's wizard is being desecrated.
inline bool home_desecrated(const MatchObject* object) {
    const auto* actor = dynamic_cast<const CreatureActor*>(object);
    return actor && actor->type == MatchObject::wizard && actor->home_altar && desecrating(actor->home_altar);
}
inline bool spirit(const MatchObject* object) { // Wizard FSM state flag 0x40000 (native +1536 +48).
    const auto* actor = dynamic_cast<const CreatureActor*>(object);
    return actor && actor->type == MatchObject::wizard && actor->fsm().state() &&
           (actor->fsm().state()->flags & 0x40000);
}
// 0x489830 relation flags and 0x489ac0 category: own, allied (or same identity), enemy, else neutral.
inline std::uint32_t relation(const MatchSide* object, const MatchSide& own) {
    if (object == &own)
        return 1;
    if (!object)
        return 0;
    if ((object->allies & own.identity) || (object->identity & own.allies) || object->identity == own.identity)
        return 2;
    if (((object->enemies & own.identity) || (object->identity & own.enemies)) && object->identity != own.identity)
        return 4;
    return 0;
}
inline int category_of(std::uint32_t relation) {
    return relation & 1 ? 0 : relation & 2 ? 1 : relation & 4 ? 3 : 2;
}
// The side +16 / +24 test shared by the scorers and 0x486870: enemies and not the same identity.
inline bool hostile(const MatchSide* a, const MatchSide* b) {
    return a && b && ((a->identity & b->enemies) || (b->identity & a->enemies)) && a->identity != b->identity;
}
// Object vtable +128 (0 current, 1 maximum health) for creatures and buildings.
inline std::pair<int, int> health_of(const MatchObject& object) {
    if (const auto* actor = dynamic_cast<const CreatureActor*>(&object))
        return {actor->stats.current[CreatureStats::health], actor->stats.base[CreatureStats::health]};
    if (const auto* building = dynamic_cast<const BuildingActor*>(&object))
        return {building->health, building->maximum_health};
    return {};
}
inline bool doctor(const MatchObject& object) {
    const auto* actor = dynamic_cast<const CreatureActor*>(&object);
    return actor && actor->definition().id == doctor_id;
}
inline bool ritual_bound(const SideController::Agent& agent) { // Object +1480: such units are not assigned.
    const auto* actor = agent.actor();
    return actor && actor->ritual_building;
}
} // namespace sacrifice
