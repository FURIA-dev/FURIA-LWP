// The .points2 clouds (docs/points2_format.md) as the particle draw's
// per-point attributes, decoded once to the floats the record's expanded
// vertices hold (the ps3recomp vertex fetch, rsx_vertex_fetch.c):
//   attribute 0  position, half3 at +0: exponent 0 (zero and denormals) is a
//                signed zero, w 1 (the constant register; every record)
//   attribute 2  UB4 at +6, each byte / 255.0f
//   attribute 1  UB4 at +10, each byte / 255.0f (the normal; w the pad byte)
// One record a point, 12 floats: attribute 0, 1, 2 as float4 (FuryCloudPoint).
// PointCloud_Submit (0x139E64 -> 0x135B58) feeds them, frequency-divided by 4,
// from the cloud at widget +0x244 (A), and attribute 5 from the position of the
// cloud at +0x248 (B) in modes 5, 9, 10, 11; the count is min(cap, A, B). Two
// clouds of different counts: the draw takes the first min(A, B) records of
// each (Player::record_instanced; the cap, r3+0, is not read), so the larger
// one loses its last records, the high-z end (records are sorted by z).
#pragma once
#include "fury_logic.h"

#include <cstdint>
#include <string>
#include <vector>

struct FuryCloudPoint { float pos[4], normal[4], rand[4]; };
static_assert(sizeof(FuryCloudPoint) == 48, "three float4");

struct FuryClouds {
    std::vector<std::vector<FuryCloudPoint>> points;
    std::vector<FuryCloudBox> boxes;   // the headers' (fury_read_cloud_header)
    std::vector<std::string> names;    // UTF-8, one per cloud
    // The game's 19: <dir>/<name>.points2 in kFuryCloudNames order; false if
    // one is missing or malformed.
    bool load(const std::string& dir, std::string& err);
    // `files` in order, named `names` (UTF-8; one per file). A file that
    // cannot be read or is no .points2 is skipped with a line in `skipped`;
    // false (err) when none is left.
    bool load_files(const std::vector<std::wstring>& files, const std::vector<std::string>& names, std::string& skipped,
                    std::string& err);
};

// A cloud by name (kFuryCloudNames) or index "0".."18"; -1 if neither.
int fury_cloud_index(const char* s);
