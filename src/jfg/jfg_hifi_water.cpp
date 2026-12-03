// Jet Force Gemini port: High Fidelity's water and the characters in it.
//
// The game marks a character standing in shallow water with a ring sprite round it and a textured trail behind it (its
// ripple data, Obj::RippleData). The character's own code says each tick whether it stands in water and how high the water
// is there; wakeUpdateRipple(obj, frames) then fades the ring, moves it and adds to the trail, and
// wakeDrawRipple(ripple, &gfx) draws both. High Fidelity's water (RT64 RasterPS jfgHifiWater) has a surface of its own,
// so while it is drawn the sprites are left out and the same moments disturb that surface instead: a wake opens behind a
// character moving through the water (higher and wider the faster it goes), a ring spreads from where it comes down into
// it (bigger and longer-lived the faster it fell, with foam), another from where it jumps out, and a faint one now and
// then while it stands still (rt64_jfg_hifi_ripple; RasterPS jfgWaterRings draws them). A ring a step, as first built,
// read as drops falling in a row, not as legs pushing through water.
// Both functions are wrapped (tools/wrapped_funcs.txt). With High Fidelity or its water off, or the Water page's
// "Characters' rings" at 0, the game's own sprites are drawn as ever.
//
// The same goes for what the game throws up from the water, as RT64 draws spray of its own over each disturbance
// (HifiSpray.hlsl): the splash object a hero leaves where it comes down fast (splashInit: made to end at once, unseen),
// the droplets started at the surface by a hero's feet or a splash (dropletAdd: droplets falling from above are left,
// they start off the surface), and the particles of a hero stepping in slowly (partUpdateTriggers with its trigger 0x40).
//
// Test switch: JFG_DEBUG_RIPPLES=1 logs every ring sent ("[ripple] step / landing / out / still").

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>

#include "jfg_fields.h"
#include "jfg_game.h"
#include "jfg_hooks.h"
#include "jfg_port.h"
#include "jfg_rt64.h"

namespace jfg {

namespace {

// A character the water knows: where it was a tick ago and whether it was in the water then.
struct Wader {
    uint32_t obj = 0;
    float x = 0.0f, y = 0.0f, z = 0.0f;
    bool in_water = false;
    float wake_x = 0.0f, wake_z = 0.0f; // where its wake's last piece was left
    float fall = 0.0f;         // how fast it came down in its last tick (units a frame)
    double last_ring = -10.0;  // seconds
    double last_change = -10.0; // when it last came into the water or left it
    double last_seen = -10.0;
};

std::array<Wader, 8> g_waders;

double seconds_now() {
    static const auto start = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// The character's entry, or the one unused longest for a character not seen in the last half second.
Wader& wader_of(uint32_t obj, double now, bool& fresh) {
    Wader* oldest = &g_waders[0];
    for (Wader& w : g_waders) {
        if (w.obj == obj && now - w.last_seen < 0.5) { fresh = false; return w; }
        if (w.last_seen < oldest->last_seen) oldest = &w;
    }
    *oldest = Wader{};
    oldest->obj = obj;
    fresh = true;
    return *oldest;
}

void send_ring(const char* what, float x, float y, float z, float strength, float dir_x = 0.0f, float dir_z = 0.0f, float speed = 0.0f) {
    static const bool log = std::getenv("JFG_DEBUG_RIPPLES") != nullptr;
    if (log && speed > 0.0f) std::fprintf(stderr, "[ripple] %s at %.0f %.0f %.0f strength %.2f going %.2f %.2f at %.0f\n", what, x, y, z, strength, dir_x, dir_z, speed);
    else if (log) std::fprintf(stderr, "[ripple] %s at %.0f %.0f %.0f strength %.2f\n", what, x, y, z, strength);
    rt64_jfg_hifi_ripple(x, y, z, strength, dir_x, dir_z, speed);
}

// The water shows rings itself: High Fidelity has drawn a scene with its water in the last third of a second, and the rings
// aren't switched off. (Game thread only.)
bool water_shows_rings() {
    static uint32_t scenes_seen = 0;
    static double seen_at = -10.0;
    const uint32_t scenes = rt64_jfg_hifi_water_scenes.load(std::memory_order_relaxed);
    const double now = seconds_now();
    if (scenes != scenes_seen) { scenes_seen = scenes; seen_at = now; }
    return now - seen_at < 0.33 && lighting_settings().hifi_water_rings.load() > 0;
}

// After the game's own update of a character's ripple: what the character did to the water this tick, which stood for
// that many of the game's frames (60 a second). Speeds are taken by those frames: the time between two ticks on the
// clock wobbles, and made the same jump a hard landing in one run and a step in the next.
void water_rings_tick(uint32_t obj, int frames) {
    if (!valid_ptr(obj)) return;
    const uint32_t ripple = Obj::RippleData::get(obj);
    if (!valid_ptr(ripple)) return;
    const double now = seconds_now();
    bool fresh = false;
    Wader& w = wader_of(obj, now, fresh);
    const float x = Obj::PosX::get(obj), y = Obj::PosY::get(obj), z = Obj::PosZ::get(obj);
    const float water_y = WaterRipple::WaterY::get(ripple);
    // In it: the game says it stands in shallow water, and its feet are under the surface (a jump takes them out).
    const bool in_water = WaterRipple::Wanted::get(ripple) != 0 && y < water_y + 1.0f;
    if (!fresh) {
        const float per_frame = 1.0f / (float)std::clamp(frames, 1, 6);
        const float dx = x - w.x, dz = z - w.z;
        const float step = std::sqrt(dx * dx + dz * dz);
        const bool settled = now - w.last_change > 0.2; // a foot hovering at the surface doesn't count as a jump every tick
        if (in_water && !w.in_water) {
            // Came into it: down from a jump or a ledge (the faster, the bigger), or on foot from the shore.
            // The tick it comes in, the bed may already have stopped it: the tick before counts too. The faster it came
            // down, the harder it hits: a hop is 1.5 or so, a jump's landing about 1.9, a drop from a ledge up to 4.
            const float fall = std::max((w.y - y) * per_frame, w.fall); // units a frame
            if (settled) send_ring((fall > 1.0f) ? "landing" : "wading in", x, water_y, z, (fall > 1.0f) ? std::clamp(1.0f + fall * 0.1f, 1.2f, 4.0f) : 0.8f);
            w.wake_x = x; w.wake_z = z;
            w.last_ring = now;
            w.last_change = now;
        }
        else if (in_water) {
            // Moving through it: a piece of its wake every few units of its path, the way it goes there and as fast.
            const float wx = x - w.wake_x, wz = z - w.wake_z;
            const float gone = std::sqrt(wx * wx + wz * wz);
            const float speed = step * per_frame * 60.0f; // units a second
            if (gone > 120.0f) { w.wake_x = x; w.wake_z = z; } // a warp
            else if (gone >= 6.0f && speed > 12.0f) {
                // Higher the faster it goes, and by its length: pieces lie further apart at a run than at a walk.
                send_ring("wake", x, water_y, z, std::clamp(speed / 220.0f, 0.25f, 1.2f) * (gone / 14.0f), wx / gone, wz / gone, speed);
                w.wake_x = x; w.wake_z = z;
                w.last_ring = now;
            }
            else if (now - w.last_ring > 1.3) {
                // Standing in it: a body never keeps water quite still.
                send_ring("still", x, water_y, z, 0.22f);
                w.last_ring = now;
            }
        }
        else if (w.in_water && y >= water_y + 1.0f) {
            // Jumped out of it: harder the faster it left.
            const float up = std::max((y - w.y) * per_frame, 0.0f); // units a frame
            if (settled) send_ring("out", x, water_y, z, std::clamp(0.5f + up * 0.08f, 0.6f, 1.6f));
            w.last_ring = now;
            w.last_change = now;
        }
    }
    w.fall = fresh ? 0.0f : (w.y - y) / (float)std::clamp(frames, 1, 6);
    w.x = x; w.y = y; w.z = z;
    w.in_water = in_water;
    w.last_seen = now;
}

} // namespace

} // namespace jfg

JFG_WRAP(wakeUpdateRipple) {
    jfg::g_rdram = rdram;
    const uint32_t obj = (uint32_t)ctx->r4;
    const int frames = (int)(int32_t)ctx->r5;
    wakeUpdateRipple_orig(rdram, ctx);
    if (jfg::water_shows_rings()) jfg::water_rings_tick(obj, frames);
}

JFG_WRAP(wakeDrawRipple) {
    jfg::g_rdram = rdram;
    if (jfg::water_shows_rings()) return; // the water shows them itself
    wakeDrawRipple_orig(rdram, ctx);
}

// splashInit(obj, entry): the splash object's set-up. With no droplets left to throw and no life left it frees itself in
// its first tick, before its own particles; invisible until then.
JFG_WRAP(splashInit) {
    jfg::g_rdram = rdram;
    const uint32_t obj = (uint32_t)ctx->r4;
    splashInit_orig(rdram, ctx);
    if (jfg::valid_ptr(obj) && jfg::water_shows_rings()) {
        jfg::Splash::Bursts::set(obj, 0);
        jfg::Splash::Life::set(obj, 0);
        jfg::Obj::Opacity::set(obj, 0);
    }
}

// dropletAdd(scale, x, y, z, waterY, vx, vy, vz): scale and x in $f12 / $f14, y and z in $a2 / $a3, the rest from
// $sp + 0x10. A droplet thrown up from the water starts at its surface: y is waterY, the same value passed twice.
JFG_WRAP(dropletAdd) {
    jfg::g_rdram = rdram;
    if ((uint32_t)ctx->r6 == jfg::rd32((uint32_t)ctx->r29 + 0x10) && jfg::water_shows_rings()) {
        ctx->r2 = 0; // none started, as when all of them are in use
        return;
    }
    dropletAdd_orig(rdram, ctx);
}

// partUpdateTriggers(obj, frames): a hero stepping slowly into water runs its trigger 0x40 alone, at the surface.
JFG_WRAP(partUpdateTriggers) {
    jfg::g_rdram = rdram;
    const uint32_t obj = (uint32_t)ctx->r4;
    if (jfg::valid_ptr(obj) && jfg::Obj::Triggers::get(obj) == 0x40 && jfg::valid_ptr(jfg::Obj::RippleData::get(obj)) && jfg::water_shows_rings()) return;
    partUpdateTriggers_orig(rdram, ctx);
}
