/* rsx_wc_protect.h -- page protection for Write Color Buffers
 * (PS3RECOMP_ENG_WRITE_COLOR=2, rsx_draw_engine.c eng_wc_*).
 *
 * A protected render target's bytes must fault on any access, so the engine
 * can store the target into guest memory first. VirtualProtect fails on pages
 * that are only reserved -- a target the GPU drew into whose guest bytes
 * nothing touched yet -- and the target would still count as locked. A later
 * commit of those pages by someone else (the SPU DMA path commits reserved
 * pages without asking) then lets a write land unseen, and the target's next
 * flush stores the stale target over the new bytes. WipEout HD's first race
 * after boot: old bloom targets over the city backdrop loaded there. So a lock
 * commits what is reserved and protects again.
 * Test: libs/video/tests/test_wc_protect.c (tools/test_wc_protect.py). */
#ifndef RSX_WC_PROTECT_H
#define RSX_WC_PROTECT_H

#include <stdint.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

/* Protect [lo, hi) (page-aligned) against every access, or open it again.
 * Returns nonzero when the range ends up as asked. */
static inline int rsx_wc_protect_pages(uintptr_t lo, uintptr_t hi, int lock)
{
    DWORD old;
    if (VirtualProtect((void*)lo, (SIZE_T)(hi - lo), lock ? PAGE_NOACCESS : PAGE_READWRITE, &old))
        return 1;
    if (!lock) return 0;
    return VirtualAlloc((void*)lo, (SIZE_T)(hi - lo), MEM_COMMIT, PAGE_READWRITE) &&
           VirtualProtect((void*)lo, (SIZE_T)(hi - lo), PAGE_NOACCESS, &old);
}
#endif

#endif
