#pragma once

// A form named in a text (the menu's boxes, the categories' files): "Plugin.esp|0x800" - its form id in that plugin -
// or an EditorID. Main thread, the game's data loaded.
namespace Forms
{
    inline std::string Trim(std::string_view a_s)
    {
        const auto first = a_s.find_first_not_of(" \t\r\n");
        const auto last = a_s.find_last_not_of(" \t\r\n");
        return first == std::string_view::npos ? std::string() : std::string(a_s.substr(first, last - first + 1));
    }

    inline RE::TESForm* Find(std::string_view a_id)
    {
        if (const auto bar = a_id.find('|'); bar != std::string_view::npos) {
            const auto  plugin = Trim(a_id.substr(0, bar));
            const auto  number = Trim(a_id.substr(bar + 1));
            RE::FormID  id = 0;
            const char* first = number.data() + (number.starts_with("0x") || number.starts_with("0X") ? 2 : 0);
            const auto  dh = RE::TESDataHandler::GetSingleton();
            const auto  file = dh ? dh->LookupModByName(plugin) : nullptr;
            if (file && std::from_chars(first, number.data() + number.size(), id, 16).ec == std::errc{}) {
                return dh->LookupForm(id & (file->IsLight() ? 0xFFF : 0xFFFFFF), plugin);
            }
            return nullptr;
        }
        const auto id = Trim(a_id);
        return id.empty() ? nullptr : RE::TESForm::LookupByEditorID(id);
    }
}
