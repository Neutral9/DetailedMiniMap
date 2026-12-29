#pragma once

#include <functional>

// DetailedMiniMap.ini (shipped defaults) + DetailedMiniMap_User.ini (what the menu saves), key by key
namespace Settings
{
    struct MapSettings
    {
        bool          enabled = true;
        int           showWhere = 0;         // the minimap shown 0 everywhere, 1 only inside (caves, houses), 2 only outside
        // the keys: a key code (keyboard scan code; 256 + mouse button, 264 / 265 the wheel up / down; 266 + gamepad button,
        // as SKSE counts them) and a key that must be held with it (0 = none)
        std::uint32_t toggleKey = 49;        // DirectInput scan code (49 = N): the minimap shown / hidden, fading (0 = none)
        std::uint32_t toggleMod = 0;
        std::uint32_t toggleKeyPad = 279;   // ...and on the gamepad (both work; 0 = none): Y with D-pad down held (a button the game has no use for)
        std::uint32_t toggleModPad = 267;
        bool          toggleHold = false;    // the minimap shown only while its key is held (else the key switches it)
        bool          visible = true;        // shown (the key switches it; remembered)
        int           language = -1;       // the menu's language (Lang order: ru en fr it de es pl zh ja); -1 = the game's
        float         minimapSize = 300.0f;  // pixels at 1080p
        float         minimapRange = 3000.0f;  // world units from the centre to the edge (outside)
        float         minimapRangeInside = 1200.0f;  // ...in caves and houses
        float         minimapTilt = 55.0f;   // degrees above the floor the minimap is seen from (90 = straight down)
        bool          northUp = false;       // the minimap keeps north up instead of turning with the camera
        bool          compass = true;        // N, E, S, W on the rim (the minimap, the local map): where north is as the map turns
        float         compassSize = 1.1f;    // its letters this big (0.5 .. 2.5)
        bool          legendOpen = true;     // the local map's legend unfolded (its button folds it)
        int           legendGroup = 0;       // ...which of its groups is unfolded (Icons::Group), -1 none
        // the minimap's range following the pace: closer slow (a low speed), farther sprinting or riding (GTA, RDR)
        bool          dynamicZoom = true;
        float         dynamicZoomStrength = 1.5f;  // 0.25 .. 2
        // the characters only while a detect spell is on (Detect Life, Detect Dead, Aura Whisper): 0 always shown,
        // 1 the enemies only then, 2 every character but the followers only then
        int           detectOnly = 0;
        bool          detectFighting = true;  // ...the enemies fighting you or a follower shown anyway
        bool          minimapRound = true;   // a round minimap instead of the square
        float         minimapCorner = 40.0f; // the square minimap: its corners rounded this far (px at 1080p; 0 = sharp)
        bool          minimapFrame = true;   // its frame drawn
        bool          pointerCamera = true; // the character's pointer shows where the camera looks (else where the body faces)
        // the place's name by the minimap (the cell's, the location's or the world's): under it or over it, its size, colour
        bool          zoneName = true;
        bool          zoneAbove = false;
        float         zoneSize = 27.0f;      // px at 1080p
        float         zoneColor[3] = { 0.93f, 0.91f, 0.86f };
        bool          showCleared = true;    // "Cleared" under the place's name (the minimap's, the local map's) where the game marks it cleared
        bool          hideInCombat = false;  // the minimap away while the character fights
        bool          minimapApart = false;  // drawn by a menu of its own, not with the HUD (it turns to that by itself when the HUD does not draw it)
        int           anchor = 1;            // the screen corner the minimap sits in: 0 top left, 1 top right, 2 bottom left, 3 bottom right, 4 the middle
        float         offsetX = 18.0f;       // ...this far from that corner (from the middle: off it, either way) (px at 1080p)
        float         offsetY = 18.0f;
        // icons
        float         iconSize = 1.25f;       // scale of every icon
        float         iconFadeIn = 0.35f;    // seconds an icon takes to show up
        float         iconFadeOut = 0.35f;   // ...and to go once its thing is gone (picked up, dead, out of range)
        float         iconRange = 20000.0f;      // icons only for things this close to the character (world units; 0 = as far as the map shows; quests always)
        float         lootHeight = 0.0f;     // inside: things to take (not characters, doors, quests) only this far over or under the feet (world units; 0 = all) - another storey's loot left off
        float         minimapOpacity = 1.0f; // the whole minimap (picture, frame, icons) this opaque
        float         backdrop = 0.784f;     // ...the dark ground behind its picture (0: none, the game seen where the map is empty)
        bool          hideEmpty = true;      // containers with nothing to take left off
        bool          takenIsSearched = true;  // something taken out without the container's menu (QuickLoot): looked into too
        bool          hideSearched = true;   // ...and those looked into (for ten days: the game refills them then)
        bool          groupIcons = true;     // icons of one kind overlapping on the map merged into one
        // per icon kind (Icons::Kind order); the menu and the legend toggle them. The traps and the puzzles are not given away
        // unasked. Past the built-in kinds the player's own (Categories.h)
        std::array<bool, 65> show = [] {
            std::array<bool, 65> on;
            on.fill(true);
            on[34] = on[35] = false;
            return on;
        }();
        bool          cut = true;            // cut away what is over the character (roofs, ceilings)
        float         cutHeight = 80.0f;     // inside: geometry this far over the feet is cut away (roofs, ceilings)
        bool          cutUnderground = true;  // outside in a world with no sky (Blackreach, Alftand): the objects over the character cut away (not the landscape)
        bool          cutOutside = false;     // ...in every world outside
        float         cutHeightOutside = 1000.0f;  // outside: objects this far over the feet are cut away
        // quests
        bool          questBeam = true;      // beams from the character to the quest targets
        bool          beamNearest = false;    // one beam only, to the nearest target of any quest (by the whole way, through doors); else one to each quest set active in the journal
        bool          destinationBeam = true;  // a beam to the destination set on the world map (Set Destination) too
        std::uint32_t beamKey = 48;          // its key (48 = B; 0 = none): the beam shown / hidden
        std::uint32_t beamMod = 0;
        std::uint32_t beamKeyPad = 278;   // ...and on the gamepad (both work; 0 = none): X with D-pad down held
        std::uint32_t beamModPad = 267;
        // the game's local map (in the map menu) replaced by this one: dragged with the mouse, zoomed with the wheel
        bool          localMap = true;
        std::uint32_t localMapKey = 38;      // the key that opens the local map straight from the game (38 = L; 0 = none)
        std::uint32_t localMapMod = 0;
        std::uint32_t localMapKeyPad = 276;   // ...and on the gamepad (both work; 0 = none): A with D-pad down held
        std::uint32_t localMapModPad = 267;
        bool          localMapHold = false;  // the local map open only while its key is held (else the key opens and closes it)
        // the local map turned and tilted: the right mouse button held (the gamepad: its right stick)
        bool          rotateInvertX = false;  // the turn the other way round (left / right)
        bool          rotateInvertY = false;  // the tilt the other way round (up / down)
        float         rotateSpeed = 1.0f;     // how fast it turns (0.2 .. 3)
        // how it was looked at last, kept for the next time (the setting): how far out (world units, 0: not yet), how turned
        // and tilted (radians; a tilt of 0: as the minimap's)
        bool          rememberView = true;
        float         localRange = 0.0f;
        float         localRangeInside = 0.0f;
        float         localYaw = 0.0f;
        float         localTilt = 0.0f;
        std::uint32_t markKey = 258;         // on the local map: the destination put under the cursor, or taken off (258 = the middle mouse button)
        std::uint32_t markMod = 0;
        std::uint32_t markKeyPad = 279;      // ...and on the gamepad: Y
        std::uint32_t markModPad = 0;
        // the favourites (Favourites.h): 0 as everything else, 1 ringed, 2 only they are shown - of nature, of the items
        int           favMode = 1;
        bool          favNature = true;
        bool          favItems = true;
        std::string   favourites;            // "Plugin.esp|0x800; ..." (read with Favourites())
        std::uint32_t favKey = 20;           // on the local map: the thing under the cursor in or out of them (20 = T)
        std::uint32_t favMod = 0;
        std::uint32_t favKeyPad = 275;       // ...and on the gamepad: RB
        std::uint32_t favModPad = 0;
        // going at once to a quest's mark or the destination, on the local map (its key twice)
        bool          teleport = false;
        std::uint32_t teleKey = 34;          // 34 = G
        std::uint32_t teleMod = 0;
        std::uint32_t teleKeyPad = 272;      // ...and on the gamepad: the left stick pressed
        std::uint32_t teleModPad = 0;
        // the way walked drawn on both maps
        bool          trail = true;
        float         trailLength = 35000.0f;  // the last so many world units of it (70 a metre)
        // the minimap and the local map only while the character carries an item (read with NeedItemId: the menu edits it)
        bool          needItem = false;
        std::string   needItemId;            // its EditorID, or "Plugin.esp|0x800" (its form id in that plugin)
        bool          needMapMod = false;    // ...and one of Helps To Have A Map's maps for where the character is (that mod loaded)
        // the items' icons only with a perk (read with NeedPerkId)
        bool          needPerk = false;
        std::string   needPerkId = "Skyrim.esm|0x105F26";  // Treasure Hunter (Lockpicking)
        // the minimap's range (outside or inside, where the character is) zoomed in and out: Shift + the wheel
        std::uint32_t zoomInKey = 264;
        std::uint32_t zoomInMod = 42;
        std::uint32_t zoomInKeyPad = 281;   // ...and on the gamepad (both work; 0 = none): RT with D-pad down held
        std::uint32_t zoomInModPad = 267;
        std::uint32_t zoomOutKey = 265;
        std::uint32_t zoomOutMod = 42;
        std::uint32_t zoomOutKeyPad = 280;   // ...and on the gamepad (both work; 0 = none): LT with D-pad down held
        std::uint32_t zoomOutModPad = 267;
        // the fog of war: the map hidden where the character has not been (what was seen kept in each save's .skse)
        bool          fog = false;
        bool          fogMinimap = true;      // on the minimap
        bool          fogLocal = true;        // ...on the local map
        float         fogRadius = 2500.0f;    // how far round the character is seen (world units): outside
        float         fogRadiusInside = 1000.0f;  // ...inside
        bool          fogHideIcons = true;    // the icons under the fog hidden too (not the quests')
        bool          debugLog = false;      // a detailed log (timings, rebuilds, the reasons) in DetailedMiniMap.log
        bool          debugColours = false;  // the map coloured by what each surface is (objects, landscape, water, distant LOD): diagnostics
        bool          padBinds = false;      // the gamepad's default binds given once (an older ini had none)
        bool          padBinds2 = false;     // ...moved off the buttons the game uses once (an ini still on the old D-pad and triggers alone)
        // the look (the menu's second page; {} = the defaults)
        struct Look
        {
            bool  grid = false;                               // lines on the ground every gridSize units
            float gridSize = 128.0f;
            bool  contours = false;                           // height lines every contourStep units
            float contourStep = 64.0f;
            float lineStrength = 1.0f;                        // how bright both kinds of lines are
            float groundOpacity = 1.0f;    // the landscape (inside: flat floors)
            float geometryOpacity = 1.0f;  // everything else: buildings, rocks, furniture...
            float depthShade = 0.5f;                          // how dark the lowest levels get (0 = not at all)
            float fadeTime = 0.8f;                            // seconds a newly scanned part takes to fade in
            // roads: the navmesh's preferred triangles (orange in the Creation Kit), drawn over the ground
            bool  roads = true;
            float roadWidth = 1.0f;                           // 1 .. 3: 1 = as the navmesh has it, every step past 1 widens by 150 units a side
            bool  water = true;                               // lakes, rivers, the sea
            bool  seeUnderwater = true;                       // the character under water: the water seen through (the bottom, wrecks, chests)
            bool  distant = true;                             // the game's distant land, water and objects (its LOD) past the loaded cells
            bool  highQuality = false;  // nothing left out for being small: plates, cups, tools, loose items, small plants
            bool  liveSun = false;  // the shadows follow the sun every frame, not in steps of 2.5 degrees
            float shadows = 1.0f;   // shadows, dark corners and bright edges: how strong (0: none)
            bool  smooth = true;         // the picture's edges smoothed (4x MSAA), the shadows' too
            bool  materials = true; // wood, stone, roofs, metal told apart by their tone
            // what grows, as simple shapes: the trees' crowns, those of the distant trees, bushes and plants, grass
            bool  trees = true, farTrees = true, plants = true, grass = true;
            float leafOpacity = 1.0f;
            // the icons: a folder of Data/Textures/DetailedMiniMap/icons (every folder there is a style to pick)
            std::string iconStyle = "Vanilla";
            // the minimap's frame: a folder of Data/Textures/DetailedMiniMap/frames, or empty: the drawn one
            std::string frameStyle;
            float       frameOpacity = 1.0f;  // the minimap's frame this opaque (the picture or the drawn one)
            float       iconOpacity = 1.0f;   // the icons (not the character's) this opaque
            float       frameColor[3] = { 0.238512f, 0.2025f, 0.2025f };  // the frame tinted (white: as it is)
            float       beamColor[3] = { 1.0f, 0.769f, 0.314f };  // the quest beams: their glow (the core lighter)
            float       beamWidth = 1.0f;                        // 0.5 .. 3
            float       beamOpacity = 1.0f;
            bool        beamColours = true;                      // several beams (one a quest): each its own colour, the first as set
            float       destinationColor[3] = { 0.40f, 0.95f, 0.85f };  // the beam to the destination set on the world map
            float       trailColor[3] = { 0.95f, 0.86f, 0.62f };        // the way walked
            float       favColor[3] = { 1.0f, 0.82f, 0.35f };           // the ring round a favourite
            // the local map's legend: its panel, its buttons, its words, its switches
            float       legendColor[3] = { 0.0784f, 0.0745f, 0.0627f };
            float       legendOpacity = 1.0f;
            float       legendButton[3] = { 1.0f, 1.0f, 1.0f };
            float       legendText[3] = { 0.9255f, 0.9098f, 0.8627f };
            float       legendSwitch[3] = { 0.7451f, 0.6275f, 0.3725f };
            // the fog of war's look
            float       fogColor[3] = { 0.075f, 0.08f, 0.095f };
            float       fogOpacity = 1.0f;  // how thick: 1 hides all, less lets the map show through
            float       fogFade = 0.6f;     // seconds a place takes to clear once seen
            float       fogNoise = 1.0f;    // its edge broken up this much (0: a smooth round edge)
        } look;
    };

    MapSettings& Map();

    void Load();
    void Save();
    // settings back to the defaults (DetailedMiniMap.ini, else the built-in ones): a_copy puts those meant from the second
    // over the first
    void Reset(const std::function<void(MapSettings&, const MapSettings&)>& a_copy);

    // the item the map needs: copies, as the menu edits it while the game reads it
    std::string NeedItemId();
    void        SetNeedItemId(std::string a_id);
    std::string NeedPerkId();  // ...and the perk the items' icons need
    void        SetNeedPerkId(std::string a_id);
    std::string Favourites();  // ...and the favourites
    void        SetFavourites(std::string a_ids);

    // presets: Data/SKSE/Plugins/DetailedMiniMap/Presets/<name>.ini - every setting but the keys, the language and the
    // item the map needs (a preset loaded: the defaults, then what it sets)
    inline constexpr std::string_view kDefaultPreset = "Default";  // the built-in preset: the defaults (first in the list, never a file)
    bool                     IsDefaultPreset(std::string_view a_name);
    std::vector<std::string> Presets();
    bool                     SavePreset(const std::string& a_name);
    bool                     LoadPreset(const std::string& a_name);
    bool                     DeletePreset(const std::string& a_name);

    std::string KeyName(std::uint32_t a_key);                       // for the menu
    std::string BindName(std::uint32_t a_key, std::uint32_t a_mod);  // "Left Shift + Wheel Up"
}
