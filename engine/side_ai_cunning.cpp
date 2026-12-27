// The Cunning and Godlike levels of the computer sides (option 'bdif'), a port addition. They keep the
// original schedule, orders and spell scorers of side_ai.cpp and replace what its planners decide: one main
// force around the wizard with honest odds, steady expansion, separate defenders and focused fire.
#include "sacrifice/building_actor.hpp"
#include "sacrifice/creature_actor.hpp"
#include "sacrifice/navigation.hpp"
#include "sacrifice/side.hpp"
#include "sacrifice/side_ai.hpp"
#include "sacrifice/soul_actor.hpp"
#include "sacrifice/spell_registry.hpp"
#include "side_ai_shared.hpp"
#include <algorithm>
#include <cmath>
#include <map>

namespace sacrifice {
namespace {
// What a unit is worth in a fight: damage times staying power, as a root so that units simply add up and a
// ratio of two sums reads as odds.
double worth(const SideController::Agent& agent) {
    const auto* actor = agent.actor();
    if (!actor)
        return 0;
    const auto& v = agent.strength.v;
    // The native record counts a flyer's melee staying power four times.
    const double melee = actor->stats.current[4] > 0 ? v[2] * .25 : v[2];
    return std::sqrt(std::max((static_cast<double>(v[0]) + v[1]) * (melee + v[3]), 0.0)) * .01;
}
double odds(double own, double other) {
    return other > 0 ? own / other : 100;
}
bool flying(const CreatureActor& actor) {
    return actor.fsm().state() && (actor.fsm().state()->flags & 2);
}
} // namespace

bool SideController::cunning() const {
    return side_.bot_level != BotLevel::original;
}
// Godlike sides know every enemy unit; buildings are common knowledge at every level (0x491dd0).
void SideController::reveal_enemies() {
    if (!side_.favoured())
        return;
    for (const auto& object : match_.objects()) {
        if (!(object->kind_flags & 5) || category_of(relation(object->allegiance, side_)) != 3 || !accepts(*object))
            continue;
        auto* agent = find(*object);
        if (!agent)
            agent = add(*object);
        if (agent) {
            agent->flags |= 0x80;
            agent->seen = agent->clock;
        }
    }
}
double SideController::enemies_near(Vec3 point, double radius) const {
    double sum = 0;
    for (const auto* agent : units_[3])
        if (alive(*agent) && !spirit(agent->object))
            sum += worth(*agent) * falloff(distance(agent->position, point), radius * .5, radius);
    return sum;
}
double SideController::friends_near(Vec3 point, double radius) const {
    double sum = 0;
    for (int c = 0; c < 2; ++c)
        for (const auto* agent : units_[c])
            if (alive(*agent) && !spirit(agent->object) && !(agent->status & 0x10))
                sum += worth(*agent) * falloff(distance(agent->position, point), radius * .5, radius);
    return sum;
}
void SideController::plan_cunning() {
    planners_[0].clear();
    planners_[1].clear();
    Agent* wizard = nullptr;
    double own = 0, enemy = 0;
    int fighters = 0;
    for (auto* unit : units_[0]) {
        if (!alive(*unit) || (unit->status & 0x10))
            continue;
        if (unit->object->type == MatchObject::wizard)
            wizard = unit;
        else if (!ritual_bound(*unit))
            ++fighters;
        if (!spirit(unit->object) && !ritual_bound(*unit))
            own += worth(*unit);
    }
    for (const auto* unit : units_[3])
        if (alive(*unit) && !spirit(unit->object))
            enemy += worth(*unit);
    // An army that left sight still counts, fading by half in about a minute; one never seen is taken to be
    // no weaker than two thirds of the own.
    enemy_might_ = std::max(enemy_might_ * .988f, static_cast<float>(enemy));
    if (side_.favoured()) // Its tougher units and faster mana decide an even fight.
        own *= 1.3;
    const double lead = std::min(odds(own, enemy_might_), fighters >= 8 ? 1.6 : 1.3);
    const Vec3 at = wizard ? wizard->position : fighters ? units_[0].front()->position : Vec3{};
    const double share = statistics_[3].ratio[0];
    const int sites = statistics_[0].manaliths + statistics_[1].manaliths;

    // A broken enemy is finished before anything else, or its souls bring the army back.
    const bool broken = own > 0 && enemy_might_ < own * .4 && fighters >= 5;
    const auto propose = [&](Agent* target, int mode, int kind, double score, double danger) {
        if (!(score > 0) || !target)
            return;
        if (target->reference == goal_) // Finish what was started, but not forever.
            score *= clock_ - goal_clock_ < 1800 ? 1.35 : clock_ - goal_clock_ < 5400 ? .5 : 1;
        auto task = make_task(target, mode);
        task->kind = kind;
        task->danger = static_cast<float>(danger);
        task->need.add(1, target->strength, 1);
        presence(3, task->point, 10, 140, &task->need);
        task->score = static_cast<float>(score);
        insert(planners_[0], std::move(task));
    };
    struct Threat {
        Agent* site;
        double force;
    };
    std::vector<Threat> threats;
    Agent* refuge = nullptr;
    double refuge_value = 0;
    for (auto* site : buildings_[0]) {
        if (!alive(*site) || !(site->status & 0x5000) && !(site->flags & 0x200))
            continue;
        const bool altar = (site->flags & 0x200) != 0;
        const double force = enemies_near(site->position, 120), d = distance(site->position, at);
        const double value = (altar ? 1.2 : 1) / (1 + d / 200) / (1 + 4 * force / std::max(own, 1.0));
        if (value > refuge_value)
            refuge_value = value, refuge = site;
        if (altar && desecrating(site->object)) {
            propose(site, 1, 9, 6, force);
            continue;
        }
        if (force < .5)
            continue;
        const double chance = odds(own, force);
        threats.push_back({site, force});
        if (chance > .8)
            propose(site, 1, 1, (altar ? 1.6 : 1.1) * std::min(chance, 1.5) / (1.5 * (1 + d / 600)), force);
    }
    if (wizard && !spirit(wizard->object)) {
        // Meet a stronger army at the nearest own site, where the mana is, and break off a fight that is clearly
        // being lost before the whole army is gone.
        const double near = enemies_near(at, 260), with = friends_near(at, 160);
        const bool fleeing = clock_ < retreat_until_, engaged = enemies_near(at, 80) > 0;
        const double least = engaged ? .35 : .7;
        if (near > .5 && odds(with, near) < least + (fleeing ? .2 : 0))
            retreat_until_ = clock_ + 360;
        else if (fleeing && near <= .5)
            retreat_until_ = 0;
        if (clock_ < retreat_until_ && refuge && distance(refuge->position, at) > 45)
            propose(refuge, 1, retreat_kind, 5, 0);
        else if (clock_ < retreat_until_)
            propose(refuge, 1, 1, 4, near); // Make the stand there.
    }
    // Idle souls become an army first, next to a manalith: it alone pays for them.
    const int unspent = wizard && wizard->actor() ? wizard->actor()->soul_count : 0;
    const bool muster = sites > 0 && unspent >= 3 && !(wizard && spirit(wizard->object));
    if (muster)
        propose(refuge, 1, 0, 1.2, 0);
    // Free fountains: the closest safe one first, and eagerly while there are few.
    for (auto* site : all_[2]) {
        if (!alive(*site) || !accepts(*site->object) || !(site->flags & 0x100) || !(site->status & 0x8000))
            continue;
        const double d = distance(site->position, at);
        const double near = enemies_near(site->position, 160);
        const double chance = odds(own, near);
        if (chance < 1.2)
            continue;
        if (muster && d > 60)
            continue;
        double score = (sites < 3 ? 1.6 : sites < 5 ? 1.0 : .7) / (1 + d / 350);
        score *= 1 - .5 * buildings_near(site->position, 3, 0x200, 10, 400, site);
        propose(site, 2, 2, score, near);
    }
    // Enemy sites, wizards and altars: only with a proper army and good odds.
    for (auto* target : all_[3]) {
        if (!alive(*target) || !accepts(*target->object) || spirit(target->object))
            continue;
        const auto f = target->flags, st = target->status;
        const double d = distance(target->position, at);
        const double near = enemies_near(target->position, 160);
        // An army that is known to be elsewhere cannot help in time; an unseen one might.
        const double local = odds(own, side_.favoured() ? std::max(enemies_near(target->position, 450), near)
                                                        : near + .3 * enemy_might_);
        // A fight that was begun goes on at even odds.
        const double wanted = target->reference == goal_ ? .65 : 1.0;
        const double press = std::clamp((std::min(local, lead * 1.2) - wanted) * 2, 0.0, 1.0) * scale;
        if (f & 0x200) {
            const bool ritual = desecrating(target->object);
            if (!ritual && (fighters < 6 || (share < .5 && !broken)))
                continue;
            // With the enemy army gone the altar is the way to win.
            propose(target, 2, 9, (ritual ? 3 : broken ? 2.2 : 1.1 * press) / (1 + d / 1500) * scale, near);
        } else if ((f & 0x20) && ((st & 0x4000) || (st & 0x40000))) {
            if (fighters >= 5)
                propose(target, 2, 1, (broken ? 2 : .95) * press / (1 + d / 700), near);
        } else if ((f & 0x10) && (st & 8)) {
            if (fighters >= 4 && d < 350)
                propose(target, 2, 3, (home_desecrated(target->object) ? 1.6 : .8) * press / (1 + d / 250), near);
        }
    }
    if (planners_[0].empty())
        propose(refuge, 1, 0, .05, 0);
    if (planners_[0].empty())
        return;
    // Only the best task takes the army; the others would split it.
    planners_[0].resize(1);
    if (const auto goal = planners_[0].front()->target->reference; goal != goal_) {
        goal_ = goal;
        goal_clock_ = clock_;
    } else if (clock_ - goal_clock_ > 7200)
        goal_clock_ = clock_;
    // Sites under attack elsewhere get just enough of the nearest units, when the main force can spare them.
    for (auto& threat : threats) {
        const auto& main = *planners_[0].front();
        if (threat.site == main.target || main.kind == retreat_kind || main.kind == 9)
            continue;
        auto task = make_task(threat.site, 1);
        task->danger = static_cast<float>(threat.force);
        task->score = static_cast<float>(1 / (1 + distance(threat.site->position, at) / 500));
        insert(planners_[1], std::move(task));
    }
}
void SideController::assign_cunning(std::vector<Agent*>& available) {
    if (planners_[0].empty())
        return;
    auto& main = *planners_[0].front();
    double pool = 0;
    for (const auto* agent : available)
        if (!ritual_bound(*agent) && !(agent->status & 0x10))
            pool += worth(*agent);
    for (auto& task : planners_[1]) {
        std::vector<Agent*> near;
        for (auto* agent : available)
            if ((agent->status & 1) && !ritual_bound(*agent) && distance(agent->position, task->point) < 500)
                near.push_back(agent);
        std::ranges::sort(near, {}, [&](const Agent* a) { return distance(a->position, task->point); });
        double group = 0;
        std::size_t count = 0;
        while (count < near.size() && odds(group, task->danger) < 1.4)
            group += worth(*near[count++]);
        if (odds(group, task->danger) < 1.4 || odds(pool - group, main.danger + .3 * enemy_might_) < 1.3)
            continue;
        pool -= group;
        for (std::size_t i = 0; i < count; ++i)
            join(*task, available, *near[i]);
    }
    for (auto* agent : std::vector<Agent*>(available))
        if (!ritual_bound(*agent) && (agent->status & 9))
            join(main, available, *agent);
}
// The army around its leader: the wizard walks at its own pace unless a fight is ahead, and units with an
// enemy in reach pick their targets together.
void SideController::march(Task& task) {
    std::map<const Agent*, int> attackers;
    Agent* leader = task.leader;
    double whole = 0, close = 0;
    if (leader)
        for (const auto* member : task.members)
            if (member != leader && !(member->status & 0x10)) {
                whole += worth(*member);
                if (distance(member->position, leader->position) < 75)
                    close += worth(*member);
            }
    const auto target_enemy = task.target && task.target->category() == 3;
    for (auto* member : std::vector<Agent*>(task.members)) {
        if (!member->status || !member->actor())
            continue;
        if (member == leader) {
            const bool contested = target_enemy || task.danger > 0 || enemies_near(member->position, 260) > .5;
            const bool ahead = distance_squared(member->position, task.point) < distance_squared(task.mean, task.point);
            const bool fighting = enemies_near(task.mean, 90) > .5;
            if (!spirit(member->object) && contested && task.kind != retreat_kind && (ahead || fighting) &&
                close < .6 * whole) { // Join a fight, or stand until most of the army has caught up.
                Task wait;
                wait.mode = task.mode;
                wait.point = fighting ? task.mean : member->position;
                wait.need = task.need;
                decide(*member, task.mode, &wait);
            } else
                decide(*member, task.mode, &task);
            continue;
        }
        if (task.kind == retreat_kind) {
            order_point(*member, 2, task.point, 30);
            continue;
        }
        if (engage(*member, attackers))
            continue;
        if (!leader || spirit(leader->object))
            decide(*member, task.mode, &task);
        else if (target_enemy && task.target->kind == Kind::building && !(task.target->flags & 0x200) &&
                 distance(member->position, task.point) < 120)
            order_capture(*member, task.point, task.target, 120);
        else
            order_point(*member, 7, leader->predicted, 0);
    }
}
// The own soul to collect: a real detour for a safe one, none while running or before the first manalith.
SideController::Agent* SideController::safe_soul(const Agent& agent, const Task* task) const {
    if (task && task->kind == retreat_kind)
        return nullptr;
    const bool started = statistics_[0].manaliths + statistics_[1].manaliths > 0;
    auto* soul =
        best_soul(agent, started && !pressing(agent) ? (1 - agent.danger) * 220.f + 60 : 60, true);
    if (soul && distance(soul->position, agent.position) > 40 &&
        odds(friends_near(agent.position, 120), enemies_near(soul->position, 120)) < .9)
        return nullptr;
    return soul;
}
// The wizard is about to desecrate, or already desecrating, the enemy altar its army came for.
bool SideController::at_altar(const Agent& agent) const {
    return agent.task && agent.task->kind == 9 && agent.task->mode == 2 && agent.task->target &&
           distance(agent.task->target->position, agent.position) < 300;
}
// The enemy army is broken and the attack has to go on before it recovers.
bool SideController::pressing(const Agent& agent) const {
    if (at_altar(agent))
        return true;
    const auto* task = agent.task;
    return task && task->mode == 2 && (task->kind == 9 || task->kind == 1) &&
           enemy_might_ < .35 * friends_near(agent.position, 200);
}
// Spells wait while the mana is needed for the first manalith or a desecration, and haste is for spare mana.
bool SideController::affordable(const Agent& agent, const SpellDefinition& definition, bool haste) const {
    const auto* actor = agent.actor();
    if (at_altar(agent) && agent.danger < .45 && !desecrating(agent.task->target->object))
        if (const auto* ritual = match_.spell_registry->find(agent.desecrate);
            ritual && actor->mana - definition.mana_cost < ritual->mana_cost)
            return false;
    if (agent.task && agent.task->kind == retreat_kind &&
        health_of(*agent.object).first > health_of(*agent.object).second * .5)
        return false; // Running, not casting.
    if (statistics_[0].manaliths + statistics_[1].manaliths <= 0 && agent.danger < .3)
        return false;
    return !haste || actor->mana > actor->maximum_mana * 7 / 10;
}
// How a creature fares against the enemy's units, or against a mixed army while they are unknown: how fast it
// brings each down against how long it lasts. Ground melee cannot reach a flyer.
double SideController::matchup(const CreatureDefinition& creature, const Strength& strength) const {
    struct Fighter {
        double attack, melee, ranged;
        bool shoots, flies;
    };
    const auto make = [](const Strength& s, bool flies) {
        const bool shoots = s.v[1] > 0;
        return Fighter{std::max(shoots ? s.v[1] * .8 : static_cast<double>(s.v[0]), 1.0),
                       std::max(flies ? s.v[2] * .25 : static_cast<double>(s.v[2]), 1.0),
                       std::max(static_cast<double>(s.v[3]), 1.0), shoots, flies};
    };
    const auto own = make(strength, creature.stats[4] > 0);
    const auto pace = [](const Fighter& a, const Fighter& b) { // How quickly `a` kills `b`.
        if (!a.shoots && !a.flies && b.flies)
            return 0.0;
        return a.attack / (a.shoots ? b.ranged : b.melee);
    };
    double sum = 0;
    int count = 0;
    const auto against = [&](const Fighter& enemy) {
        sum += std::min(std::sqrt(pace(own, enemy) / std::max(pace(enemy, own), .02)), 3.0);
        ++count;
    };
    for (const auto* agent : units_[3])
        if (const auto* actor = agent->actor();
            actor && actor->type != MatchObject::wizard && alive(*agent) && !(agent->status & 0x10))
            against(make(agent->strength, actor->stats.current[4] > 0));
    if (count < 4)
        for (const auto& usual : {Fighter{300, 1000, 1000, false, false}, Fighter{250, 300, 1000, true, false},
                                  Fighter{250, 400, 300, true, true}})
            against(usual);
    return sum / count;
}
// Focused fire: the enemy in reach that loses the most fighting power for the damage it takes.
bool SideController::engage(Agent& agent, std::map<const Agent*, int>& attackers) {
    auto* actor = agent.actor();
    const bool ranged = (actor->attack_capabilities & 8) && actor->mana;
    // While a desecration runs the enemy wizard cannot come back: finish it.
    const bool final =
        agent.task && agent.task->kind == 9 && agent.task->target && desecrating(agent.task->target->object);
    const double reach = final ? 120 : ranged ? 55 : 28;
    const auto current = actor->orders.current(true);
    const Agent* best = nullptr;
    double value = 0;
    for (const auto* enemy : units_[3]) {
        const auto* victim = enemy->actor();
        if (!victim || !alive(*enemy) || spirit(enemy->object) || !victim->visible_to(&side_))
            continue;
        const double d = distance(enemy->position, agent.position);
        if (d > reach || (!ranged && flying(*victim) && !(actor->status_flags & 0x200)))
            continue;
        const auto [health, maximum] = health_of(*enemy->object);
        if (health <= 0 || attackers[enemy] >= (final && enemy->object->type == MatchObject::wizard ? 12 : 5))
            continue;
        double v = (enemy->strength.v[0] + enemy->strength.v[1] + 1) / (health + 50.0) * (1 - .6 * d / reach);
        if (doctor(*enemy->object))
            v *= 8;
        if (enemy->object->type == MatchObject::wizard)
            v *= final ? 6 : 1.5;
        if (current.kind == 6 && current.target == enemy->object)
            v *= 1.5;
        if (v > value)
            value = v, best = enemy;
    }
    if (!best)
        return false;
    ++attackers[best];
    order(agent, 6, best->object, position_of(*best->object));
    return true;
}
} // namespace sacrifice
