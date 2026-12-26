#pragma once

#include <SDL3/SDL.h>
#include "imgui.h"

#include <string>
#include <vector>

#ifdef _WIN32
struct ID3D11Device;
struct ID3D11DeviceContext;
struct IDXGISwapChain;
struct IDXGISwapChain1;
struct ID3D11RenderTargetView;
class FrameCache;
#endif

// Owns SDL init, the window, the GL context, ImGui/ImPlot contexts, fonts and
// the main loop. Derived from the Monash LabraScope AppBase (SDL2) rewritten
// for SDL3 + ImGui 1.92, following the patterns proven in Brent's Android app.
class AppBase
{
  public:
    AppBase(const char* title);
    virtual ~AppBase();

    AppBase(const AppBase&) = delete;
    AppBase& operator=(const AppBase&) = delete;

    void Run();

    // Render this many frames then exit (0 = run until quit). For smoke tests/CI.
    void SetSmokeFrames(int frames) { m_smoke_frames = frames; }
    bool smokeRun() const { return m_smoke_frames > 0; }

    // QA builds (-DLABRADOR_QA=ON): run the test suite headlessly and exit.
    // filter is a Test Engine filter string ("all", "gui", "hw", ...).
    void SetQaRun(const char* filter) { m_qa_run = true; m_qa_filter = filter; }
    bool qaRun() const { return m_qa_run; }
    // Process exit code (non-zero when a headless QA run failed).
    int exitCode() const { return m_exit_code; }

    // Usable content rect (excludes Android system bars) and UI scale — for
    // frontends that lay out the whole client area.
    float contentX() const { return m_content_x; }
    float contentY() const { return m_content_y; }
    float contentW() const { return m_content_w; }
    float contentH() const { return m_content_h; }
    float mainScale() const { return m_main_scale; }

    // User text-size factor (View > Text Size), applied to FontScaleMain
    // each frame. 1.0 = normal.
    float fontScale() const { return m_font_scale; }
    void setFontScale(float s) { m_font_scale = s; }

    // --auto-qa screenshots: keep the pixels of the next rendered frame, then
    // hand them over once (8-bit RGB, rows top to bottom).
    void requestFrameCapture() { m_capture_requested = true; }
    bool takeFrameCapture(int* width, int* height, std::vector<unsigned char>* rgb);

    // The window's size in screen coordinates and in pixels.
    void setWindowSize(int width, int height);
    void windowSize(int* width, int* height) const;
    void windowPixelSize(int* width, int* height) const;

    // Where the window system put the window (--auto-qa's gui.window.on_screen),
    // in screen coordinates: the client area, the frame around it (top includes
    // the title bar; frame_known false and all zero where SDL can't tell, as on
    // macOS and Wayland), and the usable area of the window's display.
    struct WindowPlacement
    {
        SDL_Rect client;
        int top, left, bottom, right;
        bool frame_known;
        SDL_Rect usable;
    };
    WindowPlacement windowPlacement() const;

  protected:
    virtual void StartUp() = 0;
    virtual void Update() = 0;  // one ImGui frame
    virtual void ShutDown() = 0;
    // Called after a graphics device reset (D3D11 TDR) to re-upload textures.
    virtual void onGraphicsReset() {}
    // Whether the picture changes by itself. When it doesn't, frames are drawn
    // for input and otherwise ten times a second (the device poll and the
    // status line need no more).
    virtual bool animating() const { return true; }

    void RequestQuit() { m_done = true; }

    // Fonts loaded at init: Rajdhani (classic + "Modern" CRT themes) and
    // VT323 (the "Retro" CRT themes). Run() picks per frame from the theme.
    ImFont* m_font_default = nullptr;
    ImFont* m_font_retro = nullptr;
    float m_font_scale = 1.0f;

    SDL_Window* m_window = nullptr;
#ifdef _WIN32
    ID3D11Device* m_d3d_device = nullptr;
    ID3D11DeviceContext* m_d3d_context = nullptr;
    IDXGISwapChain* m_swap_chain = nullptr;
    IDXGISwapChain1* m_swap_chain1 = nullptr; // non-null for FLIP_SEQUENTIAL + Present1
    ID3D11RenderTargetView* m_rtv = nullptr;
    int m_dx_w = 0;
    int m_dx_h = 0;
    int m_dx_max_dim = 16384;
    unsigned int m_dx_fl = 0;
    unsigned int m_swap_interval = 1;
#else
    SDL_GLContext m_gl_context = nullptr;
#endif
    bool m_software_gl = false;
    float m_main_scale = 1.0f;

    // Usable content rectangle inside the window: on Android this excludes the
    // status bar (top) and navigation bar (bottom); on desktop it is the whole
    // window. Refreshed each frame before Update().
    float m_content_x = 0.0f;
    float m_content_y = 0.0f;
    float m_content_w = 0.0f;
    float m_content_h = 0.0f;

  protected:
    std::string m_perf_log; // measurement only (PerfProbe.h)
    int m_exit_code = 0;

  private:
    void loadFonts();
#ifdef _WIN32
    void initD3D11(bool show_dialog);
    void shutdownD3D11();
    void recreateD3D11(FrameCache& cache, const char* trigger, long hr);
    bool resizeD3D11(int w, int h, FrameCache& cache);
    void readbackD3D11(int w, int h, std::vector<unsigned char>& rgb);
#endif
    std::string m_title;
    bool m_done = false;
    int m_smoke_frames = 0;
    bool m_qa_run = false;
    std::string m_qa_filter;
    bool m_capture_requested = false;
    bool m_capture_ready = false;
    int m_capture_w = 0;
    int m_capture_h = 0;
    std::vector<unsigned char> m_capture_rgb;
};
