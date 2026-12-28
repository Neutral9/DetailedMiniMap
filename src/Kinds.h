#pragma once

#include "Icons.h"

// What a thing is by its model's path (lower case), where the game's records tell no better: checked against every
// record of the game's own files. What has a name only (the caller's to see): a nameless one cannot be used.
namespace Kinds
{
    using Icons::Kind;

    inline bool Any(std::string_view a_text, std::initializer_list<std::string_view> a_words)
    {
        return std::ranges::any_of(a_words, [&](std::string_view a_w) { return a_text.contains(a_w); });
    }

    // the model's own name, without its folders
    inline std::string_view File(std::string_view a_path) { return a_path.substr(a_path.find_last_of("\\/") + 1); }

    // a way that is no door: portals (not the gems that open one, nor their sockets), waygates, Apocrypha's books
    inline bool Portal(std::string_view a_path)
    {
        const auto file = File(a_path);
        return Any(file, { "portal", "waygate", "forbiddenbookact" }) && !Any(file, { "portalgem", "gemportal", "portalseal", "platform" });
    }

    // a table standing there (not stables, tablets, tablecloths)
    inline bool Table(std::string_view a_path)
    {
        const auto file = File(a_path);
        return file.contains("table") && (!file.contains("stable") || file.contains("ruinstable")) &&
               !Any(file, { "tablet", "vegetable", "notable", "cloth0", "cloth4", "cloth5", "candlehorn", "retract", "tableware", "endtable" });
    }

    // furniture one can sit on: not what one works, leans or hangs at
    inline bool Seat(std::string_view a_path)
    {
        return Any(File(a_path), { "chair", "bench", "throne", "stool", "seat", "couch", "sofa", "longtable" }) && !Any(File(a_path), { "marker", "invisible", "workbench" });
    }

    // an activator's: levers and chains, traps, puzzles, shrines and stones of power, places to gather at
    inline std::optional<Kind> Activator(std::string_view a_path)
    {
        const auto file = File(a_path);
        if (file.empty() || Any(file, { "marker", "collision" })) {
            return std::nullopt;
        }
        if (Portal(a_path)) {
            return Kind::kPortal;
        }
        if (a_path.contains("fishinggear_")) {
            return Kind::kFishing;
        }
        if (Any(file, { "civilwarmap0", "reachmenmap" })) {
            return Kind::kTable;
        }
        if (Any(file, { "claypile", "stoneresrouce", "stoneresource", "shellbug" }) || a_path.contains("beehive")) {
            return Kind::kGather;
        }
        if (Any(file, { "puzzlepillar", "puzzledoorkeyhole", "puzzledoordlc2" })) {
            return Kind::kPuzzle;
        }
        if (Any(a_path, { "\\levers\\" }) || Any(file, { "lever", "pullchain", "pullbar", "button0", "pipevalve", "doordeadbolt" })) {
            return Kind::kLever;
        }
        if (Any(file, { "powerword", "amphitheatreword", "standingstone", "dlc02godplinth", "aurielsunpedestal", "vampirelordstatue", "nocturnalstatue" }) ||
            Any(a_path, { "powershrines\\" }) || (file.contains("shrine") && !file.contains("wayshrine"))) {
            return Kind::kShrine;
        }
        if (a_path.starts_with("traps\\") || a_path.contains("\\traps\\") || (file.contains("trap") && !file.contains("trapdoor") && !file.contains("strap"))) {
            return Any(file, { "collapsing", "gargoylehead", "dustfx", "extender", "platesafe" }) ? std::nullopt : std::optional{ Kind::kTrap };
        }
        return std::nullopt;
    }

    // of the shrines and the traps some have no name and still are what they are: word walls, blades, plates
    inline bool Nameless(Kind a_kind, std::string_view a_path) { return a_kind == Kind::kTrap || Any(File(a_path), { "powerword", "amphitheatreword" }); }

    // food that is drunk: a_drunk - it sounds like a potion (the game's wines, meads, ales all do)
    inline bool Drink(std::string_view a_path, bool a_drunk)
    {
        return a_drunk || Any(File(a_path), { "wine", "mead0", "meadb", "meadh", "bottle", "milk", "flagon", "tankard", "brandy", "beer", "teacup", "waterskin" });
    }

    inline bool Note(std::string_view a_path) { return Any(File(a_path), { "note", "letter", "parchment", "paper", "map" }); }

    // furniture one can sleep in: not the creatures' ambushes, nor markers
    inline bool Bed(std::string_view a_path) { return !a_path.empty() && !Any(File(a_path), { "ambush", "marker", "alcove", "puzzle", "altar" }); }
}
