#pragma once
// Tells whether a frame would look any different from the one on the screen.
// ImGui builds every frame afresh and doesn't know, so what it wants drawn is
// compared with last frame's: when that is the same, the window already shows
// it, and drawing and swapping can be skipped.
//
// Redrawing only the windows that changed was tried too (2026-12-25). It needs
// the picture kept in a texture and copied to the window every frame, and with
// a trace moving that copy costs more than the drawing it saves.
#include "imgui.h"
#include <SDL3/SDL.h>
#include <cstring>

class FrameCache
{
  public:
    void invalidate() { m_last = 0; }

    bool changed(const ImDrawData* dd, int w, int h, const ImVec4& bg)
    {
        Uint64 now = mix(mix(1, &bg, sizeof bg), &w, sizeof w);
        now = mix(now, &h, sizeof h);
        for (const ImDrawList* l : dd->CmdLists)
        {
            now = mix(now, l->VtxBuffer.Data, l->VtxBuffer.size_in_bytes());
            now = mix(now, l->IdxBuffer.Data, l->IdxBuffer.size_in_bytes());
            for (const ImDrawCmd& c : l->CmdBuffer)
            {
                const Uint64 id[2] = { (Uint64)c.GetTexID(), c.ElemCount };
                now = mix(mix(now, &c.ClipRect, sizeof c.ClipRect), id, sizeof id);
            }
        }
        bool same = now == m_last;
        if (dd->Textures)
            for (const ImTextureData* t : *dd->Textures)
                same &= t->Status == ImTextureStatus_OK; // else the renderer has glyphs to add
        m_last = now;
        return !same;
    }

  private:
    static Uint64 mix(Uint64 h, const void* data, size_t n)
    {
        const char* p = static_cast<const char*>(data);
        Uint64 v;
        for (; n >= 8; p += 8, n -= 8)
        {
            std::memcpy(&v, p, 8);
            h = (h ^ v) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 32;
        }
        v = n;
        std::memcpy(&v, p, n);
        h = (h ^ v) * 0x9E3779B97F4A7C15ull;
        return h ^ (h >> 32);
    }
    Uint64 m_last = 0;
};
