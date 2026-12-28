#pragma once

// What a quest's target is for, in words. A miscellaneous quest's own name is the mod maker's (Dawnguard's "Parent" quest
// for Radiant Content): the journal shows its objectives instead, and so does the map. Main thread.
namespace QuestText
{
    // the text's tags filled in: <Alias=Name> (also .ShortName and the like) with who or what fills it, <Global=Name> with its
    // number; one that cannot be: nothing at all
    template <class Alias, class Global>
    std::string Fill(std::string_view a_text, Alias&& a_alias, Global&& a_global)
    {
        std::string out;
        while (!a_text.empty()) {
            const auto open = a_text.find('<');
            out += a_text.substr(0, open);
            if (open == std::string_view::npos) {
                break;
            }
            const auto close = a_text.find('>', open);
            const auto tag = close == std::string_view::npos ? std::string_view{} : a_text.substr(open + 1, close - open - 1);
            const auto equals = tag.find('=');
            if (equals == std::string_view::npos) {
                return {};
            }
            const auto  kind = tag.substr(0, 5) == "Alias" ? 1 : tag.substr(0, 6) == "Global" ? 2 : 0;
            const auto  name = tag.substr(equals + 1);
            std::string value = kind == 1 ? a_alias(name) : kind == 2 ? a_global(name) : std::string();
            if (value.empty()) {
                return {};
            }
            out += value;
            a_text.remove_prefix(close + 1);
        }
        return out;
    }

    inline std::string Objective(RE::TESQuest* a_quest, const RE::TESQuestTarget* a_target)
    {
        const auto same = [](std::string_view a_a, std::string_view a_b) { return a_a.size() == a_b.size() && _strnicmp(a_a.data(), a_b.data(), a_a.size()) == 0; };
        const RE::BGSQuestInstanceText* instance = nullptr;
        for (const auto text : a_quest->instanceData) {
            if (text && text->id == a_quest->currentInstanceID) {
                instance = text;
            }
        }
        const auto alias = [&](std::string_view a_name) -> std::string {
            for (const auto a : a_quest->aliases) {
                if (!a || !same(a->aliasName.c_str(), a_name)) {
                    continue;
                }
                if (const auto ref = a_quest->GetAliasedRef(a->aliasID).get()) {
                    if (const auto name = ref->GetDisplayFullName(); name && *name) {
                        return name;
                    }
                }
                if (instance) {
                    for (const auto& s : instance->stringData) {
                        const auto form = s.aliasID == a->aliasID ? RE::TESForm::LookupByID(s.fullNameFormID) : nullptr;
                        if (const auto name = form ? form->GetName() : nullptr; name && *name) {
                            return name;
                        }
                    }
                }
            }
            return {};
        };
        const auto number = [&](std::string_view a_name) -> std::string {
            const auto is = [&](const RE::TESGlobal* a_g) {
                const auto id = a_g ? a_g->GetFormEditorID() : nullptr;
                return id && same(id, a_name);
            };
            if (instance) {
                for (const auto& v : instance->valueData) {
                    if (is(v.global)) {
                        return std::format("{:g}", v.value);
                    }
                }
            }
            if (a_quest->textGlobals) {
                for (const auto g : *a_quest->textGlobals) {
                    if (is(g)) {
                        return std::format("{:g}", g->value);
                    }
                }
            }
            return {};
        };
        for (const auto objective : a_quest->objectives) {
            if (!objective || !objective->targets) {
                continue;
            }
            for (std::uint32_t i = 0; i < objective->numTargets; ++i) {
                if (objective->targets[i] == a_target) {
                    const auto text = objective->displayText.c_str();
                    return text ? Fill(text, alias, number) : std::string();
                }
            }
        }
        return {};
    }

    inline std::string Name(RE::TESQuest* a_quest, const RE::TESQuestTarget* a_target)
    {
        std::string name = a_quest->GetFullName() ? a_quest->GetFullName() : "";
        if (name.empty() || a_quest->GetType() == RE::QUEST_DATA::Type::kMiscellaneous) {
            if (auto text = Objective(a_quest, a_target); !text.empty()) {
                return text;
            }
        }
        return name;
    }
}
