/*
 * vp_dump - decompile one RSX vertex program from a file offset to HLSL.
 *
 * Build: gcc -std=c11 -O2 -Iengine/ps3recomp/include -Iengine/ps3recomp/libs/video \
 *        tools/vp_dump.c engine/ps3recomp/libs/video/rsx_vp_decompiler.c -o vp_dump.exe
 * Usage: vp_dump <file> <hex offset> [max bytes]   (file holds big-endian ucode, e.g. EBOOT.elf)
 */
#include "rsx_vp_decompiler.h"
#include <stdio.h>
#include <stdlib.h>

static unsigned char buf[65536];
static char hlsl[256 * 1024];

int main(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: %s <file> <hex offset> [max bytes]\n", argv[0]); return 2; }
    FILE* f = fopen(argv[1], "rb");
    if (!f) { perror(argv[1]); return 1; }
    long off = strtol(argv[2], NULL, 16);
    long max = argc > 3 ? strtol(argv[3], NULL, 0) : (long)sizeof buf;
    if (max > (long)sizeof buf) max = sizeof buf;
    fseek(f, off, SEEK_SET);
    long n = (long)fread(buf, 1, (size_t)max, f);
    fclose(f);
    /* EBOOT ucode is big-endian words; the decompiler reads little-endian. */
    for (long i = 0; i + 4 <= n; i += 4) {
        unsigned char t0 = buf[i], t1 = buf[i + 1];
        buf[i] = buf[i + 3]; buf[i + 1] = buf[i + 2]; buf[i + 2] = t1; buf[i + 3] = t0;
    }

    u32 ni = rsx_vp_program_size_instrs(buf, (u32)n);
    printf("// %u instructions\n", ni);
    if (rsx_vp_decompile(buf, ni ? ni * 16 : (u32)n, hlsl, sizeof hlsl) < 0) {
        fprintf(stderr, "decompile failed\n");
        return 1;
    }
    fputs(hlsl, stdout);
    return 0;
}
