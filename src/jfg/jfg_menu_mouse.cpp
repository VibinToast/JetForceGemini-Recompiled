// Jet Force Gemini port: mouse and keyboard in the game's own menus (JFG-184), with the Mouse and keyboard option on.
//
// The game's menus read a controller only: every screen takes its steps from func_80059A98_5A698 (the stick past +-35
// with key repeat, into frontJoyDx / frontJoyDy) and its buttons from the pressed-button state or joyGetPressed. So
// the mouse and keys drive a virtual controller here: a click, a key or a hovered item turns into short taps of N64
// buttons and of the stick, which src/input/controls.cpp adds to the real controller's state when the game polls it.
// The game sees an ordinary controller and runs its own logic (sounds, animations, checks).
//
// Where the items are: nearly every menu screen draws its text with fontPrintXY / fontPrintWindowXY, which end in the
// text renderer func_8006FD98_70998 (wrapped in jfg_locale.cpp). Each drawn string is recorded with its rectangle in
// the game's 2D space and its colour (menu_text_drawn). Text lists take their hit boxes from that, and their selection
// from the one string drawn in a highlight colour (generic_list). The screens made of pictures (the main menu's icons,
// the game slots, the name keyboard, the options and pause icons) have their places measured once and their selection
// read from the game's own variable (see read_screen). Hovering a target moves the game's selection there one stick
// step at a time (Nav); a click on it also presses A. The name keyboard is the exception: its cursor is set directly,
// so typed letters land at once.
//
// Keys in the menus: arrows or WASD move, Space is A, Enter is A too except where play's START is wanted (it is START in
// play): on the pause screen's podium (so Enter closes the pause screen it opened), on other pause screens without
// known targets, and in scenes. Backspace is B, P is START, Q / E are C-left / C-right; Esc stays the port's own menu.
// On the name keyboard the letter and digit keys type, Backspace deletes, Enter ends. The other N64 buttons (D-pad, Z,
// L, R, C-up / C-down) come from the keyboard bindings and the play layout's keys (src/input/controls.cpp).
//
// Scenes: on the logo screens after power-on a click, Space or Enter is START (it skips them, as START does). In a
// cutscene during play a click does nothing and Space is A; Enter and P are START (which skips the cutscene when "START
// skips cutscenes" is on), as in play.
//
// Test switches: JFG_DEBUG_MENU=1 logs every change of the drawn menu (strings, rectangles, colours, the screen read);
// JFG_DEBUG_MOUSE_INPUT="secs,x,y,buttons[:text];..." moves a virtual mouse to the game's 2D point x,y (320x240 space)
// at secs seconds after launch (0,0: no move) and acts. Buttons: 1 left click, 2 right click, 4 / 8 wheel up / down,
// 16 types the text after the colon, 32 Space (A), 64 Backspace (B), 128 Backspace on the name keyboard, 256 / 512 /
// 1024 / 2048 a stick step right / left / up / down, 4096 a RAM dump (JFG_DEBUG_MENU_DUMP_DIR), 8192 START (P), 16384 /
// 32768 C-left / C-right, 65536 Enter. They go through the same path as the real mouse and keys.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

#include "common/sdl.hpp"
#include "debug_ui/debug_ui.hpp"
#include "input/input.hpp"
#include "jfg_game.h"
#include "jfg_hooks.h"
#include "jfg_options.h"
#include "jfg_port.h"
#include "jfg_rt64.h"

extern "C" void fontStringWidth(uint8_t* rdram, recomp_context* ctx);
extern "C" void viGetCurrentSize(uint8_t* rdram, recomp_context* ctx);
extern "C" void runlinkIsModuleLoaded(uint8_t* rdram, recomp_context* ctx);
extern "C" void amSndPlay(uint8_t* rdram, recomp_context* ctx);
namespace jfg { // jfg_worldmap.cpp: the planet map's points and mod planets
int worldmap_current_point();
int worldmap_shown_point(int n);
bool worldmap_point_at(recomp_context* ctx, int stock_point, uint32_t text);
}
extern "C" int jfg_mouse_keyboard_active(void);

namespace jfg {

namespace {

constexpr uint32_t ADDR_Window = 0x80103FA8; // the text windows (boxes): window 0 is the whole screen
constexpr uint32_t ADDR_Font = 0x80103BA4;   // the font table pointer (0x10 bytes a font; +1 the line height)
constexpr uint32_t FONT_SIZE = 0x10;
constexpr uint32_t ADDR_front_text = 0x800A51C8; // char**: the menu strings of the current language
constexpr int FRONT_TEXT_COUNT = 540;

// N64 buttons
constexpr uint16_t BTN_A = 0x8000, BTN_B = 0x4000, BTN_Z = 0x2000, BTN_START = 0x1000, BTN_L = 0x0020, BTN_R = 0x0010,
                   BTN_CL = 0x0002, BTN_CR = 0x0001;

// Game variables (US). Overlay data is at the module's load address (runlinkIsModuleLoaded) plus the offset.
constexpr uint32_t ADDR_mainMenuChoice = 0x800A5060; // s8: 0 play, 1 multiplayer, 2 options
// module 42 (game select and name keyboard): the cursor key, the keys, the slot, the slot's option (play, copy, erase),
// the screen's state (0 slots, 1 keyboard, 4 the slot's options, 3 / 7 on the way between)
constexpr uint32_t KB_CURSOR = 0x2CB8, KB_KEYS = 0x2CBC, KB_SLOT = 0x2F5E, KB_OPTION = 0x2F5F, KB_STATE = 0x2FA0;
constexpr int KB_STATE_SLOTS = 0, KB_STATE_KEYBOARD = 1, KB_STATE_OPTIONS = 4;
constexpr int KB_KEY_COUNT = 41;                       // 4 rows of 10, then END (40); 8-byte records, the letter at +2
constexpr uint32_t KB_KEY_SIZE = 8, KB_KEY_CHAR = 2;
constexpr uint8_t KB_CHAR_DELETE = 1, KB_CHAR_END = 2;
constexpr uint32_t OPTIONS_SEL = 0x2030; // module 37 (the options grid): the chosen icon, s32 0-7
constexpr uint32_t OPTIONS_PAGE_SEL = 0x2040, OPTIONS_QUIT_YES = 0x2020; // module 37: Control Mode's line (s32 0-3); Quit: 1 Yes, 0 No
// The game's menu sounds (amSndPlay): the highlight moving on icons, keys and the planet map; on text lines
constexpr uint32_t SND_MOVE = 0x16B, SND_MOVE_LINE = 0x16C;
constexpr uint32_t PAUSE_SEL = 0x6D04, PAUSE_OPENING = 0x6D05; // module 18: the podium's selection, the page opening (-1)
constexpr int TEXT_OK = 43, TEXT_CANCEL = 35;           // front_text: the A / B prompts under a game select question
constexpr int TEXT_OPTIONS_FIRST = 308;                // front_text: the options page's eight labels (308-315)
constexpr int TEXT_SAVE_GAME = 530, TEXT_GAME_SAVED = 531; // front_text: "Save Game" under the pause podium, then "Game Saved"

struct Item {
    int16_t x0, y0, x1, y1; // game 2D space (the framebuffer's pixels), x1 / y1 exclusive
    uint32_t colour;        // RGBA
    uint8_t opacity, font;
    uint32_t ptr;           // the string's address
    int id;                 // its number in the menu text table front_text, or -1 (set at the tick)
    std::string text;
};

std::vector<Item> g_drawing; // strings drawn since the last tick (game thread)
std::vector<Item> g_items;   // the last complete frame's
bool g_record = false;       // recording wanted (the option or the log)
uint32_t g_fb_w = 320, g_fb_h = 240; // the game's 2D space this tick

const bool g_log = std::getenv("JFG_DEBUG_MENU") != nullptr;

// --- input thread -> game thread ---------------------------------------------------------------------------------
enum class Ev : uint8_t { Click, RightClick, Wheel, Confirm, Back, Prev, Next, Text, Backspace, Step, Start, Enter };
struct Event { Ev kind; int value; float x, y; }; // x, y: game 2D space; value: wheel notches or a character
std::mutex g_events_mutex;
std::deque<Event> g_events;
std::atomic<float> g_mouse_x{ -1 }, g_mouse_y{ -1 }; // game 2D space, -1 = outside / unknown
std::atomic<uint32_t> g_mouse_moves{ 0 };            // count of motion events (hover only follows real movement)

// --- game thread -> input thread -----------------------------------------------------------------------------------
std::atomic<bool> g_active{ false };     // the menu layer is on (game thread decides each tick)
std::atomic<bool> g_typing{ false };     // the name keyboard is up: letter keys type
std::atomic<uint32_t> g_virtual{ 0 };    // N64 buttons (low 16), stick x (s8, bits 16-23), stick y (s8, bits 24-31)

void push_event(Ev kind, int value = 0, float x = -1, float y = -1) {
    std::lock_guard lock(g_events_mutex);
    if (g_events.size() < 64) g_events.push_back({ kind, value, x, y });
}

// Window pixels -> the game's 2D space. RT64 shows the framebuffer in viewX/Y/Width/Height; the game's 2D is drawn at
// the picture's vertical scale and centred (in widescreen the 3D widens, 2D stays in the middle).
bool window_to_game(float wx, float wy, float& gx, float& gy) {
    const RT64JfgPresentInfo& info = rt64_jfg_present_info;
    if (info.fbWidth == 0 || info.fbHeight == 0 || info.viewHeight <= 0.0f) return false;
    const float scale = info.viewHeight / (float)info.fbHeight;
    const float cx = info.viewX + info.viewWidth * 0.5f;
    gx = (float)info.fbWidth * 0.5f + (wx - cx) / scale;
    gy = (wy - info.viewY) / scale;
    // to the 320x240 space the menus use
    gx *= 320.0f / (float)info.fbWidth;
    gy *= 240.0f / (float)info.fbHeight;
    return true;
}

// --- the virtual controller: taps -------------------------------------------------------------------------------------
// A tap holds buttons or the stick for HOLD ticks, then lets go for GAP ticks, so the game sees one press. The mouse's
// steps through a menu (Nav) hold and let go for one tick each, for quick moves: the menus step on the stick's first
// frame out of the middle. The wheel and keys keep the longer tap (a volume bar misses one-tick steps).
constexpr int HOLD = 2, GAP = 2, STEP_HOLD = 1, STEP_GAP = 1;
struct Tap { uint16_t buttons; int8_t sx, sy; uint32_t write_addr; uint32_t write_value; bool quick; }; // write: a word set as it starts
std::deque<Tap> g_taps;
int g_tap_ticks = 0; // >0 holding, <0 gap
Tap g_tap_now{};

void tap(uint16_t buttons, int sx = 0, int sy = 0, uint32_t write_addr = 0, uint32_t write_value = 0) {
    if (g_taps.size() < 64) g_taps.push_back({ buttons, (int8_t)sx, (int8_t)sy, write_addr, write_value, false });
}
void quick_step(int sx, int sy) { // a one-tick stick step (Nav)
    if (g_taps.size() < 64) g_taps.push_back({ 0, (int8_t)sx, (int8_t)sy, 0, 0, true });
}

void taps_tick() {
    if (g_tap_ticks > 0) {
        if (--g_tap_ticks == 0) { g_tap_ticks = g_tap_now.quick ? -STEP_GAP : -GAP; g_tap_now = {}; }
    }
    else if (g_tap_ticks < 0) {
        ++g_tap_ticks;
    }
    if (g_tap_ticks == 0 && !g_taps.empty()) {
        g_tap_now = g_taps.front(); g_taps.pop_front(); g_tap_ticks = g_tap_now.quick ? STEP_HOLD : HOLD;
        if (g_tap_now.write_addr != 0) wr32(g_tap_now.write_addr, g_tap_now.write_value);
    }
    g_virtual.store((uint32_t)g_tap_now.buttons | ((uint32_t)(uint8_t)g_tap_now.sx << 16) | ((uint32_t)(uint8_t)g_tap_now.sy << 24),
                    std::memory_order_relaxed);
}

bool taps_idle() { return g_tap_ticks == 0 && g_taps.empty(); }

// The name keyboard's key presses (a tap that sets the cursor first) are dropped once the keyboard has gone: typed
// ahead, they would write the cursor into whatever module 42's memory holds next.
void taps_drop_writes() {
    const size_t before = g_taps.size();
    g_taps.erase(std::remove_if(g_taps.begin(), g_taps.end(), [](const Tap& t) { return t.write_addr != 0; }), g_taps.end());
    if (g_log && g_taps.size() != before) std::fprintf(stderr, "[menu] %zu key presses dropped: the name keyboard has gone\n", before - g_taps.size());
}

void taps_clear() { g_taps.clear(); g_tap_ticks = 0; g_tap_now = {}; g_virtual.store(0, std::memory_order_relaxed); }

// --- debug mouse (JFG_DEBUG_MOUSE_INPUT) ---------------------------------------------------------------------------------
struct DebugStep { float t, x, y; unsigned buttons; std::string text; bool done; };
bool g_dump_request = false;
std::vector<DebugStep> g_debug_steps;
void debug_mouse_tick() {
    static bool parsed = false;
    static const auto start = std::chrono::steady_clock::now();
    if (!parsed) {
        parsed = true;
        if (const char* s = std::getenv("JFG_DEBUG_MOUSE_INPUT")) {
            for (const char* p = s; *p; ) {
                DebugStep st{}; int n = 0;
                if (std::sscanf(p, "%f,%f,%f,%u%n", &st.t, &st.x, &st.y, &st.buttons, &n) >= 4) {
                    const char* q = p + n;
                    if (*q == ':') { ++q; while (*q && *q != ';') st.text += *q++; }
                    g_debug_steps.push_back(st);
                }
                const char* q = std::strchr(p, ';'); if (q == nullptr) break; p = q + 1;
            }
        }
    }
    const float now = std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
    for (DebugStep& st : g_debug_steps) {
        if (st.done || now < st.t) continue;
        st.done = true;
        if (g_log) std::fprintf(stderr, "[menu] debug mouse %.1f s: %.0f,%.0f buttons %u %s\n", now, st.x, st.y, st.buttons, st.text.c_str());
        if (st.x > 0 || st.y > 0) {
            g_mouse_x.store(st.x); g_mouse_y.store(st.y); g_mouse_moves.fetch_add(1);
        }
        if (st.buttons & 1) push_event(Ev::Click, 0, st.x, st.y);
        if (st.buttons & 2) push_event(Ev::RightClick, 0, st.x, st.y);
        if (st.buttons & 4) push_event(Ev::Wheel, 1);
        if (st.buttons & 8) push_event(Ev::Wheel, -1);
        if (st.buttons & 32) push_event(Ev::Confirm);
        if (st.buttons & 64) push_event(Ev::Back);
        if (st.buttons & 128) push_event(Ev::Backspace);
        if (st.buttons & 65536) push_event(Ev::Enter);
        if (st.buttons & 16) for (char c : st.text) push_event(Ev::Text, (unsigned char)c);
        if (st.buttons & 256) push_event(Ev::Step, 0, 1, 0);
        if (st.buttons & 512) push_event(Ev::Step, 0, -1, 0);
        if (st.buttons & 1024) push_event(Ev::Step, 0, 0, 1);
        if (st.buttons & 2048) push_event(Ev::Step, 0, 0, -1);
        if (st.buttons & 4096) g_dump_request = true;
        if (st.buttons & 8192) push_event(Ev::Start);
        if (st.buttons & 16384) push_event(Ev::Prev);
        if (st.buttons & 32768) push_event(Ev::Next);
    }
}

// JFG_DEBUG_MOUSE_INPUT button 4096: the whole RDRAM to JFG_DEBUG_MENU_DUMP_DIR\dump_<n>.bin (as the recompiler keeps
// it: 32-bit words in host order), with the load addresses of the menu overlays in the log. For finding a screen's
// selection variable by comparing dumps taken around steps.
void dump_ram(recomp_context* ctx) {
    static int n = 0;
    const char* dir = std::getenv("JFG_DEBUG_MENU_DUMP_DIR");
    if (dir == nullptr) return;
    char path[512];
    std::snprintf(path, sizeof path, "%s\\dump_%d.bin", dir, n);
    if (FILE* f = std::fopen(path, "wb")) { std::fwrite(g_rdram, 1, 0x800000, f); std::fclose(f); }
    std::string mods;
    for (int m : { 9, 12, 14, 18, 19, 37, 42, 57, 58, 59, 63 }) {
        char b[32]; std::snprintf(b, sizeof b, " %d=%08X", m, call_game(runlinkIsModuleLoaded, ctx, { (uint32_t)m }));
        mods += b;
    }
    std::fprintf(stderr, "[menu] dump %d: front %d pause %d modules%s\n", n, (int)rd8(ADDR_frontEndMode), (int)(int8_t)rd8(ADDR_pauseMode), mods.c_str());
    n++;
}

// --- the log ------------------------------------------------------------------------------------------------------------
std::string g_last_log;
void log_items(const char* why) {
    std::string s;
    char buf[256];
    std::snprintf(buf, sizeof buf, "[menu] %s: game mode %d front %d pause %d level %d fb %ux%u\n", why,
        (int)rd32(ADDR_mainGameMode), (int)rd8(ADDR_frontEndMode), (int)(int8_t)rd8(ADDR_pauseMode),
        (int)(int16_t)rd16(ADDR_currentLevel), g_fb_w, g_fb_h);
    s += buf;
    for (const Item& it : g_items) {
        std::snprintf(buf, sizeof buf, "[menu]   %4d,%4d %4d,%4d col %08X font %u id %3d \"%s\"\n", it.x0, it.y0, it.x1, it.y1,
            it.colour, it.font, it.id, it.text.c_str()); // not the opacity: fades would log every frame
        s += buf;
    }
    if (s == g_last_log) return;
    g_last_log = s;
    std::fputs(s.c_str(), stderr);
}

// --- screens ------------------------------------------------------------------------------------------------------------
// A target: a hit box (320x240 space) and the selection value the game gives it. A click on it moves the selection
// there and presses `press`; one with `direct` set presses that button at once, without moving the selection.
struct Target {
    float x0, y0, x1, y1;
    float cx, cy;     // centre: the stick steps toward it
    int index;
    uint16_t press;
    uint16_t direct;
    int map_point = -1;   // the planet map: the game's point (its galaxy), or -1 and
    uint32_t map_text = 0; // a mod planet's name (its text)
};
enum class Kind : uint8_t {
    None,     // nothing known on the screen: a click presses A
    Skip,     // a logo screen or cutscene: a click presses START
    Steps,    // targets reached with stick steps
    Keyboard, // the name keyboard: the cursor is set directly
};
struct Screen {
    const char* name = "none";
    Kind kind = Kind::None;
    bool wheel_sideways = false; // the wheel steps left / right (a volume bar)
    bool carousel = false;       // character select: a click on a hero at the side turns the carousel to them
    bool map_direct = false;     // the planet map: a planet is selected directly (jfg_worldmap.cpp), not by stick steps
    bool play_scene = false;     // Kind::Skip: a cutscene during play (a click does nothing, Space is A), not a logo screen
    bool enter_is_start = false; // Enter is START here, as in play (scenes, the pause podium), not A
    int current = -1;
    std::vector<Target> targets;
    uint32_t kb = 0; // module 42's address (game select and name keyboard)
    // The game's own selection byte where setting it moves the highlight at once (main menu, save slots, play / copy /
    // erase, pause podium, options grid, Control Mode, Quit); 0: the selection is moved with stick steps (the planet
    // map: setting its planet doesn't move the map's view, which its own step does). sel_addr2: a second byte set with it (the save
    // slots keep their choice in two bytes and put one back from the other).
    uint32_t sel_addr = 0, sel_addr2 = 0;
    int sel_count = 0;
    bool sel_reversed = false;      // the byte counts from the other end (Quit: 1 is Yes, the first answer)
    uint32_t sel_sound = SND_MOVE;  // the sound the game plays when its highlight moves there
};

Target box(float cx, float cy, float hw, float hh, int index, uint16_t press = BTN_A, uint16_t direct = 0) {
    return { cx - hw, cy - hh, cx + hw, cy + hh, cx, cy, index, press, direct };
}
Target item_box(const Item& it, int index, float pad, uint16_t press = BTN_A, uint16_t direct = 0) {
    return { it.x0 - pad, it.y0 - pad, it.x1 + pad, it.y1 + pad, (it.x0 + it.x1) * 0.5f, (it.y0 + it.y1) * 0.5f, index, press, direct };
}
const Item* item_with_id(int id) {
    for (const Item& it : g_items) if (it.id == id) return &it;
    return nullptr;
}

// Measured places (320x240) of the pictures: the menus are 3D models, not text.
constexpr float SLOT_X[6] = { 88, 117, 145, 174, 203, 232 }, SLOT_Y = 184; // game select: the six game slots
constexpr float GAME_OPTION_X[3] = { 105, 179, 216 }, GAME_OPTION_Y = 187;  // a used slot: play, copy, erase
constexpr float KEY_XY[KB_KEY_COUNT][2] = {                                // the name keyboard (curved rows)
    {84,102}, {101,98}, {118,94}, {136,91}, {152,89}, {169,89}, {185,91}, {202,94}, {220,98}, {237,102},
    {80,117}, {98,113}, {117,110}, {135,105}, {151,103}, {169,103}, {186,105}, {204,110}, {222,113}, {241,117},
    {76,132}, {95,128}, {115,123}, {134,120}, {151,117}, {170,117}, {187,120}, {205,124}, {225,128}, {244,132},
    {72,150}, {93,145}, {113,141}, {132,136}, {151,133}, {170,133}, {188,136}, {207,141}, {226,145}, {247,150},
    {161,149} };
constexpr float GRID_X[2] = { 86, 235 };                       // the options page and the pause podium: two columns
constexpr float OPTIONS_Y[4] = { 71, 103, 137, 171 }, PAUSE_Y[4] = { 65, 94, 123, 151 };

// Strings drawn side by side in one colour (a list row drawn in pieces, "1 - " then a name) become one item.
std::vector<Item> merged_rows(int skip_id_from, int skip_id_to) {
    std::vector<Item> items;
    for (const Item& it : g_items) if (it.id < skip_id_from || it.id > skip_id_to) items.push_back(it);
    std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.y0 != b.y0 ? a.y0 < b.y0 : a.x0 < b.x0; });
    std::vector<Item> out;
    for (const Item& it : items) {
        if (!out.empty()) {
            Item& last = out.back();
            if (std::abs(last.y0 - it.y0) <= 1 && last.colour == it.colour && last.font == it.font && it.x0 >= last.x0 &&
                it.x0 - last.x1 <= 10) {
                last.x1 = std::max(last.x1, it.x1);
                last.text += it.text;
                continue;
            }
        }
        out.push_back(it);
    }
    return out;
}

// A text list: one string in a highlight colour, the others of the list in one other colour and the same font, in a
// row (same height) or a column (left edges, right edges or centres in line). Strings of that colour elsewhere, such
// as a question above its answers, are left out. The largest such set wins; its order (top to bottom, left to right)
// gives the indices.
bool generic_list(Screen& s, const std::vector<Item>& items) {
    const size_t n = items.size();
    if (n < 2 || n > 48) return false;
    std::vector<int> best;
    int best_sel = -1;
    for (size_t i = 0; i < n; i++) {
        const Item& a = items[i];
        bool unique = true;
        for (size_t j = 0; j < n && unique; j++) if (j != i && items[j].colour == a.colour) unique = false;
        if (!unique) continue;
        std::vector<uint32_t> colours;
        for (const Item& b : items)
            if (b.colour != a.colour && b.font == a.font && std::find(colours.begin(), colours.end(), b.colour) == colours.end())
                colours.push_back(b.colour);
        const float ay = (a.y0 + a.y1) * 0.5f;
        for (uint32_t c : colours)
            for (int shape = 0; shape < 4; shape++) { // 0: a row; 1, 2, 3: a column by left edge, right edge, centre
                std::vector<int> set{ (int)i };
                for (size_t j = 0; j < n; j++) {
                    const Item& b = items[j];
                    if (b.colour != c || b.font != a.font) continue;
                    const bool in_line = shape == 0 ? std::fabs((b.y0 + b.y1) * 0.5f - ay) <= 3
                                       : shape == 1 ? std::abs(b.x0 - a.x0) <= 4
                                       : shape == 2 ? std::abs(b.x1 - a.x1) <= 4
                                       : std::abs((b.x0 + b.x1) - (a.x0 + a.x1)) <= 8;
                    if (in_line) set.push_back((int)j);
                }
                bool ok = true;
                for (size_t p = 0; p < set.size() && ok; p++) // no two on one spot
                    for (size_t q = p + 1; q < set.size() && ok; q++) {
                        const Item& b = items[set[p]]; const Item& d = items[set[q]];
                        if (shape == 0 ? std::abs(b.x0 - d.x0) < 4 : std::abs(b.y0 - d.y0) < 4) ok = false;
                    }
                if (ok && set.size() > best.size()) { best = set; best_sel = (int)i; }
            }
    }
    if (best.size() < 2) return false;
    std::sort(best.begin(), best.end(), [&](int p, int q) {
        const Item& a = items[p]; const Item& b = items[q];
        return a.y0 != b.y0 ? a.y0 < b.y0 : a.x0 < b.x0;
    });
    s.name = "list";
    s.kind = Kind::Steps;
    for (size_t k = 0; k < best.size(); k++) {
        s.targets.push_back(item_box(items[best[k]], (int)k, 3));
        if (best[k] == best_sel) s.current = (int)k;
    }
    return true;
}

// The planet map: each planet's name, with its coordinates in a smaller font under it, drawn where the planet is on the
// screen (the map scrolls to the chosen planet; names outside the map's window are drawn too, and clipped). The chosen
// planet is the one name in its own colour. The planet itself is left of and below its name. L / R change the galaxy.
constexpr float MAP_X0 = 40, MAP_Y0 = 32, MAP_X1 = 282, MAP_Y1 = 212; // the map's window
// The map's stick moves follow its routes (each with its own direction, e.g. the way back from a station is down),
// not the screen: a planet the mouse points at is selected directly. The game's points are drawn first, in their order;
// a mod's planets have no front_text id.
void planet_map(Screen& s, bool map_loaded) {
    s.name = "planet map";
    s.kind = Kind::Steps;
    // A planet's name: the big font, with its coordinates in a smaller one under it; or (a planet a mod adds, without
    // coordinates) any big-font text off the title row (the galaxy's name between the L / R arrows).
    float title_y = -100;
    for (const Item& it : g_items)
        if (it.font == 2 && it.text.size() == 1 && (it.text[0] == 'L' || it.text[0] == 'R')) title_y = it.y0;
    std::vector<const Item*> names;
    for (const Item& it : g_items) {
        if (it.font != 2) continue;
        bool coords = false;
        for (const Item& c : g_items)
            if (c.font != 2 && std::abs(c.x0 - (it.x0 - 3)) <= 2 && std::abs(c.y0 - (it.y0 + 21)) <= 2) { coords = true; break; }
        if (coords || std::fabs(it.y0 - title_y) > 3) names.push_back(&it);
    }
    const Item* chosen = nullptr;
    for (const Item* a : names) {
        int same = 0;
        for (const Item* b : names) if (b->colour == a->colour) same++;
        if (same == 1 && names.size() > 1) { chosen = a; break; }
    }
    if (names.size() == 1) chosen = names[0];
    if (chosen != nullptr) {
        s.current = (int)(chosen->ptr & 0x7FFFFFFF);
        std::vector<int> points(names.size(), -1);
        int shown = 0;
        // the map's own points only while its overlay (9) is loaded: jfg_worldmap.cpp reads them at its load address
        if (map_loaded)
            for (size_t k = 0; k < names.size(); k++) if (names[k]->id >= 0) points[k] = jfg::worldmap_shown_point(shown++);
        const int current = map_loaded ? jfg::worldmap_current_point() : -1;
        for (size_t k = 0; k < names.size(); k++) // used where the chosen name agrees with the map's own point
            if (names[k] == chosen && map_loaded) s.map_direct = chosen->id >= 0 ? (current >= 0 && points[k] == current) : current == -2;
        for (size_t k = 0; k < names.size(); k++) {
            const Item* n = names[k];
            // the planet (or station) is left of and below its name; it counts while it shows in the map's window, even
            // with its name cut off at the edge. Its box (planet and name) is cut to the window.
            const float x0 = n->x0, y0 = n->y0, cx = x0 - 30, cy = y0 + 16;
            if (cx + 15 < MAP_X0 || cx - 15 > MAP_X1 || cy + 15 < MAP_Y0 || cy - 15 > MAP_Y1) continue; // (about its size)
            Target t{ std::max(x0 - 46, MAP_X0), std::max(y0 - 6, MAP_Y0), std::min((float)n->x1 + 2, MAP_X1), std::min(y0 + 38, MAP_Y1),
                      cx, cy, (int)(n->ptr & 0x7FFFFFFF), BTN_A, 0, points[k], n->id >= 0 ? 0u : n->ptr };
            s.targets.push_back(t);
        }
    }
    for (const Item& it : g_items) // the galaxy arrows
        if (it.font == 2 && it.y0 < 48 && it.text.size() == 1 && (it.text[0] == 'L' || it.text[0] == 'R'))
            s.targets.push_back(item_box(it, -1, 6, 0, it.text[0] == 'L' ? BTN_L : BTN_R));
}

Screen read_screen(recomp_context* ctx, bool skippable) {
    Screen s;
    if (skippable) {
        s.name = "skip"; s.kind = Kind::Skip; s.enter_is_start = true;
        s.play_scene = rd32(ADDR_mainGameMode) == 0; // a cutscene in a level, not the logo screens before the title
        return s;
    }
    const int front = rd8(ADDR_frontEndMode);
    const int pause = (int8_t)rd8(ADDR_pauseMode);
    const bool in_front = rd32(ADDR_mainGameMode) != 0;
    // the planet map: front-end mode 17 from the ship, or opened from the pause screen's Map (in the pause's mode),
    // known there by the galaxy's L / R arrows at the top
    bool galaxy_arrows = false;
    for (const Item& it : g_items)
        if (it.font == 2 && it.y0 < 48 && it.text.size() == 1 && it.text[0] == 'R') galaxy_arrows = true;
    if (front == 17 || galaxy_arrows) {
        planet_map(s, valid_ptr(call_game(runlinkIsModuleLoaded, ctx, { 9u })));
        return s;
    }
    if (in_front && front == 3) { // the main menu: three labels, each under its icon
        std::vector<const Item*> labels;
        for (const Item& it : g_items) if (it.y0 >= 200 && it.y0 < 236) labels.push_back(&it);
        if (labels.size() == 3) {
            std::sort(labels.begin(), labels.end(), [](const Item* a, const Item* b) { return a->x0 < b->x0; });
            s.name = "main menu";
            s.kind = Kind::Steps;
            s.current = (int8_t)rd8(ADDR_mainMenuChoice);
            s.sel_addr = ADDR_mainMenuChoice; s.sel_count = 3;
            for (int i = 0; i < 3; i++) {
                const Item& it = *labels[i];
                s.targets.push_back({ it.x0 - 12.0f, 165, it.x1 + 12.0f, 234, (it.x0 + it.x1) * 0.5f, 200, i, BTN_A, 0 });
            }
            return s;
        }
    }
    if (in_front && front == 24) { // game select and the name keyboard
        const uint32_t kb = call_game(runlinkIsModuleLoaded, ctx, { 42u });
        if (valid_ptr(kb)) {
            s.kb = kb;
            const int state = rd8(kb + KB_STATE);
            if (state == KB_STATE_OPTIONS) {
                s.name = "game options";
                s.kind = Kind::Steps;
                s.current = rd8(kb + KB_OPTION);
                s.sel_addr = kb + KB_OPTION; s.sel_count = 3;
                for (int i = 0; i < 3; i++) s.targets.push_back(box(GAME_OPTION_X[i], GAME_OPTION_Y, 12, 12, i));
                for (const Item& it : g_items) // the chosen option's name: A
                    if (it.y0 >= 95 && it.y0 < 150) s.targets.push_back(item_box(it, s.current, 3));
                return s;
            }
            if (state != KB_STATE_SLOTS && state != KB_STATE_KEYBOARD) {
                s.name = "game select";
                if (state == 3 || state == 7) { s.kind = Kind::Steps; return s; } // on the way: clicks wait
                bool prompts = false; // a question with the OK / CANCEL prompts under it (erase, copy): they press A / B
                for (const Item& it : g_items)
                    if (it.id == TEXT_OK || it.id == TEXT_CANCEL) {
                        s.targets.push_back(item_box(it, -1, 4, 0, it.id == TEXT_OK ? BTN_A : BTN_B));
                        prompts = true;
                    }
                if (prompts) { s.kind = Kind::Steps; return s; }
                generic_list(s, merged_rows(-1, -1));
                return s;
            }
            if (state == KB_STATE_KEYBOARD) {
                s.name = "name keyboard";
                s.kind = Kind::Keyboard;
                s.current = (int)rd32(kb + KB_CURSOR);
                for (int i = 0; i < KB_KEY_COUNT; i++) s.targets.push_back(box(KEY_XY[i][0], KEY_XY[i][1], i == 40 ? 14.0f : 8.5f, 7.5f, i));
            } else {
                s.name = "game select";
                s.kind = Kind::Steps;
                s.current = rd8(kb + KB_SLOT);
                s.sel_addr = kb + KB_SLOT; s.sel_addr2 = kb + KB_OPTION; s.sel_count = 6;
                for (int i = 0; i < 6; i++) s.targets.push_back(box(SLOT_X[i], SLOT_Y, 13, 12, i));
                for (const Item& it : g_items) // the chosen game's name and time: A
                    if (it.y0 >= 95 && it.y0 < 150) s.targets.push_back(item_box(it, s.current, 3));
            }
            return s;
        }
    }
    if (in_front && (front == 5 || front == 6) && g_items.empty()) { // character select (one player, several): the wheel turns the carousel, a click is A
        s.name = "character select";
        s.wheel_sideways = true;
        s.carousel = true;
        return s;
    }
    if ((in_front && front == 4) || pause != 0) { // options (front end or pause): eight icons, the chosen one's label in the middle
        for (int k = 0; k < 8; k++) {
            if (const Item* label = item_with_id(TEXT_OPTIONS_FIRST + k)) {
                if (label->y0 < 113 || label->y0 > 119) { // a page of its own (or on its way): the label moved up
                    s.name = "option page";
                    if (k == 2 || k == 4) { s.name = "volume"; s.wheel_sideways = true; return s; }
                    generic_list(s, merged_rows(TEXT_OPTIONS_FIRST, TEXT_OPTIONS_FIRST + 7));
                    // Control Mode's four lines and Quit's Yes / No: the page's own selection, used where it agrees
                    // with the highlighted line (so a page that isn't what it looks like keeps the steps)
                    const uint32_t o37 = call_game(runlinkIsModuleLoaded, ctx, { 37u });
                    if (valid_ptr(o37) && s.current >= 0) {
                        if (k == 1 && s.targets.size() == 4 && (int)rd32(o37 + OPTIONS_PAGE_SEL) == s.current) {
                            s.sel_addr = o37 + OPTIONS_PAGE_SEL + 3; s.sel_count = 4; s.sel_sound = SND_MOVE_LINE;
                        }
                        else if (k == 7 && s.targets.size() == 2 && (int)rd32(o37 + OPTIONS_QUIT_YES) == 1 - s.current) {
                            s.sel_addr = o37 + OPTIONS_QUIT_YES + 3; s.sel_count = 2; s.sel_reversed = true; s.sel_sound = SND_MOVE_LINE;
                        }
                    }
                    return s;
                }
                s.name = "options";
                s.kind = Kind::Steps;
                s.current = k;
                // the grid's selection (module 37, front end and pause): set at once; the label follows with a fade
                const uint32_t o37 = call_game(runlinkIsModuleLoaded, ctx, { 37u });
                if (valid_ptr(o37) && rd32(o37 + OPTIONS_SEL) < 8) {
                    s.current = (int)rd32(o37 + OPTIONS_SEL);
                    s.sel_addr = o37 + OPTIONS_SEL + 3; s.sel_count = 8; // the word's low byte
                }
                for (int i = 0; i < 8; i++) s.targets.push_back(box(GRID_X[i & 1], OPTIONS_Y[i >> 1], 15, 15, i));
                s.targets.push_back(item_box(*label, k, 4));
                return s;
            }
        }
    }
    if (pause != 0) { // the pause podium: seven icons around the hero, Save Game under it
        const Item* save = item_with_id(TEXT_SAVE_GAME);
        if (save == nullptr) save = item_with_id(TEXT_GAME_SAVED);
        if (save != nullptr) {
            const uint32_t o18 = call_game(runlinkIsModuleLoaded, ctx, { 18u });
            if (valid_ptr(o18)) {
                s.name = "pause";
                s.enter_is_start = true; // START (B too) closes the pause screen here
                if ((int8_t)rd8(o18 + PAUSE_OPENING) != -1) { s.kind = Kind::Steps; return s; } // a page is opening: hands off
                s.kind = Kind::Steps;
                s.current = (int8_t)rd8(o18 + PAUSE_SEL);
                s.sel_addr = o18 + PAUSE_SEL; s.sel_count = 7;
                for (int i = 0; i < 7; i++) s.targets.push_back(box(GRID_X[i & 1], PAUSE_Y[i >> 1], 14, 14, i));
                s.targets.push_back(item_box(*save, -1, 4, 0, BTN_Z));
                for (const Item& it : g_items) // the chosen page's name above Save Game
                    if (&it != save && it.y0 >= 160 && it.y0 < 192) s.targets.push_back(item_box(it, s.current, 4));
                return s;
            }
        }
    }
    generic_list(s, merged_rows(-1, -1));
    if (pause != 0 && s.kind == Kind::None) s.enter_is_start = true; // other pause screens (robot mission, multiplayer)
    return s;
}

// Where boxes overlap (planets on the map), a button of its own (the galaxy arrows) wins, then the nearest centre.
const Target* target_at(const Screen& s, float x, float y) {
    const Target* best = nullptr;
    float best_d = 0;
    for (const Target& t : s.targets) {
        if (!(x >= t.x0 && x < t.x1 && y >= t.y0 && y < t.y1)) continue;
        if (t.direct != 0) return &t;
        const float d = (x - t.cx) * (x - t.cx) + (y - t.cy) * (y - t.cy);
        if (best == nullptr || d < best_d) { best = &t; best_d = d; }
    }
    return best;
}
const Target* target_of(const Screen& s, int index) {
    for (const Target& t : s.targets) if (t.index == index && t.direct == 0) return &t;
    return nullptr;
}

// --- moving the selection ---------------------------------------------------------------------------------------------
// One stick step at a time toward the target, waiting for the game to move its selection before the next; given up
// when the selection stops moving (an item the game skips, a locked one) or after too many steps.
constexpr int CLICK_DELAY = 6;
constexpr size_t REPEAT_QUEUE = 1; // a held key's repeats wait while this many presses are still queued
constexpr float CAROUSEL_LEFT = 115, CAROUSEL_RIGHT = 205; // character select: the side heroes stand beyond these
struct Nav {
    bool on = false;
    int target = -1;
    uint16_t press = 0;
    int steps = 0, stuck = 0, wait = 0, before = -1;
    int delay = 0; // ticks before anything (a click on an item just selected directly: the menu takes a moment)
    const char* screen = "";
};
Nav g_nav;
int g_wanted = -100; // the item the mouse last moved onto, until the selection gets there (-100: none)
const char* g_wanted_screen = "";
uint32_t g_seen_moves = 0;              // g_mouse_moves as last looked at
int g_hovered = -100, g_hover_tries = 0; // the target under the mouse at its last move; tries to reach it

// Screen::sel_addr: the game's selection set at once, with the sound its own steps make
void select_now(recomp_context* ctx, const Screen& s, int index) {
    const uint8_t value = (uint8_t)(s.sel_reversed ? s.sel_count - 1 - index : index);
    const bool moved = rd8(s.sel_addr) != value;
    wr8(s.sel_addr, value);
    if (s.sel_addr2 != 0) wr8(s.sel_addr2, value);
    if (moved) call_game(amSndPlay, ctx, { s.sel_sound, 0 });
}

void nav_start(const Screen& s, int target, uint16_t press) {
    g_nav = {};
    g_nav.on = true; g_nav.target = target; g_nav.press = press; g_nav.screen = s.name;
}

void nav_tick(const Screen& s) {
    if (!g_nav.on) return;
    if (std::strcmp(g_nav.screen, s.name) != 0) { g_nav.on = false; return; } // the screen changed
    if (!taps_idle()) return;
    if (g_nav.delay > 0) { g_nav.delay--; return; }
    if (g_nav.wait > 0 && s.current == g_nav.before) { g_nav.wait--; return; } // the game hasn't moved yet
    if (s.current == g_nav.target) {
        if (g_nav.press != 0) tap(g_nav.press);
        g_nav.on = false;
        return;
    }
    if (g_nav.steps > 0) {
        if (s.current == g_nav.before) { if (++g_nav.stuck >= 3) { g_nav.on = false; return; } }
        else g_nav.stuck = 0;
    }
    const Target* to = target_of(s, g_nav.target);
    const Target* from = target_of(s, s.current);
    if (to == nullptr || from == nullptr || ++g_nav.steps > 24) { g_nav.on = false; return; }
    const float dx = to->cx - from->cx, dy = to->cy - from->cy;
    if (std::fabs(dx) >= std::fabs(dy)) quick_step(dx > 0 ? 80 : -80, 0);
    else quick_step(0, dy > 0 ? -80 : 80); // the stick's up is the screen's up
    g_nav.before = s.current;
    g_nav.wait = 3; // ticks after the tap for the game to move (the next step goes as soon as it has)
}

// --- the name keyboard --------------------------------------------------------------------------------------------------
uint8_t keyboard_char(const Screen& s, int key) { return rd8(s.kb + KB_KEYS + KB_KEY_SIZE * (uint32_t)key + KB_KEY_CHAR); }
int keyboard_key_for(const Screen& s, int c) {
    if (s.kb == 0) return -1;
    if (c >= 'a' && c <= 'z') c -= 32;
    for (int i = 0; i < KB_KEY_COUNT; i++) if (keyboard_char(s, i) == (uint8_t)c) return i;
    return -1;
}
void keyboard_press(const Screen& s, int key) {
    if (key < 0 || key >= KB_KEY_COUNT) return;
    tap(BTN_A, 0, 0, s.kb + KB_CURSOR, (uint32_t)key);
}

} // namespace

// From the text renderer's wrapper (jfg_locale.cpp), game thread: func_8006FD98_70998(Gfx** dl, box, text, align).
void menu_text_drawn(uint8_t* rdram, recomp_context* ctx) {
    if (!g_record) return;
    const uint32_t box = (uint32_t)ctx->r5, text = (uint32_t)ctx->r6, align = (uint32_t)ctx->r7;
    if (!valid_ptr(box) || !valid_ptr(text) || g_drawing.size() >= 256) return;
    Item it{};
    // the string, without its control codes (0x80 + one byte)
    for (uint32_t p = text, n = 0; n < 120; n++) {
        const uint8_t c = rd8(p++);
        if (c == 0) break;
        if (c & 0x80) { if (rd8(p++) == 0) break; continue; }
        if (c >= 0x20 && it.text.size() < 48) it.text += (char)c;
    }
    if (it.text.empty()) return;
    const uint8_t font = rd8(box + 0x1D);
    const uint32_t fonts = rd32(ADDR_Font);
    const int height = valid_ptr(fonts) ? std::max(1, (int)rd8(fonts + FONT_SIZE * font + 1)) : 10;
    const int width = (int)call_game(fontStringWidth, ctx, { text, font, 0 }); // as the renderer measures it (no conversion: it is converted)
    int x = (int16_t)rd16(box + 0), y = (int16_t)rd16(box + 2);
    if (align & 5) x = (align & 1) ? x - width + 1 : x - (width >> 1);
    if (align & 2) y = y - height + 1;
    if (align & 8) y -= height >> 1;
    if (box != ADDR_Window) { x += (int16_t)rd16(box + 4); y += (int16_t)rd16(box + 6); }
    it.x0 = (int16_t)x; it.y0 = (int16_t)y; it.x1 = (int16_t)(x + std::max(width, 1)); it.y1 = (int16_t)(y + height);
    it.colour = rd32(box + 0x14);
    it.opacity = rd8(box + 0x1C);
    it.font = font;
    it.ptr = text;
    it.id = -1;
    g_drawing.push_back(std::move(it));
}

// The menu layer is on: the option, a game menu up (front end, paused, a cutscene or logo screen), no port menu open.
bool menu_layer_wanted(bool skippable) {
    if (!g.mouse_keyboard || g_rdram == nullptr || g_fly.active) return false;
    if (dino::input::game_input_disabled() || !dino::debug_ui::game_has_input()) return false;
    if (jfg_mouse_keyboard_active()) return false; // gameplay: the mouse aims and fires
    return rd32(ADDR_mainGameMode) != 0 || (int8_t)rd8(ADDR_pauseMode) != 0 || skippable || rd8(ADDR_frontEndMode) == 17;
}

// Main loop tick, right after joyRead (jfg_after_joy), game thread.
void menu_mouse_tick(uint8_t* rdram, recomp_context* ctx, bool skippable) {
    g_rdram = rdram;
    g_items.swap(g_drawing);
    g_drawing.clear();
    {
        const uint32_t size = ((uint32_t)ctx->r29 - 0x40u) & ~0xFu; // scratch below the stack
        call_game(viGetCurrentSize, ctx, { size, size + 4 });
        const uint32_t w = rd32(size), h = rd32(size + 4);
        if (w >= 160 && w <= 1280 && h >= 120 && h <= 960) { g_fb_w = w; g_fb_h = h; }
        // the recorded rectangles are in the framebuffer's pixels; the menu logic works in 320x240
        if (g_fb_w != 320 || g_fb_h != 240) {
            for (Item& it : g_items) {
                it.x0 = (int16_t)(it.x0 * 320 / (int)g_fb_w); it.x1 = (int16_t)(it.x1 * 320 / (int)g_fb_w);
                it.y0 = (int16_t)(it.y0 * 240 / (int)g_fb_h); it.y1 = (int16_t)(it.y1 * 240 / (int)g_fb_h);
            }
        }
    }
    // each string's number in front_text (the menu text table), so screens are told apart in every language
    if (!g_items.empty()) {
        const uint32_t table = rd32(ADDR_front_text);
        if (valid_ptr(table)) {
            for (int i = 0; i < FRONT_TEXT_COUNT; i++) {
                const uint32_t p = rd32(table + 4u * (uint32_t)i);
                for (Item& it : g_items) if (it.id < 0 && it.ptr == p) it.id = i;
            }
        }
    }
    debug_mouse_tick();
    const bool debug_mouse = !g_debug_steps.empty();
    const bool active = menu_layer_wanted(skippable) || (debug_mouse && (rd32(ADDR_mainGameMode) != 0 ||
                        (int8_t)rd8(ADDR_pauseMode) != 0 || skippable || rd8(ADDR_frontEndMode) == 17));
    g_record = active || g_log;
    if (g_log) log_items("draw");
    if (active != g_active.load(std::memory_order_relaxed)) {
        g_active.store(active, std::memory_order_relaxed);
        if (!active && !debug_mouse) taps_clear();
        if (active) { // mouse movement made before (aiming in play) is not a hover in the menu that opens
            g_seen_moves = g_mouse_moves.load(std::memory_order_relaxed);
            g_wanted = -100; g_hovered = -100; g_wanted_screen = "";
        }
    }
    std::deque<Event> events;
    {
        std::lock_guard lock(g_events_mutex);
        events.swap(g_events);
    }
    if (g_dump_request) { g_dump_request = false; dump_ram(ctx); }
    if (!active && !debug_mouse) { g_nav.on = false; g_typing.store(false); taps_tick(); return; }

    const Screen screen = read_screen(ctx, skippable);
    g_typing.store(screen.kind == Kind::Keyboard, std::memory_order_relaxed);
    if (screen.kind != Kind::Keyboard) taps_drop_writes();
    if (g_log) {
        static std::string last;
        char buf[160];
        std::snprintf(buf, sizeof buf, "[menu] screen %s: selection %d, %d targets, state %d\n", screen.name, screen.current,
            (int)screen.targets.size(), screen.kb != 0 ? (int)rd8(screen.kb + KB_STATE) : -1);
        if (last != buf) { last = buf; std::fputs(buf, stderr); }
        static uint32_t logged_keys = 0;
        if (screen.kind == Kind::Keyboard && logged_keys != screen.kb) {
            logged_keys = screen.kb;
            std::string keys;
            for (int i = 0; i < KB_KEY_COUNT; i++) { char b[8]; std::snprintf(b, sizeof b, " %02X", keyboard_char(screen, i)); keys += b; }
            std::fprintf(stderr, "[menu] keyboard keys:%s\n", keys.c_str());
        }
    }

    // hover: a real mouse movement onto a target makes it the wanted one; the selection is moved there, tick after
    // tick, until it gets there. A quick sweep over several items ends on the last one even while the steps toward an
    // earlier one are still going (they turn toward the new one). Keys, the wheel and clicks drop the wish. Where the
    // game's selection byte moves its highlight (Screen::sel_addr) it is set at once.
    const uint32_t moves = g_mouse_moves.load(std::memory_order_relaxed);
    if (std::strcmp(g_wanted_screen, screen.name) != 0) { g_wanted = -100; g_hovered = -100; g_wanted_screen = screen.name; }
    if (moves != g_seen_moves) {
        g_seen_moves = moves;
        const Target* t = target_at(screen, g_mouse_x.load(), g_mouse_y.load());
        const int index = (t != nullptr && t->direct == 0) ? t->index : -100;
        if (index != g_hovered) { g_hovered = index; g_wanted = index; g_hover_tries = 0; }
    }
    if (g_wanted != -100) {
        if (g_wanted == screen.current) { // there: steps still heading elsewhere stop; the wish ends once no tap is left
            if (g_nav.on && g_nav.press == 0) g_nav.on = false;
            if (taps_idle()) g_wanted = -100;
        }
        else if (g_nav.on && g_nav.press != 0) {}        // a click's steps: they finish first
        else if (screen.kind == Kind::Keyboard) {
            wr32(screen.kb + KB_CURSOR, (uint32_t)g_wanted); g_wanted = -100;
            call_game(amSndPlay, ctx, { SND_MOVE, 0 });
        }
        else if (screen.sel_addr != 0 && g_wanted >= 0 && g_wanted < screen.sel_count) {
            g_nav.on = false; select_now(ctx, screen, g_wanted); g_wanted = -100;
        }
        else if (const Target* mt = screen.map_direct ? target_of(screen, g_wanted) : nullptr;
                 mt != nullptr && jfg::worldmap_point_at(ctx, mt->map_point, mt->map_text)) {
            g_nav.on = false; g_wanted = -100;
        }
        else if (screen.kind != Kind::Steps) g_wanted = -100;
        else if (g_nav.on) { if (g_nav.target != g_wanted) { g_nav.target = g_wanted; g_nav.steps = g_nav.stuck = 0; } }
        else if (taps_idle()) { if (g_hover_tries++ < 2) nav_start(screen, g_wanted, 0); else g_wanted = -100; }
    }

    for (const Event& e : events) {
        switch (e.kind) {
        case Ev::Click: {
            g_wanted = -100;
            if (screen.kind == Kind::Skip) { // the logo screens: START skips them; a cutscene in play: nothing
                if (!screen.play_scene) tap(BTN_START);
                break;
            }
            if (screen.carousel && (e.x < CAROUSEL_LEFT || e.x > CAROUSEL_RIGHT)) { // a hero at the side: turn to them
                tap(0, e.x < CAROUSEL_LEFT ? -80 : 80, 0);
                break;
            }
            if (screen.kind == Kind::None) { tap(BTN_A); break; }    // a screen without known targets: A
            const Target* t = target_at(screen, e.x, e.y);
            if (t == nullptr) break;
            if (t->direct != 0) tap(t->direct);
            else if (screen.kind == Kind::Keyboard) {
                if (t->index != screen.current) call_game(amSndPlay, ctx, { SND_MOVE, 0 }); // the cursor's move
                keyboard_press(screen, t->index);
            }
            else if (t->index == screen.current && !g_nav.on) tap(t->press);
            else if (screen.sel_addr != 0 && t->index >= 0 && t->index < screen.sel_count) {
                select_now(ctx, screen, t->index);
                nav_start(screen, t->index, t->press); g_nav.delay = CLICK_DELAY; // the press once the menu has taken it
            }
            else if (screen.map_direct && jfg::worldmap_point_at(ctx, t->map_point, t->map_text)) {
                nav_start(screen, t->index, t->press); g_nav.delay = CLICK_DELAY;
            }
            else nav_start(screen, t->index, t->press);
            break;
        }
        case Ev::Confirm: // Space
            g_nav.on = false; g_wanted = -100;
            tap(screen.kind == Kind::Skip && !screen.play_scene ? BTN_START : BTN_A);
            break;
        case Ev::RightClick:
        case Ev::Back:
            g_nav.on = false; g_wanted = -100;
            tap(BTN_B);
            break;
        case Ev::Text: // the name keyboard: the key with that letter (value: the character; x 1: a key repeat)
            if (screen.kind == Kind::Keyboard && !(e.x > 0 && g_taps.size() >= REPEAT_QUEUE))
                keyboard_press(screen, keyboard_key_for(screen, e.value));
            break;
        case Ev::Backspace: // the name keyboard's delete key (x 1: a key repeat, dropped while presses are queued)
            if (e.x > 0 && g_taps.size() >= REPEAT_QUEUE) break;
            if (screen.kind == Kind::Keyboard) keyboard_press(screen, keyboard_key_for(screen, KB_CHAR_DELETE));
            else if (e.x <= 0) tap(BTN_B);
            break;
        case Ev::Enter: // the name keyboard: END; START where play's START is wanted; A elsewhere
            g_nav.on = false; g_wanted = -100;
            if (screen.kind == Kind::Keyboard) keyboard_press(screen, keyboard_key_for(screen, KB_CHAR_END));
            else tap(screen.enter_is_start ? BTN_START : BTN_A);
            break;
        case Ev::Prev: tap(BTN_CL); break;
        case Ev::Next: tap(BTN_CR); break;
        case Ev::Wheel:
            g_nav.on = false; g_wanted = -100;
            if (screen.wheel_sideways) tap(0, e.value > 0 ? 80 : -80, 0);
            else tap(0, 0, e.value > 0 ? 80 : -80);
            break;
        case Ev::Step: g_nav.on = false; g_wanted = -100; tap(0, (int)e.x * 80, (int)e.y * 80); break;
        case Ev::Start: g_nav.on = false; g_wanted = -100; tap(BTN_START); break;
        default: break;
        }
    }
    nav_tick(screen);
    taps_tick();
}

} // namespace jfg

// --- input thread entry points (src/input/input.cpp, src/input/controls.cpp) ----------------------------------------

// 1 while the game's menus take mouse and keyboard (controls.cpp swaps in the menu keys).
extern "C" int jfg_menu_input_active(void) {
    return jfg::g_active.load(std::memory_order_relaxed) ? 1 : 0;
}

// 1 while the name keyboard is up: the letter keys type (controls.cpp leaves WASD off the stick).
extern "C" int jfg_menu_typing(void) {
    return jfg::g_typing.load(std::memory_order_relaxed) ? 1 : 0;
}

// The virtual controller's taps, added to the real controller's state at each poll.
extern "C" void jfg_menu_virtual_pad(uint16_t* buttons, float* x, float* y) {
    const uint32_t v = jfg::g_virtual.load(std::memory_order_relaxed);
    if (v == 0) return;
    *buttons |= (uint16_t)(v & 0xFFFF);
    const int8_t sx = (int8_t)((v >> 16) & 0xFF), sy = (int8_t)((v >> 24) & 0xFF);
    if (sx != 0) *x = sx / 80.0f;
    if (sy != 0) *y = sy / 80.0f;
}

// SDL events (input thread). Returns 1 when the event was used by the game's menus.
extern "C" int jfg_menu_sdl_event(const SDL_Event* event) {
    using namespace jfg;
    switch (event->type) {
    case SDL_MOUSEMOTION:
    case SDL_MOUSEBUTTONDOWN: {
        int wx = 0, wy = 0;
        if (event->type == SDL_MOUSEMOTION) { wx = event->motion.x; wy = event->motion.y; }
        else { wx = event->button.x; wy = event->button.y; }
        // SDL gives window points; RT64's view is in pixels
        SDL_Window* window = SDL_GetWindowFromID(event->type == SDL_MOUSEMOTION ? event->motion.windowID : event->button.windowID);
        float sx = 1.0f, sy = 1.0f;
        if (window != nullptr) {
            int pw = 0, ph = 0, ww = 0, wh = 0;
            SDL_GetWindowSize(window, &ww, &wh);
            recomp_get_window_size_in_pixels(window, &pw, &ph);
            if (ww > 0 && wh > 0) { sx = (float)pw / ww; sy = (float)ph / wh; }
        }
        float gx = -1, gy = -1;
        if (!window_to_game(wx * sx, wy * sy, gx, gy)) { gx = -1; gy = -1; }
        g_mouse_x.store(gx, std::memory_order_relaxed);
        g_mouse_y.store(gy, std::memory_order_relaxed);
        if (event->type == SDL_MOUSEMOTION) { g_mouse_moves.fetch_add(1, std::memory_order_relaxed); return 0; }
        if (!g_active.load(std::memory_order_relaxed)) return 0;
        if (event->button.button == SDL_BUTTON_LEFT) push_event(Ev::Click, 0, gx, gy);
        else if (event->button.button == SDL_BUTTON_RIGHT) push_event(Ev::RightClick, 0, gx, gy);
        else return 0;
        return 1;
    }
    case SDL_MOUSEWHEEL:
        if (!g_active.load(std::memory_order_relaxed)) return 0;
        if (event->wheel.y != 0) push_event(Ev::Wheel, (event->wheel.y * (event->wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1)) > 0 ? 1 : -1);
        return 1;
    case SDL_KEYDOWN: {
        if (!g_active.load(std::memory_order_relaxed)) return 0;
        const SDL_Scancode sc = event->key.keysym.scancode;
        const bool repeat = event->key.repeat != 0;
        if (g_typing.load(std::memory_order_relaxed)) {
            // the name keyboard: letters, digits and the few signs it has; Enter ends, Backspace deletes
            if (sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER) { if (!repeat) push_event(Ev::Enter); return 1; }
            if (sc == SDL_SCANCODE_BACKSPACE) { push_event(Ev::Backspace, 0, repeat ? 1.0f : -1.0f); return 1; }
            int c = 0;
            if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) c = 'A' + (sc - SDL_SCANCODE_A);
            else if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) c = '1' + (sc - SDL_SCANCODE_1);
            else if (sc == SDL_SCANCODE_0) c = '0';
            else if (sc == SDL_SCANCODE_MINUS || sc == SDL_SCANCODE_KP_MINUS) c = '-';
            else if (sc == SDL_SCANCODE_PERIOD || sc == SDL_SCANCODE_KP_PERIOD) c = '.';
            else if (sc == SDL_SCANCODE_APOSTROPHE) c = '\'';
            else if (sc == SDL_SCANCODE_SPACE) c = ' ';
            else if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9) c = '1' + (sc - SDL_SCANCODE_KP_1);
            else if (sc == SDL_SCANCODE_KP_0) c = '0';
            if (c != 0) { push_event(Ev::Text, c, repeat ? 1.0f : -1.0f); return 1; }
            return 0; // arrows move the cursor as in any menu
        }
        if (sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER) { if (!repeat) push_event(Ev::Enter); return 1; }
        if (sc == SDL_SCANCODE_SPACE) { if (!repeat) push_event(Ev::Confirm); return 1; }
        if (sc == SDL_SCANCODE_BACKSPACE) { if (!repeat) push_event(Ev::Back); return 1; }
        if (sc == SDL_SCANCODE_P) { if (!repeat) push_event(Ev::Start); return 1; }
        if (sc == SDL_SCANCODE_Q) { if (!repeat) push_event(Ev::Prev); return 1; }
        if (sc == SDL_SCANCODE_E) { if (!repeat) push_event(Ev::Next); return 1; }
        return 0;
    }
    default:
        return 0;
    }
}
