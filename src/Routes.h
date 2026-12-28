#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// Ways over the whole world, not only its loaded cells: the navmeshes and the load doors read out of the plugins' files
// themselves. A way is searched twice: roughly, from navmesh to navmesh (each a few hundred units across) through the
// places they join and the doors, then exactly, over the triangles of the navmeshes that way goes through. Nothing of the
// game's is touched: any thread.
namespace Routes
{
    struct P3
    {
        float x = 0.0f, y = 0.0f, z = 0.0f;
    };
    float Distance(const P3& a_a, const P3& a_b);

    struct Plugin
    {
        std::string   path, name;
        std::uint32_t prefix = 0;  // of its own forms' ids: 0x05000000, 0xFE012000
        bool          light = false;
    };

    // the triangles of some navmeshes joined up
    struct Graph
    {
        struct Tri
        {
            std::uint32_t v[3];
            std::int32_t  n[3];  // the triangle across edge k (vertex k to k + 1), -1: none
            P3            c;     // its centre
            std::uint8_t  kind = 0;  // kRoad, kWater
        };
        std::vector<P3>                                              verts;
        std::vector<Tri>                                             tris;
        std::unordered_map<std::int64_t, std::vector<std::uint32_t>> grid;   // by their centre
        std::unordered_map<std::int32_t, std::vector<std::int32_t>>  jumps;  // through a door, or an edge listed on one side only
    };

    // the way through one space (a world, or a room), to where it ends or to the door out
    struct Leg
    {
        std::uint32_t   space = 0;
        std::vector<P3> way;
        bool            door = false;  // it ends at a load door
        bool            on = false;    // ...past which the ground is laid out by the same numbers (a city in its own world): the next leg goes on from there
    };

    struct Route
    {
        std::vector<Leg>             legs;   // from the start: as many as lie on the same ground (Leg::on)
        std::shared_ptr<const Graph> graph;  // the first one's
        float                        gap = 0.0f;  // the way ends this far short of the target
        float                        height = 0.0f;  // the target's: as given, or (a_loose) as found
    };

    class World
    {
    public:
        World();
        ~World();

        // reads the plugins (in their load order); a second or two
        void Load(const std::vector<Plugin>& a_plugins, const std::atomic_bool& a_stop);

        bool  Knows(std::uint32_t a_space) const;
        // a_loose: the target's height may be anything (a mark put on the world map): far off the ground, the ground there is meant
        Route Find(std::uint32_t a_space, const P3& a_from, std::uint32_t a_toSpace, const P3& a_to, bool a_loose = false) const;

        struct Stats
        {
            std::size_t plugins = 0, meshes = 0, triangles = 0, parts = 0, joins = 0, loadDoors = 0, bad = 0;
        };
        Stats stats;

        struct Data;

    private:
        std::unique_ptr<Data> d;
    };

    // a way over a graph; empty: from or to is not on it, or it does not lead there
    std::vector<P3> Local(const Graph& a_g, const P3& a_from, const P3& a_to);

    // a zlib stream unpacked; false: broken
    bool Inflate(const std::uint8_t* a_in, std::size_t a_size, std::vector<std::uint8_t>& a_out, std::size_t a_length);
}
