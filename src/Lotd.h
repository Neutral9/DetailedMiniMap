#pragma once

// Legacy of the Dragonborn: its excavation sites (Nordic, Dwemer, Falmer), its fossil dig sites and the Forgotten Caches,
// by their forms in the mod's file - the same in every language (checked against its records and scripts).
namespace Lotd
{
    inline constexpr std::string_view kPlugin = "LegacyoftheDragonborn.esm";

    inline const RE::TESFile* File()
    {
        static const auto file = [] {
            const auto data = RE::TESDataHandler::GetSingleton();
            return data ? data->LookupLoadedModByName(kPlugin) : nullptr;
        }();
        return file;
    }

    // main thread, the game's data loaded: a place to dig, whether there is anything left in it or not
    inline bool Site(RE::TESBoundObject* a_base)
    {
        const auto file = File();
        const auto id = a_base->GetFormID();
        if (!file || !a_base->Is(RE::FormType::Activator) || (id >> 24) != file->GetCompileIndex()) {
            return false;
        }
        switch (id & 0xFFFFFF) {
        case 0x51FCD1:  // DBM_NordicExcavationSiteACT
        case 0x51FCCB:  // DBM_FalmerExcavationSiteACT
        case 0x51FCD2:  // DBM_DwemerExcavationSiteACT
        case 0x0EFB73:  // DBM_FossilDigSite
        case 0x29BDEB:  // DBM_FC_Dwarven, _Falmer, _Fossil, _Nordic: the Forgotten Caches, put in the world by their quest
        case 0x29BDEC:
        case 0x29BDED:
        case 0x29BDEE:
            return true;
        default:
            return false;
        }
    }

    // nothing left in it for now: the mod disables an excavation site and takes a cache away (the map leaves both off as
    // it does everything disabled); of a fossil dig site it disables the marker the site is linked to
    inline bool Exhausted(RE::TESObjectREFR* a_ref)
    {
        const auto marker = a_ref->GetLinkedRef(nullptr);
        return marker && marker->IsDisabled();
    }
}
