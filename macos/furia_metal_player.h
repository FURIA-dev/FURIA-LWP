// Pure native Metal Player for macOS (replaces src/player.cpp + MoltenVK on
// macOS while exposing the exact Player API that src/fury_scene.cpp drives).
// Translates the RSX HLSL embedded in data/*.rec directly to Metal Shading
// Language (MSL) at runtime, executes the entire frame in a single
// MTLCommandBuffer with clear folding, pass coalescing, zero-copy ping-pong
// target swaps, mip-slice aliasing, and lossless texture compression.
#pragma once

#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

// Compatibility aliases so shared src/fury_scene.h compiles unmodified.
using VkDeviceSize = uint64_t;
using VkCommandBuffer = void*;

FILE* fury_mem_log();
size_t fury_private_bytes();
double fury_dedicated_bytes();
void fury_mem_stage(const char* what);

extern void (*fury_time_mark)(const char* what, bool step);
void fury_time_stage(const char* what);
void fury_time_note(const char* what);
bool fury_time_on();

struct Gpu {
    void* device = nullptr;          // retained id<MTLDevice>
    void* queue = nullptr;           // retained id<MTLCommandQueue>
    void* bin_archive = nullptr;     // retained id<MTLBinaryArchive> (macOS 11+)
    std::string bin_archive_path;
    bool bin_archive_dirty = false;

    std::string device_name;
    bool is_low_power = false;
    bool is_removable = false;
    bool has_unified_memory = false;
    bool is_apple_silicon = false;

    bool init(bool want_surface, std::string& err);
    void destroy();

    void open_binary_cache(const std::string& path);
    void save_binary_cache();
};

struct Image {
    void* tex = nullptr;   // borrowed id<MTLTexture> (owned by Player)
    uint32_t w = 0, h = 0, mips = 1;
    uint32_t samples = 1;
};

class Player {
public:
    explicit Player(Gpu& gpu);
    ~Player();

    bool load(const std::string& rec_path, const std::string& spv_path, std::string& err,
              VkDeviceSize ring_bytes = 256u << 20);

    struct Carry { uint32_t from, to; };
    struct Segment { uint32_t first, last; };
    struct Read { uint32_t obj, x, y, w, h; };
    struct PipeKey {
        uint32_t kind = 0, id = 0, ms_key = 0, fmt = 0;
        uint32_t with_depth = 0, instanced = 0, square = 0;
    };
    struct Blend { float k[4]; };
    struct DrawInfo {
        uint32_t nverts = 0, stride = 0, blend = 0, target_w = 0, target_h = 0,
                 tex = 0, tex_w = 0, tex_h = 0, tex_mips = 0;
    };
    struct Patch {
        float (*vs)[4] = nullptr;
        float (*ps)[4] = nullptr;
        uint8_t* verts = nullptr;
        uint32_t nverts = 0, stride = 0;
    };
    struct InstanceSource { const void* points = nullptr; uint32_t count = 0; };

    bool prepare(uint32_t last_draw, std::string& err, const std::vector<uint32_t>& per_frame = {},
                 const std::vector<Carry>& carry = {}, const std::vector<Segment>& segments = {},
                 const std::vector<Read>& reads = {});

    bool premake(const std::vector<PipeKey>& keys, unsigned threads);
    const std::vector<PipeKey>& keys() const;
    uint32_t premade() const { return 0; }
    uint32_t premade_unused() const { return 0; }

    const uint8_t* read_data(size_t i) const;
    uint32_t frame_commands(VkCommandBuffer* out, uint32_t segments = 0) const;
    uint32_t max_commands() const { return 4; }

    void skip_draws(const std::vector<uint32_t>& draws);
    void merge_runs(const std::vector<Segment>& runs);
    const std::string& merge_note() const;
    void drop_dead_depth(bool on);
    const std::string& depth_note() const;
    void twin_clear(bool on);
    void dont_care_loads(bool on);
    void fixed_geometry(const std::vector<uint32_t>& draws);
    const std::string& overwrite_note() const;

    // Optional high-resolution render scaling (call before prepare() on 1080.rec).
    // Scales full-res (1920x1080) targets to (out_w x out_h) and half-res targets
    // proportionally while keeping quarter-res bloom (480x270) and exposure (240x135)
    // exact. Passing (0, 0) keeps recorded dimensions bit-identical.
    void set_render_scale(uint32_t out_w, uint32_t out_h);

    void blend_choices(uint32_t draw, const std::vector<Blend>& choices);
    void select_blend(uint32_t k);
    uint32_t blend_choice() const;

    const Image* output() const;

    uint32_t bound(uint32_t draw, int unit) const;
    DrawInfo draw_info(uint32_t draw) const;
    uint32_t draws() const;
    bool recorded_ps(uint32_t draw, uint32_t reg, float out[4]) const;
    std::vector<uint32_t> samplers_of(uint32_t obj, uint32_t last) const;

    Patch* patch(uint32_t draw);

    bool instance(uint32_t draw, const std::vector<InstanceSource>& sources, uint32_t a, uint32_t b, std::string& err);
    void recorded_sources(int& a, int& b) const;
    bool check_sources(uint32_t a, uint32_t b, std::string& report) const;
    void select_sources(uint32_t a, uint32_t b);
    uint32_t instances() const;

    uint32_t variants() const;
    Patch* variant_patch(uint32_t k);
    bool variant_has_b(uint32_t k) const;
    uint32_t variant() const;
    void select_instanced(uint32_t variant, uint32_t a, uint32_t b);

    bool adopt_targets(const Player& old, std::string& err);
    void mem_report(const char* what) const;

    // ---- Native Metal execution interface ----
    // Encodes all simulation passes, MSAA conversions, snapshots, zero-copy
    // ping-pong swaps, and exposure readback into `mtl_command_buffer`
    // (`id<MTLCommandBuffer>`).
    void encode_frame(void* mtl_command_buffer, uint32_t segments);

    // Current output id<MTLTexture> (after any ping-pong swaps).
    void* output_mtl_texture() const;

    // Reads back the current output texture as tightly packed RGBA8 bytes.
    bool readback_rgba(std::vector<uint8_t>& out, uint32_t& w, uint32_t& h) const;

    // Releases lazy glitch/start-effect targets when not actively used.
    void purge_lazy_targets();

    // Releases all transient GPU render targets while paused/invisible; they are
    // recreated lazily on the next encode_frame() in <2 ms with zero recompile.
    void suspend_targets();

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};
