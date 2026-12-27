#pragma once
#include "hud.hpp"

namespace sacrifice {
// XMNU callbacks 0x409d30/0x409d90; pooled cross-menu graph 0x482770..0x482d60.
class CommandMenu {
  public:
    struct Entry {
        FourCC id, text, icon, command, argument;
        std::array<int, 4> links{-1, -1, -1, -1}; // up, down, left, right.
    };
    void load(const ResourceCatalog& catalog);
    // 0x461840; `delay` is option 'xmnu' (0x4dc018). The native buttons are 32 pixels on a 40 pixel grid at
    // every resolution, a fixed size that shrinks to nothing on modern screens. The port scales the grid like
    // the rest of the interface (hud_scale), so the menu keeps the proportions it has at 800x600.
    bool open(FourCC root, Vec2 point, int delay, float scale);
    void close();
    bool active() const { return current_ >= 0; }
    bool visible() const { return active() && remaining_ == 0; }
    Vec2 centre() const { return {static_cast<float>(x_), static_cast<float>(y_)}; }
    // 0x452560, independent of the world's paused state; `cursor` times the hovered button's name.
    void tick(int ticks, Vec2 cursor);
    int cell() const { return cell_; }
    unsigned frame() const { return static_cast<unsigned>(age_ / 2); } // The glow, one frame per drawn frame at 30 fps.
    // The button under the cursor once it has rested there for more than 30 ticks (0x406c40).
    const Entry* named() const { return hovered_ >= 0 && hover_ticks_ > 30 ? &entries_[hovered_] : nullptr; }
    // Returns 'invu' or 'visu' when a new node requests the throttled native sound.
    FourCC move(Vec2 point); // 0x482b80 / 0x482c50.
    std::optional<Entry> select(Vec2 point); // 'xmsl': closes even when outside the cross.
    std::array<const Entry*, 5> displayed() const; // center, up, down, left, right (0x482990).
    const Entry* find(FourCC id) const;

  private:
    std::vector<Entry> entries_;
    int current_{-1}, x_{}, y_{}, delay_{}, remaining_{}, sound_clock_{};
    int cell_{40}, age_{}, hovered_{-1}, hover_ticks_{};
    int index(FourCC id) const;
    int hit(Vec2 point, int& column, int& row) const;
};
} // namespace sacrifice
