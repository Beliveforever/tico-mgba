#include "../gbastation/core_identity.hpp"
/// @file TicoMain.cpp
/// @brief Entry point for tico-integrated mgba NRO
/// Sets up SDL/Vulkan/ImGui and runs the main loop

#include "TicoCore.h"
#include "../gbastation/session_host.hpp"
#include "../gbastation/menu_host.hpp"
#ifdef WOPLAY_HOST
#include "../gbastation/session_data.hpp"
#include "../gbastation/link_play.hpp"
#if defined(WOPLAY_GBA_LINK) || defined(WOPLAY_SHARED_NETPLAY)
#include "../gbastation/local_play.hpp"
#define WOPLAY_LOCAL_PADS
#endif
#include "../gbastation/netplay.hpp"
#ifdef WOPLAY_SHARED_NETPLAY
#include "woplay/menus/core_menu.hpp"
#endif
#include "../gbastation/rewind_hud.hpp"
#include "woplay/input/actions.hpp"
#include "woplay/ui_components/binding_capture.hpp"
#endif
#include <clocale>
#include "TicoSession.h"
#include "TicoSafeFile.h"
#include "UsbStorage.h"
#include "TicoConfig.h"
#include "TicoAudio.h"
#include "TicoShaderChain.h"
#include "TicoVulkan.h"
#include "overlay/imgui_overlay.h"
#include "overlay/overlay_ui.h"
#include "overlay/tico_config.h"
#include "overlay/translation_manager.h"

#include <SDL.h>
#include <dirent.h>
#include <json.hpp>
#include <strings.h>
#include <algorithm>
#include <fstream>
#include <map>
#include <cctype>
#include <cmath>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <sys/stat.h>
#include <cstring>
#include "TicoUtils.h"
#include "deps/stb/stb_image.h"
#include "deps/stb/stb_image_write.h"
#include <array>
#include <chrono>
#include <filesystem>
#include <ctime>
#include <vector>
#include "TicoLogger.h"

#ifdef __SWITCH__
#include <switch.h>
#endif

#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include <SDL_vulkan.h>

//==============================================================================
// NX System Configuration (extern "C")
//==============================================================================

#ifdef __SWITCH__
extern "C" {
u32 __NvOptimusEnablement = 1;
u32 __NvDeveloperOption = 1;
u32 __nx_applet_type = AppletType_Application;
u32 __nx_applet_exit_mode = 0; // 0 = standard exit (return to Homebrew ABI loader if NRO). 1 = forceful applet exit
size_t __nx_heap_size = 0;
}
#endif

//==============================================================================
// Globals
//==============================================================================

#ifdef WOPLAY_EMBEDDED_IOS
#include <TargetConditionals.h>
#if TARGET_OS_SIMULATOR
namespace woplay_menu { void checkIosMenu(); }
#endif
#endif
static SDL_Window *g_window = nullptr;
#if defined(__ANDROID__) || defined(WOPLAY_EMBEDDED_IOS)
#include "woplay/resources/assets.hpp"
static ImTextureID touchButtonTexture = ImTextureID_Invalid;
static void HandleTouchInput(const SDL_Event& event);
#ifdef WOPLAY_EMBEDDED_IOS
static bool backgrounded = false;
#endif
static void DrawTouchControls(ImDrawList& draw, ImVec2 displaySize);
#endif
static std::unique_ptr<TicoShaderChain> g_chain;
static std::string g_activePreset = "\x01"; // forces the first load

namespace OverlayUI = SwitchFrontend::OverlayUI;
namespace ImGuiOverlay = SwitchFrontend::ImGuiOverlay;
namespace OverlayConfig = SwitchFrontend::TicoConfig;

static std::unique_ptr<TicoCore> g_core;

// Started without a game: the library lists the ROM folders, and leaving a
// game returns to it instead of chainloading tico.
static bool g_standalone = false;
static std::string g_pendingLaunch;
static void ShowLibrary();
static void OpenMenu();
static void CloseMenu();
static bool g_waitGameInput = false;
static bool g_woplayAutoSaved = false;
using FrameClock = std::chrono::steady_clock;
static FrameClock::time_point g_loadUndoUntil{}, g_loadUndoTap{};
static bool g_loadUndoHeld = false, g_loadUndoReleased = false;
static void StartGame(const std::string &slug, const std::string &romArg, const std::string &titleArg);
// the title the running game was started with, for Restart
static std::string g_titleArg;

// Quick menu
static bool g_menuOpen = false;
static void RunWoPlayState(const woplay_host::StateRequest& request);
static bool g_overlayReady = false;
static bool g_toggleHeld = false;
static uint32_t g_navHeldPrev = 0;
static int g_navRepeatFrames = 0;
static constexpr int kNavInitialDelayFrames = 14;
static constexpr int kNavRepeatFrames = 6;

// Fast forward (Display > Fast Forward): the hotkey, held or toggled, runs the
// core at fast_forward_speed relative to its emulated frame rate;
// "unlimited" drops vsync instead.
static bool g_ffHotkeyHeld = false;
static bool g_ffLatched = false;
static void StopFastForward();

// HUD frame counter
static int g_hudFrames = 0;
static float g_hudSeconds = 0.0f;
static float g_hudFps = 0.0f;

static bool g_running = true;
static TicoAudio g_audio;
static SDL_AudioDeviceID g_audioDevice = 0;
static std::vector<SDL_GameController*> g_controllers;
static bool g_controllersDirty = true;



#ifdef __SWITCH__
static u8 g_lastOperationMode = 255;

static void PinCurrentThreadToCore(int core, const char *label)
{
    if (core < 0 || core > 2)
        return;

    Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, core, 1u << core);
    if (R_FAILED(rc))
    {
        LOG_WARN("HOME", "Failed to pin %s thread to core %d (rc=0x%x)", label, core, rc);
    }
    else
    {
        LOG_INFO("HOME", "Pinned %s thread to core %d", label, core);
    }
}

static bool UpdateScreenMode()
{
    u8 operationMode = appletGetOperationMode();
    if (operationMode == g_lastOperationMode)
        return false;

    // Size the window to the mode and crop from the top-left, as tico-dolphin
    // does, so the swapchain always matches what is on screen.
    const bool handheld = operationMode == AppletOperationMode_Handheld;
    const u32 w = handheld ? 1280 : 1920, h = handheld ? 720 : 1080;
    nwindowSetDimensions(nwindowGetDefault(), w, h);
    nwindowSetCrop(nwindowGetDefault(), 0, 0, w, h);
    TicoVulkan::Resize(w, h);
    LOG_INFO("DISPLAY", "Mode → %s (%ux%u)", handheld ? "Handheld" : "Docked", w, h);
    if (ImGui::GetCurrentContext()) {
        ImGui::GetIO().FontGlobalScale = handheld ? 1.0f : 1.5f;
    }
    g_lastOperationMode = operationMode;
    return true;
}
#endif

//==============================================================================
// SDL/Vulkan Initialization
//==============================================================================

static void CloseControllers()
{
    for (SDL_GameController *&controller : g_controllers)
    {
        if (controller)
        {
            SDL_GameControllerClose(controller);
            controller = nullptr;
        }
    }
}

static void RefreshControllers()
{
#ifndef WOPLAY_GBA_LINK
    // Keep an attached pad in its seat when a different pad is unplugged.
    for (auto& controller : g_controllers) {
        if (controller && !SDL_GameControllerGetAttached(controller)) {
            SDL_GameControllerClose(controller);
            controller = nullptr;
        }
    }
#else
    CloseControllers();
    g_controllers.clear();
#endif
    int joystickCount = SDL_NumJoysticks();

    for (int i = 0; i < joystickCount; ++i)
    {
        if (!SDL_IsGameController(i))
            continue;

#ifndef WOPLAY_GBA_LINK
        const auto id = SDL_JoystickGetDeviceInstanceID(i);
        const bool assigned = std::any_of(g_controllers.begin(),g_controllers.end(),[id](SDL_GameController* pad) {
            return pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == id;
        });
        if (assigned) continue;
        const auto vacant = std::find(g_controllers.begin(), g_controllers.end(), nullptr);
        if (vacant == g_controllers.end() && g_controllers.size() >= TicoInputPorts) continue;
#endif
        SDL_GameController *controller = SDL_GameControllerOpen(i);
        if (!controller)
        {
            LOG_WARN("INPUT", "Failed to open controller %d: %s", i, SDL_GetError());
            continue;
        }

#ifndef WOPLAY_GBA_LINK
        if (vacant != g_controllers.end()) *vacant = controller;
        else
#endif
        g_controllers.push_back(controller);
    }

    g_controllersDirty = false;
}

static void GetDisplayResolution(int &w, int &h)
{
#ifdef __SWITCH__
    u8 opMode = appletGetOperationMode();
    if (opMode == AppletOperationMode_Handheld)
    {
        w = 1280;
        h = 720;
    }
    else
    {
        w = 1920;
        h = 1080;
    }
#else
    uint32_t sw = 0, sh = 0;
    TicoVulkan::GetSwapExtent(sw, sh);
    if (sw && sh)
    {
        w = (int)sw;
        h = (int)sh;
    }
    else if (g_window)
        SDL_GetWindowSize(g_window, &w, &h);
    else
    {
        w = 1280;
        h = 720;
    }
#endif
}

bool InitWindow()
{
    LOG_INFO("HOME", "Starting initialization...");

#ifdef _WIN32
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
#endif
#ifndef __SWITCH__
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER |
                 SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK) != 0)
    {
        LOG_ERROR("HOME", "SDL_Init failed: %s", SDL_GetError());
        return false;
    }
    LOG_INFO("HOME", "SDL initialized");

#ifdef __SWITCH__
    g_window = nullptr;
    LOG_INFO("HOME", "Switch: skipping SDL window (using native window)");

    UpdateScreenMode();
    int w, h;
    GetDisplayResolution(w, h);
    LOG_INFO("HOME", "Switch Resolution: %dx%d (logical)", w, h);

#else
#if defined(__APPLE__) && defined(WOPLAY_HOST)
    const auto* library = std::getenv("GBS_VULKAN_LIBRARY");
    if (SDL_Vulkan_LoadLibrary(library ? library : WOPLAY_MOLTENVK) != 0) {
        std::fprintf(stderr, "MoltenVK: %s\n", SDL_GetError());
        return false;
    }
#endif
    int x = SDL_WINDOWPOS_CENTERED, y = SDL_WINDOWPOS_CENTERED;
    int width = TicoConfig::WINDOW_WIDTH, height = TicoConfig::WINDOW_HEIGHT;
    Uint32 flags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_SHOWN;
#if defined(__ANDROID__) || defined(WOPLAY_EMBEDDED_IOS)
    flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
#endif
#ifdef WOPLAY_HOST
    if (const auto placement = woplay_host::windowPlacement()) {
        x = placement->x;
        y = placement->y;
        width = placement->width;
        height = placement->height;
        if (placement->mode == woplay_host::emulation::LaunchWindowMode::Fullscreen)
            flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
        else if (placement->mode == woplay_host::emulation::LaunchWindowMode::Maximized)
            flags |= SDL_WINDOW_MAXIMIZED;
    }
#endif
#ifdef WOPLAY_EMBEDDED_IOS
    SDL_DisplayMode display{};
    if (SDL_GetCurrentDisplayMode(0, &display) == 0) {
        width = display.w;
        height = display.h;
    }
#endif
    g_window = SDL_CreateWindow(woplay_host::active() ? "WoPlay - " WOPLAY_CORE_NAME : WOPLAY_CORE_NAME,
                                x, y, width, height, flags);

    if (!g_window)
    {
        LOG_ERROR("HOME", "SDL_CreateWindow failed: %s", SDL_GetError());
        return false;
    }
#endif

    if (TicoConfig::USE_SDLQUEUEAUDIO)
    {
        SDL_AudioSpec want, have;
        SDL_zero(want);
        want.freq = TicoAudio::SAMPLE_RATE;
        want.format = AUDIO_S16SYS;
        want.channels = TicoAudio::CHANNELS;
        want.samples = 2048;
        want.callback = NULL;

        g_audioDevice = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
        if (g_audioDevice == 0)
        {
            LOG_ERROR("AUDIO", "SDL_OpenAudioDevice failed: %s", SDL_GetError());
        }
        else
        {
            LOG_INFO("AUDIO", "SDL_QueueAudio initialized. DeviceID: %d, Freq: %d", g_audioDevice, have.freq);
        }
    }
    else
    {
        // At the rate TicoAudio resamples the core to, or the sound plays slower
        // and lower, and the overfull buffer drops batches (crackling)
        if (Mix_OpenAudio(TicoAudio::SAMPLE_RATE, AUDIO_S16SYS, TicoAudio::CHANNELS, 1024) < 0)
        {
            LOG_ERROR("AUDIO", "Mix_OpenAudio failed: %s", Mix_GetError());
        }
        else
        {
            LOG_INFO("AUDIO", "SDL_mixer initialized");
        }
    }

    return true;
}

static void AudioSampleCallback(int16_t left, int16_t right)
{
    g_audio.PushSample(left, right);
}

static size_t AudioSampleBatchCallback(const int16_t *data, size_t frames)
{
    return g_audio.PushSamples(data, frames);
}

// The core's last frame, kept for the picture saved with a save state.
static TicoCore::RewindImage g_lastFrame;
#ifdef WOPLAY_HOST
static RewindHud g_rewindHud;
#endif

static void VideoCallback(const void *data, unsigned width, unsigned height, size_t pitch,
                          retro_pixel_format format)
{
    if (g_chain)
        g_chain->SetSourceFrame(data, width, height, pitch, format);
    if (data) // null repeats the previous frame
    {
        g_lastFrame.data.assign((const uint8_t *)data, (const uint8_t *)data + pitch * height);
        g_lastFrame.width = width;
        g_lastFrame.height = height;
        g_lastFrame.pitch = pitch;
        g_lastFrame.format = format;
    }
}

// Saves the last frame beside a save state, shrunk to fit 256x192 (box
// filtered), just big enough for the Save/Load State panel.
static bool SaveStatePicture(const std::string &path,bool thumbnail=true)
{
    if (g_lastFrame.data.empty() || !g_lastFrame.width || !g_lastFrame.height)
        return false;
    const unsigned srcW = g_lastFrame.width, srcH = g_lastFrame.height;
    const float fit = thumbnail ? std::min({1.0f, 256.0f / srcW, 192.0f / srcH}) : 1.0f;
    const unsigned dstW = std::max(1u, (unsigned)(srcW * fit));
    const unsigned dstH = std::max(1u, (unsigned)(srcH * fit));
    std::vector<uint8_t> out(dstW * dstH * 4);
    for (unsigned y = 0; y < dstH; y++)
    {
        const unsigned y0 = y * srcH / dstH, y1 = std::max(y0 + 1, (y + 1) * srcH / dstH);
        for (unsigned x = 0; x < dstW; x++)
        {
            const unsigned x0 = x * srcW / dstW, x1 = std::max(x0 + 1, (x + 1) * srcW / dstW);
            unsigned sum[3] = {0, 0, 0}, n = 0;
            for (unsigned sy = y0; sy < y1; sy++)
                for (unsigned sx = x0; sx < x1; sx++)
                {
                    uint8_t px[4];
                    g_lastFrame.pixel(sx, sy, px);
                    sum[0] += px[0];
                    sum[1] += px[1];
                    sum[2] += px[2];
                    n++;
                }
            uint8_t *dst = &out[(y * dstW + x) * 4];
            dst[0] = sum[0] / n;
            dst[1] = sum[1] / n;
            dst[2] = sum[2] / n;
            dst[3] = 255;
        }
    }
    struct Output {
        const std::string& path;
        bool written = false;
    } output{path};
    const auto write = [](void* context, void* bytes, int size) {
        auto& file = *static_cast<Output*>(context);
        file.written = size > 0 && TicoSafeFile::Write(file.path,bytes,static_cast<std::size_t>(size),0);
    };
    return stbi_write_png_to_func(write,&output,dstW,dstH,4,out.data(),dstW*4) && output.written;
}

static void AudioFlushCallback()
{
    g_audio.Flush();
    LOG_INFO("AUDIO", "Audio flushed");
}

bool InitImGui()
{
    LOG_INFO("HOME", "InitImGui starting...");

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().ConfigErrorRecoveryEnableTooltip = false;
    ImGui::GetIO().ConfigDebugHighlightIdConflicts = false;
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
    if (woplay_host::active()) io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    LOG_INFO("HOME", "ImGui context created");

    // Switch has no SDL window and the overlay reads the pads itself, so the
    // SDL platform backend is desktop-only.
#ifndef __SWITCH__
    ImGui_ImplSDL2_InitForVulkan(g_window);
#ifdef WOPLAY_HOST
    if (woplay_host::active()) ImGui_ImplSDL2_SetGamepadMode(ImGui_ImplSDL2_GamepadMode_Manual, nullptr, 0);
#endif
#endif
    int w, h;
    GetDisplayResolution(w, h);
    if (!TicoVulkan::Init(g_window, (uint32_t)w, (uint32_t)h))
    {
        LOG_ERROR("HOME", "Vulkan initialization failed");
        return false;
    }
    LOG_INFO("HOME", "ImGui backends initialized");
    if (woplay_host::active()) return woplay_menu::loadFonts();

#ifdef __SWITCH__
    ImFontConfig fontCfg;
    fontCfg.SizePixels = TicoConfig::FONT_SIZE;
    if (io.Fonts->AddFontFromFileTTF(TicoConfig::FONT_PATH, TicoConfig::FONT_SIZE))
    {
        LOG_INFO("HOME", "Loaded ImGui font from %s", TicoConfig::FONT_PATH);
    }
    else if (!io.Fonts->AddFontDefault(&fontCfg))
    {
        LOG_ERROR("HOME", "Failed to load font from romfs and built-in ImGui fallback");
        return false;
    }
    else
    {
        LOG_WARN("HOME", "Failed to load %s, using built-in ImGui font", TicoConfig::FONT_PATH);
    }
    // Load secondary font for RA alert descriptions
    io.Fonts->AddFontFromFileTTF("romfs:/fonts/description.ttf", TicoConfig::FONT_SIZE * 0.75f);
#ifdef WOPLAY_HOST
    if (FILE* icons = std::fopen("romfs:/fonts/MaterialIcons-Regular.ttf", "rb")) {
        std::fclose(icons);
        OverlayUI::SetSidebarFont(io.Fonts->AddFontFromFileTTF("romfs:/fonts/MaterialIcons-Regular.ttf", 20.f));
    }
#endif
#else
    if (!io.Fonts->AddFontFromFileTTF("tico/fonts/font.ttf", TicoConfig::FONT_SIZE))
    {
        LOG_ERROR("HOME", "Failed to load ImGui font from tico/fonts/font.ttf");
        return false;
    }
    // Load secondary font for RA alert descriptions
    io.Fonts->AddFontFromFileTTF("tico/fonts/description.ttf", TicoConfig::FONT_SIZE * 0.75f);
#endif

    LOG_INFO("HOME", "ImGui initialized");
    return true;
}

void CleanupWindow()
{
    CloseControllers();

    g_chain.reset();
#if defined(__ANDROID__) || defined(WOPLAY_EMBEDDED_IOS)
    if (touchButtonTexture != ImTextureID_Invalid) {
        TicoVulkan::DestroyTexture(touchButtonTexture);
        touchButtonTexture = ImTextureID_Invalid;
    }
#endif
    TicoSlang::Shutdown();
    TicoVulkan::Shutdown();
#ifndef __SWITCH__
    ImGui_ImplSDL2_Shutdown();
#endif
    ImGui::DestroyContext();

    if (g_window)
    {
        SDL_DestroyWindow(g_window);
    }

    SDL_Quit();
}

//==============================================================================
// Main Loop
//==============================================================================

void ProcessEvents()
{
    SDL_Event event;
    while (SDL_PollEvent(&event))
    {
#if defined(__ANDROID__) || defined(WOPLAY_EMBEDDED_IOS)
        HandleTouchInput(event);
#ifdef WOPLAY_EMBEDDED_IOS
        if (event.type == SDL_APP_WILLENTERBACKGROUND) {
            backgrounded = true;
            if (g_core && g_core->IsGameLoaded()) {
                g_core->SavePersistent();
                woplay_host::pause();
            }
        }
        if (event.type == SDL_APP_DIDENTERFOREGROUND) backgrounded = false;
#endif
#endif
#ifndef __SWITCH__
        bool framingInput = false;
        if (woplay_host::active()) {
            if (event.type == SDL_MOUSEMOTION)
                framingInput = woplay_menu::gamePointer({float(event.motion.x),float(event.motion.y)},
                                                        (event.motion.state & SDL_BUTTON_LMASK) != 0);
            else if ((event.type == SDL_MOUSEBUTTONDOWN || event.type == SDL_MOUSEBUTTONUP) &&
                     event.button.button == SDL_BUTTON_LEFT)
                framingInput = woplay_menu::gamePointer({float(event.button.x),float(event.button.y)},
                                                        event.type == SDL_MOUSEBUTTONDOWN);
            else if (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
                woplay_menu::gamePointer({},false);
        }
        if (!framingInput) ImGui_ImplSDL2_ProcessEvent(&event);
        // Menu shortcuts use physical X/Y on keyboard layouts that do not report Latin symbols.
        if (woplay_host::active() && (event.type == SDL_KEYDOWN || event.type == SDL_KEYUP)) {
            if(event.key.keysym.scancode==SDL_SCANCODE_X)
                ImGui::GetIO().AddKeyEvent(ImGuiKey_X,event.type==SDL_KEYDOWN);
            if(event.key.keysym.scancode==SDL_SCANCODE_Y)
                ImGui::GetIO().AddKeyEvent(ImGuiKey_Y,event.type==SDL_KEYDOWN);
            if(event.key.keysym.scancode==SDL_SCANCODE_ESCAPE)
                ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape,event.type==SDL_KEYDOWN);
        }
#endif

        if (event.type == SDL_QUIT
#ifndef __SWITCH__
            || (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_CLOSE &&
                g_window && event.window.windowID == SDL_GetWindowID(g_window))
#endif
        )
        {
            LOG_INFO("HOME", "Received SDL_QUIT event");
            g_running = false;
        }

        if (event.type == SDL_CONTROLLERDEVICEADDED ||
            event.type == SDL_CONTROLLERDEVICEREMOVED ||
            event.type == SDL_JOYDEVICEADDED ||
            event.type == SDL_JOYDEVICEREMOVED)
        {
            g_controllersDirty = true;
        }

#ifdef __SWITCH__
        if (event.type == SDL_KEYDOWN && event.key.keysym.scancode == SDL_SCANCODE_ESCAPE)
        {
            LOG_INFO("HOME", "Received Escape key event, requesting exit");
            g_running = false;
        }
#endif
    }
}

//==============================================================================
// Quick menu
//==============================================================================

static void ChainloadTico()
{
#ifdef __SWITCH__
    const char *primaryNro = "sdmc:/switch/tico.nro";
    const char *fallbackNro = "sdmc:/switch/tico/tico.nro";
    const char *targetNro = nullptr;

    struct stat buffer;
    if (stat(primaryNro, &buffer) == 0)
        targetNro = primaryNro;
    else if (stat(fallbackNro, &buffer) == 0)
        targetNro = fallbackNro;

    if (woplay_host::active()) return;
    if (targetNro != nullptr)
    {
        // Build args as space-separated string (per libnx envSetNextLoad docs)
        char args[512];
        snprintf(args, sizeof(args), "%s --resume", targetNro);
        envSetNextLoad(targetNro, args);
        LOG_INFO("HOME", "Chainloading back to %s with args: %s", targetNro, args);
    }
    else
    {
        LOG_WARN("HOME", "Chainload target not found! Exiting normally.");
    }
    remove("imgui.ini");
#endif
}

static std::string StatePath(int slot, bool loading = false)
{
    (void)loading;
    std::string romName = g_core ? g_core->GetGamePath() : std::string();
    size_t lastSlash = romName.find_last_of("/\\");
    if (lastSlash != std::string::npos)
        romName = romName.substr(lastSlash + 1);
    size_t lastDot = romName.find_last_of('.');
    if (lastDot != std::string::npos)
        romName = romName.substr(0, lastDot);
    const std::string dir = TicoConfig::StatesPath();
    TicoConfig::MakeDirs(dir);
    return dir + romName + ".state" + std::to_string(slot);
}

static int WriteWoPlayState(woplay_host::StateGroup group, int slot = 0)
{
    const int saved = woplay_host::saveState(group, slot, [](const std::string& path) {
        const auto preview = (std::filesystem::u8path(path).parent_path() / "preview.png").u8string();
        // Capture the paused frame before the core serializes. Both files are
        // staged in a new snapshot and become visible in one index commit.
        return SaveStatePicture(preview) && g_core->SaveState(path);
    });
    woplay_menu::invalidateStatePreview(group,saved);
    LOG_INFO("HOME", "State and preview committed: group=%d slot=%d frame=%ux%u",
             static_cast<int>(group),saved,g_lastFrame.width,g_lastFrame.height);
    return saved;
}

static std::string ResumeStatePath()
{
    if (!woplay_host::active()) return StatePath(OverlayUI::kAutoStateSlot - 1,true);
    try {
        return woplay_host::stateFile(woplay_host::StateGroup::Resume);
    } catch (const std::exception&) {
        return {};
    }
}

// The state the game is left in, saved to the auto slot (listed first in Load
// State) whenever the core closes: Exit, Restart, the library, HOME.
static bool AutoSaveState()
{
    if (!g_core || !g_core->IsGameLoaded() || g_core->IsHardcoreActive())
        return true;
    if (woplay_host::active()) {
        if(woplay_host::option("auto_save_on_exit","enabled")=="disabled")return true;
        try {
            return WriteWoPlayState(woplay_host::StateGroup::Resume) > 0;
        } catch (const std::exception& error) {
            LOG_ERROR("HOME", "Save resume state: %s", error.what());
            return false;
        }
    }
    const std::string path = StatePath(OverlayUI::kAutoStateSlot - 1);
    if (!g_core->SaveState(path)) return false;
    SaveStatePicture(path + ".png");
    return true;
}

// Check the startup policy after the first game frame.
static bool g_offerResume = false;
static constexpr const char* menuDefaultBinding = "ZR+ZL";
static constexpr const char* menuKeyboardBinding = "Key:F1";
static void OpenMenu();

static std::string CoreText(const std::string& key) {
    return woplay_host::active() ? woplay_menu::translate(key) : SwitchFrontend::OverlayTranslation::tr(key);
}

static void CoreToast(const std::string& text) {
    if (woplay_host::active()) woplay_menu::notify(text);
    else OverlayUI::ShowToast(text);
}

static bool LoadWoPlayState(const std::string& path)
{
    const bool undo=woplay_host::option("undo_load_state","enabled")!="disabled";
    if(!g_core->LoadState(path,undo))return false;
    g_loadUndoUntil=g_core->CanUndoLoadState()?FrameClock::now()+std::chrono::seconds(3):FrameClock::time_point{};
    g_loadUndoTap={};
    g_loadUndoHeld=g_loadUndoReleased=false;
    return true;
}

static void OfferResume()
{
    g_offerResume = false;
    // tico's General > Quick Menu Tip: shown once the game runs smoothly
    if (woplay_host::active()) {
        auto binding = woplay_host::option("menu_hotkey",menuDefaultBinding);
#if defined(WOPLAY_HOST) && !defined(__SWITCH__)
        if (gbastation::input_binding::includesChord(binding,menuDefaultBinding) &&
            !gbastation::input_binding::includesChord(binding,menuKeyboardBinding))
            binding += std::string("|")+menuKeyboardBinding;
#endif
        woplay_menu::showMenuTip(std::move(binding));
    } else OverlayUI::ShowQuickMenuTip();
    const std::string mode = OverlayConfig::ResumeOnLaunch();
    if (mode == "never")
        return;
    const auto path = ResumeStatePath();
    if (!g_core || g_core->IsHardcoreActive() || path.empty() || !TicoSafeFile::Exists(path))
        return;
    if (mode == "always")
    {
        if (woplay_host::active() ? LoadWoPlayState(path) : g_core->LoadState(path))
            CoreToast(CoreText("emulator_auto_loaded"));
        return;
    }
    OpenMenu();
    if (g_menuOpen) {
        if (woplay_host::active()) woplay_menu::offerResume();
        else OverlayUI::ShowResumePrompt();
    }
}

//==============================================================================
// Shaders
//==============================================================================

#ifdef __SWITCH__
static const char *kBuiltinShaderDir = "romfs:/shaders/";
static const char *kUserShaderDir = "sdmc:/tico/shaders/";
#else
static const char *kBuiltinShaderDir = "tico/shaders/";
static const char *kUserShaderDir = "shaders/";
#endif

// The built-ins, with the names the menu shows for them.
static const std::pair<const char *, const char *> kBuiltinShaders[] = {
    {"lcd.slangp", "LCD"},
    {"lcd-grid-v2.slangp", "LCD Grid"},
    {"dot.slangp", "Dot Matrix"},
    {"xbrz.slangp", "xBRZ"},
    {"eagle.slangp", "Eagle"},
    {"crt-easymode.slangp", "CRT Easy Mode"},
};

static bool EndsWith(const std::string &s, const char *suffix)
{
    const size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

static std::string ShaderPreset()
{
    if (woplay_host::active()) {
        const auto text = woplay_host::optionJson("shader_preset");
        const auto value = nlohmann::json::parse(text, nullptr, false);
        return value.is_string() ? value.get<std::string>() : std::string{};
    }
    return OverlayConfig::GetConfigValue("shader_preset", "");
}

static void SetShaderPreset(const std::string &path)
{
    if (woplay_host::active()) {
        woplay_host::setOptionJson("shader_preset", nlohmann::json(path).dump());
        return;
    }
    OverlayConfig::SetConfigValue("shader_preset", path);
    OverlayConfig::SaveConfig();
}

// Settings from before slang presets picked one of the old GL shaders.
static void MigrateShaderSetting()
{
    if (OverlayConfig::GetConfigValue("shader_preset", "\x01") != "\x01")
        return; // already chosen, "" included
    static const std::pair<const char *, const char *> kOld[] = {
        {"LCD", "lcd.slangp"}, {"xBRZ", "xbrz.slangp"}, {"Eagle", "eagle.slangp"},
        {"Dot", "dot.slangp"}, {"LcdGridV2", "lcd-grid-v2.slangp"},
    };
    const std::string old = OverlayConfig::GetConfigValue("shader_type", "None");
    for (const auto &entry : kOld)
        if (old == entry.first)
            SetShaderPreset(kBuiltinShaderDir + std::string(entry.second));
}

static std::string ShaderPresetLabel()
{
    const std::string preset = ShaderPreset();
    if (preset.empty())
        return std::string();
    for (const auto &builtin : kBuiltinShaders)
        if (preset == kBuiltinShaderDir + std::string(builtin.first))
            return builtin.second;
    std::string name = preset;
    const size_t slash = name.find_last_of('/');
    if (slash != std::string::npos)
        name = name.substr(slash + 1);
    return EndsWith(name, ".slangp") ? name.substr(0, name.size() - 7) : name;
}

// The browser: the user folder lists the built-ins first, every other folder
// its parent; then subfolders and presets, by name.
static std::vector<OverlayUI::ShaderBrowseEntry> BrowseShaders(std::string dir)
{
    using Entry = OverlayUI::ShaderBrowseEntry;
    if (dir.empty() || dir.back() != '/')
        dir += '/';
    std::vector<Entry> entries;
    if (dir == kUserShaderDir)
    {
        entries.push_back({"> " + SwitchFrontend::OverlayTranslation::tr("emulator_builtin_shaders"),
                           kBuiltinShaderDir, true});
        entries.push_back({SwitchFrontend::OverlayTranslation::tr("emulator_none"), "", false});
    }
    else
    {
        std::string parent = kUserShaderDir;
        if (dir != kBuiltinShaderDir)
        {
            const std::string d = dir.substr(0, dir.size() - 1);
            const size_t slash = d.find_last_of('/');
            if (slash != std::string::npos)
                parent = d.substr(0, slash + 1);
        }
        entries.push_back({"..", parent, true});
    }
    if (dir == kBuiltinShaderDir)
    {
        for (const auto &builtin : kBuiltinShaders)
            entries.push_back({builtin.second, dir + builtin.first, false});
        return entries;
    }

    std::vector<Entry> dirs, files;
    std::error_code traversal;
    for (std::filesystem::directory_iterator it(std::filesystem::u8path(dir), traversal), end;
         !traversal && it != end; it.increment(traversal))
    {
        const auto name = it->path().filename().u8string();
        if (name.empty() || name[0] == '.') continue;
        const auto path = it->path().generic_u8string();
        std::error_code status;
        if (it->is_directory(status))
            dirs.push_back({name + "/", path + "/", true});
        else if (EndsWith(name, ".slangp"))
            files.push_back({name.substr(0, name.size() - 7), path, false});
    }
    auto byName = [](const Entry &a, const Entry &b) {
        return strcasecmp(a.label.c_str(), b.label.c_str()) < 0;
    };
    std::sort(dirs.begin(), dirs.end(), byName);
    std::sort(files.begin(), files.end(), byName);
    entries.insert(entries.end(), dirs.begin(), dirs.end());
    entries.insert(entries.end(), files.begin(), files.end());
    return entries;
}

// Parameter overrides per preset, in mgba.jsonc's shader_parameters.
static nlohmann::json ShaderParameterOverrides()
{
    const std::string text = OverlayConfig::GetConfigJson("shader_parameters");
    nlohmann::json j = text.empty() ? nlohmann::json::object()
                                    : nlohmann::json::parse(text, nullptr, false);
    return j.is_object() ? j : nlohmann::json::object();
}

static void SaveShaderParameterOverrides(const nlohmann::json &j)
{
    OverlayConfig::SetConfigJson("shader_parameters", j.dump());
    OverlayConfig::SaveConfig();
}

// A preset just loaded: start from its defaults, then the saved overrides.
static void OnShaderLoaded()
{
    if (!g_chain)
        return;
    g_chain->ResetParameters();
    const nlohmann::json overrides = ShaderParameterOverrides();
    const auto it = overrides.find(woplay_host::active() ? woplay_host::shaderPreferenceKey() : ShaderPreset());
    if (it == overrides.end() || !it->is_object())
        return;
    for (const auto &param : it->items())
        if (param.value().is_number())
            g_chain->SetParameter(param.key(), param.value().get<float>());
}

static void SetShaderParameter(const std::string &id, float value)
{
    if (!g_chain)
        return;
    g_chain->SetParameter(id, value);
    nlohmann::json overrides = ShaderParameterOverrides();
    const auto key = woplay_host::active() ? woplay_host::shaderPreferenceKey() : ShaderPreset();
    nlohmann::json &preset = overrides[key];
    if (!preset.is_object())
        preset = nlohmann::json::object();
    for (const TicoSlang::Parameter &p : g_chain->Parameters())
    {
        if (p.id != id)
            continue;
        const float step = p.step > 0.0f ? p.step : 0.01f;
        if (std::fabs(value - p.initial) < step * 0.5f)
            preset.erase(id);
        else
            preset[id] = value;
    }
    if (preset.empty())
        overrides.erase(key);
    SaveShaderParameterOverrides(overrides);
}

static void ResetShaderParameters()
{
    if (g_chain)
        g_chain->ResetParameters();
    nlohmann::json overrides = ShaderParameterOverrides();
    overrides.erase(woplay_host::active() ? woplay_host::shaderPreferenceKey() : ShaderPreset());
    SaveShaderParameterOverrides(overrides);
}

static void RegisterShaderMenu()
{
    OverlayUI::ShaderCallbacks callbacks;
    callbacks.preset_label = [] { return ShaderPresetLabel(); };
    callbacks.browse_start = [] {
        const std::string preset = ShaderPreset();
        const size_t slash = preset.find_last_of('/');
        return slash == std::string::npos ? std::string(kUserShaderDir) : preset.substr(0, slash + 1);
    };
    callbacks.browse = [](const std::string &dir) { return BrowseShaders(dir); };
    callbacks.select = [](const std::string &path) { SetShaderPreset(path); };
    callbacks.parameters = [] {
        std::vector<OverlayUI::ShaderParameter> out;
        if (g_chain)
            for (const TicoSlang::Parameter &p : g_chain->Parameters())
                out.push_back({p.id, p.description, p.value, p.minimum, p.maximum, p.step});
        return out;
    };
    callbacks.set_parameter = [](const std::string &id, float value) { SetShaderParameter(id, value); };
    callbacks.reset_parameters = [] { ResetShaderParameters(); };
    if (woplay_host::active()) woplay_menu::shaders(std::move(callbacks));
    else OverlayUI::SetShaderCallbacks(std::move(callbacks));
}

// Loads the preset the settings name once it differs from the active one.
// Compiling can take a while on the Switch, so the frame before it shows a
// toast instead of the screen just freezing.
static void ApplyShaderPreset()
{
    const std::string wanted = woplay_host::shaderEnabled() ? ShaderPreset() : std::string{};
    if (!g_chain)
        return;
    static std::uint64_t appliedRevision = 0, appliedFileRevision = 0;
    static std::string failedPreset;
    static std::uint64_t failedRevision = 0;
    const auto revision = woplay_host::displayConfigRevision();
    if (wanted == g_activePreset && appliedFileRevision == woplay_host::shaderFileRevision()) {
        if (woplay_host::active() && revision != appliedRevision) {
            appliedRevision = revision;
            OnShaderLoaded();
        }
        return;
    }
    if (woplay_host::active() && wanted == failedPreset && revision == failedRevision) return;
    static std::string announced;
    if (announced != wanted && !wanted.empty())
    {
        announced = wanted;
        CoreToast(CoreText("emulator_loading_shader"));
        return;
    }
    announced.clear();
    std::string error;
    if (g_chain->LoadPreset(wanted, error))
    {
        g_activePreset = wanted;
        appliedFileRevision=woplay_host::shaderFileRevision();
        appliedRevision = revision;
        OnShaderLoaded();
        return;
    }
    LOG_ERROR("SHADER", "Cannot load %s: %s", wanted.c_str(), error.c_str());
    const std::string firstLine = error.substr(0, error.find('\n'));
    CoreToast(CoreText("emulator_shader_failed") + ": " + firstLine.substr(0, 80));
    if (woplay_host::active()) {
        failedPreset = wanted;
        failedRevision = revision;
        return;
    }
    // Keep showing (and saving) what actually runs.
    if (g_activePreset == "\x01")
        g_activePreset.clear();
    SetShaderPreset(g_activePreset);
}

// settings.json is the one settings definition: every core option it lists
// reaches the core, with its default when the config file does not set it.
static void ApplySettingsToCore()
{
    if (!g_core)
        return;
    if (woplay_host::active()) {
        for (const auto& [key, value] : woplay_host::nativeOptions(g_core->IsGameLoaded()))
            g_core->SetOption(key, value);
        return;
    }
    OverlayConfig::ApplyToCore([](const std::string &key, const std::string &value) {
        g_core->SetOption(key, value);
    });
}

static std::string TrFormat(const char *key, int value)
{
    SwitchFrontend::OverlayTranslation::TranslationManager::Instance().Init();
    const std::string format = CoreText(key);
    char text[256];
    snprintf(text, sizeof(text), format.c_str(), value);
    return text;
}

static void OpenMenu()
{
    if (!g_overlayReady || g_menuOpen)
        return;
    // Opening the menu pauses the game, which hardcore only allows so often.
    int waitSeconds = 0;
    if (g_core && !g_core->CanPause(waitSeconds))
    {
        CoreToast(TrFormat("emulator_hardcore_pause_wait", waitSeconds));
        return;
    }
    TicoCore::StopRumble(); // the game is paused
    if (woplay_host::active()) woplay_host::pause();
    g_menuOpen = true;
    g_navHeldPrev = 0;
    g_navRepeatFrames = 0;
    OverlayUI::SetHardcoreMode(g_core && g_core->IsHardcoreActive());
    StopFastForward();
    if (woplay_host::active()) woplay_menu::visible(true);
    else ImGuiOverlay::SetVisible(true);
}

static void CloseMenu()
{
    if (!g_menuOpen)
        return;
    g_menuOpen = false;
#ifdef WOPLAY_SNES9X
    if (g_core && g_core->UsingMouse()) SDL_GetRelativeMouseState(nullptr,nullptr);
#endif
    if (woplay_host::active()) {
        g_waitGameInput = true;
        woplay_menu::visible(false);
        woplay_menu::input(nullptr);
    } else ImGuiOverlay::SetVisible(false);
    if (g_core)
        g_core->ClearInputs();
}

// D-pad + left stick, edge plus hold-repeat; Switch A accepts, B goes back.
// The first finger on the touchscreen, for the menu (no controller needed).
static void FeedMenuTouch()
{
    OverlayUI::TouchInput touch{};
#ifdef __SWITCH__
    static bool initialized = false;
    if (!initialized)
    {
        hidInitializeTouchScreen();
        initialized = true;
    }
    HidTouchScreenState state{};
    if (hidGetTouchScreenStates(&state, 1) > 0 && state.count > 0)
        touch = {true, static_cast<float>(state.touches[0].x), static_cast<float>(state.touches[0].y)};
#endif
    if (woplay_host::active()) {
#ifdef __SWITCH__
        woplay_menu::touch(touch);
#endif
    } else ImGuiOverlay::FeedTouch(touch);
}

static void FeedMenu(SDL_GameController *pad)
{
    enum : uint32_t { Up = 1, Down = 2, Left = 4, Right = 8 };
    const Sint16 axisX = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
    const Sint16 axisY = SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
    uint32_t held = 0;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_UP) || axisY < -16000) held |= Up;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_DOWN) || axisY > 16000) held |= Down;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_LEFT) || axisX < -16000) held |= Left;
    if (SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_DPAD_RIGHT) || axisX > 16000) held |= Right;

    uint32_t fire = held & ~g_navHeldPrev; // new presses fire instantly
    if (held != 0 && held == g_navHeldPrev)
    {
        if (--g_navRepeatFrames <= 0)
        {
            fire |= held;
            g_navRepeatFrames = kNavRepeatFrames;
        }
    }
    else if (fire != 0)
    {
        g_navRepeatFrames = kNavInitialDelayFrames;
    }
    g_navHeldPrev = held;

    // SDL names buttons by position: B is the Switch A (east), A the Switch B.
    static bool acceptHeld = false;
    static bool cancelHeld = false;
    const bool accept = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_B);
    const bool cancel = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_A);
    ImGuiOverlay::FeedNav({
        .up = (fire & Up) != 0,
        .down = (fire & Down) != 0,
        .left = (fire & Left) != 0,
        .right = (fire & Right) != 0,
        .accept = accept && !acceptHeld,
        .cancel = cancel && !cancelHeld,
    });
    acceptHeld = accept;
    cancelHeld = cancel;
}

static void RunWoPlayState(const woplay_host::StateRequest& request)
{
    using woplay_host::StateGroup;
    using woplay_host::StateOperation;
    if (!g_core) return;
    try {
        switch (request.operation) {
        case StateOperation::Save: {
            const int slot = WriteWoPlayState(request.group,request.slot);
            CoreToast(TrFormat("已保存到槽位 %d",slot));
            break;
        }
        case StateOperation::Load: {
            if (g_core->IsHardcoreActive()) {
                CoreToast(CoreText("emulator_hardcore_no_load"));
                return;
            }
            const auto path = woplay_host::stateFile(request.group,request.slot);
            if (path.empty()) {
                CoreToast(CoreText(request.group == StateGroup::Cycle ? "没有循环存档" : "空槽位"));
                return;
            }
            if (!LoadWoPlayState(path)) {
                CoreToast(CoreText("读取存档失败"));
                return;
            }
            CoreToast(CoreText(request.group == StateGroup::Resume ? "emulator_auto_loaded" : "已读取存档"));
            CloseMenu();
            break;
        }
        case StateOperation::Delete:
            woplay_host::deleteState(request.group,request.slot);
            woplay_menu::invalidateStatePreview(request.group,request.slot);
            CoreToast(CoreText("存档已删除"));
            break;
        case StateOperation::Expand:
            woplay_host::expandStates(request.group);
            CoreToast(CoreText("已扩充档位"));
            break;
        }
    } catch (const std::exception& error) {
        LOG_ERROR("HOME", "Save state operation failed: %s",error.what());
        CoreToast(CoreText(request.operation == StateOperation::Load ?
                          "读取存档失败" : "保存失败，请重试"));
    }
}

// Carries out what the menu chose on the last drawn frame.
static void RunMenuAction()
{
    using OverlayUI::Action;
    if (const auto request = woplay_menu::takeStateAction()) RunWoPlayState(*request);
    const Action action = woplay_host::active() ? woplay_menu::takeAction() : ImGuiOverlay::ConsumeAction();
    if (!woplay_host::active() && OverlayUI::ConsumeSettingsChanged())
        ApplySettingsToCore();

    switch (action)
    {
    case Action::None:
        return;
    case Action::Resume:
        CloseMenu();
        return;
    case Action::Exit:
        LOG_INFO("HOME", "Exit requested");
        if (!woplay_host::active() && g_standalone)
        {
            // a game returns to the library; the library itself quits
            if (g_core)
                ShowLibrary();
            else
                g_running = false;
            return;
        }
        if (woplay_host::active() && g_core) {
            if (!g_core->SavePersistent() || !AutoSaveState()) {
                CoreToast(CoreText("保存失败，请重试"));
                return;
            }
            g_woplayAutoSaved = true;
        }
        CloseMenu();
        if (!woplay_host::active()) ChainloadTico();
        g_running = false;
        return;
    case Action::Reset:
        if (g_core)
            g_core->Reset();
        CloseMenu();
        return;
    case Action::Restart:
        // Load the game again from disk, as if it were started anew: the core
        // unloads first (saving the game), so two never run at once.
        if (g_core)
        {
            const std::string path = g_core->GetGamePath();
            const std::string slug = TicoConfig::CURRENT_SLUG;
            const std::string title = g_titleArg;
            if (woplay_host::active()) {
                if (!g_core->SavePersistent() || !AutoSaveState()) {
                    CoreToast(CoreText("保存失败，请重试"));
                    return;
                }
            } else AutoSaveState();
            CloseMenu();
            TicoVulkan::WaitIdle();
            g_core.reset();
            TicoCore::StopRumble();
            StopFastForward();
            AudioFlushCallback(); // nothing of the old session plays into the new one
            StartGame(slug, path, title);
            g_offerResume = false; // Restart means from the start
            if (woplay_host::active() && (!g_core || !g_core->IsGameLoaded())) {
                woplay_host::finish("ROM restart failed");
                g_running = false;
            }
        }
        return;
    default:
        break;
    }

    if (OverlayUI::IsSaveStateAction(action) && g_core)
    {
        const int slot = OverlayUI::GetStateSlotForAction(action);
        const bool saved = g_core->SaveState(StatePath(slot - 1));
        if (saved)
            SaveStatePicture(StatePath(slot - 1) + ".png");
        CoreToast(TrFormat(saved ? "emulator_state_saved" : "emulator_save_failed", slot));
        if (!woplay_host::active()) CloseMenu();
    }
    else if (OverlayUI::IsLoadStateAction(action) && g_core)
    {
        const int slot = OverlayUI::GetStateSlotForAction(action);
        if (g_core->IsHardcoreActive())
            CoreToast(CoreText("emulator_hardcore_no_load"));
        else
        {
            const bool loaded = g_core->LoadState(StatePath(slot - 1, true));
            if (loaded && slot == OverlayUI::kAutoStateSlot)
                CoreToast(CoreText("emulator_auto_loaded"));
            else
                CoreToast(TrFormat(loaded ? "emulator_state_loaded" : "emulator_load_failed", slot));
            if (woplay_host::active() && !loaded) return;
        }
        CloseMenu();
    }
}

static void UpdateHud(float deltaTime, int emulatedFrames,bool backward)
{
#if defined(__SWITCH__) && defined(WOPLAY_GBA_LINK)
    // ImGui uses a fixed 60 Hz step on Switch, even when one render pass
    // catches up several emulated frames. Measure their actual elapsed time.
    static FrameClock::time_point lastTick{};
    const auto now = FrameClock::now();
    if (lastTick != FrameClock::time_point{})
        deltaTime = std::chrono::duration<float>(now - lastTick).count();
    lastTick = now;
#endif
    g_hudFrames+=woplay_host::active()?emulatedFrames:1;
    g_hudSeconds += deltaTime;
    if (g_hudSeconds >= 0.5f)
    {
        g_hudFps = static_cast<float>(g_hudFrames) / g_hudSeconds;
        g_hudFrames = 0;
        g_hudSeconds = 0.0f;
    }
    OverlayUI::HudStats stats;
    stats.fps = g_hudFps;
    stats.fast_forward = g_audio.IsFastForwarding();
    if (g_core)
    {
        stats.rendered_width = g_core->GetFrameWidth();
        stats.rendered_height = g_core->GetFrameHeight();
    }
    if (woplay_host::active()) {
        if (!g_menuOpen && g_core) woplay_menu::hud(stats.fps, stats.rendered_width, stats.rendered_height, stats.fast_forward,backward);
    } else OverlayUI::SetHudStats(stats);
}

// The game's on-screen rectangle, from the Display tab: Integer scales the
// frame by 1x, 2x or the largest that fits ("Auto"); Display fits an aspect
// ratio (4:3, 16:9, the core's own "Original") or stretches.
static ImVec4 ComputeGameRect(ImVec2 displaySize)
{
    const int width = g_core ? g_core->GetFrameWidth() : 240;
    const int height = g_core ? g_core->GetFrameHeight() : 160;
    const float aspectRatio = g_core ? g_core->GetAspectRatio() : 4.0f / 3.0f;
    const std::string mode = OverlayConfig::GetConfigValue("display_mode", "Integer");
    const std::string size = OverlayConfig::GetConfigValue("display_size", "Auto");

    const float baseW = width > 0 ? static_cast<float>(width) : 240.0f;
    const float baseH = height > 0 ? static_cast<float>(height) : 160.0f;
    float dstWidth = displaySize.x;
    float dstHeight = displaySize.y;
    if (woplay_host::active()) {
        const auto geometry = woplay_host::displayGeometry();
        const auto fit = [&](float ar) {
            dstWidth = std::min(displaySize.x,displaySize.y*ar);
            dstHeight = dstWidth/ar;
        };
        float x = 0, y = 0;
        if (geometry.mode == "integer") {
#ifdef WOPLAY_PSP_MEMSTICK
            // Use PSP pixels, even if libretro is rendering at a higher internal resolution.
            // With the PSP 16:9 crop enabled the frame has 270 lines instead of 272.
            const float lines = std::round(baseH * 480.F / baseW);
            const float fitScale = std::min(displaySize.x/480.F,displaySize.y/lines);
            const float limit = fitScale < 1.F ? fitScale : std::floor(fitScale);
            const float ratio = geometry.integer ? std::min(float(geometry.integer),limit) : limit;
            dstWidth = 480.F*ratio;
            dstHeight = lines*ratio;
#else
            const auto maxScale = std::min(displaySize.x/baseW,displaySize.y/baseH);
            const auto ratio = geometry.integer ? float(geometry.integer) : std::max(1.F,std::floor(maxScale));
            dstWidth = baseW*std::min(ratio,maxScale);
            dstHeight = baseH*std::min(ratio,maxScale);
#endif
        } else if (geometry.mode == "original") {
            dstWidth = baseW;
            dstHeight = baseH;
        } else if (geometry.mode != "fill") {
            fit(geometry.mode == "four_three" ? 4.F/3 : geometry.mode == "wide" ? 16.F/9 :
                aspectRatio > 0.F ? aspectRatio : baseW/baseH);
            if (geometry.mode == "custom") {
                const auto& frame = geometry.customFrame;
                if (frame[2] > 0.F && frame[3] > 0.F)
                    return {frame[0]*displaySize.x,frame[1]*displaySize.y,
                            frame[2]*displaySize.x,frame[3]*displaySize.y};
                dstWidth *= geometry.scale;
                dstHeight *= geometry.scale;
                x = geometry.offsetX*displaySize.x/1280.F;
                y = geometry.offsetY*displaySize.y/720.F;
            }
        }
        return {std::floor((displaySize.x-dstWidth)*.5F+x),std::floor((displaySize.y-dstHeight)*.5F+y),
                std::floor(dstWidth),std::floor(dstHeight)};
    }
    if (mode == "Integer")
    {
        int scale;
        if (size == "1x")
            scale = 1;
        else if (size == "2x")
            scale = 2;
        else
            scale = std::max(1, std::min(static_cast<int>(displaySize.x / baseW),
                                         static_cast<int>(displaySize.y / baseH)));
        dstWidth = std::min(displaySize.x, baseW * scale);
        dstHeight = std::min(displaySize.y, baseH * scale);
    }
    else if (size != "Stretch")
    {
        float ar = aspectRatio > 0.0f ? aspectRatio : baseW / baseH;
        if (size == "4:3")
            ar = 4.0f / 3.0f;
        else if (size == "16:9")
            ar = 16.0f / 9.0f;
        if (ar > displaySize.x / displaySize.y)
        {
            dstWidth = displaySize.x;
            dstHeight = displaySize.x / ar;
        }
        else
        {
            dstHeight = displaySize.y;
            dstWidth = displaySize.y * ar;
        }
    }
    dstWidth = std::floor(dstWidth);
    dstHeight = std::floor(dstHeight);
    return ImVec4(std::floor((displaySize.x - dstWidth) / 2.0f),
                  std::floor((displaySize.y - dstHeight) / 2.0f), dstWidth, dstHeight);
}

// Runs the shader chain at the game's on-screen size and draws its output.
static ImVec4 DrawGame(VkCommandBuffer cmd, ImDrawList *dl, ImVec2 displaySize)
{
    dl->AddRectFilled(ImVec2(0, 0), displaySize, IM_COL32(0, 0, 0, 255));
    if (!g_core) return {}; // no stale frame in the library
    const ImVec4 configured = ComputeGameRect(displaySize);
    const ImVec4 rect = woplay_menu::previewFrame(displaySize).value_or(configured);
    if (!g_chain || !cmd || rect.z < 1.0f || rect.w < 1.0f) return rect;
    const float ar = g_core->GetAspectRatio();
    // Resizing only scales the displayed quad. Rebuild the shader targets after confirmation.
    const auto outputW = std::clamp(configured.z,1.F,displaySize.x);
    const auto outputH = std::clamp(configured.w,1.F,displaySize.y);
    const ImTextureID tex = g_chain->Process(cmd, (uint32_t)outputW, (uint32_t)outputH, ar,
                                             g_core ? g_core->GetFPS() : 60.0);
    const bool below = woplay_host::active() && woplay_host::displaySetting("overlayLayer") == "below";
    if (below) woplay_menu::drawOverlay(*dl,displaySize);
    if (tex != ImTextureID_Invalid)
        dl->AddImage(tex, ImVec2(rect.x, rect.y), ImVec2(rect.x + rect.z, rect.y + rect.w));
    if (!below && woplay_host::active()) woplay_menu::drawOverlay(*dl,displaySize);
#if defined(__ANDROID__) || defined(WOPLAY_EMBEDDED_IOS)
    if (woplay_host::active() && !g_menuOpen && !g_rewindHud.active()) DrawTouchControls(*dl, displaySize);
#endif
    return rect;
}

#include "../gbastation/switch_buttons.hpp"
#if defined(__ANDROID__) || defined(WOPLAY_EMBEDDED_IOS)
namespace {
struct TouchControl {
    float x;
    float y;
    uint32_t mask;
    const char* label;
};

constexpr TouchControl touchControls[] = {
    {.12f, .70f, SwitchBit(SwitchButton::Up), "^"},
    {.12f, .87f, SwitchBit(SwitchButton::Down), "v"},
    {.073f, .785f, SwitchBit(SwitchButton::Left), "<"},
    {.167f, .785f, SwitchBit(SwitchButton::Right), ">"},
    {.84f, .83f, SwitchBit(SwitchButton::B), "B"},
    {.925f, .74f, SwitchBit(SwitchButton::A), "A"},
#if defined(WOPLAY_SNES9X) || defined(WOPLAY_GENESIS)
    {.925f, .55f, SwitchBit(SwitchButton::X), "X"},
    {.84f, .64f, SwitchBit(SwitchButton::Y), "Y"},
#endif
    {.10f, .12f, SwitchBit(SwitchButton::L), "L"},
    {.90f, .12f, SwitchBit(SwitchButton::R), "R"},
    {.44f, .925f, SwitchBit(SwitchButton::Minus), "SEL"},
    {.56f, .925f, SwitchBit(SwitchButton::Plus), "START"},
    {.50f, .075f, 0, "II"},
};

std::map<SDL_FingerID, uint32_t> touchFingers;

uint32_t TouchButtonsHeld() {
    uint32_t mask = 0;
    for (const auto& finger : touchFingers) mask |= finger.second;
    return mask;
}

float TouchRadius(ImVec2 size) {
    return std::min(size.x, size.y) * .042f;
}
}

static void HandleTouchInput(const SDL_Event& event) {
    if (!woplay_host::active() || !g_core) return;
    if (event.type == SDL_APP_WILLENTERBACKGROUND ||
        (event.type == SDL_WINDOWEVENT && event.window.event == SDL_WINDOWEVENT_FOCUS_LOST))
        touchFingers.clear();
    if ((event.type == SDL_KEYDOWN || event.type == SDL_KEYUP) && event.key.keysym.scancode == SDL_SCANCODE_AC_BACK) {
        if (!g_menuOpen && event.type == SDL_KEYDOWN && !event.key.repeat) {
            touchFingers.clear();
            OpenMenu();
        } else if (event.type == SDL_KEYUP) {
            ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, false);
        } else if (!event.key.repeat) {
            ImGui::GetIO().AddKeyEvent(ImGuiKey_Escape, true);
        }
        return;
    }
    if (event.type == SDL_FINGERUP) {
        touchFingers.erase(event.tfinger.fingerId);
        return;
    }
    if (g_menuOpen || g_rewindHud.active() ||
        (event.type != SDL_FINGERDOWN && event.type != SDL_FINGERMOTION)) return;
    int width = 0, height = 0;
    SDL_GetWindowSize(g_window, &width, &height);
    const float radius = TouchRadius({float(width), float(height)});
    auto& mask = touchFingers[event.tfinger.fingerId];
    mask = 0;
    for (const auto& control : touchControls) {
        const float dx = (event.tfinger.x - control.x) * width;
        const float dy = (event.tfinger.y - control.y) * height;
        if (dx * dx + dy * dy > radius * radius) continue;
        if (control.mask) mask |= control.mask;
        else if (event.type == SDL_FINGERDOWN) {
            touchFingers.clear();
            OpenMenu();
            return;
        }
    }
}

static void DrawTouchControls(ImDrawList& draw, ImVec2 size) {
    if (touchButtonTexture == ImTextureID_Invalid) {
        static constexpr char face[] = R"svg(<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128" viewBox="0 0 128 128">
          <defs><linearGradient id="glass" x2="0" y2="1"><stop stop-color="#ffffff" stop-opacity=".42"/>
          <stop offset=".49" stop-color="#66727c" stop-opacity=".36"/><stop offset="1" stop-color="#171c22" stop-opacity=".60"/></linearGradient></defs>
          <circle cx="64" cy="64" r="60" fill="url(#glass)" stroke="#ffffff" stroke-opacity=".72" stroke-width="3"/>
        </svg>)svg";
        const auto image = gbastation::resources::decodeImage({face, face + sizeof(face) - 1});
        if (!image.rgba.empty()) touchButtonTexture = TicoVulkan::CreateTextureRGBA(image.rgba.data(), image.width, image.height);
    }
    const float radius = TouchRadius(size);
    const auto held = TouchButtonsHeld();
    auto* font = ImGui::GetFont();
    for (const auto& control : touchControls) {
        const ImVec2 center{control.x * size.x, control.y * size.y};
        if (touchButtonTexture != ImTextureID_Invalid)
            draw.AddImage(touchButtonTexture, {center.x-radius, center.y-radius}, {center.x+radius, center.y+radius},
                          {0,0}, {1,1}, (held & control.mask) ? IM_COL32(120,215,255,255) : IM_COL32_WHITE);
        const float textSize = radius * .53f;
        const auto text = font->CalcTextSizeA(textSize, size.x, 0, control.label);
        draw.AddText(font, textSize, {center.x - text.x * .5f, center.y - text.y * .5f},
                     IM_COL32(244, 248, 255, 230), control.label);
    }
}
#endif

static uint32_t SwitchBitFor(std::string_view name)
{
    static const std::pair<const char *, SwitchButton> kNames[] = {
        {"A", SwitchButton::A}, {"B", SwitchButton::B}, {"X", SwitchButton::X},
        {"Y", SwitchButton::Y}, {"L", SwitchButton::L}, {"R", SwitchButton::R},
        {"ZL", SwitchButton::ZL}, {"ZR", SwitchButton::ZR}, {"Plus", SwitchButton::Plus},
        {"Minus", SwitchButton::Minus}, {"StickL", SwitchButton::StickL},
        {"StickR", SwitchButton::StickR}, {"Up", SwitchButton::Up},
        {"Down", SwitchButton::Down}, {"Left", SwitchButton::Left},
        {"Right", SwitchButton::Right},
        {"LStickUp",SwitchButton::LStickUp},{"LStickDown",SwitchButton::LStickDown},
        {"LStickLeft",SwitchButton::LStickLeft},{"LStickRight",SwitchButton::LStickRight},
        {"RStickUp",SwitchButton::RStickUp},{"RStickDown",SwitchButton::RStickDown},
        {"RStickLeft",SwitchButton::RStickLeft},{"RStickRight",SwitchButton::RStickRight},
    };
    for (const auto &entry : kNames)
        if (name == entry.first)
            return SwitchBit(entry.second);
    return 0; // "None"
}

// SDL names buttons by position (Xbox layout): its B is the Switch A, its A
// the Switch B, its Y the Switch X and its X the Switch Y.
static uint32_t SwitchButtonsHeld(SDL_GameController *pad)
{
    struct SdlButton
    {
        SDL_GameControllerButton sdl;
        SwitchButton button;
    };
    static const SdlButton kButtons[] = {
        {SDL_CONTROLLER_BUTTON_B, SwitchButton::A},
        {SDL_CONTROLLER_BUTTON_A, SwitchButton::B},
        {SDL_CONTROLLER_BUTTON_Y, SwitchButton::X},
        {SDL_CONTROLLER_BUTTON_X, SwitchButton::Y},
        {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, SwitchButton::L},
        {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, SwitchButton::R},
        {SDL_CONTROLLER_BUTTON_START, SwitchButton::Plus},
        {SDL_CONTROLLER_BUTTON_BACK, SwitchButton::Minus},
        {SDL_CONTROLLER_BUTTON_LEFTSTICK, SwitchButton::StickL},
        {SDL_CONTROLLER_BUTTON_RIGHTSTICK, SwitchButton::StickR},
        {SDL_CONTROLLER_BUTTON_DPAD_UP, SwitchButton::Up},
        {SDL_CONTROLLER_BUTTON_DPAD_DOWN, SwitchButton::Down},
        {SDL_CONTROLLER_BUTTON_DPAD_LEFT, SwitchButton::Left},
        {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, SwitchButton::Right},
    };
    uint32_t held = 0;
    for (const SdlButton &button : kButtons)
        if (SDL_GameControllerGetButton(pad, button.sdl))
            held |= SwitchBit(button.button);
    if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000)
        held |= SwitchBit(SwitchButton::ZL);
    if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000)
        held |= SwitchBit(SwitchButton::ZR);
    const auto stick=[&](SDL_GameControllerAxis x,SDL_GameControllerAxis y,SwitchButton up,SwitchButton down,
                         SwitchButton left,SwitchButton right){
        const auto horizontal=SDL_GameControllerGetAxis(pad,x),vertical=SDL_GameControllerGetAxis(pad,y);
        if(vertical<-16000)held|=SwitchBit(up);
        if(vertical>16000)held|=SwitchBit(down);
        if(horizontal<-16000)held|=SwitchBit(left);
        if(horizontal>16000)held|=SwitchBit(right);
    };
    stick(SDL_CONTROLLER_AXIS_LEFTX,SDL_CONTROLLER_AXIS_LEFTY,SwitchButton::LStickUp,SwitchButton::LStickDown,
          SwitchButton::LStickLeft,SwitchButton::LStickRight);
    stick(SDL_CONTROLLER_AXIS_RIGHTX,SDL_CONTROLLER_AXIS_RIGHTY,SwitchButton::RStickUp,SwitchButton::RStickDown,
          SwitchButton::RStickLeft,SwitchButton::RStickRight);
    return held;
}

static bool MappingHeld(const std::string& value,uint32_t held,bool keyboard,uint32_t* used=nullptr,
                        const std::vector<std::string>* consumedKeys=nullptr)
{
#ifdef WOPLAY_HOST
    if(woplay_host::active()){
        const auto chord=gbastation::input_binding::heldChord(value,[&](std::string_view token){
            const auto button=SwitchBitFor(token);
            return button ? (held&button)!=0 : keyboard&&
                (!consumedKeys||std::find(consumedKeys->begin(),consumedKeys->end(),token)==consumedKeys->end())&&
                gbastation::ui::keyboardBindingDown(token);
        });
        if(used){
            *used=0;
            gbastation::input_binding::everyPart(chord,'+',[&](std::string_view token){
                *used|=SwitchBitFor(token);
                return true;
            });
        }
        return !chord.empty();
    }
#endif
    const auto bit=SwitchBitFor(value);
    if(used)*used=bit;
    return (held&bit)!=0;
}

// GBA (and Game Boy) buttons, with the Switch button each sits on by default:
// each on its namesake, Start and Select on Plus and Minus.
struct ButtonMapping
{
    const char *key;
    const char *fallback;
    unsigned retroId;
};
static const ButtonMapping kButtonMappings[] = {
#ifdef WOPLAY_GENESIS
    {"map_a", "Y", RETRO_DEVICE_ID_JOYPAD_Y},
    {"map_b", "B", RETRO_DEVICE_ID_JOYPAD_B},
    {"map_c", "A", RETRO_DEVICE_ID_JOYPAD_A},
    {"map_x", "L", RETRO_DEVICE_ID_JOYPAD_L},
    {"map_y", "X", RETRO_DEVICE_ID_JOYPAD_X},
    {"map_z", "R", RETRO_DEVICE_ID_JOYPAD_R},
#else
    {"map_a", "A", RETRO_DEVICE_ID_JOYPAD_A},
    {"map_b", "B", RETRO_DEVICE_ID_JOYPAD_B},
#ifdef WOPLAY_FCEUMM
    {"map_turbo_a", "X", RETRO_DEVICE_ID_JOYPAD_X},
    {"map_turbo_b", "Y", RETRO_DEVICE_ID_JOYPAD_Y},
    {"map_fds_side", "L", RETRO_DEVICE_ID_JOYPAD_L},
    {"map_fds_insert", "R", RETRO_DEVICE_ID_JOYPAD_R},
    {"map_coin", "ZL", RETRO_DEVICE_ID_JOYPAD_R2},
#else
#if defined(WOPLAY_SNES9X) || defined(WOPLAY_DISC_CORE)
    {"map_x", "X", RETRO_DEVICE_ID_JOYPAD_X},
    {"map_y", "Y", RETRO_DEVICE_ID_JOYPAD_Y},
#endif
    {"map_l", "L", RETRO_DEVICE_ID_JOYPAD_L},
    {"map_r", "R", RETRO_DEVICE_ID_JOYPAD_R},
#endif
#endif
    {"map_start", "Plus", RETRO_DEVICE_ID_JOYPAD_START},
#ifdef WOPLAY_GENESIS
    {"map_mode", "Minus", RETRO_DEVICE_ID_JOYPAD_SELECT},
#elif defined(WOPLAY_SATURN)
    {"map_lt", "ZL", RETRO_DEVICE_ID_JOYPAD_L2},
    {"map_rt", "ZR", RETRO_DEVICE_ID_JOYPAD_R2},
#else
    {"map_select", "Minus", RETRO_DEVICE_ID_JOYPAD_SELECT},
#endif
    {"map_up", "Up", RETRO_DEVICE_ID_JOYPAD_UP},
    {"map_down", "Down", RETRO_DEVICE_ID_JOYPAD_DOWN},
    {"map_left", "Left", RETRO_DEVICE_ID_JOYPAD_LEFT},
    {"map_right", "Right", RETRO_DEVICE_ID_JOYPAD_RIGHT},
};

#ifdef WOPLAY_HOST
namespace {
using InputClock=std::chrono::steady_clock;
enum Hotkey { Menu, QuickSave, QuickLoad, Screenshot, FastForward, Rewind, RapidFire, TurboA, TurboB, HotkeyCount };
struct HotkeyDefinition { const char* key; const char* fallback; const char* keyboard; };
constexpr HotkeyDefinition hotkeyDefinitions[]={
    {"menu_hotkey",menuDefaultBinding,menuKeyboardBinding}, {"quick_save_hotkey","ZR+A","Key:F5"},
    {"quick_load_hotkey","ZR+B","Key:F8"}, {"screenshot_hotkey","None",nullptr},
    {"fast_forward_hotkey","StickL",nullptr},
#ifdef WOPLAY_PSP
    {"rewind_hotkey","None",nullptr},
#else
    {"rewind_hotkey","StickR","Key:R"},
#endif
    {"rapid_fire_hotkey","None",nullptr}, {"turbo_a_hotkey","None",nullptr}, {"turbo_b_hotkey","None",nullptr}
};
struct HotkeyInput {
    bool down=false;
    uint32_t pad=0;
    std::vector<std::string> keys;
    std::size_t buttons=0;
};
std::array<bool,HotkeyCount> hotkeyHeld{};
std::array<std::string,HotkeyCount> lastHotkeyBindings{};
bool rewindLatched=false,rapidLatched=false,rewinding=false,rewindAvailable=false,rapidEnabled=false;
InputClock::time_point nextRewindStep{};
std::chrono::milliseconds rapidInterval{200};
constexpr std::array rapidActions{RETRO_DEVICE_ID_JOYPAD_A,RETRO_DEVICE_ID_JOYPAD_B,
    RETRO_DEVICE_ID_JOYPAD_L,RETRO_DEVICE_ID_JOYPAD_R};
std::array<bool,rapidActions.size()> rapidTargets{};
std::array<bool,rapidActions.size()> directTurbo{};
std::array<InputClock::time_point,rapidActions.size()> nextRapidPulse{};

HotkeyInput ReadHotkey(std::string_view binding,uint32_t held){
    HotkeyInput input;
    const auto chord=gbastation::input_binding::heldChord(binding,[&](std::string_view token){
        const auto bit=SwitchBitFor(token);
        if(bit) return (held&bit)!=0;
#if defined(_WIN32)
        // The game keeps running between UI frames. Sample the physical SDL
        // key state as well so hotkeys work before the first menu frame.
        if (token.substr(0,4)=="Key:") {
            static std::map<std::string,SDL_Scancode,std::less<>> scancodes;
            const auto name=token.substr(4);
            auto found=scancodes.find(name);
            if(found==scancodes.end()){
                const std::string key(name);
                found=scancodes.emplace(key,SDL_GetScancodeFromName(key.c_str())).first;
            }
            if (found->second!=SDL_SCANCODE_UNKNOWN && SDL_GetKeyboardFocus() &&
                SDL_GetKeyboardState(nullptr)[found->second]) return true;
        }
#endif
        return gbastation::ui::keyboardBindingDown(token);
    });
    input.down=!chord.empty();
    input.buttons=gbastation::input_binding::chordSize(chord);
    gbastation::input_binding::everyPart(chord,'+',[&](std::string_view token){
        if(const auto bit=SwitchBitFor(token))input.pad|=bit;
        else input.keys.emplace_back(token);
        return true;
    });
    return input;
}

bool InputHeld(uint32_t held){
    int length=0;
    const auto* keys=SDL_GetKeyboardState(&length);
    return held||std::any_of(keys,keys+length,[](uint8_t key){return key!=0;});
}

void CaptureWoPlayScreenshot(){
    try{
        const auto folder=std::filesystem::path(woplay_host::screenshotDirectory());
        std::filesystem::create_directories(folder);
        const auto timestamp=std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        static unsigned sequence=0;
        auto file=folder/("screenshot-"+std::to_string(timestamp)+"-"+std::to_string(++sequence)+".png");
        if(SaveStatePicture(file.string(),false)){
            CoreToast(CoreText("screenshot_saved"));
            return;
        }
    }catch(const std::exception& error){
        LOG_ERROR("HOME","Screenshot failed: %s",error.what());
    }
    CoreToast(CoreText("screenshot_failed"));
}

bool UpdateWoPlayHotkeys(uint32_t held,uint32_t& consumed,std::vector<std::string>& keys){
    directTurbo.fill(false);
    std::array<HotkeyInput,HotkeyCount> samples{};
    std::array<int,HotkeyCount> priority{};
    const bool inMenu=g_menuOpen;
    for(int i=0;i<HotkeyCount;++i){
        priority[i]=i;
        if(inMenu&&i!=Menu)continue;
#if defined(WOPLAY_SATURN)
        if (i==Rewind) continue;
#endif
        const auto& def=hotkeyDefinitions[i];
        const auto binding=woplay_host::option(def.key,def.fallback);
        if(lastHotkeyBindings[i]!=binding){
            lastHotkeyBindings[i]=binding;
            if(i==FastForward)g_ffLatched=false;
            if(i==Rewind)rewindLatched=false;
            if(i==RapidFire)rapidLatched=false;
        }
        samples[i]=ReadHotkey(binding,held);
        if(!samples[i].down&&def.keyboard&&gbastation::input_binding::includesChord(binding,def.fallback))
            samples[i]=ReadHotkey(def.keyboard,held);
        if(i==Rewind)rewindAvailable=binding!="None"&&!binding.empty();
    }
    if(g_core&&g_core->CanUndoLoadState()){
        const auto now=FrameClock::now();
        if(now>=g_loadUndoUntil||g_core->IsHardcoreActive()||
           woplay_host::option("undo_load_state","enabled")=="disabled"){
            g_core->DiscardLoadUndo();
        }else{
            const auto zl=SwitchBitFor("ZL");
            const bool pad=(held&zl)!=0;
            const bool keyboard=
#ifdef __SWITCH__
                false;
#else
                gbastation::ui::keyboardBindingDown("Key:F9");
#endif
#ifdef WOPLAY_PSP
            // Keep ZL+ZR available for the menu during the three-second undo window.
            const bool menuChord=samples[Menu].down || (pad && (held&SwitchBitFor("ZR")));
            if(menuChord){g_loadUndoTap={};g_loadUndoReleased=false;}
            const bool down=pad||keyboard;
            if(!down&&!menuChord)g_loadUndoReleased=true;
#else
            const bool down=pad||keyboard;
            if(!down)g_loadUndoReleased=true;
#endif
            if(down&&!g_loadUndoHeld&&g_loadUndoReleased&&!inMenu&&!g_rewindHud.active()&&
               !(pad&&(consumed&zl))){
                if(g_loadUndoTap!=FrameClock::time_point{}&&now-g_loadUndoTap<=std::chrono::milliseconds(420)){
                    g_core->ClearInputs();
                    const bool undone=g_core->UndoLoadState();
                    CoreToast(CoreText(undone?"已取消读档":"取消读档失败"));
                    g_waitGameInput=true;
                    return false;
                }
                g_loadUndoTap=now;
            }
            g_loadUndoHeld=down;
#ifdef WOPLAY_PSP
            if(!inMenu&&!menuChord)consumed|=held&zl;
#else
            if(!inMenu)consumed|=held&zl;
#endif
        }
    }
    std::stable_sort(priority.begin(),priority.end(),[&](int a,int b){return samples[a].buttons>samples[b].buttons;});
    std::array<bool,HotkeyCount> down{},pressed{};
    for(const int i:priority){
        const auto& sample=samples[i];
        const bool shared=std::any_of(sample.keys.begin(),sample.keys.end(),[&](const auto& key){
            return std::find(keys.begin(),keys.end(),key)!=keys.end();
        });
        if(sample.down&&!(sample.pad&consumed)&&!shared){
            down[i]=true;
            consumed|=sample.pad;
            keys.insert(keys.end(),sample.keys.begin(),sample.keys.end());
        }
    }
    for(int i=0;i<HotkeyCount;++i){
        pressed[i]=down[i]&&!hotkeyHeld[i];
        hotkeyHeld[i]=samples[i].down;
    }
    if(g_rewindHud.active()){
        FeedMenuTouch();
        return false;
    }
    const auto& menuInput=samples[Menu];
    const bool menuOnY=menuInput.pad==SwitchBitFor("Y")||(!menuInput.keys.empty()&&menuInput.keys.front()=="Key:Y");
    const bool menuOnMinus=menuInput.pad==SwitchBitFor("Minus")||(!menuInput.keys.empty()&&
        (menuInput.keys.front()=="Key:Minus"||menuInput.keys.front()=="Key:KeypadSubtract"));
    const bool scopeShortcut=pressed[Menu]&&menuInput.buttons==1&&(menuOnY||menuOnMinus)&&
        woplay_menu::settingShortcuts(menuOnY);
    const bool menuOnX=menuInput.pad==SwitchBitFor("X")||(!menuInput.keys.empty()&&menuInput.keys.front()=="Key:X");
    const bool markShortcut=woplay_menu::memoryMarkShortcut()&&menuInput.buttons==1&&menuOnX;
    const bool slotShortcut=menuInput.buttons==1&&(menuOnX||menuOnY)&&woplay_menu::stateShortcut(menuOnY);
    if(pressed[Menu]&&g_core&&!scopeShortcut&&!markShortcut&&!slotShortcut&&!woplay_menu::bindingActive()){
        if(g_menuOpen)CloseMenu();
        else OpenMenu();
    }
    if(g_menuOpen){
        FeedMenuTouch();
        rewindLatched=false;
        rewinding=rapidEnabled=false;
        return false;
    }
    if(g_waitGameInput||!g_core){
        if(g_core)g_core->ClearInputs();
        g_waitGameInput=InputHeld(held);
        rewinding=rapidEnabled=false;
        g_audio.SetFastForward(false);
        return false;
    }

    using woplay_host::StateGroup;
    using woplay_host::StateOperation;
    if(pressed[QuickSave]||pressed[QuickLoad]){
        g_core->ClearInputs();
        RunWoPlayState({pressed[QuickSave]?StateOperation::Save:StateOperation::Load,StateGroup::Cycle});
        g_waitGameInput=true;
        rewinding=rapidEnabled=false;
        g_audio.SetFastForward(false);
        return false;
    }
    if(pressed[Screenshot])CaptureWoPlayScreenshot();
    const auto active=[&](Hotkey key,const char* mode,bool& latch){
        if(woplay_host::option(mode,"hold")!="toggle"){latch=false;return down[key];}
        if(pressed[key])latch=!latch;
        return latch;
    };
    const bool canRewind=rewindAvailable&&!g_core->IsHardcoreActive();
    if(!canRewind){rewindLatched=false;g_core->ClearRewind();}
    const bool visual=woplay_host::rewindSettings().visual;
    if(canRewind&&visual&&pressed[Rewind]){
        if(g_core->RewindCount()==0)CoreToast(CoreText("还没有可用的倒带记录"));
        else {
            StopFastForward();
            g_audio.Flush();
            TicoCore::StopRumble();
            g_core->ClearInputs();
            woplay_host::pause();
            g_rewindHud.open(g_core->RewindCount(),lastHotkeyBindings[Rewind]);
            LOG_INFO("REWIND","Preview opened with %zu snapshots",g_core->RewindCount());
            return false;
        }
    }
    const bool backward=canRewind&&!visual&&active(Rewind,"rewind_mode",rewindLatched);
    if(backward!=rewinding){
        g_audio.Flush();
        nextRewindStep={};
    }
    rewinding=backward;
    const bool fast=active(FastForward,"fast_forward_mode",g_ffLatched)&&!rewinding;
    g_audio.SetFastForward(fast);
    rapidEnabled=active(RapidFire,"rapid_fire_mode",rapidLatched);
    const auto speed=woplay_host::option("rapid_fire_rate","5");
    rapidInterval=std::chrono::milliseconds(speed=="1"?1000:speed=="0.5"?2000:200);
    rapidTargets.fill(false);
    if(rewinding){g_core->ClearInputs();return false;}
    directTurbo[0]=down[TurboA];
    directTurbo[1]=down[TurboB];
    return true;
}

void ApplyRapidFire(){
    const auto now=InputClock::now();
    for(std::size_t i=0;i<rapidActions.size();++i){
        if(!directTurbo[i]&&(!rapidEnabled||!rapidTargets[i])){
            nextRapidPulse[i]={};
            continue;
        }
        const bool pulse=now>=nextRapidPulse[i];
        if(pulse)nextRapidPulse[i]=now+rapidInterval;
        g_core->SetInputState(0,rapidActions[i],pulse);
    }
}
}
#endif

// Updates fast forward from player 1's hotkey and returns the hotkey's
// Switch button (0 when there is none), which then stays out of the game.
static uint32_t UpdateFastForward(SDL_GameController *pad)
{
    uint32_t button=0;
    const bool down=MappingHeld(OverlayConfig::GetConfigValue("fast_forward_hotkey","ZR"),
                                pad?SwitchButtonsHeld(pad):0,true,&button);
    bool active;
    if (OverlayConfig::GetConfigValue("fast_forward_mode", "hold") == "toggle")
    {
        if (down && !g_ffHotkeyHeld)
            g_ffLatched = !g_ffLatched;
        active = g_ffLatched;
    }
    else
    {
        active = down;
    }
    g_ffHotkeyHeld = down;
    if (!active)
    g_audio.SetFastForward(active);
    return button;
}

static void StopFastForward()
{
    g_ffLatched = false;
    g_audio.SetFastForward(false);
}

static double g_pacedFps = 0.0;
static double g_frameAccum = 0.0;
static FrameClock::time_point g_lastFrameTick{};

static void ResetFramePacing()
{
    g_frameAccum = 0.0;
    g_lastFrameTick = {};
}

static int FramesToEmulate()
{
    const auto fps=g_core->GetFPS();
    if(fps<=0)return 0;
    if(!g_audio.IsFastForwarding())g_audio.SetCoreSampleRate(g_core->GetSampleRate());
    if(fps!=g_pacedFps){
        g_pacedFps=fps;
        ResetFramePacing();
        LOG_INFO("AUDIO","Core clock %.3f fps, %.0f Hz",fps,g_core->GetSampleRate());
    }
    const auto now=FrameClock::now();
    const auto speed=g_audio.IsFastForwarding()?OverlayConfig::GetConfigValue("fast_forward_speed","200"):"100";
    if(speed=="unlimited"){
        g_lastFrameTick=now;
        g_frameAccum=0;
        return 1;
    }
    const auto elapsed=g_lastFrameTick==FrameClock::time_point{}?1.0/fps:
        std::min(.05,std::chrono::duration<double>(now-g_lastFrameTick).count());
    g_lastFrameTick=now;
    const auto factor=std::max(1.0,std::atoi(speed.c_str())/100.0);
    g_frameAccum=std::min(16.0,g_frameAccum+elapsed*fps*factor);
    const auto frames=static_cast<int>(g_frameAccum);
    g_frameAccum-=frames;
    return frames;
}

static bool FastForwardUncapped()
{
    return g_audio.IsFastForwarding() &&
           OverlayConfig::GetConfigValue("fast_forward_speed", "200") == "unlimited";
}

//==============================================================================
// Library (standalone launch)
//==============================================================================

static const char *kRomExtensions[] = {".gba", ".gb", ".gbc", ".sgb", ".zip", ".7z", ".rar"};

static std::string LowerExtension(const std::string &path)
{
    const size_t dot = path.find_last_of('.');
    const size_t slash = path.find_last_of('/');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
        return std::string();
    std::string ext = path.substr(dot);
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return (char)std::tolower(c); });
    return ext;
}

// mGBA's module serves one console slug, gba, for GBA, GB and GBC games alike.
static std::string SlugForRom(const std::string &)
{
    return "gba";
}

// The consoles the library lists, each with its own folders.
struct LibraryConsole
{
    const char *slug;
    const char *title;
};
static const LibraryConsole kLibraryConsoles[] = {
    {"gba", "Game Boy Advance"},
};

static std::string WithSlash(std::string path)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    if (!path.empty() && path.back() != '/')
        path += '/';
    return path;
}

// tico's ROM bases (general.jsonc): the ROMs path, then the extra bases. A
// console's games are in <base>/<slug>/ under each, as tico scans them.
static std::vector<std::string> TicoRomBases()
{
    std::vector<std::string> bases;
    tico::SettingsStream file("general");
    const nlohmann::json j = file.good() ? nlohmann::json::parse(file, nullptr, false, true)
                                         : nlohmann::json();
    std::string roms = j.is_object() ? j.value("roms_path", std::string()) : std::string();
    bases.push_back(WithSlash(roms.empty() ? "sdmc:/tico/roms/" : roms));
    if (j.is_object() && j.contains("rom_base_paths") && j["rom_base_paths"].is_array())
        for (const auto &base : j["rom_base_paths"])
            if (base.is_string() && !base.get<std::string>().empty())
                bases.push_back(WithSlash(base.get<std::string>()));
    return bases;
}

// The module's own folders per console (tico_rom_folders in mgba.jsonc),
// the same list tico's Paths tab edits.
static nlohmann::json ModuleRomFolders()
{
    const std::string text = OverlayConfig::GetConfigJson("tico_rom_folders");
    nlohmann::json j = text.empty() ? nlohmann::json::object()
                                    : nlohmann::json::parse(text, nullptr, false);
    return j.is_object() ? j : nlohmann::json::object();
}

static std::vector<std::string> ModuleRomFolders(const std::string &slug)
{
    std::vector<std::string> folders;
    const nlohmann::json all = ModuleRomFolders();
    const auto it = all.find(slug);
    if (it != all.end() && it->is_array())
        for (const auto &entry : *it)
            if (entry.is_string() && !entry.get<std::string>().empty())
                folders.push_back(WithSlash(entry.get<std::string>()));
    return folders;
}

static void SetModuleRomFolders(const std::string &slug, const std::vector<std::string> &folders)
{
    nlohmann::json all = ModuleRomFolders();
    if (folders.empty())
        all.erase(slug);
    else
        all[slug] = folders;
    OverlayConfig::SetConfigJson("tico_rom_folders", all.dump());
    OverlayConfig::SaveConfig();
}

// Every folder a console's games are read from: each base's <base>/<slug>/,
// then the module's own folders.
static std::vector<std::string> RomFoldersFor(const std::string &slug)
{
    std::vector<std::string> folders;
    auto add = [&](const std::string &folder) {
        // a folder on a USB drive is read through the drive's current mount,
        // and left out while the drive is not connected
        const std::string mounted = UsbStorage::Resolve(folder);
        if (!mounted.empty() && std::find(folders.begin(), folders.end(), mounted) == folders.end())
            folders.push_back(mounted);
    };
    for (const std::string &base : TicoRomBases())
        add(base + slug + "/");
    for (const std::string &folder : ModuleRomFolders(slug))
        add(folder);
    return folders;
}

// The console of each listed game, by path: the folder list it was found in.
static std::map<std::string, std::string> g_librarySlugs;

static void ScanRomFolder(const std::string &dir, int depth, std::vector<std::string> &out)
{
    std::error_code traversal;
    for (std::filesystem::directory_iterator it(std::filesystem::u8path(dir), traversal), end;
         !traversal && it != end; it.increment(traversal))
    {
        const auto name = it->path().filename().u8string();
        if (name.empty() || name[0] == '.')
            continue;
        const auto path = it->path().generic_u8string();
        std::error_code status;
        if (it->is_directory(status))
        {
            if (depth > 0)
                ScanRomFolder(path, depth - 1, out);
            continue;
        }
        const std::string ext = LowerExtension(name);
        for (const char *known : kRomExtensions)
            if (ext == known)
                out.push_back(path);
    }
}

static std::vector<OverlayUI::LibraryEntry> ListLibrary()
{
    g_librarySlugs.clear();
    std::vector<OverlayUI::LibraryEntry> entries;
    for (const LibraryConsole &console : kLibraryConsoles)
    {
        std::vector<std::string> roms;
        for (const std::string &folder : RomFoldersFor(console.slug))
            ScanRomFolder(folder, 2, roms);
        std::sort(roms.begin(), roms.end());
        roms.erase(std::unique(roms.begin(), roms.end()), roms.end());

        std::string detail = console.slug;
        std::transform(detail.begin(), detail.end(), detail.begin(),
                       [](unsigned char c) { return (char)std::toupper(c); });
        for (const std::string &path : roms)
        {
            if (!g_librarySlugs.emplace(path, console.slug).second)
                continue; // listed under the first console that has it
            const std::string filename = path.substr(path.find_last_of('/') + 1);
            std::string title = TicoUtils::GetCleanTitle(filename);
            if (title.empty())
                title = filename;
            entries.push_back({title, detail, path});
        }
    }
    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
        return strcasecmp(a.title.c_str(), b.title.c_str()) < 0;
    });
    return entries;
}

static std::string LibrarySlugFor(const std::string &path)
{
    const auto it = g_librarySlugs.find(path);
    return it != g_librarySlugs.end() ? it->second : SlugForRom(path);
}

static void RegisterLibrary()
{
    OverlayUI::LibraryCallbacks library;
    library.list = [] { return ListLibrary(); };
    library.launch = [](const std::string &path) { g_pendingLaunch = path; };
    OverlayUI::SetLibraryCallbacks(std::move(library));

    OverlayUI::LibraryFolderCallbacks folders;
    folders.groups = [] {
        std::vector<OverlayUI::LibraryFolderGroup> groups;
        const std::vector<std::string> bases = TicoRomBases();
        for (const LibraryConsole &console : kLibraryConsoles)
        {
            OverlayUI::LibraryFolderGroup group;
            group.label = console.title;
            for (const std::string &base : bases)
                group.bases.push_back(base + console.slug + "/");
            group.folders = ModuleRomFolders(console.slug);
            groups.push_back(std::move(group));
        }
        return groups;
    };
    folders.set = [](int group, const std::vector<std::string> &paths) {
        if (group >= 0 && group < (int)(sizeof(kLibraryConsoles) / sizeof(kLibraryConsoles[0])))
        {
            std::vector<std::string> normalized;
            for (const std::string &path : paths)
                normalized.push_back(WithSlash(path));
            SetModuleRomFolders(kLibraryConsoles[group].slug, normalized);
        }
    };
    OverlayUI::SetLibraryFolderCallbacks(std::move(folders));
}

// Creates the core for a game and loads it. The console picks the save and
// state folders, so it is set before the core, which reads them when created.
static void StartGame(const std::string &slug, const std::string &romArg, const std::string &titleArg)
{
    // tico names a game on a USB drive by the drive's id: find where it is mounted
    std::string romPath = UsbStorage::Resolve(romArg);
    if (romPath.empty())
    {
        LOG_ERROR("HOME", "USB drive for %s is not connected", romArg.c_str());
        romPath = romArg;
    }
    TicoConfig::SetSlug(slug);
    g_titleArg = titleArg;
    LOG_INFO("HOME", "Console slug: %s, ROM: %s", slug.c_str(), romPath.c_str());
    TicoConfig::MakeDirs(TicoConfig::SavesPath());
    TicoConfig::MakeDirs(TicoConfig::StatesPath());
    TicoConfig::MakeDirs(TicoConfig::SystemPath());

    // this game's own settings (Settings > This Game), if it has them, over the core's
    if (!woplay_host::active()) OverlayConfig::SetGame(romPath);
    g_core = std::make_unique<TicoCore>();
    g_core->EnsureConfigLoaded();
    ApplySettingsToCore();
    g_core->SetAudioCallbacks(AudioSampleCallback, AudioSampleBatchCallback, AudioFlushCallback);
    g_core->SetVideoCallback(VideoCallback);

    const size_t lastSlash = romPath.find_last_of("/\\");
    const std::string filename = lastSlash != std::string::npos ? romPath.substr(lastSlash + 1) : romPath;
    // Prefer the launcher-supplied title; fall back to the rom filename.
    std::string cleanTitle = titleArg.empty() ? TicoUtils::GetCleanTitle(filename) : titleArg;
    if (cleanTitle.empty())
        cleanTitle = filename;
    OverlayUI::SetGameTitle(cleanTitle);
    OverlayUI::SetLibraryMode(false);

    if (!g_core->LoadGame(romPath))
    {
        LOG_ERROR("HOME", "Failed to load ROM: %s", romPath.c_str());
        if (g_standalone)
        {
            ShowLibrary();
            OverlayUI::ShowToast(SwitchFrontend::OverlayTranslation::tr("emulator_load_game_failed"),
                                 OverlayUI::ToastCorner::TopRight);
        }
        return;
    }
    if (woplay_host::active()) woplay_host::beginGame();
    g_pacedFps = 0.0;
    ResetFramePacing();
    g_offerResume = true;
    if (g_core->ConsumeCheatsRecovered())
    {
        if (woplay_host::active()) CoreToast(CoreText("emulator_cheats_recovered"));
        else OverlayUI::ShowToast(SwitchFrontend::OverlayTranslation::tr("emulator_cheats_recovered"),
                                  OverlayUI::ToastCorner::TopRight);
    }
}

// Back to the library: the core unloads (saving the game and its clock).
static void ShowLibrary()
{
    if (g_core)
    {
        AutoSaveState();
        TicoVulkan::WaitIdle();
        g_core.reset();
        TicoCore::StopRumble();
    }
    StopFastForward();
    OverlayUI::SetGameTitle(WOPLAY_CORE_NAME);
    OverlayConfig::SetGame(std::string()); // the library has no game settings
    OverlayUI::SetLibraryMode(true);
    if (g_menuOpen)
        CloseMenu();
    OpenMenu();
}

#ifdef WOPLAY_SHARED_NETPLAY
static uint16_t netplayButtons=0;

static void ReadNetplayInput(SDL_GameController* pad){
    const auto held=localplay::mapped(0,pad,pad?SwitchButtonsHeld(pad):0);
    const auto& def=hotkeyDefinitions[Menu];
    const auto binding=woplay_host::option(def.key,def.fallback);
    auto menu=ReadHotkey(binding,localplay::single(localplay::style(pad))?0:held);
    if(!menu.down&&def.keyboard&&gbastation::input_binding::includesChord(binding,def.fallback))
        menu=ReadHotkey(def.keyboard,held);
    if((menu.down&&!hotkeyHeld[Menu])||localplay::menuRequested(pad))netplay::toggleMenu();
    hotkeyHeld[Menu]=menu.down;
    netplayButtons=0;
    if(netplay::menuVisible()){
        if(pad)FeedMenu(pad);
        FeedMenuTouch();
        return;
    }
    for(const auto& mapping:kButtonMappings){
        const auto key=woplay_host::option(mapping.key,mapping.fallback);
        if(MappingHeld(key,held&~menu.pad,true,nullptr,&menu.keys))
            netplayButtons|=uint16_t(1u<<mapping.retroId);
    }
    if(g_waitGameInput){
        if(!netplayButtons&&!menu.down)g_waitGameInput=false;
        netplayButtons=0;
    }
}
#endif

void HandleInput()
{
    SDL_GameController *controllers[TicoInputPorts] = {};
    int numControllers = 0;

#ifdef WOPLAY_LOCAL_PADS
    if(localplay::refreshRequested())g_controllersDirty=true;
#endif
    if (g_controllersDirty)
    {
        RefreshControllers();
    }

#ifdef WOPLAY_LOCAL_PADS
    localplay::tick(g_controllers);
#endif
    for (size_t i = 0; i < std::min<size_t>(TicoInputPorts,g_controllers.size()); ++i)
    {
        controllers[numControllers++] = g_controllers[i];
    }

#ifdef WOPLAY_HOST
#ifdef WOPLAY_GBA_LINK
    if(linkplay::active())return;
#endif
#ifdef WOPLAY_SHARED_NETPLAY
    switch(localplay::take()){
    case localplay::Action::Network: if(g_core)netplay::open(*g_core); break;
    case localplay::Action::Start: CloseMenu(); return;
    case localplay::Action::Stop: localplay::reset(); CloseMenu(); return;
    default:break;
    }
    if(localplay::visible()){
        OpenMenu();
        if(g_core)g_core->ClearInputs();
        FeedMenuTouch();
        return;
    }
    if(localplay::assigned()){
        numControllers=localplay::count();
        for(int i=0;i<numControllers;++i)controllers[i]=localplay::controller(i);
    }
    if(netplay::active()){
        ReadNetplayInput(numControllers?controllers[0]:nullptr);
        return;
    }
#endif
#endif
    RunMenuAction();
    if (!g_running)
        return;

    if (!g_pendingLaunch.empty())
    {
        const std::string path = g_pendingLaunch;
        g_pendingLaunch.clear();
        CloseMenu();
        StartGame(LibrarySlugFor(path), path, std::string());
        return;
    }

    SDL_GameController *pad = numControllers > 0 ? controllers[0] : nullptr;
    uint32_t hotkeyButtons=0;
    std::vector<std::string> hotkeyKeys;
#ifdef WOPLAY_HOST
    auto hostButtons=pad?SwitchButtonsHeld(pad):0;
#ifdef WOPLAY_LOCAL_PADS
    if(localplay::menuRequested(pad)){
        if(g_menuOpen)CloseMenu();else OpenMenu();
        return;
    }
    if(localplay::single(localplay::style(pad)))hostButtons=0;
#endif
    if(woplay_host::active()&&!UpdateWoPlayHotkeys(hostButtons,hotkeyButtons,hotkeyKeys))return;
#endif
    if (!woplay_host::active() && pad && g_overlayReady)
    {
        // Guide, or Plus+Minus, opens the menu and closes it again.
        const bool start = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_START);
        const bool select = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_BACK);
        const bool guide = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_GUIDE);
        const bool toggle = guide || (start && select);
        // the library stays open while no game runs
        if (toggle && !g_toggleHeld && g_core)
        {
            if (g_menuOpen)
                CloseMenu();
            else
                OpenMenu();
        }
        g_toggleHeld = toggle;
        if (toggle && g_core)
        {
            g_core->ClearInputs();
            return;
        }
    }
    if (g_menuOpen)
    {
        if (pad)
            FeedMenu(pad);
        FeedMenuTouch();
        return;
    }

    if (g_core)
    {
        g_core->ClearInputs();

        // Player 1's fast-forward hotkey: its Switch button is not mapped.
        const uint32_t ffButton = woplay_host::active()?hotkeyButtons:UpdateFastForward(pad);
        const bool analogDpad = OverlayConfig::GetConfigValue("analog_dpad", "enabled") != "disabled";

#if defined(WOPLAY_SNES9X) || defined(WOPLAY_SATURN)
        constexpr int keyboardPorts = TicoInputPorts;
#elif defined(WOPLAY_FCEUMM) || defined(WOPLAY_GENESIS)
        constexpr int keyboardPorts = 2;
#else
        constexpr int keyboardPorts = 1;
#endif
        for (int p=0; p<std::max(woplay_host::active()?keyboardPorts:0,numControllers); ++p)
        {
            SDL_GameController *controller=p<numControllers?controllers[p]:nullptr;
#ifdef WOPLAY_SHARED_NETPLAY
            if(localplay::assigned()&&p>=numControllers)continue;
#endif
            if(!controller && p>=keyboardPorts)continue;
            uint32_t held=controller?SwitchButtonsHeld(controller):0;
#if defined(__ANDROID__) || defined(WOPLAY_EMBEDDED_IOS)
            if (p == 0) held |= TouchButtonsHeld();
#endif
#ifdef WOPLAY_LOCAL_PADS
            held=localplay::mapped(p,controller,held);
            const bool allowKeyboard=localplay::assigned()?localplay::keyboard(p):p<keyboardPorts;
#else
            const bool allowKeyboard=p<keyboardPorts;
#endif
            if (analogDpad && controller)
            {
                const auto directions=p==0?held&~ffButton:held;
                if (directions&SwitchBit(SwitchButton::LStickUp)) held |= SwitchBit(SwitchButton::Up);
                if (directions&SwitchBit(SwitchButton::LStickDown)) held |= SwitchBit(SwitchButton::Down);
                if (directions&SwitchBit(SwitchButton::LStickLeft)) held |= SwitchBit(SwitchButton::Left);
                if (directions&SwitchBit(SwitchButton::LStickRight)) held |= SwitchBit(SwitchButton::Right);
            }

#ifdef WOPLAY_PSP
            if (p != 0) continue;
#endif
#if defined(WOPLAY_PSP) || defined(WOPLAY_SATURN) || defined(WOPLAY_SNES9X)
            for (unsigned axis=0;axis<2;++axis) {
                int16_t value = controller ? SDL_GameControllerGetAxis(controller,
                    axis == 0 ? SDL_CONTROLLER_AXIS_LEFTX : SDL_CONTROLLER_AXIS_LEFTY) : 0;
#ifdef WOPLAY_PSP
                const auto directionHeld = [&](const char* key, const char* fallback) {
                    return MappingHeld(OverlayConfig::GetConfigValue(key,fallback),held & ~ffButton,true,nullptr,&hotkeyKeys);
                };
                const bool minus = axis == 0 ? directionHeld("map_analog_left","Key:A") : directionHeld("map_analog_up","Key:W");
                const bool plus = axis == 0 ? directionHeld("map_analog_right","Key:D") : directionHeld("map_analog_down","Key:S");
                if (minus || plus) value = int16_t((int(plus) - int(minus))*32767);
#endif
                g_core->SetAnalogState(p,0,axis,value);
            }
#endif
            if(p==0)held&=~ffButton;

            // Controls > Button mapping: each GBA button on its Switch button.
            for (const ButtonMapping &mapping : kButtonMappings)
            {
                const char* key=mapping.key;
#if defined(WOPLAY_FCEUMM) || defined(WOPLAY_SNES9X) || defined(WOPLAY_SATURN) || defined(WOPLAY_GENESIS)
                const std::string playerKey = p ? "p" + std::to_string(p+1) + "_" + key : key;
                key = playerKey.c_str();
#endif
                const auto binding = OverlayConfig::GetConfigValue(key,mapping.fallback);
                const bool pressed=MappingHeld(binding,
                    held,allowKeyboard,nullptr,&hotkeyKeys);
                g_core->SetInputState(p,mapping.retroId,pressed);
#ifdef WOPLAY_SATURN
                if (controller && (mapping.retroId == RETRO_DEVICE_ID_JOYPAD_L2 || mapping.retroId == RETRO_DEVICE_ID_JOYPAD_R2)) {
                    // Preserve partial travel for a mapped physical trigger. A digital binding uses full travel.
                    int16_t pressure = 0;
                    for (const auto button : {SwitchButton::ZL, SwitchButton::ZR}) {
                        if (p == 0 && (ffButton & SwitchBit(button))) continue;
                        const bool left = button == SwitchButton::ZL;
                        if (gbastation::input_binding::includesChord(binding, left ? "ZL" : "ZR"))
                            pressure = std::max(pressure, SDL_GameControllerGetAxis(controller,
                                left ? SDL_CONTROLLER_AXIS_TRIGGERLEFT : SDL_CONTROLLER_AXIS_TRIGGERRIGHT));
                    }
                    g_core->SetAnalogState(p,RETRO_DEVICE_INDEX_ANALOG_BUTTON,mapping.retroId,pressure);
                }
#endif
#ifdef WOPLAY_HOST
                if(woplay_host::active()&&p==0&&rapidEnabled){
                    const auto action=std::find(rapidActions.begin(),rapidActions.end(),mapping.retroId);
                    if(action!=rapidActions.end())rapidTargets[action-rapidActions.begin()]=pressed;
                }
#endif
            }
        }
    }
}

void Render()
{
    static int frameCount = 0;
    frameCount++;

    if (frameCount <= 3)
    {
        LOG_DEBUG("RENDER", "Frame %d: Render starting", frameCount);
    }

#ifdef WOPLAY_SHARED_NETPLAY
    if(netplay::active()){
        netplay::poll();
        if(netplay::menuVisible())OpenMenu();
        else CloseMenu();
    }
#endif

#ifdef __SWITCH__
    UpdateScreenMode();
#endif

    // Waits for this frame slot's previous submission, so everything below
    // may reuse per-frame resources. A skipped frame (swapchain being
    // recreated) still runs the core so emulation keeps its pace.
    VkCommandBuffer cmd = TicoVulkan::BeginFrame();

#ifdef __SWITCH__
    ImGuiIO &io = ImGui::GetIO();
    int logW, logH;
    GetDisplayResolution(logW, logH);
    io.DisplaySize = ImVec2((float)logW, (float)logH);
    io.DeltaTime = 1.0f / 60.0f;
#else
    ImGui_ImplSDL2_NewFrame();
    int logW, logH;
    GetDisplayResolution(logW, logH);
    ImGui::GetIO().DisplaySize = ImVec2((float)logW, (float)logH);
    ImGui::GetIO().DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
#endif
    bool rewindVisible = false, rewindActive = false;
#ifdef WOPLAY_HOST
    rewindVisible = g_rewindHud.active();
    rewindActive = rewinding;
#endif
    #if defined(WOPLAY_HOST) && defined(WOPLAY_GBA_LINK)
    if(linkplay::active()){
        woplay_menu::input(linkplay::menuController(g_controllers));
        FeedMenuTouch();
    }else
#endif
    if (woplay_host::active() && (g_menuOpen || rewindVisible)) {
#ifdef WOPLAY_LOCAL_PADS
        woplay_menu::input(localplay::navigator(g_controllers));
#else
        const auto pad = std::find_if(std::begin(g_controllers),std::end(g_controllers),
                                      [](const auto* controller) { return controller != nullptr; });
        woplay_menu::input(pad == std::end(g_controllers) ? nullptr : *pad);
#endif
    }
#ifdef WOPLAY_HOST
    if(woplay_host::active())gbastation::input::reserveGamepadX();
#endif
    ImGui::NewFrame();

#ifdef WOPLAY_HOST
    if(woplay_host::active())woplay_menu::beginEffectFrame();
#endif
#if defined(WOPLAY_HOST) && defined(WOPLAY_GBA_LINK)
    if(linkplay::active()&&g_core){
        if(!linkplay::playing()){
            auto size=ImGui::GetIO().DisplaySize;
            DrawGame(cmd,ImGui::GetBackgroundDrawList(),size);
        }
        linkplay::draw(*g_core,g_controllers,cmd,[](const int16_t* data,size_t count,unsigned rate){
            g_audio.SetCoreSampleRate(rate);
            g_audio.PushSamples(data,count);
        });
        if(linkplay::playing())woplay_host::frame();
        if(linkplay::finished())g_running=false;
        ImGui::Render();
        if(cmd) {
            auto* data = ImGui::GetDrawData();
            woplay_menu::prepareEffects(cmd,*data);
            TicoVulkan::EndFrame(data);
        }
        return;
    }
#endif
    int w, h;
    GetDisplayResolution(w, h);
    ImVec2 displaySize((float)w, (float)h);
    int emulatedFrames=0;

#ifdef WOPLAY_HOST
#ifdef WOPLAY_SHARED_NETPLAY
    if(g_core&&netplay::active()) {
        if(g_menuOpen)ResetFramePacing();
        else emulatedFrames=netplay::advance(FramesToEmulate(),netplayButtons);
    } else
#endif
    if(g_core&&rewindVisible) {
        ResetFramePacing();
        g_core->Idle();
    } else if(g_core&&!g_menuOpen&&woplay_host::active()&&rewinding){
        ResetFramePacing();
        const auto now=InputClock::now();
        if(now>=nextRewindStep){
            g_core->RewindStep();
            const auto prefs=woplay_host::rewindSettings();
            const auto count=g_core->RewindCount();
            const double seconds=count?g_core->RewindSeconds(count-1):prefs.intervalMs*.001;
            nextRewindStep=now+std::chrono::milliseconds(std::max(12,int(1000*seconds/prefs.speed)));
        }
    }
    else
#endif
    if (g_core && !g_menuOpen)
    {
        if (frameCount <= 3)
            LOG_DEBUG("RENDER", "Frame %d: Calling RunFrame", frameCount);
        emulatedFrames=FramesToEmulate();
        const auto speed=g_audio.IsFastForwarding()?OverlayConfig::GetConfigValue("fast_forward_speed","200"):"100";
#ifdef WOPLAY_PSP
        const int volume=g_audio.IsFastForwarding()?std::atoi(woplay_host::option("fast_forward_volume","100").c_str()):100;
        g_audio.SetFastVolume(volume);
        const bool audible=g_audio.IsFastForwarding() && volume>0;
#else
        const bool audible=g_audio.IsFastForwarding()&&speed!="unlimited"&&
            OverlayConfig::GetConfigValue("fast_forward_audio","enabled")=="enabled";
#endif
#ifdef WOPLAY_GBA_LINK
        const bool preserve=audible&&
            OverlayConfig::GetConfigValue("fast_forward_music","disabled")=="enabled";
#endif
        for(int frames=emulatedFrames;frames>0;--frames)
        {
            if(g_audio.IsFastForwarding()){
                const double rate=audible?(speed=="unlimited"?4.0:std::clamp(std::atoi(speed.c_str()),100,400)/100.0):1.0;
#ifdef WOPLAY_GBA_LINK
                g_audio.PrepareFastAudio(audible,preserve,rate,g_core->GetSampleRate(),g_core->memoryMaps());
#else
                g_audio.SetFastAudio(audible,g_core->GetSampleRate()*rate);
#endif
            }
#ifdef WOPLAY_HOST
            if(woplay_host::active())ApplyRapidFire();
#endif
            g_core->RunFrame();
        }
#ifdef WOPLAY_HOST
        if(woplay_host::active()&&rewindAvailable){
            const auto prefs=woplay_host::rewindSettings();
            g_core->RecordRewind(g_lastFrame,prefs.intervalMs,prefs.maximum);
        }
#endif
        if (g_offerResume)
            OfferResume();
    }
    else if (g_core)
    {
        ResetFramePacing();
        // paused in the menu: keep the RetroAchievements session alive
        g_core->Idle();
    }

    ApplyShaderPreset();
    const auto gameFrame = DrawGame(cmd, ImGui::GetBackgroundDrawList(), displaySize);
    if(!rewindVisible)UpdateHud(ImGui::GetIO().DeltaTime,emulatedFrames,rewindActive);
    if (woplay_host::active()) {
#ifdef WOPLAY_SHARED_NETPLAY
        const auto roomPage=localplay::visible()?std::optional(localplay::page()):netplay::menuVisible()?std::optional(netplay::subpage()):std::nullopt;
#endif
        woplay_menu::draw(g_core.get(),gameFrame,[gameFrame](ImVec2 point) {
            if(g_lastFrame.data.empty()||!g_lastFrame.width||!g_lastFrame.height||gameFrame.z<=0||gameFrame.w<=0)
                return 0.F;
            const auto u=(point.x-gameFrame.x)/gameFrame.z,v=(point.y-gameFrame.y)/gameFrame.w;
            if(u<0||v<0||u>=1||v>=1)return 0.F;
            std::uint8_t color[4];
            g_lastFrame.pixel(std::min(g_lastFrame.width-1,unsigned(u*g_lastFrame.width)),
                              std::min(g_lastFrame.height-1,unsigned(v*g_lastFrame.height)),color);
            static const auto linear=[]{
                std::array<float,256> table{};
                for(unsigned i=0;i<table.size();++i){
                    const auto code=i/255.F;
                    table[i]=code<=.04045F?code/12.92F:std::pow((code+.055F)/1.055F,2.4F);
                }
                return table;
            }();
            return .2126F*linear[color[0]]+.7152F*linear[color[1]]+.0722F*linear[color[2]];
        }
#ifdef WOPLAY_SHARED_NETPLAY
        ,roomPage?&*roomPage:nullptr
#endif
        );
        if(g_core&&g_core->CanUndoLoadState()&&!g_menuOpen&&!rewindVisible)
            woplay_menu::drawLoadUndoHint(std::chrono::duration<float>(g_loadUndoUntil-FrameClock::now()).count());
    }
    else {
        ImGuiOverlay::Draw(g_core.get(), displaySize.x, displaySize.y, ImGui::GetIO().DeltaTime);
    }

#ifdef WOPLAY_HOST
    if(rewindVisible){
        auto decision=RewindHud::Result::Cancel;
        if(g_core)woplay_menu::drawGlassOverlay([&]{
            decision=g_rewindHud.draw(*g_core,g_lastFrame,woplay_menu::menuFonts(),displaySize,cmd,
                                     woplay_host::rewindSettings().speed);
        });
        if(decision!=RewindHud::Result::None){
            if(decision==RewindHud::Result::Accept&&g_core&&g_rewindHud.selected()<g_core->RewindCount()){
                const auto selected=g_rewindHud.selected();
                const auto seconds=g_core->RewindSeconds(selected);
                if(g_core->RestoreRewind(selected)) LOG_INFO("REWIND","Restored %.2f seconds",seconds);
                else CoreToast(CoreText("无法恢复所选的倒带记录"));
            } else LOG_INFO("REWIND","Preview closed without changing game state");
            g_rewindHud.close();
            g_audio.Flush();
            g_waitGameInput=true;
            woplay_menu::input(nullptr);
        }
    }
#endif

#ifdef WOPLAY_PSP
    // Libretro messages share the session UI queue with save/load notifications.
    if (woplay_host::active() && g_core && g_core->GetOSDFrames() > 0)
    {
        const std::string message = g_core->GetOSDMessage();
        g_core->ShowOSD({}, 0);
        if (!message.empty()) CoreToast(message);
    }
    else
#endif
    if (g_core && g_core->GetOSDFrames() > 0)
    {
        ImDrawList *fg = ImGui::GetForegroundDrawList();
        const float marginX = 24.0f;
        const float marginY = 16.0f;
        const float padX = 16.0f;
        const float padY = 8.0f;
        const float rounding = 14.0f;
        
        int frames = g_core->GetOSDFrames();
        float alpha = 1.0f;
        if (frames < 30) alpha = frames / 30.0f;
        
        std::string msg = g_core->GetOSDMessage();
        ImVec2 textSize = ImGui::CalcTextSize(msg.c_str());
        
        float pillW = textSize.x + padX * 2;
        float pillH = textSize.y + padY * 2;
        float pillX = marginX;
        float pillY = marginY;
        
        ImU32 bgCol = IM_COL32(0, 0, 0, (int)(alpha * 153));
        fg->AddRectFilled(ImVec2(pillX, pillY), ImVec2(pillX + pillW, pillY + pillH), bgCol, rounding);
        
        ImU32 textCol = IM_COL32(255, 255, 255, (int)(alpha * 240));
        fg->AddText(ImVec2(pillX + padX, pillY + padY), textCol, msg.c_str());
        
        g_core->DecrementOSD();
    }

    ImGui::Render();
    if (cmd) {
        auto* frame = ImGui::GetDrawData();
        if (woplay_host::active()) woplay_menu::prepareEffects(cmd,*frame);
        TicoVulkan::EndFrame(frame);
    }
}

//==============================================================================
// Main
//==============================================================================

#ifdef WOPLAY_IOS_FRAMEWORK
extern "C" __attribute__((visibility("default"))) int woplay_core_run_v1(int argc, char **argv)
#elif defined(WOPLAY_EMBEDDED_IOS)
extern "C" int woplay_mgba_main(int argc, char **argv)
#elif defined(WOPLAY_POSIX_MODULE)
extern "C" __attribute__((visibility("default"))) int woplay_core_run_v1(int argc, char **argv)
#else
int main(int argc, char *argv[])
#endif
{
#ifdef WOPLAY_EMBEDDED_IOS
    g_menuOpen = g_toggleHeld = g_waitGameInput = g_woplayAutoSaved = false;
    g_ffHotkeyHeld = g_ffLatched = g_loadUndoHeld = g_loadUndoReleased = false;
    g_navHeldPrev = g_navRepeatFrames = 0;
    g_loadUndoUntil = g_loadUndoTap = {};
    g_activePreset = "\x01";
    g_lastFrame = {};
    g_lastFrameTick = {};
    g_frameAccum = 0;
    hotkeyHeld = {};
    lastHotkeyBindings = {};
    rewindLatched = rewinding = rapidLatched = rapidEnabled = false;
    touchFingers.clear();
    backgrounded = false;
    g_window = nullptr;
    g_audioDevice = 0;
#endif
#ifdef __ANDROID__
    const char* storage = SDL_AndroidGetInternalStoragePath();
    if (!storage || setenv("WOPLAY_DATA_ROOT", (std::string(storage) + "/WoPlay").c_str(), 1) != 0)
        return 2;
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
#endif
    std::setlocale(LC_ALL, "");
#ifdef WOPLAY_HOST
    try {
#if defined(WOPLAY_EMBEDDED_IOS) || !defined(WOPLAY_GBA_LINK)
        if (!woplay_host::initialize(argc, argv)) return 2;
#else
        woplay_host::initialize(argc, argv);
#endif
    } catch (const std::exception& error) {
        std::fprintf(stderr, "WoPlay startup: %s\n", error.what());
        woplay_host::finish(error.what());
        return 2;
    }
#endif
    tico::UseShaderCacheDir(woplay_host::active() ? woplay_host::directory("cache") + "/mesa"
                                                  : "sdmc:/tico/system/" WOPLAY_CORE_ID "/cache/mesa");
    Logger::Instance().ResetLogFile();

    g_running = true;
    g_controllersDirty = true;

#ifdef __SWITCH__
    LOG_INFO("HOME", "Calling appletLockExit...");
    appletLockExit();
    LOG_INFO("HOME", "Calling romfsInit...");
    Result romfsRc = romfsInit();
    if (R_FAILED(romfsRc))
    {
        LOG_WARN("HOME", "romfsInit failed: 0x%x", romfsRc);
    }
    else
    {
        LOG_INFO("HOME", "romfsInit succeeded");
    }

    LOG_INFO("HOME", "Calling nwindowSetDimensions...");
    nwindowSetDimensions(nwindowGetDefault(), 1920, 1080);
    LOG_INFO("HOME", "Switch pre-init complete (romfs, nwindow)");

    if (R_SUCCEEDED(socketInitializeDefault()))
    {
        LOG_INFO("HOME", "socketInitializeDefault succeeded");
    }
    else
    {
        LOG_ERROR("HOME", "socketInitializeDefault failed");
    }

    // USB drives mount in the background while the rest starts
    UsbStorage::Init();
#endif

    LOG_INFO("HOME", WOPLAY_CORE_NAME " starting (slug: %s)...", TicoConfig::CURRENT_SLUG.c_str());

    LOG_INFO("HOME", "Calling InitWindow...");
    if (!InitWindow())
    {
        LOG_ERROR("HOME", "Failed to initialize window");
        Logger::Instance().CloseLogFile();
        woplay_host::finish("Window initialization failed");
        return 1;
    }
    LOG_INFO("HOME", "InitWindow succeeded");

#ifdef __SWITCH__
    PinCurrentThreadToCore(2, "main/render");
#endif

    LOG_INFO("HOME", "Calling InitImGui...");
    if (!InitImGui())
    {
        LOG_ERROR("HOME", "Failed to initialize ImGui");
        CleanupWindow();
        Logger::Instance().CloseLogFile();
        woplay_host::finish("Vulkan or UI initialization failed");
        return 1;
    }
    LOG_INFO("HOME", "InitImGui succeeded");

    g_chain = std::make_unique<TicoShaderChain>();
    if (!g_chain->Init())
    {
        LOG_ERROR("HOME", "Shader chain initialization failed");
        g_chain.reset();
    }
#ifdef __SWITCH__
    g_lastOperationMode = 255;
#endif

    if (!woplay_host::active()) {
        OverlayConfig::ReloadConfig();
        MigrateShaderSetting();
    }

    if (!g_audio.Init(g_audioDevice))
    {
        LOG_WARN("HOME", "TicoAudio init failed");
    }

    g_overlayReady = woplay_host::active() ? woplay_menu::initialize(ApplySettingsToCore) : ImGuiOverlay::Init();
    std::string woplayError;
    if (woplay_host::active() && !g_overlayReady) {
        woplayError = "WoPlay menu initialization failed";
        g_running = false;
    }
    if (!woplay_host::active()) {
    // Save/Load State show each slot's picture and when it was saved.
    static std::array<ImTextureID, 6> slotPictures{};
    OverlayUI::SetSlotPreviewCallback([](int slot) {
        OverlayUI::SlotPreview preview;
        if (slot < 1 || slot > (int)slotPictures.size() || !g_core)
            return preview;
        ImTextureID &picture = slotPictures[slot - 1];
        TicoVulkan::DestroyTexture(picture); // the slot may have been saved again
        picture = ImTextureID_Invalid;
        const std::string path = StatePath(slot - 1);
        struct stat st;
        if (stat(path.c_str(), &st) != 0)
            return preview;
        char when[32];
        std::strftime(when, sizeof(when), "%Y-%m-%d %H:%M", std::localtime(&st.st_mtime));
        preview.saved_at = when;
        int w = 0, h = 0, channels = 0;
        if (unsigned char *rgba = stbi_load((path + ".png").c_str(), &w, &h, &channels, 4))
        {
            picture = TicoVulkan::CreateTextureRGBA(rgba, w, h);
            stbi_image_free(rgba);
        }
        preview.texture = (unsigned long long)picture;
        if (g_core->GetAspectRatio() > 0.1f)
            preview.aspect = g_core->GetAspectRatio();
        return preview;
    });
    // Cheats from the game's .cheats file; the menu hides them in hardcore.
    OverlayUI::SetCheatCallbacks(
        [] {
            std::vector<OverlayUI::CheatMenuEntry> entries;
            if (!g_core)
                return entries;
            const auto &cheats = g_core->GetCheats();
            for (size_t i = 0; i < cheats.size(); ++i)
                entries.push_back({cheats[i].name, cheats[i].enabled, true, (int)i, false});
            return entries;
        },
        [](int index) {
            if (!g_core || index < 0)
                return false;
            g_core->ToggleCheat((size_t)index);
            return true;
        });
    OverlayUI::SetSlotOccupiedCallback([](int slot) {
        struct stat st;
        return g_core && slot >= 1 && stat(StatePath(slot - 1).c_str(), &st) == 0;
    });
        OverlayUI::ReloadSettings();
    }
    RegisterShaderMenu();

    // tico launches with argv[1] = console slug, argv[2] = ROM path,
    // argv[3] = title. Without a ROM (e.g. from the homebrew menu) the library
    // lists the ROM folders instead.
    if (woplay_host::active()) {
        if (g_running && woplay_host::launchingGame()) {
            StartGame(woplay_host::platform(), woplay_host::rom(), woplay_host::title());
            if (!g_core || !g_core->IsGameLoaded()) {
                g_running = false;
                woplayError = "ROM load failed";
            }
        } else if (g_running) g_menuOpen = true;
    } else if (argc >= 3 && strchr(argv[1], '/'))
    {
        // tico before {slug} in the launch line: argv[1] = ROM, argv[2] = title
        StartGame(SlugForRom(argv[1]), argv[1], argv[2] ? argv[2] : "");
    }
    else if (argc >= 3)
    {
        StartGame(argv[1], argv[2], argc >= 4 && argv[3] ? argv[3] : "");
    }
    else if (argc == 2)
    {
        // a single argument is the ROM path
        StartGame(SlugForRom(argv[1]), argv[1], std::string());
    }
    else
    {
        g_standalone = true;
        RegisterLibrary();
        ShowLibrary();
    }

    // Vsync limits presentation. The core uses its own clock across refresh rates.
    bool lastFastForward = false;

#if defined(WOPLAY_EMBEDDED_IOS) && TARGET_OS_SIMULATOR
    const bool smoke = std::getenv("WOPLAY_SMOKE_ROM") != nullptr;
    unsigned smokeFrame = 0;
#endif
    while (g_running)
    {
#ifdef __SWITCH__
        if (!appletMainLoop())
        {
            LOG_INFO("HOME", "appletMainLoop returned false, exiting main loop");
            g_running = false;
            break;
        }
#endif

        bool fastForward = FastForwardUncapped();
        if (fastForward != lastFastForward)
        {
            TicoVulkan::SetVsync(!fastForward);
            lastFastForward = fastForward;
        }

        ProcessEvents();
#ifdef WOPLAY_EMBEDDED_IOS
        if (backgrounded) { SDL_Delay(25); continue; }
#endif
        HandleInput();
        if(g_running)Render();
#if defined(WOPLAY_EMBEDDED_IOS) && TARGET_OS_SIMULATOR
        if (smoke && !g_lastFrame.data.empty()) {
            ++smokeFrame;
            if (smokeFrame == 8) {
                SDL_Event pause{};
                pause.type = SDL_FINGERDOWN;
                pause.tfinger.x = .5f;
                pause.tfinger.y = .075f;
                SDL_PushEvent(&pause);
            }
            if (smokeFrame == 25 || smokeFrame == 30) {
                try {
                    if (!g_menuOpen) throw std::runtime_error("Touch pause did not open the core menu");
                    if (smokeFrame == 25) woplay_menu::checkIosMenu();
                    else {
                        if (!g_chain || g_chain->PresetPath() != woplay_host::configuredShaderPath())
                            throw std::runtime_error("Configured shader did not reach the renderer");
                        RunWoPlayState({woplay_host::StateOperation::Load,woplay_host::StateGroup::Manual,1});
                        if (g_menuOpen) throw std::runtime_error("Could not resume saved game");
                        g_running = false;
                    }
                } catch (const std::exception& error) {
                    woplayError = error.what();
                    std::fprintf(stderr,"iOS menu test: %s\n",error.what());
                    g_running = false;
                }
            }
        }
#endif
    }

    LOG_INFO("HOME", "Starting cleanup...");
#ifdef WOPLAY_SHARED_NETPLAY
    if(!netplay::close()){
        g_woplayAutoSaved=true;
        woplayError="Could not restore the guest's local state";
    }
#endif
#if defined(WOPLAY_HOST) && defined(WOPLAY_GBA_LINK)
    if(linkplay::playing())g_woplayAutoSaved=true;
    TicoVulkan::WaitIdle();
    if(!linkplay::shutdown())woplayError="Could not write multiplayer cartridge saves";
#endif
    if (!g_woplayAutoSaved) {
        const bool hostedGame = woplay_host::active() && g_core && g_core->IsGameLoaded();
        const bool saved = !hostedGame || g_core->SavePersistent();
        const bool resumeSaved = AutoSaveState();
        if (hostedGame && (!saved || !resumeSaved) && woplayError.empty())
            woplayError = "Could not save game data on exit";
    }
    TicoVulkan::WaitIdle();
#ifdef WOPLAY_HOST
    g_rewindHud.close();
#endif
#ifdef WOPLAY_LOCAL_PADS
    localplay::reset();
#endif
    if (woplay_host::active()) woplay_menu::shutdown();
    OverlayUI::SetSlotOccupiedCallback(nullptr);
    OverlayUI::SetSlotPreviewCallback(nullptr);
    OverlayUI::SetCheatCallbacks(nullptr, nullptr);
    OverlayUI::SetShaderCallbacks({});
    OverlayUI::SetLibraryCallbacks({});
    OverlayUI::SetLibraryFolderCallbacks({});
    if (!woplay_host::active()) ImGuiOverlay::Shutdown();
    g_core.reset();
    TicoCore::StopRumble();



    g_audio.Shutdown();
    if (!TicoConfig::USE_SDLQUEUEAUDIO)
    {
        Mix_CloseAudio();
    }

    CleanupWindow();
    if (woplay_host::active()) woplay_host::finish(woplayError);

#ifdef __SWITCH__
    UsbStorage::Shutdown(); // flush and unmount before tico takes over again
    socketExit();
    romfsExit();
    appletUnlockExit();
#endif

    LOG_INFO("HOME", "Clean exit");
    Logger::Instance().CloseLogFile();

    return woplayError.empty() ? 0 : 1;
}
