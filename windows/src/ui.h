#pragma once
#include "common.h"
bool BuildFolderIcon(int color, wchar_t kind, const tb::wstring& value, const tb::wstring& customPng, const tb::wstring& outIco);
bool BuildTagIcon(int color, bool all, const tb::wstring& outIco, bool check = false);
bool ImageToPng256(const tb::wstring& src, std::string& png);
bool PickImageFile(tb::wstring& path);
bool ShowNewTagDialog(tb::wstring& name, int& color);
bool ShowSymbolDialog(wchar_t& kind, tb::wstring& value);
