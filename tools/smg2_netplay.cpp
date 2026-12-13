// Super Mario Galaxy 2 (SB4E01) Wii Online Netplay Lobby & Session Manager
// (2-Player Co-Star Luma over Direct-IP UDP).
//
// Fixes & enhancements over upstream ModernGekko netplay_session.cpp:
// - Uses SMG2 Wii Remote + Nunchuk (P1 Mario) + Co-Star Luma (P2) control
//   presets instead of sideways Wii Remote defaults.
// - Selects StaticRecomp when a static module is loaded, else JIT64 (so
//   RecompLauncher --allow-interpreter release builds work cleanly in Netplay).
// - Adds --netplay-menu ImGui Host/Join dialog for RecompLauncher users.
// - Supports SMG2_NETPLAY_AUTO_START for automated 2-instance UDP loopback tests
//   (waits until local player's game_status == SameGame before SetReady(true)).

#include "netplay_session.hpp"
#include "netplay_compatibility.hpp"
#include "smg2_controls.hpp"
#include "smg2_features.hpp"

#include "Core/Boot/Boot.h"
#include "Core/Config/MainSettings.h"
#include "Core/Config/NetplaySettings.h"
#include "Core/IOS/FS/FileSystem.h"
#include "Core/NetPlay/NetPlayClient.h"
#include "Core/NetPlay/NetPlayServer.h"
#include "Core/PowerPC/PowerPC.h"
#include "UICommon/GameFile.h"
#include "UICommon/UICommon.h"
#include "runtime/dolphin_runtime_internal.hpp"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace moderngekko::frontend {
namespace {

struct ControllerOption {
  std::string label;
  std::string device;
  bool has_gyro = false;
};

std::vector<ControllerOption> EnumerateLocalControllers() {
  std::vector<ControllerOption> result;
  for (const auto& pad : smg2::controls::EnumerateGamepadsActiveSdl()) {
    result.push_back({pad.label, pad.device, pad.has_gyro});
  }
#if defined(_WIN32)
  result.push_back({"Keyboard + Mouse (WASD + Mouse Pointer)",
                    smg2::controls::kKeyboardDevice, false});
#endif
  return result;
}

class Smg2SessionUI final : public NetPlay::NetPlayUI {
public:
  explicit Smg2SessionUI(std::shared_ptr<UICommon::GameFile> game)
      : m_game(std::move(game)) {}

  void SetClient(NetPlay::NetPlayClient* client) {
    std::lock_guard lock(m_mutex);
    m_client = client;
  }

  void SetHosting(bool hosting) {
    std::lock_guard lock(m_mutex);
    m_hosting = hosting;
  }

  void SetRuntime(Runtime* runtime) {
    std::lock_guard lock(m_mutex);
    m_runtime = runtime;
  }

  bool TakeStartRequest() { return m_start_requested.exchange(false); }

  std::unique_ptr<BootSessionData> TakeBootData() {
    std::lock_guard lock(m_mutex);
    return std::move(m_boot_data);
  }

  std::string Error() {
    std::lock_guard lock(m_mutex);
    return m_error;
  }

  std::string Status() {
    std::lock_guard lock(m_mutex);
    return m_status;
  }

  u32 BufferSize() const { return m_buffer_size.load(); }
  bool ConnectionLost() const { return m_connection_lost.load(); }

  void ClearReadyState() {
    if (m_client)
      m_client->SetReady(false);
  }

  void BootGame(const std::string&,
                std::unique_ptr<BootSessionData> boot_session_data) override {
    std::lock_guard lock(m_mutex);
    m_boot_data = std::move(boot_session_data);
  }

  void StopGame() override {
    std::lock_guard lock(m_mutex);
    if (m_runtime)
      m_runtime->RequestStop();
  }

  bool IsHosting() const override { return m_hosting; }
  void Update() override {}

  void AppendChat(const std::string& msg) override {
    std::lock_guard lock(m_mutex);
    m_status = msg;
  }

  void OnMsgChangeGame(const NetPlay::SyncIdentifier&,
                       const std::string& name) override {
    std::lock_guard lock(m_mutex);
    m_status = "Game: " + name;
  }

  void OnMsgChangeGBARom(int, const NetPlay::GBAConfig&) override {}
  void OnMsgStartGame() override { m_start_requested = true; }
  void OnMsgStopGame() override { StopGame(); }
  void OnMsgPowerButton() override { StopGame(); }

  void OnPlayerConnect(const std::string& player) override {
    std::lock_guard lock(m_mutex);
    m_status = player + " joined";
  }

  void OnPlayerDisconnect(const std::string& player) override {
    std::lock_guard lock(m_mutex);
    m_status = player + " left";
  }

  void OnPadBufferChanged(u32 buffer) override { m_buffer_size = buffer; }
  void OnHostInputAuthorityChanged(bool) override {}

  void OnDesync(u32 frame, const std::string& player) override {
    {
      std::lock_guard lock(m_mutex);
      m_error = "Desync at frame " + std::to_string(frame);
      if (!player.empty())
        m_error += " reported for " + player;
    }
    StopGame();
  }

  void OnConnectionLost() override {
    m_connection_lost = true;
    {
      std::lock_guard lock(m_mutex);
      m_error = "Connection to the netplay host was lost";
    }
    StopGame();
  }

  void OnConnectionError(const std::string& message) override {
    std::lock_guard lock(m_mutex);
    m_error = message;
  }

  void OnTraversalError(Common::TraversalClient::FailureReason) override {
    OnConnectionError("Direct connection failed");
  }

  void OnTraversalStateChanged(Common::TraversalClient::State) override {}

  void OnGameStartAborted() override {
    std::lock_guard lock(m_mutex);
    m_error = "Game start was aborted";
  }

  void OnGolferChanged(bool, const std::string&) override {}
  void OnTtlDetermined(u8) override {}
  bool IsRecording() override { return false; }

  std::shared_ptr<const UICommon::GameFile>
  FindGameFile(const NetPlay::SyncIdentifier& sync_identifier,
               NetPlay::SyncIdentifierComparison* found) override {
    const auto comparison = m_game->CompareSyncIdentifier(sync_identifier);
    if (found)
      *found = comparison;
    return m_game;
  }

  std::string FindGBARomPath(const std::array<u8, 20>&, std::string_view,
                             int) override {
    return {};
  }

  void ShowGameDigestDialog(const std::string&) override {}
  void SetGameDigestProgress(int, int) override {}
  void SetGameDigestResult(int, const std::string&) override {}
  void AbortGameDigest() override {}
  void OnIndexAdded(bool, std::string) override {}
  void OnIndexRefreshFailed(std::string) override {}

  void ShowChunkedProgressDialog(const std::string& title, u64 data_size,
                                 std::span<const int>) override {
    std::lock_guard lock(m_mutex);
    m_status = title;
    m_progress_size = data_size;
    m_progress = 0;
  }

  void HideChunkedProgressDialog() override {
    std::lock_guard lock(m_mutex);
    m_progress_size = 0;
    m_progress = 0;
  }

  void SetChunkedProgress(int, u64 progress) override {
    std::lock_guard lock(m_mutex);
    m_progress = progress;
  }

  void SetHostWiiSyncData(std::vector<u64> titles,
                          std::string redirect_folder) override {
    std::lock_guard lock(m_mutex);
    if (m_client)
      m_client->SetWiiSyncData(nullptr, std::move(titles),
                               std::move(redirect_folder));
  }

private:
  std::shared_ptr<UICommon::GameFile> m_game;
  mutable std::mutex m_mutex;
  NetPlay::NetPlayClient* m_client = nullptr;
  Runtime* m_runtime = nullptr;
  bool m_hosting = false;
  std::atomic<bool> m_start_requested{false};
  std::atomic<bool> m_connection_lost{false};
  std::atomic<u32> m_buffer_size{5};
  std::unique_ptr<BootSessionData> m_boot_data;
  std::string m_error;
  std::string m_status;
  u64 m_progress_size = 0;
  u64 m_progress = 0;
};

class Smg2LobbyWindow {
public:
  bool Open(WindowSystem window_system, const char* title) {
#if defined(__linux__)
    SDL_SetHint(SDL_HINT_VIDEO_DRIVER,
                window_system == WindowSystem::Wayland ? "wayland" : "x11");
#else
    (void)window_system;
#endif
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
      return false;
    const float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    m_window = SDL_CreateWindow(
        title, static_cast<int>(840 * scale), static_cast<int>(640 * scale),
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (!m_window)
      return false;
    m_renderer = SDL_CreateRenderer(m_window, "vulkan");
    if (!m_renderer)
      m_renderer = SDL_CreateRenderer(m_window, nullptr);
    if (!m_renderer)
      return false;
    SDL_SetRenderVSync(m_renderer, 1);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;
    ImGui::StyleColorsDark();
    ImGui::GetStyle().ScaleAllSizes(scale);
    ImGui::GetStyle().FontScaleDpi = scale;
    ImGui_ImplSDL3_InitForSDLRenderer(m_window, m_renderer);
    ImGui_ImplSDLRenderer3_Init(m_renderer);
    m_open = true;
    return true;
  }

  ~Smg2LobbyWindow() { Close(); }

  void Close() {
    if (!m_open)
      return;
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(m_renderer);
    SDL_DestroyWindow(m_window);
    SDL_Quit();
    m_renderer = nullptr;
    m_window = nullptr;
    m_open = false;
  }

  bool Frame() {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
      ImGui_ImplSDL3_ProcessEvent(&event);
      if (event.type == SDL_EVENT_QUIT ||
          event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
        return false;
    }
    ImGui_ImplSDLRenderer3_NewFrame();
    ImGui_ImplSDL3_NewFrame();
    ImGui::NewFrame();
    return true;
  }

  void Present() {
    ImGui::Render();
    const ImGuiIO& io = ImGui::GetIO();
    SDL_SetRenderScale(m_renderer, io.DisplayFramebufferScale.x,
                       io.DisplayFramebufferScale.y);
    SDL_SetRenderDrawColor(m_renderer, 14, 18, 32, 255);
    SDL_RenderClear(m_renderer);
    ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), m_renderer);
    SDL_RenderPresent(m_renderer);
  }

private:
  SDL_Window* m_window = nullptr;
  SDL_Renderer* m_renderer = nullptr;
  bool m_open = false;
};

bool RunHeadlessAutoStartLobby(RuntimeConfig& runtime_config,
                               Smg2SessionUI& ui,
                               NetPlay::NetPlayClient& client,
                               NetPlay::NetPlayServer* server) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(25);
  bool sent_ready = false;
  bool requested_start = false;

  while (std::chrono::steady_clock::now() < deadline) {
    if (ui.ConnectionLost())
      return false;

    const std::vector<NetPlay::Player> players = client.GetPlayersSnapshot();
    const NetPlay::PadMappingArray wii_map = client.GetWiimoteMappingSnapshot();

    if (!sent_ready) {
      const auto local_it =
          std::ranges::find_if(players, [&](const NetPlay::Player& p) {
            return client.IsLocalPlayer(p.pid);
          });
      if (local_it != players.end() &&
          local_it->game_status == NetPlay::SyncIdentifierComparison::SameGame) {
        client.SetReady(true);
        sent_ready = true;
      }
    }

    if (server && !requested_start && server->CanStart()) {
      std::cerr << "netplay: wiimote_map=" << static_cast<int>(wii_map[0]) << ','
                << static_cast<int>(wii_map[1]) << ','
                << static_cast<int>(wii_map[2]) << ','
                << static_cast<int>(wii_map[3]) << '\n';
      server->RequestStartGame();
      requested_start = true;
    }

    if (ui.TakeStartRequest()) {
      std::cerr << "netplay: starting wiimote_map="
                << static_cast<int>(wii_map[0]) << ','
                << static_cast<int>(wii_map[1]) << ','
                << static_cast<int>(wii_map[2]) << ','
                << static_cast<int>(wii_map[3]) << '\n';
      client.StartGame((runtime_config.game_root / "sys" / "main.dol").string());
    }

    auto boot_data = ui.TakeBootData();
    if (boot_data) {
      detail::SetBootSessionData(std::move(boot_data));
      return true;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  std::cerr << "netplay: auto-start timed out waiting for players\n";
  return false;
}

bool RunInteractiveLobby(RuntimeConfig& runtime_config,
                         ConfigResult& frontend_config,
                         NetplayOptions& options,
                         smg2::controls::Preset preset,
                         Smg2SessionUI& ui,
                         NetPlay::NetPlayClient& client,
                         NetPlay::NetPlayServer* server) {
  Smg2LobbyWindow window;
  if (!window.Open(runtime_config.window_system,
                   "Super Mario Galaxy 2 — Co-Star Netplay Lobby"))
    return false;

  std::vector<ControllerOption> available = EnumerateLocalControllers();
  auto last_refresh = std::chrono::steady_clock::now();
  bool running = true;
  while (running) {
    if (!window.Frame())
      break;

    const auto now = std::chrono::steady_clock::now();
    if (now - last_refresh >= std::chrono::seconds(1)) {
      available = EnumerateLocalControllers();
      last_refresh = now;
    }

    const std::vector<NetPlay::Player> players = client.GetPlayersSnapshot();
    const NetPlay::PadMappingArray wiimote_mapping =
        client.GetWiimoteMappingSnapshot();
    const u8 assigned = client.GetAssignedControllerCount();
    if (assigned > 0 && options.controllers.size() > assigned) {
      options.controllers.resize(assigned);
      frontend_config.controllers = options.controllers;
      frontend_config.controller = options.controllers.front();
      std::string ignored;
      SaveConfig(runtime_config.user_directory, frontend_config, &ignored);
    }

    if (ui.TakeStartRequest())
      client.StartGame((runtime_config.game_root / "sys" / "main.dol").string());
    auto boot_data = ui.TakeBootData();
    if (boot_data) {
      detail::SetBootSessionData(std::move(boot_data));
      window.Close();
      return true;
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::Begin("Super Mario Galaxy 2 Netplay", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoSavedSettings);
    ImGui::TextUnformatted(server
                               ? "Hosting Super Mario Galaxy 2 Co-Star Netplay"
                               : "Connected to Super Mario Galaxy 2 Host");
    if (server) {
      ImGui::Text("UDP port: %u", server->GetPort());
      for (const std::string& interface_name : server->GetInterfaceSet())
        ImGui::Text("%s: %s", interface_name.c_str(),
                    server->GetInterfaceHost(interface_name).c_str());
    } else {
      ImGui::Text("Host: %s:%u", options.address.c_str(), options.port);
    }
    ImGui::Text("Input buffer: %u frames%s", ui.BufferSize(),
                server && options.buffer == "auto" ? " (auto)" : "");
    ImGui::TextDisabled(
        "Wii Remote 1 = Mario (Wii Remote + Nunchuk)   |   Wii Remote 2 = Co-Star Luma");
    ImGui::Separator();

    if (ImGui::BeginTable("players", 5,
                          ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg)) {
      ImGui::TableSetupColumn("Player");
      ImGui::TableSetupColumn("Ping");
      ImGui::TableSetupColumn("Role / Slot");
      ImGui::TableSetupColumn("Game");
      ImGui::TableSetupColumn("Ready");
      ImGui::TableHeadersRow();
      for (const NetPlay::Player& player : players) {
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextUnformatted(player.name.c_str());
        ImGui::TableSetColumnIndex(1);
        ImGui::Text("%u ms", player.ping);
        ImGui::TableSetColumnIndex(2);
        std::string slots;
        for (std::size_t i = 0; i < 2; ++i) {
          if (wiimote_mapping[i] != player.pid)
            continue;
          if (!slots.empty())
            slots += ", ";
          slots += (i == 0 ? "P1 Mario" : "P2 Co-Star Luma");
        }
        ImGui::TextUnformatted(slots.empty() ? "Spectator" : slots.c_str());
        ImGui::TableSetColumnIndex(3);
        ImGui::TextUnformatted(
            player.game_status == NetPlay::SyncIdentifierComparison::SameGame
                ? "Match"
                : "Mismatch");
        ImGui::TableSetColumnIndex(4);
        ImGui::TextUnformatted(player.ready ? "Ready" : "Not ready");
      }
      ImGui::EndTable();
    }

    ImGui::Spacing();
    ImGui::TextUnformatted("Local Controllers (1-2 slots):");
    std::size_t total_assigned = 0;
    for (const NetPlay::Player& player : players)
      total_assigned += player.controller_count;
    const std::size_t local_limit =
        std::min<std::size_t>(2, assigned + (total_assigned < 2 ? 2 - total_assigned : 0));
    for (const ControllerOption& controller : available) {
      bool selected = std::ranges::contains(options.controllers, controller.device);
      ImGui::BeginDisabled(!selected && options.controllers.size() >= local_limit);
      if (ImGui::Checkbox(controller.label.c_str(), &selected)) {
        if (selected)
          options.controllers.push_back(controller.device);
        else if (options.controllers.size() > 1)
          std::erase(options.controllers, controller.device);
        frontend_config.controllers = options.controllers;
        frontend_config.controller = options.controllers.front();
        std::string error;
        if (smg2::controls::WriteNetplayWiimoteConfig(
                runtime_config.user_directory, preset, options.controllers, &error) &&
            SaveConfig(runtime_config.user_directory, frontend_config, &error)) {
          client.SetLocalControllerCount(static_cast<u8>(options.controllers.size()));
          client.SetReady(false);
        }
      }
      ImGui::EndDisabled();
    }

    const auto local_player =
        std::ranges::find_if(players, [&](const NetPlay::Player& player) {
          return client.IsLocalPlayer(player.pid);
        });
    const bool local_ready = local_player != players.end() && local_player->ready;
    if (ImGui::Button(local_ready ? "Not Ready" : "Ready", ImVec2(140, 38)))
      client.SetReady(!local_ready);

    if (server) {
      ImGui::SameLine();
      const bool can_start = server->CanStart();
      ImGui::BeginDisabled(!can_start);
      if (ImGui::Button("Launch Co-Op", ImVec2(160, 38)))
        server->RequestStartGame();
      ImGui::EndDisabled();
      if (!can_start)
        ImGui::TextDisabled(
            "Both players (P1 Mario + P2 Co-Star Luma) must be ready to launch");
    }

    const std::string status = ui.Status();
    const std::string error = ui.Error();
    if (!status.empty())
      ImGui::TextWrapped("%s", status.c_str());
    if (!error.empty())
      ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.3f, 1.0f), "%s", error.c_str());
    ImGui::End();
    window.Present();

    if (ui.ConnectionLost())
      running = false;
  }
  return false;
}

}  // namespace

int RunSmg2NetplayLobby(RuntimeConfig runtime_config,
                        ConfigResult frontend_config,
                        NetplayOptions options,
                        smg2::controls::Preset preset,
                        smg2::features::Smg2Settings smg2_settings,
                        int effective_volume) {
  if (options.controllers.empty())
    return static_cast<int>(NetplayExitCode::InvalidConfiguration);
  if (options.controllers.size() > 2)
    options.controllers.resize(2);

  {
    std::string cfg_err;
    smg2::controls::WriteNetplayWiimoteConfig(
        runtime_config.user_directory, preset, options.controllers, &cfg_err);
  }

  std::cerr << "netplay: initializing Dolphin services\n";
  UICommon::SetUserDirectory(runtime_config.user_directory.string());
  UICommon::Init();
  detail::SetExternalUICommon(true);

  const bool has_static_module =
      runtime_config.module.kind != ModuleSource::Kind::None;
  Config::SetBase(Config::MAIN_CPU_THREAD, true);
  Config::SetBase(Config::MAIN_CPU_CORE,
                  has_static_module ? PowerPC::CPUCore::StaticRecomp
                                    : PowerPC::CPUCore::JIT64);
  Config::SetBase(Config::NETPLAY_SAVEDATA_LOAD, true);
  Config::SetBase(Config::NETPLAY_SAVEDATA_WRITE, true);
  Config::SetBase(Config::NETPLAY_SAVEDATA_SYNC_ALL_WII, false);
  Config::SetBase(Config::NETPLAY_SYNC_CODES, false);
  Config::SetBase(Config::NETPLAY_STRICT_SETTINGS_SYNC, true);
  Config::SetBase(Config::NETPLAY_NETWORK_MODE, std::string("fixeddelay"));
  Config::SetBase(Config::NETPLAY_USE_INDEX, false);

  auto game = std::make_shared<UICommon::GameFile>(
      (runtime_config.game_root / "sys" / "main.dol").string());
  if (!game->IsValid()) {
    detail::SetExternalUICommon(false);
    UICommon::Shutdown();
    return static_cast<int>(NetplayExitCode::InvalidConfiguration);
  }

  const GameInspectResult inspected = InspectGame(runtime_config.game_root);
  if (!inspected) {
    detail::SetExternalUICommon(false);
    UICommon::Shutdown();
    return static_cast<int>(NetplayExitCode::InvalidConfiguration);
  }

  std::cerr << "netplay: validating compatibility\n";
  NetPlay::SetCompatibilityFingerprint(
      CompatibilityFingerprint(runtime_config, *inspected.metadata));
  std::cerr << "netplay: compatibility validated\n";

  Smg2SessionUI ui(game);
  const NetPlay::NetTraversalConfig direct{};
  std::unique_ptr<NetPlay::NetPlayServer> server;
  std::unique_ptr<NetPlay::NetPlayClient> client;
  if (options.role == NetplayRole::Host) {
    std::cerr << "netplay: opening host on UDP port " << options.port << '\n';
    ui.SetHosting(true);
    server = std::make_unique<NetPlay::NetPlayServer>(options.port, false, &ui,
                                                      direct);
    if (!server->is_connected) {
      server.reset();
      detail::SetExternalUICommon(false);
      UICommon::Shutdown();
      return static_cast<int>(NetplayExitCode::Failed);
    }
    server->SetHostInputAuthority(false);
    server->SetAdaptiveBuffer(options.buffer == "auto");
    if (options.buffer != "auto")
      server->AdjustPadBufferSize(
          static_cast<unsigned int>(std::stoul(options.buffer)));
    server->ChangeGame(game->GetSyncIdentifier(),
                       inspected.metadata->game_name);
    client = std::make_unique<NetPlay::NetPlayClient>(
        "127.0.0.1", server->GetPort(), &ui, options.nickname, direct,
        static_cast<u8>(options.controllers.size()));
  } else {
    std::cerr << "netplay: connecting to " << options.address << ':'
              << options.port << '\n';
    client = std::make_unique<NetPlay::NetPlayClient>(
        options.address, options.port, &ui, options.nickname, direct,
        static_cast<u8>(options.controllers.size()));
  }

  if (!client->IsConnected()) {
    const NetPlay::ConnectionError connection_error =
        client->GetConnectionError();
    const std::string error = ui.Error();
    if (!error.empty())
      std::cerr << "netplay: " << error << '\n';
    client.reset();
    server.reset();
    detail::SetExternalUICommon(false);
    UICommon::Shutdown();
    switch (connection_error) {
      case NetPlay::ConnectionError::VersionMismatch:
        return static_cast<int>(NetplayExitCode::VersionMismatch);
      case NetPlay::ConnectionError::CompatibilityMismatch:
        return static_cast<int>(NetplayExitCode::CompatibilityMismatch);
      case NetPlay::ConnectionError::RoomFull:
        return static_cast<int>(NetplayExitCode::RoomFull);
      case NetPlay::ConnectionError::GameRunning:
        return static_cast<int>(NetplayExitCode::GameRunning);
      case NetPlay::ConnectionError::ServerFull:
        return static_cast<int>(NetplayExitCode::ServerFull);
      case NetPlay::ConnectionError::NameTooLong:
        return static_cast<int>(NetplayExitCode::NicknameRejected);
      case NetPlay::ConnectionError::NoError:
        return static_cast<int>(NetplayExitCode::HostUnavailable);
    }
  }
  ui.SetClient(client.get());

  const bool auto_start = std::getenv("SMG2_NETPLAY_AUTO_START") != nullptr;
  int result = 0;
  bool remain = true;
  while (remain) {
    const bool boot =
        auto_start
            ? RunHeadlessAutoStartLobby(runtime_config, ui, *client,
                                        server.get())
            : RunInteractiveLobby(runtime_config, frontend_config, options,
                                  preset, ui, *client, server.get());
    if (!boot)
      break;

    auto created = Runtime::Create(runtime_config);
    if (!created) {
      std::cerr << "netplay: runtime init failed: " << created.error->message
                << '\n';
      result = 1;
      break;
    }
    smg2::features::ApplyDisplayAndPacingSettings(smg2_settings,
                                                  runtime_config.headless);
    smg2::features::VolumeController::ApplyAudioVolume(
        effective_volume, runtime_config.audio.mute);
    smg2::features::VolumeController volume_controller;
    if (!runtime_config.headless) {
      volume_controller.Start(runtime_config.user_directory, effective_volume,
                              runtime_config.audio.mute);
    }
    ui.SetRuntime(created.runtime.get());
    const RuntimeRunResult run_result = created.runtime->Run();
    volume_controller.Stop();
    smg2::features::DetachDolphinNoGuiWindowProc(runtime_config.headless);
    ui.SetRuntime(nullptr);
    client->Stop();
    client->StopGame();
    created.runtime.reset();
    ui.ClearReadyState();
    if (run_result.error)
      result = 1;
    if (auto_start)
      break;
    remain = !ui.ConnectionLost();
  }

  client.reset();
  server.reset();
  detail::SetExternalUICommon(false);
  UICommon::Shutdown();
  return result;
}

int RunSmg2NetplayMenu(RuntimeConfig runtime_config,
                       ConfigResult frontend_config,
                       smg2::controls::Preset preset,
                       smg2::features::Smg2Settings smg2_settings,
                       int effective_volume) {
  std::array<char, 64> nickname_buf{};
  std::array<char, 128> address_buf{};
  std::snprintf(nickname_buf.data(), nickname_buf.size(), "%s",
                frontend_config.netplay_nickname.empty()
                    ? "Player"
                    : frontend_config.netplay_nickname.c_str());
  std::snprintf(address_buf.data(), address_buf.size(), "%s",
                frontend_config.netplay_address.empty()
                    ? "127.0.0.1"
                    : frontend_config.netplay_address.c_str());
  int port = frontend_config.netplay_port > 0 ? frontend_config.netplay_port
                                              : 2626;
  const char* buffer_choices[] = {"auto", "2", "4", "6", "8", "10", "12"};
  int buffer_idx = 0;
  for (int i = 0; i < 7; ++i) {
    if (frontend_config.netplay_buffer == buffer_choices[i]) {
      buffer_idx = i;
      break;
    }
  }

  const char* preset_labels[] = {
      "Auto (Gyro if available, else Stick / KBM)",
      "Gamepad + Right-Stick Pointer (3D All-Stars)",
      "Gamepad + Native Gyro Pointer & Tilt",
      "Keyboard + Mouse",
  };
  int preset_idx = 0;
  switch (preset) {
    case smg2::controls::Preset::Auto:
      preset_idx = 0;
      break;
    case smg2::controls::Preset::GamepadStick:
      preset_idx = 1;
      break;
    case smg2::controls::Preset::GamepadGyro:
      preset_idx = 2;
      break;
    case smg2::controls::Preset::KeyboardMouse:
      preset_idx = 3;
      break;
  }

  std::optional<NetplayRole> chosen_role;
  std::vector<std::string> chosen_controllers;
  std::string status_error;

  {
    Smg2LobbyWindow window;
    if (!window.Open(runtime_config.window_system,
                     "Super Mario Galaxy 2 — Online Co-Star Netplay")) {
      std::cerr << "netplay: failed to open multiplayer menu window\n";
      return 1;
    }

    std::vector<ControllerOption> available = EnumerateLocalControllers();
    if (!available.empty())
      chosen_controllers.push_back(available.front().device);
    else
      chosen_controllers.push_back(smg2::controls::kKeyboardDevice);

    auto last_refresh = std::chrono::steady_clock::now();
    while (window.Frame()) {
      const auto now = std::chrono::steady_clock::now();
      if (now - last_refresh >= std::chrono::seconds(1)) {
        available = EnumerateLocalControllers();
        last_refresh = now;
      }

      const ImGuiViewport* viewport = ImGui::GetMainViewport();
      ImGui::SetNextWindowPos(viewport->WorkPos);
      ImGui::SetNextWindowSize(viewport->WorkSize);
      ImGui::Begin("Super Mario Galaxy 2 — Online Co-Star Netplay", nullptr,
                   ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                       ImGuiWindowFlags_NoSavedSettings);

      ImGui::TextUnformatted(
          "Super Mario Galaxy 2 — Online Co-Star Luma Netplay (Direct-IP UDP)");
      ImGui::TextDisabled(
          "Play 2-Player Co-Star Mode online: P1 controls Mario, P2 controls Co-Star Luma.");
      ImGui::Separator();
      ImGui::Spacing();

      ImGui::InputText("Nickname", nickname_buf.data(), nickname_buf.size());
      ImGui::InputInt("UDP Port", &port);
      port = std::clamp(port, 1, 65535);
      ImGui::Combo("Input Buffer", &buffer_idx, buffer_choices, 7);
      ImGui::Combo("Control Preset", &preset_idx, preset_labels, 4);

      ImGui::Spacing();
      ImGui::Separator();
      ImGui::TextUnformatted("Local Controller (1 slot per PC for online co-op):");
      for (const ControllerOption& opt : available) {
        bool selected = std::ranges::contains(chosen_controllers, opt.device);
        ImGui::BeginDisabled(!selected && chosen_controllers.size() >= 2);
        if (ImGui::Checkbox(opt.label.c_str(), &selected)) {
          if (selected)
            chosen_controllers.push_back(opt.device);
          else if (chosen_controllers.size() > 1)
            std::erase(chosen_controllers, opt.device);
        }
        ImGui::EndDisabled();
      }

      ImGui::Spacing();
      ImGui::Separator();
      ImGui::TextUnformatted("Host a New Co-Star Session");
      ImGui::TextDisabled(
          "Forward UDP port %d on your router, or connect over LAN / Tailscale / ZeroTier.",
          port);
      if (ImGui::Button("Host Online Co-Star", ImVec2(240, 42))) {
        chosen_role = NetplayRole::Host;
        break;
      }

      ImGui::Spacing();
      ImGui::Separator();
      ImGui::TextUnformatted("Join a Friend's Co-Star Session");
      ImGui::InputText("Host IP / Address", address_buf.data(),
                       address_buf.size());
      if (ImGui::Button("Join Online Co-Star", ImVec2(240, 42))) {
        if (address_buf[0] == '\0') {
          status_error = "Enter the host's IP address before joining.";
        } else {
          chosen_role = NetplayRole::Join;
          break;
        }
      }

      if (!status_error.empty()) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(1.0f, 0.35f, 0.3f, 1.0f), "%s",
                           status_error.c_str());
      }

      ImGui::End();
      window.Present();
    }
    window.Close();
  }

  if (!chosen_role)
    return 0;

  const smg2::controls::Preset selected_preset =
      preset_idx == 1 ? smg2::controls::Preset::GamepadStick
      : preset_idx == 2 ? smg2::controls::Preset::GamepadGyro
      : preset_idx == 3 ? smg2::controls::Preset::KeyboardMouse
                        : smg2::controls::Preset::Auto;

  NetplayOptions options;
  options.role = *chosen_role;
  options.address =
      address_buf[0] != '\0' ? std::string(address_buf.data()) : "127.0.0.1";
  options.port = static_cast<std::uint16_t>(port);
  options.nickname =
      nickname_buf[0] != '\0' ? std::string(nickname_buf.data()) : "Player";
  options.buffer = buffer_choices[buffer_idx];
  options.controllers = std::move(chosen_controllers);

  frontend_config.netplay_address = options.address;
  frontend_config.netplay_port = options.port;
  frontend_config.netplay_nickname = options.nickname;
  frontend_config.netplay_buffer = options.buffer;
  frontend_config.controllers = options.controllers;
  frontend_config.controller = options.controllers.front();
  std::string save_err;
  SaveConfig(runtime_config.user_directory, frontend_config, &save_err);

  return RunSmg2NetplayLobby(std::move(runtime_config),
                             std::move(frontend_config), std::move(options),
                             selected_preset, std::move(smg2_settings),
                             effective_volume);
}

int RunNetplayLobby(RuntimeConfig runtime_config, ConfigResult frontend_config,
                    NetplayOptions options) {
  const auto smg2_settings =
      smg2::features::LoadSmg2Settings(runtime_config.user_directory);
  const int effective_volume = smg2_settings.audio_volume;
  return RunSmg2NetplayLobby(std::move(runtime_config),
                             std::move(frontend_config), std::move(options),
                             smg2::controls::Preset::Auto, smg2_settings,
                             effective_volume);
}

}  // namespace moderngekko::frontend
