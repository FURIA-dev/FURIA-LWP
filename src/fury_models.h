// The model root (the project's models/: Fury/ the game's 19 ships, User/
// convert_model's output, any other folders) and the model set chosen from
// it. Wide paths throughout; every folder at any depth and every *.points2
// file (other files, such as the converter's .png previews, are not models).
// The set is stored as entries relative to the root, '/' between parts: a
// folder ("Fury") stands for every model under it, files added later
// included; a file keeps its extension ("User/car.points2").
#pragma once
#include <string>
#include <vector>

struct FuryModelNode {
    std::wstring rel;            // relative to the root, '/' between parts; files with .points2
    std::wstring name;           // shown: the folder's name, the file's without .points2
    bool folder = false;
    int parent = -1;             // index in the scan, -1 at the top
    std::vector<int> children;   // folders first, then files, each sorted as Explorer sorts
};

// The tree under `root`, in pre-order (a node before its children, which
// follow in their order). Empty if root is no folder. Reparse points
// (links, junctions) are not followed; at most 32 levels.
std::vector<FuryModelNode> fury_models_scan(const std::wstring& root);
// The top-level nodes of a scan, in order.
std::vector<int> fury_models_top(const std::vector<FuryModelNode>& nodes);
// The model files of `selection` under `root`: absolute paths in the scan's
// order, each once; an entry that names nothing is skipped. labels (if
// given): each file's rel without .points2 (UTF-8), for logs.
std::vector<std::wstring> fury_models_resolve(const std::wstring& root, const std::vector<std::wstring>& selection,
                                              std::vector<std::string>* labels = nullptr);
// A path given to a tool: a folder gives its models (as fury_models_resolve
// of the whole folder), a file itself. labels: base names without .points2.
std::vector<std::wstring> fury_models_expand(const std::wstring& path, std::vector<std::string>* labels = nullptr);
// The default set: the game's ships.
inline std::vector<std::wstring> fury_models_default() { return { L"Fury" }; }
// An entry as stored: '\' to '/', no leading or trailing '/'.
std::wstring fury_models_norm(const std::wstring& entry);

std::string fury_utf8(const std::wstring& w);
std::wstring fury_wide(const std::string& utf8);
