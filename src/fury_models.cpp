#include "fury_models.h"

#include <windows.h>

#include <algorithm>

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

std::wstring fury_models_norm(const std::wstring& entry)
{
    std::wstring e = entry;
    std::replace(e.begin(), e.end(), L'\\', L'/');
    while (!e.empty() && (e.back() == L'/' || e.back() == L' ')) e.pop_back();
    size_t a = 0;
    while (a < e.size() && (e[a] == L'/' || e[a] == L' ')) a++;
    return e.substr(a);
}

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

std::vector<FuryModelNode> fury_models_scan(const std::wstring& root)
{
    std::vector<FuryModelNode> out;
    const DWORD a = GetFileAttributesW(root.c_str());
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) return out;
    scan(root, L"", -1, 0, out);
    return out;
}

std::vector<int> fury_models_top(const std::vector<FuryModelNode>& nodes)
{
    std::vector<int> top;
    for (size_t i = 0; i < nodes.size(); i++) if (nodes[i].parent < 0) top.push_back((int)i);
    return top;
}

static bool same(const std::wstring& a, const std::wstring& b)
{
    return a.size() == b.size() && CompareStringOrdinal(a.c_str(), (int)a.size(), b.c_str(), (int)b.size(), TRUE) == CSTR_EQUAL;
}

static std::vector<std::wstring> files_of(const std::wstring& root, const std::vector<FuryModelNode>& nodes,
                                          const std::vector<bool>& chosen, std::vector<std::string>* labels, bool base_names)
{
    std::vector<std::wstring> files;
    std::vector<bool> on(nodes.size(), false);
    for (size_t i = 0; i < nodes.size(); i++) {   // pre-order: a parent's state is known before its children's
        on[i] = chosen[i] || (nodes[i].parent >= 0 && on[nodes[i].parent]);
        if (!on[i] || nodes[i].folder) continue;
        std::wstring p = nodes[i].rel;
        std::replace(p.begin(), p.end(), L'/', L'\\');
        files.push_back(root + L"\\" + p);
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
    const DWORD a = GetFileAttributesW(path.c_str());
    if (a == INVALID_FILE_ATTRIBUTES) return {};
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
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
