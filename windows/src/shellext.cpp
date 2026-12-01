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
static HBITMAP MakeDot(int color, bool three) {
    int s = GetSystemMetrics(SM_CXSMICON);
    BITMAPINFO bi = {};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), s, -s, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) return nullptr;
    DWORD* px = (DWORD*)bits;
    ZeroMemory(px, s * s * 4);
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
        dots[0] = {s / 2.0f, s / 2.0f, r, color};
    }
    for (int i = 0; i < n; i++) {
        Rgb c = FinderRgb(dots[i].c, dark);
        for (int y = 0; y < s; y++)
            for (int x = 0; x < s; x++) {
                float dx = x + 0.5f - dots[i].cx, dy = y + 0.5f - dots[i].cy;
                float d = sqrtf(dx * dx + dy * dy);
                float cov = std::clamp(dots[i].r + 0.5f - d, 0.0f, 1.0f);
                if (dots[i].c == 0) cov -= std::clamp(dots[i].r - 1.2f + 0.5f - d, 0.0f, 1.0f);
                // A thin outline in the background color separates overlapping dots.
                if (three && i > 0) {
                    float edge = std::clamp(dots[i].r + 1.5f - d, 0.0f, 1.0f) - cov;
                    if (edge > 0) {
                        DWORD& p = px[y * s + x];
                        float k = 1 - edge;
                        BYTE a = (BYTE)(((p >> 24) & 0xFF) * k), rr = (BYTE)(((p >> 16) & 0xFF) * k),
                             gg = (BYTE)(((p >> 8) & 0xFF) * k), bb = (BYTE)((p & 0xFF) * k);
                        p = (a << 24) | (rr << 16) | (gg << 8) | bb;
                    }
                }
                if (cov <= 0) continue;
                DWORD& p = px[y * s + x];
                float k = 1 - cov;
                BYTE a = (BYTE)(255 * cov + ((p >> 24) & 0xFF) * k);
                BYTE rr = (BYTE)(c.r * cov + ((p >> 16) & 0xFF) * k);
                BYTE gg = (BYTE)(c.g * cov + ((p >> 8) & 0xFF) * k);
                BYTE bb = (BYTE)(c.b * cov + (p & 0xFF) * k);
                p = (a << 24) | (rr << 16) | (gg << 8) | bb;
            }
    }
    return bmp;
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
    HBITMAP Dot(int c, bool three = false) {
        HBITMAP b = MakeDot(c, three);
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
            Add(tags, id, d->name, L"tag\t" + d->name + (all ? L"\t0" : L"\t1"), Dot(d->color), all);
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
            Add(fm, id, L"Default Color", L"fcolor\t0", nullptr, curColor == 0);
            for (int c : kColorOrder) Add(fm, id, FinderColorName(c), L"fcolor\t" + std::to_wstring(c), Dot(c), curColor == c);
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

    bool Send(const wstring& cmd) {
        wstring msg = cmd;
        for (auto& p : paths_) msg += L"\n" + p;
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
};

class Factory : public IClassFactory {
   public:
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
static Factory g_factory;

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_inst = h;
        DisableThreadLibraryCalls(h);
    }
    return TRUE;
}
STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void** ppv) {
    if (clsid != CLSID_Ext) return CLASS_E_CLASSNOTAVAILABLE;
    return g_factory.QueryInterface(riid, ppv);
}
STDAPI DllCanUnloadNow() { return g_refs == 0 ? S_OK : S_FALSE; }
