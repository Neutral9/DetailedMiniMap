#pragma once

// What the map is drawn with: our own sprites (Overlay), put into the game's menus as it draws them. Screen pixels;
// colours packed 0xAABBGGRR.
struct Canvas
{
    struct V2
    {
        float x, y;
    };
    using Color = std::uint32_t;

    virtual ~Canvas() = default;

    virtual void Image(void* a_texture, V2 a_min, V2 a_max, Color a_tint) = 0;  // a_texture: an ID3D11ShaderResourceView
    virtual void Fill(V2 a_min, V2 a_max, Color a_color) = 0;
    virtual void Outline(V2 a_min, V2 a_max, Color a_color, float a_width) = 0;
    virtual void Line(V2 a_from, V2 a_to, Color a_color, float a_width) = 0;
    // a line of many points in one piece, a colour at each; a_soft: a glow, fading from its middle to nothing at its edges
    virtual void Ribbon(const std::vector<V2>& a_points, const std::vector<Color>& a_colors, float a_width, bool a_soft) = 0;
    virtual void Disc(V2 a_centre, float a_radius, Color a_color) = 0;
    virtual void Ring(V2 a_centre, float a_radius, Color a_color, float a_width) = 0;
    virtual void Triangle(V2 a_a, V2 a_b, V2 a_c, Color a_color) = 0;
    // the texture on any four corners (turned): a_p0 its top left, then clockwise
    virtual void ImageQuad(void* a_texture, V2 a_p0, V2 a_p1, V2 a_p2, V2 a_p3, Color a_tint) = 0;

    // a rectangle with rounded corners (a_corner their radius: half a side makes a circle of a square), its edge soft
    virtual void RoundFill(V2 a_min, V2 a_max, Color a_color, float a_corner) = 0;
    virtual void RoundOutline(V2 a_min, V2 a_max, Color a_color, float a_corner, float a_width) = 0;
    // ...cut out of a texture: over the rectangle (u, v 0..1) lies its (uv[0] + uv[1] u + uv[2] v, uv[3] + uv[4] u + uv[5] v)
    virtual void RoundImage(void* a_texture, V2 a_min, V2 a_max, Color a_tint, float a_corner, const float (&a_uv)[6]) = 0;

    // a line of text (UTF-8), a_at its top left, a_size px high
    virtual void Text(float a_size, V2 a_at, Color a_color, std::string_view a_text) = 0;

    // everything after only inside this rectangle, until Unclip
    virtual void Clip(V2 a_min, V2 a_max) = 0;
    virtual void Unclip() = 0;
};
