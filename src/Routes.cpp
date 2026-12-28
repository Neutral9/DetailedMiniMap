#include "Routes.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <functional>
#include <queue>
#include <unordered_set>

#include <Windows.h>

namespace Routes
{
    float Distance(const P3& a_a, const P3& a_b)
    {
        const float x = a_a.x - a_b.x, y = a_a.y - a_b.y, z = a_a.z - a_b.z;
        return std::sqrt(x * x + y * y + z * z);
    }

    // ---- unpacking (RFC 1951): a compressed record's fields
    namespace
    {
        struct Bits
        {
            const std::uint8_t* at;
            const std::uint8_t* end;
            std::uint64_t       hold = 0;
            int                 held = 0;
            int                 past = 0;  // bytes taken from past the end

            void Need(int a_n)
            {
                while (held < a_n) {
                    std::uint64_t b = 0;
                    if (at < end) {
                        b = *at++;
                    } else {
                        ++past;
                    }
                    hold |= b << held;
                    held += 8;
                }
            }
            std::uint32_t Take(int a_n)
            {
                Need(a_n);
                const auto v = static_cast<std::uint32_t>(hold & ((1ull << a_n) - 1));
                hold >>= a_n;
                held -= a_n;
                return v;
            }
        };

        struct Codes
        {
            static constexpr int kFast = 10;
            std::uint16_t        fast[1 << kFast];  // length << 12 | symbol (symbols under 4096); 0: longer
            std::uint16_t        count[16], symbol[320];

            bool Make(const std::uint8_t* a_lengths, int a_n)
            {
                std::fill(std::begin(count), std::end(count), std::uint16_t{});
                std::fill(std::begin(fast), std::end(fast), std::uint16_t{});
                for (int i = 0; i < a_n; ++i) {
                    ++count[a_lengths[i]];
                }
                count[0] = 0;
                int left = 1;
                for (int l = 1; l < 16; ++l) {
                    left = left * 2 - count[l];
                    if (left < 0) {
                        return false;
                    }
                }
                std::uint16_t offset[16]{};
                int           code[16]{};
                for (int l = 1; l < 15; ++l) {
                    offset[l + 1] = static_cast<std::uint16_t>(offset[l] + count[l]);
                }
                for (int l = 1, c = 0; l < 16; ++l) {
                    c = (c + count[l - 1]) << 1;
                    code[l] = c;
                }
                for (int i = 0; i < a_n; ++i) {
                    const int l = a_lengths[i];
                    if (l == 0) {
                        continue;
                    }
                    symbol[offset[l]++] = static_cast<std::uint16_t>(i);
                    const int c = code[l]++;
                    if (l <= kFast) {
                        int r = 0;
                        for (int k = 0; k < l; ++k) {
                            r |= ((c >> k) & 1) << (l - 1 - k);
                        }
                        for (; r < (1 << kFast); r += 1 << l) {
                            fast[r] = static_cast<std::uint16_t>(l << 12 | i);
                        }
                    }
                }
                return true;
            }

            int Next(Bits& a_b) const
            {
                a_b.Need(15);
                if (const auto f = fast[a_b.hold & ((1 << kFast) - 1)]) {
                    a_b.hold >>= f >> 12;
                    a_b.held -= f >> 12;
                    return f & 0xFFF;
                }
                int code = 0, first = 0, index = 0;
                for (int l = 1; l < 16; ++l) {
                    code |= static_cast<int>(a_b.hold & 1);
                    a_b.hold >>= 1;
                    --a_b.held;
                    if (code - count[l] < first) {
                        return symbol[index + (code - first)];
                    }
                    index += count[l];
                    first = (first + count[l]) << 1;
                    code <<= 1;
                }
                return -1;
            }
        };
    }

    bool Inflate(const std::uint8_t* a_in, std::size_t a_size, std::vector<std::uint8_t>& a_out, std::size_t a_length)
    {
        static constexpr std::uint16_t kLen[] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
        static constexpr std::uint8_t  kLenBits[] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
        static constexpr std::uint16_t kDist[] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
        static constexpr std::uint8_t  kDistBits[] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };
        a_out.clear();
        if (a_size < 6 || a_length > (64u << 20)) {
            return false;
        }
        a_out.resize(a_length);
        std::size_t n = 0;
        Bits        b{ a_in + 2, a_in + a_size };
        for (bool last = false; !last;) {
            last = b.Take(1) != 0;
            const auto type = b.Take(2);
            if (type == 0) {
                b.Take(b.held & 7);
                const auto len = b.Take(16);
                b.Take(16);
                for (std::uint32_t i = 0; i < len; ++i) {
                    if (n >= a_length || b.past > 8) {
                        return false;
                    }
                    a_out[n++] = static_cast<std::uint8_t>(b.Take(8));
                }
                continue;
            }
            if (type == 3) {
                return false;
            }
            Codes        lit, dist;
            std::uint8_t lengths[320]{};
            if (type == 1) {
                std::fill(lengths, lengths + 144, std::uint8_t{ 8 });
                std::fill(lengths + 144, lengths + 256, std::uint8_t{ 9 });
                std::fill(lengths + 256, lengths + 280, std::uint8_t{ 7 });
                std::fill(lengths + 280, lengths + 288, std::uint8_t{ 8 });
                std::fill(lengths + 288, lengths + 318, std::uint8_t{ 5 });
                lit.Make(lengths, 288);
                dist.Make(lengths + 288, 30);
            } else {
                static constexpr std::uint8_t kOrder[] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
                const int                     nl = static_cast<int>(b.Take(5)) + 257, nd = static_cast<int>(b.Take(5)) + 1, nc = static_cast<int>(b.Take(4)) + 4;
                if (nl > 286 || nd > 30) {
                    return false;
                }
                for (int i = 0; i < nc; ++i) {
                    lengths[kOrder[i]] = static_cast<std::uint8_t>(b.Take(3));
                }
                if (!lit.Make(lengths, 19)) {
                    return false;
                }
                std::fill(std::begin(lengths), std::end(lengths), std::uint8_t{});
                for (int i = 0; i < nl + nd;) {
                    const int s = lit.Next(b);
                    if (s < 0 || b.past > 8) {
                        return false;
                    }
                    if (s < 16) {
                        lengths[i++] = static_cast<std::uint8_t>(s);
                        continue;
                    }
                    if (s == 16 && i == 0) {
                        return false;
                    }
                    const std::uint8_t what = s == 16 ? lengths[i - 1] : std::uint8_t{};
                    int                times = s == 16 ? 3 + static_cast<int>(b.Take(2)) : s == 17 ? 3 + static_cast<int>(b.Take(3)) : 11 + static_cast<int>(b.Take(7));
                    if (i + times > nl + nd) {
                        return false;
                    }
                    while (times-- > 0) {
                        lengths[i++] = what;
                    }
                }
                if (!lit.Make(lengths, nl) || !dist.Make(lengths + nl, nd)) {
                    return false;
                }
            }
            for (;;) {
                const int s = lit.Next(b);
                if (s < 0 || b.past > 8) {
                    return false;
                }
                if (s < 256) {
                    if (n >= a_length) {
                        return false;
                    }
                    a_out[n++] = static_cast<std::uint8_t>(s);
                    continue;
                }
                if (s == 256) {
                    break;
                }
                if (s > 285) {
                    return false;
                }
                const std::size_t len = kLen[s - 257] + b.Take(kLenBits[s - 257]);
                const int         ds = dist.Next(b);
                if (ds < 0 || ds > 29) {
                    return false;
                }
                const std::size_t back = kDist[ds] + b.Take(kDistBits[ds]);
                if (back > n || n + len > a_length) {
                    return false;
                }
                for (std::size_t i = 0; i < len; ++i, ++n) {
                    a_out[n] = a_out[n - back];
                }
            }
        }
        return n == a_length;
    }

    namespace
    {
        constexpr std::uint8_t  kRoad = 1, kWater = 2;
        constexpr float         kGrid = 512.0f;
        constexpr std::uint32_t kNone = 0xFFFFFFFF;

        std::int64_t Key(std::int32_t a_x, std::int32_t a_y) { return (static_cast<std::int64_t>(a_x) << 32) ^ static_cast<std::uint32_t>(a_y); }
        std::int32_t Square(float a_v, float a_size) { return static_cast<std::int32_t>(std::floor(a_v / a_size)); }

        // what a stretch costs to walk: along a road as long as it is, off it more, swimming more still, up and down hill more
        float Cost(const P3& a_a, const P3& a_b, std::uint8_t a_kind)
        {
            const float by = (a_kind & kRoad) ? 1.0f : (a_kind & kWater) ? 3.5f : 2.0f;
            return Distance(a_a, a_b) * by + std::abs(a_a.z - a_b.z) * 1.5f;
        }

        template <class T>
        T At(const std::uint8_t* a_p)
        {
            T v;
            std::memcpy(&v, a_p, sizeof(T));
            return v;
        }

        // one navmesh as its record has it
        struct Raw
        {
            struct Tri
            {
                std::uint16_t v[3], n[3], flags;
            };
            struct Link
            {
                std::uint32_t type, mesh;
                std::uint16_t tri;
            };
            std::uint32_t                                        id = 0, space = 0;
            bool                                                 inside = false;
            std::vector<P3>                                      verts;
            std::vector<Tri>                                     tris;
            std::vector<Link>                                    links;
            std::vector<std::pair<std::uint32_t, std::uint16_t>> doors;  // a door and a triangle at it
        };

        struct File
        {
            std::uint32_t              prefix = 0;
            bool                       light = false;
            std::vector<std::uint64_t> masters;  // prefix, light in the top half; kNone: not loaded
            HANDLE                     file = INVALID_HANDLE_VALUE, mapping = nullptr;
            const std::uint8_t*        data = nullptr;
            std::size_t                size = 0;

            File() = default;
            File(const File&) = delete;
            ~File()
            {
                if (data) {
                    UnmapViewOfFile(data);
                }
                if (mapping) {
                    CloseHandle(mapping);
                }
                if (file != INVALID_HANDLE_VALUE) {
                    CloseHandle(file);
                }
            }

            bool Open(const std::string& a_path)
            {
                file = CreateFileA(a_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                LARGE_INTEGER length{};
                if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &length) || length.QuadPart < 48) {
                    return false;
                }
                size = static_cast<std::size_t>(length.QuadPart);
                mapping = CreateFileMappingA(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
                data = mapping ? static_cast<const std::uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0)) : nullptr;
                return data && std::memcmp(data, "TES4", 4) == 0;
            }

            // an id as the file writes it, as the game has it
            std::uint32_t Id(std::uint32_t a_raw) const
            {
                const auto own = [&](std::uint32_t a_prefix, bool a_light) { return a_prefix | (a_raw & (a_light ? 0xFFFu : 0xFFFFFFu)); };
                const auto i = a_raw >> 24;
                if (a_raw == 0) {
                    return 0;
                }
                if (i >= masters.size()) {
                    return own(prefix, light);
                }
                return masters[i] == kNone ? 0 : own(static_cast<std::uint32_t>(masters[i]), (masters[i] >> 32) != 0);
            }
        };

        struct Place  // a record in a file
        {
            std::uint32_t file = 0;
            std::size_t   at = 0;  // its header
        };

        // a record's fields: a_take(type, data, size) for each
        template <class Take>
        bool Fields(const File& a_f, std::size_t a_at, std::vector<std::uint8_t>& a_hold, Take&& a_take)
        {
            const auto          size = At<std::uint32_t>(a_f.data + a_at + 4), flags = At<std::uint32_t>(a_f.data + a_at + 8);
            const std::uint8_t* p = a_f.data + a_at + 24;
            std::size_t         n = size;
            if (a_at + 24 + n > a_f.size) {
                return false;
            }
            if (flags & 0x40000) {
                if (n < 10 || !Inflate(p + 4, n - 4, a_hold, At<std::uint32_t>(p))) {
                    return false;
                }
                p = a_hold.data();
                n = a_hold.size();
            }
            std::size_t big = 0;
            for (std::size_t i = 0; i + 6 <= n;) {
                std::size_t len = At<std::uint16_t>(p + i + 4);
                if (std::memcmp(p + i, "XXXX", 4) == 0 && len == 4 && i + 10 <= n) {
                    big = At<std::uint32_t>(p + i + 6);
                    i += 10;
                    continue;
                }
                if (big) {
                    len = big;
                    big = 0;
                }
                if (len > n - i - 6) {
                    return false;
                }
                a_take(p + i, p + i + 6, len);
                i += 6 + len;
            }
            return true;
        }

        bool Parse(const File& a_f, std::size_t a_at, std::vector<std::uint8_t>& a_hold, Raw& a_out)
        {
            a_out = {};
            a_out.id = a_f.Id(At<std::uint32_t>(a_f.data + a_at + 12));
            bool       ok = false;
            const bool read = Fields(a_f, a_at, a_hold, [&](const std::uint8_t* a_type, const std::uint8_t* a_p, std::size_t a_n) {
                if (std::memcmp(a_type, "NVNM", 4) != 0 || a_n < 28) {
                    return;
                }
                const auto end = a_p + a_n;
                const auto world = a_f.Id(At<std::uint32_t>(a_p + 8));
                a_out.inside = world == 0;
                a_out.space = world ? world : a_f.Id(At<std::uint32_t>(a_p + 12));
                a_p += 16;
                const auto count = [&](std::size_t a_each) -> std::size_t {
                    if (end - a_p < 4) {
                        return SIZE_MAX;
                    }
                    const std::size_t n = At<std::uint32_t>(a_p);
                    a_p += 4;
                    return n > 65535 || n * a_each > static_cast<std::size_t>(end - a_p) ? SIZE_MAX : n;
                };
                const auto verts = count(12);
                if (verts == SIZE_MAX) {
                    return;
                }
                a_out.verts.resize(verts);
                std::memcpy(a_out.verts.data(), a_p, verts * 12);
                a_p += verts * 12;
                const auto tris = count(16);
                if (tris == SIZE_MAX) {
                    return;
                }
                a_out.tris.resize(tris);
                for (std::size_t i = 0; i < tris; ++i, a_p += 16) {
                    std::memcpy(&a_out.tris[i], a_p, 14);
                }
                const auto links = count(10);
                if (links == SIZE_MAX) {
                    return;
                }
                a_out.links.reserve(links);
                for (std::size_t i = 0; i < links; ++i, a_p += 10) {
                    a_out.links.push_back({ At<std::uint32_t>(a_p), a_f.Id(At<std::uint32_t>(a_p + 4)), At<std::uint16_t>(a_p + 8) });
                }
                const auto doors = count(10);
                for (std::size_t i = 0; doors != SIZE_MAX && i < doors; ++i, a_p += 10) {
                    a_out.doors.emplace_back(a_f.Id(At<std::uint32_t>(a_p + 6)), At<std::uint16_t>(a_p));
                }
                ok = !a_out.tris.empty() && a_out.space != 0;
            });
            return read && ok;
        }

        bool Good(const Raw& a_m, const Raw::Tri& a_t) { return a_t.v[0] < a_m.verts.size() && a_t.v[1] < a_m.verts.size() && a_t.v[2] < a_m.verts.size(); }

        std::uint8_t KindOf(const Raw::Tri& a_t) { return static_cast<std::uint8_t>(((a_t.flags & 0x40) ? kRoad : 0) | ((a_t.flags & 0x200) ? kWater : 0)); }

        P3 Centre(const Raw& a_m, const Raw::Tri& a_t)
        {
            const auto &a = a_m.verts[a_t.v[0]], &b = a_m.verts[a_t.v[1]], &c = a_m.verts[a_t.v[2]];
            return { (a.x + b.x + c.x) / 3.0f, (a.y + b.y + c.y) / 3.0f, (a.z + b.z + c.z) / 3.0f };
        }

        // a way over a link: a join, or one the game can switch (open almost always); a ledge is no way to walk
        bool Walks(std::uint32_t a_type) { return a_type == 0 || a_type == 3; }

        Graph Build(const std::vector<Raw>& a_raws)
        {
            Graph g;
            struct Base
            {
                std::uint32_t triangle, count;
            };
            std::unordered_map<std::uint32_t, Base> bases;
            std::uint32_t                           tb = 0;
            for (const auto& m : a_raws) {
                bases[m.id] = { tb, static_cast<std::uint32_t>(m.tris.size()) };
                tb += static_cast<std::uint32_t>(m.tris.size());
            }
            g.tris.reserve(tb);
            std::unordered_map<std::uint32_t, std::vector<std::int32_t>> atDoor;
            for (const auto& m : a_raws) {
                const auto vbase = static_cast<std::uint32_t>(g.verts.size()), tbase = static_cast<std::uint32_t>(g.tris.size());
                g.verts.insert(g.verts.end(), m.verts.begin(), m.verts.end());
                for (const auto& t : m.tris) {
                    Graph::Tri tri{ { vbase, vbase, vbase }, { -1, -1, -1 }, { FLT_MAX, FLT_MAX, FLT_MAX }, KindOf(t) };  // (a broken one: never entered)
                    if (Good(m, t)) {
                        tri.c = Centre(m, t);
                        for (int k = 0; k < 3; ++k) {
                            tri.v[k] = vbase + t.v[k];
                            const auto across = t.n[k];
                            if (t.flags & (1 << k)) {
                                if (across < m.links.size() && Walks(m.links[across].type)) {
                                    if (const auto other = bases.find(m.links[across].mesh); other != bases.end() && m.links[across].tri < other->second.count) {
                                        tri.n[k] = static_cast<std::int32_t>(other->second.triangle + m.links[across].tri);
                                    }
                                }
                            } else if (across < m.tris.size()) {
                                tri.n[k] = static_cast<std::int32_t>(tbase + across);
                            }
                        }
                    }
                    g.tris.push_back(tri);
                }
                for (const auto& [door, triangle] : m.doors) {
                    if (door && triangle < m.tris.size()) {
                        atDoor[door].push_back(static_cast<std::int32_t>(tbase + triangle));
                    }
                }
            }
            // every edge both ways, though it be listed on one side only
            for (std::int32_t a = 0; a < static_cast<std::int32_t>(g.tris.size()); ++a) {
                for (const auto b : g.tris[static_cast<std::size_t>(a)].n) {
                    if (b >= 0 && std::ranges::find(g.tris[static_cast<std::size_t>(b)].n, a) == std::end(g.tris[static_cast<std::size_t>(b)].n)) {
                        g.jumps[b].push_back(a);
                    }
                }
            }
            // the doors: every triangle at one joined to every other at it
            for (const auto& [door, list] : atDoor) {
                for (const auto a : list) {
                    for (const auto b : list) {
                        if (a != b) {
                            g.jumps[a].push_back(b);
                        }
                    }
                }
            }
            for (std::uint32_t i = 0; i < g.tris.size(); ++i) {
                if (const auto& c = g.tris[i].c; c.x != FLT_MAX) {
                    g.grid[Key(Square(c.x, kGrid), Square(c.y, kGrid))].push_back(i);
                }
            }
            return g;
        }

        float Area2(const P3& a, const P3& b, const P3& c)  // twice the signed area (x, y)
        {
            return (c.x - a.x) * (b.y - a.y) - (b.x - a.x) * (c.y - a.y);
        }

        // how far a point is from a floor height: under it a floor is what the point stands on (a little leeway for the navmesh
        // lying over or under the ground), over it a floor is another storey - counted three times as far
        float Storey(float a_floor, float a_z)
        {
            const float up = a_floor - a_z;
            return up > 48.0f ? up * 3.0f : std::abs(up);
        }

        // how far a point is from a triangle: across (x, y), and in height over or under the nearest place on it
        float Off(const P3& a, const P3& b, const P3& c, const P3& a_p)
        {
            const float d0 = Area2(a, b, a_p), d1 = Area2(b, c, a_p), d2 = Area2(c, a, a_p);
            if ((d0 >= 0 && d1 >= 0 && d2 >= 0) || (d0 <= 0 && d1 <= 0 && d2 <= 0)) {
                const float d = Area2(a, b, c);
                const float z = std::abs(d) < 1e-3f ? a.z : (a.z * d1 + b.z * d2 + c.z * d0) / d;
                return Storey(z, a_p.z);
            }
            float       best = FLT_MAX;
            const P3*   v[4]{ &a, &b, &c, &a };
            for (int k = 0; k < 3; ++k) {
                const float dx = v[k + 1]->x - v[k]->x, dy = v[k + 1]->y - v[k]->y, len = dx * dx + dy * dy;
                const float t = len > 0.0f ? std::clamp(((a_p.x - v[k]->x) * dx + (a_p.y - v[k]->y) * dy) / len, 0.0f, 1.0f) : 0.0f;
                const float x = v[k]->x + dx * t - a_p.x, y = v[k]->y + dy * t - a_p.y;
                best = std::min(best, std::sqrt(x * x + y * y) + Storey(v[k]->z + (v[k + 1]->z - v[k]->z) * t, a_p.z) * 2.0f);
            }
            return best;
        }

        float Off(const Graph& a_g, std::int32_t a_t, const P3& a_p)
        {
            const auto& t = a_g.tris[static_cast<std::size_t>(a_t)];
            return Off(a_g.verts[t.v[0]], a_g.verts[t.v[1]], a_g.verts[t.v[2]], a_p);
        }

        std::int32_t Nearest(const Graph& a_g, const P3& a_p, float a_reach)
        {
            const auto   gx = Square(a_p.x, kGrid), gy = Square(a_p.y, kGrid);
            const int    ring = static_cast<int>(std::ceil(a_reach / kGrid)) + 1;
            std::int32_t best = -1;
            float        off = a_reach;
            const auto   look = [&](const std::vector<std::uint32_t>& a_list) {
                for (const auto i : a_list) {
                    if (const float d = Off(a_g, static_cast<std::int32_t>(i), a_p); d < off) {
                        off = d;
                        best = static_cast<std::int32_t>(i);
                    }
                }
            };
            if (ring > 40) {
                for (const auto& [key, list] : a_g.grid) {
                    look(list);
                }
                return best;
            }
            for (int dx = -ring; dx <= ring; ++dx) {
                for (int dy = -ring; dy <= ring; ++dy) {
                    if (const auto it = a_g.grid.find(Key(gx + dx, gy + dy)); it != a_g.grid.end()) {
                        look(it->second);
                    }
                }
            }
            return best;
        }

        // A* over the triangles; the goal not reached: to the triangle that came nearest to it
        std::vector<std::int32_t> Search(const Graph& a_g, std::int32_t a_start, std::int32_t a_goal, const P3& a_to)
        {
            struct Node
            {
                float        cost = FLT_MAX;
                std::int32_t from = -1;
                bool         done = false;
            };
            std::vector<Node> nodes(a_g.tris.size());
            using Entry = std::pair<float, std::int32_t>;
            std::priority_queue<Entry, std::vector<Entry>, std::greater<>> open;
            const auto h = [&](std::int32_t a_t) { return Distance(a_g.tris[a_t].c, a_to); };
            nodes[a_start].cost = 0.0f;
            open.emplace(h(a_start), a_start);
            std::int32_t best = a_start;
            float        bestH = h(a_start);
            while (!open.empty()) {
                const auto t = open.top().second;
                open.pop();
                if (nodes[t].done) {
                    continue;
                }
                nodes[t].done = true;
                if (const float d = h(t); d < bestH) {
                    bestH = d;
                    best = t;
                }
                if (t == a_goal) {
                    best = t;
                    break;
                }
                const auto step = [&](std::int32_t a_next) {
                    if (a_next < 0 || nodes[a_next].done || a_g.tris[a_next].c.x == FLT_MAX) {
                        return;
                    }
                    const float c = nodes[t].cost + Cost(a_g.tris[t].c, a_g.tris[a_next].c, a_g.tris[a_next].kind);
                    if (c < nodes[a_next].cost) {
                        nodes[a_next].cost = c;
                        nodes[a_next].from = t;
                        open.emplace(c + h(a_next), a_next);
                    }
                };
                for (const auto next : a_g.tris[t].n) {
                    step(next);
                }
                if (const auto it = a_g.jumps.find(t); it != a_g.jumps.end()) {
                    for (const auto next : it->second) {
                        step(next);
                    }
                }
            }
            std::vector<std::int32_t> out;
            for (auto t = best; t >= 0; t = nodes[t].from) {
                out.push_back(t);
            }
            std::ranges::reverse(out);
            return out;
        }

        // the points of a way that say nothing left out: those within a_off of the line past them
        void Thin(std::vector<P3>& a_way, float a_off)
        {
            if (a_way.size() < 3) {
                return;
            }
            std::vector<char>                                keep(a_way.size(), 0);
            std::vector<std::pair<std::size_t, std::size_t>> todo{ { 0, a_way.size() - 1 } };
            keep.front() = keep.back() = 1;
            while (!todo.empty()) {
                const auto [a, b] = todo.back();
                todo.pop_back();
                const auto& p = a_way[a];
                const auto& q = a_way[b];
                const float dx = q.x - p.x, dy = q.y - p.y, dz = q.z - p.z, len = dx * dx + dy * dy + dz * dz;
                std::size_t at = a;
                float       far_ = a_off;
                for (std::size_t i = a + 1; i < b; ++i) {
                    const auto& r = a_way[i];
                    const float t = len > 0.0f ? std::clamp(((r.x - p.x) * dx + (r.y - p.y) * dy + (r.z - p.z) * dz) / len, 0.0f, 1.0f) : 0.0f;
                    if (const float d = Distance(r, { p.x + dx * t, p.y + dy * t, p.z + dz * t }); d > far_) {
                        far_ = d;
                        at = i;
                    }
                }
                if (at != a) {
                    keep[at] = 1;
                    todo.emplace_back(a, at);
                    todo.emplace_back(at, b);
                }
            }
            std::size_t n = 0;
            for (std::size_t i = 0; i < a_way.size(); ++i) {
                if (keep[i]) {
                    a_way[n++] = a_way[i];
                }
            }
            a_way.resize(n);
        }

        // the corridor pulled tight: the corners of the edges it passes (the funnel, "string pulling"), then laid on the ground:
        // a point at every edge it crosses, at its height
        std::vector<P3> Pull(const Graph& a_g, const std::int32_t* a_corridor, std::size_t a_count, const P3& a_from, const P3& a_to)
        {
            struct Portal
            {
                P3 left, right;
            };
            std::vector<Portal> portals{ { a_from, a_from } }, edges{ { a_from, a_from } };
            for (std::size_t i = 0; i + 1 < a_count; ++i) {
                // the edge they share: listed on this side, or (a link one way only) on the other
                const auto& t = a_g.tris[a_corridor[i]];
                const auto& u = a_g.tris[a_corridor[i + 1]];
                bool        found = false;
                for (const auto& [from, to] : { std::pair{ &t, a_corridor[i + 1] }, std::pair{ &u, a_corridor[i] } }) {
                    for (int k = 0; k < 3 && !found; ++k) {
                        if (from->n[k] == to) {
                            const auto& p = a_g.verts[from->v[k]];
                            const auto& q = a_g.verts[from->v[(k + 1) % 3]];
                            const auto  e = Area2(t.c, p, q) > 0.0f ? Portal{ p, q } : Portal{ q, p };
                            edges.push_back(e);
                            // a step off its corners: not along the very walls
                            const float len = Distance(e.left, e.right), in = len > 1.0f ? std::min(40.0f / len, 0.3f) : 0.0f;
                            const auto  mix = [](const P3& a, const P3& b, float s) { return P3{ a.x + (b.x - a.x) * s, a.y + (b.y - a.y) * s, a.z + (b.z - a.z) * s }; };
                            portals.push_back({ mix(e.left, e.right, in), mix(e.right, e.left, in) });
                            found = true;
                        }
                    }
                    if (found) {
                        break;
                    }
                }
            }
            portals.push_back({ a_to, a_to });
            edges.push_back({ a_to, a_to });
            const auto same = [](const P3& a, const P3& b) { return std::abs(a.x - b.x) < 0.01f && std::abs(a.y - b.y) < 0.01f; };
            std::vector<std::pair<P3, std::size_t>> out{ { a_from, 0 } };  // the corners, and at which edge
            P3          apex = a_from, left = a_from, right = a_from;
            std::size_t apexAt = 0, leftAt = 0, rightAt = 0;
            for (std::size_t i = 1, guard = 0; i < portals.size() && guard < portals.size() * 8 + 64; ++i, ++guard) {
                const auto& L = portals[i].left;
                const auto& R = portals[i].right;
                if (Area2(apex, right, R) <= 0.0f) {
                    if (same(apex, right) || Area2(apex, left, R) > 0.0f) {
                        right = R;
                        rightAt = i;
                    } else {
                        out.emplace_back(left, leftAt);
                        apex = left;
                        apexAt = leftAt;
                        right = left = apex;
                        rightAt = leftAt = apexAt;
                        i = apexAt;
                        continue;
                    }
                }
                if (Area2(apex, left, L) >= 0.0f) {
                    if (same(apex, left) || Area2(apex, right, L) < 0.0f) {
                        left = L;
                        leftAt = i;
                    } else {
                        out.emplace_back(right, rightAt);
                        apex = right;
                        apexAt = rightAt;
                        right = left = apex;
                        rightAt = leftAt = apexAt;
                        i = apexAt;
                        continue;
                    }
                }
            }
            if (!same(out.back().first, a_to)) {
                out.emplace_back(a_to, portals.size() - 1);
            }
            std::vector<P3> way{ a_from };
            for (std::size_t i = 1; i < out.size(); ++i) {
                const auto& [p, from] = out[i - 1];
                const auto& [q, to] = out[i];
                for (std::size_t k = from + 1; k < to; ++k) {
                    const auto& [a, b] = edges[k];
                    const float da = Area2(p, q, a), db = Area2(p, q, b);
                    if ((da > 0.0f) == (db > 0.0f) || std::abs(da - db) < 1e-3f) {
                        continue;
                    }
                    const float s = da / (da - db);
                    way.push_back({ a.x + (b.x - a.x) * s, a.y + (b.y - a.y) * s, a.z + (b.z - a.z) * s });
                }
                way.push_back(q);
            }
            Thin(way, 12.0f);
            return way;
        }

        bool Joined(const Graph& a_g, std::int32_t a_a, std::int32_t a_b)  // sharing an edge, listed on either side
        {
            const auto& a = a_g.tris[static_cast<std::size_t>(a_a)].n;
            const auto& b = a_g.tris[static_cast<std::size_t>(a_b)].n;
            return std::ranges::find(a, a_b) != std::end(a) || std::ranges::find(b, a_a) != std::end(b);
        }

        // ...a piece at a time: at a door (two triangles not sharing an edge) to the middle of the one before it and on from
        // the middle of the one after
        std::vector<P3> PullThroughDoors(const Graph& a_g, const std::vector<std::int32_t>& a_corridor, const P3& a_from, const P3& a_to)
        {
            std::vector<P3> out;
            P3              at = a_from;
            std::size_t     first = 0;
            for (std::size_t i = 0; i < a_corridor.size(); ++i) {
                const bool last = i + 1 == a_corridor.size();
                if (!last && Joined(a_g, a_corridor[i], a_corridor[i + 1])) {
                    continue;
                }
                const auto part = Pull(a_g, a_corridor.data() + first, i + 1 - first, at, last ? a_to : a_g.tris[a_corridor[i]].c);
                out.insert(out.end(), part.begin() + (out.empty() ? 0 : 1), part.end());
                if (!last) {
                    at = a_g.tris[a_corridor[i + 1]].c;
                    out.push_back(at);
                    first = i + 1;
                }
            }
            return out;
        }
    }

    std::vector<P3> Local(const Graph& a_g, const P3& a_from, const P3& a_to)
    {
        const auto start = Nearest(a_g, a_from, 1200.0f), goal = Nearest(a_g, a_to, 1200.0f);
        if (start < 0 || goal < 0) {
            return {};
        }
        const auto corridor = Search(a_g, start, goal, a_to);
        return corridor.back() == goal ? PullThroughDoors(a_g, corridor, a_from, a_to) : std::vector<P3>{};
    }

    // ---- the whole world, roughly
    struct World::Data
    {
        struct Mesh
        {
            std::uint32_t id = 0, space = 0;
            Place         place;
            float         lo[2]{ FLT_MAX, FLT_MAX }, hi[2]{ -FLT_MAX, -FLT_MAX };
            std::uint32_t triBase = 0, tris = 0;
            std::uint32_t part = 0;  // its first
            bool          inside = false;
        };
        struct Join  // out of one part (of a navmesh: what of it hangs together) into another
        {
            std::uint32_t from = 0, to = 0;  // parts
            P3            at, past;          // where it leaves, where it comes in
            std::uint8_t  kind = 0;
            bool          load = false;  // through a load door
        };
        struct Tele
        {
            std::uint32_t to = 0;
            P3            exit;  // where it lets out
        };

        std::vector<std::unique_ptr<File>>                          files;
        std::vector<Mesh>                                           meshes;
        std::unordered_map<std::uint32_t, std::uint32_t>            byId;
        std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> spaces;  // their navmeshes
        std::vector<std::uint16_t>                                  partOf;    // of every triangle, within its navmesh
        std::vector<std::uint32_t>                                  partMesh;  // whose a part is
        std::vector<Join>                                           joins;     // by where they come from
        std::vector<std::uint32_t>                                  first;     // a part's first join (and one more: the end)
        std::unordered_map<std::uint32_t, Tele>                     doors;

        bool Read(std::uint32_t a_mesh, std::vector<std::uint8_t>& a_hold, Raw& a_out) const
        {
            const auto& m = meshes[a_mesh];
            return Parse(*files[m.place.file], m.place.at, a_hold, a_out);
        }

        // one plugin gone through: its navmeshes and load doors
        void Scan(std::uint32_t a_file, std::unordered_map<std::uint32_t, Place>& a_navs, const std::atomic_bool& a_stop)
        {
            const auto& f = *files[a_file];
            const auto  n = f.size;
            struct Group
            {
                std::size_t end;
                int         type;
            };
            std::vector<Group>        groups{ { n, -1 } };
            std::vector<std::uint8_t> hold;
            std::size_t               at = 24 + At<std::uint32_t>(f.data + 4);
            while (at + 24 <= n && !a_stop) {
                const auto p = f.data + at;
                const auto size = At<std::uint32_t>(p + 4);
                while (groups.size() > 1 && at >= groups.back().end) {
                    groups.pop_back();
                }
                if (std::memcmp(p, "GRUP", 4) == 0) {
                    if (size < 24) {
                        return;
                    }
                    const auto type = At<std::int32_t>(p + 12);
                    if (type == 0 && std::memcmp(p + 8, "WRLD", 4) != 0 && std::memcmp(p + 8, "CELL", 4) != 0) {
                        at += size;
                        continue;
                    }
                    groups.push_back({ at + size, type });
                    at += 24;
                    continue;
                }
                const auto flags = At<std::uint32_t>(p + 8);
                if (std::memcmp(p, "NAVM", 4) == 0) {
                    const auto id = f.Id(At<std::uint32_t>(p + 12));
                    if (flags & 0x1020) {  // deleted, ignored
                        a_navs.erase(id);
                    } else {
                        a_navs[id] = { a_file, at };
                    }
                } else if (std::memcmp(p, "REFR", 4) == 0 && groups.back().type == 8) {  // a cell's persistent ones: load doors are
                    const auto id = f.Id(At<std::uint32_t>(p + 12));
                    Tele       tele;
                    if ((flags & 0x1820) == 0) {  // (nor off from the start)
                        Fields(f, at, hold, [&](const std::uint8_t* a_type, const std::uint8_t* a_p, std::size_t a_n) {
                            if (a_n >= 28 && std::memcmp(a_type, "XTEL", 4) == 0) {
                                tele = { f.Id(At<std::uint32_t>(a_p)), At<P3>(a_p + 4) };
                            }
                        });
                    }
                    if (tele.to) {
                        doors[id] = tele;
                    } else {
                        doors.erase(id);
                    }
                }
                at += 24 + static_cast<std::size_t>(size);
            }
        }

        // the parts of a_mesh near a point, how far each is and the triangle there
        struct Near
        {
            std::uint32_t part, tri;
            float         off;
            float         z = 0.0f;  // its height there
        };
        std::vector<Near> Around(std::uint32_t a_space, const P3& a_p, bool a_flat = false) const  // a_flat: whatever the height, the highest first
        {
            std::vector<Near> out;
            const auto        it = spaces.find(a_space);
            if (it == spaces.end()) {
                return out;
            }
            std::vector<std::pair<float, std::uint32_t>> order;
            for (const auto i : it->second) {
                const auto& m = meshes[i];
                const float dx = std::max({ m.lo[0] - a_p.x, a_p.x - m.hi[0], 0.0f }), dy = std::max({ m.lo[1] - a_p.y, a_p.y - m.hi[1], 0.0f });
                order.emplace_back(std::sqrt(dx * dx + dy * dy), i);
            }
            std::ranges::sort(order);
            // all within 2000 units, or the nearest few
            Raw                       raw;
            std::vector<std::uint8_t> hold;
            for (std::size_t k = 0; k < order.size() && (order[k].first < 2000.0f || k < 12) && k < 200; ++k) {
                if (!Read(order[k].second, hold, raw)) {
                    continue;
                }
                const auto&                             m = meshes[order[k].second];
                std::unordered_map<std::uint32_t, Near> best;
                for (std::uint32_t t = 0; t < raw.tris.size() && t < m.tris; ++t) {
                    if (!Good(raw, raw.tris[t])) {
                        continue;
                    }
                    const auto& v = raw.tris[t].v;
                    const auto &a = raw.verts[v[0]], &b_ = raw.verts[v[1]], &c = raw.verts[v[2]];
                    const float area = Area2(a, b_, c), z = std::abs(area) < 1e-3f ? a.z : std::clamp((a.z * Area2(b_, c, a_p) + b_.z * Area2(c, a, a_p) + c.z * Area2(a, b_, a_p)) / area, std::min({ a.z, b_.z, c.z }), std::max({ a.z, b_.z, c.z }));
                    const float off = a_flat ? Off({ a.x, a.y, 0.0f }, { b_.x, b_.y, 0.0f }, { c.x, c.y, 0.0f }, { a_p.x, a_p.y, 0.0f }) + (60000.0f - z) * 0.001f : Off(a, b_, c, a_p);
                    const auto  part = m.part + partOf[m.triBase + t];
                    if (const auto [b, fresh] = best.try_emplace(part, Near{ part, t, off, z }); !fresh && off < b->second.off) {
                        b->second = { part, t, off, z };
                    }
                }
                for (const auto& [part, near_] : best) {
                    out.push_back(near_);
                }
            }
            return out;
        }
    };

    World::World() :
        d(std::make_unique<Data>()) {}
    World::~World() = default;

    void World::Load(const std::vector<Plugin>& a_plugins, const std::atomic_bool& a_stop)
    {
        std::unordered_map<std::string, std::uint64_t> prefixes;
        const auto lower = [](std::string a_s) {
            std::ranges::transform(a_s, a_s.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
            return a_s;
        };
        for (const auto& p : a_plugins) {
            prefixes[lower(p.name)] = p.prefix | (p.light ? 1ull << 32 : 0);
        }
        std::unordered_map<std::uint32_t, Place> navs;
        for (const auto& p : a_plugins) {
            if (a_stop) {
                return;
            }
            auto f = std::make_unique<File>();
            f->prefix = p.prefix;
            f->light = p.light;
            if (!f->Open(p.path)) {
                ++stats.bad;
                continue;
            }
            std::vector<std::uint8_t> hold;
            Fields(*f, 0, hold, [&](const std::uint8_t* a_type, const std::uint8_t* a_p, std::size_t a_n) {
                if (std::memcmp(a_type, "MAST", 4) == 0 && a_n > 1) {
                    const auto it = prefixes.find(lower(std::string(reinterpret_cast<const char*>(a_p), strnlen(reinterpret_cast<const char*>(a_p), a_n))));
                    f->masters.push_back(it != prefixes.end() ? it->second : kNone);
                }
            });
            d->files.push_back(std::move(f));
            const auto before = navs.size() + d->doors.size();
            d->Scan(static_cast<std::uint32_t>(d->files.size()) - 1, navs, a_stop);
            stats.plugins += navs.size() + d->doors.size() != before;
        }

        // every navmesh looked through: its parts, and what its edges and doors join
        struct Link
        {
            std::uint32_t from, mesh, tri;  // a part, and the triangle it goes to
            P3            at;
            std::uint8_t  kind;
        };
        struct Door
        {
            std::uint32_t part;
            P3            at;
        };
        std::vector<Link>                                    links;
        std::unordered_map<std::uint32_t, std::vector<Door>> atDoor;
        std::vector<std::pair<std::uint32_t, Place>>         order(navs.begin(), navs.end());
        std::ranges::sort(order, [](const auto& a, const auto& b) { return std::pair{ a.second.file, a.second.at } < std::pair{ b.second.file, b.second.at }; });
        Raw                       raw;
        std::vector<std::uint8_t> hold;
        std::vector<std::int32_t> up;
        for (const auto& [id, place] : order) {
            if (a_stop) {
                return;
            }
            if (!Parse(*d->files[place.file], place.at, hold, raw)) {
                ++stats.bad;
                continue;
            }
            Data::Mesh m;
            m.id = id;
            m.space = raw.space;
            m.inside = raw.inside;
            m.place = place;
            m.triBase = static_cast<std::uint32_t>(d->partOf.size());
            m.tris = static_cast<std::uint32_t>(raw.tris.size());
            m.part = static_cast<std::uint32_t>(d->partMesh.size());
            for (const auto& v : raw.verts) {
                m.lo[0] = std::min(m.lo[0], v.x), m.lo[1] = std::min(m.lo[1], v.y);
                m.hi[0] = std::max(m.hi[0], v.x), m.hi[1] = std::max(m.hi[1], v.y);
            }
            // what hangs together
            up.resize(raw.tris.size());
            for (std::size_t i = 0; i < up.size(); ++i) {
                up[i] = static_cast<std::int32_t>(i);
            }
            const auto root = [&](std::int32_t a_i) {
                while (up[a_i] != a_i) {
                    a_i = up[a_i] = up[up[a_i]];
                }
                return a_i;
            };
            for (std::size_t i = 0; i < raw.tris.size(); ++i) {
                for (int k = 0; Good(raw, raw.tris[i]) && k < 3; ++k) {
                    if (const auto n = raw.tris[i].n[k]; (raw.tris[i].flags & (1 << k)) == 0 && n < raw.tris.size() && Good(raw, raw.tris[n])) {
                        up[root(static_cast<std::int32_t>(i))] = root(n);
                    }
                }
            }
            std::unordered_map<std::int32_t, std::uint16_t> names;
            const auto                                      mesh = static_cast<std::uint32_t>(d->meshes.size());
            for (std::size_t i = 0; i < raw.tris.size(); ++i) {
                const auto [it, fresh] = names.try_emplace(root(static_cast<std::int32_t>(i)), static_cast<std::uint16_t>(names.size()));
                if (fresh) {
                    d->partMesh.push_back(mesh);
                }
                d->partOf.push_back(it->second);
            }
            const auto part = [&](std::size_t a_t) { return m.part + d->partOf[m.triBase + a_t]; };
            for (std::size_t i = 0; i < raw.tris.size(); ++i) {
                const auto& t = raw.tris[i];
                for (int k = 0; Good(raw, t) && k < 3; ++k) {
                    if ((t.flags & (1 << k)) && t.n[k] < raw.links.size() && Walks(raw.links[t.n[k]].type)) {
                        const auto &a = raw.verts[t.v[k]], &b = raw.verts[t.v[(k + 1) % 3]];
                        links.push_back({ part(i), raw.links[t.n[k]].mesh, raw.links[t.n[k]].tri, { (a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, (a.z + b.z) * 0.5f }, KindOf(t) });
                    }
                }
            }
            for (const auto& [door, t] : raw.doors) {
                if (door && t < raw.tris.size() && Good(raw, raw.tris[t])) {
                    atDoor[door].push_back({ part(t), Centre(raw, raw.tris[t]) });
                }
            }
            d->byId.emplace(id, mesh);
            d->spaces[m.space].push_back(mesh);
            d->meshes.push_back(m);
        }

        // the joins: of the many edges two parts share, one every 512 units (a road's, where one crosses there)
        struct Same
        {
            std::uint32_t from, to;
            std::int64_t  square;
            bool          operator==(const Same&) const = default;
        };
        struct Hash
        {
            std::size_t operator()(const Same& a_s) const { return ((a_s.from * 0x9E3779B97F4A7C15ull) ^ a_s.to) * 0xC2B2AE3D27D4EB4Full ^ static_cast<std::size_t>(a_s.square) * 0x165667B19E3779F9ull; }
        };
        std::unordered_map<Same, std::uint32_t, Hash> have;
        const auto                                    join = [&](std::uint32_t a_from, std::uint32_t a_to, const P3& a_at, std::uint8_t a_kind) {
            const auto [it, fresh] = have.try_emplace({ a_from, a_to, Key(Square(a_at.x, 512.0f), Square(a_at.y, 512.0f)) }, static_cast<std::uint32_t>(d->joins.size()));
            if (fresh) {
                d->joins.push_back({ a_from, a_to, a_at, a_at, a_kind, false });
            } else if (auto& j = d->joins[it->second]; (a_kind & kRoad) && !(j.kind & kRoad)) {
                j.at = j.past = a_at;
                j.kind = a_kind;
            }
        };
        for (const auto& l : links) {
            const auto it = d->byId.find(l.mesh);
            if (it == d->byId.end() || l.tri >= d->meshes[it->second].tris) {
                continue;
            }
            const auto& m = d->meshes[it->second];
            const auto  to = m.part + d->partOf[m.triBase + l.tri];
            join(l.from, to, l.at, l.kind);
            join(to, l.from, l.at, l.kind);
        }
        for (const auto& [door, list] : atDoor) {
            const auto tele = d->doors.find(door);
            const auto other = tele != d->doors.end() ? atDoor.find(tele->second.to) : atDoor.end();
            for (const auto& a : list) {
                if (tele == d->doors.end()) {
                    for (const auto& b : list) {
                        if (a.part != b.part) {
                            d->joins.push_back({ a.part, b.part, a.at, b.at, 0, false });
                        }
                    }
                } else if (other != atDoor.end()) {
                    ++stats.loadDoors;
                    for (const auto& b : other->second) {
                        d->joins.push_back({ a.part, b.part, a.at, tele->second.exit, 0, true });
                    }
                }
            }
        }
        std::ranges::sort(d->joins, {}, &Data::Join::from);
        d->first.assign(d->partMesh.size() + 1, 0);
        for (const auto& j : d->joins) {
            ++d->first[j.from + 1];
        }
        for (std::size_t i = 1; i < d->first.size(); ++i) {
            d->first[i] += d->first[i - 1];
        }
        stats.meshes = d->meshes.size();
        stats.triangles = d->partOf.size();
        stats.parts = d->partMesh.size();
        stats.joins = d->joins.size();
    }

    bool World::Knows(std::uint32_t a_space) const
    {
        return d->spaces.contains(a_space);
    }

    Route World::Find(std::uint32_t a_space, const P3& a_from, std::uint32_t a_toSpace, const P3& a_target, bool a_loose) const
    {
        constexpr float kGap = 6.0f;  // what a unit of no way at all costs: the end is where the navmesh comes near
        Route           route;
        const auto      starts = d->Around(a_space, a_from);
        auto            goals = d->Around(a_toSpace, a_target);
        P3              a_to = a_target;
        if (a_loose && !goals.empty() && std::ranges::min(goals, {}, &Data::Near::off).off > 800.0f) {
            goals = d->Around(a_toSpace, a_target, true);
            a_to.z = std::ranges::min(goals, {}, &Data::Near::off).z;
        }
        route.height = a_to.z;
        if (starts.empty() || goals.empty()) {
            return route;
        }
        std::unordered_map<std::uint32_t, const Data::Near*> ends;
        for (const auto& g : goals) {
            ends[g.part] = &g;
        }
        // Dijkstra over the joins: one is reached, then every other out of the part it leads into
        const auto                n = d->joins.size();
        std::vector<float>        cost(n, FLT_MAX);
        std::vector<std::uint32_t> from(n, kNone);
        using Entry = std::pair<float, std::uint32_t>;
        std::priority_queue<Entry, std::vector<Entry>, std::greater<>> open;
        float         best = FLT_MAX;
        std::uint32_t last = kNone, startPart = kNone, endPart = kNone;
        const auto    reach = [&](std::uint32_t a_j, float a_cost, std::uint32_t a_by) {
            const auto& j = d->joins[a_j];
            float       c = a_cost;
            if (j.load) {
                const auto& in = d->meshes[d->partMesh[j.to]];
                c += in.inside && in.space != a_toSpace && in.space != a_space ? 60000.0f : 3000.0f;  // not through houses and caves, if there is another way
            }
            if (c < cost[a_j]) {
                cost[a_j] = c;
                from[a_j] = a_by;
                open.emplace(c, a_j);
            }
        };
        std::vector<std::pair<std::uint32_t, std::uint32_t>> startOf;  // which start a first join was reached from: its part
        for (const auto& s : starts) {
            if (const auto e = ends.find(s.part); e != ends.end()) {
                const float c = Cost(a_from, a_to, 0) + (s.off + e->second->off) * kGap;
                if (c < best) {
                    best = c;
                    last = kNone;
                    startPart = endPart = s.part;
                }
            }
            for (auto j = d->first[s.part]; j < d->first[s.part + 1]; ++j) {
                reach(j, s.off * kGap + Cost(a_from, d->joins[j].at, d->joins[j].kind), kNone);
            }
        }
        std::uint32_t nearest = kNone;  // no way to it: what came nearest
        float         nearestAt = FLT_MAX;
        while (!open.empty()) {
            const auto [c, i] = open.top();
            open.pop();
            if (c > cost[i]) {
                continue;
            }
            if (c >= best) {
                break;
            }
            const auto& j = d->joins[i];
            if (const auto e = ends.find(j.to); e != ends.end()) {
                if (const float all = c + Cost(j.past, a_to, 0) + e->second->off * kGap; all < best) {
                    best = all;
                    last = i;
                    endPart = j.to;
                }
            }
            if (d->meshes[d->partMesh[j.to]].space == a_toSpace) {
                if (const float off = Distance(j.past, a_to) * kGap + c; off < nearestAt) {
                    nearestAt = off;
                    nearest = i;
                }
            }
            for (auto k = d->first[j.to]; k < d->first[j.to + 1]; ++k) {
                if (const auto& next = d->joins[k]; next.to != j.from || next.load != j.load) {
                    reach(k, c + Cost(j.past, next.at, static_cast<std::uint8_t>(j.kind & next.kind)), i);
                }
            }
        }
        if (best == FLT_MAX) {
            if (nearest == kNone) {
                return route;
            }
            last = nearest;
            endPart = d->joins[nearest].to;
        }
        std::vector<std::uint32_t> chain;
        for (auto i = last; i != kNone; i = from[i]) {
            chain.push_back(i);
        }
        std::ranges::reverse(chain);
        if (!chain.empty()) {
            startPart = d->joins[chain.front()].from;
        }

        // exactly: a space at a time, over the triangles of the navmeshes it goes through and those next to them
        std::vector<std::uint8_t> hold;
        P3                        at = a_from;
        std::uint32_t             part = startPart;
        for (std::size_t i = 0;;) {
            std::unordered_set<std::uint32_t> meshes, wide;
            const auto                        space = d->meshes[d->partMesh[part]].space;
            meshes.insert(d->partMesh[part]);
            std::size_t k = i;
            for (; k < chain.size() && !d->joins[chain[k]].load; ++k) {
                meshes.insert(d->partMesh[d->joins[chain[k]].to]);
            }
            const Data::Join* out = k < chain.size() ? &d->joins[chain[k]] : nullptr;
            for (const auto m : meshes) {
                wide.insert(m);
                const auto parts = m + 1 < d->meshes.size() ? d->meshes[m + 1].part : static_cast<std::uint32_t>(d->partMesh.size());
                for (auto p = d->meshes[m].part; p < parts; ++p) {
                    for (auto j = d->first[p]; j < d->first[p + 1]; ++j) {
                        if (const auto to = d->partMesh[d->joins[j].to]; !d->joins[j].load && d->meshes[to].space == space) {
                            wide.insert(to);
                        }
                    }
                }
            }
            std::vector<Raw>                                 raws;
            std::unordered_map<std::uint32_t, std::uint32_t> base;  // where a navmesh's triangles start
            std::uint32_t                                    count = 0;
            for (const auto m : wide) {
                Raw raw;
                if (d->Read(m, hold, raw)) {
                    base[m] = count;
                    count += static_cast<std::uint32_t>(raw.tris.size());
                    raws.push_back(std::move(raw));
                }
            }
            auto graph = std::make_shared<Graph>(Build(raws));
            // the triangles it runs between: those found near the ends, those at the doors
            const auto of = [&](const std::vector<Data::Near>& a_near, std::uint32_t a_part) {
                for (const auto& s : a_near) {
                    if (s.part == a_part && base.contains(d->partMesh[a_part])) {
                        return static_cast<std::int32_t>(base[d->partMesh[a_part]] + s.tri);
                    }
                }
                return -1;
            };
            const auto end = out ? out->at : a_to;
            auto       start = i == 0 ? of(starts, part) : Nearest(*graph, at, 3000.0f);
            auto       goal = out ? Nearest(*graph, end, 3000.0f) : of(goals, endPart);
            if (goal < 0 && !out) {
                goal = Nearest(*graph, last != kNone ? d->joins[last].past : a_to, 3000.0f);
            }
            if (start < 0 || goal < 0) {
                break;
            }
            const auto corridor = Search(*graph, start, goal, graph->tris[goal].c);
            const bool there = corridor.back() == goal;
            P3         stop = end;
            if (const float off = Off(*graph, corridor.back(), end); !there || (!out && off > 150.0f)) {
                // short of it: the place on the last triangle nearest to it
                stop = graph->tris[corridor.back()].c;
                route.gap = Distance(stop, a_to);
            }
            Leg leg;
            leg.space = space;
            leg.way = PullThroughDoors(*graph, corridor, at, stop);
            leg.door = out != nullptr;
            leg.on = out && Distance(out->at, out->past) < 1500.0f && !d->meshes[d->partMesh[part]].inside && !d->meshes[d->partMesh[out->to]].inside;
            if (route.legs.empty()) {
                route.graph = graph;
            }
            route.legs.push_back(std::move(leg));
            if (!out || !there || !route.legs.back().on) {
                break;
            }
            at = out->past;
            part = out->to;
            i = k + 1;
        }
        return route;
    }
}
