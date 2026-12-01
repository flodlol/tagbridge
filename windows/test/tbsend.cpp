// Test driver: sends one command to the agent, like the context menu does.
// Usage: tbsend "fcolor\t6" path...   (a literal \t is turned into a tab)
#include <windows.h>
#include <cstdio>
#include <string>
int wmain(int argc, wchar_t** argv) {
    if (argc < 2) return 2;
    std::wstring msg = argv[1];
    for (size_t i; (i = msg.find(L"\\t")) != std::wstring::npos;) msg.replace(i, 2, L"\t");
    for (int i = 2; i < argc; i++) msg += L"\n" + std::wstring(argv[i]);
    HWND w = FindWindowExW(HWND_MESSAGE, nullptr, L"TagbridgeAgentWnd", nullptr);
    if (!w) {
        puts("no agent");
        return 1;
    }
    COPYDATASTRUCT cds = {0x54424731, (DWORD)((msg.size() + 1) * 2), (void*)msg.c_str()};
    ULONGLONG t = GetTickCount64();
    DWORD_PTR res = 0;
    LRESULT ok = SendMessageTimeoutW(w, WM_COPYDATA, 0, (LPARAM)&cds, SMTO_ABORTIFHUNG, 5000, &res);
    printf("ok=%d res=%d err=%lu in %llu ms\n", (int)ok, (int)res, GetLastError(), GetTickCount64() - t);
    return 0;
}
