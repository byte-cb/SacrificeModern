#include "sacrifice/world_snapshot.hpp"
#include "sacrifice/creature_actor.hpp"
#include "sacrifice/fog.hpp"
#include "sacrifice/player.hpp"
#include "sacrifice/side.hpp"
#include "sacrifice/side_ai.hpp"
#include "sacrifice/soul_actor.hpp"
#include "sacrifice/spell_actor.hpp"
#include "sacrifice/spell_registry.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <set>
#include <type_traits>
#include <unordered_map>

namespace sacrifice {
using Json = nlohmann::json;
namespace {
template <class T, template <class...> class C> struct is_a : std::false_type {};
template <template <class...> class C, class... A> struct is_a<C<A...>, C> : std::true_type {};
template <class T> struct is_array : std::false_type {};
template <class T, std::size_t N> struct is_array<std::array<T, N>> : std::true_type {};
} // namespace

// Reads or writes named fields. Every overload serves both directions, so a field cannot be saved and
// forgotten on load. FIELD(x) names a member of the local `v`.
#define FIELD(name) (#name, v.name)
struct WorldSnapshot::Codec {
    using Agent = SideController::Agent;
    using Squad = SideController::Squad;
    using Task = SideController::Task;
    struct Fields {
        Codec& codec;
        Json& json;
        template <class T> Fields& operator()(const char* name, T& value) {
            if (!codec.loading)
                codec.value(json[name], value);
            else if (const auto found = json.find(name); found != json.end())
                codec.value(*found, value);
            return *this;
        }
    };
    struct Clip {
        std::uint32_t id{}, kind{};
        unsigned slot{};
    };
    SceneMatch& scene;
    Match& match;
    const Host& host;
    bool loading;
    std::unordered_map<const ObjectMotion*, std::uint32_t> motions;
    std::unordered_map<const CreatureClip*, Clip> clips;
    // Shared data that several objects may hold, saved once and referred to by index + 1.
    std::unordered_map<const void*, unsigned> shared_indices;
    std::vector<std::shared_ptr<const SpellData>> spell_data;
    std::vector<std::shared_ptr<CloudNoise>> noises;
    Json data_table = Json::array(), noise_table = Json::array();
    // The computer side being saved or loaded: its records point at each other.
    std::unordered_map<const void*, unsigned> ai_indices;
    std::vector<Agent*> ai_agents;
    std::vector<Squad*> ai_squads;
    std::vector<Task*> ai_tasks;

    Codec(SceneMatch& s, const Host& h, bool load) : scene(s), match(s.match()), host(h), loading(load) {
        SpellActor::bind_functions(match); // Every handler id a save may name.
    }

    // --- Values ---------------------------------------------------------------------------------------
    template <class T> void value(Json& j, T& v) {
        if constexpr (std::is_same_v<T, bool>) {
            if (loading)
                v = j.get<bool>();
            else
                j = v;
        } else if constexpr (std::is_enum_v<T>) {
            auto raw = static_cast<std::int64_t>(v);
            value(j, raw);
            v = static_cast<T>(raw);
        } else if constexpr (std::is_arithmetic_v<T>) {
            if (loading)
                v = j.get<T>();
            else
                j = v;
        } else if constexpr (std::is_same_v<T, FourCC>) {
            value(j, v.value);
        } else if constexpr (std::is_same_v<T, std::string>) {
            if (loading)
                v = j.get<std::string>();
            else
                j = v;
        } else if constexpr (std::is_same_v<T, Vec3>) {
            if (loading)
                v = {j.at(0).get<float>(), j.at(1).get<float>(), j.at(2).get<float>()};
            else
                j = {v.x, v.y, v.z};
        } else if constexpr (std::is_same_v<T, Vec2>) {
            if (loading)
                v = {j.at(0).get<float>(), j.at(1).get<float>()};
            else
                j = {v.x, v.y};
        } else if constexpr (is_array<T>::value) {
            if (!loading)
                j = Json::array();
            for (std::size_t i = 0; i < v.size() && (!loading || i < j.size()); ++i)
                value(loading ? j[i] : j.emplace_back(), v[i]);
        } else if constexpr (is_a<T, std::optional>::value) {
            if (loading) {
                v.reset();
                if (!j.is_null())
                    value(j, v.emplace());
            } else if (v)
                value(j, *v);
            else
                j = nullptr;
        } else if constexpr (is_a<T, std::set>::value) {
            if (loading)
                v = j.get<T>();
            else
                j = v;
        } else if constexpr (is_a<T, std::vector>::value || is_a<T, std::deque>::value ||
                             is_a<T, std::list>::value) {
            if (loading) {
                v.clear();
                v.resize(j.size());
            } else
                j = Json::array();
            std::size_t i = 0;
            for (auto& item : v)
                value(loading ? j.at(i++) : j.emplace_back(), item);
        } else if constexpr (is_a<T, std::shared_ptr>::value) {
            shared(j, v);
        } else if constexpr (std::is_pointer_v<T>) {
            pointer(j, v);
        } else {
            if (!loading)
                j = Json::object();
            Fields f{*this, j};
            fields(f, v);
        }
    }
    // Large plain arrays; every supported target is little-endian. `base`, when given, is XORed out so data
    // that still equals what the map brought compresses to nothing.
    template <class T>
    void blob(Json& json, const char* name, std::vector<T>& v, std::span<const T> base = {}) {
        static_assert(std::is_unsigned_v<T>);
        const bool relative = base.size() == v.size();
        if (loading) {
            const auto found = json.find(name);
            if (found == json.end())
                return;
            const auto& bytes = found->get_binary();
            if (bytes.size() != v.size() * sizeof(T))
                throw Error(std::string("Saved match has the wrong size: ") + name);
            std::memcpy(v.data(), bytes.data(), bytes.size());
            if (relative)
                for (std::size_t i = 0; i < v.size(); ++i)
                    v[i] = static_cast<T>(v[i] ^ base[i]);
            return;
        }
        auto copy = v;
        if (relative)
            for (std::size_t i = 0; i < v.size(); ++i)
                copy[i] = static_cast<T>(copy[i] ^ base[i]);
        std::vector<std::uint8_t> bytes(copy.size() * sizeof(T));
        if (!bytes.empty())
            std::memcpy(bytes.data(), copy.data(), bytes.size());
        json[name] = Json::binary(std::move(bytes));
    }

    // --- References -----------------------------------------------------------------------------------
    template <class T> void pointer(Json& j, T*& v) {
        using U = std::remove_const_t<T>;
        if constexpr (std::is_base_of_v<MatchObject, U>) {
            if (loading)
                v = dynamic_cast<T*>(match.resolve(j.get<std::uint32_t>()));
            else
                j = v ? v->reference() : 0u;
        } else if constexpr (std::is_same_v<U, ObjectMotion>) {
            if (loading) {
                const auto* object = match.resolve(j.get<std::uint32_t>());
                v = object ? const_cast<ObjectMotion*>(object->source_motion()) : nullptr;
            } else {
                const auto found = motions.find(v);
                j = found == motions.end() ? 0u : found->second;
            }
        } else if constexpr (std::is_same_v<U, MatchSide>) {
            const auto& sides = match.side_order;
            if (loading) {
                const auto index = j.get<std::size_t>();
                v = index && index <= sides.size() ? sides[index - 1] : nullptr;
            } else
                j = side_index(v);
        } else if constexpr (std::is_same_v<U, SpellDefinition>) {
            definition(j, v);
        } else if constexpr (std::is_same_v<U, Agent>) {
            record(j, v, ai_agents);
        } else if constexpr (std::is_same_v<U, Squad>) {
            record(j, v, ai_squads);
        } else {
            static_assert(std::is_same_v<U, Task>);
            record(j, v, ai_tasks);
        }
    }
    template <class T> void record(Json& j, T*& v, const std::vector<T*>& records) {
        if (loading) {
            const auto index = j.get<std::size_t>();
            v = index && index <= records.size() ? records[index - 1] : nullptr;
        } else {
            const auto found = ai_indices.find(v);
            j = v && found != ai_indices.end() ? found->second : 0u;
        }
    }
    std::size_t side_index(const MatchSide* side) const {
        const auto& sides = match.side_order;
        const auto found = std::ranges::find(sides, side);
        return found == sides.end() ? 0 : static_cast<std::size_t>(found - sides.begin()) + 1;
    }
    // A side stored as an address-sized identity (`spatial_side`, BuildingActor::side).
    void identity(Fields& f, const char* name, std::uintptr_t& v) {
        auto* side = reinterpret_cast<MatchSide*>(v);
        f(name, side);
        v = reinterpret_cast<std::uintptr_t>(side);
    }
    // Registry entries by category, id and occurrence, so a save outlives changes to the lists around them.
    template <class Test> Json registry_key(const Test& matches) const {
        if (match.spell_registry)
            for (const auto& group : match.spell_registry->groups()) {
                std::map<std::uint32_t, unsigned> seen;
                for (const auto& entry : group.definitions) {
                    const auto occurrence = seen[entry.id.value]++;
                    if (matches(entry))
                        return {group.id.value, entry.id.value, occurrence};
                }
            }
        return nullptr;
    }
    const SpellDefinition* registry_entry(const Json& key) const {
        const auto* group =
            match.spell_registry ? match.spell_registry->group(FourCC{key.at(0).get<std::uint32_t>()}) : nullptr;
        auto skip = key.at(2).get<unsigned>();
        if (group)
            for (const auto& entry : group->definitions)
                if (entry.id.value == key.at(1).get<std::uint32_t>() && !skip--)
                    return &entry;
        throw Error("Saved match names a missing spell: " + FourCC{key.at(1).get<std::uint32_t>()}.text());
    }
    void definition(Json& j, const SpellDefinition*& v) {
        if (loading)
            v = j.is_null() ? nullptr : registry_entry(j);
        else
            j = v ? registry_key([&](const SpellDefinition& entry) { return &entry == v; }) : Json{};
    }
    template <class T> void shared(Json& j, std::shared_ptr<T>& v) {
        using U = std::remove_const_t<T>;
        if constexpr (std::is_same_v<U, CreatureClip>) {
            if (loading) {
                v = j.is_null() ? nullptr
                                : resources(FourCC{j.at(0).get<std::uint32_t>()}, j.at(1).get<std::uint32_t>())
                                      .rules->clips.at(j.at(2).get<std::size_t>());
            } else if (!v)
                j = nullptr;
            else {
                const auto found = clips.find(v.get());
                if (found == clips.end())
                    throw Error("Cannot save an animation outside the creature definitions: " + v->id.text());
                j = {found->second.id, found->second.kind, found->second.slot};
            }
        } else if constexpr (std::is_same_v<U, SpellData>) {
            table(j, v, spell_data, data_table, [&](Json& out) {
                out = registry_key([&](const SpellDefinition& entry) { return entry.spell == v; });
                if (out.is_null()) // A modified copy made while casting.
                    value(out, const_cast<SpellData&>(*v));
            });
        } else {
            static_assert(std::is_same_v<U, CloudNoise>);
            table(j, v, noises, noise_table, [&](Json& out) { out = v->seed_; });
        }
    }
    template <class T, class S>
    void table(Json& j, std::shared_ptr<T>& v, const std::vector<std::shared_ptr<T>>& entries, Json& rows,
               const S& write) {
        if (loading) {
            const auto index = j.get<std::size_t>();
            v = index ? entries.at(index - 1) : nullptr;
            return;
        }
        if (!v) {
            j = 0;
            return;
        }
        const auto [found, inserted] = shared_indices.try_emplace(v.get(), static_cast<unsigned>(rows.size() + 1));
        if (inserted) {
            Json row;
            write(row);
            rows.push_back(std::move(row));
        }
        j = found->second;
    }
    void load_tables(Json& document) {
        for (auto& row : document.at("spell_data"))
            if (row.is_array())
                spell_data.push_back(registry_entry(row)->spell);
            else {
                auto copy = std::make_shared<SpellData>();
                value(row, *copy);
                spell_data.push_back(std::move(copy));
            }
        for (const auto& row : document.at("noise")) {
            CrtRandom random{row.get<std::uint32_t>()};
            noises.push_back(std::make_shared<CloudNoise>(random));
        }
    }
    const SceneModel::Character& resources(FourCC id, std::uint32_t kind) {
        scene.prepare_creature(id, FourCC::from_text(kind == 8 ? "WIZD" : "CRE8"));
        return scene.creature_resources(id);
    }

    // --- Shared structures ----------------------------------------------------------------------------
    void fields(Fields& f, Box3& v) {
        f FIELD(minimum) FIELD(maximum);
    }
    void fields(Fields& f, TerrainPlane& v) {
        f FIELD(normal) FIELD(distance) FIELD(solid);
    }
    void fields(Fields& f, ObjectMotion& v) {
        f FIELD(position) FIELD(velocity) FIELD(local_velocity) FIELD(angular_velocity) FIELD(yaw) FIELD(pitch)
            FIELD(roll) FIELD(orientation) FIELD(flags) FIELD(collision_mask) FIELD(plane) FIELD(ground_height)
                FIELD(airborne_ticks) FIELD(displacement) FIELD(box_min) FIELD(box_max) FIELD(collision_boxes)
                    FIELD(reference_center) FIELD(collided);
    }
    void fields(Fields& f, MatchObject::NamedReference& v) {
        f FIELD(name) FIELD(object);
    }
    void fields(Fields& f, MatchObject::Watcher& v) {
        f FIELD(watcher) FIELD(key) FIELD(handler) FIELD(argument);
    }
    void fields(Fields& f, SpellData::Sound& v) {
        f FIELD(events) FIELD(flags) FIELD(group);
    }
    void fields(Fields& f, SpellData::Parameter& v) {
        f FIELD(name) FIELD(word);
    }
    void fields(Fields& f, SpellData& v) {
        f FIELD(cooldown) FIELD(mana_cost) FIELD(amount) FIELD(range) FIELD(radius) FIELD(speed)
            FIELD(acceleration) FIELD(duration) FIELD(spread_limit) FIELD(damage_type) FIELD(targets) FIELD(flags)
                FIELD(property_flags) FIELD(ai_power) FIELD(count) FIELD(sounds) FIELD(blocked_effects)
                    FIELD(parameters) FIELD(evaluator) FIELD(run) FIELD(end) FIELD(evaluator_id) FIELD(run_id)
                        FIELD(end_id);
    }
    void common(Fields& f, MatchObject& v) {
        f FIELD(allegiance) FIELD(script_id) FIELD(controller) FIELD(owner) FIELD(effect_target)
            FIELD(named_references) FIELD(last_damage_source) FIELD(credited_attacker) FIELD(kind_flags)
                FIELD(state_flags) FIELD(object_flags) FIELD(common_status) FIELD(phase) FIELD(countdown)
                    FIELD(seen_by) FIELD(hidden_from) FIELD(scan_side) FIELD(timer) FIELD(watchers)
                        FIELD(watch_mask) FIELD(stack);
        auto handler = v.handler_;
        f("handler", handler);
        if (loading)
            match.assign(v, handler);
    }

    // --- Creatures ------------------------------------------------------------------------------------
    void fields(Fields& f, CreatureActor::DoctorCircle& v) {
        f FIELD(center) FIELD(minimum) FIELD(maximum) FIELD(angle) FIELD(current_angle) FIELD(distance_squared)
            FIELD(arrived) FIELD(active);
    }
    void fields(Fields& f, WizardProgression& v) {
        f FIELD(stats) FIELD(gods) FIELD(level) FIELD(experience) FIELD(maximum_mana) FIELD(auxiliary)
            FIELD(credit_count_80) FIELD(credit_count_20) FIELD(learned);
    }
    void fields(Fields& f, CreatureActor::WizardProfile& v) {
        f FIELD(level) FIELD(god);
    }
    void fields(Fields& f, CreatureStats& v) {
        f FIELD(current) FIELD(base) FIELD(target) FIELD(changed);
    }
    void fields(Fields& f, CreatureRegeneration& v) {
        f FIELD(fraction);
    }
    void fields(Fields& f, CreatureSpellBook::Entry& v) {
        f FIELD(id) FIELD(priority) FIELD(flags) FIELD(parameter) FIELD(index) FIELD(remaining) FIELD(duration);
    }
    void fields(Fields& f, CreatureSpellBook& v) {
        f FIELD(entries);
    }
    void fields(Fields& f, CreatureOrders::Formation& v) {
        f FIELD(offset) FIELD(yaw);
    }
    void fields(Fields& f, CreatureOrders::Value& v) {
        f FIELD(kind) FIELD(target) FIELD(point) FIELD(yaw) FIELD(formation) FIELD(flags);
    }
    void fields(Fields& f, CreatureOrders::Node& v) {
        f FIELD(value) FIELD(previous) FIELD(next) FIELD(active);
    }
    void fields(Fields& f, CreatureOrders& v) {
        f FIELD(mode) FIELD(nodes_) FIELD(active_) FIELD(free_) FIELD(formation_);
    }
    void fields(Fields& f, Navigation::Waypoint& v) {
        f FIELD(position) FIELD(cell) FIELD(clearance) FIELD(maximum_cost);
    }
    void fields(Fields& f, NavigationPath& v) {
        auto* navigation = match.navigation;
        if (!navigation)
            return;
        bool bound = v.owner_ != nullptr;
        std::vector<Navigation::Waypoint> route;
        if (!loading && bound)
            route = navigation->waypoints(v);
        f FIELD(target) FIELD(unused) FIELD(avoidance) FIELD(elapsed)("bound", bound)("route", route);
        if (!loading || !bound)
            return;
        v.owner_ = navigation;
        for (auto point = route.rbegin(); point != route.rend(); ++point) {
            const int at = navigation->free_route_;
            if (at == -1)
                throw Error("Saved routes exceed the waypoint pool");
            navigation->free_route_ = navigation->routes_[at].next;
            navigation->routes_[at] = {v.head_, *point};
            v.head_ = at;
        }
    }
    void fields(Fields& f, CreatureActor::PeasantBehaviour& v) {
        f FIELD(mode) FIELD(leader) FIELD(evaluate_ticks) FIELD(voice_ticks) FIELD(shelter)
            FIELD(shelter_distance);
    }
    void fields(Fields& f, CreatureActor::BookSlot& v) {
        f FIELD(book) FIELD(entry);
    }
    void fields(Fields& f, CreatureActor::Casting& v) {
        f FIELD(requested) FIELD(active) FIELD(definition) FIELD(data) FIELD(point) FIELD(remaining) FIELD(total)
            FIELD(cost) FIELD(mana_fraction) FIELD(requirements) FIELD(error) FIELD(accepted);
    }
    void fields(Fields& f, CreatureActor::OrderRequest& v) {
        f FIELD(detach_controller) FIELD(schedule) FIELD(countdown);
    }
    void fields(Fields& f, CreatureActor::BoneScale& v) {
        f FIELD(current) FIELD(target) FIELD(requests) FIELD(active);
    }
    void fields(Fields& f, SaxsBounds& v) {
        f FIELD(visual) FIELD(collision) FIELD(collidable);
    }
    void fields(Fields& f, CreatureFsm::Location& v) {
        f FIELD(group) FIELD(state);
    }
    void creature(Fields& f, CreatureActor& v) {
        f FIELD(friendly_exception_mask) FIELD(ritual_building) FIELD(home_altar) FIELD(computer_wizard)
            FIELD(doctor_altar) FIELD(doctor_action) FIELD(doctor_spirit_ticks) FIELD(doctor_beam_ready)
                FIELD(doctor_permission) FIELD(blood_host) FIELD(permanent_burns) FIELD(temporary_burns)
                    FIELD(burn_ticks) FIELD(flame_host) FIELD(doctor_circle) FIELD(progression)
                        FIELD(initial_wizard_profile) FIELD(credit_count_80) FIELD(credit_count_20);
        identity(f, "spatial_side", v.spatial_side);
        f FIELD(spatial_owner) FIELD(spatial_special) FIELD(model_flags) FIELD(texture_override) FIELD(grayscale)
            FIELD(stats) FIELD(regeneration) FIELD(spells) FIELD(orders) FIELD(path) FIELD(approach_blocker)
                FIELD(approach_result) FIELD(follow_settled) FIELD(attack_capabilities) FIELD(peasant)
                    FIELD(view_yaw) FIELD(view_pitch) FIELD(strafe_mode) FIELD(strafe_turn) FIELD(strafe_visual_yaw)
                        FIELD(danger) FIELD(courage) FIELD(ground_cost) FIELD(concealment) FIELD(order_requests)
                            FIELD(wizard_spells) FIELD(mana) FIELD(maximum_mana) FIELD(casting)
                                FIELD(initial_run_spell) FIELD(side_mode) FIELD(status_flags)
                                    FIELD(knockdown_cooldown) FIELD(animation_multiplier) FIELD(motion)
                                        FIELD(controls) FIELD(previous_turn) FIELD(model_bounds)
                                            FIELD(damage_multiplier) FIELD(network_identity)
                                                FIELD(replication_flags) FIELD(friendly_damage_scale)
                                                    FIELD(gore_level) FIELD(force_gibs) FIELD(accumulated_damage)
                                                        FIELD(damage_clock) FIELD(soul_count)
                                                            FIELD(ritual_abort_target) FIELD(ritual_abort_owner)
                                                                FIELD(ritual_abort_owner_enabled);
        f FIELD(fade) FIELD(fade_target) FIELD(fade_step) FIELD(attack_seconds) FIELD(requested_animation)
            FIELD(bone_scales_) FIELD(accumulated_source_) FIELD(clip_) FIELD(frame_) FIELD(rate_)
                FIELD(pose_revision_) FIELD(posed_clip_) FIELD(posed_frame_) FIELD(bounds_) FIELD(camera_offset_)
                    FIELD(bounds_orientation_) FIELD(bounds_dirty_)("fsm", v.fsm_->current_);
        bool posed = v.pose_.has_value(), changed = v.pose_changed_;
        f("posed", posed)("pose_changed_", changed);
        if (!loading)
            return;
        if (v.fsm_->current_)
            (void)v.resources_->fsm.at(*v.fsm_->current_); // Throws outside the installed definition.
        if (posed && v.body_ && v.posed_clip_) { // The pose is a function of its clip, frame and bone scales.
            v.pose_ = saxs_pose(v.body_->model, v.posed_clip_->animation, static_cast<float>(v.posed_frame_));
            v.copy_bone_scales();
        }
        v.pose_changed_ = changed;
    }

    // --- Buildings and souls --------------------------------------------------------------------------
    void fields(Fields& f, BuildingActor::Ritual& v) {
        f FIELD(victim) FIELD(wizard) FIELD(action) FIELD(remaining) FIELD(fraction) FIELD(initial_health)
            FIELD(damage_rate) FIELD(mana_rate) FIELD(fixed_rate);
    }
    void building(Fields& f, BuildingActor& v) {
        f FIELD(guards) FIELD(ritual) FIELD(definition_id) FIELD(model_scale) FIELD(motion);
        identity(f, "side", v.side);
        f FIELD(primary) FIELD(reserved) FIELD(reveal) FIELD(building_flags) FIELD(health) FIELD(maximum_health)
            FIELD(threshold) FIELD(complement_threshold) FIELD(network_identity) FIELD(accumulated_damage)
                FIELD(damage_clock) FIELD(regeneration_fraction) FIELD(regeneration_rate) FIELD(mana_rate)
                    FIELD(mana_clock) FIELD(proximity_clock) FIELD(health_dirty) FIELD(completed) FIELD(stage_)
                        FIELD(damage_source_) FIELD(model_orientation_) FIELD(bounds_scale_) FIELD(model_dirty_);
        // The part's model by state, resolved after the scene's building parts exist; -1 has none.
        int model = -1;
        if (!loading && v.model_)
            for (int state = 2; state >= 0; --state)
                if (v.models_[static_cast<unsigned>(state)] == v.model_)
                    model = state;
        f("model", model); // Its sound loop restarts by itself on the next tick.
        if (loading) {
            building_models[&v] = model;
            v.match_ = &match;
        }
    }
    std::unordered_map<const BuildingActor*, int> building_models;
    void fields(Fields& f, SoulState& v) {
        f FIELD(phase_x) FIELD(phase_y) FIELD(frame) FIELD(growth) FIELD(alignment) FIELD(scale)
            FIELD(atlas_offset) FIELD(positioned);
    }
    void soul(Fields& f, SoulActor& v) {
        f FIELD(motion) FIELD(visual) FIELD(count) FIELD(network_identity) FIELD(soul_flags)
            FIELD(eligible_sides) FIELD(anchor) FIELD(collector) FIELD(destination) FIELD(collected_from)
                FIELD(frames) FIELD(lift) FIELD(accounted);
    }

    // --- Spells ---------------------------------------------------------------------------------------
    void fields(Fields& f, SpellActor::Shockwave& v) {
        f FIELD(texture) FIELD(material) FIELD(color) FIELD(progress) FIELD(radius) FIELD(end_radius)
            FIELD(start_alpha) FIELD(end_alpha) FIELD(frame) FIELD(frames) FIELD(axes);
    }
    void fields(Fields& f, SpellActor::BuildingPortal& v) {
        f FIELD(enabled) FIELD(texture) FIELD(radius) FIELD(opacity) FIELD(spin) FIELD(phase) FIELD(speed);
    }
    void fields(Fields& f, SpellActor::Portal& v) {
        f FIELD(enabled) FIELD(sparks) FIELD(parameters) FIELD(phase_a) FIELD(phase_b) FIELD(opacity);
    }
    void fields(Fields& f, LightningPrimitive::Point& v) {
        f FIELD(position) FIELD(width) FIELD(connected) FIELD(alpha);
    }
    void fields(Fields& f, LightningPrimitive& v) {
        f FIELD(initialized_) FIELD(phase_) FIELD(curves_) FIELD(points_);
    }
    void fields(Fields& f, StreamerPrimitive& v) {
        f FIELD(lifetime_) FIELD(last_tick_) FIELD(width_) FIELD(frame_fraction_) FIELD(frame_)
            FIELD(previous_active_) FIELD(previous_) FIELD(points_) FIELD(stamps_);
    }
    void fields(Fields& f, SpellActor::Beam& v) {
        f FIELD(enabled) FIELD(texture) FIELD(material) FIELD(frame) FIELD(hold) FIELD(deviation) FIELD(strands)
            FIELD(primitive);
    }
    void fields(Fields& f, SpellActor::Crossline& v) {
        f FIELD(enabled) FIELD(continuous) FIELD(muzzle) FIELD(texture) FIELD(material) FIELD(frame) FIELD(points);
    }
    void fields(Fields& f, SpellActor::CurvedSurface::Tentacle& v) {
        f FIELD(curve) FIELD(radii);
    }
    void fields(Fields& f, SpellActor::CurvedSurface::Vine& v) {
        f FIELD(curve) FIELD(radius) FIELD(progress) FIELD(speed) FIELD(root) FIELD(tip) FIELD(sway)
            FIELD(sway_velocity);
    }
    void fields(Fields& f, SpellActor::CurvedSurface::Ray& v) {
        f FIELD(phase) FIELD(speed) FIELD(base) FIELD(axis);
    }
    void fields(Fields& f, SpellActor::CurvedSurface& v) {
        f FIELD(kind) FIELD(tentacles) FIELD(vines_data) FIELD(rays_data) FIELD(parameters) FIELD(phases)
            FIELD(textures) FIELD(opacity) FIELD(frame) FIELD(material) FIELD(color);
    }
    void fields(Fields& f, SpellActor::Sprite& v) {
        f FIELD(enabled) FIELD(texture) FIELD(material) FIELD(color) FIELD(size) FIELD(frame) FIELD(flag)
            FIELD(phase_x) FIELD(phase_y);
    }
    void fields(Fields& f, SpellActor::AbilityFlight& v) {
        f FIELD(draw_back) FIELD(length) FIELD(origin) FIELD(destination) FIELD(clock);
    }
    void fields(Fields& f, SpellActor::BoneAttachment& v) {
        f FIELD(bone) FIELD(offset) FIELD(bound);
    }
    void fields(Fields& f, SpellActor::LandBlock::Point& v) {
        f FIELD(position) FIELD(color);
    }
    void fields(Fields& f, SpellActor::LandBlock::Face& v) {
        f FIELD(quadrant) FIELD(points) FIELD(uvs);
    }
    void fields(Fields& f, SpellActor::LandBlock& v) {
        f FIELD(points) FIELD(cells) FIELD(faces) FIELD(walls);
    }
    void fields(Fields& f, Terrain::Displacement& v) {
        f FIELD(x) FIELD(y) FIELD(size) FIELD(samples) FIELD(applied);
    }
    void fields(Fields& f, SpellActor::AltarRing& v) {
        f FIELD(enabled) FIELD(texture) FIELD(frame) FIELD(radius) FIELD(height) FIELD(end_radius) FIELD(second)
            FIELD(inner);
    }
    void fields(Fields& f, SpellActor::AltarCloud& v) {
        f FIELD(enabled) FIELD(texture) FIELD(material) FIELD(opacity) FIELD(frame) FIELD(phase) FIELD(radii)
            FIELD(noise_scale) FIELD(lightning_ticks) FIELD(noise);
    }
    void fields(Fields& f, SpellActor::InertBolt& v) {
        f FIELD(deviation) FIELD(width) FIELD(rate) FIELD(hold) FIELD(strands) FIELD(flags);
    }
    void fields(Fields& f, SpellActor::AltarStreamer& v) {
        f FIELD(enabled) FIELD(texture) FIELD(material) FIELD(phase) FIELD(ticks) FIELD(controls)
            FIELD(primitive);
    }
    void fields(Fields& f, SpellActor::GenericProjectile& v) {
        f FIELD(type) FIELD(movement) FIELD(hit) FIELD(collision_radius) FIELD(spiral_radius) FIELD(spiral_max)
            FIELD(angle) FIELD(angle_step) FIELD(mana_rate) FIELD(initialized) FIELD(particle_position);
    }
    void fields(Fields& f, SpellActor::Poison& v) {
        f FIELD(resistance_delta) FIELD(accuracy_delta) FIELD(damage_rate) FIELD(damage_type) FIELD(scan_clock)
            FIELD(regeneration) FIELD(spread_limit);
    }
    void fields(Fields& f, SpellActor::Sacrifice& v) {
        f FIELD(altar) FIELD(action) FIELD(doctors) FIELD(victim_origin) FIELD(flags) FIELD(lift_angle)
            FIELD(angular_speed) FIELD(alpha) FIELD(outcome);
    }
    void fields(Fields& f, SpellActor::Ruin& v) {
        f FIELD(tower) FIELD(progress) FIELD(scale);
    }
    void fields(Fields& f, SpellActor::Structure& v) {
        f FIELD(definition) FIELD(progress) FIELD(time) FIELD(parameter) FIELD(building) FIELD(configured)
            FIELD(god);
    }
    void fields(Fields& f, SpellActor::Relay& v) {
        f FIELD(ticks) FIELD(supply) FIELD(beam) FIELD(shown) FIELD(time) FIELD(color) FIELD(initialized);
    }
    void fields(Fields& f, PointLight& v) {
        f FIELD(enabled) FIELD(position) FIELD(color) FIELD(intensity) FIELD(inner) FIELD(outer);
    }
    void fields(Fields& f, SpellActor::Host& v) {
        f FIELD(initialized) FIELD(time) FIELD(rate) FIELD(fade) FIELD(ticks);
    }
    void fields(Fields& f, SpellActor::Echo& v) {
        f FIELD(lag) FIELD(length) FIELD(clip) FIELD(frame) FIELD(alpha) FIELD(hidden) FIELD(revision);
    }
    void fields(Fields& f, SpellActor::Cylinder& v) {
        f FIELD(enabled) FIELD(texture) FIELD(radius) FIELD(top) FIELD(bottom) FIELD(alpha) FIELD(frame)
            FIELD(base_radius);
    }
    void fields(Fields& f, SpellActor::Speedup& v) {
        f FIELD(factor) FIELD(duration) FIELD(trail) FIELD(head);
    }
    void fields(Fields& f, ParticleSystem::Frame& v) {
        f FIELD(rotation) FIELD(position);
    }
    void fields(Fields& f, ParticleSystem& v) {
        f FIELD(flags) FIELD(cycles) FIELD(life) FIELD(size) FIELD(size_end) FIELD(color_start) FIELD(color_end)
            FIELD(velocity_min) FIELD(velocity_max) FIELD(acceleration_min) FIELD(acceleration_max)
                FIELD(previous) FIELD(current) FIELD(box_min) FIELD(box_max) FIELD(swarm_scale) FIELD(swarm_125)
                    FIELD(swarm_126) FIELD(swarm_jitter) FIELD(swarm_center) FIELD(capacity_)
                        FIELD(material_flags_) FIELD(texture_) FIELD(frames_) FIELD(time_) FIELD(rate_)
                            FIELD(run_time_) FIELD(positioned_);
        // Thousands of these: raw words. A build with another layout starts the system empty.
        using Particle = ParticleSystem::Particle;
        constexpr std::size_t words = sizeof(Particle) / 4;
        static_assert(std::is_trivially_copyable_v<Particle> && sizeof(Particle) == 24 * sizeof(float));
        std::vector<std::uint32_t> raw;
        if (!loading) {
            raw.resize(v.particles_.size() * words);
            for (std::size_t i = 0; i < v.particles_.size(); ++i)
                std::memcpy(raw.data() + i * words, &v.particles_[i], sizeof(Particle));
            f.json["particle_words"] = words;
            blob(f.json, "particles", raw);
        } else if (f.json.value("particle_words", std::size_t{}) == words) {
            raw.resize(f.json.at("particles").get_binary().size() / 4);
            blob(f.json, "particles", raw);
            v.particles_.resize(raw.size() / words);
            for (std::size_t i = 0; i < v.particles_.size(); ++i)
                std::memcpy(&v.particles_[i], raw.data() + i * words, sizeof(Particle));
        }
    }
    void spell(Fields& f, SpellActor& v, bool pooled) {
        f FIELD(effect) FIELD(motion) FIELD(stage) FIELD(remaining) FIELD(rate) FIELD(next_pulse) FIELD(linger)
            FIELD(age) FIELD(emission) FIELD(live_particles) FIELD(data) FIELD(cast_alpha) FIELD(point)
                FIELD(flight_remaining) FIELD(network_identity) FIELD(had_target) FIELD(revival_role)
                    FIELD(friendly_ignore_time) FIELD(model_scale) FIELD(model_frame) FIELD(scale_target)
                        FIELD(scale_rate) FIELD(model_id) FIELD(summon_id) FIELD(summon_god) FIELD(teleport_radius)
                            FIELD(spell_id) FIELD(impact_target);
        if (pooled) // Activation clears everything else before the object runs again.
            return;
        f FIELD(shockwave) FIELD(building_portal) FIELD(portal) FIELD(beam) FIELD(crossline) FIELD(surface)
            FIELD(sprite) FIELD(sprite_overlay) FIELD(ability) FIELD(bone_attachment) FIELD(terrain_cells)
                FIELD(land_block) FIELD(land_mound) FIELD(land_wave) FIELD(altar_ring) FIELD(altar_cloud)
                    FIELD(inert_bolt) FIELD(altar_streamer) FIELD(generic) FIELD(poison_state) FIELD(sacrifice)
                        FIELD(ruin) FIELD(structure) FIELD(relay) FIELD(light) FIELD(host) FIELD(echo)
                            FIELD(cylinder) FIELD(speedup);
        auto systems = f.json.find("particle_systems");
        if (!loading) {
            auto& list = f.json["particle_systems"] = Json::array();
            for (auto& system : v.particle_systems)
                value(list.emplace_back(), system);
        } else if (systems != f.json.end())
            for (unsigned i = 0; i < systems->size(); ++i)
                value(systems->at(i), v.particles(match, i));
        bool model = v.model_ != nullptr;
        std::string preview;
        if (!loading)
            for (const auto& shown : scene.scene_.models) {
                if (shown.spell_visual && shown.spell_visual->object == &v)
                    preview = "model";
                else if (shown.summon && shown.summon->object == &v)
                    preview = "summon";
            }
        f("model", model)("preview", preview);
        if (!loading)
            return;
        if (model) {
            const auto found = match.spell_models.find(v.model_id);
            if (found == match.spell_models.end())
                throw Error("Missing spell model:" + v.model_id.text());
            v.model_ = found->second;
        }
        if (!preview.empty())
            previews.emplace_back(&v, preview == "model");
    }
    std::vector<std::pair<SpellActor*, bool>> previews;

    // --- Objects --------------------------------------------------------------------------------------
    static bool bound(const MatchObject& object) {
        if (const auto* actor = dynamic_cast<const CreatureActor*>(&object))
            return actor->spatial_;
        if (const auto* actor = dynamic_cast<const SpellActor*>(&object))
            return actor->spatial_;
        if (const auto* actor = dynamic_cast<const BuildingActor*>(&object))
            return actor->spatial_;
        if (const auto* actor = dynamic_cast<const SoulActor*>(&object))
            return actor->spatial_;
        return false;
    }
    Json write(MatchObject& object, bool pooled) {
        Json row = {{"id", object.reference_}, {"type", object.type}, {"spatial", bound(object)}};
        Fields f{*this, row};
        common(f, object);
        if (auto* actor = dynamic_cast<CreatureActor*>(&object)) {
            row["class"] = "creature";
            row["definition"] = {actor->definition().id.value, actor->definition().kind};
            row["body"] = actor->body_ != nullptr;
            creature(f, *actor);
        } else if (auto* tower = dynamic_cast<BuildingActor*>(&object)) {
            row["class"] = "building";
            row["land"] = tower->terrain_ != nullptr;
            building(f, *tower);
        } else if (auto* soul_actor = dynamic_cast<SoulActor*>(&object)) {
            row["class"] = "soul";
            soul(f, *soul_actor);
        } else if (auto* spell_actor = dynamic_cast<SpellActor*>(&object)) {
            row["class"] = "spell";
            spell(f, *spell_actor, pooled);
        } else
            throw Error("Cannot save an unknown match object");
        return row;
    }
    // Pass 1: every object exists, by id, before any field that may refer to it is read.
    std::unique_ptr<MatchObject> make(const Json& row) {
        const auto& name = row.at("class").get_ref<const std::string&>();
        std::unique_ptr<MatchObject> object;
        if (name == "creature")
            object = std::make_unique<CreatureActor>(
                resources(FourCC{row.at("definition").at(0).get<std::uint32_t>()},
                          row.at("definition").at(1).get<std::uint32_t>())
                    .rules);
        else if (name == "building")
            object = std::make_unique<BuildingActor>();
        else if (name == "soul")
            object = std::make_unique<SoulActor>();
        else if (name == "spell")
            object = std::make_unique<SpellActor>();
        else
            throw Error("Saved match has an unknown object class: " + name);
        object->type = row.at("type").get<std::uint32_t>();
        object->reference_ = row.at("id").get<std::uint32_t>();
        if (!object->reference_ || !match.references_.emplace(object->reference_, object.get()).second)
            throw Error("Saved match repeats an object id");
        return object;
    }
    // Pass 2: fields and services.
    void read(MatchObject& object, Json& row, bool pooled) {
        Fields f{*this, row};
        const bool spatial = row.at("spatial").get<bool>();
        common(f, object);
        if (auto* actor = dynamic_cast<CreatureActor*>(&object)) {
            actor->bind_match(match);
            actor->terrain = match.terrain;
            if (row.at("body").get<bool>())
                actor->bind_body(resources(actor->definition().id, actor->definition().kind).body);
            creature(f, *actor);
            if (spatial)
                actor->bind_spatial(scene.spatial_);
            if (pooled)
                actor->match_ = nullptr;
        } else if (auto* tower = dynamic_cast<BuildingActor*>(&object)) {
            building(f, *tower);
            if (row.at("land").get<bool>())
                tower->terrain_ = match.terrain;
            if (spatial)
                tower->bind_spatial(scene.spatial_);
        } else if (auto* soul_actor = dynamic_cast<SoulActor*>(&object)) {
            soul(f, *soul_actor);
            if (spatial)
                soul_actor->bind_spatial(scene.spatial_);
        } else if (auto* spell_actor = dynamic_cast<SpellActor*>(&object)) {
            spell(f, *spell_actor, pooled);
            if (spatial)
                spell_actor->bind_world(match);
        }
    }

    // --- Match, sides and computer players ------------------------------------------------------------
    void fields(Fields& f, GameClock& v) {
        f FIELD(fraction) FIELD(total) FIELD(match);
    }
    void fields(Fields& f, LandscapeEffects::Drop& v) {
        f FIELD(point) FIELD(velocity) FIELD(threshold) FIELD(alpha) FIELD(size);
    }
    void fields(Fields& f, LandscapeEffects::Effect& v) {
        f FIELD(intensity) FIELD(target) FIELD(rate) FIELD(duration) FIELD(drops) FIELD(sound_active) FIELD(flash)
            FIELD(thunder);
    }
    void fields(Fields& f, LandscapeEffects& v) {
        f FIELD(effects) FIELD(order_);
    }
    void fields(Fields& f, Match::TerrainDent& v) {
        f FIELD(position) FIELD(radius) FIELD(depth);
    }
    void fields(Fields& f, Match::ScarRequest& v) {
        f FIELD(id) FIELD(position) FIELD(tick) FIELD(order) FIELD(width) FIELD(height);
    }
    void fields(Fields& f, Match& v) {
        f("random", v.random().state)("visual_random", v.visual_random.state)("clock", v.clock_) FIELD(running)
            FIELD(paused) FIELD(cinematic) FIELD(friendly_damage_scale) FIELD(starting_souls)
                FIELD(minimum_wizard_level) FIELD(maximum_wizard_level) FIELD(experience_scale) FIELD(mission_god)
                    FIELD(campaign_god) FIELD(local_side) FIELD(direct_control_target) FIELD(weather)
                        FIELD(terrain_dents) FIELD(terrain_revision) FIELD(scar_requests) FIELD(cloud_noise)
                            FIELD(allied_soul_pickup) FIELD(shared_vision) FIELD(projectile_friendly_fire)
                                FIELD(ambient_timer_) FIELD(land_changed_) FIELD(land_heights_changed_)
                                    FIELD(free_watchers_) FIELD(next_reference_);
    }
    void fields(Fields& f, MatchSide::Known& v) {
        f FIELD(object) FIELD(reference) FIELD(stamp);
    }
    void fields(Fields& f, FogOfWar& v) {
        blob(f.json, "cells", v.cells_);
        f FIELD(revision_);
    }
    void fields(Fields& f, MatchSide& v) {
        if (loading)
            v.bot_level = {}; // Saves from before the setting were played at the original level.
        f FIELD(bot_level);
        f FIELD(allies) FIELD(enemies) FIELD(flags) FIELD(damage_multiplier) FIELD(outcome) FIELD(objects)
            FIELD(incoming_mask) FIELD(soul_count) FIELD(summoned_creatures) FIELD(souls_harvested)
                FIELD(banishments) FIELD(manaliths_created) FIELD(shrines_created) FIELD(manaliths_destroyed)
                    FIELD(shrines_destroyed) FIELD(peak_kills) FIELD(peak_level) FIELD(known) FIELD(period)
                        FIELD(stamp) FIELD(work);
        auto& fog = f.json["fog"];
        auto& controller = f.json["controller"];
        if (loading) {
            if (!fog.is_null())
                v.fog = std::make_unique<FogOfWar>(match.terrain->width, match.terrain->height);
            if (!controller.is_null())
                v.controller = std::make_unique<SideController>(match, v);
        }
        if (v.fog)
            value(fog, *v.fog);
        if (v.controller)
            value(controller, *v.controller);
    }
    void fields(Fields& f, SideController::Strength& v) {
        f FIELD(v);
    }
    void fields(Fields& f, Agent::Summon& v) {
        f FIELD(id) FIELD(strength) FIELD(definition);
    }
    void fields(Fields& f, Agent::Scorer& v) {
        f FIELD(id) FIELD(book) FIELD(entry) FIELD(definition) FIELD(function);
    }
    void fields(Fields& f, Agent::Plan& v) {
        f FIELD(immediate) FIELD(score) FIELD(target) FIELD(point) FIELD(range) FIELD(definition);
    }
    void fields(Fields& f, Agent& v) {
        f FIELD(kind) FIELD(object) FIELD(reference) FIELD(flags) FIELD(status) FIELD(clock) FIELD(seen)
            FIELD(position) FIELD(predicted) FIELD(previous) FIELD(velocity) FIELD(strength) FIELD(power)
                FIELD(threshold) FIELD(strength_clock) FIELD(status_clock) FIELD(squad) FIELD(task) FIELD(danger)
                    FIELD(weigh_clock) FIELD(plan_clock) FIELD(react_clock) FIELD(soul_clock) FIELD(souls)
                        FIELD(rebuild) FIELD(mano) FIELD(manalith) FIELD(convert) FIELD(desecrate) FIELD(summons)
                            FIELD(scorers) FIELD(plans) FIELD(issued_plans) FIELD(cast_approach);
    }
    void fields(Fields& f, Squad& v) {
        f FIELD(mode) FIELD(category) FIELD(index) FIELD(members) FIELD(count) FIELD(status) FIELD(mean)
            FIELD(center) FIELD(previous) FIELD(velocity) FIELD(deviation) FIELD(strength) FIELD(mana)
                FIELD(maximum) FIELD(health) FIELD(health_maximum) FIELD(sources) FIELD(hoars) FIELD(souls);
    }
    void fields(Fields& f, Task& v) {
        f FIELD(score) FIELD(target) FIELD(leader) FIELD(mode) FIELD(kind) FIELD(point) FIELD(mean) FIELD(need)
            FIELD(assigned) FIELD(members) FIELD(danger);
    }
    void fields(Fields& f, SideController::Statistics& v) {
        f FIELD(mana) FIELD(maximum) FIELD(souls) FIELD(manaliths) FIELD(units) FIELD(ratio) FIELD(strength);
    }
    // Owned records: all of them are created and numbered before their fields refer to one another.
    template <class C, class T> void own(const Json& json, const char* name, C& owners, std::vector<T*>& records) {
        if (loading)
            for (std::size_t i = json.at(name).size(); i; --i)
                owners.push_back(std::make_unique<T>());
        for (const auto& owner : owners) {
            records.push_back(owner.get());
            ai_indices[owner.get()] = static_cast<unsigned>(records.size());
        }
    }
    template <class C> void contents(Json& json, C& owners) {
        if (!loading)
            json = Json::array();
        std::size_t i = 0;
        for (const auto& owner : owners)
            value(loading ? json.at(i++) : json.emplace_back(), *owner);
    }
    void fields(Fields& f, SideController& v) {
        ai_indices.clear();
        ai_agents.clear();
        ai_squads.clear();
        ai_tasks.clear();
        const auto indexed = [](const char* name, std::size_t i) { return name + std::to_string(i); };
        own(f.json, "agents", v.agents_, ai_agents);
        for (std::size_t i = 0; i < 4; ++i)
            own(f.json, indexed("squads", i).c_str(), v.squads_[i], ai_squads);
        for (std::size_t i = 0; i < 4; ++i)
            own(f.json, indexed("clusters", i).c_str(), v.clusters_[i], ai_squads);
        for (std::size_t i = 0; i < 3; ++i)
            own(f.json, indexed("planner", i).c_str(), v.planners_[i], ai_tasks);
        contents(f.json["agents"], v.agents_);
        for (std::size_t i = 0; i < 4; ++i) {
            contents(f.json[indexed("squads", i)], v.squads_[i]);
            contents(f.json[indexed("clusters", i)], v.clusters_[i]);
        }
        for (std::size_t i = 0; i < 3; ++i)
            contents(f.json[indexed("planner", i)], v.planners_[i]);
        std::array<unsigned, 6> next{};
        for (std::size_t i = 0; i < next.size(); ++i)
            next[i] = v.schedule_[i].next;
        f FIELD(flags) FIELD(dirty) FIELD(scale) FIELD(units_maximum) FIELD(fountains) FIELD(enemy_wizards)
            FIELD(knowledge) FIELD(friendly_average) FIELD(enemy_average) FIELD(clock_)
                FIELD(handled_)("schedule", next) FIELD(all_) FIELD(units_) FIELD(buildings_) FIELD(souls_)
                    FIELD(statistics_) FIELD(goal_) FIELD(goal_clock_) FIELD(enemy_might_) FIELD(retreat_until_);
        for (std::size_t i = 0; i < next.size(); ++i)
            v.schedule_[i].next = next[i];
    }

    // --- Triggers and the local player ----------------------------------------------------------------
    void fields(Fields& f, Triggers::Objective& v) {
        f FIELD(text) FIELD(flags) FIELD(caption);
    }
    void fields(Fields& f, Triggers::CameraTrack& v) {
        f FIELD(point) FIELD(start) FIELD(target) FIELD(object) FIELD(elapsed) FIELD(duration);
    }
    void fields(Fields& f, Triggers::Fade& v) {
        f FIELD(rgb) FIELD(alpha) FIELD(target) FIELD(rate);
    }
    void fields(Fields& f, Triggers::Dialogue& v) {
        f FIELD(id) FIELD(speaker) FIELD(god) FIELD(name) FIELD(text) FIELD(sample) FIELD(style) FIELD(emotion)
            FIELD(ending) FIELD(time) FIELD(caption) FIELD(remaining) FIELD(started) FIELD(phase) FIELD(visible)
                FIELD(fade_in) FIELD(fade_out) FIELD(linger) FIELD(gone_cue) FIELD(dismissed) FIELD(alpha)
                    FIELD(sample_left) FIELD(portrait);
    }
    void fields(Fields& f, Triggers::Choice& v) {
        f FIELD(id) FIELD(question) FIELD(first) FIELD(second) FIELD(sample) FIELD(variable);
    }
    void fields(Fields& f, Triggers::JournalEntry& v) {
        f FIELD(text) FIELD(sample) FIELD(title) FIELD(caption);
    }
    void fields(Fields& f, Triggers::Variable& v) { // Names and flags come from the map and the campaign.
        f FIELD(value) FIELD(sides) FIELD(displayed);
    }
    void fields(Fields& f, Triggers::Trigger& v) {
        f FIELD(pending);
        auto& instances = f.json["instances"];
        if (loading) {
            v.instances.clear();
            v.instances.resize(instances.size());
        } else
            instances = Json::array();
        std::size_t i = 0;
        for (auto& instance : v.instances) {
            auto& row = loading ? instances.at(i++) : instances.emplace_back(Json::object());
            Fields g{*this, row};
            int code = instance.code == &v.definition.condition ? 1 : instance.code ? 2 : 0;
            g("code", code);
            instance.code = code == 1 ? &v.definition.condition : code ? &v.definition.action : nullptr;
            fields(g, instance);
        }
    }
    void fields(Fields& f, Triggers::Instance& v) {
        f FIELD(side) FIELD(flags) FIELD(skirmish_sides) FIELD(pc) FIELD(wait) FIELD(locals) FIELD(dialogue)
            FIELD(choice);
    }
    void fields(Fields& f, Triggers& v) {
        f FIELD(objectives) FIELD(interface_locks) FIELD(camera_eye) FIELD(camera_aim) FIELD(camera_zoom)
            FIELD(camera_zoom_target) FIELD(camera_zoom_revision) FIELD(fade) FIELD(choices) FIELD(dialogue)
                FIELD(journal) FIELD(voices) FIELD(game_timer) FIELD(timer_visible) FIELD(sounds)
                    FIELD(close_spell_info) FIELD(unsupported_) FIELD(deferred_) FIELD(cinematic_)
                        FIELD(dialogue_serial_) FIELD(presentation_time_) FIELD(cinematic_target_)
                            FIELD(letterbox);
        in_place(f, "triggers", v.triggers_);
        in_place(f, "variables", v.variables_);
    }
    // Lists whose length the map fixes: their static parts stay as the map loaded them.
    template <class T> void in_place(Fields& f, const char* name, std::vector<T>& v) {
        auto& rows = f.json[name];
        if (!loading)
            rows = Json::array();
        else if (rows.size() != v.size())
            throw Error(std::string("Saved match differs from its map: ") + name);
        for (std::size_t i = 0; i < v.size(); ++i)
            value(loading ? rows[i] : rows.emplace_back(), v[i]);
    }
    void fields(Fields& f, PlayerControl::List::Entry& v) {
        f FIELD(object) FIELD(value);
    }
    void fields(Fields& f, PlayerControl::List& v) {
        f FIELD(entries_);
        std::erase_if(v.entries_, [](const auto& entry) { return !entry.object; });
    }
    void fields(Fields& f, PlayerControl::Marker& v) {
        f FIELD(point) FIELD(colour) FIELD(age);
    }
    void fields(Fields& f, PlayerControl& v) {
        f FIELD(selection) FIELD(groups) FIELD(stamp) FIELD(append)
            FIELD(markers) FIELD(pending) FIELD(pending_spell) FIELD(pending_mask) FIELD(pending_range)
                FIELD(spell_tab) FIELD(last_leader_) FIELD(repeats_) FIELD(box_baseline_) FIELD(selecting_box_)
                    FIELD(selection_spell_);
    }

    // --- Shared services ------------------------------------------------------------------------------
    void navigation(Fields& f, Navigation& v) {
        for (unsigned i = 0; i < v.grid_.flags.size(); ++i)
            blob(f.json, ("flags" + std::to_string(i)).c_str(), v.grid_.flags[i]);
        blob(f.json, "regions", v.grid_.regions);
        blob(f.json, "speeds", v.grid_.speeds);
        blob(f.json, "terrain_cost", v.grid_.terrain_cost);
        blob(f.json, "buffers", v.buffers_);
        f FIELD(visible_) FIELD(next_) FIELD(dirty_) FIELD(elapsed_) FIELD(static_dirty_) FIELD(generation_);
        if (loading) // The path nodes are scratch space; the heights follow the land.
            v.refresh_land(*match.terrain, false);
    }
    void spatial(Json& j) {
        auto& v = scene.spatial_;
        if (!loading) {
            j = {{"entries", Json::array()}, {"cells", Json::array()}};
            // By id: the entries are keyed by address, which differs from run to run.
            std::map<std::uint32_t, const SpatialWorld::Entry*> entries;
            for (const auto& [motion, entry] : v.entries_)
                if (const auto found = motions.find(motion); found != motions.end())
                    entries.emplace(found->second, &entry);
            for (const auto& [id, entry] : entries)
                j["entries"].push_back({id, entry->first, entry->last, entry->radius});
            for (auto& [cell, groups] : v.cells_) {
                Json row = {cell};
                value(row.emplace_back(), groups);
                j["cells"].push_back(std::move(row));
            }
        } else {
            v.cells_.clear();
            v.candidates_.clear();
            const auto entry = [&](ObjectMotion* motion) -> SpatialWorld::Entry& {
                const auto found = v.entries_.find(motion);
                if (found == v.entries_.end())
                    throw Error("Saved match places an unbound object");
                return found->second;
            };
            for (const auto& row : j.at("entries")) {
                const auto* object = match.resolve(row.at(0).get<std::uint32_t>());
                auto& at = entry(object ? const_cast<ObjectMotion*>(object->source_motion()) : nullptr);
                at.first = row.at(1).get<std::int32_t>();
                at.last = row.at(2).get<std::int32_t>();
                at.radius = row.at(3).get<float>();
            }
            for (auto& row : j.at("cells")) { // Ascending, as each entry keeps its own cell list.
                const auto cell = row.at(0).get<unsigned>();
                auto& groups = v.cells_[cell];
                value(row.at(1), groups);
                for (const auto& group : groups)
                    for (auto* motion : group)
                        entry(motion).cells.push_back(cell);
            }
        }
        Fields f{*this, j};
        f FIELD(candidates_) FIELD(cached_object_) FIELD(cached_phase_) FIELD(cached_length_)
            FIELD(query_revision_);
    }

    // --- Land -----------------------------------------------------------------------------------------
    void fields(Fields& f, TerrainMaterials::ScarSlot& v) {
        f FIELD(cell) FIELD(base) FIELD(priority) FIELD(touched);
    }
    void fields(Fields& f, SceneMatch::TileChange& v) {
        f FIELD(cell) FIELD(tile) FIELD(order);
    }
    void land(Json& j) {
        auto& terrain = const_cast<Terrain&>(*match.terrain);
        if (!loading)
            j = Json::object();
        blob<std::uint16_t>(j, "heights", terrain.heights, scene.map_heights_);
        blob<std::uint8_t>(j, "tiles", terrain.tiles, scene.map_tiles_);
        blob<std::uint8_t>(j, "live_tiles", scene.tiles_, scene.map_tiles_);
        Fields f{*this, j};
        f("minimum", terrain.minimum)("maximum", terrain.maximum);
        // Tile writes the host still has to apply; the live tiles above already hold them.
        std::vector<SceneMatch::TileChange> changes;
        if (!loading)
            changes.assign(scene.tile_changes_.begin() +
                               static_cast<std::ptrdiff_t>(host.applied_tiles ? *host.applied_tiles : 0),
                           scene.tile_changes_.end());
        f("tile_changes", changes);
        if (loading) {
            scene.tile_changes_ = std::move(changes);
            if (host.applied_tiles)
                *host.applied_tiles = 0;
        }
        if (host.materials)
            scars(j["scars"], terrain, *host.materials);
    }
    void scars(Json& j, Terrain& terrain, TerrainMaterials& v) {
        if (loading) {
            // Zero rather than empty: the view compares each cell's layer with what it last drew.
            std::ranges::fill(terrain.scar_layers, 0u);
            v.scar_slots.clear();
            v.scar_free.clear();
            v.scar_used.clear();
            if (j.is_null())
                return;
        } else
            j = Json::object();
        Fields f{*this, j};
        f FIELD(scar_slots) FIELD(scar_free) FIELD(scar_used) FIELD(scar_time);
        std::vector<std::uint8_t> texels;
        if (!loading)
            for (const auto index : v.scar_used) {
                const auto tile = scar_texels(v, index);
                texels.insert(texels.end(), tile.begin(), tile.end());
            }
        else if (const auto found = j.find("texels"); found != j.end())
            texels.resize(found->get_binary().size());
        blob(j, "texels", texels);
        if (!loading || v.scar_used.empty())
            return;
        if (terrain.scar_layers.empty())
            terrain.scar_layers.assign(terrain.tiles.size(), 0);
        const auto size = texels.size() / v.scar_used.size();
        for (std::size_t i = 0; i < v.scar_used.size(); ++i) {
            const auto index = v.scar_used[i];
            terrain.scar_layers.at(v.scar_slots.at(index).cell) = 256 + index;
            restore_scar(terrain, v, index, std::span(texels).subspan(i * size, size));
        }
    }

    // --- Scene ----------------------------------------------------------------------------------------
    // The map's own parts reappear with the map; only what they are bound to and the buildings raised since
    // are saved.
    void save_scene(Json& j) {
        auto& map = scene.scene_;
        auto spawns = Json::array(), groups = Json::array();
        for (std::size_t i = 0; i < scene.map_spawns_; ++i)
            spawns.push_back(map.spawns[i].object ? map.spawns[i].object->reference() : 0u);
        for (std::size_t i = scene.map_groups_; i < map.building_groups.size(); ++i) {
            const auto& group = map.building_groups[i];
            auto parts = Json::array();
            for (std::size_t part = 0; part < group.definition.parts.size(); ++part) {
                const auto& spawn = map.spawns.at(group.first_spawn + part);
                const auto& p = spawn.placement;
                parts.push_back({p.position.x, p.position.y, p.position.z, p.yaw, spawn.flags, spawn.side,
                                 spawn.object ? spawn.object->reference() : 0u});
            }
            groups.push_back({group.id.value, group.position.x, group.position.y, group.position.z, parts});
        }
        j = {{"spawns", spawns}, {"buildings", groups}};
    }
    void clear_scene() {
        auto& map = scene.scene_;
        scene.clear_bindings();
        while (map.spawns.size() > scene.map_spawns_) {
            scene.release_building_models(map.spawns.back());
            map.spawns.pop_back();
            --map.parts;
        }
        while (map.building_groups.size() > scene.map_groups_) {
            map.building_groups.pop_back();
            --map.buildings;
        }
        for (auto& model : map.models)
            if (model.soul)
                model.visible.assign(1, false);
    }
    void load_scene(const Json& j) {
        auto& map = scene.scene_;
        const auto& spawns = j.at("spawns");
        if (spawns.size() != scene.map_spawns_)
            throw Error("Saved match differs from its map: objects" +
                        (map.unresolved.empty() ? std::string() : " (" + map.unresolved.front() + ")"));
        for (std::size_t i = 0; i < spawns.size(); ++i)
            map.spawns[i].object = match.resolve(spawns[i].get<std::uint32_t>());
        for (const auto& saved : j.at("buildings")) {
            const FourCC id{saved.at(0).get<std::uint32_t>()};
            const auto* definition = scene.building_definition(id);
            const auto& parts = saved.at(4);
            if (!definition || definition->parts.size() != parts.size())
                throw Error("Saved match names a missing building: " + id.text());
            map.building_groups.push_back(
                {*definition,
                 map.spawns.size(),
                 {saved.at(1).get<float>(), saved.at(2).get<float>(), saved.at(3).get<float>()},
                 id});
            for (std::size_t part = 0; part < parts.size(); ++part) {
                const auto& row = parts[part];
                MapScene::Spawn spawn{MapScene::Spawn::Kind::building,
                                      SIZE_MAX,
                                      0,
                                      {{row.at(0).get<float>(), row.at(1).get<float>(), row.at(2).get<float>()},
                                       row.at(3).get<float>()},
                                      row.at(4).get<std::uint32_t>(),
                                      row.at(5).get<std::int32_t>()};
                spawn.object = match.resolve(row.at(6).get<std::uint32_t>());
                spawn.building_group = map.building_groups.size() - 1;
                spawn.building_part = static_cast<unsigned>(part);
                if (spawn.object) { // A part whose object was reused gave its models back.
                    scene.bind_building_models(spawn, *definition);
                    spawn.model = spawn.state_models[spawn.flags & 0x10000 ? 2 : 0];
                }
                map.spawns.push_back(spawn);
                ++map.parts;
            }
            ++map.buildings;
        }
        for (const auto& spawn : map.spawns)
            if (auto* actor = dynamic_cast<BuildingActor*>(spawn.object)) {
                const auto& definition = map.building_groups.at(spawn.building_group).definition;
                actor->definition_ = &definition;
                actor->part_ = &definition.parts.at(spawn.building_part);
                for (unsigned state = 0; state < 3; ++state)
                    actor->models_[state] = spawn.state_models[state] == SIZE_MAX
                                                ? nullptr
                                                : &scene.building_geometry_.at(spawn.state_models[state]);
                if (actor->building_flags & 1) // As BuildingActor::configure.
                    actor->models_[1] = actor->models_[2] = actor->models_[0];
                const auto state = building_models.at(actor);
                actor->model_ = state >= 0 ? actor->models_.at(static_cast<std::size_t>(state)) : nullptr;
            }
    }
    // Pass 3: what the view draws for each live object.
    void bind_visuals() {
        auto& map = scene.scene_;
        std::unordered_map<const MatchObject*, std::size_t> placed;
        for (const auto& spawn : map.spawns)
            if (spawn.object && spawn.kind != MapScene::Spawn::Kind::building)
                placed.emplace(spawn.object, spawn.model);
        const auto own = [&](const MatchObject& object) {
            const auto found = placed.find(&object);
            return found == placed.end() ? SIZE_MAX : found->second;
        };
        // Creatures and souls the map placed keep their own models, so claim those first.
        for (const bool map_models : {true, false})
            for (const auto& object : match.active_)
                if (const auto model = own(*object); (model != SIZE_MAX) == map_models) {
                    if (auto* actor = dynamic_cast<CreatureActor*>(object.get()); actor && actor->has_model()) {
                        if (map_models) {
                            auto& character = *map.models.at(model).character;
                            character.object = actor;
                            character.uploaded_pose = character.uploaded_remastered_pose = 0;
                        } else {
                            const auto& definition = actor->definition();
                            // Building the mesh advances a pose the match had not brought up to date yet.
                            const auto pose = actor->pose_;
                            const auto clip = actor->posed_clip_;
                            const auto frame = actor->posed_frame_;
                            const auto revision = actor->pose_revision_;
                            const auto changed = actor->pose_changed_;
                            scene.bind_character_model(
                                *actor, SceneModel::make_character(resources(definition.id, definition.kind)),
                                definition.id);
                            actor->pose_ = pose;
                            actor->posed_clip_ = clip;
                            actor->posed_frame_ = frame;
                            actor->pose_revision_ = revision;
                            actor->pose_changed_ = changed;
                        }
                    } else if (auto* soul = dynamic_cast<SoulActor*>(object.get()))
                        scene.bind_soul_visual(*soul, map_models ? std::vector<std::size_t>{model}
                                                                 : scene.soul_models(*soul, soul->count));
                }
        for (const auto& [spell, model] : previews)
            if (model && match.create_spell_model)
                match.create_spell_model(*spell);
            else if (!model && match.create_summon_preview) {
                if (spell->effect != SpellActor::Effect::speedup_echo) // Perhaps the first of its kind; echoes
                    (void)scene.prepare_creature(spell->summon_id);    // prepare their own, maybe a wizard.
                match.create_summon_preview(*spell);
            }
        scene.sync_buildings();
    }

    // --- Whole documents ------------------------------------------------------------------------------
    void learn(const CreatureActorResources& rules) {
        for (unsigned slot = 0; slot < rules.clips.size(); ++slot)
            if (rules.clips[slot])
                clips.try_emplace(rules.clips[slot].get(),
                                  Clip{rules.definition.id.value, rules.definition.kind, slot});
    }
    Json save() {
        const auto each = [&](const auto& visit) {
            for (const auto& object : match.active_)
                visit(*object);
            for (const auto& pool : match.inactive_)
                for (const auto& object : pool)
                    visit(*object);
        };
        for (const auto& [id, character] : scene.creature_resources_)
            learn(*character.rules);
        each([&](const MatchObject& object) {
            if (const auto* motion = object.source_motion())
                motions.emplace(motion, object.reference());
            if (const auto* actor = dynamic_cast<const CreatureActor*>(&object))
                learn(*actor->resources_);
        });
        Json result = {{"format", format}};
        auto& objects = result["objects"] = Json::array();
        for (const auto& object : match.active_)
            objects.push_back(write(*object, false));
        auto& pools = result["pools"] = Json::array();
        for (const auto& pool : match.inactive_) {
            auto rows = Json::array();
            for (const auto& object : pool)
                rows.push_back(write(*object, true));
            pools.push_back(std::move(rows));
        }
        auto& groups = result["groups"] = Json::array();
        for (const auto* at : match.group_heads_) {
            auto row = Json::array();
            for (; at; at = at->group_next_)
                row.push_back(at->reference());
            groups.push_back(std::move(row));
        }
        rest(result);
        save_scene(result["scene"]);
        result["spell_data"] = std::move(data_table);
        result["noise"] = std::move(noise_table);
        return result;
    }
    void rest(Json& document) {
        value(document["match"], match);
        auto& sides = document["sides"];
        if (!loading)
            sides = Json::array();
        else if (sides.size() != match.side_order.size())
            throw Error("Saved match differs from its map: sides");
        for (std::size_t i = 0; i < match.side_order.size(); ++i)
            value(loading ? sides[i] : sides.emplace_back(), *match.side_order[i]);
        spatial(document["spatial"]);
        land(document["land"]);
        if (auto& grid = document["navigation"]; scene.navigation_ && (!loading || !grid.is_null())) {
            if (!loading)
                grid = Json::object();
            Fields f{*this, grid};
            navigation(f, *scene.navigation_);
        }
        value(document["triggers"], scene.triggers_);
        if (auto& control = document["player"]; host.player && (!loading || !control.is_null()))
            value(control, *host.player);
    }
    void clear() {
        for (auto* side : match.side_order) {
            side->controller.reset();
            side->objects = {};
            side->known.clear();
            side->work.clear();
            side->fog.reset();
        }
        if (host.player) {
            host.player->selection.clear();
            for (auto& group : host.player->groups)
                group.clear();
            host.player->feedback = {};
            host.player->interface_sounds.clear();
        }
        match.direct_control_target = nullptr;
        match.ambient_cues.clear();
        match.weather_sounds.clear();
        match.shake_requests.clear();
        match.music_requests.clear();
        match.previous_poses_.clear();
        match.presented_ticks_ = 1;
        match.active_.clear();
        for (auto& pool : match.inactive_)
            pool.clear();
        match.references_.clear();
        match.group_heads_ = {};
        clear_scene();
    }
    void restore(Json document) {
        if (document.at("format").get<int>() != format)
            throw Error("Unsupported saved match format");
        load_tables(document);
        clear();
        auto &objects = document.at("objects"), &pools = document.at("pools");
        for (const auto& row : objects)
            match.active_.push_back(make(row));
        for (std::size_t i = 0; i < match.inactive_.size(); ++i)
            for (const auto& row : pools.at(i))
                match.inactive_[i].push_back(make(row));
        std::size_t index = 0;
        for (const auto& object : match.active_)
            read(*object, objects.at(index++), false);
        for (std::size_t i = 0; i < match.inactive_.size(); ++i) {
            index = 0;
            for (const auto& object : match.inactive_[i])
                read(*object, pools[i].at(index++), true);
        }
        const auto& groups = document.at("groups");
        for (unsigned group = 0; group < match.group_heads_.size(); ++group)
            for (auto row = groups.at(group).rbegin(); row != groups.at(group).rend(); ++row)
                if (auto* object = match.resolve(row->get<std::uint32_t>()))
                    match.link_group(*object, group); // At the head, so the last comes first.
        rest(document);
        load_scene(document.at("scene"));
        bind_visuals();
        if (const auto& rain = match.weather.effects[0]; rain.sound_active)
            match.weather_sounds.push_back({2, {}, FourCC::from_text("rain"), std::sqrt(rain.intensity) * .5f});
    }
};
#undef FIELD
// A field added to these classes has to be saved above, or deliberately left out: then update its size here.
#if defined(_MSC_VER) && defined(_WIN64) && defined(NDEBUG)
template <class T, std::size_t Saved> constexpr bool covered = sizeof(T) == Saved;
static_assert(covered<MatchObject, 320>);
static_assert(covered<Match, 2040>);
static_assert(covered<MatchSide, 312>);
static_assert(covered<ObjectMotion, 216>);
static_assert(covered<CreatureActor, 4456>);
static_assert(covered<CreatureOrders, 560>);
static_assert(covered<NavigationPath, 40>);
static_assert(covered<BuildingActor, 888>);
static_assert(covered<SoulActor, 736>);
static_assert(covered<SpellActor, 3272>);
static_assert(covered<ParticleSystem, 480>);
static_assert(covered<LandscapeEffects, 456>);
static_assert(covered<Triggers, 1040>); // interface_cues play within the frame and are left out.
static_assert(covered<PlayerControl, 576>);
static_assert(covered<SideController, 1160>);
static_assert(covered<SideController::Agent, 344>);
static_assert(covered<SideController::Squad, 160>);
static_assert(covered<SpatialWorld, 80>);
static_assert(covered<Navigation, 416>);
#endif

Json WorldSnapshot::save(SceneMatch& scene, const Host& host) {
    return Codec(scene, host, false).save();
}
void WorldSnapshot::restore(SceneMatch& scene, const Json& document, const Host& host) {
    Codec(scene, host, true).restore(document);
}
} // namespace sacrifice
