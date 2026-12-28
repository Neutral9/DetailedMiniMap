#pragma once

struct ID3D11Device;
struct ID3D11DeviceContext;

// The map's text: letters drawn by Windows (GDI) as they are met, kept in one texture. The font: the first .ttf or .otf in
// Data/SKSE/Plugins/DetailedMiniMap/Fonts, else a narrow one Windows has; a letter it lacks (Chinese, Japanese) from the
// next font that has it. One thread only: the one the game draws its menus on.
namespace Fonts
{
    struct Glyph
    {
        float u0 = 0.0f, v0 = 0.0f, u1 = 0.0f, v1 = 0.0f;  // where it lies in the texture
        float left = 0.0f, top = 0.0f;                     // its box from the pen and the line's top (px)
        float width = 0.0f, height = 0.0f;                 // 0: nothing to draw (a space)
        float advance = 0.0f;                              // the pen's step
    };

    const Glyph* Find(char32_t a_letter, int a_size);  // a_size px high; nullptr: no room for it now
    char32_t     Next(std::string_view& a_text);       // the next letter of a UTF-8 text, taken off it

    // each letter of a line that has anything to draw, with the pen's place (px from the line's start)
    template <class F>
    float Lay(std::string_view a_text, float a_size, F&& a_letter)
    {
        const int size = std::clamp(static_cast<int>(a_size + 0.5f), 6, 160);
        float     x = 0.0f;
        while (!a_text.empty()) {
            if (const auto glyph = Find(Next(a_text), size)) {
                if (glyph->width > 0.0f) {
                    a_letter(*glyph, x);
                }
                x += glyph->advance;
            }
        }
        return x;
    }

    float Width(std::string_view a_text, float a_size);  // px
    float Middle(float a_size);                          // px from a line's top to the middle of its capitals

    void* Texture(ID3D11Device* a_device);        // an ID3D11ShaderResourceView: how much of a pixel is covered, in red
    void  Upload(ID3D11DeviceContext* a_context);  // the letters drawn since the last time into it
}
