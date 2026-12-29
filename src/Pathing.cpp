#include "Pathing.h"

#include "Routes.h"

#include <condition_variable>
#include <thread>

namespace Pathing
{
    namespace
    {
        using Clock = std::chrono::steady_clock;
        using Routes::P3;

        P3           In(const RE::NiPoint3& a_p) { return { a_p.x, a_p.y, a_p.z }; }
        RE::NiPoint3 Out(const P3& a_p) { return { a_p.x, a_p.y, a_p.z }; }

        std::mutex              lock;
        std::condition_variable wake;
        bool                    hasJob = false;
        RE::FormID              jobSpace = 0;
        RE::NiPoint3            jobFrom;
        std::vector<Goal>       jobTo;
        std::vector<Found>      result;
        std::uint64_t           generation = 0;  // Clear() bumps it: a search under way is thrown away
        std::uint64_t           version = 0;     // bumped by every new result

        Routes::World    world;
        std::atomic_bool ready = false;  // the world read: from then on it only is looked at
        std::atomic_bool stop = false;

        // the way to one goal, kept while the character follows it: only its near end is searched again
        struct Kept
        {
            RE::FormID        space = 0;
            Goal              goal;
            Routes::Route     route;
            Clock::time_point at;
        };

        float Length(const std::vector<P3>& a_way, std::size_t a_from, std::size_t a_to)
        {
            float out = 0.0f;
            for (std::size_t i = a_from + 1; i <= a_to && i < a_way.size(); ++i) {
                out += Routes::Distance(a_way[i - 1], a_way[i]);
            }
            return out;
        }

        // the near end of a way fitted to where the character is now: to a place on it some way ahead; false: they left it
        bool Follow(Kept& a_k, const P3& a_from)
        {
            auto& way = a_k.route.legs.front().way;
            if (way.size() < 2 || !a_k.route.graph) {
                return false;
            }
            std::size_t leg = 0;
            float       best = FLT_MAX;
            for (std::size_t i = 0; i + 1 < way.size(); ++i) {
                const auto &a = way[i], &b = way[i + 1];
                const float dx = b.x - a.x, dy = b.y - a.y, len = dx * dx + dy * dy;
                const float t = len > 0.0f ? std::clamp(((a_from.x - a.x) * dx + (a_from.y - a.y) * dy) / len, 0.0f, 1.0f) : 0.0f;
                const float off = std::hypot(a.x + dx * t - a_from.x, a.y + dy * t - a_from.y) + std::max(std::abs(a.z + (b.z - a.z) * t - a_from.z) - 150.0f, 0.0f) * 2.0f;
                if (off < best) {
                    best = off;
                    leg = i;
                }
            }
            if (best > 700.0f) {
                return false;
            }
            std::size_t ahead = leg + 1;
            float       along = Routes::Distance(a_from, way[ahead]);
            while (ahead + 1 < way.size() && along < 3000.0f) {
                ++ahead;
                along += Routes::Distance(way[ahead - 1], way[ahead]);
            }
            auto near_ = Routes::Local(*a_k.route.graph, a_from, way[ahead]);
            if (near_.empty() || Length(near_, 0, near_.size() - 1) > along * 1.5f + 800.0f) {
                if (best > 150.0f) {
                    return false;
                }
                near_ = { a_from };
                near_.insert(near_.end(), way.begin() + static_cast<std::ptrdiff_t>(leg) + 1, way.begin() + static_cast<std::ptrdiff_t>(ahead) + 1);
            }
            near_.insert(near_.end(), way.begin() + static_cast<std::ptrdiff_t>(ahead) + 1, way.end());
            way = std::move(near_);
            return true;
        }

        void Work(const std::vector<Routes::Plugin>& a_plugins)
        {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            const auto started = Clock::now();
            const auto took = [](Clock::time_point a_from) { return std::chrono::duration<double, std::milli>(Clock::now() - a_from).count(); };
            world.Load(a_plugins, stop);
            const auto& s = world.stats;
            logger::info("ways: {} navmeshes of {} plugins read in {:.0f} ms: {} triangles, {} joins, {} load doors, {} not read", s.meshes, a_plugins.size(), took(started), s.triangles, s.joins, s.loadDoors, s.bad);
            ready = true;
            std::vector<std::unique_ptr<Kept>> kept;
            int                                told = 0;
            for (;;) {
                RE::FormID        space;
                RE::NiPoint3      from;
                std::vector<Goal> to;
                std::uint64_t     gen;
                {
                    std::unique_lock guard(lock);
                    wake.wait(guard, [] { return hasJob; });
                    hasJob = false;
                    space = jobSpace;
                    from = jobFrom;
                    to = jobTo;
                    gen = generation;
                }
                std::vector<std::unique_ptr<Kept>> now;
                std::vector<Found>                 found;
                for (const auto& goal : to) {
                    std::unique_ptr<Kept> k;
                    for (auto& old : kept) {
                        if (old && old->space == space && old->goal.space == goal.space && old->goal.at.GetDistance(goal.at) < 200.0f) {
                            k = std::move(old);
                            break;
                        }
                    }
                    const auto at = Clock::now();
                    // followed as long as it can be; left, or never found: searched anew, not at every step
                    const bool fresh = !k || (k->route.legs.empty() ? at - k->at > 5s : !Follow(*k, In(from)) && at - k->at > 1s);
                    if (fresh) {
                        k = std::make_unique<Kept>();
                        k->space = space;
                        k->goal = goal;
                        k->at = at;
                        k->route = world.Find(space, In(from), goal.space, In(goal.at), goal.loose);
                        if (told < 40) {
                            ++told;
                            const auto& legs = k->route.legs;
                            logger::info("ways: from ({:.0f} {:.0f} {:.0f}) in {:08X} to ({:.0f} {:.0f} {:.0f}) in {:08X}: {:.0f} ms, {} legs, {:.0f} long, {:.0f} short of it", from.x, from.y, from.z, space,
                                goal.at.x, goal.at.y, goal.at.z, goal.space, took(at), legs.size(), legs.empty() ? 0.0f : Length(legs.front().way, 0, legs.front().way.size()), k->route.gap);
                        }
                    }
                    Found f{ goal, {}, false, k->route.gap, k->route.height };
                    for (const auto& leg : k->route.legs) {
                        for (const auto& p : leg.way) {
                            f.path.push_back(Out(p));
                        }
                        f.there = !leg.door;
                    }
                    found.push_back(std::move(f));
                    now.push_back(std::move(k));
                }
                kept = std::move(now);
                std::scoped_lock guard(lock);
                if (gen == generation) {
                    result = std::move(found);
                    ++version;
                }
            }
        }
    }

    void Start()
    {
        static std::once_flag once;
        std::call_once(once, [] {
            // the plugins as the game loaded them, in their order
            std::vector<Routes::Plugin> plugins;
            if (const auto data = RE::TESDataHandler::GetSingleton()) {
                for (const auto file : data->files) {
                    if (!file || file->GetCompileIndex() == 0xFF) {
                        continue;
                    }
                    const std::string name(file->GetFilename());
                    const bool        light = file->IsLight();
                    plugins.push_back({ "Data\\" + name, name, light ? 0xFE000000u | static_cast<std::uint32_t>(file->GetSmallFileCompileIndex()) << 12 : static_cast<std::uint32_t>(file->GetCompileIndex()) << 24, light });
                }
            }
            std::thread(Work, std::move(plugins)).detach();
        });
    }

    void Request(RE::FormID a_space, const RE::NiPoint3& a_from, const std::vector<Goal>& a_to)
    {
        if (a_to.empty() || a_space == 0) {
            return;
        }
        Start();  // the world entered without a save loaded or a new game (the console's coc from the main menu)
        {
            std::scoped_lock guard(lock);
            hasJob = true;
            jobSpace = a_space;
            jobFrom = a_from;
            jobTo = a_to;
        }
        wake.notify_one();
    }

    std::vector<Found> Paths()
    {
        std::scoped_lock guard(lock);
        return result;
    }

    std::uint64_t Version()
    {
        std::scoped_lock guard(lock);
        return version;
    }

    bool Walkable(RE::FormID a_space)
    {
        return !ready || world.Knows(a_space);
    }

    void Clear()
    {
        std::scoped_lock guard(lock);
        ++generation;
        ++version;
        result.clear();
        hasJob = false;
    }
}
