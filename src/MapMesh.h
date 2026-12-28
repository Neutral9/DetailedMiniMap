#pragma once

// The 3D map: the game's own render geometry - every mesh of the loaded cells (statics, architecture, rocks,
// pebbles, stairs, furniture, clutter) and the landscape - drawn by a small D3D11 renderer of our own into a texture
// (depth tested, 4x MSAA, shaded), which the HUD shows as the minimap. Gathered without hitches: the loaded references
// are looked at a frame's share at a time (and at once when the game says one's 3D came or went), each mesh is decoded
// once on a thread of its own into a model shared by every reference placing it, and the models go up to the GPU a
// frame's budget at a time; the pictures draw them instanced.
// Inside, what stands higher than the character's head is cut away (ceilings, upper floors); everywhere, whatever
// covers the character on the picture (roofs, crowns, bridges); lower floors fade into the dark. A cell new to the
// map fades in. Water (the water shader's meshes and the cells' water planes) is drawn as water; roads come from
// the navmesh's preferred triangles, drawn into a mask per picture.
namespace MapMesh
{
    // main thread: geometry harvest - only within a_radius of the character (what the map shows); 0: nothing
    // shown, nothing done (what is loaded stays); < 0: the map off, the geometry unloaded
    void Update(RE::PlayerCharacter* a_player, float a_delta, float a_radius);

    // once the game's data is loaded: the shaders start compiling on a thread of their own
    void Prepare();

    // one picture of the map, a tilted orthographic view (built on the main thread, drawn on the render thread)
    struct View
    {
        int          width = 0, height = 0;
        int          slot = 0;         // which picture: 0 the minimap, 1 the local map (each its own texture)
        float        rows[4][4]{};  // world point -> clip space
        RE::NiPoint3 player;
        float        cut = 250.0f;     // geometry this far above the character's feet is cut away
        bool         cutObjects = false;  // the cut takes the objects only (outside: the landscape stays)
        float        range = 5000.0f;  // meshes further than this from the character are not drawn
        RE::FormID   space = 0;
        // the look (Settings::Map().look): the opacity (the last of the four); grid size, contour step (0 = off), line
        // strength, the shadows' (0: none); depth shade, interior
        float        ground[4]{}, geometry[4]{}, lines[4]{}, shade[4]{};
        float        occluder[4]{}, occluder2[4]{};  // the occlusion cut: the character on this picture (px centre, px radii; depth, feet z)
        float        fadeTime = 0.8f;  // seconds a mesh new to the map takes to fade in
        float        roads[4]{};       // rgb, a: 0 no roads, 1 + world units they are widened by
        float        water[4]{};       // rgb, a = 1: water drawn
        float        under[4]{};       // x the water's level, y 0..1 the character under water: the water fades away, what lies below its level is tinted; z 1: wood, stone, roofs told apart by their tone
        bool         distant = true;   // the game's distant land, water and objects (its LOD) drawn past the loaded cells
        float        leaves[4]{};      // the simple crowns, bushes and tufts: rgb, a opacity
        bool         trees = true, farTrees = true, plants = true, grass = true;  // ...which of them are drawn
        float        fog[4]{};         // the fog of war: rgb, a how thick (0: none on this picture)
        bool         sun = true;       // there is a sun to throw shadows (not inside, not underground)
        float        sunDir[3]{ -0.4511f, 0.5514f, 0.7018f };  // towards it (inside: where the light comes from all the same)
        float        night = 0.0f;     // the light's colour: 0 the sun's, warm .. 1 the moon's, blue (where there is a sky)
        bool         smooth = true;    // the picture multisampled, the shadows' edges softened
        float        fogNoise = 1.0f;  // its edge broken up this much (0: smooth)
        bool         round = false;    // only the circle in it is shown
        float        margin = 0.0f;    // drawn this much of its size wider on every side: turned or moved a little, the picture still covers the view
    };
    // while the game draws its menus: the picture (an ID3D11ShaderResourceView), nullptr if not ready; a_uv: where on it
    // the view lies (Canvas::RoundImage) - a picture of a moment ago stands in for a new one, turned, zoomed and moved
    void* Render(const View& a_shown, float (&a_uv)[6]);

    RE::FormID CurrentSpace();  // main thread

    // main thread, a game loaded: Data/SKSE/Plugins/DetailedMiniMap/MeshFilter.json read again (changed: the map rebuilt)
    void ReloadFilter();

    // main thread, the detailed log: what the minimap's whole update took this frame (ms)
    // a_local: the local map's update (the game paused: the panel only, not the 10 second report)
    void NoteFrame(float a_ms, bool a_local = false);
    // any thread, the detailed log: what drawing the map took the CPU (the picture, icons, text; ms)
    void NoteDraw(float a_ms, bool a_local = false);

    // ...what the update and the drawing are made of
    enum class Task
    {
        kIcons,    // the things with an icon, looked for
        kQuests,   // where the quests lead
        kPaths,    // the navmeshes for the ways there
        kRoads,
        kFog,
        kLayOut,   // the icons placed on the map
        kSprites,  // icons, frame and text put together
        kSend,     // ...and sent to the GPU
        kStream,   // new models on their way to the GPU
        // the gathering's own
        kSettle,   // decoded models taken over, replaced things let go
        kCells,    // which cells are loaded
        kWater,
        kDistant,  // the game's distant land and water
        kRefs,     // the references' meshes
        kLog,      // the detailed log's own numbers: in neither the update nor the drawing
        kTasks
    };
    void NoteTask(Task a_task, float a_ms, bool a_local = false);  // any thread
    void NoteGpu(std::int64_t a_us, bool a_local);                 // the GPU over the icons, the frame, the text
    bool Timing();                                                 // the detailed log is on

    struct TaskTimer
    {
        Task                                  task;
        bool                                  local = false;
        std::chrono::steady_clock::time_point from = std::chrono::steady_clock::now();
        ~TaskTimer()
        {
            if (Timing()) {
                NoteTask(task, std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - from).count(), local);
            }
        }
    };

    // what the map costs, for the on-screen panel (the detailed log on): taken once a second
    struct Stats
    {
        bool        valid = false;
        std::uint32_t serial = 0;  // another second's
        float       taskMs[static_cast<std::size_t>(Task::kTasks)]{}, taskMax[static_cast<std::size_t>(Task::kTasks)]{};
        float       gpuSpriteMs = 0.0f, gpuSpriteMax = 0.0f;  // the GPU over the icons, the frame, the text
        float       fps = 0.0f, frameMs = 0.0f;
        float       updateMs = 0.0f, updateMax = 0.0f;  // the minimap's whole update a frame (main thread)
        float       workMs = 0.0f, workMax = 0.0f;      // ...the gathering in it
        float       drawMs = 0.0f, drawMax = 0.0f;      // the map drawn on the screen a frame (CPU: the picture, icons, text)
        float       renderMs = 0.0f, renderMax = 0.0f;  // ...the pictures in it a frame, the longest one
        bool        gpuTimed = false;                   // the GPU's own clock could be read
        float       gpuMs = 0.0f, gpuMax = 0.0f;        // the GPU drawing the pictures: a frame, the longest one
        float       gpuEach = 0.0f;                     // ...one picture on average
        int         redraws = 0, reused = 0;            // pictures drawn, shown again as they were (a second)
        int         refsTaken = 0, modelsMade = 0, uploads = 0, passes = 0;  // a second
        std::size_t refs = 0, placed = 0, placedTriangles = 0;
        std::size_t models = 0, shared = 0, onGpu = 0, decoding = 0, failed = 0;
        std::size_t decodeQueue = 0, gpuReads = 0, events = 0;
        float       gpuMB = 0.0f, picturesMB = 0.0f, cpuMB = 0.0f;
        std::size_t drawnInstances = 0, drawnTriangles = 0, drawCalls = 0;  // the last picture
    };
    Stats Live();  // any thread
}
