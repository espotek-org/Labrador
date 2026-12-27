#pragma once

#include <SDL3/SDL.h>
#include "imgui.h"

#include <memory>
#include <string>
#include <vector>

class D3D11Renderer;

// Owns SDL init, the window, its OpenGL or Direct3D side, ImGui/ImPlot contexts, fonts and
// the main loop. Derived from the Monash LabraScope AppBase (SDL2) rewritten
// for SDL3 + ImGui 1.92, following the patterns proven in Brent's Android app.
class AppBase
{
  public:
    // `hidden`: the window is never shown, and nothing asks for a click (--try-start).
    AppBase(const char* title, bool hidden = false);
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
    // Whether the picture changes by itself. When it doesn't, frames are drawn
    // for input and otherwise ten times a second (the device poll and the
    // status line need no more).
    virtual bool animating() const { return true; }
    // The graphics device started again (Windows only): textures loaded with
    // LoadTextureFromMemory() are gone, and must be loaded again.
    virtual void graphicsRestarted() {}

    void RequestQuit() { m_done = true; }

    // Fonts loaded at init: Rajdhani (classic + "Modern" CRT themes) and
    // VT323 (the "Retro" CRT themes). Run() picks per frame from the theme.
    ImFont* m_font_default = nullptr;
    ImFont* m_font_retro = nullptr;
    float m_font_scale = 1.0f;

    SDL_Window* m_window = nullptr;
#ifdef _WIN32
    std::unique_ptr<D3D11Renderer> m_d3d;
#else
    SDL_GLContext m_gl_context = nullptr;
#endif
    bool m_drawn_by_cpu = false;
    float m_main_scale = 1.0f;

    // Usable content rectangle inside the window: on Android this excludes the
    // status bar (top) and navigation bar (bottom); on desktop it is the whole
    // window. Refreshed each frame before Update().
    float m_content_x = 0.0f;
    float m_content_y = 0.0f;
    float m_content_w = 0.0f;
    float m_content_h = 0.0f;

  protected:
    int m_exit_code = 0;

  private:
    void loadFonts();
    std::vector<unsigned char> readPixels(int* w, int* h);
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
