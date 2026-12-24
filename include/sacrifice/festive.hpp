#pragma once
#include "scene.hpp"
#include "scene_effects.hpp"
#include <filesystem>
#include <map>
#include <span>
#include <vector>

namespace sacrifice {
// Remastered Look (modern addition, option 'fest'): Christmas decorations on any map. Trees, presents and
// other props stand around altars, manaliths, shrines and mana fountains, and strings of lights hang on trees
// and buildings. Drawing only: everything is worked out from the scene and the running match, which are read
// and never changed, so the map, the simulation, its random numbers and saved games know nothing about it.
class FestiveDecor {
  public:
    // Reads assets/christmas/*.glb on the first call. A missing or broken model is logged and left out.
    void load();
    const std::vector<SceneModel>& models() const {
        return models_;
    }             // The props, for the renderers to upload once.
    void reset(); // Another map: forget where the props stand and the lights hang.
    // Works out where the props stand; true when that changed (first call, a manalith raised, an altar lost,
    // land edits), and the renderers should take placements() again.
    bool update(const MapScene& scene, const Match& match);
    std::span<const std::vector<Placement>> placements() const {
        return placements_;
    } // One list per models().
    // This frame's light bulbs near the camera, and a few soft glows by the nearest props.
    void append(const MapScene& scene, const Match& match, const Camera& camera,
                const EffectTextureResolver& texture_for, std::vector<ParticleBatch>& batches,
                std::vector<PointLight>& lights);

  private:
    struct Bulb {
        Vec3 position; // Model space as drawn: X right, Y up.
        std::uint32_t color{};
        float phase{};
    };
    struct Site { // Something the props gather around.
        Vec3 position;
        float radius{};
        bool building{}; // An altar, manalith or shrine; otherwise a bare mana fountain.
        bool operator==(const Site& other) const;
    };
    using String = std::vector<Bulb>;
    static String hang_lights(const ModelAsset& asset, bool tree);
    const String& string(const SceneModel& model, bool tree); // A map model's lights, worked out once.
    void arrange(const MapScene& scene, const Match& match);
    std::vector<SceneModel> models_;
    std::vector<int> kinds_; // What each of models_ is (Prop in festive.cpp).
    std::vector<std::vector<Placement>> placements_;
    std::vector<Site> sites_;
    std::map<std::pair<FourCC, bool>, String> strings_;
    std::vector<String> prop_strings_;
    std::uint64_t land_revision_{};
    bool loaded_{}, arranged_{};
};
} // namespace sacrifice
