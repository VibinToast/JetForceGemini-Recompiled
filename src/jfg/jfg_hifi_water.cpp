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
// The view from under water is High Fidelity's too. The game's own: while the camera is under a water surface the level's
// draw (func_800127A4_133A4, for a single screen) lays bands of blue over the picture, row by row. RT64 draws that view
// itself (HifiUnder.hlsl) from the eye it draws with, the fly camera's and the in-between frames' included, but can't ask
// the level where its water is; the game can. So RT64 sends its eye, and each frame the game would have drawn its bands
// this asks its floor search for the water surface over that eye and sends back the height.
//
// And what else hits the water. The game marks every such hit with a white ring lying on the surface: a particle (its type
// 0x26, or the small one, 0x33) fired from the trigger list of whatever hit, at that thing's own position: a shot, a
// grenade or a mine going in, a fragment, a pick-up dropping in, a bubble coming up. All of them are made in one function
// (func_80060434_61034(obj, trigger, texture), the particle type at trigger + 0xA), which is wrapped: over High Fidelity's
// water the ring isn't made, and the surface is disturbed there instead. A shot's hit also fires a splash sprite (its
// trigger masks 0x140 and 0x180 are the pistol's and the machine gun's on water, and nothing else's): left out too, RT64's
// spray stands in.
//
// Test switches: JFG_DEBUG_RIPPLES=1 logs every ring sent ("[ripple] wake / landing / out / surge / still"); 2 also logs
// each tick a character in the water moves up or down fast. JFG_DEBUG_EXPLODE="secs,type,x,y,z[;...]" sets off one of
// the game's explosions (explosionStart's types: 0 a grenade's, 2 a missile's on the ground; -1 makes the splash object a
// missile leaves on water instead) at that place that many seconds after the first level frame, to see what a blast or
// a missile does over or in the water without having to fire (a scripted pad doesn't).

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "jfg_fields.h"
#include "jfg_game.h"
#include "jfg_hooks.h"
#include "jfg_port.h"
#include "jfg_rt64.h"

extern "C" void trackPolyHeight(uint8_t* rdram, recomp_context* ctx);
extern "C" void explosionStart(uint8_t* rdram, recomp_context* ctx);
extern "C" void objSetupObject(uint8_t* rdram, recomp_context* ctx);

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
    double last_surge = -10.0; // when it last threw itself up out of a swim
    bool risen = false;        // ... and hasn't come back down yet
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

// The water is High Fidelity's: it has drawn a scene with its water in the last third of a second. (Game thread only.)
bool water_is_hifi() {
    static uint32_t scenes_seen = 0;
    static double seen_at = -10.0;
    const uint32_t scenes = rt64_jfg_hifi_water_scenes.load(std::memory_order_relaxed);
    const double now = seconds_now();
    if (scenes != scenes_seen) { scenes_seen = scenes; seen_at = now; }
    return now - seen_at < 0.33;
}

// ... and shows rings itself: they aren't switched off.
bool water_shows_rings() {
    return water_is_hifi() && lighting_settings().hifi_water_rings.load() > 0;
}

// The water surface over the eye RT64 draws with, for its view from under water: the game's own floor search, asked for
// the level's water (its batch flag 0x2000), as the game asks it for its own camera.
void water_over_eye(recomp_context* ctx) {
    const recomp_context saved = *ctx;
    const uint32_t out_y = ((uint32_t)ctx->r29 - 0x40u) & ~0x7u; // inside the gap call_game leaves below $sp
    const float ex = rt64_jfg_hifi_eye[0].load(std::memory_order_relaxed), ez = rt64_jfg_hifi_eye[2].load(std::memory_order_relaxed);
    std::memcpy(&ctx->f12.u32l, &ex, sizeof(float));
    std::memcpy(&ctx->f14.u32l, &ez, sizeof(float));
    // call_game puts the integer arguments in a0..a3; trackPolyHeight's are x ($f12), z ($f14), outY (a2), mask (a3).
    const uint32_t flags = call_game(trackPolyHeight, ctx, { 0u, 0u, out_y, 0x2000u });
    const float water_y = rdf(out_y);
    *ctx = saved;
    static const bool log = std::getenv("JFG_DEBUG_RIPPLES") != nullptr;
    static float logged_y = -1e9f;
    static uint32_t logged_flags = 0xFFFFFFFFu;
    if (log && (std::fabs(water_y - logged_y) > 0.5f || flags != logged_flags)) {
        std::fprintf(stderr, "[ripple] water over the eye (%.1f %.1f %.1f): flags %08X height %.1f\n", ex, rt64_jfg_hifi_eye[1].load(std::memory_order_relaxed), ez, flags, water_y);
        logged_y = water_y;
        logged_flags = flags;
    }
    static bool logged_under = false;
    const float ey = rt64_jfg_hifi_eye[1].load(std::memory_order_relaxed);
    const bool under = (flags & 0x2000u) != 0 && ey < water_y;
    if (log && under != logged_under) {
        const uint32_t cam = ADDR_cameraActorArray + Camera::Size * (rd32(ADDR_cameraNo) & 3u);
        std::fprintf(stderr, "[ripple] the eye is %s the water: eye y %.1f, the game's camera y %.1f, water %.1f\n", under ? "under" : "over", ey, Camera::PosY::get(cam), water_y);
        logged_under = under;
    }
    if ((flags & 0x2000u) != 0) {
        rt64_jfg_hifi_under_y.store(water_y, std::memory_order_relaxed);
        rt64_jfg_hifi_under_at.store(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
    }
    else {
        rt64_jfg_hifi_under_at.store(0, std::memory_order_relaxed);
    }
}

// Something other than a character hit the water there.
void water_hit(const char* what, float x, float y, float z, float strength) {
    send_ring(what, x, y, z, strength);
}

// A splash object was made there (and put out, see splashInit): the game's mark of something big going into the water. A
// hero's own, where it comes down, is told by the hero being right there: its landing has its ring already. Anything
// else (a missile's hit, a cluster bomb's) gets one by the splash's size: without it such a hit left no mark at all.
void water_splash(float x, float y, float z, float size) {
    const double now = seconds_now();
    for (const Wader& w : g_waders) {
        if (w.obj != 0 && now - w.last_seen < 0.5 && std::fabs(w.x - x) < 30.0f && std::fabs(w.z - z) < 30.0f) return;
    }
    send_ring("splash", x, y, z, std::clamp(1.2f + size * 0.1f, 1.4f, 3.6f));
}

// JFG_DEBUG_EXPLODE (see the top of the file). Game thread, once a frame.
void debug_explode(recomp_context* ctx) {
    static const char* const spec = std::getenv("JFG_DEBUG_EXPLODE");
    if (spec == nullptr) return;
    struct Blast { float t; int type; float x, y, z; bool done; };
    static std::vector<Blast> blasts;
    static bool parsed = false;
    static const double start = seconds_now();
    if (!parsed) {
        parsed = true;
        for (const char* p = spec; *p; ) {
            Blast b{};
            if (std::sscanf(p, "%f,%d,%f,%f,%f", &b.t, &b.type, &b.x, &b.y, &b.z) == 5) blasts.push_back(b);
            const char* q = std::strchr(p, ';');
            if (q == nullptr) break;
            p = q + 1;
        }
    }
    if (rd32(ADDR_mainGameMode) != 0) return;
    const double now = seconds_now() - start;
    for (Blast& b : blasts) {
        if (b.done || now < b.t) continue;
        b.done = true;
        const recomp_context saved = *ctx;
        const auto s16 = [](float v) { return (uint32_t)(int32_t)(int16_t)std::lround(v); };
        if (b.type < 0) {
            // What a missile leaves where it hits water: no blast, a splash object of size 20 (its entry, in the gap
            // call_game leaves below $sp).
            const uint32_t entry = ((uint32_t)ctx->r29 - 0x40u) & ~0x7u;
            wr16(entry, 0xC0);
            wr8(entry + 2, 0x10);
            wr8(entry + 3, 0);
            wr16(entry + 4, (uint16_t)s16(b.x));
            wr16(entry + 6, (uint16_t)s16(b.y));
            wr16(entry + 8, (uint16_t)s16(b.z));
            wr16(entry + 0xA, 0x100);
            wrf(entry + 0xC, 20.0f);
            call_game(objSetupObject, ctx, { entry, 1u });
        }
        else {
            call_game(explosionStart, ctx, { (uint32_t)b.type, s16(b.x), s16(b.y), s16(b.z), 8u, 0u });
        }
        *ctx = saved;
        std::fprintf(stderr, "[jfg] debug explosion type %d at %.0f %.0f %.0f\n", b.type, b.x, b.y, b.z);
    }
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
    // In it: the game says it stands in shallow water or swims at the surface, and its feet are under the surface (a jump
    // takes them out). The game's word stops once the feet are 50 units under, which a swimmer's are for a moment after
    // every hop: still in it then, or each hop counted as wading in again.
    const bool in_water = y < water_y + 1.0f && (WaterRipple::Wanted::get(ripple) != 0 || (!fresh && w.in_water && water_y - y > 40.0f && water_y - y < 80.0f));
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
            // Swimming, its feet never leave the water, but its body does when it throws itself up: the water is pushed off
            // where it rose, and hit again where it comes back down. A swimmer's jump is a hop: it rises about a unit a
            // frame for a few ticks, 4 units in all (measured, level 229); floating it doesn't move up or down at all.
            // (A swimmer's feet are 45 units and more under the surface; a wader's never 20.)
            const float feet_under = water_y - y;
            const float up = (y - w.y) * per_frame; // units a frame
            static const bool trace = std::getenv("JFG_DEBUG_RIPPLES") != nullptr && std::atoi(std::getenv("JFG_DEBUG_RIPPLES")) >= 2;
            if (trace && std::fabs(up) > 0.5f) std::fprintf(stderr, "[ripple] tick: up %.2f a frame, feet %.1f under\n", up, feet_under);
            if (feet_under > 20.0f && up > 0.6f && now - w.last_surge > 0.5) {
                send_ring("surge", x, water_y, z, std::clamp(1.4f + up * 0.4f, 1.6f, 3.0f));
                w.last_surge = now;
                w.last_ring = now;
                w.risen = true;
            }
            else if (w.risen && up < -1.0f && now - w.last_surge > 0.25) {
                send_ring("falling back", x, water_y, z, std::clamp(1.0f - up * 0.12f, 1.3f, 3.0f));
                w.last_ring = now;
                w.risen = false;
            }
            else if (w.risen && now - w.last_surge > 2.0) {
                w.risen = false;
            }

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
            // Jumped out of it: the water it stood in is pushed off and pulled up after it, as hard as a landing at that
            // speed. (At a third of that the ring it left was barely there.)
            const float up = std::max((y - w.y) * per_frame, 0.0f); // units a frame
            if (settled) send_ring("out", x, water_y, z, std::clamp(1.0f + up * 0.12f, 1.4f, 3.0f));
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

// func_80060434_61034(obj, trigger, texture): makes one particle of a trigger, returns it (0: none, which its caller takes).
JFG_WRAP(func_80060434_61034) {
    jfg::g_rdram = rdram;
    const uint32_t obj = (uint32_t)ctx->r4, trigger = (uint32_t)ctx->r5;
    if (jfg::valid_ptr(obj) && jfg::valid_ptr(trigger) && jfg::water_shows_rings()) {
        const uint32_t kind = jfg::rd16(trigger + 0xA);
        const uint32_t mask = jfg::Obj::Triggers::get(obj);
        const bool shot = mask == 0x140 || mask == 0x180;
        if (kind == 0x26 || kind == 0x33) {
            // A shot's ring is small and sharp, with a spurt of drops; a bubble's or a crumb's barely there.
            jfg::water_hit((kind == 0x33) ? "small hit" : (shot ? "shot" : "hit"), jfg::Obj::PosX::get(obj), jfg::Obj::PosY::get(obj), jfg::Obj::PosZ::get(obj),
                           (kind == 0x33) ? 0.45f : (shot ? 1.35f : 1.7f));
            ctx->r2 = 0;
            return;
        }
        if (shot) {
            ctx->r2 = 0;
            return;
        }
    }
    func_80060434_61034_orig(rdram, ctx);
}

// func_800127A4_133A4(): the game's view from under water, the bands of blue. High Fidelity draws its own.
JFG_WRAP(func_800127A4_133A4) {
    jfg::g_rdram = rdram;
    jfg::debug_explode(ctx);
    if (jfg::water_is_hifi()) {
        jfg::water_over_eye(ctx);
        return;
    }
    func_800127A4_133A4_orig(rdram, ctx);
}

// realReflectPrint(dl, mtx, vtx) (overlay 137): the game's reflective floors (level 92's pool at the landing pad and the
// like) are a see-through sheet over a mirrored copy of what stands on them, drawn by this. High Fidelity takes the sheet
// for water and mirrors the scene itself, so the copy only showed through its water as a second, upside-down scene.
JFG_WRAP(realReflectPrint) {
    jfg::g_rdram = rdram;
    if (jfg::water_is_hifi()) return;
    realReflectPrint_orig(rdram, ctx);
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
    const uint32_t obj = (uint32_t)ctx->r4, entry = (uint32_t)ctx->r5;
    splashInit_orig(rdram, ctx);
    if (jfg::valid_ptr(obj) && jfg::water_shows_rings()) {
        jfg::Splash::Bursts::set(obj, 0);
        jfg::Splash::Life::set(obj, 0);
        jfg::Obj::Opacity::set(obj, 0);
        // Its size is in its entry (20 for a missile's): the water answers by it.
        const float size = jfg::valid_ptr(entry) ? jfg::rdf(entry + 0xC) : 10.0f;
        jfg::water_splash(jfg::Obj::PosX::get(obj), jfg::Obj::PosY::get(obj), jfg::Obj::PosZ::get(obj), (size > 0.5f && size < 100.0f) ? size : 10.0f);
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
