#include "AppBase.h"
#include "app/FrameCache.h"

#include "imgui_impl_sdl3.h"
#ifdef _WIN32
#include "app/D3D11Renderer.h"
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

AppBase::AppBase(const char* title, bool hidden)
{
    // Linux desktops find a window's icon through the .desktop file with this
    // name (packaging/espotek-labrador.desktop). SDL would use the executable's
    // name, "labrador", which has none.
    if (!SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_IDENTIFIER_STRING, "espotek-labrador"))
        throw std::runtime_error(std::string("SDL_SetAppMetadataProperty: ") + SDL_GetError());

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

    SDL_WindowFlags window_flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN;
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

#ifndef _WIN32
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
        if (!hidden)
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, title,
                ("This computer's graphics driver can't show the app: it needs OpenGL 2.1 or later. "
                 "Installing the graphics card maker's own driver usually fixes this.\n\n(" + error + ")").c_str(),
                nullptr);
        throw std::runtime_error("SDL_GL_CreateContext: " + error);
    }

    SDL_GL_MakeCurrent(m_window, m_gl_context);
    {
        // Mesa's software renderers and Apple's
        const GLubyte* renderer = glGetString(GL_RENDERER);
        const std::string name = renderer ? reinterpret_cast<const char*>(renderer) : "";
        for (const char* software : { "llvmpipe", "softpipe", "Software" })
            m_drawn_by_cpu |= name.find(software) != std::string::npos;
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
    if (!hidden)
        SDL_ShowWindow(m_window);
#ifndef __ANDROID__
    if (!size_pinned && !hidden)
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
    // Ctrl + wheel zooms time (implot.cpp's UpdateInput); by default ImPlot ignores the
    // mouse while Ctrl is held, for dragging plots, which the app doesn't do.
    ImPlot::GetInputMap().OverrideMod = ImGuiMod_None;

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
    m_d3d = std::make_unique<D3D11Renderer>();
    m_d3d->start(m_window);
    m_drawn_by_cpu = m_d3d->drawnByCpu();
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
    m_d3d->stop();
#else
    ImGui_ImplOpenGL3_Shutdown();
#endif
    ImGui_ImplSDL3_Shutdown();
    ImPlot::DestroyContext();
    ImGui::DestroyContext();

#ifndef _WIN32
    SDL_GL_DestroyContext(m_gl_context);
#endif
    SDL_DestroyWindow(m_window);
    SDL_Quit();
}

// The frame drawn last: 8-bit RGB, rows top to bottom. Empty if the graphics
// device was lost, which only Windows tells.
std::vector<unsigned char> AppBase::readPixels(int* w, int* h)
{
#ifdef _WIN32
    return m_d3d->readPixels(w, h);
#else
    SDL_GetWindowSizeInPixels(m_window, w, h);
    std::vector<unsigned char> rgba((size_t)*w * *h * 4), rgb((size_t)*w * *h * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, *w, *h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    for (int y = 0; y < *h; y++) // GL rows are bottom-up
        for (int x = 0; x < *w; x++)
            for (int c = 0; c < 3; c++)
                rgb[((size_t)y * *w + x) * 3 + c] = rgba[((size_t)(*h - 1 - y) * *w + x) * 4 + c];
    return rgb;
#endif
}

// Debug frame dump (LABRADOR_FRAME_DUMP=<path.ppm> with --smoke): writes the
// final frame as binary PPM, for eyeballing layouts headlessly.
static void writePpm(const char* path, int w, int h, const std::vector<unsigned char>& rgb)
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

// Waits until deadline_ns, or until a click, a key, the wheel or the window
// wants a frame, so that the pacing never holds a click up. Mouse motion alone
// doesn't end the wait: a fast mouse sends a thousand of them a second.
static void waitForFrame(Uint64 deadline_ns, std::vector<SDL_Event>& pending)
{
    for (Uint64 now = SDL_GetTicksNS(); now < deadline_ns; now = SDL_GetTicksNS())
    {
        SDL_Event event;
        if (!SDL_WaitEventTimeout(&event, (Sint32)((deadline_ns - now + 999999) / 1000000)))
            return;
        pending.push_back(event);
        if (event.type != SDL_EVENT_MOUSE_MOTION)
            return;
    }
}

void AppBase::Run()
{
    StartUp();

#ifdef LABRADOR_QA
    QaSetup(m_qa_run ? m_qa_filter.c_str() : nullptr);
#endif

    if (m_smoke_frames > 0 || m_qa_run)
    {
        // don't block on vsync for an invisible CI window
#ifdef _WIN32
        m_d3d->setVsync(false);
#else
        SDL_GL_SetSwapInterval(0);
#endif
    }

    int frames_rendered = 0;
    // Frame pacing. The interval is a floor under vsync, which many drivers
    // ignore for a hidden window, and which drawing by the CPU often lacks.
    // --qa and --smoke runs draw every frame, as fast as they can.
    constexpr double kFrameMs = 1000.0 / 65, kSlowFrameMs = 1000.0 / 31;
    const bool paced = m_smoke_frames == 0 && !m_qa_run;
    int settle_frames = 3; // ImGui needs a few frames to finish reacting to input
    double busy_ms = 0;    // what a frame costs this computer, smoothed
    std::vector<SDL_Event> pending;
    FrameCache cache;
#ifndef _WIN32
    cache.initGL(m_window, m_drawn_by_cpu);
#endif
    while (!m_done)
    {
        const auto resting = [&] { return !animating() && settle_frames <= 0 && !ImGui::IsAnyMouseDown(); };
        if (paced && pending.empty() && resting())
            SDL_WaitEventTimeout(nullptr, 100);
        const Uint64 work_start_ns = SDL_GetTicksNS();
        if (m_smoke_frames > 0 && frames_rendered++ >= m_smoke_frames)
            m_done = true;

        const auto handle = [&](const SDL_Event& event) {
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
        // Each before the next is fetched: SDL then frees the text that came
        // with it. (Of those pending, only the last can have any.)
        for (const SDL_Event& event : pending)
            handle(event);
        pending.clear();
        for (SDL_Event event; SDL_PollEvent(&event);)
            handle(event);

        if (SDL_GetWindowFlags(m_window) & SDL_WINDOW_MINIMIZED)
        {
            SDL_Delay(10);
            continue;
        }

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
        if (m_d3d->lost())
        {
            m_d3d->restart();
            m_drawn_by_cpu = m_d3d->drawnByCpu();
            cache.invalidate();
            graphicsRestarted();
        }
        m_d3d->newFrame();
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
        int display_w, display_h;
        SDL_GetWindowSizeInPixels(m_window, &display_w, &display_h);
        // The theme's window colour, so that a layout which fills the window
        // needn't draw its background over the cleared one.
        const ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
        // A frame that is read back below is drawn whole, whatever changed.
        const bool whole = !paced || m_capture_requested;
#ifdef _WIN32
        const FrameCache::Plan plan = m_d3d->draw(cache, ImGui::GetDrawData(), display_w, display_h, bg, whole);
        if (m_d3d->lost())
            continue; // nothing was drawn; the next frame starts the device again
#else
        glViewport(0, 0, display_w, display_h);
        const FrameCache::Plan plan = cache.drawGL(ImGui::GetDrawData(), display_w, display_h, bg, whole);
#endif
        int w, h;
        if (m_smoke_frames > 0 && m_done)
            if (const char* dump = SDL_getenv("LABRADOR_FRAME_DUMP"))
            {
                const std::vector<unsigned char> rgb = readPixels(&w, &h);
                writePpm(dump, w, h, rgb);
            }
#ifdef LABRADOR_QA
        // Prediction-QA: a running test asked for this frame to be captured.
        if (const char* cap = QaConsumeFrameDump())
        {
            const std::vector<unsigned char> rgb = readPixels(&w, &h);
            writePpm(cap, w, h, rgb);
        }
#endif
        if (m_capture_requested)
        {
            m_capture_rgb = readPixels(&m_capture_w, &m_capture_h);
            m_capture_ready = !m_capture_rgb.empty();
            m_capture_requested = !m_capture_ready; // the next frame tries again
        }
        settle_frames--;
        busy_ms += 0.1 * ((SDL_GetTicksNS() - work_start_ns) / 1e6 - busy_ms);
#ifdef _WIN32
        m_d3d->present(cache, plan);
#else
        cache.presentGL(plan);
#endif
        if (paced && !resting())
        {
            // Half the frames where drawing them all would take over half a core
            const double frame_ms = m_drawn_by_cpu || busy_ms > 0.5 * kFrameMs ? kSlowFrameMs : kFrameMs;
            waitForFrame(work_start_ns + (Uint64)(frame_ms * 1e6), pending);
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
