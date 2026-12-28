#pragma once

// The favourites: plants, ingredients and things picked by the player, each as a whole kind (every deathbell, the plant
// and its ingredient alike). Kept in the settings by plugin and form id: the same for every save. Any thread.
namespace Favourites
{
    bool Has(RE::FormID a_form);
    void Set(const std::vector<RE::FormID>& a_forms, bool a_on);
    void Clear();
    bool Empty();  // none of them in this game's plugins

    // everything that can be picked, by name: forms of one name are one entry
    struct Entry
    {
        std::string             name;
        std::vector<RE::FormID> forms;
        bool                    grows = false;  // an ingredient, or what a plant gives
    };
    std::vector<Entry> Picked();  // those picked, by name
    // those whose name holds a_text (any case; empty: all), plants and ingredients only or everything; no more than a_most,
    // a_more: there are others
    std::vector<Entry> Search(std::string_view a_text, bool a_grows, std::size_t a_most, bool& a_more);
}
