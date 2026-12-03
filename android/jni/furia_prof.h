// The Android build's GPU profiler and its experiment switches (off by default).
//
// Switches: <files dir>/prof.txt, key=value a line, read when the renderer is made
// (each time the wallpaper is set up after the last Engine went):
//   prof=1          timestamps and counters (below); tables every 5 s
//   rate=0          no 5 s rate line (default 1)
//   kind=N          FuryScene::set_kind: 0 the game's roll (default), 1 morph,
//                   2 dynamic, 3 static
//   glitch=0        the backdrop's scripts not drawn (FuryScene::show_fx(false))
//   fx=k=0,k=0      FuryEffects keys off (glow, band, scanlines, bloom, trail,
//                   start_effect, ...: fury_scene.h)
//   present_only=1  the frame's own command buffers not submitted: our present
//                   pass alone (the logic still runs)
//   seed=N          the logic's rand() seed (default: the clock): the same shots
//                   in every run, for comparing switches
//   particles_scissor=1  (with prof=1) the instanced particle draw gets a 1x1
//                   scissor: its vertices and binning run, almost no fragment
//   merge=0         each strip run a pass a draw (FuryScene::merge_strips(false)),
//                   as before 12-03: the A/B of the merge
//   depth_drop=0    draw 1 keeps its depth attachment (Player::drop_dead_depth(false))
//   The particle draw (the instanced pipelines: an instance-rate binding), with
//   prof=1, experiments that change pixels:
//   p_nocolor=1     colour writes masked (the fragment program still runs)
//   p_flatfs=1      its fragment program replaced by a constant (no texture,
//                   no discard), the blend kept
//   p_nodepthtest=1 depth test off (the attachment kept, when there is one)
//   p_collapse=1    the 4 corners all zero: every quad collapses to its point
//   p_prog=K        every particle draw bound with variant K's pipeline (0 = draw 1's
//                   own, then the variants in record order: modes 2, 9, 10, 11, 5
//                   in data/720.rec): the content (constants, clouds) of the
//                   logic's mode, the program of another
//   spv=<file>      the SPIR-V container <files dir>/<file> in place of data/720.spv
//                   (an optimised one, tools/spv_opt.py; pushed with adb and run-as)
//   p_depthclamp=1  depth clamp on for draw 1: no near/far clipping
//   stats=1         pipeline-statistics query around the draw: vertex and
//                   fragment invocations, primitives in and out of the clipper
//   split_submit=1  the frame's command buffers in a batch without the swapchain
//                   image's wait; only the present pass waits for the image
//
// prof=1: the global vk* entry points the player records with (vk.h) are wrapped
// before the record is prepared. Every render pass end and every transfer command
// (copy, blit, clear, upload) in the live command buffers gets a
// vkCmdWriteTimestamp(BOTTOM_OF_PIPE) after it; a command buffer of our own at the
// head of each submit resets the pool and stamps the start. An item's time is its
// stamp minus the one before it in submission order: on a tiler, the time from the
// previous pass's completion to this one's, which holds this pass's binning,
// rendering and resolve/store, and any barrier wait between. The stamps also stop
// passes from overlapping: the sum is an upper bound of the unprofiled frame
// (compare the rate lines with prof=0). player.cpp's draw markers
// (fury_prof_mark) label each item with its draw. Counted at record time per
// command buffer: passes, draws, pipeline and set binds, barriers and layout
// transitions, copies and their bytes; per frame: descriptor updates, memory
// allocations, queue waits. Logs to logcat (FURIA-LWP) and
// <files dir>/prof/window_NNN.txt (every item).
#pragma once
#include "player.h"

#include <string>
#include <vector>

struct ProfConfig {
    bool prof = false, rate = true, glitch = true, present_only = false, split_submit = false;
    int kind = 0;
    bool has_seed = false, particles_scissor = false, merge = true, depth_drop = true;
    bool p_nocolor = false, p_flatfs = false, p_nodepthtest = false, p_collapse = false, stats = false, p_depthclamp = false;
    int p_prog = -1;
    std::string spv;   // spv=<file>: the .spv container read from <files dir>/<file> in place of data/'s
    uint32_t seed = 0;
    std::vector<std::string> fx_off;
    std::string text;   // as read, for the log
};
ProfConfig prof_config(const std::string& files_dir);

// After Gpu::init, before Player::load: wraps the entry points (prof=1 only).
void prof_install(Gpu& g, const std::string& files_dir, const ProfConfig& cfg);
bool prof_on();
// After FuryScene::start: names the frame's command buffers. `all`: the player's
// frame_commands with every segment; instanced / glow: whether those are in it.
void prof_roles(const VkCommandBuffer* all, uint32_t n, bool instanced, bool glow);
void prof_role(VkCommandBuffer cb, const char* name);   // one more (our present pass)
// Each frame, after its fence: reads the last frame's stamps; returns the command
// buffer to submit first.
VkCommandBuffer prof_frame_begin();
// The frame as submitted (without prof_frame_begin's), and the logic's state.
void prof_frame_submitted(const VkCommandBuffer* cbs, uint32_t n, int kind, int mode, int path, bool fx_on, bool start_on);
// Every 5 s window (the rate line's): the tables.
void prof_window(double ms);
// Before Gpu::destroy.
void prof_uninstall(Gpu& g);
