// Icon rendering (WIC + Direct2D) and the two small dialogs.
#include "ui.h"
#include <commctrl.h>
#include <d2d1_3.h>
#include <dwmapi.h>
#include <dwrite.h>
#include <gdiplus.h>
#include <shobjidl.h>
#include <uxtheme.h>
#include <wincodec.h>
#include <cmath>
using namespace tb;

template <class T> struct Com {
    T* p = nullptr;
    ~Com() { if (p) p->Release(); }
    T* operator->() { return p; }
    T** operator&() { return &p; }
    operator T*() { return p; }
};

static IWICImagingFactory* Wic() {
    static IWICImagingFactory* f = nullptr;
    if (!f) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f));
    return f;
}
static ID2D1Factory* D2() {
    static ID2D1Factory* f = nullptr;
    if (!f) D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &f);
    return f;
}
static IDWriteFactory* Dw() {
    static IDWriteFactory* f = nullptr;
    if (!f) DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&f);
    return f;
}

// Straight-alpha BGRA image of the user's own Windows folder icon at a size.
static bool FolderPixels(int size, vector<BYTE>& px) {
    SHSTOCKICONINFO sii = {sizeof(sii)};
    if (FAILED(SHGetStockIconInfo(SIID_FOLDER, SHGSI_ICONLOCATION, &sii))) return false;
    HICON icon = nullptr;
    if (FAILED(SHDefExtractIconW(sii.szPath, sii.iIcon, 0, &icon, nullptr, MAKELONG(size, size))) || !icon)
        return false;
    ICONINFO ii;
    bool ok = false;
    if (GetIconInfo(icon, &ii)) {
        BITMAPINFO bi = {};
        bi.bmiHeader = {sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB};
        px.assign(size * size * 4, 0);
        HDC dc = GetDC(nullptr);
        ok = ii.hbmColor && GetDIBits(dc, ii.hbmColor, 0, size, px.data(), &bi, DIB_RGB_COLORS) == size;
        ReleaseDC(nullptr, dc);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
    }
    DestroyIcon(icon);
    return ok;
}

// Tints the folder's colored parts with a Finder color while keeping its
// shading; the paper inside (unsaturated pixels) stays as it is.
static void Recolor(vector<BYTE>& px, Rgb t) {
    auto sat = [](BYTE* p) {
        int mx = std::max({p[0], p[1], p[2]}), mn = std::min({p[0], p[1], p[2]});
        return mx ? (mx - mn) / (float)mx : 0.0f;
    };
    double sum = 0;
    int n = 0;
    for (size_t i = 0; i < px.size(); i += 4)
        if (px[i + 3] > 128 && sat(&px[i]) > 0.25f) {
            sum += 0.114 * px[i] + 0.587 * px[i + 1] + 0.299 * px[i + 2];
            n++;
        }
    if (!n) return;
    double avg = sum / n;
    for (size_t i = 0; i < px.size(); i += 4) {
        BYTE* p = &px[i];
        if (!p[3]) continue;
        float s = sat(p);
        if (s < 0.15f) continue;
        double f = (0.114 * p[0] + 0.587 * p[1] + 0.299 * p[2]) / avg;
        double w = std::min(1.0, (s - 0.15) / 0.15);  // soft edge between paper and folder
        double c[3] = {(double)t.b, (double)t.g, (double)t.r};
        for (int k = 0; k < 3; k++) {
            double v = f <= 1 ? c[k] * f : c[k] + (255 - c[k]) * std::min(1.0, f - 1);
            p[k] = (BYTE)std::clamp(p[k] * (1 - w) + v * w, 0.0, 255.0);
        }
    }
}

static bool Encode(IWICBitmapSource* src, const GUID& container, std::string& out) {
    Com<IStream> st;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &st))) return false;
    Com<IWICBitmapEncoder> enc;
    Com<IWICBitmapFrameEncode> fr;
    Com<IWICFormatConverter> conv;
    if (FAILED(Wic()->CreateEncoder(container, nullptr, &enc)) || FAILED(enc->Initialize(st, WICBitmapEncoderNoCache)) ||
        FAILED(enc->CreateNewFrame(&fr, nullptr)) || FAILED(fr->Initialize(nullptr)))
        return false;
    UINT w, h;
    src->GetSize(&w, &h);
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    fr->SetSize(w, h);
    fr->SetPixelFormat(&fmt);
    if (FAILED(Wic()->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(src, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                WICBitmapPaletteTypeCustom)) ||
        FAILED(fr->WriteSource(conv, nullptr)) || FAILED(fr->Commit()) || FAILED(enc->Commit()))
        return false;
    HGLOBAL hg;
    GetHGlobalFromStream(st, &hg);
    STATSTG ss;
    st->Stat(&ss, STATFLAG_NONAME);
    out.assign((char*)GlobalLock(hg), (size_t)ss.cbSize.QuadPart);
    GlobalUnlock(hg);
    return true;
}

static bool WriteIco(const wstring& path, const vector<std::pair<int, std::string>>& pngs) {
    std::string f;
    auto w16 = [&](WORD v) { f.append((char*)&v, 2); };
    auto w32 = [&](DWORD v) { f.append((char*)&v, 4); };
    w16(0); w16(1); w16((WORD)pngs.size());
    DWORD off = 6 + 16 * (DWORD)pngs.size();
    for (auto& [s, d] : pngs) {
        f += (char)(s >= 256 ? 0 : s);
        f += (char)(s >= 256 ? 0 : s);
        f += (char)0; f += (char)0;
        w16(1); w16(32); w32((DWORD)d.size()); w32(off);
        off += (DWORD)d.size();
    }
    for (auto& [s, d] : pngs) f += d;
    CreateDirectoryW(IconsDir().c_str(), nullptr);
    return WriteFileAtomic(path, f);
}

// Draws a glyph (symbol font, or an emoji in color) centered in a rect.
static void DrawGlyph(ID2D1RenderTarget* rt, const wstring& text, bool emoji, D2D1_RECT_F r, float em, D2D1_COLOR_F c) {
    static const wchar_t* fonts[] = {L"Segoe Fluent Icons", L"Segoe MDL2 Assets"};
    const wchar_t* family = emoji ? L"Segoe UI Emoji" : fonts[0];
    if (!emoji) {
        Com<IDWriteFontCollection> col;
        Dw()->GetSystemFontCollection(&col, FALSE);
        UINT32 idx;
        BOOL exists = FALSE;
        if (col) col->FindFamilyName(fonts[0], &idx, &exists);
        if (!exists) family = fonts[1];
    }
    Com<IDWriteTextFormat> tf;
    if (FAILED(Dw()->CreateTextFormat(family, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                      DWRITE_FONT_STRETCH_NORMAL, em, L"", &tf)))
        return;
    tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    Com<ID2D1SolidColorBrush> br;
    rt->CreateSolidColorBrush(c, &br);
    rt->DrawText(text.c_str(), (UINT32)text.size(), tf, r, br,
                 emoji ? D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT : D2D1_DRAW_TEXT_OPTIONS_NONE);
}

// A WIC bitmap of size x size, premultiplied, filled from straight BGRA.
static bool MakeBitmap(int size, const vector<BYTE>* straight, IWICBitmap** out) {
    if (FAILED(Wic()->CreateBitmap(size, size, GUID_WICPixelFormat32bppPBGRA, WICBitmapCacheOnLoad, out))) return false;
    if (!straight) return true;
    WICRect rc = {0, 0, size, size};
    Com<IWICBitmapLock> lk;
    if (FAILED((*out)->Lock(&rc, WICBitmapLockWrite, &lk))) return false;
    UINT n;
    BYTE* d;
    lk->GetDataPointer(&n, &d);
    UINT stride;
    lk->GetStride(&stride);
    for (int y = 0; y < size; y++)
        for (int x = 0; x < size; x++) {
            const BYTE* s = &(*straight)[(y * size + x) * 4];
            BYTE* p = d + y * stride + x * 4;
            p[0] = (BYTE)(s[0] * s[3] / 255);
            p[1] = (BYTE)(s[1] * s[3] / 255);
            p[2] = (BYTE)(s[2] * s[3] / 255);
            p[3] = s[3];
        }
    return true;
}

static ID2D1RenderTarget* TargetFor(IWICBitmap* bmp) {
    ID2D1RenderTarget* rt = nullptr;
    D2D1_RENDER_TARGET_PROPERTIES p = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
    D2()->CreateWicBitmapRenderTarget(bmp, p, &rt);
    return rt;
}

// Loads any image WIC reads (largest frame), fitted into size x size.
static bool LoadFitted(const wstring& file, int size, IWICBitmap** out) {
    Com<IWICBitmapDecoder> dec;
    if (FAILED(Wic()->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)))
        return false;
    UINT frames = 0, best = 0, bestW = 0;
    dec->GetFrameCount(&frames);
    for (UINT i = 0; i < frames; i++) {
        Com<IWICBitmapFrameDecode> f;
        UINT w, h;
        if (SUCCEEDED(dec->GetFrame(i, &f)) && SUCCEEDED(f->GetSize(&w, &h)) && w > bestW) {
            bestW = w;
            best = i;
        }
    }
    Com<IWICBitmapFrameDecode> fr;
    Com<IWICFormatConverter> conv;
    Com<IWICBitmapScaler> sc;
    if (FAILED(dec->GetFrame(best, &fr)) || FAILED(Wic()->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(fr, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                WICBitmapPaletteTypeCustom)))
        return false;
    UINT w, h;
    conv->GetSize(&w, &h);
    double k = (double)size / std::max(w, h);
    UINT sw = std::max(1u, (UINT)lround(w * k)), sh = std::max(1u, (UINT)lround(h * k));
    if (FAILED(Wic()->CreateBitmapScaler(&sc)) || FAILED(sc->Initialize(conv, sw, sh, WICBitmapInterpolationModeHighQualityCubic)))
        return false;
    if (!MakeBitmap(size, nullptr, out)) return false;
    vector<BYTE> buf(sw * sh * 4);
    sc->CopyPixels(nullptr, sw * 4, (UINT)buf.size(), buf.data());
    WICRect rc = {0, 0, size, size};
    Com<IWICBitmapLock> lk;
    if (FAILED((*out)->Lock(&rc, WICBitmapLockWrite, &lk))) return false;
    UINT n, stride;
    BYTE* d;
    lk->GetDataPointer(&n, &d);
    lk->GetStride(&stride);
    UINT ox = (size - sw) / 2, oy = (size - sh) / 2;
    for (UINT y = 0; y < sh; y++) memcpy(d + (oy + y) * stride + ox * 4, &buf[y * sw * 4], sw * 4);
    return true;
}

// Draws Material symbol i, filled with c, into the square at (x, y).
static void DrawSymbol(ID2D1RenderTarget* rt, int i, float x, float y, float size, D2D1_COLOR_F c) {
    Com<ID2D1DeviceContext5> dc;
    if (FAILED(rt->QueryInterface(IID_PPV_ARGS(&dc)))) return;
    char svg[12288];
    int n = snprintf(svg, sizeof(svg),
                     "<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 -960 960 960\"><path fill=\"#%02X%02X%02X\" "
                     "fill-opacity=\"%.3f\" d=\"%s\"/></svg>",
                     (int)(c.r * 255), (int)(c.g * 255), (int)(c.b * 255), c.a, kSymbols[i].path);
    if (n <= 0 || n >= (int)sizeof(svg)) return;
    Com<IStream> st;
    st.p = SHCreateMemStream((const BYTE*)svg, n);
    Com<ID2D1SvgDocument> doc;
    if (!st || FAILED(dc->CreateSvgDocument(st, D2D1::SizeF(size, size), &doc))) return;
    D2D1_MATRIX_3X2_F old;
    dc->GetTransform(&old);
    dc->SetTransform(D2D1::Matrix3x2F::Translation(x, y) * old);
    dc->DrawSvgDocument(doc);
    dc->SetTransform(old);
}

// The folder's front face along the center column: first and last opaque rows.
static void FrontFace(const vector<BYTE>& px, int s, float& top, float& bottom) {
    top = s * 0.25f, bottom = s * 0.85f;
    int x = s / 2, first = -1, last = -1;
    for (int y = 0; y < s; y++)
        if (px[(y * s + x) * 4 + 3] > 128) {
            if (first < 0) first = y;
            last = y;
        }
    if (first >= 0 && last > first) top = (float)first, bottom = (float)last + 1;
}

bool BuildFolderIcon(int color, wchar_t kind, const wstring& value, const wstring& customPng, const wstring& outIco) {
    static const int sizes[] = {16, 20, 24, 32, 40, 48, 64, 96, 256};
    vector<std::pair<int, std::string>> pngs;
    for (int s : sizes) {
        Com<IWICBitmap> bmp;
        if (kind == L'i') {
            if (!LoadFitted(customPng, s, &bmp)) return false;
        } else {
            vector<BYTE> px;
            if (!FolderPixels(s, px)) return false;
            Rgb base = color ? FinderRgb(color, false) : Rgb{0, 0, 0};
            if (color) Recolor(px, base);
            float top, bottom;
            FrontFace(px, s, top, bottom);
            if (!MakeBitmap(s, &px, &bmp)) return false;
            int sym = kind == L's' ? SymbolIndex(value) : -1;
            bool emoji = kind == L'e' && !value.empty();  // only ever comes from a Mac
            if ((sym >= 0 || emoji) && s >= 20) {
                Com<ID2D1RenderTarget> rt;
                rt.p = TargetFor(bmp);
                if (rt) {
                    rt->BeginDraw();
                    // Tahoe embosses symbols in a deeper shade of the folder.
                    Rgb sc = color ? base : Rgb{196, 140, 20};
                    D2D1_COLOR_F c = D2D1::ColorF(sc.r * 0.6f / 255, sc.g * 0.6f / 255, sc.b * 0.6f / 255, 0.92f);
                    float face = bottom - top, cy = (top + bottom) / 2, g = face * 0.56f;
                    if (sym >= 0) DrawSymbol(rt, sym, (s - g) / 2, cy - g / 2, g, c);
                    else DrawGlyph(rt, value, true, D2D1::RectF(0, top, (float)s, bottom), face * 0.5f, c);
                    rt->EndDraw();
                }
            }
        }
        std::string png;
        if (!Encode(bmp, GUID_ContainerFormatPng, png)) return false;
        pngs.push_back({s, png});
    }
    return WriteIco(outIco, pngs);
}

bool BuildTagIcon(int color, bool all, const wstring& outIco, bool check) {
    static const int sizes[] = {16, 20, 24, 32, 48, 64, 256};
    vector<std::pair<int, std::string>> pngs;
    for (int s : sizes) {
        Com<IWICBitmap> bmp;
        if (!MakeBitmap(s, nullptr, &bmp)) return false;
        Com<ID2D1RenderTarget> rt;
        rt.p = TargetFor(bmp);
        if (!rt) return false;
        rt->BeginDraw();
        rt->Clear(D2D1::ColorF(0, 0, 0, 0));
        auto dot = [&](float cx, float r, int c, bool ring) {
            Rgb k = FinderRgb(c, false);
            Com<ID2D1SolidColorBrush> br;
            rt->CreateSolidColorBrush(D2D1::ColorF(k.r / 255.f, k.g / 255.f, k.b / 255.f), &br);
            auto e = D2D1::Ellipse(D2D1::Point2F(cx, s / 2.f), r, r);
            if (ring) rt->DrawEllipse(e, br, std::max(1.f, s / 14.f));
            else rt->FillEllipse(e, br);
        };
        if (all) {
            float r = s * 0.22f;
            dot(s * 0.28f, r, 6, false);
            dot(s * 0.50f, r, 5, false);
            dot(s * 0.72f, r, 4, false);
        } else {
            float r = check ? s * 0.42f : s * 0.30f;
            dot(s / 2.f, r, color, color == 0 && !check);
            if (check) {  // selected: a checkmark inside the dot
                if (color == 0) dot(s / 2.f, r, 1, false);
                Com<ID2D1SolidColorBrush> w;
                rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1), &w);
                Com<ID2D1PathGeometry> g;
                D2()->CreatePathGeometry(&g);
                Com<ID2D1GeometrySink> sink;
                g->Open(&sink);
                sink->BeginFigure(D2D1::Point2F(s * 0.31f, s * 0.51f), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddLine(D2D1::Point2F(s * 0.44f, s * 0.64f));
                sink->AddLine(D2D1::Point2F(s * 0.69f, s * 0.38f));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                Com<ID2D1StrokeStyle> ss;
                D2()->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                                    D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND),
                                        nullptr, 0, &ss);
                rt->DrawGeometry(g, w, s * 0.09f, ss);
            }
        }
        rt->EndDraw();
        std::string png;
        if (!Encode(bmp, GUID_ContainerFormatPng, png)) return false;
        pngs.push_back({s, png});
    }
    return WriteIco(outIco, pngs);
}

bool ImageToPng256(const wstring& src, std::string& png) {
    Com<IWICBitmap> bmp;
    return LoadFitted(src, 256, &bmp) && Encode(bmp, GUID_ContainerFormatPng, png);
}

bool PickImageFile(wstring& path) {
    Com<IFileOpenDialog> d;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return false;
    COMDLG_FILTERSPEC f[] = {{L"Images", L"*.png;*.ico;*.jpg;*.jpeg;*.bmp;*.gif;*.tif;*.tiff;*.webp;*.heic"}};
    d->SetFileTypes(1, f);
    d->SetTitle(L"Choose a folder icon");
    if (d->Show(nullptr) != S_OK) return false;
    Com<IShellItem> it;
    PWSTR p = nullptr;
    if (FAILED(d->GetResult(&it)) || FAILED(it->GetDisplayName(SIGDN_FILESYSPATH, &p))) return false;
    path = p;
    CoTaskMemFree(p);
    return true;
}

// ---------------------------------------------------------------------------
// Dialogs: plain windows that follow the system light/dark setting.
// ---------------------------------------------------------------------------

// A premultiplied 32-bit bitmap of a symbol, for owner-drawn buttons.
static HBITMAP SymbolBitmap(int i, int size, COLORREF color) {
    Com<IWICBitmap> bmp;
    if (size <= 0 || !MakeBitmap(size, nullptr, &bmp)) return nullptr;
    Com<ID2D1RenderTarget> rt;
    rt.p = TargetFor(bmp);
    if (!rt) return nullptr;
    rt->BeginDraw();
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    DrawSymbol(rt, i, 0, 0, (float)size, D2D1::ColorF(GetRValue(color) / 255.f, GetGValue(color) / 255.f, GetBValue(color) / 255.f));
    rt->EndDraw();
    BITMAPINFO bi = {};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB};
    void* bits;
    HBITMAP h = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (h) bmp->CopyPixels(nullptr, size * 4, size * size * 4, (BYTE*)bits);
    return h;
}

namespace {
struct Dlg {
    HWND wnd = nullptr, edit = nullptr;
    bool done = false, ok = false, dark = false;
    int dpi = 96;
    HFONT font = nullptr;
    HBRUSH bg = nullptr, editBg = nullptr;
    vector<HWND> swatches;
    int selColor = 0;   // new-tag dialog
    int selSymbol = -1; // symbol dialog
    bool symbolMode = false;
    const int* colorMap = nullptr;  // swatch index -> Finder color
    int S(int v) const { return MulDiv(v, dpi, 96); }
};

COLORREF BgColor(bool dark) { return dark ? RGB(32, 32, 32) : RGB(249, 249, 249); }
COLORREF TextColor(bool dark) { return dark ? RGB(255, 255, 255) : RGB(26, 26, 26); }
COLORREF Accent() {
    DWORD c = 0;
    BOOL op;
    if (SUCCEEDED(DwmGetColorizationColor(&c, &op))) return RGB((c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
    return RGB(0, 120, 215);
}

void DrawSwatch(Dlg* d, DRAWITEMSTRUCT* di) {
    int i = (int)GetWindowLongPtrW(di->hwndItem, GWLP_USERDATA);
    HDC dc = di->hDC;
    RECT r = di->rcItem;
    FillRect(dc, &r, d->bg);
    Gdiplus::Graphics g(dc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    if (di->CtlID == IDOK || di->CtlID == IDCANCEL) {  // Windows 11 style buttons, light or dark
        bool ok = di->CtlID == IDOK, down = di->itemState & ODS_SELECTED;
        COLORREF a = Accent();
        Gdiplus::Color fill = ok ? Gdiplus::Color(255, GetRValue(a), GetGValue(a), GetBValue(a))
                                 : d->dark ? Gdiplus::Color(255, 55, 55, 55) : Gdiplus::Color(255, 254, 254, 254);
        if (down) fill = Gdiplus::Color(200, fill.GetR(), fill.GetG(), fill.GetB());
        Gdiplus::GraphicsPath p;
        float x = r.left + 0.5f, y = r.top + 0.5f, w = r.right - r.left - 1.f, h = r.bottom - r.top - 1.f, c = (float)d->S(8);
        p.AddArc(x, y, c, c, 180, 90);
        p.AddArc(x + w - c, y, c, c, 270, 90);
        p.AddArc(x + w - c, y + h - c, c, c, 0, 90);
        p.AddArc(x, y + h - c, c, c, 90, 90);
        p.CloseFigure();
        Gdiplus::SolidBrush b(fill);
        g.FillPath(&b, &p);
        Gdiplus::Pen pen(d->dark ? Gdiplus::Color(40, 255, 255, 255) : Gdiplus::Color(30, 0, 0, 0), 1);
        g.DrawPath(&pen, &p);
        SetBkMode(dc, TRANSPARENT);
        bool lightText = ok ? (GetRValue(a) * 299 + GetGValue(a) * 587 + GetBValue(a) * 114) / 1000 < 150 : d->dark;
        SetTextColor(dc, lightText ? RGB(255, 255, 255) : RGB(26, 26, 26));
        HFONT o = (HFONT)SelectObject(dc, d->font);
        DrawTextW(dc, ok ? L"OK" : L"Cancel", -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, o);
        return;
    }
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    float w = (float)(r.right - r.left), h = (float)(r.bottom - r.top);
    int ci = d->colorMap ? d->colorMap[i] : i;
    bool selected = d->symbolMode ? d->selSymbol == i : d->selColor == ci;
    COLORREF ac = Accent();
    if (d->symbolMode) {
        if (selected) {
            Gdiplus::SolidBrush sb(Gdiplus::Color(60, GetRValue(ac), GetGValue(ac), GetBValue(ac)));
            g.FillRectangle(&sb, 1.f, 1.f, w - 2, h - 2);
        }
        int g = (int)std::min(w, h) * 6 / 10;
        HBITMAP bm = SymbolBitmap(i, g, TextColor(d->dark));
        if (bm) {
            HDC mem = CreateCompatibleDC(dc);
            HGDIOBJ o = SelectObject(mem, bm);
            BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            AlphaBlend(dc, r.left + ((int)w - g) / 2, r.top + ((int)h - g) / 2, g, g, mem, 0, 0, g, g, bf);
            SelectObject(mem, o);
            DeleteDC(mem);
            DeleteObject(bm);
        }
        return;
    }
    float rad = std::min(w, h) * 0.32f, cx = w / 2, cy = h / 2;
    Rgb c = FinderRgb(ci, d->dark);
    if (ci == 0) {
        Gdiplus::Pen p(Gdiplus::Color(255, c.r, c.g, c.b), (float)d->S(2));
        g.DrawEllipse(&p, cx - rad + 1, cy - rad + 1, 2 * rad - 2, 2 * rad - 2);
    } else {
        Gdiplus::SolidBrush b(Gdiplus::Color(255, c.r, c.g, c.b));
        g.FillEllipse(&b, cx - rad, cy - rad, 2 * rad, 2 * rad);
    }
    if (selected) {
        Gdiplus::Pen p(Gdiplus::Color(255, GetRValue(ac), GetGValue(ac), GetBValue(ac)), (float)d->S(2));
        float o = rad + d->S(4);
        g.DrawEllipse(&p, cx - o, cy - o, 2 * o, 2 * o);
    }
}

LRESULT CALLBACK DlgProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    Dlg* d = (Dlg*)GetWindowLongPtrW(h, GWLP_USERDATA);
    switch (m) {
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
            SetTextColor((HDC)wp, TextColor(d->dark));
            SetBkColor((HDC)wp, BgColor(d->dark));
            return (LRESULT)d->bg;
        case WM_CTLCOLOREDIT:
            SetTextColor((HDC)wp, TextColor(d->dark));
            SetBkColor((HDC)wp, d->dark ? RGB(45, 45, 45) : RGB(255, 255, 255));
            return (LRESULT)d->editBg;
        case WM_ERASEBKGND: {
            RECT r;
            GetClientRect(h, &r);
            FillRect((HDC)wp, &r, d->bg);
            return 1;
        }
        case WM_DRAWITEM:
            DrawSwatch(d, (DRAWITEMSTRUCT*)lp);
            return TRUE;
        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id == IDOK || id == IDCANCEL) {
                d->ok = id == IDOK;
                d->done = true;
            } else if (id >= 1000 && HIWORD(wp) == BN_CLICKED) {
                if (d->symbolMode) {
                    d->selSymbol = id - 1000;
                    SetWindowTextW(d->edit, L"");
                } else {
                    d->selColor = d->colorMap ? d->colorMap[id - 1000] : id - 1000;
                }
                for (HWND s : d->swatches) InvalidateRect(s, nullptr, FALSE);
            } else if (id == 100 && HIWORD(wp) == EN_CHANGE && d->symbolMode && GetWindowTextLengthW(d->edit) > 0) {
                d->selSymbol = -1;
                for (HWND s : d->swatches) InvalidateRect(s, nullptr, FALSE);
            }
            return 0;
        }
        case WM_CLOSE:
            d->done = true;
            return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

// Builds a window: title, a label, an edit, a grid of owner-drawn buttons,
// OK/Cancel. Returns after the user closes it.
bool RunDialog(Dlg& d, const wchar_t* title, const wchar_t* label, const wchar_t* cue, int count, int cols,
               int cell, wstring& text) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSW wc = {};
        wc.lpfnWndProc = DlgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"TagbridgeDlg";
        RegisterClassW(&wc);
        reg = true;
    }
    ULONG_PTR gdiTok;
    Gdiplus::GdiplusStartupInput gsi;
    Gdiplus::GdiplusStartup(&gdiTok, &gsi, nullptr);

    d.dark = DarkMode();
    POINT pt;
    GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    UINT dx = 96, dy = 96;
    using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
    if (auto f = (GetDpiForMonitorFn)GetProcAddress(LoadLibraryW(L"shcore.dll"), "GetDpiForMonitor")) f(mon, 0, &dx, &dy);
    d.dpi = dx;
    NONCLIENTMETRICSW ncm = {sizeof(ncm)};
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0, d.dpi);
    d.font = CreateFontIndirectW(&ncm.lfMessageFont);
    d.bg = CreateSolidBrush(BgColor(d.dark));
    d.editBg = CreateSolidBrush(d.dark ? RGB(45, 45, 45) : RGB(255, 255, 255));

    int pad = d.S(16), W = std::max(d.S(320), pad * 2 + cols * d.S(cell));
    int rows = (count + cols - 1) / cols;
    int y = pad;
    RECT wr = {0, 0, W, 0};
    int H = pad + d.S(26) + (cue ? d.S(42) : 0) + rows * d.S(cell) + d.S(16) + d.S(32) + pad;
    wr.bottom = H;
    DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
    AdjustWindowRectExForDpi(&wr, style, FALSE, WS_EX_DLGMODALFRAME, d.dpi);
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
    int x0 = std::clamp((int)pt.x - ww / 2, (int)mi.rcWork.left, (int)mi.rcWork.right - ww);
    int y0 = std::clamp((int)pt.y - wh / 3, (int)mi.rcWork.top, (int)mi.rcWork.bottom - wh);
    d.wnd = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, L"TagbridgeDlg", title, style, x0, y0, ww, wh, nullptr,
                            nullptr, GetModuleHandleW(nullptr), nullptr);
    SetWindowLongPtrW(d.wnd, GWLP_USERDATA, (LONG_PTR)&d);
    BOOL dk = d.dark;
    DwmSetWindowAttribute(d.wnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dk, sizeof(dk));
    int round = 2;
    DwmSetWindowAttribute(d.wnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &round, sizeof(round));

    auto mk = [&](const wchar_t* cls, const wchar_t* t, DWORD st, int x, int yy, int w, int hh, int id) {
        HWND c = CreateWindowExW(0, cls, t, WS_CHILD | WS_VISIBLE | st, x, yy, w, hh, d.wnd, (HMENU)(INT_PTR)id,
                                 GetModuleHandleW(nullptr), nullptr);
        SendMessageW(c, WM_SETFONT, (WPARAM)d.font, TRUE);
        return c;
    };
    mk(L"STATIC", label, 0, pad, y, W - 2 * pad, d.S(20), -1);
    y += d.S(26);
    if (cue) {
        d.edit = mk(L"EDIT", text.c_str(), WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL, pad, y, W - 2 * pad, d.S(30), 100);
        SendMessageW(d.edit, EM_SETCUEBANNER, TRUE, (LPARAM)cue);
        SendMessageW(d.edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELONG(d.S(6), d.S(6)));
        if (d.dark) SetWindowTheme(d.edit, L"DarkMode_CFD", nullptr);
        y += d.S(42);
    }
    int gx = (W - cols * d.S(cell)) / 2;
    for (int i = 0; i < count; i++) {
        HWND b = mk(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, gx + (i % cols) * d.S(cell), y + (i / cols) * d.S(cell),
                    d.S(cell), d.S(cell), 1000 + i);
        SetWindowLongPtrW(b, GWLP_USERDATA, i);
        d.swatches.push_back(b);
    }
    y += rows * d.S(cell) + d.S(16);
    int bw = d.S(96);
    HWND okb = mk(L"BUTTON", L"OK", WS_TABSTOP | BS_OWNERDRAW, W - pad - 2 * bw - d.S(8), y, bw, d.S(32), IDOK);
    mk(L"BUTTON", L"Cancel", WS_TABSTOP | BS_OWNERDRAW, W - pad - bw, y, bw, d.S(32), IDCANCEL);
    ShowWindow(d.wnd, SW_SHOW);
    SetForegroundWindow(d.wnd);
    SetFocus(d.edit ? d.edit : d.swatches.empty() ? okb : d.swatches[std::max(0, d.selSymbol)]);

    MSG msg;
    while (!d.done && GetMessageW(&msg, nullptr, 0, 0)) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            d.done = true;
            break;
        }
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
            d.ok = d.done = true;
            break;
        }
        if (!IsDialogMessageW(d.wnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (d.edit) {
    int n = GetWindowTextLengthW(d.edit);
    text.assign(n, L'\0');
    if (n) GetWindowTextW(d.edit, text.data(), n + 1);
    }
    DestroyWindow(d.wnd);
    DeleteObject(d.font);
    DeleteObject(d.bg);
    DeleteObject(d.editBg);
    Gdiplus::GdiplusShutdown(gdiTok);
    return d.ok;
}
}  // namespace

bool ShowNewTagDialog(wstring& name, int& color) {
    static const int order[8] = {0, 6, 7, 5, 2, 4, 3, 1};
    Dlg d;
    d.selColor = color;
    d.colorMap = order;
    wstring text = name;
    bool ok = RunDialog(d, L"New Tag", L"Name", L"Tag name", 8, 8, 36, text);
    name = Clean(text);
    while (!name.empty() && name.back() == L' ') name.pop_back();
    while (!name.empty() && name.front() == L' ') name.erase(0, 1);
    color = d.selColor;
    return ok && !name.empty();
}

bool ShowSymbolDialog(wchar_t& kind, wstring& value) {
    Dlg d;
    d.symbolMode = true;
    const int n = (int)(sizeof(kSymbols) / sizeof(kSymbols[0]));
    if (kind == L's') d.selSymbol = SymbolIndex(value);
    wstring text;
    if (!RunDialog(d, L"Symbol", L"Choose a symbol for the folder", nullptr, n, 8, 44, text) || d.selSymbol < 0)
        return false;
    kind = L's';
    value = kSymbols[d.selSymbol].sf;
    return true;
}
