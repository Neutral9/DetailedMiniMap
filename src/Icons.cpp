#include "Icons.h"

#include "Categories.h"
#include "Lang.h"
#include "Textures.h"

namespace Icons
{
    namespace
    {
        struct Style
        {
            const char*  file;
            unsigned int glyph;  // its Font Awesome 6 Free Solid codepoint (tools/MakeIcons.java draws the file with it), 0 = a drawn sword, 1 another drawn shape
            int          r, g, b;
        };
        // in Kind order
        constexpr Style kStyles[] = {
            { "enemy", 0xF54C, 235, 70, 55 },
            { "guard", 0xF505, 90, 150, 235 },
            { "npc", 0xF007, 215, 215, 215 },
            { "follower", 0xF007, 90, 205, 120 },
            { "creature", 0xF1B0, 190, 165, 130 },
            { "door", 0xF52B, 240, 150, 50 },
            { "food", 0xF6D7, 230, 190, 90 },
            { "potion", 0xF0C3, 215, 95, 225 },
            { "container", 0xF187, 195, 135, 75 },
            { "weapon", 0, 200, 210, 225 },
            { "armor", 0xF3ED, 140, 180, 220 },
            { "loot", 0xF51E, 245, 210, 90 },
            { "quest", 0x21, 255, 200, 60 },
            { "body", 0xF714, 175, 170, 160 },
            { "flora", 0xF06C, 120, 200, 90 },
            { "ore", 0xF3A5, 165, 180, 205 },
            { "chest", 0xF552, 230, 175, 60 },
            { "clutter", 0xE4CF, 150, 145, 135 },
            { "nirnroot", 0xF4D8, 110, 205, 240 },
            { "crimsonnirnroot", 0xF4D8, 225, 60, 80 },
            { "destination", 0xF276, 100, 235, 215 },
            { "animalpart", 0xF5D7, 225, 200, 170 },
            { "fish", 0xF578, 90, 180, 230 },
            { "critter", 0xF188, 200, 220, 120 },
            { "book", 0xF02D, 196, 140, 92 },
            { "note", 0xF15C, 226, 212, 170 },
            { "drink", 0xF72F, 176, 78, 104 },
            { "scroll", 0xF70E, 120, 170, 235 },
            { "key", 0xF084, 240, 205, 110 },
            { "soulgem", 1, 165, 110, 235 },
            { "valuable", 0xF70B, 250, 215, 95 },
            { "material", 0xE4E6, 205, 130, 85 },
            { "ammo", 1, 190, 205, 190 },
            { "lever", 1, 235, 140, 70 },
            { "trap", 0xF071, 235, 85, 60 },
            { "puzzle", 0xF12E, 120, 210, 190 },
            { "craft", 0xF6E3, 215, 165, 110 },
            { "bed", 0xF236, 150, 170, 225 },
            { "shrine", 0xF5A6, 150, 225, 245 },
            { "gather", 0xE589, 175, 200, 95 },
            { "portal", 0xF751, 175, 120, 250 },
            { "table", 1, 200, 160, 115 },
            { "seat", 0xF6C0, 185, 175, 140 },
            { "fishing", 1, 95, 195, 215 },
            { "dig", 0xF85E, 235, 190, 120 },
        };
        static_assert(std::size(kStyles) == kCount);

        // a kind past the built-in ones: which of the player's own
        std::optional<std::size_t> Own(Kind a_kind)
        {
            const auto i = static_cast<std::size_t>(a_kind);
            return i >= kCount ? std::optional{ i - kCount } : std::nullopt;
        }

        constexpr const char* kFolder = R"(Data\Textures\DetailedMiniMap\icons)";
        constexpr const char* kDefaultStyle = "Vanilla";  // every picture there
        constexpr const char* kGone = "Default";          // the badges of older versions: no style any more, their folder may still lie there
        constexpr float       kPointerSpan = 2.1f;       // pointer.dds reaches this many badge radii from the middle (tools/MakeIcons.java)

        constexpr float       kCursorSpan = 1.6f;        // cursor.dds, cursoron.dds: ...this many of the ring's radii

        constexpr std::uint32_t Rgb(int r, int g, int b, int a)
        {
            return (static_cast<std::uint32_t>(a) << 24) | (static_cast<std::uint32_t>(b) << 16) | (static_cast<std::uint32_t>(g) << 8) | static_cast<std::uint32_t>(r);
        }

        // the style in use (the menu thread sets it, the main and render threads draw with it) and every picture
        // loaded so far, by path (a style switched back to is not loaded again); nullptr = no file there
        std::mutex                                          lock;
        std::string                                         style = kDefaultStyle;
        std::unordered_map<std::string, void*> loaded;

        void* Load(const std::string& a_path)  // under lock
        {
            const auto [it, added] = loaded.try_emplace(a_path, nullptr);
            if (added && std::filesystem::exists(a_path)) {
                it->second = Textures::Load(a_path);
                if (!it->second) {
                    logger::warn("icons: '{}' did not load", a_path);
                }
            }
            return it->second;
        }

        // a picture of the style in use; one it lacks from the default style, then from the icons folder itself (where
        // older versions kept them); nullptr: a drawn badge
        void* Texture(const char* a_file)
        {
            std::scoped_lock guard(lock);
            for (const auto& folder : { style, std::string(kDefaultStyle), std::string() }) {
                const auto path = folder.empty() ? std::format(R"({}\{}.dds)", kFolder, a_file) : std::format(R"({}\{}\{}.dds)", kFolder, folder, a_file);
                if (const auto tex = Load(path)) {
                    return tex;
                }
            }
            return nullptr;
        }

        void* Texture(Kind a_kind)
        {
            if (const auto own = Own(a_kind)) {
                const auto tex = Texture(Categories::LookOf(*own).icon);
                return tex ? tex : Texture("custom");  // its picture is not there
            }
            return Texture(kStyles[static_cast<std::size_t>(a_kind)].file);
        }

        void Sword(Canvas& a_c, float a_x, float a_y, float a_s, Canvas::Color a_col)
        {
            const auto p = [&](float u, float v) { return Canvas::V2{ a_x + u * a_s, a_y + v * a_s }; };
            a_c.Line(p(-0.08f, 0.08f), p(0.22f, -0.22f), a_col, std::max(a_s * 0.09f, 1.5f));
            a_c.Triangle(p(0.18f, -0.27f), p(0.28f, -0.28f), p(0.27f, -0.18f), a_col);
            a_c.Line(p(-0.21f, -0.02f), p(0.02f, 0.21f), a_col, std::max(a_s * 0.08f, 1.2f));
            a_c.Line(p(-0.08f, 0.08f), p(-0.20f, 0.20f), a_col, std::max(a_s * 0.07f, 1.2f));
        }

        // no texture: a drawn badge, a dot of the kind's colour in it
        void Fallback(Canvas& a_c, Kind a_kind, float a_x, float a_y, float a_size, int a_alpha)
        {
            const auto  own = Own(a_kind);
            const auto  tint = own ? Categories::LookOf(*own).rgb : 0u;
            const Style st = own ? Style{ "", 1, static_cast<int>(tint & 0xFF), static_cast<int>(tint >> 8 & 0xFF), static_cast<int>(tint >> 16 & 0xFF) } : kStyles[static_cast<std::size_t>(a_kind)];
            const auto  col = Rgb(st.r, st.g, st.b, a_alpha);
            const float r = a_size * 0.5f;
            a_c.Disc({ a_x, a_y }, r, Rgb(10, 12, 18, a_alpha * 215 / 255));
            a_c.Ring({ a_x, a_y }, r, col, std::max(a_size * 0.07f, 1.0f));
            if (!st.glyph) {
                Sword(a_c, a_x, a_y, a_size, col);
            } else {
                a_c.Disc({ a_x, a_y }, r * 0.45f, col);
            }
        }
    }

    const char* Name(Kind a_kind)
    {
        using S = Lang::S;
        static constexpr S kNames[] = { S::Enemies, S::Guards, S::Residents, S::Followers, S::Animals, S::Doors, S::Food, S::Potions, S::Chests, S::Weapons, S::Armor, S::Loot,
            S::Quests, S::Bodies, S::Plants, S::Ores, S::TreasureChests, S::Clutter, S::Nirnroot, S::CrimsonNirnroot, S::Destination, S::AnimalParts, S::Fish, S::Critters,
            S::Books, S::Notes, S::Drinks, S::Scrolls, S::KeysPicks, S::SoulGems, S::Valuables, S::Materials2, S::Ammo, S::Levers, S::Traps, S::Puzzles, S::Workbenches, S::Beds,
            S::Shrines, S::Gathering, S::Portals, S::Tables, S::Seats, S::Fishing, S::DigSites };
        static_assert(std::size(kNames) == kCount);
        if (const auto own = Own(a_kind)) {
            return Categories::Name(*own);
        }
        return Lang::T(kNames[static_cast<std::size_t>(a_kind)]);
    }

    std::span<const Kind> Of(Group a_group)
    {
        using enum Kind;
        static constexpr Kind kPeople[] = { kEnemy, kGuard, kNpc, kFollower, kCreature, kBody };
        static constexpr Kind kItems[] = { kWeapon, kAmmo, kArmor, kValuable, kSoulGem, kPotion, kScroll, kBook, kNote, kKey, kMaterial, kFood, kDrink, kLoot, kClutter };
        static constexpr Kind kPlaces[] = { kDoor, kChest, kContainer, kLever, kTrap, kPuzzle, kPortal, kCraft, kBed, kShrine, kTable, kSeat, kDig };
        static constexpr Kind kNature[] = { kFlora, kNirnroot, kCrimson, kAnimalPart, kFish, kCritter, kOre, kGather, kFishing };
        static constexpr Kind kQuests[] = { kQuest, kDestination };
        static_assert(std::size(kPeople) + std::size(kItems) + std::size(kPlaces) + std::size(kNature) + std::size(kQuests) == kCount);
        switch (a_group) {
        case Group::kPeople:
            return kPeople;
        case Group::kItems:
            return kItems;
        case Group::kPlaces:
            return kPlaces;
        case Group::kNature:
            return kNature;
        case Group::kOwn:
            {
                static const auto kinds = [] {
                    std::array<Kind, kOwnMost> all{};
                    for (std::size_t i = 0; i < all.size(); ++i) {
                        all[i] = static_cast<Kind>(kCount + i);
                    }
                    return all;
                }();
                return { kinds.data(), Categories::Count() };
            }
        default:
            return kQuests;
        }
    }

    const char* Name(Group a_group)
    {
        using S = Lang::S;
        static constexpr S kNames[] = { S::GroupPeople, S::GroupItems, S::GroupPlaces, S::GroupNature, S::GroupQuests, S::GroupOwn };
        static_assert(std::size(kNames) == kGroups);
        return Lang::T(kNames[static_cast<std::size_t>(a_group)]);
    }

    bool Item(Kind a_kind)
    {
        return std::ranges::contains(Of(Group::kItems), a_kind);
    }

    bool Nature(Kind a_kind)
    {
        return std::ranges::contains(Of(Group::kNature), a_kind);
    }

    const char* File(Kind a_kind)
    {
        if (const auto own = Own(a_kind)) {
            return Categories::Key(*own);
        }
        return kStyles[static_cast<std::size_t>(a_kind)].file;
    }

    namespace
    {
        constexpr const char* kFrames = R"(Data\Textures\DetailedMiniMap\frames)";

        std::vector<std::string> Folders(const char* a_dir)
        {
            std::vector<std::string> out;
            std::error_code          error;
            for (const auto& entry : std::filesystem::directory_iterator(a_dir, error)) {
                if (entry.is_directory(error)) {
                    out.push_back(entry.path().filename().string());
                }
            }
            std::ranges::sort(out);
            return out;
        }
    }

    std::vector<std::string> Styles()
    {
        auto out = Folders(kFolder);
        std::erase(out, kGone);
        return out;
    }

    std::vector<std::string> Frames()
    {
        return Folders(kFrames);
    }

    void* Frame(const std::string& a_style, bool a_round)
    {
        if (a_style.empty()) {
            return nullptr;
        }
        std::scoped_lock guard(lock);
        return Load(std::format(R"({}\{}\{}.dds)", kFrames, a_style, a_round ? "round" : "square"));
    }

    void UseStyle(const std::string& a_style)
    {
        std::scoped_lock guard(lock);
        style = a_style.empty() || a_style == kGone ? kDefaultStyle : a_style;
    }

    void Draw(Canvas& a_canvas, Kind a_kind, float a_x, float a_y, float a_size, float a_alpha, float a_shade)
    {
        const int alpha = static_cast<int>(255.0f * std::clamp(a_alpha, 0.0f, 1.0f));
        if (alpha <= 0) {
            return;
        }
        float tint[3] = { 1.0f, 1.0f, 1.0f };
        if (const auto own = Own(a_kind)) {
            const auto look = Categories::LookOf(*own);
            a_size *= look.size;
            for (int i = 0; i < 3; ++i) {
                tint[i] = static_cast<float>(look.rgb >> (8 * i) & 0xFF) / 255.0f;
            }
        }
        if (const auto tex = Texture(a_kind)) {
            // on whole pixels, an even size: the badge's ring comes out round, the glyph in its middle (between
            // pixels the small picture is resampled lopsided)
            const float size = std::max(std::round(a_size * 0.5f) * 2.0f, 4.0f);
            const float x0 = std::round(a_x - size * 0.5f), y0 = std::round(a_y - size * 0.5f);
            const auto  lit = [&](int a_i) { return static_cast<int>(255.0f * std::clamp(a_shade, 0.0f, 1.0f) * tint[a_i]); };
            a_canvas.Image(tex, { x0, y0 }, { x0 + size, y0 + size }, Rgb(lit(0), lit(1), lit(2), alpha));
            return;
        }
        Fallback(a_canvas, a_kind, a_x, a_y, a_size, alpha);
    }

    void DrawPlayer(Canvas& a_canvas, float a_x, float a_y, float a_size, float a_angle, float a_alpha)
    {
        const auto                A = [&](int a_a) { return static_cast<int>(static_cast<float>(a_a) * std::clamp(a_alpha, 0.0f, 1.0f)); };
        const auto                tex = Texture("player");
        const float r = a_size * 0.5f;
        // the pointer first, under the badge, turned where the character faces: the style's pointer.dds (its square
        // kPointerSpan badge radii either side of the middle, pointing up), else drawn - a dark outline, then gold
        if (const auto pointer = Texture("pointer")) {
            const float s = std::sin(a_angle), c = std::cos(a_angle), h = r * kPointerSpan;
            const auto  turn = [&](float a_u, float a_v) { return Canvas::V2{ a_x + a_u * c - a_v * s, a_y + a_u * s + a_v * c }; };
            a_canvas.ImageQuad(pointer, turn(-h, -h), turn(h, -h), turn(h, h), turn(-h, h), Rgb(255, 255, 255, A(255)));
        } else {
            const auto at = [&](float a_a, float a_d) { return Canvas::V2{ a_x + std::sin(a_angle + a_a) * a_d, a_y - std::cos(a_angle + a_a) * a_d }; };
            a_canvas.Triangle(at(0.0f, r * 1.62f), at(-0.62f, r * 0.80f), at(0.62f, r * 0.80f), Rgb(15, 12, 8, A(235)));
            a_canvas.Triangle(at(0.0f, r * 1.45f), at(-0.52f, r * 0.85f), at(0.52f, r * 0.85f), Rgb(255, 210, 90, A(255)));
        }
        if (tex) {
            const float size = std::max(std::round(r) * 2.0f, 4.0f);
            const float x0 = std::round(a_x - size * 0.5f), y0 = std::round(a_y - size * 0.5f);
            a_canvas.Image(tex, { x0, y0 }, { x0 + size, y0 + size }, Rgb(255, 255, 255, A(255)));
            return;
        }
        a_canvas.Disc({ a_x, a_y }, r, Rgb(10, 12, 18, A(230)));
        a_canvas.Ring({ a_x, a_y }, r, Rgb(255, 210, 90, A(255)), std::max(a_size * 0.08f, 1.0f));
        a_canvas.Disc({ a_x, a_y }, r * 0.35f, Rgb(255, 210, 90, A(255)));
    }

    void DrawCursor(Canvas& a_canvas, float a_x, float a_y, float a_radius, float a_on)
    {
        const float on = std::clamp(a_on, 0.0f, 1.0f);
        const float radius = a_radius * (1.0f + 0.15f * on);
        const auto  idle = Texture("cursor"), over = Texture("cursoron");
        if (!idle || !over) {
            a_canvas.Ring({ a_x, a_y }, radius, Rgb(0, 0, 0, 170), radius * 0.3f);
            a_canvas.Ring({ a_x, a_y }, radius, on > 0.5f ? Rgb(255, 210, 90, 255) : Rgb(240, 236, 224, 255), radius * 0.15f);
            return;
        }
        const float half = radius * kCursorSpan;
        // one fades into the other: the first stays whole until the second covers it
        const auto  draw = [&](void* a_tex, float a_alpha) {
            if (a_alpha > 0.0f) {
                a_canvas.Image(a_tex, { a_x - half, a_y - half }, { a_x + half, a_y + half }, Rgb(255, 255, 255, static_cast<int>(255.0f * a_alpha)));
            }
        };
        draw(idle, std::min((1.0f - on) * 2.0f, 1.0f));
        draw(over, std::min(on * 2.0f, 1.0f));
    }
}
