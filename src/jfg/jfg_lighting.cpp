// Jet Force Gemini port: modern lighting (Recomp-Docs RENDERER_ROADMAP.md, 3a). Work in progress for 1.4.
//
// The game lights its levels on the CPU: trackUpdateLighting keeps two copies of the level's vertices (10-byte
// Vertex: s16 x, y, z; u8 r, g, b, a), resets the one it is about to draw (func_8001400C_14C0C) and adds every
// active track light to its vertex colours (trackLightAsm, once per light). Track lights are spheres with a linear
// falloff by distance and no facing; every object light (muzzle flashes, flares, glowing pickups) mirrors itself as
// one. The plan is to skip trackLightAsm and light the level per pixel in RT64 from the same list of lights.
//
// Step 1, the experiment: JFG_NO_TRACK_LIGHTS=1 makes trackLightAsm do nothing, so the levels should show their plain
// baked colours (if func_8001400C_14C0C resets them as expected) with no dynamic light. JFG_DEBUG_LIGHTS=1 logs each
// light trackLightAsm is given (position, radius, inner radius) to jfg_lighting.log, the first time it sees it.
//
// Step 2: every frame the game submits (rcpFast3d, main task), the active track lights go to RT64 with the address of
// that frame's display list (rt64_jfg_frame_lights), which puts them in the frame's workload as point lights.
// RT64_JFG_DEBUG_LIGHTS=1 logs what arrives there.
//
// Step 4: per-pixel level lighting (JFG_PIXEL_LIGHTS=1). With the lights, the port sends where the level's own vertex
// arrays are (rt64_jfg_level_vertices: every track segment's vertices, and both copies while the game double-buffers
// them for its lighting); RT64 marks the draws that load vertices from there and adds the lights to them per pixel in
// RasterPS, and trackLightAsm is skipped so the light isn't added twice. Characters and objects keep the game's own
// lighting.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <functional>
#include <mutex>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jfg_fields.h"
#include "jfg_game.h"
#include "jfg_hooks.h"
#include "jfg_port.h"

void rt64_jfg_frame_lights(uint32_t dlStart, const float* data, uint32_t count); // lib/rt64 src/hle/rt64_state.cpp
void rt64_jfg_level_vertices(const uint32_t* ranges, uint32_t count);            // lib/rt64 src/hle/rt64_rsp.cpp
void rt64_jfg_level_normals(const uint32_t* ranges, uint32_t rangeCount, const uint32_t* normals, uint32_t normalCount); // ...
void rt64_jfg_frame_points(uint32_t dlStart, const float* data, uint32_t count); // lib/rt64 src/hle/rt64_state.cpp
void rt64_jfg_lighting_params(const float* params, uint32_t count); // lib/rt64 src/render/rt64_framebuffer_renderer.cpp
void rt64_jfg_frame_objects(uint32_t dlStart, const uint32_t* ranges, uint32_t rangeCount, const uint32_t* normals,
                            uint32_t normalCount, const float* lights, uint32_t lightCount); // ...
extern std::atomic<int> rt64_jfg_pixel_lights; // lib/rt64 src/render/rt64_framebuffer_renderer.cpp
extern std::atomic<int> rt64_jfg_debug_world;  // ...
extern std::atomic<int> rt64_jfg_debug_normal; // ...
extern std::atomic<int> rt64_jfg_debug_shadow; // ...
extern std::atomic<float> rt64_jfg_facing;     // ...
extern std::atomic<int> rt64_jfg_unlit_objects; // ...
extern std::atomic<int> rt64_jfg_ray_shadows;   // ...
extern std::atomic<int> rt64_jfg_hifi;          // ...
extern std::atomic<float> rt64_jfg_hifi_exposure, rt64_jfg_hifi_auto_exposure, rt64_jfg_hifi_sky_tint, rt64_jfg_hifi_bloom, rt64_jfg_hifi_saturation, rt64_jfg_hifi_gamma;
extern std::atomic<float> rt64_jfg_hifi_lift[3], rt64_jfg_hifi_gain[3];
extern std::atomic<float> rt64_jfg_hifi_film;
extern std::atomic<float> rt64_jfg_hifi_air_glow;
extern std::atomic<float> rt64_jfg_hifi_water_dark;
extern std::atomic<float> rt64_jfg_hifi_pbr;
extern std::atomic<float> rt64_jfg_hifi_sun, rt64_jfg_hifi_sky, rt64_jfg_hifi_ambient;
extern std::atomic<int> rt64_jfg_hifi_sky_on;
extern std::atomic<int> rt64_jfg_hifi_indoor;
extern std::atomic<float> rt64_jfg_hifi_grass[9];
extern std::atomic<float> rt64_jfg_hifi_water[16];
extern std::atomic<float> rt64_jfg_hifi_fire[8];
extern std::atomic<float> rt64_jfg_hifi_fire_speed;
extern std::atomic<float> rt64_jfg_hifi_air[7];
extern std::atomic<float> rt64_jfg_hifi_horizon[3];
extern std::atomic<float> rt64_jfg_hifi_air_own[5];
extern std::atomic<float> rt64_jfg_hifi_rain[10];
extern std::atomic<float> rt64_jfg_hifi_taa[3];
extern std::atomic<float> rt64_jfg_hifi_lens[5];
void rt64_jfg_grass_set_textures(const std::vector<uint64_t>& hashes, const std::vector<uint64_t>& always_thick); // lib/rt64
void rt64_jfg_shaft_set_textures(const std::vector<uint64_t>& hashes); // lib/rt64
extern std::atomic<float> rt64_jfg_hifi_shaft_alpha;
extern std::atomic<float> rt64_jfg_hifi_sky_params[11];
extern std::atomic<float> rt64_jfg_hifi_sky_look[28]; // the sky's look (rt64_jfg_light.h skyAir to skyGlow)
extern std::atomic<float> rt64_jfg_hifi_sky_layers[100]; // the sky's layers (rt64_jfg_light.h skyLayers)
extern std::atomic<float> rt64_jfg_hifi_clouds, rt64_jfg_hifi_cloud_thickness, rt64_jfg_hifi_wind, rt64_jfg_hifi_wind_dir, rt64_jfg_hifi_cloud_shadows;
extern std::atomic<float> rt64_jfg_hifi_detail, rt64_jfg_hifi_parallax, rt64_jfg_hifi_occlusion, rt64_jfg_hifi_shine;
extern std::atomic<float> rt64_jfg_shadows;    // ...
extern std::atomic<int> rt64_jfg_shadow_lights; // ...
extern std::atomic<int> rt64_jfg_shadow_size;  // ...
extern std::atomic<float> rt64_jfg_level_ambient; // ...

namespace jfg {

// Which textures grass grows on: hifi_grass.txt in the lighting folder, one hash a line, " thick" after it for grass
// that grows thick whatever the ground's colours (the Textures tab sets them).
static std::mutex g_grass_mutex;
static std::map<uint64_t, int> g_grass_textures; // 1: by the ground's colours, 2: always thick

static std::string grass_file() {
    const char* dir = std::getenv("JFG_LIGHTING_DIR");
    return (dir != nullptr ? std::string(dir) : std::string("lighting")) + "/hifi_grass.txt";
}

static void grass_send() {
    std::vector<uint64_t> hashes, thick;
    for (const auto& [hash, mode] : g_grass_textures) {
        hashes.push_back(hash);
        if (mode == 2) thick.push_back(hash);
    }
    rt64_jfg_grass_set_textures(hashes, thick);
}

int hifi_grass_mode(uint64_t hash) {
    std::lock_guard<std::mutex> lock(g_grass_mutex);
    static bool read = false;
    if (!read) {
        read = true;
        if (FILE* f = std::fopen(grass_file().c_str(), "r")) {
            char line[64];
            while (std::fgets(line, sizeof(line), f) != nullptr) {
                const uint64_t h = std::strtoull(line, nullptr, 16);
                if (h != 0) g_grass_textures[h] = (std::strstr(line, "thick") != nullptr) ? 2 : 1;
            }
            std::fclose(f);
        }
        grass_send();
    }
    const auto found = g_grass_textures.find(hash);
    return (found != g_grass_textures.end()) ? found->second : 0;
}

void set_hifi_grass_mode(uint64_t hash, int mode) {
    hifi_grass_mode(0);
    std::lock_guard<std::mutex> lock(g_grass_mutex);
    if (mode == 0) g_grass_textures.erase(hash);
    else g_grass_textures[hash] = mode;
    if (FILE* f = std::fopen(grass_file().c_str(), "w")) {
        for (const auto& [h, m] : g_grass_textures) {
            std::fprintf(f, "%016llx%s\n", (unsigned long long)h, (m == 2) ? " thick" : "");
        }
        std::fclose(f);
    }
    grass_send();
}

// The game's painted light shafts and beams High Fidelity draws fainter (Painted light beams): hifi_beams.txt in the lighting
// folder, one texture hash a line (anything after it is a note); without the file, the list below. Read once.
static void send_shaft_textures() {
    static bool sent = false;
    if (sent) return;
    sent = true;
    const char* dir = std::getenv("JFG_LIGHTING_DIR");
    std::vector<uint64_t> hashes;
    if (FILE* f = std::fopen(((dir != nullptr ? std::string(dir) : std::string("lighting")) + "/hifi_beams.txt").c_str(), "r")) {
        char line[160];
        while (std::fgets(line, sizeof(line), f) != nullptr) {
            const uint64_t h = std::strtoull(line, nullptr, 16);
            if (h != 0) hashes.push_back(h);
        }
        std::fclose(f);
    }
    else {
        // The character select's cones and panes under the pods and round the middle column (2026-12-10), and the beam
        // strips and light curtains of the other levels (the textures the HD pack had darkened, 2026-12-07).
        hashes = { 0x9c667d48e4d40b6aULL, 0xf63876590be95082ULL, 0xbc6079f93a477007ULL, 0xcd6279b191e63ea9ULL,
            0x6885c9a8cc4713acULL, 0x646f408770eeeafcULL, 0xc98b9203c8b06f9dULL, 0x03dd02d6cc28aca4ULL, 0x90621977dd8e899cULL,
            0x4855392e2ece2c16ULL, 0x2291ac5b0b3a81d7ULL, 0x030f7ff09dbc444dULL, 0x31e75eb5baf97a8eULL, 0xbe5fb2b91d6ca66aULL,
            0xd508700aebe814e2ULL, 0xdc1a53804a222ac4ULL };
    }
    std::fprintf(stderr, "[jfg] painted light beams: %zu textures\n", hashes.size());
    rt64_jfg_shaft_set_textures(hashes);
}

void jfg_log_line(const char* file, const char* text); // jfg_diagnostics.cpp

// level light (src/track.c in the decomp, 0x80 bytes): f32 x, y, z, radius (0 = free slot), inner radius, ...
constexpr uint32_t TRACK_LIGHT_X = 0x00, TRACK_LIGHT_RADIUS = 0x0C, TRACK_LIGHT_INNER = 0x10;
// ... then a table of 32 RGB steps (s8, read unsigned), step i = colour x (i + 1) / 32 (trackLightColour): the last
// step is the light's full colour, intensity included.
constexpr uint32_t TRACK_LIGHT_FULL_COLOUR = 0x20 + 31 * 3, TRACK_LIGHT_SIZE = 0x80;
constexpr uint32_t ADDR_trackLights = 0x800A0D78;     // level light* (D_800A0D78_A1978)
constexpr uint32_t ADDR_trackLightSlots = 0x800A0D70; // s32, slots in that array (D_800A0D70_A1970)
constexpr uint32_t MAX_FRAME_LIGHTS = 64;
constexpr uint32_t MAX_REMOVERS = 16;                 // switched-off level lights taking their painted glow away
constexpr uint32_t ADDR_track = 0x800A0D60;           // Track* (src/track.c)
constexpr uint32_t TRACK_SEGMENTS = 0x04, TRACK_SEGMENT_COUNT = 0x1A; // track segment*, s16
constexpr uint32_t SEGMENT_SIZE = 0x48, SEGMENT_VERTICES = 0x00, SEGMENT_VERTEX_COUNT = 0x24; // Vertex*, s16
constexpr uint32_t VERTEX_SIZE = 10;
constexpr uint32_t ADDR_trackLightBlocks = 0x800A0D80; // light block* (D_800A0D80_A1980): both vertex copies
constexpr uint32_t MAX_SEGMENTS = 512;
// Object lights (the game's lighting code): an array of pointers with a count. object light: u8 type (+0x03; 0x40 =
// lights objects only, no track light), Vec3f pos (+0x18), f32 radius (+0x24), u8 r, g, b, intensity (+0x40..0x43),
// its track light (+0x6C, NULL for type 0x40).
constexpr uint32_t ADDR_activeLights = 0x800A1008, ADDR_activeLightCount = 0x800A1004;
constexpr uint32_t OBJ_LIGHT_TYPE = 0x03, OBJ_LIGHT_POS = 0x18, OBJ_LIGHT_RADIUS = 0x24, OBJ_LIGHT_COLOUR = 0x40;
constexpr uint32_t OBJ_LIGHT_TRACK = 0x6C;
constexpr uint32_t RDRAM_MASK = 0x007FFFFF;           // as RT64 gets the task's display list (src/renderer/renderer.cpp)

static void log_light(uint32_t light) {
    static std::unordered_set<uint32_t> seen;
    if (seen.size() >= 256 || !seen.insert(light).second) return;
    char line[160];
    std::snprintf(line, sizeof(line), "level %d light %08X at %.0f %.0f %.0f radius %.0f inner %.0f",
                  (int)(int16_t)rd16(ADDR_currentLevel), light, rdf(light + TRACK_LIGHT_X),
                  rdf(light + TRACK_LIGHT_X + 4),
                  rdf(light + TRACK_LIGHT_X + 8), rdf(light + TRACK_LIGHT_RADIUS), rdf(light + TRACK_LIGHT_INNER));
    jfg_log_line("jfg_lighting.log", line);
}

// The settings start from the test switches: JFG_PIXEL_LIGHTS (mode: 1 = the game's level lights per pixel; 2 = also
// the lights the game only uses on characters and objects, type 0x40: torches, lamps, which then light the level too,
// beyond the original game), JFG_PIXEL_LIGHTS_STRENGTH (0-1, the torches and lamps: the level already has their glow
// baked into its colours, so at full strength they light it twice), JFG_PIXEL_LIGHTS_FACING (0-100),
// JFG_NO_TRACK_LIGHTS, RT64_JFG_DEBUG_WORLD, RT64_JFG_DEBUG_NORMAL, JFG_DEBUG_LIGHTS.
LightingSettings& lighting_settings() {
    static LightingSettings settings;
    static std::once_flag once;
    std::call_once(once, [] {
        if (const char* env = std::getenv("JFG_PIXEL_LIGHTS")) settings.mode = std::clamp(std::atoi(env), 0, 2);
        if (const char* env = std::getenv("JFG_PIXEL_LIGHTS_FACING")) settings.facing = std::clamp(std::atoi(env), 0, 100);
        if (const char* env = std::getenv("JFG_PIXEL_SHADOWS")) settings.shadows = std::clamp(std::atoi(env), 0, 100);
        if (const char* env = std::getenv("JFG_SHADOW_LIGHTS")) settings.shadow_lights = std::clamp(std::atoi(env), 0, 4);
        if (const char* env = std::getenv("JFG_SHADOW_SIZE")) settings.shadow_size = std::clamp(std::atoi(env), 128, 2048);
        if (const char* env = std::getenv("JFG_LEVEL_AMBIENT")) settings.level_ambient = std::clamp(std::atoi(env), 0, 199);
        if (const char* env = std::getenv("JFG_PIXEL_LIGHTS_STRENGTH")) {
            settings.object_strength = std::clamp((int)std::lround(std::atof(env) * 100.0), 0, 200);
        }
        // On unless the switch says 0.
        auto on_unless_zero = [](const char* name, std::atomic<bool>& value) {
            if (const char* env = std::getenv(name)) value = std::atoi(env) != 0 || env[0] == 0;
        };
        on_unless_zero("JFG_NO_TRACK_LIGHTS", settings.no_game_lighting);
        on_unless_zero("JFG_NO_OBJECT_LIGHTING", settings.no_object_lighting);
        on_unless_zero("JFG_NO_GAME_SHADOWS", settings.no_game_shadows);
        on_unless_zero("JFG_CHARACTER_LIGHTING", settings.characters);
        if (const char* env = std::getenv("JFG_CHARACTER_LIGHTS")) settings.character_lights = std::clamp(std::atoi(env), 0, 100);
        settings.debug_world = std::getenv("RT64_JFG_DEBUG_WORLD") != nullptr;
        settings.debug_normal = std::getenv("RT64_JFG_DEBUG_NORMAL") != nullptr;
        settings.debug_shadow = std::getenv("RT64_JFG_DEBUG_SHADOW") != nullptr;
        // JFG_SUN="yaw,pitch,intensity" turns the directional light on; JFG_DETAIL (tenths of a unit), JFG_SHINE (%).
        if (const char* env = std::getenv("JFG_SUN")) {
            int yaw = 45, pitch = 50, intensity = 35;
            std::sscanf(env, "%d,%d,%d", &yaw, &pitch, &intensity);
            settings.sun = true;
            settings.sun_yaw = yaw;
            settings.sun_pitch = pitch;
            settings.sun_intensity = intensity;
        }
        if (const char* env = std::getenv("JFG_DETAIL")) settings.detail = std::clamp(std::atoi(env), 0, 100);
        if (const char* env = std::getenv("JFG_SHINE")) settings.shine = std::clamp(std::atoi(env), 0, 200);
        settings.log = std::getenv("JFG_DEBUG_LIGHTS") != nullptr;
    });
    return settings;
}

// --- characters and objects ---------------------------------------------------------------------------------------
// The game lights a model per vertex (lightSingleLight, lightTwoLights, lightMultiLight, called by lightObject) from
// two of its tables (read from the recompiled lightSingleLight):
//   model + 0x6C: groups of [u8 count, u8 joint], then count records; a count of 0 ends it. A record is a big-endian
//                 word: the offset of a table entry (top 16 bits), n more vertices sharing it (4 bits), the vertex
//                 index (12 bits); then the n extra indices, 12 bits each, packed from the top; 4 + (12n + 7) / 8
//                 bytes in all.
//   model + 0x68: the table: per entry a normal (s8 x, y, z, in the joint's space) and the base colour (u8 r, g, b).
// Brightness = min + (max - min) x how much the normal faces the light (one direction per joint), colour = base x
// brightness, written into the instance's vertices (modInst + 0x04, 10 bytes each, colour at +6).
// With the new character lighting, the port writes the base colour itself, sends each vertex's normal (with the
// object's slot) and the object's settings to RT64, and the game's three functions are skipped.
constexpr uint32_t MODINST_MODEL = 0x00, MODINST_VERTICES = 0x04;
constexpr uint32_t MODEL_NORMAL_TABLE = 0x68, MODEL_NORMAL_LIST = 0x6C;
// Object lighting (the game's lighting code): f32 fade (+0x00), s16 directions used (+0x0E), light setting[4] (+0x10, 0x20
// each): Vec3f direction (+0x00), u8 max (+0x15), u8 min (+0x17).
constexpr uint32_t LIGHTING_FADE = 0x00, LIGHTING_COUNT = 0x0E, LIGHTING_SETTINGS = 0x10, SETTING_SIZE = 0x20;
constexpr uint32_t SETTING_DIR = 0x00, SETTING_MAX = 0x15, SETTING_MIN = 0x17, SETTING_TABLE = 0x18;
constexpr uint32_t OBJ_LIGHT_TABLE = 0x70; // object light: its colour table
constexpr size_t MAX_OBJECTS = 254, MAX_OBJECT_VERTICES = 4096;

std::vector<uint32_t> g_object_ranges;  // start, vertex count, offset into g_object_normals
std::vector<uint32_t> g_object_normals; // per vertex: s8 x, y, z, slot + 1
constexpr size_t OBJECT_LIGHT_FLOATS = 52; // RT64's JfgObjectLight: dirs, colors, positions, params
std::vector<float> g_object_lights;     // OBJECT_LIGHT_FLOATS per slot
// Steady lights (the lighting tool): each game light's average colour (0-255), brightness and size, and where it stood.
struct SteadyAverage { float x, y, z, intensity, radius, rgb[3]; };
std::unordered_map<uint32_t, SteadyAverage> g_steady;

// Gentle flicker (owner, 2026-12-05: flickering lights flashed, a risk for players with photosensitive epilepsy). The game
// changes a torch's colour, brightness and size at random every frame; lit per pixel over a whole room, that strobes. As
// games do for fire: each light follows its changes smoothed (no jumps from frame to frame), and once it has stood a
// second in one place it never strays further than flicker_limit % from its average over the last second or so. A light
// that moves (a shot) or has just appeared is taken as it is, apart from the smoothing. A flame's light also jitters
// around where it settled (up to Wander units, as the shadow code below finds): within that it counts as the same light
// and its place is smoothed too, so its pool of light doesn't jump about the walls. flicker_limit 100: as the game.
struct CalmLight { float x, y, z, age; float pos[3]; float fast[5], slow[5], out[5]; float pos_in[3]; float fast_in[5]; };
std::unordered_map<uint32_t, CalmLight> g_calm;
static float g_calm_dt = 0.0f; // seconds since the last frame's lights

static void calm_light(uint32_t id, float* p, float* v, int n) {
    const float limit = std::clamp(lighting_settings().flicker_limit.load(), 0, 100) / 100.0f;
    if (limit >= 1.0f) return;
    if (g_calm.size() > 2048) g_calm.clear();
    const float Wander = 24.0f;
    auto it = g_calm.find(id);
    if (it == g_calm.end() || std::fabs(it->second.x - p[0]) + std::fabs(it->second.y - p[1]) + std::fabs(it->second.z - p[2]) > Wander) {
        CalmLight c{ p[0], p[1], p[2], 0.0f, { p[0], p[1], p[2] } };
        for (int i = 0; i < 3; i++) c.pos_in[i] = p[i];
        for (int i = 0; i < n; i++) c.fast[i] = c.fast_in[i] = c.slow[i] = c.out[i] = v[i];
        g_calm.insert_or_assign(id, c);
        return;
    }
    CalmLight& c = it->second;
    c.age += g_calm_dt;
    // Smoothed twice over (2026-12-10, owner: the flicker "can cause epilepsy"): once let about a third of the game's
    // random frame-to-frame changes through at 3 swings a second; twice lets through about a sixth there and a fifteenth
    // at 5, while a swing a second keeps two thirds of itself.
    const float fast = 1.0f - std::exp(-g_calm_dt / 0.12f);
    const float slow = 1.0f - std::exp(-g_calm_dt / 0.8f);  // the average it may sway around
    for (int i = 0; i < 3; i++) {
        c.pos_in[i] += (p[i] - c.pos_in[i]) * fast;
        c.pos[i] += (c.pos_in[i] - c.pos[i]) * fast;
        p[i] = c.pos[i];
    }
    for (int i = 0; i < n; i++) {
        c.fast_in[i] += (v[i] - c.fast_in[i]) * fast;
        c.fast[i] += (c.fast_in[i] - c.fast[i]) * fast;
        c.slow[i] += (v[i] - c.slow[i]) * slow;
        float out = c.fast[i];
        if (c.age > 1.0f) {
            const float band = std::fabs(c.slow[i]) * limit;
            out = std::clamp(out, c.slow[i] - band, c.slow[i] + band);
        }
        v[i] = c.out[i] = out;
    }
}

// A game light's colour (0-255) as calm_light last gave it (false: none kept).
static bool calm_colour(uint32_t id, float* rgb) {
    if (lighting_settings().flicker_limit.load() >= 100) return false;
    const auto it = g_calm.find(id);
    if (it == g_calm.end()) return false;
    for (int c = 0; c < 3; c++) rgb[c] = it->second.out[c];
    return true;
}

static uint32_t be32(uint32_t a) {
    return ((uint32_t)rd8(a) << 24) | ((uint32_t)rd8(a + 1) << 16) | ((uint32_t)rd8(a + 2) << 8) | rd8(a + 3);
}

// lightObject(trans, modInst, lighting, mtx), before the game's code (its wrapper, below).
extern "C" void jfg_light_object(uint8_t* rdram_, recomp_context* ctx) {
    g_rdram = rdram_;
    LightingSettings& s = lighting_settings();
    if (!s.characters.load() || !lighting_active()) return;
    const uint32_t inst = (uint32_t)ctx->r5, lighting = (uint32_t)ctx->r6;
    if (!valid_ptr(inst) || !valid_ptr(lighting) || g_object_lights.size() / OBJECT_LIGHT_FLOATS >= MAX_OBJECTS) return;
    const uint32_t model = rd32(inst + MODINST_MODEL), verts = rd32(inst + MODINST_VERTICES);
    if (!valid_ptr(model) || !valid_ptr(verts)) return;
    const uint32_t list = rd32(model + MODEL_NORMAL_LIST), table = rd32(model + MODEL_NORMAL_TABLE);
    if (!valid_ptr(list) || !valid_ptr(table)) return;

    const uint32_t slot = (uint32_t)(g_object_lights.size() / OBJECT_LIGHT_FLOATS) + 1;
    const size_t first = g_object_normals.size();
    uint32_t vertex_count = 0;
    auto set = [&](uint32_t idx, uint32_t entry) {
        if (idx >= MAX_OBJECT_VERTICES) return;
        if (idx >= vertex_count) {
            vertex_count = idx + 1;
            g_object_normals.resize(first + vertex_count, 0);
        }
        g_object_normals[first + idx] = rd8(entry) | ((uint32_t)rd8(entry + 1) << 8) | ((uint32_t)rd8(entry + 2) << 16) | (slot << 24);
        const uint32_t v = verts + idx * 10;
        wr8(v + 6, rd8(entry + 3));
        wr8(v + 7, rd8(entry + 4));
        wr8(v + 8, rd8(entry + 5));
        wr8(v + 9, 0xFF);
    };
    uint32_t p = list;
    for (int guard = 0; guard < 4096; guard++) {
        const uint32_t count = rd8(p);
        if (count == 0) break;
        p += 2; // the joint byte: the game turns its light direction per joint, RT64 turns the normals instead
        for (uint32_t k = 0; k < count; k++) {
            const uint32_t w = be32(p);
            const uint32_t entry = table + (w >> 16), extra = (w >> 12) & 0xF;
            set(w & 0xFFF, entry);
            for (uint32_t j = 0; j < extra; j++) {
                const uint32_t bit = 12 * j; // from the top of the bytes after the word
                const uint32_t b = p + 4 + bit / 8;
                const uint32_t two = ((uint32_t)rd8(b) << 8) | rd8(b + 1);
                set((bit % 8 == 0) ? (two >> 4) : (two & 0xFFF), entry);
            }
            p += extra ? (12 * extra + 39) / 8 : 4;
        }
    }
    if (vertex_count == 0) {
        g_object_normals.resize(first);
        return;
    }
    g_object_ranges.push_back(verts & RDRAM_MASK);
    g_object_ranges.push_back(vertex_count);
    g_object_ranges.push_back((uint32_t)first);

    // Its settings, with the fade lightObject applies to the first one. Each points at its light's colour table
    // (+0x18, the object light's +0x70, made by lightCreateLightTable from its colour; the first one's is white):
    // the colour is that object light's (as the lighting tool changed it), and where it is, so the character is
    // shadowed from it when it has a shadow map.
    float light[OBJECT_LIGHT_FLOATS] = {};
    auto colour_of = [](uint32_t table, float* rgb, float* pos) {
        rgb[0] = rgb[1] = rgb[2] = 1.0f;
        const uint32_t objects = rd32(ADDR_activeLights);
        const int32_t count = (int32_t)rd32(ADDR_activeLightCount);
        for (int32_t i = 0; valid_ptr(table) && valid_ptr(objects) && i < count; i++) {
            const uint32_t l = rd32(objects + (uint32_t)i * 4);
            if (valid_ptr(l) && rd32(l + OBJ_LIGHT_TABLE) == table) {
                for (uint32_t c = 0; c < 3; c++) {
                    rgb[c] = rd8(l + OBJ_LIGHT_COLOUR + c) / 255.0f;
                    pos[c] = rdf(l + OBJ_LIGHT_POS + c * 4);
                }
                pos[3] = 1.0f;
                const LightOverride* o = lighting_override_for(l);
                if ((o && o->steady) || lighting_settings().steady_all.load()) {
                    const auto steady = g_steady.find(l);
                    if (steady != g_steady.end()) for (uint32_t c = 0; c < 3; c++) rgb[c] = steady->second.rgb[c] / 255.0f;
                }
                else {
                    float calm[3];
                    if (calm_colour(l, calm)) for (uint32_t c = 0; c < 3; c++) rgb[c] = calm[c] / 255.0f;
                }
                if (o) {
                    const float scale = (o->on && o->radius > 0) ? o->intensity / 100.0f * lighting_flicker(l, o->flicker, o->flicker_speed) : 0.0f;
                    if (o->recolour) {
                        rgb[0] = o->r / 255.0f;
                        rgb[1] = o->g / 255.0f;
                        rgb[2] = o->b / 255.0f;
                    }
                    for (uint32_t c = 0; c < 3; c++) rgb[c] *= scale;
                }
                return;
            }
        }
    };
    const int32_t used = std::clamp((int)(int16_t)rd16(lighting + LIGHTING_COUNT), 0, 4);
    const float fade = rdf(lighting + LIGHTING_FADE);
    for (int32_t k = 0; k < std::max(used, 1); k++) {
        const uint32_t setting = lighting + LIGHTING_SETTINGS + (uint32_t)k * SETTING_SIZE;
        float lo = rd8(setting + SETTING_MIN), hi = rd8(setting + SETTING_MAX);
        if (k == 0 && fade != 1.0f) {
            lo = std::floor(lo * fade);
            hi = std::floor(hi * fade);
        }
        if (k == 0) light[48] = lo / 255.0f;
        if (k < used) {
            light[k * 4] = rdf(setting + SETTING_DIR);
            light[k * 4 + 1] = rdf(setting + SETTING_DIR + 4);
            light[k * 4 + 2] = rdf(setting + SETTING_DIR + 8);
            light[k * 4 + 3] = std::max(hi - lo, 0.0f) / 255.0f;
            colour_of(rd32(setting + SETTING_TABLE), &light[16 + k * 4], &light[32 + k * 4]);
        }
    }
    light[49] = (float)used;
    light[50] = s.character_lights.load() / 100.0f;
    g_object_lights.insert(g_object_lights.end(), light, light + OBJECT_LIGHT_FLOATS);
}

// Smooth surface directions for the level. The level stores no directions, so RT64 otherwise works out one per
// triangle from its shape (flat), and shine and surface detail break at every triangle edge. Here each segment's
// triangles (track segment, src/track.c: Triangle* at +0x04, 16 bytes each with the vertex indices at +1..+3, relative to
// their batch's first vertex; batches at +0x0C, 16 bytes each: first vertex s16 at +6, first triangle s16 at +8,
// count at +0x28, the next batch's first triangle ends a batch) give every corner the average of the directions of
// the triangles meeting there, weighted by their size and welded by position across segments. RasterPS blends it with
// the flat direction and keeps the flat one where they differ a lot (real corners). Worked out once per level and
// sent with the vertex arrays they belong to (both copies the game's lighting keeps too).
constexpr uint32_t SEGMENT_TRIANGLES = 0x04, SEGMENT_BATCHES = 0x0C, SEGMENT_BATCH_COUNT = 0x28;
constexpr uint32_t BATCH_SIZE = 0x10, BATCH_FIRST_VERTEX = 0x06, BATCH_FIRST_TRIANGLE = 0x08, TRIANGLE_SIZE = 0x10;

static void send_level_normals() {
    static uint32_t key[4] = { 0, 0, 0, 0 };
    static std::vector<uint32_t> normals, ranges;
    const uint32_t track = rd32(ADDR_track);
    const uint32_t segments = valid_ptr(track) ? rd32(track + TRACK_SEGMENTS) : 0;
    const int32_t segment_count = valid_ptr(track) ? (int16_t)rd16(track + TRACK_SEGMENT_COUNT) : 0;
    const uint32_t blocks = rd32(ADDR_trackLightBlocks);
    const uint32_t first_block = valid_ptr(blocks) ? rd32(blocks) : 0;
    const uint32_t now[4] = { track, segments, (uint32_t)segment_count, first_block };
    if (std::memcmp(now, key, sizeof(key)) == 0) return;
    std::memcpy(key, now, sizeof(key));
    normals.clear();
    ranges.clear();
    if (!valid_ptr(segments) || segment_count <= 0) {
        rt64_jfg_level_normals(nullptr, 0, nullptr, 0);
        return;
    }

    // Each corner's position (welded) gets the sum of the directions of the triangles meeting there.
    struct Sum { float x = 0, y = 0, z = 0; };
    std::unordered_map<uint64_t, Sum> sums;
    auto pos_key = [](int16_t x, int16_t y, int16_t z) {
        return ((uint64_t)(uint16_t)x << 32) | ((uint64_t)(uint16_t)y << 16) | (uint64_t)(uint16_t)z;
    };
    auto vertex = [](uint32_t verts, uint32_t i, int16_t* v) {
        for (uint32_t c = 0; c < 3; c++) v[c] = (int16_t)rd16(verts + i * VERTEX_SIZE + c * 2);
    };
    const int32_t count = std::min(segment_count, (int32_t)MAX_SEGMENTS);
    for (int pass = 0; pass < 2; pass++) {
        for (int32_t i = 0; i < count; i++) {
            const uint32_t seg = segments + (uint32_t)i * SEGMENT_SIZE;
            const uint32_t verts = rd32(seg + SEGMENT_VERTICES), tris = rd32(seg + SEGMENT_TRIANGLES);
            const uint32_t batches = rd32(seg + SEGMENT_BATCHES);
            const int32_t vertex_count = (int16_t)rd16(seg + SEGMENT_VERTEX_COUNT);
            const int32_t batch_count = (int16_t)rd16(seg + SEGMENT_BATCH_COUNT);
            if (!valid_ptr(verts) || vertex_count <= 0) continue;
            if (pass == 0) {
                if (!valid_ptr(tris) || !valid_ptr(batches)) continue;
                for (int32_t b = 0; b < batch_count && b < 4096; b++) {
                    const uint32_t batch = batches + (uint32_t)b * BATCH_SIZE;
                    const int32_t first_vertex = (int16_t)rd16(batch + BATCH_FIRST_VERTEX);
                    const int32_t t0 = (int16_t)rd16(batch + BATCH_FIRST_TRIANGLE);
                    const int32_t t1 = (int16_t)rd16(batch + BATCH_SIZE + BATCH_FIRST_TRIANGLE);
                    for (int32_t t = t0; t < t1 && t - t0 < 4096; t++) {
                        const uint32_t tri = tris + (uint32_t)t * TRIANGLE_SIZE;
                        int16_t v[3][3];
                        bool ok = true;
                        for (uint32_t k = 0; k < 3; k++) {
                            const int32_t index = first_vertex + rd8(tri + 1 + k);
                            if (index < 0 || index >= vertex_count) { ok = false; break; }
                            vertex(verts, (uint32_t)index, v[k]);
                        }
                        if (!ok) continue;
                        const float ax = (float)(v[1][0] - v[0][0]), ay = (float)(v[1][1] - v[0][1]), az = (float)(v[1][2] - v[0][2]);
                        const float bx = (float)(v[2][0] - v[0][0]), by = (float)(v[2][1] - v[0][1]), bz = (float)(v[2][2] - v[0][2]);
                        const float nx = ay * bz - az * by, ny = az * bx - ax * bz, nz = ax * by - ay * bx;
                        for (uint32_t k = 0; k < 3; k++) {
                            Sum& sum = sums[pos_key(v[k][0], v[k][1], v[k][2])];
                            sum.x += nx;
                            sum.y += ny;
                            sum.z += nz;
                        }
                    }
                }
            }
            else {
                // Every vertex gets its corner's direction (s8 x, y, z; 0 when the triangles there cancel out), for the
                // segment's own array and the game's two lighting copies of it.
                const uint32_t offset = (uint32_t)normals.size();
                for (int32_t k = 0; k < vertex_count; k++) {
                    int16_t v[3];
                    vertex(verts, (uint32_t)k, v);
                    const auto it = sums.find(pos_key(v[0], v[1], v[2]));
                    uint32_t packed = 0;
                    if (it != sums.end()) {
                        const float len = std::sqrt(it->second.x * it->second.x + it->second.y * it->second.y + it->second.z * it->second.z);
                        if (len > 1e-3f) {
                            const int nx = (int)std::lround(it->second.x / len * 127.0f), ny = (int)std::lround(it->second.y / len * 127.0f);
                            const int nz = (int)std::lround(it->second.z / len * 127.0f);
                            packed = (uint32_t)(uint8_t)nx | ((uint32_t)(uint8_t)ny << 8) | ((uint32_t)(uint8_t)nz << 16);
                        }
                    }
                    normals.push_back(packed);
                }
                uint32_t arrays[3] = { verts, 0, 0 };
                if (valid_ptr(blocks)) {
                    arrays[1] = rd32(blocks + (uint32_t)i * 8);
                    arrays[2] = rd32(blocks + (uint32_t)i * 8 + 4);
                }
                for (uint32_t a : arrays) {
                    if (!valid_ptr(a)) continue;
                    ranges.push_back(a & RDRAM_MASK);
                    ranges.push_back((uint32_t)vertex_count);
                    ranges.push_back(offset);
                }
            }
        }
    }
    rt64_jfg_level_normals(ranges.data(), (uint32_t)(ranges.size() / 3), normals.data(), (uint32_t)normals.size());
    if (lighting_settings().log.load()) {
        char line[160];
        std::snprintf(line, sizeof(line), "level normals: %zu vertices, %zu corners, %zu arrays", normals.size(), sums.size(), ranges.size() / 3);
        jfg_log_line("jfg_lighting.log", line);
    }
}

// The level's vertex arrays as physical [start, end) pairs, as RT64 sees vertex loads.
static void send_level_vertices() {
    static uint32_t ranges[MAX_SEGMENTS * 3 * 2];
    uint32_t count = 0;
    const uint32_t track = rd32(ADDR_track);
    if (valid_ptr(track)) {
        const uint32_t segments = rd32(track + TRACK_SEGMENTS);
        const int32_t segment_count = (int16_t)rd16(track + TRACK_SEGMENT_COUNT);
        const uint32_t blocks = rd32(ADDR_trackLightBlocks);
        for (int32_t i = 0; valid_ptr(segments) && i < segment_count && i < (int32_t)MAX_SEGMENTS; i++) {
            const uint32_t seg = segments + (uint32_t)i * SEGMENT_SIZE;
            const uint32_t bytes = (uint32_t)(int16_t)rd16(seg + SEGMENT_VERTEX_COUNT) * VERTEX_SIZE;
            uint32_t arrays[3] = { rd32(seg + SEGMENT_VERTICES), 0, 0 };
            if (valid_ptr(blocks)) {
                arrays[1] = rd32(blocks + (uint32_t)i * 8);
                arrays[2] = rd32(blocks + (uint32_t)i * 8 + 4);
            }
            for (uint32_t a : arrays) {
                if (!valid_ptr(a) || bytes == 0) continue;
                ranges[count * 2] = (a & RDRAM_MASK) & ~7u; // RT64 masks the low 3 bits of a load's address
                ranges[count * 2 + 1] = (a & RDRAM_MASK) + bytes;
                count++;
            }
        }
    }
    rt64_jfg_level_vertices(ranges, count);
}

// JFG_DEBUG_LIGHTS: every 120 frames, the object lights and whether each lights the level too.
static void log_object_lights() {
    static uint32_t frames = 0, logged = 0;
    if ((frames++ % 120) != 0 || logged >= 60) return;
    logged++;
    const uint32_t lights = rd32(ADDR_activeLights);
    const int32_t count = (int32_t)rd32(ADDR_activeLightCount);
    char line[160];
    std::snprintf(line, sizeof(line), "level %d: %d object lights", (int)(int16_t)rd16(ADDR_currentLevel), count);
    jfg_log_line("jfg_lighting.log", line);
    for (int32_t i = 0; valid_ptr(lights) && i < count && i < 32; i++) {
        const uint32_t l = rd32(lights + (uint32_t)i * 4);
        if (!valid_ptr(l)) continue;
        std::snprintf(line, sizeof(line), "  type %02X at %.0f %.0f %.0f radius %.0f colour %u %u %u x %u track %08X",
                      rd8(l + OBJ_LIGHT_TYPE), rdf(l + OBJ_LIGHT_POS), rdf(l + OBJ_LIGHT_POS + 4), rdf(l + OBJ_LIGHT_POS + 8),
                      rdf(l + OBJ_LIGHT_RADIUS), rd8(l + OBJ_LIGHT_COLOUR), rd8(l + OBJ_LIGHT_COLOUR + 1),
                      rd8(l + OBJ_LIGHT_COLOUR + 2), rd8(l + OBJ_LIGHT_COLOUR + 3), rd32(l + OBJ_LIGHT_TRACK));
        jfg_log_line("jfg_lighting.log", line);
    }
}

// rcpFast3d(dlStart, dlEnd, taskType, framebuffer), from its wrapper (jfg_engine_wrappers.cpp): the frame's display
// list is about to be sent.
extern "C" void jfg_frame_lights(uint8_t* rdram_, recomp_context* ctx) {
    g_rdram = rdram_;
    if ((uint32_t)ctx->r6 != 0) return; // side tasks (clone, refraction, blur) are not frames
    LightingSettings& s = lighting_settings();
    const bool active = lighting_active(); // off: the game's original look, nothing of ours applied
    const int mode = active ? s.mode.load() : 0;
    {
        static auto last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        g_calm_dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.0f, 0.1f);
        last = now;
    }
    rt64_jfg_pixel_lights.store(mode > 0 ? 1 : 0, std::memory_order_relaxed);
    rt64_jfg_debug_world.store(s.debug_world.load() ? 1 : 0, std::memory_order_relaxed);
    rt64_jfg_debug_normal.store(s.debug_normal.load() ? 1 : 0, std::memory_order_relaxed);
    rt64_jfg_debug_shadow.store(s.debug_shadow.load() ? 1 : 0, std::memory_order_relaxed);
    rt64_jfg_facing.store(active ? std::clamp(s.facing.load(), 0, 100) / 100.0f : 0.0f, std::memory_order_relaxed);
    rt64_jfg_unlit_objects.store((mode > 0 && s.unlit_objects.load()) ? 1 : 0, std::memory_order_relaxed);
    // Every ray-traced feature. High Fidelity on Low draws as a card without ray tracing would (shadow maps, no rays at all).
    rt64_jfg_ray_shadows.store((active && ray_tracing_active() && !(hifi_active() && (hifi_quality() == 0))) ? 1 : 0, std::memory_order_relaxed);
    rt64_jfg_hifi.store(hifi_active() ? 1 : 0, std::memory_order_relaxed);
    rt64_jfg_hifi_exposure.store(s.hifi_exposure.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_sky_tint.store(std::clamp(s.hifi_sky_tint.load(), 0, 100) / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_auto_exposure.store(std::clamp(s.hifi_auto_exposure.load(), 0, 100) / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_sun.store(s.hifi_sun.load() / 100.0f, std::memory_order_relaxed);
    static const char* const hifi_sky_env = std::getenv("JFG_HIFI_SKY"); // 0: the game's sky, for comparing
    rt64_jfg_hifi_sky_on.store((!s.hifi_game_sky.load() && (hifi_sky_env == nullptr || std::atoi(hifi_sky_env) != 0)) ? 1 : 0, std::memory_order_relaxed);
    {
        const float sky_params[11] = { s.hifi_sky_bright.load() / 100.0f, s.hifi_horizon.load() / 100.0f, (float)s.hifi_cloud_base.load(), s.hifi_cloud_size.load() / 100.0f,
            s.hifi_cloud_bright.load() / 100.0f, s.hifi_cloud_density.load() / 100.0f, s.hifi_sun_disc.load() / 100.0f, s.hifi_cloud_soft.load() / 100.0f,
            s.hifi_sky_r.load() / 100.0f, s.hifi_sky_g.load() / 100.0f, s.hifi_sky_b.load() / 100.0f };
        for (int i = 0; i < 11; i++) rt64_jfg_hifi_sky_params[i].store(sky_params[i], std::memory_order_relaxed);
    }
    {
        // The sky's look (Sky tab): colours as picked, made linear.
        auto lin = [](const std::atomic<int>& c) { return std::pow(std::clamp(c.load(), 0, 255) / 255.0f, 2.2f); };
        const float glow = s.hifi_glow.load() / 100.0f;
        const float look[28] = {
            s.hifi_rayleigh.load() / 100.0f, s.hifi_haze.load() / 100.0f, std::clamp(s.hifi_haze_lean.load(), 0, 99) / 100.0f, std::clamp(s.hifi_painted.load(), 0, 100) / 100.0f,
            lin(s.hifi_rayleigh_r), lin(s.hifi_rayleigh_g), lin(s.hifi_rayleigh_b), s.hifi_painted_bright.load() / 100.0f,
            lin(s.hifi_haze_r), lin(s.hifi_haze_g), lin(s.hifi_haze_b), std::max(s.hifi_sky_curve.load(), 1) / 100.0f,
            lin(s.hifi_top_r), lin(s.hifi_top_g), lin(s.hifi_top_b), std::clamp(s.hifi_glow_size.load(), 1, 180) * 0.017453293f,
            lin(s.hifi_skyline_r), lin(s.hifi_skyline_g), lin(s.hifi_skyline_b), std::max(s.hifi_glow_curve.load(), 1) / 100.0f,
            lin(s.hifi_ground_r), lin(s.hifi_ground_g), lin(s.hifi_ground_b), 0.0f,
            lin(s.hifi_glow_r) * glow, lin(s.hifi_glow_g) * glow, lin(s.hifi_glow_b) * glow, 0.0f };
        for (int i = 0; i < 28; i++) rt64_jfg_hifi_sky_look[i].store(look[i], std::memory_order_relaxed);
    }
    {
        // The sky's layers (Sky layers and Space pages), as rt64_jfg_light.h skyLayers lays them out.
        auto lin = [](const std::atomic<int>& c) { return std::pow(std::clamp(c.load(), 0, 255) / 255.0f, 2.2f); };
        auto rad = [](float degrees) { return degrees * 0.017453293f; };
        auto towards = [&](int yaw, int pitch, float* out) {
            const float y = rad((float)yaw), p = rad((float)pitch);
            out[0] = std::cos(p) * std::sin(y);
            out[1] = std::sin(p);
            out[2] = std::cos(p) * std::cos(y);
        };
        float v[100] = {};
        auto put4 = [&](int row, float a, float b, float c, float d) { v[row * 4] = a; v[row * 4 + 1] = b; v[row * 4 + 2] = c; v[row * 4 + 3] = d; };
        put4(0, lin(s.sky_low_r), lin(s.sky_low_g), lin(s.sky_low_b), (s.sky_low_at.load() > 0) ? rad((float)s.sky_low_at.load()) : -1.0f);
        put4(1, lin(s.sky_high_r), lin(s.sky_high_g), lin(s.sky_high_b), (s.sky_high_at.load() > 0) ? rad((float)s.sky_high_at.load()) : -1.0f);
        put4(2, lin(s.sea_r), lin(s.sea_g), lin(s.sea_b), s.sea.load() / 100.0f);
        put4(3, lin(s.sea_shade_r), lin(s.sea_shade_g), lin(s.sea_shade_b), (float)s.sea_height.load());
        put4(4, (float)std::max(s.sea_size.load(), 1), s.sea_cover.load() / 100.0f, (float)std::max(s.sea_haze.load(), 1), s.sea_bright.load() / 100.0f);
        put4(5, lin(s.ridge1_r), lin(s.ridge1_g), lin(s.ridge1_b), rad(s.ridge1.load() * 0.1f));
        put4(6, (float)std::max(s.ridge1_rough.load(), 1), s.ridge1_sharp.load() / 100.0f, s.ridge1_haze.load() / 100.0f, (float)s.ridge1_seed.load());
        put4(7, lin(s.ridge2_r), lin(s.ridge2_g), lin(s.ridge2_b), rad(s.ridge2.load() * 0.1f));
        put4(8, (float)std::max(s.ridge2_rough.load(), 1), s.ridge2_sharp.load() / 100.0f, s.ridge2_haze.load() / 100.0f, (float)s.ridge2_seed.load());
        struct Body {
            const std::atomic<int> &on, &yaw, &pitch, &size, &r, &g, &b, &glow, &lit, &surface, &ring, &ring_tilt, &rim, &rim_r, &rim_g, &rim_b;
        };
        const Body bodies[2] = {
            { s.body1, s.body1_yaw, s.body1_pitch, s.body1_size, s.body1_r, s.body1_g, s.body1_b, s.body1_glow, s.body1_lit, s.body1_surface, s.body1_ring,
              s.body1_ring_tilt, s.body1_rim, s.body1_rim_r, s.body1_rim_g, s.body1_rim_b },
            { s.body2, s.body2_yaw, s.body2_pitch, s.body2_size, s.body2_r, s.body2_g, s.body2_b, s.body2_glow, s.body2_lit, s.body2_surface, s.body2_ring,
              s.body2_ring_tilt, s.body2_rim, s.body2_rim_r, s.body2_rim_g, s.body2_rim_b },
        };
        for (int i = 0; i < 2; i++) {
            const Body& o = bodies[i];
            float d[3];
            towards(o.yaw.load(), o.pitch.load(), d);
            const int row = 9 + i * 4;
            put4(row, d[0], d[1], d[2], o.on.load() ? rad(std::max(o.size.load(), 1) * 0.1f) : 0.0f);
            put4(row + 1, lin(o.r), lin(o.g), lin(o.b), o.glow.load() / 100.0f);
            put4(row + 2, (float)o.lit.load(), (float)o.surface.load(), o.ring.load() / 100.0f, rad((float)o.ring_tilt.load()));
            put4(row + 3, lin(o.rim_r), lin(o.rim_g), lin(o.rim_b), o.rim.load() / 100.0f);
        }
        put4(17, s.stars.load() / 100.0f, s.stars_density.load() / 100.0f, s.galaxy.load() / 100.0f, (float)s.space.load());
        float n[3];
        towards(s.galaxy_yaw.load(), 90 - std::clamp(s.galaxy_tilt.load(), 0, 90), n); // the band's pole: tilt 0 puts the band on the horizon
        put4(18, n[0], n[1], n[2], rad((float)std::max(s.galaxy_width.load(), 1)));
        put4(19, lin(s.galaxy_r), lin(s.galaxy_g), lin(s.galaxy_b), s.nebula.load() / 100.0f);
        put4(20, lin(s.nebula_r), lin(s.nebula_g), lin(s.nebula_b), s.nebula_size.load() / 100.0f);
        put4(21, lin(s.nebula2_r), lin(s.nebula2_g), lin(s.nebula2_b), (float)s.nebula_seed.load());
        put4(24, (float)s.sky_shown.load(), s.hifi_exposure.load() / 100.0f, std::clamp(s.hifi_auto_exposure.load(), 0, 100) / 100.0f, 0.0f);
        put4(22, lin(s.wisps_r), lin(s.wisps_g), lin(s.wisps_b), s.wisps.load() / 100.0f);
        put4(23, 100.0f / std::max(s.wisps_size.load(), 1), (float)std::max(s.wisps_stretch.load(), 1), rad((float)s.wisps_turn.load()), s.wisps_cover.load() / 100.0f + s.wisps_seed.load() * 10.0f);
        for (int i = 0; i < 100; i++) rt64_jfg_hifi_sky_layers[i].store(v[i], std::memory_order_relaxed);
    }
    {
        hifi_grass_mode(0); // reads the list the first time
        // The quality preset (Low, Medium, High = as set, Ultra) scales how dense the grass is and how far it reaches.
        static const float grass_density_scale[4] = { 0.4f, 0.7f, 1.0f, 1.3f };
        static const float grass_reach_scale[4] = { 0.6f, 0.8f, 1.0f, 1.5f };
        const int q = hifi_quality();
        const float grass_params[9] = { s.hifi_grass.load() ? 1.0f : 0.0f, s.hifi_grass_density.load() / 100.0f * grass_density_scale[q], s.hifi_grass_dry.load() / 100.0f, s.hifi_grass_height.load() / 100.0f,
            (float)s.hifi_grass_reach.load() * grass_reach_scale[q], s.hifi_grass_bright.load() / 100.0f, s.hifi_flowers.load() / 100.0f,
            (float)s.hifi_grass_push_radius.load(), s.hifi_grass_push_strength.load() / 100.0f };
        for (int i = 0; i < 9; i++) rt64_jfg_hifi_grass[i].store(grass_params[i], std::memory_order_relaxed);
    }
    {
        static const char* const hifi_water_env = std::getenv("JFG_HIFI_WATER"); // 0: the game's water, for comparing
        const float water_params[16] = { (s.hifi_water.load() && (hifi_water_env == nullptr || std::atoi(hifi_water_env) != 0)) ? 1.0f : 0.0f,
            s.hifi_water_ripple.load() / 100.0f, s.hifi_water_speed.load() / 100.0f, (float)s.hifi_water_clarity.load(),
            s.hifi_water_r.load() / 100.0f, s.hifi_water_g.load() / 100.0f, s.hifi_water_b.load() / 100.0f, s.hifi_water_game.load() / 100.0f,
            s.hifi_water_refract.load() / 100.0f, s.hifi_water_reflect.load() / 100.0f, s.hifi_water_foam.load() / 100.0f, s.hifi_water_caustics.load() / 100.0f, s.hifi_water_glints.load() / 100.0f,
            s.hifi_water_rings.load() / 100.0f, std::clamp(s.hifi_water_tint.load(), 0, 100) / 100.0f,
            std::clamp(s.hifi_glow_fog.load(), 0, 100) / 100.0f };
        for (int i = 0; i < 16; i++) rt64_jfg_hifi_water[i].store(water_params[i], std::memory_order_relaxed);
    }
    {
        static const char* const hifi_fire_env = std::getenv("JFG_HIFI_FIRE"); // 0: the game's fire, for comparing
        const float fire_params[8] = { (s.hifi_fire.load() && (hifi_fire_env == nullptr || std::atoi(hifi_fire_env) != 0)) ? 1.0f : 0.0f,
            s.hifi_fire_glow.load() / 100.0f, s.hifi_fire_motion.load() / 100.0f, s.hifi_fire_soft.load() / 100.0f, s.hifi_fire_embers.load() / 100.0f,
            s.hifi_fire_smoke.load() / 100.0f, (hifi_quality() == 0) ? 0.0f : s.hifi_fire_haze.load() / 100.0f, s.hifi_fire_flicker.load() / 100.0f }; // no haze on Low
        for (int i = 0; i < 8; i++) rt64_jfg_hifi_fire[i].store(fire_params[i], std::memory_order_relaxed);
        rt64_jfg_hifi_fire_speed.store(std::clamp(s.hifi_fire_flicker_speed.load(), 10, 110) / 100.0f, std::memory_order_relaxed);
    }
    {
        // High Fidelity's weather. The game's rain (src/weather.c): gWeatherType 1 is rain, its density as rainDensity() works it
        // out, its drift (gWeather's velocities, 16.16 a frame), and the lightning flash when gThunderTimer runs out with the rain
        // thick enough. On top of it this level's own weather (the Weather page) or JFG_HIFI_WEATHER=<kind>,<intensity>[,<start
        // secs>,<stop secs>] (kind 0 none, 1 light, 2 heavy, 3 storm; intensity 0-100; seconds from start-up), which only
        // change the picture. Wetness builds while it rains and dries afterwards.
        constexpr uint32_t ADDR_weatherType = 0x800A5D18, ADDR_lightningFrequency = 0x800A5D1C, ADDR_rainOpacity = 0x800A5D28,
                           ADDR_thunderTimer = 0x800A5D3C, ADDR_weather = 0x80100848;
        static auto last = std::chrono::steady_clock::now();
        static const auto started = last;
        const auto now = std::chrono::steady_clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.0f, 0.25f);
        last = now;
        const float since = std::chrono::duration<float>(now - started).count();
        float density = 0.0f, flash_now = 0.0f, storm = 0.0f, wind_x = 0.0f, wind_z = 0.0f;
        static int32_t last_thunder = 0;
        static float flash = 0.0f, next_bolt = 8.0f;
        if (rd32(ADDR_weatherType) == 1) {
            const int32_t frequency = (int32_t)rd32(ADDR_lightningFrequency), opacity = (int32_t)rd32(ADDR_rainOpacity);
            density = std::clamp((float)((((int64_t)(opacity >> 2)) * frequency) >> 14) / 65536.0f, 0.0f, 1.0f);
            const int32_t thunder = (int32_t)rd32(ADDR_thunderTimer);
            if (last_thunder > 0 && thunder <= 0 && opacity > 0x8000) flash_now = 1.0f;
            last_thunder = thunder;
            storm = std::clamp((frequency - 0xC000) / (float)0x4000, 0.0f, 1.0f);
            wind_x = (int32_t)rd32(ADDR_weather + 0x0C) / 65536.0f * 30.0f;
            wind_z = (int32_t)rd32(ADDR_weather + 0x24) / 65536.0f * 30.0f;
        }
        int kind = s.hifi_weather.load();
        float intensity = kind == 1 ? 0.35f : (kind == 2 ? 0.75f : (kind == 3 ? 1.0f : 0.0f));
        static const char* const weather_env = std::getenv("JFG_HIFI_WEATHER");
        if (weather_env != nullptr) {
            float k = 0, i = 100, start = 0, stop = 1e9f;
            std::sscanf(weather_env, "%f,%f,%f,%f", &k, &i, &start, &stop);
            kind = (since >= start && since < stop) ? (int)k : 0;
            intensity = kind > 0 ? std::clamp(i, 0.0f, 100.0f) / 100.0f : 0.0f;
        }
        if (kind > 0) {
            density = std::max(density, intensity);
            if (kind == 3) {
                storm = 1.0f;
                next_bolt -= dt;
                if (next_bolt <= 0.0f) {
                    flash_now = 1.0f;
                    next_bolt = 6.0f + 7.0f * (float)((std::hash<float>{}(since) & 0xFFFF) / 65535.0);
                }
            }
        }
        flash = std::max(flash - dt / 0.35f, flash_now);
        static float wet = 0.0f;
        const float speed = std::max(s.hifi_wet_speed.load(), 1) / 100.0f;
        wet = density > 0.01f ? std::min(wet + dt * speed * (0.2f + density) / 25.0f, 1.0f) : std::max(wet - dt * speed / 60.0f, 0.0f);
        static const float rain_scale[4] = { 0.5f, 0.75f, 1.0f, 1.25f }; // the quality preset: how many drops
        const float rain_params[10] = { (s.hifi_rain.load() && hifi_active()) ? 1.0f : 0.0f, density, wind_x, wind_z, wet, flash, storm,
            s.hifi_rain_amount.load() / 100.0f * rain_scale[hifi_quality()], s.hifi_wetness.load() / 100.0f, s.hifi_puddles.load() / 100.0f };
        for (int i = 0; i < 10; i++) rt64_jfg_hifi_rain[i].store(rain_params[i], std::memory_order_relaxed);
    }
    {
        static const char* const hifi_taa_env = std::getenv("JFG_HIFI_TAA"); // 0: off, for comparing
        rt64_jfg_hifi_taa[0].store((s.hifi_taa.load() && (hifi_taa_env == nullptr || std::atoi(hifi_taa_env) != 0)) ? 1.0f : 0.0f, std::memory_order_relaxed);
        rt64_jfg_hifi_taa[1].store(std::clamp(s.hifi_taa_blend.load(), 2, 100) / 100.0f, std::memory_order_relaxed);
        rt64_jfg_hifi_taa[2].store(std::clamp(s.hifi_taa_sharpen.load(), 0, 100) / 100.0f, std::memory_order_relaxed);
    }
    {
        // High Fidelity's sun shafts and lens flare. JFG_HIFI_LENS=0: neither, for comparing.
        static const char* const hifi_lens_env = std::getenv("JFG_HIFI_LENS");
        const float on = (hifi_lens_env == nullptr || std::atoi(hifi_lens_env) != 0) ? 1.0f : 0.0f;
        const float lens[5] = { on * std::max(s.hifi_shafts.load(), 0) / 100.0f, std::clamp(s.hifi_shaft_length.load(), 5, 100) / 100.0f,
            on * std::max(s.hifi_flare.load(), 0) / 100.0f, std::max(s.hifi_flare_ghosts.load(), 0) / 100.0f, std::max(s.hifi_flare_streak.load(), 0) / 100.0f };
        for (int i = 0; i < 5; i++) rt64_jfg_hifi_lens[i].store(lens[i], std::memory_order_relaxed);
    }
    {
        const float air_params[7] = { s.hifi_air.load() ? 1.0f : 0.0f, s.hifi_air_amount.load() / 100.0f, (float)s.hifi_air_height.load(),
            s.hifi_air_shafts.load() / 100.0f, s.hifi_air_lean.load() / 100.0f, (float)s.hifi_air_reach.load(), 0.0f };
        for (int i = 0; i < 7; i++) rt64_jfg_hifi_air[i].store(air_params[i], std::memory_order_relaxed);
        rt64_jfg_hifi_horizon[0].store(std::clamp(s.hifi_horizon_blend.load(), 0, 100) / 100.0f, std::memory_order_relaxed);
        rt64_jfg_hifi_horizon[1].store((float)std::max(s.hifi_horizon_start.load(), 0), std::memory_order_relaxed);
        rt64_jfg_hifi_horizon[2].store((float)std::max(s.hifi_horizon_full.load(), s.hifi_horizon_start.load() + 100), std::memory_order_relaxed);
        const float own[5] = { s.hifi_air_own_colour.load() ? 1.0f : 0.0f, std::clamp(s.hifi_air_r.load(), 0, 255) / 255.0f,
            std::clamp(s.hifi_air_g.load(), 0, 255) / 255.0f, std::clamp(s.hifi_air_b.load(), 0, 255) / 255.0f, std::max(s.hifi_air_extra.load(), 0) / 100.0f };
        for (int i = 0; i < 5; i++) rt64_jfg_hifi_air_own[i].store(own[i], std::memory_order_relaxed);
    }
    rt64_jfg_hifi_clouds.store(s.hifi_clouds.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_cloud_thickness.store((float)s.hifi_cloud_height.load(), std::memory_order_relaxed);
    rt64_jfg_hifi_wind.store((float)s.hifi_wind.load(), std::memory_order_relaxed);
    rt64_jfg_hifi_wind_dir.store(s.hifi_wind_dir.load() * 3.14159265f / 180.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_cloud_shadows.store(s.hifi_cloud_shadows.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_detail.store(s.hifi_detail.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_parallax.store(s.hifi_parallax.load() / 10.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_occlusion.store(s.hifi_occlusion.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_shine.store(s.hifi_shine.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_sky.store(s.hifi_sky.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_indoor.store(s.hifi_indoor.load() ? 1 : 0, std::memory_order_relaxed);
    rt64_jfg_hifi_ambient.store(s.hifi_ambient.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_bloom.store(s.hifi_bloom.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_shaft_alpha.store(std::clamp(s.hifi_beams.load(), 0, 100) / 100.0f, std::memory_order_relaxed);
    send_shaft_textures();
    rt64_jfg_hifi_saturation.store(s.hifi_saturation.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_film.store(std::clamp(s.hifi_film.load(), 0, 100) / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_air_glow.store(std::clamp(s.hifi_air_glow.load(), 0, 400) / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_water_dark.store(std::clamp(s.hifi_water_dark.load(), 0, 100) / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_pbr.store(s.hifi_pbr.load() ? 1.0f : 0.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_gamma.store(s.hifi_gamma.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_lift[0].store(s.hifi_lift_r.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_lift[1].store(s.hifi_lift_g.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_lift[2].store(s.hifi_lift_b.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_gain[0].store(s.hifi_gain_r.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_gain[1].store(s.hifi_gain_g.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_hifi_gain[2].store(s.hifi_gain_b.load() / 100.0f, std::memory_order_relaxed);
    rt64_jfg_shadows.store(active ? std::clamp(s.shadows.load(), 0, 100) / 100.0f : 0.0f, std::memory_order_relaxed);
    rt64_jfg_shadow_lights.store(std::clamp(s.shadow_lights.load(), 0, 4), std::memory_order_relaxed);
    rt64_jfg_shadow_size.store(std::clamp(s.shadow_size.load(), 128, 2048), std::memory_order_relaxed);
    rt64_jfg_level_ambient.store(active ? std::clamp(s.level_ambient.load(), 0, 199) / 100.0f : 1.0f, std::memory_order_relaxed);
    if (s.log.load()) log_object_lights();
    send_level_vertices();
    send_level_normals();
    // Every candidate light (id = its slot's address, so RT64 can match it with the last frame's for interpolation),
    // then the nearest to the camera up to the limit.
    struct Light {
        float d[10]; // x, y, z, radius, inner, r, g, b, id, flags (1 = casts no shadows, 2 = switched off: takes its painted glow away)
        float dist2;
        bool level;
    };
    static std::vector<Light> found, removers;
    found.clear();
    removers.clear();
    const uint32_t cam = ADDR_cameraActorArray + Camera::Size * (rd32(ADDR_cameraNo) & 3u);
    const float cx = Camera::PosX::get(cam), cy = Camera::PosY::get(cam), cz = Camera::PosZ::get(cam);
    auto add = [&](uint32_t id, float x, float y, float z, float radius, float inner, const float* colour, bool level,
                   bool shadows = true) {
        Light light;
        light.d[0] = x;
        light.d[1] = y;
        light.d[2] = z;
        light.d[3] = radius;
        light.d[4] = inner;
        for (uint32_t c = 0; c < 3; c++) light.d[5 + c] = colour[c];
        std::memcpy(&light.d[8], &id, 4);
        light.d[9] = shadows ? 0.0f : 1.0f;
        light.dist2 = (x - cx) * (x - cx) + (y - cy) * (y - cy) + (z - cz) * (z - cz);
        light.level = level;
        found.push_back(light);
    };

    const float level_strength = s.level_strength.load() / 100.0f;
    const uint32_t lights = rd32(ADDR_trackLights);
    const int32_t slots = (int32_t)rd32(ADDR_trackLightSlots);
    for (int32_t i = 0; valid_ptr(lights) && i < slots; i++) {
        const uint32_t l = lights + (uint32_t)i * TRACK_LIGHT_SIZE;
        const float radius = rdf(l + TRACK_LIGHT_RADIUS);
        if (radius <= 0.0f) continue;
        float colour[3];
        for (uint32_t c = 0; c < 3; c++) colour[c] = rd8(l + TRACK_LIGHT_FULL_COLOUR + c) / 255.0f * level_strength;
        float pos[3] = { rdf(l + TRACK_LIGHT_X), rdf(l + TRACK_LIGHT_X + 4), rdf(l + TRACK_LIGHT_X + 8) };
        float calm[5] = { colour[0], colour[1], colour[2], radius, rdf(l + TRACK_LIGHT_INNER) };
        calm_light(l, pos, calm, 5);
        for (uint32_t c = 0; c < 3; c++) colour[c] = calm[c];
        add(l, pos[0], pos[1], pos[2], calm[3], std::min(calm[4], calm[3]), colour, true);
    }

    // Mode 2: the object-only lights as well, sized as the game sizes a track light from an object light
    // (func_80020D84_21984: radius x 1.25, inner radius x 0.3, colour x intensity / 256); the radius scale and the
    // strength are settings.
    const float object_strength = s.object_strength.load() / 100.0f;
    const float object_radius = s.object_radius.load() / 100.0f;
    const uint32_t objects = rd32(ADDR_activeLights);
    const int32_t object_count = (int32_t)rd32(ADDR_activeLightCount);
    // In mode 1 too: a light switched off in the lighting tool still takes its painted glow away.
    for (int32_t i = 0; mode >= 1 && valid_ptr(objects) && i < object_count; i++) {
        const uint32_t l = rd32(objects + (uint32_t)i * 4);
        if (!valid_ptr(l) || !(rd8(l + OBJ_LIGHT_TYPE) & 0x40)) continue;
        // The level's own lights have 0x20 as well (torches 0x61, level 231's hut glow 0x70); the ones the game gives objects
        // don't (pickups' cyan 0x40, radius 200). Those light characters and objects only (flag 8), as in the game: on the
        // level they turned walls and floors cyan round every ammo pickup (owner, 2026-12-11, level 168: "why do these weapon
        // pickups emit a bluelight?"), and the pickups, which the game draws unlit, still need their own to show bright.
        // Types checked in levels 10 12 39 47 92 168 231.
        const bool objects_only = !(rd8(l + OBJ_LIGHT_TYPE) & 0x20);
        uint32_t intensity = rd8(l + OBJ_LIGHT_COLOUR + 3);
        float radius = rdf(l + OBJ_LIGHT_RADIUS);
        float x = rdf(l + OBJ_LIGHT_POS), y = rdf(l + OBJ_LIGHT_POS + 4), z = rdf(l + OBJ_LIGHT_POS + 8);
        const LightOverride* own = lighting_override_for(l);
        float rgb[3]; // its colour (0-255), which the game animates for flames
        for (uint32_t c = 0; c < 3; c++) rgb[c] = (float)rd8(l + OBJ_LIGHT_COLOUR + c);
        // Steady (the lighting tool, for this light or every one): the game's own flicker off, at the light's average
        // colour, brightness and size over the last few seconds (kept per light; a light at another spot, as in another
        // level, starts again).
        if ((own && own->steady) || s.steady_all.load()) {
            if (g_steady.size() > 1024) g_steady.clear();
            auto it = g_steady.find(l);
            if (it == g_steady.end() || it->second.x != x || it->second.y != y || it->second.z != z) {
                it = g_steady.insert_or_assign(l, SteadyAverage{ x, y, z, (float)intensity, radius, { rgb[0], rgb[1], rgb[2] } }).first;
            }
            SteadyAverage& a = it->second;
            a.intensity += ((float)intensity - a.intensity) * 0.02f;
            a.radius += (radius - a.radius) * 0.02f;
            for (uint32_t c = 0; c < 3; c++) {
                a.rgb[c] += (rgb[c] - a.rgb[c]) * 0.02f;
                rgb[c] = a.rgb[c];
            }
            intensity = (uint32_t)std::lround(a.intensity);
            radius = a.radius;
        }
        else {
            float calm[5] = { rgb[0], rgb[1], rgb[2], (float)intensity, radius };
            float pos[3] = { x, y, z };
            calm_light(l, pos, calm, 5);
            x = pos[0];
            y = pos[1];
            z = pos[2];
            for (uint32_t c = 0; c < 3; c++) rgb[c] = calm[c];
            intensity = (uint32_t)std::lround(std::max(calm[3], 0.0f));
            radius = calm[4];
        }
        if (intensity == 0 || radius <= 0.0f) continue;
        float colour[3];
        for (uint32_t c = 0; c < 3; c++) colour[c] = rgb[c] * intensity / 256.0f / 255.0f * object_strength;
        // As the lighting tool changed it: off, another colour (at the light's own brightness), brighter or dimmer,
        // larger or smaller, flickering.
        if (const LightOverride* o = own) {
            if (!o->on || o->radius <= 0) { // reach 0 is off too
                // Switched off: the glow the level has painted in around it goes too, in its own colour and over the
                // reach the game gives it (as the light would have).
                const float off = std::clamp(s.off_glow.load(), 0, 200) / 100.0f;
                float own_colour[3];
                for (uint32_t c = 0; c < 3; c++) own_colour[c] = rgb[c] * intensity / 256.0f / 255.0f * off;
                const size_t before = found.size();
                if (off > 0.0f) add(l, x, y, z, radius * object_radius, radius * 0.3f, own_colour, false, false);
                if (found.size() > before) {
                    removers.push_back(found.back());
                    found.pop_back();
                }
                continue;
            }
            if (o->recolour) {
                const float level = (float)intensity / 256.0f * object_strength;
                colour[0] = o->r / 255.0f * level;
                colour[1] = o->g / 255.0f * level;
                colour[2] = o->b / 255.0f * level;
            }
            const float scale = o->intensity / 100.0f * lighting_flicker(l, o->flicker, o->flicker_speed);
            for (uint32_t c = 0; c < 3; c++) colour[c] *= scale;
            radius *= o->radius / 100.0f;
        }
        if (mode < 2) continue;
        const size_t before_add = found.size();
        add(l, x, y, z, radius * object_radius, radius * 0.3f, colour, false, own == nullptr || own->shadows);
        // Held steady: flag 4 tells High Fidelity to leave it out of its fire flicker too.
        if (found.size() > before_add && ((own && own->steady) || s.steady_all.load())) found.back().d[9] = (float)((int)found.back().d[9] | 4);
        if (found.size() > before_add && objects_only) found.back().d[9] = (float)((int)found.back().d[9] | 8);
    }

    // The lights placed with the lighting tool (pulsing while the tool shows which one is selected).
    const std::vector<PlacedLight>& placed = lighting_placed_lights();
    int placed_sent = 0;
    for (size_t i = 0; mode >= 1 && i < placed.size(); i++) {
        const PlacedLight& p = placed[i];
        if (!p.on || p.radius <= 0) continue;
        float scale = p.intensity / 100.0f * lighting_flicker(0xC0DE0000u + (uint32_t)i, p.flicker, p.flicker_speed);
        if (lighting_pulse_light() == (int)i) scale *= 0.6f + 0.4f * std::sin(g_tick_count * 0.25f);
        const float colour[3] = { p.r / 255.0f * scale, p.g / 255.0f * scale, p.b / 255.0f * scale };
        add(0xC0DE0000u + (uint32_t)i, p.x, p.y, p.z, (float)p.radius, p.radius * std::clamp(p.inner, 0, 95) / 100.0f, colour, false,
            p.shadows);
        placed_sent++;
    }
    // Lights where the level's emission-mapped textures are (the lighting tool's Surfaces tab).
    const std::vector<PlacedLight>& emitted = lighting_emission_lights();
    for (size_t i = 0; mode >= 1 && i < emitted.size(); i++) {
        const PlacedLight& p = emitted[i];
        const float scale = p.intensity / 100.0f;
        const float colour[3] = { p.r / 255.0f * scale, p.g / 255.0f * scale, p.b / 255.0f * scale };
        add(0xE0000000u + (uint32_t)i, p.x, p.y, p.z, (float)p.radius, p.radius * std::clamp(p.inner, 0, 95) / 100.0f, colour, false,
            p.shadows);
        placed_sent++;
    }
    s.sent_placed_lights = placed_sent;

    // Only a light that has stayed put for a moment casts shadows: a rocket's or an explosion's light (moving, or there
    // for a few frames) would throw the nearby models' hard shadows across the level, flashing. A flame's light
    // jitters around where it settled and drops out for a frame now and then (no brightness), so that doesn't count as
    // moving (id: the light's slot, so a slot used again somewhere else starts again).
    {
        struct Still { float x, y, z; int ticks, unseen; };
        static std::unordered_map<uint32_t, Still> still;
        const int StillTicks = 20, ForgetTicks = 30; // game frames
        const float Wander = 24.0f; // units from where it settled
        for (auto& [id, s] : still) s.unseen++;
        for (Light& light : found) {
            uint32_t id;
            std::memcpy(&id, &light.d[8], 4);
            auto it = still.find(id);
            if (it == still.end() || std::fabs(it->second.x - light.d[0]) + std::fabs(it->second.y - light.d[1]) + std::fabs(it->second.z - light.d[2]) > Wander) {
                it = still.insert_or_assign(id, Still{ light.d[0], light.d[1], light.d[2], 0, 0 }).first;
            }
            Still& s = it->second;
            s.unseen = 0;
            s.ticks = std::min(s.ticks + 1, StillTicks);
            if (s.ticks < StillTicks) light.d[9] = (float)((int)light.d[9] | 1);
        }
        for (auto it = still.begin(); it != still.end();) {
            it = (it->second.unseen > ForgetTicks) ? still.erase(it) : std::next(it);
        }
    }

    const size_t max_lights = (size_t)std::clamp(s.max_lights.load(), 0, (int)MAX_FRAME_LIGHTS);
    // Nearest first (RT64 gives the first ones that cast shadows a shadow map).
    std::sort(found.begin(), found.end(), [](const Light& a, const Light& b) { return a.dist2 < b.dist2; });
    if (found.size() > max_lights) found.resize(max_lights);
    float data[(MAX_FRAME_LIGHTS + MAX_REMOVERS) * 10];
    int level_lights = 0;
    for (size_t i = 0; i < found.size(); i++) {
        std::memcpy(&data[i * 10], found[i].d, sizeof(found[i].d));
        level_lights += found[i].level ? 1 : 0;
    }
    s.sent_level_lights = level_lights;
    s.sent_object_lights = (int)found.size() - level_lights;
    // The switched-off lights after them, nearest first (flag 2).
    std::sort(removers.begin(), removers.end(), [](const Light& a, const Light& b) { return a.dist2 < b.dist2; });
    size_t sent = found.size();
    for (size_t i = 0; i < removers.size() && i < MAX_REMOVERS; i++, sent++) {
        removers[i].d[9] = 2.0f;
        std::memcpy(&data[sent * 10], removers[i].d, sizeof(removers[i].d));
    }
    rt64_jfg_frame_lights((uint32_t)ctx->r4 & RDRAM_MASK, data, (uint32_t)sent);

    // The camera (for the shine), placed on in-between frames as the lights are, and the settings the shaders take.
    // [1]: where the camera looks, a little ahead (the directional light's shadows are made around it).
    const float heading = -angle_from_s16(Camera::Yaw::get(cam)), pitch_cam = angle_from_s16(Camera::Pitch::get(cam));
    const float ahead = s.sun_shadow_area.load() * 0.6f;
    float points[10] = { cx, cy, cz, 0.0f, 0.0f,
                         cx + std::sin(heading) * std::cos(pitch_cam) * ahead, cy - std::sin(pitch_cam) * ahead,
                         cz + std::cos(heading) * std::cos(pitch_cam) * ahead, 0.0f, 0.0f };
    const uint32_t camera_id = 0xCA3E7A00u, focus_id = 0xCA3E7A01u;
    std::memcpy(&points[4], &camera_id, 4);
    std::memcpy(&points[9], &focus_id, 4);
    rt64_jfg_frame_points((uint32_t)ctx->r4 & RDRAM_MASK, points, 2);
    const bool on = mode > 0;
    const float yaw = s.sun_yaw.load() * 3.14159265f / 180.0f, pitch = s.sun_pitch.load() * 3.14159265f / 180.0f;
    const float sun = s.sun_intensity.load() / 100.0f;
    float params[40] = {};
    params[0] = std::cos(pitch) * std::sin(yaw);
    params[1] = std::sin(pitch);
    params[2] = std::cos(pitch) * std::cos(yaw);
    params[3] = (on && s.sun.load()) ? 1.0f : 0.0f;
    params[4] = s.sun_r.load() / 255.0f * sun;
    params[5] = s.sun_g.load() / 255.0f * sun;
    params[6] = s.sun_b.load() / 255.0f * sun;
    params[7] = std::clamp(s.sun_characters.load(), 0, 200) / 100.0f;
    params[8] = on ? s.detail.load() / 10.0f : 0.0f;
    params[9] = on ? s.shine.load() / 100.0f : 0.0f;
    params[10] = (float)std::clamp(s.sharpness.load(), 1, 256);
    params[11] = std::clamp(s.glow_shadow.load(), 0, 100) / 100.0f;
    params[12] = std::clamp(s.detail_characters.load(), 0, 200) / 100.0f;
    params[13] = s.sun_shadows.load() ? 1.0f : 0.0f;
    params[14] = (float)std::clamp(s.sun_shadow_area.load(), 250, 8000);
    // High Fidelity's materials count whatever the level's own map settings say (JFG_HIFI_MATERIALS=0 for comparing).
    static const char* const hifi_materials_env = std::getenv("JFG_HIFI_MATERIALS");
    const bool hifi_maps = on && hifi_active() && s.hifi_materials.load() && (hifi_materials_env == nullptr || std::atoi(hifi_materials_env) != 0);
    params[15] = hifi_maps ? std::clamp(s.hifi_normals.load(), 0, 200) / 100.0f : (on && s.normal_maps.load()) ? std::clamp(s.normal_strength.load(), 0, 200) / 100.0f : 0.0f;
    params[16] = s.smooth_surfaces.load() ? 1.0f : 0.0f;
    params[17] = on ? s.shine_characters.load() / 100.0f : 0.0f;
    params[18] = (float)std::clamp(s.sharpness_characters.load(), 1, 256);
    params[19] = (on && s.emission_maps.load()) ? std::clamp(s.glow.load(), 0, 200) / 100.0f : 0.0f;
    params[20] = hifi_maps ? 1.0f : (on && s.specular_maps.load()) ? std::clamp(s.specular_strength.load(), 0, 200) / 100.0f : 0.0f;
    params[21] = on ? std::clamp(s.light_tint.load(), 0, 100) / 100.0f : 0.0f;
    params[22] = (float)std::clamp((on && hifi_active()) ? s.hifi_light_size.load() : s.ray_light_size.load(), 0, 100);
    params[23] = std::clamp(s.ray_sun_softness.load(), 0, 100) / 10.0f * 3.14159265f / 180.0f;
    params[24] = s.ray_ao.load() ? (float)std::clamp(s.ray_ao_reach.load(), 5, 500) : 0.0f;
    params[25] = std::clamp(s.ray_ao_strength.load(), 0, 200) / 100.0f;
    params[26] = std::clamp(s.ray_sky.load(), 0, 200) / 100.0f;
    params[27] = (float)std::clamp(s.ray_sky_reach.load(), 200, 20000);
    // High Fidelity's indirect light from High up (the quality preset).
    const bool hifi_gi = on && hifi_active() && s.hifi_gi.load() && (hifi_quality() >= 2);
    params[28] = s.ray_gi.load() ? std::clamp(s.ray_gi_strength.load(), 0, 400) / 100.0f : (hifi_gi ? 1.0f : 0.0f);
    // High Fidelity's sky light comes through the probes, so they reach further at the cost of fine detail.
    params[29] = (float)std::clamp((hifi_gi && !s.ray_gi.load()) ? std::max(s.ray_gi_spacing.load(), 200) : s.ray_gi_spacing.load(), 32, 400);
    params[30] = std::clamp(s.ray_sky_light.load(), 0, 400) / 100.0f;
    params[32] = std::clamp(s.sky_r.load(), 0, 255) / 255.0f;
    params[33] = std::clamp(s.sky_g.load(), 0, 255) / 255.0f;
    params[34] = std::clamp(s.sky_b.load(), 0, 255) / 255.0f;
    params[35] = std::clamp(s.ray_reflect.load(), 0, 200) / 100.0f;
    params[36] = std::clamp(s.ray_reflect_water.load(), 0, 200) / 100.0f;
    params[37] = (s.ray_shadows.load() || (on && hifi_active())) ? 1.0f : 0.0f; // with ray tracing on; else the shadow maps
    rt64_jfg_lighting_params(params, 40);
    rt64_jfg_frame_objects((uint32_t)ctx->r4 & RDRAM_MASK, g_object_ranges.data(), (uint32_t)(g_object_ranges.size() / 3),
                           g_object_normals.data(), (uint32_t)g_object_normals.size(), g_object_lights.data(),
                           (uint32_t)(g_object_lights.size() / OBJECT_LIGHT_FLOATS));
    g_object_ranges.clear();
    g_object_normals.clear();
    g_object_lights.clear();
}

// lightSingleLight, lightTwoLights and lightMultiLight (called by lightObject; their wrappers, below): they write a model's vertex
// colours from the lights near it. Returns non-zero to skip them; the model then keeps whatever its vertex colours
// held before (lightEnviroMap, the shiny models' texture coordinates, still runs).
extern "C" int jfg_object_light(void) {
    const LightingSettings& s = lighting_settings();
    return (s.no_object_lighting.load() || (s.characters.load() && lighting_active())) ? 1 : 0;
}

// trackLightAsm(track, light, visible), from its wrapper (below). Returns non-zero to skip it.
extern "C" int jfg_track_light(uint8_t* rdram_, recomp_context* ctx) {
    g_rdram = rdram_;
    const LightingSettings& s = lighting_settings();
    if (s.log.load()) log_light((uint32_t)ctx->r5);
    return (s.no_game_lighting.load() || (s.mode.load() > 0 && lighting_active())) ? 1 : 0;
}

} // namespace jfg

// --- wrappers (tools/wrapped_funcs.txt): the game's own lighting, left out while ours replaces it ---------------------
JFG_WRAP(trackLightAsm) {
    if (jfg::jfg_track_light(rdram, ctx)) return;
    trackLightAsm_orig(rdram, ctx);
}

JFG_WRAP(lightObject) {
    jfg::jfg_light_object(rdram, ctx);
    lightObject_orig(rdram, ctx);
}

JFG_WRAP(lightSingleLight) {
    if (jfg::jfg_object_light()) return;
    lightSingleLight_orig(rdram, ctx);
}

JFG_WRAP(lightTwoLights) {
    if (jfg::jfg_object_light()) return;
    lightTwoLights_orig(rdram, ctx);
}

JFG_WRAP(lightMultiLight) {
    if (jfg::jfg_object_light()) return;
    lightMultiLight_orig(rdram, ctx);
}

// camlightDraw(gfx, mtx, vertices): the game's glows round lights, and its sun: a glare sprite, lens-flare streaks and a
// wash of colour over the screen. High Fidelity draws its own sun (the sky's disc, bloom, the light itself), so the game's
// sun glare is left out: its camlights (flag 0x20: a direction, not a place; the level's lensflare object) count as hidden
// for the draw (visibility, byte 7, is 0) and get their visibility back after it. Lamps' and objects' glows stay.
JFG_WRAP(camlightDraw) {
    jfg::g_rdram = rdram;
    constexpr uint32_t CamLights = 0x800F5B60, Size = 0x50, Count = 50; // sCamLights (camlight.c)
    uint8_t seen[Count];
    bool hid = false;
    if (jfg::hifi_active()) {
        for (uint32_t i = 0; i < Count; i++) {
            const uint32_t light = CamLights + i * Size;
            seen[i] = jfg::rd8(light + 7);
            if ((jfg::rd8(light + 6) & 0x20) != 0) {
                // Where the game puts its sun (pitch, yaw: 0x10000 a turn), once a level, to set High Fidelity's by.
                static uint32_t logged = 0xFFFFFFFFu;
                const uint32_t angles = ((uint32_t)jfg::rd16(light) << 16) | jfg::rd16(light + 2);
                if (angles != logged) {
                    logged = angles;
                    std::fprintf(stderr, "[hifi] the game's sun glare left out: angles %.1f, %.1f degrees\n",
                        (int16_t)jfg::rd16(light) * 360.0f / 65536.0f, (int16_t)jfg::rd16(light + 2) * 360.0f / 65536.0f);
                }

                jfg::wr8(light + 7, 0);
                hid = true;
            }
        }
    }

    camlightDraw_orig(rdram, ctx);
    if (hid) {
        for (uint32_t i = 0; i < Count; i++) {
            jfg::wr8(CamLights + i * Size + 7, seen[i]);
        }
    }
}
