#pragma once

#include "Canvas.h"

// Map icons: Data/Textures/DetailedMiniMap/icons/<style>/<file>.dds, a folder a style (made by tools/MakeIcons.java:
// Vanilla; replaceable, or a new folder for a new style - square DDS of any size). A file missing everywhere
// falls back to a badge with a Font Awesome glyph (where the canvas has the font).
// Render thread (the main thread inside the map menu).
namespace Icons
{
    enum class Kind : std::uint8_t
    {
        kEnemy,
        kGuard,
        kNpc,
        kFollower,
        kCreature,
        kDoor,
        kFood,
        kPotion,
        kContainer,
        kWeapon,
        kArmor,
        kLoot,
        kQuest,     // a quest target (on the rim when off the map)
        kBody,      // a dead body not looked into yet
        kFlora,     // a plant to pick (not picked yet)
        kOre,       // an ore vein not mined out
        kChest,     // a chest, a strongbox (a container of its own, apart from barrels, sacks, wardrobes)
        kClutter,   // an item of no worth: a bucket, a broom, a pot (the game's VendorItemClutter)
        kNirnroot,  // a nirnroot to pick (it chimes, it glows)
        kCrimson,   // a crimson nirnroot (Blackreach)
        kDestination,  // the destination set on the world map (Set Destination)
        kAnimalPart,   // a thing to harvest that is no plant: tusks, antlers, horns, feathers, scales (Dynamic Things and the like)
        kFish,         // a fish: swimming in a river (a critter), or one to catch
        kCritter,      // butterflies, moths, dragonflies, torchbugs
        kBook,         // books, spell tomes
        kNote,         // notes, letters, recipes, maps
        kDrink,        // wine, mead, ale
        kScroll,
        kKey,          // keys, lockpicks
        kSoulGem,
        kValuable,     // gold, gems, jewellery
        kMaterial,     // ore, ingots, hides, leather, firewood
        kAmmo,         // arrows, bolts
        kLever,        // levers, chains, bars, buttons, valves
        kTrap,         // traps, pressure plates
        kPuzzle,       // turning pillars, claw doors
        kCraft,        // forges, workbenches, alchemy and enchanting tables, cooking pots
        kBed,
        kShrine,       // shrines, standing stones, word walls
        kGather,       // clay, quarried stone, wood chopping blocks, beehives
        kPortal,       // ways that are no door: portals, waygates, Apocrypha's books
        kTable,        // tables, the war's and other maps on them
        kSeat,         // chairs, benches, thrones
        kFishing,      // the fishing spots (the Fishing creation)
        kDig,          // Legacy of the Dragonborn: excavation sites, caches
        kTotal
    };
    inline constexpr std::size_t kCount = static_cast<std::size_t>(Kind::kTotal);
    // ...past them the player's own categories (Categories.h): kinds as any other
    inline constexpr std::size_t kOwnMost = 20;
    inline constexpr std::size_t kMost = kCount + kOwnMost;

    // the kinds as the legend and the menu list them
    enum class Group : std::uint8_t
    {
        kPeople,
        kItems,
        kPlaces,
        kNature,
        kQuests,
        kOwn,  // the player's own categories: empty without any (not listed then)
        kTotal
    };
    inline constexpr std::size_t kGroups = static_cast<std::size_t>(Group::kTotal);

    std::span<const Kind> Of(Group a_group);
    const char*           Name(Group a_group);
    bool                  Item(Kind a_kind);  // of the items' group
    bool                  Nature(Kind a_kind);

    const char* Name(Kind a_kind);  // for the menu, in its language
    const char* File(Kind a_kind);  // the texture's file name without .dds; also the ini key suffix

    // the styles: every folder of Data/Textures/DetailedMiniMap/icons (a new folder with its own <file>.dds is a new
    // style; a picture it lacks comes from Vanilla)
    std::vector<std::string> Styles();
    void                     UseStyle(const std::string& a_style);

    // the minimap's frames: every folder of Data/Textures/DetailedMiniMap/frames, each a round.dds and a square.dds
    // (made by tools/MakeFrames.java) - the picture fills the hole in the middle, kFrameHole of the texture's size
    inline constexpr float   kFrameHole = 0.80f;
    inline constexpr float   kFrameCorner = 0.18f;  // the square hole's corners, of its half size
    std::vector<std::string> Frames();
    void*                    Frame(const std::string& a_style, bool a_round);  // nullptr: no such picture (the drawn frame instead)

    // a_size: the badge's diameter in px
    void Draw(Canvas& a_canvas, Kind a_kind, float a_x, float a_y, float a_size, float a_alpha = 1.0f, float a_shade = 1.0f);  // a_shade: 1 as it is, less darker

    // the character: its badge (icons/player.dds) upright, a pointer on the rim turned to a_angle (radians, 0 = up,
    // clockwise on the screen)
    void DrawPlayer(Canvas& a_canvas, float a_x, float a_y, float a_size, float a_angle, float a_alpha = 1.0f);

    // the gamepad's cursor on the local map (icons/cursor.dds, cursoron.dds), a_radius its ring's; a_on 0..1: how far it
    // has gone over to the look it has with an icon under it
    void DrawCursor(Canvas& a_canvas, float a_x, float a_y, float a_radius, float a_on);
}
