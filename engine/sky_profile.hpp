#pragma once
#include "sacrifice/core.hpp"
#include <DirectXMath.h>

namespace sacrifice::renderer_shared {
// Sky draws reuse the six terrain window constants. RGB is in the same display
// space as the original LAND panoramas, before the remaster's tone mapping.
inline void sky_profile(DirectX::XMFLOAT4 (&out)[6], FourCC tileset, FourCC map) {
    struct World {
        const char* id;
        unsigned horizon, middle, zenith, shade, light;
        float scale, stretch, thickness, wisps;
    };
    static constexpr World worlds[]{
        {"prsc", 0xc3ebff, 0x619ac5, 0x467c89, 0x485d76, 0xffe6c6, 3.2f, .84f, .78f, .33f},
        {"JA_A", 0xffc756, 0xd9c4c2, 0x949ac5, 0x897a88, 0xffdfaa, 4.7f, .46f, .44f, .84f},
        {"PY_A", 0xff9836, 0xb9310d, 0x3e0912, 0x380d17, 0xff9525, 2.4f, .74f, 1.1f, .58f},
        {"char", 0xffd5af, 0x60969e, 0xaf3b41, 0x482e42, 0xff9472, 3.0f, .61f, .85f, .73f},
        {"ST_A", 0xe9e5ff, 0xbfcfef, 0x829dd9, 0x8595bb, 0xfff8ff, 4.1f, .37f, .36f, .94f},
        {"ethr", 0xb6edff, 0x5598bb, 0xbb8957, 0x485076, 0xffdc97, 2.9f, .55f, .62f, .80f},
    };
    const World* world = &worlds[0];
    for (const auto& candidate : worlds)
        if (tileset == FourCC::from_text(candidate.id))
            world = &candidate;
    if (tileset == FourCC::from_text("PYRO"))
        world = &worlds[2];

    // Stock ENVI names. Cloud threshold (higher opens the sky), relative bank
    // frequency and red/blue balance distinguish maps sharing a LAND set.
    struct Composition { const char* id; float threshold, frequency, warmth; };
    static constexpr Composition maps[]{
        {"WZ_k", .51f, 1.14f, -.04f}, // Alpine Meadow
        {"b7/)", .44f, .78f, -.06f},  // Cathedral
        {"C5,w", .55f, .96f, .02f},   // Faceoff
        {"HU1/", .49f, .90f, .04f},   // Fork In The Road
        {"=;GC", .52f, 1.20f, .09f},  // Stone's Throw
        {"R@@A", .49f, 1.00f, .03f},  // Trial
        {"ZA@A", .46f, .88f, .10f},   // Triad
        {"!8+R", .53f, 1.24f, -.07f}, // Faceoff Returns
        {".W!'", .54f, 1.00f, .02f},  // High Noon
        {"pUP@", .50f, .80f, .08f},   // Peasantville
        {"a))=", .47f, 1.08f, .05f},  // Trenches
        {"mLL ", .57f, 1.15f, -.04f}, // Exe
        {"MkkN", .49f, .94f, -.03f},  // Hamburger Hill
        {"D3[W", .52f, 1.23f, .09f},  // Kirwan
        {"6[\\S", .55f, .89f, .04f}, // Joust
        {"K]HD", .45f, .94f, .01f},   // Roads
        {"|3<-", .42f, 1.24f, .09f},  // Firefight
        {"MK%q", .48f, .76f, -.06f},  // This Island Burnt
        {"rLSL", .42f, .78f, .08f},   // Red Souls
        {",6_S", .46f, 1.16f, .06f},  // Closest Combat
        {"MWHK", .49f, .92f, -.05f},  // Peaks
        {"Q||P", .46f, .86f, .02f},   // Valley of the Dead
        {"t><+", .52f, 1.21f, -.09f}, // Gladiator
        {"'%EG", .43f, .80f, .12f},   // Devil's Tails
        {"LQGI", .50f, 1.06f, .10f},  // Genie
        {"R8#C", .44f, 1.27f, -.02f}, // Pinched
        {"{@HR", .54f, .98f, .07f},   // Star
        {"YW[R", .56f, 1.00f, .01f},  // Ferry
        {"O5))", .49f, .85f, .04f},   // Molehill
        {"2v4!", .47f, 1.12f, -.03f}, // Iron Cross
        {"cUxH", .45f, .74f, -.04f},  // Snowy Plains
        {"_QK ", .54f, 1.28f, .04f},  // Web
        {"tKuI", .50f, .95f, -.02f},  // WinterWonder
    };
    // Campaign and custom maps also get a repeatable layout, independent of load order.
    const auto seed = map.value * 2654435761u;
    Composition style{nullptr, .46f + (seed & 255) * .00035f, .84f + ((seed >> 8) & 255) * .0013f, 0};
    for (const auto& candidate : maps)
        if (map == FourCC::from_text(candidate.id)) {
            style = candidate;
            break;
        }
    const auto colour = [&](unsigned rgb, float parameter) {
        return DirectX::XMFLOAT4{(rgb >> 16) / 255.f * (1 + style.warmth), ((rgb >> 8) & 255) / 255.f,
                                 (rgb & 255) / 255.f * (1 - style.warmth), parameter};
    };
    out[0] = colour(world->horizon, style.threshold);
    out[1] = colour(world->middle, world->scale * style.frequency);
    out[2] = colour(world->zenith, world->stretch);
    out[3] = colour(world->shade, world->thickness);
    out[4] = colour(world->light, world->wisps);
    out[5] = {(seed >> 16) / 1024.f, (seed & 65535) / 1024.f, float(world - worlds), 0};
}
} // namespace sacrifice::renderer_shared
