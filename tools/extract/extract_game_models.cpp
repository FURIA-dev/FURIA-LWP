// extract_game_models.exe: WipEout HD Fury's ship models for the animated
// background, out of the game's archives, into models/ beside the exe. The
// native twin of extract_game_models.py (same search, checks, messages and
// output bytes): data00.psarc -> the 19 data/FE/Fury/*.points2 unchanged into
// models/Fury/; data02 / data03.psarc -> WipEout HD's 13 ships converted to
// models/HD/<ship>.points2 as convert_model.convert(T, "ship", 54000) and
// write_points2 do. The archives are only ever opened for reading.
// Inflate: zlib 1.3.1 (third_party/zlib, zlib licence).
//
// Byte equality with the Python path rests on reproducing what numpy does:
// PCG64 seeded through SeedSequence, random() and integers(0, 256, uint8);
// np.sum's pairwise summation in blocks of 8192; matmul as OpenBLAS's kernel
// computes it (one fused multiply-add chain over k, ascending: exact_fma);
// double -> half rounded once to nearest even; stable sort by z. Build with
// -ffp-contract=off (nothing else may be fused).
#include <windows.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>
#include "zlib.h"

static const wchar_t USAGE[] =
    L"Extract WipEout HD Fury's ship models for the animated background.\n"
    L"\n"
    L"Drop a game archive, or the game folder that holds them, onto\n"
    L"extract_game_models.exe, or run:\n"
    L"  extract_game_models.exe <archive.psarc | game folder> [--any]\n"
    L"\n"
    L"  data00.psarc             the 19 files data/FE/Fury/*.points2, written\n"
    L"                           unchanged to models/Fury/ (the background's own\n"
    L"                           ships; on by default)\n"
    L"  data02.psarc, data03.psarc\n"
    L"                           WipEout HD's ships (8 teams and the Zone ship; the\n"
    L"                           4 add-on teams), which the game has no point files\n"
    L"                           for: each ship's main model (ship.rcsmodel placed by\n"
    L"                           ship.vex) is converted to models/HD/<ship>.points2\n"
    L"                           (off by default; tick the folder in the settings)\n"
    L"  the game folder          all of the above that it holds\n"
    L"\n"
    L"The archive is recognised by its contents, not its name. An HD ship is\n"
    L"converted only if its two files are the known ones (MD5); --any converts\n"
    L"whatever is there. models/ is written beside this exe; models/User/ is\n"
    L"created for converted models. Nothing is written to the game's files.\n";

// ---- output: UTF-16 to a console, UTF-8 to a pipe or file ----
static void out(const std::wstring &s) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode, n;
    if (h == INVALID_HANDLE_VALUE || !h) return;
    if (GetConsoleMode(h, &mode)) {
        WriteConsoleW(h, s.data(), (DWORD)s.size(), &n, nullptr);
        return;
    }
    int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string u(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), (int)s.size(), &u[0], len, nullptr, nullptr);
    WriteFile(h, u.data(), (DWORD)u.size(), &n, nullptr);
}

static std::wstring widen(const std::string &s) {  // UTF-8, invalid bytes -> U+FFFD
    if (s.empty()) return L"";
    int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], len);
    return w;
}

static std::wstring fmt(const char *f, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return widen(buf);
}

static std::wstring pad24(const std::wstring &s) {
    return s.size() < 24 ? s + std::wstring(24 - s.size(), L' ') : s;
}

struct Fail { std::wstring msg; };  // an error message, exit code 1
struct Skip { std::wstring msg; };  // a ship that is not converted

// ---- finding the archives ----
static const wchar_t *const ARCHIVES[3] = {L"data00.psarc", L"data02.psarc", L"data03.psarc"};

static bool is_file(const std::wstring &p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static std::wstring join(const std::wstring &a, const std::wstring &b) {
    if (a.empty() || a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

static int archive_index(const std::wstring &n) {
    for (int i = 0; i < 3; i++)
        if (CompareStringOrdinal(n.c_str(), -1, ARCHIVES[i], -1, TRUE) == CSTR_EQUAL) return i;
    return -1;
}

// Top-down like os.walk: a folder's files first, then its subfolders; the
// first file of each name wins.
static void walk(const std::wstring &dir, std::wstring found[3]) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(join(dir, L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> subs;
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) subs.push_back(n);
        } else {
            int i = archive_index(n);
            if (i >= 0 && found[i].empty()) found[i] = join(dir, n);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (auto &s : subs) {
        if (!found[0].empty() && !found[1].empty() && !found[2].empty()) return;
        walk(join(dir, s), found);
    }
}

static std::vector<std::wstring> find_archives(const std::wstring &p) {
    if (is_file(p)) return {p};
    std::wstring found[3];
    bool any = false;
    for (const wchar_t *sub : {L"", L"USRDIR", L"PS3_GAME\\USRDIR"})
        for (int i = 0; i < 3; i++) {
            std::wstring q = join(*sub ? join(p, sub) : p, ARCHIVES[i]);
            if (found[i].empty() && is_file(q)) found[i] = q, any = true;
        }
    if (!any) walk(p, found);
    std::vector<std::wstring> r;
    for (int i = 0; i < 3; i++)
        if (!found[i].empty()) r.push_back(found[i]);
    if (r.empty()) throw Fail{L"no data00.psarc, data02.psarc, data03.psarc under " + p};
    return r;
}

// ---- the PSARC (v1.3/1.4, zlib) ----
static uint64_t be(const uint8_t *p, int n) {
    uint64_t v = 0;
    for (int i = 0; i < n; i++) v = v << 8 | p[i];
    return v;
}

struct Archive {
    std::wstring path;
    HANDLE f = INVALID_HANDLE_VALUE;
    uint64_t file_size = 0;
    uint32_t blk = 0;
    std::vector<uint64_t> sizes;
    struct Ent { uint64_t block, size, off; };
    std::vector<Ent> ents;
    std::map<std::wstring, Ent> names;  // lower case, '/', no leading '/'

    ~Archive() { if (f != INVALID_HANDLE_VALUE) CloseHandle(f); }

    [[noreturn]] void corrupt(const wchar_t *what) { throw Fail{path + L": damaged archive (" + what + L")"}; }

    void read_at(uint64_t off, void *dst, size_t n) {
        if (off > file_size || n > file_size - off) corrupt(L"data past the end");
        OVERLAPPED ov = {};
        ov.Offset = (DWORD)off;
        ov.OffsetHigh = (DWORD)(off >> 32);
        DWORD got = 0;
        if (!ReadFile(f, dst, (DWORD)n, &got, &ov) || got != n) throw Fail{path + L": read error"};
    }

    void open(const std::wstring &p) {
        path = p;
        f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE) throw Fail{p + L": cannot open"};
        LARGE_INTEGER sz;
        GetFileSizeEx(f, &sz);
        file_size = (uint64_t)sz.QuadPart;
        uint8_t h[32];
        if (file_size < 32) throw Fail{p + L": not a zlib PSARC archive"};
        read_at(0, h, 32);
        if (memcmp(h, "PSAR", 4) || memcmp(h + 8, "zlib", 4)) throw Fail{p + L": not a zlib PSARC archive"};
        uint64_t toc_len = be(h + 12, 4), ent_len = be(h + 16, 4), n = be(h + 20, 4);
        blk = (uint32_t)be(h + 24, 4);
        if (toc_len < 32 || toc_len > file_size || ent_len < 30 || blk == 0 || n == 0 || n * ent_len > toc_len - 32)
            corrupt(L"table of contents");
        std::vector<uint8_t> toc(toc_len - 32);
        read_at(32, toc.data(), toc.size());
        for (uint64_t i = 0; i < n; i++) {
            const uint8_t *e = toc.data() + i * ent_len;
            ents.push_back({be(e + 16, 4), be(e + 20, 5), be(e + 25, 5)});
        }
        int bw = blk <= 0x10000 ? 2 : blk <= 0x1000000 ? 3 : 4;
        for (size_t k = n * ent_len; k + bw <= toc.size(); k += bw) sizes.push_back(be(&toc[k], bw));
        // The manifest: UTF-8 names, '\n'-separated, for entries 1...
        std::vector<uint8_t> man = read(ents[0]);
        std::wstring all = widen(std::string(man.begin(), man.end()));
        size_t at = 0;
        for (size_t i = 1; i < ents.size(); i++) {
            if (at > all.size()) break;
            size_t nl = all.find(L'\n', at);
            std::wstring name = all.substr(at, nl == std::wstring::npos ? std::wstring::npos : nl - at);
            at = nl == std::wstring::npos ? all.size() + 1 : nl + 1;
            if (!name.empty()) {
                std::vector<wchar_t> low(name.size() * 3 + 4);
                int k = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, name.c_str(), (int)name.size(),
                                      low.data(), (int)low.size(), nullptr, nullptr, 0);
                if (k > 0) name.assign(low.data(), k);
            }
            for (wchar_t &c : name)
                if (c == L'\\') c = L'/';
            name.erase(0, std::min(name.find_first_not_of(L'/'), name.size()));
            names[name] = ents[i];
        }
    }

    std::vector<uint8_t> read(const Ent &e) {
        std::vector<uint8_t> out, d;
        uint64_t off = e.off, nblk = e.size ? (e.size + blk - 1) / blk : 1;
        for (uint64_t k = 0; k < nblk; k++) {
            if (e.block + k >= sizes.size()) corrupt(L"block table");
            uint64_t bs = sizes[e.block + k] ? sizes[e.block + k] : blk;
            d.resize(bs);
            read_at(off, d.data(), bs);
            off += bs;
            uint64_t want = e.size - out.size() < blk ? e.size - out.size() : blk;
            bool z = bs >= 2 && d[0] == 0x78 && (d[1] == 0xda || d[1] == 0x9c || d[1] == 0x01);
            if (bs != want && z) {
                size_t at = out.size();
                out.resize(at + blk);
                z_stream s = {};
                s.zalloc = [](voidpf, uInt items, uInt size) -> voidpf { return calloc(items, size); };
                s.zfree = [](voidpf, voidpf p) { free(p); };
                if (inflateInit(&s) != Z_OK) corrupt(L"zlib");
                s.next_in = d.data();
                s.avail_in = (uInt)bs;
                s.next_out = out.data() + at;
                s.avail_out = blk;
                int r = inflate(&s, Z_FINISH);
                uLong made = s.total_out;
                inflateEnd(&s);
                if (r != Z_STREAM_END) corrupt(L"zlib block");
                out.resize(at + made);
            } else {
                out.insert(out.end(), d.begin(), d.end());
            }
        }
        if (out.size() > e.size) out.resize(e.size);
        return out;
    }

    bool has(const std::wstring &n) const { return names.count(n) != 0; }
    std::vector<uint8_t> get(const std::wstring &n) { return read(names.at(n)); }
};

static void make_dir(const std::wstring &p) {
    if (!CreateDirectoryW(p.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        throw Fail{L"cannot create " + p};
}

static void write_file(const std::wstring &dst, const void *data, size_t n) {
    HANDLE o = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD wrote = 0;
    bool ok = o != INVALID_HANDLE_VALUE && WriteFile(o, data, (DWORD)n, &wrote, nullptr) && wrote == n;
    if (o != INVALID_HANDLE_VALUE) CloseHandle(o);
    if (!ok) throw Fail{L"cannot write " + dst};
}

// ------------------------------------------------------------ the point files

static bool valid(const std::vector<uint8_t> &d) {
    if (d.size() < 0x80) return false;
    uint64_t count = be(&d[4], 4), stride = be(&d[8], 4), offset = be(&d[0x28], 4);
    return stride == 16 && offset == 0x80 && d.size() == 0x80 + count * 16;
}

static int extract_fury(Archive &a, const std::wstring &dir) {
    const std::wstring pre = L"data/fe/fury/", suf = L".points2";
    std::vector<std::wstring> names;  // std::map: sorted
    for (auto &kv : a.names) {
        const std::wstring &n = kv.first;
        if (!n.compare(0, pre.size(), pre) && n.size() >= suf.size() &&
            !n.compare(n.size() - suf.size(), suf.size(), suf))
            names.push_back(n);
    }
    if (names.empty()) return 0;
    make_dir(dir);
    int done = 0, bad = 0;
    for (auto &n : names) {
        std::vector<uint8_t> data = a.get(n);
        std::wstring name = n.substr(n.find_last_of(L'/') + 1);
        if (!valid(data)) {
            out(L"  " + name + L": not a .points2 as expected, skipped\n");
            bad++;
            continue;
        }
        write_file(dir + L"\\" + name, data.data(), data.size());
        out(L"  " + pad24(name) + fmt(" %6u points\n", (unsigned)be(&data[4], 4)));
        done++;
    }
    out(std::to_wstring(done) + L" files -> " + dir + (bad ? L" (" + std::to_wstring(bad) + L" skipped)" : L"") +
        L"\n");
    return done;
}

// ------------------------------------------------------------ MD5 (RFC 1321)

static std::string md5_hex(const std::vector<uint8_t> &msg) {
    static const uint32_t K[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    static const int R[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};
    uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    std::vector<uint8_t> m(msg);
    uint64_t bits = (uint64_t)msg.size() * 8;
    m.push_back(0x80);
    while (m.size() % 64 != 56) m.push_back(0);
    for (int i = 0; i < 8; i++) m.push_back((uint8_t)(bits >> (8 * i)));
    for (size_t o = 0; o < m.size(); o += 64) {
        uint32_t w[16];
        for (int i = 0; i < 16; i++)
            w[i] = m[o + 4 * i] | m[o + 4 * i + 1] << 8 | m[o + 4 * i + 2] << 16 | (uint32_t)m[o + 4 * i + 3] << 24;
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        for (int i = 0; i < 64; i++) {
            uint32_t f;
            int g;
            if (i < 16) f = (b & c) | (~b & d), g = i;
            else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
            else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) % 16;
            else f = c ^ (b | ~d), g = (7 * i) % 16;
            uint32_t t = a + f + K[i] + w[g];
            int r = R[(i / 16) * 4 + i % 4];
            a = d, d = c, c = b, b = b + (t << r | t >> (32 - r));
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d;
    }
    char hex[33];
    for (int i = 0; i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", (h[i / 4] >> (8 * (i % 4))) & 0xff);
    return hex;
}

// ------------------------------------------------------------ numpy's arithmetic

typedef unsigned __int128 u128;

static int bitlen128(u128 v) {
    uint64_t hi = (uint64_t)(v >> 64), lo = (uint64_t)v;
    return hi ? 128 - __builtin_clzll(hi) : lo ? 64 - __builtin_clzll(lo) : 0;
}

// x = m * 2^e (m < 2^53); x finite, non-zero
static void split_double(double x, uint64_t &m, int &e, bool &neg) {
    uint64_t b;
    memcpy(&b, &x, 8);
    neg = b >> 63;
    int ex = (int)((b >> 52) & 0x7ff);
    m = b & 0xfffffffffffffULL;
    if (ex) m |= 1ULL << 52, e = ex - 1075;
    else e = -1074;
}

// a * b + c rounded once to nearest even, in integers (the MinGW runtime's
// fma() rounds twice). Checked against the CPU's vfmadd on 4e7 cases.
static double exact_fma(double a, double b, double c) {
    if (!isfinite(a) || !isfinite(b) || !isfinite(c) || a == 0 || b == 0) return a * b + c;
    if (c == 0) return a * b;  // the rounded product, its sign kept on underflow
    uint64_t ma, mb, mc;
    int ea, eb, ec;
    bool na, nb, nc;
    split_double(a, ma, ea, na);
    split_double(b, mb, eb, nb);
    split_double(c, mc, ec, nc);
    u128 P = (u128)ma * mb, C = mc;
    int sp = 126 - bitlen128(P), sc = 126 - bitlen128(C);  // both to a 126-bit mantissa
    P <<= sp;
    C <<= sc;
    int Ep = ea + eb - sp, Ec = ec - sc;
    u128 hi = P, lo = C;
    int E = Ep, d = Ep - Ec;
    bool nhi = na != nb, nlo = nc;
    if (d < 0) hi = C, lo = P, E = Ec, d = -d, nhi = nc, nlo = na != nb;
    if (d) {  // the smaller one aligned, lost bits kept as a sticky bit
        bool sticky;
        if (d >= 128) sticky = lo != 0, lo = 0;
        else sticky = (lo & (((u128)1 << d) - 1)) != 0, lo >>= d;
        lo |= sticky;
    }
    u128 R;
    bool neg = nhi;
    if (nhi == nlo) R = hi + lo;
    else if (hi >= lo) R = hi - lo;
    else R = lo - hi, neg = nlo;
    if (R == 0) return 0.0;
    int shift = bitlen128(R) - 53;
    if (E + shift < -1074) shift = -1074 - E;
    uint64_t m;
    if (shift <= 0) {
        m = (uint64_t)(R << -shift);
    } else {
        m = (uint64_t)(R >> shift);
        u128 rem = R & (((u128)1 << shift) - 1), half = (u128)1 << (shift - 1);
        if (rem > half || (rem == half && (m & 1))) m++;
    }
    double r = ldexp((double)m, E + shift);
    return neg ? -r : r;
}

// np.sum of a contiguous float64 array: pairwise summation (8 accumulators,
// halving above 128) within blocks of 8192 (the iterator's buffer), the
// blocks added in order.
static double pairwise(const double *a, size_t n) {
    if (n < 8) {
        double r = -0.0;
        for (size_t i = 0; i < n; i++) r += a[i];
        return r;
    }
    if (n <= 128) {
        double r[8];
        for (int j = 0; j < 8; j++) r[j] = a[j];
        size_t i = 8;
        for (; i < n - n % 8; i += 8)
            for (int j = 0; j < 8; j++) r[j] += a[i + j];
        double res = ((r[0] + r[1]) + (r[2] + r[3])) + ((r[4] + r[5]) + (r[6] + r[7]));
        for (; i < n; i++) res += a[i];
        return res;
    }
    size_t n2 = n / 2;
    n2 -= n2 % 8;
    return pairwise(a, n2) + pairwise(a + n2, n - n2);
}

static double np_sum(const std::vector<double> &v) {
    double acc = 0.0;
    for (size_t i = 0; i < v.size(); i += 8192) acc += pairwise(&v[i], std::min<size_t>(8192, v.size() - i));
    return acc;
}

// numpy's default_rng(seed): SeedSequence(seed) -> PCG64 (XSL-RR 128/64).
struct Pcg64 {
    u128 state = 0, inc = 0;
    bool has32 = false;
    uint32_t u32 = 0;
    static constexpr u128 MULT = ((u128)2549297995355413924ULL << 64) + 4865540595714422341ULL;

    explicit Pcg64(uint32_t seed) {
        const uint32_t INIT_A = 0x43b0d7e5, MULT_A = 0x931e8875, INIT_B = 0x8b51f9dd, MULT_B = 0x58f38ded;
        const uint32_t MIX_L = 0xca01f9dd, MIX_R = 0x4973f715;
        uint32_t hc = INIT_A;
        auto hashmix = [&](uint32_t v) {
            v ^= hc;
            hc *= MULT_A;
            v *= hc;
            return v ^ v >> 16;
        };
        auto mix = [](uint32_t x, uint32_t y) {
            uint32_t r = MIX_L * x - MIX_R * y;
            return r ^ r >> 16;
        };
        uint32_t pool[4];
        for (int i = 0; i < 4; i++) pool[i] = hashmix(i == 0 ? seed : 0);
        for (int s = 0; s < 4; s++)
            for (int d = 0; d < 4; d++)
                if (s != d) pool[d] = mix(pool[d], hashmix(pool[s]));
        uint32_t w[8], hb = INIT_B;  // generate_state(4, uint64)
        for (int i = 0; i < 8; i++) {
            uint32_t v = pool[i % 4] ^ hb;
            hb *= MULT_B;
            v *= hb;
            w[i] = v ^ v >> 16;
        }
        uint64_t q[4];
        for (int i = 0; i < 4; i++) q[i] = w[2 * i] | (uint64_t)w[2 * i + 1] << 32;
        inc = (((u128)q[2] << 64 | q[3]) << 1) | 1;
        step();
        state += (u128)q[0] << 64 | q[1];
        step();
    }
    void step() { state = state * MULT + inc; }
    uint64_t next64() {
        step();
        uint64_t x = (uint64_t)(state >> 64) ^ (uint64_t)state;
        unsigned r = (unsigned)(state >> 122);
        return x >> r | x << ((64 - r) & 63);
    }
    double random() { return (double)(next64() >> 11) * (1.0 / 9007199254740992.0); }
    uint32_t next32() {
        if (has32) return has32 = false, u32;
        uint64_t v = next64();
        has32 = true;
        u32 = (uint32_t)(v >> 32);
        return (uint32_t)v;
    }
};

// integers(0, 256, n, dtype=uint8): a fresh uint32 every 4 bytes, low byte first.
static void random_bytes(Pcg64 &g, uint8_t *dst, size_t n, size_t stride, size_t per) {
    int left = 0;
    uint32_t buf = 0;
    for (size_t i = 0; i < n; i++)
        for (size_t k = 0; k < per; k++) {
            if (!left) buf = g.next32(), left = 3;
            else buf >>= 8, left--;
            dst[i * stride + k] = (uint8_t)buf;
        }
}

// double -> IEEE half, rounded once to nearest even (numpy's astype(f2)).
static uint16_t half_bits(double x) {
    uint64_t d;
    memcpy(&d, &x, 8);
    uint16_t sgn = (uint16_t)(d >> 48 & 0x8000);
    int ex = (int)(d >> 52 & 0x7ff);
    uint64_t frac = d & 0xfffffffffffffULL;
    if (ex == 0x7ff) return sgn | (frac ? (uint16_t)(0x7c00 | std::max<uint64_t>(frac >> 42, 1)) : 0x7c00);
    if (ex == 0) return sgn;  // double subnormals are far below half's range
    int e = ex - 1023;        // x = 1.frac * 2^e
    uint64_t m = frac | 1ULL << 52;
    int shift;                // bits of m dropped
    if (e >= -14) shift = 42;
    else shift = 42 + (-14 - e);
    if (shift > 63) return sgn;
    uint64_t q = m >> shift, rem = m & ((1ULL << shift) - 1), half = 1ULL << (shift - 1);
    if (rem > half || (rem == half && (q & 1))) q++;
    uint32_t h;
    if (e >= -14) {
        if (q == (1ULL << 11)) q >>= 1, e++;  // rounding carried into the exponent
        if (e > 15) return sgn | 0x7c00;
        h = (uint32_t)((e + 15) << 10) | (uint32_t)(q & 0x3ff);
    } else {
        h = (uint32_t)q;  // subnormal; q == 0x400 is the smallest normal, as encoded
    }
    return sgn | (uint16_t)h;
}

// ------------------------------------------------------------ the HD ships
// The .rcsmodel and .vex layouts (big-endian).

struct Bytes {
    const std::vector<uint8_t> &d;
    size_t lim;  // readable end
    const wchar_t *what;
    void need(size_t o, size_t n) const {
        if (o > lim || n > lim - o) throw Skip{std::wstring(what) + L": read past the end"};
    }
    uint8_t u8(size_t o) const { need(o, 1); return d[o]; }
    uint16_t u16(size_t o) const { need(o, 2); return (uint16_t)be(&d[o], 2); }
    int16_t i16(size_t o) const { return (int16_t)u16(o); }
    uint32_t u32(size_t o) const { need(o, 4); return (uint32_t)be(&d[o], 4); }
    double f32(size_t o) const {
        uint32_t v = u32(o);
        float f;
        memcpy(&f, &v, 4);
        return f;
    }
};

struct Sub { std::vector<double> V; std::vector<uint32_t> I; };  // V [n*3], I [m*3]

// The described mesh chunks (layout byte 0x05) of an .rcsmodel, in file
// order; see extract_game_models.py's rcs_chunks.
static std::vector<std::vector<Sub>> rcs_chunks(const std::vector<uint8_t> &data) {
    Bytes d{data, data.size(), L"ship.rcsmodel"};
    if (d.u32(0) != 0x000A0000) throw Skip{L"not an .rcsmodel"};
    std::vector<std::vector<Sub>> out;
    uint32_t nchunk = d.u32(0x1C);
    for (uint32_t i = 0; i < nchunk; i++) {
        size_t c = d.u32((size_t)d.u32(0x20) + 4 * (size_t)i);
        if (d.u8(c + 6) != 0x05) continue;
        std::vector<Sub> subs;
        size_t g = c + 0x20;
        int groups = std::max<int>(1, d.u16(c + 0x10));
        for (int gi = 0; gi < groups; gi++) {
            double bias[3], scale[3];
            for (int k = 0; k < 3; k++) bias[k] = d.f32(g + 0x10 + 4 * k), scale[k] = d.f32(g + 0x20 + 4 * k);
            unsigned stride = d.u8((size_t)d.u32(g + 0x38) + 1);
            uint32_t nsub = d.u32(g + 0x30);
            for (uint32_t j = 0; j < nsub; j++) {
                size_t s = (size_t)d.u32(g + 0x34) + 0x80 * (size_t)j;
                size_t nv = d.u16(s + 8), ni = d.u16(s + 10), ib = d.u32(s + 0x10), vb = d.u32(s + 0x18);
                if (nv && (stride < 6 || stride % 2)) throw Skip{L"vertex stride " + std::to_wstring(stride)};
                Sub sub;
                d.need(vb, nv * stride);
                sub.V.resize(nv * 3);
                for (size_t v = 0; v < nv; v++)
                    for (int k = 0; k < 3; k++)
                        sub.V[3 * v + k] = bias[k] + scale[k] * (double)d.i16(vb + v * stride + 2 * k);
                size_t nt = ni - ni % 3;
                d.need(ib, nt * 2);
                sub.I.resize(nt);
                for (size_t k = 0; k < nt; k++) sub.I[k] = d.u16(ib + 2 * k);
                subs.push_back(std::move(sub));
            }
            g = (size_t)d.u32(g + 0x3C) + 0x20;
        }
        out.push_back(std::move(subs));
    }
    return out;
}

struct M4 { double m[4][4]; };

static M4 eye4() {
    M4 r = {};
    for (int i = 0; i < 4; i++) r.m[i][i] = 1.0;
    return r;
}

// A @ B as numpy (OpenBLAS) computes it: per element one fused chain over k.
static M4 mul(const M4 &A, const M4 &B) {
    M4 r;
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) {
            double acc = A.m[i][0] * B.m[0][j];
            for (int k = 1; k < 4; k++) acc = exact_fma(A.m[i][k], B.m[k][j], acc);
            r.m[i][j] = acc;
        }
    return r;
}

struct HalfTurn { const char *ship, *prefix; int axis; };
static const HalfTurn HD_HALF_TURN[] = {{"assegai", "Airbrake_", 2}, {"triakis", "Flap_", 1}};

struct VexWalk {
    Bytes d;
    std::vector<std::pair<std::string, int>> half_turn;
    std::vector<M4> out;
    size_t visits = 0;

    size_t walk(size_t o, M4 M, int depth) {
        if (depth > 990 || ++visits > 10000000) throw Skip{L"ship.vex: node tree too deep"};
        uint32_t typ = d.u32(o);
        size_t hs = d.u16(o + 4), pay = d.u32(o + 8), nch = d.u16(o + 12);
        d.need(o, 16);
        // the payload b = d[o+hs : o+hs+pay], cut at the file's end
        size_t b0 = o + hs, blim = b0 >= d.d.size() ? b0 : std::min(d.d.size(), b0 + pay);
        Bytes b{d.d, blim, L"ship.vex"};
        if (typ == 0x6E && pay >= 64) {
            M4 X;
            for (int i = 0; i < 16; i++) X.m[i / 4][i % 4] = b.f32(b0 + 4 * i);
            M = mul(X, M);
        } else if (typ == 0x3C0 && pay >= 0x60) {
            M4 L = eye4();
            for (int k = 0; k < 3; k++)
                L.m[3][k] = b.f32(b0 + 0x10 + 4 * k) + b.f32(b0 + 0x20 + 4 * k) * (double)b.i16(b0 + 0x52 + 2 * k);
            if (b.u16(b0 + 0x58) == 0x8CA0) {
                // joint_rotation: a unit quaternion's x, y, z over 32768, w >= 0
                double x = b.i16(b0 + 0x5A) / 32768.0, y = b.i16(b0 + 0x5C) / 32768.0, z = b.i16(b0 + 0x5E) / 32768.0;
                double w = sqrt(std::max(0.0, 1.0 - (x * x + y * y + z * z)));  // exact: dyadic keys
                double R[3][3] = {{1 - 2 * (y * y + z * z), 2 * (x * y + z * w), 2 * (x * z - y * w)},
                                  {2 * (x * y - z * w), 1 - 2 * (x * x + z * z), 2 * (y * z + x * w)},
                                  {2 * (x * z + y * w), 2 * (y * z - x * w), 1 - 2 * (x * x + y * y)}};
                std::string name;
                for (size_t k = o + 16; k < o + hs && k < d.d.size() && d.d[k]; k++) name += (char)d.d[k];
                for (auto &h : half_turn)
                    if (!name.compare(0, h.first.size(), h.first)) {
                        // F @ R, F = -I with F[ax][ax] = 1: exact, a sign flip of rows
                        for (int r = 0; r < 3; r++)
                            if (r != h.second)
                                for (int c = 0; c < 3; c++) R[r][c] = -R[r][c];
                    }
                for (int r = 0; r < 3; r++)
                    for (int c = 0; c < 3; c++) L.m[r][c] = R[r][c];
            }
            M = mul(L, M);
        } else if (typ == 0x125) {
            out.push_back(M);
        }
        o += hs + pay;
        for (size_t k = 0; k < nch; k++) o = walk(o, M, depth + 1);
        return o;
    }
};

struct Tri { double v[3][3]; };

static std::vector<Tri> hd_triangles(const std::vector<uint8_t> &model, const std::vector<uint8_t> &vex,
                                     const std::string &ship) {
    std::vector<std::vector<Sub>> chunks = rcs_chunks(model);
    VexWalk vw{Bytes{vex, vex.size(), L"ship.vex"}, {}, {}, 0};
    for (auto &h : HD_HALF_TURN)
        if (ship == h.ship) vw.half_turn.push_back({h.prefix, h.axis});
    vw.walk(0x10, eye4(), 0);
    if (chunks.size() != vw.out.size())
        throw Skip{std::to_wstring(chunks.size()) + L" mesh chunks against " + std::to_wstring(vw.out.size()) +
                   L" mesh nodes"};
    std::vector<Tri> T;
    for (size_t ci = 0; ci < chunks.size(); ci++) {
        const M4 &M = vw.out[ci];
        for (auto &s : chunks[ci]) {
            if (s.I.empty()) continue;
            size_t nv = s.V.size() / 3;
            std::vector<double> W(nv * 3);  // V @ M[:3,:3] + M[3,:3]
            for (size_t v = 0; v < nv; v++)
                for (int j = 0; j < 3; j++) {
                    const double *p = &s.V[3 * v];
                    double acc = p[0] * M.m[0][j];
                    acc = exact_fma(p[1], M.m[1][j], acc);
                    acc = exact_fma(p[2], M.m[2][j], acc);
                    W[3 * v + j] = acc + M.m[3][j];
                }
            for (size_t k = 0; k < s.I.size(); k += 3) {
                Tri t;
                for (int c = 0; c < 3; c++) {
                    uint32_t ix = s.I[k + c];
                    if (ix >= nv)
                        throw Skip{L"index " + std::to_wstring(ix) + L" is out of bounds for axis 0 with size " +
                                   std::to_wstring(nv)};
                    for (int q = 0; q < 3; q++) t.v[c][q] = W[3 * ix + q];
                }
                T.push_back(t);
            }
        }
    }
    if (T.empty()) throw Skip{L"need at least one array to concatenate"};
    return T;
}

// ---- convert_model.convert(T, "ship", 54000, extra 0.2, seed 1) ----

struct Pt { double p[3]; uint32_t t; };

// lattice(T, s, 1): grid nodes (step s, through the origin) in each
// triangle's projection along y; y from the triangle's plane. Edges inclusive.
static void lattice(const std::vector<Tri> &T, double s, std::vector<Pt> &P) {
    const int a = 2, b = 0, ax = 1;
    for (size_t t = 0; t < T.size(); t++) {
        const double *A = T[t].v[0], *B = T[t].v[1], *C = T[t].v[2];
        double loa = std::min(std::min(A[a], B[a]), C[a]), hia = std::max(std::max(A[a], B[a]), C[a]);
        double lob = std::min(std::min(A[b], B[b]), C[b]), hib = std::max(std::max(A[b], B[b]), C[b]);
        int64_t i0 = (int64_t)ceil(loa / s - 1e-9), i1 = (int64_t)floor(hia / s + 1e-9);
        int64_t k0 = (int64_t)ceil(lob / s - 1e-9), k1 = (int64_t)floor(hib / s + 1e-9);
        if (i1 < i0 || k1 < k0) continue;
        double d = (B[a] - A[a]) * (C[b] - A[b]) - (B[b] - A[b]) * (C[a] - A[a]);
        bool ok0 = fabs(d) > 1e-12;
        if (!ok0) continue;
        for (int64_t i = i0; i <= i1; i++)
            for (int64_t k = k0; k <= k1; k++) {
                double pa = (double)i * s, pb = (double)k * s;
                double w1 = ((pa - A[a]) * (C[b] - A[b]) - (pb - A[b]) * (C[a] - A[a])) / d;
                double w2 = ((B[a] - A[a]) * (pb - A[b]) - (B[b] - A[b]) * (pa - A[a])) / d;
                const double e = 1e-7;
                if (!(w1 >= -e && w2 >= -e && w1 + w2 <= 1 + e)) continue;
                Pt q;
                q.p[a] = pa;
                q.p[b] = pb;
                q.p[ax] = (A[ax] + w1 * (B[ax] - A[ax])) + w2 * (C[ax] - A[ax]);
                q.t = (uint32_t)t;
                P.push_back(q);
            }
    }
}

static void sample(const std::vector<Tri> &T, const std::vector<double> &area, double s, std::vector<Pt> &P) {
    const double extra = 0.2;
    P.clear();
    lattice(T, s, P);
    Pcg64 rng(1);
    std::vector<uint32_t> tt;
    for (size_t i = 0; i < area.size(); i++) {
        double want = extra * area[i] / (s * s), fl = floor(want);
        int64_t n = (int64_t)fl + (rng.random() < want - fl ? 1 : 0);
        for (int64_t k = 0; k < n; k++) tt.push_back((uint32_t)i);
    }
    std::vector<double> r1(tt.size());
    for (auto &r : r1) r = sqrt(rng.random());
    for (size_t i = 0; i < tt.size(); i++) {
        double r2 = rng.random(), u = 1 - r1[i], v = r1[i] * (1 - r2), w = r1[i] * r2;
        const Tri &q = T[tt[i]];
        Pt p;
        for (int c = 0; c < 3; c++) p.p[c] = (q.v[0][c] * u + q.v[1][c] * v) + q.v[2][c] * w;
        p.t = tt[i];
        P.push_back(p);
    }
}

struct Converted { std::vector<Pt> P; std::vector<double> FN; double step; };

static Converted convert(std::vector<Tri> T) {
    const size_t count = 54000, cap = 55000;
    std::vector<double> FN, ln;
    {
        std::vector<Tri> keep;
        for (auto &t : T) {
            double u[3], v[3];
            for (int c = 0; c < 3; c++) u[c] = t.v[1][c] - t.v[0][c], v[c] = t.v[2][c] - t.v[0][c];
            double n[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
            double l = sqrt((n[0] * n[0] + n[1] * n[1]) + n[2] * n[2]);
            if (!(l > 1e-14)) continue;
            keep.push_back(t);
            for (int c = 0; c < 3; c++) FN.push_back(n[c] / l);
            ln.push_back(l);
        }
        T.swap(keep);
    }
    std::vector<double> area(ln.size()), proj_a(ln.size());
    for (size_t i = 0; i < ln.size(); i++) area[i] = ln[i] / 2, proj_a[i] = area[i] * fabs(FN[3 * i + 1]);
    double proj = np_sum(proj_a) + 0.2 * np_sum(area);
    double s = sqrt(proj / (double)count);  // first guess; then bisect on the real count
    double lo = s * 0.5, hi = s * 2.0;
    Converted best;
    bool have = false;
    std::vector<Pt> P;
    for (int it = 0; it < 28; it++) {
        sample(T, area, s, P);
        if (P.size() <= std::min(count, cap) && (!have || P.size() > best.P.size())) best.P = P, best.step = s, have = true;
        if (P.size() > count) lo = s;
        else hi = s;
        if (have && count - best.P.size() <= std::max<size_t>(count / 400, 1)) break;
        s = (lo + hi) / 2;
    }
    if (!have) throw Skip{L"could not reach the point count; is the model empty?"};
    best.FN.resize(best.P.size() * 3);
    for (size_t i = 0; i < best.P.size(); i++)
        for (int c = 0; c < 3; c++) best.FN[3 * i + c] = FN[3 * best.P[i].t + c];
    return best;
}

static void put_be32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i));
}
static void put_bef(uint8_t *p, double x) {
    float f = (float)x;
    uint32_t v;
    memcpy(&v, &f, 4);
    put_be32(p, v);
}

// convert_model.write_points2(path, P, N, seed=1)
static void write_points2(const std::wstring &path, const Converted &c) {
    size_t n = c.P.size();
    std::vector<size_t> order(n);
    for (size_t i = 0; i < n; i++) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t x, size_t y) { return c.P[x].p[2] < c.P[y].p[2]; });
    std::vector<uint8_t> f(0x80 + 16 * n, 0);
    uint8_t *rec = f.data() + 0x80;
    double mn[3], mx[3];
    for (int k = 0; k < 3; k++) mn[k] = INFINITY, mx[k] = -INFINITY;
    for (size_t i = 0; i < n; i++) {
        const Pt &p = c.P[order[i]];
        const double *N = &c.FN[3 * order[i]];
        for (int k = 0; k < 3; k++) {
            uint16_t h = half_bits(p.p[k]);
            rec[16 * i + 2 * k] = (uint8_t)(h >> 8);
            rec[16 * i + 2 * k + 1] = (uint8_t)h;
            double v = (N[k] + 1.0) * 127.5;
            v = v < 0 ? 0 : v > 255 ? 255 : v;
            rec[16 * i + 10 + k] = (uint8_t)v;
            mn[k] = std::min(mn[k], p.p[k]);
            mx[k] = std::max(mx[k], p.p[k]);
        }
    }
    Pcg64 rng(2);
    random_bytes(rng, rec + 6, n, 16, 4);
    put_be32(&f[4], (uint32_t)n);
    put_be32(&f[8], 16);
    for (int k = 0; k < 3; k++) put_bef(&f[0x10 + 4 * k], mn[k]), put_bef(&f[0x1C + 4 * k], mx[k]);
    put_be32(&f[0x28], 0x80);
    for (int i = 0; i < 16; i++) put_bef(&f[0x3C + 4 * i], i % 5 == 0 ? 1.0 : 0.0);
    write_file(path, f.data(), f.size());
}

struct HdShip { const char *name, *md5_model, *md5_vex; };
// WipEout HD's ships: folder under data/ships/, then the MD5 of ship.rcsmodel
// and ship.vex (BCES00664, the Fury disc); as HD_SHIPS in extract_game_models.py.
static const HdShip HD_SHIPS[] = {
    {"ag_systems", "28edb941eb75f834be2f4dcb3544b171", "d0b3445e1bcf2d55be7e9cdafcbab967"},
    {"assegai", "da95572f1fb82bdb2b819437c1a196a4", "6464f49cddfeeaeffd402857ab8b57cc"},
    {"egx", "3761b942123e93027bae970a84a1014c", "5dfc61e2a6c3722be1751877eaaa2c66"},
    {"feisar", "7e9913c5656ba1bccf01bb3773196dc2", "1fe10085d6880ceec9bdacd47617e7ad"},
    {"goteki", "8894b0cbd57b6e7ecf56aa6afdd7d199", "18b14091692465f1bf47dd2025e849d7"},
    {"piranha", "832316fcba0054b6a2bcb1c9b1233dbc", "3df04337d699c7216569d494f6380732"},
    {"qirex", "5f3340363d534918bbaf000df46e47ff", "94ef6317c8513c6867798141fe6f031c"},
    {"triakis", "16bfa9865727f969aea118823572ac23", "6d1d855411b8ec51936908aedff63829"},
    {"zone", "27fd9cdf11d6452376c7cc37bd4e4327", "5463c7c1a678c28b2c80cdcd26514616"},
    {"auricom", "a48c046c851d0af24b0f8a9ef7e406dd", "f8377e012082dbadecb29e0f3b5fc451"},
    {"harimau", "066a3b03493efd02efbe04408a4a48ed", "c1e5594373d5c3e0aae3a2013c828c3b"},
    {"icaras", "de219339b4ef36a8f7afa58726252a43", "a9100e88d8e66b90c1fb16fd26cd1116"},
    {"mirage", "a659325a968ecc7a1db6d4ce65c6da05", "ae987a66d5f0650a78089dc47090682f"},
};

static int extract_hd(Archive &a, const std::wstring &dir, bool any_file) {
    std::vector<const HdShip *> ships;
    for (auto &s : HD_SHIPS) {
        std::wstring base = L"data/ships/" + widen(s.name) + L"/ship.";
        if (a.has(base + L"rcsmodel") && a.has(base + L"vex")) ships.push_back(&s);
    }
    if (ships.empty()) return 0;
    make_dir(dir);
    // FURY_EXTRACT_MD5: test hook, prints each ship file's MD5 and treats none as known
    bool md5_test = GetEnvironmentVariableW(L"FURY_EXTRACT_MD5", nullptr, 0) > 0;
    int done = 0;
    for (const HdShip *s : ships) {
        std::wstring name = widen(s->name), base = L"data/ships/" + name + L"/ship.";
        std::vector<uint8_t> model = a.get(base + L"rcsmodel"), vex = a.get(base + L"vex");
        std::string m0 = md5_hex(model), m1 = md5_hex(vex);
        if (md5_test) out(L"  md5 " + name + L" " + widen(m0) + L" " + widen(m1) + L"\n");
        if ((md5_test || m0 != s->md5_model || m1 != s->md5_vex) && !any_file) {
            out(L"  " + name + L": not the known files (" + widen(m0.substr(0, 8)) + L", " + widen(m1.substr(0, 8)) +
                L"), skipped; --any converts them anyway\n");
            continue;
        }
        size_t ntri;
        Converted c;
        try {
            std::vector<Tri> T = hd_triangles(model, vex, s->name);
            ntri = T.size();
            c = convert(std::move(T));
        } catch (const Skip &e) {
            out(L"  " + name + L": " + e.msg + L", skipped\n");
            continue;
        }
        write_points2(dir + L"\\" + name + L".points2", c);
        double mn[3], mx[3];
        for (int k = 0; k < 3; k++) mn[k] = INFINITY, mx[k] = -INFINITY;
        for (auto &p : c.P)
            for (int k = 0; k < 3; k++) mn[k] = std::min(mn[k], p.p[k]), mx[k] = std::max(mx[k], p.p[k]);
        out(L"  " + pad24(name + L".points2") +
            fmt(" %6zu points from %zu triangles, grid step %.4f, %.2f x %.2f x %.2f\n", c.P.size(), ntri, c.step,
                mx[0] - mn[0], mx[1] - mn[1], mx[2] - mn[2]));
        done++;
    }
    out(std::to_wstring(done) + L" ships -> " + dir + L"\n");
    return done;
}

static void run(const std::wstring &arg, bool any_file) {
    std::vector<wchar_t> buf(MAX_PATH);
    DWORD len;
    while ((len = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size())) >= buf.size()) buf.resize(buf.size() * 2);
    std::wstring here(buf.data(), len);
    here.resize(here.find_last_of(L"\\/") + 1);
    std::wstring models = here + L"models";
    make_dir(models);
    make_dir(models + L"\\User");
    int done = 0;
    for (const std::wstring &path : find_archives(arg)) {
        out(L"reading " + path + L"\n");
        Archive a;
        a.open(path);
        int n = extract_fury(a, models + L"\\Fury");
        n += extract_hd(a, models + L"\\HD", any_file);
        if (!n) out(L"  nothing for the background in this archive\n");
        done += n;
    }
    if (!done) throw Fail{L"no ship files found: is this WipEout HD Fury's data00, data02 or data03.psarc?"};
}

// Pause only in a console of our own (drag-and-drop, double-click), not in one
// we were started from: then we are the only process attached to it.
static bool own_console() {
    DWORD ids[2];
    DWORD mode;
    return GetConsoleProcessList(ids, 2) == 1 && GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode);
}

int wmain(int argc, wchar_t **argv) {
    int code = 0;
    std::vector<std::wstring> args;
    bool any_file = false;
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--any")) any_file = true;
        else args.push_back(argv[i]);
    }
    if (args.size() != 1) {
        out(USAGE);
        code = 1;
    } else {
        try {
            run(args[0], any_file);
        } catch (const Fail &e) {
            out(e.msg + L"\n");
            code = 1;
        } catch (const std::exception &e) {
            out(L"failed: " + widen(e.what()) + L"\n");
            code = 1;
        }
    }
    if (own_console()) {
        out(L"press Enter to close");
        HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
        FlushConsoleInputBuffer(in);
        wchar_t c[16];
        DWORD n;
        ReadConsoleW(in, c, 16, &n, nullptr);
    }
    return code;
}
