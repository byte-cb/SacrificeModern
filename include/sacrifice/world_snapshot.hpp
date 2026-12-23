#pragma once
#include "scene_match.hpp"
#include <nlohmann/json.hpp>

namespace sacrifice {
class PlayerControl;
// State the host keeps outside the match; all of it may be absent (simulation checks).
struct SnapshotHost {
    PlayerControl* player{};
    TerrainMaterials* materials{};   // Scarred tiles, when the host applies them.
    std::size_t* applied_tiles{};    // How many tile_changes() the host has applied; reset by restore.
};
// The whole state of a running match as named fields, the way the native saves write each class's field
// table (object pointers become ids, and loading creates every object before any field is read). Loading
// takes the same time however long the match ran. Fields a save lacks keep the values of a new object, so
// adding a field does not break earlier saves; renaming or changing one's meaning needs a new `format`.
class WorldSnapshot {
  public:
    static constexpr int format = 1;
    using Host = SnapshotHost;
    static nlohmann::json save(SceneMatch& scene, const Host& host = {});
    // `scene` was just constructed from the same map, seed and slots. Everything in it is replaced. A failed
    // restore leaves the match unusable: the caller drops it.
    static void restore(SceneMatch& scene, const nlohmann::json& document, const Host& host = {});

  private:
    struct Codec;
};
} // namespace sacrifice
