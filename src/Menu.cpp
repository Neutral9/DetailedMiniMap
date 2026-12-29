#include "Menu.h"

#include "Favourites.h"
#include "Icons.h"
#include "Fog.h"
#include "Lang.h"
#include "MapMesh.h"
#include "MiniMap.h"
#include "Settings.h"
#include "Trail.h"

// third-party header: deprecated <codecvt>, mixed enums and so on - not our warnings
#define _SILENCE_CXX17_CODECVT_HEADER_DEPRECATION_WARNING
#pragma warning(push, 0)
#include <SKSEMenuFramework.h>
#pragma warning(pop)

namespace ImGui = ImGuiMCP;

namespace Menu
{
    namespace
    {
        void NameTabs();  // below: the tabs in the menu's language

        // the value applies live while dragging, the file is written once the slider is let go
        void SaveAfterEdit()
        {
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                Settings::Save();
            }
        }

        void Check(const char* a_label, bool& a_value)
        {
            if (ImGui::Checkbox(a_label, &a_value)) {
                Settings::Save();
            }
        }

        // "label: [key | gamepad key]" - a click waits for the next key press, a combination if another key is held then
        // (Esc cancels); a gamepad key goes into the gamepad's bind, any other into the keyboard's - both work
        void KeyButton(const char* a_label, float a_column, std::uint32_t& a_key, std::uint32_t& a_mod, std::uint32_t& a_padKey, std::uint32_t& a_padMod, const char* a_id)
        {
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%s", a_label);
            ImGui::SameLine(a_column);
            const bool waiting = MiniMap::IsCapturing(&a_key);
            std::string label;
            if (waiting) {
                label = Lang::T(Lang::S::PressKey);
            } else if (a_key != 0 && a_padKey != 0) {
                label = std::format("{}  |  {}", Settings::BindName(a_key, a_mod), Settings::BindName(a_padKey, a_padMod));
            } else {
                label = a_padKey != 0 ? Settings::BindName(a_padKey, a_padMod) : Settings::BindName(a_key, a_mod);
            }
            // as wide as its text needs (360 at least: the buttons line up)
            const float width = std::max(360.0f, ImGui::CalcTextSize(label.c_str()).x + 24.0f);
            if (ImGui::Button(std::format("{}###{}", label, a_id).c_str(), ImGui::ImVec2{ width, 0.0f })) {
                // a second click: no longer waiting, the binds as they were
                waiting ? MiniMap::StartCapture(nullptr, nullptr) : MiniMap::StartCapture(&a_key, &a_mod, &a_padKey, &a_padMod);
            }
            // no key at all, on either device: the action off
            ImGui::SameLine();
            ImGui::BeginDisabled(a_key == 0 && a_padKey == 0 && !waiting);
            if (ImGui::Button(std::format("{}###unbind{}", Lang::T(Lang::S::Unbind), a_id).c_str())) {
                MiniMap::StartCapture(nullptr, nullptr);
                a_key = a_mod = a_padKey = a_padMod = 0;
                Settings::Save();
            }
            ImGui::EndDisabled();
        }

        void Color(const char* a_label, float* a_rgb)
        {
            if (ImGui::ColorEdit3(a_label, a_rgb)) {
                Settings::Save();
            }
        }

        // a slider in the menu's language: the value applies live, the file is written once it is let go
        void Slider(Lang::S a_text, float& a_value, float a_min, float a_max, const char* a_format, bool a_log = false)
        {
            ImGui::SliderFloat(Lang::L(a_text).c_str(), &a_value, a_min, a_max, a_format, a_log ? ImGui::ImGuiSliderFlags_Logarithmic : 0);
            SaveAfterEdit();
        }


        // presets: every setting but the keys, the language and the item the map needs - chosen from the list, loaded,
        // saved over, deleted, or saved under a new name
        // the preset picked in the list (everything reset: the Default one, what the settings then are)
        std::string chosen;

        void Presets()
        {
            using Lang::S;
            static std::vector<std::string> list;
            static char                     name[96] = {};
            static bool                     looked = false;
            if (!looked || ImGui::IsWindowAppearing()) {
                list = Settings::Presets();
                looked = true;
            }
            ImGui::SeparatorText(Lang::T(S::SecPresets));
            if (ImGui::BeginCombo(Lang::L(S::SecPresets).c_str(), chosen.empty() ? Lang::T(S::PresetNone) : chosen.c_str())) {
                for (const auto& p : list) {
                    if (ImGui::Selectable(p.c_str(), p == chosen)) {
                        chosen = p;
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::BeginDisabled(chosen.empty());
            if (ImGui::Button(Lang::L(S::PresetLoad).c_str())) {
                MiniMap::StartCapture(nullptr, nullptr);
                Settings::LoadPreset(chosen);
                Icons::UseStyle(Settings::Map().look.iconStyle);
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(Settings::IsDefaultPreset(chosen));  // the Default one is the defaults: never written over, never deleted
            if (ImGui::Button(Lang::L(S::PresetSave).c_str())) {
                Settings::SavePreset(chosen);
            }
            ImGui::SameLine();
            if (ImGui::Button(Lang::L(S::PresetDelete).c_str())) {
                Settings::DeletePreset(chosen);
                chosen.clear();
                list = Settings::Presets();
            }
            ImGui::EndDisabled();
            ImGui::EndDisabled();
            ImGui::InputText(Lang::L(S::PresetName).c_str(), name, sizeof(name));
            ImGui::SameLine();
            ImGui::BeginDisabled(!*name || Settings::IsDefaultPreset(name));
            if (ImGui::Button(Lang::L(S::PresetSaveAs).c_str()) && Settings::SavePreset(name)) {
                list = Settings::Presets();
                for (const auto& p : list) {
                    if (_stricmp(p.c_str(), name) == 0) {
                        chosen = p;
                    }
                }
                *name = 0;
            }
            ImGui::EndDisabled();
        }

        // the settings that belong to another one: set in under it
        struct Under
        {
            Under() { ImGui::Indent(24.0f); }
            ~Under() { ImGui::Unindent(24.0f); }
        };

        // a setting that needs a form: its box, under it the form's id typed and what it finds
        struct FormBox
        {
            char                       text[256] = {};
            bool                       editing = false;
            std::string                lookedFor = "\n";  // what the line under it was found for (nothing yet)
            std::optional<std::string> found;

            void Draw(bool& a_on, Lang::S a_label, Lang::S a_idLabel, Lang::S a_found, Lang::S a_missing, std::string (*a_get)(), void (*a_set)(std::string), std::optional<std::string> (*a_name)(std::string_view))
            {
                Check(Lang::L(a_label).c_str(), a_on);
                if (!editing) {  // as saved (a reset changes it too)
                    const auto id = a_get();
                    strncpy_s(text, id.c_str(), _TRUNCATE);
                }
                const Under under;
                ImGui::BeginDisabled(!a_on);
                if (ImGui::InputText(Lang::L(a_idLabel).c_str(), text, sizeof(text))) {
                    a_set(text);
                }
                editing = ImGui::IsItemActive();
                if (a_on && *text) {
                    if (lookedFor != text) {
                        lookedFor = text;
                        found = a_name(lookedFor);
                    }
                    if (found) {
                        ImGui::TextColored(ImGui::ImVec4{ 0.45f, 0.85f, 0.45f, 1.0f }, "%s %s", Lang::T(a_found), found->c_str());
                    } else {
                        ImGui::TextColored(ImGui::ImVec4{ 0.95f, 0.45f, 0.35f, 1.0f }, "%s", Lang::T(a_missing));
                    }
                }
                ImGui::EndDisabled();
            }
        };

        // a page of the menu: its widgets as wide as each other (the names beside them, however long, in sight), under them
        // the button that puts this page's settings - those a_reset copies - back to the defaults
        template <class Body, class Reset>
        void Page(Body&& a_body, Reset&& a_reset)
        {
            ImGui::PushItemWidth(std::clamp(ImGui::GetContentRegionAvail().x * 0.4f, 160.0f, 420.0f));
            a_body(Settings::Map(), Settings::Map().look);
            ImGui::PopItemWidth();
            ImGui::Spacing();
            ImGui::Separator();
            if (ImGui::Button(Lang::L(Lang::S::ResetMap).c_str())) {
                MiniMap::StartCapture(nullptr, nullptr);  // a bind being waited for: no more
                Settings::Reset(a_reset);
                Icons::UseStyle(Settings::Map().look.iconStyle);
            }
        }

        // a button that asks once: true on a second click within a few seconds
        bool SureButton(Lang::S a_text, Lang::S a_confirm, const char* a_id, std::chrono::steady_clock::time_point& a_asked)
        {
            const bool asking = std::chrono::steady_clock::now() - a_asked < std::chrono::seconds(4);
            if (!ImGui::Button(std::format("{}###{}", Lang::T(asking ? a_confirm : a_text), a_id).c_str())) {
                return false;
            }
            a_asked = asking ? std::chrono::steady_clock::time_point{} : std::chrono::steady_clock::now();
            return asking;
        }

        // the tabs renamed outside the menu's own drawing (on the main thread)
        void RenameTabsSoon()
        {
            if (const auto tasks = SKSE::GetTaskInterface()) {
                tasks->AddTask([] { NameTabs(); });
            }
        }

        using Set = Settings::MapSettings;
        using Look = Settings::MapSettings::Look;

        void Copy(float (&a_to)[3], const float (&a_from)[3])
        {
            std::copy(std::begin(a_from), std::end(a_from), a_to);
        }

        // ---- the pages, by what they are about: everything of one thing on one page, the keys on their own

        // the map on or off, the language, the presets, when there is a map at all, the diagnostics
        void __stdcall RenderGeneral()
        {
            using Lang::S;
            Page(
                [](Set& m, Look&) {
                    ImGui::TextWrapped("%s", Lang::T(S::Intro));
                    ImGui::Spacing();
                    Check(Lang::L(S::Enabled).c_str(), m.enabled);
                    {
                        // the game's language first, then every language by its English name, A to Z (as Hotkey Atlas has them)
                        static constexpr const char* kNames[] = { "Game language", "Chinese", "English", "French", "German", "Italian", "Japanese", "Polish", "Russian", "Spanish" };
                        static constexpr int         kOrder[] = { -1, 7, 1, 2, 4, 3, 8, 6, 0, 5 };  // Lang's index of each (zh, en, fr, de, it, ja, pl, ru, es)
                        int current = 0;
                        for (int i = 0; i < static_cast<int>(std::size(kOrder)); ++i) {
                            if (kOrder[i] == (m.language >= 0 && m.language < Lang::kLanguages ? m.language : -1)) {
                                current = i;
                            }
                        }
                        if (ImGui::Combo(Lang::L(S::Language).c_str(), &current, kNames, static_cast<int>(std::size(kNames)))) {
                            m.language = kOrder[current];
                            Settings::Save();
                            RenameTabsSoon();
                        }
                    }
                    Presets();

                    ImGui::SeparatorText(Lang::T(S::SecWhen));
                    // the map only with an item in the inventory: its EditorID (or Plugin.esp|0x800) typed under the box
                    static FormBox item;
                    item.Draw(m.needItem, S::NeedItem, S::NeedItemId, S::ItemFound, S::ItemNotFound, Settings::NeedItemId, Settings::SetNeedItemId, MiniMap::ItemName);
                    // Helps To Have A Map: one of its maps for where the character is (as its own map menu asks); off without it
                    {
                        const bool loaded = MiniMap::MapModLoaded();
                        ImGui::BeginDisabled(!loaded);
                        Check(Lang::L(S::NeedMapMod).c_str(), m.needMapMod);
                        ImGui::EndDisabled();
                        if (!loaded) {
                            ImGui::SameLine();
                            ImGui::TextColored(ImGui::ImVec4{ 0.6f, 0.6f, 0.6f, 1.0f }, "%s", Lang::T(S::MapModMissing));
                        }
                    }

                    ImGui::SeparatorText(Lang::T(S::SecDebug));
                    Check(Lang::L(S::MinimapApart).c_str(), m.minimapApart);
                    Check(Lang::L(S::DebugLog).c_str(), m.debugLog);
                    Check(Lang::L(S::DebugColours).c_str(), m.debugColours);
                },
                [](Set& m, const Set& d) {
                    m.enabled = d.enabled;
                    m.language = d.language;
                    m.needItem = d.needItem;
                    m.needItemId = d.needItemId;
                    m.needMapMod = d.needMapMod;
                    m.minimapApart = d.minimapApart;
                    m.debugLog = d.debugLog;
                    m.debugColours = d.debugColours;
                    RenameTabsSoon();
                });
            ImGui::SameLine();
            static std::chrono::steady_clock::time_point asked{};
            if (SureButton(S::ResetAll, S::ResetConfirm, "resetall", asked)) {
                MiniMap::StartCapture(nullptr, nullptr);
                Settings::Reset([](Set& a_now, const Set& a_defaults) { std::string kept = std::move(a_now.favourites);  // a list made by hand: cleared on its own page only
                    a_now = a_defaults;
                    a_now.favourites = std::move(kept); });
                Icons::UseStyle(Settings::Map().look.iconStyle);
                chosen = Settings::kDefaultPreset;
                RenameTabsSoon();
            }
        }

        void __stdcall RenderMinimap()
        {
            using Lang::S;
            Page(
                [](Set& m, Look& l) {
                    {
                        const char* places[] = { Lang::T(S::ShowEverywhere), Lang::T(S::ShowInside), Lang::T(S::ShowOutside) };
                        if (ImGui::Combo(Lang::L(S::ShowWhere).c_str(), &m.showWhere, places, 3)) {
                            Settings::Save();
                        }
                    }
                    Check(Lang::L(S::HideInCombat).c_str(), m.hideInCombat);

                    ImGui::SeparatorText(Lang::T(S::SecShape));
                    {
                        int         shape = m.minimapRound ? 1 : 0;
                        const char* shapes[] = { Lang::T(S::Square), Lang::T(S::Round) };
                        if (ImGui::Combo(Lang::L(S::Shape).c_str(), &shape, shapes, 2)) {
                            m.minimapRound = shape == 1;
                            Settings::Save();
                        }
                        if (!m.minimapRound) {
                            const Under under;
                            Slider(S::Corner, m.minimapCorner, 0.0f, 150.0f, "%.0f");
                        }
                    }
                    Slider(S::Size, m.minimapSize, 100.0f, 600.0f, "%.0f");
                    Slider(S::Tilt, m.minimapTilt, 20.0f, 90.0f, "%.0f");
                    Slider(S::MinimapOpacity, m.minimapOpacity, 0.1f, 1.0f, "%.2f");
                    Slider(S::Backdrop, m.backdrop, 0.0f, 1.0f, m.backdrop > 0.0f ? "%.2f" : Lang::T(S::BackdropNone));

                    ImGui::SeparatorText(Lang::T(S::SecPosition));
                    {
                        const char* corners[] = { Lang::T(S::TopLeft), Lang::T(S::TopRight), Lang::T(S::BottomLeft), Lang::T(S::BottomRight), Lang::T(S::Centre) };
                        const int   was = m.anchor;
                        if (ImGui::Combo(Lang::L(S::Anchor).c_str(), &m.anchor, corners, 5)) {
                            if ((was == 4) != (m.anchor == 4)) {  // the offsets from the middle start at it, from a corner as they first were
                                m.offsetX = m.offsetY = m.anchor == 4 ? 0.0f : 18.0f;
                            }
                            Settings::Save();
                        }
                    }
                    if (m.anchor == 4) {
                        Slider(S::OffsetX, m.offsetX, -900.0f, 900.0f, "%.0f");
                        Slider(S::OffsetY, m.offsetY, -500.0f, 500.0f, "%.0f");
                    } else {
                        Slider(S::OffsetX, m.offsetX, 0.0f, 1500.0f, "%.0f");
                        Slider(S::OffsetY, m.offsetY, 0.0f, 1000.0f, "%.0f");
                    }

                    ImGui::SeparatorText(Lang::T(S::HintZoom));
                    Slider(S::RangeOutside, m.minimapRange, 300.0f, 12000.0f, "%.0f", true);
                    Slider(S::RangeInside, m.minimapRangeInside, 300.0f, 12000.0f, "%.0f", true);
                    Check(Lang::L(S::DynamicZoom).c_str(), m.dynamicZoom);
                    if (m.dynamicZoom) {
                        const Under under;
                        Slider(S::DynamicZoomStrength, m.dynamicZoomStrength, 0.25f, 2.0f, "%.2f");
                    }

                    ImGui::SeparatorText(Lang::T(S::SecFrame));
                    {
                        // the minimap's frame: none, the drawn one, or a folder of pictures (found when the list opens)
                        static std::vector<std::string> found;
                        const char*                     none = Lang::T(S::FrameNone);
                        const char*                     drawn = Lang::T(S::FrameDrawn);
                        const char*                     shown = !m.minimapFrame ? none : l.frameStyle.empty() ? drawn : l.frameStyle.c_str();
                        if (ImGui::BeginCombo(Lang::L(S::FrameStyle).c_str(), shown)) {
                            if (found.empty() || ImGui::IsWindowAppearing()) {
                                found = Icons::Frames();
                            }
                            if (ImGui::Selectable(none, !m.minimapFrame)) {
                                m.minimapFrame = false;
                                Settings::Save();
                            }
                            if (ImGui::Selectable(drawn, m.minimapFrame && l.frameStyle.empty())) {
                                m.minimapFrame = true;
                                l.frameStyle.clear();
                                Settings::Save();
                            }
                            for (const auto& name : found) {
                                if (ImGui::Selectable(name.c_str(), m.minimapFrame && name == l.frameStyle)) {
                                    m.minimapFrame = true;
                                    l.frameStyle = name;
                                    Settings::Save();
                                }
                            }
                            ImGui::EndCombo();
                        }
                        if (m.minimapFrame) {
                            const Under under;
                            Slider(S::FrameOpacity, l.frameOpacity, 0.0f, 1.0f, "%.2f");
                            if (l.frameStyle.empty()) {  // a picture stays as it was painted
                                Color(Lang::L(S::FrameColor).c_str(), l.frameColor);
                            }
                        }
                    }

                    ImGui::SeparatorText(Lang::T(S::SecCompass));
                    Check(Lang::L(S::NorthUp).c_str(), m.northUp);
                    Check(Lang::L(S::PointerCamera).c_str(), m.pointerCamera);
                    Check(Lang::L(S::Compass).c_str(), m.compass);
                    if (m.compass) {
                        const Under under;
                        Slider(S::CompassSize, m.compassSize, 0.5f, 2.5f, "%.2f");
                    }

                    ImGui::SeparatorText(Lang::T(S::SecZone));
                    Check(Lang::L(S::ZoneName).c_str(), m.zoneName);
                    if (m.zoneName) {
                        const Under under;
                        int         place = m.zoneAbove ? 1 : 0;
                        const char* places[] = { Lang::T(S::ZoneBelow), Lang::T(S::ZoneAbove) };
                        if (ImGui::Combo(Lang::L(S::ZonePlace).c_str(), &place, places, 2)) {
                            m.zoneAbove = place == 1;
                            Settings::Save();
                        }
                        Slider(S::ZoneSize, m.zoneSize, 10.0f, 48.0f, "%.0f");
                        Color(Lang::L(S::ZoneColor).c_str(), m.zoneColor);
                    }
                    Check(Lang::L(S::ShowCleared).c_str(), m.showCleared);
                },
                [](Set& m, const Set& d) {
                    m.showWhere = d.showWhere;
                    m.hideInCombat = d.hideInCombat;
                    m.minimapRound = d.minimapRound;
                    m.minimapCorner = d.minimapCorner;
                    m.minimapSize = d.minimapSize;
                    m.minimapTilt = d.minimapTilt;
                    m.minimapOpacity = d.minimapOpacity;
                    m.backdrop = d.backdrop;
                    m.anchor = d.anchor;
                    m.offsetX = d.offsetX;
                    m.offsetY = d.offsetY;
                    m.minimapRange = d.minimapRange;
                    m.minimapRangeInside = d.minimapRangeInside;
                    m.dynamicZoom = d.dynamicZoom;
                    m.dynamicZoomStrength = d.dynamicZoomStrength;
                    m.minimapFrame = d.minimapFrame;
                    m.look.frameStyle = d.look.frameStyle;
                    m.look.frameOpacity = d.look.frameOpacity;
                    Copy(m.look.frameColor, d.look.frameColor);
                    m.northUp = d.northUp;
                    m.pointerCamera = d.pointerCamera;
                    m.compass = d.compass;
                    m.compassSize = d.compassSize;
                    m.zoneName = d.zoneName;
                    m.zoneAbove = d.zoneAbove;
                    m.zoneSize = d.zoneSize;
                    Copy(m.zoneColor, d.zoneColor);
                    m.showCleared = d.showCleared;
                });
        }

        void __stdcall RenderLocal()
        {
            using Lang::S;
            Page(
                [](Set& m, Look& l) {
                    Check(Lang::L(S::LocalMap).c_str(), m.localMap);
                    ImGui::BeginDisabled(!m.localMap);
                    ImGui::SeparatorText(Lang::T(S::SecControls));
                    Slider(S::RotateSpeed, m.rotateSpeed, 0.2f, 3.0f, "%.2f");
                    Check(Lang::L(S::RotateInvertX).c_str(), m.rotateInvertX);
                    Check(Lang::L(S::RotateInvertY).c_str(), m.rotateInvertY);
                    Check(Lang::L(S::RememberView).c_str(), m.rememberView);

                    ImGui::SeparatorText(Lang::T(S::SecLegend));
                    Color(Lang::L(S::LegendColor).c_str(), l.legendColor);
                    Slider(S::LegendOpacity, l.legendOpacity, 0.0f, 1.0f, "%.2f");
                    Color(Lang::L(S::LegendButton).c_str(), l.legendButton);
                    Color(Lang::L(S::LegendText).c_str(), l.legendText);
                    Color(Lang::L(S::LegendSwitch).c_str(), l.legendSwitch);
                    ImGui::EndDisabled();
                },
                [](Set& m, const Set& d) {
                    m.localMap = d.localMap;
                    m.rotateSpeed = d.rotateSpeed;
                    m.rotateInvertX = d.rotateInvertX;
                    m.rotateInvertY = d.rotateInvertY;
                    m.rememberView = d.rememberView;
                    m.localRange = d.localRange;
                    m.localRangeInside = d.localRangeInside;
                    m.localYaw = d.localYaw;
                    m.localTilt = d.localTilt;
                    Copy(m.look.legendColor, d.look.legendColor);
                    m.look.legendOpacity = d.look.legendOpacity;
                    Copy(m.look.legendButton, d.look.legendButton);
                    Copy(m.look.legendText, d.look.legendText);
                    Copy(m.look.legendSwitch, d.look.legendSwitch);
                });
        }

        void __stdcall RenderIcons()
        {
            using Lang::S;
            Page(
                [](Set& m, Look& l) {
                    ImGui::SeparatorText(Lang::T(S::SecShown));
                    for (const bool on : { true, false }) {
                        if (ImGui::Button(Lang::L(on ? S::ShowAll : S::HideAll).c_str())) {
                            m.show.fill(on);
                            Settings::Save();
                        }
                        if (on) {
                            ImGui::SameLine();
                        }
                    }
                    // in columns as wide as the longest name needs (a checkbox and a gap before it), as many as fit
                    float column = 180.0f;
                    for (std::size_t g = 0; g < Icons::kGroups; ++g) {
                        for (const auto kind : Icons::Of(static_cast<Icons::Group>(g))) {
                            column = std::max(column, ImGui::CalcTextSize(Icons::Name(kind)).x + 56.0f);
                        }
                    }
                    const auto columns = static_cast<std::size_t>(std::clamp(ImGui::GetContentRegionAvail().x / column, 1.0f, 4.0f));
                    for (std::size_t g = 0; g < Icons::kGroups; ++g) {
                        const auto group = static_cast<Icons::Group>(g);
                        if (Icons::Of(group).empty()) {
                            continue;  // none of the player's own (Categories/*.json)
                        }
                        ImGui::Spacing();
                        ImGui::TextColored(ImGui::ImVec4{ 0.78f, 0.72f, 0.58f, 1.0f }, "%s", Icons::Name(group));
                        std::size_t n = 0;
                        for (const auto kind : Icons::Of(group)) {
                            const auto i = static_cast<std::size_t>(kind);
                            if (n % columns != 0) {
                                ImGui::SameLine(column * static_cast<float>(n % columns));
                            }
                            ++n;
                            bool on = m.show[i];
                            if (ImGui::Checkbox(std::format("{}###show{}", Icons::Name(kind), i).c_str(), &on)) {
                                m.show[i] = on;
                                Settings::Save();
                            }
                        }
                    }

                    ImGui::SeparatorText(Lang::T(S::SecFilters));
                    Slider(S::IconRange, m.iconRange, 0.0f, 20000.0f, m.iconRange > 0.0f ? "%.0f" : Lang::T(S::Everywhere));
                    Slider(S::LootHeight, m.lootHeight, 0.0f, 1000.0f, m.lootHeight > 0.0f ? "%.0f" : Lang::T(S::AllHeights));
                    {
                        const char* detect[] = { Lang::T(S::DetectOff), Lang::T(S::DetectEnemies), Lang::T(S::DetectAll) };
                        if (ImGui::Combo(Lang::L(S::DetectOnly).c_str(), &m.detectOnly, detect, 3)) {
                            Settings::Save();
                        }
                        if (m.detectOnly != 0) {
                            const Under under;
                            Check(Lang::L(S::DetectFighting).c_str(), m.detectFighting);
                        }
                    }
                    Check(Lang::L(S::HideEmpty).c_str(), m.hideEmpty);
                    Check(Lang::L(S::HideSearched).c_str(), m.hideSearched);
                    Check(Lang::L(S::TakenSearched).c_str(), m.takenIsSearched);
                    // the items' icons only with a perk
                    static FormBox perk;
                    perk.Draw(m.needPerk, S::NeedPerk, S::NeedPerkId, S::PerkFound, S::PerkNotFound, Settings::NeedPerkId, Settings::SetNeedPerkId, MiniMap::PerkName);

                    ImGui::SeparatorText(Lang::T(S::TabLook));
                    {
                        // the icons' styles: the folders there are; only the mod's own - nothing to pick
                        static const auto found = Icons::Styles();
                        if (found.size() > 1 && ImGui::BeginCombo(Lang::L(S::IconStyle).c_str(), std::ranges::contains(found, l.iconStyle) ? l.iconStyle.c_str() : "Vanilla")) {
                            for (const auto& name : found) {
                                if (ImGui::Selectable(name.c_str(), name == l.iconStyle)) {
                                    l.iconStyle = name;
                                    Icons::UseStyle(name);
                                    Settings::Save();
                                }
                            }
                            ImGui::EndCombo();
                        }
                    }
                    Slider(S::IconSize, m.iconSize, 0.4f, 3.0f, "%.2f");
                    Slider(S::IconOpacity, l.iconOpacity, 0.05f, 1.0f, "%.2f");
                    Slider(S::IconFadeIn, m.iconFadeIn, 0.0f, 3.0f, m.iconFadeIn > 0.0f ? "%.2f" : Lang::T(S::AtOnce));
                    Slider(S::IconFadeOut, m.iconFadeOut, 0.0f, 3.0f, m.iconFadeOut > 0.0f ? "%.2f" : Lang::T(S::AtOnce));
                    Check(Lang::L(S::GroupIcons).c_str(), m.groupIcons);
                },
                [](Set& m, const Set& d) {
                    m.show = d.show;
                    m.iconRange = d.iconRange;
                    m.lootHeight = d.lootHeight;
                    m.detectOnly = d.detectOnly;
                    m.detectFighting = d.detectFighting;
                    m.hideEmpty = d.hideEmpty;
                    m.hideSearched = d.hideSearched;
                    m.needPerk = d.needPerk;
                    m.needPerkId = d.needPerkId;
                    m.takenIsSearched = d.takenIsSearched;
                    m.look.iconStyle = d.look.iconStyle;
                    m.iconSize = d.iconSize;
                    m.look.iconOpacity = d.look.iconOpacity;
                    m.iconFadeIn = d.iconFadeIn;
                    m.iconFadeOut = d.iconFadeOut;
                    m.groupIcons = d.groupIcons;
                });
        }

        // the favourites: how they show, those picked, and a search through everything there is to pick
        void __stdcall RenderFavourites()
        {
            using Lang::S;
            Page(
                [](Set& m, Look& l) {
                    ImGui::TextWrapped("%s", Lang::T(S::FavIntro));
                    ImGui::Spacing();
                    {
                        const char* modes[] = { Lang::T(S::FavOff), Lang::T(S::FavRing), Lang::T(S::FavOnly) };
                        if (ImGui::Combo(Lang::L(S::FavMode).c_str(), &m.favMode, modes, 3)) {
                            Settings::Save();
                        }
                    }
                    const auto picked = Favourites::Picked();
                    if (m.favMode == 2) {
                        const Under under;
                        Check(Lang::L(S::FavNature).c_str(), m.favNature);
                        Check(Lang::L(S::FavItems).c_str(), m.favItems);
                        if (picked.empty()) {
                            ImGui::TextColored(ImGui::ImVec4{ 0.95f, 0.75f, 0.35f, 1.0f }, "%s", Lang::T(S::FavNone));
                        }
                    }
                    if (m.favMode != 0) {
                        Color(Lang::L(S::FavColor).c_str(), l.favColor);
                    }

                    // the entries in columns, each a checkbox: ticked in, unticked out
                    const auto list = [](const std::vector<Favourites::Entry>& a_entries, const char* a_id) {
                        const float width = ImGui::GetContentRegionAvail().x;
                        const int   columns = std::clamp(static_cast<int>(width / 300.0f), 1, 4);
                        for (std::size_t n = 0; n < a_entries.size(); ++n) {
                            const auto& e = a_entries[n];
                            if (n % columns != 0) {
                                ImGui::SameLine(width / static_cast<float>(columns) * static_cast<float>(n % columns));
                            }
                            bool on = std::ranges::any_of(e.forms, [](RE::FormID a_f) { return Favourites::Has(a_f); });
                            if (ImGui::Checkbox(std::format("{}###{}{}", e.name, a_id, e.forms.front()).c_str(), &on)) {
                                Favourites::Set(e.forms, on);
                            }
                        }
                    };
                    ImGui::SeparatorText(std::format("{} ({})", Lang::T(S::FavPicked), picked.size()).c_str());
                    if (picked.empty()) {
                        ImGui::TextWrapped("%s", Lang::T(S::FavEmpty));
                    } else {
                        list(picked, "picked");
                        static std::chrono::steady_clock::time_point asked{};
                        if (SureButton(S::FavClear, S::FavClearConfirm, "favclear", asked)) {
                            Favourites::Clear();
                        }
                    }

                    ImGui::SeparatorText(Lang::T(S::FavAll));
                    static char                           text[128] = {};
                    static int                            what = 0;  // plants and ingredients, everything
                    static std::string                    foundFor = "\n";
                    static std::vector<Favourites::Entry> found;
                    static bool                           more = false;
                    ImGui::InputText(Lang::L(S::FavSearch).c_str(), text, sizeof(text));
                    const char* kinds[] = { Lang::T(S::FavGrows), Lang::T(S::FavThings) };
                    ImGui::Combo(Lang::L(S::FavAmong).c_str(), &what, kinds, 2);
                    constexpr std::size_t kMost = 200;
                    if (const auto key = std::format("{}\n{}", what, text); key != foundFor) {
                        foundFor = key;
                        found = Favourites::Search(text, what == 0, kMost, more);
                    }
                    if (found.empty()) {
                        ImGui::TextUnformatted(Lang::T(S::FavNotFound));
                    } else {
                        ImGui::BeginChild("favfound", ImGui::ImVec2{ 0.0f, 340.0f });
                        list(found, "found");
                        if (more) {
                            ImGui::TextUnformatted(Lang::T(S::FavMore));
                        }
                        ImGui::EndChild();
                    }
                },
                [](Set& m, const Set& d) {
                    m.favMode = d.favMode;
                    m.favNature = d.favNature;
                    m.favItems = d.favItems;
                    Copy(m.look.favColor, d.look.favColor);
                });
        }

        void __stdcall RenderQuests()
        {
            using Lang::S;
            Page(
                [](Set& m, Look& l) {
                    Check(Lang::L(S::QuestBeam).c_str(), m.questBeam);
                    {
                        const Under under;
                        ImGui::BeginDisabled(!m.questBeam);
                        Check(Lang::L(S::BeamNearest).c_str(), m.beamNearest);
                        Check(Lang::L(S::DestinationBeam).c_str(), m.destinationBeam);
                        ImGui::EndDisabled();
                    }
                    Check(Lang::L(S::Teleport).c_str(), m.teleport);
                    ImGui::SeparatorText(Lang::T(S::TabLook));
                    Slider(S::BeamWidth, l.beamWidth, 0.5f, 3.0f, "%.2f");
                    Slider(S::BeamOpacity, l.beamOpacity, 0.0f, 1.0f, "%.2f");
                    Color(Lang::L(S::BeamColor).c_str(), l.beamColor);
                    Color(Lang::L(S::DestinationColor).c_str(), l.destinationColor);
                    Check(Lang::L(S::BeamColours).c_str(), l.beamColours);

                    ImGui::SeparatorText(Lang::T(S::SecTrail));
                    Check(Lang::L(S::Trail).c_str(), m.trail);
                    ImGui::BeginDisabled(!m.trail);
                    {
                        const Under under;
                        float       metres = m.trailLength / 70.0f;
                        if (ImGui::SliderFloat(Lang::L(S::TrailLength).c_str(), &metres, 30.0f, 2000.0f, "%.0f")) {
                            m.trailLength = metres * 70.0f;
                        }
                        SaveAfterEdit();
                        Color(Lang::L(S::TrailColor).c_str(), l.trailColor);
                        static std::chrono::steady_clock::time_point asked{};
                        if (SureButton(S::TrailClear, S::TrailClearConfirm, "trailclear", asked)) {
                            Trail::Clear();
                        }
                    }
                    ImGui::EndDisabled();
                },
                [](Set& m, const Set& d) {
                    m.trail = d.trail;
                    m.trailLength = d.trailLength;
                    Copy(m.look.trailColor, d.look.trailColor);
                    m.questBeam = d.questBeam;
                    m.beamNearest = d.beamNearest;
                    m.teleport = d.teleport;
                    m.destinationBeam = d.destinationBeam;
                    m.look.beamWidth = d.look.beamWidth;
                    m.look.beamOpacity = d.look.beamOpacity;
                    Copy(m.look.beamColor, d.look.beamColor);
                    Copy(m.look.destinationColor, d.look.destinationColor);
                    m.look.beamColours = d.look.beamColours;
                });
        }

        // the 3D picture itself, on the minimap and the local map alike
        void __stdcall RenderWorld()
        {
            using Lang::S;
            Page(
                [](Set& m, Look& l) {
                    Check(Lang::L(S::HighQuality).c_str(), l.highQuality);
                    Slider(S::Shadows, l.shadows, 0.0f, 1.5f, "%.2f");
                    Check(Lang::L(S::LiveShadows).c_str(), l.liveSun);
                    Check(Lang::L(S::Smooth).c_str(), l.smooth);
                    Check(Lang::L(S::Materials).c_str(), l.materials);

                    ImGui::SeparatorText(Lang::T(S::SecGround));
                    Slider(S::GroundOpacity, l.groundOpacity, 0.0f, 1.0f, "%.2f");
                    Check(Lang::L(S::Grid).c_str(), l.grid);
                    if (l.grid) {
                        const Under under;
                        Slider(S::GridStep, l.gridSize, 32.0f, 1024.0f, "%.0f");
                    }
                    Check(Lang::L(S::Contours).c_str(), l.contours);
                    if (l.contours) {
                        const Under under;
                        Slider(S::ContourStep, l.contourStep, 16.0f, 512.0f, "%.0f");
                    }
                    Slider(S::LineBrightness, l.lineStrength, 0.0f, 3.0f, "%.2f");

                    ImGui::SeparatorText(Lang::T(S::SecGeometry));
                    Slider(S::GeometryOpacity, l.geometryOpacity, 0.0f, 1.0f, "%.2f");

                    ImGui::SeparatorText(Lang::T(S::SecRoadsWater));
                    Check(Lang::L(S::Roads).c_str(), l.roads);
                    if (l.roads) {
                        const Under under;
                        Slider(S::RoadWidth, l.roadWidth, 1.0f, 3.0f, "%.2f");
                    }
                    Check(Lang::L(S::Water).c_str(), l.water);
                    if (l.water) {
                        const Under under;
                        Check(Lang::L(S::SeeUnderwater).c_str(), l.seeUnderwater);
                    }

                    ImGui::SeparatorText(Lang::T(S::SecLeaves));
                    Check(Lang::L(S::Trees).c_str(), l.trees);
                    if (l.trees) {
                        const Under under;
                        Check(Lang::L(S::FarTrees).c_str(), l.farTrees);
                    }
                    Check(Lang::L(S::LeafPlants).c_str(), l.plants);
                    Check(Lang::L(S::Grass).c_str(), l.grass);
                    Slider(S::LeafOpacity, l.leafOpacity, 0.0f, 1.0f, "%.2f");

                    ImGui::SeparatorText(Lang::T(S::SecCut));
                    Check(Lang::L(S::CutCover).c_str(), m.cut);
                    if (m.cut) {
                        const Under under;
                        Slider(S::CutHeight, m.cutHeight, 80.0f, 1000.0f, "%.0f");
                    }
                    Check(Lang::L(S::CutUnderground).c_str(), m.cutUnderground);
                    Check(Lang::L(S::CutOutside).c_str(), m.cutOutside);
                    if (m.cutUnderground || m.cutOutside) {
                        const Under under;
                        Slider(S::CutHeightOutside, m.cutHeightOutside, 200.0f, 5000.0f, "%.0f");
                    }

                    ImGui::SeparatorText(Lang::T(S::SecOther));
                    Check(Lang::L(S::DistantLand).c_str(), l.distant);
                    Slider(S::DepthShade, l.depthShade, 0.0f, 1.0f, "%.2f");
                    Slider(S::FadeTime, l.fadeTime, 0.0f, 3.0f, "%.2f");
                },
                [](Set& m, const Set& d) {
                    auto&       l = m.look;
                    const auto& o = d.look;
                    l.groundOpacity = o.groundOpacity;
                    l.grid = o.grid;
                    l.gridSize = o.gridSize;
                    l.contours = o.contours;
                    l.contourStep = o.contourStep;
                    l.lineStrength = o.lineStrength;
                    l.geometryOpacity = o.geometryOpacity;
                    l.roads = o.roads;
                    l.roadWidth = o.roadWidth;
                    l.water = o.water;
                    l.seeUnderwater = o.seeUnderwater;
                    l.highQuality = o.highQuality;
                    l.shadows = o.shadows;
                    l.liveSun = o.liveSun;
                    l.smooth = o.smooth;
                    l.materials = o.materials;
                    l.trees = o.trees;
                    l.farTrees = o.farTrees;
                    l.plants = o.plants;
                    l.grass = o.grass;
                    l.leafOpacity = o.leafOpacity;
                    m.cut = d.cut;
                    m.cutHeight = d.cutHeight;
                    m.cutUnderground = d.cutUnderground;
                    m.cutOutside = d.cutOutside;
                    m.cutHeightOutside = d.cutHeightOutside;
                    l.distant = o.distant;
                    l.depthShade = o.depthShade;
                    l.fadeTime = o.fadeTime;
                });
        }

        void __stdcall RenderFog()
        {
            using Lang::S;
            Page(
                [](Set& m, Look& l) {
                    Check(Lang::L(S::Fog).c_str(), m.fog);
                    ImGui::BeginDisabled(!m.fog);
                    {
                        const Under under;
                        Check(Lang::L(S::FogMinimap).c_str(), m.fogMinimap);
                        Check(Lang::L(S::FogLocal).c_str(), m.fogLocal);
                        Check(Lang::L(S::FogHideIcons).c_str(), m.fogHideIcons);
                    }
                    ImGui::SeparatorText(Lang::T(S::SecSight));
                    Slider(S::FogRadius, m.fogRadius, 500.0f, 10000.0f, "%.0f");
                    Slider(S::FogRadiusInside, m.fogRadiusInside, 200.0f, 5000.0f, "%.0f");

                    ImGui::SeparatorText(Lang::T(S::TabLook));
                    Color(Lang::L(S::FogColor).c_str(), l.fogColor);
                    Slider(S::FogOpacity, l.fogOpacity, 0.1f, 1.0f, "%.2f");
                    Slider(S::FogNoise, l.fogNoise, 0.0f, 2.0f, "%.2f");
                    Slider(S::FogFade, l.fogFade, 0.0f, 3.0f, l.fogFade > 0.0f ? "%.2f" : Lang::T(S::AtOnce));

                    ImGui::Spacing();
                    static std::chrono::steady_clock::time_point asked{};
                    if (SureButton(S::FogReset, S::FogResetConfirm, "fogreset", asked)) {
                        Fog::Clear();  // all that was seen forgotten
                    }
                    ImGui::EndDisabled();
                },
                [](Set& m, const Set& d) {
                    m.fog = d.fog;
                    m.fogMinimap = d.fogMinimap;
                    m.fogLocal = d.fogLocal;
                    m.fogHideIcons = d.fogHideIcons;
                    m.fogRadius = d.fogRadius;
                    m.fogRadiusInside = d.fogRadiusInside;
                    Copy(m.look.fogColor, d.look.fogColor);
                    m.look.fogOpacity = d.look.fogOpacity;
                    m.look.fogNoise = d.look.fogNoise;
                    m.look.fogFade = d.look.fogFade;
                });
        }

        void __stdcall RenderKeys()
        {
            using Lang::S;
            Page(
                [](Set& m, Look&) {
                    // the buttons in one column, past the longest name
                    float column = 0.0f;
                    for (const auto text : { S::ToggleKey, S::ZoomInKey, S::ZoomOutKey, S::LocalMapKey, S::MarkKey, S::FavKey, S::TeleportKey, S::BeamKey }) {
                        column = std::max(column, ImGui::CalcTextSize(Lang::T(text)).x + 24.0f);
                    }
                    ImGui::SeparatorText(Lang::T(S::SecMinimap));
                    KeyButton(Lang::T(S::ToggleKey), column, m.toggleKey, m.toggleMod, m.toggleKeyPad, m.toggleModPad, "toggle");
                    Check(Lang::L(S::ToggleHold).c_str(), m.toggleHold);
                    KeyButton(Lang::T(S::ZoomInKey), column, m.zoomInKey, m.zoomInMod, m.zoomInKeyPad, m.zoomInModPad, "zoomin");
                    KeyButton(Lang::T(S::ZoomOutKey), column, m.zoomOutKey, m.zoomOutMod, m.zoomOutKeyPad, m.zoomOutModPad, "zoomout");

                    ImGui::SeparatorText(Lang::T(S::TabLocal));
                    ImGui::BeginDisabled(!m.localMap);
                    KeyButton(Lang::T(S::LocalMapKey), column, m.localMapKey, m.localMapMod, m.localMapKeyPad, m.localMapModPad, "localmap");
                    Check(Lang::L(S::LocalMapHold).c_str(), m.localMapHold);
                    KeyButton(Lang::T(S::MarkKey), column, m.markKey, m.markMod, m.markKeyPad, m.markModPad, "mark");
                    KeyButton(Lang::T(S::FavKey), column, m.favKey, m.favMod, m.favKeyPad, m.favModPad, "fav");
                    KeyButton(Lang::T(S::TeleportKey), column, m.teleKey, m.teleMod, m.teleKeyPad, m.teleModPad, "tele");
                    ImGui::EndDisabled();

                    ImGui::SeparatorText(Lang::T(S::TabQuests));
                    KeyButton(Lang::T(S::BeamKey), column, m.beamKey, m.beamMod, m.beamKeyPad, m.beamModPad, "beam");
                },
                [](Set& m, const Set& d) {
                    m.toggleKey = d.toggleKey, m.toggleMod = d.toggleMod, m.toggleKeyPad = d.toggleKeyPad, m.toggleModPad = d.toggleModPad;
                    m.toggleHold = d.toggleHold;
                    m.zoomInKey = d.zoomInKey, m.zoomInMod = d.zoomInMod, m.zoomInKeyPad = d.zoomInKeyPad, m.zoomInModPad = d.zoomInModPad;
                    m.zoomOutKey = d.zoomOutKey, m.zoomOutMod = d.zoomOutMod, m.zoomOutKeyPad = d.zoomOutKeyPad, m.zoomOutModPad = d.zoomOutModPad;
                    m.localMapKey = d.localMapKey, m.localMapMod = d.localMapMod, m.localMapKeyPad = d.localMapKeyPad, m.localMapModPad = d.localMapModPad;
                    m.localMapHold = d.localMapHold;
                    m.markKey = d.markKey, m.markMod = d.markMod, m.markKeyPad = d.markKeyPad, m.markModPad = d.markModPad;
                    m.favKey = d.favKey, m.favMod = d.favMod, m.favKeyPad = d.favKeyPad, m.favModPad = d.favModPad;
                    m.teleKey = d.teleKey, m.teleMod = d.teleMod, m.teleKeyPad = d.teleKeyPad, m.teleModPad = d.teleModPad;
                    m.beamKey = d.beamKey, m.beamMod = d.beamMod, m.beamKeyPad = d.beamKeyPad, m.beamModPad = d.beamModPad;
                });
        }

        bool __stdcall OnFrameworkInput(RE::InputEvent* a_event)
        {
            return MiniMap::OnFrameworkInput(a_event);
        }

        // the pages in the menu's language: added once, renamed when it changes (an older Menu Framework without renaming: all
        // taken out and added again, in order)
        void NameTabs()
        {
            struct Tab
            {
                Lang::S     text;
                void        (__stdcall* render)();
                std::string name;  // as it is named now
            };
            static Tab tabs[]{ { Lang::S::TabGeneral, RenderGeneral, {} }, { Lang::S::SecMinimap, RenderMinimap, {} }, { Lang::S::TabLocal, RenderLocal, {} },
                { Lang::S::SecIcons, RenderIcons, {} }, { Lang::S::TabFavourites, RenderFavourites, {} }, { Lang::S::TabQuests, RenderQuests, {} }, { Lang::S::TabWorld, RenderWorld, {} }, { Lang::S::SecFog, RenderFog, {} },
                { Lang::S::TabKeys, RenderKeys, {} } };
            const std::string base = "Detailed MiniMap/";
            bool              renamed = true;
            for (auto& tab : tabs) {
                const std::string name = Lang::T(tab.text);
                if (tab.name.empty()) {
                    SKSEMenuFramework::AddSectionItem(name, tab.render);
                    tab.name = name;
                } else if (name != tab.name) {
                    if (SKSEMenuFramework::RenameSection(base + tab.name, name)) {
                        tab.name = name;
                    } else {
                        renamed = false;
                    }
                }
            }
            if (!renamed) {
                for (const auto& tab : tabs) {
                    SKSEMenuFramework::DeleteSection(base + tab.name);
                }
                for (auto& tab : tabs) {
                    tab.name = Lang::T(tab.text);
                    SKSEMenuFramework::AddSectionItem(tab.name, tab.render);
                }
            }
        }
    }

    void Register()
    {
        if (!SKSEMenuFramework::IsInstalled()) {
            logger::warn("SKSE Menu Framework not found: settings only through DetailedMiniMap.ini");
            return;
        }
        SKSEMenuFramework::SetSection("Detailed MiniMap");
        NameTabs();
        SKSEMenuFramework::AddInputEvent(OnFrameworkInput);
    }
}
