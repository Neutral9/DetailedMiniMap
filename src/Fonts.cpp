#include "Fonts.h"

#include <d3d11.h>
#include <cwctype>
#include <fstream>

namespace Fonts
{
    namespace
    {
        constexpr int kAtlasW = 2048, kAtlasH = 1024;
        constexpr int kDesign = 1024;  // px: the size the letters' steps are measured at (whole px at a small one add up wrong)

        struct Face
        {
            std::wstring name;
            int          weight = FW_NORMAL;
        };

        struct Sized
        {
            HFONT font = nullptr;
            int   ascent = 0;  // px from the line's top to its base
        };

        HDC                                        dc = nullptr;
        std::vector<Face>                          faces;
        std::map<std::pair<std::size_t, int>, Sized> fonts;     // by face and size
        std::unordered_map<std::uint64_t, Glyph>   glyphs;      // by letter and size
        std::unordered_map<char32_t, std::pair<std::size_t, float>> known;  // a letter's face, its step (of the size)
        std::vector<std::uint8_t>                  atlas;
        int                                        penX = 1, penY = 1, rowH = 0;
        int                                        dirty0 = kAtlasH, dirty1 = 0;  // rows not in the texture yet
        bool                                       full = false;
        ID3D11Texture2D*                           texture = nullptr;
        ID3D11ShaderResourceView*                  view = nullptr;

        const Sized& FontOf(std::size_t a_face, int a_size)
        {
            auto& f = fonts[{ a_face, a_size }];
            if (!f.font) {
                f.font = CreateFontW(a_size, 0, 0, 0, faces[a_face].weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                    DEFAULT_PITCH | FF_DONTCARE, faces[a_face].name.c_str());
                SelectObject(dc, f.font);
                TEXTMETRICW tm{};
                GetTextMetricsW(dc, &tm);
                f.ascent = tm.tmAscent;
            }
            return f;
        }

        // Windows has this font (it gives another for a name it does not know)
        bool Has(const std::wstring& a_name)
        {
            const auto font = CreateFontW(20, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, a_name.c_str());
            const auto before = SelectObject(dc, font);
            wchar_t    got[LF_FACESIZE]{};
            GetTextFaceW(dc, LF_FACESIZE, got);
            SelectObject(dc, before);
            DeleteObject(font);
            return _wcsicmp(got, a_name.c_str()) == 0;
        }

        // the family a font file names itself (its 'name' table, the Windows entry)
        std::wstring FamilyOf(const std::filesystem::path& a_file)
        {
            std::ifstream     in(a_file, std::ios::binary);
            std::vector<char> d((std::istreambuf_iterator<char>(in)), {});
            const auto        u16 = [&](std::size_t a_at) { return a_at + 2 <= d.size() ? static_cast<std::size_t>(static_cast<std::uint8_t>(d[a_at]) << 8 | static_cast<std::uint8_t>(d[a_at + 1])) : 0u; };
            const auto        u32 = [&](std::size_t a_at) { return u16(a_at) << 16 | u16(a_at + 2); };
            for (std::size_t t = 0; t < u16(4); ++t) {
                const auto entry = 12 + t * 16;
                if (u32(entry) != 0x6E616D65) {  // "name"
                    continue;
                }
                const auto table = u32(entry + 8), text = table + u16(table + 4);
                for (std::size_t n = 0; n < u16(table + 2); ++n) {
                    const auto rec = table + 6 + n * 12;
                    if (u16(rec) == 3 && u16(rec + 6) == 1) {
                        std::wstring out;
                        for (std::size_t c = 0; c + 1 < u16(rec + 8); c += 2) {
                            out.push_back(static_cast<wchar_t>(u16(text + u16(rec + 10) + c)));
                        }
                        return out;
                    }
                }
            }
            return {};
        }

        void Init()
        {
            dc = CreateCompatibleDC(nullptr);
            SetMapMode(dc, MM_TEXT);
            atlas.assign(static_cast<std::size_t>(kAtlasW) * kAtlasH, 0);
            std::error_code error;
            std::vector<std::filesystem::path> files;
            for (const auto& f : std::filesystem::directory_iterator("Data/SKSE/Plugins/DetailedMiniMap/Fonts", error)) {
                auto ext = f.path().extension().wstring();
                std::ranges::transform(ext, ext.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
                if (ext == L".ttf" || ext == L".otf") {
                    files.push_back(f.path());
                }
            }
            std::ranges::sort(files);
            for (const auto& f : files) {
                const auto family = FamilyOf(f);
                if (!family.empty() && AddFontResourceExW(f.c_str(), FR_PRIVATE, nullptr) > 0 && Has(family)) {
                    faces.push_back({ family });
                } else {
                    logger::warn("text: the font '{}' could not be used", f.filename().string());
                }
            }
            for (const auto name : { L"Bahnschrift SemiCondensed", L"Bahnschrift", L"Segoe UI", L"Microsoft YaHei UI", L"Microsoft YaHei", L"Microsoft JhengHei UI", L"Yu Gothic UI",
                     L"Meiryo UI", L"MS Gothic", L"SimSun", L"Malgun Gothic", L"Arial", L"Tahoma" }) {
                if (Has(name)) {
                    faces.push_back({ name });
                }
            }
            if (faces.empty()) {
                faces.push_back({ L"" });  // whatever Windows gives
            }
            std::string first;
            for (const auto c : faces.front().name) {
                first.push_back(c < 128 ? static_cast<char>(c) : '?');
            }
            logger::info("text: '{}', {} fonts", first, faces.size());
        }

        // the first font with this letter, and its step
        std::pair<std::size_t, float> Known(char32_t a_letter)
        {
            if (const auto it = known.find(a_letter); it != known.end()) {
                return it->second;
            }
            const auto  c = static_cast<wchar_t>(a_letter);
            std::size_t face = 0;
            for (std::size_t i = 0; i < faces.size(); ++i) {
                SelectObject(dc, FontOf(i, kDesign).font);
                WORD index = 0xFFFF;
                if (GetGlyphIndicesW(dc, &c, 1, &index, GGI_MARK_NONEXISTING_GLYPHS) != GDI_ERROR && index != 0xFFFF) {
                    face = i;
                    break;
                }
            }
            SelectObject(dc, FontOf(face, kDesign).font);
            GLYPHMETRICS gm{};
            const MAT2   same{ { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };
            GetGlyphOutlineW(dc, c, GGO_METRICS | GGO_UNHINTED, &gm, 0, nullptr, &same);
            return known[a_letter] = { face, static_cast<float>(gm.gmCellIncX) / static_cast<float>(kDesign) };
        }
    }

    char32_t Next(std::string_view& a_text)
    {
        const auto byte = [&](std::size_t a_i) { return a_i < a_text.size() ? static_cast<std::uint8_t>(a_text[a_i]) : 0u; };
        const auto first = byte(0);
        std::size_t n = first < 0x80 ? 1 : (first >> 5) == 6 ? 2 : (first >> 4) == 14 ? 3 : (first >> 3) == 30 ? 4 : 1;
        char32_t    out = n == 1 ? (first < 0x80 ? first : U'?') : first & (0x7Fu >> n);
        for (std::size_t i = 1; i < n; ++i) {
            if ((byte(i) & 0xC0) != 0x80) {  // cut short, or not UTF-8 at all (a name in an old code page)
                n = 1;
                out = U'?';
                break;
            }
            out = out << 6 | (byte(i) & 0x3F);
        }
        a_text.remove_prefix(std::min(n, a_text.size()));
        return out > 0xFFFF ? U'?' : out;
    }

    const Glyph* Find(char32_t a_letter, int a_size)
    {
        const auto key = static_cast<std::uint64_t>(a_size) << 32 | a_letter;
        if (const auto it = glyphs.find(key); it != glyphs.end()) {
            return &it->second;
        }
        if (!dc) {
            Init();
        }
        const auto [face, step] = Known(a_letter);
        const auto& font = FontOf(face, a_size);
        SelectObject(dc, font.font);
        Glyph g;
        g.advance = step * static_cast<float>(a_size);
        GLYPHMETRICS gm{};
        const MAT2   same{ { 0, 1 }, { 0, 0 }, { 0, 0 }, { 0, 1 } };
        const auto   bytes = GetGlyphOutlineW(dc, static_cast<wchar_t>(a_letter), GGO_GRAY8_BITMAP | GGO_UNHINTED, &gm, 0, nullptr, &same);
        if (bytes != GDI_ERROR && bytes > 0) {
            const int w = static_cast<int>(gm.gmBlackBoxX), h = static_cast<int>(gm.gmBlackBoxY);
            if (penX + w + 1 > kAtlasW) {
                penX = 1;
                penY += rowH + 1;
                rowH = 0;
            }
            if (penY + h + 1 > kAtlasH || w + 2 > kAtlasW) {
                full = true;  // emptied before the next drawing: what is laid out now still points into it
                return nullptr;
            }
            std::vector<std::uint8_t> bits(bytes);
            GetGlyphOutlineW(dc, static_cast<wchar_t>(a_letter), GGO_GRAY8_BITMAP | GGO_UNHINTED, &gm, bytes, bits.data(), &same);
            const std::size_t pitch = (static_cast<std::size_t>(w) + 3) & ~std::size_t{ 3 };
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const auto at = static_cast<std::size_t>(y) * pitch + static_cast<std::size_t>(x);
                    const int  v = at < bits.size() ? bits[at] : 0;  // 0..64
                    atlas[static_cast<std::size_t>(penY + y) * kAtlasW + static_cast<std::size_t>(penX + x)] = static_cast<std::uint8_t>(std::min(v * 255 / 64, 255));
                }
            }
            g.u0 = static_cast<float>(penX) / kAtlasW, g.v0 = static_cast<float>(penY) / kAtlasH;
            g.u1 = static_cast<float>(penX + w) / kAtlasW, g.v1 = static_cast<float>(penY + h) / kAtlasH;
            g.width = static_cast<float>(w), g.height = static_cast<float>(h);
            g.left = static_cast<float>(gm.gmptGlyphOrigin.x);
            g.top = static_cast<float>(FontOf(0, a_size).ascent - gm.gmptGlyphOrigin.y);  // every font on the first one's base line
            dirty0 = std::min(dirty0, penY);
            dirty1 = std::max(dirty1, penY + h);
            penX += w + 1;
            rowH = std::max(rowH, h);
        }
        return &(glyphs[key] = g);
    }

    float Width(std::string_view a_text, float a_size)
    {
        // by the letters' steps alone: none of them has to be drawn for it
        if (!dc) {
            Init();
        }
        float x = 0.0f;
        while (!a_text.empty()) {
            x += Known(Next(a_text)).second;
        }
        return x * a_size;
    }

    float Middle(float a_size)
    {
        const auto letter = Find(U'H', std::clamp(static_cast<int>(a_size + 0.5f), 6, 160));
        return letter && letter->height > 0.0f ? letter->top + letter->height * 0.5f : a_size * 0.55f;
    }

    void* Texture(ID3D11Device* a_device)
    {
        if (!view) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = kAtlasW;
            d.Height = kAtlasH;
            d.MipLevels = d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8_UNORM;
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(a_device->CreateTexture2D(&d, nullptr, &texture)) || FAILED(a_device->CreateShaderResourceView(texture, nullptr, &view))) {
                return nullptr;
            }
            dirty0 = 0;
            dirty1 = kAtlasH;
        }
        return view;
    }

    void Upload(ID3D11DeviceContext* a_context)
    {
        if (texture && dirty1 > dirty0 && !atlas.empty()) {
            const D3D11_BOX box{ 0, static_cast<UINT>(dirty0), 0, kAtlasW, static_cast<UINT>(dirty1), 1 };
            a_context->UpdateSubresource(texture, 0, &box, atlas.data() + static_cast<std::size_t>(dirty0) * kAtlasW, kAtlasW, 0);
            dirty0 = kAtlasH;
            dirty1 = 0;
        }
        if (full) {
            // sizes dragged through in the menu filled it: begun anew (this drawing has its letters already; the rows it
            // points to are only written over with the next one)
            full = false;
            glyphs.clear();
            std::ranges::fill(atlas, std::uint8_t{ 0 });
            penX = penY = 1;
            rowH = 0;
        }
    }
}
