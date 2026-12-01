// Test driver: opens the real shell context menu for files (all registered
// handlers, as Explorer does), prints the Tagbridge submenus, and optionally
// invokes "Submenu>Item". Usage: menutest "Tags>Red" file1 [file2...]  ("-" = print only)
#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <string>
#include <vector>
#include <cstdio>
static int found = -1;
static void Walk(HMENU m, const std::wstring& prefix, const std::wstring& want, int depth) {
    for (int i = 0; i < GetMenuItemCount(m); i++) {
        wchar_t t[256] = {};
        MENUITEMINFOW mi = {sizeof(mi)};
        mi.fMask = MIIM_STRING | MIIM_ID | MIIM_SUBMENU | MIIM_STATE | MIIM_FTYPE;
        mi.dwTypeData = t; mi.cch = 255;
        GetMenuItemInfoW(m, i, TRUE, &mi);
        std::wstring path = prefix.empty() ? t : prefix + L">" + t;
        bool ours = depth > 0 || !wcscmp(t, L"Tags") || wcsstr(t, L"Customize Folder");
        if (ours) wprintf(L"%*s%s%s\n", depth * 2, L"", t, (mi.fState & MFS_CHECKED) ? L"  [x]" : L"");
        if (path == want) found = mi.wID;
        if (mi.hSubMenu && ours) Walk(mi.hSubMenu, path, want, depth + 1);
    }
}
int wmain(int argc, wchar_t** argv) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    std::vector<PIDLIST_ABSOLUTE> abs;
    for (int i = 2; i < argc; i++) { PIDLIST_ABSOLUTE p; if (FAILED(SHParseDisplayName(argv[i], nullptr, &p, 0, nullptr))) { wprintf(L"bad %s\n", argv[i]); return 2; } abs.push_back(p); }
    IShellFolder* parent; PCUITEMID_CHILD child;
    SHBindToParent(abs[0], IID_PPV_ARGS(&parent), &child);
    std::vector<PCUITEMID_CHILD> kids;
    for (auto p : abs) kids.push_back(ILFindLastID(p));
    IContextMenu* cm;
    if (FAILED(parent->GetUIObjectOf(nullptr, (UINT)kids.size(), kids.data(), IID_IContextMenu, nullptr, (void**)&cm))) return 3;
    HMENU m = CreatePopupMenu();
    cm->QueryContextMenu(m, 0, 1, 0x7FFF, CMF_NORMAL);
    Walk(m, L"", argv[1], 0);
    if (wcscmp(argv[1], L"-")) {
        if (found < 0) { wprintf(L"not found: %s\n", argv[1]); return 4; }
        CMINVOKECOMMANDINFO ici = {sizeof(ici)};
        ici.lpVerb = MAKEINTRESOURCEA(found - 1);
        ici.nShow = SW_SHOWNORMAL;
        HRESULT hr = cm->InvokeCommand(&ici);
        wprintf(L"invoke %s: 0x%08X\n", argv[1], (unsigned)hr);
    }
    return 0;
}
