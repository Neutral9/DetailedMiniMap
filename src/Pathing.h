#pragma once

// The ways the beams show, over the navmeshes the game's characters walk by - the whole world's, not only of the cells
// loaded (Routes): roads first, round the mountains, out of a city by its gate. Searched on a thread of its own.
namespace Pathing
{
    struct Goal
    {
        RE::NiPoint3 at;
        RE::FormID   space = 0;      // the world space, or the interior cell, it is in
        bool         loose = false;  // its height may be anything (the destination set on the world map)
    };

    struct Found
    {
        Goal                      goal;
        std::vector<RE::NiPoint3> path;           // from the character; empty: none
        bool                      there = false;  // it ends in the goal's space (else at a door out of this one)
        float                     gap = 0.0f;     // ...this far short of the goal: no navmesh comes nearer
        float                     height = 0.0f;  // the goal's, or (a loose one) the ground's there
    };

    // main thread, a game loaded or begun: the plugins' navmeshes read, on the thread (once; Request does it too)
    void Start();

    // main thread: ways from a_from to each of a_to wanted (the last ones stay until the new ones are found)
    void Request(RE::FormID a_space, const RE::NiPoint3& a_from, const std::vector<Goal>& a_to);

    // the last ways found, with the goals they were for
    std::vector<Found> Paths();
    std::uint64_t      Version();  // changes with every new set of them

    // whether there is any navmesh in a space (none: the way there is straight); true while they are being read
    bool Walkable(RE::FormID a_space);

    void Clear();  // another world space, the map off
}
