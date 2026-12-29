#include "Categories.h"
#include "Fog.h"
#include "Icons.h"
#include "MapMesh.h"
#include "Menu.h"
#include "Overlay.h"
#include "MiniMap.h"
#include "Pathing.h"
#include "Settings.h"

namespace
{
    void SetupLog()
    {
        auto path = logger::log_directory();
        if (!path) {
            return;
        }
        *path /= "DetailedMiniMap.log";
        auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
        auto log = std::make_shared<spdlog::logger>("global log", std::move(sink));
        log->set_level(spdlog::level::warn);  // warnings and errors only, unless the detailed log is on (Settings)
        log->flush_on(spdlog::level::warn);
        log->set_pattern("[%H:%M:%S] [%l] %v");
        spdlog::set_default_logger(std::move(log));
        spdlog::flush_every(std::chrono::seconds(3));  // the detailed log: out every few seconds, not a disk write a line
    }

    void OnMessage(SKSE::MessagingInterface::Message* a_msg)
    {
        if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
            MapMesh::Prepare();
            Overlay::Prepare();
            Menu::Register();
            MiniMap::Register();
        } else if (a_msg->type == SKSE::MessagingInterface::kPostLoadGame || a_msg->type == SKSE::MessagingInterface::kNewGame) {
            // not at kDataLoaded: other plugins set their hooks then and look for free addresses for them (Integrated Bow's
            // was reported to find none), and this takes hundreds of MB of those at once
            Pathing::Start();
            MiniMap::OnGameLoaded();
            MapMesh::ReloadFilter();
        }
    }
}

// the map is what the game has loaded around the character; only the fog of war goes into the save's co-save (.skse)
SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    SKSE::Init(a_skse);
    SetupLog();
    Fog::Register();
    Categories::Load();
    Settings::Load();
    Icons::UseStyle(Settings::Map().look.iconStyle);
    MiniMap::Install();
    SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
    return true;
}
