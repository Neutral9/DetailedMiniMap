#include "Favourites.h"

#include "Forms.h"
#include "Settings.h"

#include <Windows.h>

namespace Favourites
{
    namespace
    {
        std::mutex                     lock;
        bool                           read = false;
        std::unordered_set<RE::FormID> picked;
        std::vector<std::string>       missing;  // of plugins not loaded now: kept as they are

        struct Known
        {
            Entry        entry;
            std::wstring folded;  // the name in lower case, for the search
        };
        std::vector<Known> all;  // by name
        bool               listed = false;

        std::wstring Fold(std::string_view a_text)
        {
            const auto wide = [&](UINT a_page, DWORD a_flags) {
                const int    size = MultiByteToWideChar(a_page, a_flags, a_text.data(), static_cast<int>(a_text.size()), nullptr, 0);
                std::wstring out(static_cast<std::size_t>(std::max(size, 0)), L'\0');
                MultiByteToWideChar(a_page, a_flags, a_text.data(), static_cast<int>(a_text.size()), out.data(), size);
                return out;
            };
            if (a_text.empty()) {
                return {};
            }
            auto text = wide(CP_UTF8, MB_ERR_INVALID_CHARS);
            if (text.empty()) {
                text = wide(CP_ACP, 0);  // an old translation, not UTF-8
            }
            std::wstring out(text.size(), L'\0');
            const int    size = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, text.data(), static_cast<int>(text.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr, 0);
            return size > 0 ? out : text;
        }

        // the settings' line: "Plugin.esp|0x800; ..."; under the lock
        void Read()
        {
            if (read) {
                return;
            }
            read = true;
            const auto text = Settings::Favourites();
            for (const auto part : std::views::split(std::string_view(text), ';')) {
                const auto id = Forms::Trim(std::string_view(part.begin(), part.end()));
                if (id.empty()) {
                    continue;
                }
                if (const auto form = Forms::Find(id)) {
                    picked.insert(form->GetFormID());
                } else {
                    missing.push_back(id);
                }
            }
        }

        std::string Write()
        {
            std::vector<std::string> ids = missing;
            for (const auto id : picked) {
                const auto form = RE::TESForm::LookupByID(id);
                const auto file = form ? form->GetFile(0) : nullptr;
                if (file) {
                    ids.push_back(std::format("{}|0x{:06X}", file->GetFilename(), id & (file->IsLight() ? 0xFFF : 0xFFFFFF)));
                }
            }
            std::ranges::sort(ids);
            std::string out;
            for (const auto& id : ids) {
                out += (out.empty() ? "" : "; ") + id;
            }
            return out;
        }

        RE::TESForm* First(RE::TESForm* a_form)  // what a levelled list gives
        {
            for (int depth = 0; a_form && depth < 4; ++depth) {
                const auto list = a_form->As<RE::TESLevItem>();
                if (!list) {
                    break;
                }
                a_form = list->entries.size() > 0 ? list->entries[0].form : nullptr;
            }
            return a_form;
        }

        void List()  // once, under the lock
        {
            if (listed) {
                return;
            }
            const auto data = RE::TESDataHandler::GetSingleton();
            if (!data) {
                return;
            }
            listed = true;
            std::unordered_set<RE::FormID> grows;
            for (const auto flora : data->GetFormArray<RE::TESFlora>()) {
                if (const auto gives = First(flora ? flora->produceItem : nullptr)) {
                    grows.insert(gives->GetFormID());
                }
            }
            for (const auto tree : data->GetFormArray<RE::TESObjectTREE>()) {
                if (const auto gives = First(tree ? tree->produceItem : nullptr)) {
                    grows.insert(gives->GetFormID());
                }
            }
            std::map<std::wstring, Known> names;
            for (const auto type : { RE::FormType::Ingredient, RE::FormType::AlchemyItem, RE::FormType::Misc, RE::FormType::SoulGem, RE::FormType::Book, RE::FormType::Scroll,
                     RE::FormType::Ammo, RE::FormType::KeyMaster, RE::FormType::Weapon, RE::FormType::Armor }) {
                for (const auto form : data->GetFormArray(type)) {
                    const char* name = form ? form->GetName() : nullptr;
                    if (!name || !*name || !form->GetPlayable() || form->IsDeleted()) {
                        continue;
                    }
                    auto  folded = Fold(name);
                    auto& known = names[folded];
                    if (known.entry.forms.empty()) {
                        known.entry.name = name;
                        known.folded = std::move(folded);
                    }
                    known.entry.forms.push_back(form->GetFormID());
                    known.entry.grows = known.entry.grows || type == RE::FormType::Ingredient || grows.contains(form->GetFormID());
                }
            }
            all.reserve(names.size());
            for (auto& [folded, known] : names) {
                all.push_back(std::move(known));
            }
            logger::info("favourites: {} names to pick from", all.size());
        }
    }

    bool Has(RE::FormID a_form)
    {
        std::scoped_lock guard(lock);
        Read();
        return a_form && picked.contains(a_form);
    }

    bool Empty()
    {
        std::scoped_lock guard(lock);
        Read();
        return picked.empty();
    }

    void Set(const std::vector<RE::FormID>& a_forms, bool a_on)
    {
        std::string text;
        {
            std::scoped_lock guard(lock);
            Read();
            for (const auto id : a_forms) {
                if (!a_on) {
                    picked.erase(id);
                } else if (id && (id >> 24) != 0xFF) {  // not one made while playing: its id is another thing's later
                    picked.insert(id);
                }
            }
            text = Write();
        }
        Settings::SetFavourites(std::move(text));
    }

    void Clear()
    {
        {
            std::scoped_lock guard(lock);
            read = true;
            picked.clear();
            missing.clear();
        }
        Settings::SetFavourites({});
    }

    std::vector<Entry> Picked()
    {
        std::scoped_lock guard(lock);
        Read();
        std::map<std::wstring, Entry> names;
        for (const auto id : picked) {
            const auto  form = RE::TESForm::LookupByID(id);
            const char* name = form ? form->GetName() : nullptr;
            const auto  text = name && *name ? std::string(name) : std::format("{:08X}", id);
            auto&       e = names[Fold(text)];
            e.name = text;
            e.forms.push_back(id);
        }
        std::vector<Entry> out;
        for (auto& [folded, e] : names) {
            out.push_back(std::move(e));
        }
        return out;
    }

    std::vector<Entry> Search(std::string_view a_text, bool a_grows, std::size_t a_most, bool& a_more)
    {
        std::vector<Entry> out;
        a_more = false;
        const auto       sought = Fold(Forms::Trim(a_text));
        std::scoped_lock guard(lock);
        List();
        for (const auto& known : all) {
            if ((a_grows && !known.entry.grows) || !known.folded.contains(sought)) {
                continue;
            }
            if (out.size() == a_most) {
                a_more = true;
                break;
            }
            out.push_back(known.entry);
        }
        return out;
    }
}
