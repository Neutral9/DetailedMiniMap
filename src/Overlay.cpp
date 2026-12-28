#include "Overlay.h"

#include "Fonts.h"
#include "GpuTimer.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <thread>

namespace Overlay
{
    // ---- the sprites
    std::vector<Vertex>& Sprites::Into(void* a_texture)
    {
        // a batch takes what is not textured, and one texture
        const auto fits = [&](const Batch& a_b) {
            return (!a_texture || !a_b.texture || a_b.texture == a_texture) && a_b.clipped == clipped && (!clipped || std::equal(std::begin(clip), std::end(clip), std::begin(a_b.clip)));
        };
        if (batches.empty() || !fits(batches.back())) {
            auto& b = batches.emplace_back();
            if (!spare.empty()) {
                b.vertices = std::move(spare.back());
                spare.pop_back();
            }
            b.clipped = clipped;
            std::copy(std::begin(clip), std::end(clip), std::begin(b.clip));
        }
        if (a_texture) {
            batches.back().texture = a_texture;
        }
        return batches.back().vertices;
    }

    void Sprites::Clear()
    {
        for (auto& b : batches) {
            b.vertices.clear();
            spare.push_back(std::move(b.vertices));
        }
        batches.clear();
        clipped = false;
    }

    void Sprites::Quad(void* a_texture, V2 a_p0, V2 a_p1, V2 a_p2, V2 a_p3, float a_u0, float a_v0, float a_u1, float a_v1, Color a_color, float a_mode)
    {
        // p0 p1 along the top, p3 p2 along the bottom
        auto&        out = Into(a_texture);
        const Vertex a{ a_p0.x, a_p0.y, a_u0, a_v0, a_color, a_mode }, b{ a_p1.x, a_p1.y, a_u1, a_v0, a_color, a_mode };
        const Vertex c{ a_p2.x, a_p2.y, a_u1, a_v1, a_color, a_mode }, d{ a_p3.x, a_p3.y, a_u0, a_v1, a_color, a_mode };
        out.insert(out.end(), { a, b, c, a, c, d });
    }

    void Sprites::Image(void* a_texture, V2 a_min, V2 a_max, Color a_tint)
    {
        if (a_texture) {
            Quad(a_texture, a_min, { a_max.x, a_min.y }, a_max, { a_min.x, a_max.y }, 0.0f, 0.0f, 1.0f, 1.0f, a_tint, 0.0f);
        }
    }

    void Sprites::Fill(V2 a_min, V2 a_max, Color a_color)
    {
        Quad(nullptr, a_min, { a_max.x, a_min.y }, a_max, { a_min.x, a_max.y }, 0.0f, 0.0f, 1.0f, 1.0f, a_color, 1.0f);
    }

    void Sprites::Outline(V2 a_min, V2 a_max, Color a_color, float a_width)
    {
        const float h = a_width * 0.5f;
        Fill({ a_min.x - h, a_min.y - h }, { a_max.x + h, a_min.y + h }, a_color);
        Fill({ a_min.x - h, a_max.y - h }, { a_max.x + h, a_max.y + h }, a_color);
        Fill({ a_min.x - h, a_min.y + h }, { a_min.x + h, a_max.y - h }, a_color);
        Fill({ a_max.x - h, a_min.y + h }, { a_max.x + h, a_max.y - h }, a_color);
    }

    void Sprites::Line(V2 a_from, V2 a_to, Color a_color, float a_width)
    {
        const float dx = a_to.x - a_from.x, dy = a_to.y - a_from.y, len = std::sqrt(dx * dx + dy * dy);
        if (len < 1e-3f) {
            return;
        }
        // a pixel wider either side, softened over it (v: -1..1 across)
        const float h = a_width * 0.5f + 1.0f;
        const float nx = -dy / len * h, ny = dx / len * h;
        Quad(nullptr, { a_from.x + nx, a_from.y + ny }, { a_to.x + nx, a_to.y + ny }, { a_to.x - nx, a_to.y - ny }, { a_from.x - nx, a_from.y - ny }, 0.0f, -1.0f, 0.0f, 1.0f,
            a_color, 3.0f);
    }

    void Sprites::Ribbon(const std::vector<V2>& a_points, const std::vector<Color>& a_colors, float a_width, bool a_soft)
    {
        const auto n = a_points.size();
        if (n < 2 || a_colors.size() < n) {
            return;
        }
        auto&       out = Into(nullptr);
        const float h = a_width * 0.5f + (a_soft ? 0.0f : 1.0f), mode = a_soft ? 5.0f : 3.0f;
        const auto  along = [&](std::size_t a_i) {  // the way from one point to the next
            const float dx = a_points[a_i + 1].x - a_points[a_i].x, dy = a_points[a_i + 1].y - a_points[a_i].y, len = std::max(std::sqrt(dx * dx + dy * dy), 1e-4f);
            return V2{ dx / len, dy / len };
        };
        Vertex was[2]{};
        for (std::size_t i = 0; i < n; ++i) {
            // across the middle of the turn
            const auto a = along(i > 0 ? i - 1 : 0), b = along(i + 1 < n ? i : n - 2);
            V2         side{ -(a.y + b.y), a.x + b.x };
            const float len = std::sqrt(side.x * side.x + side.y * side.y);
            const float by = len > 0.5f ? h / len * std::min(2.0f / len, 1.1f) : 0.0f;
            const auto& p = a_points[i];
            const Vertex now[2]{ { p.x + side.x * by, p.y + side.y * by, 0.0f, -1.0f, a_colors[i], mode }, { p.x - side.x * by, p.y - side.y * by, 0.0f, 1.0f, a_colors[i], mode } };
            if (i > 0) {
                out.insert(out.end(), { was[0], now[0], now[1], was[0], now[1], was[1] });
            }
            was[0] = now[0], was[1] = now[1];
        }
    }

    void Sprites::Disc(V2 a_centre, float a_radius, Color a_color)
    {
        const float r = a_radius + 1.0f;
        const float k = r / std::max(a_radius, 0.5f);  // the edge at 1, softened over the pixel past it
        Quad(nullptr, { a_centre.x - r, a_centre.y - r }, { a_centre.x + r, a_centre.y - r }, { a_centre.x + r, a_centre.y + r }, { a_centre.x - r, a_centre.y + r }, -k, -k, k, k,
            a_color, 2.0f);
    }

    void Sprites::Ring(V2 a_centre, float a_radius, Color a_color, float a_width)
    {
        // one closed band: neighbours share their corners (lines put end to end leave gaps on the outside of every bend)
        const int   n = a_radius > 40.0f ? 96 : 48;
        const float h = a_width * 0.5f + 1.0f;  // as a line's: softened over a pixel either side
        const float inner = std::max(a_radius - h, 0.0f), outer = a_radius + h;
        for (int i = 0; i < n; ++i) {
            const float a0 = 6.2831853f * static_cast<float>(i) / static_cast<float>(n), a1 = 6.2831853f * static_cast<float>((i + 1) % n) / static_cast<float>(n);
            const float c0 = std::cos(a0), s0 = std::sin(a0), c1 = std::cos(a1), s1 = std::sin(a1);
            Quad(nullptr, { a_centre.x + c0 * outer, a_centre.y + s0 * outer }, { a_centre.x + c1 * outer, a_centre.y + s1 * outer },
                { a_centre.x + c1 * inner, a_centre.y + s1 * inner }, { a_centre.x + c0 * inner, a_centre.y + s0 * inner }, 0.0f, -1.0f, 0.0f, 1.0f, a_color, 3.0f);
        }
    }

    void Sprites::Triangle(V2 a_a, V2 a_b, V2 a_c, Color a_color)
    {
        auto& out = Into(nullptr);
        out.insert(out.end(), { Vertex{ a_a.x, a_a.y, 0.0f, 0.0f, a_color, 1.0f }, Vertex{ a_b.x, a_b.y, 0.0f, 0.0f, a_color, 1.0f }, Vertex{ a_c.x, a_c.y, 0.0f, 0.0f, a_color, 1.0f } });
    }

    void Sprites::ImageQuad(void* a_texture, V2 a_p0, V2 a_p1, V2 a_p2, V2 a_p3, Color a_tint)
    {
        if (a_texture) {
            Quad(a_texture, a_p0, a_p1, a_p2, a_p3, 0.0f, 0.0f, 1.0f, 1.0f, a_tint, 0.0f);
        }
    }

    void Sprites::Clip(V2 a_min, V2 a_max)
    {
        clipped = true;
        clip[0] = a_min.x, clip[1] = a_min.y, clip[2] = a_max.x, clip[3] = a_max.y;
    }

    void Sprites::Unclip()
    {
        clipped = false;
    }

    namespace
    {
        // round a rounded rectangle, clockwise from its left side: a point of its edge and the way out of it there
        struct Edge
        {
            Canvas::V2 at, out;
        };

        std::vector<Edge> RoundEdge(Canvas::V2 a_min, Canvas::V2 a_max, float a_corner)
        {
            const float r = std::clamp(a_corner, 0.0f, std::min(a_max.x - a_min.x, a_max.y - a_min.y) * 0.5f);
            const int   steps = std::clamp(static_cast<int>(std::sqrt(r) * 2.5f), 3, 48);  // a corner's
            const Canvas::V2  centres[4]{ { a_min.x + r, a_min.y + r }, { a_max.x - r, a_min.y + r }, { a_max.x - r, a_max.y - r }, { a_min.x + r, a_max.y - r } };
            std::vector<Edge> out;
            out.reserve(static_cast<std::size_t>(steps + 1) * 4);
            for (int c = 0; c < 4; ++c) {
                for (int i = 0; i <= steps; ++i) {
                    const float a = 3.14159265f + 1.57079633f * (static_cast<float>(c) + static_cast<float>(i) / static_cast<float>(steps));
                    const Canvas::V2 n{ std::cos(a), std::sin(a) };
                    out.push_back({ { centres[c].x + n.x * r, centres[c].y + n.y * r }, n });
                }
            }
            return out;
        }
    }

    void Sprites::Round(void* a_texture, V2 a_min, V2 a_max, Color a_color, float a_corner, const float (&a_uv)[6])
    {
        const float w = a_max.x - a_min.x, h = a_max.y - a_min.y;
        if (w <= 0.0f || h <= 0.0f) {
            return;
        }
        const auto edge = RoundEdge(a_min, a_max, a_corner);
        auto&      out = Into(a_texture);
        const auto vertex = [&](float a_x, float a_y, Color a_col) {
            const float u = (a_x - a_min.x) / w, v = (a_y - a_min.y) / h;
            return Vertex{ a_x, a_y, a_uv[0] + a_uv[1] * u + a_uv[2] * v, a_uv[3] + a_uv[4] * u + a_uv[5] * v, a_col, a_texture ? 0.0f : 1.0f };
        };
        const auto middle = vertex((a_min.x + a_max.x) * 0.5f, (a_min.y + a_max.y) * 0.5f, a_color);
        const auto clear = a_color & 0x00FFFFFFu;
        out.reserve(out.size() + edge.size() * 9);
        for (std::size_t i = 0; i < edge.size(); ++i) {
            const auto &a = edge[i], &b = edge[(i + 1) % edge.size()];
            // whole up to half a pixel inside the edge, faded out half a pixel past it
            const auto ai = vertex(a.at.x - a.out.x * 0.5f, a.at.y - a.out.y * 0.5f, a_color), bi = vertex(b.at.x - b.out.x * 0.5f, b.at.y - b.out.y * 0.5f, a_color);
            const auto ao = vertex(a.at.x + a.out.x * 0.5f, a.at.y + a.out.y * 0.5f, clear), bo = vertex(b.at.x + b.out.x * 0.5f, b.at.y + b.out.y * 0.5f, clear);
            out.insert(out.end(), { middle, ai, bi, ai, ao, bo, ai, bo, bi });
        }
    }

    void Sprites::RoundFill(V2 a_min, V2 a_max, Color a_color, float a_corner)
    {
        if (a_corner <= 0.5f) {
            Fill(a_min, a_max, a_color);
        } else {
            Round(nullptr, a_min, a_max, a_color, a_corner, { 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f });
        }
    }

    void Sprites::RoundImage(void* a_texture, V2 a_min, V2 a_max, Color a_tint, float a_corner, const float (&a_uv)[6])
    {
        if (!a_texture) {
            return;
        }
        if (a_corner > 0.5f) {
            Round(a_texture, a_min, a_max, a_tint, a_corner, a_uv);
            return;
        }
        const auto corner = [&](float a_x, float a_y, float u, float v) {
            return Vertex{ a_x, a_y, a_uv[0] + a_uv[1] * u + a_uv[2] * v, a_uv[3] + a_uv[4] * u + a_uv[5] * v, a_tint, 0.0f };
        };
        const auto a = corner(a_min.x, a_min.y, 0.0f, 0.0f), b = corner(a_max.x, a_min.y, 1.0f, 0.0f), c = corner(a_max.x, a_max.y, 1.0f, 1.0f), d = corner(a_min.x, a_max.y, 0.0f, 1.0f);
        auto&      out = Into(a_texture);
        out.insert(out.end(), { a, b, c, a, c, d });
    }

    void Sprites::RoundOutline(V2 a_min, V2 a_max, Color a_color, float a_corner, float a_width)
    {
        if (a_corner <= 0.5f) {
            Outline(a_min, a_max, a_color, a_width);
            return;
        }
        const auto  edge = RoundEdge(a_min, a_max, a_corner);
        const float h = a_width * 0.5f + 1.0f;  // as a line's: softened over a pixel either side
        for (std::size_t i = 0; i < edge.size(); ++i) {
            const auto &a = edge[i], &b = edge[(i + 1) % edge.size()];
            Quad(nullptr, { a.at.x + a.out.x * h, a.at.y + a.out.y * h }, { b.at.x + b.out.x * h, b.at.y + b.out.y * h }, { b.at.x - b.out.x * h, b.at.y - b.out.y * h },
                { a.at.x - a.out.x * h, a.at.y - a.out.y * h }, 0.0f, -1.0f, 0.0f, 1.0f, a_color, 3.0f);
        }
    }

    void Sprites::Text(float a_size, V2 a_at, Color a_color, std::string_view a_text)
    {
        const auto device = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
        const auto atlas = device ? Fonts::Texture(device) : nullptr;
        if (!atlas || (a_color >> 24) == 0) {
            return;
        }
        Fonts::Lay(a_text, a_size, [&](const Fonts::Glyph& a_g, float a_x) {
            // on whole pixels: a small letter between two is a blur
            const float x = std::round(a_at.x + a_x + a_g.left), y = std::round(a_at.y + a_g.top);
            Quad(atlas, { x, y }, { x + a_g.width, y }, { x + a_g.width, y + a_g.height }, { x, y + a_g.height }, a_g.u0, a_g.v0, a_g.u1, a_g.v1, a_color, 4.0f);
        });
    }

    // ---- the renderer
    namespace
    {
        constexpr char kShader[] = R"(
cbuffer C : register(b0)
{
    float4 screen;  // x 2 / width, y 2 / height (of the coordinate space)
};
Texture2D    tex : register(t0);
SamplerState smp : register(s0);

struct VIn
{
    float2 pos : POSITION;
    float2 uv : TEXCOORD0;
    float4 col : COLOR0;
    float  mode : TEXCOORD1;
};
struct VOut
{
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
    float4 col : COLOR0;
    float  mode : TEXCOORD1;
};

VOut VS(VIn i)
{
    VOut o;
    o.pos = float4(i.pos.x * screen.x - 1.0, 1.0 - i.pos.y * screen.y, 0.0, 1.0);
    o.uv = i.uv;
    o.col = i.col;
    o.mode = i.mode;
    return o;
}

float4 PS(VOut i) : SV_Target
{
    float4 c = i.col;
    float4 t = tex.Sample(smp, i.uv);  // taken outside the branches (gradients)
    float  d = i.mode < 2.5 ? length(i.uv) : abs(i.uv.y);
    float  aa = max(fwidth(d), 1e-4);
    if (i.mode < 0.5) {
        c *= t;
    } else if (i.mode > 4.5) {
        float k = saturate(1.0 - d * d);
        c.a *= k * k;  // a glow
    } else if (i.mode > 3.5) {
        c.a *= t.r;  // a letter: how much of the pixel it covers
    } else if (i.mode > 1.5) {
        c.a *= 1.0 - smoothstep(1.0 - aa, 1.0, d);  // a disc's or a line's soft edge
    }
    return c;
}
)";

        struct Compiled
        {
            std::atomic_bool done = false;
            bool             ok = false;
            ID3DBlob*        vs = nullptr;
            ID3DBlob*        ps = nullptr;
        } compiled;
        std::once_flag compileOnce;

        struct Renderer
        {
            bool                     tried = false, ready = false;
            ID3D11VertexShader*      vs = nullptr;
            ID3D11PixelShader*       ps = nullptr;
            ID3D11InputLayout*       layout = nullptr;
            ID3D11Buffer*            cb = nullptr;
            ID3D11Buffer*            vb = nullptr;
            UINT                     vbSize = 0;  // vertices it holds
            ID3D11SamplerState*      sampler = nullptr;
            ID3D11BlendState*        blend = nullptr;
            ID3D11RasterizerState*   raster = nullptr;
            ID3D11DepthStencilState* depth = nullptr;
        } r;

        void StartCompile()
        {
            std::call_once(compileOnce, [] {
                std::thread([] {
                    const auto module = LoadLibraryW(L"d3dcompiler_47.dll");
                    const auto compile = module ? reinterpret_cast<pD3DCompile>(GetProcAddress(module, "D3DCompile")) : nullptr;
                    compiled.ok = compile != nullptr;
                    const char* stages[2][2] = { { "VS", "vs_5_0" }, { "PS", "ps_5_0" } };
                    ID3DBlob**  out[2] = { &compiled.vs, &compiled.ps };
                    for (int i = 0; compiled.ok && i < 2; ++i) {
                        ID3DBlob* errors = nullptr;
                        if (FAILED(compile(kShader, sizeof(kShader) - 1, "Overlay", nullptr, nullptr, stages[i][0], stages[i][1], D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out[i], &errors))) {
                            logger::error("overlay: shader {}: {}", stages[i][0], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
                            compiled.ok = false;
                        }
                        if (errors) {
                            errors->Release();
                        }
                    }
                    compiled.done = true;
                }).detach();
            });
        }

        bool Init(ID3D11Device* a_device)
        {
            StartCompile();
            if (!compiled.done) {
                return false;
            }
            r.tried = true;
            bool ok = compiled.ok;
            if (ok) {
                const D3D11_INPUT_ELEMENT_DESC elements[] = {
                    { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                    { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                    { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                    { "TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                };
                ok = SUCCEEDED(a_device->CreateVertexShader(compiled.vs->GetBufferPointer(), compiled.vs->GetBufferSize(), nullptr, &r.vs)) &&
                     SUCCEEDED(a_device->CreatePixelShader(compiled.ps->GetBufferPointer(), compiled.ps->GetBufferSize(), nullptr, &r.ps)) &&
                     SUCCEEDED(a_device->CreateInputLayout(elements, 4, compiled.vs->GetBufferPointer(), compiled.vs->GetBufferSize(), &r.layout));
            }
            for (auto blob : { compiled.vs, compiled.ps }) {
                if (blob) {
                    blob->Release();
                }
            }
            compiled.vs = compiled.ps = nullptr;
            D3D11_BUFFER_DESC cb{ 16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
            ok = ok && SUCCEEDED(a_device->CreateBuffer(&cb, nullptr, &r.cb));
            D3D11_SAMPLER_DESC sd{};
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.MaxLOD = D3D11_FLOAT32_MAX;
            ok = ok && SUCCEEDED(a_device->CreateSamplerState(&sd, &r.sampler));
            D3D11_BLEND_DESC bd{};
            auto&            rt = bd.RenderTarget[0];
            rt.BlendEnable = TRUE;
            rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
            rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
            rt.BlendOp = D3D11_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D11_BLEND_ONE;
            rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
            rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
            rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            ok = ok && SUCCEEDED(a_device->CreateBlendState(&bd, &r.blend));
            D3D11_RASTERIZER_DESC rs{};
            rs.FillMode = D3D11_FILL_SOLID;
            rs.CullMode = D3D11_CULL_NONE;
            rs.ScissorEnable = TRUE;
            rs.DepthClipEnable = TRUE;
            ok = ok && SUCCEEDED(a_device->CreateRasterizerState(&rs, &r.raster));
            D3D11_DEPTH_STENCIL_DESC ds{};
            ds.DepthEnable = FALSE;
            ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
            ok = ok && SUCCEEDED(a_device->CreateDepthStencilState(&ds, &r.depth));
            r.ready = ok;
            logger::info("overlay: renderer {}", ok ? "ready" : "FAILED");
            return ok;
        }

        // the pipeline state we touch, put back afterwards
        struct StateBackup
        {
            ID3D11InputLayout*        layout = nullptr;
            D3D11_PRIMITIVE_TOPOLOGY  topology{};
            ID3D11Buffer*             vb = nullptr;
            UINT                      vbStride = 0, vbOffset = 0;
            ID3D11VertexShader*       vs = nullptr;
            ID3D11PixelShader*        ps = nullptr;
            ID3D11GeometryShader*     gs = nullptr;
            ID3D11Buffer*             vsCb = nullptr;
            ID3D11ShaderResourceView* psSrv = nullptr;
            ID3D11SamplerState*       sampler = nullptr;
            ID3D11RasterizerState*    raster = nullptr;
            D3D11_VIEWPORT            viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            UINT                      viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            D3D11_RECT                scissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            UINT                      scissorCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            ID3D11BlendState*         blend = nullptr;
            float                     blendFactor[4]{};
            UINT                      sampleMask = 0;
            ID3D11DepthStencilState*  depth = nullptr;
            UINT                      stencilRef = 0;

            void Save(ID3D11DeviceContext* c)
            {
                c->IAGetInputLayout(&layout);
                c->IAGetPrimitiveTopology(&topology);
                c->IAGetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
                UINT n = 0;
                c->VSGetShader(&vs, nullptr, &n);
                n = 0;
                c->PSGetShader(&ps, nullptr, &n);
                n = 0;
                c->GSGetShader(&gs, nullptr, &n);
                c->VSGetConstantBuffers(0, 1, &vsCb);
                c->PSGetShaderResources(0, 1, &psSrv);
                c->PSGetSamplers(0, 1, &sampler);
                c->RSGetState(&raster);
                c->RSGetViewports(&viewportCount, viewports);
                c->RSGetScissorRects(&scissorCount, scissors);
                c->OMGetBlendState(&blend, blendFactor, &sampleMask);
                c->OMGetDepthStencilState(&depth, &stencilRef);
            }

            void Restore(ID3D11DeviceContext* c)
            {
                c->IASetInputLayout(layout);
                c->IASetPrimitiveTopology(topology);
                c->IASetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
                c->VSSetShader(vs, nullptr, 0);
                c->PSSetShader(ps, nullptr, 0);
                c->GSSetShader(gs, nullptr, 0);
                c->VSSetConstantBuffers(0, 1, &vsCb);
                c->PSSetShaderResources(0, 1, &psSrv);
                c->PSSetSamplers(0, 1, &sampler);
                c->RSSetState(raster);
                c->RSSetViewports(viewportCount, viewports);
                c->RSSetScissorRects(scissorCount, scissors);
                c->OMSetBlendState(blend, blendFactor, sampleMask);
                c->OMSetDepthStencilState(depth, stencilRef);
                for (IUnknown* p : std::initializer_list<IUnknown*>{ layout, vb, vs, ps, gs, vsCb, psSrv, sampler, raster, blend, depth }) {
                    if (p) {
                        p->Release();
                    }
                }
            }
        };
    }

    void Prepare()
    {
        StartCompile();
    }

    bool Draw(const std::vector<Batch>& a_batches, float a_w, float a_h, GpuNote a_note, bool a_local)
    {
        const auto device = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
        const auto data = RE::BSGraphics::Renderer::GetRendererDataSingleton();
        const auto context = data ? reinterpret_cast<ID3D11DeviceContext*>(data->context) : nullptr;
        if (!device || !context || a_w <= 0.0f || a_h <= 0.0f) {
            return false;
        }
        if (!r.tried) {
            Init(device);
        }
        if (!r.ready) {
            return false;
        }
        // what is drawn to now, and its size
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11DepthStencilView* dsv = nullptr;
        context->OMGetRenderTargets(1, &rtv, &dsv);
        if (dsv) {
            dsv->Release();
        }
        if (!rtv) {
            return false;
        }
        ID3D11Resource* resource = nullptr;
        rtv->GetResource(&resource);
        rtv->Release();
        ID3D11Texture2D* texture = nullptr;
        D3D11_TEXTURE2D_DESC desc{};
        if (resource && SUCCEEDED(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&texture)))) {
            texture->GetDesc(&desc);
            texture->Release();
        }
        if (resource) {
            resource->Release();
        }
        if (desc.Width == 0 || desc.Height == 0) {
            return false;
        }

        Fonts::Upload(context);  // the letters not met before

        // the vertices, all in one buffer
        std::size_t total = 0;
        for (const auto& b : a_batches) {
            total += b.vertices.size();
        }
        if (total == 0) {
            return true;
        }
        if (total > r.vbSize) {
            if (r.vb) {
                r.vb->Release();
                r.vb = nullptr;
            }
            r.vbSize = static_cast<UINT>(total + total / 2 + 1024);
            D3D11_BUFFER_DESC vd{ static_cast<UINT>(r.vbSize * sizeof(Vertex)), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
            if (FAILED(device->CreateBuffer(&vd, nullptr, &r.vb))) {
                r.vbSize = 0;
                return false;
            }
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(r.vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            return false;
        }
        auto* out = static_cast<Vertex*>(mapped.pData);
        for (const auto& b : a_batches) {
            std::memcpy(out, b.vertices.data(), b.vertices.size() * sizeof(Vertex));
            out += b.vertices.size();
        }
        context->Unmap(r.vb, 0);
        const float screen[4]{ 2.0f / a_w, 2.0f / a_h, 0.0f, 0.0f };
        if (SUCCEEDED(context->Map(r.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memcpy(mapped.pData, screen, sizeof(screen));
            context->Unmap(r.cb, 0);
        }

        static GpuTimer timer;
        if (a_note) {
            timer.Collect(context, a_note);
        }
        StateBackup backup;
        backup.Save(context);
        if (a_note) {
            timer.Begin(device, context, a_local);
        }
        const float          sx = static_cast<float>(desc.Width) / a_w, sy = static_cast<float>(desc.Height) / a_h;
        const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(desc.Width), static_cast<float>(desc.Height), 0.0f, 1.0f };
        constexpr UINT       kStride = sizeof(Vertex), kOffset = 0;
        context->RSSetViewports(1, &viewport);
        context->RSSetState(r.raster);
        context->IASetInputLayout(r.layout);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->IASetVertexBuffers(0, 1, &r.vb, &kStride, &kOffset);
        context->VSSetShader(r.vs, nullptr, 0);
        context->GSSetShader(nullptr, nullptr, 0);
        context->PSSetShader(r.ps, nullptr, 0);
        context->VSSetConstantBuffers(0, 1, &r.cb);
        context->PSSetSamplers(0, 1, &r.sampler);
        context->OMSetBlendState(r.blend, nullptr, 0xFFFFFFFF);
        context->OMSetDepthStencilState(r.depth, 0);
        UINT first = 0;
        for (const auto& b : a_batches) {
            D3D11_RECT scissor{ 0, 0, static_cast<LONG>(desc.Width), static_cast<LONG>(desc.Height) };
            if (b.clipped) {
                scissor.left = std::max(scissor.left, static_cast<LONG>(b.clip[0] * sx));
                scissor.top = std::max(scissor.top, static_cast<LONG>(b.clip[1] * sy));
                scissor.right = std::min(scissor.right, static_cast<LONG>(std::ceil(b.clip[2] * sx)));
                scissor.bottom = std::min(scissor.bottom, static_cast<LONG>(std::ceil(b.clip[3] * sy)));
            }
            context->RSSetScissorRects(1, &scissor);
            auto srv = static_cast<ID3D11ShaderResourceView*>(b.texture);
            context->PSSetShaderResources(0, 1, &srv);
            context->Draw(static_cast<UINT>(b.vertices.size()), first);
            first += static_cast<UINT>(b.vertices.size());
        }
        timer.End(context);  // (not begun: nothing)
        backup.Restore(context);
        return true;
    }
}
