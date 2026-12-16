/// @file TicoCore.h
/// @brief Simplified libretro frontend for mgba with tico overlay
#pragma once
#include "TicoMusicEvent.h"
#ifdef WOPLAY_PSP
#include <future>
#endif

#ifdef WOPLAY_SATURN
inline constexpr unsigned TicoInputPorts = 12;
#elif defined(WOPLAY_SNES9X)
inline constexpr unsigned TicoInputPorts = 5;
#elif defined(WOPLAY_PSP)
inline constexpr unsigned TicoInputPorts = 1;
#else
inline constexpr unsigned TicoInputPorts = 4;
#endif

#include <string>
#include <map>
#include <cstdint>
#include <SDL.h>
#include <SDL_mixer.h>
#include <vector>
#include "libretro.h"
#include "imgui.h"

#ifdef __SWITCH__
#include <switch.h>
#endif

#include <mutex>
#include <condition_variable>
#include <functional>
#include <deque>

struct rc_client_t;

struct TicoMemoryMap {
    uint32_t start;
    uint32_t length;
    uint8_t* ptr;
};

/// @brief Alert position for RA notifications
enum class RAAlertPosition {
    TopLeft = 0,
    TopRight,
    BottomLeft,
    BottomRight
};

/// @brief RA notification for the overlay
struct RANotification {
    std::string title;
    std::string description;
    std::string badge_name;     // badge identifier or "ra_icon" for session start
    ImTextureID textureId = ImTextureID_Invalid; // badge texture
    float timer = 0.0f;
    float duration = 4.0f; // total display time
    float slideIn = 0.4f;  // slide-in duration
    float slideOut = 0.4f; // slide-out duration
};

/// @brief Simplified libretro core wrapper for mgba
class TicoCore
{
public:
    TicoCore();
    ~TicoCore();

    /// @brief Initialize the core
    bool Init();

    /// @brief Stops every controller's vibration (the menu opened, or the
    /// game closes mid-rumble).
    static void StopRumble();

    /// @brief Load a game ROM (N64 ROMs are loaded into memory)
    bool LoadGame(const std::string &path);
    bool GetVariable(const char *key, const char **value);


    /// @brief OSD notification accessors
    const std::string& GetOSDMessage() const { return m_osdMessage; }
    int GetOSDFrames() const { return m_osdFrames; }
    void DecrementOSD() { if (m_osdFrames > 0) m_osdFrames--; }
    void ShowOSD(const std::string &msg, int frames) { m_osdMessage = msg; m_osdFrames = frames; }

    /// @brief Unload current game
    void UnloadGame();
    const std::vector<uint8_t>& romBytes() const {return m_romData;}
    bool IsGBARom() const {return m_romData.size()>0xb2 && m_romData[0xb2]==0x96;}

    /// @brief Run a single frame
    void RunFrame();
    TicoMusicEvent::Result MusicEvent(bool enabled){
        if(!enabled){m_musicEvent={};return {};}
        return m_musicEvent.poll(m_memoryMaps);
    }
    std::vector<uint8_t> CaptureNetplayState() const;
    bool RestoreNetplayState(const std::vector<uint8_t>& state);
    bool CanStartNetplay() const;
    void RunNetplayFrame(uint16_t first, uint16_t second);
    void SetNetplayGuest(bool enabled) { m_netplayGuest=enabled; }

    /// @brief Reset the game
    void Reset();

    /// @brief Pause/Resume
    void Pause();
    void Resume();
    bool IsPaused() const { return m_paused; }
    bool IsGameLoaded() const { return m_gameLoaded; }

    /// @brief Input handling
    void SetInputState(unsigned port, unsigned id, bool pressed);
    void SetAnalogState(unsigned port, unsigned index, unsigned id, int16_t value);
#ifdef WOPLAY_SNES9X
    bool UsingMouse() const { return m_mousePort >= 0; }
#endif
    void ClearInputs();

    /// @brief Video/Audio info
    float GetAspectRatio() const { return m_aspectRatio; }
    int GetFrameWidth() const { return m_frameWidth; }
    int GetFrameHeight() const { return m_frameHeight; }
    double GetFPS() const { return m_fps; }
    double GetSampleRate() const { return m_sampleRate; }

    /// @brief Receives every new software frame from the core
    typedef void (*VideoCallback_t)(const void *data, unsigned width, unsigned height,
                                    size_t pitch, retro_pixel_format format);
    void SetVideoCallback(VideoCallback_t cb) { m_videoCallback = cb; }

    /// @brief Get current game path
    std::string GetGamePath() const { return m_gamePath; }

    /// @brief Cheats from sdmc:/tico/cheats/gba/<game>.cheats (mGBA's format).
    /// Every cheat starts off each launch; toggling only lasts the session.
    struct Cheat {
        std::string name;
        std::vector<std::string> codes;      // code lines
        std::vector<std::string> directives; // "!GSAv1" / "!PARv3" codec hints
        bool enabled = false;
        bool pinned = false;
    };
    const std::vector<Cheat> &GetCheats() const { return m_cheats; }
    void ToggleCheat(size_t index);
    static std::vector<Cheat> ReadCheats(const std::string& path);
    std::string CheatFormatExamples() const;
    void ValidateCheat(Cheat& cheat) const;
    void OpenCheats(const std::string& path);
    void SaveCheats(std::vector<Cheat> entries);
    struct WorkRam {
        std::uint32_t address, bank;
        std::vector<std::uint8_t> bytes;
    };
#if defined(WOPLAY_PSP) || defined(WOPLAY_SATURN)
    static bool ValidDiscCheat(const std::string& code);
#endif
#ifdef WOPLAY_SNES9X
    static bool ValidSnesCheat(const std::string& code);
#endif
#ifdef WOPLAY_FCEUMM
    static bool ValidNesCheat(std::string& code);
#endif
    std::vector<WorkRam> SearchableMemory() const;
    bool WriteSearchMemory(std::uint32_t address, std::uint32_t bank, unsigned width, std::uint32_t value);
    bool SetSearchFreeze(std::uint32_t address, std::uint32_t bank, unsigned width,
                         std::uint32_t value, bool enabled);
    void ClearSearchFreezes() { m_searchFreezes.clear(); }
    std::uint64_t MemoryGame() const { return m_gameLoaded ? m_memoryGame : 0; }
    /// True once if the previous session ended without cleanup while cheats
    /// were on (a freeze or a kill), so the frontend can say why they are off.
    bool ConsumeCheatsRecovered()
    {
        const bool recovered = m_cheatsRecovered;
        m_cheatsRecovered = false;
        return recovered;
    }

    /// @brief Save states
    /// The state goes to `path`, rc_client's achievement progress beside it
    /// (`path` + ".ra"). Loading is refused while hardcore is active.
    bool SavePersistent();
    bool SaveState(const std::string &path);
    bool LoadState(const std::string &path, bool rememberBeforeLoad = false);
    bool CanUndoLoadState() const { return !m_beforeLoad.state.empty(); }
    bool UndoLoadState();
    void DiscardLoadUndo() { m_beforeLoad={}; }
    struct RewindImage {
        std::vector<std::uint8_t> data;
        unsigned width = 0, height = 0;
        std::size_t pitch = 0;
        retro_pixel_format format = RETRO_PIXEL_FORMAT_RGB565;
        void pixel(unsigned x, unsigned y, std::uint8_t* rgba) const;
    };
    void RecordRewind(const RewindImage& image, int intervalMs, int maximum);
    std::size_t RewindCount() const { return m_rewind.size(); }
    static constexpr std::size_t RewindByteLimit = 64 * 1024 * 1024;
    std::size_t RewindBytes() const { return m_rewindBytes; }
    const RewindImage& RewindPreview(std::size_t index) const { return m_rewind.at(index).image; }
    double RewindSeconds(std::size_t index) const;
    bool RestoreRewind(std::size_t index, bool protectCurrent = true);
    bool RewindStep();
    void ClearRewind();

    /// True while rc_client runs the session in hardcore mode. Loading states
    /// (and rewind, cheats, slow motion) must stay unavailable then.
    bool IsHardcoreActive() const;

    /// Hardcore rate-limits pausing so it can't be used to slow the game
    /// down. False while a pause isn't allowed yet; `secondsRemaining` then
    /// says how long until it is. Always true outside hardcore.
    bool CanPause(int &secondsRemaining);

    /// Keeps the RetroAchievements session alive while emulation is paused
    /// (the quick menu is open): pings, server callbacks, badge uploads.
    void Idle();

    /// @brief Core options. LoadConfig reads mgba.jsonc (once); SetOption
    /// changes a libretro variable, which the core re-reads next frame.
    void EnsureConfigLoaded() { LoadConfig(); }
    void SetOption(const std::string &key, const std::string &value);

    /// @brief Audio callback types
    typedef void (*AudioSampleCallback_t)(int16_t left, int16_t right);
    typedef size_t (*AudioSampleBatchCallback_t)(const int16_t *data, size_t frames);
    typedef void (*AudioFlushCallback_t)();

    void SetAudioCallbacks(AudioSampleCallback_t sampleCb, AudioSampleBatchCallback_t batchCb, AudioFlushCallback_t flushCb = nullptr)
    {
        m_audioSampleCallback = sampleCb;
        m_audioSampleBatchCallback = batchCb;
        m_audioFlushCallback = flushCb;
    }

    void SetAudioFlushCallback(AudioFlushCallback_t flushCb)
    {
        m_audioFlushCallback = flushCb;
    }

private:
    struct RuntimeSnapshot {
        std::vector<uint8_t> state, progress;
    };
    struct RewindPoint : RuntimeSnapshot {
        RewindImage image;
        std::uint64_t frame = 0;
        std::size_t size() const { return state.size()+progress.size()+image.data.size(); }
    };
    RuntimeSnapshot m_beforeLoad;
    RuntimeSnapshot CaptureRuntimeSnapshot() const;
    bool RestoreRuntimeSnapshot(const RuntimeSnapshot& snapshot);
#ifdef WOPLAY_PSP
    std::future<RewindPoint> m_pendingRewind;
#endif
    std::deque<RewindPoint> m_rewind;
    std::size_t m_rewindBytes = 0;
    std::uint64_t m_rewindFrame = 0;
    std::uint64_t m_memoryGame = 0;
    struct SearchFreeze { unsigned width; std::uint32_t value; };
    std::map<std::pair<std::uint32_t, std::uint32_t>, SearchFreeze> m_searchFreezes;
#ifdef WOPLAY_PSP
    struct PspWrite { std::uint32_t address, value; unsigned width; };
    static bool DecodePspWrite(const std::string& code, PspWrite& write);
    std::vector<PspWrite> m_pspWrites;
#endif
    void ApplySearchFreezes();
    void InitializeCore();
    void SetupCallbacks();

    void LoadSaveData();
    bool SaveSaveData();
    std::string CheatFilePath(const char *extension) const;
    void LoadCheats();
    void RestoreCheatSwitches();
    void SaveCheatSwitches();
    void ApplyCheats();
    void ArmCheatGuard();
    void DisarmCheatGuard();
    std::vector<Cheat> m_cheats;
    bool m_cheatsRecovered = false;
    void LoadRtcData();
    bool SaveRtcData();

    /// The loaded ROM, unpacked; kept for RetroAchievements hashing.
    std::vector<uint8_t> m_romData;
#ifdef WOPLAY_GENESIS
    std::string m_contentPath;
#endif
    static bool IsArchivePath(const std::string &path);
    static bool ReadRomFile(const std::string &path, std::vector<uint8_t> &out, int descriptor);
    static bool ReadRomFromArchive(const std::string &path, std::vector<uint8_t> &out, int descriptor, std::string& member);

    /// @name Libretro static callbacks (dispatch to instance)
    static bool EnvironmentCallback(unsigned cmd, void *data);
    static void VideoRefreshCallback(const void *data, unsigned width, unsigned height, size_t pitch);
    static void AudioSampleCallback(int16_t left, int16_t right);
    static size_t AudioSampleBatchCallback(const int16_t *data, size_t frames);
    static void InputPollCallback();
    static int16_t InputStateCallback(unsigned port, unsigned device, unsigned index, unsigned id);
    static void LogCallback(enum retro_log_level level, const char *fmt, ...);
    static bool SetRumbleStateCallback(unsigned port, enum retro_rumble_effect effect, uint16_t strength);
    static bool ClearThreadWaitsCallback(unsigned cmd, void *data);

    /// @name Instance callback handlers
    bool HandleEnvironment(unsigned cmd, void *data);
    void HandleVideoRefresh(const void *data, unsigned width, unsigned height, size_t pitch);
    void HandleAudioBatch(const int16_t *data, size_t frames);
    int16_t HandleInputState(unsigned port, unsigned device, unsigned index, unsigned id);

    bool m_initialized = false;
    bool m_gameLoaded = false;
    bool m_paused = false;
    bool m_variablesUpdated = true;
    enum retro_pixel_format m_pixelFormat = RETRO_PIXEL_FORMAT_0RGB1555;

    int m_frameWidth = 256;
    int m_frameHeight = 224;
    float m_aspectRatio = 4.0f / 3.0f;
    double m_fps = 60.0;
    double m_sampleRate = 44100.0;
    VideoCallback_t m_videoCallback = nullptr;

    AudioSampleCallback_t m_audioSampleCallback = nullptr;
    AudioSampleBatchCallback_t m_audioSampleBatchCallback = nullptr;
    AudioFlushCallback_t m_audioFlushCallback = nullptr;

    bool m_netplayGuest=false;
    bool m_inputState[TicoInputPorts][16] = {};
    int16_t m_analogState[TicoInputPorts][2][2] = {};
#ifdef WOPLAY_SNES9X
    int m_mousePort = -1;
    int16_t m_mouseInput[4] = {};
#elif defined(WOPLAY_SATURN)
    int16_t m_triggerPressure[TicoInputPorts][2] = {};
#endif

    std::string m_systemDir;
    std::string m_saveDir;
    std::string m_gamePath;

    std::string GetConfigValue(const std::string &key, const std::string &defaultVal = "");
    void LoadConfig();
    std::map<std::string, std::string> m_configOptions;
    bool m_configLoaded = false;

    std::string m_osdMessage = "";
    int m_osdFrames = 0;

    // RetroAchievements Client
    rc_client_t* m_rcClient = nullptr;
    bool m_raEnabled = false;
    std::string m_raUsername = "";
    std::string m_raToken = "";
    std::string m_raPassword = "";
    bool m_raHardcore = false;
    void LoadRAConfig();
    void SaveRAToken(const std::string& token);
    static void RAIdentifyGame(rc_client_t* c, TicoCore* core);

    Mix_Chunk* m_trophySound = nullptr;
    static void RALoginWithPassword(rc_client_t* c, TicoCore* core);

public:
    // RA notifications queue (public for overlay access)
    std::vector<RANotification> m_raNotifications;
    RAAlertPosition m_raAlertPosition = RAAlertPosition::TopRight;
    void PushRANotification(const std::string& title, const std::string& desc,
                           const std::string& badge = "");
    
    // RA badge cache (badge_name -> texture)
    std::map<std::string, ImTextureID> m_raBadgeCache;
    ImTextureID m_raIconTexture = ImTextureID_Invalid; // ra.svg icon
    void LoadRAIcon();                        // load ra.svg as texture
    ImTextureID GetRABadgeTexture(const std::string& badge_name);
    std::vector<std::pair<std::string, std::vector<unsigned char>>> m_raPendingBadgeUploads;
    std::mutex m_raBadgeUploadMutex;
    void ProcessPendingBadgeUploads();        // called from main thread (RunFrame)

public:
    // RA Worker Thread (persistent, proper libnx lifecycle)
    struct RAJob {
        std::string url;
        std::string post_data;
        void* callback;       // rc_client_server_callback_t (cast in .cpp)
        void* callback_data;
    };
    std::mutex m_raJobMutex;
    std::condition_variable m_raJobCond;
    std::deque<RAJob> m_raJobQueue;
    bool m_raWorkerRunning = false;

    std::mutex m_raCallbackMutex;
    std::vector<std::function<void()>> m_raPendingCallbacks;

#ifdef __SWITCH__
    Thread m_raThread;
    bool m_raThreadCreated = false;
#endif
    void StartRAWorker();
    void StopRAWorker();
    static void RAWorkerEntry(void* arg);

    TicoMusicEvent m_musicEvent;
    std::vector<TicoMemoryMap> m_memoryMaps;
    uint32_t m_consoleId = 5; // RetroAchievements console of the loaded game
};
