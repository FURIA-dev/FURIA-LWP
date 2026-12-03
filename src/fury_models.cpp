#include "fury_models.h"

#ifdef _WIN32
#include <windows.h>
#else
// Elsewhere (Android): POSIX directories, wchar_t as UTF-32, '/' between
// parts; the order Explorer's approximated (ASCII case folded, digit runs
// as numbers).
#include <dirent.h>
#include <sys/stat.h>
#include <cstdint>
#include <cwctype>
#endif

#include <algorithm>

#ifndef _WIN32
std::string fury_utf8(const std::wstring& w)
{
    std::string s;
    for (wchar_t wc : w) {
        const uint32_t c = (uint32_t)wc;
        if (c < 0x80) s += (char)c;
        else if (c < 0x800) { s += (char)(0xC0 | c >> 6); s += (char)(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { s += (char)(0xE0 | c >> 12); s += (char)(0x80 | (c >> 6 & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
        else { s += (char)(0xF0 | c >> 18); s += (char)(0x80 | (c >> 12 & 0x3F)); s += (char)(0x80 | (c >> 6 & 0x3F)); s += (char)(0x80 | (c & 0x3F)); }
    }
    return s;
}

std::wstring fury_wide(const std::string& s)
{
    std::wstring w;
    for (size_t i = 0; i < s.size();) {
        const unsigned char b = (unsigned char)s[i];
        const int n = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : (b >> 3) == 30 ? 4 : 1;
        uint32_t c = n == 1 ? b : n == 2 ? (b & 0x1Fu) : n == 3 ? (b & 0x0Fu) : (b & 0x07u);
        for (int k = 1; k < n && i + k < s.size(); k++) c = c << 6 | ((unsigned char)s[i + k] & 0x3Fu);
        w += (wchar_t)c;
        i += (size_t)n;
    }
    return w;
}

static bool is_dir(const std::wstring& p)
{
    struct stat st;
    return stat(fury_utf8(p).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
#else
std::string fury_utf8(const std::wstring& w)
{
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}

std::wstring fury_wide(const std::string& s)
{
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
#endif

std::wstring fury_models_norm(const std::wstring& entry)
{
    std::wstring e = entry;
    std::replace(e.begin(), e.end(), L'\\', L'/');
    while (!e.empty() && (e.back() == L'/' || e.back() == L' ')) e.pop_back();
    size_t a = 0;
    while (a < e.size() && (e[a] == L'/' || e[a] == L' ')) a++;
    return e.substr(a);
}

#ifndef _WIN32
static bool is_points2(const std::wstring& n)
{
    static const wchar_t ext[] = L".points2";
    const size_t k = 8;
    if (n.size() <= k) return false;
    for (size_t i = 0; i < k; i++)
        if (towlower((wint_t)n[n.size() - k + i]) != (wint_t)ext[i]) return false;
    return true;
}

// Explorer's order, approximately: case-insensitive, digit runs as numbers.
static bool before(const std::wstring& a, const std::wstring& b)
{
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (iswdigit((wint_t)a[i]) && iswdigit((wint_t)b[j])) {
            size_t i1 = i, j1 = j;
            while (i1 < a.size() && a[i1] == L'0') i1++;
            while (j1 < b.size() && b[j1] == L'0') j1++;
            size_t i2 = i1, j2 = j1;
            while (i2 < a.size() && iswdigit((wint_t)a[i2])) i2++;
            while (j2 < b.size() && iswdigit((wint_t)b[j2])) j2++;
            if (i2 - i1 != j2 - j1) return i2 - i1 < j2 - j1;
            for (size_t k = 0; k < i2 - i1; k++)
                if (a[i1 + k] != b[j1 + k]) return a[i1 + k] < b[j1 + k];
            i = i2; j = j2;
            continue;
        }
        const wint_t x = towlower((wint_t)a[i]), y = towlower((wint_t)b[j]);
        if (x != y) return x < y;
        i++; j++;
    }
    if ((a.size() - i) != (b.size() - j)) return a.size() - i < b.size() - j;
    return a < b;
}

static void scan(const std::wstring& dir, const std::wstring rel, int parent, int depth, std::vector<FuryModelNode>& out)
{
    if (depth > 32) return;
    std::vector<std::wstring> folders, files;
    DIR* d = opendir(fury_utf8(dir).c_str());
    if (!d) return;
    while (dirent* e = readdir(d)) {
        const std::wstring n = fury_wide(e->d_name);
        if (n == L"." || n == L"..") continue;
        struct stat st;   // lstat: links are not followed, as reparse points on Windows
        if (lstat((fury_utf8(dir) + "/" + e->d_name).c_str(), &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) folders.push_back(n);
        else if (S_ISREG(st.st_mode) && is_points2(n)) files.push_back(n);
    }
    closedir(d);
    std::sort(folders.begin(), folders.end(), before);
    std::sort(files.begin(), files.end(), before);
    for (const std::wstring& n : folders) {
        FuryModelNode node;
        node.rel = rel.empty() ? n : rel + L"/" + n;
        node.name = n;
        node.folder = true;
        node.parent = parent;
        const int me = (int)out.size();
        if (parent >= 0) out[parent].children.push_back(me);
        out.push_back(node);
        scan(dir + L"/" + n, out[me].rel, me, depth + 1, out);
    }
    for (const std::wstring& n : files) {
        FuryModelNode node;
        node.rel = rel.empty() ? n : rel + L"/" + n;
        node.name = n.substr(0, n.size() - 8);
        node.parent = parent;
        if (parent >= 0) out[parent].children.push_back((int)out.size());
        out.push_back(node);
    }
}
#else
static bool is_points2(const std::wstring& n)
{
    static const wchar_t ext[] = L".points2";
    const size_t k = 8;
    return n.size() > k && CompareStringOrdinal(n.c_str() + n.size() - k, (int)k, ext, (int)k, TRUE) == CSTR_EQUAL;
}

// Explorer's order: case-insensitive, digits as numbers.
static bool before(const std::wstring& a, const std::wstring& b)
{
    const int r = CompareStringEx(LOCALE_NAME_USER_DEFAULT, NORM_IGNORECASE | SORT_DIGITSASNUMBERS, a.c_str(), (int)a.size(),
                                  b.c_str(), (int)b.size(), nullptr, nullptr, 0);
    if (r == CSTR_LESS_THAN) return true;
    if (r == CSTR_GREATER_THAN) return false;
    return a < b;
}

// rel by value: a reference into `out` would not survive its growth.
static void scan(const std::wstring& dir, const std::wstring rel, int parent, int depth, std::vector<FuryModelNode>& out)
{
    if (depth > 32) return;
    std::vector<std::wstring> folders, files;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, 0);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) folders.push_back(n);
        } else if (is_points2(n)) files.push_back(n);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(folders.begin(), folders.end(), before);
    std::sort(files.begin(), files.end(), before);
    for (const std::wstring& n : folders) {
        FuryModelNode node;
        node.rel = rel.empty() ? n : rel + L"/" + n;
        node.name = n;
        node.folder = true;
        node.parent = parent;
        const int me = (int)out.size();
        if (parent >= 0) out[parent].children.push_back(me);
        out.push_back(node);
        scan(dir + L"\\" + n, out[me].rel, me, depth + 1, out);
    }
    for (const std::wstring& n : files) {
        FuryModelNode node;
        node.rel = rel.empty() ? n : rel + L"/" + n;
        node.name = n.substr(0, n.size() - 8);
        node.parent = parent;
        if (parent >= 0) out[parent].children.push_back((int)out.size());
        out.push_back(node);
    }
}
#endif

std::vector<FuryModelNode> fury_models_scan(const std::wstring& root)
{
    std::vector<FuryModelNode> out;
#ifdef _WIN32
    const DWORD a = GetFileAttributesW(root.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return out;
#else
    if (!is_dir(root)) return out;
#endif
    scan(root, L"", -1, 0, out);
    return out;
}

std::vector<int> fury_models_top(const std::vector<FuryModelNode>& nodes)
{
    std::vector<int> top;
    for (size_t i = 0; i < nodes.size(); i++) if (nodes[i].parent < 0) top.push_back((int)i);
    return top;
}

#ifdef _WIN32
static bool same(const std::wstring& a, const std::wstring& b)
{
    return a.size() == b.size() && CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
}
#else
static bool same(const std::wstring& a, const std::wstring& b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) if (towupper((wint_t)a[i]) != towupper((wint_t)b[i])) return false;
    return true;
}
#endif

static std::vector<std::wstring> files_of(const std::wstring& root, const std::vector<FuryModelNode>& nodes,
                                          const std::vector<bool>& chosen, std::vector<std::string>* labels, bool base_names)
{
    std::vector<std::wstring> files;
    std::vector<bool> on(nodes.size(), false);
    for (size_t i = 0; i < nodes.size(); i++) {   // pre-order: a parent's state is known before its children's
        on[i] = chosen[i] || (nodes[i].parent >= 0 && on[nodes[i].parent]);
        if (!on[i] || nodes[i].folder) continue;
        std::wstring p = nodes[i].rel;
#ifdef _WIN32
        std::replace(p.begin(), p.end(), L'/', L'\\');
        files.push_back(root + L"\\" + p);
#else
        files.push_back(root + L"/" + p);
#endif
        if (labels) {
            const std::wstring& r = base_names ? nodes[i].name : nodes[i].rel;
            labels->push_back(fury_utf8(base_names ? r : r.substr(0, r.size() - 8)));
        }
    }
    return files;
}

std::vector<std::wstring> fury_models_resolve(const std::wstring& root, const std::vector<std::wstring>& selection,
                                              std::vector<std::string>* labels)
{
    const std::vector<FuryModelNode> nodes = fury_models_scan(root);
    std::vector<bool> chosen(nodes.size(), false);
    for (const std::wstring& s : selection) {
        const std::wstring e = fury_models_norm(s);
        if (e.empty()) continue;
        for (size_t i = 0; i < nodes.size(); i++) if (same(nodes[i].rel, e)) chosen[i] = true;
    }
    return files_of(root, nodes, chosen, labels, false);
}

std::vector<std::wstring> fury_models_expand(const std::wstring& path, std::vector<std::string>* labels)
{
#ifdef _WIN32
    const DWORD a = GetFileAttributesW(path.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return {};
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
#else
    struct stat st;
    if (stat(fury_utf8(path).c_str(), &st) != 0) return {};
    if (!S_ISDIR(st.st_mode)) {
#endif
        if (labels) {
            const size_t s = path.find_last_of(L"\\/");
            std::wstring n = s == std::wstring::npos ? path : path.substr(s + 1);
            if (is_points2(n)) n.resize(n.size() - 8);
            labels->push_back(fury_utf8(n));
        }
        return { path };
    }
    const std::vector<FuryModelNode> nodes = fury_models_scan(path);
    std::wstring root = path;
    while (!root.empty() && (root.back() == L'\\' || root.back() == L'/')) root.pop_back();
    return files_of(root, nodes, std::vector<bool>(nodes.size(), true), labels, true);
}
