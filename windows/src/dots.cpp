// TagbridgeHook.dll: Finder-style tag dots next to names in Explorer's file
// list. Loaded into each Explorer window process by the agent.
//
// Explorer's list view (DirectUI, DUI70.dll) draws each name with DrawTextW
// into an off-screen 32-bit bitmap (measured 2026-12-01 on this build). The
// hook only acts on those calls: it looks the name up in the tagged items of
// the folder the window shows, narrows the text a little, and draws the dots
// after it. Everything else passes straight through.
//
// This is not a supported Windows extension point: a Windows update can change
// how Explorer draws, and then the dots simply stop appearing.
#include "common.h"
#include <shobjidl.h>
#include "MinHook.h"
using namespace tb;

static HMODULE g_self, g_dui;
static SRWLOCK g_lock = SRWLOCK_INIT;
static State g_state;
static FILETIME g_stateTime;
static ULONGLONG g_stateChecked;
static LONG g_stateVersion;

typedef int(WINAPI* DrawTextW_t)(HDC, LPCWSTR, int, LPRECT, UINT);
typedef HDC(WINAPI* BeginPaint_t)(HWND, LPPAINTSTRUCT);
static DrawTextW_t oDrawTextW;
static BeginPaint_t oBeginPaint;

static thread_local bool t_busy;
static thread_local HWND t_paintWnd;
struct ViewCache {
    HWND tab = nullptr;
    wstring folder;
    LONG version = -1;
    ULONGLONG checked = 0;
    map<wstring, vector<int>> names;  // folded display name -> dot colors
};
static thread_local ViewCache* t_view;

// Re-reads the agent's state file when it changed (checked at most twice a second).
static LONG StateVersion() {
    ULONGLONG now = GetTickCount64();
    if (now - g_stateChecked < 500) return g_stateVersion;
    g_stateChecked = now;
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(StatePath().c_str(), GetFileExInfoStandard, &a)) return g_stateVersion;
    if (CompareFileTime(&a.ftLastWriteTime, &g_stateTime) == 0) return g_stateVersion;
    wstring text;
    if (!ReadUtf8File(StatePath(), text)) return g_stateVersion;
    State s;
    s.Parse(text);
    AcquireSRWLockExclusive(&g_lock);
    g_state = std::move(s);
    g_stateTime = a.ftLastWriteTime;
    ReleaseSRWLockExclusive(&g_lock);
    return ++g_stateVersion;
}

static BOOL CALLBACK FindVisibleTab(HWND w, LPARAM out) {
    wchar_t cls[32];
    if (!GetClassNameW(w, cls, 32) || wcscmp(cls, L"CabinetWClass")) return TRUE;
    for (HWND t = nullptr; (t = FindWindowExW(w, t, L"ShellTabWindowClass", nullptr));)
        if (IsWindowVisible(t)) {
            *(HWND*)out = t;
            return FALSE;
        }
    return TRUE;
}

// The tab being painted: from the window BeginPaint was called for, or else
// (WM_PRINT, composition) the visible tab of this thread's Explorer window.
static HWND TabOf(HWND h) {
    wchar_t cls[64];
    for (; h; h = GetParent(h)) {
        if (GetClassNameW(h, cls, 64) && !wcscmp(cls, L"ShellTabWindowClass")) return h;
    }
    HWND tab = nullptr;
    EnumThreadWindows(GetCurrentThreadId(), FindVisibleTab, (LPARAM)&tab);
    return tab;
}

// The file-system folder a tab shows, or "" (This PC, search results...).
static wstring FolderOf(HWND tab) {
    // Same thread as the window, so this is a direct call. The browser is
    // borrowed: no AddRef/Release.
    auto* sb = (IShellBrowser*)SendMessageW(tab, WM_USER + 7, 0, 0);
    if (!sb) return L"";
    wstring out;
    IShellView* sv = nullptr;
    if (SUCCEEDED(sb->QueryActiveShellView(&sv)) && sv) {
        IFolderView* fv = nullptr;
        if (SUCCEEDED(sv->QueryInterface(IID_PPV_ARGS(&fv)))) {
            IPersistFolder2* pf = nullptr;
            if (SUCCEEDED(fv->GetFolder(IID_PPV_ARGS(&pf)))) {
                PIDLIST_ABSOLUTE pidl = nullptr;
                wchar_t path[MAX_PATH * 4];
                if (SUCCEEDED(pf->GetCurFolder(&pidl)) && pidl) {
                    if (SHGetPathFromIDListEx(pidl, path, ARRAYSIZE(path), GPFIDL_DEFAULT)) out = path;
                    CoTaskMemFree(pidl);
                }
                pf->Release();
            }
            fv->Release();
        }
        sv->Release();
    }
    return out;
}

static void Rebuild(ViewCache& v) {
    v.names.clear();
    if (v.folder.empty()) return;
    wstring want = Fold(v.folder);
    AcquireSRWLockShared(&g_lock);
    for (auto& [k, e] : g_state.files) {
        if (e.tags.empty()) continue;
        wstring p = PathFor(g_state.root, e.key);
        size_t slash = p.rfind(L'\\');
        if (slash == wstring::npos || Fold(p.substr(0, slash)) != want) continue;
        vector<int> colors;
        for (auto& t : e.tags) {
            auto it = g_state.tags.find(Fold(t));
            int c = it == g_state.tags.end() || it->second.deleted ? 0 : it->second.color;
            if (c && std::find(colors.begin(), colors.end(), c) == colors.end()) colors.push_back(c);
        }
        if (colors.empty()) continue;
        wstring name = Fold(p.substr(slash + 1));
        v.names[name] = colors;
        size_t dot = name.rfind(L'.');
        if (dot != wstring::npos && dot > 0) v.names.emplace(name.substr(0, dot), colors);  // extensions hidden
    }
    ReleaseSRWLockShared(&g_lock);
}

static const vector<int>* ColorsFor(const wchar_t* text, int n) {
    if (!t_view) t_view = new ViewCache();
    ViewCache& v = *t_view;
    ULONGLONG now = GetTickCount64();
    LONG ver = StateVersion();
    HWND tab = TabOf(t_paintWnd);
    if (tab != v.tab || now - v.checked > 400 || ver != v.version) {
        wstring folder = tab ? FolderOf(tab) : L"";
        if (tab != v.tab || folder != v.folder || ver != v.version) {
            v.tab = tab;
            v.folder = folder;
            v.version = ver;
            Rebuild(v);
        }
        v.checked = now;
    }
    if (v.names.empty()) return nullptr;
    auto it = v.names.find(Fold(n < 0 ? wstring(text) : wstring(text, n)));
    return it == v.names.end() ? nullptr : &it->second;
}

// Anti-aliased dot, optionally with a ring in the row's background color so
// overlapping dots stay apart (as in Finder). Premultiplied 32-bit.
static void DrawDot(HDC dc, float cx, float cy, float r, Rgb c, COLORREF ring, bool withRing) {
    float outer = withRing ? r + std::max(1.0f, r * 0.22f) : r;
    int s = (int)ceilf(outer * 2) + 2;
    int x0 = (int)floorf(cx - s / 2.0f), y0 = (int)floorf(cy - s / 2.0f);
    BITMAPINFO bi = {};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), s, -s, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) return;
    DWORD* px = (DWORD*)bits;
    for (int y = 0; y < s; y++)
        for (int x = 0; x < s; x++) {
            float dx = x0 + x + 0.5f - cx, dy = y0 + y + 0.5f - cy, d = sqrtf(dx * dx + dy * dy);
            float in = std::clamp(r + 0.5f - d, 0.0f, 1.0f);
            float out = std::clamp(outer + 0.5f - d, 0.0f, 1.0f) - in;
            float a = in + out;
            BYTE rr = (BYTE)(c.r * in + GetRValue(ring) * out), gg = (BYTE)(c.g * in + GetGValue(ring) * out),
                 bb = (BYTE)(c.b * in + GetBValue(ring) * out);
            px[y * s + x] = ((BYTE)(255 * a) << 24) | (rr << 16) | (gg << 8) | bb;
        }
    HDC mem = CreateCompatibleDC(dc);
    HGDIOBJ old = SelectObject(mem, bmp);
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    GdiAlphaBlend(dc, x0, y0, s, s, mem, 0, 0, s, s, bf);
    SelectObject(mem, old);
    DeleteDC(mem);
    DeleteObject(bmp);
}

static int WINAPI HookDrawTextW(HDC dc, LPCWSTR text, int n, LPRECT rc, UINT flags) {
    // Only single-line, left-aligned names drawn by Explorer's list view.
    if (t_busy || !text || !rc || (flags & (DT_CALCRECT | DT_CENTER | DT_RIGHT | DT_WORDBREAK)) ||
        !(flags & DT_SINGLELINE) || !g_dui)
        return oDrawTextW(dc, text, n, rc, flags);
    HMODULE caller = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       (LPCWSTR)_ReturnAddress(), &caller);
    if (caller != g_dui) return oDrawTextW(dc, text, n, rc, flags);

    t_busy = true;
    const vector<int>* colors = ColorsFor(text, n);
    if (!colors) {
        t_busy = false;
        return oDrawTextW(dc, text, n, rc, flags);
    }
    float h = (float)(rc->bottom - rc->top);
    float d = std::max(7.0f, h * 0.30f), step = d * 0.62f;
    int k = (int)std::min<size_t>(colors->size(), 3);
    float total = d + step * (k - 1), gap = d * 0.55f;
    RECT r2 = *rc;
    r2.right = std::max(r2.left, r2.right - (LONG)ceilf(total + gap));
    int ret = oDrawTextW(dc, text, n, &r2, flags);
    RECT calc = r2;
    oDrawTextW(dc, text, n, &calc, (flags | DT_CALCRECT) & ~DT_END_ELLIPSIS);
    float end = (float)std::min(r2.left + (calc.right - calc.left), r2.right);
    float cy = (rc->top + rc->bottom) / 2.0f, x = end + gap + d / 2;
    COLORREF bg = GetPixel(dc, (int)(x + total), (int)cy);
    if (bg == CLR_INVALID) bg = DarkMode() ? RGB(25, 25, 25) : RGB(255, 255, 255);
    bool dark = DarkMode();
    for (int i = 0; i < k; i++) DrawDot(dc, x + step * i, cy, d / 2, FinderRgb((*colors)[i], dark), bg, i > 0);
    t_busy = false;
    return ret;
}

static HDC WINAPI HookBeginPaint(HWND w, LPPAINTSTRUCT ps) {
    t_paintWnd = w;
    return oBeginPaint(w, ps);
}

static BOOL CALLBACK Repaint(HWND w, LPARAM pid) {
    DWORD p;
    GetWindowThreadProcessId(w, &p);
    wchar_t cls[32];
    if (p == (DWORD)pid && GetClassNameW(w, cls, 32) && !wcscmp(cls, L"CabinetWClass"))
        RedrawWindow(w, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_ERASE);
    return TRUE;
}

static DWORD WINAPI Start(LPVOID) {
    g_dui = GetModuleHandleW(L"dui70.dll");
    if (!g_dui || MH_Initialize() != MH_OK) return 0;
    if (MH_CreateHookApi(L"user32", "DrawTextW", (void*)HookDrawTextW, (void**)&oDrawTextW) != MH_OK ||
        MH_CreateHookApi(L"user32", "BeginPaint", (void*)HookBeginPaint, (void**)&oBeginPaint) != MH_OK ||
        MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
        MH_Uninitialize();
        return 0;
    }
    EnumWindows(Repaint, GetCurrentProcessId());
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = h;
        DisableThreadLibraryCalls(h);
        // Pinned: unloading a DLL with live hooks would crash Explorer.
        HMODULE pin;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, (LPCWSTR)DllMain, &pin);
        if (HANDLE t = CreateThread(nullptr, 0, Start, nullptr, 0, nullptr)) CloseHandle(t);
    }
    return TRUE;
}
