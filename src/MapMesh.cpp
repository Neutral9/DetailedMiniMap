#include "MapMesh.h"

#include "Arena.h"
#include "Fog.h"
#include "Foliage.h"
#include "GpuTimer.h"
#include "Reproject.h"
#include "Settings.h"

#include <d3d11.h>
#include <d3dcompiler.h>
#include <fstream>
#include <nlohmann/json.hpp>
#include <condition_variable>
#include <numeric>
#include <queue>
#include <span>
#include <thread>
#include <unordered_set>

namespace MapMesh
{
    namespace
    {
        // a node's children: the slots in use only (up to its free index). Past it the array holds whatever was there
        // before - a destructible's blast node, its pieces swapped, keeps stale pointers there (a crash, read as one)
        template <class N>
        auto Kids(N* a_node)
        {
            auto&             c = a_node->GetChildren();
            const std::size_t n = std::min<std::size_t>(c.free_idx(), c.capacity());
            return std::span(c.begin(), n);
        }

        // which child a switch shows. By its place in memory: built for SE, AE and VR at once, the library's NiNode leaves its
        // children out, and NiSwitchNode's own fields after it are then read from the wrong place (half a pointer: every
        // switched mesh - a nest, a stump, a plant to pick - was left off the map)
        std::int32_t SwitchIndex(const RE::NiSwitchNode* a_switch)
        {
            return *reinterpret_cast<const std::int32_t*>(reinterpret_cast<const std::byte*>(a_switch) + (REL::Module::IsVR() ? 0x154 : 0x12C));
        }

        constexpr float       kRoadsEvery = 1.0f / 3.0f;     // seconds: the loaded cells' road triangles are looked at this often
        constexpr double      kWorkMs = 0.4;                 // main thread: what gathering the map may take in a frame (ms)
        constexpr double      kRefsMs = 0.12;                // ...of it always left for the references, however long the rest took
        constexpr float       kLeaveAfter = 5.0f;            // seconds a cell the game let go stays on the map (one gone back to is not taken anew)...
        constexpr float       kLeaveAtMost = 20.0f;          // ...and this long while its distant land is not in yet
        constexpr std::size_t kModelBytes = 512u << 20;      // GPU memory the models no longer placed may keep (the longest unused go first)
        constexpr float       kCellSize = 4096.0f;           // an exterior cell
        constexpr float       kLeafRadius = 25.0f;           // plants smaller than this are left off
        constexpr float       kCrownRadius = 260.0f;         // leaves reaching this far are a tree's, less a bush's
        constexpr float       kTinyRadius = 20.0f;           // meshes smaller than this (bound radius) are left off the map

        bool allShown = false;  // main thread: small things, small plants and loose items too (Look::highQuality, as the map was last read)

        // what a mesh is drawn as (the shader's b1)
        enum Kind : int
        {
            kObjects = 0,  // buildings, rocks, furniture...
            kLand = 1,     // the landscape
            kWater = 2,    // lakes, rivers, the sea
            kTrees = 3,    // crowns, simplified (Foliage)
            kPlants = 4,   // bushes, ferns, flowers, the same way
            kGrass = 5,    // tufts on the ground
            kKinds
        };

        // decoded triangles: x, y, z a vertex, 3 indices a triangle, the box they fill
        // a distant block of objects: the triangles of what stands in one cell (its indices lie together)
        struct CellRange
        {
            std::int32_t  x = 0, y = 0;
            std::uint32_t start = 0, count = 0;
        };

        struct Geometry
        {
            std::vector<float>         verts;
            std::vector<std::uint32_t> indices;
            float                      minX = FLT_MAX, minY = FLT_MAX, maxX = -FLT_MAX, maxY = -FLT_MAX, minZ = FLT_MAX, maxZ = -FLT_MAX;
            std::size_t                triangles = 0;
            bool                       swapped = false;  // read in the other format than its flag says
            std::uint32_t              split = 0;        // grass: its first indices are for a near view, the rest for a far one
            std::vector<CellRange>     ranges;           // a distant block of objects, cell by cell
            std::vector<std::uint32_t> empty;            // landscape: the cells (CellKey) that have none (Prune)
            std::unordered_map<std::uint32_t, float> low;  // ...and how low it lies in the others
        };

        // ---- what the map holds. A model is one mesh's geometry in its own space, shared by every reference showing it
        // (a wall piece placed 300 times is decoded and sent to the GPU once, and found again when the cell comes back);
        // a mesh with no copy of its data in memory (the landscape, some others) is read back from the GPU into a model
        // of its own, in world space. An instance is a model placed: by its shape's world transform, or as it is
        enum ModelState : int
        {
            kDecoding = 0,  // on the worker thread, or waiting for its GPU read
            kReady = 1,     // decoded: goes up to the GPU (render thread, a frame's budget at a time)
            kFailed = 2     // its data made no sense: never drawn
        };

        struct Model
        {
            std::uint64_t key = 0;
            int           kind = kObjects;
            int           state = kDecoding;
            std::uint32_t split = 0;      // grass (Geometry::split)
            std::int8_t   material = -1;  // MaterialOf its texture (-1: not looked at yet)
            std::uint32_t bone = 0;       // a skinned mesh: the bone it is placed by (SkinPlace)
            Geometry      geo;            // until it is on the GPU
            std::size_t   triangles = 0;
            std::size_t   bytes = 0;      // on the GPU
            Arena::Place  up;             // where on the GPU (nowhere: not up yet)
            std::vector<std::uint32_t> placed;  // the slots of its instances (the pictures draw a model's together)
            std::uint64_t lastUsed = 0;   // the sweep pass it was last placed or let go in
            std::uint32_t chosen = 0, start = 0;  // the picture being put together: how many of it, from where
            std::vector<CellRange> ranges;  // Geometry::ranges
            float         extent[6]{};    // its geometry as decoded (min x y z, max x y z): its true bound (SetBall); in which format
            bool          swapped = false;
            std::string   from;           // ...from which mesh
        };

        struct Instance
        {
            Model*        model = nullptr;
            float         row[3][4]{};    // its space -> world
            float         box[6]{};       // world space, from its shape's bound: min x y z, max x y z
            RE::FormID    owner = 0;      // the reference, or the cell (the landscape, water)
            RE::FormID    space = 0;
            std::size_t   triangles = 0;  // the shape's count (the model's may not be known yet)
            float         shownAt = 0.0f; // Now() it first went on a picture (0: not yet): it fades in from there
            std::uint32_t serial = 0;     // which use of its slot this is (a handle names slot and serial)
            std::uint8_t  tint = 0;       // a crown's or a bush's: 1 snowy, 2 autumn, 3 dead; a thing's: its material (MaterialOf)
            bool          baked = false;  // its model read back from the GPU in world space (moved: taken again)
        };

        // a game buffer held while we use it: the shape alone does not keep it (a block of landscape let go frees its
        // buffers while we may still copy them a few frames later)
        struct BufferRef
        {
            ID3D11Buffer* p = nullptr;

            BufferRef() = default;
            explicit BufferRef(ID3D11Buffer* a_p) :
                p(a_p)
            {
                if (p) {
                    p->AddRef();
                }
            }
            BufferRef(BufferRef&& a_o) noexcept :
                p(std::exchange(a_o.p, nullptr)) {}
            BufferRef& operator=(BufferRef&& a_o) noexcept
            {
                if (this != &a_o) {
                    reset();
                    p = std::exchange(a_o.p, nullptr);
                }
                return *this;
            }
            BufferRef(const BufferRef&) = delete;
            BufferRef& operator=(const BufferRef&) = delete;
            ~BufferRef() { reset(); }
            void reset()
            {
                if (p) {
                    std::exchange(p, nullptr)->Release();
                }
            }
        };

        // a mesh to read from the GPU into its model (render thread); the shape and its buffers are kept alive meanwhile
        struct GpuJob
        {
            std::uint64_t                 key = 0;  // the model
            RE::NiPointer<RE::BSTriShape> keep;
            RE::NiTransform               world;
            RE::NiBound                   bound;
            std::uint32_t                 stride = 0, vertexCount = 0, triangleCount = 0;
            bool                          full = false;
            int                           kind = kObjects;
            float                         distance = 0.0f;
            BufferRef                     vb;
            BufferRef                     ib;
            std::vector<std::uint16_t>    rawIndices;  // the shape's own copy when there (taken now: it may go)
            std::shared_ptr<const Foliage::Ground> ground;  // a landscape block: where grass grows on it...
            std::uint64_t                 grass = 0;        // ...and the model its tufts go into (0: none)
            bool distantPart = false;
        };

        std::mutex                                                 meshLock;  // models' state, instances, GPU jobs (the render thread reads back, uploads, draws)
        std::unordered_map<std::uint64_t, std::unique_ptr<Model>> models;     // added and removed on the main thread only
        std::vector<Instance>                                      instances(1);  // by slot (0: none), a free one without a model; added and removed on the main thread only
        std::vector<std::uint32_t>                                 freeSlots;
        // what a picture asks of every instance first, packed together (thousands of them looked at a picture): its bound,
        // by the instance's slot
        struct Ball
        {
            float         x = 0.0f, y = 0.0f, z = 0.0f, r = -1.0f;  // r < 0: a free slot
            RE::FormID    space = 0;
            std::uint32_t kind = 0;         // Kind
            bool          distant = false;  // the game's distant land or water
        };
        std::vector<Ball>                                          balls(1);
        std::deque<std::uint64_t>                                  toUpload;  // models decoded, waiting to go up to the GPU (under meshLock)
        std::uint32_t                                              instanceSerial = 0;

        // an instance by its handle (slot and serial): nullptr once it is gone (its slot may hold another by then)
        Instance* InstanceAt(std::uint64_t a_handle)
        {
            const auto slot = static_cast<std::uint32_t>(a_handle & 0xFFFFFFFF);
            const auto serial = static_cast<std::uint32_t>(a_handle >> 32);
            return slot < instances.size() && instances[slot].model && instances[slot].serial == serial ? &instances[slot] : nullptr;
        }
        std::atomic<std::uint64_t>                                 geometryVersion = 1;  // what the map holds changed: the pictures are drawn again
        std::deque<GpuJob>                                         jobs;
        // GPU reads started (buffers copied), read a frame or two later
        struct InFlight
        {
            GpuJob        job;
            ID3D11Buffer* vbCopy = nullptr;
            ID3D11Buffer* ibCopy = nullptr;
        };
        std::deque<InFlight>                                       inFlight;
        std::vector<RE::NiPointer<RE::BSTriShape>>                 graveyard;  // shapes done with, released on the main thread
        Arena                                                      arena;  // the models on the GPU (under meshLock)
        std::uint64_t                                              pass = 1;   // the sweep's passes over the loaded references
        std::uint64_t                                              gpuSerial = 0;
        float                                                      sinceRoads = kRoadsEvery;
        // the time one part of the work took, added up (the render thread's too)
        struct Part
        {
            std::atomic<std::int64_t> us = 0, maxUs = 0;

            void Add(std::int64_t a_us)
            {
                us += a_us;
                for (auto was = maxUs.load(); a_us > was && !maxUs.compare_exchange_weak(was, a_us);) {}
            }
        };
        constexpr std::size_t kParts = static_cast<std::size_t>(Task::kTasks);
        // the detailed log's numbers (main thread; the render thread's are atomics)
        struct Perf
        {
            float                     since = 0.0f;  // seconds since the last report
            int                       frames = 0;
            double                    mainMs = 0.0, mainMax = 0.0;  // the minimap's whole update a frame, the gathering in it
            double                    workMs = 0.0, workMax = 0.0;
            int                       refs = 0, models = 0, passes = 0;  // references taken again, models made, sweeps done
            int                       left = 0;                          // references let go with their cells
            std::atomic<int>          renders = 0, redraws = 0, uploads = 0;
            std::atomic<std::int64_t> renderUs = 0, renderMaxUs = 0;
            std::atomic<std::int64_t> drawUs = 0, drawMaxUs = 0;           // drawing the minimap (CPU)
            std::atomic<std::int64_t> gpuUs = 0, gpuMaxUs = 0;             // the GPU drawing its pictures
            std::atomic<int>          gpuPictures = 0;                     // ...as many of them measured
            std::atomic<std::int64_t> gpuSpriteUs = 0, gpuSpriteMaxUs = 0; // ...and the icons, the frame, the text
            std::atomic<std::int64_t> chooseUs = 0;                        // of the pictures' CPU time: which meshes are on them
            std::atomic<std::size_t>  drawCalls = 0;
            Part                      parts[kParts];
            bool                      environment = false;  // logged once
        } perf;
        std::atomic<std::size_t>                                   gpuRead = 0, gpuFailed = 0;

        // the on-screen panel's numbers: a second's worth, taken into liveStats once a second (main thread; the render
        // thread's are atomics)
        struct LiveAcc
        {
            std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
            int                                   frames = 0;
            double                                updateMs = 0.0, updateMax = 0.0, workMs = 0.0, workMax = 0.0;
            int                                   refs = 0, models = 0, passes = 0;
            std::atomic<int>                      redraws = 0, reused = 0, uploads = 0;
            std::atomic<std::int64_t>             renderUs = 0, renderMaxUs = 0, drawUs = 0, drawMaxUs = 0, gpuUs = 0, gpuMaxUs = 0;
            std::atomic<int>                      gpuPictures = 0;
            std::atomic<std::int64_t>             gpuSpriteUs = 0, gpuSpriteMaxUs = 0;
            Part                                  parts[kParts];
            std::atomic<std::size_t>              drawnInstances = 0, drawnTriangles = 0, drawCalls = 0;
        } live;
        std::atomic_bool gpuTimed = false;  // the GPU's clock read at least once

        void Raise(std::atomic<std::int64_t>& a_max, std::int64_t a_value)
        {
            for (auto most = a_max.load(); a_value > most && !a_max.compare_exchange_weak(most, a_value);) {
            }
        }

        std::mutex statsLock;
        Stats      liveStats;

        RE::FormID mapSpace = 0;         // the world space (or the room) the map shows
        bool       hasGeometry = false;  // something gathered since the map was last turned off

        RE::FormID SpaceOf(RE::PlayerCharacter* a_player)
        {
            const auto cell = a_player->GetParentCell();
            if (!cell) {
                return 0;
            }
            if (cell->IsInteriorCell()) {
                return cell->GetFormID();
            }
            const auto world = a_player->GetWorldspace();
            return world ? world->GetFormID() : cell->GetFormID();
        }

        // ---- harvesting
        float HalfToFloat(std::uint16_t a_h)
        {
            const std::uint32_t sign = (a_h & 0x8000u) << 16;
            std::uint32_t       exp = (a_h >> 10) & 0x1F;
            std::uint32_t       mant = a_h & 0x3FF;
            std::uint32_t       bits;
            if (exp == 0) {
                if (mant == 0) {
                    bits = sign;
                } else {  // subnormal
                    exp = 127 - 15 + 1;
                    while ((mant & 0x400) == 0) {
                        mant <<= 1;
                        --exp;
                    }
                    mant &= 0x3FF;
                    bits = sign | (exp << 23) | (mant << 13);
                }
            } else if (exp == 31) {
                bits = sign | 0x7F800000u | (mant << 13);
            } else {
                bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
            }
            return std::bit_cast<float>(bits);
        }

        // foliage: a tree's or a plant's cards (leaves, fern fronds, grass) - a mess of quads on a map
        bool IsFoliage(RE::TESObjectREFR* a_owner, const RE::BSShaderProperty* a_shader)
        {
            if (a_shader->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim)) {
                return true;
            }
            // no reference: the game's distant objects (LOD) - their see-through cards are the trees' billboards
            if (!a_owner) {
                return true;
            }
            const auto base = a_owner->GetBaseObject();
            if (base && (base->Is(RE::FormType::Tree) || base->Is(RE::FormType::Flora) || base->Is(RE::FormType::Grass))) {
                return true;
            }
            // a mod's trees and plants made as statics: by their model's path
            const auto model = base ? base->As<RE::TESModel>() : nullptr;
            if (!model || !model->GetModel()) {
                return false;
            }
            std::string path = model->GetModel();
            std::ranges::transform(path, path.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return std::ranges::any_of(std::array<std::string_view, 7>{ "tree", "plant", "shrub", "bush", "fern", "grass", "foliage" },
                [&](std::string_view a_word) { return path.contains(a_word); });
        }

        // the shape's own diffuse texture, lower case ("" if it has none we can read)
        std::string DiffuseOf(const RE::BSShaderProperty* a_shader)
        {
            const auto lit = netimmerse_cast<const RE::BSLightingShaderProperty*>(a_shader);
            const auto material = lit ? static_cast<RE::BSLightingShaderMaterialBase*>(lit->material) : nullptr;
            const auto set = material ? material->textureSet.get() : nullptr;
            const char* path = set ? set->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
            std::string out = path ? path : "";
            std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        // an alpha-tested shape's own look, whoever owns it: 1 a plant's card (hanging roots on a rock or a ground chunk,
        // moss, ivy, leaves - by its texture or its name), -1 a trunk (bark: kept even on a tree), 0 nothing to tell
        int PlantLook(const RE::NiAVObject* a_shape, const RE::BSShaderProperty* a_shader)
        {
            std::string name = a_shape->name.c_str();
            std::ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            const auto texture = DiffuseOf(a_shader);
            const auto has = [&](std::string_view a_word) { return name.contains(a_word) || texture.contains(a_word); };
            if (has("bark") || has("trunk")) {
                return -1;
            }
            constexpr std::array<std::string_view, 14> kWords{ "root", "leaf", "leaves", "moss", "ivy", "vines", "branch", "canopy", "needle", "fern",
                "grass", "hanging", "foliage", "shrub" };
            return std::ranges::any_of(kWords, has) ? 1 : 0;
        }

        std::string Lower(std::string_view a_s)
        {
            std::string out(a_s);
            std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        }

        const char* ModelOf(RE::TESObjectREFR* a_owner);

        // an alpha-tested shape: 0 no foliage; -1 foliage left off (hanging roots, moss and ivy, the distant billboards, tiny
        // things); kTrees, kPlants: drawn as a simple shape made from it
        int LeafKind(RE::TESObjectREFR* a_owner, const RE::NiAVObject* a_shape, const RE::BSShaderProperty* a_shader)
        {
            const int look = PlantLook(a_shape, a_shader);
            if (look < 0) {
                return 0;
            }
            const bool grows = IsFoliage(a_owner, a_shader);
            if (look == 0 && !grows) {
                return 0;
            }
            const float radius = a_shape->worldBound.radius;
            if (!a_owner || !grows || radius < (allShown ? kLeafRadius * 0.3f : kLeafRadius)) {
                return -1;
            }
            const auto words = Lower(a_shape->name.c_str()) + ' ' + DiffuseOf(a_shader) + ' ' + Lower(ModelOf(a_owner) ? ModelOf(a_owner) : "");
            for (const std::string_view word : { "moss", "ivy", "vines", "hanging", "root" }) {
                if (words.contains(word)) {
                    return -1;
                }
            }
            return radius > kCrownRadius ? kTrees : kPlants;
        }

        std::uint8_t LeafTint(RE::TESObjectREFR* a_owner, const RE::BSShaderProperty* a_shader)
        {
            const auto words = DiffuseOf(a_shader) + ' ' + Lower(ModelOf(a_owner) ? ModelOf(a_owner) : "");
            const auto has = [&](std::initializer_list<std::string_view> a_words) { return std::ranges::any_of(a_words, [&](auto a_w) { return words.contains(a_w); }); };
            return has({ "snow", "frost" }) ? 1 : has({ "aspen", "autumn", "fallforest" }) ? 2 : has({ "dead", "burnt", "dry" }) ? 3 : 0;
        }

        // what a thing is made of, by its texture's name: what tells a wooden wall from a stone one where all else is one colour
        enum Material : std::int8_t
        {
            kPlain = 0,
            kWood = 1,
            kRoof = 2,
            kMetal = 3,
            kStone = 4,
            kRock = 5,
            kEarth = 6,
            kCloth = 7,
            kSnow = 8,
            kBark = 9
        };

        std::int8_t MaterialOf(const RE::BSShaderProperty* a_shader)
        {
            const auto path = DiffuseOf(a_shader);
            const auto slash = path.find_last_of("\\/");
            const auto file = std::string_view(path).substr(slash == std::string::npos ? 0 : slash + 1);
            const auto has = [&](std::initializer_list<std::string_view> a_words) { return std::ranges::any_of(a_words, [&](auto a_w) { return file.contains(a_w); }); };
            if (has({ "snow", "icicle", "glacier", "iceberg", "ice0", "ice." })) {
                return kSnow;
            }
            if (has({ "bark", "trunk", "stump" })) {
                return kBark;
            }
            if (has({ "roof", "thatch", "shingle", "slate", "hay", "straw" })) {
                return kRoof;
            }
            if (has({ "iron", "metal", "steel", "bronze", "copper", "gold", "silver", "dwemer", "dwarven", "chain", "anvil" })) {
                return kMetal;
            }
            if (has({ "banner", "tapestry", "cloth", "fabric", "rug", "carpet", "tent", "leather", "fur", "linen", "curtain" })) {
                return kCloth;
            }
            if (has({ "wood", "plank", "siding", "beam", "timber", "lumber", "logs", "logdetail", "barrel", "crate", "lattice", "door", "fence", "table", "chair", "bench", "chest", "shelf", "boat",
                    "ship", "cart", "bridge", "post", "stall" })) {
                return kWood;
            }
            if (has({ "dirt", "mud", "moss", "grass", "root", "field", "soil", "sand" })) {
                return kEarth;
            }
            if (has({ "stone", "brick", "tile", "marble", "cobble", "wall", "floor", "road", "pave", "pillar", "column", "colm", "arch", "stucco", "plaster", "mortar" })) {
                return kStone;
            }
            if (has({ "rock", "mountain", "cliff", "boulder", "slab", "cave" }) || path.contains("landscape\\mountains")) {
                return kRock;
            }
            return path.contains("architecture") || path.contains("dungeons") ? kStone : kPlain;
        }

        // ---- the mesh filter: Data/SKSE/Plugins/DetailedMiniMap/MeshFilter.json - two lists of words looked for in a
        // mesh's name and its model's path (any case): "Blacklist" leaves such meshes off the map ("@rule": one of the
        // mod's own rules, on - a rule not listed is off; no file: all on), "Whitelist" keeps them whatever the
        // blacklist says ("word = water": drawn as water). Read when a game is loaded (main thread)
        struct FilterWord
        {
            std::string word;  // lower case (a rule: its name)
            bool        keep = false;
            bool        water = false;
            bool        rule = false;
        };
        std::vector<FilterWord> filter;
        bool                    filterRead = false;
        bool                    filterFound = false;  // the file was there

        std::vector<FilterWord> ReadFilter()
        {
            std::vector<FilterWord> out;
            const auto              path = std::filesystem::current_path() / "Data/SKSE/Plugins/DetailedMiniMap/MeshFilter.json";
            std::ifstream           file(path);
            filterFound = false;
            if (!file.is_open()) {
                return out;
            }
            // comments (// and /* */) allowed; a broken file: the mod's defaults, said in the log
            const auto json = nlohmann::json::parse(file, nullptr, false, true);
            if (json.is_discarded() || !json.is_object()) {
                logger::warn("MeshFilter.json: not valid JSON - the built-in filter instead");
                return out;
            }
            filterFound = true;
            const auto trim = [](std::string_view a_s) {
                const auto first = a_s.find_first_not_of(" \t\r\n");
                const auto last = a_s.find_last_not_of(" \t\r\n");
                return first == std::string_view::npos ? std::string() : std::string(a_s.substr(first, last - first + 1));
            };
            const auto lower = [](std::string a_s) {
                std::ranges::transform(a_s, a_s.begin(), [](char a_c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_c))); });
                return a_s;
            };
            // a section by its name, any case
            const auto section = [&](std::string_view a_name) -> const nlohmann::json* {
                for (const auto& [key, value] : json.items()) {
                    if (lower(key) == a_name && value.is_array()) {
                        return &value;
                    }
                }
                return nullptr;
            };
            for (const auto [name, keep] : { std::pair{ "blacklist", false }, std::pair{ "whitelist", true } }) {
                const auto list = section(name);
                for (std::size_t i = 0; list && i < list->size(); ++i) {
                    if (!(*list)[i].is_string()) {
                        continue;
                    }
                    auto       text = trim((*list)[i].get<std::string>());
                    FilterWord f;
                    f.keep = keep;
                    if (!keep && text.starts_with('@')) {  // a rule (the blacklist only)
                        f.rule = true;
                        text = trim(std::string_view(text).substr(1));
                    }
                    if (const auto eq = text.find('='); eq != std::string::npos) {  // "word = water" (the whitelist)
                        f.water = keep && lower(trim(std::string_view(text).substr(eq + 1))) == "water";
                        text = trim(std::string_view(text).substr(0, eq));
                    }
                    if (!text.empty()) {
                        f.word = lower(std::move(text));
                        out.push_back(std::move(f));
                    }
                }
            }
            return out;
        }

        void ReadFilterOnce()
        {
            if (!filterRead) {
                filter = ReadFilter();
                filterRead = true;
            }
        }

        // one of the mod's own rules: on while the file lists it (no file: every rule on)
        bool Rule(std::string_view a_name)
        {
            ReadFilterOnce();
            return !filterFound || std::ranges::any_of(filter, [&](const FilterWord& a_f) { return a_f.rule && a_f.word == a_name; });
        }

        // the reference whose 3D a shape is part of (the root's user data)
        RE::TESObjectREFR* OwnerOf(const RE::NiAVObject* a_obj)
        {
            for (auto at = a_obj; at; at = at->parent) {
                if (const auto ref = at->GetUserData()) {
                    return ref;
                }
            }
            return nullptr;
        }

        const char* ModelOf(RE::TESObjectREFR* a_owner)
        {
            const auto base = a_owner ? a_owner->GetBaseObject() : nullptr;
            const auto model = base ? base->As<RE::TESModel>() : nullptr;
            return model ? model->GetModel() : nullptr;
        }

        // a backdrop, not a thing: the editor's markers folder (Markers\BlackPlane01 - a black sheet Bethesda sets behind
        // the void in caves and keeps, thousands of units across: on a map it covers everything)
        bool IsBackdrop(std::string_view a_name)
        {
            const auto lower = [](char a_c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(a_c))); };
            std::string name(a_name.size(), ' ');
            std::ranges::transform(a_name, name.begin(), lower);
            return name.starts_with("markers\\") || name.starts_with("meshes\\markers\\") || name.find("blackplane") != std::string::npos;
        }

        // what the filter's words say of a mesh: the first word found (a kept one before a left-off one), nullptr:
        // nothing (no file: the effects folder left off, as the shipped file has it)
        const FilterWord* Filtered(RE::TESObjectREFR* a_owner, const RE::NiAVObject* a_shape)
        {
            ReadFilterOnce();
            static const std::vector<FilterWord> fallback{ { "effects\\" } };
            const auto&                          words = filterFound ? filter : fallback;
            const auto                           contains = [](std::string_view a_s, std::string_view a_word) {
                return !a_s.empty() && !std::ranges::search(a_s, a_word, [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == b; }).empty();
            };
            const std::string_view name(a_shape->name.c_str());
            const auto             path = ModelOf(a_owner);
            const std::string_view model(path ? path : "");
            const FilterWord*      found = nullptr;
            for (const auto& f : words) {
                if (!f.rule && (contains(name, f.word) || contains(model, f.word))) {
                    if (f.keep) {
                        return &f;
                    }
                    found = found ? found : &f;
                }
            }
            return found;
        }

        // the mod's own rules for what is no solid ground or wall (each one a "@rule" of the filter): see-through (alpha
        // blended - smoke, light shafts, cobwebs: nothing solid is drawn so), refracting (the shimmer over a fire), a decal
        // (blood, dirt), an effect's shader (fire, magic, glow - anything but the lit and the water ones)
        bool LeftOffByRules(const RE::BSShaderProperty* a_shader, const RE::NiAlphaProperty* a_alpha)
        {
            using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
            if (Rule("effectshader") && !netimmerse_cast<const RE::BSLightingShaderProperty*>(a_shader)) {
                return true;
            }
            if (Rule("seethrough") && a_alpha && a_alpha->GetAlphaBlending()) {
                return true;
            }
            if (Rule("refraction") && a_shader->flags.any(Flag::kRefraction)) {
                return true;
            }
            return Rule("decal") && a_shader->flags.any(Flag::kDecal, Flag::kDynamicDecal);
        }

        bool IsLooseItem(const RE::TESBoundObject* a_base)
        {
            switch (a_base->GetFormType()) {
            case RE::FormType::Misc:
            case RE::FormType::Weapon:
            case RE::FormType::Armor:
            case RE::FormType::AlchemyItem:
            case RE::FormType::Ingredient:
            case RE::FormType::Book:
            case RE::FormType::KeyMaster:
            case RE::FormType::SoulGem:
            case RE::FormType::Ammo:
            case RE::FormType::Scroll:
            case RE::FormType::Projectile:
                return true;
            default:
                return false;
            }
        }

        // the drawable static geometry under a_obj (water too): no actors, nothing hidden, no effects / particles,
        // no foliage (alpha-tested planks, thatch, fences stay)
        struct CollectStats  // what was left out (for the log)
        {
            int hidden = 0, actors = 0, foliage = 0, shader = 0, other = 0, markers = 0, items = 0, tiny = 0, filtered = 0;
        };
        CollectStats collectStats;  // of the last harvest (main thread)
        std::string* collectTrace = nullptr;  // the detailed log's diagnosis: every step of a collection written down

        void Trace(const RE::NiAVObject* a_obj, int a_depth, std::string_view a_what)
        {
            if (collectTrace) {
                *collectTrace += std::format("\n      {}{} '{}': {}", std::string(static_cast<std::size_t>(a_depth) * 2, ' '), a_obj ? (const_cast<RE::NiAVObject*>(a_obj)->AsNode() ? "node" : "mesh") : "null", a_obj ? a_obj->name.c_str() : "", a_what);
            }
        }

        // water the game hides while the camera does not see it (its planes are culled and shown again all the time):
        // a water mesh, or a node right above water meshes - hidden or not it is the same water on a map
        bool IsWaterShape(const RE::NiAVObject* a_obj)
        {
            const auto geom = const_cast<RE::NiAVObject*>(a_obj)->AsGeometry();
            return geom && netimmerse_cast<RE::BSWaterShaderProperty*>(geom->GetGeometryRuntimeData().shaderProperty.get());
        }

        // a skinned mesh (a pine that sways, a banner): its vertices hang on the skin, all parts sharing one buffer
        const RE::BSGraphics::TriShape* SkinBuffer(const RE::NiSkinInstance* a_skin)
        {
            const auto parts = a_skin ? a_skin->skinPartition.get() : nullptr;
            if (!parts || parts->numPartitions == 0 || parts->numPartitions > 256 || !parts->partitions.data()) {
                return nullptr;
            }
            return parts->partitions[0].buffData;
        }

        bool HasSkin(const RE::NiSkinInstance* a_skin)
        {
            const auto buffer = SkinBuffer(a_skin);
            const auto data = a_skin ? a_skin->skinData.get() : nullptr;
            return buffer && (buffer->rawVertexData || buffer->vertexBuffer) && data && data->GetBoneCount() > 0 && data->GetBoneCount() < 1024 && data->GetBoneDataAddress(0) &&
                   (a_skin->boneWorldTransforms || a_skin->bones);
        }

        // where a skinned mesh stands: as if it hung on one of its bones, stiff (at rest every bone says the same)
        bool SkinPlace(const RE::NiSkinInstance* a_skin, std::uint32_t a_bone, RE::NiTransform& a_out)
        {
            if (!HasSkin(a_skin) || a_bone >= a_skin->skinData->GetBoneCount()) {
                return false;
            }
            const RE::NiTransform* bone = a_skin->boneWorldTransforms ? a_skin->boneWorldTransforms[a_bone] : nullptr;
            if (!bone && a_skin->bones && a_skin->bones[a_bone]) {
                bone = &a_skin->bones[a_bone]->world;
            }
            if (!bone) {
                return false;
            }
            a_out = *bone * a_skin->skinData->GetBoneDataSkinToBone(a_bone);
            return true;
        }

        RE::NiTransform PlaceOf(RE::BSTriShape* a_shape, std::uint32_t a_bone)
        {
            RE::NiTransform out;
            const auto      skin = a_shape->GetGeometryRuntimeData().skinInstance.get();
            return skin && SkinPlace(skin, a_bone, out) ? out : a_shape->world;
        }

        bool Hidden(RE::NiAVObject* a_obj)
        {
            if (!a_obj->GetFlags().any(RE::NiAVObject::Flag::kHidden)) {
                return false;
            }
            if (IsWaterShape(a_obj)) {
                return false;
            }
            if (const auto node = a_obj->AsNode()) {
                for (const auto& child : Kids(node)) {
                    if (child && IsWaterShape(child.get())) {
                        return false;
                    }
                }
            }
            return true;
        }

        void Collect(RE::NiAVObject* a_obj, std::vector<RE::BSTriShape*>& a_out, int a_depth, RE::TESObjectREFR* a_owner = nullptr)
        {
            if (!a_obj || a_depth > 64) {
                Trace(a_obj, a_depth, "null or too deep");
                return;
            }
            if (const auto ref = a_obj->GetUserData()) {
                if (ref->Is(RE::FormType::ActorCharacter)) {
                    ++collectStats.actors;
                    Trace(a_obj, a_depth, "an actor");
                    return;
                }
                // what the game never draws: triggers, occlusion planes, room and multibound boxes (all a
                // primitive), markers - their debug shapes are huge flat sheets on a map
                const auto base = ref->GetBaseObject();
                if (ref->extraList.HasType<RE::ExtraPrimitive>() || (base && base->IsMarker()) || (base && IsBackdrop(ModelOf(ref) ? ModelOf(ref) : ""))) {
                    ++collectStats.markers;
                    Trace(a_obj, a_depth, "a marker or primitive");
                    return;
                }
                // loose items and whatever the game made at runtime (dropped things, arrows, spawned clutter): noise
                // on a map, and they come and go - a cell holding them would be rebuilt again and again
                if (ref->IsDynamicForm() || (base && !allShown && IsLooseItem(base))) {
                    ++collectStats.items;
                    Trace(a_obj, a_depth, std::format("an item or made at runtime ({:08X})", ref->GetFormID()));
                    return;
                }
                a_owner = ref;
            }
            // not drawn either: the black planes behind load doors
            if (a_obj->GetFlags().any(RE::NiAVObject::Flag::kNotVisible) || std::string_view(a_obj->name.c_str()).starts_with("DoorToBlack") || IsBackdrop(a_obj->name.c_str())) {
                ++collectStats.markers;
                Trace(a_obj, a_depth, "not visible");
                return;
            }
            if (Hidden(a_obj)) {
                ++collectStats.hidden;
                Trace(a_obj, a_depth, "hidden");
                return;
            }
            if (const auto node = a_obj->AsNode()) {
                // a switch shows one of its children; the others are never updated (no bound, a stale transform) and
                // decode into garbage - huge sheets
                const auto  switchNode = netimmerse_cast<RE::NiSwitchNode*>(node);
                const auto& children = Kids(node);
                Trace(a_obj, a_depth, std::format("{} children{}", children.size(), switchNode ? std::format(", a switch on {}", SwitchIndex(switchNode)) : ""));
                // every slot of the array: its size() counts the children only, and empty slots may lie before them (a
                // mesh edited in NifSkope: the rest were never looked at)
                std::int32_t slot = -1;
                for (const auto& child : children) {
                    ++slot;
                    if (!child) {
                        continue;
                    }
                    if (switchNode && slot != SwitchIndex(switchNode)) {
                        ++collectStats.hidden;
                        continue;
                    }
                    Collect(child.get(), a_out, a_depth + 1, a_owner);
                }
                return;
            }
            const auto geom = a_obj->AsGeometry();
            const auto tri = geom ? geom->AsTriShape() : nullptr;
            // never updated (the engine does not draw it): nothing to check its data against
            if (tri && a_obj->worldBound.radius <= 0.0f) {
                ++collectStats.hidden;
                Trace(a_obj, a_depth, "no bound");
                return;
            }
            if (!tri || netimmerse_cast<RE::BSDynamicTriShape*>(tri)) {
                ++collectStats.other;
                Trace(a_obj, a_depth, "not a static tri shape");
                return;
            }
            const auto& rd = geom->GetGeometryRuntimeData();
            if (!rd.shaderProperty || (rd.skinInstance ? !HasSkin(rd.skinInstance.get()) : !rd.rendererData)) {
                ++collectStats.shader;
                Trace(a_obj, a_depth, "no data or shader");
                return;
            }
            // the filter's words first: left off, or kept whatever the rules below say
            const auto rule = Filtered(a_owner, a_obj);
            if (rule && !rule->keep) {
                ++collectStats.filtered;
                Trace(a_obj, a_depth, std::format("the filter: '{}'", rule->word));
                return;
            }
            const bool kept = rule != nullptr;
            // water is taken too (drawn as water); the rest by the mod's rules (each a "@rule" of the filter)
            const bool water = (kept && rule->water) || netimmerse_cast<RE::BSWaterShaderProperty*>(rd.shaderProperty.get());
            if (!kept && !water && LeftOffByRules(rd.shaderProperty.get(), rd.alphaProperty.get())) {
                ++collectStats.shader;
                Trace(a_obj, a_depth, "a rule (effect shader, see-through, refraction, decal)");
                return;
            }
            // trees, bushes: their cards as a simple shape (KindOf says which); plant cards on anything else (roots hanging off a rock
            // or a ground chunk, moss, ivy) by the shape's own texture or name. Bark stays, on a tree too
            if (!kept && !water && Rule("foliage") && rd.alphaProperty && rd.alphaProperty->GetAlphaTesting()) {
                if (const int leaf = LeafKind(a_owner, a_obj, rd.shaderProperty.get()); leaf < 0) {
                    ++collectStats.foliage;
                    Trace(a_obj, a_depth, std::format("foliage (texture '{}')", DiffuseOf(rd.shaderProperty.get())));
                    return;
                } else if (leaf > 0) {
                    Trace(a_obj, a_depth, std::format("foliage, as a simple shape (texture '{}')", DiffuseOf(rd.shaderProperty.get())));
                    a_out.push_back(tri);
                    return;
                }
            }
            // small things (a plate, a cup, a coin purse): under a pixel on any map, yet often most of a city cell's triangles.
            // A small part of a thing big enough to show is kept while it is a fair share of it (a mannequin's helmet,
            // a statue's head); a building's nails and rivets still go
            const auto  whole = a_owner ? a_owner->Get3D() : nullptr;
            const float wholeRadius = whole ? whole->worldBound.radius : 0.0f;
            const bool  partOfMore = wholeRadius >= kTinyRadius * 2.0f && a_obj->worldBound.radius >= wholeRadius * 0.2f;
            if (!kept && !water && !allShown && Rule("tiny") && a_obj->worldBound.radius < kTinyRadius && !partOfMore) {
                ++collectStats.tiny;
                Trace(a_obj, a_depth, "tiny");
                return;
            }
            if (collectTrace) {
                const auto alpha = rd.alphaProperty.get();
                Trace(a_obj, a_depth, std::format("taken (alpha {}, texture '{}')", alpha ? (alpha->GetAlphaBlending() ? "blend" : alpha->GetAlphaTesting() ? "test" : "off") : "none",
                                          DiffuseOf(rd.shaderProperty.get())));
            }
            a_out.push_back(tri);
        }

        std::uint64_t Mix(std::uint64_t a_x)  // splitmix64
        {
            a_x += 0x9E3779B97F4A7C15ull;
            a_x = (a_x ^ (a_x >> 30)) * 0xBF58476D1CE4E5B9ull;
            a_x = (a_x ^ (a_x >> 27)) * 0x94D049BB133111EBull;
            return a_x ^ (a_x >> 31);
        }

        bool IsLand(RE::BSTriShape* a_shape);  // below

        // a shape by its name and counts. Not where it stands: a pushed bucket or an opened door is the same map, and
        // havok settles things a little differently each time
        std::uint64_t ShapeHash(RE::BSTriShape* a_shape)
        {
            // the landscape: by its block and place only - the game (or a renderer mod) swaps a block for one with other
            // counts as the character moves, the same ground
            if (IsLand(a_shape)) {
                const auto& c = a_shape->worldBound.center;
                std::uint64_t h = std::hash<std::string_view>{}(a_shape->name.c_str());
                h = Mix(h ^ static_cast<std::uint64_t>(static_cast<std::int64_t>(std::floor(c.x / 256.0f))));
                return Mix(h ^ static_cast<std::uint64_t>(static_cast<std::int64_t>(std::floor(c.y / 256.0f))));
            }
            const auto&   c = a_shape->GetTrishapeRuntimeData();
            std::uint64_t h = std::hash<std::string_view>{}(a_shape->name.c_str());
            h = Mix(h ^ c.triangleCount);
            return Mix(h ^ c.vertexCount);
        }

        RE::NiPoint3 ReadPosition(const std::uint8_t* a_p, bool a_full)
        {
            if (a_full) {
                RE::NiPoint3 p;
                std::memcpy(&p.x, a_p, sizeof(float) * 3);
                return p;
            }
            std::uint16_t h[3];
            std::memcpy(h, a_p, sizeof(h));
            return { HalfToFloat(h[0]), HalfToFloat(h[1]), HalfToFloat(h[2]) };
        }

        struct Fit
        {
            float inside = 0.0f;  // share of the vertices inside the mesh's world bound
            float cover = 0.0f;   // how far out they reach, in bound radii
            float spread = 0.0f;  // the size of their box, in bound diameters: misread data collapses into a line or a dot
            bool  Good() const { return inside >= 0.97f && cover >= 0.3f && spread >= 0.2f; }
        };

        // the decoded vertices put into the world must fill the mesh's own world bound: that checks the format and
        // the transform at once
        Fit Measure(const std::uint8_t* a_data, std::uint32_t a_stride, std::uint32_t a_count, bool a_full, const RE::NiTransform& a_world, const RE::NiBound& a_bound, std::uint32_t a_most = 65536)
        {
            if (a_bound.radius <= 0.0f) {
                return { 1.0f, 1.0f, 1.0f };  // nothing to check against
            }
            const float   r = a_bound.radius * 1.05f + 4.0f;
            const auto    step = std::max<std::uint32_t>(1, a_count / a_most);  // all of them: the farthest one says how far they reach
            std::uint32_t total = 0, inside = 0;
            float         reach = 0.0f;
            RE::NiPoint3  lo{ FLT_MAX, FLT_MAX, FLT_MAX }, hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
            for (std::uint32_t v = 0; v < a_count; v += step) {
                const auto p = a_world * ReadPosition(a_data + static_cast<std::size_t>(v) * a_stride, a_full);
                ++total;
                if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) {
                    const float d = p.GetDistance(a_bound.center);
                    if (d <= r) {
                        ++inside;
                        reach = std::max(reach, d);
                        lo = { std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z) };
                        hi = { std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z) };
                    }
                }
            }
            const float extent = inside ? std::max({ hi.x - lo.x, hi.y - lo.y, hi.z - lo.z }) : 0.0f;
            return { total ? static_cast<float>(inside) / total : 0.0f, reach / a_bound.radius, extent / (2.0f * a_bound.radius) };
        }

        std::atomic<int> failLogs = 0;  // details of meshes that do not decode, the first few of a session
        thread_local int rejectedIndex = 0, rejectedEdge = 0;  // triangles the last Decode on this thread threw away (bad index / too long)
        std::atomic<int> grassy = 0, bare = 0, groundless = 0, unGrassed = 0;  // landscape blocks: with grass made, with none, their cell's land not to be had, no grass in its textures (for the log)
        int skinLogs = 0;  // skinned meshes that fit none of their bones (for the log)
        int readLogs = 0;  // details of GPU reads, the first few of a session
        int flatLandLogs = 0;  // placeholder land blocks left out (for the log)
        std::atomic<int> formatSwapped = 0;  // meshes whose vertex format flag was wrong (for the log)
        std::atomic<std::size_t> strayTriangles = 0;  // triangles dropped for a vertex outside the mesh bound (for the log)

        // decode one mesh into a_out - in world space, or (a_local) in its own (checked in the world all the same: the
        // shape's transform and bound say whether the data makes sense); false = it does not either way. Any thread
        bool Decode(const char* a_name, const std::uint8_t* a_data, std::uint32_t a_stride, std::uint32_t a_vertexCount, bool a_full, const std::uint16_t* a_indices,
            std::uint32_t a_triangleCount, const RE::NiTransform& a_world, const RE::NiBound& a_bound, Geometry& a_out, bool a_logFailure, bool a_local)
        {
            // both formats measured, the one whose vertices fill the bound better wins (the flag is not to be trusted:
            // float positions read as halves still land inside the bound, as a 5-unit line)
            const auto flagged = Measure(a_data, a_stride, a_vertexCount, a_full, a_world, a_bound);
            const auto other = Measure(a_data, a_stride, a_vertexCount, !a_full, a_world, a_bound);
            if (!flagged.Good() && !other.Good()) {
                if (a_logFailure && failLogs < 60) {
                    ++failLogs;
                    const auto p0 = ReadPosition(a_data, a_full);
                    logger::info("map 3d: '{}' ({} verts, {} tris, stride {}, flag {}) does not fit its bound r {:.0f} at ({:.0f} {:.0f} {:.0f}): "
                                 "inside {:.2f}/{:.2f}, reach {:.2f}/{:.2f}, spread {:.2f}/{:.2f}; v0 ({:.1f} {:.1f} {:.1f}), node at ({:.0f} {:.0f} {:.0f}) x{:.2f}",
                        a_name ? a_name : "", a_vertexCount, a_triangleCount, a_stride, a_full ? "float" : "half", a_bound.radius, a_bound.center.x,
                        a_bound.center.y, a_bound.center.z, flagged.inside, other.inside, flagged.cover, other.cover, flagged.spread, other.spread, p0.x, p0.y,
                        p0.z, a_world.translate.x, a_world.translate.y, a_world.translate.z, a_world.scale);
                }
                return false;
            }
            // both fit: the mesh's bound was made from its true vertices, so they reach exactly its rim (cover 1) - a
            // misread set falls short of it or pokes out past it (a carved panel read as halves: 1.07, its float
            // reading 1.00); only where that does not tell them apart, the wider spread wins
            const float flaggedOff = std::abs(flagged.cover - 1.0f), otherOff = std::abs(other.cover - 1.0f);
            const bool  otherBetter = std::abs(flaggedOff - otherOff) > 0.02f ? otherOff < flaggedOff : other.spread > flagged.spread * 1.5f;
            if (!flagged.Good() || (other.Good() && otherBetter)) {
                a_full = !a_full;
                ++formatSwapped;
                a_out.swapped = true;
            }
            rejectedIndex = rejectedEdge = 0;
            const auto                base = static_cast<std::uint32_t>(a_out.verts.size() / 3);
            const float               maxEdge = a_bound.radius > 0.0f ? a_bound.radius * 2.2f + 4.0f : FLT_MAX;
            // every vertex of a good mesh lies inside its bound: one outside is misread data, and a triangle using it
            // stretches into a sheet that runs far up and down through the map
            const float               reach = a_bound.radius > 0.0f ? a_bound.radius * 1.05f + 4.0f : FLT_MAX;
            std::vector<RE::NiPoint3> world(a_vertexCount);
            std::vector<std::uint8_t> stray(a_vertexCount, 0);
            for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
                const auto p = ReadPosition(a_data + static_cast<std::size_t>(v) * a_stride, a_full);
                const auto w = a_world * p;
                const auto s = a_local ? p : w;  // what is kept
                world[v] = w;
                a_out.verts.insert(a_out.verts.end(), { s.x, s.y, s.z });
                if (!std::isfinite(w.x) || !std::isfinite(w.y) || !std::isfinite(w.z) || (reach < FLT_MAX && w.GetDistance(a_bound.center) > reach)) {
                    stray[v] = 1;
                    continue;
                }
                a_out.minX = std::min(a_out.minX, s.x);
                a_out.minY = std::min(a_out.minY, s.y);
                a_out.maxX = std::max(a_out.maxX, s.x);
                a_out.maxY = std::max(a_out.maxY, s.y);
                a_out.minZ = std::min(a_out.minZ, s.z);
                a_out.maxZ = std::max(a_out.maxZ, s.z);
            }
            for (std::size_t i = 0; i < static_cast<std::size_t>(a_triangleCount) * 3; i += 3) {
                const auto a = a_indices[i], b = a_indices[i + 1], c = a_indices[i + 2];
                if (a >= a_vertexCount || b >= a_vertexCount || c >= a_vertexCount || a == b || b == c || a == c) {
                    ++rejectedIndex;
                    continue;
                }
                if (stray[a] || stray[b] || stray[c]) {
                    ++strayTriangles;
                    continue;
                }
                // a triangle longer than the whole mesh is garbage
                if (world[a].GetDistance(world[b]) > maxEdge || world[b].GetDistance(world[c]) > maxEdge || world[a].GetDistance(world[c]) > maxEdge) {
                    ++rejectedEdge;
                    continue;
                }
                a_out.indices.insert(a_out.indices.end(), { base + a, base + b, base + c });
            }
            a_out.triangles = a_out.indices.size() / 3;
            return true;
        }

        // the landscape: a cell quadrant "Block (x, y)" that belongs to no reference
        bool IsLand(RE::BSTriShape* a_shape)
        {
            if (!std::string_view(a_shape->name.c_str()).starts_with("Block (")) {
                return false;
            }
            for (RE::NiAVObject* o = a_shape; o; o = o->parent) {
                if (o->GetUserData()) {
                    return false;
                }
            }
            return true;
        }

        int KindOf(RE::BSTriShape* a_shape)
        {
            const auto shader = a_shape->GetGeometryRuntimeData().shaderProperty.get();
            if (shader && netimmerse_cast<RE::BSWaterShaderProperty*>(shader)) {
                return kWater;
            }
            if (const auto rule = Filtered(OwnerOf(a_shape), a_shape); rule && rule->water) {  // "+word = water" (a waterfall's mesh)
                return kWater;
            }
            const auto& rd = a_shape->GetGeometryRuntimeData();
            if (shader && rd.alphaProperty && rd.alphaProperty->GetAlphaTesting() && Rule("foliage")) {
                const auto owner = OwnerOf(a_shape);
                if (const auto rule = Filtered(owner, a_shape); !rule || !rule->keep) {
                    if (const int leaf = LeafKind(owner, a_shape, shader); leaf > 0) {
                        return leaf;
                    }
                }
            }
            return IsLand(a_shape) ? kLand : kObjects;
        }

        // an exterior cell by its grid square (an interior one by its form)
        constexpr RE::FormID ExteriorId(std::int32_t a_x, std::int32_t a_y)
        {
            return 0xFF000000u | ((static_cast<RE::FormID>(a_x + 2048) & 0xFFF) << 12) | (static_cast<RE::FormID>(a_y + 2048) & 0xFFF);
        }

        // is the square of exterior cell (x, y) within a_radius of the point
        bool CellWithin(std::int32_t a_x, std::int32_t a_y, const RE::NiPoint3& a_pos, float a_radius)
        {
            const float nx = std::clamp(a_pos.x, a_x * kCellSize, (a_x + 1) * kCellSize) - a_pos.x;
            const float ny = std::clamp(a_pos.y, a_y * kCellSize, (a_y + 1) * kCellSize) - a_pos.y;
            return nx * nx + ny * ny <= a_radius * a_radius;
        }

        // ---- models: found by what a mesh is - its name, counts, format and a sample of its data (the same mesh, by
        // another reference or loaded again after its cell came back, finds its model). Shared ones are odd keys, a
        // GPU read's own an even one
        std::uint64_t ModelKey(RE::BSTriShape* a_shape, int a_kind)
        {
            const auto&   rd = a_shape->GetGeometryRuntimeData();
            const auto&   counts = a_shape->GetTrishapeRuntimeData();
            const auto    data = rd.rendererData;
            const auto    stride = static_cast<std::uint32_t>(std::bit_cast<std::uint64_t>(rd.vertexDesc) & 0xF) * 4;
            std::uint64_t h = std::hash<std::string_view>{}(a_shape->name.c_str());
            h = Mix(h ^ counts.vertexCount);
            h = Mix(h ^ counts.triangleCount);
            h = Mix(h ^ std::bit_cast<std::uint64_t>(rd.vertexDesc));
            h = Mix(h ^ static_cast<std::uint64_t>(a_kind));
            if (data && data->rawVertexData && stride >= 8) {
                const auto step = std::max<std::uint32_t>(1, counts.vertexCount / 16);
                for (std::uint32_t v = 0; v < counts.vertexCount; v += step) {
                    std::uint64_t word = 0;
                    std::memcpy(&word, data->rawVertexData + static_cast<std::size_t>(v) * stride, 8);
                    h = Mix(h ^ word);
                }
            }
            if (data && data->rawIndexData) {
                const auto step = std::max<std::uint32_t>(1, counts.triangleCount / 16);
                for (std::uint32_t t = 0; t < counts.triangleCount; t += step) {
                    std::uint64_t word = 0;
                    std::memcpy(&word, data->rawIndexData + static_cast<std::size_t>(t) * 3, 6);
                    h = Mix(h ^ word);
                }
            }
            return h | 1;
        }

        // ---- the worker: decodes the meshes kept in memory into their models' own space, the nearest first. The
        // shape is held meanwhile (its data with it) and let go on the main thread
        struct DecodeJob
        {
            std::uint64_t                 key = 0;
            RE::NiPointer<RE::BSTriShape> keep;
            const std::uint8_t*           data = nullptr;
            const std::uint16_t*          indices = nullptr;
            std::uint32_t                 stride = 0, vertexCount = 0, triangleCount = 0;
            bool                          full = false;
            RE::NiTransform               world;
            RE::NiBound                   bound;
            float                         distance = 0.0f;
            std::uint64_t                 generation = 0;
            // read back from the GPU: the data is the job's own, and the model comes out in world space
            bool                          read = false;
            int                           kind = kObjects;
            std::vector<std::uint8_t>     ownData;
            std::vector<std::uint16_t>    ownIndices;  // (or a skin's parts, put together: indices is null then)
            std::shared_ptr<const Foliage::Ground> ground;
            std::uint64_t                 grass = 0;
            bool distantPart = false;  // the game's distant objects
        };
        struct Decoded
        {
            std::uint64_t                 key = 0;
            RE::NiPointer<RE::BSTriShape> keep;
            Geometry                      geo;
            bool                          ok = false;
            std::uint64_t                 generation = 0;
            bool                          read = false;
            std::uint64_t                 grass = 0;  // the model of the tufts on it...
            Geometry                      tufts;
        };
        struct Nearer
        {
            bool operator()(const DecodeJob& a, const DecodeJob& b) const { return a.distance > b.distance; }
        };
        std::mutex                                                          workLock;
        std::condition_variable                                             workWake;
        std::priority_queue<DecodeJob, std::vector<DecodeJob>, Nearer>      workQueue;
        std::vector<Decoded>                                                workDone;
        std::uint64_t                                                       workGeneration = 1;  // everything dropped: what was under way is thrown away

        // the worker: a mesh read back from the GPU
        bool DecodeRead(const char* a_name, const DecodeJob& a_job, Geometry& a_geo)
        {
            bool       ok = Decode(a_name, a_job.ownData.data(), a_job.stride, a_job.vertexCount, a_job.full, a_job.ownIndices.data(), a_job.triangleCount, a_job.world, a_job.bound, a_geo, true, false);
            const bool huge = ok && (a_geo.maxX - a_geo.minX > 3000.0f || a_geo.maxY - a_geo.minY > 3000.0f);  // bigger than a land block
            if (readLogs < 10 || (huge && readLogs < 60)) {
                ++readLogs;
                const auto& b = a_job.bound;
                logger::info("map 3d: GPU read '{}': {} verts, {} tris, stride {} -> {} -> {} triangles kept ({} bad index, {} too long); bound r {:.0f} at ({:.0f} {:.0f} {:.0f}), "
                             "mesh x {:.0f}..{:.0f} y {:.0f}..{:.0f}",
                    a_name, a_job.vertexCount, a_job.triangleCount, a_job.stride, ok ? "decoded" : "NOT decoded", a_geo.triangles, rejectedIndex, rejectedEdge, b.radius, b.center.x,
                    b.center.y, b.center.z, a_geo.minX, a_geo.maxX, a_geo.minY, a_geo.maxY);
            }
            // a cell without landscape data gets a perfectly flat block at the world's default height: a placeholder nobody
            // walks on, a huge empty sheet on the map
            const bool placeholder = ok && a_job.kind == kLand && a_geo.maxZ - a_geo.minZ < 1.0f;
            if (placeholder && flatLandLogs < 20) {
                ++flatLandLogs;
                logger::info("map 3d: flat placeholder land '{}' at z {:.0f}, x {:.0f}..{:.0f} y {:.0f}..{:.0f} - left out", a_name, a_geo.minZ, a_geo.minX, a_geo.maxX, a_geo.minY,
                    a_geo.maxY);
            }
            return ok && !placeholder;
        }

        // the box round a mesh made here
        void Finish(Foliage::Mesh&& a_mesh, Geometry& a_out)
        {
            a_out = {};
            a_out.verts = std::move(a_mesh.verts);
            a_out.indices = std::move(a_mesh.indices);
            a_out.triangles = a_out.indices.size() / 3;
            for (std::size_t i = 0; i + 2 < a_out.verts.size(); i += 3) {
                a_out.minX = std::min(a_out.minX, a_out.verts[i]);
                a_out.maxX = std::max(a_out.maxX, a_out.verts[i]);
                a_out.minY = std::min(a_out.minY, a_out.verts[i + 1]);
                a_out.maxY = std::max(a_out.maxY, a_out.verts[i + 1]);
                a_out.minZ = std::min(a_out.minZ, a_out.verts[i + 2]);
                a_out.maxZ = std::max(a_out.maxZ, a_out.verts[i + 2]);
            }
        }

        constexpr std::uint32_t CellKey(std::int32_t a_x, std::int32_t a_y) { return static_cast<std::uint32_t>(a_x & 0xFFFF) << 16 | static_cast<std::uint32_t>(a_y & 0xFFFF); }

        // the landscape (in the world) without what is none: where nobody made any, the game has it lie at its default height, far
        // under everything (about -27000) - round a city's own world a pit with walls thousands of units high. The walls go too:
        // land made by hand climbs 8 to 1 along the grid (next to nothing in the game is steeper than 14), they 17 to 1 and more
        // What is left of such a cell in the distant land at another height (Markarth: -17136, -19368) is a flat sheet by itself
        void Prune(Geometry& a_geo)
        {
            constexpr float kNowhere = -20000.0f, kSteep = 14.0f, kWall = 3000.0f;
            using Corners = std::array<const float*, 3>;
            const auto corners = [&](std::size_t a_t) {
                Corners v;
                for (int k = 0; k < 3; ++k) {
                    v[k] = &a_geo.verts[static_cast<std::size_t>(a_geo.indices[a_t + k]) * 3];
                }
                return v;
            };
            const auto bottom = [](const Corners& a_v) { return std::min({ a_v[0][2], a_v[1][2], a_v[2][2] }); };
            const auto top = [](const Corners& a_v) { return std::max({ a_v[0][2], a_v[1][2], a_v[2][2] }); };
            const auto cell = [](float a_v) { return static_cast<std::int32_t>(std::floor(a_v / 4096.0f)); };
            const auto cellOf = [&](const Corners& a_v) { return CellKey(cell((a_v[0][0] + a_v[1][0] + a_v[2][0]) / 3.0f), cell((a_v[0][1] + a_v[1][1] + a_v[2][1]) / 3.0f)); };
            // the cells whose middle it covers, and the one it lies in: nothing there
            const auto none = [&](const Corners& a_v) {
                const auto side = [](const float* a_a, const float* a_b, float a_x, float a_y) { return (a_b[0] - a_a[0]) * (a_y - a_a[1]) - (a_b[1] - a_a[1]) * (a_x - a_a[0]); };
                a_geo.empty.push_back(cellOf(a_v));
                for (int y = cell(std::min({ a_v[0][1], a_v[1][1], a_v[2][1] })); y <= cell(std::max({ a_v[0][1], a_v[1][1], a_v[2][1] })); ++y) {
                    for (int x = cell(std::min({ a_v[0][0], a_v[1][0], a_v[2][0] })); x <= cell(std::max({ a_v[0][0], a_v[1][0], a_v[2][0] })); ++x) {
                        const float mx = (static_cast<float>(x) + 0.5f) * 4096.0f, my = (static_cast<float>(y) + 0.5f) * 4096.0f;
                        const float a = side(a_v[0], a_v[1], mx, my), b = side(a_v[1], a_v[2], mx, my), c = side(a_v[2], a_v[0], mx, my);
                        if ((a >= 0.0f && b >= 0.0f && c >= 0.0f) || (a <= 0.0f && b <= 0.0f && c <= 0.0f)) {
                            a_geo.empty.push_back(CellKey(x, y));
                        }
                    }
                }
            };
            std::vector<std::size_t> kept;  // triangles, by their first index
            kept.reserve(a_geo.indices.size() / 3);
            for (std::size_t t = 0; t + 2 < a_geo.indices.size(); t += 3) {
                const auto v = corners(t);
                if (bottom(v) < kNowhere) {
                    if (top(v) < kNowhere) {
                        none(v);
                    }
                    continue;
                }
                if (top(v) - bottom(v) > kWall) {
                    const float ax = v[1][0] - v[0][0], ay = v[1][1] - v[0][1], az = v[1][2] - v[0][2], bx = v[2][0] - v[0][0], by = v[2][1] - v[0][1], bz = v[2][2] - v[0][2];
                    if (std::hypot(ay * bz - az * by, az * bx - ax * bz) > kSteep * std::abs(ax * by - ay * bx)) {
                        continue;
                    }
                }
                kept.push_back(t);
            }
            const bool cut = kept.size() * 3 < a_geo.indices.size();
            if (cut) {
                // what still hangs together; a flat sheet far below the biggest piece goes
                std::vector<std::uint32_t> root(a_geo.verts.size() / 3);
                std::iota(root.begin(), root.end(), 0u);
                const auto find = [&](std::uint32_t a_v) {
                    while (root[a_v] != a_v) {
                        a_v = root[a_v] = root[root[a_v]];
                    }
                    return a_v;
                };
                for (const auto t : kept) {
                    const auto a = find(a_geo.indices[t]);
                    root[find(a_geo.indices[t + 1])] = a;
                    root[find(a_geo.indices[t + 2])] = a;
                }
                struct Piece
                {
                    std::size_t count = 0;
                    float       low = FLT_MAX, high = -FLT_MAX;
                };
                std::unordered_map<std::uint32_t, Piece> pieces;
                for (const auto t : kept) {
                    const auto v = corners(t);
                    auto&      piece = pieces[find(a_geo.indices[t])];
                    ++piece.count;
                    piece.low = std::min(piece.low, bottom(v));
                    piece.high = std::max(piece.high, top(v));
                }
                Piece land;  // the biggest that is not flat
                for (const auto& [at, piece] : pieces) {
                    if (piece.high - piece.low >= 1.0f && piece.count > land.count) {
                        land = piece;
                    }
                }
                std::erase_if(kept, [&](std::size_t a_t) {
                    const auto& piece = pieces[find(a_geo.indices[a_t])];
                    if (piece.high - piece.low >= 1.0f || (land.count > 0 && piece.high > land.low - kWall)) {
                        return false;
                    }
                    none(corners(a_t));
                    return true;
                });
            }
            std::vector<std::uint32_t> indices;
            Geometry                   out;
            indices.reserve(kept.size() * 3);
            for (const auto t : kept) {
                const auto v = corners(t);
                auto&      lowest = a_geo.low.try_emplace(cellOf(v), bottom(v)).first->second;
                lowest = std::min(lowest, bottom(v));
                for (int k = 0; k < 3; ++k) {
                    indices.push_back(a_geo.indices[t + k]);
                    out.minX = std::min(out.minX, v[k][0]), out.maxX = std::max(out.maxX, v[k][0]);
                    out.minY = std::min(out.minY, v[k][1]), out.maxY = std::max(out.maxY, v[k][1]);
                    out.minZ = std::min(out.minZ, v[k][2]), out.maxZ = std::max(out.maxZ, v[k][2]);
                }
            }
            if (!cut) {
                return;
            }
            std::ranges::sort(a_geo.empty);
            a_geo.empty.erase(std::ranges::unique(a_geo.empty).begin(), a_geo.empty.end());
            a_geo.indices = std::move(indices);
            a_geo.triangles = a_geo.indices.size() / 3;
            a_geo.minX = out.minX, a_geo.minY = out.minY, a_geo.minZ = out.minZ;
            a_geo.maxX = out.maxX, a_geo.maxY = out.maxY, a_geo.maxZ = out.maxZ;
        }

        // a distant block of objects sorted by the cell each thing in it stands in (its middle): where a cell's own things are
        // in, its distant ones go whole, as in the game - a cliff reaching in from the next cell is not cut off at the border.
        // A thing: triangles hanging together (the block has them all in one mesh)
        template <class ToWorld>
        void SortByCell(Geometry& a_geo, ToWorld&& a_toWorld)
        {
            const std::size_t        count = a_geo.verts.size() / 3;
            std::vector<RE::NiPoint3> at(count);
            for (std::size_t i = 0; i < count; ++i) {
                at[i] = a_toWorld(RE::NiPoint3{ a_geo.verts[i * 3], a_geo.verts[i * 3 + 1], a_geo.verts[i * 3 + 2] });
            }
            std::vector<std::uint32_t> root(count);
            std::iota(root.begin(), root.end(), 0u);
            const auto find = [&](std::uint32_t a_v) {
                while (root[a_v] != a_v) {
                    a_v = root[a_v] = root[root[a_v]];
                }
                return a_v;
            };
            // vertices at one place are one (split for their texture or their normal)
            std::unordered_map<std::uint64_t, std::uint32_t> places;
            places.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto part = [](float a_v) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(std::llround(a_v / 2.0f)) & 0x1FFFFF); };
                const auto [it, fresh] = places.try_emplace(part(at[i].x) << 42 | part(at[i].y) << 21 | part(at[i].z), i);
                if (!fresh) {
                    root[find(i)] = find(it->second);
                }
            }
            for (std::size_t t = 0; t + 2 < a_geo.indices.size(); t += 3) {
                const auto a = find(a_geo.indices[t]);
                root[find(a_geo.indices[t + 1])] = a;
                root[find(a_geo.indices[t + 2])] = find(a);
            }
            struct Box
            {
                float x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
            };
            std::vector<Box> boxes(count);
            for (const auto i : a_geo.indices) {
                auto& b = boxes[find(i)];
                b.x0 = std::min(b.x0, at[i].x), b.x1 = std::max(b.x1, at[i].x);
                b.y0 = std::min(b.y0, at[i].y), b.y1 = std::max(b.y1, at[i].y);
            }
            std::map<std::pair<std::int32_t, std::int32_t>, std::vector<std::uint32_t>> cells;
            for (std::size_t t = 0; t + 2 < a_geo.indices.size(); t += 3) {
                const auto& b = boxes[find(a_geo.indices[t])];
                auto&       cell = cells[{ static_cast<std::int32_t>(std::floor((b.x0 + b.x1) * 0.5f / 4096.0f)), static_cast<std::int32_t>(std::floor((b.y0 + b.y1) * 0.5f / 4096.0f)) }];
                cell.insert(cell.end(), { a_geo.indices[t], a_geo.indices[t + 1], a_geo.indices[t + 2] });
            }
            a_geo.indices.clear();
            for (const auto& [cell, list] : cells) {
                a_geo.ranges.push_back({ cell.first, cell.second, static_cast<std::uint32_t>(a_geo.indices.size()), static_cast<std::uint32_t>(list.size()) });
                a_geo.indices.insert(a_geo.indices.end(), list.begin(), list.end());
            }
        }

        std::unordered_set<std::uint64_t> emptyCells;  // under meshLock: the space << 32 | CellKey of cells with no landscape (Prune)
        std::unordered_map<std::uint64_t, float> landLow;  // ...and, of those with any, the lowest point of it (the distant land's and their own)
        void                              SetBall(std::uint32_t a_slot);

        void DecodeWorker()
        {
            for (;;) {
                DecodeJob job;
                {
                    std::unique_lock guard(workLock);
                    workWake.wait(guard, [] { return !workQueue.empty(); });
                    job = std::move(const_cast<DecodeJob&>(workQueue.top()));  // off the queue at once (its distance stays: the order holds)
                    workQueue.pop();
                    if (job.generation != workGeneration) {
                        workDone.push_back({ job.key, std::move(job.keep), {}, false, job.generation, job.read, job.grass, {} });  // let go on the main thread
                        continue;
                    }
                }
                Decoded    out{ job.key, std::move(job.keep), {}, false, job.generation, job.read, job.grass, {} };
                const auto name = out.keep ? out.keep->name.c_str() : "";
                if (job.read) {
                    out.ok = DecodeRead(name, job, out.geo);
                } else {
                    out.ok = Decode(name, job.data, job.stride, job.vertexCount, job.full, job.indices ? job.indices : job.ownIndices.data(), job.triangleCount, job.world, job.bound, out.geo, false, true);
                }
                if (out.ok && (job.kind == kTrees || job.kind == kPlants)) {
                    // up in the space the vertices are in
                    const auto&   m = job.world.rotate.entry[2];
                    const float   up[3]{ job.read ? 0.0f : m[0], job.read ? 0.0f : m[1], job.read ? 1.0f : m[2] };
                    Foliage::Mesh simple;
                    out.ok = Foliage::Hull(out.geo.verts, out.geo.indices, up, job.kind == kTrees ? 6 : 3, simple);
                    Finish(std::move(simple), out.geo);
                }
                if (job.kind == kLand && !out.ok && out.geo.maxX > out.geo.minX && out.geo.maxZ - out.geo.minZ < 1.0f) {
                    // a cell without landscape: the flat placeholder the game puts there (DecodeRead), at whatever height
                    out.geo.empty.push_back(CellKey(static_cast<std::int32_t>(std::floor(job.bound.center.x / 4096.0f)), static_cast<std::int32_t>(std::floor(job.bound.center.y / 4096.0f))));
                } else if (out.ok && job.kind == kLand) {
                    Prune(out.geo);
                } else if (out.ok && job.distantPart && job.kind == kObjects) {
                    SortByCell(out.geo, [&](const RE::NiPoint3& a_p) { return job.read ? a_p : job.world * a_p; });
                }
                if (out.ok && job.grass && job.ground) {
                    Foliage::Mesh tufts;
                    const auto split = Foliage::Tufts(out.geo.verts, out.geo.indices, *job.ground, tufts);
                    Finish(std::move(tufts), out.tufts);
                    out.tufts.split = static_cast<std::uint32_t>(split);
                    ++(out.tufts.triangles > 0 ? grassy : bare);
                }
                std::scoped_lock guard(workLock);
                workDone.push_back(std::move(out));
            }
        }

        void StartWorker()
        {
            static std::once_flag once;
            std::call_once(once, [] { std::thread(DecodeWorker).detach(); });
        }

        // the decoded models in. Main thread, or (a_drawing) the render thread, meshLock held: the shapes are then let go on
        // the main thread later
        void TakeDecoded(bool a_drawing = false)
        {
            std::vector<Decoded> done;
            std::uint64_t        generation = 0;
            {
                std::scoped_lock guard(workLock);
                done.swap(workDone);
                generation = workGeneration;
            }
            if (done.empty()) {
                return;
            }
            std::unique_lock guard(meshLock, std::defer_lock);
            if (!a_drawing) {
                guard.lock();
            }
            for (auto& d : done) {
                if (d.read && d.generation == generation) {
                    ++(d.ok && d.geo.triangles > 0 ? gpuRead : gpuFailed);
                }
                if (const auto g = d.grass && d.generation == generation ? models.find(d.grass) : models.end(); g != models.end() && g->second->state == kDecoding) {
                    auto& m = *g->second;
                    m.state = d.tufts.triangles > 0 ? kReady : kFailed;  // none grow here
                    if (m.state == kReady) {
                        m.split = d.tufts.split;
                        m.geo = std::move(d.tufts);
                        m.triangles = m.geo.triangles;
                        toUpload.push_back(d.grass);
                    }
                }
                const auto it = models.find(d.key);
                if (d.generation != generation || it == models.end() || it->second->state != kDecoding) {
                    continue;  // dropped meanwhile
                }
                auto& m = *it->second;
                for (const auto cell : d.geo.empty) {
                    emptyCells.insert(static_cast<std::uint64_t>(mapSpace) << 32 | cell);
                }
                for (const auto& [cell, z] : d.geo.low) {
                    auto& lowest = landLow.try_emplace(static_cast<std::uint64_t>(mapSpace) << 32 | cell, z).first->second;
                    lowest = std::min(lowest, z);
                }
                if (d.ok && d.geo.triangles > 0) {
                    m.extent[0] = d.geo.minX, m.extent[1] = d.geo.minY, m.extent[2] = d.geo.minZ;
                    m.extent[3] = d.geo.maxX, m.extent[4] = d.geo.maxY, m.extent[5] = d.geo.maxZ;
                    m.swapped = d.geo.swapped;
                    m.ranges = std::move(d.geo.ranges);
                    m.from = d.keep ? d.keep->name.c_str() : "";
                    m.geo = std::move(d.geo);
                    m.triangles = m.geo.triangles;
                    m.state = kReady;
                    toUpload.push_back(d.key);
                    for (const auto slot : m.placed) {
                        SetBall(slot);
                    }
                } else {
                    m.state = kFailed;
                    static int logs = 0;
                    if (Settings::Map().debugLog && logs < 30) {
                        ++logs;
                        logger::info("map 3d: '{}' (kind {}) left out: {}", d.keep ? d.keep->name.c_str() : "", m.kind, !d.geo.empty.empty() ? "a cell the game has no landscape for" : d.ok ? "no triangles" : "its data made no sense, or too little of it for a shape");
                    }
                }
            }
            if (a_drawing) {
                for (auto& d : done) {
                    graveyard.push_back(std::move(d.keep));
                }
            }
            ++geometryVersion;
        }  // the shapes held go with done

        // ---- placing: a shape's model (made when new) and an instance of it
        struct Placed
        {
            Model* model = nullptr;
            bool   world = false;  // read back from the GPU: already in world space
        };

        // main thread, under meshLock: a skinned mesh's model, as it is at rest, in its skin's space
        Placed SkinModel(RE::BSTriShape* a_shape, int a_kind, float a_distance)
        {
            const auto skin = a_shape->GetGeometryRuntimeData().skinInstance.get();
            const auto buffer = HasSkin(skin) ? SkinBuffer(skin) : nullptr;
            if (!buffer) {
                return {};
            }
            const auto& parts = *skin->skinPartition;
            const auto  desc = std::bit_cast<std::uint64_t>(buffer->vertexDesc) ? buffer->vertexDesc : parts.partitions[0].vertexDesc;
            const auto  stride = static_cast<std::uint32_t>(std::bit_cast<std::uint64_t>(desc) & 0xF) * 4;
            std::uint32_t triangles = 0;
            bool          shared = true;
            for (std::uint32_t i = 0; i < parts.numPartitions; ++i) {
                const auto b = parts.partitions[i].buffData;
                shared = shared && b && b->vertexBuffer == buffer->vertexBuffer && b->rawVertexData == buffer->rawVertexData;
            }
            const std::uint32_t used = shared ? parts.numPartitions : 1;
            const std::uint32_t vertices = shared && parts.vertexCount ? parts.vertexCount : parts.partitions[0].vertices;
            for (std::uint32_t i = 0; i < used; ++i) {
                triangles += parts.partitions[i].triangles;
            }
            if (stride < 12 || vertices < 3 || vertices > 65536 || triangles == 0 || triangles > 500'000) {
                return {};
            }
            std::uint64_t h = Mix(std::hash<std::string_view>{}(a_shape->name.c_str()) ^ vertices);
            h = Mix(Mix(Mix(h ^ triangles) ^ std::bit_cast<std::uint64_t>(desc)) ^ static_cast<std::uint64_t>(a_kind + 100));
            if (buffer->rawVertexData) {
                for (std::uint32_t v = 0; v < vertices; v += std::max<std::uint32_t>(1, vertices / 16)) {
                    std::uint64_t word = 0;
                    std::memcpy(&word, buffer->rawVertexData + static_cast<std::size_t>(v) * stride, 8);
                    h = Mix(h ^ word);
                }
                if (const auto it = models.find(h | 1); it != models.end()) {
                    return { it->second.get(), false };
                }
            }
            std::vector<std::uint16_t> indices;
            indices.reserve(static_cast<std::size_t>(triangles) * 3);
            for (std::uint32_t i = 0; i < used; ++i) {
                const auto& p = parts.partitions[i];
                const auto  from = p.buffData && p.buffData->rawIndexData ? p.buffData->rawIndexData : p.triList;
                if (from) {
                    indices.insert(indices.end(), from, from + static_cast<std::size_t>(p.triangles) * 3);
                }
            }
            triangles = static_cast<std::uint32_t>(indices.size() / 3);
            if (triangles == 0) {
                return {};
            }
            auto m = std::make_unique<Model>();
            m->kind = a_kind;
            m->triangles = triangles;
            ++perf.models;
            ++live.models;
            if (!buffer->rawVertexData) {
                // read back from the GPU, in world space
                GpuJob job;
                if (!SkinPlace(skin, 0, job.world)) {
                    return {};
                }
                m->key = job.key = (Mix(++gpuSerial) << 1) | 2;
                job.keep.reset(a_shape);
                job.bound = a_shape->worldBound;
                job.bound.radius = job.bound.radius * 1.2f + 20.0f;  // its bones' bound: a rough one
                job.stride = stride;
                job.vertexCount = vertices;
                job.triangleCount = triangles;
                job.full = desc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC);
                job.kind = a_kind;
                job.distance = a_distance;
                job.vb = BufferRef(reinterpret_cast<ID3D11Buffer*>(buffer->vertexBuffer));
                job.rawIndices = std::move(indices);
                jobs.push_back(std::move(job));
                const auto key = m->key;
                return { models.emplace(key, std::move(m)).first->second.get(), true };
            }
            // which way its numbers are written, and which bone puts it where the game says it stands
            DecodeJob job;
            bool      found = false;
            const std::uint32_t step = std::max<std::uint32_t>(1, vertices / 512);
            for (std::uint32_t bone = 0; bone < std::min<std::uint32_t>(skin->skinData->GetBoneCount(), 6) && !found; ++bone) {
                RE::NiTransform world;
                if (!SkinPlace(skin, bone, world)) {
                    continue;
                }
                for (const bool full : { true, false }) {
                    const auto&   b = a_shape->worldBound;
                    std::uint32_t total = 0, inside = 0;
                    RE::NiPoint3  lo{ FLT_MAX, FLT_MAX, FLT_MAX }, hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
                    for (std::uint32_t v = 0; v < vertices; v += step) {
                        const auto p = world * ReadPosition(buffer->rawVertexData + static_cast<std::size_t>(v) * stride, full);
                        ++total;
                        if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) && p.GetDistance(b.center) <= b.radius * 1.3f + 30.0f) {
                            ++inside;
                            lo = { std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z) };
                            hi = { std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z) };
                        }
                    }
                    if (inside < total * 9 / 10 || std::max({ hi.x - lo.x, hi.y - lo.y, hi.z - lo.z }) < b.radius * 0.3f) {
                        continue;
                    }
                    // the true bound: what Decode checks the vertices against
                    job.bound.center = (lo + hi) * 0.5f;
                    job.bound.radius = 0.0f;
                    for (std::uint32_t v = 0; v < vertices; ++v) {
                        const auto d = (world * ReadPosition(buffer->rawVertexData + static_cast<std::size_t>(v) * stride, full)).GetDistance(job.bound.center);
                        if (d <= b.radius * 3.0f) {
                            job.bound.radius = std::max(job.bound.radius, d);
                        }
                    }
                    job.full = full;
                    job.world = world;
                    m->bone = bone;
                    found = true;
                    break;
                }
            }
            m->key = job.key = h | 1;
            if (!found) {
                m->state = kFailed;  // remembered: not looked at again each time
                if (Settings::Map().debugLog && skinLogs < 20) {
                    ++skinLogs;
                    logger::info("map 3d: skinned '{}' ({} verts, {} tris, stride {}, {} bones) fits its bound by none of its bones - left out", a_shape->name.c_str(), vertices, triangles,
                        stride, skin->skinData->GetBoneCount());
                }
                return { models.emplace(m->key, std::move(m)).first->second.get(), false };
            }
            job.keep.reset(a_shape);
            job.data = buffer->rawVertexData;
            job.stride = stride;
            job.vertexCount = vertices;
            job.triangleCount = triangles;
            job.kind = a_kind;
            job.distance = a_distance;
            job.ownIndices = std::move(indices);
            {
                std::scoped_lock guard(workLock);
                job.generation = workGeneration;
                workQueue.push(std::move(job));
            }
            workWake.notify_one();
            const auto key = m->key;
            return { models.emplace(key, std::move(m)).first->second.get(), false };
        }

        // main thread, under meshLock
        Placed ModelFor(RE::BSTriShape* a_shape, int a_kind, float a_distance, bool a_far = false)
        {
            const auto& rd = a_shape->GetGeometryRuntimeData();
            if (rd.skinInstance) {
                return SkinModel(a_shape, a_kind, a_distance);
            }
            const auto  data = rd.rendererData;
            const auto& counts = a_shape->GetTrishapeRuntimeData();
            const auto  stride = static_cast<std::uint32_t>(std::bit_cast<std::uint64_t>(rd.vertexDesc) & 0xF) * 4;
            const bool  noCounts = counts.vertexCount == 0 || counts.triangleCount == 0;  // a multi-part shape: the counts come from its GPU buffers
            if (!data || stride < 8 || (noCounts && (!data->vertexBuffer || !data->indexBuffer))) {
                return {};
            }
            const bool full = rd.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC);
            // its copy in memory: decoded on the worker into a shared model - checked here first (cheap), data that
            // fits its bound neither way is read back from the GPU instead
            if (!noCounts && (a_kind == kObjects || a_kind == kTrees || a_kind == kPlants) && data->rawVertexData && data->rawIndexData) {
                const auto key = ModelKey(a_shape, a_kind);
                if (const auto it = models.find(key); it != models.end()) {
                    return { it->second.get(), false };
                }
                // some of its vertices first (a big mesh whole takes a good part of a millisecond), all only when those do not say
                const auto fits = [&](bool a_full, std::uint32_t a_most) {
                    return Measure(data->rawVertexData, stride, counts.vertexCount, a_full, a_shape->world, a_shape->worldBound, a_most).Good();
                };
                if (fits(full, 512) || fits(!full, 512) || (counts.vertexCount > 512 && (fits(full, 65536) || fits(!full, 65536)))) {
                    auto m = std::make_unique<Model>();
                    m->key = key;
                    m->kind = a_kind;
                    m->triangles = counts.triangleCount;
                    DecodeJob job;
                    job.key = key;
                    job.keep.reset(a_shape);
                    job.data = data->rawVertexData;
                    job.indices = data->rawIndexData;
                    job.stride = stride;
                    job.vertexCount = counts.vertexCount;
                    job.triangleCount = counts.triangleCount;
                    job.full = full;
                    job.world = a_shape->world;
                    job.bound = a_shape->worldBound;
                    job.kind = a_kind;
                    job.distance = a_distance;
            job.distantPart = a_far;
                    {
                        std::scoped_lock guard(workLock);
                        job.generation = workGeneration;
                        workQueue.push(std::move(job));
                    }
                    workWake.notify_one();
                    ++perf.models;
                    ++live.models;
                    return { models.emplace(key, std::move(m)).first->second.get(), false };
                }
            }
            if (!data->vertexBuffer || (!data->indexBuffer && !data->rawIndexData)) {
                return {};
            }
            // a model of its own, read back from the GPU in world space
            auto m = std::make_unique<Model>();
            m->key = (Mix(++gpuSerial) << 1) | 2;
            m->kind = a_kind;
            m->triangles = counts.triangleCount;
            GpuJob job;
            job.key = m->key;
            job.keep.reset(a_shape);
            job.world = a_shape->world;
            job.bound = a_shape->worldBound;
            job.stride = stride;
            job.vertexCount = counts.vertexCount;
            job.triangleCount = counts.triangleCount;
            job.full = full;
            job.kind = a_kind;
            job.distance = a_distance;
            job.distantPart = a_far;
            job.vb = BufferRef(reinterpret_cast<ID3D11Buffer*>(data->vertexBuffer));
            if (!noCounts && data->rawIndexData) {
                job.rawIndices.assign(data->rawIndexData, data->rawIndexData + static_cast<std::size_t>(counts.triangleCount) * 3);
            } else {
                job.ib = BufferRef(reinterpret_cast<ID3D11Buffer*>(data->indexBuffer));
            }
            jobs.push_back(std::move(job));
            ++perf.models;
            ++live.models;
            const auto key = m->key;
            return { models.emplace(key, std::move(m)).first->second.get(), true };
        }

        constexpr RE::FormID kLodLandOwner = 0xFE7FFF01;  // (kLodLand below)
        std::uint64_t Put(Instance a_in);

        // main thread, under meshLock: a shape's model placed
        std::uint64_t Place(const Placed& a_p, RE::BSTriShape* a_shape, RE::FormID a_owner, RE::FormID a_space)
        {
            Instance in;
            in.model = a_p.model;
            in.baked = a_p.world;
            a_p.model->lastUsed = pass;
            if (a_p.world) {
                in.row[0][0] = in.row[1][1] = in.row[2][2] = 1.0f;
            } else {
                const auto t = PlaceOf(a_shape, a_p.model->bone);
                for (int i = 0; i < 3; ++i) {
                    for (int j = 0; j < 3; ++j) {
                        in.row[i][j] = t.rotate.entry[i][j] * t.scale;
                    }
                }
                in.row[0][3] = t.translate.x;
                in.row[1][3] = t.translate.y;
                in.row[2][3] = t.translate.z;
            }
            const auto& b = a_shape->worldBound;
            in.box[0] = b.center.x - b.radius;
            in.box[1] = b.center.y - b.radius;
            in.box[2] = b.center.z - b.radius;
            in.box[3] = b.center.x + b.radius;
            in.box[4] = b.center.y + b.radius;
            in.box[5] = b.center.z + b.radius;
            in.owner = a_owner;
            in.space = a_space;
            in.triangles = a_p.model->triangles;
            if (a_p.model->kind == kTrees || a_p.model->kind == kPlants) {
                in.tint = LeafTint(OwnerOf(a_shape), a_shape->GetGeometryRuntimeData().shaderProperty.get());
            } else if (a_p.model->kind == kObjects) {
                if (a_owner == kLodLandOwner) {
                    in.tint = kRock;  // far off: mountains nearly all of it (and their textures one big sheet)
                } else {
                    if (a_p.model->material < 0) {
                        a_p.model->material = MaterialOf(a_shape->GetGeometryRuntimeData().shaderProperty.get());
                    }
                    in.tint = static_cast<std::uint8_t>(a_p.model->material);
                }
            }
            return Put(in);
        }

        // main thread, under meshLock: an instance onto the map
        std::uint64_t Put(Instance a_in)
        {
            auto& in = a_in;
            in.serial = ++instanceSerial;
            std::uint32_t slot;
            if (freeSlots.empty()) {
                slot = static_cast<std::uint32_t>(instances.size());
                instances.push_back(in);
            } else {
                slot = freeSlots.back();
                freeSlots.pop_back();
                instances[slot] = in;
            }
            SetBall(slot);
            in.model->placed.push_back(slot);
            if (in.model->state == kReady && !in.model->up) {
                toUpload.push_back(in.model->key);  // decoded once, but nothing showed it then
            }
            return (static_cast<std::uint64_t>(in.serial) << 32) | slot;
        }

        // main thread, under meshLock
        void Unplace(std::uint64_t a_handle)
        {
            const auto in = InstanceAt(a_handle);
            if (!in) {
                return;
            }
            const auto slot = static_cast<std::uint32_t>(a_handle & 0xFFFFFFFF);
            auto&      placed = in->model->placed;
            if (const auto it = std::ranges::find(placed, slot); it != placed.end()) {
                *it = placed.back();
                placed.pop_back();
            }
            in->model->lastUsed = pass;
            *in = {};
            SetBall(slot);
            freeSlots.push_back(slot);
        }

        // under meshLock: a model the pictures can draw now (or never will: nothing to wait for)
        bool Drawable(const Model* a_m)
        {
            return a_m->state == kFailed || a_m->up;
        }

        // a placed thing taken again (a reference's 3D loaded anew, a landscape block swapped) that was on the map
        // already does not fade in again: an old instance of the same model at the same place hands its time on
        void Inherit(const std::vector<std::uint64_t>& a_new, const std::vector<std::uint64_t>& a_old)  // under meshLock
        {
            for (const auto n : a_new) {
                auto& in = *InstanceAt(n);
                for (const auto o : a_old) {
                    const auto oldIn = InstanceAt(o);
                    if (!oldIn || oldIn->shownAt <= 0.0f || oldIn->model != in.model) {
                        continue;
                    }
                    const auto& old = *oldIn;
                    if (std::abs(old.row[0][3] - in.row[0][3]) < 1.0f && std::abs(old.row[1][3] - in.row[1][3]) < 1.0f && std::abs(old.row[2][3] - in.row[2][3]) < 1.0f) {
                        in.shownAt = old.shownAt;
                        break;
                    }
                }
            }
        }

        // ---- references: each one's meshes taken when its 3D comes in or changes - a cheap look at its tree (which
        // nodes and shapes, hidden or not, a switch's choice) says whether anything did
        std::uint64_t TreeHash(RE::NiAVObject* a_obj, int a_depth = 0)
        {
            if (!a_obj || a_depth > 64) {
                return 0;
            }
            std::uint64_t h = reinterpret_cast<std::uintptr_t>(a_obj);
            if (a_obj->GetFlags().any(RE::NiAVObject::Flag::kNotVisible) || Hidden(a_obj)) {
                return Mix(h ^ 1);
            }
            if (const auto node = a_obj->AsNode()) {
                if (const auto sw = netimmerse_cast<RE::NiSwitchNode*>(node)) {
                    h = Mix(h ^ static_cast<std::uint64_t>(SwitchIndex(sw) + 7));
                }
                for (const auto& child : Kids(node)) {
                    h = Mix(h + TreeHash(child.get(), a_depth + 1));
                }
                return h;
            }
            return Mix(h);
        }

        // what is never on the map: characters, markers and primitives, loose items and whatever the game made at
        // runtime (they come and go)
        bool NeverOnMap(RE::TESObjectREFR* a_ref)
        {
            if (a_ref->Is(RE::FormType::ActorCharacter) || a_ref->IsDynamicForm() || a_ref->extraList.HasType<RE::ExtraPrimitive>()) {
                return true;
            }
            const auto base = a_ref->GetBaseObject();
            return !base || base->IsMarker() || (!allShown && IsLooseItem(base)) || IsBackdrop(ModelOf(a_ref) ? ModelOf(a_ref) : "");
        }

        struct RefRec
        {
            RE::NiAVObject*            root = nullptr;
            std::uint64_t              hash = 0;
            std::vector<std::uint64_t> placed;
            std::vector<std::uint64_t> leaving;  // the instances it had, on the map until the new ones can be drawn
            std::vector<RE::BSTriShape*> shapes;  // placed[i] came from shapes[i] (alive while the tree hashes the same)
            std::vector<RE::NiTransform> worlds;  // ...where it was then
            RE::FormID                   square = 0;  // outside: the cell it stands in (ExteriorId), by its place - a persistent one's too
        };
        std::unordered_map<RE::FormID, RefRec> refRecs;   // main thread
        std::unordered_set<RE::FormID>         refsLeaving; // ...those with old instances still up

        void ForgetRef(RE::FormID a_id)
        {
            const auto it = refRecs.find(a_id);
            if (it == refRecs.end()) {
                return;
            }
            {
                std::scoped_lock guard(meshLock);
                for (const auto i : it->second.placed) {
                    Unplace(i);
                }
                for (const auto i : it->second.leaving) {
                    Unplace(i);
                }
            }
            refRecs.erase(it);
            refsLeaving.erase(a_id);
            ++geometryVersion;
        }

        // main thread: the detailed log's own work inside the gathering, kept out of what the map takes
        double asideMs = 0.0;
        struct Aside
        {
            std::chrono::steady_clock::time_point from = std::chrono::steady_clock::now();
            ~Aside() { asideMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(); }
        };

        // the detailed log: for a reference not all of whose meshes made it onto the map (or a big one: a building), once
        // per model - what each mesh is and why it was left out
        std::unordered_set<std::string> diagnosed;

        void CountMeshes(RE::NiAVObject* a_obj, int& a_count, int a_depth = 0)
        {
            if (!a_obj || a_depth > 64) {
                return;
            }
            if (const auto node = a_obj->AsNode()) {
                for (const auto& child : Kids(node)) {
                    CountMeshes(child.get(), a_count, a_depth + 1);
                }
            } else if (a_obj->AsGeometry()) {
                ++a_count;
            }
        }

        void ListMeshes(RE::NiAVObject* a_obj, std::string& a_out, int a_depth = 0)
        {
            if (!a_obj || a_depth > 64) {
                return;
            }
            const auto flags = a_obj->GetFlags().underlying();
            if (const auto node = a_obj->AsNode()) {
                a_out += std::format("\n    node '{}' flags {:08X}{}", a_obj->name.c_str(), flags, a_obj->GetUserData() ? " (a reference)" : "");
                for (const auto& child : Kids(node)) {
                    ListMeshes(child.get(), a_out, a_depth + 1);
                }
                return;
            }
            const auto geom = a_obj->AsGeometry();
            if (!geom) {
                return;
            }
            const auto tri = geom->AsTriShape();
            const auto& rd = geom->GetGeometryRuntimeData();
            const auto  data = rd.rendererData;
            std::string what = std::format("\n    mesh '{}' flags {:08X} r {:.0f}", a_obj->name.c_str(), flags, a_obj->worldBound.radius);
            if (!tri) {
                what += " - not a tri shape";
            } else {
                const auto& c = tri->GetTrishapeRuntimeData();
                const auto  stride = static_cast<std::uint32_t>(std::bit_cast<std::uint64_t>(rd.vertexDesc) & 0xF) * 4;
                what += std::format(" verts {} tris {} stride {} data {} indices {} vb {} skin {} shader {} alpha {}", c.vertexCount, c.triangleCount, stride,
                    data && data->rawVertexData ? "yes" : "no", data && data->rawIndexData ? "yes" : "no", data && data->vertexBuffer ? "yes" : "no", rd.skinInstance ? "yes" : "no",
                    rd.shaderProperty ? "yes" : "none", rd.alphaProperty ? (rd.alphaProperty->GetAlphaBlending() ? "blend" : rd.alphaProperty->GetAlphaTesting() ? "test" : "off") : "none");
                if (data && data->rawVertexData && c.vertexCount && stride >= 8) {
                    const bool full = rd.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC);
                    const auto f = Measure(data->rawVertexData, stride, c.vertexCount, full, tri->world, tri->worldBound);
                    const auto o = Measure(data->rawVertexData, stride, c.vertexCount, !full, tri->world, tri->worldBound);
                    what += std::format(" fit {}: inside {:.2f} cover {:.2f} spread {:.2f}, other: inside {:.2f} cover {:.2f} spread {:.2f}", full ? "float" : "half", f.inside,
                        f.cover, f.spread, o.inside, o.cover, o.spread);
                }
            }
            a_out += what;
        }

        void Diagnose(RE::TESObjectREFR* a_ref, RE::NiAVObject* a_root, std::size_t a_taken, std::size_t a_placed, const CollectStats& a_left)
        {
            int meshes = 0;
            CountMeshes(a_root, meshes);
            const bool big = a_root->worldBound.radius > 1500.0f;
            if ((a_placed >= static_cast<std::size_t>(meshes) && !big) || diagnosed.size() >= 300) {
                return;
            }
            const auto path = ModelOf(a_ref);
            const std::string key = path ? path : std::format("{:08X}", a_ref->GetFormID());
            if (!diagnosed.insert(key).second) {
                return;
            }
            std::string list;
            ListMeshes(a_root, list);
            std::string                  trace;
            std::vector<RE::BSTriShape*> again;
            const auto                   stats = collectStats;
            collectTrace = &trace;
            Collect(a_root, again, 0);
            collectTrace = nullptr;
            collectStats = stats;
            list += "\n    collected again, step by step:" + trace;
            logger::info("map 3d: '{}' ({:08X}, r {:.0f}): {} meshes, {} taken, {} placed - left out: hidden {}, filtered {}, tiny {}, foliage {}, shader {}, other {}, "
                         "markers {}, items {}, actors {}{}",
                key, a_ref->GetFormID(), a_root->worldBound.radius, meshes, a_taken, a_placed, a_left.hidden, a_left.filtered, a_left.tiny, a_left.foliage, a_left.shader,
                a_left.other, a_left.markers, a_left.items, a_left.actors, list);
        }

        // a shape moved from where it was (a door swung, a gate let down): more than a hair
        bool Moved(const RE::NiTransform& a_was, const RE::NiTransform& a_now)
        {
            if (std::abs(a_was.translate.x - a_now.translate.x) > 0.5f || std::abs(a_was.translate.y - a_now.translate.y) > 0.5f ||
                std::abs(a_was.translate.z - a_now.translate.z) > 0.5f || std::abs(a_was.scale - a_now.scale) > 0.001f) {
                return true;
            }
            for (int i = 0; i < 3; ++i) {
                for (int j = 0; j < 3; ++j) {
                    if (std::abs(a_was.rotate.entry[i][j] - a_now.rotate.entry[i][j]) > 0.002f) {
                        return true;
                    }
                }
            }
            return false;
        }

        // under meshLock: the instances of a reference whose tree is unchanged follow its shapes where they moved - its
        // place written anew, nothing taken again (false: one baked in world space moved, or one is gone: it is taken again)
        bool Follow(RefRec& a_rec, bool& a_moved)
        {
            for (std::size_t k = 0; k < a_rec.placed.size(); ++k) {
                const auto in = InstanceAt(a_rec.placed[k]);
                if (!in) {
                    return false;  // gone from the map by some other way: taken again, never left missing
                }
                if (k >= a_rec.shapes.size()) {
                    continue;
                }
                const auto shape = a_rec.shapes[k];
                if (!Moved(a_rec.worlds[k], shape->world)) {
                    continue;
                }
                if (in->baked) {
                    return false;
                }
                a_rec.worlds[k] = shape->world;
                const auto t = PlaceOf(shape, in->model->bone);
                for (int i = 0; i < 3; ++i) {
                    for (int j = 0; j < 3; ++j) {
                        in->row[i][j] = t.rotate.entry[i][j] * t.scale;
                    }
                }
                in->row[0][3] = t.translate.x;
                in->row[1][3] = t.translate.y;
                in->row[2][3] = t.translate.z;
                const auto& b = shape->worldBound;
                in->box[0] = b.center.x - b.radius;
                in->box[1] = b.center.y - b.radius;
                in->box[2] = b.center.z - b.radius;
                in->box[3] = b.center.x + b.radius;
                in->box[4] = b.center.y + b.radius;
                in->box[5] = b.center.z + b.radius;
                SetBall(static_cast<std::uint32_t>(a_rec.placed[k] & 0xFFFFFFFF));
                a_moved = true;
            }
            return true;
        }

        // main thread: a reference looked at - taken again when its 3D changed, moved along when it moved, let go when
        // it is switched off; its 3D merely unloaded it stays until its cell leaves the map (LeaveCells). True: something changed
        bool TakeRef(RE::TESObjectREFR* a_ref, RE::FormID a_space, const RE::NiPoint3& a_player)
        {
            const auto id = a_ref->GetFormID();
            if (NeverOnMap(a_ref) || a_ref->IsDisabled() || a_ref->IsDeleted() || a_ref->IsMarkedForDeletion()) {
                const bool had = refRecs.contains(id);
                ForgetRef(id);
                return had;
            }
            const auto root = a_ref->Get3D();
            const auto rec = refRecs.find(id);
            if (!root) {
                return false;
            }
            const auto hash = TreeHash(root);
            if (rec != refRecs.end() && rec->second.root == root && rec->second.hash == hash) {
                bool moved = false;
                bool kept;
                {
                    std::scoped_lock guard(meshLock);
                    kept = Follow(rec->second, moved);
                }
                if (kept) {
                    if (moved) {
                        ++geometryVersion;
                    }
                    return moved;
                }
            }
            std::vector<RE::BSTriShape*> shapes;
            collectStats = {};
            Collect(root, shapes, 0);
            const auto                 left = collectStats;
            const float                distance = a_ref->GetPosition().GetDistance(a_player);
            std::vector<std::uint64_t>   placed;
            std::vector<RE::BSTriShape*> from;
            std::vector<RE::NiTransform> worlds;
            auto&                        r = refRecs[id];
            {
                std::scoped_lock guard(meshLock);
                for (const auto shape : shapes) {
                    if (const auto p = ModelFor(shape, KindOf(shape), distance); p.model) {
                        placed.push_back(Place(p, shape, id, a_space));
                        from.push_back(shape);
                        worlds.push_back(shape->world);
                    }
                }
                Inherit(placed, r.placed);
                // what it had stays up until the new instances can be drawn (a mesh read back from the GPU takes a few
                // frames: no blink meanwhile); an older set still waiting goes now
                for (const auto i : r.leaving) {
                    Unplace(i);
                }
                r.leaving = std::move(r.placed);
                if (!r.leaving.empty()) {
                    refsLeaving.insert(id);
                }
            }
            if (Settings::Map().debugLog) {
                const Aside aside;
                Diagnose(a_ref, root, shapes.size(), placed.size(), left);
            }
            r.root = root;
            r.hash = hash;
            const auto at = a_ref->GetPosition();
            r.square = ExteriorId(static_cast<std::int32_t>(std::floor(at.x / kCellSize)), static_cast<std::int32_t>(std::floor(at.y / kCellSize)));
            r.placed = std::move(placed);
            r.shapes = std::move(from);
            r.worlds = std::move(worlds);
            ++perf.refs;
            ++live.refs;
            ++geometryVersion;
            return true;
        }

        // ---- a cell's own shapes, no reference's: the landscape, water planes and a few others. Taken by part (the
        // landscape by its block and place); a part gone leaves only once the new ones are read, so the ground never
        // shows a hole while a block is swapped for another
        // the game's distant land and water (its LOD, what it draws past the loaded cells): a stand-in ground under what is
        // seen far off - big rocks and buildings load in further than the cells round them. Drawn where no cell's own
        // landscape is yet; that one fades in over it as its cell comes
        constexpr RE::FormID kLodLand = kLodLandOwner, kLodWater = 0xFE7FFF02;  // their owners (no form has these)
        // the water of the loaded cells, all of it as one: every plane the game's water system holds. Not by cell: it puts
        // planes in, joins them and swaps them for others at its own time, with no word to the cell they lie in
        constexpr RE::FormID kOwnWater = 0xFE7FFF03;
        constexpr RE::FormID kLodTrees = 0xFE7FFF04;  // the game's distant trees, a model a block

        void SetBall(std::uint32_t a_slot)
        {
            if (balls.size() < instances.size()) {
                balls.resize(instances.size());
            }
            const auto& in = instances[a_slot];
            auto&       b = balls[a_slot];
            if (!in.model) {
                b = {};
                return;
            }
            b = { (in.box[0] + in.box[3]) * 0.5f, (in.box[1] + in.box[4]) * 0.5f, (in.box[2] + in.box[5]) * 0.5f, std::max((in.box[3] - in.box[0]) * 0.5f, 0.0f), in.space,
                static_cast<std::uint32_t>(in.model->kind), in.owner == kLodLand || in.owner == kLodWater || in.owner == kLodTrees };
            // read: round what it really is, not the bound its shape had when it came in (the game may not have worked it out
            // by then - a roof was gone from the picture while part of it still lay there)
            if (const auto& e = in.model->extent; in.model->state == kReady && e[3] > e[0]) {
                const float mid[3]{ (e[0] + e[3]) * 0.5f, (e[1] + e[4]) * 0.5f, (e[2] + e[5]) * 0.5f };
                const auto  at = [&](int a_i) { return in.row[a_i][0] * mid[0] + in.row[a_i][1] * mid[1] + in.row[a_i][2] * mid[2] + in.row[a_i][3]; };
                const Ball  was = b;
                b.x = at(0), b.y = at(1), b.z = at(2);
                b.r = std::hypot(e[3] - e[0], e[4] - e[1], e[5] - e[2]) * 0.5f * std::hypot(in.row[0][0], in.row[1][0], in.row[2][0]);
                static int logs = 0;
                if (const float off = std::hypot(b.x - was.x, b.y - was.y, b.z - was.z); off > was.r + b.r * 0.2f && logs < 20 && Settings::Map().debugLog) {
                    ++logs;
                    logger::info("map 3d: '{}' of {:08X}: the game's bound (r {:.0f} at {:.0f} {:.0f} {:.0f}) is not where it lies (r {:.0f} at {:.0f} {:.0f} {:.0f})", in.model->from, in.owner, was.r, was.x, was.y, was.z,
                        b.r, b.x, b.y, b.z);
                }
            }
        }

        struct LooseRec
        {
            std::uint64_t                                   hash = 0;
            std::unordered_map<std::uint64_t, std::uint64_t> parts;    // part -> instance
            std::vector<std::uint64_t>                      leaving;  // replaced, until the new parts are in
        };
        std::unordered_map<RE::FormID, LooseRec> looseRecs;  // main thread, by cell

        // the shapes under a cell's tree that belong to no reference (a reference's subtree is skipped whole)
        void CollectLoose(RE::NiAVObject* a_obj, std::vector<RE::BSTriShape*>& a_out, int a_depth)
        {
            if (!a_obj || a_depth > 64 || a_obj->GetUserData()) {
                return;
            }
            const auto node = a_obj->AsNode();
            if (!node) {
                Collect(a_obj, a_out, a_depth);
                return;
            }
            if (a_obj->GetFlags().any(RE::NiAVObject::Flag::kNotVisible) || Hidden(a_obj)) {
                return;
            }
            const auto  sw = netimmerse_cast<RE::NiSwitchNode*>(node);
            const auto& children = Kids(node);
            std::int32_t slot = -1;  // every slot (see Collect)
            for (const auto& child : children) {
                ++slot;
                if (child && (!sw || slot == SwitchIndex(sw))) {
                    CollectLoose(child.get(), a_out, a_depth + 1);
                }
            }
        }

        std::uint64_t LooseHash(RE::NiAVObject* a_obj, int a_depth)
        {
            if (!a_obj || a_depth > 64 || a_obj->GetUserData()) {
                return 0;
            }
            std::uint64_t h = reinterpret_cast<std::uintptr_t>(a_obj);
            if (a_obj->GetFlags().any(RE::NiAVObject::Flag::kNotVisible) || Hidden(a_obj)) {
                return Mix(h ^ 1);
            }
            if (const auto node = a_obj->AsNode()) {
                if (const auto sw = netimmerse_cast<RE::NiSwitchNode*>(node)) {
                    h = Mix(h ^ static_cast<std::uint64_t>(SwitchIndex(sw) + 7));
                }
                for (const auto& child : Kids(node)) {
                    h = Mix(h + LooseHash(child.get(), a_depth + 1));
                }
            }
            return Mix(h);
        }

        // a loose shape's part: the landscape by its block and place, anything else by its name, counts and place
        std::uint64_t PartKey(RE::BSTriShape* a_shape)
        {
            const auto& c = a_shape->worldBound.center;
            if (IsWaterShape(a_shape)) {
                // the planes are all alike: told apart by their height and size too
                const auto tall = static_cast<std::uint32_t>(static_cast<std::int32_t>(std::floor(c.z / 4.0f)));
                const auto wide = static_cast<std::uint32_t>(a_shape->worldBound.radius / 16.0f);
                return Mix(Mix(ShapeHash(a_shape) ^ Mix(static_cast<std::uint64_t>(tall) << 32 | wide)) ^
                           Mix(static_cast<std::uint64_t>(static_cast<std::int64_t>(std::floor(c.x / 64.0f))) * 31 + static_cast<std::uint64_t>(static_cast<std::int64_t>(std::floor(c.y / 64.0f)))));
            }
            return Mix(ShapeHash(a_shape) ^ Mix(static_cast<std::uint64_t>(static_cast<std::int64_t>(std::floor(c.x / 64.0f))) * 31 +
                                                static_cast<std::uint64_t>(static_cast<std::int64_t>(std::floor(c.y / 64.0f)))));
        }

        bool IsLodLand(const RE::NiAVObject* a_obj)
        {
            return std::string_view(a_obj->name.c_str()).starts_with("Land");
        }

        // the trees' distant look: the game's tree LOD, DynDOLOD's ("treepassthru" billboards, "objpassthru" 3D trees) -
        // never on the map
        bool IsLodTree(RE::BSGeometry* a_geom)
        {
            std::string name = a_geom->name.c_str();
            std::ranges::transform(name, name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (name.contains("tree") || name.contains("passthru")) {
                return true;
            }
            if (const auto rtti = a_geom->GetRTTI(); rtti && rtti->GetName() && std::string_view(rtti->GetName()).contains("Tree")) {
                return true;
            }
            const auto& rd = a_geom->GetGeometryRuntimeData();
            return rd.shaderProperty && rd.shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTreeAnim);
        }

        // a flat world map's sheets (Flat World Map Framework and the paper maps made for it): put into a distant land
        // block's file for the map menu, high in the sky and wider than the whole world, loaded with the block as the
        // character comes near it - from above they would hide everything. The game names a block's own shapes "Land" (its
        // water hangs elsewhere), a sheet "chunk"; and nothing real is wider than the biggest block (32 cells: a radius
        // of 93000, up to 100000 with mountains on it)
        bool IsMapSheet(const RE::NiAVObject* a_obj)
        {
            return a_obj->worldBound.radius > 120000.0f || std::string_view(a_obj->name.c_str()).starts_with("chunk");
        }

        void CollectLod(RE::NiAVObject* a_obj, std::vector<RE::BSTriShape*>& a_out, bool a_hidden, int a_depth)
        {
            if (!a_obj || a_depth > 64) {
                return;
            }
            const bool off = a_hidden || a_obj->GetFlags().any(RE::NiAVObject::Flag::kHidden, RE::NiAVObject::Flag::kNotVisible);
            if (const auto node = a_obj->AsNode()) {
                for (const auto& child : Kids(node)) {
                    CollectLod(child.get(), a_out, off, a_depth + 1);
                }
                return;
            }
            const auto geom = a_obj->AsGeometry();
            const auto tri = geom ? geom->AsTriShape() : nullptr;
            if (!tri || IsMapSheet(tri)) {
                return;
            }
            if (IsLodLand(tri)) {
                if (tri->worldBound.radius > 0.0f && geom->GetGeometryRuntimeData().rendererData) {
                    a_out.push_back(tri);  // shown or not
                }
            } else if (!off && !IsLodTree(tri)) {
                Collect(tri, a_out, a_depth);
            }
        }

        // every mesh under a water root, shown by the game at the moment or not (it hides water the camera does not see,
        // and the distant water near the character - ours shows it until the cell's own is in)
        void CollectWater(RE::NiAVObject* a_obj, std::vector<RE::BSTriShape*>& a_out, int a_depth)
        {
            if (!a_obj || a_depth > 64) {
                return;
            }
            if (const auto node = a_obj->AsNode()) {
                for (const auto& child : Kids(node)) {
                    CollectWater(child.get(), a_out, a_depth + 1);
                }
                return;
            }
            const auto geom = a_obj->AsGeometry();
            const auto tri = geom ? geom->AsTriShape() : nullptr;
            if (tri && tri->worldBound.radius > 0.0f && geom->GetGeometryRuntimeData().rendererData) {
                a_out.push_back(tri);
            }
        }

        // main thread: where grass grows in a cell - where the ground's texture has grass of its own
        std::shared_ptr<const Foliage::Ground> GroundOf(RE::TESObjectCELL* a_cell)
        {
            const auto land = a_cell->IsInteriorCell() ? nullptr : a_cell->GetRuntimeData().cellLand;
            const auto data = land ? land->loadedData : nullptr;
            if (!data) {
                groundless += a_cell->IsInteriorCell() ? 0 : 1;
                return nullptr;
            }
            const auto grows = [](RE::TESLandTexture* a_t) { return a_t && !a_t->textureGrassList.empty(); };
            // how much of a layer: the numbers' own scale found first (a byte, or a signed one)
            int most = 0;
            for (const auto& quarter : data->percents) {
                for (const auto& point : quarter) {
                    for (const auto p : point) {
                        most = std::max(most, static_cast<int>(static_cast<std::uint8_t>(p)));
                    }
                }
            }
            const float whole = most > 127 ? 255.0f : most > 100 ? 127.0f : 100.0f;
            auto        out = std::make_shared<Foliage::Ground>();
            for (std::size_t q = 0; q < 4; ++q) {
                const bool under = grows(data->defQuadTextures[q]);
                bool       layer[6];
                for (std::size_t l = 0; l < 6; ++l) {
                    layer[l] = grows(data->quadTextures[q][l]);
                }
                for (std::size_t v = 0; v < 289; ++v) {
                    float grass = 0.0f, all = 0.0f;
                    for (std::size_t l = 0; l < 6; ++l) {
                        const float w = data->quadTextures[q][l] ? static_cast<float>(static_cast<std::uint8_t>(data->percents[q][v][l])) / whole : 0.0f;
                        all += w;
                        grass += layer[l] ? w : 0.0f;
                    }
                    grass += under ? std::max(1.0f - all, 0.0f) : 0.0f;
                    out->grows[q][v] = grass > 0.5f ? 1 : 0;
                    out->any = out->any || grass > 0.5f;
                }
            }
            const float water = a_cell->GetExteriorWaterHeight();
            out->water = std::abs(water) < 1.0e6f ? water : -FLT_MAX;
            unGrassed += out->any ? 0 : 1;
            return out->any ? out : nullptr;
        }

        // main thread: loose shapes looked at: a cell's, or (a_root null) the water given
        void TakeLoose(RE::FormID a_cell, RE::NiAVObject* a_root, const std::vector<RE::BSTriShape*>& a_water, RE::FormID a_space, const RE::NiPoint3& a_player, int a_kind = -1, RE::TESObjectCELL* a_ground = nullptr)
        {
            std::uint64_t hash = a_root ? LooseHash(a_root, 0) : 1;
            for (const auto w : a_water) {
                const auto& c = w->worldBound.center;
                hash = Mix(hash + reinterpret_cast<std::uintptr_t>(w));
                hash = Mix(hash ^ (static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::int32_t>(c.x))) << 32 | static_cast<std::uint32_t>(static_cast<std::int32_t>(c.y))));
                hash = Mix(hash ^ (static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::int32_t>(c.z))) << 32 | static_cast<std::uint32_t>(static_cast<std::int32_t>(w->worldBound.radius))));
            }
            auto& rec = looseRecs[a_cell];
            if (rec.hash == hash && hash != 0) {
                return;
            }
            rec.hash = hash;
            std::vector<RE::BSTriShape*> shapes;
            CollectLoose(a_root, shapes, 0);
            shapes.insert(shapes.end(), a_water.begin(), a_water.end());
            std::unordered_map<std::uint64_t, std::uint64_t> parts;
            const auto                                       ground = a_ground ? GroundOf(a_ground) : nullptr;
            const auto                                       grassKey = [](std::uint64_t a_key) { return Mix(a_key ^ 0x6772617373ull); };
            std::scoped_lock                                 guard(meshLock);
            for (const auto shape : shapes) {
                const auto key = PartKey(shape);
                if (parts.contains(key)) {
                    continue;
                }
                if (const auto it = rec.parts.find(key); it != rec.parts.end()) {
                    parts.emplace(key, it->second);  // the same as before
                    rec.parts.erase(it);
                    if (const auto grass = rec.parts.find(grassKey(key)); grass != rec.parts.end()) {
                        parts.emplace(grass->first, grass->second);
                        rec.parts.erase(grass);
                    }
                    continue;
                }
                const auto distance = shape->worldBound.center.GetDistance(a_player);
                const int kind = a_kind >= 0 ? a_kind : KindOf(shape);
                if (const auto p = ModelFor(shape, kind, distance); p.model) {
                    parts.emplace(key, Place(p, shape, a_cell, a_space));
                    // the grass on it: a model of its own, made with the ground
                    if (kind == kLand && ground && !jobs.empty() && jobs.back().key == p.model->key) {
                        auto m = std::make_unique<Model>();
                        m->key = (Mix(++gpuSerial) << 1) | 2;
                        m->kind = kGrass;
                        jobs.back().ground = ground;
                        jobs.back().grass = m->key;
                        const auto id = m->key;
                        parts.emplace(grassKey(key), Place({ models.emplace(id, std::move(m)).first->second.get(), true }, shape, a_cell, a_space));
                    }
                }
            }
            for (const auto& [key, i] : rec.parts) {
                rec.leaving.push_back(i);
            }
            rec.parts = std::move(parts);
            ++geometryVersion;
        }

        constexpr float kFineLand = 80000.0f;  // the distant land this near keeps its finest blocks (some twenty cells)

        // The game's distant land, or its distant water (well over a thousand planes), looked at a share at a time: their
        // blocks listed, the meshes in each gathered, and - when they are not the ones the map has - the new ones placed. The
        // map keeps what it had until the last is in. The blocks are held meanwhile: one the game lets go stays readable
        struct LodScan
        {
            bool                                                     active = false, water = false, compared = false;
            RE::FormID                                               space = 0;
            std::vector<std::pair<RE::NiPointer<RE::NiAVObject>, bool>> blocks;  // ...hidden by the game above them
            std::vector<RE::NiPointer<RE::BSTriShape>>               shapes;
            std::size_t                                              block = 0, shape = 0;
            std::unordered_map<std::uint64_t, std::uint64_t>         parts;
            static inline std::uint32_t                              looks = 0;  // looks at the distant land seen through

            void Start(RE::NiAVObject* a_root, bool a_water, RE::FormID a_space)
            {
                *this = {};
                if (!a_root) {
                    return;
                }
                active = true;
                water = a_water;
                space = a_space;
                const auto off = [](RE::NiAVObject* a_o) { return a_o->GetFlags().any(RE::NiAVObject::Flag::kHidden, RE::NiAVObject::Flag::kNotVisible); };
                blocks.emplace_back(RE::NiPointer<RE::NiAVObject>(a_root), false);
                for (int depth = 0; depth < 4 && blocks.size() < 64; ++depth) {
                    decltype(blocks) next;
                    for (auto& [object, hidden] : blocks) {
                        if (const auto node = object->AsNode()) {
                            for (const auto& child : Kids(node)) {
                                if (child) {
                                    next.emplace_back(RE::NiPointer<RE::NiAVObject>(child.get()), hidden || off(node));
                                }
                            }
                        } else {
                            next.emplace_back(object, hidden);
                        }
                    }
                    blocks = std::move(next);
                }
            }

            // main thread; true: something on the map changed (all of it is in)
            template <class Over>
            bool Step(const RE::NiPoint3& a_player, Over&& a_over)
            {
                std::vector<RE::BSTriShape*> found;
                while (block < blocks.size()) {
                    found.clear();
                    auto& [object, hidden] = blocks[block++];
                    if (water) {
                        CollectWater(object.get(), found, 0);
                    } else {
                        CollectLod(object.get(), found, hidden, 0);
                    }
                    for (const auto f : found) {
                        shapes.emplace_back(f);
                    }
                    if (a_over()) {
                        return false;
                    }
                }
                auto& rec = looseRecs[water ? kLodWater : kLodLand];
                if (!compared) {
                    compared = true;
                    std::uint64_t hash = 1;
                    for (const auto& w : shapes) {
                        const auto& c = w->worldBound.center;
                        hash = Mix(hash + reinterpret_cast<std::uintptr_t>(w.get()));
                        hash = Mix(hash ^ (static_cast<std::uint64_t>(static_cast<std::uint32_t>(static_cast<std::int32_t>(c.x))) << 32 | static_cast<std::uint32_t>(static_cast<std::int32_t>(c.y))));
                    }
                    if (rec.hash == hash) {
                        looks += water ? 0 : 1;
                        *this = {};
                        return false;
                    }
                    rec.hash = hash;
                    parts.reserve(shapes.size() + rec.parts.size());
                    if (a_over()) {
                        return false;
                    }
                }
                std::scoped_lock guard(meshLock);
                while (shape < shapes.size()) {
                    const auto s = shapes[shape++].get();
                    const auto key = PartKey(s);
                    if (!parts.contains(key)) {
                        if (const auto it = rec.parts.find(key); it != rec.parts.end()) {
                            parts.emplace(key, it->second);  // the same as before
                        } else if (const auto p = ModelFor(s, water ? kWater : IsLodLand(s) ? kLand : kObjects, s->worldBound.center.GetDistance(a_player), true); p.model) {
                            parts.emplace(key, Place(p, s, water ? kLodWater : kLodLand, space));
                        }
                    }
                    if (a_over()) {
                        return false;
                    }
                }
                // a distant land block once read stays: the game hides (and lets go of) those out of the camera's sight - the
                // map keeps them all round, the finer lying over the coarser. Not for ever: one far off that a bigger block of
                // the game's now covers goes (else a walk across the world would gather all of it at its finest)
                std::vector<const Instance*> now;
                for (const auto& [key, i] : parts) {
                    if (const auto in = InstanceAt(i); !water && in && in->model->kind == kLand && Drawable(in->model)) {
                        now.push_back(in);
                    }
                }
                std::vector<std::pair<std::uint64_t, std::uint64_t>> stay;
                for (const auto& [key, i] : rec.parts) {
                    if (parts.contains(key)) {
                        continue;
                    }
                    if (const auto in = InstanceAt(i); !water && in && in->model->kind == kLand) {
                        const float x = (in->box[0] + in->box[3]) * 0.5f, y = (in->box[1] + in->box[4]) * 0.5f, wide = in->box[3] - in->box[0];
                        const bool  covered = std::hypot(x - a_player.x, y - a_player.y) > kFineLand + wide && std::ranges::any_of(now, [&](const Instance* a_o) {
                            // the box is a sphere's: the block itself reaches 0.7 of it
                            const float ox = (a_o->box[0] + a_o->box[3]) * 0.5f, oy = (a_o->box[1] + a_o->box[4]) * 0.5f, reach = (a_o->box[3] - a_o->box[0]) * 0.33f;
                            return a_o->box[3] - a_o->box[0] > wide * 1.5f && std::abs(ox - x) < reach && std::abs(oy - y) < reach;
                        });
                        if (!covered) {
                            stay.emplace_back(key, i);
                            continue;
                        }
                    }
                    rec.leaving.push_back(i);
                }
                parts.insert(stay.begin(), stay.end());
                looks += water ? 0 : 1;
                rec.parts = std::move(parts);
                ++geometryVersion;
                *this = {};
                return true;
            }
        };

        // The game's distant trees (its tree LOD): blocks of 4 x 4 cells, in each the trees by their kind and place. Read out of
        // the terrain's own tree of nodes and made into a model a block. Every read is a careful one (a block may go, or a
        // game's version have it laid out otherwise: then no distant trees, never a crash) and the numbers are checked
        // against the block they should lie in
        bool Read(std::uintptr_t a_from, void* a_to, std::size_t a_size)
        {
            SIZE_T got = 0;
            return a_from > 0x10000 && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(a_from), a_to, a_size, &got) && got == a_size;
        }
        template <class T>
        bool Read(std::uintptr_t a_from, T& a_to)
        {
            return Read(a_from, &a_to, sizeof(T));
        }

        struct TreeScan
        {
            struct Node  // RE::BGSTerrainNode
            {
                std::uint64_t manager, terrain, objects, trees, mapTerrain, mapObjects, children, parent;
                std::uint32_t state, number;
                std::int16_t  x, y;
                std::uint32_t pad;
            };
            static_assert(sizeof(Node) == 0x50);
            struct Array  // RE::BSTArray
            {
                std::uint64_t data;
                std::uint32_t capacity, pad0, size, pad1;
            };
            struct Group  // RE::BGSDistantTreeBlock::TreeGroup
            {
                std::uint64_t geometry;
                Array         trees;
                std::uint32_t count;
                std::uint8_t  upToDate, type;
                std::uint16_t pad;
            };
            static_assert(sizeof(Group) == 0x28);
            using Tree = RE::BGSDistantTreeBlock::InstanceData;
            struct Block
            {
                std::uint64_t              key = 0;  // its cell and how many trees
                std::int16_t               x = 0, y = 0;
                std::vector<std::uint64_t> groups;
            };

            bool                        active = false;
            RE::FormID                  space = 0;
            std::uint64_t               manager = 0;
            std::vector<std::uint64_t>  stack;
            std::vector<Block>          blocks;
            std::size_t                 next = 0, looked = 0;
            std::unordered_map<std::uint64_t, std::uint64_t> parts;
            static inline int           logs = 0;

            static std::uint64_t Square(std::int16_t a_x, std::int16_t a_y) { return static_cast<std::uint64_t>(static_cast<std::uint16_t>(a_x)) << 16 | static_cast<std::uint16_t>(a_y); }

            void Start(RE::BGSTerrainManager* a_manager, RE::FormID a_space)
            {
                *this = {};
                std::uint64_t root = 0;
                if (a_manager && Read(reinterpret_cast<std::uintptr_t>(a_manager) + offsetof(RE::BGSTerrainManager, rootNode), root) && root) {
                    active = true;
                    space = a_space;
                    manager = reinterpret_cast<std::uint64_t>(a_manager);
                    stack.push_back(root);
                }
            }

            void Look(std::uint64_t a_node)
            {
                Node node{};
                if (!Read(a_node, node) || node.manager != manager) {
                    return;
                }
                if (std::uint64_t kids[4]{}; node.children && Read(node.children, kids)) {
                    for (std::uint64_t k = 0; k < 4; ++k) {
                        // four pointers; or the four nodes themselves, each beginning with its manager
                        if (const auto kid = kids[0] == manager ? node.children + k * sizeof(Node) : kids[k]) {
                            stack.push_back(kid);
                        }
                    }
                }
                std::uint64_t at = 0, back = 0;
                Array         groups{};
                if (!node.trees || !Read(node.trees + 0x28, at) || !at || !Read(at + 0x78, back) || back != a_node || !Read(at, groups) || groups.size == 0 || groups.size > 512) {
                    return;
                }
                Block block;
                block.x = node.x;
                block.y = node.y;
                block.groups.resize(groups.size);
                if (!Read(groups.data, block.groups.data(), groups.size * sizeof(std::uint64_t))) {
                    return;
                }
                std::uint32_t count = 0;
                for (const auto g : block.groups) {
                    if (Group group{}; g && Read(g, group) && group.trees.size < 65536) {
                        count += group.trees.size;
                    }
                }
                if (count > 0) {
                    block.key = Square(node.x, node.y) << 32 | count;
                    blocks.push_back(std::move(block));
                }
            }

            // a tree's card: how wide and high (the game's own numbers for this kind; a fir's when they make no sense)
            static void Size(std::uint64_t a_geometry, float& a_wide, float& a_tall)
            {
                a_wide = 560.0f;
                a_tall = 1150.0f;
                const auto shape = reinterpret_cast<RE::BSTriShape*>(a_geometry);
                std::uint64_t data = 0, desc = 0;
                RE::BSGraphics::TriShape buffer{};
                const auto&   rd = shape->GetGeometryRuntimeData();
                if (!Read(reinterpret_cast<std::uintptr_t>(&rd.rendererData), data) || !Read(reinterpret_cast<std::uintptr_t>(&rd.vertexDesc), desc) || !data || !Read(data, buffer) || !buffer.rawVertexData) {
                    return;
                }
                const auto    stride = static_cast<std::uint32_t>(desc & 0xF) * 4;
                std::uint8_t  raw[4 * 60]{};
                if (stride < 8 || stride > 60 || !Read(reinterpret_cast<std::uintptr_t>(buffer.rawVertexData), raw, stride * 4)) {
                    return;
                }
                for (const bool full : { stride >= 12, false }) {
                    float reach = 0.0f, lo = FLT_MAX, hi = -FLT_MAX;
                    for (std::uint32_t v = 0; v < 4; ++v) {
                        const auto p = ReadPosition(raw + v * stride, full);
                        reach = std::max(reach, std::hypot(p.x, p.y));
                        lo = std::min(lo, p.z);
                        hi = std::max(hi, p.z);
                    }
                    if (reach > 30.0f && reach < 3000.0f && hi - lo > 100.0f && hi - lo < 6000.0f) {
                        a_wide = reach * 2.0f;
                        a_tall = hi;
                        return;
                    }
                }
            }

            // main thread, under meshLock: a block's trees as one model on the map
            std::uint64_t Build(const Block& a_block)
            {
                constexpr float   kWide = kCellSize * 4.0f, kOver = 600.0f;
                const float       x0 = static_cast<float>(a_block.x) * kCellSize, y0 = static_cast<float>(a_block.y) * kCellSize;
                Foliage::Mesh     mesh;
                std::vector<Tree> trees;
                std::size_t       made = 0, stray = 0;
                std::string       said;
                for (const auto g : a_block.groups) {
                    Group           group{};
                    RE::NiTransform world{};
                    if (!g || !Read(g, group) || !group.geometry || group.trees.size == 0 || group.trees.size > 65535 ||
                        !Read(reinterpret_cast<std::uintptr_t>(&reinterpret_cast<RE::NiAVObject*>(group.geometry)->world), world)) {
                        continue;
                    }
                    trees.resize(group.trees.size);
                    if (!Read(group.trees.data, trees.data(), trees.size() * sizeof(Tree))) {
                        continue;
                    }
                    float wide, tall;
                    Size(group.geometry, wide, tall);
                    // their places from the shape's own, or from the block's corner: whichever puts them into the block
                    const float from[2][2]{ { world.translate.x, world.translate.y }, { x0, y0 } };
                    int         best = -1;
                    std::size_t most = trees.size() * 9 / 10;
                    for (int f = 0; f < 2; ++f) {
                        const auto in = static_cast<std::size_t>(std::ranges::count_if(trees, [&](const Tree& a_t) {
                            const float x = from[f][0] + HalfToFloat(a_t.x) - x0, y = from[f][1] + HalfToFloat(a_t.y) - y0;
                            return x > -kOver && x < kWide + kOver && y > -kOver && y < kWide + kOver;
                        }));
                        if (in > most) {
                            most = in;
                            best = f;
                        }
                    }
                    if (said.empty()) {
                        const auto& t = trees.front();
                        said = std::format("first group: {} trees, card {:.0f} x {:.0f}, shape at {:.0f} {:.0f} {:.0f}, first tree {:.1f} {:.1f} {:.1f} scale {:.2f}, origin {}", trees.size(), wide, tall,
                            world.translate.x, world.translate.y, world.translate.z, HalfToFloat(t.x), HalfToFloat(t.y), HalfToFloat(t.z), HalfToFloat(t.scale), best);
                    }
                    if (best < 0) {
                        stray += trees.size();
                        continue;
                    }
                    for (const auto& t : trees) {
                        const float x = from[best][0] + HalfToFloat(t.x), y = from[best][1] + HalfToFloat(t.y), z = world.translate.z + HalfToFloat(t.z);
                        const float scale = HalfToFloat(t.scale);
                        if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z) && scale > 0.05f && scale < 10.0f && made < 20'000) {
                            Foliage::DistantTree(mesh, x, y, z, wide * scale * 0.75f, tall * scale);
                            ++made;
                        }
                    }
                }
                if (Settings::Map().debugLog && logs < 12) {
                    ++logs;
                    logger::info("map 3d: distant trees, block {} {}: {} made, {} did not fit; {}", a_block.x, a_block.y, made, stray, said);
                }
                if (made == 0) {
                    return 0;
                }
                auto m = std::make_unique<Model>();
                m->key = (Mix(++gpuSerial) << 1) | 2;
                m->kind = kTrees;
                m->state = kReady;
                Finish(std::move(mesh), m->geo);
                m->triangles = m->geo.triangles;
                Instance in;
                in.row[0][0] = in.row[1][1] = in.row[2][2] = 1.0f;
                in.box[0] = m->geo.minX, in.box[1] = m->geo.minY, in.box[2] = m->geo.minZ;
                in.box[3] = m->geo.maxX, in.box[4] = m->geo.maxY, in.box[5] = m->geo.maxZ;
                in.owner = kLodTrees;
                in.space = space;
                in.triangles = m->triangles;
                in.baked = true;
                m->lastUsed = pass;
                const auto key = m->key;
                in.model = models.emplace(key, std::move(m)).first->second.get();
                return Put(in);
            }

            template <class Over>
            void Step(const RE::NiPoint3& a_player, Over&& a_over)
            {
                while (!stack.empty()) {
                    const auto node = stack.back();
                    stack.pop_back();
                    if (++looked > 20'000) {
                        *this = {};
                        return;
                    }
                    Look(node);
                    if (a_over()) {
                        return;
                    }
                }
                auto&            rec = looseRecs[kLodTrees];
                std::scoped_lock guard(meshLock);
                while (next < blocks.size()) {
                    const auto& block = blocks[next++];
                    if (parts.contains(block.key)) {
                        continue;
                    }
                    if (const auto it = rec.parts.find(block.key); it != rec.parts.end()) {
                        parts.emplace(block.key, it->second);
                        continue;
                    }
                    parts.emplace(block.key, Build(block));  // (0: none could be made of it - not tried again)
                    if (a_over()) {
                        return;
                    }
                }
                // one the game let go stays while it is near (it drops those the character stands in), unless it came anew
                std::unordered_set<std::uint64_t> squares;
                for (const auto& block : blocks) {
                    squares.insert(block.key >> 32);
                }
                bool changed = false;
                for (const auto& [key, i] : rec.parts) {
                    if (parts.contains(key)) {
                        continue;
                    }
                    const float x = (static_cast<float>(static_cast<std::int16_t>(key >> 48)) + 2.0f) * kCellSize, y = (static_cast<float>(static_cast<std::int16_t>(key >> 32)) + 2.0f) * kCellSize;
                    if (!squares.contains(key >> 32) && std::hypot(x - a_player.x, y - a_player.y) < kFineLand) {
                        parts.emplace(key, i);
                        continue;
                    }
                    if (i) {
                        rec.leaving.push_back(i);
                    }
                    changed = true;
                }
                changed = changed || parts.size() != rec.parts.size();
                rec.parts = std::move(parts);
                if (changed) {
                    ++geometryVersion;
                    if (Settings::Map().debugLog) {
                        logger::info("map 3d: distant trees: {} blocks of the game's ({} nodes looked at), {} on the map", blocks.size(), looked, rec.parts.size());
                    }
                }
                *this = {};
            }
        };

        // main thread: the parts replaced go once every new part of their cell is read (or could not be); a new one
        // where an old one of its kind lay takes its time on (no fade in again)
        void SettleLoose()
        {
            std::scoped_lock guard(meshLock);
            for (auto it = refsLeaving.begin(); it != refsLeaving.end();) {
                const auto rec = refRecs.find(*it);
                if (rec != refRecs.end()) {
                    const bool waiting = std::ranges::any_of(rec->second.placed, [](std::uint64_t a_h) {
                        const auto in = InstanceAt(a_h);
                        return in && !Drawable(in->model);
                    });
                    if (waiting) {
                        ++it;
                        continue;
                    }
                    for (const auto i : rec->second.leaving) {
                        Unplace(i);
                    }
                    rec->second.leaving.clear();
                    ++geometryVersion;
                }
                it = refsLeaving.erase(it);
            }
            for (auto& [cell, rec] : looseRecs) {
                if (rec.leaving.empty()) {
                    continue;
                }
                const bool waiting = std::ranges::any_of(rec.parts, [](const auto& a_p) {
                    const auto in = InstanceAt(a_p.second);
                    return in && !Drawable(in->model);
                });
                if (waiting) {
                    continue;
                }
                std::vector<std::uint64_t> shown;  // only one that was on a picture has a time to hand on
                std::ranges::copy_if(rec.leaving, std::back_inserter(shown), [](std::uint64_t a_h) {
                    const auto in = InstanceAt(a_h);
                    return in && in->shownAt > 0.0f;
                });
                for (const auto& [key, n] : rec.parts) {
                    if (shown.empty()) {
                        break;
                    }
                    const auto newIn = InstanceAt(n);
                    if (!newIn || newIn->shownAt > 0.0f) {
                        continue;
                    }
                    auto& in = *newIn;
                    for (const auto o : shown) {
                        const auto oldIn = InstanceAt(o);
                        if (!oldIn || oldIn->shownAt <= 0.0f || oldIn->model->kind != in.model->kind) {
                            continue;
                        }
                        const auto& b = oldIn->box;
                        const float w = std::min(b[3], in.box[3]) - std::max(b[0], in.box[0]);
                        const float h = std::min(b[4], in.box[4]) - std::max(b[1], in.box[1]);
                        const float area = std::min((b[3] - b[0]) * (b[4] - b[1]), (in.box[3] - in.box[0]) * (in.box[4] - in.box[1]));
                        if (w > 0.0f && h > 0.0f && area > 0.0f && w * h >= area * 0.5f) {
                            in.shownAt = oldIn->shownAt;
                            break;
                        }
                    }
                }
                for (const auto o : rec.leaving) {
                    Unplace(o);
                }
                rec.leaving.clear();
                ++geometryVersion;
            }
        }

        // ---- what is looked at, and when: the map is still unless the game says otherwise. A reference whose 3D the
        // game loaded is taken at once and looked at again a few times (its tree may still be filling in); one
        // activated (a door, a lever) is followed a while with whatever can move near it (the gate the lever lets
        // down); a cell come in is gone over at once and twice more. A pass over everything loaded only now and then
        // (kPassEvery): what changes with no word from the game (a part shown or hidden by a quest) - spread over
        // frames like the rest
        constexpr float kPassEvery = 45.0f;     // seconds between the passes over everything loaded
        constexpr float kCellsEvery = 0.25f;    // the loaded cells looked at this often (which came in)
        constexpr float kLodEvery = 1.0f;       // the distant land and water (a walk over a couple of thousand blocks)
        constexpr float kTreesEvery = 3.0f;     // ...the distant trees
        constexpr float kWatchStep = 0.25f;     // a reference followed is looked at this often...
        constexpr int   kWatchLoaded = 8;       // ...this many times after its 3D loaded (or after it last moved)
        constexpr int   kWatchActivated = 24;   // ...after it, or something near it, was activated
        constexpr float kActivatedNear = 2000.0f;  // what can move near a thing activated

        struct Watch
        {
            float next = 0.0f;  // Now() it is looked at
            int   left = 0;     // times still
        };

        struct Sweep
        {
            RE::FormID                          space = 0;
            std::vector<RE::FormID>             known;   // the loaded cells (outside also the world space's persistent one)
            std::unordered_set<RE::NiAVObject*> roots;   // their trees
            std::vector<RE::FormID>             cells;   // to go over: cells[cell] on, a frame's share at a time
            std::size_t                         cell = 0, ref = 0;
            bool                                looseDone = false;
            std::vector<std::pair<float, RE::FormID>> again;    // a cell come in, gone over again at that Now()
            std::unordered_map<RE::FormID, Watch>     watched;  // references followed
            float                                     nextPass = 0.0f, nextCells = 0.0f, nextLod = 0.0f;
            bool                                      waterDue = false, landTurn = false;
            LodScan                                   lod;
            TreeScan                                  trees;
            float                                     nextTrees = 0.0f;
            // the cells the game let go: off the map too, once the distant land stands in for them
            struct Left
            {
                float         at = 0.0f;  // Now() it went
                std::uint32_t looks = 0;  // LodScan::looks then
            };
            std::unordered_set<RE::FormID>       loaded;  // the loaded cells by their squares (ExteriorId)
            std::unordered_map<RE::FormID, Left> left;    // let go, still on the map
            std::vector<RE::FormID>              check;   // the references to look over: check[checked] on, a frame's share at a time
            std::size_t                          checked = 0;
            bool                                 checkDue = false;  // ...listed anew when that is done
        };
        Sweep sweep;

        float Now();

        // a cell to go over (once, however often asked before it is)
        void Queue(RE::FormID a_cell)
        {
            if (sweep.cell >= sweep.cells.size()) {
                sweep.cells.clear();
                sweep.cell = sweep.ref = 0;
                sweep.looseDone = false;
            }
            if (std::find(sweep.cells.begin() + static_cast<std::ptrdiff_t>(sweep.cell), sweep.cells.end(), a_cell) == sweep.cells.end()) {
                sweep.cells.push_back(a_cell);
            }
        }

        void Track(RE::FormID a_ref, int a_times)
        {
            auto& w = sweep.watched[a_ref];
            if (w.left < a_times) {
                w.left = a_times;
            }
            if (w.next <= 0.0f) {
                w.next = Now() + kWatchStep;
            }
        }

        std::mutex              eventLock;
        std::vector<RE::FormID> loadedRefs;     // 3D came or went (the game's event; any thread)
        std::vector<RE::FormID> activatedRefs;  // activated (the game's event; any thread)

        // a loose item on the map (allShown), picked up: its 3D is gone, and maybe its cell - off the map at once
        bool PickedUp(RE::TESObjectREFR* a_ref)
        {
            const auto base = a_ref && allShown && refRecs.contains(a_ref->GetFormID()) ? a_ref->GetBaseObject() : nullptr;
            if (!base || !IsLooseItem(base) || a_ref->Get3D()) {
                return false;
            }
            ForgetRef(a_ref->GetFormID());
            return true;
        }

        struct LoadSink : RE::BSTEventSink<RE::TESObjectLoadedEvent>
        {
            RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* a_event, RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override
            {
                if (a_event) {
                    std::scoped_lock guard(eventLock);
                    if (loadedRefs.size() < 50'000) {  // the map hidden a long while: the cells are gone over anyway
                        loadedRefs.push_back(a_event->formID);
                    }
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        struct ActivateSink : RE::BSTEventSink<RE::TESActivateEvent>
        {
            RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent* a_event, RE::BSTEventSource<RE::TESActivateEvent>*) override
            {
                if (a_event && a_event->objectActivated) {
                    std::scoped_lock guard(eventLock);
                    if (activatedRefs.size() < 1'000) {
                        activatedRefs.push_back(a_event->objectActivated->GetFormID());
                    }
                }
                return RE::BSEventNotifyControl::kContinue;
            }
        };

        void ListenForLoads()
        {
            static LoadSink     loads;
            static ActivateSink activations;
            static bool         added = false;
            if (!added) {
                if (const auto events = RE::ScriptEventSourceHolder::GetSingleton()) {
                    events->AddEventSink<RE::TESObjectLoadedEvent>(&loads);
                    events->AddEventSink<RE::TESActivateEvent>(&activations);
                    added = true;
                }
            }
        }

        // what can move by itself once set going: doors, gates and levers, platforms, chests' lids
        bool CanMove(RE::TESObjectREFR* a_ref)
        {
            const auto base = a_ref->GetBaseObject();
            if (!base) {
                return false;
            }
            switch (base->GetFormType()) {
            case RE::FormType::Door:
            case RE::FormType::Activator:
            case RE::FormType::TalkingActivator:
            case RE::FormType::MovableStatic:
            case RE::FormType::Furniture:
            case RE::FormType::Container:
                return true;
            default:
                return false;
            }
        }

        std::vector<RE::TESObjectCELL*> LoadedCells(RE::PlayerCharacter* a_player)
        {
            std::vector<RE::TESObjectCELL*> out;
            const auto                      here = a_player->GetParentCell();
            if (!here) {
                return out;
            }
            if (here->IsInteriorCell()) {
                out.push_back(here);
            } else if (const auto tes = RE::TES::GetSingleton(); tes && tes->gridCells) {
                const auto grid = tes->gridCells;
                for (std::uint32_t x = 0; x < grid->length; ++x) {
                    for (std::uint32_t y = 0; y < grid->length; ++y) {
                        if (const auto cell = grid->GetCell(x, y); cell && cell->IsAttached()) {
                            out.push_back(cell);
                        }
                    }
                }
            }
            return out;
        }

        RE::FormID CellId(RE::TESObjectCELL* a_cell)
        {
            if (a_cell->IsInteriorCell()) {
                return a_cell->GetFormID();
            }
            const auto coords = a_cell->GetCoordinates();
            return coords ? ExteriorId(coords->cellX, coords->cellY) : a_cell->GetFormID();
        }

        // main thread, under meshLock: models no longer placed go once they hold too much GPU memory (the longest unused first)
        void Evict()
        {
            std::size_t bytes = 0;
            std::vector<std::pair<std::uint64_t, std::uint64_t>> unused;
            for (const auto& [key, m] : models) {
                if (m->placed.empty()) {
                    bytes += m->bytes;
                    unused.emplace_back(m->lastUsed, key);
                }
            }
            if (bytes <= kModelBytes) {
                return;
            }
            std::ranges::sort(unused);
            for (const auto& [used, key] : unused) {
                if (bytes <= kModelBytes) {
                    break;
                }
                auto& m = *models[key];
                bytes -= m.bytes;
                arena.Remove(m.up);
                models.erase(key);
            }
        }

        // the detailed log: the reference picked in the console (a click with the console open) - all the map knows of
        // it: taken or not and why, each instance, its model's state and size, where it is placed
        RE::FormID inspected = 0;
        std::atomic<RE::FormID> highlighted = 0;  // ...drawn red on the map (the render thread reads it)

        void Inspect(RE::TESObjectREFR* a_ref)
        {
            const auto  id = a_ref->GetFormID();
            const auto  root = a_ref->Get3D();
            const auto  base = a_ref->GetBaseObject();
            const auto  path = ModelOf(a_ref);
            const auto  cell = a_ref->GetParentCell();
            std::string out = std::format("map 3d: inspect {:08X} '{}' base {:08X} type {} cell {:08X}{}; never on the map {}, disabled {}, deleted {}, 3D {}", id,
                path ? path : "", base ? base->GetFormID() : 0, base ? static_cast<int>(base->GetFormType()) : -1, cell ? cell->GetFormID() : 0,
                cell && cell->IsAttached() ? " (attached)" : " (not attached)", NeverOnMap(a_ref), a_ref->IsDisabled(), a_ref->IsDeleted(), root ? "loaded" : "none");
            const auto rec = refRecs.find(id);
            if (rec == refRecs.end()) {
                out += "\n    not taken (no record)";
            } else {
                const auto& r = rec->second;
                out += std::format("\n    record: root {} (now {}), hash {:016X} (now {:016X}), {} placed, {} leaving, followed {}", static_cast<const void*>(r.root),
                    static_cast<const void*>(root), r.hash, root ? TreeHash(root) : 0, r.placed.size(), r.leaving.size(), sweep.watched.contains(id));
                std::scoped_lock guard(meshLock);
                for (const auto h : r.placed) {
                    const auto in = InstanceAt(h);
                    if (!in) {
                        out += std::format("\n    instance {:016X}: gone", h);
                        continue;
                    }
                    const auto m = in->model;
                    out += std::format("\n    instance {:016X}: at {:.0f} {:.0f} {:.0f}, box z {:.0f}..{:.0f}, scale row {:.2f} {:.2f} {:.2f}, space {:08X}, shown at {:.1f}, baked {}; "
                                       "model {:016X} kind {} state {} triangles {} (geo {}) bytes {} on GPU {} placed {}",
                        h, in->row[0][3], in->row[1][3], in->row[2][3], in->box[2], in->box[5], in->row[0][0], in->row[1][1], in->row[2][2], in->space, in->shownAt, in->baked,
                        m->key, m->kind, m->state, m->triangles, m->geo.triangles, m->bytes, static_cast<bool>(m->up), m->placed.size());
                    out += std::format(" - decoded from '{}' {}, extent x {:.0f}..{:.0f} y {:.0f}..{:.0f} z {:.0f}..{:.0f}", m->from, m->swapped ? "swapped" : "as flagged", m->extent[0], m->extent[3], m->extent[1], m->extent[4], m->extent[2], m->extent[5]);
                }
            }
            if (root) {
                std::string                  list;
                std::string                  trace;
                std::vector<RE::BSTriShape*> again;
                ListMeshes(root, list);
                const auto stats = collectStats;
                collectTrace = &trace;
                Collect(root, again, 0);
                collectTrace = nullptr;
                collectStats = stats;
                out += list + "\n    collected now, step by step:" + trace;
                // each mesh decoded again here, as the worker would: what is kept of it
                for (const auto shape : again) {
                    const auto& rd = shape->GetGeometryRuntimeData();
                    const auto& c = shape->GetTrishapeRuntimeData();
                    const auto  data = rd.rendererData;
                    const auto  stride = static_cast<std::uint32_t>(std::bit_cast<std::uint64_t>(rd.vertexDesc) & 0xF) * 4;
                    if (!data || !data->rawVertexData || !data->rawIndexData || stride < 8 || !c.vertexCount) {
                        out += std::format("\n    decode '{}': no data in memory (read back from the GPU)", shape->name.c_str());
                        continue;
                    }
                    Geometry   geo;
                    const auto swappedBefore = formatSwapped.load();
                    const auto strayBefore = strayTriangles.load();
                    const bool ok = Decode(shape->name.c_str(), data->rawVertexData, stride, c.vertexCount, rd.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_FULLPREC),
                        data->rawIndexData, c.triangleCount, shape->world, shape->worldBound, geo, false, true);
                    out += std::format("\n    decode (key {:016X}) '{}': {}, format {}, {} of {} triangles kept (bad index {}, too long {}, a vertex out of the bound {}), extent x {:.0f}..{:.0f} y {:.0f}..{:.0f} z {:.0f}..{:.0f}",
                        ModelKey(shape, KindOf(shape)), shape->name.c_str(), ok ? "ok" : "FAILED", formatSwapped.load() != swappedBefore ? "swapped" : "as flagged", geo.triangles, c.triangleCount, rejectedIndex,
                        rejectedEdge, strayTriangles.load() - strayBefore, geo.minX, geo.maxX, geo.minY, geo.maxY, geo.minZ, geo.maxZ);
                    if (geo.triangles <= 200) {  // a small mesh: every triangle, in its own space
                        for (std::size_t t = 0; t + 2 < geo.indices.size(); t += 3) {
                            const auto v = [&](std::uint32_t a_i) { return std::format("({:.0f} {:.0f} {:.0f})", geo.verts[a_i * 3], geo.verts[a_i * 3 + 1], geo.verts[a_i * 3 + 2]); };
                            out += std::format("\n        tri {}: {} {} {}", t / 3, v(geo.indices[t]), v(geo.indices[t + 1]), v(geo.indices[t + 2]));
                        }
                    }
                }
            }
            // what stands near it that the map does not show (or shows only in part): the piece missing may be another
            if (cell) {
                const auto at = a_ref->GetPosition();
                cell->ForEachReference([&](RE::TESObjectREFR* a_near) {
                    if (!a_near || a_near == a_ref || a_near->GetPosition().GetDistance(at) > 700.0f || !a_near->Get3D() || NeverOnMap(a_near)) {
                        return RE::BSContainer::ForEachResult::kContinue;
                    }
                    int meshes = 0;
                    CountMeshes(a_near->Get3D(), meshes);
                    const auto   it = refRecs.find(a_near->GetFormID());
                    const size_t placed = it == refRecs.end() ? 0 : it->second.placed.size();
                    if (it == refRecs.end() || placed == 0) {
                        const auto p = ModelOf(a_near);
                        out += std::format("\n    near, not on the map: {:08X} '{}' ({} meshes{}{})", a_near->GetFormID(), p ? p : "", meshes, it == refRecs.end() ? ", not taken" : ", nothing placed",
                            a_near->IsDisabled() ? ", disabled" : "");
                    }
                    return RE::BSContainer::ForEachResult::kContinue;
                });
            }
            logger::info("{}", out);
        }

        // main thread: the loaded cells looked at - those come in gone over at once (and again in a moment: a cell's
        // landscape and water come a little after it)
        void LookAtCells(RE::PlayerCharacter* a_player, float a_now)
        {
            std::vector<RE::FormID> now;
            sweep.roots.clear();
            std::unordered_set<RE::FormID> loaded;
            for (const auto cell : LoadedCells(a_player)) {
                now.push_back(cell->GetFormID());
                loaded.insert(CellId(cell));
                if (const auto data = cell->GetRuntimeData().loadedData; data && data->cell3D) {
                    sweep.roots.insert(data->cell3D.get());
                }
            }
            if (const auto here = a_player->GetParentCell(); here && !here->IsInteriorCell()) {
                if (const auto world = a_player->GetWorldspace(); world && world->persistentCell) {
                    now.push_back(world->persistentCell->GetFormID());  // big buildings, quest places
                }
            }
            bool came = false;
            for (const auto id : now) {
                if (std::ranges::find(sweep.known, id) == sweep.known.end()) {
                    Queue(id);
                    sweep.again.emplace_back(a_now + 1.5f, id);
                    sweep.again.emplace_back(a_now + 5.0f, id);
                    came = true;
                }
            }
            sweep.known = std::move(now);
            for (const auto id : sweep.loaded) {
                if (!loaded.contains(id)) {
                    sweep.left.try_emplace(id, a_now, LodScan::looks);
                }
            }
            for (const auto id : loaded) {
                sweep.left.erase(id);  // back before it went
            }
            sweep.loaded = std::move(loaded);
            for (auto it = sweep.again.begin(); it != sweep.again.end();) {
                if (it->first > a_now) {
                    ++it;
                    continue;
                }
                if (std::ranges::find(sweep.known, it->second) != sweep.known.end()) {
                    Queue(it->second);
                }
                it = sweep.again.erase(it);
            }
            if (came) {
                std::scoped_lock guard(meshLock);
                Evict();
            }
        }

        // main thread: the game's distant land and water taken again when they change (it swaps their blocks as one goes), in
        // turns; a_until: a share of a frame
        void LookAtLod(RE::PlayerCharacter* a_player, RE::FormID a_space, float a_now, std::chrono::steady_clock::time_point a_until)
        {
            const auto here = a_player->GetParentCell();
            const auto tes = RE::TES::GetSingleton();
            // switched off in the settings: a look begun is seen through all the same (what it placed is in no list until then)
            if (!tes || !here || here->IsInteriorCell() || (!Settings::Map().look.distant && !sweep.lod.active)) {
                return;
            }
            {
                const TaskTimer timed{ Task::kDistant };
                if (!sweep.lod.active) {
                    if (a_now < sweep.nextLod) {
                        return;
                    }
                    sweep.nextLod = a_now + kLodEvery * 0.5f;  // the land, half its time later the water
                    sweep.landTurn = !sweep.landTurn;
                    sweep.lod.Start(sweep.landTurn ? tes->lodLandRoot : tes->objLODWaterRoot, !sweep.landTurn, a_space);
                    if (!sweep.lod.active) {
                        return;
                    }
                }
                if (!sweep.lod.Step(a_player->GetPosition(), [&] { return std::chrono::steady_clock::now() >= a_until; })) {
                    return;
                }
            }
            if (Settings::Map().debugLog && tes->lodLandRoot) {
                const Aside        aside;
                static std::size_t landParts = 0, waterParts = 0;
                const auto         land = looseRecs[kLodLand].parts.size(), water = looseRecs[kLodWater].parts.size();
                if (land != landParts || water != waterParts) {
                    landParts = land;
                    waterParts = water;
                    // every mesh in the distant land's tree: shown or hidden by the game (on itself or above), where (in
                    // cells), its name - what the map takes is the shown ones
                    struct Group
                    {
                        int                        count = 0;
                        float                      x0 = FLT_MAX, y0 = FLT_MAX, x1 = -FLT_MAX, y1 = -FLT_MAX;
                        std::map<std::string, int> names;
                    };
                    Group                                           shown, hidden;
                    std::function<void(RE::NiAVObject*, bool, int)> walk = [&](RE::NiAVObject* a_obj, bool a_hidden, int a_depth) {
                        if (!a_obj || a_depth > 64) {
                            return;
                        }
                        const bool off = a_hidden || a_obj->GetFlags().any(RE::NiAVObject::Flag::kHidden, RE::NiAVObject::Flag::kNotVisible);
                        if (const auto node = a_obj->AsNode()) {
                            for (const auto& child : Kids(node)) {
                                walk(child.get(), off, a_depth + 1);
                            }
                            return;
                        }
                        if (!a_obj->AsGeometry()) {
                            return;
                        }
                        auto&       g = off ? hidden : shown;
                        const auto& c = a_obj->worldBound.center;
                        ++g.count;
                        g.x0 = std::min(g.x0, c.x / kCellSize);
                        g.y0 = std::min(g.y0, c.y / kCellSize);
                        g.x1 = std::max(g.x1, c.x / kCellSize);
                        g.y1 = std::max(g.y1, c.y / kCellSize);
                        std::string name = a_obj->name.c_str();
                        name = name.substr(0, name.find_first_of("0123456789"));  // by kind, not by number
                        ++g.names[std::format("{} r{:.0f}", name, std::round(a_obj->worldBound.radius / 1000.0f) * 1000.0f)];
                    };
                    walk(tes->lodLandRoot, false, 0);
                    const auto describe = [](const Group& a_g) {
                        std::string out = std::format("{} meshes, cells x {:.1f}..{:.1f} y {:.1f}..{:.1f}:", a_g.count, a_g.x0, a_g.x1, a_g.y0, a_g.y1);
                        for (const auto& [n, k] : a_g.names) {
                            out += std::format(" '{}' x{}", n, k);
                        }
                        return out;
                    };
                    const auto at = a_player->GetPosition();
                    logger::info("map 3d: the distant land: {} blocks, the distant water: {}; the character in cell {:.1f} {:.1f}\n    shown: {}\n    hidden: {}", land, water,
                        at.x / kCellSize, at.y / kCellSize, describe(shown), describe(hidden));
                }
            }
        }

        // is a reference's 3D one the game shows: in the scene, not kept aside with a cell it let go (a big rock or building
        // stays in it past the loaded cells)
        bool InScene(RE::TESObjectREFR* a_ref, const RE::NiAVObject* a_scene)
        {
            const RE::NiAVObject* at = a_ref ? a_ref->Get3D() : nullptr;
            if (!at) {
                return false;
            }
            if (const auto cell = a_ref->GetParentCell(); cell && cell->IsAttached()) {
                return true;
            }
            while (at->parent) {
                at = at->parent;
            }
            return at == a_scene;
        }

        // main thread: what the game let go leaves the map with it: the landscape of the cells gone, and every reference
        // standing there that the game shows no more - a moment later, once the distant land that stands in for them is in
        // (no hole meanwhile). So the map never holds more than what is loaded. Coming back they are taken anew (their
        // models mostly found again)
        template <class Over>
        void LeaveCells(RE::PlayerCharacter* a_player, float a_now, Over&& a_over)
        {
            if (!sweep.left.empty()) {
                const auto here = a_player->GetParentCell();
                const auto tes = RE::TES::GetSingleton();
                if (!here || here->IsInteriorCell()) {
                    return;
                }
                const auto distant = tes && Settings::Map().look.distant && tes->lodLandRoot ? tes->lodLandRoot->AsNode() : nullptr;
                const bool standIn = distant && !Kids(distant).empty();
                std::optional<bool> up;  // the distant land all on the GPU (asked once)
                bool                gone = false;
                std::scoped_lock    guard(meshLock);
                for (auto it = sweep.left.begin(); it != sweep.left.end();) {
                    const float since = a_now - it->second.at;
                    bool        ready = since >= kLeaveAfter;
                    if (ready && standIn && since < kLeaveAtMost) {
                        ready = LodScan::looks - it->second.looks >= 2;
                        if (ready && !up) {
                            const auto lod = looseRecs.find(kLodLand);
                            up = lod != looseRecs.end() && std::ranges::all_of(lod->second.parts, [](const auto& a_p) {
                                const auto in = InstanceAt(a_p.second);
                                return !in || Drawable(in->model);
                            });
                        }
                        ready = ready && *up;
                    }
                    if (!ready) {
                        ++it;
                        continue;
                    }
                    if (const auto land = looseRecs.find(it->first); land != looseRecs.end()) {
                        for (const auto& [key, i] : land->second.parts) {
                            Unplace(i);
                        }
                        for (const auto i : land->second.leaving) {
                            Unplace(i);
                        }
                        looseRecs.erase(land);
                    }
                    it = sweep.left.erase(it);
                    gone = true;
                }
                if (gone) {
                    ++geometryVersion;
                    sweep.checkDue = true;
                }
            }
            if (sweep.checked >= sweep.check.size()) {
                sweep.check.clear();
                sweep.checked = 0;
                if (!sweep.checkDue) {
                    return;
                }
                sweep.checkDue = false;
                for (const auto& [id, rec] : refRecs) {
                    if (!sweep.loaded.contains(rec.square) && !sweep.left.contains(rec.square)) {
                        sweep.check.push_back(id);
                    }
                }
            }
            const auto            body = a_player->Get3D();
            const RE::NiAVObject* scene = body;
            while (scene && scene->parent) {
                scene = scene->parent;
            }
            for (; sweep.checked < sweep.check.size() && !a_over(); ++sweep.checked) {
                const auto id = sweep.check[sweep.checked];
                const auto rec = refRecs.find(id);
                if (rec == refRecs.end() || sweep.loaded.contains(rec->second.square)) {
                    continue;  // back meanwhile
                }
                if (!InScene(RE::TESForm::LookupByID<RE::TESObjectREFR>(id), scene)) {
                    ForgetRef(id);
                    ++perf.left;
                }
            }
        }

        // main thread: a pass over everything loaded
        void StartPass()
        {
            for (const auto id : sweep.known) {
                Queue(id);
            }
            sweep.checkDue = sweep.space != 0 && !sweep.loaded.empty() && (*sweep.loaded.begin() >> 24) == 0xFF;  // outside
            ++pass;
            ++perf.passes;
            ++live.passes;
            std::scoped_lock guard(meshLock);
            Evict();
        }

        // main thread: a thing activated - it, and whatever near it can move, followed a while
        void Activated(RE::TESObjectREFR* a_ref)
        {
            Track(a_ref->GetFormID(), kWatchActivated);
            const auto at = a_ref->GetPosition();
            for (const auto id : sweep.known) {
                const auto cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(id);
                if (!cell || !cell->IsAttached()) {
                    continue;
                }
                if (const auto c = cell->IsInteriorCell() ? nullptr : cell->GetCoordinates()) {
                    const float x = std::clamp(at.x, c->cellX * kCellSize, (c->cellX + 1) * kCellSize);
                    const float y = std::clamp(at.y, c->cellY * kCellSize, (c->cellY + 1) * kCellSize);
                    if (std::hypot(x - at.x, y - at.y) > kActivatedNear) {
                        continue;
                    }
                }
                cell->ForEachReference([&](RE::TESObjectREFR* a_near) {
                    if (a_near && a_near != a_ref && CanMove(a_near) && a_near->GetPosition().GetDistance(at) <= kActivatedNear && refRecs.contains(a_near->GetFormID())) {
                        Track(a_near->GetFormID(), kWatchActivated);
                    }
                    return RE::BSContainer::ForEachResult::kContinue;
                });
            }
        }

        // main thread: the loaded cells' water taken again when it changes
        void LookAtWater(RE::PlayerCharacter* a_player, RE::FormID a_space)
        {
            const auto ws = RE::TESWaterSystem::GetSingleton();
            const auto tes = RE::TES::GetSingleton();
            if (!ws) {
                return;
            }
            std::vector<RE::NiPointer<RE::BSTriShape>> kept;  // held on to past the lock
            std::vector<RE::BSTriShape*>               water;
            std::size_t                                held = 0, distant = 0, unready = 0;
            {
                RE::BSSpinLockGuard guard(ws->lock);
                water.reserve(ws->waterObjects.size());
                for (const auto& object : ws->waterObjects) {
                    const auto shape = object ? object->shape.get() : nullptr;
                    const auto tri = shape ? shape->AsTriShape() : nullptr;
                    if (!tri) {
                        continue;
                    }
                    ++held;
                    if (tri->worldBound.radius <= 0.0f || !tri->GetGeometryRuntimeData().rendererData) {
                        ++unready;  // just made: next time
                        continue;
                    }
                    bool lod = false;
                    for (RE::NiAVObject* o = tri; o && !lod && tes; o = o->parent) {
                        lod = o == tes->objLODWaterRoot || o == tes->lodLandRoot;
                    }
                    if (lod) {
                        ++distant;
                        continue;  // the distant water's own (LookAtLod)
                    }
                    kept.emplace_back(tri);
                    water.push_back(tri);
                }
            }
            TakeLoose(kOwnWater, nullptr, water, a_space, a_player->GetPosition(), kWater);
            if (Settings::Map().debugLog) {
                const Aside aside;
                static std::uint64_t last = 0;
                const auto           now = looseRecs[kOwnWater].hash;
                if (now != last) {
                    last = now;
                    std::string out;
                    for (const auto w : water) {
                        const auto& c = w->worldBound.center;
                        out += std::format("\n    cell {:.1f} {:.1f} z {:.0f} r {:.0f}, {} triangles, flags {:X}", c.x / kCellSize, c.y / kCellSize, c.z, w->worldBound.radius,
                            w->GetTrishapeRuntimeData().triangleCount, w->GetFlags().underlying());
                    }
                    logger::info("map 3d: water: the game holds {} planes ({} distant, {} not ready), {} taken, {} on the map{}", held, distant, unready, water.size(),
                        looseRecs[kOwnWater].parts.size(), out);
                }
            }
        }

        // main thread: everything other than this world space (or room) goes from the map; the models stay (a city
        // entered again finds its meshes)
        void LeaveSpace(RE::FormID a_space)
        {
            std::scoped_lock guard(meshLock);
            for (std::uint32_t slot = 1; slot < instances.size(); ++slot) {
                const auto& in = instances[slot];
                if (in.model && in.space != a_space) {
                    Unplace((static_cast<std::uint64_t>(in.serial) << 32) | slot);
                }
            }
            refRecs.clear();
            refsLeaving.clear();
            looseRecs.clear();
            ++geometryVersion;
        }

        // main thread, every frame: a frame's share of the gathering (kWorkMs)
        void Work(RE::PlayerCharacter* a_player, RE::FormID a_space)
        {
            const auto start = std::chrono::steady_clock::now();
            auto       deadline = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(kWorkMs));
            const auto over = [&] { return std::chrono::steady_clock::now() >= deadline; };
            const double asideBefore = asideMs;
            const auto player = a_player->GetPosition();
            const auto here = a_player->GetParentCell();
            const bool inside = here && here->IsInteriorCell();
            if (a_space != sweep.space) {
                LeaveSpace(a_space);
                sweep = {};
                sweep.space = a_space;
            }
            {
                const TaskTimer timed{ Task::kSettle };
                TakeDecoded();
                SettleLoose();
            }
            const float now = Now();
            if (now >= sweep.nextCells) {
                sweep.nextCells = now + kCellsEvery;
                sweep.waterDue = true;
                const TaskTimer timed{ Task::kCells };
                LookAtCells(a_player, now);
            } else if (std::exchange(sweep.waterDue, false)) {  // a frame each: none takes the time of all three
                const TaskTimer timed{ Task::kWater };
                LookAtWater(a_player, a_space);
            } else if (sweep.trees.active || (now >= sweep.nextTrees && !sweep.lod.active)) {
                const TaskTimer timed{ Task::kDistant };
                if (!sweep.trees.active) {
                    sweep.nextTrees = now + kTreesEvery;
                    const auto world = a_player->GetWorldspace();
                    if (!inside && world && Settings::Map().look.distant) {
                        sweep.trees.Start(world->GetTerrainManager(), a_space);
                    }
                }
                if (sweep.trees.active) {
                    const auto until = std::chrono::steady_clock::now() + (deadline - start) / 2;
                    sweep.trees.Step(player, [&] { return std::chrono::steady_clock::now() >= until; });
                }
            } else {
                LookAtLod(a_player, a_space, now, std::chrono::steady_clock::now() + (deadline - start) / 2);
            }
            if (now >= sweep.nextPass) {
                sweep.nextPass = now + kPassEvery;
                StartPass();
            }

            // the detailed log: the reference picked in the console, inspected once
            if (Settings::Map().debugLog) {
                const auto picked = RE::Console::GetSelectedRef();
                const auto pickedId = picked ? picked->GetFormID() : 0;
                if (pickedId != inspected) {
                    inspected = pickedId;
                    highlighted = pickedId;
                    ++geometryVersion;
                    if (picked) {
                        Inspect(picked.get());
                    }
                }
            } else if (inspected != 0) {
                inspected = 0;
                highlighted = 0;
                ++geometryVersion;
            }

            // a reference of this space's loaded cells
            const auto ours = [&](RE::TESObjectREFR* a_ref) {
                const auto cell = a_ref ? a_ref->GetParentCell() : nullptr;
                return cell && cell->IsAttached() && (inside ? cell == here : (!cell->IsInteriorCell() && a_ref->GetWorldspace() == a_player->GetWorldspace()));
            };

            const auto   refsStart = std::chrono::steady_clock::now();
            const double refsAside = asideMs;
            // on a slow machine the work above may take the whole share, frame after frame: the references get theirs anyway
            deadline = std::max(deadline, refsStart + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double, std::milli>(kRefsMs)));
            // what the game said loaded or unloaded, or was activated: first
            std::vector<RE::FormID> events, activated;
            {
                std::scoped_lock guard(eventLock);
                events.swap(loadedRefs);
                activated.swap(activatedRefs);
            }
            for (const auto id : activated) {
                const auto ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(id);
                if (ours(ref)) {
                    Activated(ref);
                }
                if (allShown && ref && refRecs.contains(id) && ref->GetBaseObject() && IsLooseItem(ref->GetBaseObject())) {
                    Track(id, kWatchLoaded);  // about to be picked up
                }
            }
            std::size_t next = 0;
            for (; next < events.size() && !over(); ++next) {
                const auto ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(events[next]);
                if (PickedUp(ref) || !ours(ref)) {
                    continue;
                }
                TakeRef(ref, a_space, player);
                if (ref->Get3D()) {
                    Track(events[next], kWatchLoaded);
                }
            }
            if (next < events.size()) {
                std::scoped_lock guard(eventLock);
                loadedRefs.insert(loadedRefs.begin(), events.begin() + static_cast<std::ptrdiff_t>(next), events.end());
            }

            LeaveCells(a_player, now, over);

            // the references followed: those due looked at again - one that changed followed on
            for (auto it = sweep.watched.begin(); it != sweep.watched.end() && !over();) {
                auto& w = it->second;
                if (w.next > now) {
                    ++it;
                    continue;
                }
                const auto ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(it->first);
                if (PickedUp(ref) || !ours(ref)) {
                    it = sweep.watched.erase(it);
                    continue;
                }
                if (TakeRef(ref, a_space, player)) {
                    w.left = std::max(w.left, kWatchLoaded);
                } else {
                    --w.left;
                }
                w.next = now + kWatchStep;
                it = w.left > 0 ? std::next(it) : sweep.watched.erase(it);
            }

            // the cells to go over, on from where it stopped
            while (!over() && sweep.cell < sweep.cells.size()) {
                const auto cell = RE::TESForm::LookupByID<RE::TESObjectCELL>(sweep.cells[sweep.cell]);
                const auto data = cell ? cell->GetRuntimeData().loadedData : nullptr;
                if (!cell) {
                    ++sweep.cell;
                    sweep.ref = 0;
                    sweep.looseDone = false;
                    continue;
                }
                if (!sweep.looseDone) {
                    sweep.looseDone = true;
                    if (data && data->cell3D) {
                        const auto id = CellId(cell);
                        TakeLoose(id, data->cell3D.get(), {}, a_space, player, -1, cell);
                    }
                    continue;
                }
                bool        finished = true;
                std::size_t index = 0;
                cell->ForEachReference([&](RE::TESObjectREFR* a_ref) {
                    const auto at = index++;
                    if (at < sweep.ref) {
                        return RE::BSContainer::ForEachResult::kContinue;
                    }
                    if (over()) {
                        finished = false;
                        return RE::BSContainer::ForEachResult::kStop;
                    }
                    if (a_ref) {
                        TakeRef(a_ref, a_space, player);
                    }
                    sweep.ref = at + 1;
                    return RE::BSContainer::ForEachResult::kContinue;
                });
                if (finished) {
                    ++sweep.cell;
                    sweep.ref = 0;
                    sweep.looseDone = false;
                }
            }
            if (Settings::Map().debugLog) {
                NoteTask(Task::kRefs, static_cast<float>(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - refsStart).count() - (asideMs - refsAside)));
            }
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() - (asideMs - asideBefore);
            perf.workMs += ms;
            perf.workMax = std::max(perf.workMax, ms);
            live.workMs += ms;
            live.workMax = std::max(live.workMax, ms);
        }

        // main thread, under meshLock: everything gone (the map off, the filter changed)
        void DropAllGeometry()
        {
            for (auto& [key, m] : models) {
                arena.Remove(m->up);
            }
            models.clear();
            instances.assign(1, {});
            balls.assign(1, {});
            toUpload.clear();
            freeSlots.clear();
            for (auto& job : jobs) {
                graveyard.push_back(std::move(job.keep));
            }
            jobs.clear();
            {
                std::scoped_lock guard(workLock);
                ++workGeneration;
            }
            refRecs.clear();
            refsLeaving.clear();
            looseRecs.clear();
            sweep = {};
            ++geometryVersion;
        }

        // ---- roads: the navmesh's "preferred" triangles (orange in the Creation Kit) - the paths NPCs keep to, laid
        // along the roads. Taken per exterior cell from the game while it is loaded, kept for the world space. Drawn as
        // triangles into a mask of the picture (coverage and the road's height, exact at any zoom), which the shader
        // turns into a road on whatever surface lies there
        using RoadKey = std::pair<RE::FormID, RE::FormID>;  // world space, exterior cell
        std::map<RoadKey, std::vector<RE::NiPoint3>> roads;  // main thread: 3 corners a triangle, world space
        bool                                         roadsChanged = true;
        std::map<RoadKey, std::uint64_t>             roadSigs;  // per cell, its navmeshes as last read (unchanged: not read again)

        // what was last published (main thread)
        RE::FormID roadSpace = 0;
        bool       roadOutside = false;

        // the road triangles for the GPU (main thread publishes, render thread uploads)
        std::mutex         roadLock;
        std::vector<float> roadVerts;  // x, y, z a corner, 3 corners a triangle
        std::uint32_t      roadVersion = 0;
        bool               roadActive = false;

        void HarvestRoads(RE::PlayerCharacter* a_player, RE::FormID a_space, float a_radius)
        {
            const auto here = a_player->GetParentCell();
            const auto tes = RE::TES::GetSingleton();
            const bool outside = here && !here->IsInteriorCell() && tes && tes->gridCells;

            // another world space, or inside: the roads go
            for (auto it = roads.begin(); it != roads.end();) {
                if (outside && it->first.first == a_space) {
                    ++it;
                    continue;
                }
                roadSigs.erase(it->first);
                it = roads.erase(it);
                roadsChanged = true;
            }
            if (!outside) {
                return;  // inside the preferred triangles are a dungeon's main path, not a road
            }

            using Flag = RE::BSNavmeshTriangle::TriangleFlag;
            const auto  pos = a_player->GetPosition();
            const auto  grid = tes->gridCells;
            std::size_t added = 0, triangles = 0;
            for (std::uint32_t gx = 0; gx < grid->length; ++gx) {
                for (std::uint32_t gy = 0; gy < grid->length; ++gy) {
                    const auto cell = grid->GetCell(gx, gy);
                    const auto coords = cell && cell->IsAttached() ? cell->GetCoordinates() : nullptr;
                    const auto navs = coords ? cell->GetRuntimeData().navMeshes : nullptr;
                    if (!navs || !CellWithin(coords->cellX, coords->cellY, pos, a_radius)) {
                        continue;
                    }
                    // its navmeshes the same as last time: nothing to read
                    std::uint64_t sig = 1469598103934665603ull;
                    for (const auto& ptr : navs->navMeshes) {
                        const auto mesh = ptr.get();
                        sig = Mix(sig ^ reinterpret_cast<std::uintptr_t>(mesh));
                        sig = Mix(sig ^ (mesh ? (static_cast<std::uint64_t>(mesh->triangles.size()) << 32 | mesh->vertices.size()) : 0));
                    }
                    const RoadKey key{ a_space, ExteriorId(coords->cellX, coords->cellY) };
                    if (const auto it = roadSigs.find(key); it != roadSigs.end() && it->second == sig) {
                        continue;
                    }
                    // looked at every harvest while loaded: a cell just come in may not have its navmesh yet
                    std::vector<RE::NiPoint3> corners;
                    std::size_t               navTriangles = 0;
                    for (const auto& ptr : navs->navMeshes) {
                        const auto mesh = ptr.get();
                        // sanity: absurd sizes are a misread layout
                        if (!mesh || mesh->vertices.size() >= 65535 || mesh->triangles.size() >= 65535) {
                            continue;
                        }
                        const auto count = mesh->vertices.size();
                        navTriangles += mesh->triangles.size();
                        for (const auto& t : mesh->triangles) {
                            if (!t.triangleFlags.all(Flag::kPreferred) || t.triangleFlags.all(Flag::kDeleted) || t.vertices[0] >= count ||
                                t.vertices[1] >= count || t.vertices[2] >= count) {
                                continue;
                            }
                            for (const auto v : t.vertices) {
                                corners.push_back(mesh->vertices[v].location);
                            }
                        }
                    }
                    if (navTriangles == 0) {
                        continue;  // its navmesh not loaded yet
                    }
                    roadSigs[key] = sig;
                    auto& have = roads[key];
                    if (have.size() != corners.size() || (!corners.empty() && std::memcmp(have.data(), corners.data(), corners.size() * sizeof(RE::NiPoint3)) != 0)) {
                        triangles += corners.size() / 3;
                        have = std::move(corners);
                        roadsChanged = true;
                        ++added;
                    }
                }
            }
            if (added) {
                logger::info("map roads: {} cells from the game, {} road triangles", added, triangles);
            }
        }

        // the road triangles of the world space shown, for the GPU (published when they change, not when the map moves)
        void PublishRoadMesh(RE::FormID a_space, bool a_outside)
        {
            if (!roadsChanged && a_space == roadSpace && a_outside == roadOutside) {
                return;
            }
            roadsChanged = false;
            roadSpace = a_space;
            roadOutside = a_outside;
            std::vector<float> verts;
            if (a_outside) {
                for (const auto& [key, list] : roads) {
                    if (key.first != a_space) {
                        continue;
                    }
                    for (const auto& p : list) {
                        verts.insert(verts.end(), { p.x, p.y, p.z });
                    }
                }
            }
            std::scoped_lock guard(roadLock);
            roadVerts = std::move(verts);
            roadActive = a_outside && !roadVerts.empty();
            ++roadVersion;
        }

        // render thread, under meshLock: queued meshes read back from their GPU buffers without waiting for the GPU - the
        // buffers are copied this frame and read a frame or two later, once the copies are done (a read right after the copy
        // would wait for everything the GPU has queued: a stall a frame) - and handed to the worker to decode
        template <class Over>
        void ReadBack(ID3D11Device* a_device, ID3D11DeviceContext* a_context, Over&& a_over)
        {
            constexpr std::size_t kPerFrame = 48;
            // the copies started earlier, in their order: once one is not done, neither are those after it
            while (!inFlight.empty() && !a_over()) {
                auto&                    p = inFlight.front();
                auto&                    job = p.job;
                D3D11_MAPPED_SUBRESOURCE vmap{}, imap{};
                const HRESULT            vr = p.vbCopy ? a_context->Map(p.vbCopy, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &vmap) : E_FAIL;
                if (vr == DXGI_ERROR_WAS_STILL_DRAWING) {
                    break;
                }
                HRESULT ir = E_FAIL;
                if (SUCCEEDED(vr) && job.rawIndices.empty() && p.ibCopy) {
                    ir = a_context->Map(p.ibCopy, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &imap);
                    if (ir == DXGI_ERROR_WAS_STILL_DRAWING) {
                        a_context->Unmap(p.vbCopy, 0);
                        break;
                    }
                }
                const auto found = models.find(job.key);
                Model*     m = found != models.end() && found->second->state == kDecoding ? found->second.get() : nullptr;  // still wanted
                bool       ok = false;
                if (SUCCEEDED(vr)) {
                    D3D11_BUFFER_DESC vd{};
                    p.vbCopy->GetDesc(&vd);
                    DecodeJob out;
                    out.ownIndices = std::move(job.rawIndices);
                    if (out.ownIndices.empty() && SUCCEEDED(ir)) {
                        D3D11_BUFFER_DESC id{};
                        p.ibCopy->GetDesc(&id);
                        if (job.triangleCount == 0) {  // a multi-part shape: all of its index buffer
                            job.triangleCount = id.ByteWidth / 6;
                        }
                        if (const std::size_t count = static_cast<std::size_t>(job.triangleCount) * 3; m && id.ByteWidth >= count * 2) {
                            const auto from = static_cast<const std::uint16_t*>(imap.pData);
                            out.ownIndices.assign(from, from + count);
                        }
                    }
                    if (job.vertexCount == 0) {
                        job.vertexCount = std::min<std::uint32_t>(vd.ByteWidth / job.stride, 65536);
                    }
                    const std::size_t bytes = static_cast<std::size_t>(job.vertexCount) * job.stride;
                    if (m && !out.ownIndices.empty() && bytes > 0 && vd.ByteWidth >= bytes) {
                        const auto from = static_cast<const std::uint8_t*>(vmap.pData);
                        out.ownData.assign(from, from + bytes);
                        out.key = job.key;
                        out.keep = std::move(job.keep);
                        out.stride = job.stride;
                        out.vertexCount = job.vertexCount;
                        out.triangleCount = job.triangleCount;
                        out.full = job.full;
                        out.world = job.world;
                        out.bound = job.bound;
                        out.distance = job.distance;
                        out.distantPart = job.distantPart;
                        out.kind = job.kind;
                        out.ground = job.ground;
                        out.grass = job.grass;
                        out.read = true;
                        {
                            std::scoped_lock guard(workLock);
                            out.generation = workGeneration;
                            workQueue.push(std::move(out));
                        }
                        workWake.notify_one();
                        ok = true;
                    }
                    if (SUCCEEDED(ir)) {
                        a_context->Unmap(p.ibCopy, 0);
                    }
                    a_context->Unmap(p.vbCopy, 0);
                }
                if (!ok) {
                    if (m) {
                        m->state = kFailed;
                        ++geometryVersion;
                    }
                    if (const auto g = models.find(job.grass); job.grass && g != models.end()) {
                        g->second->state = kFailed;  // no ground, no grass: nothing to wait for
                    }
                    ++gpuFailed;
                    graveyard.push_back(std::move(job.keep));
                }
                if (p.vbCopy) {
                    p.vbCopy->Release();
                }
                if (p.ibCopy) {
                    p.ibCopy->Release();
                }
                inFlight.pop_front();
            }

            // new copies, read in a later frame
            const auto copyOf = [&](ID3D11Buffer* a_src) -> ID3D11Buffer* {
                if (!a_src) {
                    return nullptr;
                }
                D3D11_BUFFER_DESC d{};
                a_src->GetDesc(&d);
                D3D11_BUFFER_DESC s{ d.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
                ID3D11Buffer*     out = nullptr;
                if (FAILED(a_device->CreateBuffer(&s, nullptr, &out))) {
                    return nullptr;
                }
                a_context->CopyResource(out, a_src);
                return out;
            };
            while (!jobs.empty() && inFlight.size() < kPerFrame && !a_over()) {
                InFlight p{ std::move(jobs.front()) };
                jobs.pop_front();
                p.vbCopy = copyOf(p.job.vb.p);
                p.ibCopy = p.job.rawIndices.empty() ? copyOf(p.job.ib.p) : nullptr;
                p.job.vb.reset();  // copied: the game's own may go now
                p.job.ib.reset();
                inFlight.push_back(std::move(p));
            }
        }

        // render thread, every frame: the models on their way to the GPU - read back, taken over decoded, sent up - as many as
        // a frame's share of time allows (more of it with a whole place waiting: just loaded)
        void Stream(ID3D11Device* a_device, ID3D11DeviceContext* a_context)
        {
            const TaskTimer timed{ Task::kStream };
            const auto      start = std::chrono::steady_clock::now();
            std::scoped_lock guard(meshLock);
            TakeDecoded(true);
            if (toUpload.empty() && jobs.empty() && inFlight.empty()) {
                return;
            }
            const auto share = std::chrono::microseconds(toUpload.size() + jobs.size() > 300 ? 1200 : 300);
            const auto within = [&](std::chrono::microseconds a_part) { return [=] { return std::chrono::steady_clock::now() - start >= a_part; }; };
            ReadBack(a_device, a_context, within(toUpload.empty() ? share : share / 2));
            for (const auto over = within(share); !toUpload.empty();) {
                const auto found = models.find(toUpload.front());
                toUpload.pop_front();
                const auto m = found != models.end() ? found->second.get() : nullptr;
                if (!m || m->state != kReady || m->up || m->placed.empty()) {
                    continue;  // gone, up already, or shown by nothing now (Place asks again)
                }
                const std::size_t bytes = m->geo.verts.size() * sizeof(float) + m->geo.indices.size() * sizeof(std::uint32_t);
                m->up = arena.Add(a_device, a_context, m->geo.verts, m->geo.indices);
                if (!m->up) {
                    m->state = kFailed;
                    logger::warn("map 3d: could not upload a model ({} triangles)", m->triangles);
                    continue;
                }
                m->bytes = bytes;
                m->geo = {};  // the GPU has it now
                ++perf.uploads;
                ++live.uploads;
                ++geometryVersion;
                if (over()) {
                    break;
                }
            }
        }

        // seconds since the plugin started: the clock of the fade-in (CPU stamps, shader compares)
        float Now()
        {
            static const auto start = std::chrono::steady_clock::now();
            return std::chrono::duration<float>(std::chrono::steady_clock::now() - start).count();
        }

        // ---- the renderer (render thread only)
        constexpr char kShader[] = R"(
cbuffer C : register(b0)
{
    float4 row0, row1, row2, row3;  // world point -> clip space (orthographic)
    float4 player;     // xyz, w = cut height
    float4 groundLook;    // a opacity
    float4 geometryLook;
    float4 lines;      // x grid size, y contour step (0 = off), z strength, w the shadows'
    float4 shade;      // x depth shade, y interior, z (unused), w the diagnostics' colours
    float4 occluder;   // the character on this picture: px centre, px radii (z = 0: no occlusion cut)
    float4 occluder2;  // x: the character's depth on this picture, y: feet height to keep, z: the cut takes the objects only
    float4 timing;     // x now (s), y fade-in time (s)
    float4 roadBox;    // x widened by this many world units, w on
    float4 roadLook;   // (unused)
    float4 water;      // a on
    float4 under;      // x the water's level, y 0..1 the character under it (the water not drawn, what lies below its level tinted), z materials told apart
    float4 landOrigin;    // x, y: the cell at texel 0, 0 of the land mask
    float4 fog;           // the fog of war: rgb, a how thick (0: none)
    float4 fogMap;        // xy: the world point at the fog texture's corner, z: world units a texel, w: the edge's noise
    float4 fogView;       // xy: the picture's size (px)
    float4 leaves;        // crowns, bushes, grass: a opacity
    float4 sunX, sunY, sunZ;  // world point -> the sun's map (clip space)
    float4 sunDir;        // towards the sun, w the light's colour: 0 the sun's .. 1 the moon's, under 0 neither (no sky)
    float4 sunLook;       // x how dark its shadows (0: none), y world units a texel, z a texel's size (0..1), w 1: their edges softened
};
cbuffer K : register(b1)
{
    float4 kind;    // x: 0 objects, 1 the landscape, 2 water, 3 crowns, 4 bushes, 5 grass
};
Texture2D<float2> roadMask : register(t0);  // per pixel of this picture: a road drawn there, its height
Texture2D<float>  fogTex : register(t1);    // the fog of war round the character: how far each square was seen
Texture2D<float>  sunMap : register(t5);    // what the sun sees: how far off the first thing in its way is
SamplerComparisonState sunCmp : register(s0);
Texture2D<float>  landMask : register(t2);  // 32 x 32 exterior cells round the character: bits / 255 - 1 their own landscape is in, 2 their own water

float Hash(float2 p)
{
    p = frac(p * float2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return frac(p.x * p.y);
}

float Noise(float2 p)
{
    float2 i = floor(p);
    float2 f = frac(p);
    float2 u = f * f * (3.0 - 2.0 * f);
    return lerp(lerp(Hash(i), Hash(i + float2(1, 0)), u.x), lerp(Hash(i + float2(0, 1)), Hash(i + float2(1, 1)), u.x), u.y);
}

// ---- the fog of war: how far a world point has been seen (Fog: a texture of squares round the character), the squares
// eased between (no diamonds of a plain blend), the edge broken up by noise
float FogTexel(int2 p)
{
    return all(p >= 0) && all(p < 512) ? fogTex.Load(int3(p, 0)) : 0.0;
}

float SeenAt(float2 xy)
{
    float k = fogMap.w;
    xy += (float2(Noise(xy / 900.0), Noise(xy / 900.0 + 17.3)) - 0.5) * fogMap.z * 1.5 * k;
    float2 t = (xy - fogMap.xy) / fogMap.z - 0.5;
    float2 i = floor(t);
    float2 f = t - i;
    f = f * f * (3.0 - 2.0 * f);
    int2  p = int2(i);
    float v = lerp(lerp(FogTexel(p), FogTexel(p + int2(1, 0)), f.x), lerp(FogTexel(p + int2(0, 1)), FogTexel(p + int2(1, 1)), f.x), f.y);
    v += (Noise(xy / 240.0) - 0.5) * 0.2 * k;
    return smoothstep(0.1, 0.8, v);
}

// a surface under the fog: its colour gone towards the fog's, as opaque as it is thick
float4 Fogged(float4 c, float2 xy)
{
    if (fog.a <= 0.0) {
        return c;
    }
    float f = (1.0 - SeenAt(xy)) * fog.a;
    return float4(lerp(c.rgb, fog.rgb, f), lerp(c.a, 1.0, f));
}

// the fog over what nothing was drawn on (the picture's empty background): a triangle over the whole picture, each
// pixel's world point taken at the character's height
float4 VSFog(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}

float4 PSFog(float4 pos : SV_Position) : SV_Target
{
    if (fog.a <= 0.0) {
        discard;
    }
    float2 ndc = float2(pos.x / fogView.x * 2.0 - 1.0, 1.0 - pos.y / fogView.y * 2.0);
    float2 rhs = float2(ndc.x - row0.z * player.z - row0.w, ndc.y - row1.z * player.z - row1.w);
    float  det = row0.x * row1.y - row0.y * row1.x;
    if (abs(det) < 1e-24) {
        discard;
    }
    float2 xy = float2(rhs.x * row1.y - row0.y * rhs.y, row0.x * rhs.y - rhs.x * row1.x) / det;
    float  f = (1.0 - SeenAt(xy)) * fog.a;
    if (f <= 0.003) {
        discard;
    }
    return float4(fog.rgb, f);
}

struct VSOut
{
    float4                pos : SV_Position;
    float3                world : TEXCOORD0;
    float                 depth : TEXCOORD1;     // along the view
    nointerpolation float fadeFrom : TEXCOORD2;  // Now() its instance went on the map while it fades in (0: not fading)
    nointerpolation float mark : TEXCOORD3;      // the detailed log: the reference picked in the console, drawn red
    nointerpolation float lod : TEXCOORD4;       // the game's distant land or water
    nointerpolation float tint : TEXCOORD5;      // what grows: 1 snowy, 2 autumn, 3 dead; an object: its material
};

// a world point onto the picture
VSOut Project(float3 w, float fadeFrom)
{
    VSOut  o;
    float4 q = float4(w, 1.0);
    o.pos = float4(dot(row0, q), dot(row1, q), dot(row2, q), dot(row3, q));
    o.depth = o.pos.z;
    o.world = w;
    o.fadeFrom = fadeFrom;
    o.mark = 0.0;
    o.lod = 0.0;
    o.tint = 0.0;
    return o;
}

// a model's vertex placed by its instance (its space -> the world: three rows)
struct VSIn
{
    float3 p : POSITION;
    float4 r0 : ROW0;
    float4 r1 : ROW1;
    float4 r2 : ROW2;
    float4 extra : EXTRA;  // x: fadeFrom
};

VSOut VS(VSIn v)
{
    float4 q = float4(v.p, 1.0);
    // the distant land a little lower: the cells' own landscape fading in over it lies on top
    VSOut  o = Project(float3(dot(v.r0, q), dot(v.r1, q), dot(v.r2, q) - 48.0 * max(v.extra.w, 0.0)), v.extra.x);
    o.mark = v.extra.y;
    o.lod = v.extra.z;
    o.tint = -v.extra.w;  // below 0: the distant land, lowered
    return o;
}

// the sun's map: depth alone, of what throws shadows (objects, trees, bushes)
struct SunOut
{
    float4 pos : SV_Position;
    float  cut : SV_ClipDistance0;
};

SunOut VSSun(VSIn v)
{
    float4 q = float4(v.p, 1.0);
    float4 w = float4(dot(v.r0, q), dot(v.r1, q), dot(v.r2, q), 1.0);
    SunOut o;
    o.pos = float4(dot(sunX, w), dot(sunY, w), dot(sunZ, w), 1.0);
    // what the picture does not show throws no shadow either: over the cut; far off things where the cell's own are in
    o.cut = 1.0;
    if (v.extra.z > 1.5) {
        o.cut = 1.0;  // left out cell by cell already
    } else if (v.extra.z > 0.5) {
        int2 c = int2(floor(w.xy / 4096.0)) - int2(landOrigin.xy);
        if (all(c >= 0) && all(c < 32)) {
            uint own = uint(landMask.Load(int3(c, 0)) * 255.0 + 0.5);
            o.cut = (own & (v.extra.w < -0.5 ? 1u : 4u)) ? -1.0 : 1.0;
        }
    } else if (player.w < 1.0e6) {
        o.cut = player.z + player.w - w.z;
    }
    return o;
}

// how much of the sun a surface gets, 0 .. 1 (n: its normal, towards the view)
float Sunlit(float3 w, float3 n)
{
    bool   soft = sunLook.w > 0.5;
    float4 q = float4(w + n * (sunLook.y * (soft ? 2.6 : 1.2) + 1.5), 1.0);
    float2 uv = float2(dot(sunX, q) * 0.5 + 0.5, 0.5 - dot(sunY, q) * 0.5);
    float  z = saturate(dot(sunZ, q)) - 0.00006;
    if (!soft) {
        return sunMap.SampleCmpLevelZero(sunCmp, uv, z);
    }
    float sum = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y) {
        [unroll] for (int x = -1; x <= 1; ++x) {
            sum += (2 - abs(x)) * (2 - abs(y)) * sunMap.SampleCmpLevelZero(sunCmp, uv + float2(x, y) * sunLook.z * 1.4, z);
        }
    }
    return sum / 16.0;
}

// the road triangles: in world space already
VSOut VSRoad(float3 p : POSITION)
{
    return Project(p, 0.0);
}

)"
                               R"(// strokes: parallel lines across u, about 1.5 px wide and a_px apart on screen, anchored in the world (they
// do not swim when the map moves); the spacing snaps to powers of two and the two nearest blend as the zoom changes
float StrokeAt(float u, float spacing, float pix)
{
    float d = abs(frac(u / spacing + 0.5) - 0.5) * spacing / pix;  // px to the nearest line
    return 1.0 - smoothstep(0.35, 1.1, d);
}

float Strokes(float u, float v, float pix, float px)
{
    float lv = log2(max(px * pix, 1e-3));
    float s0 = exp2(floor(lv));
    float b = frac(lv);
    float wobble = sin(v / (s0 * 5.0)) * s0 * 0.12;
    return lerp(StrokeAt(u + wobble, s0, pix), StrokeAt(u + wobble, s0 * 2.0, pix), b);
}

// the character under water: what lies below the water's level tinted by it, evenly (the water's own meshes, one
// over another in places, are not drawn then - they would add up unevenly)
float3 Under(float3 col, float z, bool isWater, float3 tint)
{
    if (isWater || under.y <= 0.0 || z > under.x) {
        return col;
    }
    return lerp(col, tint, 0.2 * under.y);
}

// water: wavy lines along the shore direction nobody knows - so along x, bent
float WaterLines(float3 w, float pix)
{
    float u = w.y + sin(w.x / 260.0) * 45.0 + sin(w.x / 97.0 + 1.3) * 12.0;
    return Strokes(u, w.x, pix, 9.0) * (0.45 + 0.55 * Noise(w.xy / 300.0));
}

// the road mask at a pixel: a road there at the surface's height (not one under a roof, nor a bridge's above)
float RoadAt(int2 p, float z)
{
    float2 r = roadMask.Load(int3(p, 0));
    return r.x * (1.0 - smoothstep(60.0, 140.0, abs(z - r.y)));
}

static const float2 kAround[8] = { float2(1, 0), float2(-1, 0), float2(0, 1), float2(0, -1),
                                   float2(0.7071, 0.7071), float2(-0.7071, 0.7071), float2(0.7071, -0.7071), float2(-0.7071, -0.7071) };

// a road on the pixel, the road widened by a_r px
float RoadFill(int2 p, float z, float a_r)
{
    float f = RoadAt(p, z);
    if (a_r >= 1.0) {
        [unroll] for (int k = 0; k < 8; ++k) {
            f = max(f, RoadAt(p + int2(round(kAround[k] * a_r)), z));
        }
    }
    return f;
}

// the road pass: the navmesh's road triangles into the road mask
float2 PSRoad(VSOut i) : SV_Target
{
    if (under.y > 0.5 && i.world.z > under.x - 8.0) {
        discard;  // under water: no roads up on the shore
    }
    if (occluder2.z < 0.5 && i.world.z > player.z + player.w + 60.0) {
        discard;  // cut away with what stands over the character (inside)
    }
    return float2(1.0, i.world.z);
}

// an object's tone by its material (Material), on top of the one colour all of them have
static const float3 kTone[10] = { float3(1.0, 1.0, 1.0), float3(0.86, 0.70, 0.53), float3(0.66, 0.60, 0.53), float3(0.68, 0.74, 0.80), float3(1.04, 1.03, 1.0),
                                  float3(0.86, 0.86, 0.86), float3(0.72, 0.69, 0.55), float3(1.0, 0.68, 0.56), float3(1.22, 1.26, 1.32), float3(0.58, 0.48, 0.38) };

float4 PS(VSOut i) : SV_Target
{
    float3 w = i.world;
    bool   isWater = kind.x > 1.5 && kind.x < 2.5;
    bool   isLeaf = kind.x > 2.5;
    // the distant land and water: not where a cell's own landscape is in
    if (i.lod > 0.5 && i.lod < 1.5) {
        int2 c = int2(floor(w.xy / 4096.0)) - int2(landOrigin.xy);
        // the mask: 1 the cell's own landscape is in, 2 its own water is; the distant land gives way to the one, the
        // distant water only to the other (loaded land with its water still missing keeps the distant water);
        // 4 the cell is in, its neighbours or not: the distant trees go, its own stand there
        if (all(c >= 0) && all(c < 32)) {
            uint own = uint(landMask.Load(int3(c, 0)) * 255.0 + 0.5);
            if (own & (isLeaf ? 4u : isWater ? 2u : 1u)) {
                discard;
            }
        }
    }
    // the cut, 1: inside, everything over the head (a ceiling would hide the whole room); outside the objects only (an
    // underground world's roof), the landscape and the distant land stay
    if (w.z > player.z + player.w && (occluder2.z < 0.5 || ((kind.x < 0.5 || isLeaf) && i.lod < 0.5))) {
        if (i.mark > 0.5) {
            return float4(0.2, 0.4, 1.0, 1.0);  // picked, but cut away over the head: blue
        }
        discard;
    }
    // the cut, 2: exactly what covers the character on this picture - inside their outline on screen, nearer to the
    // view than they are and above their feet (a roof, a crown, a bridge, an arch): a tunnel down to them
    float occRim = 0.0;
    if (occluder.z > 0.0 && w.z > occluder2.y) {
        float r = length((i.pos.xy - occluder.xy) / occluder.zw);
        if (i.depth < occluder2.x) {
            if (r < 1.0) {
                if (i.mark > 0.5) {
                    return float4(0.2, 1.0, 0.3, 1.0);  // picked, but cut away over the character: green
                }
                discard;
            }
            occRim = 1.0 - smoothstep(1.0, 1.12, r);  // a bright edge around the tunnel
        }
    }
    // the character under water: only what lies under its surface - what stands over it (ice floes, boats, the
    // shore, bridges) fades out as they dive (the water's own meshes go too, by their kind)
    float above = under.y > 0.0 && !isWater && w.z > under.x - 8.0 ? 1.0 - under.y : 1.0;
    if (above <= 0.01) {
        discard;
    }
    // a mesh new to the map (a cell just loaded, a house, water arriving late) fades in
    float fade = i.fadeFrom > 0.0 ? saturate((timing.x - i.fadeFrom) / timing.y) : 1.0;
    if (fade <= 0.003) {
        if (i.mark > 0.5) {
            return float4(1.0, 0.9, 0.1, 1.0);  // picked, but not faded in: yellow
        }
        discard;
    }
    float3 nc = cross(ddx(w), ddy(w));
    if (i.mark > 0.5 && (any(isnan(w)) || any(isinf(w)))) {
        return float4(0.0, 1.0, 1.0, 1.0);  // picked: a vertex not a number - cyan
    }
    if (i.mark > 0.5 && dot(nc, nc) < 1e-12) {
        return float4(1.0, 0.0, 1.0, 1.0);  // picked: no slope to take a normal from - magenta
    }
    float3 n = normalize(nc);
    float  up = abs(n.z);
    float  flat = smoothstep(0.55, 0.85, up);
    float3 L = sunDir.xyz;
    // (inside there is no sun: light from above, no side of anything in the dark)
    float  light = shade.y > 0.5 ? 0.74 + 0.22 * up + 0.10 * abs(dot(n, L)) : 0.55 + 0.6 * abs(dot(n, L));
    float  shadow = 0.0;
    if (sunLook.x > 0.0) {
        // with shadows: one side of a house lit, the other not (its normal towards the view), and where something stands in
        // the sun's way, the light of the sky alone
        float3 f = dot(n, row2.xyz) > 0.0 ? -n : n;
        float  sun = saturate(dot(f, L));
        // (the distant land lies lowered: its shadows as if it did not, or they would break where it meets the cells' own)
        shadow = sun > 0.0 || isWater ? (1.0 - Sunlit(w + float3(0.0, 0.0, 48.0 * max(-i.tint, 0.0)), f)) * 0.78 * saturate(sunLook.x) : 0.0;
        light = lerp(light, 0.47 + 0.20 * (f.z * 0.5 + 0.5) + 0.44 * sun * (1.0 - shadow), saturate(sunLook.x));
        light *= 1.0 - 0.25 * shadow * max(sunLook.x - 1.0, 0.0);
    }
    float3 tone3 = kind.x < 0.5 && under.z > 0.5 ? kTone[clamp(int(i.tint + 0.5), 0, 9)] : float3(1.0, 1.0, 1.0);
    // the diagnostics: each surface coloured by what it is - objects red, the landscape green, water blue, the game's distant
    // land and objects (LOD) yellow, what grows violet - so a screenshot tells what covers the map
    if (shade.w > 0.5) {
        float3 c = isLeaf ? float3(0.75, 0.3, 0.9) : i.lod > 0.5 ? float3(1.0, 0.85, 0.1) : isWater ? float3(0.2, 0.4, 1.0) : kind.x > 0.5 ? float3(0.2, 0.85, 0.3) : float3(0.95, 0.25, 0.2);
        return float4(c * light, 1.0);
    }
    // world units per pixel, for lines of a steady width on screen (taken here: no gradients inside branches)
    float3 fw = float3(fwidth(w.x), fwidth(w.y), fwidth(w.z));
    float  pix = max(max(fw.x, fw.y), 1e-4);

    // ground: the landscape; inside (no landscape there) the flat floors
    float isGround = isWater || isLeaf ? 0.0 : kind.x > 0.5 ? 1.0 : shade.y > 0.5 ? step(0.5, flat) : 0.0;
    float  opacity = isLeaf ? leaves.a : isGround > 0.5 || isWater ? groundLook.a : geometryLook.a;

    // lines on the ground: a grid and height lines, like a survey map
    float lineW = pix * 1.2 + 0.01;
    float grid = 0.0, contour = 0.0;
    if (lines.x > 0.0) {
        float2 g = abs(frac(w.xy / lines.x + 0.5) - 0.5) * lines.x;
        grid = (1.0 - saturate(min(g.x, g.y) / lineW)) * flat * isGround;
    }
    if (lines.y > 0.0) {
        float h = abs(frac(w.z / lines.y + 0.5) - 0.5) * lines.y;
        contour = (1.0 - saturate(h / (fw.z * 1.5 + 0.01))) * isGround;
    }

    // a road: from the picture's road mask (the road triangles drawn into it - exact at any zoom), only where the
    // surface is at the road's height (not a roof over it) and not too steep; widened by roadBox.x world units; its
    // border softened over a pixel (half its own, half the ring around)
    float onRoad = roadBox.w * (isWater || isLeaf ? 0.0 : 1.0) * smoothstep(0.3, 0.6, up);
    float roadFill = 0.0;
    if (onRoad > 0.0) {
        int2  rp = int2(i.pos.xy);
        float widen = min(roadBox.x / pix, 8.0);
        float around = 0.0;
        [unroll] for (int k = 0; k < 8; ++k) {
            around += RoadFill(rp + int2(round(kAround[k])), w.z, widen);
        }
        roadFill = (RoadFill(rp, w.z, widen) * 0.5 + around * 0.0625) * onRoad;
    }

    float dz = w.z - player.z;
    float depthMul = dz < 0.0 ? lerp(1.0, 1.0 - shade.x, saturate(-dz / 1500.0)) : 1.0 + 0.2 * saturate(dz / 400.0);
    float rim = saturate(1.0 - (player.z + player.w - w.z) / 25.0);

    float3 col;
    // the palette of the game's own local map: one dark sepia - the floor dark, what stands on it
    // lighter (inside, where the floor is most of the map, less apart), roads and the cut's edges lightest, water a dull slate; a little grain like the game's map
    float tone;
    if (isWater) {
        tone = 0.16 * (0.9 + 0.3 * WaterLines(w, pix)) * (1.0 - 0.3 * shadow);
    } else {
        tone = (isLeaf ? (i.tint > 0.5 && i.tint < 1.5 ? 0.58 : kind.x > 4.5 ? 0.47 : 0.40) * (0.88 + 0.24 * Noise(w.xy / 700.0)) : isGround > 0.5 ? (shade.y > 0.5 ? 0.46 : 0.30) : (shade.y > 0.5 ? 0.62 : 0.56)) * light;
        tone -= (grid * 0.05 + contour * 0.08) * lines.z;
        tone = lerp(tone, 0.62 * light, roadFill * 0.8);
    }
    tone = (tone + rim * 0.30 + occRim * 0.35) * depthMul;
    tone *= 0.93 + 0.07 * Noise(w.xy / 37.0);
    float t = saturate(tone);
    col = lerp(float3(0.045, 0.042, 0.036), float3(0.93, 0.87, 0.73), t * t * (3.0 - 2.0 * t));
    col *= lerp(lerp(tone3, float3(1.0, 1.0, 1.0), 0.3), float3(1.0, 1.0, 1.0), roadFill);  // milder on the old paper
    if (isWater) {
        col = lerp(col, float3(0.17, 0.20, 0.21), 0.55);
    }
    if (isLeaf && (i.tint < 0.5 || i.tint > 1.5)) {
        col *= i.tint > 1.5 ? float3(1.08, 0.96, 0.74) : float3(0.84, 1.0, 0.70);  // a breath of colour: told from the houses
    }
    col = Under(col, w.z, isWater, float3(0.17, 0.20, 0.21));
    col = i.mark > 0.5 ? lerp(col, float3(1.0, 0.1, 0.1), 0.75) : col;  // picked in the console: tinted red, through the same cuts
    // the light's colour: warm by day, the shade a little cooler; the moon's by night
    if (sunDir.w >= 0.0 && i.mark < 0.5) {
        float3 day = lerp(float3(1.08, 1.00, 0.86), float3(0.97, 0.98, 1.00), shadow);
        float3 moon = lerp(float3(0.62, 0.82, 1.24), float3(0.50, 0.68, 1.12), shadow);
        col *= lerp(day, moon, sunDir.w);
    }
    // one way out: the fog of war over it (its code once in the shader)
    return Fogged(float4(col, opacity * fade * above * (isWater ? 1.0 - under.y : 1.0)), w.xy);  // water: gone from under it
}
)"
                               R"(
// ---- corners darkened, edges brightened, by the picture's own depth: only on what stands on the map (the stencil), so the
// land's own steps, where the cells' meets the distant, draw no lines. Multiplied into the picture (0.5: as it was)
cbuffer P : register(b2)
{
    float4 toX, toY;     // clip space -> the world's x, y
    float4 cavity;       // x: the ring's radius (px), y: ...in world units, z: depth a world unit
};
Texture2DMS<float> depthMs : register(t3);
Texture2D<float>   depth1 : register(t4);

float DepthAt(int2 p, uint s, uniform bool ms)
{
    p = clamp(p, int2(0, 0), int2(fogView.xy) - 1);
    return ms ? depthMs.Load(p, s) : depth1.Load(int3(p, 0));
}

float4 Shade(float4 pos, uint s, uniform bool ms)
{
    int2  p = int2(pos.xy);
    float d = DepthAt(p, s, ms);
    if (d >= 0.99999) {
        discard;
    }
    // how the surface bends: what lies on opposite sides of the pixel nearer to the view than it is (a corner) or further
    // (a roof's edge). A slope bends nowhere, whichever way it leans; a whole house's height is no corner
    static const float2 kPairs[4] = { float2(1, 0), float2(0, 1), float2(0.7071, 0.7071), float2(0.7071, -0.7071) };
    float dark = 0.0, bright = 0.0;
    [unroll] for (int k = 0; k < 4; ++k) {
        int2  o = int2(round(kPairs[k] * cavity.x));
        float a = DepthAt(p + o, s, ms), b = DepthAt(p - o, s, ms);
        a = a >= 0.99999 ? d : a;
        b = b >= 0.99999 ? d : b;
        float bend = (d - 0.5 * (a + b)) / cavity.z / cavity.y;  // in the ring's own size
        dark += saturate(bend * 1.6 - 0.1) * saturate(2.0 - bend * 0.4);
        bright += saturate(-bend * 1.6 - 0.1);
    }
    float f = 1.0 - 0.11 * dark * lines.w + 0.07 * bright * lines.w;
    // not on what the fog of war hides: its shape would show through
    if (fog.a > 0.0) {
        float4 clip = float4(pos.x / fogView.x * 2.0 - 1.0, 1.0 - pos.y / fogView.y * 2.0, d, 1.0);
        f = lerp(1.0, f, lerp(1.0, SeenAt(float2(dot(toX, clip), dot(toY, clip))), fog.a));
    }
    return float4((0.5 * saturate(f * 0.5) * 2.0).xxx, 1.0);
}

float4 PSShade(float4 pos : SV_Position) : SV_Target
{
    return Shade(pos, 0, false);
}

// (each sample by itself: the lines it draws are as smooth as the edges)
float4 PSShadeMs(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Target
{
    return Shade(pos, s, true);
}
)";

        struct Constants
        {
            float row[4][4];
            float player[4];
            float ground[4];
            float geometry[4];
            float lines[4];
            float shade[4];
            float occluder[4];
            float occluder2[4];
            float timing[4];
            float roadBox[4];
            float roadLook[4];
            float water[4];
            float under[4];
            float         landOrigin[4];  // x, y: the cell at texel 0, 0 of the land mask
            float         fog[4];
            float         fogMap[4];
            float         fogView[4];
            float         leaves[4];
            float         sunX[4], sunY[4], sunZ[4], sunDir[4], sunLook[4];
        };
        static_assert(sizeof(Constants) % 16 == 0);

        struct ShadeConstants
        {
            float toX[4], toY[4], cavity[4];
        };

        // the minimap's picture
        struct Target
        {
            int                       width = 0, height = 0;
            ID3D11Texture2D*          color = nullptr;  // multisampled
            ID3D11RenderTargetView*   rtv = nullptr;
            ID3D11Texture2D*          depth = nullptr;
            ID3D11DepthStencilView*   dsv = nullptr;
            ID3D11ShaderResourceView* depthSrv = nullptr;  // the corners' pass reads it...
            ID3D11DepthStencilView*   dsvRead = nullptr;   // ...while its stencil says where to
            ID3D11Texture2D*          resolved = nullptr;
            ID3D11ShaderResourceView* srv = nullptr;
            ID3D11Texture2D*          roadMask = nullptr;  // the road mask: covered, the road's height
            ID3D11RenderTargetView*   roadMaskRtv = nullptr;
            ID3D11ShaderResourceView* roadMaskSrv = nullptr;
            // the last picture drawn: shown again as it is while nothing about it changes
            std::vector<std::uint32_t> lastKey;
            std::uint64_t             lastSig = 0;
            bool                      lastSettled = false;  // nothing was fading in or waiting to go up
            bool                      drawn = false;
            float                                 tall = 300.0f;  // how far over or under the character what it shows lies
            View                                  lastView;  // the view it was drawn for
            std::chrono::steady_clock::time_point lastLook{};  // when it was last looked at whether to draw a new one

            void Release()
            {
                for (IUnknown* p : std::initializer_list<IUnknown*>{ srv, resolved, depthSrv, dsvRead, dsv, depth, rtv, color, roadMaskSrv, roadMaskRtv, roadMask }) {
                    if (p) {
                        p->Release();
                    }
                }
                *this = {};
            }
        };

        // the view with room round it (View::margin): what its picture is drawn for - turned or moved a little, the view still
        // lies on it. A whole number of pixels either side: shown unturned, a pixel is a pixel
        View Widened(const View& a_view)
        {
            View      v = a_view;
            const int x = static_cast<int>(std::ceil(static_cast<float>(a_view.width) * a_view.margin)), y = static_cast<int>(std::ceil(static_cast<float>(a_view.height) * a_view.margin));
            if (x <= 0 && y <= 0) {
                return v;
            }
            v.width += 2 * x;
            v.height += 2 * y;
            const float by[2]{ static_cast<float>(a_view.width) / static_cast<float>(v.width), static_cast<float>(a_view.height) / static_cast<float>(v.height) };
            for (int i = 0; i < 2; ++i) {
                for (auto& n : v.rows[i]) {
                    n *= by[i];
                }
            }
            v.range /= std::min(by[0], by[1]);
            v.occluder[0] += static_cast<float>(x);
            v.occluder[1] += static_cast<float>(y);
            return v;
        }

        // the picture drawn for a_old (widened) as it lies under the view a_new, widened a_wide. False: it cannot stand for
        // it any more - another place or size, turned past its room, or what stands tall on it would lean visibly wrong
        bool StandsFor(const View& a_old, const View& a_new, const View& a_wide, float a_tall, float (&a_uv)[6])
        {
            constexpr float kOff = 1.0f, kSlack = 1.5f;  // px what lies a_tall over or under the character may be off by; px past the edge
            if (a_old.width != a_wide.width || a_old.height != a_wide.height || a_old.space != a_new.space || a_old.distant != a_new.distant || a_old.night != a_new.night || !std::equal(std::begin(a_old.sunDir), std::end(a_old.sunDir), a_new.sunDir)) {
                return false;
            }
            float lean[2];
            if (!Reproject::Map(a_old.rows, a_new.rows, a_new.player.z, a_uv, lean)) {
                return false;
            }
            const float w = static_cast<float>(a_old.width), h = static_cast<float>(a_old.height);
            return std::hypot(lean[0] * w, lean[1] * h) * 0.5f * a_tall <= kOff && Reproject::Covers(a_uv, a_new.round, kSlack / std::min(w, h));
        }

        // the view on its own fresh picture: the room round it left off
        void Fresh(const View& a_view, const View& a_wide, float (&a_uv)[6])
        {
            const float w = static_cast<float>(a_view.width) / static_cast<float>(a_wide.width), h = static_cast<float>(a_view.height) / static_cast<float>(a_wide.height);
            const float uv[6]{ (1.0f - w) * 0.5f, w, 0.0f, (1.0f - h) * 0.5f, 0.0f, h };
            std::copy(std::begin(uv), std::end(uv), a_uv);
        }

        struct Renderer
        {
            bool                     tried = false, ready = false;
            UINT                     samples = 1, most = 1;  // now (View::smooth), and what the machine can
            ID3D11VertexShader*      vs = nullptr;
            ID3D11PixelShader*       ps = nullptr;
            ID3D11InputLayout*       layout = nullptr;
            ID3D11Buffer*            cb = nullptr;
            ID3D11Buffer*            kindCb = nullptr;  // b1: which kind of mesh is being drawn
            ID3D11RasterizerState*   raster = nullptr;
            ID3D11DepthStencilState* depthState = nullptr;
            ID3D11BlendState*        blend = nullptr;
            ID3D11PixelShader*       psRoad = nullptr;     // the roads into the picture's road mask
            ID3D11VertexShader*      vsRoad = nullptr;     // ...their triangles in world space already
            ID3D11InputLayout*       roadLayout = nullptr;
            ID3D11Buffer*            instanceVb = nullptr;  // the instances drawn: placed and faded per instance
            UINT                     instanceCapacity = 0;
            ID3D11BlendState*        roadBlend = nullptr;  // max: of two roads on a pixel (a bridge over one) the upper
            ID3D11Buffer*            roadVb = nullptr;     // every road triangle of the world space shown
            UINT                     roadCorners = 0;
            std::uint32_t            roadUploaded = 0;
            Target                   targets[2];  // the minimap's picture, the local map's (both may be up in one frame: one fading out)
            // the fog of war: its shaders, the texture round the character (shared by both pictures)
            ID3D11VertexShader*       vsFog = nullptr;
            ID3D11PixelShader*        psFog = nullptr;
            // the sun's shadows: a map of what it sees for each picture, drawn again only once the picture leaves it or what
            // stands there changes (any of these missing: no shadows)
            struct Sun
            {
                ID3D11Texture2D*          tex = nullptr;
                ID3D11DepthStencilView*   dsv = nullptr;
                ID3D11ShaderResourceView* srv = nullptr;
                UINT                      size = 0;
                bool                      failed = false;
                bool                      drawn = false;
                bool                      whole = false;  // everything that belongs on it was on the GPU
                std::uint64_t             key = 0;
                RE::FormID                space = 0;
                float                     u = 0.0f, v = 0.0f, half = 0.0f;  // the square it covers, across the light
                float                     dir[3]{};
                float                     low = 0.0f, high = -1.0f;  // the heights it was aimed at (HoldHeights)
                float                     x[4]{}, y[4]{}, z[4]{};
                float                     at = 0.0f;  // Now() it was drawn
            } suns[2];
            ID3D11VertexShader*       vsSun = nullptr;
            ID3D11RasterizerState*    sunRaster = nullptr;
            ID3D11SamplerState*       sunCmp = nullptr;
            ID3D11Buffer*             sunVb = nullptr;
            UINT                      sunCapacity = 0;
            ID3D11DepthStencilState*  shadeDepth = nullptr;  // the corners': only where the stencil has it
            ID3D11PixelShader*        psShade[2]{};          // [1]: of a multisampled picture. The corners and edges (any of these missing: none)
            ID3D11BlendState*         shadeBlend = nullptr;
            ID3D11Buffer*             shadeCb = nullptr;
            ID3D11DepthStencilState*  noDepth = nullptr;
            ID3D11BlendState*         fogBlend = nullptr;  // over the empty only: what is drawn stays (it was fogged as drawn)
            ID3D11Texture2D*          fogTex = nullptr;
            ID3D11ShaderResourceView* fogSrv = nullptr;
            ID3D11Texture2D*          landTex = nullptr;  // 32 x 32 exterior cells round the character: their own landscape in
            ID3D11ShaderResourceView* landSrv = nullptr;
            Fog::Window               fogWindow;
            std::vector<std::uint8_t> fogTexels;
            ID3D11Texture2D*          fogProbe = nullptr;  // the detailed log: one texel of the fog read back (staging)
            bool                      probePending = false;
            ID3D11Texture2D*          picProbe[2]{};       // the detailed log: each picture read back (staging), to count what it holds
            int                       picProbeSize[2][2]{};
            bool                      picPending[2]{};
            std::string               adapter;             // the GPU, its feature level
        } r;

        // the shaders are compiled on a thread of their own as soon as the game's data is loaded (half a second of
        // D3DCompile on the render thread was a freeze on the first frame of the map)
        struct Compiled
        {
            std::atomic_bool done = false;
            bool             ok = false;
            ID3DBlob*        blobs[9]{};  // VS, PS, PSRoad, VSRoad, VSFog, PSFog, PSShade, PSShadeMs, VSSun (the last three may be missing)
        };
        Compiled       compiled;
        std::once_flag compileOnce;

        void StartCompile()
        {
            std::call_once(compileOnce, [] {
                std::thread([] {
                    const auto start = std::chrono::steady_clock::now();
                    const auto module = LoadLibraryW(L"d3dcompiler_47.dll");
                    const auto compile = module ? reinterpret_cast<pD3DCompile>(GetProcAddress(module, "D3DCompile")) : nullptr;
                    compiled.ok = compile != nullptr;
                    if (!compile) {
                        logger::error("map 3d: d3dcompiler_47.dll not found");
                    }
                    const char* stages[9][2] = { { "VS", "vs_5_0" }, { "PS", "ps_5_0" }, { "PSRoad", "ps_5_0" }, { "VSRoad", "vs_5_0" }, { "VSFog", "vs_5_0" }, { "PSFog", "ps_5_0" }, { "PSShade", "ps_5_0" },
                                             { "PSShadeMs", "ps_5_0" }, { "VSSun", "vs_5_0" } };
                    for (int i = 0; compiled.ok && i < 9; ++i) {
                        ID3DBlob* errors = nullptr;
                        if (FAILED(compile(kShader, sizeof(kShader) - 1, "MapMesh", nullptr, nullptr, stages[i][0], stages[i][1], D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &compiled.blobs[i], &errors))) {
                            logger::error("map 3d: shader {}: {}", stages[i][0], errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
                            compiled.ok = i >= 6;  // the shadows: the map does without them
                        }
                        if (errors) {
                            errors->Release();
                        }
                    }
                    logger::info("map 3d: shaders compiled in {:.0f} ms", std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count());
                    compiled.done = true;
                }).detach();
            });
        }

        GpuTimer gpuTimer;

        bool InitRenderer(ID3D11Device* a_device)
        {
            StartCompile();
            if (!compiled.done) {
                return false;  // not yet: the map shows once they are
            }
            r.tried = true;
            auto& blobs = compiled.blobs;
            if (!compiled.ok) {
                for (auto& b : blobs) {
                    if (b) {
                        b->Release();
                        b = nullptr;
                    }
                }
                return false;
            }
            UINT quality = 0;
            if (SUCCEEDED(a_device->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 4, &quality)) && quality > 0) {
                r.samples = r.most = 4;
            }
            // a model's vertices (slot 0), its instances' rows and fade (slot 1, one a instance)
            const D3D11_INPUT_ELEMENT_DESC elements[]{
                { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
                { "ROW", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
                { "ROW", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
                { "ROW", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
                { "EXTRA", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 48, D3D11_INPUT_PER_INSTANCE_DATA, 1 },
            };
            const D3D11_INPUT_ELEMENT_DESC road{ "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 };
            bool ok = SUCCEEDED(a_device->CreateVertexShader(blobs[0]->GetBufferPointer(), blobs[0]->GetBufferSize(), nullptr, &r.vs)) &&
                      SUCCEEDED(a_device->CreatePixelShader(blobs[1]->GetBufferPointer(), blobs[1]->GetBufferSize(), nullptr, &r.ps)) &&
                      SUCCEEDED(a_device->CreateInputLayout(elements, static_cast<UINT>(std::size(elements)), blobs[0]->GetBufferPointer(), blobs[0]->GetBufferSize(), &r.layout)) &&
                      SUCCEEDED(a_device->CreatePixelShader(blobs[2]->GetBufferPointer(), blobs[2]->GetBufferSize(), nullptr, &r.psRoad)) &&
                      SUCCEEDED(a_device->CreateVertexShader(blobs[3]->GetBufferPointer(), blobs[3]->GetBufferSize(), nullptr, &r.vsRoad)) &&
                      SUCCEEDED(a_device->CreateInputLayout(&road, 1, blobs[3]->GetBufferPointer(), blobs[3]->GetBufferSize(), &r.roadLayout)) &&
                      SUCCEEDED(a_device->CreateVertexShader(blobs[4]->GetBufferPointer(), blobs[4]->GetBufferSize(), nullptr, &r.vsFog)) &&
                      SUCCEEDED(a_device->CreatePixelShader(blobs[5]->GetBufferPointer(), blobs[5]->GetBufferSize(), nullptr, &r.psFog));
            for (auto& b : blobs) {
                if (b) {
                    if (&b == &blobs[6] || &b == &blobs[7]) {
                        a_device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &r.psShade[&b == &blobs[7] ? 1 : 0]);
                    } else if (&b == &blobs[8]) {
                        a_device->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &r.vsSun);
                    }
                    b->Release();
                    b = nullptr;
                }
            }

            D3D11_BUFFER_DESC cbDesc{ sizeof(Constants), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
            ok = ok && SUCCEEDED(a_device->CreateBuffer(&cbDesc, nullptr, &r.cb));
            D3D11_BUFFER_DESC kindDesc{ 16, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
            ok = ok && SUCCEEDED(a_device->CreateBuffer(&kindDesc, nullptr, &r.kindCb));
            D3D11_RASTERIZER_DESC rs{};
            rs.FillMode = D3D11_FILL_SOLID;
            rs.CullMode = D3D11_CULL_NONE;
            rs.DepthClipEnable = TRUE;
            rs.MultisampleEnable = TRUE;
            ok = ok && SUCCEEDED(a_device->CreateRasterizerState(&rs, &r.raster));
            D3D11_DEPTH_STENCIL_DESC ds{};
            ds.DepthEnable = TRUE;
            ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
            ds.DepthFunc = D3D11_COMPARISON_LESS;
            // the stencil: 1 where what stands on the map is on top, 0 the land, water, grass
            ds.StencilEnable = TRUE;
            ds.StencilReadMask = ds.StencilWriteMask = 0xFF;
            ds.FrontFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS };
            ds.BackFace = ds.FrontFace;
            ok = ok && SUCCEEDED(a_device->CreateDepthStencilState(&ds, &r.depthState));
            D3D11_BLEND_DESC bd{};
            bd.RenderTarget[0].BlendEnable = FALSE;
            bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            ok = ok && SUCCEEDED(a_device->CreateBlendState(&bd, &r.blend));
            D3D11_BLEND_DESC rb{};
            rb.RenderTarget[0].BlendEnable = TRUE;
            rb.RenderTarget[0].SrcBlend = rb.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
            rb.RenderTarget[0].BlendOp = D3D11_BLEND_OP_MAX;
            rb.RenderTarget[0].SrcBlendAlpha = rb.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
            rb.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_MAX;
            rb.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN;
            ok = ok && SUCCEEDED(a_device->CreateBlendState(&rb, &r.roadBlend));
            // the fog's pass: no depth, and only where nothing was drawn (the colour added as much as the picture is empty)
            D3D11_DEPTH_STENCIL_DESC nd{};
            nd.DepthEnable = FALSE;
            nd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
            nd.DepthFunc = D3D11_COMPARISON_ALWAYS;
            ok = ok && SUCCEEDED(a_device->CreateDepthStencilState(&nd, &r.noDepth));
            D3D11_BLEND_DESC fb{};
            fb.RenderTarget[0].BlendEnable = TRUE;
            fb.RenderTarget[0].SrcBlend = fb.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_INV_DEST_ALPHA;
            fb.RenderTarget[0].DestBlend = fb.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
            fb.RenderTarget[0].BlendOp = fb.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            fb.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            ok = ok && SUCCEEDED(a_device->CreateBlendState(&fb, &r.fogBlend));
            // the shadows': the picture times twice what is drawn, its opacity left alone
            D3D11_BLEND_DESC sb{};
            sb.RenderTarget[0].BlendEnable = TRUE;
            sb.RenderTarget[0].SrcBlend = D3D11_BLEND_DEST_COLOR;
            sb.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_COLOR;
            sb.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
            sb.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
            sb.RenderTarget[0].BlendOp = sb.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
            sb.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
            D3D11_BUFFER_DESC shadeDesc{ sizeof(ShadeConstants), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
            if (FAILED(a_device->CreateBlendState(&sb, &r.shadeBlend)) || FAILED(a_device->CreateBuffer(&shadeDesc, nullptr, &r.shadeCb))) {
                logger::warn("map 3d: no corners darkened on this machine");
            }
            D3D11_DEPTH_STENCIL_DESC cd{};
            cd.DepthFunc = D3D11_COMPARISON_ALWAYS;
            cd.StencilEnable = TRUE;
            cd.StencilReadMask = 0xFF;
            cd.FrontFace = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_EQUAL };
            cd.BackFace = cd.FrontFace;
            a_device->CreateDepthStencilState(&cd, &r.shadeDepth);
            D3D11_RASTERIZER_DESC sr{};
            sr.FillMode = D3D11_FILL_SOLID;
            sr.CullMode = D3D11_CULL_NONE;
            sr.DepthClipEnable = FALSE;  // what stands nearer to the sun than the map reaches still throws its shadow
            sr.SlopeScaledDepthBias = 1.5f;
            sr.DepthBiasClamp = 0.01f;
            a_device->CreateRasterizerState(&sr, &r.sunRaster);
            D3D11_SAMPLER_DESC sm{};
            sm.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT;
            sm.AddressU = sm.AddressV = sm.AddressW = D3D11_TEXTURE_ADDRESS_BORDER;  // off the map: lit
            sm.BorderColor[0] = sm.BorderColor[1] = sm.BorderColor[2] = sm.BorderColor[3] = 1.0f;
            sm.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
            sm.MaxLOD = D3D11_FLOAT32_MAX;
            a_device->CreateSamplerState(&sm, &r.sunCmp);
            if (!r.vsSun || !r.sunRaster || !r.sunCmp) {
                logger::warn("map 3d: no shadows on this machine");
            }
            D3D11_TEXTURE2D_DESC fd{};
            fd.Width = fd.Height = Fog::kTex;
            fd.MipLevels = fd.ArraySize = 1;
            fd.Format = DXGI_FORMAT_R8_UNORM;
            fd.SampleDesc.Count = 1;
            fd.Usage = D3D11_USAGE_DEFAULT;
            fd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            r.fogTexels.assign(static_cast<std::size_t>(Fog::kTex) * Fog::kTex, 0);
            D3D11_SUBRESOURCE_DATA fdata{ r.fogTexels.data(), Fog::kTex, 0 };
            // the cells' mask (the distant land not drawn where a cell's own is in): without it the distant land is drawn everywhere
            {
                D3D11_TEXTURE2D_DESC ld = fd;
                ld.Width = ld.Height = 32;
                if (FAILED(a_device->CreateTexture2D(&ld, nullptr, &r.landTex)) || FAILED(a_device->CreateShaderResourceView(r.landTex, nullptr, &r.landSrv))) {
                    logger::warn("map 3d: the land mask could not be made");
                }
            }
            // the fog's texture: without it the map draws on, without the fog
            if (FAILED(a_device->CreateTexture2D(&fd, &fdata, &r.fogTex)) || FAILED(a_device->CreateShaderResourceView(r.fogTex, nullptr, &r.fogSrv))) {
                logger::warn("map 3d: the fog of war's texture could not be made: no fog drawn");
                if (r.fogTex) {
                    r.fogTex->Release();
                    r.fogTex = nullptr;
                }
            }

            r.ready = ok;
            if (ok) {
                {
                    // the GPU and its feature level, for reports from machines the map draws nothing on
                    IDXGIDevice*  dxgi = nullptr;
                    IDXGIAdapter* adapter = nullptr;
                    DXGI_ADAPTER_DESC desc{};
                    if (SUCCEEDED(a_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgi))) && SUCCEEDED(dxgi->GetAdapter(&adapter)) && SUCCEEDED(adapter->GetDesc(&desc))) {
                        char name[128]{};
                        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
                        r.adapter = std::format("'{}' (vendor {:04X}, device {:04X}, {} MB), feature level {:X}", name, desc.VendorId, desc.DeviceId, desc.DedicatedVideoMemory >> 20,
                            static_cast<unsigned>(a_device->GetFeatureLevel()));
                    }
                    for (IUnknown* p : std::initializer_list<IUnknown*>{ adapter, dxgi }) {
                        if (p) {
                            p->Release();
                        }
                    }
                }
                logger::info("map 3d: renderer ready ({}x MSAA), the fog of war's texture {}", r.samples, r.fogTex ? "made" : "MISSING");
            } else {
                logger::warn("map 3d: renderer FAILED - no map picture");
            }
            return ok;
        }

        struct InstanceData
        {
            float row[3][4];
            float extra[4];  // x: Now() it went on the map while it is still fading in (0: not fading), y: picked in the console, z: the game's distant land or water
        };

        // render thread: the cells round the character as the pictures' mask has them (bit 1: their own landscape is in, and all
        // round them)
        struct
        {
            std::int32_t                  x = 0, y = 0;
            std::array<std::uint8_t, 1024> at{};
        } cellMask;

        // the parts of a model to draw: all of it, or - a distant block of objects - without the cells whose own things are in
        template <class Draw>
        void EachRange(const Model& a_m, Draw&& a_draw)
        {
            const auto gone = [](const CellRange& a_r) {
                const int x = a_r.x - cellMask.x, y = a_r.y - cellMask.y;
                return x >= 0 && x < 32 && y >= 0 && y < 32 && (cellMask.at[static_cast<std::size_t>(y * 32 + x)] & 1) != 0;
            };
            if (std::ranges::none_of(a_m.ranges, gone)) {
                a_draw(0u, static_cast<UINT>(a_m.up.indices));
                return;
            }
            UINT start = 0, count = 0;
            for (const auto& part : a_m.ranges) {
                if (gone(part)) {
                    continue;
                }
                if (count > 0 && start + count != part.start) {
                    a_draw(start, count);
                    count = 0;
                }
                start = count > 0 ? start : part.start;
                count += part.count;
            }
            if (count > 0) {
                a_draw(start, count);
            }
        }

        bool EnsureSun(ID3D11Device* a_device, Renderer::Sun& a_s, UINT a_size)
        {
            if (a_s.srv || a_s.failed) {
                return a_s.srv != nullptr;
            }
            D3D11_TEXTURE2D_DESC d{ a_size, a_size, 1, 1, DXGI_FORMAT_R16_TYPELESS, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, 0, 0 };
            D3D11_DEPTH_STENCIL_VIEW_DESC dv{};
            dv.Format = DXGI_FORMAT_D16_UNORM;
            dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
            D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = DXGI_FORMAT_R16_UNORM;
            sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sv.Texture2D.MipLevels = 1;
            a_s.failed = FAILED(a_device->CreateTexture2D(&d, nullptr, &a_s.tex)) || FAILED(a_device->CreateDepthStencilView(a_s.tex, &dv, &a_s.dsv)) ||
                         FAILED(a_device->CreateShaderResourceView(a_s.tex, &sv, &a_s.srv));
            a_s.size = a_size;
            if (a_s.failed) {
                logger::warn("map 3d: the shadows' map could not be made");
                a_s.srv = nullptr;
            }
            return !a_s.failed;
        }

        // the heights a sun's map is aimed at, kept while they still do: turning the map changes a little what is on it, and
        // the shadows would be drawn anew, their edges elsewhere, every few degrees
        void HoldHeights(Renderer::Sun& a_s, RE::FormID a_space, float& a_low, float& a_high)
        {
            if (a_s.space != a_space || a_low < a_s.low || a_high > a_s.high || a_s.high - a_s.low > (a_high - a_low) * 2.0f + 1500.0f) {
                const float room = 200.0f + (a_high - a_low) * 0.2f;
                a_s.low = a_low - room;
                a_s.high = a_high + room;
            }
            a_low = a_s.low;
            a_high = a_s.high;
        }

        // (a_low .. a_high: the heights of what it shows - a place far over or under the character, looked at close, lies elsewhere
        // in the light than the ground they stand on, and out of a square aimed at that would show as lit)
        // the square of the light a view needs: false - the one drawn last covers it, and not far too coarsely
        bool AimSun(const View& a_view, Renderer::Sun& a_s, float a_low, float a_high)
        {
            const auto& m = a_view.rows;
            const float len0 = std::hypot(m[0][0], m[0][1], m[0][2]), len1 = std::hypot(m[1][0], m[1][1], m[1][2]);
            if (len0 <= 0.0f || len1 <= 0.0f) {
                return false;
            }
            // the point in the view's middle, at the height of what is there; how far the view reaches over it
            const float st = std::hypot(m[1][0], m[1][1]) / len1, det = m[0][0] * m[1][1] - m[0][1] * m[1][0];
            float       at[3]{ a_view.player.x, a_view.player.y, (a_low + a_high) * 0.5f };
            const auto& kSunDir = a_view.sunDir;
            if (st > 0.2f) {
                const float a = -(m[0][2] * at[2] + m[0][3]), b = -(m[1][2] * at[2] + m[1][3]);
                at[0] = (a * m[1][1] - b * m[0][1]) / det;
                at[1] = (m[0][0] * b - m[1][0] * a) / det;
            }
            const float need = std::min(std::hypot(1.0f / len0, 1.0f / (len1 * std::max(st, 0.35f))), a_view.range * 1.5f) + 500.0f + std::min((a_high - a_low) * 0.6f, 8000.0f);
            // across the light: u level, v up it
            const float  flat = std::hypot(kSunDir[0], kSunDir[1]);
            const float  u[3]{ -kSunDir[1] / flat, kSunDir[0] / flat, 0.0f };
            const float  v[3]{ -kSunDir[2] * u[1], kSunDir[2] * u[0], flat };
            const auto   along = [&](const float (&a_d)[3]) { return a_d[0] * at[0] + a_d[1] * at[1] + a_d[2] * at[2]; };
            const float  cu = along(u), cv = along(v);
            if (a_s.drawn && a_s.space == a_view.space && std::equal(std::begin(a_s.dir), std::end(a_s.dir), kSunDir) && std::max(std::abs(cu - a_s.u), std::abs(cv - a_s.v)) + need <= a_s.half && a_s.half <= need * 2.0f) {
                return false;
            }
            // in steps, on whole texels: the shadows' edges stay as they are from one to the next
            a_s.half = std::pow(1.2f, std::ceil(std::log(need * 1.2f) / std::log(1.2f)));
            const float texel = 2.0f * a_s.half / static_cast<float>(a_s.size);
            a_s.u = std::round(cu / texel) * texel;
            a_s.v = std::round(cv / texel) * texel;
            a_s.space = a_view.space;
            std::copy(std::begin(kSunDir), std::end(kSunDir), a_s.dir);
            const float deep = a_s.half + 8000.0f;
            for (int i = 0; i < 3; ++i) {
                a_s.x[i] = u[i] / a_s.half;
                a_s.y[i] = v[i] / a_s.half;
                a_s.z[i] = -kSunDir[i] / (2.0f * deep);
            }
            a_s.x[3] = -a_s.u / a_s.half;
            a_s.y[3] = -a_s.v / a_s.half;
            a_s.z[3] = 0.5f + along(kSunDir) / (2.0f * deep);
            return true;
        }

        // what the sun sees of what throws shadows, drawn into its map (meshLock held; the constants up)
        void DrawSun(ID3D11Device* a_device, ID3D11DeviceContext* a_context, const View& a_view, Renderer::Sun& a_s)
        {
            struct Batch
            {
                Model* model;
                UINT   start, count;
            };
            static std::vector<std::uint32_t>      chosen;
            static std::vector<Model*>             shown;
            static std::vector<InstanceData>       data;
            static std::vector<std::vector<Batch>> pages;
            chosen.clear();
            shown.clear();
            for (auto& p : pages) {
                p.clear();
            }
            a_s.whole = true;
            const float least = 2.0f * a_s.half / static_cast<float>(a_s.size);  // smaller than two texels: no shadow
            for (std::uint32_t slot = 1; slot < balls.size(); ++slot) {
                const auto& b = balls[slot];
                if (b.r < least || b.space != a_view.space || (b.distant && !a_view.distant) ||
                    !(b.kind == kObjects || (b.kind == kPlants && a_view.plants) || (b.kind == kTrees && (b.distant ? a_view.farTrees : a_view.trees)))) {
                    continue;
                }
                const float reach = 1.0f + b.r / a_s.half;
                if (std::abs(a_s.x[0] * b.x + a_s.x[1] * b.y + a_s.x[2] * b.z + a_s.x[3]) > reach || std::abs(a_s.y[0] * b.x + a_s.y[1] * b.y + a_s.y[2] * b.z + a_s.y[3]) > reach) {
                    continue;
                }
                const auto m = instances[slot].model;
                if (!m || m->state == kFailed) {
                    continue;
                }
                if (!m->up) {
                    a_s.whole = false;
                    continue;
                }
                if (m->chosen++ == 0) {
                    shown.push_back(m);
                }
                chosen.push_back(slot);
            }
            UINT start = 0;
            for (const auto m : shown) {
                const auto page = static_cast<std::size_t>(m->up.page);
                if (pages.size() <= page) {
                    pages.resize(page + 1);
                }
                pages[page].push_back({ m, start, m->chosen });
                m->start = start;
                start += std::exchange(m->chosen, 0u);
            }
            data.resize(chosen.size());
            for (const auto slot : chosen) {
                const auto& in = instances[slot];
                auto&       d = data[in.model->start++];
                d = {};
                std::memcpy(d.row, in.row, sizeof(d.row));
                d.extra[2] = !balls[slot].distant ? 0.0f : in.model->ranges.empty() ? 1.0f : 2.0f;
                d.extra[3] = balls[slot].kind == kObjects ? -1.0f : 0.0f;  // which of the cells' marks it goes by
            }
            if (data.size() > r.sunCapacity) {
                if (r.sunVb) {
                    r.sunVb->Release();
                    r.sunVb = nullptr;
                }
                const UINT        capacity = static_cast<UINT>(std::max<std::size_t>(data.size() * 3 / 2, 2048));
                D3D11_BUFFER_DESC id{ capacity * static_cast<UINT>(sizeof(InstanceData)), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
                r.sunCapacity = SUCCEEDED(a_device->CreateBuffer(&id, nullptr, &r.sunVb)) ? capacity : 0;
            }
            a_context->ClearDepthStencilView(a_s.dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (data.empty() || !r.sunVb || FAILED(a_context->Map(r.sunVb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                return;
            }
            std::memcpy(mapped.pData, data.data(), data.size() * sizeof(InstanceData));
            a_context->Unmap(r.sunVb, 0);
            const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(a_s.size), static_cast<float>(a_s.size), 0.0f, 1.0f };
            constexpr UINT       kStride = sizeof(float) * 3, kInstanceStride = sizeof(InstanceData), kOffset = 0;
            a_context->RSSetViewports(1, &viewport);
            a_context->RSSetState(r.sunRaster);
            a_context->OMSetRenderTargets(0, nullptr, a_s.dsv);
            a_context->OMSetBlendState(r.blend, nullptr, 0xFFFFFFFF);
            a_context->OMSetDepthStencilState(r.depthState, 0);
            a_context->IASetInputLayout(r.layout);
            a_context->VSSetShader(r.vsSun, nullptr, 0);
            a_context->VSSetShaderResources(2, 1, &r.landSrv);
            a_context->PSSetShader(nullptr, nullptr, 0);
            a_context->IASetVertexBuffers(1, 1, &r.sunVb, &kInstanceStride, &kOffset);
            for (std::size_t p = 0; p < pages.size(); ++p) {
                if (pages[p].empty()) {
                    continue;
                }
                const auto& page = arena.Pages()[p];
                a_context->IASetVertexBuffers(0, 1, &page.vb, &kStride, &kOffset);
                a_context->IASetIndexBuffer(page.ib, DXGI_FORMAT_R32_UINT, 0);
                for (const auto& b : pages[p]) {
                    EachRange(*b.model, [&](UINT a_first, UINT a_count) {
                        a_context->DrawIndexedInstanced(a_count, b.count, b.model->up.index + a_first, static_cast<INT>(b.model->up.vertex), b.start);
                    });
                }
            }
        }

        // what the corners' pass needs to know of a view. False: seen edge on, nothing to work from
        bool ShadeOf(const View& a_view, ShadeConstants& a_out)
        {
            const auto& m = a_view.rows;
            // clip space back to the world: x and y
            const float c[3][3]{ { m[1][1] * m[2][2] - m[1][2] * m[2][1], m[0][2] * m[2][1] - m[0][1] * m[2][2], m[0][1] * m[1][2] - m[0][2] * m[1][1] },
                { m[1][2] * m[2][0] - m[1][0] * m[2][2], m[0][0] * m[2][2] - m[0][2] * m[2][0], m[0][2] * m[1][0] - m[0][0] * m[1][2] },
                { 0.0f, 0.0f, 0.0f } };
            const float det = m[0][0] * c[0][0] + m[0][1] * c[1][0] + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
            const float unit = std::hypot(m[2][0], m[2][1], m[2][2]);
            const float px = std::hypot(m[0][0], m[0][1], m[0][2]) * static_cast<float>(a_view.width) * 0.5f;  // px a world unit
            if (std::abs(det) < 1.0e-30f || unit <= 0.0f || px <= 0.0f) {
                return false;
            }
            for (int i = 0; i < 3; ++i) {
                a_out.toX[i] = c[0][i] / det;
                a_out.toY[i] = c[1][i] / det;
            }
            a_out.toX[3] = -(a_out.toX[0] * m[0][3] + a_out.toX[1] * m[1][3] + a_out.toX[2] * m[2][3]);
            a_out.toY[3] = -(a_out.toY[0] * m[0][3] + a_out.toY[1] * m[1][3] + a_out.toY[2] * m[2][3]);
            a_out.cavity[0] = std::clamp(16.0f * px, 1.2f, 4.0f);
            a_out.cavity[1] = a_out.cavity[0] / px;
            a_out.cavity[2] = unit;
            return true;
        }

        bool EnsureTarget(ID3D11Device* a_device, Target& a_t, int a_w, int a_h)
        {
            if (a_t.srv && a_t.width == a_w && a_t.height == a_h) {
                return true;
            }
            a_t.Release();
            const bool           ms = r.samples > 1;
            D3D11_TEXTURE2D_DESC d{};
            d.Width = static_cast<UINT>(a_w);
            d.Height = static_cast<UINT>(a_h);
            d.MipLevels = d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = r.samples;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_RENDER_TARGET;
            bool ok = SUCCEEDED(a_device->CreateTexture2D(&d, nullptr, &a_t.color)) && SUCCEEDED(a_device->CreateRenderTargetView(a_t.color, nullptr, &a_t.rtv));
            // the depth, readable by the shadows where the machine can
            d.Format = DXGI_FORMAT_R24G8_TYPELESS;
            d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
            if (ok && SUCCEEDED(a_device->CreateTexture2D(&d, nullptr, &a_t.depth))) {
                D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
                sd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
                sd.ViewDimension = ms ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
                sd.Texture2D.MipLevels = ms ? 0 : 1;
                if (FAILED(a_device->CreateShaderResourceView(a_t.depth, &sd, &a_t.depthSrv))) {
                    a_t.depthSrv = nullptr;
                }
            } else {
                d.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
                d.BindFlags = D3D11_BIND_DEPTH_STENCIL;
                ok = ok && SUCCEEDED(a_device->CreateTexture2D(&d, nullptr, &a_t.depth));
            }
            D3D11_DEPTH_STENCIL_VIEW_DESC dsv{};
            dsv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
            dsv.ViewDimension = ms ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
            ok = ok && SUCCEEDED(a_device->CreateDepthStencilView(a_t.depth, &dsv, &a_t.dsv));
            dsv.Flags = D3D11_DSV_READ_ONLY_DEPTH | D3D11_DSV_READ_ONLY_STENCIL;
            if (!ok || FAILED(a_device->CreateDepthStencilView(a_t.depth, &dsv, &a_t.dsvRead))) {
                a_t.dsvRead = nullptr;
            }
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ok = ok && SUCCEEDED(a_device->CreateTexture2D(&d, nullptr, &a_t.resolved)) && SUCCEEDED(a_device->CreateShaderResourceView(a_t.resolved, nullptr, &a_t.srv));
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
            // the road mask: per pixel whether a road is there and its height (no multisampling: read by pixel)
            d.Format = DXGI_FORMAT_R32G32_FLOAT;
            ok = ok && SUCCEEDED(a_device->CreateTexture2D(&d, nullptr, &a_t.roadMask)) && SUCCEEDED(a_device->CreateRenderTargetView(a_t.roadMask, nullptr, &a_t.roadMaskRtv)) &&
                 SUCCEEDED(a_device->CreateShaderResourceView(a_t.roadMask, nullptr, &a_t.roadMaskSrv));
            if (!ok) {
                a_t.Release();
                return false;
            }
            a_t.width = a_w;
            a_t.height = a_h;
            return true;
        }

        // the pipeline state we touch, put back afterwards
        struct StateBackup
        {
            ID3D11InputLayout*        layout = nullptr;
            D3D11_PRIMITIVE_TOPOLOGY  topology{};
            ID3D11Buffer*             vb[2]{};
            UINT                      vbStride[2]{}, vbOffset[2]{};
            ID3D11Buffer*             ib = nullptr;
            DXGI_FORMAT               ibFormat{};
            UINT                      ibOffset = 0;
            ID3D11VertexShader*       vs = nullptr;
            ID3D11PixelShader*        ps = nullptr;
            ID3D11GeometryShader*     gs = nullptr;
            ID3D11Buffer*             vsCb = nullptr;
            ID3D11Buffer*             psCb = nullptr;
            ID3D11Buffer*             psCb1 = nullptr;
            ID3D11Buffer*             psCb2 = nullptr;
            ID3D11ShaderResourceView* psSrv[6]{};
            ID3D11ShaderResourceView* vsSrv = nullptr;
            ID3D11SamplerState*       psSampler = nullptr;
            ID3D11RasterizerState*    raster = nullptr;
            D3D11_VIEWPORT            viewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
            UINT                      viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
            ID3D11RenderTargetView*   rtv = nullptr;
            ID3D11DepthStencilView*   dsv = nullptr;
            ID3D11BlendState*         blend = nullptr;
            float                     blendFactor[4]{};
            UINT                      sampleMask = 0;
            ID3D11DepthStencilState*  depth = nullptr;
            UINT                      stencilRef = 0;

            void Save(ID3D11DeviceContext* c)
            {
                c->IAGetInputLayout(&layout);
                c->IAGetPrimitiveTopology(&topology);
                c->IAGetVertexBuffers(0, 2, vb, vbStride, vbOffset);
                c->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
                UINT n = 0;
                c->VSGetShader(&vs, nullptr, &n);
                n = 0;
                c->PSGetShader(&ps, nullptr, &n);
                n = 0;
                c->GSGetShader(&gs, nullptr, &n);
                c->VSGetConstantBuffers(0, 1, &vsCb);
                c->PSGetConstantBuffers(0, 1, &psCb);
                c->PSGetConstantBuffers(1, 1, &psCb1);
                c->PSGetConstantBuffers(2, 1, &psCb2);
                c->PSGetShaderResources(0, 6, psSrv);
                c->VSGetShaderResources(2, 1, &vsSrv);
                c->PSGetSamplers(0, 1, &psSampler);
                c->RSGetState(&raster);
                c->RSGetViewports(&viewportCount, viewports);
                c->OMGetRenderTargets(1, &rtv, &dsv);
                c->OMGetBlendState(&blend, blendFactor, &sampleMask);
                c->OMGetDepthStencilState(&depth, &stencilRef);
            }

            void Restore(ID3D11DeviceContext* c)
            {
                c->IASetInputLayout(layout);
                c->IASetPrimitiveTopology(topology);
                c->IASetVertexBuffers(0, 2, vb, vbStride, vbOffset);
                c->IASetIndexBuffer(ib, ibFormat, ibOffset);
                c->VSSetShader(vs, nullptr, 0);
                c->PSSetShader(ps, nullptr, 0);
                c->GSSetShader(gs, nullptr, 0);
                c->VSSetConstantBuffers(0, 1, &vsCb);
                c->PSSetConstantBuffers(0, 1, &psCb);
                c->PSSetConstantBuffers(1, 1, &psCb1);
                c->PSSetConstantBuffers(2, 1, &psCb2);
                c->PSSetShaderResources(0, 6, psSrv);
                c->VSSetShaderResources(2, 1, &vsSrv);
                c->PSSetSamplers(0, 1, &psSampler);
                c->RSSetState(raster);
                c->RSSetViewports(viewportCount, viewports);
                c->OMSetRenderTargets(1, &rtv, dsv);
                c->OMSetBlendState(blend, blendFactor, sampleMask);
                c->OMSetDepthStencilState(depth, stencilRef);
                for (IUnknown* p : std::initializer_list<IUnknown*>{ layout, vb[0], vb[1], ib, vs, ps, gs, vsCb, psCb, psCb1, psCb2, psSrv[0], psSrv[1], psSrv[2], psSrv[3], psSrv[4], psSrv[5], vsSrv, psSampler, raster, rtv, dsv, blend, depth }) {
                    if (p) {
                        p->Release();
                    }
                }
            }
        };
    }

    namespace
    {
        double MsSince(std::chrono::steady_clock::time_point a_from)
        {
            return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a_from).count();
        }

        // what a report needs to be read: the game, the mods that matter, the settings that cost
        void LogEnvironment()
        {
            const auto  ini = RE::INISettingCollection::GetSingleton();
            const auto  grids = ini ? ini->GetSetting("uGridsToLoad:General") : nullptr;
            const auto  plugin = SKSE::PluginDeclaration::GetSingleton();
            const auto& s = Settings::Map();
            logger::info("diagnostics: Detailed MiniMap {}, Skyrim {}; Community Shaders {}, ENB {}; uGridsToLoad {}; {}x MSAA; minimap {:.0f} px, range {:.0f} / {:.0f} "
                         "inside, tilt {:.0f}, roads {}, water {}, local map {}",
                plugin ? plugin->GetVersion().string() : "?", REL::Module::get().version().string(), GetModuleHandleW(L"CommunityShaders.dll") ? "yes" : "no",
                std::filesystem::exists("enbseries.ini") ? "yes" : "no", grids ? grids->GetUnsignedInteger() : 0u, r.samples, s.minimapSize, s.minimapRange,
                s.minimapRangeInside, s.minimapTilt, s.look.roads, s.look.water, s.localMap);
        }

        // the on-screen panel's numbers, once a second while the detailed log is on (main thread)
        void TakeLive()
        {
            const auto now = std::chrono::steady_clock::now();
            const float seconds = std::chrono::duration<float>(now - live.since).count();
            if (seconds < 1.0f) {
                return;
            }
            Stats st;
            if (Settings::Map().debugLog) {
                st.valid = true;
                const float frames = static_cast<float>(std::max(live.frames, 1));
                st.fps = static_cast<float>(live.frames) / seconds;
                st.frameMs = seconds * 1000.0f / frames;
                st.updateMs = static_cast<float>(live.updateMs) / frames;
                st.updateMax = static_cast<float>(live.updateMax);
                st.workMs = static_cast<float>(live.workMs) / frames;
                st.workMax = static_cast<float>(live.workMax);
                st.redraws = live.redraws.load();
                st.reused = live.reused.load();
                st.drawMs = static_cast<float>(live.drawUs.load()) / 1000.0f / frames;
                st.drawMax = static_cast<float>(live.drawMaxUs.load()) / 1000.0f;
                st.gpuTimed = gpuTimed;
                st.gpuMs = static_cast<float>(live.gpuUs.load()) / 1000.0f / frames;
                st.gpuMax = static_cast<float>(live.gpuMaxUs.load()) / 1000.0f;
                st.gpuEach = static_cast<float>(live.gpuUs.load()) / 1000.0f / static_cast<float>(std::max(live.gpuPictures.load(), 1));
                st.renderMs = static_cast<float>(live.renderUs.load()) / 1000.0f / frames;
                st.renderMax = static_cast<float>(live.renderMaxUs.load()) / 1000.0f;
                st.gpuSpriteMs = static_cast<float>(live.gpuSpriteUs.load()) / 1000.0f / frames;
                st.gpuSpriteMax = static_cast<float>(live.gpuSpriteMaxUs.load()) / 1000.0f;
                for (std::size_t i = 0; i < kParts; ++i) {
                    st.taskMs[i] = static_cast<float>(live.parts[i].us.load()) / 1000.0f / frames;
                    st.taskMax[i] = static_cast<float>(live.parts[i].maxUs.load()) / 1000.0f;
                }
                st.refsTaken = live.refs;
                st.modelsMade = live.models;
                st.uploads = live.uploads.load();
                st.passes = live.passes;
                st.drawnInstances = live.drawnInstances.load();
                st.drawnTriangles = live.drawnTriangles.load();
                st.drawCalls = live.drawCalls.load();
                st.refs = refRecs.size();
                std::size_t cpuBytes = refRecs.size() * 64;
                {
                    std::scoped_lock guard(meshLock);
                    for (const auto& in : instances) {
                        if (in.model) {
                            ++st.placed;
                            st.placedTriangles += in.triangles;
                        }
                    }
                    cpuBytes += instances.capacity() * sizeof(Instance);
                    std::size_t gpuBytes = 0;
                    for (const auto& [key, m] : models) {
                        ++st.models;
                        st.shared += (key & 1) ? 1 : 0;
                        st.onGpu += m->up ? 1 : 0;
                        st.decoding += m->state == kDecoding ? 1 : 0;
                        st.failed += m->state == kFailed && m->kind != kGrass && m->kind != kLand ? 1 : 0;  // (grass: none grows there; land: there is none)
                        cpuBytes += sizeof(Model) + m->geo.verts.capacity() * sizeof(float) + m->geo.indices.capacity() * sizeof(std::uint32_t) +
                                    m->placed.capacity() * sizeof(std::uint32_t);
                    }
                    gpuBytes = arena.Bytes() + static_cast<std::size_t>(r.instanceCapacity) * 64 + roadVerts.size() * sizeof(float);
                    std::size_t pictures = 0;
                    for (const auto& t : r.targets) {
                        // colour and depth multisampled, the resolved copy, the road mask
                        pictures += static_cast<std::size_t>(t.width) * static_cast<std::size_t>(t.height) * (8u * r.samples + 4u + 8u);
                    }
                    for (const auto& s : r.suns) {
                        pictures += s.srv ? static_cast<std::size_t>(s.size) * s.size * 2 : 0;
                    }
                    st.gpuMB = static_cast<float>(gpuBytes) / 1048576.0f;
                    st.picturesMB = static_cast<float>(pictures) / 1048576.0f;
                    st.gpuReads = jobs.size() + inFlight.size();
                }
                {
                    std::scoped_lock guard(workLock);
                    st.decodeQueue = workQueue.size();
                }
                {
                    std::scoped_lock guard(eventLock);
                    st.events = loadedRefs.size();
                }
                st.cpuMB = static_cast<float>(cpuBytes) / 1048576.0f;
            }
            if (!st.valid || seconds < 2.5f) {  // longer: a pause in it (a menu, a loading screen) - not a second's worth
                std::scoped_lock guard(statsLock);
                st.serial = liveStats.serial + 1;
                liveStats = st;
            }
            live.since = now;
            live.frames = live.refs = live.models = live.passes = 0;
            live.updateMs = live.updateMax = live.workMs = live.workMax = 0.0;
            live.redraws = live.reused = live.uploads = 0;
            live.renderUs = live.renderMaxUs = live.drawUs = live.drawMaxUs = live.gpuUs = live.gpuMaxUs = 0;
            live.gpuPictures = 0;
            live.gpuSpriteUs = live.gpuSpriteMaxUs = 0;
            for (auto& p : live.parts) {
                p.us = p.maxUs = 0;
            }
        }

        // the detailed log: the biggest things on the map round the character, as decoded (the model's extent placed by its
        // instance) beside the game's own bound - a mesh read wrong lies far bigger than its bound and covers the map
        void LogBiggest()
        {
            const auto player = RE::PlayerCharacter::GetSingleton();
            if (!player) {
                return;
            }
            const auto at = player->GetPosition();
            struct Big
            {
                float      area = 0.0f, ratio = 0.0f;
                float      box[6]{};  // as decoded, in the world
                float      bound[6]{};
                RE::FormID owner = 0;
                int        kind = 0;
                std::string from;
            };
            std::vector<Big> all;
            {
                std::scoped_lock guard(meshLock);
                for (const auto& in : instances) {
                    const auto m = in.model;
                    if (!m || m->state == kFailed || in.space != mapSpace || m->triangles == 0) {
                        continue;
                    }
                    const float cx = (in.box[0] + in.box[3]) * 0.5f - at.x, cy = (in.box[1] + in.box[4]) * 0.5f - at.y;
                    if (cx * cx + cy * cy > 30000.0f * 30000.0f) {
                        continue;
                    }
                    Big b;
                    for (int k = 0; k < 3; ++k) {
                        b.box[k] = FLT_MAX;
                        b.box[k + 3] = -FLT_MAX;
                    }
                    for (int c = 0; c < 8; ++c) {
                        const float p[3]{ m->extent[(c & 1) ? 3 : 0], m->extent[(c & 2) ? 4 : 1], m->extent[(c & 4) ? 5 : 2] };
                        for (int k = 0; k < 3; ++k) {
                            const float w = in.row[k][0] * p[0] + in.row[k][1] * p[1] + in.row[k][2] * p[2] + in.row[k][3];
                            b.box[k] = std::min(b.box[k], w);
                            b.box[k + 3] = std::max(b.box[k + 3], w);
                        }
                    }
                    b.area = (b.box[3] - b.box[0]) * (b.box[4] - b.box[1]);
                    b.ratio = b.area / std::max((in.box[3] - in.box[0]) * (in.box[4] - in.box[1]), 1.0f);
                    std::copy(std::begin(in.box), std::end(in.box), b.bound);
                    b.owner = in.owner;
                    b.kind = m->kind;
                    b.from = m->from;
                    all.push_back(std::move(b));
                }
            }
            const auto line = [&](const Big& a_b) {
                const auto  ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(a_b.owner);
                const char* model = ref ? ModelOf(ref) : nullptr;
                return std::format("\n    {:08X} '{}' mesh '{}' ({}): decoded x {:.0f}..{:.0f} y {:.0f}..{:.0f} z {:.0f}..{:.0f}, the game's bound x {:.0f}..{:.0f} y {:.0f}..{:.0f} z {:.0f}..{:.0f} "
                                   "- {:.1f} times its bound's area",
                    a_b.owner, model ? model : "-", a_b.from, a_b.kind == kLand ? "landscape" : a_b.kind == kWater ? "water" : a_b.kind >= kTrees ? "what grows" : "objects", a_b.box[0], a_b.box[3], a_b.box[1], a_b.box[4],
                    a_b.box[2], a_b.box[5], a_b.bound[0], a_b.bound[3], a_b.bound[1], a_b.bound[4], a_b.bound[2], a_b.bound[5], a_b.ratio);
            };
            std::string text = std::format("map 3d: round the character ({:.0f} {:.0f} {:.0f}), {} things on the map; the biggest as decoded:", at.x, at.y, at.z, all.size());
            std::ranges::sort(all, [](const Big& a, const Big& b) { return a.area > b.area; });
            for (std::size_t i = 0; i < all.size() && i < 12; ++i) {
                text += line(all[i]);
            }
            // read far bigger than the game has them (more than 4 times the area): the likely culprits of a covered map
            std::ranges::sort(all, [](const Big& a, const Big& b) { return a.ratio > b.ratio; });
            text += "\n  decoded far bigger than their bound:";
            int odd = 0;
            for (std::size_t i = 0; i < all.size() && odd < 12 && all[i].ratio > 4.0f; ++i, ++odd) {
                text += line(all[i]);
            }
            if (odd == 0) {
                text += " none";
            }
            logger::info("{}", text);
        }

        // the detailed log: the fog on the GPU since the last report
        // the detailed log: what each picture holds - how much of it something was drawn on, and its average colour
        struct PicDiag
        {
            std::atomic<int>   covered = -1;  // per mille of its pixels drawn on (-1: not read yet)
            std::atomic<int>   rgb = 0;
            std::atomic<int>   w = 0, h = 0;
            std::atomic<float> rows[4] = {};  // the view's first row and the depth row's z (NaN: a broken view)
        } picDiag[2];

        void PictureProbe(ID3D11Device* a_device, ID3D11DeviceContext* a_context, Target& a_t, int a_slot)
        {
            auto&       probe = r.picProbe[a_slot];
            auto&       size = r.picProbeSize[a_slot];
            auto&       pending = r.picPending[a_slot];
            if (probe && (size[0] != a_t.width || size[1] != a_t.height)) {
                probe->Release();
                probe = nullptr;
                pending = false;
            }
            if (!probe) {
                D3D11_TEXTURE2D_DESC d{};
                d.Width = static_cast<UINT>(a_t.width);
                d.Height = static_cast<UINT>(a_t.height);
                d.MipLevels = d.ArraySize = 1;
                d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_STAGING;
                d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(a_device->CreateTexture2D(&d, nullptr, &probe))) {
                    return;
                }
                size[0] = a_t.width;
                size[1] = a_t.height;
            }
            if (pending) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(a_context->Map(probe, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
                    std::uint64_t drawn = 0, total = 0, sum[3]{};
                    for (int y = 0; y < size[1]; y += 4) {
                        const auto* row = static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(y) * mapped.RowPitch;
                        for (int x = 0; x < size[0]; x += 4) {
                            const auto* p = row + x * 4;
                            ++total;
                            if (p[3] > 8) {
                                ++drawn;
                                sum[0] += p[0], sum[1] += p[1], sum[2] += p[2];
                            }
                        }
                    }
                    a_context->Unmap(probe, 0);
                    pending = false;
                    auto& d = picDiag[a_slot];
                    d.covered = total ? static_cast<int>(drawn * 1000 / total) : 0;
                    d.rgb = drawn ? static_cast<int>(((sum[0] / drawn) << 16) | ((sum[1] / drawn) << 8) | (sum[2] / drawn)) : 0;
                    d.w = size[0];
                    d.h = size[1];
                }
                return;
            }
            static std::chrono::steady_clock::time_point next[2]{};
            if (std::chrono::steady_clock::now() < next[a_slot]) {
                return;
            }
            next[a_slot] = std::chrono::steady_clock::now() + std::chrono::seconds(3);
            a_context->CopyResource(probe, a_t.resolved);
            pending = true;
        }

        struct FogDiag
        {
            std::atomic<int> wanted = 0, off = 0, drawn = 0, uploads = 0;
            std::atomic<int> cpu = -1, gpu = -1;  // the texel under the character: as sent up, as the GPU holds it (-1: not read)
            std::atomic<int> x = 0, y = 0;        // ...where in the window
        } fogDiag;

        // the texel under the character read back from the fog's texture, a frame later (no stall): what the shader reads
        void FogProbe(ID3D11Device* a_device, ID3D11DeviceContext* a_context, const View& a_view)
        {
            if (!r.fogProbe) {
                D3D11_TEXTURE2D_DESC d{};
                d.Width = d.Height = 1;
                d.MipLevels = d.ArraySize = 1;
                d.Format = DXGI_FORMAT_R8_UNORM;
                d.SampleDesc.Count = 1;
                d.Usage = D3D11_USAGE_STAGING;
                d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(a_device->CreateTexture2D(&d, nullptr, &r.fogProbe))) {
                    return;
                }
            }
            if (r.probePending) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(a_context->Map(r.fogProbe, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped))) {
                    fogDiag.gpu = *static_cast<const std::uint8_t*>(mapped.pData);
                    a_context->Unmap(r.fogProbe, 0);
                    r.probePending = false;
                }
                return;
            }
            static auto next = std::chrono::steady_clock::now();
            if (std::chrono::steady_clock::now() < next || r.fogWindow.unit <= 0.0f) {
                return;
            }
            next = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            const int x = static_cast<int>(std::floor(a_view.player.x / r.fogWindow.unit)) - r.fogWindow.ox;
            const int y = static_cast<int>(std::floor(a_view.player.y / r.fogWindow.unit)) - r.fogWindow.oy;
            fogDiag.x = x;
            fogDiag.y = y;
            if (x < 0 || y < 0 || x >= Fog::kTex || y >= Fog::kTex) {
                fogDiag.cpu = fogDiag.gpu = -2;  // the character outside the window
                return;
            }
            fogDiag.cpu = r.fogTexels[static_cast<std::size_t>(y) * Fog::kTex + x];
            const D3D11_BOX box{ static_cast<UINT>(x), static_cast<UINT>(y), 0, static_cast<UINT>(x + 1), static_cast<UINT>(y + 1), 1 };
            a_context->CopySubresourceRegion(r.fogProbe, 0, 0, 0, 0, r.fogTex, 0, &box);
            r.probePending = true;
        }

        float reportAfter = 0.0f;  // seconds of map updates the report has not heard of

        // the detailed log: every 10 seconds what the map cost and did
        void Report(float a_delta)
        {
            if (!perf.environment) {
                perf.environment = true;
                LogEnvironment();
            }
            perf.since += a_delta;
            ++perf.frames;
            if (perf.since < 10.0f) {
                return;
            }
            std::size_t placed = 0, triangles = 0, shared = 0, onGpu = 0, waiting = 0, failed = 0, bytes = 0, queued = 0;
            {
                std::scoped_lock guard(meshLock);
                for (const auto& in : instances) {
                    if (in.model) {
                        ++placed;
                        triangles += in.triangles;
                    }
                }
                for (const auto& [key, m] : models) {
                    shared += (key & 1) ? 1 : 0;
                    onGpu += m->up ? 1 : 0;
                    waiting += m->state == kDecoding ? 1 : 0;
                    failed += m->state == kFailed && m->kind != kGrass && m->kind != kLand ? 1 : 0;  // (grass: none grows there; land: there is none)
                    bytes += m->bytes;
                }
                queued = jobs.size() + inFlight.size();
            }
            const int   renders = perf.renders.exchange(0), redraws = perf.redraws.exchange(0), uploads = perf.uploads.exchange(0);
            const auto  renderUs = perf.renderUs.exchange(0), renderMaxUs = perf.renderMaxUs.exchange(0);
            const float frames = static_cast<float>(std::max(perf.frames, 1));
            const auto  drawUs = perf.drawUs.exchange(0), drawMaxUs = perf.drawMaxUs.exchange(0), gpuUs = perf.gpuUs.exchange(0), gpuMaxUs = perf.gpuMaxUs.exchange(0);
            const int   gpuPictures = perf.gpuPictures.exchange(0);
            const float frameMs = perf.since * 1000.0f / frames;
            const auto   spriteUs = perf.gpuSpriteUs.exchange(0), spriteMaxUs = perf.gpuSpriteMaxUs.exchange(0), chooseUs = perf.chooseUs.exchange(0);
            const double cpuMs = perf.mainMs / frames + drawUs / 1000.0 / frames, gpuMs = (gpuUs + spriteUs) / 1000.0 / frames;
            std::string  tasks;
            constexpr const char* kNames[kParts]{ "icons", "quests", "paths", "roads", "fog", "laying the map out", "putting icons and text together", "sending them", "new models to the GPU", "settling", "cells", "water", "distant land and water", "references", "the log itself (not counted above)" };
            for (std::size_t i = 0; i < kParts; ++i) {
                tasks += std::format("{}{} {:.3f} (max {:.2f})", i ? ", " : "", kNames[i], perf.parts[i].us.exchange(0) / 1000.0 / frames, perf.parts[i].maxUs.exchange(0) / 1000.0);
            }
            logger::info("perf: {:.0f} s, {} frames, {:.0f} fps, {:.1f} ms a frame\n"
                         "    CPU  {:.2f} ms a frame ({:.1f}%): update {:.2f} (max {:.2f}), the gathering in it {:.2f} (max {:.2f}); drawing {:.2f} (max {:.2f}), a picture {:.2f} (max {:.2f}), "
                         "{:.2f} of it choosing the meshes, {} draw calls\n"
                         "    of the CPU, ms a frame: {}\n"
                         "    GPU  {}; {} models, {} MB, {} sent up, {} reads waiting\n"
                         "    pictures: {} drawn, {} shown again\n"
                         "    work: {} references taken, {} let go with their cells, {} models made, {} sweeps\n"
                         "    map: {} placed ({}k triangles), {} models ({} shared, {} being read, {} failed); grass on {} landscape blocks, none on {}; cells with no grass in their textures {}, with no land data {}",
                perf.since, perf.frames, frames / perf.since, frameMs, cpuMs, cpuMs / frameMs * 100.0, perf.mainMs / frames, perf.mainMax, perf.workMs / frames, perf.workMax,
                drawUs / 1000.0 / frames, drawMaxUs / 1000.0, redraws ? renderUs / 1000.0 / redraws : 0.0, renderMaxUs / 1000.0, redraws ? chooseUs / 1000.0 / redraws : 0.0,
                perf.drawCalls.load(), tasks,
                gpuTimed ? std::format("{:.2f} ms a frame ({:.1f}%): a picture {:.2f} (max {:.2f}), {} measured; the icons, the frame and the text {:.3f} a frame (max {:.2f})", gpuMs,
                               gpuMs / frameMs * 100.0, gpuPictures ? gpuUs / 1000.0 / gpuPictures : 0.0, gpuMaxUs / 1000.0, gpuPictures, spriteUs / 1000.0 / frames, spriteMaxUs / 1000.0) :
                           std::string("not measured"),
                onGpu, bytes >> 20, uploads, queued, redraws, renders - redraws, perf.refs, perf.left, perf.models, perf.passes, placed, triangles / 1000, models.size(), shared, waiting, failed,
                grassy.load(), bare.load(), unGrassed.load(), groundless.load());
            logger::info("fog (gpu): texture {}; pictures with the fog {}, without {}; drawn with it {}, {} uploads; the window: space {:08X}, square {} {} at {:.0f} units, version {}; "
                         "the square under the character ({} {}): sent up {}, the GPU holds {} (-1 not read yet, -2 outside the window)",
                r.fogTex ? "made" : "MISSING", fogDiag.wanted.exchange(0), fogDiag.off.exchange(0), fogDiag.drawn.exchange(0), fogDiag.uploads.exchange(0), r.fogWindow.space,
                r.fogWindow.ox, r.fogWindow.oy, r.fogWindow.unit, r.fogWindow.version, fogDiag.x.load(), fogDiag.y.load(), fogDiag.cpu.load(), fogDiag.gpu.load());
            logger::info("{}", Fog::Report());
            for (int slot = 0; slot < 2; ++slot) {
                const auto& d = picDiag[slot];
                const int   rgb = d.rgb;
                logger::info("map 3d: the {} picture {}x{}: {} drawn on{} (average colour {:02X}{:02X}{:02X}); its view {:.6f} {:.6f} {:.6f} {:.4f}; the GPU {}", slot ? "local map's" : "minimap's",
                    d.w.load(), d.h.load(), d.covered < 0 ? std::string("not read yet") : std::format("{:.1f}%", d.covered / 10.0f), d.covered == 0 ? " - NOTHING" : "", (rgb >> 16) & 0xFF,
                    (rgb >> 8) & 0xFF, rgb & 0xFF, d.rows[0].load(), d.rows[1].load(), d.rows[2].load(), d.rows[3].load(), r.adapter.empty() ? std::string("?") : r.adapter);
            }
            LogBiggest();
            perf.since = 0.0f;
            perf.frames = perf.refs = perf.models = perf.passes = perf.left = 0;
            perf.mainMs = perf.mainMax = perf.workMs = perf.workMax = 0.0;
        }
    }

    Stats Live()
    {
        std::scoped_lock guard(statsLock);
        return liveStats;
    }

    void NoteDraw(float a_ms, bool a_local)
    {
        const auto us = static_cast<std::int64_t>(a_ms * 1000.0f);
        live.drawUs += us;
        Raise(live.drawMaxUs, us);
        if (!a_local) {
            perf.drawUs += us;
            Raise(perf.drawMaxUs, us);
        }
    }

    bool Timing()
    {
        return Settings::Map().debugLog;
    }

    void NoteTask(Task a_task, float a_ms, bool a_local)
    {
        const auto us = static_cast<std::int64_t>(a_ms * 1000.0f);
        live.parts[static_cast<std::size_t>(a_task)].Add(us);
        if (!a_local) {
            perf.parts[static_cast<std::size_t>(a_task)].Add(us);
        }
    }

    void NoteGpu(std::int64_t a_us, bool a_local)
    {
        live.gpuSpriteUs += a_us;
        Raise(live.gpuSpriteMaxUs, a_us);
        if (!a_local) {
            perf.gpuSpriteUs += a_us;
            Raise(perf.gpuSpriteMaxUs, a_us);
        }
    }

    void NoteFrame(float a_ms, bool a_local)
    {
        const auto aside = static_cast<float>(std::exchange(asideMs, 0.0));
        a_ms = std::max(a_ms - aside, 0.0f);
        if (!a_local) {
            perf.mainMs += a_ms;
            perf.mainMax = std::max(perf.mainMax, static_cast<double>(a_ms));
        }
        ++live.frames;
        live.updateMs += a_ms;
        live.updateMax = std::max(live.updateMax, static_cast<double>(a_ms));
        {
            // the numbers themselves cost: thousands of things counted and sorted. Kept out of what the map takes
            const auto from = std::chrono::steady_clock::now();
            if (const float passed = std::exchange(reportAfter, 0.0f); passed > 0.0f) {
                Report(passed);
            }
            TakeLive();
            NoteTask(Task::kLog, static_cast<float>(MsSince(from)) + aside, a_local);
        }
        if (a_ms > 8.0f) {
            logger::info("perf: a slow minimap update, {:.1f} ms", a_ms);
        }
    }

    void Update(RE::PlayerCharacter* a_player, float a_delta, float a_radius)
    {
        // nothing on screen: no work at all; the map off (< 0): the memory goes too
        if (a_radius <= 0.0f) {
            if (a_radius < 0.0f && hasGeometry) {
                hasGeometry = false;
                {
                    std::scoped_lock guard(meshLock);
                    DropAllGeometry();
                }
                roads.clear();
                roadSigs.clear();
                roadsChanged = true;
                logger::info("map 3d: map off, geometry unloaded");
            }
            if (a_radius < 0.0f) {
                TakeDecoded();  // the shapes the worker still held go (what it decoded is thrown away: everything was dropped)
            }
            sinceRoads = kRoadsEvery;
            return;
        }
        hasGeometry = true;
        const auto& s = Settings::Map();
        const auto  space = SpaceOf(a_player);
        if (!space) {
            return;
        }
        StartWorker();
        ListenForLoads();
        {
            std::scoped_lock guard(meshLock);
            if (allShown != s.look.highQuality) {
                allShown = s.look.highQuality;
                DropAllGeometry();  // everything read again
                logger::info("map 3d: high quality {}", allShown ? "on: the small things too" : "off");
            }
            graveyard.clear();  // shapes the render thread is done with
        }
        Work(a_player, space);
        const auto cell = a_player->GetParentCell();
        const bool outdoors = cell && !cell->IsInteriorCell();
        // the roads: a few times a second (a cell's navmesh comes in a moment after the cell), a bit farther than the
        // map shows
        {
            const TaskTimer timed{ Task::kRoads };
            if (s.look.roads && (sinceRoads += a_delta) >= kRoadsEvery) {
                sinceRoads = 0.0f;
                HarvestRoads(a_player, space, a_radius * 1.25f + kCellSize * 0.5f);
            }
            PublishRoadMesh(space, s.look.roads && outdoors);
        }
        mapSpace = space;
        if (s.debugLog) {
            reportAfter += a_delta;  // reported once this update is measured (NoteFrame)
        }
    }

    RE::FormID CurrentSpace()
    {
        return mapSpace;
    }

    void ReloadFilter()
    {
        auto       now = ReadFilter();
        const auto same = [](const FilterWord& a, const FilterWord& b) { return a.word == b.word && a.keep == b.keep && a.water == b.water && a.rule == b.rule; };
        const bool changed = !filterRead || !std::ranges::equal(now, filter, same);
        filter = std::move(now);
        filterRead = true;
        logger::info("map 3d: mesh filter - {} words", filter.size());
        if (changed) {
            std::scoped_lock guard(meshLock);
            DropAllGeometry();  // everything read again by the new words
        }
    }

    void Prepare()
    {
        StartCompile();
    }

    void* Render(const View& a_shown, float (&a_uv)[6])
    {
        const View a_view = Widened(a_shown);
        Fresh(a_shown, a_view, a_uv);
        const auto device = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
        const auto data = RE::BSGraphics::Renderer::GetRendererDataSingleton();
        const auto context = data ? reinterpret_cast<ID3D11DeviceContext*>(data->context) : nullptr;
        if (!device || !context || a_view.width < 8 || a_view.height < 8) {
            return nullptr;
        }
        if (!r.tried) {
            InitRenderer(device);
        }
        if (!r.ready) {
            return nullptr;
        }
        Stream(device, context);
        const auto renderStart = std::chrono::steady_clock::now();
        gpuTimer.Collect(context, [](std::int64_t a_us, bool a_local) {
            gpuTimed = true;
            live.gpuUs += a_us;
            ++live.gpuPictures;
            Raise(live.gpuMaxUs, a_us);
            if (!a_local) {
                perf.gpuUs += a_us;
                ++perf.gpuPictures;
                Raise(perf.gpuMaxUs, a_us);
            }
        });
        if (const UINT samples = a_view.smooth ? r.most : 1; samples != r.samples) {
            r.samples = samples;
            for (auto& target : r.targets) {
                target.Release();
            }
        }
        auto&      t = r.targets[std::clamp(a_view.slot, 0, 1)];
        if (!EnsureTarget(device, t, a_view.width, a_view.height)) {
            return nullptr;
        }

        // walking and turning, the last picture again, turned, zoomed and moved as the ground was, and a new one some 25 times
        // a second (what the fog, a fade or a cell just loaded changes waits as little)
        {
            const auto clock = std::chrono::steady_clock::now();
            if (t.drawn && clock - t.lastLook < std::chrono::milliseconds(30) && StandsFor(t.lastView, a_shown, a_view, t.tall, a_uv)) {
                ++perf.renders;
                ++live.reused;
                return t.srv;
            }
            Fresh(a_shown, a_view, a_uv);
            t.lastLook = clock;
        }

        // the road triangles: up again when they change (a cell's roads come in, another world space)
        {
            std::scoped_lock guard(roadLock);
            if (roadVersion != r.roadUploaded) {
                if (r.roadVb) {
                    r.roadVb->Release();
                    r.roadVb = nullptr;
                }
                r.roadCorners = 0;
                if (roadActive) {
                    D3D11_BUFFER_DESC      rd{ static_cast<UINT>(roadVerts.size() * sizeof(float)), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0 };
                    D3D11_SUBRESOURCE_DATA rdata{ roadVerts.data(), 0, 0 };
                    if (SUCCEEDED(device->CreateBuffer(&rd, &rdata, &r.roadVb))) {
                        r.roadCorners = static_cast<UINT>(roadVerts.size() / 3);
                    }
                }
                r.roadUploaded = roadVersion;
            }
        }

        // the fog of war round the character: up where it changed (the window moved: all of it)
        // the detailed log: what the pictures did with the fog
        ++(a_view.fog[3] > 0.0f ? fogDiag.wanted : fogDiag.off);
        if (Settings::Map().debugLog) {
            auto& d = picDiag[std::clamp(a_view.slot, 0, 1)];
            d.rows[0] = a_view.rows[0][0];
            d.rows[1] = a_view.rows[1][1];
            d.rows[2] = a_view.rows[2][2];
            d.rows[3] = a_view.rows[2][3];
        }
        const bool fogOn = a_view.fog[3] > 0.0f && r.fogTex && r.fogSrv;
        if (fogOn) {
            int rect[4]{};
            ++fogDiag.drawn;
            if (Fog::Take(a_view.space, a_view.player.x, a_view.player.y, r.fogWindow, r.fogTexels, rect)) {
                const D3D11_BOX box{ static_cast<UINT>(rect[0]), static_cast<UINT>(rect[1]), 0, static_cast<UINT>(rect[2]), static_cast<UINT>(rect[3]), 1 };
                context->UpdateSubresource(r.fogTex, 0, &box, r.fogTexels.data() + static_cast<std::size_t>(rect[1]) * Fog::kTex + rect[0], Fog::kTex, 0);
                ++fogDiag.uploads;
            }
            if (Settings::Map().debugLog) {
                FogProbe(device, context, a_view);
            }
        }

        // the picture depends on the view and on what the map holds: while neither changes (and nothing is fading in
        // or waiting to go up) the last one is shown again - a map standing still costs nothing
        std::vector<std::uint32_t> key;
        {
            const auto add = [&](const float* a_p, std::size_t a_n) {
                for (std::size_t i = 0; i < a_n; ++i) {
                    key.push_back(std::bit_cast<std::uint32_t>(a_p[i]));
                }
            };
            add(&a_view.rows[0][0], 16);
            const float values[]{ a_view.player.x, a_view.player.y, a_view.player.z, a_view.cut, a_view.cutObjects ? 1.0f : 0.0f, a_view.range, a_view.fadeTime };
            add(values, std::size(values));
            for (const auto* a : { a_view.ground, a_view.geometry, a_view.lines, a_view.shade, a_view.occluder, a_view.occluder2, a_view.roads, a_view.water, a_view.under, a_view.fog, a_view.leaves }) {
                add(a, 4);
            }
            key.insert(key.end(), { static_cast<std::uint32_t>(a_view.width), static_cast<std::uint32_t>(a_view.height), a_view.space, r.roadUploaded,
                                    (a_view.distant ? 1u : 0u) | (a_view.trees ? 2u : 0u) | (a_view.farTrees ? 4u : 0u) | (a_view.plants ? 8u : 0u) | (a_view.grass ? 16u : 0u) | (a_view.sun ? 32u : 0u) });
            add(a_view.sunDir, 3);
            add(&a_view.night, 1);
            if (fogOn) {
                key.insert(key.end(), { static_cast<std::uint32_t>(r.fogWindow.version), static_cast<std::uint32_t>(r.fogWindow.ox), static_cast<std::uint32_t>(r.fogWindow.oy),
                                        std::bit_cast<std::uint32_t>(a_view.fogNoise) });
            }
        }

        // per model the instances drawn (the GPU's copy of a model made here first, a frame's budget of bytes)
        struct Batch
        {
            Model* model;
            UINT   start = 0, count = 0;
        };
        static std::vector<InstanceData>       drawn;  // render thread only: kept for their room
        static std::vector<std::vector<Batch>> batches[kKinds];  // ...by the page (Arena) their models are in
        drawn.clear();
        for (auto& kind : batches) {
            for (auto& page : kind) {
                page.clear();
            }
        }
        std::unique_lock                 guard(meshLock);
        arena.Trim();
        const float now = Now();
        const float fadeTime = std::max(a_view.fadeTime, 0.01f);
        bool        settled = true;
        bool        nearGrass = true;  // tufts; false: clumps, seen from afar
        // the same view of the same map as last time, nothing fading in or waiting to go up: the last picture again
        // (not even the instances looked over)
        const std::uint64_t version = geometryVersion.load();
        if (t.drawn && t.lastSettled && version == t.lastSig && key == t.lastKey) {
            guard.unlock();
            ++perf.renders;
            ++live.reused;
            if (Settings::Map().debugLog) {
                PictureProbe(device, context, t, std::clamp(a_view.slot, 0, 1));
            }
            return t.srv;
        }
        const auto chooseStart = std::chrono::steady_clock::now();
        // which instances this picture draws: of this space, in range of the character, on the picture and, for objects, bigger
        // than a pixel - by their bounds alone, one after another in memory; then each model's put together
        static std::vector<std::uint32_t> chosen;
        static std::vector<Model*>        shown;
        chosen.clear();
        shown.clear();
        {
            const auto& w = a_view.rows;
            const float wide = std::abs(w[0][0]) + std::abs(w[0][1]) + std::abs(w[0][2]), tall = std::abs(w[1][0]) + std::abs(w[1][1]) + std::abs(w[1][2]);
            const float width = static_cast<float>(a_view.width), height = static_cast<float>(a_view.height), reach = a_view.range * a_view.range;
            const bool  water = a_view.water[3] >= 0.5f && a_view.under[1] < 0.99f;
            // by kind (last: the distant trees); grass only while even a clump is more than a speck
            const float scale = std::hypot(w[0][0], w[0][1], w[0][2]) * width * 0.5f;  // px a world unit
            nearGrass = scale * 88.0f > 3.5f;
            const float lean = std::min(std::abs(w[1][2]) / std::max(std::hypot(w[1][0], w[1][1]), 1.0e-9f), 4.0f);
            const auto  world = RE::TESForm::LookupByID<RE::TESWorldSpace>(a_view.space);
            const bool  cityWorld = world && world->parentWorld;
            const bool  wanted[kKinds + 1]{ true, true, water, a_view.trees, a_view.plants, a_view.grass && scale * 270.0f > 1.5f, a_view.farTrees };
            for (std::uint32_t slot = 1; slot < balls.size(); ++slot) {
                const auto& b = balls[slot];
                if (b.r < 0.0f || b.space != a_view.space || (b.distant && !a_view.distant) || !wanted[b.distant && b.kind == kTrees ? kKinds : std::min<std::uint32_t>(b.kind, kKinds - 1)]) {
                    continue;
                }
                if (b.kind == kWater && cityWorld && b.z < a_view.player.z - 6000.0f) {
                    // the sea's level deep below a city: not where there is no landscape at all, or all of it lies far over it
                    // (seen from the side, past the edge of the land, it would show)
                    const auto cell = static_cast<std::uint64_t>(b.space) << 32 | CellKey(static_cast<std::int32_t>(std::floor(b.x / kCellSize)), static_cast<std::int32_t>(std::floor(b.y / kCellSize)));
                    const auto low = landLow.find(cell);
                    if (low != landLow.end() ? low->second > b.z + 500.0f : emptyCells.contains(cell)) {
                        continue;
                    }
                }
                // (seen at a slant, what lies lower or higher than the character shows from further off)
                const float off = b.r + std::abs(b.z - a_view.player.z) * lean;
                const float nx = std::max(std::abs(b.x - a_view.player.x) - off, 0.0f), ny = std::max(std::abs(b.y - a_view.player.y) - off, 0.0f);
                const float ex = wide * b.r, ey = tall * b.r;
                if (nx * nx + ny * ny > reach || std::abs(w[0][0] * b.x + w[0][1] * b.y + w[0][2] * b.z + w[0][3]) - ex > 1.0f ||
                    std::abs(w[1][0] * b.x + w[1][1] * b.y + w[1][2] * b.z + w[1][3]) - ey > 1.0f || ((b.kind == kObjects || b.kind == kPlants || (b.kind == kTrees && !b.distant)) && ex * width < 1.0f && ey * height < 1.0f)) {
                    continue;
                }
                const auto m = instances[slot].model;
                if (!m || m->state == kFailed) {
                    continue;
                }
                if (!m->up) {
                    settled = false;  // not up yet: drawn once it is
                    continue;
                }
                if (m->chosen++ == 0) {
                    shown.push_back(m);
                }
                chosen.push_back(slot);
            }
            UINT start = 0;
            for (const auto m : shown) {
                auto&      kind = batches[std::clamp(m->kind, 0, kKinds - 1)];
                const auto page = static_cast<std::size_t>(m->up.page);
                if (kind.size() <= page) {
                    kind.resize(page + 1);
                }
                kind[page].push_back({ m, start, m->chosen });
                m->start = start;
                start += std::exchange(m->chosen, 0u);
            }
            drawn.resize(chosen.size());
        }
        float low = a_view.player.z, high = low;
        {
            static std::vector<float> heights;
            // the heights of what lies about the view's middle, but for the odd ones
            heights.clear();
            for (const auto slot : chosen) {
                const auto& b = balls[slot];
                const auto& w = a_view.rows;
                if (b.kind != kWater && std::abs(w[0][0] * b.x + w[0][1] * b.y + w[0][2] * b.z + w[0][3]) < 1.0f && std::abs(w[1][0] * b.x + w[1][1] * b.y + w[1][2] * b.z + w[1][3]) < 1.0f) {
                    heights.push_back(b.z);
                }
            }
            if (heights.size() >= 4) {
                const auto at = [&](std::size_t a_n) {
                    std::ranges::nth_element(heights, heights.begin() + static_cast<std::ptrdiff_t>(a_n));
                    return heights[a_n];
                };
                low = at(heights.size() / 20);
                high = at(heights.size() - 1 - heights.size() / 20);
            }
            t.tall = std::max({ 300.0f, high - a_view.player.z, a_view.player.z - low });
        }
        for (const auto slot : chosen) {
            auto& in = instances[slot];
            if (in.shownAt <= 0.0f) {
                in.shownAt = std::max(now, 1.0e-3f);
            }
            auto& d = drawn[in.model->start++];
            d = {};
            std::memcpy(d.row, in.row, sizeof(d.row));
            if (now - in.shownAt < fadeTime) {
                d.extra[0] = in.shownAt;
                settled = false;
            }
            if (in.owner != 0 && in.owner == highlighted.load()) {
                d.extra[1] = 1.0f;
            }
            if (in.tint) {
                d.extra[3] = -static_cast<float>(in.tint);
            }
            if (in.owner == kLodLand || in.owner == kLodWater || in.owner == kLodTrees) {
                d.extra[2] = in.model->ranges.empty() ? 1.0f : 2.0f;  // 2: cell by cell (EachRange), nothing for the shader to leave out
                if (in.model->kind == kLand) {
                    // a block's level by its size (4, 8, 16, 32 cells across): a coarser one lies lower
                    const float half = (in.box[3] - in.box[0]) * 0.5f;
                    d.extra[3] = half < 20000.0f ? 1.0f : half < 40000.0f ? 2.5f : half < 75000.0f ? 5.0f : 10.0f;
                }
            }
        }
        perf.chooseUs += static_cast<std::int64_t>(MsSince(chooseStart) * 1000.0);
        t.lastKey = std::move(key);
        t.lastSig = version;
        t.lastSettled = settled;

        StateBackup backup;
        backup.Save(context);

        // the instances' data: one buffer for all, grown when too small
        if (!drawn.empty() && drawn.size() > r.instanceCapacity) {
            if (r.instanceVb) {
                r.instanceVb->Release();
                r.instanceVb = nullptr;
            }
            const UINT        capacity = static_cast<UINT>(std::max<std::size_t>(drawn.size() * 3 / 2, 4096));
            D3D11_BUFFER_DESC id{ capacity * static_cast<UINT>(sizeof(InstanceData)), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0 };
            r.instanceCapacity = SUCCEEDED(device->CreateBuffer(&id, nullptr, &r.instanceVb)) ? capacity : 0;
        }
        bool          instancesUp = false;
        std::uint64_t landKey = 0;  // which cells' own land is in
        if (!drawn.empty() && r.instanceVb) {
            D3D11_MAPPED_SUBRESOURCE mapped{};
            if (SUCCEEDED(context->Map(r.instanceVb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
                std::memcpy(mapped.pData, drawn.data(), drawn.size() * sizeof(InstanceData));
                context->Unmap(r.instanceVb, 0);
                instancesUp = true;
            }
        }

        Constants c{};
        std::copy(std::begin(a_view.sunDir), std::end(a_view.sunDir), c.sunDir);
        c.sunDir[3] = a_view.sun ? a_view.night : -1.0f;
        std::memcpy(c.row, a_view.rows, sizeof(c.row));
        c.player[0] = a_view.player.x;
        c.player[1] = a_view.player.y;
        c.player[2] = a_view.player.z;
        c.player[3] = a_view.cut;
        std::memcpy(c.ground, a_view.ground, sizeof(c.ground));
        std::memcpy(c.geometry, a_view.geometry, sizeof(c.geometry));
        std::memcpy(c.lines, a_view.lines, sizeof(c.lines));
        std::memcpy(c.shade, a_view.shade, sizeof(c.shade));
        std::memcpy(c.occluder, a_view.occluder, sizeof(c.occluder));
        std::memcpy(c.occluder2, a_view.occluder2, sizeof(c.occluder2));
        c.occluder2[2] = a_view.cutObjects ? 1.0f : 0.0f;
        c.timing[0] = now;
        c.timing[1] = fadeTime;
        const bool roadsOn = r.roadCorners > 0 && a_view.roads[3] > 0.0f;
        c.roadBox[0] = std::max(a_view.roads[3] - 1.0f, 0.0f);  // widened by this many world units either side
        c.roadBox[3] = roadsOn ? 1.0f : 0.0f;
        std::memcpy(c.roadLook, a_view.roads, sizeof(c.roadLook));
        std::memcpy(c.water, a_view.water, sizeof(c.water));
        std::memcpy(c.under, a_view.under, sizeof(c.under));
        std::memcpy(c.leaves, a_view.leaves, sizeof(c.leaves));
        if (fogOn) {
            std::memcpy(c.fog, a_view.fog, sizeof(c.fog));
            c.fogMap[0] = static_cast<float>(r.fogWindow.ox) * r.fogWindow.unit;
            c.fogMap[1] = static_cast<float>(r.fogWindow.oy) * r.fogWindow.unit;
            c.fogMap[2] = std::max(r.fogWindow.unit, 1.0f);
            c.fogMap[3] = a_view.fogNoise;
        }
        c.fogView[0] = static_cast<float>(a_view.width);
        c.fogView[1] = static_cast<float>(a_view.height);
        {
            // the cells round the character whose own landscape is on this picture, faded in: the distant land gives way there
            const int ox = static_cast<int>(std::floor(a_view.player.x / kCellSize)) - 16, oy = static_cast<int>(std::floor(a_view.player.y / kCellSize)) - 16;
            c.landOrigin[0] = static_cast<float>(ox);
            c.landOrigin[1] = static_cast<float>(oy);
            std::uint8_t mask[32 * 32]{};
            std::uint8_t wet[32 * 32]{};  // the cells whose own water is in
            std::uint8_t own[32 * 32]{};  // the cells whose own landscape is in
            for (std::uint32_t slot = 1; slot < balls.size(); ++slot) {
                const auto& ball = balls[slot];
                if (ball.r < 0.0f || (ball.kind != kLand && ball.kind != kWater) || ball.distant || ball.space != a_view.space) {
                    continue;
                }
                const auto& in = instances[slot];
                if (in.owner == kOwnWater && in.model && in.space == a_view.space && in.model->state == kReady && in.shownAt > 0.0f && now - in.shownAt >= fadeTime) {
                    // a plane covers the cells whose middle lies in it (its bound is a sphere round a square; a pond or
                    // a trough covers none)
                    const float half = (in.box[3] - in.box[0]) * 0.5f * 0.7071f;
                    if (half >= kCellSize * 0.45f) {
                        const float mx = (in.box[0] + in.box[3]) * 0.5f, my = (in.box[1] + in.box[4]) * 0.5f;
                        const auto  first = [&](float a_mid, int a_from) { return std::max(static_cast<int>(std::ceil((a_mid - half) / kCellSize - 0.5f)) - a_from, 0); };
                        const auto  past = [&](float a_mid, int a_from) { return std::min(static_cast<int>(std::floor((a_mid + half) / kCellSize - 0.5f)) - a_from, 31); };
                        for (int y = first(my, oy); y <= past(my, oy); ++y) {
                            for (int x = first(mx, ox); x <= past(mx, ox); ++x) {
                                wet[y * 32 + x] = 2;
                            }
                        }
                    }
                    continue;
                }
                if (!in.model || in.model->state != kReady || in.model->kind != kLand || in.owner == kLodLand || in.space != a_view.space || in.shownAt <= 0.0f || now - in.shownAt < fadeTime) {
                    continue;
                }
                const int cx = static_cast<int>(std::floor((in.box[0] + in.box[3]) * 0.5f / kCellSize)) - ox;
                const int cy = static_cast<int>(std::floor((in.box[1] + in.box[4]) * 0.5f / kCellSize)) - oy;
                if (cx >= 0 && cx < 32 && cy >= 0 && cy < 32) {
                    own[cy * 32 + cx] = 1;
                }
            }
            // the distant land goes only where a cell and every one round it has its own landscape: along the edge it
            // runs on under the cells' own (lower: hidden by it), so the step down to it shows that ground, not a black
            // gap through to nothing
            for (int y = 0; y < 32; ++y) {
                for (int x = 0; x < 32; ++x) {
                    bool all = own[y * 32 + x] != 0;
                    for (int dy = -1; dy <= 1 && all; ++dy) {
                        for (int dx = -1; dx <= 1 && all; ++dx) {
                            const int nx = x + dx, ny = y + dy;
                            all = nx >= 0 && nx < 32 && ny >= 0 && ny < 32 && own[ny * 32 + nx] != 0;
                        }
                    }
                    mask[y * 32 + x] = static_cast<std::uint8_t>((all ? 1 : 0) | wet[y * 32 + x] | (own[y * 32 + x] ? 4 : 0));
                }
            }
            if (r.landTex) {
                context->UpdateSubresource(r.landTex, 0, nullptr, mask, 32, 0);
            }
            cellMask.x = ox;
            cellMask.y = oy;
            std::copy(std::begin(mask), std::end(mask), cellMask.at.begin());
            landKey = 14695981039346656037ull;
            for (int y = 0; y < 32; ++y) {
                for (int x = 0; x < 32; ++x) {
                    if (mask[y * 32 + x] & 5) {
                        landKey = (landKey ^ (static_cast<std::uint64_t>(static_cast<std::uint32_t>((x + ox) * 65536 + y + oy)) * 8 + (mask[y * 32 + x] & 5))) * 1099511628211ull;
                    }
                }
            }
        }
        // the sun's map for this picture: drawn again once the view leaves it, and - a few times a second at most - when what
        // stands there changes
        auto& sun = r.suns[std::clamp(a_view.slot, 0, 1)];
        bool  drawSun = false;
        if (a_view.sun && a_view.lines[3] > 0.0f && a_view.shade[3] < 0.5f && instancesUp && r.vsSun && r.sunRaster && r.sunCmp && EnsureSun(device, sun, a_view.slot == 1 ? 4096u : 2048u)) {
            std::uint64_t sunKey = landKey;
            for (const std::uint64_t part : { version, (a_view.trees ? 1ull : 0ull) | (a_view.farTrees ? 2ull : 0ull) | (a_view.plants ? 4ull : 0ull) | (a_view.distant ? 8ull : 0ull),
                     a_view.cut < 1.0e6f ? static_cast<std::uint64_t>(static_cast<std::int64_t>(std::floor((a_view.player.z + a_view.cut) / 32.0f))) : 0ull }) {
                sunKey = (sunKey ^ part) * 1099511628211ull;
            }
            HoldHeights(sun, a_view.space, low, high);
            const bool moved = AimSun(a_view, sun, low, high);
            const bool changed = !sun.drawn || sun.key != sunKey || !sun.whole;
            drawSun = moved || !sun.drawn || (changed && now - sun.at > 0.25f);
            if (drawSun) {
                sun.key = sunKey;
                sun.at = now;
                sun.drawn = true;
            } else if (changed) {
                t.lastSettled = false;  // soon: the picture drawn again with it
            }
            std::memcpy(c.sunX, sun.x, sizeof(c.sunX));
            std::memcpy(c.sunY, sun.y, sizeof(c.sunY));
            std::memcpy(c.sunZ, sun.z, sizeof(c.sunZ));
            c.sunLook[0] = a_view.lines[3];
            c.sunLook[1] = 2.0f * sun.half / static_cast<float>(sun.size);
            c.sunLook[2] = 1.0f / static_cast<float>(sun.size);
            c.sunLook[3] = a_view.smooth ? 1.0f : 0.0f;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context->Map(r.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
            std::memcpy(mapped.pData, &c, sizeof(c));
            context->Unmap(r.cb, 0);
        }

        const D3D11_VIEWPORT viewport{ 0.0f, 0.0f, static_cast<float>(a_view.width), static_cast<float>(a_view.height), 0.0f, 1.0f };
        context->RSSetViewports(1, &viewport);
        context->RSSetState(r.raster);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->GSSetShader(nullptr, nullptr, 0);
        context->VSSetConstantBuffers(0, 1, &r.cb);
        context->PSSetConstantBuffers(0, 1, &r.cb);
        constexpr UINT kStride = sizeof(float) * 3, kOffset = 0;

        if (Settings::Map().debugLog) {
            gpuTimer.Begin(device, context, a_view.slot == 1);
        }
        if (drawSun) {
            DrawSun(device, context, a_view, sun);
            if (!sun.whole) {
                t.lastSettled = false;
            }
            context->RSSetViewports(1, &viewport);
            context->RSSetState(r.raster);
        }
        // first the roads into the road mask (a pixel: covered, the road's height - the upper of two), exact at any zoom
        const float none[4]{ 0.0f, -1.0e6f, 0.0f, 0.0f };
        context->ClearRenderTargetView(t.roadMaskRtv, none);
        if (roadsOn) {
            context->IASetInputLayout(r.roadLayout);
            context->VSSetShader(r.vsRoad, nullptr, 0);
            context->OMSetRenderTargets(1, &t.roadMaskRtv, nullptr);
            context->OMSetBlendState(r.roadBlend, nullptr, 0xFFFFFFFF);
            context->PSSetShader(r.psRoad, nullptr, 0);
            context->IASetVertexBuffers(0, 1, &r.roadVb, &kStride, &kOffset);
            context->Draw(r.roadCorners, 0);
        }

        const float clear[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
        context->ClearRenderTargetView(t.rtv, clear);
        context->ClearDepthStencilView(t.dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
        context->OMSetRenderTargets(1, &t.rtv, t.dsv);
        context->OMSetBlendState(r.blend, nullptr, 0xFFFFFFFF);
        context->OMSetDepthStencilState(r.depthState, 0);
        context->IASetInputLayout(r.layout);
        context->VSSetShader(r.vs, nullptr, 0);
        context->PSSetShader(r.ps, nullptr, 0);
        context->PSSetConstantBuffers(1, 1, &r.kindCb);
        ID3D11ShaderResourceView* const resources[3]{ t.roadMaskSrv, r.fogSrv, r.landSrv };
        context->PSSetShaderResources(0, 3, resources);
        if (c.sunLook[0] > 0.0f) {
            context->PSSetShaderResources(5, 1, &sun.srv);
            context->PSSetSamplers(0, 1, &r.sunCmp);
        }
        std::size_t drawnTriangles = 0, drawCalls = 0;
        if (instancesUp) {
            constexpr UINT kInstanceStride = sizeof(InstanceData);
            context->IASetVertexBuffers(1, 1, &r.instanceVb, &kInstanceStride, &kOffset);
            // objects first, then the landscape, then water (land above the water level hides it: the shore draws
            // itself); each with its own look (b1 says which)
            for (const int k : { kObjects, kLand, kTrees, kPlants, kGrass, kWater }) {
                if (std::ranges::all_of(batches[k], [](const auto& a_page) { return a_page.empty(); })) {
                    continue;
                }
                context->OMSetDepthStencilState(r.depthState, k == kObjects || k == kTrees || k == kPlants ? 1u : 0u);
                const float              kindValue[4]{ static_cast<float>(k), 0.0f, 0.0f, 0.0f };
                D3D11_MAPPED_SUBRESOURCE kindMap{};
                if (SUCCEEDED(context->Map(r.kindCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &kindMap))) {
                    std::memcpy(kindMap.pData, kindValue, sizeof(kindValue));
                    context->Unmap(r.kindCb, 0);
                }
                for (std::size_t p = 0; p < batches[k].size(); ++p) {
                    if (batches[k][p].empty()) {
                        continue;
                    }
                    const auto& page = arena.Pages()[p];
                    context->IASetVertexBuffers(0, 1, &page.vb, &kStride, &kOffset);
                    context->IASetIndexBuffer(page.ib, DXGI_FORMAT_R32_UINT, 0);
                    for (const auto& b : batches[k][p]) {
                        const auto& up = b.model->up;
                        if (!b.model->ranges.empty()) {
                            EachRange(*b.model, [&](UINT a_first, UINT a_count) {
                                context->DrawIndexedInstanced(a_count, b.count, up.index + a_first, static_cast<INT>(up.vertex), b.start);
                                drawnTriangles += static_cast<std::size_t>(a_count) / 3 * b.count;
                                ++drawCalls;
                            });
                            continue;
                        }
                        const UINT  split = k == kGrass ? b.model->split : 0u;
                        const UINT  indices = k != kGrass ? up.indices : nearGrass ? split : up.indices - split;
                        context->DrawIndexedInstanced(indices, b.count, up.index + (nearGrass ? 0u : split), static_cast<INT>(up.vertex), b.start);
                        drawnTriangles += static_cast<std::size_t>(indices) / 3 * b.count;
                        ++drawCalls;
                    }
                }
            }
        }
        // corners and edges, on what stands on the map
        if (ShadeConstants sc{}; a_view.lines[3] > 0.0f && a_view.shade[3] < 0.5f && instancesUp && r.psShade[r.samples > 1 ? 1 : 0] && r.shadeCb && r.shadeBlend && r.shadeDepth && t.depthSrv && t.dsvRead && ShadeOf(a_view, sc)) {
            D3D11_MAPPED_SUBRESOURCE shadeMap{};
            if (SUCCEEDED(context->Map(r.shadeCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &shadeMap))) {
                std::memcpy(shadeMap.pData, &sc, sizeof(sc));
                context->Unmap(r.shadeCb, 0);
                context->OMSetRenderTargets(1, &t.rtv, t.dsvRead);
                context->OMSetBlendState(r.shadeBlend, nullptr, 0xFFFFFFFF);
                context->OMSetDepthStencilState(r.shadeDepth, 1);
                context->IASetInputLayout(nullptr);
                context->VSSetShader(r.vsFog, nullptr, 0);
                context->PSSetShader(r.psShade[r.samples > 1 ? 1 : 0], nullptr, 0);
                context->PSSetConstantBuffers(2, 1, &r.shadeCb);
                context->PSSetShaderResources(r.samples > 1 ? 3 : 4, 1, &t.depthSrv);
                context->Draw(3, 0);
                ++drawCalls;
            }
        }
        // the fog over the empty background (what was drawn was fogged as it was)
        if (fogOn && r.vsFog && r.psFog) {
            context->OMSetBlendState(r.fogBlend, nullptr, 0xFFFFFFFF);
            context->OMSetDepthStencilState(r.noDepth, 0);
            context->IASetInputLayout(nullptr);
            context->VSSetShader(r.vsFog, nullptr, 0);
            context->PSSetShader(r.psFog, nullptr, 0);
            context->Draw(3, 0);
            ++drawCalls;
        }
        guard.unlock();

        if (r.samples > 1) {
            context->ResolveSubresource(t.resolved, 0, t.color, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
        } else {
            context->CopyResource(t.resolved, t.color);
        }
        gpuTimer.End(context);
        if (Settings::Map().debugLog) {
            PictureProbe(device, context, t, std::clamp(a_view.slot, 0, 1));
        }
        backup.Restore(context);
        t.drawn = true;
        t.lastView = a_view;
        const auto us = static_cast<std::int64_t>(MsSince(renderStart) * 1000.0);
        ++perf.renders;
        ++perf.redraws;
        perf.renderUs += us;
        ++live.redraws;
        live.renderUs += us;
        Raise(live.renderMaxUs, us);
        live.drawnInstances = drawn.size();
        live.drawnTriangles = drawnTriangles;
        live.drawCalls = drawCalls;
        perf.drawCalls = drawCalls;
        Raise(perf.renderMaxUs, us);
        return t.srv;
    }
}
