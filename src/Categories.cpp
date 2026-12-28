#include "Categories.h"

#include "Forms.h"
#include "Lang.h"

#include <fstream>
#include <nlohmann/json.hpp>

namespace Categories
{
    namespace
    {
        // the types of things a category may be narrowed to
        constexpr std::pair<std::string_view, std::uint32_t> kTypes[] = { { "weapon", 1u << 0 }, { "ammo", 1u << 1 }, { "armor", 1u << 2 }, { "misc", 1u << 3 }, { "book", 1u << 4 },
            { "potion", 1u << 5 }, { "ingredient", 1u << 6 }, { "scroll", 1u << 7 }, { "soulgem", 1u << 8 }, { "key", 1u << 9 }, { "light", 1u << 10 }, { "container", 1u << 11 },
            { "door", 1u << 12 }, { "flora", 1u << 13 }, { "activator", 1u << 14 }, { "furniture", 1u << 15 }, { "static", 1u << 16 } };

        std::uint32_t TypeOf(RE::FormType a_type)
        {
            using enum RE::FormType;
            switch (a_type) {
            case Weapon:
                return 1u << 0;
            case Ammo:
                return 1u << 1;
            case Armor:
                return 1u << 2;
            case Misc:
                return 1u << 3;
            case Book:
                return 1u << 4;
            case AlchemyItem:
                return 1u << 5;
            case Ingredient:
                return 1u << 6;
            case Scroll:
                return 1u << 7;
            case SoulGem:
                return 1u << 8;
            case KeyMaster:
                return 1u << 9;
            case Light:
                return 1u << 10;
            case Container:
                return 1u << 11;
            case Door:
                return 1u << 12;
            case Flora:
            case Tree:
                return 1u << 13;
            case Activator:
                return 1u << 14;
            case Furniture:
                return 1u << 15;
            case Static:
            case MovableStatic:
                return 1u << 16;
            default:
                return 0;
            }
        }

        struct Category
        {
            std::string                                      key;
            std::string                                      name;
            std::vector<std::pair<std::string, std::string>> names;  // by the language's code
            std::string                                      icon = "custom";
            std::uint32_t                                    rgb = 0xFFFFFF;
            float                                            size = 1.0f;
            bool                                             shown = true;
            std::uint32_t                                    types = 0;  // 0: any
            std::vector<std::string>                         forms, keywords, models, words;
            std::vector<RE::FormID>                          ids;  // the forms, found once the game's data is there
        };
        std::vector<Category> list;

        std::string Lower(std::string a_s)
        {
            std::ranges::transform(a_s, a_s.begin(), [](char a_c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_c))); });
            return a_s;
        }

        std::filesystem::path Folder()
        {
            return std::filesystem::current_path() / "Data/SKSE/Plugins/DetailedMiniMap/Categories";
        }

        // a member by its name in any case
        const nlohmann::json* Member(const nlohmann::json& a_in, std::string_view a_name)
        {
            for (const auto& [key, value] : a_in.items()) {
                if (Lower(key) == a_name) {
                    return &value;
                }
            }
            return nullptr;
        }

        // "a word" or [ "one", "two" ]
        std::vector<std::string> Words(const nlohmann::json& a_in, std::string_view a_name, bool a_lower)
        {
            std::vector<std::string> out;
            const auto               take = [&](const nlohmann::json& a_v) {
                if (a_v.is_string()) {
                    auto text = Forms::Trim(a_v.get<std::string>());
                    if (!text.empty()) {
                        out.push_back(a_lower ? Lower(std::move(text)) : std::move(text));
                    }
                }
            };
            if (const auto value = Member(a_in, a_name)) {
                if (value->is_array()) {
                    for (const auto& v : *value) {
                        take(v);
                    }
                } else {
                    take(*value);
                }
            }
            return out;
        }

        bool Flag(const nlohmann::json& a_in, std::string_view a_name, bool a_default)
        {
            const auto value = Member(a_in, a_name);
            return value && value->is_boolean() ? value->get<bool>() : a_default;
        }

        // the ini key: the letters and digits of its Id (or name); one with none (another alphabet): its hash
        std::string KeyOf(const std::string& a_id)
        {
            std::string out;
            for (const char c : a_id) {
                if (std::isalnum(static_cast<unsigned char>(c)) && static_cast<unsigned char>(c) < 128) {
                    out += c;
                }
            }
            if (out.empty()) {
                std::uint32_t hash = 2166136261u;
                for (const char c : a_id) {
                    hash = (hash ^ static_cast<unsigned char>(c)) * 16777619u;
                }
                out = std::format("{:08x}", hash);
            }
            return "own_" + Lower(out);
        }

        std::optional<Category> Read(const nlohmann::json& a_in, const std::string& a_file)
        {
            Category c;
            if (const auto name = Member(a_in, "name")) {
                if (name->is_string()) {
                    c.name = Forms::Trim(name->get<std::string>());
                } else if (name->is_object()) {
                    for (const auto& [code, text] : name->items()) {
                        if (text.is_string()) {
                            c.names.emplace_back(Lower(code), text.get<std::string>());
                            if (c.name.empty() || Lower(code) == "en") {
                                c.name = text.get<std::string>();
                            }
                        }
                    }
                }
            }
            if (c.name.empty()) {
                logger::warn("categories: one in {} has no Name - left out", a_file);
                return std::nullopt;
            }
            const auto id = Words(a_in, "id", false);
            c.key = KeyOf(id.empty() ? c.name : id.front());
            if (const auto icon = Words(a_in, "icon", false); !icon.empty()) {
                c.icon = icon.front();
                if (Lower(c.icon).ends_with(".dds")) {
                    c.icon.resize(c.icon.size() - 4);
                }
                if (c.icon.contains("..") || c.icon.contains(':')) {
                    c.icon = "custom";
                }
            }
            if (const auto colour = Member(a_in, "color"); colour && colour->is_array() && colour->size() == 3) {
                c.rgb = 0;
                for (int i = 0; i < 3; ++i) {
                    const auto& v = (*colour)[i];
                    c.rgb |= static_cast<std::uint32_t>(v.is_number() ? std::clamp(v.get<double>(), 0.0, 255.0) : 255.0) << (8 * i);
                }
            }
            if (const auto size = Member(a_in, "size"); size && size->is_number()) {
                c.size = std::clamp(size->get<float>(), 0.5f, 2.0f);
            }
            c.shown = Flag(a_in, "show", true);
            for (const auto& type : Words(a_in, "types", true)) {
                const auto at = std::ranges::find(kTypes, type, &std::pair<std::string_view, std::uint32_t>::first);
                if (at != std::end(kTypes)) {
                    c.types |= at->second;
                } else {
                    logger::warn("categories: '{}' in {}: no such type '{}'", c.name, a_file, type);
                }
            }
            c.forms = Words(a_in, "forms", false);
            c.keywords = Words(a_in, "keywords", false);
            c.models = Words(a_in, "models", true);
            c.words = Words(a_in, "names", true);
            if (c.forms.empty() && c.keywords.empty() && c.models.empty() && c.words.empty() && !c.types) {
                logger::warn("categories: '{}' in {} says nothing of what belongs to it - left out", c.name, a_file);
                return std::nullopt;
            }
            return c;
        }

        bool Takes(const Category& a_c, RE::TESBoundObject* a_base, std::uint32_t a_type, const std::string& a_model, const std::string& a_name)
        {
            if (a_c.types && !(a_c.types & a_type)) {
                return false;
            }
            if (a_c.forms.empty() && a_c.keywords.empty() && a_c.models.empty() && a_c.words.empty()) {
                return true;  // everything of its types
            }
            if (std::ranges::contains(a_c.ids, a_base->GetFormID())) {
                return true;
            }
            if (const auto words = a_base->As<RE::BGSKeywordForm>(); words && std::ranges::any_of(a_c.keywords, [&](const std::string& a_w) { return words->HasKeywordString(a_w); })) {
                return true;
            }
            const auto in = [](const std::string& a_text) { return [&](const std::string& a_w) { return a_text.contains(a_w); }; };
            return std::ranges::any_of(a_c.models, in(a_model)) || std::ranges::any_of(a_c.words, in(a_name));
        }

        std::optional<Icons::Kind> Sort(RE::TESBoundObject* a_base)
        {
            const auto type = TypeOf(a_base->GetFormType());
            if (!type || (a_base->Is(RE::FormType::Weapon, RE::FormType::Armor, RE::FormType::Ammo) && !a_base->GetPlayable())) {
                return std::nullopt;
            }
            const auto model = a_base->As<RE::TESModel>();
            auto       path = Lower(model && model->GetModel() ? model->GetModel() : "");
            std::ranges::replace(path, '/', '\\');
            const auto name = Lower(a_base->GetName() ? a_base->GetName() : "");
            for (std::size_t i = 0; i < list.size(); ++i) {
                if (Takes(list[i], a_base, type, path, name)) {
                    return static_cast<Icons::Kind>(Icons::kCount + i);
                }
            }
            return std::nullopt;
        }
    }

    void Load()
    {
        std::vector<std::filesystem::path> files;
        std::error_code                    error;
        for (const auto& entry : std::filesystem::directory_iterator(Folder(), error)) {
            if (entry.is_regular_file(error) && Lower(entry.path().extension().string()) == ".json") {
                files.push_back(entry.path());
            }
        }
        std::ranges::sort(files);
        for (const auto& path : files) {
            const auto    u8 = path.filename().u8string();
            const std::string file(reinterpret_cast<const char*>(u8.c_str()), u8.size());
            try {
                std::ifstream in(path);
                const auto    json = nlohmann::json::parse(in, nullptr, false, true);  // comments allowed
                if (json.is_discarded() || !json.is_object()) {
                    logger::warn("categories: {} is not valid JSON - left out", file);
                    continue;
                }
                const auto all = Member(json, "categories");
                if (!Flag(json, "enabled", true) || !all || !all->is_array()) {
                    continue;
                }
                for (const auto& one : *all) {
                    auto c = one.is_object() ? Read(one, file) : std::nullopt;
                    if (!c) {
                        continue;
                    }
                    if (list.size() >= Icons::kOwnMost) {
                        logger::warn("categories: more than {} - '{}' and on left out", Icons::kOwnMost, c->name);
                        break;
                    }
                    if (std::ranges::contains(list, c->key, &Category::key)) {
                        logger::warn("categories: '{}' in {}: its Id ('{}') is taken - left out", c->name, file, c->key);
                        continue;
                    }
                    list.push_back(std::move(*c));
                }
            } catch (const std::exception& e) {
                logger::warn("categories: {}: {}", file, e.what());
            }
        }
        if (!list.empty()) {
            logger::info("categories: {} of the player's own", list.size());
        }
    }

    std::size_t Count() { return list.size(); }

    const char* Name(std::size_t a_n)
    {
        if (a_n >= list.size()) {
            return "";
        }
        for (const auto& [code, text] : list[a_n].names) {
            if (code == Lang::Code()) {
                return text.c_str();
            }
        }
        return list[a_n].name.c_str();
    }

    const char* Key(std::size_t a_n) { return a_n < list.size() ? list[a_n].key.c_str() : ""; }
    bool        Shown(std::size_t a_n) { return a_n < list.size() && list[a_n].shown; }

    Look LookOf(std::size_t a_n)
    {
        return a_n < list.size() ? Look{ list[a_n].icon.c_str(), list[a_n].rgb, list[a_n].size } : Look{ "custom", 0xFFFFFF, 1.0f };
    }

    std::optional<Icons::Kind> Of(RE::TESBoundObject* a_base)
    {
        if (list.empty() || !a_base) {
            return std::nullopt;
        }
        static const bool resolved = [] {
            for (auto& c : list) {
                for (const auto& id : c.forms) {
                    if (const auto form = Forms::Find(id)) {
                        c.ids.push_back(form->GetFormID());
                    } else {
                        logger::warn("categories: '{}': the form '{}' is not found", c.name, id);
                    }
                }
            }
            return true;
        }();
        (void)resolved;
        if (a_base->IsDynamicForm()) {  // made while playing: its id is used again
            return Sort(a_base);
        }
        static std::unordered_map<RE::FormID, std::optional<Icons::Kind>> known;
        const auto [it, added] = known.try_emplace(a_base->GetFormID());
        if (added) {
            it->second = Sort(a_base);
        }
        return it->second;
    }
}
