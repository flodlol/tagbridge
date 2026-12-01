// tagbridge.exe: the background agent (no window, event driven) and the
// installer (/install, /uninstall).
//
// It is the only writer of the local state. Everything it does:
//  - applies commands from the context menu (tags, folder looks);
//  - publishes this device's state to <OneDrive>\.tagbridge\<device>.tsv and
//    merges the other devices' files (newest change per item wins);
//  - follows tagged items that are moved, renamed or deleted (NTFS file IDs,
//    which OneDrive placeholders keep, read without hydrating anything);
//  - keeps the sidebar "Tags" folders (one shortcut per tagged item);
//  - applies folder looks with desktop.ini (contents and names untouched).
#include "common.h"
#include "ui.h"
#include <aclapi.h>
#include <sddl.h>
#include <shellapi.h>
#include <set>
#include <winhttp.h>
using namespace tb;

static State g;
static wstring g_syncDir;
static HWND g_wnd;
static std::string g_lastExport;
static map<wstring, FILETIME> g_seenRemote;
static vector<wstring> g_queue;

// What the Tags folders were last built with, to tell the user's own changes
// (a deleted shortcut = untag, a deleted tag folder = delete the tag) from ours.
struct TagFolder {
    wstring tag;
    map<wstring, wstring> links;  // lowered .lnk name -> item key
    map<wstring, wstring> names;  // lowered .lnk name -> name as shown
};
static map<wstring, TagFolder> g_built;

enum { T_IMPORT = 1, T_TAGSDIR, T_SCAN, T_ROOTCHANGE, T_REPAINT, T_UPDATE };

#ifndef TB_VERSION
#define TB_VERSION "0.0.0-dev"
#endif
#define TB_WIDEN2(x) L##x
#define TB_WIDEN(x) TB_WIDEN2(x)
#define TB_VERSION_W TB_WIDEN(TB_VERSION)
static wstring InstallDir();
static void DeleteLeftovers();

// ---------------------------------------------------------------------------
// Tag dots in Explorer's file list: TagbridgeHook.dll is loaded into each
// Explorer window's process (on this Windows build every window has its own).
// New windows are noticed through an out-of-context WinEvent, so nothing polls.
// ---------------------------------------------------------------------------

static void LoadHookInto(DWORD pid) {
    wchar_t dll[MAX_PATH];
    GetModuleFileNameW(nullptr, dll, MAX_PATH);
    PathRemoveFileSpecW(dll);
    PathAppendW(dll, L"TagbridgeHook.dll");
    if (GetFileAttributesW(dll) == INVALID_FILE_ATTRIBUTES) return;
    HANDLE p = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_QUERY_INFORMATION,
                           FALSE, pid);
    if (!p) return;
    size_t bytes = (wcslen(dll) + 1) * sizeof(wchar_t);
    void* mem = VirtualAllocEx(p, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (mem && WriteProcessMemory(p, mem, dll, bytes, nullptr)) {
        // A second load of an already loaded DLL only bumps its count.
        auto load = (LPTHREAD_START_ROUTINE)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW");
        if (HANDLE t = CreateRemoteThread(p, nullptr, 0, load, mem, 0, nullptr)) {
            WaitForSingleObject(t, 3000);
            CloseHandle(t);
        }
    }
    if (mem) VirtualFreeEx(p, mem, 0, MEM_RELEASE);
    CloseHandle(p);
}

static BOOL CALLBACK ForExplorerWindow(HWND w, LPARAM action) {
    wchar_t cls[32];
    if (!GetClassNameW(w, cls, 32) || wcscmp(cls, L"CabinetWClass")) return TRUE;
    if (action == 0) {
        DWORD pid;
        GetWindowThreadProcessId(w, &pid);
        LoadHookInto(pid);
    } else {
        RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE);
    }
    return TRUE;
}

static void CALLBACK OnWindowShown(HWINEVENTHOOK, DWORD, HWND w, LONG obj, LONG child, DWORD, DWORD) {
    if (obj == OBJID_WINDOW && child == CHILDID_SELF) ForExplorerWindow(w, 0);
}
#define WM_RUNQUEUE (WM_APP + 1)

// ---------------------------------------------------------------------------
// Paths and identity
// ---------------------------------------------------------------------------

static bool IsDir(const wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static wstring DetectOneDrive() {
    wchar_t b[MAX_PATH];
    for (const wchar_t* v : {L"OneDrive", L"OneDriveConsumer", L"OneDriveCommercial"})
        if (GetEnvironmentVariableW(v, b, MAX_PATH) && IsDir(b)) return b;
    HKEY k;
    wstring found;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\OneDrive\\Accounts", 0, KEY_READ, &k) == 0) {
        wchar_t name[256];
        for (DWORD i = 0; found.empty(); i++) {
            DWORD n = 256;
            if (RegEnumKeyExW(k, i, name, &n, nullptr, nullptr, nullptr, nullptr)) break;
            DWORD sz = sizeof(b);
            if (!RegGetValueW(k, name, L"UserFolder", RRF_RT_REG_SZ, nullptr, b, &sz) && IsDir(b)) found = b;
        }
        RegCloseKey(k);
    }
    return found;
}

static wstring HexBytes(const BYTE* b, size_t n) {
    static const wchar_t* d = L"0123456789ABCDEF";
    wstring s;
    for (size_t i = 0; i < n; i++) s += d[b[i] >> 4], s += d[b[i] & 15];
    return s;
}

static wstring VolumeOf(const wstring& path) {
    wchar_t mount[MAX_PATH], vol[64];
    if (!GetVolumePathNameW(path.c_str(), mount, MAX_PATH) || !GetVolumeNameForVolumeMountPointW(mount, vol, 64))
        return L"";
    wstring v = vol;
    if (!v.empty() && v.back() == L'\\') v.pop_back();
    return v;
}

// FILE_READ_ATTRIBUTES only: never hydrates a OneDrive placeholder.
static wstring FileIdOf(const wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L"";
    FILE_ID_INFO info;
    wstring id;
    if (GetFileInformationByHandleEx(h, FileIdInfo, &info, sizeof(info)))
        id = HexBytes(info.FileId.Identifier, sizeof(info.FileId.Identifier));
    CloseHandle(h);
    return id;
}

enum class Where { Here, Moved, Gone, Unknown };

// Where an item is now: at its path, somewhere else (same file ID), gone (the
// system says so explicitly), or unknown (anything else: then nothing changes).
static Where Locate(const wstring& path, const wstring& fileId, wstring& now) {
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return Where::Here;
    DWORD err = GetLastError();
    if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PATH_NOT_FOUND) return Where::Unknown;
    if (fileId.size() != 32) return Where::Unknown;  // never seen here: may not have arrived yet
    wstring vol = VolumeOf(path);
    if (vol.empty()) return Where::Unknown;
    HANDLE v = CreateFileW(vol.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (v == INVALID_HANDLE_VALUE) return Where::Unknown;
    FILE_ID_DESCRIPTOR desc = {sizeof(desc)};
    desc.Type = ExtendedFileIdType;
    for (int i = 0; i < 16; i++)
        desc.ExtendedFileId.Identifier[i] = (BYTE)wcstoul(fileId.substr(i * 2, 2).c_str(), nullptr, 16);
    HANDLE h = OpenFileById(v, &desc, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT);
    err = GetLastError();
    CloseHandle(v);
    if (h == INVALID_HANDLE_VALUE)
        return (err == ERROR_INVALID_PARAMETER || err == ERROR_FILE_NOT_FOUND) ? Where::Gone : Where::Unknown;
    wchar_t buf[4096];
    DWORD n = GetFinalPathNameByHandleW(h, buf, 4096, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    CloseHandle(h);
    if (!n || n >= 4096) return Where::Unknown;
    now = buf;
    if (now.rfind(L"\\\\?\\UNC\\", 0) == 0) now = L"\\\\" + now.substr(8);
    else if (now.rfind(L"\\\\?\\", 0) == 0) now = now.substr(4);
    // In the Recycle Bin: keep everything as it was, restoring brings it back.
    if (StrStrIW(now.c_str(), L"\\$Recycle.Bin\\")) return Where::Unknown;
    return Where::Moved;
}

// ---------------------------------------------------------------------------
// Persistence and sync
// ---------------------------------------------------------------------------

static void SaveState() {
    CreateDirectoryW(LocalDir().c_str(), nullptr);
    WriteFileAtomic(StatePath(), ToUtf8(g.Serialize(true)));
}

static void Export() {
    if (g.root.empty()) return;
    CreateDirectoryW(g_syncDir.c_str(), nullptr);
    SetFileAttributesW(g_syncDir.c_str(), FILE_ATTRIBUTE_HIDDEN);
    std::string data = ToUtf8(g.Serialize(false));
    if (data == g_lastExport) return;  // nothing new: OneDrive uploads nothing
    if (WriteFileAtomic(g_syncDir + L"\\" + g.deviceId + L".tsv", data)) g_lastExport = data;
}

static void Prune() {
    i64 cut = NowMs() - kTombstoneMs;
    for (auto it = g.files.begin(); it != g.files.end();)
        it = (it->second.tags.empty() && it->second.ts < cut) ? g.files.erase(it) : std::next(it);
    for (auto it = g.folders.begin(); it != g.folders.end();)
        it = (!it->second.Custom() && it->second.ts < cut) ? g.folders.erase(it) : std::next(it);
}

static wstring Fnv(const std::string& s) {
    unsigned long long h = 1469598103934665603ULL;
    for (unsigned char c : s) h = (h ^ c) * 1099511628211ULL;
    wchar_t b[17];
    swprintf_s(b, L"%016llx", h);
    return b;
}

// ---------------------------------------------------------------------------
// Folder looks (desktop.ini)
// ---------------------------------------------------------------------------

static wstring FolderIconName(const FolderEntry& f) {
    return L"f-" + Fnv(ToUtf8(L"v2|" + std::to_wstring(f.color) + L"|" + f.kind + L"|" + f.value)) + L".ico";
}

static wstring IniValue(const wstring& ini) {
    wchar_t b[1024] = {};
    GetPrivateProfileStringW(L".ShellClassInfo", L"IconResource", L"", b, 1024, ini.c_str());
    return b;
}

// The desktop.ini line is identical on every Windows device (an environment
// variable, a name derived from the look), so OneDrive never sees a conflict.
static void ApplyFolder(const FolderEntry& f) {
    wstring path = PathFor(g.root, f.key);
    if (!IsDir(path)) return;
    wstring ini = path + L"\\desktop.ini";
    wstring cur = IniValue(ini);
    if (f.Custom()) {
        wstring name = FolderIconName(f), ico = IconsDir() + L"\\" + name;
        if (GetFileAttributesW(ico.c_str()) == INVALID_FILE_ATTRIBUTES) {
            wstring png = f.kind == L'i' ? g_syncDir + L"\\icons\\" + f.value + L".png" : L"";
            if (!BuildFolderIcon(f.color, f.kind, f.value, png, ico)) return;
        }
        wstring want = L"%LOCALAPPDATA%\\Tagbridge\\icons\\" + name + L",0";
        if (_wcsicmp(cur.c_str(), want.c_str()) == 0) return;
        // The shell's own API: it writes desktop.ini and tells every Explorer
        // window. A plain file write plus SHChangeNotify did not (measured
        // 2026-12-01: the old icon was still shown after 12 seconds).
        wstring file = L"%LOCALAPPDATA%\\Tagbridge\\icons\\" + name;
        SHFOLDERCUSTOMSETTINGS fcs = {sizeof(fcs)};
        fcs.dwMask = FCSM_ICONFILE;
        fcs.pszIconFile = file.data();
        fcs.iIconIndex = 0;
        SHGetSetFolderCustomSettings(&fcs, path.c_str(), FCS_FORCEWRITE);
        SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    } else {
        if (!StrStrIW(cur.c_str(), L"\\Tagbridge\\icons\\")) return;
        SHFOLDERCUSTOMSETTINGS fcs = {sizeof(fcs)};
        fcs.dwMask = FCSM_ICONFILE;
        SHGetSetFolderCustomSettings(&fcs, path.c_str(), FCS_FORCEWRITE);
        SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_NORMAL);
        WritePrivateProfileStringW(L".ShellClassInfo", L"IconResource", nullptr, ini.c_str());
        wstring text;
        ReadUtf8File(ini, text);
        bool empty = true;
        for (auto& l : Split(text, L'\n')) {
            wstring t = l;
            t.erase(std::remove_if(t.begin(), t.end(), iswspace), t.end());
            if (!t.empty() && _wcsicmp(t.c_str(), L"[.ShellClassInfo]") != 0) empty = false;
        }
        if (empty) DeleteFileW(ini.c_str());
        else SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    }
    SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, path.c_str(), nullptr);
}

// ---------------------------------------------------------------------------
// Sidebar tag folders
// ---------------------------------------------------------------------------

static wstring UserSid() {
    static wstring sid;
    if (!sid.empty()) return sid;
    HANDLE tok;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
        BYTE buf[256];
        DWORD n;
        if (GetTokenInformation(tok, TokenUser, buf, sizeof(buf), &n)) {
            LPWSTR s;
            if (ConvertSidToStringSidW(((TOKEN_USER*)buf)->User.Sid, &s)) {
                sid = s;
                LocalFree(s);
            }
        }
        CloseHandle(tok);
    }
    return sid;
}

// Locked tag folders refuse new files: dragging a file onto a tag in the
// sidebar would otherwise MOVE it out of OneDrive. Deleting stays allowed.
static void Lock(const wstring& dir, bool lock) {
    wstring sddl = lock ? L"D:(D;;0x6;;;" + UserSid() + L")" : L"D:";
    PSECURITY_DESCRIPTOR sd;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) return;
    BOOL present, def;
    PACL dacl = nullptr;
    GetSecurityDescriptorDacl(sd, &present, &dacl, &def);
    SetNamedSecurityInfoW((LPWSTR)dir.c_str(), SE_FILE_OBJECT,
                          DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl,
                          nullptr);
    LocalFree(sd);
}

static wstring SafeName(wstring s) {
    for (auto& c : s)
        if (wcschr(L"<>:\"/\\|?*", c) || c < 32) c = L'_';
    while (!s.empty() && (s.back() == L'.' || s.back() == L' ')) s.pop_back();
    static const wchar_t* reserved[] = {L"CON", L"PRN", L"AUX", L"NUL", L"COM1", L"COM2", L"COM3", L"LPT1", L"LPT2"};
    for (auto r : reserved)
        if (_wcsicmp(s.c_str(), r) == 0) s += L"_";
    return s.empty() ? L"_" : s;
}

static void WriteShortcut(const wstring& lnk, const wstring& target) {
    IShellLinkW* l;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&l)))) return;
    // From an ID list built without touching the target: no hydration, works offline.
    PIDLIST_ABSOLUTE pidl = nullptr;
    if (SUCCEEDED(SHParseDisplayName(target.c_str(), nullptr, &pidl, 0, nullptr))) {
        l->SetIDList(pidl);
        CoTaskMemFree(pidl);
    } else {
        l->SetPath(target.c_str());
    }
    IPersistFile* pf;
    if (SUCCEEDED(l->QueryInterface(IID_PPV_ARGS(&pf)))) {
        pf->Save(lnk.c_str(), TRUE);
        pf->Release();
    }
    l->Release();
}

static wstring TagIcon(int color, bool all) {
    wstring p = IconsDir() + (all ? L"\\tags.ico" : L"\\tag-" + std::to_wstring(color) + L".ico");
    if (GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) BuildTagIcon(color, all, p);
    return p;
}

// Icons the context menus show: a dot per tag color and a folder per folder
// color, each also in a selected ("-on") version.
static void EnsureMenuIcons() {
    auto missing = [](const wstring& p) { return GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES; };
    CreateDirectoryW(IconsDir().c_str(), nullptr);
    TagIcon(0, true);
    for (int c = 0; c <= 7; c++) {
        wstring n = std::to_wstring(c);
        TagIcon(c, false);
        if (missing(IconsDir() + L"\\tag-" + n + L"-on.ico")) BuildTagIcon(c, false, IconsDir() + L"\\tag-" + n + L"-on.ico", true);
        if (missing(IconsDir() + L"\\folder-" + n + L".ico")) BuildFolderIcon(c, L'-', L"", L"", IconsDir() + L"\\folder-" + n + L".ico");
        if (missing(IconsDir() + L"\\folder-" + n + L"-on.ico"))
            BuildFolderIcon(c, L's', L"checkmark.circle.fill", L"", IconsDir() + L"\\folder-" + n + L"-on.ico");
    }
}

static void SetFolderIcon(const wstring& dir, const wstring& ico) {
    wstring ini = dir + L"\\desktop.ini";
    if (_wcsicmp(IniValue(ini).c_str(), (ico + L",0").c_str()) == 0) return;
    SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_NORMAL);
    WritePrivateProfileStringW(L".ShellClassInfo", L"IconResource", (ico + L",0").c_str(), ini.c_str());
    SetFileAttributesW(ini.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM);
    PathMakeSystemFolderW(dir.c_str());
}

static void RebuildTagFolders() {
    wstring root = TagsDir();
    CreateDirectoryW(LocalDir().c_str(), nullptr);
    CreateDirectoryW(root.c_str(), nullptr);
    Lock(root, false);
    SetFolderIcon(root, TagIcon(0, true));

    map<wstring, TagFolder> want;
    map<wstring, wstring> dirName;
    for (const TagDef* d : g.OrderedTags()) {
        wstring n = SafeName(d->name);
        want[Lower(n)].tag = d->name;
        dirName[Lower(n)] = n;
    }
    // Remove folders of tags that no longer exist (only shortcuts and desktop.ini inside).
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wstring n = fd.cFileName;
            if (n == L"." || n == L".." || !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            if (want.count(Lower(n))) continue;
            wstring dir = root + L"\\" + n;
            Lock(dir, false);
            WIN32_FIND_DATAW f2;
            HANDLE h2 = FindFirstFileW((dir + L"\\*").c_str(), &f2);
            if (h2 != INVALID_HANDLE_VALUE) {
                do {
                    wstring c = f2.cFileName;
                    if (!_wcsicmp(PathFindExtensionW(c.c_str()), L".lnk") || !_wcsicmp(c.c_str(), L"desktop.ini")) {
                        SetFileAttributesW((dir + L"\\" + c).c_str(), FILE_ATTRIBUTE_NORMAL);
                        DeleteFileW((dir + L"\\" + c).c_str());
                    }
                } while (FindNextFileW(h2, &f2));
                FindClose(h2);
            }
            SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
            RemoveDirectoryW(dir.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }

    for (auto& [low, tf] : want) {
        wstring dir = root + L"\\" + dirName[low];
        CreateDirectoryW(dir.c_str(), nullptr);
        Lock(dir, false);
        SetFolderIcon(dir, TagIcon(g.tags[Fold(tf.tag)].color, false));
        // Desired shortcuts.
        std::set<wstring> used;
        for (auto& [k, e] : g.files) {
            if (!HasTag(e, tf.tag)) continue;
            wstring target = PathFor(g.root, e.key);
            wstring base = PathFindFileNameW(target.c_str());
            wstring name = base + L".lnk";
            for (int i = 2; used.count(Lower(name)); i++) name = base + L" (" + std::to_wstring(i) + L").lnk";
            used.insert(Lower(name));
            tf.links[Lower(name)] = e.key;
            tf.names[Lower(name)] = name;
        }
        auto old = g_built.find(low);
        // Delete shortcuts that are no longer wanted or point elsewhere now.
        HANDLE h2 = FindFirstFileW((dir + L"\\*.lnk").c_str(), &fd);
        std::set<wstring> present;
        if (h2 != INVALID_HANDLE_VALUE) {
            do {
                wstring n = Lower(fd.cFileName);
                auto it = tf.links.find(n);
                bool stale = it == tf.links.end() || old == g_built.end() || !old->second.links.count(n) ||
                             old->second.links[n] != it->second;
                if (stale) {
                    DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
                } else {
                    present.insert(n);
                }
            } while (FindNextFileW(h2, &fd));
            FindClose(h2);
        }
        for (auto& [n, key] : tf.links)
            if (!present.count(n)) WriteShortcut(dir + L"\\" + tf.names[n], PathFor(g.root, key));
        Lock(dir, true);
    }
    Lock(root, true);
    g_built = std::move(want);
    SHChangeNotify(SHCNE_UPDATEDIR, SHCNF_PATHW | SHCNF_FLUSHNOWAIT, root.c_str(), nullptr);
}

// ---------------------------------------------------------------------------
// Changes
// ---------------------------------------------------------------------------

static FileEntry& FileFor(const wstring& path) {
    wstring key = KeyFor(g.root, path);
    FileEntry& e = g.files[Fold(key)];
    if (e.key.empty()) e.key = key;
    if (e.fileId.empty()) e.fileId = FileIdOf(path);
    return e;
}
static FolderEntry& FolderFor(const wstring& path) {
    wstring key = KeyFor(g.root, path);
    FolderEntry& e = g.folders[Fold(key)];
    if (e.key.empty()) e.key = key;
    if (e.fileId.empty()) e.fileId = FileIdOf(path);
    return e;
}

static void SetTag(FileEntry& e, const wstring& tag, bool on, i64 ts) {
    bool has = HasTag(e, tag);
    if (on == has) return;
    if (on) e.tags.push_back(tag);
    else e.tags.erase(std::remove_if(e.tags.begin(), e.tags.end(), [&](const wstring& t) { return Fold(t) == Fold(tag); }),
                      e.tags.end());
    e.ts = ts;
}

static void EnsureTagDef(const wstring& name, i64 ts) {
    TagDef& d = g.tags[Fold(name)];
    if (d.name.empty()) {
        d.name = name;
        d.ts = ts;
    } else if (d.deleted && ts > d.ts) {
        d.deleted = false;
        d.ts = ts;
    }
}

static void Commit(bool tagsChanged) {
    Prune();
    SaveState();
    Export();
    if (tagsChanged) {
        RebuildTagFolders();
        // Open Explorer windows redraw their dots once the hook has seen the new state.
        SetTimer(g_wnd, T_REPAINT, 700, nullptr);
    }
}

// Follows moved/renamed/deleted items. Cheap: one attribute read per entry.
static bool Scan() {
    bool changed = false;
    i64 now = NowMs();
    vector<std::pair<wstring, wstring>> fileMoves, folderMoves;  // old fold key -> new path
    for (auto& [k, e] : g.files) {
        if (e.tags.empty()) continue;
        wstring path = PathFor(g.root, e.key), moved;
        switch (Locate(path, e.fileId, moved)) {
            case Where::Here:
                if (e.fileId.empty()) e.fileId = FileIdOf(path), changed = true;
                break;
            case Where::Moved: fileMoves.push_back({k, moved}); break;
            case Where::Gone:
                e.tags.clear(), e.fileId.clear(), e.ts = now, changed = true;
                break;
            case Where::Unknown: break;
        }
    }
    for (auto& [k, e] : g.folders) {
        if (!e.Custom()) continue;
        wstring path = PathFor(g.root, e.key), moved;
        switch (Locate(path, e.fileId, moved)) {
            case Where::Here:
                if (e.fileId.empty()) e.fileId = FileIdOf(path), changed = true;
                // OneDrive drops a desktop.ini written into a folder it is still
                // uploading (seen 2026-12-01), so check again: one small read.
                ApplyFolder(e);
                break;
            case Where::Moved: folderMoves.push_back({k, moved}); break;
            case Where::Gone:
                e.color = 0, e.kind = L'-', e.value.clear(), e.macJson.clear(), e.fileId.clear(), e.ts = now;
                changed = true;
                break;
            case Where::Unknown: break;
        }
    }
    for (auto& [k, to] : fileMoves) {
        FileEntry old = g.files[k];
        wstring nk = KeyFor(g.root, to);
        FileEntry& n = g.files[Fold(nk)];
        n.key = nk, n.fileId = old.fileId, n.tags = old.tags, n.ts = now;
        if (Fold(nk) != k) g.files[k].tags.clear(), g.files[k].fileId.clear(), g.files[k].ts = now;
        changed = true;
    }
    for (auto& [k, to] : folderMoves) {
        FolderEntry old = g.folders[k];
        wstring nk = KeyFor(g.root, to);
        FolderEntry n = old;
        n.key = nk, n.ts = now;
        if (Fold(nk) != k) {
            FolderEntry& o = g.folders[k];
            o.color = 0, o.kind = L'-', o.value.clear(), o.macJson.clear(), o.fileId.clear(), o.ts = now;
        }
        g.folders[Fold(nk)] = n;
        changed = true;
    }
    return changed;
}

// Merges every other device's file: per item, the newest change wins.
static bool Import(bool& tagsChanged) {
    if (g_syncDir.empty()) return false;
    bool changed = false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((g_syncDir + L"\\*.tsv").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    vector<wstring> names;
    do {
        wstring n = fd.cFileName;
        if (_wcsicmp(n.c_str(), (g.deviceId + L".tsv").c_str()) == 0) continue;
        auto it = g_seenRemote.find(n);
        if (it != g_seenRemote.end() && CompareFileTime(&it->second, &fd.ftLastWriteTime) == 0) continue;
        g_seenRemote[n] = fd.ftLastWriteTime;
        names.push_back(n);
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    for (auto& n : names) {
        wstring text;
        if (!ReadUtf8File(g_syncDir + L"\\" + n, text)) {
            g_seenRemote.erase(n);  // retry next time (e.g. still downloading)
            continue;
        }
        State r;
        r.Parse(text);
        for (auto& [k, d] : r.tags) {
            auto it = g.tags.find(k);
            if (it == g.tags.end() || d.ts > it->second.ts) g.tags[k] = d, changed = tagsChanged = true;
        }
        for (auto& [k, e] : r.files) {
            if (IsLocalKey(e.key)) continue;
            auto it = g.files.find(k);
            if (it != g.files.end() && e.ts <= it->second.ts) continue;
            FileEntry ne = e;
            wstring path = PathFor(g.root, e.key);
            ne.fileId = FileIdOf(path);
            g.files[k] = ne;
            for (auto& t : ne.tags) EnsureTagDef(t, ne.ts);
            changed = tagsChanged = true;
        }
        for (auto& [k, e] : r.folders) {
            if (IsLocalKey(e.key)) continue;
            auto it = g.folders.find(k);
            if (it != g.folders.end() && e.ts <= it->second.ts) continue;
            FolderEntry ne = e;
            ne.fileId = FileIdOf(PathFor(g.root, e.key));
            g.folders[k] = ne;
            ApplyFolder(ne);
            changed = true;
        }
    }
    return changed;
}

// What the user did in the sidebar's Tags folders since we built them.
static void OnTagsDirChanged() {
    wstring root = TagsDir();
    if (!IsDir(root)) {
        RebuildTagFolders();
        return;
    }
    bool changed = false;
    i64 now = NowMs();
    for (auto& [low, tf] : g_built) {
        wstring dir;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((root + L"\\" + low).c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) {
            // Tag folder deleted: delete the tag, like "Delete Tag" in Finder.
            TagDef& d = g.tags[Fold(tf.tag)];
            d.deleted = true, d.ts = now;
            for (auto& [k, e] : g.files) SetTag(e, tf.tag, false, now);
            changed = true;
            continue;
        }
        FindClose(h);
        dir = root + L"\\" + fd.cFileName;
        for (auto& [lnk, key] : tf.links) {
            if (GetFileAttributesW((dir + L"\\" + lnk).c_str()) != INVALID_FILE_ATTRIBUTES) continue;
            auto it = g.files.find(Fold(key));
            if (it != g.files.end()) SetTag(it->second, tf.tag, false, now), changed = true;
        }
    }
    if (changed) Commit(true);
}

static void Startup();

static void RunCommand(const wstring& msg) {
    auto lines = Split(msg, L'\n');
    auto args = Split(lines[0], L'\t');
    vector<wstring> paths(lines.begin() + 1, lines.end());
    const wstring& cmd = args[0];
    i64 now = NowMs();
    bool tags = false;

    if (cmd == L"tag" && args.size() >= 3) {
        bool on = args[2] == L"1";
        EnsureTagDef(args[1], now);
        for (auto& p : paths) SetTag(FileFor(p), g.tags[Fold(args[1])].name, on, now);
        tags = true;
    } else if (cmd == L"newtag") {
        wstring name;
        int color = 0;
        if (!ShowNewTagDialog(name, color)) return;
        TagDef& d = g.tags[Fold(name)];
        if (d.name.empty() || d.deleted) d.name = name;
        d.color = color, d.deleted = false, d.ts = NowMs();
        for (auto& p : paths) SetTag(FileFor(p), d.name, true, d.ts);
        tags = true;
    } else if (cmd == L"showtags") {
        ShellExecuteW(nullptr, L"open", (L"shell:::" + wstring(kSidebarClsid)).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
    } else if (cmd == L"fcolor" || cmd == L"fsymbol" || cmd == L"ficon" || cmd == L"freset") {
        if (paths.empty()) return;
        wchar_t kind = L'-';
        wstring value;
        if (cmd == L"fsymbol") {
            FolderEntry& first = FolderFor(paths[0]);
            kind = first.kind == L'i' ? L'-' : first.kind;
            value = first.kind == L'i' ? L"" : first.value;
            if (!ShowSymbolDialog(kind, value)) return;
        } else if (cmd == L"ficon") {
            wstring file;
            std::string png;
            if (!PickImageFile(file) || !ImageToPng256(file, png)) return;
            value = Fnv(png);
            CreateDirectoryW((g_syncDir + L"\\icons").c_str(), nullptr);
            WriteFileAtomic(g_syncDir + L"\\icons\\" + value + L".png", png);
            kind = L'i';
        }
        now = NowMs();
        for (auto& p : paths) {
            if (!IsDir(p)) continue;
            FolderEntry& f = FolderFor(p);
            if (cmd == L"fcolor") f.color = _wtoi(args.size() > 1 ? args[1].c_str() : L"0");
            else if (cmd == L"freset") f.color = 0, f.kind = L'-', f.value.clear();
            else f.kind = kind, f.value = value;
            f.macJson.clear();
            f.ts = now;
            ApplyFolder(f);
        }
    }
    Commit(tags);
}

// ---------------------------------------------------------------------------
// Directory watches (completion routines on the one and only thread)
// ---------------------------------------------------------------------------

struct Watch {
    OVERLAPPED ov = {};
    HANDLE dir = INVALID_HANDLE_VALUE;
    UINT timer = 0;
    DWORD delay = 0;
    BOOL subtree = FALSE;
    alignas(DWORD) BYTE buf[2048];
};
static Watch g_wSync, g_wTags;

static void Arm(Watch* w);
static void CALLBACK Done(DWORD err, DWORD, LPOVERLAPPED ov) {
    Watch* w = CONTAINING_RECORD(ov, Watch, ov);
    if (err == ERROR_OPERATION_ABORTED) return;
    SetTimer(g_wnd, w->timer, w->delay, nullptr);
    if (err == 0) Arm(w);
    else {
        CloseHandle(w->dir);
        w->dir = INVALID_HANDLE_VALUE;
    }
}
static void Arm(Watch* w) {
    if (w->dir == INVALID_HANDLE_VALUE) return;
    if (!ReadDirectoryChangesW(w->dir, w->buf, sizeof(w->buf), w->subtree,
                               FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE,
                               nullptr, &w->ov, Done)) {
        CloseHandle(w->dir);
        w->dir = INVALID_HANDLE_VALUE;
    }
}
static void StartWatch(Watch& w, const wstring& path, UINT timer, DWORD delay, BOOL subtree) {
    if (w.dir != INVALID_HANDLE_VALUE) return;
    w.timer = timer, w.delay = delay, w.subtree = subtree;
    w.dir = CreateFileW(path.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    Arm(&w);
}

static void Startup() {
    wstring text;
    if (ReadUtf8File(StatePath(), text)) g.Parse(text);
    if (g.deviceId.empty()) {
        GUID id;
        CoCreateGuid(&id);
        wchar_t b[64];
        StringFromGUID2(id, b, 64);
        g.deviceId = wstring(b).substr(1, 36);
    }
    wchar_t comp[MAX_COMPUTERNAME_LENGTH + 1];
    DWORD n = MAX_COMPUTERNAME_LENGTH + 1;
    GetComputerNameW(comp, &n);
    g.deviceName = wstring(L"Windows ") + comp;
    g.root = DetectOneDrive();
    g_syncDir = g.root.empty() ? L"" : g.root + L"\\.tagbridge";
    if (g.tags.empty())
        for (int c : kColorOrder) g.tags[Fold(FinderColorName(c))] = {FinderColorName(c), c, 1, false};
    wstring own;
    if (!g_syncDir.empty() && ReadUtf8File(g_syncDir + L"\\" + g.deviceId + L".tsv", own)) g_lastExport = ToUtf8(own);

    bool tagsChanged = true;
    Import(tagsChanged);
    EnsureMenuIcons();
    Scan();
    for (auto& [k, f] : g.folders)
        if (f.Custom()) ApplyFolder(f);
    Commit(true);
    if (!g_syncDir.empty()) StartWatch(g_wSync, g_syncDir, T_IMPORT, 2000, FALSE);
    StartWatch(g_wTags, TagsDir(), T_TAGSDIR, 700, TRUE);
    SetTimer(g_wnd, T_SCAN, 60 * 1000, nullptr);
    EnumWindows(ForExplorerWindow, 0);
    DeleteLeftovers();
    SetTimer(g_wnd, T_UPDATE, 2 * 60 * 1000, nullptr);  // first check two minutes after sign-in
    SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, nullptr, OnWindowShown, 0, 0,
                    WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

// ---------------------------------------------------------------------------
// Updates: once a day, the latest GitHub release. A newer TagbridgeSetup.exe
// is downloaded and run with /install /quiet, which replaces this agent.
// ---------------------------------------------------------------------------

#define WM_RUNUPDATE (WM_APP + 2)
static const wchar_t kReleaseApi[] = L"https://api.github.com/repos/flodlol/tagbridge/releases/latest";

static bool HttpGet(const wstring& url, std::string& out) {
    URL_COMPONENTS uc = {sizeof(uc)};
    wchar_t host[256], path[2048];
    uc.lpszHostName = host, uc.dwHostNameLength = 256, uc.lpszUrlPath = path, uc.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) return false;
    bool ok = false;
    HINTERNET s = WinHttpOpen(L"Tagbridge-updater", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
    HINTERNET c = s ? WinHttpConnect(s, host, uc.nPort, 0) : nullptr;
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE) : nullptr;
    if (r && WinHttpSendRequest(r, L"Accept: application/vnd.github+json\r\n", (DWORD)-1, nullptr, 0, 0, 0) &&
        WinHttpReceiveResponse(r, nullptr)) {
        DWORD status = 0, len = sizeof(status);
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &len, nullptr);
        if (status == 200) {
            char buf[16384];
            DWORD n;
            while (WinHttpReadData(r, buf, sizeof(buf), &n) && n) out.append(buf, n);
            ok = !out.empty();
        }
    }
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    if (s) WinHttpCloseHandle(s);
    return ok;
}

// The string value of the first `"key": "..."` at or after `from`.
static std::string JsonString(const std::string& j, const char* key, size_t from = 0, size_t* at = nullptr) {
    size_t k = j.find(std::string("\"") + key + "\"", from);
    if (k == std::string::npos) return "";
    size_t q1 = j.find('"', j.find(':', k) + 1), q2 = q1 == std::string::npos ? q1 : j.find('"', q1 + 1);
    if (q2 == std::string::npos) return "";
    if (at) *at = q2;
    return j.substr(q1 + 1, q2 - q1 - 1);
}

static bool Newer(const std::string& a, const std::string& b) {
    int x[3] = {}, y[3] = {};
    sscanf_s(a.c_str(), "%d.%d.%d", &x[0], &x[1], &x[2]);
    sscanf_s(b.c_str(), "%d.%d.%d", &y[0], &y[1], &y[2]);
    for (int i = 0; i < 3; i++)
        if (x[i] != y[i]) return x[i] > y[i];
    return false;
}

// One line per check in %LOCALAPPDATA%\Tagbridge\update.log (kept small).
static void UpdateLog(const std::string& line) {
    wstring p = LocalDir() + L"\\update.log";
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a) && a.nFileSizeLow > 64 * 1024) DeleteFileW(p.c_str());
    HANDLE h = CreateFileW(p.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char stamp[32];
    sprintf_s(stamp, "%04d-%02d-%02d %02d:%02d ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
    std::string s = stamp + line + "\r\n";
    DWORD w;
    WriteFile(h, s.data(), (DWORD)s.size(), &w, nullptr);
    CloseHandle(h);
}

static DWORD WINAPI CheckForUpdate(LPVOID) {
    std::string json;
    if (!HttpGet(kReleaseApi, json)) {
        UpdateLog("check failed: no answer from GitHub (" + std::to_string(GetLastError()) + ")");
        return 0;
    }
    std::string tag = JsonString(json, "tag_name");
    if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
    if (tag.empty() || !Newer(tag, TB_VERSION)) {
        UpdateLog("up to date (" TB_VERSION ", latest " + tag + ")");
        return 0;
    }
    std::string url;
    for (size_t at = 0;;) {
        std::string u = JsonString(json, "browser_download_url", at, &at);
        if (u.empty()) break;
        if (u.size() > 18 && u.compare(u.size() - 18, 18, "TagbridgeSetup.exe") == 0) url = u;
    }
    std::string exe;
    if (url.empty() || !HttpGet(FromUtf8(url), exe) || exe.size() < 100000 || exe.compare(0, 2, "MZ") != 0) {
        UpdateLog("download of " + tag + " failed");
        return 0;
    }
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    auto* path = new wstring(wstring(tmp) + L"TagbridgeSetup-" + FromUtf8(tag) + L".exe");
    if (!WriteFileAtomic(*path, exe) || !PostMessageW(g_wnd, WM_RUNUPDATE, 0, (LPARAM)path)) {
        UpdateLog("could not start the " + tag + " installer");
        delete path;
        return 0;
    }
    UpdateLog("updating " TB_VERSION " -> " + tag);
    return 0;
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
        case WM_COPYDATA: {
            auto* cds = (COPYDATASTRUCT*)lp;
            if (cds->dwData != kCopyDataMagic || cds->cbData < 2) return FALSE;
            g_queue.push_back(wstring((const wchar_t*)cds->lpData, cds->cbData / sizeof(wchar_t) - 1));
            PostMessageW(h, WM_RUNQUEUE, 0, 0);
            return TRUE;
        }
        case WM_RUNUPDATE: {
            auto* path = (wstring*)lp;
            wstring cmd = L"\"" + *path + L"\" /install /quiet";
            STARTUPINFOW si = {sizeof(si)};
            PROCESS_INFORMATION pi;
            // The new installer stops this agent and starts its own.
            if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si, &pi))
                CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
            delete path;
            return 0;
        }
        case WM_RUNQUEUE:
            while (!g_queue.empty()) {
                wstring c = g_queue.front();
                g_queue.erase(g_queue.begin());
                RunCommand(c);
            }
            return 0;
        case WM_TIMER: {
            if (wp != T_SCAN) KillTimer(h, wp);
            if (wp == T_REPAINT) {
                EnumWindows(ForExplorerWindow, 1);
                return 0;
            }
            if (wp == T_UPDATE) {
                SetTimer(h, T_UPDATE, 24 * 3600 * 1000, nullptr);
                if (!strstr(TB_VERSION, "dev"))
                    if (HANDLE t = CreateThread(nullptr, 0, CheckForUpdate, nullptr, 0, nullptr)) CloseHandle(t);
                return 0;
            }
            bool tags = false, changed = false;
            if (wp == T_IMPORT) {
                changed = Import(tags);
                if (g_wSync.dir == INVALID_HANDLE_VALUE) StartWatch(g_wSync, g_syncDir, T_IMPORT, 2000, FALSE);
            } else if (wp == T_TAGSDIR) {
                OnTagsDirChanged();
                if (g_wTags.dir == INVALID_HANDLE_VALUE) StartWatch(g_wTags, TagsDir(), T_TAGSDIR, 700, TRUE);
            } else if (wp == T_SCAN) {
                tags = changed = Scan();
                bool t2 = false;
                if (Import(t2)) changed = true, tags = tags || t2;  // in case a watch event was missed
            }
            if (changed) Commit(tags);
            SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
            return 0;
        }
        case WM_CLOSE:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

// ---------------------------------------------------------------------------
// Install / uninstall (per user, no admin)
// ---------------------------------------------------------------------------

static wstring InstallDir() {
    wchar_t b[MAX_PATH];
    ExpandEnvironmentStringsW(L"%LOCALAPPDATA%\\Programs\\Tagbridge", b, MAX_PATH);
    return b;
}
static void RegSet(const wstring& key, const wchar_t* name, const wstring& v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_SZ, v.c_str(), (DWORD)((v.size() + 1) * 2));
}
static void RegSetDw(const wstring& key, const wchar_t* name, DWORD v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, key.c_str(), name, REG_DWORD, &v, 4);
}
static void StopAgent() {
    if (HWND w = FindWindowExW(HWND_MESSAGE, nullptr, kAgentClass, nullptr)) {
        DWORD pid;
        GetWindowThreadProcessId(w, &pid);
        HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
        PostMessageW(w, WM_CLOSE, 0, 0);
        if (p) WaitForSingleObject(p, 5000), CloseHandle(p);
    }
}

static const wchar_t* kKeys[] = {
    L"Software\\Classes\\*\\shellex\\ContextMenuHandlers\\Tagbridge",
    L"Software\\Classes\\Directory\\shellex\\ContextMenuHandlers\\Tagbridge",
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Tagbridge",
};

static DWORD PowerShell(const wstring& script) {
    wstring cmd = L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -Command \"" + script +
                  L"; exit [int](-not $?)\"";
    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return 1;
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code;
}

// Writes a file of the install folder. One that is in use (the DLLs, loaded by
// Explorer) is moved aside first, which Windows allows; the agent deletes
// those leftovers once nothing holds them any more.
static bool Place(const wstring& to, const void* data, size_t size) {
    wstring tmp = to + L".new";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(h, data, (DWORD)size, &wr, nullptr) && wr == size;
    CloseHandle(h);
    if (ok && !MoveFileExW(tmp.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        wstring aside = to + L"." + std::to_wstring(GetTickCount64()) + L".old";
        ok = MoveFileExW(to.c_str(), aside.c_str(), 0) && MoveFileExW(tmp.c_str(), to.c_str(), 0);
    }
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

static void DeleteLeftovers() {
    wstring dir = InstallDir();
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*.old").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
    while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int Install() {
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    wstring src = self;
    src = src.substr(0, src.rfind(L'\\'));
    wstring dst = InstallDir();
    StopAgent();
    SHCreateDirectoryExW(nullptr, (dst + L"\\package").c_str(), nullptr);
    if (_wcsicmp(src.c_str(), dst.c_str()) != 0) {
        std::string me;
        HANDLE h = CreateFileW(self, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            LARGE_INTEGER sz;
            GetFileSizeEx(h, &sz);
            me.resize((size_t)sz.QuadPart);
            DWORD rd;
            ReadFile(h, me.data(), (DWORD)me.size(), &rd, nullptr);
            CloseHandle(h);
        }
        if (me.empty() || !Place(dst + L"\\tagbridge.exe", me.data(), me.size())) return 1;
        static const std::pair<int, const wchar_t*> files[] = {
            {101, L"TagbridgeShell.dll"}, {102, L"TagbridgeHook.dll"},
            {103, L"package\\AppxManifest.xml"}, {104, L"package\\logo.png"}};
        for (auto& [id, name] : files) {
            HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
            if (!r || !Place(dst + L"\\" + name, LockResource(LoadResource(nullptr, r)), SizeofResource(nullptr, r)))
                return 1;
        }
    }
    wstring exe = dst + L"\\tagbridge.exe", dll = dst + L"\\TagbridgeShell.dll";
    wstring clsid = L"Software\\Classes\\CLSID\\" + wstring(kShellExtClsid);
    RegSet(clsid, nullptr, L"Tagbridge");
    RegSet(clsid + L"\\InprocServer32", nullptr, dll);
    RegSet(clsid + L"\\InprocServer32", L"ThreadingModel", L"Apartment");
    EnsureMenuIcons();
    // Windows 11 menu: a sparse package registered from its manifest (the
    // files stay here). Windows accepts that without a signature when
    // developer mode is on; otherwise the classic menu handler is used. The
    // package's commands also appear under "Show more options", so only one
    // of the two is ever registered.
    bool packaged = PowerShell(L"Get-AppxPackage Tagbridge | Remove-AppxPackage; Add-AppxPackage -Register '" + dst +
                               L"\\package\\AppxManifest.xml' -ExternalLocation '" + dst + L"'") == 0;
    if (packaged) {
        RegDeleteTreeW(HKEY_CURRENT_USER, kKeys[0]);
        RegDeleteTreeW(HKEY_CURRENT_USER, kKeys[1]);
    } else {
        RegSet(kKeys[0], nullptr, kShellExtClsid);
        RegSet(kKeys[1], nullptr, kShellExtClsid);
    }

    // Sidebar entry: a shell folder that shows %LOCALAPPDATA%\Tagbridge\Tags.
    CreateDirectoryW(LocalDir().c_str(), nullptr);
    CreateDirectoryW(TagsDir().c_str(), nullptr);
    wstring sb = L"Software\\Classes\\CLSID\\" + wstring(kSidebarClsid);
    RegSet(sb, nullptr, L"Tags");
    RegSetDw(sb, L"System.IsPinnedToNameSpaceTree", 1);
    RegSetDw(sb, L"SortOrderIndex", 0x42);
    RegSet(sb + L"\\DefaultIcon", nullptr, TagIcon(0, true) + L",0");
    RegSet(sb + L"\\InProcServer32", nullptr, L"%SystemRoot%\\system32\\shell32.dll");
    RegSet(sb + L"\\Instance", L"CLSID", L"{0E5AAE11-A475-4c5b-AB00-C66DE400274E}");
    RegSetDw(sb + L"\\Instance\\InitPropertyBag", L"Attributes", 0x11);
    RegSet(sb + L"\\Instance\\InitPropertyBag", L"TargetFolderPath", TagsDir());
    RegSetDw(sb + L"\\ShellFolder", L"FolderValueFlags", 0x28);
    RegSetDw(sb + L"\\ShellFolder", L"Attributes", 0xF080004D);
    RegSet(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Desktop\\NameSpace\\" + wstring(kSidebarClsid), nullptr, L"Tags");
    RegSetDw(L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel", kSidebarClsid, 1);

    RegSet(L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"Tagbridge", L"\"" + exe + L"\"");
    // A reinstall right after an uninstall: cancel its pending folder removal.
    RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce", L"TagbridgeCleanup");
    wstring un = kKeys[2];
    RegSet(un, L"DisplayName", L"Tagbridge");
    RegSet(un, L"DisplayIcon", TagIcon(0, true));
    RegSet(un, L"Publisher", L"Tagbridge");
    RegSet(un, L"DisplayVersion", FromUtf8(TB_VERSION));
    RegSet(un, L"URLInfoAbout", L"https://github.com/flodlol/tagbridge");
    RegSet(un, L"UninstallString", L"\"" + exe + L"\" /uninstall");
    RegSet(un, L"InstallLocation", dst);
    RegSetDw(un, L"NoModify", 1);
    RegSetDw(un, L"NoRepair", 1);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);

    STARTUPINFOW si = {sizeof(si)};
    PROCESS_INFORMATION pi;
    if (CreateProcessW(exe.c_str(), nullptr, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi))
        CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
    return 0;
}

static void DeleteTree(const wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wstring n = fd.cFileName, p = dir + L"\\" + n;
            if (n == L"." || n == L"..") continue;
            SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) Lock(p, false), DeleteTree(p);
            else DeleteFileW(p.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    Lock(dir, false);
    RemoveDirectoryW(dir.c_str());
}

// Leaves the synced data in OneDrive (other devices keep using it, and a
// reinstall picks everything up again) and the folders' desktop.ini lines.
static int Uninstall() {
    StopAgent();
    PowerShell(L"Get-AppxPackage Tagbridge | Remove-AppxPackage");
    RegDeleteTreeW(HKEY_CURRENT_USER, (L"Software\\Classes\\CLSID\\" + wstring(kShellExtClsid)).c_str());
    RegDeleteTreeW(HKEY_CURRENT_USER, (L"Software\\Classes\\CLSID\\" + wstring(kSidebarClsid)).c_str());
    for (auto k : kKeys) RegDeleteTreeW(HKEY_CURRENT_USER, k);
    RegDeleteTreeW(HKEY_CURRENT_USER,
                   (L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\Desktop\\NameSpace\\" + wstring(kSidebarClsid)).c_str());
    RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\HideDesktopIcons\\NewStartPanel", kSidebarClsid);
    RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", L"Tagbridge");
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    DeleteTree(LocalDir());
    // The DLL may still be loaded in Explorer: remove the program folder at next sign-in.
    RegSet(L"Software\\Microsoft\\Windows\\CurrentVersion\\RunOnce", L"TagbridgeCleanup",
           L"cmd.exe /c rmdir /s /q \"" + InstallDir() + L"\"");
    MessageBoxW(nullptr, L"Tagbridge has been removed. Your tags and folder looks stay in OneDrive.", L"Tagbridge",
                MB_OK | MB_ICONINFORMATION);
    return 0;
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR cmdLine, int) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 1;
    if (StrStrIW(cmdLine, L"/install")) return Install();  // also /install /quiet (updates)
    // Double-clicked TagbridgeSetup.exe: anywhere but the install folder.
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    PathRemoveFileSpecW(self);
    if (!*cmdLine && _wcsicmp(self, InstallDir().c_str()) != 0) {
        if (MessageBoxW(nullptr,
                        L"Install Tagbridge?\n\nFinder-style tags and folder colors in File Explorer, synced with "
                        L"your other devices through OneDrive. It installs for your account only and updates itself.",
                        L"Tagbridge " TB_VERSION_W, MB_OKCANCEL | MB_ICONINFORMATION) != IDOK)
            return 0;
        if (Install() != 0) {
            MessageBoxW(nullptr, L"Tagbridge could not be installed.", L"Tagbridge", MB_OK | MB_ICONERROR);
            return 1;
        }
        MessageBoxW(nullptr,
                    L"Tagbridge is installed.\n\nRight-click a file or folder for Tags and Customize Folder (in the "
                    L"Windows 11 menu they are under App extensions; Customise menu can pin them). Tags also appear "
                    L"in the sidebar, and as dots in Explorer windows you open from now on.",
                    L"Tagbridge", MB_OK | MB_ICONINFORMATION);
        return 0;
    }
    if (StrStrIW(cmdLine, L"/uninstall")) return Uninstall();

    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\TagbridgeAgent");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    // Stay out of the way: below-normal priority and the efficiency mode.
    SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
    PROCESS_POWER_THROTTLING_STATE pt = {PROCESS_POWER_THROTTLING_CURRENT_VERSION,
                                         PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
                                         PROCESS_POWER_THROTTLING_EXECUTION_SPEED};
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &pt, sizeof(pt));

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.lpszClassName = kAgentClass;
    RegisterClassW(&wc);
    g_wnd = CreateWindowExW(0, kAgentClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, inst, nullptr);
    ChangeWindowMessageFilterEx(g_wnd, WM_COPYDATA, MSGFLT_ALLOW, nullptr);
    Startup();

    MSG msg;
    for (;;) {
        DWORD r = MsgWaitForMultipleObjectsEx(0, nullptr, INFINITE, QS_ALLINPUT, MWMO_ALERTABLE | MWMO_INPUTAVAILABLE);
        if (r == WAIT_IO_COMPLETION) continue;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                ReleaseMutex(mutex);
                return 0;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}
