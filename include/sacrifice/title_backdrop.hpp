#pragma once
#include "assets.hpp"
#include "hud.hpp"
#include <array>
#include <vector>

namespace sacrifice {
// The front end's moving background and title logo (Sacrifice.exe). 0x40fb60 switches most front-end screens to
// the TXTR:tunl flight (object 0x4f3f70: init 0x4bb710, step 0x4bba80, draw 0x4bbcf0); the title FORM's `logo`
// widget is painted by 0x40f500/0x40f170 as a waving 16x10 grid of TXTR:LOGO. Both step once per 60 Hz tick.
class TitleBackdrop {
  public:
    static FourCC tunnel_texture() {
        return FourCC::from_text("tunl");
    }
    static FourCC logo_texture() {
        return FourCC::from_text("LOGO");
    }
    TitleBackdrop();
    // 0x40fb60: the splash, saving, options, in-game and lobby screens have no tunnel.
    static bool shows_tunnel(FourCC page);
    void advance(float seconds);
    // Screen-space triangles (ImGui vertex colours) over a width x height view, far rings first.
    Mesh tunnel(float width, float height);
    // `detail` splits each wave cell (1 is the original grid).
    Mesh logo(HudRect box, int detail = 1) const;

    // Remastered Look (modern addition, desktop): the same flight as view-space triangles for
    // Renderer::draw_backdrop, subdivided along both axes (remaster_tuning.hpp), with the travelling pulse
    // lit above 1 for the bloom and a haze in the depths. `tangents` receives the view's half-angle tangents.
    Mesh tunnel_view(float width, float height, std::array<float, 2>& tangents);
    // Glowing motes drifting towards the viewer, in the view of the last tunnel_view (draw additively).
    Mesh sparks() const;
    // A soft round dot for the sparks and the button glow.
    static Image glow_image();

  private:
    struct ViewPoint {
        float x, y, z, u, v;
        std::array<float, 4> colour;
        float gain{1}, haze{};
    };
    struct Basis {
        std::array<double, 3> eye, right, up, forward;
        double tan_width{}, tan_height{}, cos_roll{1}, sin_roll{};
    };
    struct Spark {
        double distance{}, angle{}, reach{}, speed{};
    };
    Basis basis(float width, float height) const;
    std::array<double, 3> turn(const Basis& view, double x, double y, double z) const;
    std::array<double, 3> to_view(const Basis& view, const std::array<double, 3>& world) const;
    // Every ring's sides in view space (the last side repeats the first with u = 1), as 0x4bc950 writes them.
    std::vector<ViewPoint> view_points(const Basis& view);
    void step_sparks();
    double spark_random();
    struct Segment {
        int count{33};
        double t{}, phase{}, amplitude{}, x{}, z{};
    };
    struct Ring {
        Segment segment;
        double radius{4}, x{}, z{}, y{}, t{}, phase{};
        float v{}, brightness{.5f};
        std::array<float, 3> colour{1, 1, 1};
    };
    static constexpr int rings = 33, sides = 60;
    unsigned random();
    void step_tunnel();
    void step_logo();
    void begin_segment();
    void place(Ring& ring, const Ring& previous);
    std::array<double, 3> curve(const Segment& segment, double t) const;
    std::uint32_t seed_{1};
    float carry_{};
    std::array<Ring, rings> ring_;
    Segment segment_;
    std::array<double, sides + 1> ripple_{};
    double scroll_{}, radius_{4}, radius_rate_{}, radius_accel_{}, roll_{}, roll_rate_{}, roll_accel_{};
    double phase_{}, wobble_{};
    int pulse_{-1};
    float pulse_brightness_{};
    std::array<double, 17 * 11> wave_{};
    double wave_phase_{};
    // Remastered sparks: their own random stream, so the original's sequence is unchanged.
    std::vector<Spark> sparks_;
    std::uint32_t spark_seed_{0x5eed};
    Basis last_view_{};
};
} // namespace sacrifice
