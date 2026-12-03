#include "fury_clouds.h"
#include "fury_logic.h"
#include "player.h"   // fury_time_stage

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#ifdef _WIN32
#include <windows.h>   // MultiByteToWideChar
#endif

// rsx_rd_half_be: exponent 0 gives a signed zero, 31 inf/NaN, else rebiased.
static float half_be(const uint8_t* p)
{
    const uint32_t h = (uint32_t)p[0] << 8 | p[1];
    const uint32_t sgn = (h >> 15) & 1u, exp = (h >> 10) & 0x1Fu, man = h & 0x3FFu;
    uint32_t f;
    if (exp == 0) f = sgn << 31;
    else if (exp == 31) f = (sgn << 31) | 0x7F800000u | (man << 13);
    else f = (sgn << 31) | ((exp - 15u + 127u) << 23) | (man << 13);
    float o; memcpy(&o, &f, 4); return o;
}

// One file: header checked (fury_read_cloud_header), records decoded.
static bool load_one(const std::wstring& path, std::vector<FuryCloudPoint>& out, FuryCloudBox& box, std::string& err)
{
    uint32_t count = 0, data = 0;
    if (!fury_read_cloud_header(path, box, count, data, err)) return false;
#ifdef _WIN32
    FILE* f = _wfopen(path.c_str(), L"rb");
#else
    FILE* f = fury_wfopen(path, "rb");
#endif
    if (!f) { err = "cannot open"; return false; }
    std::vector<uint8_t> b((size_t)count * 16);
    const bool ok = fseek(f, (long)data, SEEK_SET) == 0 && fread(b.data(), 1, b.size(), f) == b.size();
    fclose(f);
    if (!ok) { err = "cannot read its records"; return false; }
    out.resize(count);
    for (uint32_t k = 0; k < count; k++) {
        const uint8_t* r = &b[(size_t)k * 16];
        FuryCloudPoint& p = out[k];
        for (int c = 0; c < 3; c++) p.pos[c] = half_be(r + 2 * c);
        p.pos[3] = 1.0f;
        for (int c = 0; c < 4; c++) {
            p.normal[c] = (float)r[10 + c] / 255.0f;
            p.rand[c] = (float)r[6 + c] / 255.0f;
        }
    }
    return true;
}

bool FuryClouds::load(const std::string& dir, std::string& err)
{
    points.assign(19, {});
    boxes.assign(19, FuryCloudBox());
    names.assign(kFuryCloudNames, kFuryCloudNames + 19);
    for (int i = 0; i < 19; i++) {
        const std::string path = dir + "/" + kFuryCloudNames[i] + ".points2";
#ifdef _WIN32
        std::wstring w(path.size(), L'\0');   // the folder may be any name the ANSI code page holds
        w.resize((size_t)MultiByteToWideChar(CP_ACP, 0, path.c_str(), (int)path.size(), &w[0], (int)w.size()));
#else
        const std::wstring w(path.begin(), path.end());   // ASCII names (kFuryCloudNames) under an ASCII folder
#endif
        std::string why;
        if (!load_one(w, points[i], boxes[i], why)) { err = path + ": " + why; return false; }
    }
    return true;
}

bool FuryClouds::load_files(const std::vector<std::wstring>& files, const std::vector<std::string>& labels,
                            std::string& skipped, std::string& err)
{
    points.clear(); boxes.clear(); names.clear();
    if (fury_time_on()) fury_time_stage("clouds: load_files");
    // Each file read and decoded on its own (load_one touches nothing shared),
    // on up to 8 threads; then taken in the files' order, as one by one.
    struct One { std::vector<FuryCloudPoint> p; FuryCloudBox box; std::string why; bool ok = false; };
    std::vector<One> got(files.size());
    std::atomic<size_t> next{ 0 };
    auto work = [&]() {
        for (size_t i; (i = next.fetch_add(1)) < files.size();) got[i].ok = load_one(files[i], got[i].p, got[i].box, got[i].why);
    };
    const unsigned hw = std::thread::hardware_concurrency();
    const size_t nthreads = std::min<size_t>(files.size(), std::min(8u, hw ? hw : 1u));
    std::vector<std::thread> pool;
    for (size_t t = 1; t < nthreads; t++) pool.emplace_back(work);
    work();
    for (std::thread& t : pool) t.join();
    for (size_t i = 0; i < files.size(); i++) {
        const std::string label = i < labels.size() ? labels[i] : std::to_string(i);
        if (!got[i].ok) { skipped += label + ": " + got[i].why + "\n"; continue; }
        points.push_back(std::move(got[i].p));
        boxes.push_back(got[i].box);
        names.push_back(label);
    }
    if (fury_time_on()) {
        size_t n = 0;
        for (const auto& p : points) n += p.size();
        char b[160];
        snprintf(b, sizeof b, "clouds: %zu files read and decoded, %zu points (%.1f MB as 48 B points)", points.size(), n,
                 n * 48.0 / 1048576.0);
        fury_time_stage(b);
    }
    if (points.empty()) { err = "no model could be loaded"; return false; }
    return true;
}

int fury_cloud_index(const char* s)
{
    for (int i = 0; i < 19; i++) if (!strcmp(s, kFuryCloudNames[i])) return i;
    char* end = nullptr;
    const long v = strtol(s, &end, 10);
    return end != s && !*end && v >= 0 && v < 19 ? (int)v : -1;
}
