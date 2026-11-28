// fury_replay: draw a recorded frame once and dump what it drew, to check
// the player against the capture (tools/replay_compare.py).
//   fury_replay <frame.rec> <frame.spv> [--draws N] [--inputs dir] [--final dir]
#include "player.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

int main(int argc, char** argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: fury_replay <frame.rec> <frame.spv> [--draws N] [--inputs dir] [--final dir]\n");
        return 2;
    }
    setvbuf(stderr, nullptr, _IONBF, 0);
    uint32_t last = 0xFFFFFFFFu;
    std::string inputs, final_dir, err;
    for (int i = 3; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--draws")) last = (uint32_t)atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--inputs")) inputs = argv[i + 1];
        else if (!strcmp(argv[i], "--final")) final_dir = argv[i + 1];
    }
    Gpu gpu;
    if (!gpu.init(false, err)) { fprintf(stderr, "fury_replay: %s\n", err.c_str()); return 1; }
    fprintf(stderr, "fury_replay: %s, depth format %d\n", gpu.props.deviceName, (int)gpu.depth_format);
    int rc = 0;
    {
        Player player(gpu);
        if (!player.load(argv[1], argv[2], err) || !player.replay(last, inputs, final_dir, err)) {
            fprintf(stderr, "fury_replay: %s\n", err.c_str());
            rc = 1;
        }
    }
    gpu.destroy();
    return rc;
}
