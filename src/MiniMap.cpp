#include "SunGlide.h"
#include "MiniMap.h"

#include "Categories.h"
#include "Favourites.h"
#include "Fog.h"
#include "Fonts.h"
#include "Forms.h"
#include "Icons.h"
#include "Kinds.h"
#include "Lang.h"
#include "Lotd.h"
#include "MapMesh.h"
#include "Overlay.h"
#include "QuestText.h"
#include "Pathing.h"
#include "Settings.h"
#include "Trail.h"

#undef PlaySound  // Windows' macros, not RE::PlaySound
#undef GetObject

namespace MiniMap
{
    namespace
    {
        float                   markerRange = 0.0f;       // main thread: markers are gathered as far as the map shows
        constexpr double        kScanMs = 0.15;           // of a frame, looking for them
        constexpr float         kStaticEvery = 0.25f;     // seconds: doors, containers, items, bodies, plants, quests
        constexpr float         kDeg = 0.01745329252f;
        constexpr float         kLocalReach = 10240.0f;   // the local map: as far as the game keeps cells loaded around

        constexpr Canvas::Color Rgb(int r, int g, int b, int a = 255)
        {
            return (static_cast<Canvas::Color>(a) << 24) | (static_cast<Canvas::Color>(b) << 16) | (static_cast<Canvas::Color>(g) << 8) | static_cast<Canvas::Color>(r);
        }

        // the screen the menus are drawn to, in pixels
        std::atomic<float> screenW = 0.0f;
        std::atomic<float> screenH = 0.0f;

        constexpr std::uint32_t     kEscape = 1;
        constexpr RE::FormID        kMannequinRace = 0x0010760A;  // ManakinRace (Skyrim.esm)
        constexpr float             kShowFade = 0.3f;     // seconds the minimap takes to fade in or out (its key)
        std::atomic<std::uint32_t*> captureSlot = nullptr;  // the key setting being bound from the menu
        float                       shown = 0.0f;         // main thread: how much of the minimap shows, 0..1 (fading to Settings visible; in on the first frame)
        bool                        holdShown = false;    // ...its key held now (shown only while held: the setting)

        // the mouse, for the local map (main thread: input events and the map menu's update)
        bool mouseHeld = false;     // the left button down
        bool mouseClicked = false;  // ...pressed since the last local map update
        bool legendHeld = false;    // ...pressed on the legend: no dragging the map with it
        int  wheel = 0;          // wheel steps since the last map update (up: +)
        constexpr std::uint32_t kPadLT = 280, kPadRT = 281, kPadRS = 273;  // the gamepad's triggers, the right stick pressed (266 + their index)
        constexpr std::uint32_t kRotateKey = 257;  // the right mouse button: held, the local map turns and tilts with the mouse
        std::pair<float, float> leftStick{}, rightStick{};  // the gamepad's sticks (the local map: moved, turned)
        std::atomic_bool        padInUse = false;  // the gamepad touched last (not the keyboard or the mouse): its keys shown
        // the gamepad on the local map's legend: the d-pad walks it (0 the fold button, 1 .. the kinds, then the buttons' row),
        // A presses what is picked; the presses since the last update (bits: 1 up, 2 down, 4 left, 8 right, 16 A)
        std::atomic<int>        padNav = 0;
        int                     legendPick = 1, legendCol = 0;
        float                   padPointX = -1.0f, padPointY = -1.0f;  // the picked one's middle on the screen (lit as under a cursor)
        // ...or a ring flown over the map with the left stick, as a cursor (the d-pad's left: on to it, right: back to the legend)
        bool                    padRing = false;
        float                   ringX = -1.0f, ringY = -1.0f;          // its middle on the screen (-1: not flown yet, it starts in the middle)
        float                   ringOn = 0.0f;                         // 0..1: how far it has gone over to its look over an icon
        bool                    ringOnIcon = false;                    // it has an icon under it: slower, so it does not slip off
        constexpr float         kRingRadius = 17.0f;                   // at 1080 lines
        bool                    cursorHidden = false;                  // the game's cursor hidden by us (the gamepad in use)
        float saveIn = -1.0f;    // seconds until a zoomed minimap range is written to the ini
        std::atomic<std::uint32_t*> captureMod = nullptr;  // the bind being set: where the key held with it goes
        std::atomic<std::uint32_t>  captureFirst = 0;        // ...the first key pressed for it, waiting: let go alone, or another pressed with it
        std::atomic<std::uint32_t*> capturePad = nullptr;     // ...where a gamepad key goes instead (its own bind), and the key held with it
        std::atomic<std::uint32_t*> capturePadMod = nullptr;

        // free gameplay: no menu takes the input, nothing paused
        bool InGameplay()
        {
            const auto ui = RE::UI::GetSingleton();
            const auto controls = RE::ControlMap::GetSingleton();
            if (!ui || !controls || ui->GameIsPaused() || ui->IsMenuOpen(RE::Console::MENU_NAME)) {
                return false;
            }
            const auto& stack = controls->GetRuntimeData().contextPriorityStack;
            return !stack.empty() && stack.back() == RE::UserEvents::INPUT_CONTEXT_ID::kGameplay;
        }

        // letters being typed: the console over a menu, a search box (SkyUI's)
        bool Typing()
        {
            const auto ui = RE::UI::GetSingleton();
            const auto controls = RE::ControlMap::GetSingleton();
            return (ui && ui->IsMenuOpen(RE::Console::MENU_NAME)) || (controls && controls->GetRuntimeData().textEntryCount > 0);
        }

        // a menu over the HUD: any open one that is not a part of it. Not just "the game paused": SkyrimSouls RE (and the
        // like) keep the game running under their menus, so a menu is told by its kind - the flags a menu of its own has
        // (a cursor, the menu controls, modal...), or the name of one of the game's whose pause flag such a mod takes off
        std::atomic_bool menuOver = false;  // main thread writes, the HUD element reads

        bool MenuOver()
        {
            using Flag = RE::UI_MENU_FLAGS;
            const auto ui = RE::UI::GetSingleton();
            if (!ui) {
                return true;
            }
            for (const auto& menu : ui->menuStack) {
                if (menu && menu->menuFlags.any(Flag::kPausesGame, Flag::kUsesCursor, Flag::kUsesMenuContext, Flag::kModal, Flag::kUpdateUsesCursor, Flag::kInventoryItemMenu,
                                Flag::kApplicationMenu, Flag::kFreezeFrameBackground, Flag::kDisablePauseMenu)) {
                    return true;
                }
            }
            static constexpr std::string_view kMenus[] = { "Book Menu", "Lockpicking Menu", "Sleep/Wait Menu", "Training Menu", "Tutorial Menu", "MessageBoxMenu", "Console",
                "Dialogue Menu", "MapMenu", "LevelUp Menu", "StatsMenu", "Journal Menu", "TweenMenu", "Loading Menu", "Main Menu", "RaceSex Menu", "Crafting Menu",
                "InventoryMenu", "ContainerMenu", "BarterMenu", "GiftMenu", "MagicMenu", "FavoritesMenu", "Mod Manager Menu", "Creation Club Menu", "Quantity Menu",
                "Credits Menu", "CustomMenu" };
            return std::ranges::any_of(kMenus, [&](std::string_view a_name) { return ui->IsMenuOpen(a_name); });
        }

        // the screen black or fading: after a load screen the game fades in from black (its Fader Menu) and the HUD
        // comes up with the world - the minimap waits for it. Only a fade: one open far longer is no fade, the map shows
        float appear = 1.0f;                    // main thread: the minimap coming back after a load screen, 0..1 (eased in)
        constexpr float kAppearTime = 0.8f;     // seconds it takes

        bool FadingNow(RE::UI* a_ui)
        {
            using Clock = std::chrono::steady_clock;
            static Clock::time_point since{};
            static bool              loading = false;
            const auto               now = Clock::now();
            if (a_ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
                loading = true;
                since = now;
                return true;
            }
            if (a_ui->IsMenuOpen(RE::FaderMenu::MENU_NAME)) {
                if (since == Clock::time_point{}) {
                    since = now;
                }
                return now - since < std::chrono::seconds(6);
            }
            // a load just over and no fade (yet): a moment more, the fade may open next frame and the HUD shows late
            if (loading) {
                if (now - since < std::chrono::milliseconds(750)) {
                    return true;
                }
                loading = false;
            }
            since = {};
            return false;
        }

        bool Fading(RE::UI* a_ui)
        {
            const bool fading = FadingNow(a_ui);
            if (fading) {
                appear = 0.0f;  // it comes back with a fade, not at once
            }
            return fading;
        }

        // a camera mod has the screen: Photo Mode's global, which Cinematic Conversation Camera raises too while it films
        // other people's conversations (no menu is open then, and the HUD is only faded inside its movie). The global may
        // be made late, by a plugin, so it is looked for now and then until it is there
        bool Filmed()
        {
            using Clock = std::chrono::steady_clock;
            static const RE::TESGlobal* active = nullptr;
            static Clock::time_point    next{};
            if (!active) {
                const auto now = Clock::now();
                if (now < next) {
                    return false;
                }
                next = now + std::chrono::seconds(2);
                active = RE::TESForm::LookupByEditorID<RE::TESGlobal>("PhotoMode_IsActive");
            }
            if (!active || active->value == 0.0f) {
                return false;
            }
            appear = 0.0f;  // it comes back with a fade
            return true;
        }

        // the HUD is up: no menu over it, not loading or fading in from black, not hidden (by a scene, the console's tm)
        bool HudShown()
        {
            const auto ui = RE::UI::GetSingleton();
            menuOver = MenuOver();
            return ui && !ui->GameIsPaused() && !menuOver && ui->IsShowingMenus() && ui->IsMenuOpen(RE::HUDMenu::MENU_NAME) && !Fading(ui) && !Filmed();
        }

        // the minimap is drawn right after the HUD's own movie; where that never comes to us (another mod draws the HUD its
        // own way, or draws it nowhere we can reach) it is drawn by a menu of ours over the HUD instead: found out by
        // itself, or set so
        constexpr std::string_view kHudMenu = "DetailedMiniMap HUD";
        constexpr float            kUndrawnTime = 3.0f;  // seconds the minimap should have shown and was not drawn
        std::atomic_bool           ownLayer = false;     // drawn by our menu
        std::atomic<float>         undrawn = 0.0f;       // main thread adds, the drawing clears it
        bool                       hudFails = false;     // main thread: found out

        // main thread, each frame the minimap should show
        void WatchDrawn(float a_dt)
        {
            undrawn = undrawn + a_dt;
            if (undrawn > kUndrawnTime) {
                static bool told = false;
                if (!ownLayer) {
                    logger::warn("minimap: the HUD does not draw it - drawn by a menu of its own from now on");
                    hudFails = true;
                } else if (!told) {
                    logger::warn("minimap: not drawn by its own menu either");
                    told = true;
                }
                undrawn = 0.0f;
            }
            ownLayer = hudFails || Settings::Map().minimapApart;
            const auto ui = RE::UI::GetSingleton();
            const auto queue = RE::UIMessageQueue::GetSingleton();
            static float wait = 0.0f;  // asked: a moment for it to open or close
            wait -= a_dt;
            if (ui && queue && wait <= 0.0f && ui->IsMenuOpen(kHudMenu) != ownLayer) {
                queue->AddMessage(kHudMenu, ownLayer ? RE::UI_MESSAGE_TYPE::kShow : RE::UI_MESSAGE_TYPE::kHide, nullptr);
                wait = 1.0f;
            }
        }

        // where the camera looks, as a heading (radians, 0 = north, clockwise); the map's turn (a_map) with north up: always 0
        float CameraYaw(RE::PlayerCharacter* a_player, bool a_map = true)
        {
            if (a_map && Settings::Map().northUp) {
                return 0.0f;
            }
            const auto camera = RE::PlayerCamera::GetSingleton();
            const auto root = camera ? camera->cameraRoot.get() : nullptr;
            if (root) {
                // the camera node looks along its Y axis
                const auto& m = root->world.rotate;
                const float fx = m.entry[0][1], fy = m.entry[1][1];
                if (fx * fx + fy * fy > 1e-4f) {
                    return std::atan2(fx, fy);
                }
            }
            return a_player->GetAngleZ();
        }

        // the dynamic zoom: the range times this, following the pace (main thread)
        float paceZoom = 1.0f;

        // world units from the minimap's centre to its edge: outside, or in caves and houses (a_paced: with the dynamic
        // zoom)
        float MinimapRange(bool a_inside, bool a_paced = true)
        {
            const auto& s = Settings::Map();
            return (a_inside ? s.minimapRangeInside : s.minimapRange) * (a_paced ? paceZoom : 1.0f);
        }

        // the dynamic zoom followed: the character's speed (SpeedMult: slowed, hasted) sets it, sprinting or riding
        // moves it out - while moving; eased over a second or two
        void Pace(RE::PlayerCharacter* a_player, float a_dt)
        {
            static RE::NiPoint3 last{};
            static float        speed = 0.0f;  // units a second over the ground, smoothed
            const auto&         s = Settings::Map();
            const auto          at = a_player->GetPosition();
            if (a_dt > 0.0f) {
                const float d = std::hypot(at.x - last.x, at.y - last.y);
                if (d < 3000.0f) {  // a teleport, a load door: not a pace
                    speed += (d / a_dt - speed) * (1.0f - std::exp(-a_dt * 4.0f));
                }
            }
            last = at;
            float target = 1.0f;
            if (s.dynamicZoom) {
                const auto mult = [](RE::Actor* a_actor) {
                    return std::clamp(a_actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kSpeedMult) / 100.0f, 0.1f, 4.0f);
                };
                float                    pace = mult(a_player);
                const bool               moving = speed > 40.0f;
                RE::NiPointer<RE::Actor> mount;
                if (a_player->IsOnMount() && a_player->GetMount(mount) && mount) {
                    pace = moving ? mult(mount.get()) * (mount->AsActorState()->IsSprinting() ? 2.6f : 1.8f) : 1.0f;
                } else if (moving && a_player->AsActorState()->IsSprinting()) {
                    pace *= 1.45f;
                }
                target = std::clamp(std::pow(pace, 0.5f * s.dynamicZoomStrength), 0.5f, 2.2f);
            }
            paceZoom += (target - paceZoom) * (1.0f - std::exp(-a_dt * 1.5f));
        }

        // how far from the character the minimap's square reaches: across half its side, ahead stretched by the tilt;
        // the corner is the farthest
        float MinimapReach(bool a_inside)
        {
            const auto& s = Settings::Map();
            const float st = std::max(std::sin(s.minimapTilt * kDeg), 0.3f);
            return MinimapRange(a_inside) * std::sqrt(1.0f + 1.0f / (st * st)) * 1.05f;
        }

        bool Shown(Icons::Kind a_kind)
        {
            return Settings::Map().show[static_cast<std::size_t>(a_kind)];
        }

        // ---- markers: what gets an icon, in world space (main thread)
        using Kind = Icons::Kind;

        struct Marker
        {
            RE::NiPoint3 pos;
            Kind         kind;
            RE::FormID   id = 0;
            float        alpha = 1.0f;  // fading in when it turns up, out when it is gone
            RE::FormID   what = 0;      // the thing it is or gives, as the favourites know it (0: nothing to pick)
        };
        std::vector<Marker> statics;  // doors, containers, items, bodies, plants: gathered a few times a second
        float               sinceStatics = kStaticEvery;
        float               sinceQuests = kStaticEvery;

        // the fade, per marker and kind (a resident turned enemy: one icon fades out, the other in). The alpha
        // walks towards 1 while the thing is there and towards 0 once it is gone, never jumps (main thread)
        struct Seen
        {
            float  alpha = 0.0f;
            float  at = 0.0f;  // iconClock it was last brought up to date
            Marker marker;
            RE::NiPoint3 shownAt{};       // where its icon is drawn: eased after where it is (no jerks as it moves)
            bool         placed = false;  // shownAt set
        };
        std::unordered_map<std::uint64_t, Seen> seen;
        float                                   iconClock = 0.0f;

        // clutter: a misc item the game sells as clutter (VendorItemClutter: buckets, brooms, pots, plates, jugs), or
        // one without it (mods' dishes often lack it) whose model is plainly tableware or a household thing
        bool Clutter(RE::TESBoundObject* a_base)
        {
            static const auto keyword = [] {
                const auto data = RE::TESDataHandler::GetSingleton();
                return data ? data->LookupForm<RE::BGSKeyword>(0x0914E9, "Skyrim.esm") : nullptr;
            }();
            static std::unordered_map<RE::FormID, bool> known;
            const auto misc = a_base->As<RE::TESObjectMISC>();
            if (!misc) {
                return false;
            }
            const auto [it, added] = known.try_emplace(a_base->GetFormID(), false);
            if (added) {
                static constexpr std::string_view kWords[] = { "plate", "bowl", "spoon", "fork", "ladle", "jug", "pitcher", "goblet", "tankard",
                    "mug", "cup", "kettle", "bucket", "broom", "basket", "pot0", "ironpot", "claypot", "pan0", "fryingpan", "candlestick",
                    "inkwell", "quill", "dish", "platter", "shovel" };
                std::string path = misc->GetModel() ? misc->GetModel() : "";
                std::ranges::transform(path, path.begin(), [](unsigned char a_c) { return static_cast<char>(std::tolower(a_c)); });
                const auto file = path.substr(path.find_last_of("\\/") + 1);  // the file's own name (folders say little)
                it->second = (keyword && misc->HasKeyword(keyword)) ||
                             std::ranges::any_of(kWords, [&](std::string_view a_w) { return file.contains(a_w); });
            }
            return it->second;
        }

        // a chest or a strongbox, by its model (chests of drawers aside): a container worth a look of its own
        bool Chest(RE::TESBoundObject* a_base)
        {
            static std::unordered_map<RE::FormID, bool> known;
            const auto [it, added] = known.try_emplace(a_base->GetFormID(), false);
            if (added) {
                if (const auto model = a_base->As<RE::TESModel>(); model && model->GetModel()) {
                    std::string path = model->GetModel();
                    std::ranges::transform(path, path.begin(), [](unsigned char a_c) { return static_cast<char>(std::tolower(a_c)); });
                    it->second = (path.contains("chest") && !path.contains("drawer")) || path.contains("strongbox") || path.contains("lockbox");
                }
            }
            return it->second;
        }

        // a model's path, lower case
        std::string ModelOf(RE::TESForm* a_form)
        {
            const auto  model = a_form ? a_form->As<RE::TESModel>() : nullptr;
            std::string path = model && model->GetModel() ? model->GetModel() : "";
            std::ranges::transform(path, path.begin(), [](unsigned char a_c) { return static_cast<char>(std::tolower(a_c)); });
            return path;
        }

        std::optional<Kind> SortItem(RE::TESBoundObject* a_base)
        {
            constexpr RE::FormID kGold = 0xF, kLockpick = 0xA, kDrunk = 0x000B6435;  // Skyrim.esm; the last: the sound of a potion drunk
            const auto           words = a_base->As<RE::BGSKeywordForm>();
            const auto           has = [&](std::initializer_list<std::string_view> a_words) {
                return words && std::ranges::any_of(a_words, [&](std::string_view a_w) { return words->HasKeywordString(a_w); });
            };
            switch (a_base->GetFormType()) {
            case RE::FormType::AlchemyItem:
                {
                    const auto potion = static_cast<RE::AlchemyItem*>(a_base);
                    const auto sound = potion->data.consumptionSound;
                    return !potion->IsFood() ? Kind::kPotion : Kinds::Drink(ModelOf(a_base), sound && sound->GetFormID() == kDrunk) ? Kind::kDrink : Kind::kFood;
                }
            case RE::FormType::Weapon:
                return a_base->GetPlayable() ? std::optional{ Kind::kWeapon } : std::nullopt;
            case RE::FormType::Ammo:
                return a_base->GetPlayable() ? std::optional{ Kind::kAmmo } : std::nullopt;
            case RE::FormType::Armor:
                if (!a_base->GetPlayable()) {
                    return std::nullopt;
                }
                return has({ "ArmorJewelry", "VendorItemJewelry", "ClothingRing", "ClothingNecklace" }) ? Kind::kValuable : Kind::kArmor;
            case RE::FormType::Misc:
                {
                    const auto id = a_base->GetFormID();
                    if (id == kGold) {
                        return Kind::kValuable;
                    }
                    if (id == kLockpick) {
                        return Kind::kKey;
                    }
                    if (ModelOf(a_base).contains("dragonclaw")) {
                        return Kind::kKey;  // it opens a door of its own
                    }
                    if (has({ "VendorItemGem" })) {
                        return ModelOf(a_base).contains("soulgem") ? Kind::kSoulGem : Kind::kValuable;
                    }
                    if (has({ "VendorItemOreIngot", "VendorItemAnimalHide", "VendorItemFireword" })) {
                        return Kind::kMaterial;
                    }
                    if (has({ "VendorItemAnimalPart" })) {
                        return Kind::kAnimalPart;
                    }
                    return Clutter(a_base) ? Kind::kClutter : Kind::kLoot;
                }
            case RE::FormType::Book:
                return has({ "VendorItemRecipe" }) || static_cast<RE::TESObjectBOOK*>(a_base)->IsNoteScroll() || Kinds::Note(ModelOf(a_base)) ? Kind::kNote : Kind::kBook;
            case RE::FormType::Scroll:
                return Kind::kScroll;
            case RE::FormType::SoulGem:
                return Kind::kSoulGem;
            case RE::FormType::KeyMaster:
                return Kind::kKey;
            case RE::FormType::Ingredient:
                return Kind::kLoot;
            default:
                return std::nullopt;
            }
        }

        // what one can use where it stands: crafting stations and beds by what the game's furniture is for, levers, traps,
        // puzzles, shrines, places to gather at
        std::optional<Kind> SortPlace(RE::TESBoundObject* a_base)
        {
            const auto path = ModelOf(a_base);
            if (a_base->Is(RE::FormType::Door)) {
                return Kinds::Portal(path) ? std::optional{ Kind::kPortal } : std::nullopt;
            }
            if (a_base->Is(RE::FormType::Static, RE::FormType::MovableStatic)) {
                return Kinds::Table(path) ? std::optional{ Kind::kTable } : std::nullopt;  // plain scenery: nothing else of it is told
            }
            const bool named = a_base->GetName() && *a_base->GetName();
            const auto furniture = a_base->As<RE::TESFurniture>();
            if (!furniture) {
                const auto kind = Kinds::Activator(path);
                return kind && (named || Kinds::Nameless(*kind, path)) ? kind : std::nullopt;
            }
            if (!named) {
                return std::nullopt;
            }
            using Bench = RE::TESFurniture::WorkBenchData::BenchType;
            const auto bench = furniture->workBenchData.benchType.get();
            bool       lever = false, craft = bench != Bench::kNone && bench != Bench::kCreateObject, chop = false;
            furniture->ForEachKeyword([&](RE::BGSKeyword* a_word) {
                const std::string_view id = a_word && a_word->GetFormEditorID() ? a_word->GetFormEditorID() : "";
                lever = lever || id == "ActivatorLever" || id == "isPullChain";
                chop = chop || id == "FurnitureWoodChoppingBlock";
                craft = craft || (bench != Bench::kNone && Kinds::Any(id, { "Crafting", "isGrainMill", "BYOHCarpenterTable", "BYOHBuildingDrafting" }));
                return RE::BSContainer::ForEachResult::kContinue;
            });
            if (lever) {
                return Kind::kLever;
            }
            if (chop) {
                return Kind::kGather;
            }
            if (craft) {
                return Kind::kCraft;
            }
            if (Kinds::Portal(path)) {
                return Kind::kPortal;
            }
            if (furniture->furnFlags.any(RE::TESFurniture::ActiveMarker::kCanSleep) && Kinds::Bed(path)) {
                return Kind::kBed;
            }
            return furniture->furnFlags.any(RE::TESFurniture::ActiveMarker::kCanSit) && Kinds::Seat(path) ? std::optional{ Kind::kSeat } : std::nullopt;
        }

        // sorted once a base form (main thread); not those made while playing: their ids are used again
        std::optional<Kind> Sorted(RE::TESBoundObject* a_base, std::unordered_map<RE::FormID, std::optional<Kind>>& a_known, std::optional<Kind> (*a_sort)(RE::TESBoundObject*))
        {
            if (a_base->IsDynamicForm()) {
                return a_sort(a_base);
            }
            const auto [it, added] = a_known.try_emplace(a_base->GetFormID());
            if (added) {
                it->second = a_sort(a_base);
            }
            return it->second;
        }

        std::optional<Kind> ItemKind(RE::TESBoundObject* a_base)
        {
            static std::unordered_map<RE::FormID, std::optional<Kind>> known;
            return Sorted(a_base, known, SortItem);
        }

        std::optional<Kind> PlaceKind(RE::TESBoundObject* a_base)
        {
            static std::unordered_map<RE::FormID, std::optional<Kind>> known;
            return Sorted(a_base, known, SortPlace);
        }

        // the merchants' chests (hidden under the floor, where a vendor's goods are kept): every faction's vendor
        // container, read once
        const std::unordered_set<RE::FormID>& MerchantChests()
        {
            static const auto chests = [] {
                std::unordered_set<RE::FormID> out;
                if (const auto data = RE::TESDataHandler::GetSingleton()) {
                    for (const auto faction : data->GetFormArray<RE::TESFaction>()) {
                        if (const auto chest = faction ? faction->vendorData.merchantContainer : nullptr) {
                            out.insert(chest->GetFormID());
                        }
                    }
                }
                logger::info("map: {} merchant chests left off the map", out.size());
                return out;
            }();
            return chests;
        }

        // ---- bodies: a dead one keeps its icon until its inventory was opened, or while it has something to take
        std::mutex                                           bodyLock;  // the container menu's event may come on another thread
        std::unordered_set<RE::FormID>                       lookedInto;
        std::unordered_map<RE::FormID, std::pair<float, bool>> lootCache;  // per body: iconClock it was looked at, something to take

        // an item one can take: not a leveled list (an inventory lists those of the form too - what it might hold,
        // not what it does) and playable
        bool Takeable(RE::TESBoundObject& a_object)
        {
            return !a_object.Is(RE::FormType::LeveledItem) && a_object.GetPlayable();
        }

        bool WorthALook(RE::Actor* a_body)
        {
            const auto id = a_body->GetFormID();
            {
                std::scoped_lock lock(bodyLock);
                if (lookedInto.contains(id)) {
                    return false;
                }
            }
            // the inventory every 2 seconds at most (taking it is not free)
            auto& [at, worth] = lootCache.try_emplace(id, -100.0f, false).first->second;
            if (iconClock - at >= 2.0f || iconClock < at) {
                at = iconClock;
                const auto items = a_body->GetInventory(Takeable);
                worth = std::ranges::any_of(items, [](const auto& a_item) { return a_item.second.first > 0; });
            }
            return worth;
        }

        // a container with something to take (looked at every 2 seconds at most). One the game has not filled yet (never
        // opened: its leveled lists not rolled) counts by what its form holds
        std::unordered_map<RE::FormID, std::pair<float, bool>> itemCache;  // per container: iconClock it was looked at, something in it

        bool HasLoot(RE::TESObjectREFR* a_ref, RE::TESBoundObject* a_base)
        {
            auto& [at, full] = itemCache.try_emplace(a_ref->GetFormID(), -100.0f, true).first->second;
            if (iconClock - at < 2.0f && iconClock >= at) {
                return full;
            }
            at = iconClock;
            if (!a_ref->extraList.HasType<RE::ExtraContainerChanges>()) {
                const auto container = a_base->As<RE::TESContainer>();
                full = false;
                if (container) {
                    container->ForEachContainerObject([&](RE::ContainerObject& a_entry) {
                        full = full || a_entry.count > 0;
                        return full ? RE::BSContainer::ForEachResult::kStop : RE::BSContainer::ForEachResult::kContinue;
                    });
                }
                return full;
            }
            const auto items = a_ref->GetInventory(Takeable);
            full = std::ranges::any_of(items, [](const auto& a_item) { return a_item.second.first > 0; });
            return full;
        }

        // a plant still to pick: flora or a bush with an ingredient, not picked yet
        bool Pickable(RE::TESObjectREFR* a_ref, RE::TESBoundObject* a_base)
        {
            if ((a_ref->formFlags & RE::TESObjectREFR::RecordFlags::kHarvested) != 0) {
                return false;
            }
            if (const auto flora = a_base->As<RE::TESFlora>()) {
                return flora->produceItem != nullptr;
            }
            if (const auto tree = a_base->As<RE::TESObjectTREE>()) {
                return tree->produceItem != nullptr;
            }
            return false;
        }

        // a nirnroot (the game's ingredient, or a mod's plant by its model): its own icon, apart from the other plants
        std::optional<Kind> Nirnroot(RE::TESBoundObject* a_base)
        {
            const RE::TESBoundObject* produce = nullptr;
            if (const auto flora = a_base->As<RE::TESFlora>()) {
                produce = flora->produceItem;
            } else if (const auto tree = a_base->As<RE::TESObjectTREE>()) {
                produce = tree->produceItem;
            }
            constexpr RE::FormID kNirnroot = 0x00059B86, kCrimson = 0x000B701A;  // Skyrim.esm
            if (produce && produce->GetFormID() == kNirnroot) {
                return Kind::kNirnroot;
            }
            if (produce && produce->GetFormID() == kCrimson) {
                return Kind::kCrimson;
            }
            if (const auto model = a_base->As<RE::TESModel>(); model && model->GetModel()) {
                std::string path = model->GetModel();
                std::ranges::transform(path, path.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (path.contains("nirnroot")) {
                    // the game's crimson one: FloraNirnroot01Red.nif (its activator, Blackreach's)
                    const bool red = path.contains("crimson") || path.contains("nirnroot01red") || path.contains("nirnrootred");
                    return red ? Kind::kCrimson : Kind::kNirnroot;
                }
            }
            return std::nullopt;
        }

        std::string Lowered(const char* a_s)
        {
            std::string out = a_s ? a_s : "";
            std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        std::string ModelPath(RE::TESForm* a_form)
        {
            const auto model = a_form ? a_form->As<RE::TESModel>() : nullptr;
            return Lowered(model ? model->GetModel() : nullptr);
        }

        bool HasWord(std::string_view a_text, std::initializer_list<std::string_view> a_words)
        {
            return std::ranges::any_of(a_words, [&](std::string_view a_w) { return a_text.contains(a_w); });
        }

        bool Fishy(std::string_view a_text)
        {
            return HasWord(a_text, { "fish", "salmon", "carp", "betty", "trout", "perch", "pike", "goby" });
        }

        // what a plant or a harvest spot gives: its produce, through leveled lists (their first entry, a few levels down)
        RE::TESForm* Produce(RE::TESBoundObject* a_base)
        {
            RE::TESForm* produce = nullptr;
            if (const auto flora = a_base->As<RE::TESFlora>()) {
                produce = flora->produceItem;
            } else if (const auto tree = a_base->As<RE::TESObjectTREE>()) {
                produce = tree->produceItem;
            }
            for (int depth = 0; produce && depth < 4; ++depth) {
                const auto list = produce->As<RE::TESLevItem>();
                if (!list) {
                    break;
                }
                produce = list->entries.size() > 0 ? list->entries[0].form : nullptr;
            }
            return produce;
        }

        // a part of an animal (or a monster): the game's VendorItemAnimalPart / AnimalHide, or by its model or name
        bool AnimalPart(RE::TESForm* a_item)
        {
            static const auto keywords = [] {
                const auto data = RE::TESDataHandler::GetSingleton();
                return std::array<RE::BGSKeyword*, 2>{ data ? data->LookupForm<RE::BGSKeyword>(0x0914EB, "Skyrim.esm") : nullptr,
                    data ? data->LookupForm<RE::BGSKeyword>(0x0914EA, "Skyrim.esm") : nullptr };
            }();
            if (const auto form = a_item->As<RE::BGSKeywordForm>()) {
                for (const auto keyword : keywords) {
                    if (keyword && form->HasKeyword(keyword)) {
                        return true;
                    }
                }
            }
            const auto text = ModelPath(a_item) + "|" + Lowered(a_item->GetName());
            return HasWord(text, { "tusk", "antler", "horn", "tooth", "teeth", "eye", "scale", "chitin", "feather", "claw", "fang", "talon", "pelt",
                                     "hide", "bone", "shell", "wing", "heart", "taproot", "ivory" });
        }

        // a harvest spot's icon (flora, a tree with produce): by what it gives - a plant's ingredient a plant, an animal's
        // part, a fish, food, a potion, a misc thing as the item itself (one icon for firewood, straw: not a plant)
        Kind HarvestKind(RE::TESBoundObject* a_base)
        {
            if (const auto nirnroot = Nirnroot(a_base)) {
                return *nirnroot;
            }
            const auto produce = Produce(a_base);
            const auto model = ModelPath(a_base);
            if (Fishy(model) || (produce && Fishy(ModelPath(produce) + "|" + Lowered(produce->GetName())))) {
                return Kind::kFish;
            }
            if (!produce) {
                return Kind::kFlora;
            }
            // a garden's or a field's crop stays a plant, whatever it gives
            const bool plant = HasWord(model, { "plant", "flora", "crop", "garden", "landscape\\" });
            if (produce->Is(RE::FormType::Ingredient)) {
                return AnimalPart(produce) ? Kind::kAnimalPart : Kind::kFlora;
            }
            const auto item = produce->As<RE::TESBoundObject>();
            const auto kind = item ? ItemKind(item) : std::nullopt;
            return !kind || (plant && (*kind == Kind::kFood || *kind == Kind::kDrink)) ? Kind::kFlora : *kind;
        }

        // a critter (the game's are activators with a Critter script, spawned near the player): fish in the water, moths,
        // butterflies, dragonflies, torchbugs - by the model (Meshes\Critters\...); their spawners are markers
        std::optional<Kind> CritterKind(RE::TESBoundObject* a_base)
        {
            const auto model = ModelPath(a_base);
            if (model.empty() || model.contains("spawn") || model.contains("marker")) {
                return std::nullopt;
            }
            const bool critter = HasWord(model, { "critter", "moth", "butterfly", "dragonfly", "torchbug", "firefly" });
            if (!critter) {
                return std::nullopt;
            }
            return Fishy(model) ? Kind::kFish : Kind::kCritter;
        }

        // a nirnroot activator picked: activated by the character (kept a while, as the containers looked into), the
        // game's harvested flag, or its emptied model
        bool NirnrootPicked(RE::TESObjectREFR* a_ref, RE::TESBoundObject* a_base)
        {
            if ((a_ref->formFlags & RE::TESObjectREFR::RecordFlags::kHarvested) != 0 || Fog::Searched(a_ref->GetFormID())) {
                return true;
            }
            const auto model = a_base->As<RE::TESModel>();
            if (!model || !model->GetModel()) {
                return false;
            }
            std::string path = model->GetModel();
            std::ranges::transform(path, path.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return path.contains("empty") || path.contains("picked") || path.contains("harvested");
        }

        // how much is left of an ore vein: an activator running the game's MineOreScript (mods' veins use it too), its
        // ResourceCountCurrent (-1: never mined); none - it is no vein
        std::optional<int> OreCount(RE::TESObjectREFR* a_ref)
        {
            const auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
            const auto policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
            if (!policy) {
                return std::nullopt;
            }
            const auto handle = policy->GetHandleForObject(RE::TESObjectREFR::FORMTYPE, a_ref);
            if (handle == policy->EmptyHandle()) {
                return std::nullopt;
            }
            RE::BSTSmartPointer<RE::BSScript::Object> script;
            if (!vm->FindBoundObject(handle, "MineOreScript", script) || !script) {
                return std::nullopt;
            }
            const auto count = script->GetProperty("ResourceCountCurrent");
            return count && count->IsInt() ? count->GetSInt() : -1;
        }

        bool OreLeft(RE::TESObjectREFR* a_ref) { return OreCount(a_ref).value_or(0) != 0; }
        bool Mined(RE::TESObjectREFR* a_ref) { return OreCount(a_ref).value_or(-1) == 0; }  // dug out

        // what the favourites know a thing by: what a plant gives (its ingredient lying about is the same one), else itself;
        // something made while playing: nothing
        RE::FormID What(RE::TESForm* a_base, RE::TESForm* a_gives = nullptr)
        {
            const auto form = a_gives && a_gives->GetName() && *a_gives->GetName() ? a_gives : a_base;
            return form && !form->IsDynamicForm() ? form->GetFormID() : 0;
        }

        // ...and an activator's by its script: a vein's ore, what a butterfly leaves. Once found, for every one of its kind
        RE::FormID WhatOf(RE::TESObjectREFR* a_ref, RE::TESBoundObject* a_base, Kind a_kind)
        {
            if (a_kind == Kind::kNirnroot || a_kind == Kind::kCrimson) {
                return a_kind == Kind::kNirnroot ? 0x00059B86 : 0x000B701A;  // Skyrim.esm's ingredients
            }
            static std::unordered_map<RE::FormID, RE::FormID> known;
            if (const auto it = known.find(a_base->GetFormID()); it != known.end()) {
                return it->second;
            }
            const auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
            const auto policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
            const auto handle = policy ? policy->GetHandleForObject(RE::TESObjectREFR::FORMTYPE, a_ref) : 0;
            if (!policy || handle == policy->EmptyHandle()) {
                return What(a_base);
            }
            std::vector<RE::BSTSmartPointer<RE::BSScript::Object>> scripts;
            {
                RE::BSSpinLockGuard guard(vm->attachedScriptsLock);
                if (const auto it = vm->attachedScripts.find(handle); it != vm->attachedScripts.end()) {
                    for (const auto& script : it->second) {
                        if (script) {
                            scripts.emplace_back(script.get());
                        }
                    }
                }
            }
            for (const auto& script : scripts) {
                for (const char* name : { "Ore", "lootable" }) {
                    const auto value = script->GetProperty(name);
                    const auto object = value && value->IsObject() ? value->GetObject() : nullptr;
                    if (!object) {
                        continue;
                    }
                    auto form = RE::TESForm::LookupByID(static_cast<RE::FormID>(object->GetHandle() & 0xFFFFFFFF));
                    for (int depth = 0; form && depth < 4; ++depth) {  // a list of them: its first
                        if (const auto list = form->As<RE::BGSListForm>()) {
                            form = list->forms.empty() ? nullptr : list->forms[0];
                        } else if (const auto levelled = form->As<RE::TESLevItem>()) {
                            form = levelled->entries.size() > 0 ? levelled->entries[0].form : nullptr;
                        } else {
                            break;
                        }
                    }
                    if (form && form->GetName() && *form->GetName()) {
                        return known[a_base->GetFormID()] = form->GetFormID();
                    }
                }
            }
            return What(a_base);
        }

        // every kind is gathered (the menu can switch one back on any moment); hidden ones are skipped when drawn
        // The things with an icon looked for a frame's share at a time (thousands of references: all at once every quarter
        // second was a spike of a millisecond or two): first the cells in reach told their references', then each looked
        // at, and the lot taken over at the end. Kept by form id between the frames - what unloads meanwhile is not found
        struct StaticsScan
        {
            bool                    active = false;
            RE::FormID              space = 0;
            std::vector<RE::FormID> cells, refs;
            std::size_t             nextCell = 0, nextRef = 0;
            std::vector<Marker>     found;
            // a body turned to ash (a disintegration perk, an ash spawn): the body gone, its things in the ash pile - the
            // icon on the pile (the game links the two either way round)
            std::unordered_set<RE::FormID> ashen;
            std::vector<Marker>            bodies;  // the whole ones: in once every ash pile is known
            std::vector<Marker>            harvests, items;  // plants and harvest spots, things lying about: in once both are known
            std::vector<RE::FormID>        harvestGives, itemBases;  // per harvest spot what it gives, per item its base

            static RE::FormID SpaceNow(RE::PlayerCharacter* a_player)
            {
                const auto cell = a_player->GetParentCell();
                const auto world = cell && !cell->IsInteriorCell() ? a_player->GetWorldspace() : nullptr;
                return world ? world->GetFormID() : cell ? cell->GetFormID() : 0;
            }

            void Stop()
            {
                active = false;
                cells.clear();
                refs.clear();
                found.clear();
                ashen.clear();
                bodies.clear();
                harvests.clear();
                items.clear();
                harvestGives.clear();
                itemBases.clear();
                nextCell = nextRef = 0;
            }

            void Start(RE::PlayerCharacter* a_player)
            {
                Stop();
                const auto tes = RE::TES::GetSingleton();
                if (!tes) {
                    statics.clear();
                    return;
                }
                active = true;
                space = SpaceNow(a_player);
                const auto pos = a_player->GetPosition();
                if (tes->interiorCell) {
                    cells.push_back(tes->interiorCell->GetFormID());
                } else if (const auto grid = tes->gridCells) {
                    for (std::uint32_t x = 0; x < grid->length; ++x) {
                        for (std::uint32_t y = 0; y < grid->length; ++y) {
                            const auto cell = grid->GetCell(x, y);
                            const auto at = cell && cell->IsAttached() ? cell->GetCoordinates() : nullptr;
                            if (at && at->worldX < pos.x + markerRange && at->worldX + 4096.0f > pos.x - markerRange && at->worldY < pos.y + markerRange &&
                                at->worldY + 4096.0f > pos.y - markerRange) {
                                cells.push_back(cell->GetFormID());
                            }
                        }
                    }
                }
                if (const auto world = tes->GetRuntimeData2().worldSpace) {
                    if (const auto sky = world->GetSkyCell()) {
                        cells.push_back(sky->GetFormID());
                    }
                }
            }

            // main thread: on with it for a_ms (< 0: to its end)
            void Step(RE::PlayerCharacter* a_player, double a_ms)
            {
                if (!active) {
                    return;
                }
                if (space != SpaceNow(a_player)) {
                    Stop();  // another place meanwhile
                    return;
                }
                const auto start = std::chrono::steady_clock::now();
                const auto over = [&] { return a_ms >= 0.0 && std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() >= a_ms; };
                for (; nextCell < cells.size(); ++nextCell) {
                    if (over()) {
                        return;
                    }
                    if (const auto cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(cells[nextCell])) {
                        cell->ForEachReferenceInRange(a_player->GetPosition(), markerRange, [&](RE::TESObjectREFR* a_ref) {
                            refs.push_back(a_ref->GetFormID());
                            return RE::BSContainer::ForEachResult::kContinue;
                        });
                    }
                }
                for (; nextRef < refs.size(); ++nextRef) {
                    if (nextRef % 8 == 7 && over()) {
                        ++nextRef;
                        Look(a_player, RE::TESForm::LookupByID<RE::TESObjectREFR>(refs[nextRef - 1]));
                        return;
                    }
                    Look(a_player, RE::TESForm::LookupByID<RE::TESObjectREFR>(refs[nextRef]));
                }
                Finish();
            }

        private:
            void Look(RE::PlayerCharacter* a_player, RE::TESObjectREFR* a_ref)
            {
                const auto& merchants = MerchantChests();
                const auto  ashBody = [&](RE::TESObjectREFR* a_body, RE::TESObjectREFR* a_pile) {
                    const auto actor = a_body ? a_body->As<RE::Actor>() : nullptr;
                    if (actor && actor != a_player && actor->IsDead() && a_pile && !a_pile->IsDeleted() && ashen.insert(actor->GetFormID()).second && WorthALook(actor)) {
                        found.push_back({ a_pile->GetPosition(), Kind::kBody, actor->GetFormID() });
                    }
                };
                const auto base = a_ref ? a_ref->GetBaseObject() : nullptr;
                if (!base || a_ref->IsDeleted()) {
                    return;
                }
                if (const auto ash = a_ref->extraList.GetByType<RE::ExtraAshPileRef>()) {
                    const auto other = ash->ashPileRef.get();
                    if (a_ref->Is(RE::FormType::ActorCharacter)) {
                        ashBody(a_ref, other.get());
                    } else {
                        ashBody(other.get(), a_ref);
                    }
                    if (a_ref->Is(RE::FormType::ActorCharacter)) {
                        return;
                    }
                }
                if (a_ref->IsDisabled()) {
                    return;
                }
                const bool person = a_ref->Is(RE::FormType::ActorCharacter);
                if (!person && Lotd::File() && Lotd::Site(base)) {
                    if (!Lotd::Exhausted(a_ref)) {
                        found.push_back({ a_ref->GetPosition(), Kind::kDig, a_ref->GetFormID() });
                    }
                    return;
                }
                const auto own = person ? std::nullopt : Categories::Of(base);  // one of the player's own categories: over the built-in kind
                if (person) {
                    // the living are taken every frame (Characters); here the dead
                    const auto actor = a_ref->As<RE::Actor>();
                    if (actor && actor != a_player && actor->IsDead() && actor->Is3DLoaded() && WorthALook(actor)) {
                        bodies.push_back({ a_ref->GetPosition(), Kind::kBody, a_ref->GetFormID() });
                    }
                } else if (base->Is(RE::FormType::Door)) {
                    if (own) {
                        found.push_back({ a_ref->GetPosition(), *own, a_ref->GetFormID() });
                    } else if (a_ref->extraList.HasType<RE::ExtraTeleport>()) {
                        found.push_back({ a_ref->GetPosition(), PlaceKind(base).value_or(Kind::kDoor), a_ref->GetFormID() });
                    }
                } else if (base->Is(RE::FormType::Container)) {
                    if (merchants.contains(a_ref->GetFormID()) || (Settings::Map().hideEmpty && !HasLoot(a_ref, base)) ||
                        (Settings::Map().hideSearched && Fog::Searched(a_ref->GetFormID()))) {
                        return;
                    }
                    found.push_back({ a_ref->GetPosition(), own ? *own : Chest(base) ? Kind::kChest : Kind::kContainer, a_ref->GetFormID() });
                } else if (base->Is(RE::FormType::Flora) || base->Is(RE::FormType::Tree)) {
                    if (Pickable(a_ref, base)) {
                        const auto produce = Produce(base);
                        // of a category of one's own by itself, or by what it gives
                        const auto gives = own || !produce ? std::nullopt : Categories::Of(produce->As<RE::TESBoundObject>());
                        harvests.push_back({ a_ref->GetPosition(), own ? *own : gives ? *gives : HarvestKind(base), a_ref->GetFormID() });
                        harvests.back().what = What(base, produce);
                        harvestGives.push_back(produce ? produce->GetFormID() : 0);
                    }
                } else if (base->Is(RE::FormType::Activator)) {
                    // a nirnroot: the game's are activators (their script picks them) - until it was picked
                    if (const auto nirnroot = Nirnroot(base); nirnroot && !NirnrootPicked(a_ref, base)) {
                        found.push_back({ a_ref->GetPosition(), own.value_or(*nirnroot), a_ref->GetFormID() });
                        found.back().what = WhatOf(a_ref, base, *nirnroot);
                        return;
                    }
                    if (!a_ref->Is3DLoaded()) {
                        return;
                    }
                    if (own) {
                        found.push_back({ a_ref->GetPosition(), *own, a_ref->GetFormID() });
                    } else if (const auto critter = CritterKind(base)) {
                        found.push_back({ a_ref->GetPosition(), *critter, a_ref->GetFormID() });
                        found.back().what = WhatOf(a_ref, base, *critter);
                    } else if (const auto place = PlaceKind(base)) {
                        // clay and stone are dug as ore is: until none is left
                        if (*place != Kind::kGather || !base->Is(RE::FormType::Activator) || !Mined(a_ref)) {
                            found.push_back({ a_ref->GetPosition(), *place, a_ref->GetFormID() });
                        }
                    } else if (OreLeft(a_ref)) {
                        found.push_back({ a_ref->GetPosition(), Kind::kOre, a_ref->GetFormID() });
                        found.back().what = WhatOf(a_ref, base, Kind::kOre);
                    }
                } else if (base->Is(RE::FormType::Furniture)) {
                    if (const auto place = !a_ref->Is3DLoaded() ? std::nullopt : own ? own : PlaceKind(base)) {
                        found.push_back({ a_ref->GetPosition(), *place, a_ref->GetFormID() });
                    }
                } else if (base->Is(RE::FormType::Static, RE::FormType::MovableStatic)) {
                    if (const auto place = own ? own : PlaceKind(base); place && a_ref->Is3DLoaded()) {
                        found.push_back({ a_ref->GetPosition(), *place, a_ref->GetFormID() });
                    }
                } else if (a_ref->Is3DLoaded()) {
                    if (const auto kind = own ? own : ItemKind(base)) {
                        // a quest's item is never clutter, whatever it looks like
                        const auto as = *kind == Kind::kClutter && a_ref->extraList.HasQuestObjectAlias() ? Kind::kLoot : *kind;
                        items.push_back({ a_ref->GetPosition(), as, a_ref->GetFormID() });
                        items.back().what = What(base);
                        itemBases.push_back(base->GetFormID());
                    }
                }
            }

            void Finish()
            {
                // a harvest spot with the thing it gives lying on it too (Dynamic Things' firewood, straw: a flora and the item
                // in one place) - one icon, the harvest spot's
                for (std::size_t n = 0; n < items.size(); ++n) {
                    bool twin = false;
                    for (std::size_t h = 0; h < harvests.size() && !twin; ++h) {
                        const auto& a = items[n].pos;
                        const auto& b = harvests[h].pos;
                        const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
                        twin = dx * dx + dy * dy + dz * dz < 64.0f * 64.0f && (harvestGives[h] == itemBases[n] || harvests[h].kind == items[n].kind);
                    }
                    if (!twin) {
                        found.push_back(items[n]);
                    }
                }
                found.insert(found.end(), harvests.begin(), harvests.end());
                // the whole bodies: not those with an ash pile (their icon is on it)
                for (const auto& b : bodies) {
                    if (!ashen.contains(b.id)) {
                        found.push_back(b);
                    }
                }
                std::swap(statics, found);
                Stop();
            }
        } scan;

        // all of it now (the local map opened: the game stands still)
        void GatherStatics(RE::PlayerCharacter* a_player)
        {
            scan.Start(a_player);
            scan.Step(a_player, -1.0);
        }

        // in a fight with the player or a follower right now, and not running from it
        bool Fighting(RE::Actor* a_actor, RE::PlayerCharacter* a_player)
        {
            const auto& rd = a_actor->GetActorRuntimeData();
            if (const auto target = rd.currentCombatTarget.get(); target && (target.get() == a_player || target->IsPlayerTeammate())) {
                const auto combat = rd.combatController;
                return !(combat && combat->state && combat->IsFleeing());
            }
            return false;
        }

        // an enemy: fighting the player or a follower right now and not running from them (a fox or a deer in "combat"
        // only flees; a guard turned on you fights), or, not in that fight yet, hostile and aggressive by nature (a
        // wolf that has not seen you; a fox is "hostile" too, but unaggressive)
        bool Threat(RE::Actor* a_actor, RE::PlayerCharacter* a_player)
        {
            const auto& rd = a_actor->GetActorRuntimeData();
            if (const auto target = rd.currentCombatTarget.get(); target && (target.get() == a_player || target->IsPlayerTeammate())) {
                return Fighting(a_actor, a_player);
            }
            if (!a_actor->IsHostileToActor(a_player)) {
                return false;
            }
            const auto base = a_actor->GetActorBase();
            const bool aggressive = (base && base->GetAggressionLevel() != RE::ACTOR_AGGRESSION::kUnaggressive) ||
                                    a_actor->AsActorValueOwner()->GetActorValue(RE::ActorValue::kAggression) > 0.0f;
            return aggressive;
        }

        // detected by a detect spell: Detect Life, Detect Dead, Aura Whisper (the game's Detect Life archetype, a mod's
        // too) put their effect on each one they find round the caster - not on the caster - and that one glows
        bool Detected(RE::Actor* a_actor)
        {
            const auto target = a_actor->AsMagicTarget();
            const auto list = target ? target->GetActiveEffectList() : nullptr;
            if (!list) {
                return false;
            }
            for (const auto effect : *list) {
                const auto base = effect ? effect->GetBaseObject() : nullptr;
                if (base && base->GetArchetype() == RE::EffectSetting::Archetype::kDetectLife && effect->flags.none(RE::ActiveEffect::Flag::kDispelled)) {
                    return true;
                }
            }
            return false;
        }

        // the characters as they stand this frame, within a_range
        void Characters(RE::PlayerCharacter* a_player, float a_range, std::vector<Marker>& a_out)
        {
            // the setting: characters only while a detect spell finds them (the enemies, or all but the followers)
            const int detect = Settings::Map().detectOnly;
            const auto pos = a_player->GetPosition();
            const auto lists = RE::ProcessLists::GetSingleton();
            for (std::uint32_t i = 0; lists && i < lists->highActorHandles.size(); ++i) {
                const auto ptr = lists->highActorHandles[i].get();
                const auto actor = ptr.get();
                if (!actor || actor->IsDead() || actor->IsDisabled() || !actor->Is3DLoaded() || actor->GetPosition().GetDistance(pos) > a_range) {
                    continue;
                }
                // mannequins (Hearthfire homes, Breezehome): actors of their own race, standing there for the armour
                if (const auto race = actor->GetRace(); race && race->GetFormID() == kMannequinRace) {
                    continue;
                }
                Kind kind;
                if (Threat(actor, a_player)) {
                    kind = Kind::kEnemy;
                } else if (actor->IsPlayerTeammate()) {
                    kind = Kind::kFollower;
                } else if (actor->IsGuard()) {
                    kind = Kind::kGuard;
                } else if (actor->HasKeywordString("ActorTypeNPC")) {
                    kind = Kind::kNpc;
                } else {
                    kind = Kind::kCreature;
                }
                // an enemy already fighting the player or a follower shows without the spell (the setting): found out, no secret
                if (detect != 0 && (kind == Kind::kEnemy || (detect == 2 && kind != Kind::kFollower)) && !Detected(actor) &&
                    !(Settings::Map().detectFighting && kind == Kind::kEnemy && Fighting(actor, a_player))) {
                    continue;
                }
                a_out.push_back({ actor->GetPosition(), kind, actor->GetFormID() });
            }
        }

        bool PerkHeld();  // below

        // what is left off by the icons' distance, the perk the items need, and (inside) by the loot's height: things to take on another storey
        void Narrow(std::vector<Marker>& a_markers, const RE::NiPoint3& a_at, bool a_inside)
        {
            const auto& s = Settings::Map();
            const auto  loot = [](Kind a_kind) {
                switch (a_kind) {
                case Kind::kEnemy:
                case Kind::kGuard:
                case Kind::kNpc:
                case Kind::kFollower:
                case Kind::kCreature:
                case Kind::kDoor:
                case Kind::kQuest:
                case Kind::kLever:
                case Kind::kTrap:
                case Kind::kPuzzle:
                case Kind::kCraft:
                case Kind::kBed:
                case Kind::kShrine:
                case Kind::kPortal:
                case Kind::kTable:
                case Kind::kSeat:
                case Kind::kFishing:
                case Kind::kDig:
                    return false;
                default:
                    return static_cast<std::size_t>(a_kind) < Icons::kCount;  // the player's own: always
                }
            };
            const bool only = s.favMode == 2 && !Favourites::Empty();  // only the favourites of nature, of the items (none picked yet: all)
            const auto other = [&](const Marker& a_m) {
                const bool nature = s.favNature && a_m.kind != Kind::kFishing && a_m.kind != Kind::kGather && Icons::Nature(a_m.kind);
                return (nature || (s.favItems && Icons::Item(a_m.kind))) && !Favourites::Has(a_m.what);
            };
            const bool unseen = !PerkHeld();  // the items' icons need a perk (the setting) the character has not
            std::erase_if(a_markers, [&](const Marker& a_m) {
                return (unseen && Icons::Item(a_m.kind)) || (only && other(a_m)) || (s.iconRange > 0.0f && a_m.pos.GetDistance(a_at) > s.iconRange) ||
                       (a_inside && s.lootHeight > 0.0f && loot(a_m.kind) && std::abs(a_m.pos.z - a_at.z) > s.lootHeight);
            });
        }

        // statics + the characters, fading in and out
        std::vector<Marker> Markers(RE::PlayerCharacter* a_player)
        {
            auto out = statics;
            Characters(a_player, markerRange, out);
            const auto& s = Settings::Map();
            // only what is near enough, when the icons' distance is set (it fades out past it); inside, on this storey
            const auto cell = a_player->GetParentCell();
            Narrow(out, a_player->GetPosition(), cell && cell->IsInteriorCell());
            // fade in what turned up; what is gone stays a moment longer, fading out
            const auto  step = [](float a_fade, float a_dt) { return a_fade > 0.0f ? a_dt / a_fade : 1.0f; };
            const auto  key = [](const Marker& a_m) { return (static_cast<std::uint64_t>(a_m.id) << 8) | static_cast<std::uint64_t>(a_m.kind); };
            // what moves (characters taken as the game moves them - far ones a few times a second -, critters with the
            // statics four times a second) drawn eased after itself, smooth; a jump (a teleport, a load door) at once
            using Clock = std::chrono::steady_clock;
            static Clock::time_point last = Clock::now();
            const auto               now = Clock::now();
            const float              dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.0f, 0.1f);
            last = now;
            const auto ease = [&](Seen& a_e, const Marker& a_m) {
                const float dx = a_m.pos.x - a_e.shownAt.x, dy = a_m.pos.y - a_e.shownAt.y, dz = a_m.pos.z - a_e.shownAt.z;
                if (!a_e.placed || dx * dx + dy * dy + dz * dz > 600.0f * 600.0f) {
                    a_e.shownAt = a_m.pos;
                    a_e.placed = true;
                    return;
                }
                const bool  gathered = a_m.kind == Kind::kFish || a_m.kind == Kind::kCritter;  // moved in steps of kStaticEvery
                const float k = 1.0f - std::exp(-dt * (gathered ? 7.0f : 14.0f));
                a_e.shownAt.x += dx * k;
                a_e.shownAt.y += dy * k;
                a_e.shownAt.z += dz * k;
            };
            for (auto& m : out) {
                auto& e = seen.try_emplace(key(m), Seen{ 0.0f, iconClock, m }).first->second;
                e.alpha = std::min(e.alpha + step(s.iconFadeIn, e.at < 0.0f ? 0.0f : iconClock - e.at), 1.0f);
                e.at = -1.0f;  // there this time
                e.marker = m;
                ease(e, m);
                m.alpha = e.alpha;
                m.pos = e.shownAt;
            }
            for (auto it = seen.begin(); it != seen.end();) {
                auto& e = it->second;
                if (e.at < 0.0f) {
                    e.at = iconClock;
                    ++it;
                    continue;
                }
                e.alpha -= step(s.iconFadeOut, iconClock - e.at);
                e.at = iconClock;
                if (e.alpha <= 0.0f) {
                    it = seen.erase(it);
                    continue;
                }
                auto m = e.marker;
                m.alpha = e.alpha;
                m.pos = e.shownAt;
                out.push_back(m);
                ++it;
            }
            return out;
        }

        // ---- quest targets: where the compass points for each tracked quest - the target itself when it is in this
        // world space (or room), else the first door on the way to it that is
        struct QuestPoint
        {
            RE::ObjectRefHandle ref;  // followed every frame (a target walking about)
            RE::NiPoint3        pos;
            std::string         name;            // the quest's
            RE::FormID          quest = 0;
            bool                active = false;  // set active in the journal (the compass shows it)
            float               beyond = 0.0f;   // a target past doors: the way on from the door here to it (straight, world units)
            RE::NiPoint3        goal;            // where its way on the navmesh goes: the target, or before a door the spot one comes in by it
            bool                door = false;    // a door on the way (goal stays)
            bool                custom = false;  // the destination set on the world map (Set Destination), no quest's
            RE::FormID          space = 0;       // ...set in another space than the character's (0: in this one): its way leads out of here
            bool                ground = false;  // ......on the same ground (a city in a world of its own stands where it does in the big one): shown where it is
            bool                known = true;    // ......else at the door its way leads to, once that is found
        };
        std::vector<QuestPoint> quests;  // main thread: gathered with the statics

        bool HereToo(RE::TESObjectREFR* a_ref, RE::PlayerCharacter* a_player)
        {
            const auto cell = a_player->GetParentCell();
            if (!cell || !a_ref) {
                return false;
            }
            if (cell->IsInteriorCell()) {
                return a_ref->GetParentCell() == cell;
            }
            const auto world = a_player->GetWorldspace();
            return world && a_ref->GetWorldspace() == world;
        }

        RE::FormID SpaceOf(RE::TESObjectCELL* a_cell, RE::TESWorldSpace* a_world)
        {
            return a_cell && a_cell->IsInteriorCell() ? a_cell->GetFormID() : a_world ? a_world->GetFormID() : 0;
        }
        RE::FormID SpaceOf(RE::TESObjectREFR* a_ref) { return SpaceOf(a_ref->GetParentCell(), a_ref->GetWorldspace()); }

        // the world a city's stands in, laid out by the same numbers
        const RE::TESWorldSpace* GroundOf(const RE::TESWorldSpace* a_world)
        {
            using Use = RE::TESWorldSpace::ParentUseFlag;
            for (int i = 0; a_world && a_world->parentWorld && a_world->parentUseFlags.any(Use::kUseLandData, Use::kUseLODData) && i < 8; ++i) {
                a_world = a_world->parentWorld;
            }
            return a_world;
        }

        bool SameGround(RE::TESObjectREFR* a_ref, RE::PlayerCharacter* a_player)
        {
            const auto cell = a_player->GetParentCell();
            const auto its = a_ref->GetParentCell();
            const auto world = a_ref->GetWorldspace();
            return cell && !cell->IsInteriorCell() && !(its && its->IsInteriorCell()) && world && GroundOf(world) == GroundOf(a_player->GetWorldspace());
        }

        // where a door on a quest target's way lets out: its own teleport's marker, else what the way says
        RE::NiPoint3 ExitOf(const RE::TeleportPath::TeleportLink& a_link)
        {
            if (const auto tele = a_link.ref ? a_link.ref->extraList.GetByType<RE::ExtraTeleport>() : nullptr; tele && tele->teleportData) {
                return tele->teleportData->position;
            }
            return a_link.teleportLocation;
        }

        // the spot in front of a door, on its floor: where the game puts one coming in by it (its other side's teleport);
        // the door itself stands in the wall - under it in plan may be the floor of another storey
        RE::NiPoint3 ApproachOf(RE::TESObjectREFR* a_door)
        {
            const auto pos = a_door->GetPosition();
            if (const auto tele = a_door->extraList.GetByType<RE::ExtraTeleport>(); tele && tele->teleportData) {
                if (const auto other = tele->teleportData->linkedDoor.get()) {
                    if (const auto back = other->extraList.GetByType<RE::ExtraTeleport>(); back && back->teleportData && back->teleportData->position.GetDistance(pos) < 600.0f) {
                        return back->teleportData->position;
                    }
                }
            }
            return pos;
        }

        // a destination as it is meant: the world map's puts it on what it shows there - its rough land, or a paper map's sheet hung
        // high in the sky - so its height may be anything
        RE::NiPoint3 Grounded(RE::TESObjectREFR* a_marker);  // below

        void GatherQuests(RE::PlayerCharacter* a_player)
        {
            quests.clear();
            // taken under the player's lock, resolved after it (resolving takes the quests' own locks)
            std::vector<std::pair<RE::TESQuest*, RE::TESQuestTarget*>> targets;
            {
                RE::BSSpinLockGuard guard(a_player->GetQuestTargetsLock());
                for (const auto& [quest, list] : a_player->GetQuestTargets()) {
                    if (!quest || !list || !quest->IsActive()) {  // only the quests set active in the journal (as the compass shows them)
                        continue;
                    }
                    // the miscellaneous ones as a whole: the journal's Miscellaneous entry set active or not
                    if (quest->GetType() == RE::QUEST_DATA::Type::kMiscellaneous && !Fog::MiscShown()) {
                        continue;
                    }
                    for (const auto target : *list) {
                        if (target) {
                            targets.emplace_back(quest, target);
                        }
                    }
                }
            }
            for (const auto& [quest, target] : targets) {
                RE::TESObjectREFR*               at = nullptr;
                RE::NiPointer<RE::TESObjectREFR> held;
                RE::ObjectRefHandle              handle;
                target->GetTargetRef(handle, false, quest);
                held = handle.get();
                float beyond = 0.0f;
                if (held && HereToo(held.get(), a_player)) {
                    at = held.get();
                } else {
                    // the first door on the way that is here; past it the way goes on: from where each door lets out to
                    // the next door, and from the last to the target (straight, a space at a time)
                    const auto& links = target->teleportPath.teleportRefs;
                    for (std::uint32_t i = 0; i < links.size(); ++i) {
                        if (!links[i].ref || !HereToo(links[i].ref, a_player)) {
                            continue;
                        }
                        at = links[i].ref;
                        for (std::uint32_t j = i; j < links.size(); ++j) {
                            const auto next = j + 1 < links.size() && links[j + 1].ref ? links[j + 1].ref->GetPosition() :
                                              held                                    ? held->GetPosition() :
                                                                                        target->teleportPath.end;
                            beyond += ExitOf(links[j]).GetDistance(next);
                        }
                        break;
                    }
                }
                if (at) {
                    const bool door = at != held.get();
                    quests.push_back({ at->CreateRefHandle(), at->GetPosition(), QuestText::Name(quest, target), quest->GetFormID(), quest->IsActive(), beyond,
                        door ? ApproachOf(at) : at->GetPosition(), door });
                }
            }
            // the destination set on the world map: in this world space, or out of it (from a city, a house: the way there)
            if (const auto marker = a_player->GetInfoRuntimeData().playerMapMarker.get(); marker && !marker->IsDisabled()) {
                const bool here = HereToo(marker.get(), a_player), ground = !here && SameGround(marker.get(), a_player);
                const auto space = here ? 0 : SpaceOf(marker.get());
                if (here || space) {
                    quests.push_back({ marker->CreateRefHandle(), Grounded(marker.get()), Lang::T(Lang::S::Destination), 0, false, 0.0f, marker->GetPosition(), false, true, space, ground, here || ground });
                }
            }
        }

        struct Beam
        {
            RE::NiPoint3 target;  // where it ends (the target, or the door towards it)
            RE::NiPoint3 goal;    // where its walking path is searched to (QuestPoint::goal)
            RE::FormID   space = 0;     // ...in another space than this (QuestPoint)
            bool         known = true;
            std::string  name;      // the quest's, or the destination's (shown with the cursor over it)
            float        colour[3]{};
            std::size_t  at = 0;  // ...of the quests
        };

        // ---- what a map picture needs from the game, taken on the main thread
        struct World
        {
            RE::NiPoint3              player;
            float                     tall = 128.0f;
            float                     heading = 0.0f;  // the character's
            float                     yaw = 0.0f;      // the map's up (camera or north)
            bool                      inside = false;
            bool                      skyless = false;  // outside in a world with no sky (Blackreach): underground
            float                     underwater = 0.0f;  // 1: the character's head under water (eased in and out)
            float                     waterLevel = 0.0f;  // ...the surface it is under
            RE::FormID                space = 0;
            RE::FormID                trailSpace = 0;  // the space the way walked is kept for
            std::vector<Marker>       markers;
            struct Target
            {
                RE::NiPoint3 at;
                bool         custom, known;  // the destination set on the world map; where to show it (QuestPoint)
            };
            std::vector<Target>                        quests;
            std::vector<Beam>                          beams;   // where the beams go
        };

        // the beams' targets: one a quest set active in the journal, to its nearest target; or (the setting) one beam
        // only, to the nearest target of any quest. Nearest by the whole way: to where it is shown here (the target, or
        // the door towards it) and on past the doors to the target itself - a door close by to a far place is far
        std::vector<Beam> BeamTargets(const RE::NiPoint3& a_player)
        {
            std::vector<Beam> out;
            if (!Settings::Map().questBeam) {
                return out;
            }
            const auto distance = [&](const QuestPoint& a_q) {
                const float dx = a_q.pos.x - a_player.x, dy = a_q.pos.y - a_player.y;
                return std::sqrt(dx * dx + dy * dy) + a_q.beyond;
            };
            std::map<RE::FormID, const QuestPoint*> nearest;  // per quest, or (one beam) all under 0
            const bool                              one = Settings::Map().beamNearest;
            const QuestPoint*                       destination = nullptr;
            for (const auto& q : quests) {
                if (q.custom) {
                    destination = &q;
                    continue;
                }
                if (!one && !q.active) {
                    continue;
                }
                auto& best = nearest[one ? 0 : q.quest];
                if (!best || distance(q) < distance(*best)) {
                    best = &q;
                }
            }
            // the colours: the first as set, the others (one a quest, the setting) from a palette in the quests' order - a quest
            // keeps its colour while the others come and go only as far as their order allows
            static constexpr float kPalette[][3] = { { 0.35f, 0.75f, 1.0f }, { 0.55f, 1.0f, 0.45f }, { 1.0f, 0.45f, 0.75f }, { 0.75f, 0.55f, 1.0f }, { 1.0f, 0.55f, 0.3f } };
            const auto& look = Settings::Map().look;
            std::size_t n = 0;
            for (const auto& [quest, q] : nearest) {
                Beam b{ q->pos, q->goal, 0, true, q->name };
                b.at = static_cast<std::size_t>(q - quests.data());
                const float* c = n == 0 || !look.beamColours ? look.beamColor : kPalette[(n - 1) % std::size(kPalette)];
                std::copy_n(c, 3, b.colour);
                out.push_back(std::move(b));
                ++n;
            }
            if (destination && Settings::Map().destinationBeam && Shown(Kind::kDestination)) {
                Beam b{ destination->pos, destination->goal, destination->space, destination->known, destination->name };
                b.at = static_cast<std::size_t>(destination - quests.data());
                std::copy_n(look.destinationColor, 3, b.colour);
                out.push_back(std::move(b));
            }
            return out;
        }

        void TakeSun();
        std::optional<RE::NiPoint3> DoorTo(const RE::NiPoint3& a_goal, RE::FormID a_space);  // below

        World TakeWorld(RE::PlayerCharacter* a_player, bool a_local)
        {
            TakeSun();
            World w;
            w.player = a_player->GetPosition();
            w.tall = a_player->GetHeight() > 1.0f ? a_player->GetHeight() : 128.0f;
            w.heading = Settings::Map().pointerCamera ? CameraYaw(a_player, false) : a_player->GetAngleZ();  // where the camera looks, or where the body faces
            w.yaw = a_local ? 0.0f : CameraYaw(a_player);
            const auto cell = a_player->GetParentCell();
            w.inside = cell && cell->IsInteriorCell();
            if (const auto ws = a_player->GetWorldspace(); ws && !w.inside) {
                w.skyless = ws->flags.any(RE::TESWorldSpace::Flag::kNoSky);
            }
            {
                // the head under water (most of the height submerged): eased over a quarter of a second
                static float dived = 0.0f;
                const bool   under = Settings::Map().look.seeUnderwater && a_player->GetSubmergeLevel(a_player->GetPositionZ(), cell) >= 0.85f;
                const float  step = a_local ? 1.0f : std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.1f) / 0.25f;
                dived = std::clamp(dived + (under ? step : -step), 0.0f, 1.0f);
                w.underwater = dived;
                w.waterLevel = a_player->GetWaterHeight();
            }
            w.space = MapMesh::CurrentSpace();
            w.trailSpace = StaticsScan::SpaceNow(a_player);
            if (a_local) {
                // the game paused: no fading, everything as it is
                w.markers = statics;
                Characters(a_player, markerRange, w.markers);
                Narrow(w.markers, w.player, w.inside);
            } else {
                w.markers = Markers(a_player);
            }
            for (auto& q : quests) {
                if (const auto ref = q.ref.get()) {
                    q.pos = ref->GetPosition();
                    if (!q.door) {
                        q.goal = q.pos;
                    }
                    if (q.custom) {
                        q.pos = Grounded(ref.get());
                    }
                    if (q.space && !q.ground) {
                        const auto door = DoorTo(q.goal, q.space);
                        q.known = door.has_value();
                        q.pos = door.value_or(q.pos);
                    }
                }
                w.quests.push_back({ q.pos, q.custom, q.known });
            }
            w.beams = BeamTargets(w.player);
            return w;
        }

        // a tilted orthographic view: x across the screen, y up it, seen from a_tilt degrees above the floor
        struct Ortho
        {
            RE::NiPoint3 center;
            float        yaw, tilt;
            float        halfH;  // world units from the centre to the top edge
            float        width, height;

            float Scale() const { return height * 0.5f / halfH; }  // px per world unit

            std::pair<float, float> ToScreen(const RE::NiPoint3& a_p) const
            {
                const float fx = std::sin(yaw), fy = std::cos(yaw), rx = std::cos(yaw), ry = -std::sin(yaw);
                const float st = std::sin(tilt), ct = std::cos(tilt);
                const float dx = a_p.x - center.x, dy = a_p.y - center.y, dz = a_p.z - center.z;
                const float s = Scale();
                return { width * 0.5f + (dx * rx + dy * ry) * s, height * 0.5f - ((dx * fx + dy * fy) * st + dz * ct) * s };
            }

            // the same projection as a clip-space matrix for MapMesh
            void Fill(MapMesh::View& a_view) const
            {
                const float fx = std::sin(yaw), fy = std::cos(yaw), rx = std::cos(yaw), ry = -std::sin(yaw);
                const float st = std::sin(tilt), ct = std::cos(tilt);
                const float R = halfH;
                const float rows[3][3] = { { rx, ry, 0.0f }, { fx * st, fy * st, ct }, { fx * ct, fy * ct, -st } };
                // the depth: 4 R either way, never under 100000 units (zoomed in close, or seen nearly edge on with the map
                // moved off the character, the far hills and the near ground would fall out of it and vanish)
                const float axis[3] = { height / (width * R), 1.0f / R, 1.0f / (2.0f * std::max(4.0f * R, 100000.0f)) };
                for (int r = 0; r < 3; ++r) {
                    a_view.rows[r][0] = rows[r][0] * axis[r];
                    a_view.rows[r][1] = rows[r][1] * axis[r];
                    a_view.rows[r][2] = rows[r][2] * axis[r];
                    a_view.rows[r][3] = -(rows[r][0] * center.x + rows[r][1] * center.y + rows[r][2] * center.z) * axis[r];
                }
                a_view.rows[2][3] += 0.5f;
                a_view.rows[3][0] = a_view.rows[3][1] = a_view.rows[3][2] = 0.0f;
                a_view.rows[3][3] = 1.0f;
            }
        };

        // towards the game's sun, as the maps have it: never lower than 45 degrees (or everything lies in the shade) nor higher
        // than 70 (or nothing throws one); at night a light like the moon's. In steps, each glided over (SunGlide): it means the shadows drawn anew
        // (Look::liveSun: as it moves, every frame)
        SunGlide             sunGlide;  // main thread writes (TakeSun), under sunLock
        std::mutex           sunLock;

        // the sky's light as it is now: where from, and how much of the night is in it
        std::pair<std::array<float, 3>, float> SkyLight()
        {
            std::scoped_lock guard(sunLock);
            return { sunGlide.now, sunGlide.night };
        }

        // 0 by day, 1 at night, between the two while the sun rises and sets (the climate's own hours)
        float NightNow(const RE::Sky* a_sky)
        {
            if (!a_sky) {
                return 0.0f;
            }
            float rise[2]{ 5.0f, 8.0f }, set[2]{ 17.5f, 20.0f };
            if (const auto climate = a_sky->currentClimate) {
                const auto& t = climate->timing;  // in tens of minutes
                if (t.sunrise.begin < t.sunrise.end && t.sunrise.end < t.sunset.begin && t.sunset.begin < t.sunset.end) {
                    rise[0] = t.sunrise.begin / 6.0f, rise[1] = t.sunrise.end / 6.0f;
                    set[0] = t.sunset.begin / 6.0f, set[1] = t.sunset.end / 6.0f;
                }
            }
            const float hour = a_sky->currentGameHour;
            const float day = std::min((hour - rise[0]) / (rise[1] - rise[0]), (set[1] - hour) / (set[1] - set[0]));
            return 1.0f - std::clamp(day, 0.0f, 1.0f);
        }

        void TakeSun()  // main thread
        {
            constexpr std::array<float, 3> kNight{ -0.4511f, 0.5514f, 0.7018f };
            const auto                     sky = RE::Sky::GetSingleton();
            const auto                     sun = sky ? sky->sun : nullptr;
            std::array<float, 3>           to = kNight;
            RE::NiPoint3                   d;
            if (sun && sky->root && sun->sunBaseNode && sky->mode.get() == RE::Sky::Mode::kFull) {
                d = sun->sunBaseNode->world.translate - sky->root->world.translate;  // the disc on the sky's dome round the camera
                const float far_ = d.Length(), flat = std::hypot(d.x, d.y);
                if (std::isfinite(far_) && far_ > 1.0f && d.z > far_ * 0.02f) {
                    const float up = std::clamp(std::atan2(d.z, flat), 0.7854f, 1.2217f);
                    const float ax = flat > far_ * 0.01f ? d.x / flat : -0.6332f, ay = flat > far_ * 0.01f ? d.y / flat : 0.7740f;
                    to = { ax * std::cos(up), ay * std::cos(up), std::sin(up) };
                }
            }
            std::scoped_lock guard(sunLock);
            const double     time = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            if (sunGlide.Step(to, NightNow(sky), Settings::Map().look.liveSun, time) && Settings::Map().debugLog) {
                logger::info("the sun: its disc at {:.0f} {:.0f} {:.0f} from the camera, on the map from {:.2f} {:.2f} {:.2f}, hour {:.1f}, night {:.2f}", d.x, d.y, d.z, to[0], to[1], to[2], sky ? sky->currentGameHour : 0.0f, NightNow(sky));
            }
        }

        // the look and the cut of a picture (any thread: settings and a World only)
        MapMesh::View MeshView(const World& a_world, float a_w, float a_h)
        {
            const auto&   s = Settings::Map();
            MapMesh::View v;
            v.width = static_cast<int>(a_w);
            v.height = static_cast<int>(a_h);
            v.player = a_world.player;
            // inside the ceiling goes (everything this far over the feet); outside the objects over the character (not the
            // landscape): a world with no sky's roof (Blackreach), elsewhere as set
            const bool cutOn = a_world.inside ? s.cut : a_world.skyless ? s.cutUnderground : s.cutOutside;
            v.cut = !cutOn ? 1.0e7f : a_world.inside ? s.cutHeight : s.cutHeightOutside;
            v.cutObjects = !a_world.inside;
            v.space = a_world.space;
            const auto& l = s.look;
            v.ground[3] = l.groundOpacity;
            v.geometry[3] = l.geometryOpacity;
            v.lines[0] = l.grid ? l.gridSize : 0.0f;
            v.lines[1] = l.contours ? l.contourStep : 0.0f;
            v.lines[2] = l.lineStrength;
            v.lines[3] = l.shadows;
            v.sun = !a_world.inside && !a_world.skyless;
            v.smooth = l.smooth;
            if (v.sun) {
                const auto [from, night] = SkyLight();
                std::ranges::copy(from, v.sunDir);
                v.night = night;
            }
            v.shade[0] = l.depthShade;
            v.shade[1] = a_world.inside ? 1.0f : 0.0f;
            v.shade[3] = s.debugColours ? 1.0f : 0.0f;  // the diagnostics: coloured by what each surface is
            v.fadeTime = l.fadeTime;
            v.roads[3] = l.roads ? 1.0f + (l.roadWidth - 1.0f) * 150.0f : 0.0f;  // on; past 1: widened by that many world units
            v.water[3] = l.water ? 1.0f : 0.0f;
            v.under[0] = a_world.waterLevel;
            v.under[1] = l.water ? a_world.underwater : 0.0f;
            v.under[2] = l.materials ? 1.0f : 0.0f;
            v.distant = l.distant;
            v.leaves[3] = l.leafOpacity;
            v.trees = l.trees;
            v.farTrees = l.trees && l.farTrees;
            v.plants = l.plants;
            v.grass = l.grass;
            return v;
        }

        // the fog of war on a picture (the minimap's, the local map's): its look, or none
        void FogLook(MapMesh::View& a_view, bool a_on)
        {
            const auto& l = Settings::Map().look;
            for (int i = 0; i < 3; ++i) {
                a_view.fog[i] = l.fogColor[i];
            }
            a_view.fog[3] = a_on ? l.fogOpacity : 0.0f;
            a_view.fogNoise = l.fogNoise;
        }

        // how much of a thing the fog leaves to see on a map (1 where it was seen, less under the fog)
        float FogLeaves(bool a_local, RE::FormID a_space, const RE::NiPoint3& a_at)
        {
            const auto& s = Settings::Map();
            if (!s.fog || !s.fogHideIcons || !(a_local ? s.fogLocal : s.fogMinimap)) {
                return 1.0f;
            }
            const float t = std::clamp((Fog::Seen(a_space, a_at.x, a_at.y) - 0.1f) / 0.7f, 0.0f, 1.0f);
            return 1.0f - (1.0f - t * t * (3.0f - 2.0f * t)) * s.look.fogOpacity;
        }

        // ---- a map picture with its markers, built on the main thread, drawn by the HUD element
        using P2 = std::pair<float, float>;

        struct ScreenIcon
        {
            float x, y;
            Kind  kind;
            float alpha;
            float      shade = 1.0f;  // darker on another level than the character's
            RE::FormID id = 0;         // the reference (a quest target: its index in quests)
            int        count = 1;      // icons of its kind merged into it (close together on the picture)
            float      wx = 0, wy = 0; // where it is in the world (grouped by: the same whichever way the map turns)
            float      wz = 0;
            RE::FormID what = 0;       // what the favourites know it by (a group: of one thing only), and it is one of them
            bool       fav = false;
        };
        // on another level than the character (an upper floor, a cellar, a ledge above): dimmer the farther up or down
        float LevelShade(float a_dz)
        {
            return 1.0f - 0.6f * std::clamp((std::abs(a_dz) - 200.0f) / 400.0f, 0.0f, 1.0f);
        }

        struct Frame
        {
            bool                         has = false;
            bool                         local = false;  // the local map (in the map menu), not the minimap
            bool                         round = false;
            float                        mx0 = 0, my0 = 0, mx1 = 0, my1 = 0;  // the picture on the screen
            float                        px = 0, py = 0;                      // the character on it
            std::vector<ScreenIcon>      icons;
            std::vector<ScreenIcon>      quests;         // quest targets (pulled onto the rim when past it)
            std::vector<std::array<float, 3>> trail;     // the way walked: its dots (x, y, how opaque)
            std::vector<std::vector<P2>> beams;          // the beams to the quest targets (each from the character)
            std::vector<std::array<float, 3>> beamColours;  // ...each one's colour
            std::vector<std::string>          beamNames;    // ...and what it leads to
            std::vector<std::size_t>          beamQuests;   // ...of the quests
            std::vector<std::pair<bool, bool>> beamEnds;    // ...whether it begins at the character, ends at its target (else cut off by the picture's edge)
            int                               hoverBeam = -1;  // the local map: the beam under the cursor (its name shown by it)
            float                             hoverX = 0, hoverY = 0;
            float                        arrowAngle = 0.0f;
            std::array<P2, 4>            compass{};      // north, east, south, west: their ways on the screen (unit; 0: none)
            float                        alpha = 1.0f;   // the whole map: fading in or out
            float                        cursorX = -1.0f, cursorY = -1.0f;  // the local map: the menu's cursor (drawn over the map)
            bool                         padCursor = false;  // ...the gamepad's pick on the legend instead (no cursor drawn)
            bool                         padRing = false;    // ...or its ring over the map
            float                        ringOn = 0.0f;      // ...how far in its look over an icon (0..1)
            std::string                  title;          // the local map: where the character is (the minimap: its name under it, the setting)
            bool                         cleared = false;  // the place is cleared (the game's mark): "Cleared" under its name
            int                          hover = -1;     // the local map: the icon under the cursor (in icons, or in quests)
            bool                         hoverQuest = false;
            std::string                  hoverName;      // ...and what it is (a door: where it leads)
            int                          hoverTele = 0;  // a quest's mark, the destination: its key goes there (1), pressed once (2), not now (3)
            int                          hoverFav = 0;   // ...its key puts it into the favourites (1), takes it out (2), or there are several things in it (3)
            std::optional<MapMesh::View> view;
        };
        std::mutex frameLock;
        std::shared_ptr<const Frame> frame;       // the minimap
        std::shared_ptr<const Frame> localFrame;  // the local map

        // ---- the beams' ways: the walking path over the navmesh (Pathing) while it is for that target and still runs
        // by the character, else straight (main thread)
        std::vector<Pathing::Found> pathsNow;  // the last paths found, with their targets
        RE::FormID                  pathsSpace = 0;  // ...and the space they start in: the character's
        float                       sincePath = 1.0f;

        // how far a point is from a leg of a path: across (x, y), and what it is over or under the leg there past a
        // step's height counted twice (a leg on another storey right overhead is not the one the character is on)
        float ToSegment(const RE::NiPoint3& a_p, const RE::NiPoint3& a_a, const RE::NiPoint3& a_b)
        {
            const float dx = a_b.x - a_a.x, dy = a_b.y - a_a.y, len = dx * dx + dy * dy;
            const float t = len > 0.0f ? std::clamp(((a_p.x - a_a.x) * dx + (a_p.y - a_a.y) * dy) / len, 0.0f, 1.0f) : 0.0f;
            const float x = a_a.x + dx * t - a_p.x, y = a_a.y + dy * t - a_p.y;
            const float dz = std::max(std::abs(a_a.z + (a_b.z - a_a.z) * t - a_p.z) - 100.0f, 0.0f) * 2.0f;
            return std::sqrt(x * x + y * y) + dz;
        }

        // a way from where the character is now: the rest of a_path from its leg nearest to the character (among those that start
        // within a_ahead of its beginning); none: the character left it (no leg within a_off)
        std::optional<std::vector<RE::NiPoint3>> Along(const RE::NiPoint3& a_player, const std::vector<RE::NiPoint3>& a_path, float a_ahead, float a_off)
        {
            std::size_t leg = 0;
            float       best = FLT_MAX, along = 0.0f;
            for (std::size_t i = 0; i + 1 < a_path.size() && along < a_ahead; ++i) {
                if (const float d = ToSegment(a_player, a_path[i], a_path[i + 1]); d < best) {
                    best = d;
                    leg = i;
                }
                along += a_path[i].GetDistance(a_path[i + 1]);
            }
            if (best >= a_off) {
                return std::nullopt;
            }
            std::vector<RE::NiPoint3> out{ a_player };
            out.insert(out.end(), a_path.begin() + static_cast<std::ptrdiff_t>(leg) + 1, a_path.end());
            return out;
        }

        const Pathing::Found* WayTo(const RE::NiPoint3& a_goal, RE::FormID a_space)  // a_space 0: in this one
        {
            for (const auto& f : pathsNow) {
                if (f.path.size() >= 2 && f.goal.space == (a_space ? a_space : pathsSpace) && f.goal.at.GetDistance(a_goal) < 200.0f) {
                    return &f;
                }
            }
            return nullptr;
        }

        RE::NiPoint3 Grounded(RE::TESObjectREFR* a_marker)
        {
            auto       at = a_marker->GetPosition();
            const auto cell = a_marker->GetParentCell();
            if (cell && cell->IsInteriorCell()) {
                return at;
            }
            const auto space = SpaceOf(a_marker);
            float      land = 0.0f;
            const auto off = [&](float a_ground) { return at.z > a_ground + 2500.0f || at.z < a_ground - 300.0f; };  // (over it may be a bridge, a tower)
            if (const auto tes = RE::TES::GetSingleton(); space == pathsSpace && tes && tes->GetLandHeight(at, land)) {
                at.z = off(land) ? land : at.z;
            } else if (const auto f = WayTo(at, space); f && off(f->height)) {
                at.z = f->height;
            }
            return at;
        }

        // the door the way to another space leaves this one by
        std::optional<RE::NiPoint3> DoorTo(const RE::NiPoint3& a_goal, RE::FormID a_space)
        {
            const auto f = WayTo(a_goal, a_space);
            return f ? std::optional{ f->path.back() } : std::nullopt;
        }

        // empty: not known (yet)
        std::vector<RE::NiPoint3> BeamWay(const RE::NiPoint3& a_player, const Beam& a_beam)
        {
            if (const auto f = WayTo(a_beam.goal, a_beam.space)) {
                auto way = Along(a_player, f->path, 2000.0f, 400.0f);
                if (!way) {
                    // the character left it (a new one is on its way): still along it from its nearest leg - straight to the target
                    // would cut through the walls
                    way = Along(a_player, f->path, FLT_MAX, FLT_MAX);
                }
                // the last steps to a target the navmesh does not quite reach; far off it (up a cliff): the way ends where one can walk to
                if ((f->there ? f->gap < 1500.0f : a_beam.target.GetDistance(way->back()) < 300.0f) && way->back().GetDistance(a_beam.target) > 1.0f) {
                    way->push_back(a_beam.target);
                }
                return std::move(*way);
            }
            return a_beam.space || Pathing::Walkable(pathsSpace) ? std::vector<RE::NiPoint3>{} : std::vector{ a_player, a_beam.target };
        }

        // main thread: the ways asked for twice a second, and taken in as they come
        std::uint64_t pathsVersion = 0;

        void TakePaths()
        {
            if (const auto version = Pathing::Version(); version != pathsVersion) {
                pathsVersion = version;
                pathsNow = Pathing::Paths();
            }
        }

        void UpdatePath(RE::PlayerCharacter* a_player, float a_dt, bool a_now)
        {
            const auto marked = std::ranges::find(quests, true, &QuestPoint::custom);
            if (quests.empty() || (!Settings::Map().questBeam && marked == quests.end())) {
                return;
            }
            sincePath += a_dt;
            if (const auto space = SpaceOf(a_player->GetParentCell(), a_player->GetWorldspace()); space && (sincePath >= 0.5f || a_now || space != pathsSpace)) {
                sincePath = 0.0f;
                if (space != pathsSpace) {
                    pathsSpace = space;
                    pathsNow.clear();
                    Pathing::Clear();
                }
                std::vector<Pathing::Goal> goals;
                for (const auto& beam : BeamTargets(a_player->GetPosition())) {
                    goals.push_back({ beam.goal, beam.space ? beam.space : space, marked != quests.end() && beam.at == static_cast<std::size_t>(marked - quests.begin()) });
                }
                if (marked != quests.end() && std::ranges::none_of(goals, &Pathing::Goal::loose)) {  // its beam off: the ground under it all the same
                    goals.push_back({ marked->goal, marked->space ? marked->space : space, true });
                }
                Pathing::Request(space, a_player->GetPosition(), goals);
            }
            TakePaths();
        }

        void ClearFrame()
        {
            std::scoped_lock lock(frameLock);
            frame = nullptr;
        }

        // how far into its group each icon is (0: on its own, 1: merged), eased over a moment: icons slide together
        // into a group and out of it, never jump (one set a picture: the minimap and the local map zoom apart)
        struct Joining
        {
            float         p = 0.0f;               // into its group
            float         cx = 0, cy = 0, cz = 0; // the group's middle in the world (followed smoothly when it changes)
            std::uint64_t seen = 0;               // the frame it was last on the picture
        };
        struct Joinings
        {
            std::unordered_map<RE::FormID, Joining> of;
            std::uint64_t                           frame = 0;
            std::chrono::steady_clock::time_point   last{};
        };
        Joinings joinings[2];  // the minimap, the local map

        constexpr float kJoinRate = 12.0f;  // per second: about a quarter of a second to merge or part

        float Ease(float a_t)
        {
            return a_t * a_t * (3.0f - 2.0f * a_t);
        }

        // icons of one kind close together (a room of barrels) merged into one at their middle, bigger the more it
        // holds; zoomed in they part again (the setting). Close in the world, by the map's scale (a_pxPerUnit): the
        // same groups whichever way a tilted map turns (on the screen the distances change as it turns - icons would
        // join and part all the time); measured from each group's first icon, so a group does not creep. Merging and
        // parting is eased: the icons slide to the group's middle as it fades in, and back out as it fades away
        template <class ToScreen>
        void GroupIcons(std::vector<ScreenIcon>& a_icons, float a_pxPerUnit, bool a_local, ToScreen&& a_toScreen)
        {
            const auto& s = Settings::Map();
            auto&       state = joinings[a_local ? 1 : 0];
            const auto  clock = std::chrono::steady_clock::now();
            const float dt = state.last == std::chrono::steady_clock::time_point{} ? 0.0f : std::min(std::chrono::duration<float>(clock - state.last).count(), 0.25f);
            state.last = clock;
            const std::uint64_t frameNo = ++state.frame;
            const float         step = 1.0f - std::exp(-kJoinRate * dt);
            if (a_pxPerUnit <= 0.0f) {
                return;
            }

            // the groups as they are now
            const float                           reach = 14.0f * (screenH / 1080.0f) * s.iconSize / a_pxPerUnit;  // about an icon across, in world units
            std::vector<std::vector<std::size_t>> groups;
            std::vector<P2>                       first;  // per group: its first icon in the world
            for (std::size_t n = 0; n < a_icons.size(); ++n) {
                const auto& i = a_icons[n];
                std::size_t at = groups.size();
                if (s.groupIcons) {
                    for (std::size_t g = 0; g < groups.size(); ++g) {
                        const float dx = first[g].first - i.wx, dy = first[g].second - i.wy;
                        if (a_icons[groups[g][0]].kind == i.kind && a_icons[groups[g][0]].fav == i.fav && dx * dx + dy * dy < reach * reach) {
                            at = g;
                            break;
                        }
                    }
                }
                if (at == groups.size()) {
                    groups.push_back({ n });
                    first.push_back({ i.wx, i.wy });
                } else {
                    groups[at].push_back(n);
                }
            }

            std::vector<ScreenIcon> out;
            // a group's icon: at its middle, holding a_count, seen as much as a_seen
            const auto merged = [&](const ScreenIcon& a_like, float a_x, float a_y, const std::vector<std::size_t>& a_members, float a_alpha, float a_shade, float a_seen) {
                ScreenIcon g = a_like;
                if (!std::ranges::all_of(a_members, [&](std::size_t a_n) { return a_icons[a_n].what == a_like.what; })) {
                    g.what = 0;  // several things
                }
                g.x = a_x;
                g.y = a_y;
                g.count = static_cast<int>(a_members.size());
                g.alpha = a_alpha * a_seen;
                g.shade = a_shade;
                out.push_back(g);
            };
            // icons parting from a group gone: by the middle they leave (to a few units), their group fading out there
            std::map<std::tuple<int, int, int, Kind, bool>, std::vector<std::size_t>> parting;

            for (const auto& members : groups) {
                const bool together = members.size() > 1;
                float      mx = 0, my = 0, mz = 0;
                for (const auto n : members) {
                    mx += a_icons[n].wx;
                    my += a_icons[n].wy;
                    mz += a_icons[n].wz;
                }
                const float count = static_cast<float>(members.size());
                mx /= count;
                my /= count;
                mz /= count;
                float least = 1.0f, alpha = 0.0f, shade = 0.0f;
                for (const auto n : members) {
                    const auto& i = a_icons[n];
                    auto&       j = state.of[i.id];
                    const bool  fresh = j.seen + 1 < frameNo || i.id == 0;  // not on the last picture: no easing from what it was then
                    j.seen = frameNo;
                    if (together) {
                        if (fresh || j.p <= 0.0f) {
                            j.cx = mx, j.cy = my, j.cz = mz;
                        } else {
                            j.cx += (mx - j.cx) * step, j.cy += (my - j.cy) * step, j.cz += (mz - j.cz) * step;
                        }
                        j.p = fresh ? 1.0f : std::min(j.p + (1.0f - j.p) * step + 0.002f, 1.0f);
                    } else {
                        j.p = fresh ? 0.0f : std::max(j.p - j.p * step - 0.002f, 0.0f);
                    }
                    least = std::min(least, j.p);
                    alpha = std::max(alpha, i.alpha);
                    shade = std::max(shade, i.shade);
                }
                if (!together) {
                    const auto& i = a_icons[members[0]];
                    const auto& j = state.of[i.id];
                    if (j.p > 0.0f) {
                        const auto q = [](float a_v) { return static_cast<int>(std::lround(a_v / 8.0f)); };
                        parting[{ q(j.cx), q(j.cy), q(j.cz), i.kind, i.fav }].push_back(members[0]);
                    } else {
                        out.push_back(i);
                    }
                    continue;
                }
                const auto [gx, gy] = a_toScreen(RE::NiPoint3{ mx, my, mz });
                // the members sliding in, fading as the group comes
                const float fadeIn = Ease(least);
                if (fadeIn < 1.0f) {
                    for (const auto n : members) {
                        auto        i = a_icons[n];
                        const auto& j = state.of[i.id];
                        const auto [jx, jy] = a_toScreen(RE::NiPoint3{ j.cx, j.cy, j.cz });
                        const float t = Ease(j.p);
                        i.x += (jx - i.x) * t;
                        i.y += (jy - i.y) * t;
                        i.alpha *= 1.0f - fadeIn;
                        out.push_back(i);
                    }
                }
                if (fadeIn > 0.0f) {
                    merged(a_icons[members[0]], gx, gy, members, alpha, shade, fadeIn);
                }
            }
            for (const auto& [where, members] : parting) {
                const auto& c = state.of[a_icons[members[0]].id];
                const auto [gx, gy] = a_toScreen(RE::NiPoint3{ c.cx, c.cy, c.cz });
                float most = 0.0f, alpha = 0.0f, shade = 0.0f;
                for (const auto n : members) {
                    most = std::max(most, state.of[a_icons[n].id].p);
                    alpha = std::max(alpha, a_icons[n].alpha);
                    shade = std::max(shade, a_icons[n].shade);
                }
                const float fadeIn = members.size() > 1 ? Ease(most) : 0.0f;
                for (const auto n : members) {
                    auto        i = a_icons[n];
                    const float t = Ease(state.of[i.id].p);
                    i.x += (gx - i.x) * t;
                    i.y += (gy - i.y) * t;
                    i.alpha *= 1.0f - fadeIn;
                    out.push_back(i);
                }
                if (fadeIn > 0.0f) {
                    merged(a_icons[members[0]], gx, gy, members, alpha, shade, fadeIn);
                }
            }
            // what left the picture is forgotten
            std::erase_if(state.of, [&](const auto& a_e) { return a_e.second.seen != frameNo; });
            a_icons = std::move(out);
        }

        // where north, east, south and west lie on a picture: the ways from the character to points that way
        template <class ToScreen>
        void Compass(Frame& a_f, const RE::NiPoint3& a_at, ToScreen&& a_toScreen)
        {
            const auto [x0, y0] = a_toScreen(a_at);
            const RE::NiPoint3 ways[4] = { { 0.0f, 1000.0f, 0.0f }, { 1000.0f, 0.0f, 0.0f }, { 0.0f, -1000.0f, 0.0f }, { -1000.0f, 0.0f, 0.0f } };
            for (int i = 0; i < 4; ++i) {
                const auto [x, y] = a_toScreen(a_at + ways[i]);
                const float dx = x - x0, dy = y - y0, len = std::sqrt(dx * dx + dy * dy);
                a_f.compass[i] = len > 1e-3f ? P2{ dx / len, dy / len } : P2{ 0.0f, 0.0f };
            }
        }

        // the markers, the quest targets and the beams of a picture (a_pxPerUnit: its scale); a_inside(x, y): on the picture, a_rim(x, y): pulled
        // in to its edge along the line from the character
        template <class ToScreen, class Inside, class Rim>
        void PlaceMarkers(Frame& a_f, const World& a_world, float a_pxPerUnit, ToScreen&& a_toScreen, Inside&& a_inside, Rim&& a_rim)
        {
            if (const auto& s = Settings::Map(); s.trail && a_world.trailSpace) {
                // the way walked: a dot about every ten px, at steps that double as the map zooms out (so they stay put on the ground)
                const float apart = 10.0f * screenH / 1080.0f / std::max(a_pxPerUnit, 1e-6f);
                const float step = 32.0f * std::exp2(std::ceil(std::log2(std::max(apart / 32.0f, 1.0f))));
                for (const auto& dot : Trail::Dots(a_world.trailSpace, step, s.trailLength)) {
                    const auto [x, y] = a_toScreen(dot.pos);
                    if (const float edge = a_inside(x, y); edge > 0.0f) {
                        a_f.trail.push_back({ x, y, edge * (1.0f - 0.8f * std::clamp(dot.age, 0.0f, 1.0f)) });
                    }
                }
            }
            for (const auto& m : a_world.markers) {
                if (!Shown(m.kind)) {
                    continue;
                }
                // the character under water: only what lies under its surface (quest targets stay), the rest fading as they dive
                const float above = (a_world.underwater > 0.0f && m.pos.z > a_world.waterLevel ? 1.0f - a_world.underwater : 1.0f) * FogLeaves(a_f.local, a_world.space, m.pos);  // ...and under the fog of war: not seen
                if (above <= 0.01f) {
                    continue;
                }
                const auto [x, y] = a_toScreen(m.pos);
                if (const float edge = a_inside(x, y); edge > 0.0f) {
                    a_f.icons.push_back({ x, y, m.kind, m.alpha * edge * above, LevelShade(m.pos.z - a_world.player.z), m.id, 1, m.pos.x, m.pos.y, m.pos.z, m.what, Settings::Map().favMode != 0 && m.what && Favourites::Has(m.what) });
                }
            }
            GroupIcons(a_f.icons, a_pxPerUnit, a_f.local, a_toScreen);
            for (std::size_t i = 0; i < a_world.quests.size(); ++i) {
                const auto& [q, custom, known] = a_world.quests[i];
                const auto kind = custom ? Kind::kDestination : Kind::kQuest;
                if (!known || !Shown(kind)) {
                    continue;
                }
                const auto [x, y] = a_rim(a_toScreen(q));
                a_f.quests.push_back({ x, y, kind, 1.0f, LevelShade(q.z - a_world.player.z), static_cast<RE::FormID>(i) });
            }
            // the beams: all of their ways that is on the picture - they leave it and come back, begin and end off it. The local
            // map's a little past the screen's edges, so that they do not fade there
            const float past = a_f.local ? 60.0f * screenH / 1080.0f : 0.0f;
            const auto  on = [&](const P2& a_p) {
                return a_f.local ? a_p.first > a_f.mx0 - past && a_p.first < a_f.mx1 + past && a_p.second > a_f.my0 - past && a_p.second < a_f.my1 + past : a_inside(a_p.first, a_p.second) > 0.0f;
            };
            const auto edge = [&](P2 a_in, P2 a_out) {
                for (int k = 0; k < 12; ++k) {
                    const P2 mid{ (a_in.first + a_out.first) * 0.5f, (a_in.second + a_out.second) * 0.5f };
                    (on(mid) ? a_in : a_out) = mid;
                }
                return a_in;
            };
            for (const auto& beam : a_world.beams) {
                const auto way = beam.known ? BeamWay(a_world.player, beam) : std::vector<RE::NiPoint3>{};
                if (way.size() < 2) {
                    continue;
                }
                std::vector<P2> line;
                bool            whole = false;  // the part begins at the character
                const auto      end = [&](bool a_target) {
                    if (line.size() >= 2) {
                        a_f.beams.push_back(std::move(line));
                        a_f.beamColours.push_back({ beam.colour[0], beam.colour[1], beam.colour[2] });
                        a_f.beamNames.push_back(beam.name);
                        a_f.beamQuests.push_back(beam.at);
                        a_f.beamEnds.push_back({ whole, a_target });
                    }
                    line.clear();
                    whole = false;
                };
                P2   prev = a_toScreen(way[0]);
                bool was = on(prev);
                if (was) {
                    line.push_back(prev);
                    whole = true;
                }
                for (std::size_t i = 1; i < way.size(); ++i) {
                    const P2 to = a_toScreen(way[i]), from = prev;
                    // a leg that may cross a corner of the picture between two ends off it: in steps
                    const bool near_ = std::max(from.first, to.first) > a_f.mx0 - past && std::min(from.first, to.first) < a_f.mx1 + past && std::max(from.second, to.second) > a_f.my0 - past &&
                                       std::min(from.second, to.second) < a_f.my1 + past;
                    const int steps = near_ && !(was && on(to)) ? std::clamp(static_cast<int>(std::hypot(to.first - from.first, to.second - from.second) / 12.0f), 1, 400) : 1;
                    for (int s = 1; s <= steps; ++s) {
                        const float t = static_cast<float>(s) / static_cast<float>(steps);
                        const P2    next{ from.first + (to.first - from.first) * t, from.second + (to.second - from.second) * t };
                        const bool  is = on(next);
                        if (is) {
                            if (!was) {
                                line.push_back(edge(next, prev));
                            }
                            line.push_back(next);
                        } else if (was) {
                            line.push_back(edge(prev, next));
                            end(false);
                        }
                        was = is;
                        prev = next;
                    }
                }
                end(true);
            }
        }

        Frame BuildMinimap(const World& a_world, float a_w, float a_h)
        {
            const auto& s = Settings::Map();
            const float k = a_h / 1080.0f;
            const float size = s.minimapSize * k;
            Frame       f;
            f.has = true;
            // in its corner of the screen, this far from the edges - or in its middle, this far off it (kept on the screen)
            const bool centre = s.anchor == 4, right = (s.anchor & 1) != 0, bottom = (s.anchor & 2) != 0;
            // a frame's picture reaches past the picture: room left for it on the screen
            const float band = s.minimapFrame && !s.look.frameStyle.empty() ? size * (1.0f / Icons::kFrameHole - 1.0f) * 0.5f : 0.0f;
            f.mx0 = std::clamp(centre ? (a_w - size) * 0.5f + s.offsetX * k : right ? a_w - s.offsetX * k - size - band : s.offsetX * k + band, band, std::max(a_w - size - band, band));
            f.my0 = std::clamp(centre ? (a_h - size) * 0.5f + s.offsetY * k : bottom ? a_h - s.offsetY * k - size - band : s.offsetY * k + band, band, std::max(a_h - size - band, band));
            f.mx1 = f.mx0 + size;
            f.my1 = f.my0 + size;
            f.px = (f.mx0 + f.mx1) * 0.5f;
            f.py = (f.my0 + f.my1) * 0.5f;
            f.arrowAngle = a_world.heading - a_world.yaw;  // the character's heading relative to the map's up

            const Ortho o{ a_world.player, a_world.yaw, s.minimapTilt * kDeg, MinimapRange(a_world.inside), size, size };
            Compass(f, a_world.player, [&](const RE::NiPoint3& a_p) { return o.ToScreen(a_p); });
            const float margin = 12.0f * k;
            const float cx = f.px, cy = f.py, rim = size * 0.5f;
            f.round = s.minimapRound;
            // the square's corners as rounded as they are drawn (DrawMinimap): a frame's picture's, or as set
            const float corner = !f.round && s.minimapFrame && !s.look.frameStyle.empty() ? rim * Icons::kFrameCorner : std::clamp(s.minimapCorner * k, 0.0f, rim);
            PlaceMarkers(
                f, a_world, o.Scale(),
                [&](const RE::NiPoint3& a_p) {
                    const auto p = o.ToScreen(a_p);
                    return P2{ f.mx0 + p.first, f.my0 + p.second };
                },
                [&](float x, float y) {
                    if (f.round) {
                        // round: the icons fade out over the last few px before the rim instead of being cut by it
                        const float d = std::sqrt((x - cx) * (x - cx) + (y - cy) * (y - cy));
                        return std::clamp((rim - 4.0f * k - d) / (10.0f * k), 0.0f, 1.0f);
                    }
                    // a rounded corner: inside its arc only, fading out before it as the round map does (the picture's
                    // clip is a plain rectangle: an icon in the corner showed past the rounding)
                    const float ix = std::abs(x - cx) - (rim - corner), iy = std::abs(y - cy) - (rim - corner);
                    if (corner > 0.5f && ix > 0.0f && iy > 0.0f) {
                        return std::clamp((corner - 4.0f * k - std::sqrt(ix * ix + iy * iy)) / (10.0f * k), 0.0f, 1.0f);
                    }
                    return x > f.mx0 - margin && x < f.mx1 + margin && y > f.my0 - margin && y < f.my1 + margin ? 1.0f : 0.0f;
                },
                [&](P2 a_p) {
                    const float inset = 13.0f * k * s.iconSize;
                    const float dx = a_p.first - cx, dy = a_p.second - cy;
                    float       t = 1.0f;
                    if (f.round) {
                        const float d = std::sqrt(dx * dx + dy * dy);
                        t = d > rim - inset ? (rim - inset) / d : 1.0f;
                    } else {
                        const float half = rim - inset;
                        t = std::min({ 1.0f, std::abs(dx) > half ? half / std::abs(dx) : 1.0f, std::abs(dy) > half ? half / std::abs(dy) : 1.0f });
                        // into a rounded corner: further in along the same line, onto its arc
                        const float round = std::max(corner - inset, 0.0f);
                        const auto  outside = [&](float a_t) {
                            const float ix = std::abs(dx * a_t) - (half - round), iy = std::abs(dy * a_t) - (half - round);
                            return ix > 0.0f && iy > 0.0f && ix * ix + iy * iy > round * round;
                        };
                        if (corner > 0.5f && outside(t)) {
                            float lo = 0.0f, hi = t;
                            for (int i = 0; i < 14; ++i) {
                                const float mid = (lo + hi) * 0.5f;
                                (outside(mid) ? hi : lo) = mid;
                            }
                            t = lo;
                        }
                    }
                    return P2{ cx + dx * t, cy + dy * t };
                });
            auto view = MeshView(a_world, size, size);
            o.Fill(view);
            FogLook(view, Settings::Map().fog && Settings::Map().fogMinimap);
            view.range = MinimapReach(a_world.inside);
            // turned in between two pictures: a square's corners need room, a circle hardly any
            view.round = f.round;
            view.margin = f.round ? 0.02f : 0.05f;
            f.view = view;
            return f;
        }

        // ---- the local map: in the map menu, over the game's own; dragged with the mouse, zoomed with the wheel
        struct Local
        {
            bool         open = false;
            RE::NiPoint3 centre;
            bool         inside = false;
            float        range = 0.0f;  // world units from the centre to the top edge
            float        yaw = 0.0f;    // turned (radians, 0: north up) and tilted (radians over the floor) - the rotate key held
            float        tilt = 0.0f;
            float        spinYaw = 0.0f, spinTilt = 0.0f;  // radians a second it turns on by itself (let go in a flick)
            bool         returning = false;  // R: on its way back to the view it opened with
            bool         centring = false;   // ...and onto the character (moved or zoomed meanwhile: no more)
            bool         wasTurning = false;
            float        lastX = 0.0f, lastY = 0.0f;  // the cursor last frame
            // the mouse's own movement to cursor pixels, per axis (sign and speed), learned while the cursor moves
            // freely: dragging goes by the mouse, not by the cursor (the menu holds or clamps it meanwhile)
            float        gainX = 1.0f, gainY = 1.0f;
            std::chrono::steady_clock::time_point last;   // the last update (the game is paused: its clock stands)
        };
        Local local;
        bool  turnHeld = false;   // main thread: the rotate key held (its modifier checked when used)
        bool  viewReset = false;  // R on the local map: north up, the tilt as set
        bool  markAsked = false;  // the destination to be put under the cursor (its key)
        bool  teleAsked = false;  // to go to the mark under the cursor (its key)
        bool  favAsked = false;   // the thing under the cursor to go in or out of the favourites (its key)
        bool  Held(std::uint32_t a_code);  // below: a key held now
        float rawX = 0.0f, rawY = 0.0f;  // main thread: the mouse's movement since the last map update
        // keys moving the local map, held: W A S D and the arrows
        std::array<bool, 4> panKeys{};    // up, left, down, right

        int PanKey(std::uint32_t a_key)
        {
            switch (a_key) {
            case 17:
            case 200:
                return 0;
            case 30:
            case 203:
                return 1;
            case 31:
            case 208:
                return 2;
            case 32:
            case 205:
                return 3;
            default:
                return -1;
            }
        }

        // the menu's cursor in screen pixels
        std::pair<float, float> Cursor(float a_w, float a_h)
        {
            const auto cursor = RE::MenuCursor::GetSingleton();
            if (!cursor) {
                return { -1.0f, -1.0f };
            }
            const auto& c = cursor->GetRuntimeData();
            const float sx = c.screenWidthX > 1.0f ? a_w / c.screenWidthX : 1.0f;
            const float sy = c.screenWidthY > 1.0f ? a_h / c.screenWidthY : 1.0f;
            return { c.cursorPosX * sx, c.cursorPosY * sy };
        }

        // the local map's picture on the screen: all of it
        void LocalRect(float a_w, float a_h, float& a_x0, float& a_y0, float& a_x1, float& a_y1)
        {
            a_x0 = 0.0f;
            a_x1 = a_w;
            a_y0 = 0.0f;
            a_y1 = a_h;
        }

        // the compass's letters: their size, how far in from the rim their middles are
        float CompassSize(bool a_local, float a_k)
        {
            return (a_local ? 28.0f : 18.0f) * a_k * Settings::Map().compassSize;
        }
        float CompassInset(bool a_local, float a_k)
        {
            return (a_local ? 34.0f : 12.0f) * a_k + CompassSize(a_local, a_k) * 0.5f;
        }
        // the local map: the room the compass takes at its edges (none without it)
        float CompassRoom(float a_k)
        {
            return Settings::Map().compass ? CompassInset(true, a_k) + CompassSize(true, a_k) * 0.6f : 0.0f;
        }

        // the local map's legend: a row an icon kind down its right side, clicked to show / hide that kind
        struct Legend
        {
            float x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // the panel
            float row = 0;                          // a row's height
            float head = 0;                         // its title's height: the panel's, folded
            float buttons = 0;                      // the buttons' top (show all, hide all)
            bool  open = true;                      // unfolded (else its title only)...
            float shown = 1.0f;                     // ...and how far it is, 0 .. 1: it folds and unfolds smoothly
            // the fold button, in its title's row on the right
            void FoldBox(float& a_x0, float& a_y0, float& a_x1, float& a_y1) const
            {
                // whole pixels, as far from the panel's top as from its side
                const float s = std::round(row * 0.425f) * 2.0f, gap = std::round((head - s) * 0.5f);
                a_x1 = x1 - gap;
                a_x0 = a_x1 - s;
                a_y0 = y0 + gap;
                a_y1 = a_y0 + s;
            }
            bool Fold(float a_x, float a_y) const
            {
                float fx0, fy0, fx1, fy1;
                FoldBox(fx0, fy0, fx1, fy1);
                return a_x >= fx0 && a_x <= fx1 && a_y >= fy0 && a_y <= fy1;
            }

            bool In(float a_x, float a_y) const { return a_x >= x0 && a_x <= x1 && a_y >= y0 && a_y <= y1; }
            // its rows: the groups' titles, under each its kinds - of the group unfolded, and of one still folding
            struct Row
            {
                float y = 0;
                int   group = 0, kind = -1;  // -1: the group's title
                bool  live = true;           // can be picked: not of a group on its way out
            };
            std::array<Row, Icons::kMost + Icons::kGroups> rows{};
            int                                             count = 0;
            struct
            {
                float y0 = 0, y1 = 0;  // where its kinds show: uncovered from the top
                float shown = 0;       // how far it is unfolded
            } under[Icons::kGroups];

            // the row at a point, -1 = none
            int At(float a_x, float a_y) const
            {
                if (!open || !In(a_x, a_y)) {
                    return -1;
                }
                for (int i = 0; i < count; ++i) {
                    const auto& r = rows[i];
                    if (r.live && a_y >= r.y && a_y < r.y + row && (r.kind < 0 || a_y < under[r.group].y1)) {
                        return i;
                    }
                }
                return -1;
            }
            // the rows that can be picked, one after another (the gamepad): how many, the a_n-th (from 0) of them
            int Picks() const { return static_cast<int>(std::count_if(rows.begin(), rows.begin() + count, [](const Row& a_r) { return a_r.live; })); }
            int Pick(int a_n) const
            {
                for (int i = 0; i < count; ++i) {
                    if (rows[i].live && a_n-- == 0) {
                        return i;
                    }
                }
                return -1;
            }
            // a group's switch, at the right of its title: all of it shown or hidden
            void SwitchBox(const Row& a_r, float& a_x0, float& a_y0, float& a_x1, float& a_y1) const
            {
                const float w = std::round(row * 0.5f) * 2.0f, h = std::round(row * 0.27f) * 2.0f;
                a_x1 = x1 - std::round(row * 0.4f);
                a_x0 = a_x1 - w;
                a_y0 = a_r.y + (row - h) * 0.5f;
                a_y1 = a_y0 + h;
            }
            bool OnSwitch(float a_x) const { return a_x >= x1 - row * 1.6f; }
            // the button at a point: 0 show all, 1 hide all, -1 none
            int Button(float a_x, float a_y) const
            {
                if (!open || !In(a_x, a_y) || a_y < buttons || a_y > buttons + row) {
                    return -1;
                }
                return a_x < (x0 + x1) * 0.5f ? 0 : 1;
            }
            void ButtonBox(int a_i, float& a_x0, float& a_x1) const
            {
                const float mid = (x0 + x1) * 0.5f, gap = row * 0.2f;
                a_x0 = a_i == 0 ? x0 + gap : mid + gap * 0.5f;
                a_x1 = a_i == 0 ? mid - gap * 0.5f : x1 - gap;
            }
        };

        std::atomic<float> legendShown = 1.0f;  // moved by the drawing (StepLegend), read by the clicks too
        std::atomic<float> groupShown[Icons::kGroups]{};

        // how many of a group are shown: 0 none, 1 some, 2 all; and all of them switched: off if all were on, else on
        int GroupState(int a_group)
        {
            const auto kinds = Icons::Of(static_cast<Icons::Group>(a_group));
            const auto on = std::ranges::count_if(kinds, [](Kind a_k) { return Shown(a_k); });
            return on == 0 ? 0 : on == std::ssize(kinds) ? 2 : 1;
        }

        void SwitchGroup(int a_group)
        {
            const bool on = GroupState(a_group) != 2;
            for (const auto kind : Icons::Of(static_cast<Icons::Group>(a_group))) {
                Settings::Map().show[static_cast<std::size_t>(kind)] = on;
            }
        }

        // once a drawn frame of the local map: the legend on towards folded or unfolded; the menu just opened: there at once
        void StepLegend()
        {
            static auto last = std::chrono::steady_clock::time_point{};
            const auto  now = std::chrono::steady_clock::now();
            const float passed = std::chrono::duration<float>(now - std::exchange(last, now)).count();
            const float step = passed / 0.22f;
            const auto  towards = [&](std::atomic<float>& a_at, bool a_open) {
                const float to = a_open ? 1.0f : 0.0f, at = a_at.load();
                a_at = passed > 0.4f ? to : at < to ? std::min(at + step, to) : std::max(at - step, to);
            };
            towards(legendShown, Settings::Map().legendOpen);
            for (int g = 0; g < static_cast<int>(Icons::kGroups); ++g) {
                towards(groupShown[g], Settings::Map().legendGroup == g);
            }
        }

        Legend LegendOf(float a_mx1, float a_my0, float a_k)
        {
            Legend l;
            // on whole pixels: what is centred in a row is centred to the pixel
            l.row = std::round(15.0f * a_k) * 2.0f;
            l.head = std::round(20.0f * a_k) * 2.0f;
            l.x1 = std::round(a_mx1 - std::max(28.0f * a_k, CompassRoom(a_k) + 8.0f * a_k));  // clear of the compass's east
            l.open = Settings::Map().legendOpen;
            l.x0 = l.x1 - std::round(250.0f * a_k);
            l.y0 = std::round(a_my0 + 90.0f * a_k);
            const auto smooth = [](float a_t) { return a_t * a_t * (3.0f - 2.0f * a_t); };
            float      y = l.y0 + l.head;
            for (int g = 0; g < static_cast<int>(Icons::kGroups); ++g) {
                const auto kinds = Icons::Of(static_cast<Icons::Group>(g));
                if (kinds.empty()) {
                    continue;  // none of the player's own
                }
                l.rows[l.count++] = { y, g, -1, true };
                y += l.row;
                auto& u = l.under[g];
                u.shown = smooth(groupShown[g].load());
                u.y0 = y;
                const bool out = Settings::Map().legendGroup != g;
                if (u.shown > 0.0f || !out) {
                    for (const auto kind : kinds) {
                        l.rows[l.count++] = { y, g, static_cast<int>(kind), !out };
                        y += l.row;
                    }
                }
                y = u.y1 = std::round(u.y0 + l.row * static_cast<float>(kinds.size()) * u.shown);
            }
            l.buttons = y + std::round(6.0f * a_k);
            const float t = legendShown.load();
            l.shown = smooth(t);
            l.y1 = std::lerp(l.y0 + l.head, l.buttons + l.row + l.row * 0.2f, l.shown);  // as much under the buttons as beside them
            return l;
        }

        std::string PlaceName(RE::PlayerCharacter* a_player)
        {
            const auto cell = a_player->GetParentCell();
            if (cell && cell->IsInteriorCell() && cell->GetFullName() && *cell->GetFullName()) {
                return cell->GetFullName();
            }
            if (const auto location = a_player->GetCurrentLocation(); location && location->GetFullName() && *location->GetFullName()) {
                return location->GetFullName();
            }
            const auto world = a_player->GetWorldspace();
            return world && world->GetFullName() ? world->GetFullName() : "";
        }

        // the place the character is in cleared, as the world map marks it: its location, or one it lies in (a dungeon's
        // inner part in the dungeon)
        bool PlaceCleared(RE::PlayerCharacter* a_player)
        {
            int depth = 0;
            for (auto location = a_player->GetCurrentLocation(); location && depth < 8; location = location->parentLoc, ++depth) {
                if (location->IsCleared()) {
                    return true;
                }
            }
            return false;
        }

        Frame BuildLocal(RE::PlayerCharacter* a_player, const World& a_world, float a_w, float a_h)
        {
            const auto& s = Settings::Map();
            const float k = a_h / 1080.0f;
            Frame       f;
            f.has = true;
            f.local = true;
            LocalRect(a_w, a_h, f.mx0, f.my0, f.mx1, f.my1);
            const float W = f.mx1 - f.mx0, H = f.my1 - f.my0;
            const Ortho o{ local.centre, local.yaw, local.tilt, local.range, W, H };
            const auto  toScreen = [&](const RE::NiPoint3& a_p) {
                const auto p = o.ToScreen(a_p);
                return P2{ f.mx0 + p.first, f.my0 + p.second };
            };
            std::tie(f.px, f.py) = toScreen(a_world.player);
            f.arrowAngle = a_world.heading - local.yaw;  // relative to the map's up (turned)
            Compass(f, local.centre, toScreen);
            const float inset = 14.0f * k * s.iconSize;
            PlaceMarkers(
                f, a_world, o.Scale(), toScreen, [&](float x, float y) { return x > f.mx0 && x < f.mx1 && y > f.my0 && y < f.my1 ? 1.0f : 0.0f; },
                [&](P2 a_p) {
                    // pulled in along the line from the character (kept inside even when they are off the picture)
                    const float cx = std::clamp(f.px, f.mx0 + inset, f.mx1 - inset), cy = std::clamp(f.py, f.my0 + inset, f.my1 - inset);
                    const float dx = a_p.first - cx, dy = a_p.second - cy;
                    float       t = 1.0f;
                    if (dx > 0.0f && cx + dx > f.mx1 - inset) {
                        t = std::min(t, (f.mx1 - inset - cx) / dx);
                    } else if (dx < 0.0f && cx + dx < f.mx0 + inset) {
                        t = std::min(t, (f.mx0 + inset - cx) / dx);
                    }
                    if (dy > 0.0f && cy + dy > f.my1 - inset) {
                        t = std::min(t, (f.my1 - inset - cy) / dy);
                    } else if (dy < 0.0f && cy + dy < f.my0 + inset) {
                        t = std::min(t, (f.my0 + inset - cy) / dy);
                    }
                    return P2{ cx + dx * t, cy + dy * t };
                });
            auto view = MeshView(a_world, W, H);
            o.Fill(view);
            FogLook(view, Settings::Map().fog && Settings::Map().fogLocal);
            view.range = 1.0e9f;  // everything loaded that falls on the picture
            view.slot = 1;
            f.view = view;
            std::tie(f.cursorX, f.cursorY) = Cursor(a_w, a_h);
            f.title = PlaceName(a_player);
            f.cleared = Settings::Map().showCleared && PlaceCleared(a_player);
            return f;
        }

        // the map only with an item carried (the setting): the item found by its id when that changes, the inventory looked
        // into once a second. An id that finds nothing does not lock the map away (the menu says it is not found)
        RE::TESBoundObject* FindItem(std::string_view a_id)
        {
            const auto form = Forms::Find(a_id);
            return form ? form->As<RE::TESBoundObject>() : nullptr;
        }

        std::string         itemFor;  // the id the item was looked up by
        RE::TESBoundObject* item = nullptr;
        bool                carried = true;
        std::chrono::steady_clock::time_point itemNext{};  // the inventory looked into again then

        // the item the map needs carried: the setting off, or the item in the inventory (main thread)
        bool ItemCarried()
        {
            const auto& s = Settings::Map();
            if (!s.needItem) {
                itemFor.clear();
                item = nullptr;
                carried = true;
                itemNext = {};
                return true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now < itemNext) {
                return carried;
            }
            itemNext = now + std::chrono::seconds(1);
            if (auto id = Forms::Trim(Settings::NeedItemId()); id != itemFor) {
                itemFor = std::move(id);
                item = FindItem(itemFor);
                if (!item && !itemFor.empty()) {
                    logger::warn("the item the map needs ('{}') is not found: the map stays available", itemFor);
                }
            }
            const auto player = RE::PlayerCharacter::GetSingleton();
            if (!item || !player) {
                carried = true;
                return carried;
            }
            const auto counts = player->GetInventoryCounts([](RE::TESBoundObject& a_obj) { return &a_obj == item; });
            const auto it = counts.find(item);
            carried = it != counts.end() && it->second > 0;
            return carried;
        }

        // the items' icons only with a perk (the setting): the character looked at once a second. An id that finds no perk
        // hides nothing (the menu says it is not found)
        bool PerkHeld()
        {
            static std::string                           sought = "\n";
            static RE::BGSPerk*                          perk = nullptr;
            static bool                                  held = true;
            static std::chrono::steady_clock::time_point next{};
            if (!Settings::Map().needPerk) {
                next = {};
                return true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now < next) {
                return held;
            }
            next = now + std::chrono::seconds(1);
            if (auto id = Forms::Trim(Settings::NeedPerkId()); id != sought) {
                sought = std::move(id);
                const auto form = Forms::Find(sought);
                perk = form ? form->As<RE::BGSPerk>() : nullptr;
                if (!perk && !sought.empty()) {
                    logger::warn("the perk the items' icons need ('{}') is not found: they stay shown", sought);
                }
            }
            const auto player = RE::PlayerCharacter::GetSingleton();
            held = !perk || !player || player->HasPerk(perk);
            return held;
        }

        // Helps To Have A Map (its plugin loaded): the map only with one of its maps for where the character is, as that
        // mod's own map menu checks it. Its quest's effect on the character says which - Skyrim's map, Solstheim's, or none
        // helps there; its own settings (its need off, the map held as a shield) as set in it
        constexpr std::string_view kMapMod = "Helps To Have A Map.esp";

        struct MapMod
        {
            bool               looked = false;
            RE::EffectSetting* skyrim = nullptr;     // where Skyrim's map helps
            RE::EffectSetting* solstheim = nullptr;  // ...Solstheim's
            RE::EffectSetting* unmapped = nullptr;   // where no map helps
            RE::BGSKeyword*    skyrimMap = nullptr;
            RE::BGSKeyword*    solstheimMap = nullptr;
            RE::BGSKeyword*    destroyed = nullptr;  // a map past use
            RE::TESGlobal*     off = nullptr;        // its maps' need off
            RE::TESGlobal*     held = nullptr;       // the map held (as a shield), not only carried
        } mapMod;

        const MapMod& MapModForms()
        {
            const auto dh = RE::TESDataHandler::GetSingleton();
            if (mapMod.looked || !dh) {
                return mapMod;
            }
            mapMod.looked = true;
            if (!dh->LookupModByName(kMapMod)) {
                return mapMod;
            }
            mapMod.skyrim = dh->LookupForm<RE::EffectSetting>(0xD7C, kMapMod);
            mapMod.solstheim = dh->LookupForm<RE::EffectSetting>(0xD7F, kMapMod);
            mapMod.unmapped = dh->LookupForm<RE::EffectSetting>(0xD80, kMapMod);
            mapMod.skyrimMap = dh->LookupForm<RE::BGSKeyword>(0x82B, kMapMod);
            mapMod.solstheimMap = dh->LookupForm<RE::BGSKeyword>(0x844, kMapMod);
            mapMod.destroyed = dh->LookupForm<RE::BGSKeyword>(0x831, kMapMod);
            mapMod.off = dh->LookupForm<RE::TESGlobal>(0xD9E, kMapMod);
            mapMod.held = dh->LookupForm<RE::TESGlobal>(0x89B, kMapMod);
            if (!mapMod.skyrim || !mapMod.solstheim || !mapMod.unmapped || !mapMod.skyrimMap || !mapMod.solstheimMap || !mapMod.destroyed || !mapMod.off || !mapMod.held) {
                logger::warn("{}: its forms not as known (another version?) - its maps not asked for", kMapMod);
                mapMod = MapMod{ true };
            } else {
                logger::info("{}: found - the map may need one of its maps", kMapMod);
            }
            return mapMod;
        }

        bool MapModCheck()
        {
            const auto& m = MapModForms();
            const auto  player = RE::PlayerCharacter::GetSingleton();
            if (!m.off || !player || m.off->value != 0.0f) {
                return true;
            }
            const RE::BGSKeyword* need = nullptr;
            const auto            target = player->AsMagicTarget();
            if (const auto list = target ? target->GetActiveEffectList() : nullptr) {
                for (const auto effect : *list) {
                    const auto base = effect ? effect->GetBaseObject() : nullptr;
                    if (!base || effect->flags.any(RE::ActiveEffect::Flag::kInactive, RE::ActiveEffect::Flag::kDispelled)) {
                        continue;
                    }
                    if (base == m.unmapped) {
                        return false;
                    }
                    if (base == m.skyrim) {
                        need = m.skyrimMap;
                    } else if (base == m.solstheim) {
                        need = m.solstheimMap;
                    }
                }
            }
            if (!need) {
                return true;  // its quest's effect not on the character (not started yet): nothing asked
            }
            const auto fits = [&](RE::TESBoundObject& a_obj) {
                const auto kw = a_obj.As<RE::BGSKeywordForm>();
                return kw && kw->HasKeyword(need) && !kw->HasKeyword(m.destroyed);
            };
            if (m.held->value != 0.0f) {
                const auto shield = player->GetWornArmor(RE::BGSBipedObjectForm::BipedObjectSlot::kShield);
                return shield && fits(*shield);
            }
            for (const auto& [obj, count] : player->GetInventoryCounts(fits)) {
                if (count > 0) {
                    return true;
                }
            }
            return false;
        }

        bool                                  mapModOk = true;
        std::chrono::steady_clock::time_point mapModNext{};  // looked at again then

        bool MapModAllows()
        {
            if (!Settings::Map().needMapMod) {
                mapModOk = true;
                mapModNext = {};
                return true;
            }
            const auto now = std::chrono::steady_clock::now();
            if (now >= mapModNext) {
                mapModNext = now + std::chrono::milliseconds(500);
                mapModOk = MapModCheck();
            }
            return mapModOk;
        }

        // the map may be used now: the item it needs carried (or none needed), Helps To Have A Map's map too (main thread)
        bool Allowed()
        {
            const bool carries = ItemCarried();
            return MapModAllows() && carries;
        }

        bool vanillaHidden = false;  // the game's local map clip hidden by us

        // our local map is a menu of its own (it pauses the game, the game's cursor over it): opened by its key from the
        // game, or instead of the game's own when the map menu switches to that
        constexpr std::string_view kLocalMenu = "DetailedMiniMap LocalMap";

        bool LocalMenuOpen()
        {
            const auto ui = RE::UI::GetSingleton();
            return ui && ui->IsMenuOpen(kLocalMenu);
        }

        // ours opened over the map menu's world map (L there): closed by L it goes back to it, the map menu stays
        bool overWorld = false;
        bool localHeld = false;  // ours opened from the game by its key held (the setting): closed when it is let go
        bool openAsked = false;  // shown, not up yet (the map menu's switch and the key may both ask in one frame)

        void OpenLocalMap(bool a_overWorld = false)
        {
            if (openAsked || LocalMenuOpen()) {
                return;
            }
            openAsked = true;
            overWorld = a_overWorld;
            if (const auto queue = RE::UIMessageQueue::GetSingleton()) {
                queue->AddMessage(kLocalMenu, RE::UI_MESSAGE_TYPE::kShow, nullptr);
            }
        }

        // what a reference is called on the map: a door by where it leads, anything else by its name
        std::string RefName(RE::FormID a_id)
        {
            const auto ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_id);
            if (!ref) {
                return {};
            }
            const auto named = [](const char* a_name) { return a_name && *a_name; };
            if (const auto tele = ref->extraList.GetByType<RE::ExtraTeleport>(); tele && tele->teleportData) {
                if (const auto linked = tele->teleportData->linkedDoor.get()) {
                    const auto cell = linked->GetParentCell();
                    if (cell && cell->IsInteriorCell() && named(cell->GetFullName())) {
                        return cell->GetFullName();
                    }
                    if (const auto location = linked->GetCurrentLocation(); location && named(location->GetFullName())) {
                        return location->GetFullName();
                    }
                    if (const auto world = linked->GetWorldspace(); world && named(world->GetFullName())) {
                        return world->GetFullName();
                    }
                }
            }
            // as the game names it where it lies, else its base object (an item put there by a script, a mod's with no
            // name of its own placed: the reference names nothing)
            if (const auto name = ref->GetDisplayFullName(); named(name)) {
                return name;
            }
            const auto base = ref->GetBaseObject();
            return base && named(base->GetName()) ? base->GetName() : "";
        }

        // the icon under the cursor (the nearest within its badge) and its name
        void Hover(Frame& a_f, float a_x, float a_y, float a_k)
        {
            float reach = 11.0f * a_k * Settings::Map().iconSize;
            if (a_f.padRing) {
                reach = std::max(reach, kRingRadius * a_k);  // whatever lies inside the ring
            }
            float       best = reach * reach;
            const auto  look = [&](const std::vector<ScreenIcon>& a_list, bool a_quest) {
                for (std::size_t i = 0; i < a_list.size(); ++i) {
                    const float dx = a_list[i].x - a_x, dy = a_list[i].y - a_y, d = dx * dx + dy * dy;
                    // one drawn later lies on top: it wins a tie; one all but faded out never
                    if (d <= best && a_list[i].alpha >= 0.3f) {
                        best = d;
                        a_f.hover = static_cast<int>(i);
                        a_f.hoverQuest = a_quest;
                    }
                }
            };
            look(a_f.icons, false);
            look(a_f.quests, true);
            if (a_f.hover < 0) {
                // a beam under the cursor (within a few px of it): what it leads to
                float closest = 8.0f * a_k;
                for (std::size_t b = 0; b < a_f.beams.size(); ++b) {
                    const auto& pts = a_f.beams[b];
                    for (std::size_t i = 1; i < pts.size(); ++i) {
                        const float ax = pts[i - 1].first, ay = pts[i - 1].second, dx = pts[i].first - ax, dy = pts[i].second - ay;
                        const float len = dx * dx + dy * dy;
                        const float t = len > 0.0f ? std::clamp(((a_x - ax) * dx + (a_y - ay) * dy) / len, 0.0f, 1.0f) : 0.0f;
                        const float d = std::hypot(ax + dx * t - a_x, ay + dy * t - a_y);
                        if (d < closest) {
                            closest = d;
                            a_f.hoverBeam = static_cast<int>(b);
                        }
                    }
                }
                if (a_f.hoverBeam >= 0) {
                    a_f.hoverName = a_f.beamNames[a_f.hoverBeam];
                    a_f.hoverX = a_x;
                    a_f.hoverY = a_y;
                }
                return;
            }
            if (a_f.hoverQuest) {
                const auto at = a_f.quests[a_f.hover].id;
                a_f.hoverName = at < quests.size() ? quests[at].name : "";
            } else {
                const auto& icon = a_f.icons[a_f.hover];
                a_f.hoverName = icon.count > 1 ? std::format("{} ({})", Icons::Name(icon.kind), icon.count) : RefName(icon.id);  // a group: its kind and how many
                if (a_f.hoverName.empty()) {
                    a_f.hoverName = Icons::Name(icon.kind);  // nothing named at all: at least what kind it is
                }
            }
        }

        void ShowGameCursor(bool a_show)
        {
            if (cursorHidden != a_show) {
                return;
            }
            const auto ui = RE::UI::GetSingleton();
            const auto menu = ui ? ui->GetMenu(RE::CursorMenu::MENU_NAME) : nullptr;
            if (menu && menu->uiMovie) {
                menu->uiMovie->SetVisible(a_show);
                cursorHidden = !a_show;
            } else if (a_show) {
                cursorHidden = false;
            }
        }

        void CloseLocal()
        {
            ShowGameCursor(true);
            if (auto& s = Settings::Map(); local.open && s.rememberView) {
                // how it was looked at, for the next time; on its way back (R): there already
                const float yaw = local.returning ? 0.0f : local.yaw;
                const float tilt = local.returning || std::abs(local.tilt - s.minimapTilt * kDeg) < 0.002f ? 0.0f : local.tilt;
                float&      range = local.inside ? s.localRangeInside : s.localRange;
                if (std::abs(yaw - s.localYaw) > 0.001f || std::abs(tilt - s.localTilt) > 0.001f || std::abs(range - local.range) > 1.0f) {
                    range = local.range;
                    s.localYaw = yaw;
                    s.localTilt = tilt;
                    Settings::Save();
                }
            }
            local.open = false;
            overWorld = false;
            openAsked = false;
            std::scoped_lock lock(frameLock);
            localFrame = nullptr;
        }

        // main thread, every frame of the map menu: switched to the game's local map, ours opens over it instead
        // (the game's then never runs: no markers of its own picked under the cursor behind ours)
        bool switching = false;
        // the world map asked for from ours (M): the map menu opens on the local map inside, so it is switched to the
        // world map (what the game's own World Map button does) instead of handing over to ours again
        bool worldWanted = false;
        int  worldWait = 0;          // frames the switch has been waited for
        bool mapSawWorld = false;    // the map menu has shown its world map since it opened (cleared when it closes)
        bool mapTouched = false;     // ...and a key or a button went down over it (the player's own doing, what it does then)
        bool mapTurned = false;      // ...it opened on its local map and was switched to the world map

        void ToWorldMap(RE::MapMenu* a_menu)
        {
            const auto   movie = a_menu->uiMovie;
            RE::GFxValue delegate;
            if (!movie || !movie->GetVariable(&delegate, "_global.gfx.io.GameDelegate") || !delegate.IsObject()) {
                logger::warn("local map: the map menu has no GameDelegate - no world map switch");
                return;
            }
            RE::GFxValue args[2];
            args[0] = "ToggleMapCallback";
            movie->CreateArray(&args[1]);
            delegate.Invoke("call", nullptr, args, 2);
        }

        // SkyUI's location finder (F, or its button): it switches the map menu to its local map and shows the finder
        // instead of the map (LocalMap.as: _bRequestFindLoc until shown, then _state 2, STATE_FINDLOCATION) - not ours
        bool Finding(RE::GFxValue& a_localMap)
        {
            if (!a_localMap.IsObject()) {
                return false;
            }
            RE::GFxValue v;
            if (a_localMap.GetMember("_bRequestFindLoc", &v) && v.IsBool() && v.GetBool()) {
                return true;
            }
            return a_localMap.GetMember("_state", &v) && v.IsNumber() && v.GetNumber() == 2.0;
        }

        void UpdateMapMenu(RE::MapMenu* a_menu)
        {
            const auto& s = Settings::Map();
            const auto  data = a_menu ? a_menu->GetRuntimeData() : nullptr;
            const bool  ours = s.enabled && s.localMap && Allowed();  // without the item the map needs: the game's own
            const bool  showing = ours && data && data->localMapMenu.GetRuntimeData().showingMap && !Finding(data->localMapMenu.GetRuntimeData().localMapMovie);
            // the game's own local map not shown at all while ours replaces it (back when ours is switched off)
            if (data) {
                auto& movie = data->localMapMenu.GetRuntimeData().localMapMovie;
                if (movie.IsDisplayObject() && (ours || vanillaHidden)) {
                    movie.SetMember("_visible", RE::GFxValue(!ours));
                    if (ours && !vanillaHidden) {
                        RE::GFxValue name;
                        movie.GetMember("_name", &name);
                        logger::info("local map: the game's own ('{}') hidden", name.IsString() ? name.GetString() : "?");
                    }
                    vanillaHidden = ours;
                }
            }
            if (showing && worldWanted) {
                if (worldWait++ == 0) {
                    ToWorldMap(a_menu);
                } else if (worldWait > 30) {
                    worldWanted = false;  // it did not switch: ours after all
                }
                return;
            }
            worldWanted = false;
            worldWait = 0;
            if (showing && !switching) {
                if (!(mapSawWorld && mapTouched) && !mapTurned) {
                    // it opened on its local map by itself (the game does so inside, and where that was looked at last): the
                    // map's key opens the world map, always
                    mapTurned = true;
                    worldWanted = true;
                    worldWait = 0;
                    return;
                }
                switching = true;
                if (mapSawWorld) {
                    // switched from the world map: ours over it, the map menu back on its world map underneath
                    ToWorldMap(a_menu);
                    OpenLocalMap(true);
                } else {
                    // it would not switch: ours instead of the map menu
                    if (const auto queue = RE::UIMessageQueue::GetSingleton()) {
                        queue->AddMessage(RE::MapMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide, nullptr);
                    }
                    OpenLocalMap();
                }
            } else if (!showing) {
                switching = false;
                mapSawWorld = mapSawWorld || data;
            }
        }

        // the local map zoomed out at most this far (world units from its middle to its top): outside, what the game keeps
        // loaded round the character and its distant land fill it; further out the land runs out
        float LocalMaxRange(bool a_inside)
        {
            return a_inside ? 20000.0f : 12000.0f;
        }

        void TakeScreen();  // below

        // the detailed log: a scope's time on the CPU, told to a_to when it ends, whichever way
        struct Timed
        {
            void (*to)(float, bool);
            bool                                  isLocal = false;
            std::chrono::steady_clock::time_point from = std::chrono::steady_clock::now();
            ~Timed()
            {
                if (Settings::Map().debugLog) {
                    to(static_cast<float>(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count()), isLocal);
                }
            }
        };

        // ---- the game's own destination marker (Set Destination on its world map: one, the same there and here), put and
        // taken off as the game does it. The functions' places in the game: from Local Map Upgrade by alexsylex (MIT)
        void SetDestination(RE::PlayerCharacter* a_player, const RE::NiPoint3& a_at)
        {
            static REL::Relocation<void (*)(RE::PlayerCharacter*, const RE::NiPoint3&, const RE::TESForm*)> set{ RELOCATION_ID(39458, 40535) };
            static REL::Relocation<void (*)(RE::PlayerCharacter*, RE::TESObjectREFR*, RE::TeleportPath*, bool)> path{ RELOCATION_ID(39441, 40517) };
            static REL::Relocation<RE::RefHandle& (*)(RE::RefHandle&, RE::BSTArray<RE::MapMenuMarker>&)> show{ RELOCATION_ID(52186, 53078) };
            const auto cell = a_player->GetParentCell();
            const auto world = a_player->GetWorldspace();
            const RE::TESForm* where = cell && cell->IsInteriorCell() ? static_cast<const RE::TESForm*>(cell) : world;
            if (!where) {
                return;
            }
            set(a_player, a_at, where);
            const auto& info = a_player->GetInfoRuntimeData();
            const auto  marker = info.playerMapMarker.get();
            if (!marker) {
                logger::warn("local map: the game put no destination at {:.0f} {:.0f} {:.0f}", a_at.x, a_at.y, a_at.z);
                return;
            }
            if (info.playerMarkerPath) {
                path(a_player, marker.get(), info.playerMarkerPath, true);
            }
            // the map menu open underneath: on its world map too
            const auto ui = RE::UI::GetSingleton();
            const auto menu = ui ? ui->GetMenu<RE::MapMenu>() : nullptr;
            if (const auto data = menu ? menu->GetRuntimeData2() : nullptr) {
                RE::RefHandle handle{};
                show(handle, data->mapMarkers);
            }
        }

        void RemoveDestination(RE::PlayerCharacter* a_player)
        {
            static REL::Relocation<void (*)(RE::PlayerCharacter*)> remove{ RELOCATION_ID(39459, 40536) };
            remove(a_player);
        }

        // what lies under a point of the local map: the way one looks at it cast into the game's collision (inside from where
        // the map cuts the ceilings away), else the land, else the character's own level
        std::optional<RE::NiPoint3> GroundAt(RE::PlayerCharacter* a_player, bool a_inside, float a_x, float a_y, float a_w, float a_h)
        {
            const auto&        s = Settings::Map();
            const float        scale = a_h * 0.5f / local.range;
            const float        sy = std::sin(local.yaw), cy = std::cos(local.yaw), st = std::sin(local.tilt), ct = std::cos(local.tilt);
            const float        across = (a_x - a_w * 0.5f) / scale, up = (a_h * 0.5f - a_y) / scale;
            const RE::NiPoint3 right{ cy, -sy, 0.0f }, over{ sy * st, cy * st, ct }, into{ sy * ct, cy * ct, -st };
            const RE::NiPoint3 at = local.centre + right * across + over * up;
            const auto         down = [&](float a_z) { return at + into * ((at.z - a_z) / std::max(st, 0.05f)); };  // where it comes to that height
            const auto         feet = a_player->GetPosition();
            constexpr float    kFar = 40000.0f;
            const auto         cell = a_player->GetParentCell();
            if (const auto world = cell ? cell->GetbhkWorld() : nullptr) {
                const bool      cut = a_inside ? s.cut : s.cutOutside;
                const auto      from = cut ? down(feet.z + (a_inside ? s.cutHeight : s.cutHeightOutside)) : at - into * kFar;
                const auto      to = at + into * kFar;
                const float     unit = RE::bhkWorld::GetWorldScale();
                RE::bhkPickData pick;
                pick.rayInput.from = from * unit;
                pick.rayInput.to = to * unit;
                pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kLOS);
                {
                    RE::BSReadLockGuard guard(world->worldLock);
                    world->PickObject(pick);
                }
                if (pick.rayOutput.HasHit()) {
                    return from + (to - from) * pick.rayOutput.hitFraction;
                }
            }
            auto point = down(feet.z);
            if (const auto tes = RE::TES::GetSingleton(); tes && !a_inside) {
                for (int i = 0; i < 12; ++i) {
                    float height = 0.0f;
                    if (!tes->GetLandHeight(point, height)) {
                        break;
                    }
                    const float to = std::lerp(point.z, height, 0.7f);
                    if (std::abs(to - point.z) < 1.0f) {
                        break;
                    }
                    point = down(to);
                }
            }
            return point.GetDistance(feet) < kFar ? std::optional{ point } : std::nullopt;
        }

        // ---- going to a mark at once (the setting): asked for on the local map, gone when its menu is closed, and once there set
        // on the ground - the world map puts the destination on its rough distant land, which lies over or under the real one
        struct Journey
        {
            enum class Step
            {
                kNone,
                kSure,   // the key pressed once
                kGo,     // pressed again: when the menus are closed
                kLanding
            };
            Step                                  step = Step::kNone;
            RE::ObjectRefHandle                   to;
            RE::NiPoint3                          at;
            bool                                  ground = false;  // to be set on the ground
            bool                                  away = false;    // the destination, set in another space
            std::chrono::steady_clock::time_point since{};
        };
        Journey journey;

        bool MayTravel(RE::PlayerCharacter* a_player)
        {
            return !a_player->IsInCombat() && !a_player->IsOnMount() && !a_player->IsDead();
        }

        void PlaceAt(RE::PlayerCharacter* a_player, RE::TESObjectREFR* a_by, const RE::NiPoint3& a_at)
        {
            // as the library's own MoveTo, but to a point by the reference (that one goes right into it)
            using Move = void(RE::TESObjectREFR*, const RE::ObjectRefHandle&, RE::TESObjectCELL*, RE::TESWorldSpace*, const RE::NiPoint3&, const RE::NiPoint3&);
            static REL::Relocation<Move*> move{ RELOCATION_ID(56227, 56626) };
            move(a_player, a_by->CreateRefHandle(), a_by->GetParentCell(), a_by->GetWorldspace(), a_at, a_player->GetAngle());
        }

        void Travel(RE::PlayerCharacter* a_player)
        {
            using Step = Journey::Step;
            const auto now = std::chrono::steady_clock::now();
            if (journey.step == Step::kGo) {
                const auto ui = RE::UI::GetSingleton();
                if (!ui || ui->GameIsPaused() || LocalMenuOpen() || ui->IsMenuOpen(RE::MapMenu::MENU_NAME)) {
                    return;
                }
                const auto to = journey.to.get();
                if (!to || !(journey.away || HereToo(to.get(), a_player)) || !MayTravel(a_player)) {
                    journey = {};
                    return;
                }
                logger::info("teleport: to {:08X} at {:.0f} {:.0f} {:.0f}", to->GetFormID(), journey.at.x, journey.at.y, journey.at.z);
                journey.step = journey.ground ? Step::kLanding : Step::kNone;
                journey.since = now;
                PlaceAt(a_player, to.get(), journey.at);
                return;
            }
            if (journey.step != Step::kLanding) {
                return;
            }
            const auto at = a_player->GetPosition();
            const auto tes = RE::TES::GetSingleton();
            const auto cell = a_player->GetParentCell();
            float      land = 0.0f;
            if (journey.away && cell && now - journey.since < 20s && SpaceOf(cell, a_player->GetWorldspace()) != SpaceOf(journey.to.get().get())) {
                return;  // still where it was
            }
            if (now - journey.since > 20s || !cell || cell->IsInteriorCell()) {
                journey = {};
                return;
            }
            if (std::hypot(at.x - journey.at.x, at.y - journey.at.y) > 1000.0f || !tes || !cell->IsAttached() || !tes->GetLandHeight(journey.at, land)) {
                return;  // not there yet
            }
            // the highest thing to stand on under the mark; the mark under the land: from over the land
            const float top = std::clamp(journey.at.z, land, land + 3000.0f) + 150.0f;
            float       z = land;
            if (const auto world = cell->GetbhkWorld()) {
                const float     unit = RE::bhkWorld::GetWorldScale();
                const auto      from = RE::NiPoint3{ journey.at.x, journey.at.y, top }, to = RE::NiPoint3{ journey.at.x, journey.at.y, land - 50.0f };
                RE::bhkPickData pick;
                pick.rayInput.from = from * unit;
                pick.rayInput.to = to * unit;
                pick.rayInput.filterInfo.SetCollisionLayer(RE::COL_LAYER::kLOS);
                RE::CFilter own;  // not the character themself, hanging right there
                a_player->GetCollisionFilterInfo(own);
                pick.rayInput.filterInfo.SetSystemGroup(own.GetSystemGroup());
                RE::BSReadLockGuard guard(world->worldLock);
                world->PickObject(pick);
                if (pick.rayOutput.HasHit()) {
                    z = std::max(z, from.z + (to.z - from.z) * pick.rayOutput.hitFraction);
                }
            }
            if (const float water = a_player->GetWaterHeight(); water > z + 100.0f && water < z + 5000.0f) {
                z = water - 90.0f;  // deep water: swimming, not on its bed
            }
            if (std::abs(at.z - z) > 8.0f) {
                a_player->SetPosition(RE::NiPoint3{ journey.at.x, journey.at.y, z + 4.0f }, true);
                if (const auto body = a_player->GetCharController()) {  // what they fell till then does not count
                    body->fallStartHeight = std::min(z, z * RE::bhkWorld::GetWorldScale());  // (whichever units it is in: no higher than here)
                    body->fallTime = 0.0f;
                }
            }
            journey = {};
        }

        // the key on the local map: the mark under the cursor, or what the beam under it leads to
        void AskTravel(RE::PlayerCharacter* a_player, Frame& a_f, bool a_pressed)
        {
            using Step = Journey::Step;
            const auto&       s = Settings::Map();
            const auto        now = std::chrono::steady_clock::now();
            const std::size_t at = a_f.hover >= 0 && a_f.hoverQuest                                                            ? a_f.quests[a_f.hover].id :
                                   a_f.hover < 0 && a_f.hoverBeam >= 0 && a_f.hoverBeam < static_cast<int>(a_f.beamQuests.size()) ? a_f.beamQuests[a_f.hoverBeam] :
                                                                                                                                    quests.size();
            if (!s.teleport || at >= quests.size() || (padInUse ? s.teleKeyPad : s.teleKey) == 0) {
                return;
            }
            const auto& q = quests[at];
            const auto  ref = q.ref.get();
            if (!ref) {
                return;
            }
            if (!MayTravel(a_player)) {
                a_f.hoverTele = 3;
                return;
            }
            const bool sure = journey.step == Step::kSure && journey.to == q.ref && now - journey.since < 4s;
            a_f.hoverTele = sure ? 2 : 1;
            if (!a_pressed) {
                return;
            }
            RE::PlaySound("UIMenuOK");
            journey = { sure ? Step::kGo : Step::kSure, q.ref, q.custom ? Grounded(ref.get()) : q.goal, false, q.space != 0, now };
            if (!sure) {
                a_f.hoverTele = 2;
                return;
            }
            if (!q.door && ref->Is(RE::FormType::ActorCharacter)) {
                const float turn = ref->GetAngleZ();  // someone: before them, not in them
                journey.at.x += std::sin(turn) * 90.0f;
                journey.at.y += std::cos(turn) * 90.0f;
            }
            const auto cell = q.space ? ref->GetParentCell() : a_player->GetParentCell();
            journey.ground = q.custom && (q.space ? !cell || !cell->IsInteriorCell() : cell && !cell->IsInteriorCell());
            const auto queue = RE::UIMessageQueue::GetSingleton();
            queue->AddMessage(kLocalMenu, RE::UI_MESSAGE_TYPE::kHide, nullptr);
            queue->AddMessage(RE::MapMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide, nullptr);
        }

        // the destination's key on the local map: put at a point of the screen; on the one already there: taken off
        void Mark(RE::PlayerCharacter* a_player, bool a_inside, float a_x, float a_y, float a_w, float a_h)
        {
            const auto marker = a_player->GetInfoRuntimeData().playerMapMarker.get();
            const bool here = marker && !marker->IsDisabled() && (HereToo(marker.get(), a_player) || SameGround(marker.get(), a_player));
            bool       off = false;
            if (here) {
                const Ortho o{ local.centre, local.yaw, local.tilt, local.range, a_w, a_h };
                const auto [mx, my] = o.ToScreen(Grounded(marker.get()));
                off = std::hypot(mx - a_x, my - a_y) < 13.0f * a_h / 1080.0f * std::max(Settings::Map().iconSize, 1.0f);
            }
            if (off) {
                RemoveDestination(a_player);
            } else if (const auto at = GroundAt(a_player, a_inside, a_x, a_y, a_w, a_h)) {
                SetDestination(a_player, *at);
                if (auto& on = Settings::Map().show[static_cast<std::size_t>(Kind::kDestination)]; !on) {
                    on = true;  // just put there: seen
                    Settings::Save();
                }
            } else {
                return;
            }
            GatherQuests(a_player);
            UpdatePath(a_player, 0.0f, true);
            RE::PlaySound(off ? "UIMenuCancel" : "UIMenuOK");
        }

        // main thread, every frame of our local map menu
        void UpdateLocal()
        {
            TakeScreen();
            const Timed timed{ &MapMesh::NoteFrame, true };
            const auto& s = Settings::Map();
            const auto  player = RE::PlayerCharacter::GetSingleton();
            const float w = screenW, h = screenH;
            if (!overWorld) {  // over the map menu: it is still switching back to its world map
                switching = false;
            }
            openAsked = false;  // up
            if (!s.enabled || !player || !player->GetParentCell() || w <= 0.0f || h <= 0.0f) {
                if (local.open) {
                    CloseLocal();
                }
                return;
            }
            const bool inside = player->GetParentCell()->IsInteriorCell();
            const auto [cx, cy] = Cursor(w, h);
            const auto now = std::chrono::steady_clock::now();
            if (!local.open) {
                // opened: on the character, as wide as the minimap shows twice (or as it was left)
                local.open = true;
                local.centre = player->GetPosition();
                local.inside = inside;
                local.range = std::clamp(MinimapRange(inside, false) * 2.0f, 600.0f, LocalMaxRange(inside));
                local.yaw = 0.0f;
                local.tilt = s.minimapTilt * kDeg;
                if (s.rememberView) {  // as it was left
                    if (const float range = inside ? s.localRangeInside : s.localRange; range > 0.0f) {
                        local.range = std::clamp(range, 300.0f, LocalMaxRange(inside));
                    }
                    local.yaw = s.localYaw;
                    local.tilt = s.localTilt > 0.0f ? s.localTilt : local.tilt;
                }
                markAsked = favAsked = teleAsked = false;
                journey = {};
                turnHeld = viewReset = false;
                local.spinYaw = local.spinTilt = 0.0f;
                local.wasTurning = false;
                local.returning = false;
                local.lastX = cx;
                local.lastY = cy;
                local.last = now;
                wheel = 0;
                rawX = rawY = 0.0f;
                panKeys = {};
                leftStick = rightStick = {};
                padNav = 0;
                padRing = ringOnIcon = false;  // the legend first
                ringX = ringY = -1.0f;
                markerRange = inside ? std::max(MinimapReach(true) * 4.0f, 6000.0f) : kLocalReach;
                GatherStatics(player);
                GatherQuests(player);
                UpdatePath(player, 0.0f, true);
                logger::info("local map: opened at {:.0f} {:.0f}, cursor {:.0f} {:.0f} on a {:.0f} x {:.0f} screen", local.centre.x, local.centre.y, cx, cy, w, h);
            }
            const float dt = std::clamp(std::chrono::duration<float>(now - local.last).count(), 0.0f, 0.1f);
            local.last = now;
            TakePaths();  // the ones asked for on opening, once found
            float x0, y0, x1, y1;
            LocalRect(w, h, x0, y0, x1, y1);
            if (viewReset) {
                local.returning = true;  // back to north up and the tilt as set, smoothly
                local.centring = true;
                local.spinYaw = local.spinTilt = 0.0f;
                viewReset = false;
            }
            if (local.returning) {
                // the yaw is kept within half a turn either way: back by the shorter way round
                const float k = 1.0f - std::exp(-dt / 0.1f), aim = s.minimapTilt * kDeg;
                // ...and onto the character again
                const auto home = player->GetPosition();
                local.yaw -= local.yaw * k;
                local.tilt += (aim - local.tilt) * k;
                if (local.centring) {
                    local.centre.x += (home.x - local.centre.x) * k;
                    local.centre.y += (home.y - local.centre.y) * k;
                    local.centre.z = home.z;
                    if (std::hypot(home.x - local.centre.x, home.y - local.centre.y) < 2.0f) {
                        local.centre = home;
                        local.centring = false;
                    }
                }
                if (std::abs(local.yaw) < 0.002f && std::abs(local.tilt - aim) < 0.002f && !local.centring) {
                    local.yaw = 0.0f;
                    local.tilt = aim;
                    local.returning = false;
                }
            }
            // how much the map's up on the screen goes along the ground (seen edge on: kept from nothing; from below: back)
            const float sn = std::sin(local.tilt);
            const float st = std::copysign(std::max(std::abs(sn), 0.3f), sn);
            // the map's right and up on the ground (turned by its yaw)
            const float rx = std::cos(local.yaw), ry = -std::sin(local.yaw), fx = std::sin(local.yaw), fy = std::cos(local.yaw);
            // a click on the legend shows / hides that kind of icon (and the press drags nothing)
            const auto legend = LegendOf(x1, y0, h / 1080.0f);
            const auto press = [&](float a_x, float a_y) {
                auto& set = Settings::Map();
                if (legend.Fold(a_x, a_y)) {
                    set.legendOpen = !set.legendOpen;
                } else if (const int i = legend.At(a_x, a_y); i >= 0) {
                    const auto& r = legend.rows[i];
                    if (r.kind >= 0) {
                        set.show[r.kind] = !set.show[r.kind];
                    } else if (legend.OnSwitch(a_x)) {
                        SwitchGroup(r.group);
                    } else {
                        set.legendGroup = set.legendGroup == r.group ? -1 : r.group;  // one unfolded at a time: it always fits
                    }
                } else if (const int b = legend.Button(a_x, a_y); b >= 0) {
                    set.show.fill(b == 0);
                } else {
                    return;
                }
                Settings::Save();
                RE::PlaySound("UIMenuFocus");
            };
            if (mouseClicked && legend.In(cx, cy)) {
                legendHeld = true;
                press(cx, cy);
            }
            mouseClicked = false;
            legendHeld = legendHeld && mouseHeld;
            {
                // the gamepad: the d-pad walks the legend, A presses what is picked; the game's cursor away meanwhile
                ShowGameCursor(!padInUse);
                int       nav = padNav.exchange(0);
                const int last = legend.open ? legend.Picks() + 1 : 0;
                legendPick = std::clamp(legendPick, 0, last);
                // a group's title and the buttons' row have two places to be: the name and its switch, the two buttons
                const auto picked = [&](const Legend& a_l) { return legendPick >= 1 && legendPick <= a_l.Picks() ? a_l.Pick(legendPick - 1) : -1; };
                const auto twofold = [&] {
                    const int i = picked(legend);
                    return legend.open && (legendPick == last || (i >= 0 && legend.rows[i].kind < 0));
                };
                if (padRing) {
                    if (nav & 8) {
                        padRing = ringOnIcon = false;  // back to the legend, where it was left
                        RE::PlaySound("UIMenuFocus");
                    } else if (nav & 16) {
                        press(ringX, ringY);  // the ring over the legend presses there as the mouse does
                    }
                    nav = 0;
                } else if ((nav & 4) && !(twofold() && legendCol == 1)) {
                    // left of the legend is the map (of a row with two places: from its left one)
                    padRing = true;
                    if (ringX < 0.0f) {
                        ringX = (x0 + x1) * 0.5f;
                        ringY = (y0 + y1) * 0.5f;
                    }
                    RE::PlaySound("UIMenuFocus");
                    nav = 0;
                }
                if (nav & 1) {
                    legendPick = std::max(legendPick - 1, 0);
                    legendCol = 0;
                }
                if (nav & 2) {
                    legendPick = std::min(legendPick + 1, last);
                    legendCol = 0;
                }
                if (nav & 4) {
                    legendCol = 0;
                }
                if (nav & 8) {
                    legendCol = 1;
                }
                if (nav & 15) {
                    RE::PlaySound("UIMenuFocus");
                }
                if (nav & 16) {
                    if (legendPick == 0) {
                        Settings::Map().legendOpen = !Settings::Map().legendOpen;
                    } else if (const int i = picked(legend); i >= 0) {
                        auto&       set = Settings::Map();
                        const auto& r = legend.rows[i];
                        if (r.kind >= 0) {
                            set.show[r.kind] = !set.show[r.kind];
                        } else if (legendCol == 1) {
                            SwitchGroup(r.group);
                        } else {
                            // folded or unfolded: the rows are others now, the title picked stays so
                            set.legendGroup = set.legendGroup == r.group ? -1 : r.group;
                            const auto after = LegendOf(x1, y0, h / 1080.0f);
                            for (int n = 0; n < after.Picks(); ++n) {
                                if (const auto& other = after.rows[after.Pick(n)]; other.kind < 0 && other.group == r.group) {
                                    legendPick = n + 1;
                                }
                            }
                        }
                    } else {
                        Settings::Map().show.fill(legendCol == 0);
                    }
                    Settings::Save();
                    RE::PlaySound("UIMenuFocus");
                }
                // the picked one's middle: lit as the mouse's would be
                const auto panel = LegendOf(x1, y0, h / 1080.0f);
                if (legendPick == 0) {
                    float fx0, fy0, fx1, fy1;
                    panel.FoldBox(fx0, fy0, fx1, fy1);
                    padPointX = (fx0 + fx1) * 0.5f;
                    padPointY = (fy0 + fy1) * 0.5f;
                } else if (const int i = picked(panel); i >= 0) {
                    const auto& r = panel.rows[i];
                    padPointX = r.kind < 0 && legendCol == 1 ? panel.x1 - panel.row * 0.8f : (panel.x0 + panel.x1) * 0.5f;
                    padPointY = r.y + panel.row * 0.5f;
                } else {
                    float bx0, bx1;
                    panel.ButtonBox(legendCol, bx0, bx1);
                    padPointX = (bx0 + bx1) * 0.5f;
                    padPointY = panel.buttons + panel.row * 0.5f;
                }
            }
            // zoomed towards a point of the screen (the cursor, the ring): what is under it stays where it is
            const auto zoomAt = [&](float a_factor, float a_x, float a_y) {
                local.centring = false;  // zoomed: the map is the player's again
                const float before = (y1 - y0) * 0.5f / local.range;
                local.range = std::clamp(local.range * a_factor, 300.0f, LocalMaxRange(inside));
                const float after = (y1 - y0) * 0.5f / local.range;
                if (a_x >= x0 && a_x <= x1 && a_y >= y0 && a_y <= y1) {
                    const float ox = a_x - (x0 + x1) * 0.5f, oy = a_y - (y0 + y1) * 0.5f;
                    const float across = ox / before - ox / after, along = -(oy / before - oy / after) / st;
                    local.centre.x += rx * across + fx * along;
                    local.centre.y += ry * across + fy * along;
                }
            };
            if (wheel != 0) {  // up: in
                zoomAt(std::pow(0.85f, static_cast<float>(wheel)), cx, cy);
                wheel = 0;
            }
            const float scale = (y1 - y0) * 0.5f / local.range;
            // the mouse's movement in cursor pixels: learned from frames the cursor follows it freely
            const float cdx = cx - local.lastX, cdy = cy - local.lastY;
            const bool  free = !mouseHeld && cx > 2.0f && cx < w - 2.0f && cy > 2.0f && cy < h - 2.0f;
            const auto  learn = [&](float& a_gain, float a_cursor, float a_raw) {
                if (free && std::abs(a_raw) >= 2.0f && std::abs(a_cursor) >= 1.0f) {
                    const float g = std::clamp(a_cursor / a_raw, -10.0f, 10.0f);
                    a_gain = std::abs(g) >= 0.05f ? a_gain * 0.8f + g * 0.2f : a_gain;
                }
            };
            learn(local.gainX, cdx, rawX);
            learn(local.gainY, cdy, rawY);
            // the rotate key held: the mouse (or the right stick, alone) turns the map round its middle and tilts it, nothing moves
            const auto stick = [](float a_v) { return std::abs(a_v) > 0.15f ? a_v : 0.0f; };
            const bool keyTurning = turnHeld && Held(kRotateKey);
            // the gamepad's right stick turns it (no key held), as the mouse does with its key
            const bool padTurning = stick(rightStick.first) != 0.0f || stick(rightStick.second) != 0.0f;
            const bool turning = keyTurning || padTurning;
            // turned round and round; tilted from the ground's edge over the top to its other edge (never from below:
            // under the ground nothing reads)
            constexpr float kTiltMin = 3.0f * kDeg, kTiltMax = 177.0f * kDeg;
            const auto      turn = [&](float a_yaw, float a_tilt) {
                const float tilt = std::clamp(local.tilt + a_tilt, kTiltMin, kTiltMax);
                if (tilt != local.tilt + a_tilt) {
                    local.spinTilt = 0.0f;  // at its end: the tilt's spin stops there
                }
                local.yaw = std::remainder(local.yaw + a_yaw, 2.0f * std::numbers::pi_v<float>);
                local.tilt = tilt;
            };
            if (turning) {
                // slower zoomed in (close up the hills and the houses swing across the whole screen at the least turn)
                const float rate = std::clamp(std::sqrt(local.range / 2500.0f), 0.35f, 1.0f) * s.rotateSpeed;
                // by the mouse's own movement (not the cursor's: that may stand at the screen's edge meanwhile); past the top
                // (seen upside down) left and right swap on the screen - turned the other way they keep their feel
                const float over = std::cos(local.tilt) < 0.0f ? -1.0f : 1.0f;
                const float yaw = ((keyTurning ? rawX * 0.003f : 0.0f) + stick(rightStick.first) * 1.5f * dt) * rate * over * (s.rotateInvertX ? -1.0f : 1.0f);
                const float tilt = ((keyTurning ? -rawY * 0.0025f : 0.0f) + stick(rightStick.second) * 1.0f * dt) * rate * (s.rotateInvertY ? -1.0f : 1.0f);
                local.returning = false;
                turn(yaw, tilt);
                // how fast it turns, smoothed over a few frames: what it keeps spinning at when let go
                if (dt > 0.0f) {
                    const float k = 1.0f - std::exp(-dt / 0.05f);
                    local.spinYaw += (yaw / dt - local.spinYaw) * k;
                    local.spinTilt += (tilt / dt - local.spinTilt) * k;
                }
            } else if (local.wasTurning && std::hypot(local.spinYaw, local.spinTilt) < 1.2f) {
                local.spinYaw = local.spinTilt = 0.0f;  // let go after stopping: it stays where it is
            } else if (local.spinYaw != 0.0f || local.spinTilt != 0.0f) {
                // let go in a flick: it spins on, slowing down
                turn(local.spinYaw * dt, local.spinTilt * dt);
                const float slow = std::exp(-2.5f * dt);
                local.spinYaw *= slow;
                local.spinTilt *= slow;
                if (std::hypot(local.spinYaw, local.spinTilt) < 0.03f) {
                    local.spinYaw = local.spinTilt = 0.0f;
                }
            }
            local.wasTurning = turning;
            // dragging moves the map with the mouse; the keys move it a screen's half a second
            float dx = 0.0f, dy = 0.0f;
            if (mouseHeld && !legendHeld && !turning) {
                dx += rawX * local.gainX;
                dy += rawY * local.gainY;
            }
            const float keyStep = (y1 - y0) * 0.9f * dt;
            dx += (panKeys[1] ? keyStep : 0.0f) - (panKeys[3] ? keyStep : 0.0f);
            dy += (panKeys[0] ? keyStep : 0.0f) - (panKeys[2] ? keyStep : 0.0f);
            // the gamepad: the left stick moves it, the triggers zoom (RT in, LT out)
            const bool ring = padInUse && padRing;
            if (ring) {
                // ...or flies the ring: gently pushed slowly, slower over an icon; at the screen's edge the map moves instead
                const float push = std::min(std::hypot(leftStick.first, leftStick.second), 1.0f);
                if (push > 0.15f) {
                    const float k = (push - 0.15f) / 0.85f;
                    const float step = (y1 - y0) * 0.85f * dt * (0.15f + 0.85f * k) * k * (ringOnIcon ? 0.5f : 1.0f) / push;
                    const float tx = ringX + leftStick.first * step, ty = ringY - leftStick.second * step;
                    const float edge = kRingRadius * h / 1080.0f;
                    ringX = std::clamp(tx, x0 + edge, x1 - edge);
                    ringY = std::clamp(ty, y0 + edge, y1 - edge);
                    dx -= tx - ringX;
                    dy -= ty - ringY;
                }
            } else {
                dx -= stick(leftStick.first) * keyStep * 1.2f;
                dy += stick(leftStick.second) * keyStep * 1.2f;
            }
            if (const float zoom = (Held(kPadRT) ? 1.0f : 0.0f) - (Held(kPadLT) ? 1.0f : 0.0f); zoom != 0.0f) {
                const float factor = std::pow(0.85f, zoom * 8.0f * dt);
                if (ring) {
                    zoomAt(factor, ringX, ringY);
                } else {
                    local.range = std::clamp(local.range * factor, 300.0f, LocalMaxRange(inside));
                }
            }
            if (dx != 0.0f || dy != 0.0f) {
                local.centring = false;  // moved: the map is the player's again
                const float across = -dx / scale, along = dy / (scale * st);
                local.centre.x += rx * across + fx * along;
                local.centre.y += ry * across + fy * along;
            }
            {
                // never farther from the character than the map zoomed out all the way shows (moved, or zoomed towards the cursor)
                const auto  p = player->GetPosition();
                const float reach = (inside ? 20000.0f : kLocalReach) + (LocalMaxRange(inside) - local.range) * 1.2f;
                local.centre.x = std::clamp(local.centre.x, p.x - reach, p.x + reach);
                local.centre.y = std::clamp(local.centre.y, p.y - reach, p.y + reach);
            }
            if (std::exchange(markAsked, false)) {
                if (padInUse && !padRing) {
                    // the gamepad on the legend: the ring first, to say where
                    padRing = true;
                    if (ringX < 0.0f) {
                        ringX = (x0 + x1) * 0.5f;
                        ringY = (y0 + y1) * 0.5f;
                    }
                } else if (const float mx = ring ? ringX : cx, my = ring ? ringY : cy; !legend.In(mx, my)) {
                    Mark(player, inside, mx - x0, my - y0, x1 - x0, y1 - y0);
                }
            }
            rawX = rawY = 0.0f;
            local.lastX = cx;
            local.lastY = cy;
            const auto world = TakeWorld(player, true);
            auto       next = BuildLocal(player, world, w, h);
            if (padInUse) {
                next.cursorX = ring ? ringX : padPointX;
                next.cursorY = ring ? ringY : padPointY;
                next.padCursor = true;
                next.padRing = ring;
            }
            if (ring) {
                if (!legend.In(ringX, ringY)) {
                    Hover(next, ringX, ringY, h / 1080.0f);
                }
                ringOnIcon = next.hover >= 0;
                const float aim = ringOnIcon || next.hoverBeam >= 0 ? 1.0f : 0.0f;
                ringOn += (aim - ringOn) * (1.0f - std::exp(-dt / 0.05f));
                next.ringOn = ringOn;
            }
            if (!padInUse && cx >= next.mx0 && cx <= next.mx1 && cy >= next.my0 && cy <= next.my1 && !mouseHeld && !legend.In(cx, cy)) {
                Hover(next, cx, cy, h / 1080.0f);
            }
            AskTravel(player, next, std::exchange(teleAsked, false));
            // the favourites' key: the thing under the cursor in or out of them
            if (const bool asked = std::exchange(favAsked, false); next.hover >= 0 && !next.hoverQuest) {
                const auto& icon = next.icons[next.hover];
                const bool  bound = padInUse ? s.favKeyPad != 0 : s.favKey != 0;
                if (icon.what) {
                    const bool in = Favourites::Has(icon.what);
                    next.hoverFav = !bound || s.favMode == 0 ? 0 : in ? 2 : 1;
                    if (asked && s.favMode != 0) {
                        Favourites::Set({ icon.what }, !in);
                        RE::PlaySound(in ? "UIMenuCancel" : "UIMenuOK");
                    }
                } else if (bound && s.favMode != 0 && icon.count > 1 && (Icons::Item(icon.kind) || Icons::Nature(icon.kind)) && icon.kind != Kind::kFishing && icon.kind != Kind::kGather) {
                    next.hoverFav = 3;
                }
            }
            std::scoped_lock lock(frameLock);
            localFrame = std::make_shared<const Frame>(std::move(next));
        }

        // main thread, once a frame after the camera is final (the HUD advances after the camera update)
        void Update()
        {
            TakeScreen();
            const auto start = std::chrono::steady_clock::now();
            // the detailed log / the performance panel: what the whole update took, whichever way it ends
            struct Noted
            {
                std::chrono::steady_clock::time_point from;
                ~Noted()
                {
                    if (Settings::Map().debugLog && !LocalMenuOpen()) {  // the local map up: its own update is noted
                        MapMesh::NoteFrame(static_cast<float>(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count()));
                    }
                }
            } noted{ start };
            // a zoomed range written once the zooming stopped
            if (saveIn > 0.0f && (saveIn -= std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.1f)) <= 0.0f) {
                Settings::Save();
            }
            const auto  player = RE::PlayerCharacter::GetSingleton();
            const auto& s = Settings::Map();
            const float w = screenW, h = screenH;
            // the fog of war: what is round the character seen (kept whether the map shows or not)
            if (player && player->Get3D()) {
                const MapMesh::TaskTimer timed{ MapMesh::Task::kFog };
                Fog::Update(player, std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.1f));
                if (s.trail) {
                    Trail::Update(player, StaticsScan::SpaceNow(player));
                }
            }
            if (local.open && !LocalMenuOpen()) {
                CloseLocal();  // the map menu is closed
            }
            if (player && player->Get3D() && player->GetParentCell()) {
                Travel(player);
            }
            // the map off: nothing is done, the geometry unloads
            if (!s.enabled || !player || !player->Get3D() || !player->GetParentCell()) {
                ClearFrame();
                scan.Stop();
                statics.clear();
                quests.clear();
                seen.clear();
                Pathing::Clear();
                pathsNow.clear();
                if (player) {
                    MapMesh::Update(player, 0.0f, s.enabled ? 0.0f : -1.0f);
                }
                return;
            }
            if (!HudShown() || w <= 0.0f || h <= 0.0f) {
                ClearFrame();
                return;  // hidden for a moment (a menu, a scene): nothing done, nothing unloaded
            }
            const auto  here = player->GetParentCell();
            const bool  inside = here->IsInteriorCell();
            const float dt = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.1f);
            Pace(player, dt);
            // the geometry: as far as the minimap's square shows, or (the local map on) all the game keeps loaded
            const float reach = MinimapReach(inside);
            const float harvest = s.localMap && !inside ? std::max(reach, kLocalReach) : reach;
            // shown / hidden by its key: a fade; hidden through, nothing is done but the geometry for the local map
            const bool allowed = Allowed();  // the item the map needs carried (or none needed)
            const bool where = s.showWhere == 0 || (s.showWhere == 1) == inside;  // shown everywhere, or only inside / outside
            const bool fight = s.hideInCombat && player->IsInCombat();
            const bool want = allowed && where && !fight && (s.toggleHold ? holdShown : s.visible);  // held to show, or switched
            shown = std::clamp(shown + (want ? dt : -dt) / kShowFade, 0.0f, 1.0f);
            if (shown <= 0.0f) {
                ClearFrame();
                MapMesh::Update(player, dt, s.localMap && allowed ? harvest : 0.0f);
                return;
            }
            markerRange = reach;
            sinceStatics += dt;
            iconClock += dt;
            sinceQuests += dt;
            {
                const MapMesh::TaskTimer timed{ MapMesh::Task::kIcons };
                if (!scan.active && sinceStatics >= kStaticEvery) {
                    sinceStatics = 0.0f;
                    scan.Start(player);
                }
                scan.Step(player, kScanMs);
            }
            MapMesh::Update(player, dt, harvest);
            // the quests and the ways to them, never both in one frame
            if (sinceQuests >= kStaticEvery) {
                sinceQuests = 0.0f;
                sincePath += dt;
                const MapMesh::TaskTimer timed{ MapMesh::Task::kQuests };
                GatherQuests(player);
            } else {
                const MapMesh::TaskTimer timed{ MapMesh::Task::kPaths };
                UpdatePath(player, dt, false);
            }
            const MapMesh::TaskTimer layOut{ MapMesh::Task::kLayOut };
            const auto               world = TakeWorld(player, false);
            auto                     next = BuildMinimap(world, w, h);
            if (s.zoneName) {
                next.title = PlaceName(player);  // the place's name under it (the setting)
            }
            next.cleared = s.showCleared && PlaceCleared(player);
            appear = std::min(appear + dt / kAppearTime, 1.0f);
            const float back = appear * appear * (3.0f - 2.0f * appear);  // after a load screen: eased in
            next.alpha = shown * shown * (3.0f - 2.0f * shown) * back * s.minimapOpacity;  // the fade, times the opacity set
            {
                std::scoped_lock lock(frameLock);
                frame = std::make_shared<const Frame>(std::move(next));
            }
            WatchDrawn(dt);
        }

        // ---- drawing (inside the HUD's own drawing; the local map inside its menu's)

        // a text's size, measured at kTextBase px high (at any other it is that many times larger)
        constexpr float kTextBase = 32.0f;

        Canvas::V2 TextSize(const char* a_text)
        {
            return { Fonts::Width(a_text, kTextBase), kTextBase };
        }

        // a colour with its alpha scaled (the minimap fading in or out)
        Canvas::Color Faded(Canvas::Color a_col, float a_alpha)
        {
            const auto a = static_cast<Canvas::Color>(static_cast<float>(a_col >> 24) * std::clamp(a_alpha, 0.0f, 1.0f) + 0.5f);
            return (a_col & 0x00FFFFFFu) | (a << 24);
        }

        // a colour tinted (each channel times a_rgb), its alpha kept
        Canvas::Color Tinted(Canvas::Color a_col, const float* a_rgb)
        {
            const auto ch = [&](int a_shift, float a_k) {
                return static_cast<Canvas::Color>(std::clamp(static_cast<float>((a_col >> a_shift) & 0xFF) * a_k, 0.0f, 255.0f) + 0.5f) << a_shift;
            };
            return (a_col & 0xFF000000u) | ch(0, a_rgb[0]) | ch(8, a_rgb[1]) | ch(16, a_rgb[2]);
        }

        // a colour of 0..1 channels, lightened towards white by a_white
        Canvas::Color Mixed(const float* a_rgb, float a_white, int a_alpha)
        {
            const auto ch = [&](float a_v) { return static_cast<int>(std::clamp(a_v + (1.0f - a_v) * a_white, 0.0f, 1.0f) * 255.0f + 0.5f); };
            return Rgb(ch(a_rgb[0]), ch(a_rgb[1]), ch(a_rgb[2]), a_alpha);
        }

        // the drawn frame, as round the game's local map: a light silver line outside, a thin dim one inside,
        // dark between them
        void DrawFrame(Canvas& a_c, float a_x0, float a_y0, float a_x1, float a_y1, float a_corner, bool a_round, float a_k, float a_alpha)
        {
            using V2 = Canvas::V2;
            const float* tint = Settings::Map().look.frameColor;
            const auto   kLight = Faded(Tinted(Rgb(214, 212, 204), tint), a_alpha), kDim = Faded(Tinted(Rgb(140, 138, 130), tint), a_alpha), kDark = Faded(Rgb(18, 17, 15, 225), a_alpha);
            const float    out = 4.0f * a_k;  // the outer line past the map's edge
            const V2       centre{ (a_x0 + a_x1) * 0.5f, (a_y0 + a_y1) * 0.5f };
            const float    rim = (a_x1 - a_x0) * 0.5f;
            if (a_round) {
                a_c.Ring(centre, rim + out * 0.5f, kDark, out);
                a_c.Ring(centre, rim + out, kLight, 2.0f * a_k);
                a_c.Ring(centre, rim, kDim, 1.0f * a_k);
            } else {
                a_c.RoundOutline(V2{ a_x0 - out * 0.5f, a_y0 - out * 0.5f }, V2{ a_x1 + out * 0.5f, a_y1 + out * 0.5f }, kDark, a_corner + out * 0.5f, out);
                a_c.RoundOutline(V2{ a_x0 - out, a_y0 - out }, V2{ a_x1 + out, a_y1 + out }, kLight, a_corner > 0.0f ? a_corner + out : 0.0f, 2.0f * a_k);
                a_c.RoundOutline(V2{ a_x0, a_y0 }, V2{ a_x1, a_y1 }, kDim, a_corner, 1.0f * a_k);
            }
        }

        // the beam: along its way from the character to the quest target, one smooth band of light, bright in its middle and
        // fading to its edges, out of the character and into the target's icon
        void DrawBeam(Canvas& a_c, const std::vector<P2>& a_pts, float a_k, float a_alpha, const float* a_colour, std::pair<bool, bool> a_ends = { true, true }, float a_wider = 1.0f)
        {
            const auto& look = Settings::Map().look;
            a_alpha *= look.beamOpacity;
            if (a_alpha <= 0.0f || a_pts.size() < 2) {
                return;
            }
            const float wide = look.beamWidth * a_wider;
            // points at even steps along it, each then drawn to the middle of those about it: every corner a bend
            const float               step = 4.0f * a_k;
            static std::vector<Canvas::V2>    line, eased;
            static std::vector<Canvas::Color> dark, glow, core;
            line.clear();
            line.push_back({ a_pts[0].first, a_pts[0].second });
            float left = step;
            for (std::size_t i = 1; i < a_pts.size() && line.size() < 4000; ++i) {
                const float dx = a_pts[i].first - a_pts[i - 1].first, dy = a_pts[i].second - a_pts[i - 1].second, len = std::sqrt(dx * dx + dy * dy);
                for (; left <= len && line.size() < 4000; left += step) {
                    line.push_back({ a_pts[i - 1].first + dx * left / len, a_pts[i - 1].second + dy * left / len });
                }
                left -= len;
            }
            if (left < step * 0.99f && line.size() < 4000) {
                line.push_back({ a_pts.back().first, a_pts.back().second });
            }
            const auto n = line.size();
            for (int pass = 0; pass < 2; ++pass) {
                eased = line;
                for (std::size_t i = 1; i + 1 < n; ++i) {
                    const auto reach = std::min({ i, n - 1 - i, std::size_t{ 3 } });
                    float      x = 0.0f, y = 0.0f;
                    for (std::size_t j = i - reach; j <= i + reach; ++j) {
                        x += line[j].x, y += line[j].y;
                    }
                    eased[i] = { x / static_cast<float>(reach * 2 + 1), y / static_cast<float>(reach * 2 + 1) };
                }
                line.swap(eased);
            }
            const float icon = Settings::Map().iconSize * a_k, whole = static_cast<float>(n - 1) * step;
            const float from = a_ends.first ? 13.0f * icon : 0.0f, to = whole - (a_ends.second ? 7.0f * icon : 0.0f), soft = std::max(18.0f * a_k, 1.0f);
            if (to - from < 6.0f * a_k) {
                return;
            }
            dark.resize(n), glow.resize(n), core.resize(n);
            for (std::size_t i = 0; i < n; ++i) {
                const float d = static_cast<float>(i) * step;
                const auto  ease = [](float a_t) { a_t = std::clamp(a_t, 0.0f, 1.0f); return a_t * a_t * (3.0f - 2.0f * a_t); };
                const float a = a_alpha * ease((d - from) / soft) * ease((to - d) / soft);
                dark[i] = Rgb(8, 7, 5, static_cast<int>(70.0f * a));
                glow[i] = Faded(Mixed(a_colour, 0.0f, 95), a);
                core[i] = Faded(Mixed(a_colour, 0.35f, 225), a);
            }
            a_c.Ribbon(line, dark, 15.0f * a_k * wide, true);  // a shade under it: read on snow as in the dark
            a_c.Ribbon(line, glow, 12.0f * a_k * wide, true);
            a_c.Ribbon(line, core, 4.2f * a_k * wide, true);
        }

        // the icons, the quest targets, the beam and the character over a picture
        // a favourite's ring: its colour on a dark one, the ground inside dimmed so the icon reads
        void FavRing(Canvas& a_c, float a_x, float a_y, float a_size, float a_alpha)
        {
            const auto& c = Settings::Map().look.favColor;
            const float r = a_size * 0.57f, w = std::max(a_size * 0.075f, 1.3f);
            a_c.Disc({ a_x, a_y }, r, Rgb(14, 13, 11, static_cast<int>(150.0f * a_alpha)));
            a_c.Ring({ a_x, a_y }, r, Rgb(14, 13, 11, static_cast<int>(220.0f * a_alpha)), w + std::max(a_size * 0.07f, 1.5f));
            a_c.Ring({ a_x, a_y }, r, Rgb(static_cast<int>(c[0] * 255.0f), static_cast<int>(c[1] * 255.0f), static_cast<int>(c[2] * 255.0f), static_cast<int>(255.0f * a_alpha)), w);
        }

        void DrawMarkers(Canvas& a_c, const Frame& a_f, float a_k)
        {
            const auto& s = Settings::Map();
            const float a = a_f.alpha;
            if (!a_f.trail.empty()) {
                const auto& c = s.look.trailColor;
                const float r = std::max(2.1f * a_k, 1.2f);
                for (const auto& [x, y, on] : a_f.trail) {
                    a_c.Disc({ x, y }, r + std::max(0.9f * a_k, 0.8f), Rgb(12, 11, 9, static_cast<int>(150.0f * on * a)));
                    a_c.Disc({ x, y }, r, Rgb(static_cast<int>(c[0] * 255.0f), static_cast<int>(c[1] * 255.0f), static_cast<int>(c[2] * 255.0f), static_cast<int>(255.0f * on * a)));
                }
            }
            for (std::size_t b = 0; b < a_f.beams.size(); ++b) {
                const float* colour = b < a_f.beamColours.size() ? a_f.beamColours[b].data() : s.look.beamColor;
                DrawBeam(a_c, a_f.beams[b], a_k, a, colour, a_f.beamEnds[b], a_f.hoverBeam >= 0 && a_f.beamQuests[b] == a_f.beamQuests[a_f.hoverBeam] ? 1.5f : 1.0f);
            }
            const float size = 16.0f * a_k * s.iconSize;
            const float icons = a * s.look.iconOpacity;  // the icons as opaque as set (the character's and the one under the cursor in full)
            for (const bool fav : { false, true }) {  // the favourites over the rest: a little larger, a ring round them
                for (const auto& i : a_f.icons) {
                    if (i.fav != fav) {
                        continue;
                    }
                    const float grown = (i.count > 1 ? std::min(1.0f + 0.18f * std::log2(static_cast<float>(i.count)), 1.6f) : 1.0f) * (fav ? 1.12f : 1.0f);  // a group: bigger the more
                    if (fav) {
                        FavRing(a_c, i.x, i.y, size * grown, i.alpha * icons);
                    }
                    Icons::Draw(a_c, i.kind, i.x, i.y, size * grown, i.alpha * icons, i.shade);
                }
            }
            for (const auto& q : a_f.quests) {
                Icons::Draw(a_c, q.kind, q.x, q.y, size * 1.15f, q.alpha * icons, q.shade);
            }
            Icons::DrawPlayer(a_c, a_f.px, a_f.py, 18.0f * a_k * s.iconSize, a_f.arrowAngle, a);
            // the one under the cursor: larger, on top, at full light
            const auto& list = a_f.hoverQuest ? a_f.quests : a_f.icons;
            if (a_f.hover >= 0 && static_cast<std::size_t>(a_f.hover) < list.size()) {
                const auto& i = list[a_f.hover];
                if (i.fav) {
                    FavRing(a_c, i.x, i.y, size * 1.45f, a);
                }
                Icons::Draw(a_c, i.kind, i.x, i.y, size * 1.45f, a);
            }
        }

        void DrawMinimap(Canvas& a_c, const Frame& a_f, float a_k)
        {
            using V2 = Canvas::V2;
            const V2    centre{ (a_f.mx0 + a_f.mx1) * 0.5f, (a_f.my0 + a_f.my1) * 0.5f };
            const float rim = (a_f.mx1 - a_f.mx0) * 0.5f;
            // the square's corners: rounded as set (never past a circle); with a frame's picture as round as its hole's
            // (nothing showing between the two)
            const auto  framed = Settings::Map().minimapFrame ? Icons::Frame(Settings::Map().look.frameStyle, a_f.round) : nullptr;
            const float corner = a_f.round ? rim : framed ? rim * Icons::kFrameCorner : std::clamp(Settings::Map().minimapCorner * a_k, 0.0f, rim);
            const float a = a_f.alpha;
            const auto  background = Faded(Rgb(16, 15, 13), a * Settings::Map().backdrop);
            if (Settings::Map().backdrop <= 0.0f) {
                // nothing behind the map: the game itself where it is empty
            } else if (a_f.round) {
                a_c.Disc(centre, rim, background);
            } else {
                a_c.RoundFill(V2{ a_f.mx0, a_f.my0 }, V2{ a_f.mx1, a_f.my1 }, background, corner);
            }
            if (a_f.view) {
                // asked for every frame (an unchanged picture is shown again by MapMesh without drawing); its corners
                // rounded off (a circle: all the way)
                float uv[6];
                if (const auto tex = MapMesh::Render(*a_f.view, uv)) {
                    a_c.RoundImage(tex, V2{ a_f.mx0, a_f.my0 }, V2{ a_f.mx1, a_f.my1 }, Faded(Rgb(255, 255, 255), a), corner, uv);
                }
            }
            const MapMesh::TaskTimer putTogether{ MapMesh::Task::kSprites };
            a_c.Clip(V2{ a_f.mx0, a_f.my0 }, V2{ a_f.mx1, a_f.my1 });
            DrawMarkers(a_c, a_f, a_k);
            a_c.Unclip();
            const float fa = a * Settings::Map().look.frameOpacity;  // the frame as opaque as set
            if (!Settings::Map().minimapFrame || fa <= 0.0f) {
                // no frame: the picture's own edge only
            } else if (framed) {
                // a frame's picture: its hole over ours, the band round it
                const float half = rim / Icons::kFrameHole;
                a_c.Image(framed, V2{ centre.x - half, centre.y - half }, V2{ centre.x + half, centre.y + half }, Faded(Rgb(255, 255, 255), fa));  // as it was painted: the colour set is the drawn frame's
            } else {
                DrawFrame(a_c, a_f.mx0, a_f.my0, a_f.mx1, a_f.my1, corner, a_f.round, a_k, fa);
            }
        }

        // the legend's colours, as set: one of them this opaque (0 .. 255); a text's own shade kept, moved with the colour set
        Canvas::Color LegendTint(const float (&a_rgb)[3], float a_alpha)
        {
            return Rgb(static_cast<int>(a_rgb[0] * 255.0f + 0.5f), static_cast<int>(a_rgb[1] * 255.0f + 0.5f), static_cast<int>(a_rgb[2] * 255.0f + 0.5f), static_cast<int>(a_alpha));
        }
        Canvas::Color LegendText(int a_r, int a_g, int a_b, float a_alpha)
        {
            const auto& c = Settings::Map().look.legendText;
            const auto  of = [&](int a_v, int a_i, float a_was) { return std::clamp(static_cast<int>(static_cast<float>(a_v) * c[a_i] / a_was + 0.5f), 0, 255); };
            return Rgb(of(a_r, 0, 0.9255f), of(a_g, 1, 0.9098f), of(a_b, 2, 0.8627f), static_cast<int>(a_alpha));
        }

        // the legend's panel and icons (the names are text: DrawLegendNames); a hidden kind dimmed, the row under the
        // cursor lit
        void DrawLegend(Canvas& a_c, const Frame& a_f, float a_k)
        {
            const auto& show = Settings::Map().show;
            const auto& look = Settings::Map().look;
            const auto  l = LegendOf(a_f.mx1, a_f.my0, a_k);
            const float corner = 12.0f * a_k;
            a_c.RoundFill({ l.x0, l.y0 }, { l.x1, l.y1 }, LegendTint(look.legendColor, 255.0f * look.legendOpacity), corner);
            {
                // the fold button: a minus unfolded, a plus folded
                float fx0, fy0, fx1, fy1;
                l.FoldBox(fx0, fy0, fx1, fy1);
                a_c.RoundFill({ fx0, fy0 }, { fx1, fy1 }, LegendTint(look.legendButton, l.Fold(a_f.cursorX, a_f.cursorY) ? 50.0f : 24.0f), 7.0f * a_k);
                // its bars in whole pixels, as even or odd as the button: exactly in its middle
                const float mx = (fx0 + fx1) * 0.5f, my = (fy0 + fy1) * 0.5f, arm = std::round((fx1 - fx0) * 0.27f), thick = std::max(std::round(a_k), 1.0f);
                a_c.Fill({ mx - arm, my - thick }, { mx + arm, my + thick }, LegendText(236, 232, 220, 255.0f));
                if (const float up = arm * (1.0f - l.shown); up > thick) {  // the plus's upright grows as it folds
                    a_c.Fill({ mx - thick, my - up }, { mx + thick, my - thick }, LegendText(236, 232, 220, 255.0f));
                    a_c.Fill({ mx - thick, my + thick }, { mx + thick, my + up }, LegendText(236, 232, 220, 255.0f));
                }
            }
            if (l.shown <= 0.01f) {
                return;
            }
            // what it lists: uncovered from the top as it unfolds, and so each group
            const float bottom = l.y1 - 2.0f * a_k;
            const int   lit = l.At(a_f.cursorX, a_f.cursorY);
            for (int i = 0; i < l.count; ++i) {
                const auto& r = l.rows[i];
                const float cy = r.y + l.row * 0.5f;
                if (r.kind >= 0) {
                    a_c.Clip({ l.x0, l.under[r.group].y0 }, { l.x1, std::max(std::min(bottom, l.under[r.group].y1), l.under[r.group].y0) });
                    if (i == lit) {
                        a_c.RoundFill({ l.x0 + 6.0f * a_k, r.y }, { l.x1 - 6.0f * a_k, r.y + l.row }, LegendTint(look.legendButton, 30.0f), 7.0f * a_k);
                    }
                    Icons::Draw(a_c, static_cast<Icons::Kind>(r.kind), l.x0 + 34.0f * a_k, cy, 22.0f * a_k, (show[r.kind] ? 1.0f : 0.3f) * l.shown * l.under[r.group].shown);
                    continue;
                }
                a_c.Clip({ l.x0, l.y0 }, { l.x1, bottom });
                const bool onSwitch = i == lit && l.OnSwitch(a_f.cursorX);
                a_c.RoundFill({ l.x0 + 6.0f * a_k, r.y + a_k }, { l.x1 - 6.0f * a_k, r.y + l.row - a_k }, LegendTint(look.legendButton, (i == lit && !onSwitch ? 40.0f : 16.0f) * l.shown), 7.0f * a_k);
                // an arrow to the right, turning down as the group unfolds
                {
                    const float turn = l.under[r.group].shown * 1.5707963f, c = std::cos(turn), sn = std::sin(turn), size = 5.0f * a_k, cx = l.x0 + 20.0f * a_k;
                    const auto  at = [&](float a_x, float a_y) { return Canvas::V2{ cx + (a_x * c - a_y * sn) * size, cy + (a_x * sn + a_y * c) * size }; };
                    a_c.Triangle(at(-0.6f, -1.0f), at(1.0f, 0.0f), at(-0.6f, 1.0f), LegendText(200, 190, 165, 255.0f * l.shown));
                }
                // its switch: all shown (right, lit), some (the middle), none (left)
                float      sx0, sy0, sx1, sy1;
                const int  state = GroupState(r.group);
                l.SwitchBox(r, sx0, sy0, sx1, sy1);
                const float half = (sy1 - sy0) * 0.5f, knob = std::lerp(sx0 + half, sx1 - half, static_cast<float>(state) * 0.5f);
                a_c.RoundFill({ sx0, sy0 }, { sx1, sy1 }, state == 0 ? LegendTint(look.legendButton, (onSwitch ? 70.0f : 38.0f) * l.shown) : LegendTint(look.legendSwitch, (onSwitch ? 235.0f : state == 2 ? 190.0f : 110.0f) * l.shown), half);
                a_c.Disc({ knob, (sy0 + sy1) * 0.5f }, half - 2.0f * a_k, Rgb(240, 236, 224, static_cast<int>(255.0f * l.shown)));
            }
            a_c.Clip({ l.x0, l.y0 }, { l.x1, bottom });
            const int pressed = l.Button(a_f.cursorX, a_f.cursorY);
            for (int b = 0; b < 2; ++b) {
                float bx0, bx1;
                l.ButtonBox(b, bx0, bx1);
                a_c.RoundFill({ bx0, l.buttons }, { bx1, l.buttons + l.row }, LegendTint(look.legendButton, (b == pressed ? 50.0f : 24.0f) * l.shown), 9.0f * a_k);
            }
            a_c.Clip({ a_f.mx0, a_f.my0 }, { a_f.mx1, a_f.my1 });  // the map's own again
        }

        // the local map: the picture over the game's own (its bottom bar left free), the markers, a frame just inside
        // its edges (it fills the screen)
        void DrawLocal(Canvas& a_c, const Frame& a_f, float a_k)
        {
            a_c.Fill({ a_f.mx0, a_f.my0 }, { a_f.mx1, a_f.my1 }, Rgb(20, 19, 16));
            if (a_f.view) {
                float uv[6];
                if (const auto tex = MapMesh::Render(*a_f.view, uv)) {
                    a_c.RoundImage(tex, { a_f.mx0, a_f.my0 }, { a_f.mx1, a_f.my1 }, Rgb(255, 255, 255), 0.0f, uv);
                }
            }
            DrawMarkers(a_c, a_f, a_k);
            DrawLegend(a_c, a_f, a_k);
            if (a_f.padRing) {
                Icons::DrawCursor(a_c, a_f.cursorX, a_f.cursorY, kRingRadius * a_k, a_f.ringOn);
            }
        }

        // the place's name over the local map
        void DrawTitle(Canvas& a_c, const Frame& a_f, float a_k)
        {
            using V2 = Canvas::V2;
            if (a_f.title.empty()) {
                return;
            }
            const float base = kTextBase;
            const float size = 30.0f * a_k;
            const auto  ts = TextSize(a_f.title.c_str());
            const float kk = base > 0.0f ? size / base : 1.0f;
            const V2    at{ (a_f.mx0 + a_f.mx1) * 0.5f - ts.x * kk * 0.5f, a_f.my0 + std::max(18.0f * a_k, CompassRoom(a_k) + 4.0f * a_k) };  // under the compass's letter
            a_c.Text(size, V2{ at.x + 2.0f * a_k, at.y + 2.0f * a_k }, Rgb(0, 0, 0, 220), a_f.title);
            a_c.Text(size, at, Rgb(236, 232, 220), a_f.title);
            if (a_f.cleared) {
                const char* text = Lang::T(Lang::S::Cleared);
                const float lesser = 20.0f * a_k;
                const auto  cs = TextSize(text);
                const float ck = base > 0.0f ? lesser / base : 1.0f;
                const V2    under{ (a_f.mx0 + a_f.mx1) * 0.5f - cs.x * ck * 0.5f, at.y + ts.y * kk + 2.0f * a_k };
                a_c.Text(lesser, V2{ under.x + 1.5f * a_k, under.y + 1.5f * a_k }, Rgb(0, 0, 0, 220), text);
                a_c.Text(lesser, under, Rgb(150, 205, 140), text);
            }
        }

        // the place's name under (or over) the minimap, as set: its size and colour; clear of a frame's picture
        void DrawZoneName(Canvas& a_c, const Frame& a_f, float a_k)
        {
            using V2 = Canvas::V2;
            const auto& s = Settings::Map();
            const bool  name = s.zoneName && !a_f.title.empty();
            if ((!name && !a_f.cleared)) {
                return;
            }
            const float base = kTextBase;
            const float size = s.zoneSize * a_k;
            const float lesser = size * 0.8f;
            const char* cleared = Lang::T(Lang::S::Cleared);
            // the lines: the name, "Cleared" under it (smaller)
            const auto  measure = [&](const char* a_text, float a_size) {
                const auto  ts = TextSize(a_text);
                const float k = base > 0.0f ? a_size / base : 1.0f;
                return std::pair{ ts.x * k, ts.y * k };
            };
            const auto  nameSize = name ? measure(a_f.title.c_str(), size) : std::pair{ 0.0f, 0.0f };
            const auto  clearedSize = a_f.cleared ? measure(cleared, lesser) : std::pair{ 0.0f, 0.0f };
            const float h = nameSize.second + clearedSize.second;
            const float side = a_f.mx1 - a_f.mx0;
            const float band = s.minimapFrame && !s.look.frameStyle.empty() ? side * (1.0f / Icons::kFrameHole - 1.0f) * 0.5f : (s.minimapFrame ? 4.0f * a_k : 0.0f);
            const float gap = 4.0f * a_k;
            float       y = s.zoneAbove ? a_f.my0 - band - gap - h : a_f.my1 + band + gap;
            y = std::clamp(y, 2.0f * a_k, std::max(screenH.load() - h - 2.0f * a_k, 2.0f * a_k));  // kept on the screen
            const float alpha = a_f.alpha;
            const float mid = (a_f.mx0 + a_f.mx1) * 0.5f;
            const auto  line = [&](const char* a_text, float a_size, float a_w, Canvas::Color a_colour) {
                const V2 at{ mid - a_w * 0.5f, y };
                a_c.Text(a_size, V2{ at.x + 1.5f * a_k, at.y + 1.5f * a_k }, Faded(Rgb(0, 0, 0, 220), alpha), a_text);
                a_c.Text(a_size, at, Faded(a_colour, alpha), a_text);
            };
            if (name) {
                line(a_f.title.c_str(), size, nameSize.first,
                    Rgb(static_cast<int>(s.zoneColor[0] * 255.0f), static_cast<int>(s.zoneColor[1] * 255.0f), static_cast<int>(s.zoneColor[2] * 255.0f)));
                y += nameSize.second;
            }
            if (a_f.cleared) {
                line(cleared, lesser, clearedSize.first, Rgb(150, 205, 140));
            }
        }

        // N, E, S, W just inside the rim, where those ways lie on the picture (north red); the letters as the language has them
        void DrawCompass(Canvas& a_c, const Frame& a_f, float a_k)
        {
            using V2 = Canvas::V2;
            if (!Settings::Map().compass) {
                return;
            }
            std::vector<std::string> letters;
            {
                std::string_view all = Lang::T(Lang::S::CompassLetters);
                while (!all.empty()) {
                    const auto gap = all.find(' ');
                    if (gap != 0) {
                        letters.emplace_back(all.substr(0, gap));
                    }
                    all = gap == std::string_view::npos ? std::string_view{} : all.substr(gap + 1);
                }
                if (letters.size() != 4) {
                    letters = { "N", "E", "S", "W" };
                }
            }
            const float base = kTextBase;
            const float size = CompassSize(a_f.local, a_k);
            const float kk = base > 0.0f ? size / base : 1.0f;
            const float inset = CompassInset(a_f.local, a_k);
            // the local map: above the keys' hints at the bottom
            const float bottom = a_f.local ? 44.0f * a_k : 0.0f;
            const V2    centre{ (a_f.mx0 + a_f.mx1) * 0.5f, (a_f.my0 + a_f.my1 - bottom) * 0.5f };
            const float hw = (a_f.mx1 - a_f.mx0) * 0.5f - inset, hh = (a_f.my1 - a_f.my0 - bottom) * 0.5f - inset;
            const float alpha = a_f.alpha * (a_f.local ? 1.0f : Settings::Map().minimapOpacity);
            for (int i = 0; i < 4; ++i) {
                const auto [ux, uy] = a_f.compass[static_cast<std::size_t>(i)];
                if (ux == 0.0f && uy == 0.0f) {
                    continue;
                }
                float t;
                if (a_f.round) {
                    t = std::min(hw, hh);
                } else {
                    t = std::min(std::abs(ux) > 1e-4f ? hw / std::abs(ux) : FLT_MAX, std::abs(uy) > 1e-4f ? hh / std::abs(uy) : FLT_MAX);
                    if (!a_f.local) {
                        t = std::min(t, std::min(hw, hh) * 1.2f);  // the rounded corners: not out past them
                    }
                }
                const auto& text = letters[static_cast<std::size_t>(i)];
                const auto  ts = TextSize(text.c_str());
                const V2    at{ centre.x + ux * t - ts.x * kk * 0.5f, centre.y + uy * t - ts.y * kk * 0.5f };
                const auto  colour = i == 0 ? Rgb(235, 85, 60) : Rgb(236, 232, 220);
                a_c.Text(size, V2{ at.x + 1.5f * a_k, at.y + 1.5f * a_k }, Faded(Rgb(0, 0, 0, 220), alpha), text);
                a_c.Text(size, at, Faded(colour, alpha), text);
            }
        }

        // the keys, at the bottom: on to the world map, closed
        void DrawHint(Canvas& a_c, const Frame& a_f, float a_k)
        {
            using V2 = Canvas::V2;
            const auto  turn = Settings::BindName(kRotateKey, 0);
            const auto& s = Settings::Map();
            const auto  key = padInUse ? s.markKeyPad : s.markKey;
            const auto  mark = key != 0 ? std::format("{}  {}        ", Settings::BindName(key, padInUse ? s.markModPad : s.markMod), Lang::T(Lang::S::HintMark)) : std::string();
            const auto  text = padInUse ? std::format("D-pad {}        X  {}        LS  {}        RS  {}        LT / RT  {}        R3  {}        {}B  {}",
                                                         padRing ? std::format(">  {}", Lang::T(Lang::S::Legend)) : std::format("<  {}", Lang::T(Lang::S::HintCursor)), Lang::T(Lang::S::HintWorld),
                                                         Lang::T(Lang::S::HintMove), Lang::T(Lang::S::HintRotate), Lang::T(Lang::S::HintZoom), Lang::T(Lang::S::HintReset), mark, Lang::T(Lang::S::HintClose)) :
                              std::format("M  {}        {}  {}        {}R  {}        Esc  {}", Lang::T(Lang::S::HintWorld), turn, Lang::T(Lang::S::HintRotate), mark, Lang::T(Lang::S::HintReset), Lang::T(Lang::S::HintClose));
            const float base = kTextBase;
            const float size = 24.0f * a_k;
            const auto  ts = TextSize(text.c_str());
            const float kk = base > 0.0f ? size / base : 1.0f;
            const V2    at{ (a_f.mx0 + a_f.mx1) * 0.5f - ts.x * kk * 0.5f, a_f.my1 - 48.0f * a_k };
            a_c.Text(size, V2{ at.x + 2.0f * a_k, at.y + 2.0f * a_k }, Rgb(0, 0, 0, 200), text);
            a_c.Text(size, at, Rgb(225, 220, 205, 230), text);
        }

        // the performance panel (the detailed log on): what the map costs, a second's worth, in the corner the minimap
        // leaves free
        void DrawPerf(Canvas& a_c, float a_k)
        {
            using V2 = Canvas::V2;
            const auto& s = Settings::Map();
            const auto  st = MapMesh::Live();
            if (!s.debugLog || !st.valid) {
                return;
            }
            // a line: what it is on the left, one or two numbers in columns at the right; a section's head has a bar under it
            struct Row
            {
                std::string  label, first, second;
                Canvas::Color colour, numbers;
                float        share = -1.0f;    // a head: this much of a frame (the bar)
                float        size = 1.0f, gap = 0.0f;  // of the text's; the room over it, in rows
            };
            static std::vector<Row> rows;  // written anew when the numbers are (once a second)
            static std::uint32_t    written = 0;
            const auto plain = Rgb(228, 225, 214), dim = Rgb(150, 148, 140), gold = Rgb(240, 200, 110), bad = Rgb(240, 110, 90);
            const auto cpuColour = Rgb(110, 180, 245), gpuColour = Rgb(135, 215, 125), mapColour = Rgb(215, 180, 130);
            const auto ms = [](float a_v) { return std::format("{:.2f}", a_v); };
            const auto head = [&](const char* a_name, std::string a_value, std::string a_more, Canvas::Color a_colour, float a_share) {
                rows.push_back({ a_name, std::move(a_value), std::move(a_more), a_colour, a_colour, a_share, 1.15f, 0.55f });
            };
            const auto timed = [&](const char* a_name, float a_mean, float a_max, float a_much) {
                rows.push_back({ a_name, ms(a_mean), ms(a_max), plain, a_max >= a_much ? bad : plain });
            };
            const auto fact = [&](const char* a_name, std::string a_value, bool a_bad = false) { rows.push_back({ a_name, "", std::move(a_value), dim, a_bad ? bad : plain }); };
            if (rows.empty() || written != st.serial) {
                written = st.serial;
                rows.clear();
                const float whole = std::max(st.frameMs, 0.01f);
                const float cpu = st.updateMs + st.drawMs;
                const auto  percent = [&](float a_ms) { return std::format("{:.1f}%", a_ms / whole * 100.0f); };

                const auto task = [&](const char* a_name, MapMesh::Task a_task) {
                    timed(a_name, st.taskMs[static_cast<std::size_t>(a_task)], st.taskMax[static_cast<std::size_t>(a_task)], 2.0f);
                };
                rows.push_back({ "Detailed MiniMap", "", std::format("{:.0f} fps   {:.1f} ms", st.fps, st.frameMs), gold, plain, -1.0f, 1.1f });
                rows.push_back({ "ms a frame", "mean", "max", dim, dim });

                head("CPU", ms(cpu) + " ms", percent(cpu), cpuColour, cpu / whole);
                timed("Map update", st.updateMs, st.updateMax, 4.0f);
                timed("   reading the world", st.workMs, st.workMax, 2.0f);
                task("   finding icons", MapMesh::Task::kIcons);
                task("   quests", MapMesh::Task::kQuests);
                task("   paths", MapMesh::Task::kPaths);
                task("   laying the map out", MapMesh::Task::kLayOut);
                timed("Drawing", st.drawMs, st.drawMax, 4.0f);
                timed("   3D picture", st.renderMs, st.renderMax, 3.0f);
                task("   new models to the GPU", MapMesh::Task::kStream);
                task("   icons and text", MapMesh::Task::kSprites);
                task("   sending them", MapMesh::Task::kSend);
                task("This log (not in the sum)", MapMesh::Task::kLog);
                fact("Memory", std::format("{:.1f} MB", st.cpuMB));

                if (st.gpuTimed) {
                    const float gpu = st.gpuMs + st.gpuSpriteMs;
                    head("GPU", ms(gpu) + " ms", percent(gpu), gpuColour, gpu / whole);
                    timed("3D picture", st.gpuMs, st.gpuMax, 4.0f);
                    fact("   one redraw", std::format("{:.2f} ms", st.gpuEach));
                    timed("Icons and text", st.gpuSpriteMs, st.gpuSpriteMax, 2.0f);
                } else {
                    head("GPU", "", "not measured yet", gpuColour, 0.0f);
                }
                fact("   redrawn / reused a second", std::format("{} / {}", st.redraws, st.reused));
                fact("   triangles / draw calls", std::format("{}k / {}", st.drawnTriangles / 1000, st.drawCalls));
                fact("Memory: models / pictures", std::format("{:.1f} / {:.1f} MB", st.gpuMB, st.picturesMB));

                head("Map", "", std::format("{}k triangles", st.placedTriangles / 1000), mapColour, -1.0f);
                fact("References / meshes placed", std::format("{} / {}", st.refs, st.placed));
                fact("Models / on the GPU", std::format("{} / {}", st.models, st.onGpu));
                fact("Being read / failed", std::format("{} / {}", st.decoding, st.failed));
                fact("Waiting: decode / GPU / events", std::format("{} / {} / {}", st.decodeQueue, st.gpuReads, st.events));
                fact("A second: refs / models / uploads", std::format("{} / {} / {}", st.refsTaken, st.modelsMade, st.uploads));
            }

            const float size = 17.0f * a_k;
            const float base = kTextBase;
            const auto  wide = [&](const std::string& a_text, float a_size) { return a_text.empty() || base <= 0.0f ? 0.0f : TextSize(a_text.c_str()).x * a_size / base; };
            const float line = size * 1.2f, pad = 12.0f * a_k, column = 62.0f * a_k, bar = 3.0f * a_k;
            float       width = 270.0f * a_k, height = 0.0f;
            for (const auto& row : rows) {
                const float numbers = row.first.empty() ? wide(row.second, size * row.size) : column + wide(row.first, size * row.size);
                width = std::max(width, wide(row.label, size * row.size) + numbers + 18.0f * a_k);
                height += line * (row.size + row.gap) + (row.share >= 0.0f ? bar * 2.0f : 0.0f);
            }
            const float w = width + pad * 2.0f, h = height + pad * 2.0f;
            // the minimap's side of the screen (top or bottom), the other corner
            const bool  right = (s.anchor & 1) == 0, bottom = (s.anchor & 2) != 0;
            const float x0 = right ? screenW - w - 16.0f * a_k : 16.0f * a_k;
            const float y0 = bottom ? screenH - h - 16.0f * a_k : 16.0f * a_k;
            const float left = x0 + pad, edge = x0 + w - pad;
            a_c.RoundFill(V2{ x0, y0 }, V2{ x0 + w, y0 + h }, Rgb(12, 13, 16, 220), 7.0f * a_k);
            float y = y0 + pad;
            for (const auto& row : rows) {
                const float text = size * row.size;
                y += line * row.gap;
                a_c.Text(text, V2{ left, y }, row.colour, row.label);
                if (!row.first.empty()) {
                    a_c.Text(text, V2{ edge - column - wide(row.first, text), y }, row.colour == dim ? dim : row.share >= 0.0f ? row.numbers : plain, row.first);
                }
                a_c.Text(text, V2{ edge - wide(row.second, text), y }, row.numbers, row.second);
                y += line * row.size;
                if (row.share >= 0.0f) {
                    // the whole bar is a whole frame
                    const float full = edge - left;
                    a_c.RoundFill(V2{ left, y }, V2{ edge, y + bar }, Rgb(255, 255, 255, 28), bar * 0.5f);
                    a_c.RoundFill(V2{ left, y }, V2{ left + std::max(full * std::min(row.share, 1.0f), bar), y + bar }, row.colour, bar * 0.5f);
                    y += bar * 2.0f;
                }
            }
        }

        // the legend's title and names (its panel and icons: DrawLegend)
        void DrawLegendNames(Canvas& a_c, const Frame& a_f, float a_k)
        {
            using V2 = Canvas::V2;
            const auto& show = Settings::Map().show;
            const auto  l = LegendOf(a_f.mx1, a_f.my0, a_k);
            const float base = kTextBase;
            const auto  text = [&](const char* a_text, float a_x, float a_cy, float a_size, int a_r, int a_g, int a_b, float a_alpha) {
                const float y = a_cy - Fonts::Middle(a_size);  // the capitals' middle on the row's
                a_c.Text(a_size, V2{ a_x + 1.5f * a_k, y + 1.5f * a_k }, Rgb(0, 0, 0, static_cast<int>(200.0f * a_alpha)), a_text);
                a_c.Text(a_size, V2{ a_x, y }, LegendText(a_r, a_g, a_b, 255.0f * a_alpha), a_text);
            };
            {
                // level with the fold button
                float fx0, fy0, fx1, fy1;
                l.FoldBox(fx0, fy0, fx1, fy1);
                text(Lang::T(Lang::S::Legend), l.x0 + 14.0f * a_k, (fy0 + fy1) * 0.5f, 24.0f * a_k, 236, 232, 220, 1.0f);
            }
            if (l.shown <= 0.01f) {
                return;
            }
            const float bottom = l.y1 - 2.0f * a_k;
            for (int i = 0; i < l.count; ++i) {
                const auto& r = l.rows[i];
                const float cy = r.y + l.row * 0.5f;
                if (r.kind < 0) {
                    a_c.Clip({ l.x0, l.y0 }, { l.x1, bottom });
                    text(Icons::Name(static_cast<Icons::Group>(r.group)), l.x0 + 34.0f * a_k, cy, 21.0f * a_k, 236, 226, 200, l.shown);
                } else {
                    const auto& u = l.under[r.group];
                    a_c.Clip({ l.x0, u.y0 }, { l.x1, std::max(std::min(bottom, u.y1), u.y0) });
                    text(Icons::Name(static_cast<Icons::Kind>(r.kind)), l.x0 + 56.0f * a_k, cy, 20.0f * a_k, show[r.kind] ? 226 : 130, show[r.kind] ? 222 : 126, show[r.kind] ? 210 : 118, l.shown * u.shown);
                }
            }
            a_c.Clip({ l.x0, l.y0 }, { l.x1, bottom });
            for (int b = 0; b < 2; ++b) {
                float bx0, bx1;
                l.ButtonBox(b, bx0, bx1);
                const char* label = Lang::T(b == 0 ? Lang::S::ShowAll : Lang::S::HideAll);
                const float kk = base > 0.0f ? 19.0f * a_k / base : 1.0f;
                text(label, (bx0 + bx1) * 0.5f - TextSize(label).x * kk * 0.5f, l.buttons + l.row * 0.5f, 19.0f * a_k, 236, 232, 220, l.shown);
            }
            a_c.Unclip();
        }

        // the name of the icon under the cursor, to its right, as the game's map has it
        void DrawHoverName(Canvas& a_c, const Frame& a_f, float a_k)
        {
            using V2 = Canvas::V2;
            const auto& list = a_f.hoverQuest ? a_f.quests : a_f.icons;
            const bool  beam = a_f.hover < 0 && a_f.hoverBeam >= 0;
            if (a_f.hoverName.empty() || (!beam && (a_f.hover < 0 || static_cast<std::size_t>(a_f.hover) >= list.size()))) {
                return;
            }
            const float ix = beam ? a_f.hoverX + 6.0f * a_k : list[a_f.hover].x, iy = beam ? a_f.hoverY - 14.0f * a_k : list[a_f.hover].y;
            const float base = kTextBase;
            const float size = 28.0f * a_k;
            const auto  ts = TextSize(a_f.hoverName.c_str());
            const float kk = base > 0.0f ? size / base : 1.0f;
            float       nx = ix + 17.0f * a_k * Settings::Map().iconSize;
            if (a_f.padRing) {
                nx = std::max(nx, a_f.cursorX + (kRingRadius * 1.6f + 4.0f) * a_k);  // clear of the ring
            }
            const V2    at{ nx, iy - ts.y * kk * 0.5f };
            a_c.Text(size, V2{ at.x + 2.0f * a_k, at.y + 2.0f * a_k }, Rgb(0, 0, 0, 220), a_f.hoverName);
            a_c.Text(size, at, Rgb(245, 243, 236), a_f.hoverName);
            if (a_f.hoverFav != 0 || a_f.hoverTele != 0) {
                // under it, what its key does
                using S = Lang::S;
                const auto& s = Settings::Map();
                const bool  tele = a_f.hoverTele != 0;
                const bool  dull = tele ? a_f.hoverTele == 3 : a_f.hoverFav == 3;  // no key: why not
                const auto  key = tele ? (padInUse ? Settings::BindName(s.teleKeyPad, s.teleModPad) : Settings::BindName(s.teleKey, s.teleMod)) :
                                         (padInUse ? Settings::BindName(s.favKeyPad, s.favModPad) : Settings::BindName(s.favKey, s.favMod));
                const auto  what = Lang::T(tele ? (a_f.hoverTele == 3 ? S::TeleportNot : a_f.hoverTele == 2 ? S::TeleportSure : S::TeleportDo) :
                                                  (a_f.hoverFav == 3 ? S::FavSeveral : a_f.hoverFav == 1 ? S::FavAdd : S::FavRemove));
                const auto  line = dull ? std::string(what) : std::format("{}  {}", key, what);
                const float lineSize = 19.0f * a_k;
                const V2    under{ at.x, at.y + ts.y * kk * 0.94f };
                const auto& c = s.look.favColor;
                a_c.Text(lineSize, V2{ under.x + 1.5f * a_k, under.y + 1.5f * a_k }, Rgb(0, 0, 0, 220), line);
                a_c.Text(lineSize, under, dull ? Rgb(190, 186, 176) : Rgb(static_cast<int>(c[0] * 255.0f), static_cast<int>(c[1] * 255.0f), static_cast<int>(c[2] * 255.0f)), line);
            }
        }

        // the size of what the game draws to: the menus' own pixels
        void TakeScreen()
        {
            const auto size = RE::BSGraphics::Renderer::GetScreenSize();
            if (size.width > 0 && size.height > 0) {
                screenW = static_cast<float>(size.width);
                screenH = static_cast<float>(size.height);
            }
        }

        // the local map, inside its menu's own drawing: before the cursor menu, the game's cursor over it
        void DrawLocalMenu()
        {
            const Timed timed{ &MapMesh::NoteDraw, true };
            std::shared_ptr<const Frame> held;
            {
                std::scoped_lock lock(frameLock);
                held = localFrame;
            }
            const auto  ui = RE::UI::GetSingleton();
            const float w = screenW, h = screenH, k = h / 1080.0f;
            if (!held || !held->has || w <= 0.0f || h <= 0.0f || !ui || !ui->IsShowingMenus()) {
                return;
            }
            const auto&             f = *held;
            static Overlay::Sprites sprites;
            sprites.Clear();
            StepLegend();
            sprites.Clip({ f.mx0, f.my0 }, { f.mx1, f.my1 });
            DrawLocal(sprites, f, k);
            sprites.Unclip();
            DrawCompass(sprites, f, k);
            DrawTitle(sprites, f, k);
            DrawHint(sprites, f, k);
            DrawLegendNames(sprites, f, k);
            DrawHoverName(sprites, f, k);
            DrawPerf(sprites, k);
            Overlay::Draw(sprites.batches, w, h, Settings::Map().debugLog ? &MapMesh::NoteGpu : nullptr, true);
        }

        // the minimap, right after the HUD's own movie: every other menu lies over it
        void DrawHud()
        {
            const auto  ui = RE::UI::GetSingleton();
            const float w = screenW, h = screenH, k = h / 1080.0f;
            if (!ui || w <= 0.0f || h <= 0.0f || LocalMenuOpen() || ui->GameIsPaused() || menuOver || !ui->IsShowingMenus()) {
                return;
            }
            const Timed timed{ &MapMesh::NoteDraw, false };
            std::shared_ptr<const Frame> held;
            {
                std::scoped_lock lock(frameLock);
                held = frame;
            }
            static Overlay::Sprites sprites;  // its room kept from frame to frame
            sprites.Clear();
            if (held && held->has) {
                const auto& f = *held;
                DrawMinimap(sprites, f, k);
                const MapMesh::TaskTimer putTogether{ MapMesh::Task::kSprites };
                DrawCompass(sprites, f, k);
                DrawZoneName(sprites, f, k);
            }
            {
                const MapMesh::TaskTimer putTogether{ MapMesh::Task::kSprites };
                DrawPerf(sprites, k);
            }
            const MapMesh::TaskTimer sending{ MapMesh::Task::kSend };
            if (Overlay::Draw(sprites.batches, w, h, Settings::Map().debugLog ? &MapMesh::NoteGpu : nullptr)) {
                undrawn = 0.0f;  // (not drawn: nothing to draw to, or the shaders still compile)
            }
        }

        // the journal's quest list: its Miscellaneous entry (made by the journal itself, no form: "$MISCELLANEOUS")
        void ReadMiscEntry(RE::JournalMenu* a_menu)
        {
            auto&          list = a_menu->GetRuntimeData().questsTab.titleList;
            RE::GFxValue   entries;
            if (!list.IsObject() || !list.GetMember("entryList", &entries) || !entries.IsArray()) {
                return;
            }
            for (std::uint32_t i = 0; i < entries.GetArraySize(); ++i) {
                RE::GFxValue entry, text, active;
                if (!entries.GetElement(i, &entry) || !entry.IsObject() || !entry.GetMember("text", &text) || !text.IsString()) {
                    continue;
                }
                if (std::string_view(text.GetString()) != "$MISCELLANEOUS" || !entry.GetMember("active", &active) || !active.IsBool()) {
                    continue;
                }
                if (active.GetBool() != Fog::MiscShown()) {
                    logger::info("journal: Miscellaneous set {}", active.GetBool() ? "active" : "inactive");
                    Fog::NoteMiscShown(active.GetBool());
                    sinceQuests = kStaticEvery;  // the quests looked at again at once
                }
                return;
            }
        }

        // ---- hooks

        // HUDMenu::AdvanceMovie: every frame on the main thread, after the camera has been placed for it
        struct HudAdvanceHook
        {
            static void thunk(RE::HUDMenu* a_this, float a_interval, std::uint32_t a_currentTime)
            {
                func(a_this, a_interval, a_currentTime);
                Update();
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        // HUDMenu::PostDisplay: the HUD's movie drawn, ours over it
        struct HudDisplayHook
        {
            static void thunk(RE::HUDMenu* a_this)
            {
                func(a_this);
                if (!ownLayer) {
                    DrawHud();
                }
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        // JournalMenu::AdvanceMovie: its Miscellaneous entry read while it is up - set active or not (the game keeps that
        // apart from the quests' own active flags, nowhere we can read it)
        struct JournalAdvanceHook
        {
            static void thunk(RE::JournalMenu* a_this, float a_interval, std::uint32_t a_currentTime)
            {
                func(a_this, a_interval, a_currentTime);
                ReadMiscEntry(a_this);
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        // MapMenu::AdvanceMovie: every frame of the map menu (the HUD does not run then)
        struct MapAdvanceHook
        {
            static void thunk(RE::MapMenu* a_this, float a_interval, std::uint32_t a_currentTime)
            {
                if (overWorld && LocalMenuOpen()) {
                    return;  // ours over it: the world map waits (no markers picked under our cursor, no sounds)
                }
                func(a_this, a_interval, a_currentTime);
                UpdateMapMenu(a_this);
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        // the map menu's handlers (moving, looking, zooming the world map, picking its markers; its local map key, L,
        // which would switch it to the game's local map as ours closes on the same key): idle while ours is over it
        template <int N>
        struct MapHandlerHook
        {
            static bool thunk(RE::MenuEventHandler* a_this, RE::InputEvent* a_event)
            {
                return !(overWorld && LocalMenuOpen()) && func(a_this, a_event);
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        // our local map's menu: no movie of its own - updated and drawn (our sprites) where the game updates and draws
        // a menu, so the cursor menu still comes after it
        class LocalMenu final : public RE::IMenu
        {
        public:
            LocalMenu()
            {
                using Flag = RE::UI_MENU_FLAGS;
                menuFlags.set(Flag::kPausesGame, Flag::kUsesCursor, Flag::kUsesMenuContext, Flag::kModal, Flag::kDisablePauseMenu, Flag::kCustomRendering);
                depthPriority = 4;  // over the map menu (3) when opened on its world map
                inputContext = Context::kMenuMode;
            }

            static RE::IMenu* Create() { return new LocalMenu(); }

            void AdvanceMovie(float, std::uint32_t) override { UpdateLocal(); }
            void PostDisplay() override { DrawLocalMenu(); }

            RE::UI_MESSAGE_RESULTS ProcessMessage(RE::UIMessage& a_message) override
            {
                if (a_message.type == RE::UI_MESSAGE_TYPE::kHide || a_message.type == RE::UI_MESSAGE_TYPE::kForceHide) {
                    CloseLocal();
                }
                return RE::IMenu::ProcessMessage(a_message);
            }
        };

        // the minimap's own menu, for where the HUD does not draw it: always there under the others, it takes no input
        class HudLayer final : public RE::IMenu
        {
        public:
            HudLayer()
            {
                using Flag = RE::UI_MENU_FLAGS;
                menuFlags.set(Flag::kAlwaysOpen, Flag::kRequiresUpdate, Flag::kAllowSaving);
                depthPriority = 0;
                inputContext = Context::kNone;
            }

            static RE::IMenu* Create() { return new HudLayer(); }

            void AdvanceMovie(float, std::uint32_t) override {}
            void PostDisplay() override
            {
                if (ownLayer) {
                    DrawHud();
                }
            }
        };

        void CloseLocalMenu(bool a_toWorldMap)
        {
            if (const auto queue = RE::UIMessageQueue::GetSingleton()) {
                queue->AddMessage(kLocalMenu, RE::UI_MESSAGE_TYPE::kHide, nullptr);
                if (a_toWorldMap) {
                    worldWanted = true;
                    worldWait = 0;
                    queue->AddMessage(RE::MapMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kShow, nullptr);
                }
            }
        }

        // ---- the keys: one code for every device, as SKSE counts them (the keyboard's scan codes, 256 + a mouse button,
        // 264 / 265 the wheel, 266 + a gamepad button); a bind is a key and, optionally, another held with it
        constexpr std::uint32_t kMouseBase = 256, kPadBase = 266;
        constexpr std::uint32_t kWheelUp = kMouseBase + 8, kWheelDown = kMouseBase + 9;

        std::uint32_t Code(const RE::ButtonEvent* a_button)
        {
            const auto id = a_button->GetIDCode();
            switch (a_button->GetDevice()) {
            case RE::INPUT_DEVICE::kKeyboard:
                return id;
            case RE::INPUT_DEVICE::kMouse:
                return kMouseBase + id;
            case RE::INPUT_DEVICE::kGamepad:
                {
                    // XInput's button bits, the triggers as 9 and 10
                    constexpr std::uint32_t kButtons[] = { 0x0001, 0x0002, 0x0004, 0x0008, 0x0010, 0x0020, 0x0040, 0x0080, 0x0100, 0x0200, 0x1000, 0x2000, 0x4000, 0x8000, 0x0009, 0x000A };
                    for (std::uint32_t i = 0; i < std::size(kButtons); ++i) {
                        if (id == kButtons[i]) {
                            return kPadBase + i;
                        }
                    }
                    return 0;
                }
            default:
                return 0;
            }
        }

        // the game's own keys for the map (Quick Map) and for its world / local switch (LocalMap): from ours to the world map
        bool WorldMapEvent(const RE::ButtonEvent* a_button)
        {
            const auto events = RE::UserEvents::GetSingleton();
            const auto& name = a_button->QUserEvent();
            return events && !name.empty() && (name == events->quickMap || name == events->localMap);
        }

        // what is held down now (the wheel never is)
        std::mutex                        heldLock;
        std::unordered_set<std::uint32_t> held;

        void NoteHeld(const RE::ButtonEvent* a_button)
        {
            const auto code = Code(a_button);
            if (code == 0 || code == kWheelUp || code == kWheelDown) {
                return;
            }
            std::scoped_lock lock(heldLock);
            if (a_button->IsPressed()) {
                held.insert(code);
            } else {
                held.erase(code);
            }
        }

        bool Held(std::uint32_t a_code)
        {
            std::scoped_lock lock(heldLock);
            return held.contains(a_code);
        }

        enum class Action
        {
            kToggle,
            kBeam,
            kLocalMap,
            kZoomIn,
            kZoomOut
        };

        // what a key does now: a bind whose other key is held first (Shift + N over N alone)
        std::optional<Action> ActionOf(std::uint32_t a_code)
        {
            const auto& s = Settings::Map();
            const std::tuple<std::uint32_t, std::uint32_t, Action> binds[] = { { s.toggleKey, s.toggleMod, Action::kToggle }, { s.beamKey, s.beamMod, Action::kBeam },
                { s.localMapKey, s.localMapMod, Action::kLocalMap }, { s.zoomInKey, s.zoomInMod, Action::kZoomIn }, { s.zoomOutKey, s.zoomOutMod, Action::kZoomOut },
                // the gamepad's own binds, working beside the keyboard's
                { s.toggleKeyPad, s.toggleModPad, Action::kToggle }, { s.beamKeyPad, s.beamModPad, Action::kBeam }, { s.localMapKeyPad, s.localMapModPad, Action::kLocalMap },
                { s.zoomInKeyPad, s.zoomInModPad, Action::kZoomIn }, { s.zoomOutKeyPad, s.zoomOutModPad, Action::kZoomOut } };
            std::optional<Action> alone;
            for (const auto& [key, mod, action] : binds) {
                if (key == 0 || key != a_code) {
                    continue;
                }
                if (mod != 0 && Held(mod)) {
                    return action;
                }
                if (mod == 0 && !alone) {
                    alone = action;
                }
            }
            return alone;
        }

        // the minimap's range where the character is (outside or inside), a_steps notches in (out: < 0)
        void Zoom(float a_steps)
        {
            const auto player = RE::PlayerCharacter::GetSingleton();
            const auto cell = player ? player->GetParentCell() : nullptr;
            auto&      s = Settings::Map();
            float&     range = cell && cell->IsInteriorCell() ? s.minimapRangeInside : s.minimapRange;
            range = std::clamp(range * std::pow(0.85f, a_steps), 300.0f, 12000.0f);
            saveIn = 1.0f;  // written once the zooming stops
        }

        // the keys during gameplay (the minimap's, the beam's: shown / hidden, remembered in the ini; the local map's;
        // the zoom) and the mouse and the sticks for the local map
        class InputSink final : public RE::BSTEventSink<RE::InputEvent*>
        {
        public:
            static InputSink* GetSingleton()
            {
                static InputSink sink;
                return &sink;
            }

            RE::BSEventNotifyControl ProcessEvent(RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>*) override
            {
                auto& s = Settings::Map();
                for (auto event = a_event ? *a_event : nullptr; event; event = event->next) {
                    if (event->GetDevice() == RE::INPUT_DEVICE::kGamepad) {
                        if (const auto stick = event->AsThumbstickEvent(); !stick || std::hypot(stick->xValue, stick->yValue) > 0.3f) {
                            padInUse = true;
                        }
                    } else if (event->GetDevice() == RE::INPUT_DEVICE::kKeyboard || event->GetDevice() == RE::INPUT_DEVICE::kMouse) {
                        padInUse = false;
                    }
                    if (const auto move = event->AsMouseMoveEvent(); move && local.open) {
                        rawX += static_cast<float>(move->mouseInputX);
                        rawY += static_cast<float>(move->mouseInputY);
                        continue;
                    }
                    if (const auto stick = event->AsThumbstickEvent()) {
                        (stick->IsLeft() ? leftStick : rightStick) = { stick->xValue, stick->yValue };
                        continue;
                    }
                    const auto button = event->AsButtonEvent();
                    if (!button) {
                        continue;
                    }
                    NoteHeld(button);
                    const auto code = Code(button);
                    const bool typing = button->IsDown() && button->GetDevice() == RE::INPUT_DEVICE::kKeyboard && Typing();
                    if (button->IsDown() && !mapTouched && !typing) {
                        const auto ui = RE::UI::GetSingleton();
                        mapTouched = ui && ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
                    }
                    if (button->GetDevice() == RE::INPUT_DEVICE::kKeyboard) {
                        if (const int pan = PanKey(button->GetIDCode()); pan >= 0) {
                            panKeys[pan] = local.open && button->IsPressed() && (panKeys[pan] || !typing);
                        }
                    }
                    if (typing) {
                        continue;  // a letter, not a key of ours
                    }
                    if (local.open && !captureSlot && button->IsDown() && code != 0) {
                        const auto pressed = [&](std::uint32_t a_key, std::uint32_t a_mod) { return code == a_key && (a_mod == 0 || Held(a_mod)); };
                        markAsked = markAsked || pressed(s.markKey, s.markMod) || pressed(s.markKeyPad, s.markModPad);
                        teleAsked = teleAsked || (s.teleport && (pressed(s.teleKey, s.teleMod) || pressed(s.teleKeyPad, s.teleModPad)));
                        favAsked = favAsked || pressed(s.favKey, s.favMod) || pressed(s.favKeyPad, s.favModPad);
                    }
                    // the local map: its rotate key held turns it, R puts it back
                    if (code == kRotateKey) {
                        turnHeld = local.open && button->IsPressed();
                    }
                    if (local.open && (code == 19 || code == kPadRS) && button->IsDown() && !captureSlot) {
                        viewReset = true;
                    }
                    if (code == kMouseBase) {
                        mouseHeld = button->IsPressed();
                        mouseClicked = mouseClicked || (button->IsDown() && local.open);
                    } else if (button->IsDown() && (code == kWheelUp || code == kWheelDown) && local.open) {
                        wheel += code == kWheelUp ? 1 : -1;
                    }
                    if (local.open && !captureSlot && button->IsDown() && code >= kPadBase && code <= kPadBase + 3 && !Held(kPadBase + 8)) {
                        padNav |= 1 << (code - kPadBase);  // up, down, left, right
                    }
                    if (local.open && !captureSlot && button->IsDown() && code == kPadBase + 10) {
                        padNav |= 16;  // A
                    }
                    // our local map up: closed by Esc, Tab, gamepad B or its own key; M goes on to the world map
                    // over the map menu's world map: its own key or the map's keys go back to it, Esc closes both
                    if (!captureSlot && code != 0 && button->IsDown() && LocalMenuOpen()) {
                        const bool shut = code == kEscape || code == 15 || code == kPadBase + 11;
                        const bool own = ActionOf(code) == Action::kLocalMap && !(code >= kPadBase && code <= kPadBase + 3);  // the d-pad walks the legend here (B closes)
                        const bool world = code == 50 || code == kPadBase + 12 || WorldMapEvent(button);  // M, the gamepad's X, the game's map key
                        if (overWorld) {
                            if (own || world) {
                                CloseLocalMenu(false);
                                worldWanted = true;  // should the map menu switch to its local map on the same key: back to the world map
                                worldWait = 0;
                            } else if (shut) {
                                CloseLocalMenu(false);
                                if (const auto queue = RE::UIMessageQueue::GetSingleton()) {
                                    queue->AddMessage(RE::MapMenu::MENU_NAME, RE::UI_MESSAGE_TYPE::kHide, nullptr);
                                }
                            }
                        } else if (shut || own) {
                            CloseLocalMenu(false);
                        } else if (world) {
                            CloseLocalMenu(true);
                        }
                        continue;
                    }
                    // its key on the map menu's world map: ours over it
                    if (!captureSlot && code != 0 && button->IsDown() && s.enabled && s.localMap && Allowed() && ActionOf(code) == Action::kLocalMap) {
                        if (const auto ui = RE::UI::GetSingleton(); ui && ui->IsMenuOpen(RE::MapMenu::MENU_NAME)) {
                            OpenLocalMap(true);
                            continue;
                        }
                    }
                    // held to show: its key (or the gamepad's) let go hides it, whatever else is held then
                    if (s.toggleHold && button->IsUp() && code != 0 && (code == s.toggleKey || code == s.toggleKeyPad)) {
                        holdShown = false;
                    }
                    // the local map held open: its key let go closes it
                    if (localHeld && button->IsUp() && code != 0 && (code == s.localMapKey || code == s.localMapKeyPad)) {
                        localHeld = false;
                        CloseLocalMenu(false);
                    }
                    if (captureSlot || !s.enabled || code == 0 || !InGameplay()) {
                        continue;
                    }
                    const auto action = ActionOf(code);
                    if (!action) {
                        continue;
                    }
                    if (button->IsDown()) {
                        switch (*action) {
                        case Action::kToggle:
                            if (s.toggleHold) {
                                holdShown = true;  // shown while held
                            } else {
                                s.visible = !s.visible;
                                Settings::Save();
                            }
                            break;
                        case Action::kBeam:
                            s.questBeam = !s.questBeam;
                            Settings::Save();
                            break;
                        case Action::kLocalMap:
                            if (s.localMap && Allowed()) {
                                OpenLocalMap();
                                localHeld = s.localMapHold;  // held to look: let go, it closes
                            }
                            break;
                        case Action::kZoomIn:
                        case Action::kZoomOut:
                            if (code < kPadBase) {  // the gamepad's zooms only while held (no step first)
                                Zoom(*action == Action::kZoomIn ? 1.0f : -1.0f);
                            }
                            break;
                        }
                    } else if (button->IsHeld() && (code >= kPadBase || button->HeldDuration() > 0.35f) && (*action == Action::kZoomIn || *action == Action::kZoomOut)) {
                        // a key held: on zooming smoothly (the gamepad's at once)
                        Zoom((*action == Action::kZoomIn ? 5.0f : -5.0f) * std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.1f));
                    }
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        // PlayerControls' input: what our binds take is not passed on to the game (Shift + the wheel does not zoom the
        // camera too, a gamepad combination does not open favourites); the events are put back in their chain after
        struct ControlsHook
        {
            static RE::BSEventNotifyControl thunk(RE::PlayerControls* a_this, RE::InputEvent* const* a_event, RE::BSTEventSource<RE::InputEvent*>* a_source)
            {
                if (!a_event || !*a_event || captureSlot || !Settings::Map().enabled) {
                    return func(a_this, a_event, a_source);
                }
                std::vector<RE::InputEvent*> all, kept;
                for (auto e = *a_event; e; e = e->next) {
                    all.push_back(e);
                    const auto button = e->AsButtonEvent();
                    const auto code = button ? Code(button) : 0;
                    if (code == 0 || !ActionOf(code)) {
                        kept.push_back(e);
                    }
                }
                if (kept.size() == all.size()) {
                    return func(a_this, a_event, a_source);
                }
                for (std::size_t i = 0; i < kept.size(); ++i) {
                    kept[i]->next = i + 1 < kept.size() ? kept[i + 1] : nullptr;
                }
                RE::InputEvent* head = kept.empty() ? nullptr : kept.front();
                const auto      result = head ? func(a_this, &head, a_source) : RE::BSEventNotifyControl::kContinue;
                for (std::size_t i = 0; i < all.size(); ++i) {
                    all[i]->next = i + 1 < all.size() ? all[i + 1] : nullptr;
                }
                return result;
            }
            static inline REL::Relocation<decltype(thunk)> func;
        };

        // a body's inventory opened: its icon goes
        // the character activating a nirnroot: picked (its script leaves the reference where it is)
        class PickSink final : public RE::BSTEventSink<RE::TESActivateEvent>
        {
        public:
            static PickSink* GetSingleton()
            {
                static PickSink sink;
                return &sink;
            }

            RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* a_event, RE::BSTEventSource<RE::TESActivateEvent>*) override
            {
                const auto player = RE::PlayerCharacter::GetSingleton();
                const auto ref = a_event ? a_event->objectActivated.get() : nullptr;
                const auto base = ref ? ref->GetBaseObject() : nullptr;
                if (base && player && a_event->actionRef.get() == player && base->Is(RE::FormType::Activator) && Nirnroot(base)) {
                    Fog::NoteSearched(ref->GetFormID());
                    sinceStatics = kStaticEvery;  // its icon off at once
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        // something taken out of a container or off a body without its menu (QuickLoot and the like move the things
        // themselves): looked into, whatever was left in it
        class TakenSink final : public RE::BSTEventSink<RE::TESContainerChangedEvent>
        {
        public:
            static TakenSink* GetSingleton()
            {
                static TakenSink sink;
                return &sink;
            }

            RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent* a_event, RE::BSTEventSource<RE::TESContainerChangedEvent>*) override
            {
                constexpr RE::FormID kPlayer = 0x14;
                if (!a_event || a_event->newContainer != kPlayer || !a_event->oldContainer || a_event->oldContainer == kPlayer || !Settings::Map().takenIsSearched) {
                    return RE::BSEventNotifyControl::kContinue;
                }
                const auto ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_event->oldContainer);
                const auto base = ref ? ref->GetBaseObject() : nullptr;
                if (const auto actor = ref ? ref->As<RE::Actor>() : nullptr) {
                    if (actor->IsDead()) {  // not a purse picked, a follower's things handed over
                        std::scoped_lock lock(bodyLock);
                        lookedInto.insert(ref->GetFormID());
                    }
                } else if (base && base->Is(RE::FormType::Container)) {
                    Fog::NoteSearched(ref->GetFormID());
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        class MenuSink final : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
        {
        public:
            static MenuSink* GetSingleton()
            {
                static MenuSink sink;
                return &sink;
            }

            RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
            {
                if (a_event && a_event->menuName == RE::MapMenu::MENU_NAME && !a_event->opening) {
                    mapSawWorld = mapTouched = mapTurned = false;  // opened again: from its first frame
                }
                if (a_event && a_event->menuName == RE::ContainerMenu::MENU_NAME) {
                    const auto ref = RE::TESObjectREFR::LookupByHandle(RE::ContainerMenu::GetTargetRefHandle());
                    if (ref && ref->Is(RE::FormType::ActorCharacter)) {
                        std::scoped_lock lock(bodyLock);
                        lookedInto.insert(ref->GetFormID());
                    } else if (ref && a_event->opening) {
                        Fog::NoteSearched(ref->GetFormID());  // a container looked into
                    }
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };
    }

    void Register()
    {
        if (const auto input = RE::BSInputDeviceManager::GetSingleton()) {
            input->AddEventSink(InputSink::GetSingleton());
        }
        if (const auto ui = RE::UI::GetSingleton()) {
            ui->AddEventSink<RE::MenuOpenCloseEvent>(MenuSink::GetSingleton());
            ui->Register(kLocalMenu, LocalMenu::Create);
            ui->Register(kHudMenu, HudLayer::Create);
        }
        if (const auto events = RE::ScriptEventSourceHolder::GetSingleton()) {
            events->AddEventSink<RE::TESActivateEvent>(PickSink::GetSingleton());
            events->AddEventSink<RE::TESContainerChangedEvent>(TakenSink::GetSingleton());
        }
    }

    void Install()
    {
        REL::Relocation<std::uintptr_t> hud{ RE::VTABLE_HUDMenu[0] };
        HudAdvanceHook::func = hud.write_vfunc(0x5, HudAdvanceHook::thunk);
        HudDisplayHook::func = hud.write_vfunc(0x6, HudDisplayHook::thunk);
        REL::Relocation<std::uintptr_t> controls{ RE::VTABLE_PlayerControls[0] };
        ControlsHook::func = controls.write_vfunc(0x1, ControlsHook::thunk);
        REL::Relocation<std::uintptr_t> map{ RE::VTABLE_MapMenu[0] };
        MapAdvanceHook::func = map.write_vfunc(0x5, MapAdvanceHook::thunk);
        REL::Relocation<std::uintptr_t> journal{ RE::VTABLE_JournalMenu[0] };
        JournalAdvanceHook::func = journal.write_vfunc(0x5, JournalAdvanceHook::thunk);
        REL::Relocation<std::uintptr_t> mapMove{ RE::VTABLE_MapMoveHandler[0] }, mapLook{ RE::VTABLE_MapLookHandler[0] }, mapZoom{ RE::VTABLE_MapZoomHandler[0] };
        MapHandlerHook<0>::func = mapMove.write_vfunc(0x1, MapHandlerHook<0>::thunk);
        MapHandlerHook<1>::func = mapLook.write_vfunc(0x1, MapHandlerHook<1>::thunk);
        MapHandlerHook<2>::func = mapZoom.write_vfunc(0x1, MapHandlerHook<2>::thunk);
        REL::Relocation<std::uintptr_t> localInput{ RE::VTABLE_LocalMapMenu__InputHandler[0] };  // its L: the game's own local map
        MapHandlerHook<3>::func = localInput.write_vfunc(0x1, MapHandlerHook<3>::thunk);
        logger::info("hooks installed");
    }

    void StartCapture(std::uint32_t* a_slot, std::uint32_t* a_modSlot, std::uint32_t* a_padSlot, std::uint32_t* a_padModSlot)
    {
        captureFirst = 0;
        captureMod = a_modSlot;
        capturePad = a_padSlot;
        capturePadMod = a_padModSlot;
        captureSlot = a_slot;
    }

    bool IsCapturing(const std::uint32_t* a_slot)
    {
        const auto slot = captureSlot.load();
        return slot && (!a_slot || slot == a_slot);
    }

    bool OnFrameworkInput(RE::InputEvent* a_event)
    {
        const auto slot = captureSlot.load();
        const auto button = a_event && a_event->eventType == RE::INPUT_EVENT_TYPE::kButton ? a_event->AsButtonEvent() : nullptr;
        if (button) {
            NoteHeld(button);  // the menu may keep the game's input from us meanwhile
        }
        if (!slot || !button) {
            return false;
        }
        const auto code = Code(button);
        if (code == kMouseBase || code == kMouseBase + 1) {
            return false;  // the clicks run the menu
        }
        if (code == 0) {
            return true;
        }
        const auto bind = [&](std::uint32_t a_key, std::uint32_t a_mod) {
            // a gamepad key into the gamepad's bind, anything else into the keyboard's: the other one stays
            const bool pad = a_key >= kPadBase && capturePad.load();
            *(pad ? capturePad.load() : slot) = a_key;
            if (const auto modSlot = pad ? capturePadMod.load() : captureMod.load()) {
                *modSlot = a_mod;
            }
            Settings::Save();
            captureFirst = 0;
            captureSlot = nullptr;
        };
        // the first key pressed waits: let go alone it is the bind; another pressed meanwhile (the wheel too) makes a
        // combination with it held (Shift, then the wheel: Shift + Wheel Up)
        const auto first = captureFirst.load();
        if (button->IsDown()) {
            if (code == kEscape) {  // Esc cancels: the bind as it was
                captureFirst = 0;
                captureSlot = nullptr;
            } else if (first == 0) {
                if (code == kWheelUp || code == kWheelDown) {
                    bind(code, 0);  // never held: alone at once
                } else {
                    captureFirst = code;
                }
            } else if (code != first) {
                bind(code, first);
            }
        } else if (button->IsUp() && code == first) {
            bind(first, 0);
        }
        return true;
    }

    void OnGameLoaded()
    {
        std::scoped_lock lock(bodyLock);
        lookedInto.clear();
        lootCache.clear();
        itemCache.clear();
    }

    bool MapModLoaded()
    {
        return MapModForms().off != nullptr;
    }

    std::optional<std::string> PerkName(std::string_view a_id)
    {
        const auto form = Forms::Find(Forms::Trim(a_id));
        const auto perk = form ? form->As<RE::BGSPerk>() : nullptr;
        if (!perk) {
            return std::nullopt;
        }
        const char* name = perk->GetName();
        return name && *name ? std::string(name) : std::format("{:08X}", perk->GetFormID());
    }

    std::optional<std::string> ItemName(std::string_view a_id)
    {
        const auto found = FindItem(Forms::Trim(a_id));
        if (!found) {
            return std::nullopt;
        }
        const char* name = found->GetName();
        return name && *name ? std::string(name) : std::format("{:08X}", found->GetFormID());
    }
}
