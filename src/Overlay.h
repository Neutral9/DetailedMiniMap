#pragma once

#include "Canvas.h"

// 2D sprites drawn with our own small D3D11 pass into whatever the game is drawing its menus to: the minimap right after
// the HUD's own movie (under every other menu), the local map as a menu of its own, before the cursor menu, so the game's
// cursor stays on top of it.
namespace Overlay
{
    struct Vertex
    {
        float         x, y;    // screen px
        float         u, v;    // texture coordinates; a disc's or a line's own -1..1
        std::uint32_t color;   // 0xAABBGGRR
        float         mode;    // 0 textured, 1 solid, 2 disc, 3 line (soft edges), 4 text
    };

    struct Batch
    {
        void*               texture = nullptr;  // ID3D11ShaderResourceView, nullptr: none textured in it yet
        std::vector<Vertex> vertices;           // triangles
        float               clip[4]{};          // x0 y0 x1 y1, screen px
        bool                clipped = false;
    };

    // a Canvas that collects sprites
    class Sprites final : public Canvas
    {
    public:
        void Image(void* a_texture, V2 a_min, V2 a_max, Color a_tint) override;
        void Fill(V2 a_min, V2 a_max, Color a_color) override;
        void Outline(V2 a_min, V2 a_max, Color a_color, float a_width) override;
        void Line(V2 a_from, V2 a_to, Color a_color, float a_width) override;
        void Ribbon(const std::vector<V2>& a_points, const std::vector<Color>& a_colors, float a_width, bool a_soft) override;
        void Disc(V2 a_centre, float a_radius, Color a_color) override;
        void Ring(V2 a_centre, float a_radius, Color a_color, float a_width) override;
        void Triangle(V2 a_a, V2 a_b, V2 a_c, Color a_color) override;
        void ImageQuad(void* a_texture, V2 a_p0, V2 a_p1, V2 a_p2, V2 a_p3, Color a_tint) override;

        void RoundFill(V2 a_min, V2 a_max, Color a_color, float a_corner) override;
        void RoundOutline(V2 a_min, V2 a_max, Color a_color, float a_corner, float a_width) override;
        void RoundImage(void* a_texture, V2 a_min, V2 a_max, Color a_tint, float a_corner, const float (&a_uv)[6]) override;
        void Text(float a_size, V2 a_at, Color a_color, std::string_view a_text) override;
        void Clip(V2 a_min, V2 a_max) override;
        void Unclip() override;

        void Clear();  // empty again, the room kept

        std::vector<Batch> batches;

    private:
        std::vector<std::vector<Vertex>> spare;
        float                clip[4]{};
        bool                 clipped = false;
        void                 Round(void* a_texture, V2 a_min, V2 a_max, Color a_color, float a_corner, const float (&a_uv)[6]);
        std::vector<Vertex>& Into(void* a_texture);
        void                 Quad(void* a_texture, V2 a_p0, V2 a_p1, V2 a_p2, V2 a_p3, float a_u0, float a_v0, float a_u1, float a_v1, Color a_color, float a_mode);
    };

    void Prepare();  // once the game's data is loaded: the shaders compile on a thread of their own

    // inside a menu's drawing: the sprites over what is drawn so far, a_w x a_h the screen they were made for (scaled to
    // the target's size); false: nothing could be drawn
    // a_note: told what the GPU took (microseconds), frames later; nullptr: not measured
    using GpuNote = void (*)(std::int64_t, bool);
    bool Draw(const std::vector<Batch>& a_batches, float a_w, float a_h, GpuNote a_note = nullptr, bool a_local = false);
}
