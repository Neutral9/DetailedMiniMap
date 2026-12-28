#include "Trail.h"

namespace Trail
{
    namespace
    {
        constexpr float       kApart = 150.0f;   // between two points
        constexpr float       kJump = 1500.0f;   // farther in a frame than anyone runs: a teleport, not walked
        constexpr std::size_t kMost = 1100;      // points a space (the longest the setting shows, and some)
        constexpr std::size_t kSpaces = 64;      // spaces kept: the last ones been to

        struct Point
        {
            RE::NiPoint3 pos;
            float        at = 0.0f;      // how far along the whole way it is
            bool         start = false;  // not walked to from the one before
        };
        struct Space
        {
            std::vector<Point> points;
            std::uint32_t      used = 0;  // the last one been to has the highest
        };
        std::mutex                            lock;
        std::unordered_map<RE::FormID, Space> spaces;
        std::uint32_t                         used = 0;
        RE::FormID                            last = 0;      // the space of the last update
        RE::NiPoint3                          lastPos;       // ...and where in it
        bool                                  broken = true;  // the next point starts anew

        void Add(Space& a_s, const RE::NiPoint3& a_pos, bool a_start)
        {
            const float at = a_s.points.empty() ? 0.0f : a_s.points.back().at + (a_start ? 0.0f : a_pos.GetDistance(a_s.points.back().pos));
            a_s.points.push_back({ a_pos, at, a_start || a_s.points.empty() });
            if (a_s.points.size() > kMost + 100) {
                a_s.points.erase(a_s.points.begin(), a_s.points.begin() + 100);
                a_s.points.front().start = true;
            }
        }
    }

    void Update(RE::PlayerCharacter* a_player, RE::FormID a_space)
    {
        if (!a_space) {
            return;
        }
        const auto       pos = a_player->GetPosition();
        std::scoped_lock guard(lock);
        if (a_space != last || pos.GetDistance(lastPos) > kJump) {
            broken = true;
        }
        lastPos = pos;
        const bool entered = a_space != last;
        last = a_space;
        auto& s = spaces[a_space];
        if (entered || !s.used) {
            s.used = ++used;
            if (spaces.size() > kSpaces) {
                spaces.erase(std::ranges::min_element(spaces, {}, [](const auto& a_e) { return a_e.second.used; }));
                return;  // s may be any of them: on with it next frame
            }
        }
        if (broken || s.points.empty() || pos.GetDistance(s.points.back().pos) >= kApart) {
            Add(s, pos, broken);
            broken = false;
        }
    }

    void Clear()
    {
        std::scoped_lock guard(lock);
        spaces.clear();
        broken = true;
    }

    std::vector<Dot> Dots(RE::FormID a_space, float a_step, float a_length)
    {
        std::vector<Dot> out;
        std::scoped_lock guard(lock);
        const auto       it = spaces.find(a_space);
        if (it == spaces.end() || it->second.points.empty() || a_step <= 0.0f) {
            return out;
        }
        const auto& points = it->second.points;
        const float end = points.back().at, from = end - a_length;
        for (std::size_t i = points.size(); i-- > 1;) {
            const auto &a = points[i - 1], &b = points[i];
            if (b.at < from) {
                break;
            }
            const float len = b.at - a.at;
            if (b.start || len <= 0.0f) {
                continue;
            }
            // at whole steps of the whole way: they stay put as it goes on
            for (float at = std::floor(b.at / a_step) * a_step; at > a.at && at >= from; at -= a_step) {
                const float t = (at - a.at) / len;
                out.push_back({ a.pos + (b.pos - a.pos) * t, (end - at) / a_length });
            }
        }
        return out;
    }

    void Save(SKSE::SerializationInterface* a_intfc)
    {
        std::scoped_lock guard(lock);
        for (const auto& [id, s] : spaces) {
            if (s.points.empty() || (id >> 24) == 0xFF) {
                continue;
            }
            std::vector<float> data;
            data.reserve(s.points.size() * 4);
            for (const auto& p : s.points) {
                data.insert(data.end(), { p.pos.x, p.pos.y, p.pos.z, p.start ? 1.0f : 0.0f });
            }
            if (!a_intfc->OpenRecord(kRecord, 1) || !a_intfc->WriteRecordData(id) || !a_intfc->WriteRecordData(s.used) ||
                !a_intfc->WriteRecordData(data.data(), static_cast<std::uint32_t>(data.size() * sizeof(float)))) {
                logger::error("co-save: the way walked in {:08X} could not be written", id);
            }
        }
    }

    void Load(SKSE::SerializationInterface* a_intfc, std::uint32_t a_version, std::uint32_t a_length)
    {
        if (a_version != 1 || a_length < 8 || (a_length - 8) % 16 != 0) {
            return;
        }
        RE::FormID    form = 0, id = 0;
        std::uint32_t when = 0;
        a_intfc->ReadRecordData(form);
        a_intfc->ReadRecordData(when);
        std::vector<float> data((a_length - 8) / sizeof(float));
        if (a_intfc->ReadRecordData(data.data(), a_length - 8) != a_length - 8 || !a_intfc->ResolveFormID(form, id)) {
            return;
        }
        std::scoped_lock guard(lock);
        auto&            s = spaces[id];
        s.points.clear();
        s.used = std::max(when, 1u);
        used = std::max(used, s.used);
        for (std::size_t i = 0; i + 3 < data.size(); i += 4) {
            if (std::isfinite(data[i]) && std::isfinite(data[i + 1]) && std::isfinite(data[i + 2])) {
                Add(s, { data[i], data[i + 1], data[i + 2] }, data[i + 3] != 0.0f);
            }
        }
    }

    void Revert()
    {
        std::scoped_lock guard(lock);
        spaces.clear();
        used = 0;
        last = 0;
        broken = true;
    }
}
