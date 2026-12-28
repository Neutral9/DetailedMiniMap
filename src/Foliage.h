#pragma once

// Simple stand-ins for what is a mess of cards on a map: a crown or a bush as a faceted hull taken from its own leaves (a
// pine comes out a cone, an oak a ball, whatever mod they are from), grass as tufts strewn over the ground it grows on,
// the game's distant trees as a few triangles each. Plain geometry, nothing of the game: any thread.
namespace Foliage
{
    struct Mesh
    {
        std::vector<float>         verts;    // x, y, z
        std::vector<std::uint32_t> indices;  // 3 a triangle

        std::uint32_t Add(float a_x, float a_y, float a_z)
        {
            verts.insert(verts.end(), { a_x, a_y, a_z });
            return static_cast<std::uint32_t>(verts.size() / 3 - 1);
        }
        void Triangle(std::uint32_t a_a, std::uint32_t a_b, std::uint32_t a_c) { indices.insert(indices.end(), { a_a, a_b, a_c }); }
    };

    inline float Random(std::uint32_t a_x)  // 0..1, the same for the same number
    {
        a_x = (a_x ^ 61u) ^ (a_x >> 16);
        a_x *= 9u;
        a_x ^= a_x >> 4;
        a_x *= 0x27D4EB2Du;
        a_x ^= a_x >> 15;
        return static_cast<float>(a_x & 0xFFFFFF) / 16777215.0f;
    }

    // the leaves' hull: cut into slices along a_up, in each how far the leaves reach in every direction (most of them: a
    // stray twig does not count). False: nothing to make one of
    inline bool Hull(const std::vector<float>& a_verts, const std::vector<std::uint32_t>& a_indices, const float (&a_up)[3], int a_slices, Mesh& a_out)
    {
        constexpr int kSides = 7;
        if (a_indices.size() < 3 || a_slices < 1) {
            return false;
        }
        // up in the mesh's own space: its nearest axis when near enough (a tree leaning a little is the same tree)
        float up[3]{ a_up[0], a_up[1], a_up[2] };
        const float length = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
        if (!(length > 1.0e-6f)) {
            return false;
        }
        for (auto& u : up) {
            u /= length;
        }
        for (int i = 0; i < 3; ++i) {
            if (std::abs(up[i]) > 0.766f) {
                const float s = up[i] < 0.0f ? -1.0f : 1.0f;
                up[0] = up[1] = up[2] = 0.0f;
                up[i] = s;
                break;
            }
        }
        const float side[3]{ std::abs(up[2]) > 0.7f ? 1.0f : 0.0f, 0.0f, std::abs(up[2]) > 0.7f ? 0.0f : 1.0f };
        float       e1[3]{ side[1] * up[2] - side[2] * up[1], side[2] * up[0] - side[0] * up[2], side[0] * up[1] - side[1] * up[0] };
        const float l1 = std::sqrt(e1[0] * e1[0] + e1[1] * e1[1] + e1[2] * e1[2]);
        for (auto& e : e1) {
            e /= l1;
        }
        const float e2[3]{ up[1] * e1[2] - up[2] * e1[1], up[2] * e1[0] - up[0] * e1[2], up[0] * e1[1] - up[1] * e1[0] };

        struct Sample
        {
            float u, v, h;
        };
        std::vector<Sample> samples;
        const std::size_t   triangles = a_indices.size() / 3, step = std::max<std::size_t>(1, triangles / 6000);
        samples.reserve(triangles / step * 4 + 4);
        float lo = FLT_MAX, hi = -FLT_MAX;
        for (std::size_t t = 0; t < triangles; t += step) {
            Sample middle{};
            for (int k = 0; k < 3; ++k) {
                const auto   i = static_cast<std::size_t>(a_indices[t * 3 + k]) * 3;
                const float* p = &a_verts[i];
                const Sample s{ p[0] * e1[0] + p[1] * e1[1] + p[2] * e1[2], p[0] * e2[0] + p[1] * e2[1] + p[2] * e2[2], p[0] * up[0] + p[1] * up[1] + p[2] * up[2] };
                samples.push_back(s);
                middle.u += s.u / 3.0f;
                middle.v += s.v / 3.0f;
                middle.h += s.h / 3.0f;
                lo = std::min(lo, s.h);
                hi = std::max(hi, s.h);
            }
            samples.push_back(middle);
        }
        if (!(hi - lo > 1.0f)) {
            return false;
        }

        struct Slice
        {
            float u = 0.0f, v = 0.0f, h = 0.0f, r[kSides]{};
            bool  any = false;
        };
        std::vector<Slice>              slices(static_cast<std::size_t>(a_slices));
        std::vector<std::vector<Sample>> in(slices.size());
        for (const auto& s : samples) {
            in[static_cast<std::size_t>(std::clamp(static_cast<int>((s.h - lo) / (hi - lo) * static_cast<float>(a_slices)), 0, a_slices - 1))].push_back(s);
        }
        std::vector<float> reach[kSides];
        for (std::size_t i = 0; i < slices.size(); ++i) {
            auto& slice = slices[i];
            slice.h = lo + (hi - lo) * (static_cast<float>(i) + 0.5f) / static_cast<float>(a_slices);
            if (in[i].size() < 4) {
                continue;
            }
            for (const auto& s : in[i]) {
                slice.u += s.u / static_cast<float>(in[i].size());
                slice.v += s.v / static_cast<float>(in[i].size());
            }
            for (auto& r : reach) {
                r.clear();
            }
            for (const auto& s : in[i]) {
                const float a = std::atan2(s.v - slice.v, s.u - slice.u) / 6.2831853f + 1.0f;
                reach[static_cast<int>(a * kSides + 0.5f) % kSides].push_back(std::hypot(s.u - slice.u, s.v - slice.v));
            }
            float raw[kSides]{}, sum = 0.0f;
            int   filled = 0;
            for (int k = 0; k < kSides; ++k) {
                if (auto& r = reach[k]; !r.empty()) {
                    const auto at = r.begin() + static_cast<std::ptrdiff_t>((r.size() - 1) * 4 / 5);
                    std::nth_element(r.begin(), at, r.end());
                    raw[k] = *at;
                    sum += raw[k];
                    ++filled;
                }
            }
            const float mean = sum / static_cast<float>(filled);
            if (!(mean > 0.01f)) {
                continue;
            }
            for (int k = 0; k < kSides; ++k) {
                slice.r[k] = std::max(raw[k] * 0.5f + (raw[(k + 1) % kSides] + raw[(k + kSides - 1) % kSides]) * 0.25f, mean * 0.6f);
            }
            slice.any = true;
        }
        std::erase_if(slices, [](const Slice& a_s) { return !a_s.any; });  // a gap between: the neighbours joined over it
        if (slices.empty()) {
            return false;
        }

        const auto put = [&](float a_u, float a_v, float a_h) {
            return a_out.Add(a_u * e1[0] + a_v * e2[0] + a_h * up[0], a_u * e1[1] + a_v * e2[1] + a_h * up[1], a_u * e1[2] + a_v * e2[2] + a_h * up[2]);
        };
        const float half = (hi - lo) / static_cast<float>(a_slices) * 0.5f;
        const auto  bottom = put(slices.front().u, slices.front().v, slices.front().h - half);
        std::uint32_t last = 0;
        for (std::size_t i = 0; i < slices.size(); ++i) {
            const auto&   s = slices[i];
            std::uint32_t first = 0;
            for (int k = 0; k < kSides; ++k) {

                const float a = 6.2831853f * static_cast<float>(k) / kSides;
                const auto  v = put(s.u + std::cos(a) * s.r[k], s.v + std::sin(a) * s.r[k], s.h);
                first = k == 0 ? v : first;
            }
            for (int k = 0; k < kSides; ++k) {
                const auto a = first + static_cast<std::uint32_t>(k), b = first + static_cast<std::uint32_t>((k + 1) % kSides);
                if (i == 0) {
                    a_out.Triangle(bottom, b, a);
                } else {
                    const auto c = last + static_cast<std::uint32_t>(k), d = last + static_cast<std::uint32_t>((k + 1) % kSides);
                    if ((k + i) % 2) {
                        a_out.Triangle(c, d, a);
                        a_out.Triangle(d, b, a);
                    } else {
                        a_out.Triangle(c, d, b);
                        a_out.Triangle(c, b, a);
                    }
                }
            }
            last = first;
        }
        const auto top = put(slices.back().u, slices.back().v, slices.back().h + half);
        for (int k = 0; k < kSides; ++k) {
            a_out.Triangle(last + static_cast<std::uint32_t>(k), last + static_cast<std::uint32_t>((k + 1) % kSides), top);
        }
        return true;
    }

    // a tree far off, a few triangles: a_wide across, a_tall high, standing at the point. A tall slim one a fir (two cones), any
    // other a ball on nothing
    inline void DistantTree(Mesh& a_out, float a_x, float a_y, float a_z, float a_wide, float a_tall)
    {
        constexpr int kSides = 5;
        const float   turn = Random(static_cast<std::uint32_t>(static_cast<std::int32_t>(a_x)) * 31u + static_cast<std::uint32_t>(static_cast<std::int32_t>(a_y))) * 6.2831853f;
        const auto    ring = [&](float a_r, float a_h) {
            std::uint32_t first = 0;
            for (int k = 0; k < kSides; ++k) {
                const float a = turn + 6.2831853f * static_cast<float>(k) / kSides;
                const auto  v = a_out.Add(a_x + std::cos(a) * a_r, a_y + std::sin(a) * a_r, a_z + a_h);
                first = k == 0 ? v : first;
            }
            return first;
        };
        const auto fan = [&](std::uint32_t a_ring, std::uint32_t a_tip) {
            for (std::uint32_t k = 0; k < kSides; ++k) {
                a_out.Triangle(a_ring + k, a_ring + (k + 1) % kSides, a_tip);
            }
        };
        const float r = a_wide * 0.5f;
        if (a_tall > a_wide * 1.6f) {
            fan(ring(r * 0.85f, a_tall * 0.12f), a_out.Add(a_x, a_y, a_z + a_tall * 0.72f));
            fan(ring(r * 0.58f, a_tall * 0.45f), a_out.Add(a_x, a_y, a_z + a_tall));
        } else {
            const auto middle = ring(r * 0.8f, a_tall * 0.55f);
            fan(middle, a_out.Add(a_x, a_y, a_z + a_tall * 0.95f));
            fan(middle, a_out.Add(a_x, a_y, a_z + a_tall * 0.18f));
        }
    }

    // where grass grows in an exterior cell: its four quarters' ground, 17 x 17 points each, 128 units apart (quarters: 0 south
    // west, 1 south east, 2 north west, 3 north east; the points west to east, then north)
    struct Ground
    {
        std::array<std::array<std::uint8_t, 289>, 4> grows{};
        float                                        water = -FLT_MAX;  // the cell's water level: none under it
        bool                                         any = false;
    };

    // grass over a landscape block (its triangles in the world - whatever part of a cell it covers, however it is cut up).
    // Two sets of it in one mesh: tufts for a near view, and from a_out.indices[the number returned] on big clumps for a far
    // one, where a tuft would be less than a pixel
    inline std::size_t Tufts(const std::vector<float>& a_verts, const std::vector<std::uint32_t>& a_indices, const Ground& a_ground, Mesh& a_out)
    {
        constexpr float kStep = 128.0f, kNone = FLT_MAX;
        constexpr int   kPoints = 33;  // a cell's points a side
        if (!a_ground.any || a_indices.size() < 3) {
            return 0;
        }
        // the cell: the one its used vertices lie round (a buffer may hold others)
        double mx = 0.0, my = 0.0;
        for (const auto v : a_indices) {
            mx += a_verts[static_cast<std::size_t>(v) * 3];
            my += a_verts[static_cast<std::size_t>(v) * 3 + 1];
        }
        const float x0 = std::floor(static_cast<float>(mx / static_cast<double>(a_indices.size())) / 4096.0f) * 4096.0f;
        const float y0 = std::floor(static_cast<float>(my / static_cast<double>(a_indices.size())) / 4096.0f) * 4096.0f;
        // the ground's height at the cell's points, off its triangles
        std::vector<float> z(static_cast<std::size_t>(kPoints * kPoints), kNone);
        for (std::size_t t = 0; t + 2 < a_indices.size(); t += 3) {
            const float *a = &a_verts[static_cast<std::size_t>(a_indices[t]) * 3], *b = &a_verts[static_cast<std::size_t>(a_indices[t + 1]) * 3], *c = &a_verts[static_cast<std::size_t>(a_indices[t + 2]) * 3];
            const float  area = (b[0] - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (b[1] - a[1]);
            if (!(std::abs(area) > 1.0f)) {
                continue;  // on edge
            }
            const auto from = [&](float a_v, float a_o) { return std::clamp(static_cast<int>(std::ceil((a_v - a_o) / kStep - 0.02f)), 0, kPoints); };
            const auto to = [&](float a_v, float a_o) { return std::clamp(static_cast<int>(std::floor((a_v - a_o) / kStep + 0.02f)), -1, kPoints - 1); };
            const int  gx0 = from(std::min({ a[0], b[0], c[0] }), x0), gx1 = to(std::max({ a[0], b[0], c[0] }), x0);
            const int  gy0 = from(std::min({ a[1], b[1], c[1] }), y0), gy1 = to(std::max({ a[1], b[1], c[1] }), y0);
            for (int gy = gy0; gy <= gy1; ++gy) {
                for (int gx = gx0; gx <= gx1; ++gx) {
                    const float px = x0 + static_cast<float>(gx) * kStep, py = y0 + static_cast<float>(gy) * kStep;
                    const float wb = ((px - a[0]) * (c[1] - a[1]) - (c[0] - a[0]) * (py - a[1])) / area;
                    const float wc = ((b[0] - a[0]) * (py - a[1]) - (px - a[0]) * (b[1] - a[1])) / area;
                    if (wb >= -0.05f && wc >= -0.05f && wb + wc <= 1.05f) {
                        z[static_cast<std::size_t>(gy * kPoints + gx)] = a[2] + (b[2] - a[2]) * wb + (c[2] - a[2]) * wc;
                    }
                }
            }
        }
        // the ground under a point of a square, if grass grows on it
        const auto spot = [&](int a_gx, int a_gy, float a_fx, float a_fy, float& a_z) {
            const auto  at = static_cast<std::size_t>(a_gy * kPoints + a_gx);
            const float a = z[at], b = z[at + 1], c = z[at + kPoints], d = z[at + kPoints + 1];
            const float low = std::min({ a, b, c, d }), high = std::max({ a, b, c, d });
            if (high == kNone || high - low > 120.0f) {
                return false;  // another block's, or a cliff
            }
            const auto& grows = a_ground.grows[static_cast<std::size_t>((a_gy >= 16 ? 2 : 0) + (a_gx >= 16 ? 1 : 0))];
            const auto  in = static_cast<std::size_t>((a_gy % 16) * 17 + a_gx % 16);
            if (!grows[in] && !grows[in + 18]) {
                return false;
            }
            a_z = (a * (1.0f - a_fx) + b * a_fx) * (1.0f - a_fy) + (c * (1.0f - a_fx) + d * a_fx) * a_fy;
            return a_z >= a_ground.water;
        };
        const auto tuft = [&](std::uint32_t a_seed, int a_gx, int a_gy, float a_wide, float a_tall) {
            const float fx = Random(a_seed), fy = Random(a_seed + 1u), big = 0.75f + Random(a_seed + 2u) * 0.6f, turn = Random(a_seed + 3u) * 6.2831853f;
            float       ground = 0.0f;
            if (!spot(a_gx, a_gy, fx, fy, ground)) {
                return;
            }
            const float   x = x0 + (static_cast<float>(a_gx) + fx) * kStep, y = y0 + (static_cast<float>(a_gy) + fy) * kStep;
            std::uint32_t foot[3];
            for (int k = 0; k < 3; ++k) {
                const float t = turn + 2.0943951f * static_cast<float>(k);
                foot[k] = a_out.Add(x + std::cos(t) * a_wide * big, y + std::sin(t) * a_wide * big, ground - a_wide * 0.25f);
            }
            const auto tip = a_out.Add(x + a_wide * 0.3f * std::cos(turn), y + a_wide * 0.3f * std::sin(turn), ground + a_tall * big);
            for (int k = 0; k < 3; ++k) {
                a_out.Triangle(foot[k], foot[(k + 1) % 3], tip);
            }
        };
        const auto seed = static_cast<std::uint32_t>(static_cast<std::int32_t>(x0) / 128) * 7919u + static_cast<std::uint32_t>(static_cast<std::int32_t>(y0) / 128) * 104729u;
        for (int gy = 0; gy < 32; ++gy) {
            for (int gx = gy % 2; gx < 32; gx += 2) {
                tuft(seed + static_cast<std::uint32_t>(gy * 131 + gx) * 977u, gx, gy, 44.0f, 74.0f);
            }
        }
        const std::size_t tufts = a_out.indices.size();
        for (int gy = 0; gy < 32; gy += 4) {
            for (int gx = 0; gx < 32; gx += 4) {
                const auto n = seed + static_cast<std::uint32_t>(gy * 131 + gx) * 1013u;
                tuft(n, gx + static_cast<int>(Random(n + 7u) * 3.99f), gy + static_cast<int>(Random(n + 9u) * 3.99f), 135.0f, 190.0f);
            }
        }
        return tufts;
    }
}
