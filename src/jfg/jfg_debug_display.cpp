// Jet Force Gemini port: the port's own debug display, and moving the hero by numbers.
//
// The display takes the place of the game's own debug box (debugMenuEnable: the level's name, the hero's position in
// whole numbers and three free-memory figures, in the game's pixel font at the bottom right). It is drawn like the
// port's other on-screen notes (jfg_tick.cpp), in the bottom left corner, and holds what a tester needs to report a
// spot or a bug: the level, where the hero stands and which way it faces, how fast it moves, its state and animation
// (the numbers JFG_DEBUG_PLAYER logs), the level's floor and water under it, the view, the tick and the free memory.
// F10 > Cheats > Debug display switches it (F9: the Cheats tab), saved with the options; JFG_DEBUG_DISPLAY=1 shows it
// for one run without saving anything.
//
// Moving the hero: hero_place() puts a hero at a position, and turns it, the way JFG_DEBUG_TELEPORT always did (the
// position, and the copy of it the hero's code measures its speed from). F10 > Tools > Move Hero and F9's Level warp
// tab take the numbers; move_hero() is what their Go does.
//
// A spot as text is "level,x,y,z,yaw", the yaw in the game's units (65536 a turn, signed, as JFG_DEBUG_PLAYER logs
// it): what Copy puts on the clipboard and Paste reads. JFG_DEBUG_TELEPORT takes the same x,y,z,yaw after its seconds.
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "imgui/imgui.h"
#include "jfg_fields.h"
#include "jfg_game.h"
#include "jfg_options.h"
#include "jfg_port.h"

namespace jfg {

namespace {
constexpr uint32_t ADDR_track = 0x800A0D60;    // Track*, the level's geometry (as jfg_collision.cpp)
constexpr uint32_t ADDR_poolFree = 0x800FDD98; // s32[]: bytes free in each of the game's memory pools; its own box
                                               // shows the first three ("FREE 0", 1, 2)
constexpr uint32_t GROUP_WATER = 0x2000;       // TrackBatch::Flags: a water surface (as jfg_collision.cpp)
constexpr uint32_t GROUP_NO_COLLISION = 0x880; // ... batches the game's collision always leaves out
constexpr uint8_t FACE_NO_COLLISION = 0x80;    // TrackFace::Flags
constexpr float FEET_SLACK = 10.0f;            // a floor this far above the feet is still the one stood on
constexpr float STAND_ABOVE = 5.0f;            // a hero is put this far above a floor: put exactly on it, it can count as
                                               // under it (the teleports that have worked stood about this high)

float to_degrees(float radians) { return radians * (180.0f / PI_F); }

// The level's own upward-facing surfaces over (x, z): the solid ones a hero can stand on, and water. Read straight
// from the level's geometry the way the game's own height lookup goes through it (get_heights in jfg_collision.cpp):
// the segments whose bounds hold the point, their batches and faces, each face's plane for which way it faces. The
// height is the face's own at that point (as JFG_DEBUG_FLOORS works it out). Nothing is called and nothing written,
// so it can run every tick. Platforms, bridges and other objects are not part of the level's geometry.
void surfaces_at(float x, float z, std::vector<float>& solid, std::vector<float>& water) {
    const uint32_t track = rd32(ADDR_track);
    if (!valid_ptr(track) || !std::isfinite(x) || !std::isfinite(z)) return;
    const uint32_t segs = Track::Segments::get(track), bounds = Track::Bounds::get(track);
    const int nseg = Track::SegmentCount::get(track);
    if (!valid_ptr(segs) || !valid_ptr(bounds) || nseg <= 0) return;
    // Every address is checked before it is read, and the faces looked at are counted: this runs every tick, also in
    // a tick where a level is on its way out and these tables may be anything.
    int faces_left = 400000;
    for (int i = 0; i < nseg; i++) {
        const uint32_t b = bounds + TrackBounds::Size * i;
        if (!valid_ptr(b) || !valid_ptr(segs + TrackSegment::Size * i)) break;
        if (x < TrackBounds::MinX::get(b) - 4 || x > TrackBounds::MaxX::get(b) + 4 ||
            z < TrackBounds::MinZ::get(b) - 4 || z > TrackBounds::MaxZ::get(b) + 4) continue;
        const uint32_t seg = segs + TrackSegment::Size * i;
        const uint32_t verts = TrackSegment::Verts::get(seg), faces = TrackSegment::Faces::get(seg), batches = TrackSegment::Batches::get(seg);
        const uint32_t info = TrackSegment::PolyInfo::get(seg), planes = TrackSegment::Planes::get(seg);
        const int nb = TrackSegment::BatchCount::get(seg);
        if (!valid_ptr(verts) || !valid_ptr(faces) || !valid_ptr(batches) || !valid_ptr(info) || !valid_ptr(planes)) continue;
        for (int bi = 0; bi < nb; bi++) {
            const uint32_t bt = batches + TrackBatch::Size * bi;
            if (!valid_ptr(bt + TrackBatch::Size)) break;
            const uint32_t flags = TrackBatch::Flags::get(bt);
            const bool is_water = (flags & GROUP_WATER) != 0;
            if (!is_water && (flags & GROUP_NO_COLLISION) != 0) continue;
            const int vo = TrackBatch::VertOffset::get(bt), fo = TrackBatch::FaceOffset::get(bt);
            const int fn = TrackBatch::FaceOffset::get(bt + TrackBatch::Size); // the next batch's
            if (vo < 0 || fo < 0) continue;
            for (int f = fo; f < fn; f++) {
                const uint32_t face = faces + TrackFace::Size * f;
                if (--faces_left < 0) return;
                if (!valid_ptr(face) || !valid_ptr(info + TrackPolyInfo::Size * f)) break;
                if (!is_water && (TrackFace::Flags::get(face) & FACE_NO_COLLISION) != 0) continue;
                uint32_t v[3];
                float px[3], pz[3];
                bool readable = true;
                for (int k = 0; k < 3; k++) {
                    v[k] = verts + TrackVertex::Size * (vo + TrackFace::Vertex::get(face, k));
                    if (!valid_ptr(v[k])) { readable = false; break; }
                    px[k] = (float)TrackVertex::X::get(v[k]); pz[k] = (float)TrackVertex::Z::get(v[k]);
                }
                if (!readable) continue;
                if (x < std::min({ px[0], px[1], px[2] }) || x > std::max({ px[0], px[1], px[2] }) ||
                    z < std::min({ pz[0], pz[1], pz[2] }) || z > std::max({ pz[0], pz[1], pz[2] })) continue;
                const float d = (pz[1] - pz[2]) * (px[0] - px[2]) + (px[2] - px[1]) * (pz[0] - pz[2]);
                if (std::fabs(d) < 1e-3f) continue; // upright: no height of its own here
                const float w0 = ((pz[1] - pz[2]) * (x - px[2]) + (px[2] - px[1]) * (z - pz[2])) / d;
                const float w1 = ((pz[2] - pz[0]) * (x - px[2]) + (px[0] - px[2]) * (z - pz[2])) / d;
                const float w2 = 1.0f - w0 - w1;
                if (w0 < 0.0f || w1 < 0.0f || w2 < 0.0f) continue;
                const uint32_t plane = planes + TrackPlane::Size * TrackPolyInfo::Plane::get(info + TrackPolyInfo::Size * f);
                if (!valid_ptr(plane) || !(TrackPlane::NY::get(plane) > 0.0f)) continue; // a ceiling's underside
                const float y = w0 * (float)TrackVertex::Y::get(v[0]) + w1 * (float)TrackVertex::Y::get(v[1]) + w2 * (float)TrackVertex::Y::get(v[2]);
                (is_water ? water : solid).push_back(y);
            }
        }
    }
}

// What is under something standing at (x, y, z): the highest solid floor not above it (FEET_SLACK allowed), and the
// water surface nearest over that floor, if any.
struct Under {
    bool floor = false, water = false;
    float floor_y = 0, water_y = 0;
};
Under under_point(float x, float y, float z) {
    std::vector<float> solid, water;
    surfaces_at(x, z, solid, water);
    Under u;
    for (float s : solid) {
        if (s <= y + FEET_SLACK && (!u.floor || s > u.floor_y)) { u.floor = true; u.floor_y = s; }
    }
    for (float w : water) {
        if (u.floor && w < u.floor_y) continue;
        if (!u.water || w < u.water_y) { u.water = true; u.water_y = w; }
    }
    return u;
}

// What the display shows, read once a tick on the game thread (debug_display_tick) and drawn from in the same tick.
struct Shown {
    int level = -1, entrance = 0, mode = 0, pause = 0, frames = 0, character = -1;
    uint32_t tick = 0;
    bool hero = false;         // a hero is in play; the fields up to `under` are its
    float x = 0, y = 0, z = 0;
    int yaw = 0;               // the game's units, signed as JFG_DEBUG_PLAYER logs it
    int state = -1, anim = 0, segment = 0;
    bool speed = false;        // the same hero stood in the same level a tick ago: the speeds mean something
    float speed_flat = 0, speed_up = 0; // units a second, over the last tick
    Under under;
    float cam_x = 0, cam_y = 0, cam_z = 0;
    float cam_yaw = 0, cam_pitch = 0;   // degrees; the yaw as a hero's (see debug_display_tick)
    int pool_free[3] = {};
};
Shown g_shown;
bool g_placed = false; // hero_place moved the hero since the last tick: that jump is not a speed

// printf into a string.
std::string fmt_text(const char* fmt, ...) {
    char buf[200];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    return buf;
}
} // namespace

bool debug_display_on() {
    static const bool forced = std::getenv("JFG_DEBUG_DISPLAY") != nullptr; // tests: on for this run, nothing saved
    return g.show_debug || forced;
}

// --- a spot ----------------------------------------------------------------------------------------------------------
float yaw_degrees(int yaw) { return (float)(int16_t)yaw * (180.0f / 32768.0f); }
int yaw_units(float degrees) {
    // Any number of turns either way ends up as the same 16-bit angle.
    const double turns = (double)degrees / 360.0;
    return (int)(int16_t)(uint16_t)(int64_t)std::llround((turns - std::floor(turns)) * 65536.0);
}

HeroSpot hero_spot(recomp_context* ctx) {
    HeroSpot s;
    if (g_rdram == nullptr) return s;
    s.level = (int16_t)rd16(ADDR_currentLevel);
    const uint32_t obj = player_object(ctx);
    if (obj == 0) return s;
    s.valid = true;
    s.x = Obj::PosX::get(obj); s.y = Obj::PosY::get(obj); s.z = Obj::PosZ::get(obj);
    s.yaw = (int16_t)Obj::Yaw::get(obj);
    return s;
}

std::string hero_spot_text(const HeroSpot& s) {
    return fmt_text("%d,%.1f,%.1f,%.1f,%d", s.level, s.x, s.y, s.z, s.yaw);
}

// "level,x,y,z,yaw" as hero_spot_text writes it, with spaces allowed round the numbers and anything after them
// ignored (a line pasted out of a report).
bool parse_hero_spot(const char* text, HeroSpot& s) {
    int level = 0, yaw = 0;
    float x = 0, y = 0, z = 0;
    if (text == nullptr || std::sscanf(text, " %d , %f , %f , %f , %d", &level, &x, &y, &z, &yaw) != 5) return false;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || level < 0) return false;
    s.valid = true;
    s.level = level; s.x = x; s.y = y; s.z = z;
    s.yaw = (int16_t)yaw;
    return true;
}

// --- moving the hero -------------------------------------------------------------------------------------------------
// Puts a hero's object (one from the game's player list: its data is PlayerData) at a position and, with yaw given,
// turns it. The hero's code works out its speed each tick from how far it got since the position it keeps in its own
// data, so that copy moves along: left behind, the jump would count as a huge speed. Its facing is written back every
// tick from the copies its code keeps, so they turn with the object (as everywhere the port turns a hero,
// jfg_controls.cpp). The game's collision then takes it from there: a hero put well above a floor hangs in the air,
// one put under the floor is sent back to the level's start (JFG_DEBUG_FLOORS, or the display's Floor line, give a
// height to stand at).
void hero_place(uint32_t obj, float x, float y, float z, const uint16_t* yaw) {
    if (!valid_ptr(obj)) return;
    const uint32_t data = Obj::Data::get(obj);
    Obj::PosX::set(obj, x); Obj::PosY::set(obj, y); Obj::PosZ::set(obj, z);
    if (valid_ptr(data)) { PlayerData::SavedX::set(data, x); PlayerData::SavedY::set(data, y); PlayerData::SavedZ::set(data, z); }
    if (yaw != nullptr) {
        Obj::Yaw::set(obj, *yaw);
        if (valid_ptr(data)) {
            PlayerData::BodyYawCopy::set(data, *yaw); PlayerData::BodyYaw::set(data, *yaw); PlayerData::BodyYawCopy2::set(data, *yaw);
            PlayerData::AimYaw::set(data, *yaw); PlayerData::AimYawCopy::set(data, *yaw);
        }
        // The dual-stick camera starts again behind the hero, looking the way it now faces (a move of some distance
        // does that by itself; a turn on the spot would leave the view where it was).
        g_cam.face_reset = true;
    }
    g_placed = true;
}

// The level's floor at (x, z) for a hero to be put on: the highest one not above near_y, else the lowest one above it.
// stand_y is the height to put the hero at, a little above it.
bool standing_floor(float x, float z, float near_y, float& floor_y, float& stand_y) {
    if (g_rdram == nullptr) return false;
    std::vector<float> solid, water;
    surfaces_at(x, z, solid, water);
    bool below = false, above = false;
    float best_below = 0, best_above = 0;
    for (float s : solid) {
        if (s <= near_y + FEET_SLACK) { if (!below || s > best_below) { below = true; best_below = s; } }
        else if (!above || s < best_above) { above = true; best_above = s; }
    }
    if (!below && !above) return false;
    floor_y = below ? best_below : best_above;
    stand_y = floor_y + STAND_ABOVE;
    return true;
}

// Go, in the tools: the first player's hero to a spot. level -1: wherever it is; else the spot is one of that level
// (a pasted line) and the hero only goes there while that level is the one in play.
MoveResult move_hero(recomp_context* ctx, int level, float x, float y, float z, float yaw_in_degrees) {
    if (g_rdram == nullptr) return { false, "No game is running." };
    const int here = (int16_t)rd16(ADDR_currentLevel);
    const uint32_t obj = player_object(ctx);
    if (obj == 0) return { false, "No hero is in play: nothing moved." };
    if (level >= 0 && level != here) {
        return { false, fmt_text("That spot is in level %d and this is level %d: go there first (Level Warp), then Go again.", level, here) };
    }
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(yaw_in_degrees)) return { false, "Not a position." };
    const uint16_t yaw = (uint16_t)yaw_units(yaw_in_degrees);
    hero_place(obj, x, y, z, &yaw);
    std::fprintf(stderr, "[jfg] debug: hero moved to %.1f %.1f %.1f yaw %d (level %d)\n", x, y, z, (int)(int16_t)yaw, here);
    return { true, fmt_text("Moved to x %.1f  y %.1f  z %.1f, yaw %.2f deg (game %d).", x, y, z, yaw_degrees(yaw), (int)(int16_t)yaw) };
}

// --- the display -----------------------------------------------------------------------------------------------------
// Game thread, start of every tick, before the game gets its own camera back (jfg_camera_restore): the camera still
// holds the view the last frame was drawn with, the dual-stick or fly camera's included.
void debug_display_tick(recomp_context* ctx) {
    static uint32_t last_obj = 0;
    static int last_level = -1, last_frames = 0;
    static float last_x = 0, last_y = 0, last_z = 0;
    if (!debug_display_on() || g_rdram == nullptr) { last_obj = 0; return; }
    Shown s;
    s.level = (int16_t)rd16(ADDR_currentLevel);
    s.entrance = (int16_t)rd16(ADDR_currentEntrance);
    s.mode = (int)rd32(ADDR_mainGameMode);
    s.pause = (int8_t)rd8(ADDR_pauseMode);
    s.frames = (int)rd32(ADDR_delayDat);
    s.character = (int16_t)rd16(ADDR_currentCharacter);
    s.tick = g_tick_count;
    for (int i = 0; i < 3; i++) s.pool_free[i] = (int32_t)rd32(ADDR_poolFree + 4u * i);

    // The camera looks along (sin h cos p, -sin p, cos h cos p), h being minus its yaw field and p its pitch (positive
    // looks down), as the fly camera reads it. A hero faces along its yaw plus half a turn (jfg_move_scale), so the
    // camera's yaw is shown the hero's way round: the same number as the hero's when it looks the way the hero faces.
    const uint32_t cam = ADDR_cameraActorArray + Camera::Size * (rd32(ADDR_cameraNo) & 3u);
    s.cam_x = Camera::PosX::get(cam); s.cam_y = Camera::PosY::get(cam); s.cam_z = Camera::PosZ::get(cam);
    s.cam_yaw = to_degrees(wrap_angle(-angle_from_s16(Camera::Yaw::get(cam)) - PI_F));
    s.cam_pitch = to_degrees(angle_from_s16(Camera::Pitch::get(cam)));

    const uint32_t obj = player_object(ctx);
    if (obj != 0) {
        const uint32_t data = Obj::Data::get(obj);
        s.hero = true;
        s.x = Obj::PosX::get(obj); s.y = Obj::PosY::get(obj); s.z = Obj::PosZ::get(obj);
        s.yaw = (int16_t)Obj::Yaw::get(obj);
        s.state = valid_ptr(data) ? PlayerData::State::get(data) : -1;
        s.anim = Obj::Anim::get(obj);
        s.segment = Obj::Segment::get(obj);
        // Speed: how far it got over the last tick, which simulated last_frames sixtieths of a second. (The object's
        // own velocity is the game's idea of it, without what Movement Speed and Sprint add: jfg_move_scale.)
        if (obj == last_obj && s.level == last_level && last_frames > 0 && !g_placed) {
            const float per_second = 60.0f / (float)last_frames;
            const float dx = s.x - last_x, dz = s.z - last_z;
            s.speed = true;
            s.speed_flat = std::sqrt(dx * dx + dz * dz) * per_second;
            s.speed_up = (s.y - last_y) * per_second;
        }
        s.under = under_point(s.x, s.y, s.z);
        last_x = s.x; last_y = s.y; last_z = s.z;
    }
    last_obj = obj;
    last_level = s.level;
    last_frames = s.frames;
    g_placed = false;
    g_shown = s;
}

// In a UI frame (jfg_debug_frame): a panel in the bottom left corner, a label and its values on each line. Sized from
// the window's height like the corner notes, a little smaller: it is ten lines, they are one each.
void draw_debug_display() {
    const Shown& s = g_shown;
    struct Row { const char* label; std::string text; };
    std::vector<Row> rows;
    load_level_names();
    {
        std::string text = std::to_string(s.level);
        if (s.level >= 0 && s.level < (int)g_level_names.size()) text += ": " + g_level_names[s.level];
        rows.push_back({ "Level", text + fmt_text("   entrance %d", s.entrance) });
    }
    if (s.hero) {
        rows.push_back({ "Pos", fmt_text("x %.1f   y %.1f   z %.1f", s.x, s.y, s.z) });
        rows.push_back({ "Yaw", fmt_text("%.1f deg   (game %d)", yaw_degrees(s.yaw), s.yaw) });
        rows.push_back({ "Speed", s.speed ? fmt_text("%.1f flat   %+.1f up   (units a second)", s.speed_flat, s.speed_up) : std::string("-") });
        const char* name = (s.character >= 0 && s.character < 3) ? character_names[s.character] : "?";
        rows.push_back({ "Hero", (s.state >= 0 ? fmt_text("%s   state %d   anim %d", name, s.state, s.anim) : fmt_text("%s   anim %d", name, s.anim)) +
                                     fmt_text("   segment %d", s.segment) });
        std::string under = "none under the hero";
        if (s.under.floor) {
            const float above = s.y - s.under.floor_y;
            under = fmt_text("y %.1f   (hero %.1f %s)", s.under.floor_y, std::fabs(above), above >= 0.0f ? "above" : "below");
        }
        if (s.under.water) {
            under += fmt_text("   water y %.1f", s.under.water_y);
            if (s.under.water_y > s.y) under += fmt_text(" (%.1f deep)", s.under.water_y - s.y);
        }
        rows.push_back({ "Floor", under });
    }
    else rows.push_back({ "Hero", "none in play" });
    rows.push_back({ "Camera", fmt_text("x %.1f   y %.1f   z %.1f", s.cam_x, s.cam_y, s.cam_z) });
    rows.push_back({ "Looks", fmt_text("yaw %.1f deg   pitch %.1f deg %s", s.cam_yaw, std::fabs(s.cam_pitch), s.cam_pitch >= 0.0f ? "down" : "up") });
    rows.push_back({ "Game", fmt_text("tick %u   %d frames a tick   mode %d", s.tick, s.frames, s.mode) + (s.pause != 0 ? fmt_text("   pause %d", s.pause) : std::string()) });
    rows.push_back({ "Memory", fmt_text("free %d K   %d K   %d K", s.pool_free[0] / 1024, s.pool_free[1] / 1024, s.pool_free[2] / 1024) });

    const ImVec2 size = ImGui::GetIO().DisplaySize;
    ImFont* font = ImGui::GetFont();
    const float font_size = std::max(14.0f, size.y / 54.0f);
    const float pad = font_size * 0.4f, line = font_size * 1.2f;
    float label_width = 0.0f, text_width = 0.0f;
    for (const Row& row : rows) {
        label_width = std::max(label_width, font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, row.label).x);
        text_width = std::max(text_width, font->CalcTextSizeA(font_size, FLT_MAX, 0.0f, row.text.c_str()).x);
    }
    const float gap = font_size * 0.8f; // between the labels and their values
    const float width = label_width + gap + text_width + pad * 2.0f, height = line * (float)rows.size() + pad * 1.6f;
    const ImVec2 box0(pad * 2.0f, size.y - height - pad * 2.0f), box1(box0.x + width, box0.y + height);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    dl->AddRectFilled(box0, box1, ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, 0.6f)), pad * 0.5f);
    const ImU32 label_color = ImGui::GetColorU32(ImVec4(0.75f, 0.95f, 1.0f, 1.0f)), text_color = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    float y = box0.y + pad * 0.8f;
    for (const Row& row : rows) {
        dl->AddText(font, font_size, ImVec2(box0.x + pad, y), label_color, row.label);
        dl->AddText(font, font_size, ImVec2(box0.x + pad + label_width + gap, y), text_color, row.text.c_str());
        y += line;
    }
}

} // namespace jfg
