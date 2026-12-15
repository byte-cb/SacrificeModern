#include "sacrifice/title_backdrop.hpp"
#include "remaster_tuning.hpp"
#include <algorithm>
#include <cmath>

namespace sacrifice {
namespace {
constexpr double tau = 6.28318, quarter = 1.5707963267948966;
// Tunnel extent along its axis (+77 / +85): rings are 100 / 32 apart.
constexpr double tunnel_length = 100, ring_gap = tunnel_length / 32;
std::uint32_t pack(const std::array<float, 4>& c) {
    const auto byte = [](float value) { return static_cast<std::uint32_t>(std::clamp(value, 0.f, 255.f)); };
    return byte(c[0]) | byte(c[1]) << 8 | byte(c[2]) << 16 | byte(c[3]) << 24;
}
} // namespace

TitleBackdrop::TitleBackdrop() {
    // 0x4bb710.
    for (int i = 0; i <= sides; ++i)
        ripple_[static_cast<std::size_t>(i)] = (std::sin(static_cast<double>(i) / sides * tau) + 1) * 3.14159;
    for (int i = 0; i < rings; ++i) {
        auto& ring = ring_[static_cast<std::size_t>(i)];
        ring.t = i;
        ring.y = i * ring_gap;
        ring.v = i * .125f;
    }
    begin_segment();
    // 0x40f500 event 1: each of the 17 grid columns starts a random walk down its 11 rows.
    for (std::size_t column = 0; column < 17; ++column) {
        double value = random() / 32768.0 * tau;
        for (std::size_t row = 0; row < 11; ++row) {
            value = random() / 32768.0 + value - .25;
            wave_[row * 17 + column] = value;
        }
    }
}
bool TitleBackdrop::shows_tunnel(FourCC page) {
    for (const auto* quiet : {"logo", "lprg", "opts", "igam", "loby"})
        if (page == FourCC::from_text(quiet))
            return false;
    return true;
}
unsigned TitleBackdrop::random() {
    seed_ = seed_ * 214013 + 2531011;
    return seed_ >> 16 & 0x7fff;
}
void TitleBackdrop::advance(float seconds) {
    carry_ += std::max(seconds, 0.f) * 60;
    const int ticks = static_cast<int>(carry_);
    carry_ -= static_cast<float>(ticks);
    for (int i = 0; i < std::min(ticks, 12); ++i) {
        step_tunnel();
        step_logo();
        step_sparks();
    }
}
std::array<double, 3> TitleBackdrop::curve(const Segment& segment, double t) const {
    // 0x4bc8e0; the bend heading (+173) is always reset to zero by 0x4bc6d0, so the offset is along Z.
    const double offset =
        (std::sin(3.14159 / segment.count * t + segment.phase) - std::sin(segment.phase)) * segment.amplitude;
    return {segment.x, t / (rings - 1) * tunnel_length, offset + segment.z};
}
void TitleBackdrop::begin_segment() {
    // 0x4bc0e0: a bend of 24..60 rings and amplitude 24..48 from the newest ring, alternating direction.
    Segment next;
    next.count = static_cast<int>(random() / 32768.0 * 36 + 24);
    next.amplitude = (random() / 32768.0 + 1) * 24;
    next.phase = segment_.phase == quarter ? -quarter : quarter;
    next.x = ring_.back().x;
    next.z = ring_.back().z;
    segment_ = next;
}
void TitleBackdrop::place(Ring& ring, const Ring& previous) {
    // 0x4bc250.
    const auto at = curve(segment_, segment_.t);
    ring.x = at[0];
    ring.z = at[2];
    ring.radius = radius_;
    ring.t = segment_.t;
    ring.phase = phase_;
    ring.segment = segment_;
    ring.v = previous.v + .125f;
    if (std::abs(pulse_ - rings + 1) >= 10)
        ring.brightness = std::clamp(
            static_cast<float>((static_cast<int>(random()) - 16483) * 0.0000019073486 + previous.brightness), .3f,
            .8f);
    else if (pulse_ < rings - 1)
        ring.brightness = previous.brightness - (previous.brightness - pulse_brightness_) * .5f;
    else if (pulse_ == rings - 1)
        ring.brightness = 1;
    else
        ring.brightness = (1 - previous.brightness) * .5f + previous.brightness;
    for (std::size_t i = 0; i < 3; ++i)
        ring.colour[i] = std::clamp(
            static_cast<float>((static_cast<int>(random()) - 16483) * 0.00000095367432 + previous.colour[i]), .6f,
            1.4f);
}
void TitleBackdrop::step_tunnel() {
    // 0x4bba80: the view moves 0.12 per tick; each time it passes a ring, the ring data moves one place
    // towards the viewer and a new ring is added at the far end.
    wobble_ -= .03;
    if (wobble_ < 0)
        wobble_ += tau;
    scroll_ -= .12;
    while (ring_[0].y - ring_[1].y >= scroll_) {
        scroll_ += ring_[1].y - ring_[0].y;
        for (std::size_t i = 0; i + 1 < ring_.size(); ++i) {
            const double y = ring_[i].y;
            ring_[i] = ring_[i + 1];
            ring_[i].y = y;
        }
        place(ring_.back(), ring_[ring_.size() - 2]);
        if (segment_.count < ++segment_.t)
            begin_segment();
        // 0x4bc820: ring phase and the bright pulse that travels towards the viewer.
        phase_ += .785398;
        if (phase_ >= tau)
            phase_ -= tau;
        if (pulse_ >= -10)
            --pulse_;
        else if (random() < 4096) {
            pulse_ = rings + 10;
            pulse_brightness_ = ring_.back().brightness;
        }
        // 0x4bc460: the radius drifts between 3 and 6.
        radius_accel_ = std::clamp(radius_accel_ + (static_cast<int>(random()) - 0x4000) / 16384.0 * .0005, -.005,
                                   .005);
        radius_rate_ += radius_accel_;
        if (std::abs(radius_rate_) > .05) {
            radius_rate_ = std::copysign(.05, radius_rate_);
            radius_accel_ = 0;
        }
        radius_ = std::clamp(radius_ + radius_rate_, 3.0, 6.0);
        // 0x4bc8a0.
        if (ring_[0].v >= 1)
            for (auto& ring : ring_)
                ring.v -= 1;
    }
    // 0x4bc5a0: the view rolls about the tunnel axis.
    roll_accel_ = std::clamp(roll_accel_ + (static_cast<int>(random()) - 0x4000) / 16384.0 * 0.00002396842956542969,
                             -0.003067958984375, 0.003067958984375);
    roll_rate_ += roll_accel_;
    if (std::abs(roll_rate_) > 0.0122718359375) {
        roll_rate_ = std::copysign(0.0122718359375, roll_rate_);
        roll_accel_ = 0;
    }
    roll_ += roll_rate_;
    if (roll_ >= tau)
        roll_ -= tau;
    else if (roll_ <= -tau)
        roll_ += tau;
}
void TitleBackdrop::step_logo() {
    // 0x40f500 event 3.
    wave_phase_ += .016;
    if (wave_phase_ >= tau)
        wave_phase_ -= tau;
    for (std::size_t column = 0; column < 17; ++column) {
        const double drift = random() / 32768.0 * .01 - .005;
        for (std::size_t row = 0; row < 11; ++row)
            wave_[row * 17 + column] += drift;
    }
}
TitleBackdrop::Basis TitleBackdrop::basis(float width, float height) const {
    // 0x4bbcf0: the eye follows ring 1 and looks at ring 5, both advanced by the scroll fraction, with the
    // world turned about the tunnel axis by the roll. The 45-degree half-angle is RENDERWINDOW's (0x47fb30).
    Basis view;
    view.cos_roll = std::cos(roll_);
    view.sin_roll = std::sin(roll_);
    const double fraction = scroll_ / -ring_gap;
    const auto point = [&](const Ring& ring) {
        const auto at = curve(ring.segment, ring.t + fraction);
        return turn(view, at[0], ring.y - scroll_, at[2]);
    };
    view.eye = point(ring_[1]);
    const auto target = point(ring_[5]);
    const auto normalise = [](std::array<double, 3> v) {
        const double length = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        return length > 0 ? std::array<double, 3>{v[0] / length, v[1] / length, v[2] / length} : v;
    };
    const auto cross = [](const std::array<double, 3>& a, const std::array<double, 3>& b) {
        return std::array<double, 3>{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
                                     a[0] * b[1] - a[1] * b[0]};
    };
    view.forward = normalise({target[0] - view.eye[0], target[1] - view.eye[1], target[2] - view.eye[2]});
    view.right = normalise(cross({0, 0, 1}, view.forward));
    view.up = cross(view.forward, view.right);
    const double aspect = height / width, half = 45 * std::min(1.0, .75 / aspect) * 3.14159265358979 / 180;
    view.tan_width = std::tan(half);
    view.tan_height = view.tan_width * aspect;
    return view;
}
std::array<double, 3> TitleBackdrop::turn(const Basis& view, double x, double y, double z) const {
    return {view.cos_roll * x + view.sin_roll * z, y, -view.sin_roll * x + view.cos_roll * z};
}
std::array<double, 3> TitleBackdrop::to_view(const Basis& view, const std::array<double, 3>& world) const {
    const double dx = world[0] - view.eye[0], dy = world[1] - view.eye[1], dz = world[2] - view.eye[2];
    return {dx * view.right[0] + dy * view.right[1] + dz * view.right[2],
            dx * view.up[0] + dy * view.up[1] + dz * view.up[2],
            dx * view.forward[0] + dy * view.forward[1] + dz * view.forward[2]};
}
std::vector<TitleBackdrop::ViewPoint> TitleBackdrop::view_points(const Basis& view) {
    // View-space vertices for every ring, as 0x4bc950 writes them.
    std::vector<ViewPoint> points(static_cast<std::size_t>(rings * (sides + 1)));
    for (int i = 0; i < rings; ++i) {
        const auto& ring = ring_[static_cast<std::size_t>(i)];
        const double level = std::trunc((rings - i) * ring.brightness / static_cast<double>(rings) * 255);
        const int jitter = std::max(0, 10 - std::abs(pulse_ - i));
        const std::array<float, 4> colour{static_cast<float>(std::min(level * ring.colour[0], 255.0)),
                                          static_cast<float>(std::min(level * ring.colour[1], 255.0)),
                                          static_cast<float>(std::min(level * ring.colour[2], 255.0)), 255};
        // Remastered light: the pulse (brightness .8 to 1; others stay within .3 to .8) glows, and the far
        // rings take on the haze.
        const float pulse = std::clamp((ring.brightness - .8f) / .2f, 0.f, 1.f),
                    depth = static_cast<float>(i) / (rings - 1);
        for (int side = 0; side <= sides; ++side) {
            const double angle = side * (tau / sides);
            double wobble = std::sin(ripple_[static_cast<std::size_t>(side)] + ring.phase + wobble_) * .08 *
                            ring.radius;
            wobble += (static_cast<int>(random()) - 0x4000) * 0.00006103515625 * jitter * .01;
            const double reach = ring.radius + wobble;
            auto& p = points[static_cast<std::size_t>(i * (sides + 1) + side)];
            if (side == sides) {
                const auto& first = points[static_cast<std::size_t>(i * (sides + 1))];
                p = first;
            } else {
                const auto at = to_view(view, turn(view, std::cos(angle) * reach + ring.x, ring.y,
                                                   std::sin(angle) * reach + ring.z));
                p.x = static_cast<float>(at[0]);
                p.y = static_cast<float>(at[1]);
                p.z = static_cast<float>(at[2]);
            }
            p.u = static_cast<float>(side) / sides;
            p.v = ring.v;
            p.colour = colour;
            p.gain = tuning::tunnel_brightness * (1 + tuning::tunnel_glow * pulse * pulse * (3 - 2 * pulse));
            p.haze = tuning::tunnel_haze * depth * depth;
        }
    }
    return points;
}
Mesh TitleBackdrop::tunnel(float width, float height) {
    Mesh mesh;
    if (width <= 0 || height <= 0)
        return mesh;
    const auto view = basis(width, height);
    const double tan_width = view.tan_width, tan_height = view.tan_height;
    const auto points = view_points(view);
    constexpr float near_plane = .05f;
    const auto emit = [&](const ViewPoint& p) {
        Vertex vertex;
        vertex.position = {static_cast<float>(width * .5 + p.x / p.z / tan_width * width * .5),
                           static_cast<float>(height * .5 - p.y / p.z / tan_height * height * .5), 0};
        vertex.uv = {p.u, p.v};
        vertex.color = pack(p.colour);
        mesh.indices.push_back(static_cast<std::uint32_t>(mesh.vertices.size()));
        mesh.vertices.push_back(vertex);
    };
    const auto blend = [](const ViewPoint& a, const ViewPoint& b, float t) {
        ViewPoint p;
        p.x = a.x + (b.x - a.x) * t;
        p.y = a.y + (b.y - a.y) * t;
        p.z = a.z + (b.z - a.z) * t;
        p.u = a.u + (b.u - a.u) * t;
        p.v = a.v + (b.v - a.v) * t;
        for (std::size_t i = 0; i < 4; ++i)
            p.colour[i] = a.colour[i] + (b.colour[i] - a.colour[i]) * t;
        return p;
    };
    const auto triangle = [&](ViewPoint a, ViewPoint b, ViewPoint c) {
        // Clip against the near plane, keeping the polygon's winding.
        std::array<ViewPoint, 4> out;
        std::size_t count = 0;
        const std::array<ViewPoint, 3> in{a, b, c};
        for (std::size_t i = 0; i < 3; ++i) {
            const auto& p = in[i];
            const auto& q = in[(i + 1) % 3];
            const bool p_in = p.z >= near_plane, q_in = q.z >= near_plane;
            if (p_in)
                out[count++] = p;
            if (p_in != q_in)
                out[count++] = blend(p, q, (near_plane - p.z) / (q.z - p.z));
        }
        for (std::size_t i = 2; i < count; ++i) {
            emit(out[0]);
            emit(out[i - 1]);
            emit(out[i]);
        }
    };
    // Far bands first, so nearer walls paint over them. Each band's texture rows are rebased into [0, 1].
    for (int i = rings - 2; i >= 0; --i)
        for (int side = 0; side < sides; ++side) {
            auto a = points[static_cast<std::size_t>(i * (sides + 1) + side + 1)],
                 b = points[static_cast<std::size_t>((i + 1) * (sides + 1) + side + 1)],
                 c = points[static_cast<std::size_t>(i * (sides + 1) + side)],
                 d = points[static_cast<std::size_t>((i + 1) * (sides + 1) + side)];
            const float base = std::floor(std::min(a.v, b.v) + 1e-4f);
            for (auto* p : {&a, &b, &c, &d})
                p->v -= base;
            triangle(a, b, c);
            triangle(b, d, c);
        }
    return mesh;
}
namespace {
// Catmull-Rom through p1 and p2 (t in [0, 1]).
float spline(float p0, float p1, float p2, float p3, float t) {
    return .5f * (2 * p1 + (p2 - p0) * t + (2 * p0 - 5 * p1 + 4 * p2 - p3) * t * t +
                  (3 * p1 - p0 - 3 * p2 + p3) * t * t * t);
}
} // namespace
Mesh TitleBackdrop::tunnel_view(float width, float height, std::array<float, 2>& tangents) {
    Mesh mesh;
    if (width <= 0 || height <= 0)
        return mesh;
    last_view_ = basis(width, height);
    tangents = {static_cast<float>(last_view_.tan_width), static_cast<float>(last_view_.tan_height)};
    const auto points = view_points(last_view_);
    const int across = std::clamp(tuning::tunnel_side_detail, 1, 8), along = std::clamp(tuning::tunnel_ring_detail, 1, 8);
    const int columns = sides * across + 1, rows = (rings - 1) * along + 1;
    const auto at = [&](int ring, int side) -> const ViewPoint& {
        return points[static_cast<std::size_t>(ring * (sides + 1) + side)];
    };
    // Smooth positions with Catmull-Rom splines, around each ring (closed) and then along the tunnel;
    // the texture, colour and light are interpolated linearly, as the original's corners would be.
    const auto mix = [](const ViewPoint& a, const ViewPoint& b, float t, const ViewPoint& p0, const ViewPoint& p3) {
        ViewPoint p = a;
        p.x = spline(p0.x, a.x, b.x, p3.x, t);
        p.y = spline(p0.y, a.y, b.y, p3.y, t);
        p.z = spline(p0.z, a.z, b.z, p3.z, t);
        p.u = a.u + (b.u - a.u) * t;
        p.v = a.v + (b.v - a.v) * t;
        for (std::size_t i = 0; i < 4; ++i)
            p.colour[i] = a.colour[i] + (b.colour[i] - a.colour[i]) * t;
        p.gain = a.gain + (b.gain - a.gain) * t;
        p.haze = a.haze + (b.haze - a.haze) * t;
        return p;
    };
    std::vector<ViewPoint> around(static_cast<std::size_t>(rings * columns));
    for (int ring = 0; ring < rings; ++ring) {
        for (int side = 0; side < sides; ++side)
            for (int k = 0; k < across; ++k)
                around[static_cast<std::size_t>(ring * columns + side * across + k)] =
                    mix(at(ring, side), at(ring, side + 1), static_cast<float>(k) / across,
                        at(ring, (side + sides - 1) % sides), at(ring, (side + 2) % sides));
        around[static_cast<std::size_t>(ring * columns + columns - 1)] = at(ring, sides);
    }
    const auto row_point = [&](int ring, int column) -> const ViewPoint& {
        return around[static_cast<std::size_t>(std::clamp(ring, 0, rings - 1) * columns + column)];
    };
    float lowest_v = 1e30f;
    for (const auto& p : points)
        lowest_v = std::min(lowest_v, p.v);
    const float base_v = std::floor(lowest_v);
    const auto& haze = tuning::tunnel_haze_colour;
    mesh.vertices.reserve(static_cast<std::size_t>(rows * columns));
    for (int row = 0; row < rows; ++row) {
        const int ring = std::min(row / along, rings - 2);
        const float t = static_cast<float>(row - ring * along) / along;
        for (int column = 0; column < columns; ++column) {
            const auto p = mix(row_point(ring, column), row_point(ring + 1, column), t, row_point(ring - 1, column),
                               row_point(ring + 2, column));
            Vertex vertex;
            vertex.position = {p.x, p.y, p.z};
            vertex.normal = {p.gain, p.gain, p.gain};
            vertex.uv = {p.u, p.v - base_v};
            vertex.color = pack(p.colour);
            const auto byte = [&](float c) {
                return static_cast<std::uint32_t>(std::clamp(c * p.haze * 255 + .5f, 0.f, 255.f));
            };
            vertex.texture_layer = byte(haze[0]) | byte(haze[1]) << 8 | byte(haze[2]) << 16;
            mesh.vertices.push_back(vertex);
        }
    }
    // Far rows first, so nearer walls paint over them.
    for (int row = rows - 2; row >= 0; --row)
        for (int column = 0; column + 1 < columns; ++column) {
            const auto a = static_cast<std::uint32_t>(row * columns + column), b = a + 1,
                       c = a + static_cast<std::uint32_t>(columns), d = c + 1;
            mesh.indices.insert(mesh.indices.end(), {a, c, b, b, c, d});
        }
    return mesh;
}
double TitleBackdrop::spark_random() {
    spark_seed_ = spark_seed_ * 1664525u + 1013904223u;
    return (spark_seed_ >> 8) / 16777216.0;
}
void TitleBackdrop::step_sparks() {
    const auto count = static_cast<std::size_t>(std::max(tuning::title_sparks, 0));
    if (sparks_.size() != count) {
        sparks_.resize(count);
        for (auto& spark : sparks_)
            spark.distance = -1; // Respawn below, spread over the whole length.
    }
    for (auto& spark : sparks_) {
        const bool fresh = spark.distance < 0;
        spark.distance -= spark.speed;
        if (spark.distance < .3) {
            spark.distance = fresh ? .5 + spark_random() * (tunnel_length - 10) : tunnel_length * (.75 + spark_random() * .2);
            spark.angle = spark_random() * tau;
            spark.reach = .25 + spark_random() * .6;
            spark.speed = .05 + spark_random() * .12;
        }
        spark.angle += .002;
    }
}
Mesh TitleBackdrop::sparks() const {
    // Each mote rides the tunnel's centre line at its distance from the eye (eye at ring 1), off the axis by
    // a share of the radius, and faces the viewer.
    Mesh mesh;
    const auto& view = last_view_;
    if (view.tan_width <= 0)
        return mesh;
    const double fraction = scroll_ / -ring_gap;
    for (const auto& spark : sparks_) {
        const double index = std::clamp(1 + spark.distance / ring_gap, 0.0, rings - 1.001);
        const auto lower = static_cast<std::size_t>(index);
        const double t = index - static_cast<double>(lower);
        const auto& a = ring_[lower];
        const auto& b = ring_[lower + 1];
        const auto ca = curve(a.segment, a.t + fraction), cb = curve(b.segment, b.t + fraction);
        const double radius = a.radius + (b.radius - a.radius) * t, reach = radius * spark.reach;
        const double x = ca[0] + (cb[0] - ca[0]) * t + std::cos(spark.angle) * reach,
                     y = (a.y + (b.y - a.y) * t) - scroll_,
                     z = ca[2] + (cb[2] - ca[2]) * t + std::sin(spark.angle) * reach;
        const auto at = to_view(view, turn(view, x, y, z));
        if (at[2] < .2)
            continue;
        // Fade in from the depths and out right in front of the eye.
        const double fade = std::clamp((tunnel_length * .95 - spark.distance) / 15, 0.0, 1.0) *
                            std::clamp((at[2] - .2) / 1.5, 0.0, 1.0);
        if (fade <= 0)
            continue;
        const auto first = static_cast<std::uint32_t>(mesh.vertices.size());
        const float size = tuning::spark_size, glow = static_cast<float>(tuning::spark_glow * fade);
        for (int corner = 0; corner < 4; ++corner) {
            Vertex vertex;
            const float dx = corner & 1 ? size : -size, dy = corner & 2 ? -size : size;
            vertex.position = {static_cast<float>(at[0]) + dx, static_cast<float>(at[1]) + dy, static_cast<float>(at[2])};
            vertex.normal = {glow * .75f, glow, glow};
            vertex.uv = {corner & 1 ? 1.f : 0.f, corner & 2 ? 1.f : 0.f};
            vertex.texture_layer = 0;
            mesh.vertices.push_back(vertex);
        }
        mesh.indices.insert(mesh.indices.end(), {first, first + 1, first + 2, first + 1, first + 3, first + 2});
    }
    return mesh;
}
Image TitleBackdrop::glow_image() {
    constexpr unsigned size = 64;
    Image image{size, size, std::vector<std::uint32_t>(size * size)};
    for (unsigned y = 0; y < size; ++y)
        for (unsigned x = 0; x < size; ++x) {
            const double dx = (x + .5) / size * 2 - 1, dy = (y + .5) / size * 2 - 1;
            const double r = std::min(1.0, std::sqrt(dx * dx + dy * dy));
            const double a = (1 - r) * (1 - r) * (1 - r);
            image.rgba[y * size + x] = 0x00ffffffu | static_cast<std::uint32_t>(a * 255 + .5) << 24;
        }
    return image;
}
Mesh TitleBackdrop::logo(HudRect box, int detail) const {
    // 0x40f170: TXTR:LOGO holds the left half of the logo above the right half; the grid's left eight
    // columns sample the top and the right eight the bottom, each vertex lifted by 40 x its wave. With
    // `detail` above 1 (the Remastered Look) each cell is split and the wave between grid points follows
    // Catmull-Rom splines through them.
    Mesh mesh;
    detail = std::max(detail, 1);
    const float cell_width = box.size.x / 16, cell_height = box.size.y / 10;
    const auto wave = [&](int column, int row) {
        column = std::clamp(column, 0, 16);
        row = std::clamp(row, 0, 10);
        return static_cast<float>(
            std::sin(wave_phase_ + wave_[static_cast<std::size_t>(row) * 17 + static_cast<std::size_t>(column)]) * .08);
    };
    const auto lift = [&](int column, int sub_x, int row, int sub_y) {
        if (detail == 1 || (!sub_x && !sub_y))
            return wave(column, row);
        const float tx = static_cast<float>(sub_x) / detail, ty = static_cast<float>(sub_y) / detail;
        std::array<float, 4> rows{};
        for (int k = 0; k < 4; ++k) {
            const int r = row - 1 + k;
            rows[static_cast<std::size_t>(k)] = spline(wave(column - 1, r), wave(column, r), wave(column + 1, r),
                                                       wave(column + 2, r), tx);
        }
        return spline(rows[0], rows[1], rows[2], rows[3], ty);
    };
    const float step = 1.0f / static_cast<float>(detail);
    for (int column = 0; column < 16; ++column)
        for (int sub_x = 0; sub_x < detail; ++sub_x)
            for (int row = 0; row < 10; ++row)
                for (int sub_y = 0; sub_y < detail; ++sub_y) {
                    const auto first = static_cast<std::uint32_t>(mesh.vertices.size());
                    const bool left = column < 8;
                    const float u = (static_cast<float>(left ? column : column - 8) + sub_x * step) * .125f,
                                v = (static_cast<float>(row) + sub_y * step) * .05f + (left ? 0 : .5f);
                    for (int corner = 0; corner < 4; ++corner) {
                        int x = column, sx = sub_x + (corner & 1), y = row, sy = sub_y + (corner >> 1);
                        if (sx == detail)
                            ++x, sx = 0;
                        if (sy == detail)
                            ++y, sy = 0;
                        Vertex vertex;
                        vertex.position = {box.origin.x + (static_cast<float>(x) + sx * step) * cell_width,
                                           box.origin.y + (static_cast<float>(y) + sy * step) * cell_height +
                                               lift(x, sx, y, sy) * 40,
                                           0};
                        vertex.uv = {u + (corner & 1 ? .125f * step : 0), v + (corner >> 1 ? .05f * step : 0)};
                        mesh.vertices.push_back(vertex);
                    }
                    mesh.indices.insert(mesh.indices.end(),
                                        {first, first + 1, first + 2, first + 1, first + 3, first + 2});
                }
    return mesh;
}
} // namespace sacrifice
