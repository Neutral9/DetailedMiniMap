#pragma once

#include "Icons.h"

namespace RE
{
    class TESBoundObject;
}

// The player's own categories: every *.json of Data/SKSE/Plugins/DetailedMiniMap/Categories (Example.json there says
// how one is written). Each is a kind of icon past the built-in ones: a row of its own in the legend and the menu.
namespace Categories
{
    void Load();  // once, before the settings are read (they hold which are shown)

    std::size_t Count();  // no more than Icons::kOwnMost

    struct Look
    {
        const char*  icon;   // its picture's file, without .dds
        std::uint32_t rgb;    // tinted with it (0xBBGGRR)
        float        size;
    };
    const char* Name(std::size_t a_n);   // in the menu's language, when its file gives it in that
    const char* Key(std::size_t a_n);    // the ini key's suffix
    bool        Shown(std::size_t a_n);  // by default
    Look        LookOf(std::size_t a_n);

    // the category a thing belongs to (the first that takes it), over the built-in kinds. Main thread, the game's data loaded
    std::optional<Icons::Kind> Of(RE::TESBoundObject* a_base);
}
