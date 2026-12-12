// Draws a frame.rec (tools/recorder/fury_rec.h) with Vulkan: the frame as
// the ps3recomp draw engine handed it to its backend, its pipelines already
// in SPIR-V (frame.spv). Translations of RSX state follow the port's Vulkan
// backend (ps3recomp rsx_vulkan_backend.c, MIT).
#pragma once
#ifdef FURIA_METAL_BACKEND
#include "furia_metal_player.h"
#else
#include "vk.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <vector>

// FURY_MEM_LOG=<file>: a memory account, appended to <file>. fury_mem_log()
// is that file, or null (unset: nothing is recorded or measured anywhere).
// fury_mem_stage() writes one line: the process's private bytes (commit) now
// and since the last stage. Player::mem_report() lists every image and
// buffer the player allocated (what, size, the draws that use it), the
// pipelines it made and its host copies.
FILE* fury_mem_log();
size_t fury_private_bytes();
double fury_dedicated_bytes();   // this process's dedicated GPU memory (pdh.dll), -1 if unknown
void fury_mem_stage(const char* what);
// Build-time marks: fury_time_stage(what) calls fury_time_mark with a label
// as the record's preparation passes each step (Player::load / prepare /
// build, the clouds, the scene; step true), and with details that are no step
// (fury_time_note; step false). Set by the Android build (its log); else
// FURY_TIME_LOG=<file> appends the steps with their times there. Neither:
// one test of a pointer, nothing measured.
extern void (*fury_time_mark)(const char* what, bool step);
void fury_time_stage(const char* what);
void fury_time_note(const char* what);
bool fury_time_on();
#ifdef __ANDROID__
// The Android build's profiler (android/jni/furia_lwp.cpp): when set, called
// as the live recording reaches each draw's marker, with the command buffer
// that draw's commands go to. Null (the default): nothing.
extern void (*fury_prof_mark)(VkCommandBuffer cmd, uint32_t draw);
// The profiler's experiments: set before Gpu::init, which then enables the
// features they need (pipeline statistics, depth clamp) where the device has
// them. False: nothing.
extern bool fury_prof_pipeline_stats;
#endif

struct Gpu {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t family = 0;
    VkPhysicalDeviceMemoryProperties mem{};
    VkPhysicalDeviceProperties props{};
    VkFormat depth_format = VK_FORMAT_UNDEFINED;
    bool depth_has_stencil = false;
    VkFormat depth_only_format = VK_FORMAT_UNDEFINED;   // D32 alone where it is depth_format's depth (Gpu::init)
    bool sample_shading = false;           // antialiased targets need it (Player::ms_*)
    bool alpha_to_one = false;             // ANTI_ALIASING_CONTROL bit 8 (rsx_vk_ms_key.h)
    bool has_compute = false;              // graphics queue also supports compute dispatches
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    // The cache the Player makes its pipelines with: null (the default; Windows),
    // none. Android sets one after init, loaded from and saved to the app's files
    // (android/jni/furia_lwp.cpp), and destroys it before destroy().
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;

    bool init(bool want_surface, std::string& err);
    void destroy();
    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const;
    void begin();
    void submit_wait();
};

struct Buffer {
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint8_t* map = nullptr;
    VkDeviceSize size = 0, used = 0;
};

struct Image {
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;     // what samplers and attachments use
    VkImageView zview = VK_NULL_HANDLE;    // depth: its depth aspect alone, to sample
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, mips = 1;
    uint32_t rec_w = 0, rec_h = 0;         // recorded dimensions (differ from w/h when set_render_scale is used)
    uint32_t base_mip = 0;                 // non-zero for zero-copy mip-slice target views
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
};

class Player {
public:
    explicit Player(Gpu& gpu) : g(gpu) {}
    ~Player();
    // ring_bytes: host memory for uploads (and, when verifying, every draw's data).
    bool load(const std::string& rec_path, const std::string& spv_path, std::string& err,
              VkDeviceSize ring_bytes = 256u << 20);

    // Verification: draw the recorded frame once, up to `last_draw`.
    //   dump_inputs: before each draw, every texture unit bound to a colour
    //     target is read back to <dir>/dNNN_tU.rgba (u32 w, h, then R,G,B,A rows)
    //   dump_final: afterwards every colour target, <dir>/targetID.rgba, and the
    //     one the last draw wrote again as <dir>/last.rgba
    bool replay(uint32_t last_draw, const std::string& dump_inputs, const std::string& dump_final,
                std::string& err);

    // Live: make every resource and record draws 1..last_draw into one
    // command buffer, submitted again each frame (frame_commands); the
    // targets keep their contents from frame to frame, as the game's do.
    // output() is the target the last draw writes.
    //   per_frame: draws whose constants and vertices the CPU rewrites each
    //     frame (patch()), kept in host memory; the rest go to GPU memory.
    //   carry: {from, to} object ids copied at the end of every frame, and
    //     once {to, from} before the first: the game's ping-pong pairs, which
    //     swap from frame to frame where the recording has one frame's roles.
    //   segments: runs of draws first..last, adjacent and in order, each
    //     recorded apart, so that a frame can draw any of them or none
    //     (frame_commands). A frame without some is the commands of the
    //     recording minus those draws, as if they were not in it: each
    //     segment starts from the antialiased targets' twin/grid states the
    //     first found and its end converts them back to those (Player::ms_*),
    //     so every segment, and the commands after the last, hold whichever
    //     ran before them.
    //   reads: rectangles of colour targets copied into host memory at the
    //     end of every frame (after the carries) and once by prepare(), so
    //     that read_data(i) holds the last finished frame's pixels (R, G, B,
    //     A bytes, rows of w * 4) once its fence has signalled.
    struct Carry { uint32_t from, to; };
    struct Segment { uint32_t first, last; };
    struct Read { uint32_t obj, x, y, w, h; };
    bool prepare(uint32_t last_draw, std::string& err, const std::vector<uint32_t>& per_frame = {},
                 const std::vector<Carry>& carry = {}, const std::vector<Segment>& segments = {},
                 const std::vector<Read>& reads = {});
    // Pipelines made ahead (Android's rebuild): after load(), before prepare(),
    // premake() makes the pipelines `keys` name (an earlier build's keys(), of
    // the same record and settings) on `threads` threads at once. build() then
    // finds them made, by the same key, from the same create info; those it
    // does not ask for are destroyed after it (premade_drop). Keys of another
    // record or set of programs: skipped or dropped. Nothing drawn changes.
    // keys(): after prepare(), the pipelines that build used.
    struct PipeKey { uint32_t kind = 0;   // 0: a draw's pipeline (pipeline()), 1: a conversion (ms_pipeline())
                     uint32_t id = 0;     // the pipeline id, or the conversion's op
                     uint32_t ms_key = 0, fmt = 0;   // fmt: depth_fmt (resolved), or the conversion's format
                     uint32_t with_depth = 0, instanced = 0, square = 0; };
    bool premake(const std::vector<PipeKey>& keys, unsigned threads);
    const std::vector<PipeKey>& keys() const { return keys_; }
    uint32_t premade() const { return premade_n_; }          // made by premake
    uint32_t premade_unused() const { return premade_left_; } // of them, dropped after build
    const uint8_t* read_data(size_t i) const { return i < read_at_.size() ? read_buf_.map + read_at_[i] : nullptr; }
    // The command buffers of one frame, to submit in this order in one
    // vkQueueSubmit: the draws before the segments, segment i for each bit i
    // of `segments`, the draws after them (1 without segments). `out` has
    // room for max_commands().
    uint32_t frame_commands(VkCommandBuffer* out, uint32_t segments = 0) const;
    uint32_t max_commands() const { return 6 + (uint32_t)seg_cmds_.size(); }

    // A draw whose blend constants change from frame to frame (the glow, draw
    // 3): before prepare(), the draw and the constants it can take; prepare()
    // records it once for each into a command buffer of its own (what follows
    // goes to another), so a frame picks one by select_blend() at no cost.
    // The draw must come before the segments and not be the instanced one,
    // and one of `choices` must be its recorded constants: blend_choice()
    // starts there. Other draws keep their recorded constants.
    // Before prepare(): draws left out of the live command buffers (effect
    // toggles): no command, no data; a colour snapshot only those draws
    // sample is not taken either. Not the instanced draw or the blend
    // choices' draw. Empty (the default): the recording as it is.
    void skip_draws(const std::vector<uint32_t>& draws) { skip_ = draws; }
    // Before prepare(), the live path only: runs of draws first..last whose
    // consecutive draws may share one render pass (FuryScene: the strip runs).
    // A draw of a run joins the pass the draw before it left open when only
    // state lies between them (targets, pipeline, constants, textures,
    // viewport, scissor, stencil reference, blend constants, depth bias,
    // sample grid, a mark that starts or ends no segment), it goes to the
    // same command buffer with the same attachments, depth, sample grid and
    // render area, its attachments and textures need no conversion, and no
    // texture it samples is an image of the pass; anything else ends the pass
    // first (EndRendering and the barrier every pass ends with). The same
    // draws, state and order: only the pass boundaries between them go.
    // merge_note(): after prepare, what merged, and where outside the runs
    // the rule holds too (not merged).
    void merge_runs(const std::vector<Segment>& runs) { merge_ = runs; }
    const std::string& merge_note() const { return merge_note_; }
    // Before prepare(), the live path: a draw whose depth test cannot fail (the
    // image holds its clear value 1.0, the draw writes no depth, tests no
    // stencil, compares LEQUAL or ALWAYS) is drawn without the attachment
    // (default on; off: as before 12-04). depth_note(): after prepare, which.
    void drop_dead_depth(bool on) { drop_depth_ = on; }
    const std::string& depth_note() const { return depth_note_; }
    // Before prepare(), the live path: a colour target cleared (REC_CLEAR_COLOR)
    // whose next use is a drawn draw into it antialiased, with nothing but
    // clears or a segment boundary between, gets its twin at the clear and both
    // are cleared: the conversion of the cleared grid into the twin at that draw
    // (every sample the grid texel, i.e. the clear value) goes (default on; off:
    // the twin made at the draw and converted, as before 12-04).
    void twin_clear(bool on) { twin_clear_ = on; }
    // Before prepare(), the live path: a draw that overwrites every sample of its
    // one colour target, and that begins its pass, loads it DONT_CARE (default
    // on; off: LOAD, as before 12-04). Proven at prepare from the stream: no
    // blend, mask RGBA, no alpha test, no depth or stencil test, no discard or
    // sample mask in the fragment program, no alpha to coverage and the sample
    // mask full, scissor and viewport over the render area, no texture an image
    // of the pass, no triangle culled, and the vertex program's position (the
    // recorded HLSL's o[0], the forms overwrite_full reads) putting two
    // triangles on one rectangle over the whole area (to 1/64 pixel: every
    // sample inside), z in [0, w]. Its vertices and vertex constants must be
    // the recorded ones every frame: a per_frame draw qualifies only when listed
    // by fixed_geometry(), and its patch() then has no vs or verts (its
    // fragment constants only). overwrite_note(): after prepare, which.
    // tools/overwrite_check.py is the same proof, offline.
    void dont_care_loads(bool on) { dont_care_ = on; }
    void fixed_geometry(const std::vector<uint32_t>& draws) { fixed_ = draws; }
    const std::string& overwrite_note() const { return overwrite_note_; }
    // Before prepare(): optional high-resolution output target (e.g. 2560x1440,
    // 3840x2160, 5120x2880) when playing 1080.rec. Full-res targets scale to
    // out_w x out_h, half-res targets (and glitch mip chains) to out_w/2 x out_h/2,
    // while bloom (480x270) and exposure (240x135) stay at recorded sizes.
    void set_render_scale(uint32_t out_w, uint32_t out_h) { scale_w_ = out_w; scale_h_ = out_h; }
    struct Blend { float k[4]; };
    void blend_choices(uint32_t draw, const std::vector<Blend>& choices) { blend_draw_ = draw; blend_k_ = choices; }
    void select_blend(uint32_t k) { if (k < blend_cmds_.size()) blend_sel_ = k; }
    uint32_t blend_choice() const { return blend_sel_; }
    const Image* output() const { return output_; }

    // Before prepare(): the object draw `draw` binds as target 0 (unit < 0)
    // or samples on texture unit `unit`, as recorded; 0 if none.
    uint32_t bound(uint32_t draw, int unit) const;
    // Before prepare(): draw `draw` as recorded: vertex count and stride,
    // blend on, its first target's size, and the image on texture unit 0
    // (through views and snapshots) with its size and mip count; zeros where
    // none. draws(): the recording's draw count.
    struct DrawInfo { uint32_t nverts = 0, stride = 0, blend = 0, target_w = 0, target_h = 0,
                      tex = 0, tex_w = 0, tex_h = 0, tex_mips = 0; };
    DrawInfo draw_info(uint32_t draw) const;
    uint32_t draws() const;
    // Before prepare(): draw `draw`'s recorded fragment constant `reg` (its
    // inline constants as uploaded); false when it has none there.
    bool recorded_ps(uint32_t draw, uint32_t reg, float out[4]) const;
    // Before prepare(): the draws up to `last` (variants not counted) that
    // sample image `obj` on any unit, through its views and snapshots.
    std::vector<uint32_t> samplers_of(uint32_t obj, uint32_t last) const;

    // A per_frame draw's data, written in place while no frame is in flight:
    // vs float4[512] (+ the viewport transform), ps its inline constants,
    // verts nverts * stride bytes.
    struct Patch { float (*vs)[4] = nullptr; float (*ps)[4] = nullptr; uint8_t* verts = nullptr;
                   uint32_t nverts = 0, stride = 0; };
    Patch* patch(uint32_t draw) { auto it = patches_.find(draw); return it == patches_.end() ? nullptr : &it->second; }

    // An instanced draw (the particle draw): recorded as the engine expanded
    // it, 4 vertices a point (each attribute repeated, the corner stream
    // attribute 3 cycling) and indices q*4 + 0, 1, 2, 2, 3, 0. Live it is
    // drawn instead as one instance a point, 6 indices of the 4 corners each,
    // so the same triangles in the same order, from resident sources: per
    // point 48 bytes, attributes 0, 1, 2 as float4, read from source a, and
    // attribute 5 (when the layout has it) from the first float4 of source b.
    // Instance count min(count a, count b).
    //   instance(): before prepare(); the sources' memory is read by
    //     prepare() only (copied into GPU memory). a, b: the first selection.
    //   recorded_sources(): before prepare(), the sources whose points equal
    //     the recorded vertices (a: attributes 0-2; b: attribute 5), -1 when
    //     none (b: or the layout has no attribute 5).
    //   check_sources(): before prepare(), sources a, b expanded as the
    //     record has them, byte for byte against the recorded draw (count,
    //     every vertex, indices); one line of report.
    //   select_sources(): live, while no frame is in flight. A change
    //     re-records the draw's own small command buffer (bindings, offsets,
    //     instance count); nothing is uploaded or allocated.
    struct InstanceSource { const void* points = nullptr; uint32_t count = 0; };
    bool instance(uint32_t draw, const std::vector<InstanceSource>& sources, uint32_t a, uint32_t b, std::string& err);
    void recorded_sources(int& a, int& b) const;
    bool check_sources(uint32_t a, uint32_t b, std::string& report) const;
    void select_sources(uint32_t a, uint32_t b);
    uint32_t instances() const { return inst_n_; }
    // Variants of the instanced draw (fury_rec.h REC_VARIANT_MARK; made by
    // tools/rec_splice.py variants): another pipeline and constant block
    // each, the rest of the draw's state as recorded (checked). prepare()
    // makes every variant's pipeline and descriptor set and keeps its
    // constants in host memory like a per_frame draw's; variant 0 is the
    // draw as recorded. variants(): after prepare, 0 when not instanced.
    //   variant_patch(k): its constants (vs, ps), recorded values until
    //     written; no vertices.
    //   variant_has_b(k): its layout has attribute 5 (source b's position).
    //   select_instanced(): live, while no frame is in flight: the variant
    //     and the sources from the next frame on; a change re-records the
    //     draw's own command buffer, as select_sources; nothing is created,
    //     uploaded or allocated.
    uint32_t variants() const { return (uint32_t)inst_vars_.size(); }
    Patch* variant_patch(uint32_t k) { return k < inst_vars_.size() ? patch(inst_vars_[k].mark) : nullptr; }
    bool variant_has_b(uint32_t k) const { return k < inst_vars_.size() && inst_vars_[k].has_b; }
    uint32_t variant() const { return inst_var_; }
    void select_instanced(uint32_t variant, uint32_t a, uint32_t b);

    // An image to <path>: u32 w, h, then the rows (R,G,B,A for colour).
    bool readback(const Image& im, const std::string& path);

    // Live, after prepare() of both, while neither has a frame in flight:
    // the colour targets this player's frame writes (a drawn draw's targets,
    // a copy's destination, a carry's), and their antialiased twins, copied
    // from `old`'s objects of the same id, size and format (another player
    // prepared from the same record, e.g. with other skip_draws); the reads'
    // bytes too (same rectangles). Targets this frame never writes keep what
    // prepare() left (as created), as in a player that started this way.
    // The frame that follows sees what `old`'s next frame would have seen.
    bool adopt_targets(const Player& old, std::string& err);

    // FURY_MEM_LOG: the account (fury_mem_log), after prepare(); `what`
    // heads it. Nothing without the switch.
    void mem_report(const char* what) const;

private:
    // FURY_MEM_LOG's records (empty without it): each allocation as made
    // (mem_what_ / mem_obj_ say for what), the draws that use each object,
    // the pipelines made, private-bytes deltas around driver calls.
    struct MemRec { std::string what; uint32_t obj = 0; VkDeviceSize bytes = 0; bool device = true;
                    VkFormat fmt = VK_FORMAT_UNDEFINED; uint32_t w = 0, h = 0, mips = 0, samples = 0;
                    VkDeviceMemory mem = VK_NULL_HANDLE; bool freed = false;
                    long long priv = 0; };   // private bytes across its allocation
    struct MemUse { uint32_t first = UINT32_MAX, last = 0, n = 0; };
    struct MemPipe { uint32_t id = 0, draw = 0; uint64_t key = 0; size_t spirv = 0; bool ms = false; };
    bool mem_on_ = false;
    // fury_time_on() (load): build's driver time by kind, for fury_time_stage.
    bool time_on_ = false;
    double time_pipe_ms_ = 0, time_image_ms_ = 0, time_set_ms_ = 0;
    uint32_t time_pipes_ = 0, time_images_ = 0, time_sets_ = 0;
    std::string time_pipe_list_;   // each pipeline's ms, in the order made
    void time_stage(const char* what);
    std::vector<MemRec> mem_;
    std::string mem_what_;
    uint32_t mem_obj_ = 0, mem_draw_ = 0, mem_last_ = 0;
    std::unordered_map<uint32_t, MemUse> mem_use_;        // object -> drawn draws using it
    std::vector<MemPipe> mem_pipes_;
    size_t mem_rec_bytes_ = 0, mem_spv_file_ = 0, mem_spirv_ = 0, mem_spv_entries_ = 0;
    long long mem_priv_pipes_ = 0, mem_priv_alloc_ = 0, mem_priv_sets_ = 0;
    uint32_t mem_sets_ = 0, mem_cmds_ = 0, mem_left_ = 0;
    void mem_used(uint32_t handle);
    void mem_freed(VkDeviceMemory m);

    // kind: 1 texture, 2 target, 3 view, 4 depth. comps: the swizzle its view
    // samples with. An antialiased colour or depth target drawn multisampled
    // has a twin (ms, sx x sy samples at pixel size); ms_state says which of
    // im/ms is newer.
    enum { MS_GRID, MS_TWIN, MS_SYNC };
    struct Obj {
        int kind; Image im; uint32_t owner = 0;
        VkComponentMapping comps{};
        Image ms; uint32_t sx = 0, sy = 0; int ms_state = MS_GRID;
        bool pending_clear = false;
        VkClearColorValue clear_val{};
        uint32_t alias_parent = 0;   // non-zero: zero-copy 1-mip view into objs_[alias_parent].im.img
        uint32_t alias_mip = 0;
    };
    // p: by (ms_key << 1 | with_depth); ms_key as the backend's vk_eng_variant.
    struct Pipe { const uint8_t* rec = nullptr; std::vector<uint32_t> vs, ps;
                  std::unordered_map<uint64_t, VkPipeline> p; };

    Gpu& g;
    std::vector<uint8_t> rec_;
    // draw_info's answers for every draw, from one walk of rec_ (made at the
    // first call; dropped with rec_).
    mutable std::unordered_map<uint32_t, DrawInfo> info_;
    mutable bool info_made_ = false;
    // bound()'s: per draw marker, the first targets and textures bound under it.
    struct Bound { bool has_target = false, has_tex = false; uint32_t target = 0, mask = 0, handle[16] = {}; };
    mutable std::unordered_map<uint32_t, Bound> bound_;
    mutable bool bound_made_ = false;
    std::unordered_map<uint32_t, Obj> objs_;
    std::unordered_map<uint32_t, Pipe> pipes_;
    Buffer ring_;                         // uploads; vertices, indices, constants when verifying
    Buffer static_;                       // live: vertices, indices, constants of every draw (GPU memory)
    Buffer stage_;                        // live: the same, written by the CPU, copied once
    Buffer dyn_;                          // live: the per_frame draws' data (host memory)
    Buffer read_buf_;                     // live: prepare()'s reads (host memory)
    std::vector<VkDeviceSize> read_at_;
    std::unordered_map<uint32_t, Patch> patches_;
    VkCommandPool frame_pool_ = VK_NULL_HANDLE;
    VkCommandBuffer frame_cmd_ = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> seg_cmds_;           // one per segment
    VkCommandBuffer tail_cmd_ = VK_NULL_HANDLE;       // with segments: the draws after them
    std::vector<Segment> segs_;
    std::vector<uint32_t> skip_;                      // skip_draws()
    std::vector<Segment> merge_;                      // merge_runs()
    std::string merge_note_;
    bool drop_depth_ = true;
    std::string depth_note_;
    bool twin_clear_ = true, dont_care_ = true;
    uint32_t scale_w_ = 0, scale_h_ = 0;
    uint32_t rec_init_w_ = 0, rec_init_h_ = 0;
    std::vector<uint32_t> fixed_;                     // fixed_geometry()
    std::string overwrite_note_;
    std::vector<uint32_t> written_;                   // live: targets the frame writes (adopt_targets)
    // blend_choices(): the draw, its choices and their command buffers, and
    // where what follows the draw goes (before the segments).
    uint32_t blend_draw_ = 0, blend_sel_ = 0;
    std::vector<Blend> blend_k_;
    std::vector<VkCommandBuffer> blend_cmds_;
    VkCommandBuffer blend_post_cmd_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_ = VK_NULL_HANDLE; // where clears, copies and draws go
    const Image* output_ = nullptr;
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkDescriptorPool dpool_ = VK_NULL_HANDLE;
    Image dummy_;
    // rsx_sampler_key.h's key: filter/wrap/LOD fields, and the LOD bias's bits.
    struct SamplerKey { uint64_t lo; uint32_t bias;
                        bool operator==(const SamplerKey& o) const { return lo == o.lo && bias == o.bias; } };
    struct SamplerKeyHash { size_t operator()(const SamplerKey& k) const
                            { return std::hash<uint64_t>()(k.lo ^ ((uint64_t)k.bias * 0x9E3779B97F4A7C15ull)); } };
    std::unordered_map<SamplerKey, VkSampler, SamplerKeyHash> samplers_;
    std::unordered_map<uint64_t, VkPipeline> ms_pipes_;   // conversions, by (op, sq, format)

    // The instanced draw (instance()): inst_buf_ holds the 4 corners
    // (float4), the 6 indices, then every source's points at inst_at_[i].
    uint32_t inst_draw_ = 0, inst_a_ = 0, inst_b_ = 0, inst_n_ = 0;
    std::vector<InstanceSource> inst_src_;        // until prepare()
    std::vector<VkDeviceSize> inst_at_;
    std::vector<uint32_t> inst_count_;
    Buffer inst_buf_;
    uint8_t inst_head_[96]{};                     // corners and indices, until prepare() copies them
    VkCommandPool inst_pool_ = VK_NULL_HANDLE;    // inst_cmd_ alone, reset on a change
    VkCommandBuffer inst_cmd_ = VK_NULL_HANDLE;   // the draw: between frame_cmd_ and post_cmd_
    VkCommandBuffer post_cmd_ = VK_NULL_HANDLE;   // what followed it in frame_cmd_
    struct InstState {
        VkPipeline pipe = VK_NULL_HANDLE; VkDescriptorSet set = VK_NULL_HANDLE;
        VkRenderingAttachmentInfo ca[4]{}, da{}; uint32_t nca = 0; bool depth = false, stencil = false;
        VkImage ca_img[4]{}, da_img = VK_NULL_HANDLE;
        uint32_t ca_mip[4]{};
        VkImageAspectFlags da_aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
        VkRect2D area{}; VkViewport vp{}; VkRect2D sc{}; uint32_t stencil_ref = 0; float blend[4]{};
        bool has_b = false;
    } inst_st_;
    // The variants (variant 0: the draw itself; mark: its REC_MARK value,
    // the key of its patch), and what a variant's recorded state must equal.
    struct InstVariant { uint32_t mark = 0; VkPipeline pipe = VK_NULL_HANDLE; VkDescriptorSet set = VK_NULL_HANDLE;
                         bool has_b = false; };
    std::vector<InstVariant> inst_vars_;
    uint32_t inst_var_ = 0;
    struct InstBase {
        uint32_t targets[4]{}, ntargets = 0, depth = 0, stencil_ref = 0, sx = 1, sy = 1, aa = 0, ms_key = 0, pipe = 0;
        float vp[4]{}, blend[4]{}; uint32_t sc[4]{};
        std::vector<uint8_t> tex;   // rec_textures as bound
        bool with_depth = false;
    } inst_base_;
    static constexpr VkDeviceSize kInstHead = 96;   // corners 64 + indices 24, padded
    void record_instanced();
    // The recorded instanced draw: its vertices and indices, and the layout
    // slot of RSX attributes 0..5 (-1: absent). False (err) when it is not
    // the shape instance() describes.
    struct InstRecorded { const float* verts = nullptr; const uint32_t* idx = nullptr;
                          uint32_t nv = 0, stride = 0, ni = 0; int slot[6]{}; };
    bool inst_recorded(InstRecorded& d, std::string& err) const;

    // Single-pass compute exposure ladder state (replaces 9-10 sequential tiny
    // render passes + snapshot copy + readback blit when proven self-contained).
    struct ExpoStep {
        uint32_t dst_w = 0, dst_h = 0, src_w = 0, src_h = 0;
        uint32_t src_tex_w = 0, src_tex_h = 0, pad0 = 0, pad1 = 0;
        float u0 = 0.0f, v0 = 0.0f, du = 0.0f, dv = 0.0f;
    };
    struct ExpoParams {
        uint32_t num_steps = 0, read_w = 0, read_h = 0, pad = 0;
        ExpoStep steps[16]{};
    };
    struct ExpoPlan {
        bool valid = false;
        uint32_t first_draw = 0, last_draw = 0;
        uint32_t in_obj = 0;
        ExpoParams params{};
        std::vector<uint32_t> skip_draws;
        std::vector<uint32_t> internal_objs;
    };
    bool has_compute_expo_ = false;
    ExpoPlan expo_plan_{};
    VkDescriptorSetLayout expo_dsl_ = VK_NULL_HANDLE;
    VkPipelineLayout expo_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool expo_dpool_ = VK_NULL_HANDLE;
    VkDescriptorSet expo_set_ = VK_NULL_HANDLE;
    VkPipeline expo_p0_ = VK_NULL_HANDLE, expo_p1_ = VK_NULL_HANDLE, expo_pt_ = VK_NULL_HANDLE;
    VkSampler expo_smp_ = VK_NULL_HANDLE;
    Buffer expo_ubo_, expo_buf_a_, expo_buf_b_;
    std::vector<Read> prep_reads_;
    std::vector<Carry> prep_carry_;

    bool detect_compute_expo(uint32_t last_draw, const Read& rd, const std::vector<Carry>& carry, ExpoPlan& out) const;
    bool init_compute_expo(const Image& in_im, std::string& err);
    void record_compute_expo(VkCommandBuffer c) const;
    void scaled_dims(uint32_t w, uint32_t h, uint32_t& ow, uint32_t& oh) const;

    bool make_buffer(Buffer& b, VkDeviceSize size, VkBufferUsageFlags usage, bool device_local = false);
    bool make_image(Image& im, VkFormat fmt, uint32_t w, uint32_t h, uint32_t mips, bool target,
                    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, bool allow_mutable = false);
    bool ms_twin(Obj& o, uint32_t sx, uint32_t sy);
    VkDeviceSize ring_alloc(VkDeviceSize bytes, VkDeviceSize align);
    void barrier(VkCommandBuffer c = VK_NULL_HANDLE);
    void flush_clear(Obj& ob, VkCommandBuffer c);
    bool build(uint32_t last_draw, bool live, const std::string& dump_inputs, const std::string& dump_final,
               std::string& err, const std::vector<uint32_t>& per_frame = {});
    void copy_image(VkCommandBuffer c, const Image& from, const Image& to);
    void upload(Image& im, uint32_t mip, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                const uint8_t* rows, uint32_t row_bytes);
    VkSampler sampler(const struct rec_unit& u);
    // A draw's descriptor set: its constants at vsat / psat of buf, its textures.
    bool make_set(VkBuffer buf, VkDeviceSize vsat, uint32_t vs_n, VkDeviceSize psat, uint32_t ps_n,
                  const struct rec_textures& tex, VkDescriptorSet& set);
    // depth_fmt: the depth attachment's format (UNDEFINED: Gpu::depth_format).
    VkPipeline pipeline(uint32_t id, bool with_depth, uint32_t ms_key = 0, bool instanced = false,
                        VkFormat depth_fmt = VK_FORMAT_UNDEFINED);
    VkPipeline ms_pipeline(uint32_t op, bool square, VkFormat fmt);
    uint64_t pipe_key(bool with_depth, uint32_t ms_key, bool instanced, VkFormat depth_fmt) const;
    VkPipeline make_pipeline(const Pipe& P, uint32_t id, bool with_depth, uint32_t ms_key, bool instanced,
                             VkFormat depth_fmt) const;
    VkPipeline make_ms_pipeline(const Pipe& prog, uint32_t op, bool square, VkFormat fmt) const;
    // premake()'s pipelines not yet asked for by build: (kind, id, key) -> their key.
    std::map<std::tuple<uint32_t, uint32_t, uint64_t>, PipeKey> premade_;
    std::vector<PipeKey> keys_;   // the pipelines this build used, in the order first asked for
    uint32_t premade_n_ = 0, premade_left_ = 0;
    void premade_taken(uint32_t kind, uint32_t id, uint64_t key);
    void premade_drop();
    // premake's work while its threads run (premake_join ends it).
    struct PremakeJob { PipeKey k; const Pipe* prog; uint64_t key; VkPipeline p; };
    std::vector<PremakeJob> pm_jobs_;
    std::vector<std::thread> pm_pool_;
    std::atomic<size_t> pm_next_{ 0 };
    void premake_join();
    void ms_run(uint32_t op, Obj& o);
    void ms_to_grid(Obj* o);
    void ms_to_twin(Obj* o);
    Obj* target_of(uint32_t handle);
    const Image* image_of(uint32_t handle) const;
    // dont_care_loads()' geometry: pipeline `pipe` drawing `nv` vertices of
    // `stride` bytes (and `ni` indices after them) with vertex constants `vs`
    // (vs_n bytes) through viewport vp covers the render area rw x rh. why:
    // the reason when not.
    bool overwrite_full(uint32_t pipe, const uint8_t* verts, uint32_t nv, uint32_t stride, uint32_t ni,
                        const uint8_t* vs, uint32_t vs_n, const VkViewport& vp, uint32_t rw, uint32_t rh,
                        std::string& why) const;
};
#endif   // FURIA_METAL_BACKEND
