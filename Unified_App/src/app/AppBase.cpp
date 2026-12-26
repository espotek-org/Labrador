#include "AppBase.h"
#include "app/PerfProbe.h"
#include "app/FrameCache.h"

#include "imgui_impl_sdl3.h"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <dxgi1_2.h>
#include "imgui_impl_dx11.h"
#include "app/textures.h"
#else
#include "imgui_impl_opengl3.h"
#endif
#include "implot.h"
#include "instruments/util.h" // CurrentTheme(), for the per-theme font pick
#include "platform/paths.h"
#include "platform/file_dialog.h"
#include "platform/android_ui.h"
#ifdef LABRADOR_QA
#include "qa/QaSuite.h"
#endif

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

#ifndef _WIN32
#if defined(IMGUI_IMPL_OPENGL_ES2) || defined(IMGUI_IMPL_OPENGL_ES3)
#include <SDL3/SDL_opengles2.h>
#else
#include <SDL3/SDL_opengl.h>
#endif
#else
static const GUID kIID_IDXGIDevice1 = { 0x77db970f, 0x6276, 0x48ba, { 0xba, 0x28, 0x07, 0x01, 0x43, 0xb4, 0x39, 0x2c } };
static const GUID kIID_IDXGIFactory1 = { 0x770aae78, 0xf26f, 0x4dba, { 0xa8, 0x29, 0x25, 0x3c, 0x83, 0xd1, 0xb3, 0x87 } };
static const GUID kIID_IDXGIFactory2 = { 0x50c83a1c, 0xe072, 0x4c48, { 0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0 } };
static const GUID kIID_ID3D11Texture2D = { 0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c } };

static std::string formatHr(const char* what, HRESULT hr)
{
    char buf[192];
    std::snprintf(buf, sizeof(buf), "%s failed (HRESULT 0x%08lX)", what, (unsigned long)hr);
    return buf;
}

static const char* featureLevelName(D3D_FEATURE_LEVEL fl)
{
    switch (fl)
    {
    case D3D_FEATURE_LEVEL_11_0: return "11_0";
    case D3D_FEATURE_LEVEL_10_1: return "10_1";
    case D3D_FEATURE_LEVEL_10_0: return "10_0";
    case D3D_FEATURE_LEVEL_9_3:  return "9_3";
    case D3D_FEATURE_LEVEL_9_2:  return "9_2";
    case D3D_FEATURE_LEVEL_9_1:  return "9_1";
    default:                     return "other";
    }
}

static int featureLevelMaxTexDim(D3D_FEATURE_LEVEL fl)
{
    if (fl >= D3D_FEATURE_LEVEL_11_0) return D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION; // 16384
    if (fl >= D3D_FEATURE_LEVEL_10_0) return D3D10_REQ_TEXTURE2D_U_OR_V_DIMENSION; // 8192
    if (fl >= D3D_FEATURE_LEVEL_9_3)  return D3D_FL9_3_REQ_TEXTURE2D_U_OR_V_DIMENSION; // 4096
    return D3D_FL9_1_REQ_TEXTURE2D_U_OR_V_DIMENSION; // 2048 (9_1 and 9_2)
}

static bool parseFeatureLevel(const char* s, D3D_FEATURE_LEVEL* out)
{
    if (std::strcmp(s, "11_0") == 0) { *out = D3D_FEATURE_LEVEL_11_0; return true; }
    if (std::strcmp(s, "10_1") == 0) { *out = D3D_FEATURE_LEVEL_10_1; return true; }
    if (std::strcmp(s, "10_0") == 0) { *out = D3D_FEATURE_LEVEL_10_0; return true; }
    if (std::strcmp(s, "9_3") == 0)  { *out = D3D_FEATURE_LEVEL_9_3;  return true; }
    if (std::strcmp(s, "9_2") == 0)  { *out = D3D_FEATURE_LEVEL_9_2;  return true; }
    if (std::strcmp(s, "9_1") == 0)  { *out = D3D_FEATURE_LEVEL_9_1;  return true; }
    return false;
}

[[noreturn]] static void d3dFail(const char* what, HRESULT hr)
{
    const std::string msg = formatHr(what, hr);
    fprintf(stderr, "D3D11 error: %s\n", msg.c_str());
    throw std::runtime_error(msg);
}
#endif

#ifndef __ANDROID__
// Shrink the window to fit the primary display's usable area (the screen less
// the taskbar or dock), title bar and frame included, and centre the framed
// window there. SDL sizes and centres only the client area, and when that is
// larger than the usable area it centres on the whole display: on Windows,
// where sizes are pixels, 1200x800 scaled by 125% or more is taller than a
// 1080p laptop's screen, so the title bar landed above the top edge with no
// way to grab or close the window (mi-hol, discussion #471, Windows 11).
// Windows reports the frame before the window is shown; where the frame isn't
// known yet SDL reports a borderless one (macOS, Wayland and undecorated X11,
// whose window systems place the title bar themselves).
static void placeWindowOnScreen(SDL_Window* window, int w, int h)
{
    SDL_Rect usable;
    if (!SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable))
        throw std::runtime_error(std::string("SDL_GetDisplayUsableBounds: ") + SDL_GetError());
    int top = 0, left = 0, bottom = 0, right = 0;
    SDL_GetWindowBordersSize(window, &top, &left, &bottom, &right);

    const int max_w = usable.w - left - right;
    const int max_h = usable.h - top - bottom;
    // Cocoa can report an empty usable area while the display sleeps.
    // Leave the initial size alone until there is a screen to fit.
    if (max_w <= 0 || max_h <= 0)
        return;
    if (w > max_w || h > max_h)
    {
        w = std::min(w, max_w);
        h = std::min(h, max_h);
        if (!SDL_SetWindowSize(window, w, h))
            throw std::runtime_error(std::string("SDL_SetWindowSize: ") + SDL_GetError());
    }
    // A request: SDL reports Unsupported where the window system places
    // windows itself, which is as good an outcome here.
    SDL_SetWindowPosition(window, usable.x + left + (max_w - w) / 2,
        usable.y + top + (max_h - h) / 2);
}
#endif

AppBase::AppBase(const char* title)
    : m_title(title ? title : "EspoTek Labrador")
{
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
        throw std::runtime_error(std::string("SDL_Init: ") + SDL_GetError());

#ifndef _WIN32
    // GL + GLSL version per platform (see docs/PLAN.md renderer matrix)
    const char* glsl_version;
#if defined(IMGUI_IMPL_OPENGL_ES2)
    // Raspberry Pi floor: GLES 2.0 (Pi 3 / VC4 and newer)
    glsl_version = "#version 100";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#elif defined(IMGUI_IMPL_OPENGL_ES3)
    // Android
    glsl_version = "#version 300 es";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#elif defined(__APPLE__)
    glsl_version = "#version 150";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
#else
    glsl_version = "#version 130";
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
#endif

    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
#endif

#ifdef __ANDROID__
    // Scale UI relative to a reference device (Pixel 6a) so widgets are a
    // consistent physical size across phones — Brent's approach, since scaling
    // by SDL's content scale alone doesn't give consistent sizing on Android.
    const float ref_scale = 2.625f; // Pixel 6a content scale
    const float ref_dpi = 428.6f;   // Pixel 6a dpi
    // Brent's mobile widgets are designed for the full Pixel-6a reference
    // scale, so no density fudge (the old <1 factor was a hack for stretching
    // the desktop widgets onto a phone — retired with the mobile frontend).
    m_main_scale = (ref_scale / ref_dpi) * androidGetDpi();
#else
    m_main_scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
#endif
    if (m_main_scale <= 0.0f)
        m_main_scale = 1.0f;

    SDL_WindowFlags window_flags = SDL_WINDOW_RESIZABLE
        | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN;
#ifndef _WIN32
    window_flags |= SDL_WINDOW_OPENGL;
#endif
#ifdef __ANDROID__
    // Fullscreen on the device; size is taken from the display bounds
    SDL_Rect bounds;
    SDL_zero(bounds);
    SDL_GetDisplayBounds(SDL_GetPrimaryDisplay(), &bounds);
    m_window = SDL_CreateWindow(title, bounds.w, bounds.h, window_flags);
#else
    // Testing hook: LABRADOR_WINDOW_SIZE=WxH (pixels) pins the window to a
    // target resolution — used by the QA screenshot matrix to verify the
    // compact (800x480) and tablet (1024x768, 1280x720) layouts at the sizes
    // they are designed for instead of the desktop default.
    int win_w = (int)(1200 * m_main_scale);
    int win_h = (int)(800 * m_main_scale);
    bool size_pinned = false;
    if (const char* size_env = SDL_getenv("LABRADOR_WINDOW_SIZE"))
    {
        int w = 0, h = 0;
        if (sscanf(size_env, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 240)
        {
            win_w = w;
            win_h = h;
            size_pinned = true;
        }
        else
        {
            fprintf(stderr, "LABRADOR_WINDOW_SIZE: expected WxH (e.g. 1024x768), got '%s'\n",
                size_env);
        }
    }
    m_window = SDL_CreateWindow(title, win_w, win_h, window_flags);
#endif
    if (m_window == nullptr)
        throw std::runtime_error(std::string("SDL_CreateWindow: ") + SDL_GetError());

#ifdef _WIN32
    initD3D11(true);
#else
    m_gl_context = SDL_GL_CreateContext(m_window);
#if !defined(IMGUI_IMPL_OPENGL_ES2) && !defined(IMGUI_IMPL_OPENGL_ES3) && !defined(__APPLE__)
    if (m_gl_context == nullptr)
    {
        // Graphics from before about 2010 stop at OpenGL 2.1
        glsl_version = "#version 120";
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, 0);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
        m_gl_context = SDL_GL_CreateContext(m_window);
    }
#endif
    if (m_gl_context == nullptr)
    {
        const std::string error = SDL_GetError();
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title,
            ("This computer's graphics driver can't show the app: it needs OpenGL 2.1 or later. "
             "Installing the graphics card maker's own driver usually fixes this.\n\n(" + error + ")").c_str(),
            nullptr);
        throw std::runtime_error("SDL_GL_CreateContext: " + error);
    }

    SDL_GL_MakeCurrent(m_window, m_gl_context);
    {
        // Drawn by the CPU: Mesa's software renderers, Windows' own, Apple's.
        const GLubyte* renderer = glGetString(GL_RENDERER);
        const std::string name = renderer ? reinterpret_cast<const char*>(renderer) : "";
        for (const char* software : { "llvmpipe", "softpipe", "GDI Generic", "Software" })
            m_software_gl |= name.find(software) != std::string::npos;
    }
    SDL_GL_SetSwapInterval(1);
#endif
#ifdef __ANDROID__
    SDL_SetWindowPosition(m_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
#else
    if (size_pinned)
        // The QA screenshot matrix needs these exact sizes, even where they
        // are larger than the screen (the QA VMs run at 1024x768).
        SDL_SetWindowPosition(m_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
#endif
    SDL_ShowWindow(m_window);
#ifndef __ANDROID__
    if (!size_pinned)
    {
        // X11 cannot reliably position a hidden window with decorations.
        SDL_SyncWindow(m_window);
        placeWindowOnScreen(m_window, win_w, win_h);
        SDL_SyncWindow(m_window);
    }
#endif

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;

#ifdef __ANDROID__
    // Ask the on-screen keyboard for a numeric-with-decimal/sign layout, since
    // nearly every text field in the app is a number (Brent's approach).
    // Android inputType TYPE_CLASS_NUMBER|FLAG_DECIMAL|FLAG_SIGNED = 2|2002.
    static SDL_PropertiesID ime_props = SDL_CreateProperties();
    SDL_SetNumberProperty(ime_props, SDL_PROP_TEXTINPUT_ANDROID_INPUTTYPE_NUMBER, 2 | 2002);
    io.UserData = &ime_props;
#endif

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.ChildRounding = 5.0f;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.1f, 0.1f, 0.1f, 0.8f);
    style.Colors[ImGuiCol_ChildBg] = ImVec4(0.1f, 0.1f, 0.1f, 0.0f);
    style.ScaleAllSizes(m_main_scale);
    style.FontScaleDpi = m_main_scale;

#ifdef _WIN32
    ImGui_ImplSDL3_InitForD3D(m_window);
    ImGui_ImplDX11_Init(m_d3d_device, m_d3d_context);
    if (!ImGui_ImplDX11_CreateDeviceObjects())
    {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, m_title.c_str(),
            "Direct3D 11 shader setup failed. Updating your graphics driver or Windows may fix this.",
            nullptr);
        throw std::runtime_error("ImGui_ImplDX11_CreateDeviceObjects failed");
    }
#else
    ImGui_ImplSDL3_InitForOpenGL(m_window, m_gl_context);
    ImGui_ImplOpenGL3_Init(glsl_version);
#endif

    loadFonts();
}

// Font file bytes, cached for the whole app lifetime: the registry loads
// several base fonts that share the same (large) fallback files, and the
// atlas keeps reading the data lazily, so the fonts reference one cached
// copy each (FontDataOwnedByAtlas = false) instead of per-font duplicates.
static void* fontData(const char* file, int* out_size)
{
    static std::map<std::string, std::vector<unsigned char>>* cache
        = new std::map<std::string, std::vector<unsigned char>>(); // never freed
    auto it = cache->find(file);
    if (it == cache->end())
        it = cache->emplace(file, loadAsset(file)).first;
    *out_size = (int)it->second.size();
    return it->second.data();
}

// Load one base font plus the shared merge fallbacks: arrows/greek (arial),
// check marks (seguisym), and Brent's instrument glyph fonts (waveform
// shapes, delta, DAQ icons). Every selectable font gets the same fallbacks
// so glyphs survive font/theme switches.
static ImFont* loadFontWithFallbacks(const char* file, float size_pixels)
{
    ImGuiIO& io = ImGui::GetIO();

    // Fonts load from memory so the same path works on desktop and from the
    // Android APK's assets.
    ImFontConfig base_config;
    base_config.FontDataOwnedByAtlas = false; // cached in fontData()
    int base_size = 0;
    void* base = fontData(file, &base_size);
    ImFont* font
        = io.Fonts->AddFontFromMemoryTTF(base, base_size, size_pixels, &base_config);
    if (font == nullptr)
        throw std::runtime_error(std::string("Failed to load font: ") + file);

    ImFontConfig config;
    config.MergeMode = true;
    config.FontDataOwnedByAtlas = false;
    // ImGui 1.92 requires a non-zero reference size when a merge font sets a
    // GlyphOffset (the offset is expressed relative to that size). Sizes for
    // the glyph fonts are Brent's tuned values.
    struct MergeFont { const char* file; float size; float y_offset; };
    const MergeFont merge_fonts[] = {
        { "fonts/arial.ttf", 18.0f, 0.0f },
        { "fonts/seguisym.ttf", 18.0f, 0.0f },
        { "fonts/waveform-glyphs3.ttf", 13.0f, 3.0f },
        { "fonts/greek_delta.ttf", 12.0f, 4.5f },
        { "fonts/daq-glyphs.ttf", 16.0f, 5.0f },
    };
    for (const MergeFont& mf : merge_fonts)
    {
        config.GlyphOffset = ImVec2(0.0f, mf.y_offset);
        int size = 0;
        void* data = fontData(mf.file, &size);
        ImFont* merged = io.Fonts->AddFontFromMemoryTTF(data, size, mf.size, &config);
        if (merged == nullptr)
            throw std::runtime_error(std::string("Failed to load font: ") + mf.file);
    }
    return font;
}

void AppBase::loadFonts()
{
    ImGui::GetStyle().FontSizeBase = 18.0f;

    // Two faces (both OFL, licenses alongside the files in assets/fonts):
    // Rajdhani for the classic and "Modern" CRT themes, VT323 (a DEC VT320
    // revival) for the "Retro" CRT themes. Sizes tuned per face.
    m_font_default = loadFontWithFallbacks("fonts/Rajdhani-Medium.ttf", 19.0f);
    m_font_retro = loadFontWithFallbacks("fonts/VT323-Regular.ttf", 21.0f);
}

AppBase::~AppBase()
{
#ifdef _WIN32
    ImGui_ImplDX11_Shutdown();
#else
    ImGui_ImplOpenGL3_Shutdown();
#endif
    ImGui_ImplSDL3_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();

#ifdef _WIN32
    shutdownD3D11();
#else
    SDL_GL_DestroyContext(m_gl_context);
#endif
    SDL_DestroyWindow(m_window);
    SDL_Quit();
}

#ifdef _WIN32
void AppBase::shutdownD3D11()
{
    ReleaseD3D11Textures();
    SetTextureD3D11Device(nullptr);
    if (m_d3d_context) m_d3d_context->OMSetRenderTargets(0, nullptr, nullptr);
    if (m_rtv) { m_rtv->Release(); m_rtv = nullptr; }
    if (m_swap_chain) { m_swap_chain->Release(); m_swap_chain = nullptr; }
    m_swap_chain1 = nullptr; // aliases m_swap_chain when DXGI 1.2 is active
    if (m_d3d_context) { m_d3d_context->Release(); m_d3d_context = nullptr; }
    if (m_d3d_device) { m_d3d_device->Release(); m_d3d_device = nullptr; }
}

void AppBase::initD3D11(bool show_dialog)
{
    auto failInit = [&](const std::string& detail) -> void {
        fprintf(stderr, "D3D11 init error: %s\n", detail.c_str());
        shutdownD3D11();
        if (show_dialog)
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, m_title.c_str(),
                ("This computer's graphics driver can't show the app: Direct3D 11 setup failed. "
                 "Installing the graphics card maker's own driver or Windows updates usually fixes this.\n\n("
                 + detail + ")").c_str(),
                nullptr);
        throw std::runtime_error(detail);
    };

    HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(m_window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!hwnd)
        failInit("SDL_PROP_WINDOW_WIN32_HWND_POINTER is null");

    // Feature level list: omit 11_1 because plain Windows 7 without KB2670838
    // rejects any list containing D3D_FEATURE_LEVEL_11_1 with E_INVALIDARG.
    // Precompiled vs_4_0_level_9_1 / ps_4_0_level_9_1 shaders run on every level
    // from 11_0 down to 9_1.
    const D3D_FEATURE_LEVEL all_levels[] = {
        D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
        D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1
    };
    D3D_FEATURE_LEVEL forced_fl = D3D_FEATURE_LEVEL_11_0;
    const D3D_FEATURE_LEVEL* levels = all_levels;
    UINT level_count = (UINT)(sizeof(all_levels) / sizeof(all_levels[0]));
    if (const char* fl_env = SDL_getenv("LABRADOR_PERF_FL"))
    {
        if (!parseFeatureLevel(fl_env, &forced_fl))
            failInit(std::string("LABRADOR_PERF_FL: unknown feature level '") + fl_env + "'");
        levels = &forced_fl;
        level_count = 1;
    }
    D3D_FEATURE_LEVEL achieved = D3D_FEATURE_LEVEL_9_1;
    m_software_gl = false;
    HRESULT hr = E_FAIL;
    if (!SDL_getenv("LABRADOR_PERF_WARP"))
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            levels, level_count, D3D11_SDK_VERSION,
            &m_d3d_device, &achieved, &m_d3d_context);
    if (FAILED(hr))
    {
        if (!SDL_getenv("LABRADOR_PERF_WARP"))
            fprintf(stderr, "D3D11 hardware device unavailable (0x%08lX); falling back to WARP\n", (unsigned long)hr);
        m_software_gl = true;
        hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
            levels, level_count, D3D11_SDK_VERSION,
            &m_d3d_device, &achieved, &m_d3d_context);
    }
    if (FAILED(hr))
        failInit(formatHr("D3D11CreateDevice (hardware and WARP)", hr));
    m_dx_max_dim = featureLevelMaxTexDim(achieved);

    IDXGIDevice1* dxgi_dev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    hr = m_d3d_device->QueryInterface(kIID_IDXGIDevice1, (void**)&dxgi_dev);
    if (SUCCEEDED(hr)) hr = dxgi_dev->GetAdapter(&adapter);
    if (FAILED(hr))
    {
        if (adapter) adapter->Release();
        if (dxgi_dev) dxgi_dev->Release();
        failInit(formatHr("DXGI adapter query", hr));
    }

    int win_px_w = 1, win_px_h = 1;
    SDL_GetWindowSizeInPixels(m_window, &win_px_w, &win_px_h);
    m_dx_w = std::clamp(win_px_w, 1, m_dx_max_dim);
    m_dx_h = std::clamp(win_px_h, 1, m_dx_max_dim);

    // Prefer DXGI 1.2 FLIP_SEQUENTIAL (age=2 + Present1 dirty rects): inbox on
    // Windows 8/8.1/10/11 and Windows 7 SP1 with Platform Update (KB2670838).
    // On plain Windows 7 without KB2670838, GetParent(IDXGIFactory2) returns
    // E_NOINTERFACE; fall back to DXGI 1.1 SEQUENTIAL (BufferCount=1, age=1).
    // B8G8R8A8_UNORM is guaranteed for display scan-out starting at FL 9_1.
    // LABRADOR_PERF_DXGI11=1 forces the DXGI 1.1 path for testing.
    IDXGIFactory2* factory2 = nullptr;
    hr = SDL_getenv("LABRADOR_PERF_DXGI11")
        ? E_NOINTERFACE
        : adapter->GetParent(kIID_IDXGIFactory2, (void**)&factory2);
    if (SUCCEEDED(hr) && factory2)
    {
        DXGI_SWAP_CHAIN_DESC1 sc_desc = {};
        sc_desc.Width = (UINT)m_dx_w;
        sc_desc.Height = (UINT)m_dx_h;
        sc_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sc_desc.SampleDesc.Count = 1;
        sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sc_desc.BufferCount = 2;
        sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        sc_desc.Scaling = DXGI_SCALING_STRETCH;
        sc_desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        hr = factory2->CreateSwapChainForHwnd(
            m_d3d_device, hwnd, &sc_desc, nullptr, nullptr, &m_swap_chain1);
        if (SUCCEEDED(hr))
        {
            m_swap_chain = m_swap_chain1;
            factory2->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
        }
        factory2->Release();
    }
    if (!m_swap_chain)
    {
        fprintf(stderr, "DXGI 1.2 FLIP_SEQUENTIAL unavailable (0x%08lX); using DXGI 1.1 SEQUENTIAL\n",
            (unsigned long)hr);
        IDXGIFactory1* factory1 = nullptr;
        hr = adapter->GetParent(kIID_IDXGIFactory1, (void**)&factory1);
        if (SUCCEEDED(hr) && factory1)
        {
            DXGI_SWAP_CHAIN_DESC sc_desc = {};
            sc_desc.BufferDesc.Width = (UINT)m_dx_w;
            sc_desc.BufferDesc.Height = (UINT)m_dx_h;
            sc_desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sc_desc.SampleDesc.Count = 1;
            sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sc_desc.BufferCount = 1;
            sc_desc.OutputWindow = hwnd;
            sc_desc.Windowed = TRUE;
            sc_desc.SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL;
            hr = factory1->CreateSwapChain(m_d3d_device, &sc_desc, &m_swap_chain);
            if (SUCCEEDED(hr))
                factory1->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
            factory1->Release();
        }
    }
    adapter->Release();
    dxgi_dev->Release();
    if (!m_swap_chain)
        failInit(formatHr("DXGI swap chain creation", hr));

    ID3D11Texture2D* bb = nullptr;
    hr = m_swap_chain->GetBuffer(0, kIID_ID3D11Texture2D, (void**)&bb);
    if (SUCCEEDED(hr))
    {
        hr = m_d3d_device->CreateRenderTargetView(bb, nullptr, &m_rtv);
        bb->Release();
    }
    if (FAILED(hr))
        failInit(formatHr("CreateRenderTargetView", hr));

    fprintf(stderr, "D3D11: driver=%s feature_level=%s swap_chain=%s max_tex=%d\n",
        m_software_gl ? "WARP" : "HARDWARE",
        featureLevelName(achieved),
        m_swap_chain1 ? "FLIP_SEQUENTIAL(age=2)" : "SEQUENTIAL(age=1)",
        m_dx_max_dim);
    fflush(stderr);

    SetTextureD3D11Device(m_d3d_device);
}

void AppBase::recreateD3D11(FrameCache& cache, const char* trigger, long hr_in)
{
    const HRESULT reason = m_d3d_device ? m_d3d_device->GetDeviceRemovedReason() : S_OK;
    fprintf(stderr, "D3D11 device lost during %s (0x%08lX, reason 0x%08lX); recreating\n",
        trigger, (unsigned long)hr_in, (unsigned long)reason);
    ImGui_ImplDX11_Shutdown();
    shutdownD3D11();
    initD3D11(true);
    ImGui_ImplDX11_Init(m_d3d_device, m_d3d_context);
    if (!ImGui_ImplDX11_CreateDeviceObjects())
    {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, m_title.c_str(),
            "Direct3D 11 recovery failed after a graphics driver reset.", nullptr);
        throw std::runtime_error("ImGui_ImplDX11_CreateDeviceObjects failed after device reset");
    }
    onGraphicsReset();
    cache.invalidate();
}

bool AppBase::resizeD3D11(int w, int h, FrameCache& cache)
{
    m_d3d_context->OMSetRenderTargets(0, nullptr, nullptr);
    if (m_rtv) { m_rtv->Release(); m_rtv = nullptr; }
    HRESULT hr = m_swap_chain->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
    {
        recreateD3D11(cache, "ResizeBuffers", (long)hr);
        return false;
    }
    if (FAILED(hr))
        d3dFail("IDXGISwapChain::ResizeBuffers", hr);
    ID3D11Texture2D* bb = nullptr;
    hr = m_swap_chain->GetBuffer(0, kIID_ID3D11Texture2D, (void**)&bb);
    if (FAILED(hr))
        d3dFail("IDXGISwapChain::GetBuffer after ResizeBuffers", hr);
    hr = m_d3d_device->CreateRenderTargetView(bb, nullptr, &m_rtv);
    bb->Release();
    if (FAILED(hr))
        d3dFail("CreateRenderTargetView after ResizeBuffers", hr);
    m_dx_w = w;
    m_dx_h = h;
    if (SDL_getenv("LABRADOR_PERF_FL") || SDL_getenv("LABRADOR_PERF_DXGI11"))
    {
        fprintf(stderr, "D3D11: resize back_buffer=%dx%d\n", w, h);
        fflush(stderr);
    }
    cache.invalidate();
    return true;
}

void AppBase::readbackD3D11(int w, int h, std::vector<unsigned char>& rgb)
{
    ID3D11Texture2D* bb = nullptr;
    HRESULT hr = m_swap_chain->GetBuffer(0, kIID_ID3D11Texture2D, (void**)&bb);
    if (FAILED(hr))
        d3dFail("D3D11 readback GetBuffer", hr);
    D3D11_TEXTURE2D_DESC sd = {};
    bb->GetDesc(&sd);
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    hr = m_d3d_device->CreateTexture2D(&sd, nullptr, &staging);
    if (FAILED(hr))
    {
        bb->Release();
        d3dFail("D3D11 readback CreateTexture2D", hr);
    }
    m_d3d_context->CopyResource(staging, bb);
    bb->Release();
    D3D11_MAPPED_SUBRESOURCE map = {};
    hr = m_d3d_context->Map(staging, 0, D3D11_MAP_READ, 0, &map);
    if (FAILED(hr))
    {
        staging->Release();
        d3dFail("D3D11 readback Map", hr);
    }
    for (int y = 0; y < h; y++)
    {
        const unsigned char* row = static_cast<const unsigned char*>(map.pData) + (size_t)y * map.RowPitch;
        unsigned char* dst = &rgb[(size_t)y * w * 3];
        for (int x = 0; x < w; x++)
        {
            // Swap chain back buffer is B8G8R8A8_UNORM.
            dst[x * 3 + 0] = row[x * 4 + 2];
            dst[x * 3 + 1] = row[x * 4 + 1];
            dst[x * 3 + 2] = row[x * 4 + 0];
        }
    }
    m_d3d_context->Unmap(staging, 0);
    staging->Release();
}
#endif

// Writes top-to-bottom 8-bit RGB pixels as binary PPM (for --smoke / QA dumps).
static void writeRgbPpm(const char* path, int w, int h, const std::vector<unsigned char>& rgb)
{
    FILE* f = fopen(path, "wb");
    if (!f)
    {
        fprintf(stderr, "frame dump: cannot open %s\n", path);
        return;
    }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    fwrite(rgb.data(), 1, rgb.size(), f);
    fclose(f);
}

// Wait until deadline_ns, waking immediately on discrete input (clicks, keys,
// wheel, window events) so frame pacing never delays a click. Continuous mouse
// motion is queued without waking early so high-rate mice stay capped.
static void waitUntil(Uint64 deadline_ns, std::vector<SDL_Event>& pending)
{
    for (;;)
    {
        const Uint64 now = SDL_GetTicksNS();
        if (now >= deadline_ns)
            return;
        const Sint32 rem_ms = (Sint32)((deadline_ns - now + 999999) / 1000000);
        SDL_Event ev;
        if (!SDL_WaitEventTimeout(&ev, rem_ms))
            return;
        pending.push_back(ev);
        if (ev.type != SDL_EVENT_MOUSE_MOTION)
            return;
    }
}

void AppBase::Run()
{
    PerfProbe perf;
    if (!m_perf_log.empty())
        perf.logTo(m_perf_log);
    StartUp();

#ifdef LABRADOR_QA
    QaSetup(m_qa_run ? m_qa_filter.c_str() : nullptr);
#endif

    if (m_smoke_frames > 0 || m_qa_run)
#ifdef _WIN32
        m_swap_interval = 0;
#else
        SDL_GL_SetSwapInterval(0);  // don't block on vsync for an invisible CI window
#endif

    int frames_rendered = 0;
    // Frame pacing. The interval is a floor under vsync, which many drivers
    // ignore for a hidden window, and which software rendering often lacks.
    constexpr double kFrameMs = 1000.0 / 65, kSlowFrameMs = 1000.0 / 31;
    int settle_frames = 3; // ImGui needs a few frames to finish reacting to input
    double busy_ms = 0;    // what a frame costs this machine, smoothed
    const bool paced = m_smoke_frames == 0 && !m_qa_run && !SDL_getenv("LABRADOR_PERF_UNPACED");
    FrameCache cache;
#ifndef _WIN32
    cache.initGL(m_window, m_software_gl);
#endif
    const bool cached = paced && !SDL_getenv("LABRADOR_PERF_NOCACHE");
    std::vector<SDL_Event> pending_events;
    while (!m_done)
    {
        if (paced && pending_events.empty() && !animating() && settle_frames <= 0 && !ImGui::IsAnyMouseDown())
            SDL_WaitEventTimeout(nullptr, 100);
        const Uint64 work_start_ns = SDL_GetTicksNS();
        if (m_smoke_frames > 0 && frames_rendered++ >= m_smoke_frames)
            m_done = true;

        perf.begin();
        auto handleEvent = [&](const SDL_Event& event) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            settle_frames = 3;
            if (event.type >= SDL_EVENT_WINDOW_FIRST && event.type <= SDL_EVENT_WINDOW_LAST)
                cache.invalidate(); // uncovered, resized, moved to another screen
            if (event.type == SDL_EVENT_QUIT)
                m_done = true;
            if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED
                && event.window.windowID == SDL_GetWindowID(m_window))
                m_done = true;
        };
        for (const SDL_Event& ev : pending_events)
            handleEvent(ev);
        pending_events.clear();
        SDL_Event event;
        while (SDL_PollEvent(&event))
            handleEvent(event);

        if (SDL_GetWindowFlags(m_window) & SDL_WINDOW_MINIMIZED)
        {
            SDL_Delay(10);
            continue;
        }

        perf.lap(perf.f.events);
        // Resolve the frame's font before NewFrame so the whole frame uses
        // one font: VT323 for the "Retro" CRT themes, Rajdhani otherwise.
        // CurrentTheme() reflects the theme applied at the end of the
        // previous frame's Update.
        if (m_font_default && m_font_retro)
        {
            const ThemeSpec& t = CurrentTheme();
            ImGui::GetIO().FontDefault
                = (t.retro && t.pixelFont) ? m_font_retro : m_font_default;
        }
        // Accessibility text-size factor (View > Text Size). Layout widths
        // are CalcTextSize-driven, so everything reflows with the text.
        ImGui::GetStyle().FontScaleMain = m_font_scale;

#ifdef _WIN32
        ImGui_ImplDX11_NewFrame();
#else
        ImGui_ImplOpenGL3_NewFrame();
#endif
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        // Usable content rect: full display minus Android system bars.
        const ImVec2 display = ImGui::GetIO().DisplaySize;
#ifdef __ANDROID__
        const float status_h = (float)androidStatusBarHeight();
        const float nav_h = (float)androidNavigationBarHeight();
        m_content_x = 0.0f;
        m_content_y = status_h;
        m_content_w = display.x;
        m_content_h = display.y - status_h - nav_h;
#else
        m_content_x = 0.0f;
        m_content_y = 0.0f;
        m_content_w = display.x;
        m_content_h = display.y;
#endif

        PumpFileDialogResults();
        Update();
#ifdef LABRADOR_QA
        QaDrawUI();
#endif

        ImGui::Render();
        perf.lap(perf.f.update);
        int display_w, display_h;
        SDL_GetWindowSizeInPixels(m_window, &display_w, &display_h);
        if (display_w <= 0 || display_h <= 0)
            continue;
        // The theme's window colour, so that a layout which fills the window
        // needn't draw its background over the cleared one.
        const ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
        const char* smoke_dump = (m_smoke_frames > 0 && m_done) ? SDL_getenv("LABRADOR_FRAME_DUMP") : nullptr;
        const char* perf_dump = (perf.path && perf.max_frames > 0 && (int)perf.frames.size() + 1 == perf.max_frames)
            ? SDL_getenv("LABRADOR_FRAME_DUMP") : nullptr;
#ifdef LABRADOR_QA
        const char* qa_dump = QaConsumeFrameDump();
#else
        const char* qa_dump = nullptr;
#endif
        const bool need_readback = m_capture_requested || smoke_dump != nullptr || qa_dump != nullptr;
        bool drew = false;
#ifdef _WIN32
        // Back buffers are Texture2D resources, so clamp to the feature level's
        // max 2D texture dimension (2048 on 9_1/9_2, 4096 on 9_3). DXGI_SCALING_STRETCH
        // scales the clamped buffer to fill the window while DisplaySize keeps input exact.
        const int target_w = std::clamp(display_w, 1, m_dx_max_dim);
        const int target_h = std::clamp(display_h, 1, m_dx_max_dim);
        if ((target_w != m_dx_w || target_h != m_dx_h)
            && !resizeD3D11(target_w, target_h, cache))
            continue;
        ImDrawData* dd = ImGui::GetDrawData();
        if ((target_w != display_w || target_h != display_h)
            && dd->DisplaySize.x > 0.0f && dd->DisplaySize.y > 0.0f)
            dd->FramebufferScale = ImVec2((float)target_w / dd->DisplaySize.x,
                                          (float)target_h / dd->DisplaySize.y);
        FrameCache::Plan dx_plan { FrameCache::Action::Full, { 0, 0, target_w, target_h }, { 0, 0, target_w, target_h } };
        if (cached)
        {
            auto dxAge = [](void* ctx) -> int {
                return static_cast<AppBase*>(ctx)->m_swap_chain1 ? 2 : 1;
            };
            dx_plan = cache.plan(dd, target_w, target_h, bg, need_readback, true, dxAge, this);
        }
        if (dx_plan.action != FrameCache::Action::Skip)
        {
            m_d3d_context->OMSetRenderTargets(1, &m_rtv, nullptr);
            if (dx_plan.action == FrameCache::Action::Full)
            {
                const float clear_col[4] = { bg.x, bg.y, bg.z, 1.0f };
                m_d3d_context->ClearRenderTargetView(m_rtv, clear_col);
                ImGui_ImplDX11_RenderDrawData(dd);
            }
            else
            {
                ImDrawList clear_list = FrameCache::makeClearQuad(dx_plan.draw_dirty, dd->DisplayPos, dd->FramebufferScale, bg);
                cache.renderFiltered(dd, target_h, dx_plan.draw_dirty, false, &clear_list, ImGui_ImplDX11_RenderDrawData);
            }
            drew = true;
        }
#else
        const int target_w = display_w;
        const int target_h = display_h;
        glViewport(0, 0, display_w, display_h);
        FrameCache::Plan gl_plan;
        if (cached)
        {
            gl_plan = cache.drawGL(ImGui::GetDrawData(), display_w, display_h, bg, need_readback);
            drew = gl_plan.action != FrameCache::Action::Skip;
        }
        else
        {
            glClearColor(bg.x, bg.y, bg.z, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            drew = true;
        }
#endif
        if (need_readback || perf_dump != nullptr)
        {
            std::vector<unsigned char> rgb((size_t)target_w * target_h * 3);
#ifdef _WIN32
            readbackD3D11(target_w, target_h, rgb);
#else
            std::vector<unsigned char> rgba((size_t)target_w * target_h * 4);
            glPixelStorei(GL_PACK_ALIGNMENT, 1);
            glReadPixels(0, 0, target_w, target_h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
            for (int y = 0; y < target_h; y++) // GL rows are bottom-up
                for (int x = 0; x < target_w; x++)
                    std::memcpy(&rgb[((size_t)y * target_w + x) * 3],
                        &rgba[((size_t)(target_h - 1 - y) * target_w + x) * 4], 3);
#endif
            if (smoke_dump) writeRgbPpm(smoke_dump, target_w, target_h, rgb);
            if (perf_dump) writeRgbPpm(perf_dump, target_w, target_h, rgb);
            if (qa_dump) writeRgbPpm(qa_dump, target_w, target_h, rgb);
            if (m_capture_requested)
            {
                m_capture_rgb.swap(rgb);
                m_capture_w = target_w;
                m_capture_h = target_h;
                m_capture_requested = false;
                m_capture_ready = true;
            }
        }
        perf.lap(perf.f.draw);
        settle_frames--;
        busy_ms += 0.1 * ((SDL_GetTicksNS() - work_start_ns) / 1e6 - busy_ms);
        if (drew)
        {
#ifdef _WIN32
            HRESULT hr = S_OK;
            if (m_swap_chain1)
            {
                DXGI_PRESENT_PARAMETERS pp = {};
                RECT dirty_rect;
                if (cached && dx_plan.action == FrameCache::Action::Partial)
                {
                    dirty_rect = { dx_plan.draw_dirty.x0, dx_plan.draw_dirty.y0,
                                   dx_plan.draw_dirty.x1, dx_plan.draw_dirty.y1 };
                    pp.DirtyRectsCount = 1;
                    pp.pDirtyRects = &dirty_rect;
                }
                hr = m_swap_chain1->Present1(m_swap_interval, 0, &pp);
            }
            else
            {
                hr = m_swap_chain->Present(m_swap_interval, 0);
            }
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
                recreateD3D11(cache, "Present", (long)hr);
            else if (hr == DXGI_STATUS_OCCLUDED)
                cache.invalidate();
            else if (FAILED(hr))
                d3dFail("IDXGISwapChain::Present", hr);
            else if (cached)
                cache.commitPresent(dx_plan.frame_dirty);
#else
            if (cached)
                cache.presentGL(gl_plan);
            else
                SDL_GL_SwapWindow(m_window);
#endif
            perf.lap(perf.f.swap);
        }
        if (perf.end(ImGui::GetDrawData()->TotalVtxCount, ImGui::GetDrawData()->TotalIdxCount))
            m_done = true;
        if (paced && (animating() || settle_frames > 0 || ImGui::IsAnyMouseDown()))
        {
            // Half the frames where drawing them all would take over half a core
            const double floor_ms = m_software_gl || busy_ms > 0.5 * kFrameMs ? kSlowFrameMs : kFrameMs;
            const Uint64 deadline_ns = work_start_ns + (Uint64)(floor_ms * 1e6);
            waitUntil(deadline_ns, pending_events);
        }

#ifdef LABRADOR_QA
        QaPostSwap();
        if (m_qa_run && QaFinished())
        {
            m_exit_code = QaReportAndExitCode();
            m_done = true;
        }
#endif
    }

#ifdef LABRADOR_QA
    QaShutdown();
#endif

    perf.write();
    ShutDown();
}

bool AppBase::takeFrameCapture(int* width, int* height, std::vector<unsigned char>* rgb)
{
    if (!m_capture_ready)
        return false;
    *width = m_capture_w;
    *height = m_capture_h;
    rgb->swap(m_capture_rgb);
    m_capture_rgb.clear();
    m_capture_ready = false;
    return true;
}

void AppBase::setWindowSize(int width, int height)
{
    if (!SDL_SetWindowSize(m_window, width, height))
        throw std::runtime_error(std::string("SDL_SetWindowSize: ") + SDL_GetError());
    SDL_SyncWindow(m_window);
}

void AppBase::windowSize(int* width, int* height) const
{
    SDL_GetWindowSize(m_window, width, height);
}

AppBase::WindowPlacement AppBase::windowPlacement() const
{
    WindowPlacement p{};
    if (!SDL_GetWindowPosition(m_window, &p.client.x, &p.client.y)
        || !SDL_GetWindowSize(m_window, &p.client.w, &p.client.h))
        throw std::runtime_error(std::string("SDL window geometry: ") + SDL_GetError());
    // false (and zeros) where the window system keeps the frame to itself.
    p.frame_known = SDL_GetWindowBordersSize(m_window, &p.top, &p.left, &p.bottom, &p.right);
    const SDL_DisplayID display = SDL_GetDisplayForWindow(m_window);
    if (display == 0 || !SDL_GetDisplayUsableBounds(display, &p.usable))
        throw std::runtime_error(std::string("SDL display bounds: ") + SDL_GetError());
    return p;
}

void AppBase::windowPixelSize(int* width, int* height) const
{
    SDL_GetWindowSizeInPixels(m_window, width, height);
}
