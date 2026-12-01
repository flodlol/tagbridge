// Shared by tagbridge.exe and TagbridgeShell.dll: palette, paths, and the
// state format (the same line format is used for the local state file and for
// the per-device files synced through OneDrive).
#pragma once
#ifndef UNICODE
#define UNICODE
#endif
#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <algorithm>
#include <map>
#include <string>
#include <vector>
#include "symbols.h"

namespace tb {
using std::map;
using std::vector;
using std::wstring;
typedef long long i64;

inline constexpr wchar_t kAgentClass[] = L"TagbridgeAgentWnd";
inline constexpr ULONG_PTR kCopyDataMagic = 0x54424731;
inline constexpr wchar_t kShellExtClsid[] = L"{6C1F3A52-8E1D-4B7A-9C42-3F0B7A1E5D21}";
inline constexpr wchar_t kSidebarClsid[] = L"{6C1F3A53-8E1D-4B7A-9C42-3F0B7A1E5D21}";
inline constexpr i64 kTombstoneMs = 90LL * 24 * 3600 * 1000;

// Finder label numbers: 0 none, 1 gray, 2 green, 3 purple, 4 blue, 5 yellow,
// 6 red, 7 orange. These are what macOS stores, so they are what is synced.
struct Rgb { BYTE r, g, b; };
inline Rgb FinderRgb(int c, bool dark) {
    static const Rgb light[8] = {{142, 142, 147}, {142, 142, 147}, {52, 199, 89},  {175, 82, 222},
                                 {0, 122, 255},   {255, 204, 0},   {255, 59, 48},  {255, 149, 0}};
    static const Rgb darkc[8] = {{152, 152, 157}, {152, 152, 157}, {48, 209, 88},  {191, 90, 242},
                                 {10, 132, 255},  {255, 214, 10},  {255, 69, 58},  {255, 159, 10}};
    if (c < 0 || c > 7) c = 0;
    return dark ? darkc[c] : light[c];
}
inline const wchar_t* FinderColorName(int c) {
    static const wchar_t* n[8] = {L"None", L"Gray", L"Green", L"Purple", L"Blue", L"Yellow", L"Red", L"Orange"};
    return n[(c < 0 || c > 7) ? 0 : c];
}
// Finder's menu order.
inline constexpr int kColorOrder[7] = {6, 7, 5, 2, 4, 3, 1};

inline bool DarkMode() {
    DWORD v = 1, sz = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                 L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &sz);
    return v == 0;
}

inline i64 NowMs() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u;
    u.LowPart = ft.dwLowDateTime;
    u.HighPart = ft.dwHighDateTime;
    return (i64)(u.QuadPart / 10000ULL) - 11644473600000LL;
}

inline std::string ToUtf8(const wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}
inline wstring FromUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}
inline wstring Lower(wstring s) {
    if (!s.empty())
        LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.data(), (int)s.size(), s.data(), (int)s.size(),
                      nullptr, nullptr, 0);
    return s;
}
// macOS hands out decomposed names; keys are always NFC.
inline wstring Nfc(const wstring& s) {
    if (s.empty() || IsNormalizedString(NormalizationC, s.c_str(), (int)s.size())) return s;
    int n = NormalizeString(NormalizationC, s.c_str(), (int)s.size(), nullptr, 0);
    if (n <= 0) return s;
    wstring o(n, L'\0');
    n = NormalizeString(NormalizationC, s.c_str(), (int)s.size(), o.data(), n);
    if (n <= 0) return s;
    o.resize(n);
    return o;
}
inline wstring Fold(const wstring& s) { return Lower(Nfc(s)); }
inline wstring Clean(wstring s) {
    for (auto& c : s)
        if (c == L'\t' || c == L'\r' || c == L'\n') c = L' ';
    return s;
}
inline vector<wstring> Split(const wstring& s, wchar_t d) {
    vector<wstring> out;
    size_t a = 0;
    for (;;) {
        size_t b = s.find(d, a);
        out.push_back(s.substr(a, b == wstring::npos ? wstring::npos : b - a));
        if (b == wstring::npos) break;
        a = b + 1;
    }
    return out;
}

inline bool ReadUtf8File(const wstring& path, wstring& out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    GetFileSizeEx(h, &sz);
    if (sz.QuadPart > (64 << 20)) {
        CloseHandle(h);
        return false;
    }
    std::string b((size_t)sz.QuadPart, '\0');
    DWORD rd = 0;
    BOOL ok = b.empty() || ReadFile(h, b.data(), (DWORD)b.size(), &rd, nullptr);
    CloseHandle(h);
    if (!ok || rd != b.size()) return false;
    if (b.size() >= 3 && (BYTE)b[0] == 0xEF && (BYTE)b[1] == 0xBB && (BYTE)b[2] == 0xBF) b.erase(0, 3);
    out = FromUtf8(b);
    return true;
}
inline bool WriteFileAtomic(const wstring& path, const std::string& data) {
    wstring tmp = path + L".tmp~";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = data.empty() || WriteFile(h, data.data(), (DWORD)data.size(), &wr, nullptr);
    CloseHandle(h);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

inline wstring LocalDir() {
    wchar_t b[MAX_PATH];
    ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Tagbridge", b, MAX_PATH);
    return b;
}
inline wstring StatePath() { return LocalDir() + L"\\state.tsv"; }
inline wstring TagsDir() { return LocalDir() + L"\\Tags"; }
inline wstring IconsDir() { return LocalDir() + L"\\icons"; }

// Inside the OneDrive root a key is the relative path with '/', the same on
// every device. Outside it the key is the absolute path and is never synced.
inline bool IsLocalKey(const wstring& k) {
    return k.size() >= 2 && (k[1] == L':' || (k[0] == L'\\' && k[1] == L'\\'));
}
inline wstring KeyFor(const wstring& root, wstring path) {
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/')) path.pop_back();
    if (!root.empty() && path.size() > root.size() + 1 &&
        _wcsnicmp(path.c_str(), root.c_str(), root.size()) == 0 && path[root.size()] == L'\\') {
        wstring rel = path.substr(root.size() + 1);
        std::replace(rel.begin(), rel.end(), L'\\', L'/');
        return Nfc(rel);
    }
    return path;
}
inline wstring PathFor(const wstring& root, const wstring& key) {
    if (IsLocalKey(key)) return key;
    wstring p = key;
    std::replace(p.begin(), p.end(), L'/', L'\\');
    return root + L"\\" + p;
}

struct TagDef {
    wstring name;
    int color = 0;
    i64 ts = 0;
    bool deleted = false;
};
// A file entry with no tags is a tombstone; so is a folder entry with no
// customization. Both carry the time of the change, which is what decides.
struct FileEntry {
    wstring key;
    i64 ts = 0;
    wstring fileId;
    vector<wstring> tags;
};
struct FolderEntry {
    wstring key;
    i64 ts = 0;
    wstring fileId;
    int color = 0;
    wchar_t kind = L'-';  // '-' none, 's' SF Symbol name, 'e' emoji/text, 'i' custom image (value = hash)
    wstring value;
    wstring macJson;  // raw com.apple.icon.folder from a Mac, passed through untouched
    bool Custom() const { return color != 0 || kind != L'-'; }
};

inline bool HasTag(const FileEntry& e, const wstring& name) {
    wstring f = Fold(name);
    for (auto& t : e.tags)
        if (Fold(t) == f) return true;
    return false;
}

struct State {
    wstring deviceId, deviceName, root;
    map<wstring, TagDef> tags;
    map<wstring, FileEntry> files;
    map<wstring, FolderEntry> folders;

    void Parse(const wstring& text) {
        for (auto& line : Split(text, L'\n')) {
            wstring l = line;
            if (!l.empty() && l.back() == L'\r') l.pop_back();
            auto f = Split(l, L'\t');
            const wstring& t = f[0];
            if (t == L"TB1") {
                if (f.size() > 1) deviceName = f[1];
            } else if (t == L"D" && f.size() > 1) {
                deviceId = f[1];
            } else if (t == L"R" && f.size() > 1) {
                root = f[1];
            } else if (t == L"T" && f.size() >= 5) {
                TagDef d;
                d.ts = _wtoi64(f[1].c_str());
                d.deleted = f[2] == L"1";
                d.color = _wtoi(f[3].c_str());
                d.name = Nfc(f[4]);
                if (!d.name.empty()) tags[Fold(d.name)] = d;
            } else if (t == L"P" && f.size() >= 4) {
                FileEntry e;
                e.ts = _wtoi64(f[1].c_str());
                e.fileId = f[2];
                e.key = Nfc(f[3]);
                for (size_t i = 4; i < f.size(); i++)
                    if (!f[i].empty()) e.tags.push_back(Nfc(f[i]));
                if (!e.key.empty()) files[Fold(e.key)] = e;
            } else if (t == L"C" && f.size() >= 8) {
                FolderEntry e;
                e.ts = _wtoi64(f[1].c_str());
                e.fileId = f[2];
                e.key = Nfc(f[3]);
                e.color = _wtoi(f[4].c_str());
                e.kind = f[5].empty() ? L'-' : f[5][0];
                e.value = f[6];
                e.macJson = f[7];
                if (!e.key.empty()) folders[Fold(e.key)] = e;
            }
        }
    }

    // local: the device's own state file (with file IDs and local-only keys).
    // Otherwise: the file published to OneDrive.
    wstring Serialize(bool local) const {
        wstring o = L"TB1\t" + deviceName + L"\n";
        if (local) o += L"D\t" + deviceId + L"\nR\t" + root + L"\n";
        for (auto& [k, d] : tags)
            o += L"T\t" + std::to_wstring(d.ts) + L"\t" + (d.deleted ? L"1" : L"0") + L"\t" +
                 std::to_wstring(d.color) + L"\t" + d.name + L"\n";
        for (auto& [k, e] : files) {
            if (!local && IsLocalKey(e.key)) continue;
            o += L"P\t" + std::to_wstring(e.ts) + L"\t" + (local ? e.fileId : L"") + L"\t" + e.key;
            for (auto& t : e.tags) o += L"\t" + t;
            o += L"\n";
        }
        for (auto& [k, e] : folders) {
            if (!local && IsLocalKey(e.key)) continue;
            o += L"C\t" + std::to_wstring(e.ts) + L"\t" + (local ? e.fileId : L"") + L"\t" + e.key + L"\t" +
                 std::to_wstring(e.color) + L"\t" + wstring(1, e.kind) + L"\t" + e.value + L"\t" + e.macJson + L"\n";
        }
        return o;
    }

    // Finder's defaults first, in Finder's order, then the rest by name.
    vector<const TagDef*> OrderedTags() const {
        vector<const TagDef*> v;
        for (auto& [k, d] : tags)
            if (!d.deleted) v.push_back(&d);
        auto rank = [](const TagDef* d) {
            for (int i = 0; i < 7; i++)
                if (Fold(d->name) == Fold(FinderColorName(kColorOrder[i]))) return i;
            return 100;
        };
        std::stable_sort(v.begin(), v.end(), [&](const TagDef* a, const TagDef* b) {
            int ra = rank(a), rb = rank(b);
            if (ra != rb) return ra < rb;
            return Fold(a->name) < Fold(b->name);
        });
        return v;
    }
};

// Symbols: macOS stores an SF Symbol name; Windows draws the matching
// Material Symbol (symbols.h). Unknown names from a Mac are kept, not drawn.
inline int SymbolIndex(const wstring& name) {
    auto base = [](wstring s) {
        if (s.size() > 5 && s.compare(s.size() - 5, 5, L".fill") == 0) s.resize(s.size() - 5);
        return s;
    };
    for (int i = 0; i < (int)(sizeof(kSymbols) / sizeof(kSymbols[0])); i++)
        if (base(kSymbols[i].sf) == base(name) || name == kSymbols[i].material) return i;
    return -1;
}

}  // namespace tb
