// Jet Force Gemini port: values shared with RT64 (patches/rt64-jfg.patch), read and written by its threads.
#pragma once

#include <atomic>
#include <cstdint>

extern std::atomic<uint32_t> rt64_jfg_screen_fb;      // lib/rt64/src/hle/rt64_state.cpp (JFG patch): framebuffer of the latest screen update
extern std::atomic<uint32_t> rt64_jfg_screen_updates; // ... and how many screen updates RT64 has taken

extern std::atomic<uint32_t> rt64_jfg_present_count; // lib/rt64/src/hle/rt64_present_queue.cpp (JFG patch)
// lib/rt64/src/hle/rt64_present_queue.cpp: the frame being presented, set right before the render hook (same thread).
struct RT64JfgPresentInfo {
    uint32_t fbAddress;  // the framebuffer the VI shows
    float weight;        // (i + 1) / frames presented for that game frame, 1 without in-between frames
    float viewX, viewY, viewWidth, viewHeight; // where the framebuffer lands in the window, in pixels
    uint32_t fbWidth, fbHeight; // 0 when nothing is shown
    float frameWeight;   // the weight RT64 rendered this frame with (between the game frame before and this one)
};
extern RT64JfgPresentInfo rt64_jfg_present_info;
extern std::atomic<int> rt64_jfg_ssao;            // lib/rt64/src/render/rt64_framebuffer_renderer.cpp (JFG patch)
extern std::atomic<float> rt64_jfg_ssao_strength;
extern std::atomic<float> rt64_jfg_ssao_radius;
extern std::atomic<int> rt64_jfg_bloom;
extern std::atomic<int> rt64_jfg_paused;
extern std::atomic<float> rt64_jfg_bloom_intensity;
extern std::atomic<float> rt64_jfg_bloom_threshold;
extern std::atomic<float> rt64_jfg_bloom_radius;
extern std::atomic<float> rt64_jfg_fov_tan;
extern std::atomic<int> rt64_jfg_fog;
extern std::atomic<int> rt64_jfg_fog_blocked;
extern std::atomic<uint32_t> rt64_jfg_fog_drawn;
extern std::atomic<uint32_t> rt64_jfg_fog_game_scenes;
extern std::atomic<float> rt64_jfg_fog_start;
extern std::atomic<float> rt64_jfg_fog_end;
extern std::atomic<float> rt64_jfg_fog_density;
extern std::atomic<uint32_t> rt64_jfg_fog_color;
extern std::atomic<int> rt64_jfg_vignette;
extern std::atomic<int> rt64_jfg_float_wanted; // High Fidelity, read once when the renderer starts
extern std::atomic<int> rt64_jfg_float_target; // ... what it took (1: float targets, so High Fidelity can show)
extern std::atomic<int> rt64_jfg_hdr_wanted;   // HDR output, read once when the renderer starts
extern std::atomic<int> rt64_jfg_hdr_active;   // ... and whether the display took it (scRGB)
extern std::atomic<float> rt64_jfg_hdr_paper_white; // nits, every frame
extern std::atomic<float> rt64_jfg_hdr_peak;        // nits, every frame
extern std::atomic<uint32_t> rt64_jfg_hifi_water_scenes; // scenes drawn with High Fidelity's water so far (jfg_hifi_water.cpp)
// Something disturbed High Fidelity's water at x, z, where its surface is at y. With speed 0 a ring spreads from there:
// strength under 1 for a body standing in it, 1.2 to 4 for a landing by how fast it came down (bigger, longer-lived rings,
// foam and more spray the harder). With a speed (units a second) and the unit direction it went, it is a piece of the
// wake of something moving through the water: send one every few units of its path. Any thread.
void rt64_jfg_hifi_ripple(float x, float y, float z, float strength, float dirX, float dirZ, float speed);
// The view from under water: the eye RT64 last drew with, and the port's answer: the height of the water surface over it
// and when that was found (steady clock, milliseconds; 0 = none there). jfg_hifi_water.cpp.
extern std::atomic<float> rt64_jfg_hifi_eye[3];
extern std::atomic<float> rt64_jfg_hifi_under_y;
extern std::atomic<int64_t> rt64_jfg_hifi_under_at;
extern std::atomic<float> rt64_jfg_vignette_strength;
extern std::atomic<float> rt64_jfg_vignette_size;
