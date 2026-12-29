#include "Settings.h"

#include "Categories.h"
#include "Icons.h"
#include "Lang.h"

#include <fstream>

namespace Settings
{
    namespace
    {
        MapSettings map;
        static_assert(std::tuple_size_v<decltype(MapSettings::show)> == Icons::kMost);
        static_assert(static_cast<int>(Icons::Kind::kTrap) == 34 && static_cast<int>(Icons::Kind::kPuzzle) == 35);  // off by default (Settings.h)

        // warnings only, or (the detailed log on) everything, written out every few seconds
        void ApplyLog()
        {
            const auto log = spdlog::default_logger();
            if (!log) {
                return;
            }
            log->set_level(map.debugLog ? spdlog::level::info : spdlog::level::warn);
        }

        std::filesystem::path IniPath(const char* a_name)
        {
            return std::filesystem::current_path() / "Data/SKSE/Plugins" / a_name;
        }

        // an ini read whole: "section\nkey" (lower case) -> value. Read and written with plain file I/O, not the
        // Windows profile API: under Mod Organizer's virtual file system that one did not always write over a file
        // already there (a setting changed, then lost)
        using Ini = std::unordered_map<std::string, std::string>;

        std::string Lower(std::string_view a_s)
        {
            std::string out(a_s);
            std::ranges::transform(out, out.begin(), [](char a_c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_c))); });
            return out;
        }

        std::string Trim(std::string_view a_s)
        {
            const auto first = a_s.find_first_not_of(" \t\r\n\xEF\xBB\xBF");
            const auto last = a_s.find_last_not_of(" \t\r\n");
            return first == std::string_view::npos ? std::string() : std::string(a_s.substr(first, last - first + 1));
        }

        Ini ReadIniAt(const std::filesystem::path& a_path)
        {
            Ini           out;
            std::ifstream file(a_path);
            std::string   line, section;
            while (std::getline(file, line)) {
                const auto text = Trim(line);
                if (text.empty() || text.front() == ';' || text.front() == '#') {
                    continue;
                }
                if (text.front() == '[') {
                    section = Lower(Trim(std::string_view(text).substr(1, text.find(']') - 1)));
                    continue;
                }
                if (const auto eq = text.find('='); eq != std::string::npos) {
                    out[section + '\n' + Lower(Trim(std::string_view(text).substr(0, eq)))] = Trim(std::string_view(text).substr(eq + 1));
                }
            }
            return out;
        }

        Ini ReadIni(const char* a_name)
        {
            return ReadIniAt(IniPath(a_name));
        }

        // every setting once: read (with its range) or written
        struct Reader
        {
            std::vector<Ini> files;  // the shipped defaults, then the user's (it overrides them key by key)

            Reader() = default;

            explicit Reader(bool a_user)
            {
                files.push_back(ReadIni("DetailedMiniMap.ini"));
                if (a_user) {  // not on a reset: the defaults only
                    files.push_back(ReadIni("DetailedMiniMap_User.ini"));
                }
            }

            // the last file that has the key - empty too: "FrameStyle=" is the drawn frame, said over an earlier file's
            const std::string* Find(const char* a_section, const char* a_key) const
            {
                const auto         key = Lower(a_section) + '\n' + Lower(a_key);
                const std::string* found = nullptr;
                for (const auto& file : files) {
                    if (const auto it = file.find(key); it != file.end()) {
                        found = &it->second;
                    }
                }
                return found;
            }

            float Number(const char* a_section, const char* a_key, float a_default) const
            {
                const auto text = Find(a_section, a_key);
                if (!text || text->empty()) {  // a number left empty: as it was
                    return a_default;
                }
                try {
                    return std::stof(*text);
                } catch (...) {
                    logger::warn("ini: [{}] {}={} is not a number", a_section, a_key, *text);
                    return a_default;
                }
            }

            void operator()(const char* a_section, const char* a_key, bool& a_value) const
            {
                a_value = Number(a_section, a_key, a_value ? 1.0f : 0.0f) != 0.0f;
            }
            void operator()(const char* a_section, const char* a_key, float& a_value, float a_min, float a_max) const
            {
                a_value = std::clamp(Number(a_section, a_key, a_value), a_min, a_max);
            }
            void operator()(const char* a_section, const char* a_key, int& a_value, int a_min, int a_max) const
            {
                a_value = std::clamp(static_cast<int>(Number(a_section, a_key, static_cast<float>(a_value))), a_min, a_max);
            }
            void operator()(const char* a_section, const char* a_key, std::uint32_t& a_value) const
            {
                a_value = static_cast<std::uint32_t>(std::max(Number(a_section, a_key, static_cast<float>(a_value)), 0.0f));
            }
            void operator()(const char* a_section, const char* a_key, std::string& a_value) const
            {
                if (const auto text = Find(a_section, a_key)) {
                    a_value = *text;
                }
            }
        };

        // every setting gathered, then the user ini written whole in one go
        struct Writer
        {
            std::vector<std::pair<std::string, std::string>> lines;  // section, "key=value"

            void Add(const char* a_section, const char* a_key, std::string a_value) { lines.emplace_back(a_section, std::format("{}={}", a_key, a_value)); }

            void operator()(const char* a_section, const char* a_key, bool& a_value) { Add(a_section, a_key, a_value ? "1" : "0"); }
            void operator()(const char* a_section, const char* a_key, float& a_value, float, float) { Add(a_section, a_key, std::format("{:g}", a_value)); }
            void operator()(const char* a_section, const char* a_key, int& a_value, int, int) { Add(a_section, a_key, std::to_string(a_value)); }
            void operator()(const char* a_section, const char* a_key, std::uint32_t& a_value) { Add(a_section, a_key, std::to_string(a_value)); }
            void operator()(const char* a_section, const char* a_key, std::string& a_value) { Add(a_section, a_key, a_value); }

            std::string Text() const
            {
                std::string text;
                std::vector<std::string> sections;
                for (const auto& [section, line] : lines) {
                    if (std::ranges::find(sections, section) == sections.end()) {
                        sections.push_back(section);
                    }
                }
                for (const auto& section : sections) {
                    text += std::format("\n[{}]\n", section);
                    for (const auto& [s, line] : lines) {
                        if (s == section) {
                            text += line + '\n';
                        }
                    }
                }
                return text;
            }

            void Write() const
            {
                const std::string text = "; Detailed MiniMap - your settings (the in-game menu writes this file; it overrides DetailedMiniMap.ini)\n" + Text();
                const auto        path = IniPath("DetailedMiniMap_User.ini");
                std::ofstream file(path, std::ios::binary | std::ios::trunc);
                if (!file || !file.write(text.data(), static_cast<std::streamsize>(text.size()))) {
                    logger::warn("ini: {} could not be written", path.string());
                }
            }
        };

        template <class F>
        void Each(F&& a_f, MapSettings& m)
        {
            a_f("Map", "Enabled", m.enabled);
            a_f("Map", "ShowWhere", m.showWhere, 0, 2);
            a_f("Map", "ToggleKey", m.toggleKey);
            a_f("Map", "ToggleMod", m.toggleMod);
            a_f("Map", "ToggleKeyPad", m.toggleKeyPad);
            a_f("Map", "ToggleModPad", m.toggleModPad);
            a_f("Map", "ToggleHold", m.toggleHold);
            a_f("Map", "Visible", m.visible);
            a_f("Map", "Language", m.language, -1, Lang::kLanguages - 1);
            a_f("Map", "MinimapSize", m.minimapSize, 100.0f, 600.0f);
            a_f("Map", "MinimapRange", m.minimapRange, 300.0f, 12000.0f);
            a_f("Map", "MinimapRangeInside", m.minimapRangeInside, 300.0f, 12000.0f);
            a_f("Map", "MinimapTilt", m.minimapTilt, 20.0f, 90.0f);
            a_f("Map", "NorthUp", m.northUp);
            a_f("Map", "Compass", m.compass);
            a_f("Map", "CompassSize", m.compassSize, 0.5f, 2.5f);
            a_f("Map", "LegendOpen", m.legendOpen);
            a_f("Map", "LegendGroup", m.legendGroup, -1, static_cast<int>(Icons::kGroups) - 1);
            a_f("Map", "DynamicZoom", m.dynamicZoom);
            a_f("Map", "DynamicZoomStrength", m.dynamicZoomStrength, 0.25f, 2.0f);
            a_f("Map", "DetectOnly", m.detectOnly, 0, 2);
            a_f("Map", "DetectFighting", m.detectFighting);
            a_f("Map", "MinimapRound", m.minimapRound);
            a_f("Map", "MinimapCorner", m.minimapCorner, 0.0f, 150.0f);
            a_f("Map", "MinimapFrame", m.minimapFrame);
            a_f("Map", "PointerCamera", m.pointerCamera);
            a_f("Map", "ZoneName", m.zoneName);
            a_f("Map", "ShowCleared", m.showCleared);
            a_f("Map", "HideInCombat", m.hideInCombat);
            a_f("Map", "MinimapApart", m.minimapApart);
            a_f("Map", "ZoneAbove", m.zoneAbove);
            a_f("Map", "ZoneSize", m.zoneSize, 10.0f, 48.0f);
            a_f("Map", "ZoneR", m.zoneColor[0], 0.0f, 1.0f);
            a_f("Map", "ZoneG", m.zoneColor[1], 0.0f, 1.0f);
            a_f("Map", "ZoneB", m.zoneColor[2], 0.0f, 1.0f);
            a_f("Map", "Anchor", m.anchor, 0, 4);
            a_f("Map", "OffsetX", m.offsetX, -2000.0f, 2000.0f);
            a_f("Map", "OffsetY", m.offsetY, -2000.0f, 2000.0f);
            a_f("Map", "IconSize", m.iconSize, 0.4f, 3.0f);
            a_f("Map", "IconFadeIn", m.iconFadeIn, 0.0f, 3.0f);
            a_f("Map", "IconFadeOut", m.iconFadeOut, 0.0f, 3.0f);
            a_f("Map", "IconRange", m.iconRange, 0.0f, 20000.0f);
            a_f("Map", "LootHeight", m.lootHeight, 0.0f, 2000.0f);
            a_f("Map", "MinimapOpacity", m.minimapOpacity, 0.1f, 1.0f);
            a_f("Map", "Backdrop", m.backdrop, 0.0f, 1.0f);
            a_f("Map", "HideEmpty", m.hideEmpty);
            a_f("Map", "HideSearched", m.hideSearched);
            a_f("Map", "TakenIsSearched", m.takenIsSearched);
            a_f("Map", "GroupIcons", m.groupIcons);
            for (std::size_t i = 0; i < Icons::kCount + Categories::Count(); ++i) {
                const std::string key = std::string("Show_") + Icons::File(static_cast<Icons::Kind>(i));
                a_f("Icons", key.c_str(), m.show[i]);
            }
            a_f("Map", "Cut", m.cut);
            a_f("Map", "CutHeight", m.cutHeight, 80.0f, 2000.0f);
            a_f("Map", "CutUnderground", m.cutUnderground);
            a_f("Map", "CutOutside", m.cutOutside);
            a_f("Map", "CutHeightOutside", m.cutHeightOutside, 200.0f, 5000.0f);
            a_f("Map", "QuestBeam", m.questBeam);
            a_f("Map", "BeamNearest", m.beamNearest);
            a_f("Map", "DestinationBeam", m.destinationBeam);
            a_f("Map", "BeamKey", m.beamKey);
            a_f("Map", "BeamMod", m.beamMod);
            a_f("Map", "BeamKeyPad", m.beamKeyPad);
            a_f("Map", "BeamModPad", m.beamModPad);
            a_f("Map", "LocalMap", m.localMap);
            a_f("Map", "LocalMapKey", m.localMapKey);
            a_f("Map", "LocalMapMod", m.localMapMod);
            a_f("Map", "LocalMapKeyPad", m.localMapKeyPad);
            a_f("Map", "LocalMapModPad", m.localMapModPad);
            a_f("Map", "LocalMapHold", m.localMapHold);
            a_f("Map", "RotateInvertX", m.rotateInvertX);
            a_f("Map", "RotateInvertY", m.rotateInvertY);
            a_f("Map", "RotateSpeed", m.rotateSpeed, 0.2f, 3.0f);
            a_f("Map", "RememberView", m.rememberView);
            a_f("Map", "LocalRange", m.localRange, 0.0f, 20000.0f);
            a_f("Map", "LocalRangeInside", m.localRangeInside, 0.0f, 20000.0f);
            a_f("Map", "LocalYaw", m.localYaw, -3.2f, 3.2f);
            a_f("Map", "LocalTilt", m.localTilt, 0.0f, 3.2f);
            a_f("Map", "MarkKey", m.markKey);
            a_f("Map", "MarkMod", m.markMod);
            a_f("Map", "MarkKeyPad", m.markKeyPad);
            a_f("Map", "MarkModPad", m.markModPad);
            a_f("Map", "FavMode", m.favMode, 0, 2);
            a_f("Map", "FavNature", m.favNature);
            a_f("Map", "FavItems", m.favItems);
            a_f("Map", "Favourites", m.favourites);
            a_f("Map", "FavKey", m.favKey);
            a_f("Map", "FavMod", m.favMod);
            a_f("Map", "FavKeyPad", m.favKeyPad);
            a_f("Map", "FavModPad", m.favModPad);
            a_f("Map", "Teleport", m.teleport);
            a_f("Map", "TeleKey", m.teleKey);
            a_f("Map", "TeleMod", m.teleMod);
            a_f("Map", "TeleKeyPad", m.teleKeyPad);
            a_f("Map", "TeleModPad", m.teleModPad);
            a_f("Map", "Trail", m.trail);
            a_f("Map", "TrailLength", m.trailLength, 2000.0f, 150000.0f);
            a_f("Map", "NeedItem", m.needItem);
            a_f("Map", "NeedItemID", m.needItemId);
            a_f("Map", "NeedMapMod", m.needMapMod);
            a_f("Map", "NeedPerk", m.needPerk);
            a_f("Map", "NeedPerkID", m.needPerkId);
            a_f("Map", "ZoomInKey", m.zoomInKey);
            a_f("Map", "ZoomInMod", m.zoomInMod);
            a_f("Map", "ZoomInKeyPad", m.zoomInKeyPad);
            a_f("Map", "ZoomInModPad", m.zoomInModPad);
            a_f("Map", "ZoomOutKey", m.zoomOutKey);
            a_f("Map", "ZoomOutMod", m.zoomOutMod);
            a_f("Map", "ZoomOutKeyPad", m.zoomOutKeyPad);
            a_f("Map", "ZoomOutModPad", m.zoomOutModPad);
            a_f("Map", "Fog", m.fog);
            a_f("Map", "FogMinimap", m.fogMinimap);
            a_f("Map", "FogLocal", m.fogLocal);
            a_f("Map", "FogRadius", m.fogRadius, 500.0f, 10000.0f);
            a_f("Map", "FogRadiusInside", m.fogRadiusInside, 200.0f, 5000.0f);
            a_f("Map", "FogHideIcons", m.fogHideIcons);
            a_f("Map", "DebugLog", m.debugLog);
            a_f("Map", "DebugColours", m.debugColours);
            a_f("Map", "PadBinds", m.padBinds);
            a_f("Map", "PadBinds2", m.padBinds2);

            auto& l = m.look;
            a_f("MapLook", "Grid", l.grid);
            a_f("MapLook", "GridSize", l.gridSize, 16.0f, 2048.0f);
            a_f("MapLook", "Contours", l.contours);
            a_f("MapLook", "ContourStep", l.contourStep, 8.0f, 1024.0f);
            a_f("MapLook", "LineStrength", l.lineStrength, 0.0f, 4.0f);
            a_f("MapLook", "GroundOpacity", l.groundOpacity, 0.0f, 1.0f);
            a_f("MapLook", "GeometryOpacity", l.geometryOpacity, 0.0f, 1.0f);
            a_f("MapLook", "DepthShade", l.depthShade, 0.0f, 1.0f);
            a_f("MapLook", "FadeTime", l.fadeTime, 0.0f, 5.0f);
            a_f("MapLook", "Roads", l.roads);
            a_f("MapLook", "RoadWidth", l.roadWidth, 1.0f, 3.0f);
            a_f("MapLook", "Water", l.water);
            a_f("MapLook", "SeeUnderwater", l.seeUnderwater);
            a_f("MapLook", "DistantLand", l.distant);
            a_f("MapLook", "HighQuality", l.highQuality);
            a_f("MapLook", "LiveShadows", l.liveSun);
            a_f("MapLook", "Shadows", l.shadows, 0.0f, 1.5f);
            a_f("MapLook", "Smooth", l.smooth);
            a_f("MapLook", "Materials", l.materials);
            a_f("MapLook", "Trees", l.trees);
            a_f("MapLook", "DistantTrees", l.farTrees);
            a_f("MapLook", "Plants", l.plants);
            a_f("MapLook", "Grass", l.grass);
            a_f("MapLook", "LeafOpacity", l.leafOpacity, 0.0f, 1.0f);
            a_f("MapLook", "IconStyle", l.iconStyle);
            a_f("MapLook", "FrameStyle", l.frameStyle);
            a_f("MapLook", "FrameOpacity", l.frameOpacity, 0.0f, 1.0f);
            a_f("MapLook", "IconOpacity", l.iconOpacity, 0.05f, 1.0f);
            a_f("MapLook", "BeamWidth", l.beamWidth, 0.5f, 3.0f);
            a_f("MapLook", "BeamOpacity", l.beamOpacity, 0.0f, 1.0f);
            a_f("MapLook", "BeamColours", l.beamColours);
            a_f("MapLook", "FogOpacity", l.fogOpacity, 0.1f, 1.0f);
            a_f("MapLook", "FogFade", l.fogFade, 0.0f, 3.0f);
            a_f("MapLook", "FogNoise", l.fogNoise, 0.0f, 2.0f);
            a_f("MapLook", "LegendOpacity", l.legendOpacity, 0.0f, 1.0f);
            static const std::string channels[] = { "R", "G", "B" };
            for (int i = 0; i < 3; ++i) {
                const auto& c = channels[i];
                a_f("MapLook", ("Frame" + c).c_str(), l.frameColor[i], 0.0f, 1.0f);
                a_f("MapLook", ("Beam" + c).c_str(), l.beamColor[i], 0.0f, 1.0f);
                a_f("MapLook", ("Destination" + c).c_str(), l.destinationColor[i], 0.0f, 1.0f);
                a_f("MapLook", ("Fog" + c).c_str(), l.fogColor[i], 0.0f, 1.0f);
                a_f("MapLook", ("Trail" + c).c_str(), l.trailColor[i], 0.0f, 1.0f);
                a_f("MapLook", ("Fav" + c).c_str(), l.favColor[i], 0.0f, 1.0f);
                a_f("MapLook", ("Legend" + c).c_str(), l.legendColor[i], 0.0f, 1.0f);
                a_f("MapLook", ("LegendButton" + c).c_str(), l.legendButton[i], 0.0f, 1.0f);
                a_f("MapLook", ("LegendText" + c).c_str(), l.legendText[i], 0.0f, 1.0f);
                a_f("MapLook", ("LegendSwitch" + c).c_str(), l.legendSwitch[i], 0.0f, 1.0f);
            }
        }
    }

    MapSettings& Map()
    {
        return map;
    }

    void Load()
    {
        for (std::size_t i = 0; i < Categories::Count(); ++i) {  // the player's own as their files say
            map.show[Icons::kCount + i] = Categories::Shown(i);
        }
        Each(Reader{ true }, map);
        // an ini from before the gamepad had binds of its own: the defaults where it has none (once - unbound later
        // stays unbound)
        const MapSettings                                d;
        const std::pair<std::uint32_t*, std::uint32_t*> slots[] = { { &map.toggleKeyPad, &map.toggleModPad }, { &map.beamKeyPad, &map.beamModPad },
            { &map.localMapKeyPad, &map.localMapModPad }, { &map.zoomInKeyPad, &map.zoomInModPad },
            { &map.zoomOutKeyPad, &map.zoomOutModPad } };
        const std::pair<std::uint32_t, std::uint32_t>   wanted[] = { { d.toggleKeyPad, d.toggleModPad }, { d.beamKeyPad, d.beamModPad },
            { d.localMapKeyPad, d.localMapModPad }, { d.zoomInKeyPad, d.zoomInModPad }, { d.zoomOutKeyPad, d.zoomOutModPad } };
        if (!map.padBinds) {
            for (std::size_t i = 0; i < std::size(slots); ++i) {
                if (*slots[i].first == 0) {
                    *slots[i].first = wanted[i].first;
                    *slots[i].second = wanted[i].second;
                }
            }
            map.padBinds = true;
            Save();
        }
        // the gamepad's defaults moved off the buttons the game uses (D-pad down held with one): an ini still on the old
        // ones (the D-pad, the triggers alone) takes the new (once - what was bound by hand stays)
        if (!map.padBinds2) {
            const std::uint32_t old[] = { 269, 266, 268, 281, 280 };
            for (std::size_t i = 0; i < std::size(slots); ++i) {
                if (*slots[i].first == old[i] && *slots[i].second == 0) {
                    *slots[i].first = wanted[i].first;
                    *slots[i].second = wanted[i].second;
                }
            }
            map.padBinds2 = true;
            Save();
        }
        ApplyLog();
    }

    namespace
    {
        std::mutex textLock;  // the item's id: the menu writes it, the game reads it
    }

    void Save()
    {
        static std::mutex lock;  // the menu and the keys both save: one at a time
        std::scoped_lock  guard(lock);
        std::scoped_lock  text(textLock);
        Writer            writer;
        Each(writer, map);
        writer.Write();
        ApplyLog();
    }

    // the defaults: built in, then the shipped DetailedMiniMap.ini over them (not the user's own)
    namespace
    {
        MapSettings Defaults()
        {
            MapSettings d;
            for (std::size_t i = 0; i < Categories::Count(); ++i) {  // the player's own as their files say
                d.show[Icons::kCount + i] = Categories::Shown(i);
            }
            Each(Reader{ false }, d);
            return d;
        }
    }

    void Reset(const std::function<void(MapSettings&, const MapSettings&)>& a_copy)
    {
        const auto d = Defaults();
        {
            std::scoped_lock text(textLock);
            a_copy(map, d);
        }
        Save();
    }

    std::string NeedItemId()
    {
        std::scoped_lock guard(textLock);
        return map.needItemId;
    }

    void SetNeedItemId(std::string a_id)
    {
        {
            std::scoped_lock guard(textLock);
            map.needItemId = std::move(a_id);
        }
        Save();
    }

    std::string NeedPerkId()
    {
        std::scoped_lock guard(textLock);
        return map.needPerkId;
    }

    void SetNeedPerkId(std::string a_id)
    {
        {
            std::scoped_lock guard(textLock);
            map.needPerkId = std::move(a_id);
        }
        Save();
    }

    std::string Favourites()
    {
        std::scoped_lock guard(textLock);
        return map.favourites;
    }

    void SetFavourites(std::string a_ids)
    {
        {
            std::scoped_lock guard(textLock);
            map.favourites = std::move(a_ids);
        }
        Save();
    }

    // ---- presets: every setting but what is the player's own (the keys, the language, the item the map needs, the
    // map shown or not, the detailed log)
    namespace
    {
        std::filesystem::path PresetFolder()
        {
            return IniPath("DetailedMiniMap") / "Presets";
        }

        std::filesystem::path Utf8Path(const std::string& a_s)
        {
            return std::filesystem::path(std::u8string(a_s.begin(), a_s.end()));
        }

        // a name safe as a file's: letters, digits, spaces and a few marks
        std::string FileName(const std::string& a_name)
        {
            std::string out;
            for (const char c : a_name) {
                const auto u = static_cast<unsigned char>(c);
                if (u >= 0x80 || std::isalnum(u) || c == ' ' || c == '-' || c == '_' || c == '(' || c == ')' || c == '.') {
                    out += c;
                }
            }
            return Trim(out);
        }

        bool Personal(std::string_view a_key)
        {
            const auto key = Lower(a_key);
            return key == "language" || key == "visible" || key == "legendopen" || key == "debuglog" || key == "debugcolours" || key == "padbinds" || key == "padbinds2" || key == "needitem" || key == "needitemid" || key == "needmapmod" || key == "favourites" || key == "needperk" || key == "needperkid" || key == "localrange" || key == "localrangeinside" || key == "localyaw" || key == "localtilt" || key.ends_with("key") ||
                   key.ends_with("mod") || key.ends_with("keypad") || key.ends_with("modpad");
        }

        // the settings a preset holds, read from its file or written to it
        template <class F>
        struct Shared
        {
            F& f;
            template <class... A>
            void operator()(const char* a_section, const char* a_key, A&&... a_rest)
            {
                if (!Personal(a_key)) {
                    f(a_section, a_key, std::forward<A>(a_rest)...);
                }
            }
        };
    }

    bool IsDefaultPreset(std::string_view a_name)
    {
        return a_name.size() == kDefaultPreset.size() && _strnicmp(a_name.data(), kDefaultPreset.data(), a_name.size()) == 0;
    }

    std::vector<std::string> Presets()
    {
        std::vector<std::string> out;
        out.emplace_back(kDefaultPreset);  // the defaults, always first (not a file)
        std::error_code          error;
        for (const auto& entry : std::filesystem::directory_iterator(PresetFolder(), error)) {
            if (entry.is_regular_file() && Lower(entry.path().extension().string()) == ".ini") {
                const auto name = entry.path().stem().u8string();
                if (IsDefaultPreset(std::string(reinterpret_cast<const char*>(name.c_str()), name.size()))) {
                    continue;  // a file named so: the built-in one stands
                }
                out.emplace_back(reinterpret_cast<const char*>(name.c_str()), name.size());
            }
        }
        std::ranges::sort(out.begin() + 1, out.end(), [](const std::string& a, const std::string& b) { return Lower(a) < Lower(b); });
        return out;
    }

    bool SavePreset(const std::string& a_name)
    {
        const auto name = FileName(a_name);
        if (name.empty() || IsDefaultPreset(name)) {
            return false;
        }
        Writer writer;
        {
            std::scoped_lock text(textLock);
            Shared<Writer>   shared{ writer };
            Each(shared, map);
        }
        std::error_code error;
        std::filesystem::create_directories(PresetFolder(), error);
        const auto    path = PresetFolder() / Utf8Path(name + ".ini");
        const auto    text = std::format("; Detailed MiniMap preset '{}' (the in-game menu writes this file)\n", name) + writer.Text();
        std::ofstream file(path, std::ios::binary | std::ios::trunc);
        const bool    ok = file && file.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!ok) {
            logger::warn("presets: {} could not be written", path.string());
        }
        return ok;
    }

    bool LoadPreset(const std::string& a_name)
    {
        const auto path = PresetFolder() / Utf8Path(FileName(a_name) + ".ini");
        if (!IsDefaultPreset(a_name) && !std::filesystem::exists(path)) {
            return false;
        }
        // the defaults first (what the preset does not set is as shipped), the player's own kept, the preset over them
        MapSettings next = Defaults();
        {
            MapSettings current;
            {
                std::scoped_lock text(textLock);
                current = map;
            }
            Writer own;
            Each(own, current);
            Ini mine;
            for (const auto& [section, line] : own.lines) {
                const auto eq = line.find('=');
                if (Personal(std::string_view(line).substr(0, eq))) {
                    mine[Lower(section) + '\n' + Lower(line.substr(0, eq))] = line.substr(eq + 1);
                }
            }
            Reader keep;
            keep.files.push_back(std::move(mine));
            Each(keep, next);
            next.needItemId = current.needItemId;
            next.needPerkId = current.needPerkId;
            next.favourites = current.favourites;
            next.padBinds = current.padBinds;  // given once: not again over what was unbound since
            next.padBinds2 = current.padBinds2;
        }
        if (!IsDefaultPreset(a_name)) {  // the Default one: the defaults alone
            Reader preset;
            preset.files.push_back(ReadIniAt(path));
            Shared<Reader> shared{ preset };
            Each(shared, next);
        }
        {
            std::scoped_lock text(textLock);
            map = next;
        }
        Save();
        return true;
    }

    bool DeletePreset(const std::string& a_name)
    {
        if (IsDefaultPreset(a_name)) {
            return false;
        }
        std::error_code error;
        return std::filesystem::remove(PresetFolder() / Utf8Path(FileName(a_name) + ".ini"), error);
    }

    std::string KeyName(std::uint32_t a_key)
    {
        static const std::unordered_map<std::uint32_t, const char*> names{
            { 1, "Esc" }, { 2, "1" }, { 3, "2" }, { 4, "3" }, { 5, "4" }, { 6, "5" }, { 7, "6" }, { 8, "7" }, { 9, "8" },
            { 10, "9" }, { 11, "0" }, { 12, "-" }, { 13, "=" }, { 14, "Backspace" }, { 15, "Tab" }, { 16, "Q" },
            { 17, "W" }, { 18, "E" }, { 19, "R" }, { 20, "T" }, { 21, "Y" }, { 22, "U" }, { 23, "I" }, { 24, "O" },
            { 25, "P" }, { 26, "[" }, { 27, "]" }, { 28, "Enter" }, { 29, "Left Ctrl" }, { 30, "A" }, { 31, "S" },
            { 32, "D" }, { 33, "F" }, { 34, "G" }, { 35, "H" }, { 36, "J" }, { 37, "K" }, { 38, "L" }, { 39, ";" },
            { 40, "'" }, { 41, "`" }, { 42, "Left Shift" }, { 43, "\\" }, { 44, "Z" }, { 45, "X" }, { 46, "C" },
            { 47, "V" }, { 48, "B" }, { 49, "N" }, { 50, "M" }, { 51, "," }, { 52, "." }, { 53, "/" },
            { 54, "Right Shift" }, { 55, "Num *" }, { 56, "Left Alt" }, { 57, "Space" }, { 58, "Caps Lock" },
            { 59, "F1" }, { 60, "F2" }, { 61, "F3" }, { 62, "F4" }, { 63, "F5" }, { 64, "F6" }, { 65, "F7" },
            { 66, "F8" }, { 67, "F9" }, { 68, "F10" }, { 69, "Num Lock" }, { 70, "Scroll Lock" }, { 71, "Num 7" },
            { 72, "Num 8" }, { 73, "Num 9" }, { 74, "Num -" }, { 75, "Num 4" }, { 76, "Num 5" }, { 77, "Num 6" },
            { 78, "Num +" }, { 79, "Num 1" }, { 80, "Num 2" }, { 81, "Num 3" }, { 82, "Num 0" }, { 83, "Num ." },
            { 87, "F11" }, { 88, "F12" }, { 156, "Num Enter" }, { 157, "Right Ctrl" }, { 181, "Num /" },
            { 184, "Right Alt" }, { 199, "Home" }, { 200, "Up" }, { 201, "Page Up" }, { 203, "Left" },
            { 205, "Right" }, { 207, "End" }, { 208, "Down" }, { 209, "Page Down" }, { 210, "Insert" },
            { 211, "Delete" }
        };
        // the mouse from 256, the gamepad from 266 (as SKSE counts them)
        static constexpr const char* kMouse[] = { "Mouse Left", "Mouse Right", "Mouse Middle", "Mouse 4", "Mouse 5", "Mouse 6", "Mouse 7", "Mouse 8", "Wheel Up", "Wheel Down" };
        static constexpr const char* kPad[] = { "Dpad Up", "Dpad Down", "Dpad Left", "Dpad Right", "Start", "Back", "LS", "RS", "LB", "RB", "A", "B", "X", "Y", "LT", "RT" };
        if (a_key == 0) {
            return Lang::T(Lang::S::KeyNone);
        }
        if (a_key >= 256 && a_key < 256 + std::size(kMouse)) {
            return kMouse[a_key - 256];
        }
        if (a_key >= 266 && a_key < 266 + std::size(kPad)) {
            return kPad[a_key - 266];
        }
        const auto it = names.find(a_key);
        return it != names.end() ? it->second : std::format("#{}", a_key);
    }

    std::string BindName(std::uint32_t a_key, std::uint32_t a_mod)
    {
        return a_key != 0 && a_mod != 0 ? std::format("{} + {}", KeyName(a_mod), KeyName(a_key)) : KeyName(a_key);
    }
}
