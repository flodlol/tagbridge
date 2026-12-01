// TagbridgeShell.dll: the "Tags" and "Customize Folder" submenus of the
// classic Explorer context menu. It only reads the agent's state file (for
// checkmarks) and hands every action to tagbridge.exe, so nothing slow ever
// runs inside Explorer.
#include "common.h"
#include <shobjidl.h>
#include <new>
using namespace tb;

static HINSTANCE g_inst;
static LONG g_refs;
static const CLSID CLSID_Ext = {0x6c1f3a52, 0x8e1d, 0x4b7a, {0x9c, 0x42, 0x3f, 0x0b, 0x7a, 0x1e, 0x5d, 0x21}};
static const CLSID CLSID_Tags = {0x6c1f3a54, 0x8e1d, 0x4b7a, {0x9c, 0x42, 0x3f, 0x0b, 0x7a, 0x1e, 0x5d, 0x21}};
static const CLSID CLSID_Folder = {0x6c1f3a55, 0x8e1d, 0x4b7a, {0x9c, 0x42, 0x3f, 0x0b, 0x7a, 0x1e, 0x5d, 0x21}};

static SRWLOCK g_lock = SRWLOCK_INIT;
static State g_state;
static FILETIME g_stateTime;

static void RefreshState() {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(StatePath().c_str(), GetFileExInfoStandard, &a)) return;
    AcquireSRWLockExclusive(&g_lock);
    if (CompareFileTime(&a.ftLastWriteTime, &g_stateTime) != 0) {
        wstring text;
        if (ReadUtf8File(StatePath(), text)) {
            State s;
            s.Parse(text);
            g_state = std::move(s);
            g_stateTime = a.ftLastWriteTime;
        }
    }
    ReleaseSRWLockExclusive(&g_lock);
}

// Anti-aliased colored dot (or ring for "no color"), premultiplied 32-bit.
static HBITMAP MakeDot(int color, bool three, int check = -1) {
    int s = GetSystemMetrics(SM_CXSMICON);
    int W = check >= 0 ? s * 2 : s, ox = check >= 0 ? s : 0;
    BITMAPINFO bi = {};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), W, -s, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) return nullptr;
    DWORD* px = (DWORD*)bits;
    ZeroMemory(px, W * s * 4);
    bool dark = DarkMode();
    struct D { float cx, cy, r; int c; };
    D dots[3];
    int n = 1;
    float r = s * 0.32f;
    if (three) {
        r = s * 0.24f;
        dots[0] = {s * 0.30f, s * 0.5f, r, 6};
        dots[1] = {s * 0.50f, s * 0.5f, r, 5};
        dots[2] = {s * 0.70f, s * 0.5f, r, 4};
        n = 3;
    } else {
        dots[0] = {ox + s / 2.0f, s / 2.0f, r, color};
    }
    for (int i = 0; i < n; i++) {
        Rgb c = FinderRgb(dots[i].c, dark);
        for (int y = 0; y < s; y++)
            for (int x = ox; x < ox + s; x++) {
                float dx = x + 0.5f - dots[i].cx, dy = y + 0.5f - dots[i].cy;
                float d = sqrtf(dx * dx + dy * dy);
                float cov = std::clamp(dots[i].r + 0.5f - d, 0.0f, 1.0f);
                if (dots[i].c == 0) cov -= std::clamp(dots[i].r - 1.2f + 0.5f - d, 0.0f, 1.0f);
                // A thin outline in the background color separates overlapping dots.
                if (three && i > 0) {
                    float edge = std::clamp(dots[i].r + 1.5f - d, 0.0f, 1.0f) - cov;
                    if (edge > 0) {
                        DWORD& p = px[y * W + x];
                        float k = 1 - edge;
                        BYTE a = (BYTE)(((p >> 24) & 0xFF) * k), rr = (BYTE)(((p >> 16) & 0xFF) * k),
                             gg = (BYTE)(((p >> 8) & 0xFF) * k), bb = (BYTE)((p & 0xFF) * k);
                        p = (a << 24) | (rr << 16) | (gg << 8) | bb;
                    }
                }
                if (cov <= 0) continue;
                DWORD& p = px[y * W + x];
                float k = 1 - cov;
                BYTE a = (BYTE)(255 * cov + ((p >> 24) & 0xFF) * k);
                BYTE rr = (BYTE)(c.r * cov + ((p >> 16) & 0xFF) * k);
                BYTE gg = (BYTE)(c.g * cov + ((p >> 8) & 0xFF) * k);
                BYTE bb = (BYTE)(c.b * cov + (p & 0xFF) * k);
                p = (a << 24) | (rr << 16) | (gg << 8) | bb;
            }
    }
    if (check > 0) {  // a checkmark in the menu text color, drawn by hand
        COLORREF tc = dark ? RGB(255, 255, 255) : RGB(0, 0, 0);
        float pts[3][2] = {{s * 0.22f, s * 0.52f}, {s * 0.42f, s * 0.72f}, {s * 0.80f, s * 0.30f}};
        for (int y = 0; y < s; y++)
            for (int x = 0; x < s; x++) {
                float best = 1e9f;
                for (int k = 0; k < 2; k++) {
                    float ax = pts[k][0], ay = pts[k][1], bx = pts[k + 1][0], by = pts[k + 1][1];
                    float px_ = x + 0.5f - ax, py_ = y + 0.5f - ay, vx = bx - ax, vy = by - ay;
                    float t = std::clamp((px_ * vx + py_ * vy) / (vx * vx + vy * vy), 0.0f, 1.0f);
                    float dx = px_ - t * vx, dy = py_ - t * vy;
                    best = std::min(best, sqrtf(dx * dx + dy * dy));
                }
                float cov = std::clamp(s * 0.06f + 0.5f - best, 0.0f, 1.0f);
                if (cov > 0)
                    px[y * W + x] = ((BYTE)(255 * cov) << 24) | ((BYTE)(GetRValue(tc) * cov) << 16) |
                                    ((BYTE)(GetGValue(tc) * cov) << 8) | (BYTE)(GetBValue(tc) * cov);
            }
    }
    return bmp;
}

static bool SendToAgent(const wstring& cmd, const vector<wstring>& paths) {
    wstring msg = cmd;
    for (auto& p : paths) msg += L"\n" + p;
    HWND w = FindWindowExW(HWND_MESSAGE, nullptr, kAgentClass, nullptr);
    if (!w) {
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(g_inst, exe, MAX_PATH);
        PathRemoveFileSpecW(exe);
        PathAppendW(exe, L"tagbridge.exe");
        STARTUPINFOW si = {sizeof(si)};
        PROCESS_INFORMATION pi;
        if (!CreateProcessW(exe, nullptr, nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) return false;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        for (int t = 0; t < 100 && !w; t++) {
            Sleep(50);
            w = FindWindowExW(HWND_MESSAGE, nullptr, kAgentClass, nullptr);
        }
        if (!w) return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    AllowSetForegroundWindow(pid);
    COPYDATASTRUCT cds = {kCopyDataMagic, (DWORD)((msg.size() + 1) * sizeof(wchar_t)), (void*)msg.c_str()};
    return SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&cds, SMTO_ABORTIFHUNG, 3000, nullptr) != 0;
}

class ContextMenu : public IShellExtInit, public IContextMenu {
    LONG refs_ = 1;
    vector<wstring> paths_;
    bool allDirs_ = false;
    vector<wstring> cmds_;
    vector<HBITMAP> bmps_;

   public:
    ContextMenu() { InterlockedIncrement(&g_refs); }
    ~ContextMenu() {
        for (auto b : bmps_) DeleteObject(b);
        InterlockedDecrement(&g_refs);
    }
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) {
        if (riid == IID_IUnknown || riid == IID_IContextMenu) *ppv = static_cast<IContextMenu*>(this);
        else if (riid == IID_IShellExtInit) *ppv = static_cast<IShellExtInit*>(this);
        else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&refs_); }
    IFACEMETHODIMP_(ULONG) Release() {
        LONG r = InterlockedDecrement(&refs_);
        if (!r) delete this;
        return r;
    }

    IFACEMETHODIMP Initialize(PCIDLIST_ABSOLUTE, IDataObject* data, HKEY) {
        paths_.clear();
        if (!data) return E_INVALIDARG;
        FORMATETC fe = {CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
        STGMEDIUM sm;
        if (FAILED(data->GetData(&fe, &sm))) return E_INVALIDARG;
        HDROP drop = (HDROP)GlobalLock(sm.hGlobal);
        if (drop) {
            UINT n = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
            allDirs_ = n > 0;
            for (UINT i = 0; i < n; i++) {
                wchar_t p[32768];
                if (!DragQueryFileW(drop, i, p, ARRAYSIZE(p))) continue;
                paths_.push_back(p);
                DWORD a = GetFileAttributesW(p);
                if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || PathIsRootW(p))
                    allDirs_ = false;
            }
            GlobalUnlock(sm.hGlobal);
        }
        ReleaseStgMedium(&sm);
        return paths_.empty() ? E_INVALIDARG : S_OK;
    }

    void Add(HMENU m, UINT& id, const wstring& text, const wstring& cmd, HBITMAP bmp = nullptr, bool checked = false) {
        MENUITEMINFOW mi = {sizeof(mi)};
        mi.fMask = MIIM_STRING | MIIM_ID | MIIM_STATE | (bmp ? MIIM_BITMAP : 0);
        mi.wID = id++;
        mi.dwTypeData = (LPWSTR)text.c_str();
        mi.fState = checked ? MFS_CHECKED : 0;
        mi.hbmpItem = bmp;
        InsertMenuItemW(m, GetMenuItemCount(m), TRUE, &mi);
        cmds_.push_back(cmd);
    }
    HBITMAP Dot(int c, bool three = false, int check = -1) {
        HBITMAP b = MakeDot(c, three, check);
        if (b) bmps_.push_back(b);
        return b;
    }

    IFACEMETHODIMP QueryContextMenu(HMENU menu, UINT index, UINT first, UINT last, UINT flags) {
        if ((flags & CMF_DEFAULTONLY) || paths_.empty()) return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 0);
        RefreshState();
        cmds_.clear();
        UINT id = first;
        if (last - first < 64) return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 0);

        AcquireSRWLockShared(&g_lock);
        HMENU tags = CreatePopupMenu();
        vector<const FileEntry*> entries;
        for (auto& p : paths_) {
            auto it = g_state.files.find(Fold(KeyFor(g_state.root, p)));
            entries.push_back(it == g_state.files.end() ? nullptr : &it->second);
        }
        for (const TagDef* d : g_state.OrderedTags()) {
            size_t n = 0;
            for (auto e : entries)
                if (e && HasTag(*e, d->name)) n++;
            bool all = n == paths_.size();
            Add(tags, id, d->name, L"tag\t" + d->name + (all ? L"\t0" : L"\t1"), Dot(d->color, false, all ? 1 : 0));
            if (id - first > 40) break;
        }
        int curColor = -1;
        if (allDirs_) {
            for (size_t i = 0; i < paths_.size(); i++) {
                auto it = g_state.folders.find(Fold(KeyFor(g_state.root, paths_[i])));
                int c = it == g_state.folders.end() ? 0 : it->second.color;
                curColor = (i == 0 || curColor == c) ? c : -2;
            }
        }
        ReleaseSRWLockShared(&g_lock);

        AppendMenuW(tags, MF_SEPARATOR, 0, nullptr);
        Add(tags, id, L"New Tag…", L"newtag");
        Add(tags, id, L"Show All Tags", L"showtags");

        MENUITEMINFOW mi = {sizeof(mi)};
        mi.fMask = MIIM_STRING | MIIM_SUBMENU | MIIM_BITMAP;
        mi.hSubMenu = tags;
        mi.dwTypeData = (LPWSTR)L"Tags";
        mi.hbmpItem = Dot(0, true);
        InsertMenuItemW(menu, index++, TRUE, &mi);

        if (allDirs_) {
            HMENU fm = CreatePopupMenu();
            Add(fm, id, L"Default Color", L"fcolor\t0", Dot(0, false, curColor == 0 ? 1 : 0));
            for (int c : kColorOrder)
                Add(fm, id, FinderColorName(c), L"fcolor\t" + std::to_wstring(c), Dot(c, false, curColor == c ? 1 : 0));
            AppendMenuW(fm, MF_SEPARATOR, 0, nullptr);
            Add(fm, id, L"Symbol…", L"fsymbol");
            Add(fm, id, L"Custom Icon…", L"ficon");
            AppendMenuW(fm, MF_SEPARATOR, 0, nullptr);
            Add(fm, id, L"Reset to Default", L"freset");
            mi.hSubMenu = fm;
            mi.dwTypeData = (LPWSTR)(paths_.size() > 1 ? L"Customize Folders" : L"Customize Folder");
            mi.hbmpItem = nullptr;
            mi.fMask = MIIM_STRING | MIIM_SUBMENU;
            InsertMenuItemW(menu, index++, TRUE, &mi);
        }
        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, id - first);
    }

    IFACEMETHODIMP InvokeCommand(CMINVOKECOMMANDINFO* ici) {
        if (HIWORD(ici->lpVerb)) return E_FAIL;
        UINT i = LOWORD(ici->lpVerb);
        if (i >= cmds_.size()) return E_FAIL;
        return Send(cmds_[i]) ? S_OK : E_FAIL;
    }
    IFACEMETHODIMP GetCommandString(UINT_PTR, UINT, UINT*, LPSTR, UINT) { return E_NOTIMPL; }

    bool Send(const wstring& cmd) { return SendToAgent(cmd, paths_); }
};

// ---------------------------------------------------------------------------
// Windows 11 menu (IExplorerCommand, registered by the Tagbridge package)
// ---------------------------------------------------------------------------

static vector<wstring> PathsOf(IShellItemArray* items) {
    vector<wstring> out;
    DWORD n = 0;
    if (!items || FAILED(items->GetCount(&n))) return out;
    for (DWORD i = 0; i < n; i++) {
        IShellItem* it;
        if (FAILED(items->GetItemAt(i, &it))) continue;
        PWSTR p = nullptr;
        if (SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
            out.push_back(p);
            CoTaskMemFree(p);
        }
        it->Release();
    }
    return out;
}
static bool AllDirs(const vector<wstring>& paths) {
    if (paths.empty()) return false;
    for (auto& p : paths) {
        DWORD a = GetFileAttributesW(p.c_str());
        if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY) || PathIsRootW(p.c_str())) return false;
    }
    return true;
}
static wstring IconFile(const wstring& name) { return IconsDir() + L"\\" + name; }

class Command : public IExplorerCommand {
    LONG refs_ = 1;

   public:
    enum Kind { TagsRoot, FolderRoot, TagItem, ColorItem, Action, Separator };
    Kind kind;
    wstring title, icon, arg;  // arg: tag name or agent command
    int color = 0;

    Command(Kind k, wstring t = L"", wstring i = L"", wstring a = L"")
        : kind(k), title(std::move(t)), icon(std::move(i)), arg(std::move(a)) {
        InterlockedIncrement(&g_refs);
    }
    virtual ~Command() { InterlockedDecrement(&g_refs); }
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) {
        if (riid == IID_IUnknown || riid == IID_IExplorerCommand) {
            *ppv = static_cast<IExplorerCommand*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&refs_); }
    IFACEMETHODIMP_(ULONG) Release() {
        LONG r = InterlockedDecrement(&refs_);
        if (!r) delete this;
        return r;
    }
    IFACEMETHODIMP GetTitle(IShellItemArray*, LPWSTR* out) { return SHStrDupW(title.c_str(), out); }
    IFACEMETHODIMP GetIcon(IShellItemArray* items, LPWSTR* out) {
        wstring i = icon;
        // Checked items show a checkmark-and-dot icon: the menu has no separate check column.
        if ((kind == TagItem || kind == ColorItem) && Checked(PathsOf(items))) {
            wstring on = i.substr(0, i.size() - 4) + L"-on.ico";
            if (GetFileAttributesW(on.c_str()) != INVALID_FILE_ATTRIBUTES) i = on;
        }
        if (i.empty() || GetFileAttributesW(i.c_str()) == INVALID_FILE_ATTRIBUTES) {
            *out = nullptr;
            return E_NOTIMPL;
        }
        return SHStrDupW(i.c_str(), out);
    }
    IFACEMETHODIMP GetToolTip(IShellItemArray*, LPWSTR* out) {
        *out = nullptr;
        return E_NOTIMPL;
    }
    IFACEMETHODIMP GetCanonicalName(GUID* g) {
        *g = GUID_NULL;
        return S_OK;
    }
    IFACEMETHODIMP GetFlags(EXPCMDFLAGS* f) {
        *f = (kind == TagsRoot || kind == FolderRoot) ? ECF_HASSUBCOMMANDS : kind == Separator ? ECF_ISSEPARATOR : ECF_DEFAULT;
        return S_OK;
    }
    IFACEMETHODIMP GetState(IShellItemArray* items, BOOL, EXPCMDSTATE* st) {
        *st = ECS_ENABLED;
        if (kind == FolderRoot && !AllDirs(PathsOf(items))) *st = ECS_HIDDEN;
        return S_OK;
    }
    bool Checked(const vector<wstring>& paths) {
        if (paths.empty()) return false;
        RefreshState();
        AcquireSRWLockShared(&g_lock);
        bool all = true;
        for (auto& p : paths) {
            wstring k = Fold(KeyFor(g_state.root, p));
            if (kind == TagItem) {
                auto it = g_state.files.find(k);
                if (it == g_state.files.end() || !HasTag(it->second, arg)) all = false;
            } else {
                auto it = g_state.folders.find(k);
                if ((it == g_state.folders.end() ? 0 : it->second.color) != color) all = false;
            }
        }
        ReleaseSRWLockShared(&g_lock);
        return all;
    }
    IFACEMETHODIMP Invoke(IShellItemArray* items, IBindCtx*) {
        vector<wstring> paths = PathsOf(items);
        if (kind == TagItem) SendToAgent(L"tag\t" + arg + (Checked(paths) ? L"\t0" : L"\t1"), paths);
        else if (kind == ColorItem) SendToAgent(L"fcolor\t" + std::to_wstring(color), paths);
        else if (kind == Action) SendToAgent(arg, paths);
        return S_OK;
    }
    IFACEMETHODIMP EnumSubCommands(IEnumExplorerCommand** out);
};

class CommandList : public IEnumExplorerCommand {
    LONG refs_ = 1;
    vector<IExplorerCommand*> items_;
    size_t pos_ = 0;

   public:
    explicit CommandList(vector<IExplorerCommand*> items) : items_(std::move(items)) { InterlockedIncrement(&g_refs); }
    ~CommandList() {
        for (auto c : items_) c->Release();
        InterlockedDecrement(&g_refs);
    }
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) {
        if (riid == IID_IUnknown || riid == IID_IEnumExplorerCommand) {
            *ppv = static_cast<IEnumExplorerCommand*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&refs_); }
    IFACEMETHODIMP_(ULONG) Release() {
        LONG r = InterlockedDecrement(&refs_);
        if (!r) delete this;
        return r;
    }
    IFACEMETHODIMP Next(ULONG n, IExplorerCommand** out, ULONG* got) {
        ULONG i = 0;
        for (; i < n && pos_ < items_.size(); i++, pos_++) {
            out[i] = items_[pos_];
            out[i]->AddRef();
        }
        if (got) *got = i;
        return i == n ? S_OK : S_FALSE;
    }
    IFACEMETHODIMP Skip(ULONG n) {
        pos_ = std::min(items_.size(), pos_ + n);
        return S_OK;
    }
    IFACEMETHODIMP Reset() {
        pos_ = 0;
        return S_OK;
    }
    IFACEMETHODIMP Clone(IEnumExplorerCommand** out) {
        *out = nullptr;
        return E_NOTIMPL;
    }
};

IFACEMETHODIMP Command::EnumSubCommands(IEnumExplorerCommand** out) {
    vector<IExplorerCommand*> v;
    if (kind == TagsRoot) {
        RefreshState();
        AcquireSRWLockShared(&g_lock);
        for (const TagDef* d : g_state.OrderedTags()) {
            v.push_back(new Command(TagItem, d->name, IconFile(L"tag-" + std::to_wstring(d->color) + L".ico"), d->name));
            if (v.size() >= 40) break;
        }
        ReleaseSRWLockShared(&g_lock);
        v.push_back(new Command(Separator));
        v.push_back(new Command(Action, L"New Tag…", L"", L"newtag"));
        v.push_back(new Command(Action, L"Show All Tags", IconFile(L"tags.ico"), L"showtags"));
    } else if (kind == FolderRoot) {
        auto add = [&](int c, const wchar_t* name) {
            auto* cmd = new Command(ColorItem, name, IconFile(L"folder-" + std::to_wstring(c) + L".ico"));
            cmd->color = c;
            v.push_back(cmd);
        };
        add(0, L"Default Color");
        for (int c : kColorOrder) add(c, FinderColorName(c));
        v.push_back(new Command(Separator));
        v.push_back(new Command(Action, L"Symbol…", L"", L"fsymbol"));
        v.push_back(new Command(Action, L"Custom Icon…", L"", L"ficon"));
        v.push_back(new Command(Separator));
        v.push_back(new Command(Action, L"Reset to Default", L"", L"freset"));
    }
    *out = new CommandList(std::move(v));
    return S_OK;
}

class Factory : public IClassFactory {
   public:
    int kind = 0;  // 0 classic menu, 1 Tags, 2 Customize Folder
    IFACEMETHODIMP QueryInterface(REFIID riid, void** ppv) {
        if (riid == IID_IUnknown || riid == IID_IClassFactory) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() { return InterlockedIncrement(&g_refs); }
    IFACEMETHODIMP_(ULONG) Release() { return InterlockedDecrement(&g_refs); }
    IFACEMETHODIMP CreateInstance(IUnknown* outer, REFIID riid, void** ppv) {
        *ppv = nullptr;
        if (outer) return CLASS_E_NOAGGREGATION;
        if (kind) {
            Command* c = kind == 1 ? new Command(Command::TagsRoot, L"Tags", IconFile(L"tags.ico"))
                                   : new Command(Command::FolderRoot, L"Customize Folder", IconFile(L"folder-4.ico"));
            HRESULT hr = c->QueryInterface(riid, ppv);
            c->Release();
            return hr;
        }
        ContextMenu* m = new (std::nothrow) ContextMenu();
        if (!m) return E_OUTOFMEMORY;
        HRESULT hr = m->QueryInterface(riid, ppv);
        m->Release();
        return hr;
    }
    IFACEMETHODIMP LockServer(BOOL lock) {
        lock ? InterlockedIncrement(&g_refs) : InterlockedDecrement(&g_refs);
        return S_OK;
    }
};
static Factory g_factory, g_tagsFactory, g_folderFactory;

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_inst = h;
        DisableThreadLibraryCalls(h);
    }
    return TRUE;
}
STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
    g_tagsFactory.kind = 1;
    g_folderFactory.kind = 2;
    if (clsid == CLSID_Ext) return g_factory.QueryInterface(riid, ppv);
    if (clsid == CLSID_Tags) return g_tagsFactory.QueryInterface(riid, ppv);
    if (clsid == CLSID_Folder) return g_folderFactory.QueryInterface(riid, ppv);
    return CLASS_E_CLASSNOTAVAILABLE;
}
STDAPI DllCanUnloadNow() { return g_refs == 0 ? S_OK : S_FALSE; }
