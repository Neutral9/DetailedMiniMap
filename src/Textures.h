#pragma once

// The map's pictures from disk: DDS files (BGRA, RGBA, BC1 - BC7).
namespace Textures
{
    void* Load(const std::string& a_path);  // an ID3D11ShaderResourceView, nullptr: missing, or not a DDS we read (logged)
}
