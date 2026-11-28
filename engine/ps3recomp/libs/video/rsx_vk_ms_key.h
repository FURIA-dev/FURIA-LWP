/*
 * rsx_vk_ms_key.h -- which multisample variant of a Vulkan engine pipeline a draw takes.
 *
 * An engine pipeline has a plain variant per topology and others by how the draw is
 * rasterised, picked per draw from its sample count and the guest's ANTI_ALIASING_CONTROL
 * (0x1D7C: enable bit 0, alpha to coverage bit 4, alpha to one bit 8, sample mask bits
 * 16-31). The key:
 *   0          the plain single-sampled pipeline;
 *   0x10       single-sampled with alpha to coverage;
 *   0x100      single-sampled with alpha to one (0x110: and alpha to coverage);
 *   si | bits  multisampled: si the sample-count index (1: 2 samples, 2: 4, 3: 8 -- only the
 *              draw engine's forced samples; RSX has no 8x) in bits 0-1,
 *              alpha to coverage in bit 4, alpha to one in bit 8 and the sample mask in bits 16-31.
 *
 * Alpha to coverage is on when the control has both the enable bit and the alpha-to-coverage
 * bit, at every sample count, one included. RPCS3's Vulkan renderer takes bit 4 alone (its
 * comment on bit 0 is a guess); this departs from it on purpose: WipEout HD's 1080p mode sets
 * 0x10 on cut-out draws that bring their own alpha test and 0x11 only on the three with
 * nothing else cutting them out (work/perf/p1080/a2c), so the enable bit is taken to gate it.
 * Like RPCS3, the sample mask goes to the pipeline only above one sample
 * (VKPipelineCompiler.cpp).
 *
 * Alpha to one is on whenever the control has its bit 8, at every sample count, one included,
 * the enable bit or not (as RPCS3's Vulkan renderer passes it). WipEout HD draws each 3-D
 * front-end model (an <ImageModel>: the results screen's medal) alone into a single-sampled
 * A8R8G8B8 target with alpha to one set (the item's EnableAlphaToOne, default true), then
 * blends that target onto the screen SRC_ALPHA / ONE_MINUS_SRC_ALPHA. The medal's fragment
 * program writes alpha 0 (an inline constant no parameter patches), so without alpha to one
 * the medal is drawn and never seen; the console shows it. The HUD effects that need their own
 * alpha set EnableAlphaToOne="false". The backend applies it only on a device with the
 * alphaToOne feature (reported otherwise).
 *
 * Test: tests/test_rsx_vk_ms_key.c (control -DRSX_VK_MS_KEY_CONTROL: the key as it was
 * before 2026-11-24, bit 4 alone and never at one sample; -DRSX_VK_MS_KEY_8X_CONTROL: index 3
 * read as one sample, as before 8 samples were added; -DRSX_VK_MS_KEY_A2ONE_CONTROL: alpha to
 * one only above one sample, as before 2026-11-24).
 */
#ifndef RSX_VK_MS_KEY_H
#define RSX_VK_MS_KEY_H

#include <stdint.h>

#define RSX_VK_MS_A2C_1SPP 0x10u    /* the single-sampled alpha-to-coverage key */
#define RSX_VK_MS_A2ONE    0x100u   /* alpha to one, in the key and in the control */

/* The key of a draw at sample-count index `si` (0: one sample) under `aa_control`. */
static inline uint32_t rsx_vk_ms_key(uint32_t si, uint32_t aa_control)
{
#ifndef RSX_VK_MS_KEY_CONTROL
    const uint32_t a2c = (aa_control & 0x11u) == 0x11u ? 0x10u : 0u;
#ifndef RSX_VK_MS_KEY_A2ONE_CONTROL
    const uint32_t a2one = aa_control & RSX_VK_MS_A2ONE;
#else
    const uint32_t a2one = si ? aa_control & RSX_VK_MS_A2ONE : 0u;
#endif
    return si ? (si | a2c | a2one | (aa_control & 0xFFFF0000u)) : (a2c | a2one);
#else
    return si ? (si | (aa_control & 0xFFFF0110u)) : 0u;
#endif
}

/* What a variant's VkPipelineMultisampleStateCreateInfo takes from its key. `mask` is the
 * sample mask, given to the pipeline only when `use_mask`. */
typedef struct {
    uint32_t samples;   /* 1, 2, 4 or 8 */
    int      a2c;       /* alphaToCoverageEnable */
    int      a2one;     /* alphaToOneEnable, where the device has the feature */
    int      use_mask;  /* pSampleMask = &mask */
    uint32_t mask;
} rsx_vk_ms_state;

static inline rsx_vk_ms_state rsx_vk_ms_state_of(uint32_t key)
{
    rsx_vk_ms_state s;
    const uint32_t si = key & 3u;
#ifndef RSX_VK_MS_KEY_8X_CONTROL
    s.samples  = si == 3u ? 8u : si == 2u ? 4u : si == 1u ? 2u : 1u;
#else
    s.samples  = si == 2u ? 4u : si == 1u ? 2u : 1u;
#endif
    s.a2c      = (int)((key >> 4) & 1u);
    s.a2one    = (int)((key >> 8) & 1u);
    s.use_mask = si != 0u;
    s.mask     = si ? key >> 16 : 0xFFFFFFFFu;
    return s;
}

/* Where variant `key` lives: 0 the plain slot, 1 the single-sampled alpha-to-coverage slot
 * (one per topology, never evicted), 2 the other slots (four per topology, the last one
 * evicted when they are full): the multisampled variants and the single-sampled ones with
 * alpha to one. */
static inline int rsx_vk_ms_slot_kind(uint32_t key)
{
#ifndef RSX_VK_MS_KEY_A2ONE_CONTROL
    return !key ? 0 : key == RSX_VK_MS_A2C_1SPP ? 1 : 2;
#else
    return !key ? 0 : (key & 3u) ? 2 : 1;
#endif
}

#endif /* RSX_VK_MS_KEY_H */
