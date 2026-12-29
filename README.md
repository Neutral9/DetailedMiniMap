# Detailed MiniMap

An SKSE plugin for Skyrim Special Edition / Anniversary Edition: a detailed 3D minimap in the HUD, built from the game's own meshes.

- Real geometry of the loaded cells: ground, houses, stairs, rocks, furniture, water, roads (from the navmesh).
- Tilted view that turns with the camera (or stays north-up), square or round, in any corner of the screen at any offset.
- Replaces the game's local map (in the map menu) with a large version of the same map: drag with the mouse, zoom with the wheel; M goes on to the world map (indoors too), Esc closes it. The map key (M) itself always opens the world map. It opens as you left it: the same zoom and rotation (can be switched off); the legend's colours can be set.
- The game's own destination marker can be set and removed on the local map: the middle mouse button (gamepad: Y), rebindable. It is the same one marker as on the world map.
- Favourites: pick the plants, ingredients and items you are after - on the local map (point at an icon, T; gamepad: RB) or in the menu, by name - and they are ringed on both maps, or only they are shown. A plant and its ingredient are one; the list is the same for every save.
- Teleport (off by default): on the local map point at a quest's mark, your destination or a beam and press G twice (gamepad: the left stick). Not in combat or while riding; a target past a load door takes you to that door.
- The path you walked, dotted on both maps (Quests and beams; its length and colour can be set, kept in the save's `.skse` file).
- Categories of your own: any `*.json` in `SKSE/Plugins/DetailedMiniMap/Categories` (`Example.json` there explains it) adds icons with your name, picture and colour for the things you pick - by form, keyword, model, name or type.
- The minimap hides while Photo Mode is on or Cinematic Conversation Camera films other people's conversations.
- The minimap can hide in combat, and items can be shown only with a perk (Treasure Hunter unless you name another); both off by default.
- Cutaway: inside, what is above the character's head (ceilings, upper floors) is removed.
- What grows is drawn as simple shapes: every crown and bush as a faceted hull taken from its own leaves (modded trees too), tufts of grass where the ground has it, the game's distant trees past the loaded cells. Each can be switched off (Map look).
- Looting without the container menu (QuickLoot and the like) counts as searched, whatever was left (Icons, can be switched off).
- Which meshes go on the map can be tuned in `SKSE/Plugins/DetailedMiniMap/MeshFilter.json`: a `Blacklist` (the mod's own rules as `@rule`, and words in a mesh's name or model path to leave off - smoke, light shafts) and a `Whitelist` that wins over it (`fxwater = water`: rivers and waterfalls drawn as water); read again on every load.
- Drawn in the palette of the game's own local map, lit by the game's sun: warm by day, blue moonlight at night, with shadows. Frames for the minimap (Runestone, Frost, Gold Rope, Ironwork, Embers, Compass, Nordic Knot, Leather, Oakwood, Dwemer, Parchment), round and square, darkening the map's edge, picked in the menu; every folder in `Textures/DetailedMiniMap/frames` is a frame.
- Icons for enemies, guards, residents, followers, animals, doors, food, drinks, potions, chests, weapons, arrows, armour, books, notes, keys, soul gems, scrolls, valuables, materials, other loot, levers, traps and puzzles (both off by default), crafting stations, beds, shrines, gathering spots, fishing spots, portals, tables and chairs, Legacy of the Dragonborn excavation sites and caches, plants to pick, animal parts to harvest (tusks, antlers, feathers - Dynamic Things and the like), fish, insects (butterflies, dragonflies, torchbugs), ore veins not mined out, dead bodies (until you have looked into them) and quest targets (on the rim when off the map); each kind can be switched off (they are listed in five groups, each with a switch of its own), and icons can be limited to things within a set distance. Merchants' hidden chests, empty containers (an option) and mannequins are left out; icons of one kind crowded together merge into one (an option) and part again when zoomed in. They look like the game's map markers; every folder in `Textures/DetailedMiniMap/icons` is a style, so a new folder with its own pictures (named as in `Vanilla`) shows up as a new one in the menu.
- A beam from the character to the nearest quest target and to your own destination, shown and hidden by its own key. It follows the navmesh of the whole world, not only of the loaded cells: along the roads, round the mountains, out of a house by its door and out of a city by its gate.
- A key shows / hides the minimap with a fade; its opacity can be set, and that of the dark ground behind it (0: none, the game shows where the map is empty). The settings page resets to the defaults with one button.
- Settings menu in nine languages (Russian, English, French, Italian, German, Spanish, Polish, Chinese (traditional), Japanese); the texts are plain files in `SKSE/Plugins/DetailedMiniMap/Translations`.

## Requirements

- SKSE64
- Address Library for SKSE Plugins
- Optional: [SKSE Menu Framework](https://www.nexusmods.com/skyrimspecialedition/search/?gsearch=SKSE%20Menu%20Framework), for the in-game settings menu only. Without it the map works the same, set through the ini

## How it works

- **Geometry.** Three times a second the plugin reads the meshes of the cells the game has already loaded around the player. Most meshes are copied from the CPU-side copy the game keeps in RAM; landscape and anything without that copy are read back from GPU buffers asynchronously, without waiting for the GPU. Everything is transformed to world space and uploaded to the GPU once per cell.
- **Rendering.** A small custom D3D11 renderer draws a tilted orthographic view into a small texture (4x MSAA). The shader is simple: lighting, colour by kind (ground, objects, water), roads from the navmesh, a cutaway above the player.
- **Display.** The texture is drawn as one image right after the game's HUD, together with the icons, the frame and the text, by a small sprite renderer of the plugin's own. The font is one Windows has; a `.ttf` or `.otf` put into `SKSE/Plugins/DetailedMiniMap/Fonts` is used instead.

Why it barely costs FPS:

- Only a cell that changed is copied again; large cells are copied in chunks of 30k triangles per frame.
- Only what falls inside the minimap is drawn; objects smaller than a pixel are skipped. Small things (under 20 units), small plants and loose items are left off the map altogether unless `HighQuality` (`[MapLook]`, off by default) is on.
- If the player and camera are still and nothing is fading in, the frame is not redrawn: the last image is reused. Walking and turning, the last image is moved, turned and zoomed as the ground was, and redrawn some 25 times a second. The models share a few big buffers, so drawing them takes few changes of state.
- The shaders compile on a background thread while you are still in the main menu.
- When the minimap is hidden with its key, nothing is drawn (with the local map replacement on, the loaded cells are still read, cheaply, so the map menu has them).
- A cell is rebuilt only when something new appears in it; shapes that vanish for a moment (faded out, culled) do not make it rebuild, and the landscape of a cell is never dropped by a failed read.
- No disk cache, no hooks into the game's renderer: its own texture and its own sprites after the HUD.

## Settings

`SKSE/Plugins/DetailedMiniMap.ini` holds the defaults; the in-game menu (SKSE Menu Framework → Detailed MiniMap) saves into `DetailedMiniMap_User.ini`, which overrides it key by key. The menu has a page for each subject - General, Minimap, Local map, Icons, Quests and beams, Map look, Fog of war, Keys - each with its own reset; General also resets everything.

If the minimap does not show but the local map works, another mod keeps the game's HUD from drawing it. The minimap then turns to a menu of its own after a few seconds; it can be set so for good: General → Diagnostics, or `MinimapApart=1`.

For stutter or flicker reports: turn on the detailed log (menu → General → Diagnostics, or `DebugLog=1`). `DetailedMiniMap.log` then gets every 10 seconds what the map cost (CPU: the update, the drawing and each part of them; GPU: the 3D image, the icons and text), which cells were built again and which shapes came or went, plus the game version, Community Shaders / ENB, uGridsToLoad.

## Building

Requirements: Visual Studio 2022 (C++ desktop development), [xmake](https://xmake.io).

```
git clone --recursive https://github.com/Neutral9/DetailedMiniMap.git
cd DetailedMiniMap
xmake f -p windows -m releasedbg
xmake build
```

Build from PowerShell or a VS developer prompt (from Git Bash xmake may pick MinGW). `xmake install` copies the plugin, the ini, the translations and the icons into `%XSE_TES5_MODS_PATH%/DetailedMiniMap` (a Mod Organizer 2 mod folder).

Layout:

- `src/` – the plugin: `MapMesh` (geometry and renderer), `MiniMap` (HUD element, icons, input), `Menu`, `Settings`, `Lang`, `Icons`, `Categories`, `Trail`, `Routes` (ways over the navmeshes read from the plugins) and `Pathing` (its thread), and what draws it all on the screen: `Overlay` (sprites), `Fonts`, `Textures`
- `dist/` – files shipped with the plugin: the default ini, translations, icon textures
- `extern/SKSEMenuFramework.h` – the SKSE Menu Framework API header
- `tools/MakeIcons.java` – generates the icon textures
- `lib/commonlibsse-ng` – CommonLibSSE-NG (submodule)

## License

GPL-3.0, see [LICENSE](LICENSE).

Third-party code:

- [CommonLibSSE-NG / CommonLibVR](https://github.com/alandtse/CommonLibVR) – GPL-3.0, included as a submodule.
- `extern/SKSEMenuFramework.h` – the API header of SKSE Menu Framework, included unmodified for building; it belongs to its author and is covered by that project's terms.
- [Local Map Upgrade](https://github.com/alexsylex/LocalMapUpgrade) by alexsylex – MIT: where the game's functions for the destination marker are.
