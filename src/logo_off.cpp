// logo_off.cpp  --  the off picture as Custom's logo on the wheel (see logo_off.hpp).
#include "logo_off.hpp"

#include <vise.h>
#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <iterator>
#include <vector>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace fm {

namespace {

// The start of VISE's game UI table, vise_gameui_api_v1 (core/include/vise/game_ui.hpp; the same layout in VISE
// 0.4 to 0.7), up to picture_bind. The table only grows at its end. The 33 entries from status to radio_tile_set
// aren't used.
struct GameUi {
    uint32_t size, version, available, reserved;
    void* ctx;
    void* unused[33];
    vise_status_t (VISE_CALL* picture_load)(void* ctx, const char* path, const char* name, uint64_t* out_key);
    vise_status_t (VISE_CALL* picture_release)(void* ctx, uint64_t key);
    vise_status_t (VISE_CALL* picture_bind)(void* ctx, uint64_t asset_key, uint64_t picture_key);
};
static_assert(offsetof(GameUi, picture_load) == 0x18 + 33 * sizeof(void*), "VISE game UI table layout");
using GetGameUi = int (VISE_CALL*)(void* out_api, uint32_t api_size);

LogFn g_log = nullptr;
bool g_started = false;
// The pictures VISE shows on Custom's logo slot (issue #101: no DirectStorage hook where VISE can do this).
struct Picture {
    std::wstring source;     // the user's file; empty: the CUSTOM artwork inside this plugin
    std::wstring file;       // its square copy in VISE's scripts folder
    const char* name = "";
    uint64_t key = 0;        // loaded into VISE (0 = not yet)
    bool failed = false;     // can't be used; not tried again
};
Picture g_on;                // Custom's logo
bool g_custom = false;       // Custom's logo comes from VISE (logo_pictures_start)
// The stations of your own: their pictures (Picture::name points into `name`) and their keys on the wheel.
struct StationPicture {
    Picture p;
    std::string name;
    uint64_t asset = 0;      // the key the station's place on the wheel asks for (that of the picture's name)
    bool done = false;       // loaded, or its fallback (Custom's logo) bound
    int index = 0;           // your station n
    uint64_t cover = 0;      // the cover bound over its logo (0 = none)
};
std::vector<StationPicture> g_stations;
int g_station_failed = 0;
Picture g_off;               // the off logo (optional: no source file)
bool g_has_off = false;
GameUi g_ui{};
bool g_ui_ok = false;
bool g_ui_off = false;       // this VISE has no pictures: the plugin's own logo hook takes over
double g_timer = 0, g_ui_wait = 0;
uint64_t g_bound = 0;        // the picture on Custom's logo now (0 = the game's own)
int g_release_tries = 0;

// The playing song's cover as a wheel picture. Two slots take turns, so the old picture stays up
// until the new one is loaded and bound.
std::shared_ptr<const CoverImage> g_cover_want, g_cover_have;
int g_cover_station = 0, g_cover_slot = 0;
Picture g_cover_pic[2];
uint64_t g_cover_key = 0;        // the loaded cover (0 = none)
std::wstring g_cover_dir;

#define LOG(...) do { if (g_log) g_log(__VA_ARGS__); } while (0)

template <typename T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

std::string utf8(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring trim(std::wstring s)
{
    while (!s.empty() && (s.back() == L' ' || s.back() == L'\t' || s.back() == L'\r' || s.back() == L'"')) s.pop_back();
    size_t a = 0;
    while (a < s.size() && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'"')) ++a;
    return s.substr(a);
}

// VISE's scripts folder: scripts_dir= in vise.ini beside vise_core.dll, "scripts" when it isn't set.
std::wstring scripts_folder(const std::wstring& root)
{
    std::wstring dir = L"scripts";
    if (FILE* f = _wfopen((root + L"\\vise.ini").c_str(), L"rb")) {
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            const size_t eq = s.find('=');
            if (eq == std::string::npos) continue;
            std::string k = s.substr(0, eq);
            while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
            while (!k.empty() && (k.front() == ' ' || k.front() == '\t')) k.erase(k.begin());
            if (k != "scripts_dir") continue;
            const std::string v = s.substr(eq + 1);
            std::wstring w(v.size(), L'\0');
            w.resize(MultiByteToWideChar(CP_UTF8, 0, v.data(), (int)v.size(), w.data(), (int)w.size()));
            w = trim(w);
            if (!w.empty()) dir = w;
        }
        fclose(f);
    }
    return dir.size() > 1 && dir[1] == L':' ? dir : root + L"\\" + dir;
}

// The picture in `file` cut to a square from its middle (one that isn't 1:1 isn't squeezed), at most px wide, as
// JPEG bytes. Empty when it can't be read.
std::string square_jpeg(const std::wstring& file, int px, float quality)
{
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::string out;
    IWICImagingFactory* f = nullptr;
    IWICBitmapDecoder* dec = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICBitmapClipper* clip = nullptr;
    IWICBitmapScaler* scaler = nullptr;
    IWICFormatConverter* conv = nullptr;
    IStream* mem = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* fe = nullptr;
    IPropertyBag2* props = nullptr;
    UINT w = 0, h = 0;
    if (px > 0 &&
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&w, &h)) && w && h) {
        const UINT side = std::min(w, h);
        const WICRect middle{(INT)((w - side) / 2), (INT)((h - side) / 2), (INT)side, (INT)side};
        const UINT to = std::min<UINT>(side, (UINT)px);
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
        if (SUCCEEDED(f->CreateBitmapClipper(&clip)) && SUCCEEDED(clip->Initialize(frame, &middle)) &&
            SUCCEEDED(f->CreateBitmapScaler(&scaler)) &&
            SUCCEEDED(scaler->Initialize(clip, to, to, WICBitmapInterpolationModeFant)) &&
            SUCCEEDED(f->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(scaler, GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone, nullptr, 0,
                                       WICBitmapPaletteTypeCustom)) &&
            SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &mem)) &&
            SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc)) &&
            SUCCEEDED(enc->Initialize(mem, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fe, &props))) {
            PROPBAG2 opt{};
            opt.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT v;
            VariantInit(&v);
            v.vt = VT_R4;
            v.fltVal = quality;
            props->Write(1, &opt, &v);
            HGLOBAL g = nullptr;
            STATSTG st{};
            if (SUCCEEDED(fe->Initialize(props)) && SUCCEEDED(fe->SetSize(to, to)) && SUCCEEDED(fe->SetPixelFormat(&fmt)) &&
                IsEqualGUID(fmt, GUID_WICPixelFormat24bppBGR) && SUCCEEDED(fe->WriteSource(conv, nullptr)) &&
                SUCCEEDED(fe->Commit()) && SUCCEEDED(enc->Commit()) && SUCCEEDED(GetHGlobalFromStream(mem, &g)) &&
                SUCCEEDED(mem->Stat(&st, STATFLAG_NONAME)))
                if (const void* p = GlobalLock(g)) {
                    out.assign((const char*)p, (size_t)st.cbSize.QuadPart);
                    GlobalUnlock(g);
                }
        }
    }
    release(props); release(fe); release(enc); release(mem); release(conv); release(scaler); release(clip);
    release(frame); release(dec); release(f);
    if (SUCCEEDED(init)) CoUninitialize();
    return out;
}

bool get_ui()
{
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    const auto get = core ? reinterpret_cast<GetGameUi>(GetProcAddress(core, "vise_core_get_gameui_api")) : nullptr;
    if (!get) {
        LOG("logo: this VISE has no game UI pictures");
        g_ui_off = true;
        return false;
    }
    GameUi ui{};
    if (!get(&ui, (uint32_t)sizeof ui)) return false;   // not published yet
    if (ui.version != 1 || ui.size < offsetof(GameUi, picture_bind) + sizeof ui.picture_bind || !ui.ctx ||
        !ui.picture_load || !ui.picture_release || !ui.picture_bind) {
        LOG("logo: this VISE can't show pictures on the wheel (VISE 0.4 or later can)");
        g_ui_off = true;
        return false;
    }
    g_ui = ui;
    g_ui_ok = true;
    return true;
}

// The CUSTOM artwork inside this plugin (a PNG resource), written out so it can be cut square like a user's file.
bool write_bundled(const std::wstring& to)
{
    HMODULE self = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&write_bundled), &self))
        return false;
    const HRSRC info = FindResourceW(self, L"RADIO_DEFAULT_LOGO", MAKEINTRESOURCEW(10));   // RCDATA
    const HGLOBAL data = info ? LoadResource(self, info) : nullptr;
    const void* bytes = data ? LockResource(data) : nullptr;
    const DWORD size = info ? SizeofResource(self, info) : 0;
    if (!bytes || !size) return false;
    FILE* f = _wfopen(to.c_str(), L"wb");
    if (!f) return false;
    bool ok = fwrite(bytes, 1, size, f) == size;
    ok = fclose(f) == 0 && ok;
    return ok;
}

// Loads one picture into VISE (once). True when it is loaded; a lasting failure marks it unusable.
bool load(Picture& p)
{
    if (p.key) return true;
    if (p.failed) return false;
    if (GetFileAttributesW(p.file.c_str()) == INVALID_FILE_ATTRIBUTES) {
        CreateDirectoryW(p.file.substr(0, p.file.find_last_of(L'\\')).c_str(), nullptr);
        std::wstring source = p.source;
        const std::wstring bundled = p.file + L".png";
        if (source.empty()) source = write_bundled(bundled) ? bundled : std::wstring{};
        // Square, cut from the middle: the wheel would squeeze a picture that isn't 1:1.
        const std::string jpeg = source.empty() ? std::string{} : square_jpeg(source, 256, 0.92f);
        if (p.source.empty()) DeleteFileW(bundled.c_str());
        bool written = false;
        if (!jpeg.empty())
            if (FILE* f = _wfopen(p.file.c_str(), L"wb")) {
                written = fwrite(jpeg.data(), 1, jpeg.size(), f) == jpeg.size();
                written = fclose(f) == 0 && written;
            }
        if (!written) {
            DeleteFileW(p.file.c_str());
            LOG(jpeg.empty() ? "logo: couldn't read %s" : "logo: couldn't put %s into VISE's scripts folder", p.name);
            p.failed = true;
            return false;
        }
    }
    const vise_status_t st = g_ui.picture_load(g_ui.ctx, utf8(p.file).c_str(), p.name, &p.key);
    if (st == VISE_OK && p.key) return true;
    p.key = 0;
    if (st != VISE_ERR_UNAVAILABLE) {   // UNAVAILABLE: not this moment, again next time
        LOG("logo: VISE didn't take %s (status %d%s)", p.name, (int)st,
            st == VISE_ERR_OUT_OF_MEMORY ? ": its pictures are all in use" : "");
        p.failed = true;
        DeleteFileW(p.file.c_str());
    }
    return false;
}

// 24-bit BMP, which square_jpeg reads like any other picture file.
bool write_bmp(const std::wstring& to, const CoverImage& c)
{
    if (c.w <= 0 || c.h <= 0 || c.rgba.size() < (size_t)c.w * c.h * 4) return false;
    const uint32_t row = ((uint32_t)c.w * 3 + 3) & ~3u;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof fh + sizeof ih;
    fh.bfSize = fh.bfOffBits + row * c.h;
    ih.biSize = sizeof ih;
    ih.biWidth = c.w;
    ih.biHeight = c.h;   // bottom-up
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    std::vector<uint8_t> px((size_t)row * c.h, 0);
    for (int y = 0; y < c.h; ++y)
        for (int x = 0; x < c.w; ++x) {
            const uint8_t* s = &c.rgba[((size_t)y * c.w + x) * 4];
            uint8_t* d = &px[(size_t)(c.h - 1 - y) * row + x * 3];
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0];
        }
    FILE* f = _wfopen(to.c_str(), L"wb");
    if (!f) return false;
    bool ok = fwrite(&fh, sizeof fh, 1, f) == 1 && fwrite(&ih, sizeof ih, 1, f) == 1 &&
              fwrite(px.data(), 1, px.size(), f) == px.size();
    return fclose(f) == 0 && ok;
}

// Loads a new cover into VISE when the song's picture changes. The old one is released by
// cover_release_old, after the wheel has been bound to the new one.
void cover_update()
{
    if (g_cover_want == g_cover_have) return;
    if (!g_cover_want) { g_cover_have.reset(); g_cover_key = 0; return; }
    const int slot = g_cover_slot ^ 1;
    Picture& p = g_cover_pic[slot];
    if (p.key) return;   // still to be released
    const std::wstring stem = g_cover_dir + L"cover-" + std::to_wstring(slot);
    p.source = stem + L".bmp";
    p.file = stem + L".jpg";
    p.name = slot ? "gta6cr_cover_1" : "gta6cr_cover_0";
    p.failed = false;
    CreateDirectoryW(g_cover_dir.substr(0, g_cover_dir.size() - 1).c_str(), nullptr);
    DeleteFileW(p.file.c_str());
    const bool ok = write_bmp(p.source, *g_cover_want) && load(p);
    DeleteFileW(p.source.c_str());
    if (ok) {
        g_cover_slot = slot;
        g_cover_key = p.key;
        g_cover_have = g_cover_want;
    } else if (p.failed) {   // this song keeps the station's logo
        g_cover_key = 0;
        g_cover_have = g_cover_want;
    }
}

void cover_release_old()
{
    for (int i = 0; i < 2; ++i) {
        Picture& p = g_cover_pic[i];
        if (!p.key || p.key == g_cover_key || p.key == g_bound) continue;
        bool in_use = false;
        for (const StationPicture& s : g_stations) in_use = in_use || s.cover == p.key;
        if (!in_use && g_ui.picture_release(g_ui.ctx, p.key) == VISE_OK) {
            p.key = 0;
            DeleteFileW(p.file.c_str());
        }
    }
}

// Your stations: the cover over the playing one's logo, the logo back on the others.
void show_station_covers()
{
    for (size_t i = 0; i < g_stations.size(); ++i) {
        StationPicture& s = g_stations[i];
        if (!s.p.key) continue;   // it shows Custom's logo (or isn't loaded yet)
        const uint64_t want = s.index == g_cover_station ? g_cover_key : 0;
        if (want == s.cover) continue;
        if (g_ui.picture_bind(g_ui.ctx, s.asset, want) == VISE_OK) s.cover = want;
    }
}

// Puts the right picture on Custom's logo: the off logo while Custom isn't playing, else Custom's logo.
void show(bool off)
{
    uint64_t want = 0;
    if (off && g_has_off && load(g_off)) want = g_off.key;
    else if (!off && !g_cover_station && g_cover_key) want = g_cover_key;
    else if (load(g_on)) want = g_on.key;
    if (g_on.failed) {   // Custom's logo can't come from VISE: the plugin's own hook takes over
        if (g_bound && g_ui.picture_bind(g_ui.ctx, kCustomLogoAsset, 0) == VISE_OK) g_bound = 0;
        g_ui_off = true;
        return;
    }
    if (!want || want == g_bound) return;
    const vise_status_t st = g_ui.picture_bind(g_ui.ctx, kCustomLogoAsset, want);
    if (st == VISE_ERR_UNAVAILABLE) return;
    if (st != VISE_OK) {
        LOG("logo: VISE couldn't put the logo on the wheel (status %d)", (int)st);
        g_on.failed = true;
        g_ui_off = true;
        return;
    }
    if (!g_bound) LOG("logo: Custom's logo comes from VISE's pictures");
    g_bound = want;
}

} // namespace
std::wstring logo_off_file(const std::wstring& logo)
{
    const size_t dot = logo.find_last_of(L'.'), slash = logo.find_last_of(L"\\/");
    const std::wstring off =
        (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash) ? logo.substr(0, dot) : logo) + L"-off.png";
    return GetFileAttributesW(off.c_str()) != INVALID_FILE_ATTRIBUTES ? off : std::wstring{};
}

std::wstring vise_scripts_folder()
{
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    wchar_t path[MAX_PATH * 2] = {};
    const DWORD n = core ? GetModuleFileNameW(core, path, (DWORD)std::size(path)) : 0;
    if (!n || n >= std::size(path)) return {};
    const std::wstring file(path);
    return scripts_folder(file.substr(0, file.find_last_of(L"\\/")));
}

bool logo_pictures_start(LogFn log, const std::wstring& logo, const std::wstring& off)
{
    g_log = log;
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    wchar_t path[MAX_PATH * 2] = {};
    if (!core || !GetProcAddress(core, "vise_core_get_gameui_api") || !GetModuleFileNameW(core, path, (DWORD)std::size(path)))
        return false;
    std::wstring root(path);
    root = root.substr(0, root.find_last_of(L"\\/"));
    const std::wstring dir = scripts_folder(root) + L"\\gta6-custom-radio-logo\\";
    g_on = {};
    g_on.source = logo;
    g_on.file = dir + L"logo.jpg";
    g_on.name = "gta6cr_logo";
    g_off = {};
    g_off.source = off;
    g_off.file = dir + L"logo-off.jpg";
    g_off.name = "gta6cr_logo_off";
    g_has_off = !off.empty();
    g_cover_dir = dir;
    g_cover_want.reset();
    g_cover_have.reset();
    g_cover_key = 0;
    // Made again from the user's pictures, which may have changed.
    DeleteFileW(g_on.file.c_str());
    DeleteFileW(g_off.file.c_str());
    g_ui_ok = g_ui_off = false;
    g_bound = 0;
    g_release_tries = 0;
    g_started = true;
    g_custom = true;
    return true;
}

std::vector<uint64_t> logo_pictures_stations(LogFn log, const std::vector<std::wstring>& logos)
{
    if (log) g_log = log;
    HMODULE core = GetModuleHandleW(L"vise_core.dll");
    wchar_t path[MAX_PATH * 2] = {};
    if (!core || !GetProcAddress(core, "vise_core_get_gameui_api") || !GetModuleFileNameW(core, path, (DWORD)std::size(path)))
        return {};
    std::wstring root(path);
    root = root.substr(0, root.find_last_of(L"\\/"));
    const std::wstring dir = scripts_folder(root) + L"\\gta6-custom-radio-logo\\";
    std::vector<uint64_t> keys(logos.size(), 0);
    g_stations.clear();
    g_stations.reserve(logos.size());   // Picture::name points into each entry's own string: no moves after this
    for (size_t i = 1; i < logos.size(); ++i) {
        if (logos[i].empty() || GetFileAttributesW(logos[i].c_str()) == INVALID_FILE_ATTRIBUTES) continue;
        StationPicture& s = g_stations.emplace_back();
        s.name = "gta6cr_station_" + std::to_string(i);
        s.index = (int)i;
        s.p.source = logos[i];
        s.p.file = dir + L"station-" + std::to_wstring(i) + L".jpg";
        s.p.name = s.name.c_str();
        s.asset = ui_texture_key(s.name);   // what VISE keys the picture by
        DeleteFileW(s.p.file.c_str());      // made again from the station's logo, which may have changed
        keys[i] = s.asset;
    }
    g_station_failed = 0;
    g_cover_dir = dir;
    if (!g_stations.empty()) g_started = true;
    return keys;
}

void logo_cover(std::shared_ptr<const CoverImage> image, int station)
{
    g_cover_want = std::move(image);
    g_cover_station = station;
}

bool logo_pictures_failed() { return g_started && g_ui_off; }

void logo_off_tick(double dt, bool off)
{
    if (!g_started || g_ui_off) return;
    g_timer -= dt;
    if (g_timer > 0) return;
    g_timer = 0.25;
    if (!g_ui_ok) {
        g_ui_wait -= 0.25;
        if (g_ui_wait > 0) return;
        g_ui_wait = 2.0;
        if (!get_ui()) return;
    }
    cover_update();
    if (g_custom) show(off);
    show_station_covers();
    cover_release_old();
    // The stations of your own: one picture each (once). One VISE can't take shows Custom's logo instead.
    for (StationPicture& s : g_stations) {
        if (s.done) continue;
        if (load(s.p)) {
            s.done = true;
            LOG("logo: %s's logo comes from VISE's pictures", s.name.c_str());
            continue;
        }
        if (!s.p.failed) break;   // not this moment: again next time
        if (!g_custom || !g_on.key) continue;   // Custom's own picture isn't there (yet) for the fallback
        const vise_status_t st = g_ui.picture_bind(g_ui.ctx, s.asset, g_on.key);
        if (st == VISE_ERR_UNAVAILABLE) break;
        s.done = true;
        ++g_station_failed;
        LOG("logo: %s shows Custom's logo (VISE couldn't take its own picture%s)", s.name.c_str(),
            st == VISE_OK ? "" : ", nor Custom's");
    }
}

void logo_off_stop()
{
    if (!g_started) return;
    g_started = false;
    if (!g_ui_ok) return;
    for (StationPicture& s : g_stations) {
        if (s.cover) g_ui.picture_bind(g_ui.ctx, s.asset, 0);
        if (s.p.failed && s.done) g_ui.picture_bind(g_ui.ctx, s.asset, 0);
        if (s.p.key && g_ui.picture_release(g_ui.ctx, s.p.key) == VISE_OK) s.p.key = 0;
        if (!s.p.key) DeleteFileW(s.p.file.c_str());
    }
    g_stations.clear();
    if (g_bound && g_ui.picture_bind(g_ui.ctx, kCustomLogoAsset, 0) == VISE_OK) g_bound = 0;
    for (Picture& p : g_cover_pic) {
        if (p.key && p.key != g_bound && g_ui.picture_release(g_ui.ctx, p.key) == VISE_OK) p.key = 0;
        if (!p.key && !p.file.empty()) DeleteFileW(p.file.c_str());
    }
    g_cover_want.reset();
    g_cover_have.reset();
    g_cover_key = 0;
    if (!g_custom) return;
    for (Picture* p : {&g_on, &g_off}) {
        g_release_tries = 0;
        while (p->key && !g_bound && g_release_tries++ < 4) {
            if (g_ui.picture_release(g_ui.ctx, p->key) != VISE_ERR_UNAVAILABLE) p->key = 0;
            else Sleep(50);
        }
        if (!p->key) DeleteFileW(p->file.c_str());
    }
}

} // namespace fm
