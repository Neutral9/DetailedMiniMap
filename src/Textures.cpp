#include "Textures.h"

#include <d3d11.h>
#include <fstream>

namespace Textures
{
    namespace
    {
        constexpr std::uint32_t FourCC(const char (&a_c)[5])
        {
            return static_cast<std::uint32_t>(a_c[0]) | static_cast<std::uint32_t>(a_c[1]) << 8 | static_cast<std::uint32_t>(a_c[2]) << 16 | static_cast<std::uint32_t>(a_c[3]) << 24;
        }

        // the bytes of a 4 x 4 block; 0: not a block format
        int BlockBytes(DXGI_FORMAT a_format)
        {
            switch (a_format) {
            case DXGI_FORMAT_BC1_UNORM:
            case DXGI_FORMAT_BC4_UNORM:
                return 8;
            case DXGI_FORMAT_BC2_UNORM:
            case DXGI_FORMAT_BC3_UNORM:
            case DXGI_FORMAT_BC5_UNORM:
            case DXGI_FORMAT_BC7_UNORM:
                return 16;
            default:
                return 0;
            }
        }

        // the colours are used as the file has them: an sRGB format without its conversion
        DXGI_FORMAT Plain(std::uint32_t a_format)
        {
            switch (a_format) {
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                return DXGI_FORMAT_R8G8B8A8_UNORM;
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                return DXGI_FORMAT_B8G8R8A8_UNORM;
            case DXGI_FORMAT_BC1_UNORM_SRGB:
                return DXGI_FORMAT_BC1_UNORM;
            case DXGI_FORMAT_BC2_UNORM_SRGB:
                return DXGI_FORMAT_BC2_UNORM;
            case DXGI_FORMAT_BC3_UNORM_SRGB:
                return DXGI_FORMAT_BC3_UNORM;
            case DXGI_FORMAT_BC7_UNORM_SRGB:
                return DXGI_FORMAT_BC7_UNORM;
            default:
                return static_cast<DXGI_FORMAT>(a_format);
            }
        }
    }

    void* Load(const std::string& a_path)
    {
        const auto device = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
        const auto data = RE::BSGraphics::Renderer::GetRendererDataSingleton();
        const auto context = data ? reinterpret_cast<ID3D11DeviceContext*>(data->context) : nullptr;
        if (!device || !context) {
            return nullptr;
        }
        const auto fail = [&](std::string_view a_why) -> void* {
            logger::warn("textures: '{}': {}", a_path, a_why);
            return nullptr;
        };
        std::ifstream     in(a_path, std::ios::binary);
        std::vector<char> file((std::istreambuf_iterator<char>(in)), {});
        const auto        u32 = [&](std::size_t a_at) {
            std::uint32_t v = 0;
            if (a_at + 4 <= file.size()) {
                std::memcpy(&v, file.data() + a_at, 4);
            }
            return v;
        };
        if (file.size() < 128 || u32(0) != FourCC("DDS ")) {
            return fail("not a DDS file");
        }
        const auto  height = u32(12), width = u32(16), flags = u32(80), code = u32(84), bits = u32(88), red = u32(92);
        auto        mips = std::max(u32(28), 1u);
        std::size_t at = 128;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
        if (flags & 0x4) {
            if (code == FourCC("DX10")) {
                format = Plain(u32(128));
                at = 148;
            } else if (code == FourCC("DXT1")) {
                format = DXGI_FORMAT_BC1_UNORM;
            } else if (code == FourCC("DXT2") || code == FourCC("DXT3")) {
                format = DXGI_FORMAT_BC2_UNORM;
            } else if (code == FourCC("DXT4") || code == FourCC("DXT5")) {
                format = DXGI_FORMAT_BC3_UNORM;
            }
        } else if ((flags & 0x40) && bits == 32) {
            format = red == 0x00FF0000 ? ((flags & 0x1) ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_B8G8R8X8_UNORM) : DXGI_FORMAT_R8G8B8A8_UNORM;
        }
        const int  block = BlockBytes(format);
        const bool plain = format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8X8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM;
        if ((!block && !plain) || width == 0 || height == 0 || width > 16384 || height > 16384 || mips > 15) {
            return fail("a format we do not read (BGRA, RGBA, BC1 - BC7)");
        }
        std::vector<D3D11_SUBRESOURCE_DATA> levels;
        for (std::uint32_t m = 0; m < mips; ++m) {
            const std::size_t w = std::max(width >> m, 1u), h = std::max(height >> m, 1u);
            const std::size_t pitch = block ? (w + 3) / 4 * static_cast<std::size_t>(block) : w * 4, size = pitch * (block ? (h + 3) / 4 : h);
            if (at + size > file.size()) {
                break;
            }
            levels.push_back({ file.data() + at, static_cast<UINT>(pitch), 0 });
            at += size;
        }
        if (levels.empty()) {
            return fail("cut short");
        }
        mips = static_cast<std::uint32_t>(levels.size());
        // shown far smaller than it is, a picture with no smaller copies of itself flickers: they are made here
        const bool           make = mips == 1 && plain && format != DXGI_FORMAT_B8G8R8X8_UNORM && std::max(width, height) > 1;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = width;
        d.Height = height;
        d.MipLevels = make ? 0 : mips;
        d.ArraySize = 1;
        d.Format = format;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (make ? D3D11_BIND_RENDER_TARGET : 0u);
        d.MiscFlags = make ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0u;
        ID3D11Texture2D*          texture = nullptr;
        ID3D11ShaderResourceView* view = nullptr;
        if (FAILED(device->CreateTexture2D(&d, make ? nullptr : levels.data(), &texture))) {
            return fail("the texture could not be made");
        }
        if (SUCCEEDED(device->CreateShaderResourceView(texture, nullptr, &view)) && make) {
            context->UpdateSubresource(texture, 0, nullptr, levels[0].pSysMem, levels[0].SysMemPitch, 0);
            context->GenerateMips(view);
        }
        texture->Release();
        return view;
    }
}
