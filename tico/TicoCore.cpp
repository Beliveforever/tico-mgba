#include "../gbastation/core_identity.hpp"
/// @file TicoCore.cpp
/// @brief Simplified libretro frontend for mgba with tico overlay
/// Software-rendered core: frames go to TicoShaderChain, saves are libretro's
/// <game>.srm (an older tico's <game>.sav is renamed to it)

#include "TicoCore.h"
#if defined(WOPLAY_PSP_MEMSTICK) && defined(_WIN32)
#include "psp_cheat_bridge.h"
#endif
#ifdef WOPLAY_PSP
#include <zstd.h>
#endif
#include "../gbastation/session_host.hpp"
#include "TicoSession.h"
#include "overlay/tico_config.h"
#include "TicoVulkan.h"
#include <archive.h>
#include <archive_entry.h>
#include "TicoConfig.h"
#include "TicoSafeFile.h"
#include "TicoUtils.h"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <json.hpp>
#include <SDL.h>
#include <SDL_mixer.h>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <map>
#include <filesystem>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <vector>
#include "TicoLogger.h"
#ifdef __ANDROID__
#include <jni.h>
#include <unistd.h>
#endif

// RetroAchievements
#include "rc_client.h"
#include <curl/curl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <vector>
#include "TicoLogger.h"
#include "deps/stb/stb_image.h"



#ifdef __SWITCH__
#include <switch.h>

#endif



#define tico_debug_log(...) LOG_CORE(__VA_ARGS__)

// Earlier versions kept in backups/ beside each file: the last few sessions'
// saves, and the state each slot held before it was saved over.
static constexpr int kSaveBackups = 3;
static constexpr int kStateBackups = 1;

// The cartridge clock (S-RTC, SPC7110), kept beside the save as <rom>.rtc
// like RetroArch does. Only those few carts have one.
static std::string RtcPath(const std::string &gamePath, bool loading)
{
    if (woplay_host::active()) return woplay_host::batteryFile(".rtc", loading);
    std::string filename = gamePath;
    size_t lastSlash = filename.find_last_of("/\\");
    if (lastSlash != std::string::npos)
        filename = filename.substr(lastSlash + 1);
    size_t lastDot = filename.find_last_of(".");
    if (lastDot != std::string::npos)
        filename = filename.substr(0, lastDot);
    return TicoConfig::SavesPath() + filename + ".rtc";
}

void TicoCore::LoadRtcData()
{
    const size_t size = retro_get_memory_size(RETRO_MEMORY_RTC);
    void *data = retro_get_memory_data(RETRO_MEMORY_RTC);
    if (!size || !data)
        return;

    const std::string path = RtcPath(m_gamePath, true);
    std::ifstream file(path, std::ios::binary);
    if (file && file.read((char *)data, size))
        tico_debug_log("Loaded RTC from %s", path.c_str());
}

bool TicoCore::SaveRtcData()
{
    const size_t size = retro_get_memory_size(RETRO_MEMORY_RTC);
    const void *data = retro_get_memory_data(RETRO_MEMORY_RTC);
    if (!size || !data)
        return true;

    TicoConfig::MakeDirs(TicoConfig::SavesPath());
    const std::string path = RtcPath(m_gamePath, false);
    const bool saved = TicoSafeFile::Write(path, data, size, kSaveBackups);
    if (saved)
        tico_debug_log("Saved RTC to %s", path.c_str());
    else
        tico_debug_log("ERROR: could not save RTC to %s", path.c_str());
    return saved;
}

void TicoCore::LoadSaveData()
{
    size_t size = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
    if (!size)
        return;

    void *data = retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
    if (!data)
        return;

    std::string filename = m_gamePath;
    size_t lastSlash = filename.find_last_of("/\\");
    if (lastSlash != std::string::npos)
        filename = filename.substr(lastSlash + 1);
    size_t lastDot = filename.find_last_of(".");
    if (lastDot != std::string::npos)
        filename = filename.substr(0, lastDot);

    if (woplay_host::active()) {
        std::ifstream save(woplay_host::batteryFile(".srm", true), std::ios::binary);
        if (save) save.read(static_cast<char*>(data), size);
        return;
    }

    // libretro's own name for it (.srm). Before, tico wrote <game>.sav: that
    // file becomes the .srm the first time the game runs.
    const std::string savePathSrm = TicoConfig::SavesPath() + filename + ".srm";
    const std::string savePathSav = TicoConfig::SavesPath() + filename + ".sav";
    struct stat srmStat;
    struct stat savStat;
    if (stat(savePathSrm.c_str(), &srmStat) != 0 && stat(savePathSav.c_str(), &savStat) == 0)
    {
        if (rename(savePathSav.c_str(), savePathSrm.c_str()) == 0)
            tico_debug_log("Renamed %s to .srm", savePathSav.c_str());
    }

    std::ifstream fileSrm(savePathSrm, std::ios::binary);
    if (fileSrm)
    {
        fileSrm.read((char *)data, size);
        tico_debug_log("Loaded SRAM from %s", savePathSrm.c_str());
        return;
    }

    // The rename failed (say, a read-only card): read the old file as it is.
    std::ifstream fileSav(savePathSav, std::ios::binary);
    if (fileSav)
    {
        fileSav.read((char *)data, size);
        tico_debug_log("Loaded SRAM from %s (legacy name)", savePathSav.c_str());
    }
}

bool TicoCore::SaveSaveData()
{
    size_t size = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
    if (!size) return true;
    const void *data = retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
    if (!data) return true;

    std::string filename = m_gamePath;
    size_t lastSlash = filename.find_last_of("/\\");
    if (lastSlash != std::string::npos)
        filename = filename.substr(lastSlash + 1);
    size_t lastDot = filename.find_last_of(".");
    if (lastDot != std::string::npos)
        filename = filename.substr(0, lastDot);

    struct stat st = {0};
    TicoConfig::MakeDirs(TicoConfig::SavesPath());

    const auto savePath = woplay_host::active() ? woplay_host::batteryFile(".srm", false)
                                                  : TicoConfig::SavesPath() + filename + ".srm";
    const bool saved = TicoSafeFile::Write(savePath, data, size, kSaveBackups);
    if (saved)
        tico_debug_log("Saved SRAM to %s", savePath.c_str());
    else
        tico_debug_log("ERROR: could not save SRAM to %s", savePath.c_str());
    return saved;
}

bool TicoCore::SavePersistent() {
    if (!m_gameLoaded || m_netplayGuest) return true;
#ifdef WOPLAY_HOST
    try {
#endif
        const bool save = SaveSaveData();
        const bool rtc = SaveRtcData();
        return save && rtc;
#ifdef WOPLAY_HOST
    } catch (const std::exception& error) {
        std::fprintf(stderr, "WoPlay saves: %s\n", error.what());
        return false;
    }
#endif
}

#include "libretro.h"

#ifndef RETRO_ENVIRONMENT_RETROARCH_START_BLOCK
#define RETRO_ENVIRONMENT_RETROARCH_START_BLOCK 0x800000
#endif

#ifndef RETRO_ENVIRONMENT_SET_SAVE_STATE_IN_BACKGROUND
#define RETRO_ENVIRONMENT_SET_SAVE_STATE_IN_BACKGROUND (2 | RETRO_ENVIRONMENT_RETROARCH_START_BLOCK)
#endif

#ifndef RETRO_ENVIRONMENT_GET_CLEAR_ALL_THREAD_WAITS_CB
#define RETRO_ENVIRONMENT_GET_CLEAR_ALL_THREAD_WAITS_CB (3 | RETRO_ENVIRONMENT_RETROARCH_START_BLOCK)
#endif

#ifndef RETRO_ENVIRONMENT_POLL_TYPE_OVERRIDE
#define RETRO_ENVIRONMENT_POLL_TYPE_OVERRIDE (4 | RETRO_ENVIRONMENT_RETROARCH_START_BLOCK)
#endif

// Forward declarations for mgba core functions (C linkage)
extern "C"
{
    void retro_init(void);
    void retro_deinit(void);
    void retro_set_environment(retro_environment_t);
    void retro_set_video_refresh(retro_video_refresh_t);
    void retro_set_audio_sample(retro_audio_sample_t);
    void retro_set_audio_sample_batch(retro_audio_sample_batch_t);
    void retro_set_input_poll(retro_input_poll_t);
    void retro_set_input_state(retro_input_state_t);
    void retro_get_system_info(struct retro_system_info *info);
    void retro_get_system_av_info(struct retro_system_av_info *info);
    void retro_set_controller_port_device(unsigned port, unsigned device);
    void retro_reset(void);
    void retro_run(void);
    bool retro_load_game(const struct retro_game_info *game);
    void retro_unload_game(void);
    size_t retro_serialize_size(void);
    bool retro_serialize(void *data, size_t size);
    bool retro_unserialize(const void *data, size_t size);
    void *retro_get_memory_data(unsigned id);
    size_t retro_get_memory_size(unsigned id);
    bool tico_work_ram(unsigned region,const uint8_t** data,size_t* size,uint32_t* address,uint32_t* bank);
    bool tico_write_work_ram(uint32_t address,uint32_t bank,unsigned width,uint32_t value);
}

// Static instance for callbacks
static TicoCore *s_instance = nullptr;
static std::uint64_t memoryGameSequence = 0;
static const char *RAUserAgent();

// HW render callback storage

//==============================================================================
// RetroAchievements Callbacks
//==============================================================================
static uint32_t RC_CCONV RAReadMemory(uint32_t address, uint8_t* buffer, uint32_t num_bytes, rc_client_t* client)
{
    if (!s_instance) return 0;

    // rcheevos addresses GBA memory as one flat range: IWRAM at 0x00000,
    // EWRAM at 0x08000 and save RAM at 0x48000. mGBA's memory map uses the
    // bus addresses, so translate. GB/GBC addresses are the bus ones already.
    uint32_t real_address = address;
    if (s_instance->m_consoleId == 5) { // RC_CONSOLE_GAMEBOY_ADVANCE
        if (address < 0x08000)
            real_address = 0x03000000 + address;
        else if (address < 0x48000)
            real_address = 0x02000000 + (address - 0x08000);
        else if (address < 0x58000)
            real_address = 0x0E000000 + (address - 0x48000);
    }

    // mGBA describes its memory through RETRO_ENVIRONMENT_SET_MEMORY_MAPS
    if (!s_instance->m_memoryMaps.empty()) {
        for (const auto& map : s_instance->m_memoryMaps) {
            if (real_address >= map.start && real_address + num_bytes <= map.start + map.length) {
                memcpy(buffer, map.ptr + (real_address - map.start), num_bytes);
                return num_bytes;
            }
        }
        return 0;
    }

    // Without a memory map: system RAM from 0, save RAM after it.
    const uint32_t saveBase = s_instance->m_consoleId == 7 ? 0x6000 : 0x20000;
    if (address < saveBase) {
        // WRAM (typically 128KB = 0x20000)
        uint8_t* wram = (uint8_t*)retro_get_memory_data(RETRO_MEMORY_SYSTEM_RAM);
        size_t wram_size = retro_get_memory_size(RETRO_MEMORY_SYSTEM_RAM);
        if (wram && address + num_bytes <= wram_size) {
            memcpy(buffer, wram + address, num_bytes);
            return num_bytes;
        }
    } else {
        // SRAM
        uint8_t* sram = (uint8_t*)retro_get_memory_data(RETRO_MEMORY_SAVE_RAM);
        size_t sram_size = retro_get_memory_size(RETRO_MEMORY_SAVE_RAM);
        uint32_t sram_addr = address - saveBase;
        if (sram && sram_addr + num_bytes <= sram_size) {
            memcpy(buffer, sram + sram_addr, num_bytes);
            return num_bytes;
        }
    }

    return 0;
}

static size_t CurlWriteCallback(void *contents, size_t size, size_t nmemb, void *userp) {
    ((std::string*)userp)->append((char*)contents, size * nmemb);
    return size * nmemb;
}

// Persistent RA worker thread entry point
void TicoCore::RAWorkerEntry(void* arg) {
    TicoCore* self = (TicoCore*)arg;
    
    while (true) {
        RAJob job;
        {
            std::unique_lock<std::mutex> lock(self->m_raJobMutex);
            self->m_raJobCond.wait(lock, [self]() {
                return !self->m_raJobQueue.empty() || !self->m_raWorkerRunning;
            });
            
            if (!self->m_raWorkerRunning && self->m_raJobQueue.empty())
                break;
            
            job = std::move(self->m_raJobQueue.front());
            self->m_raJobQueue.pop_front();
        }
        
        
        // Do the HTTP request on this worker thread
        CURL *curl = curl_easy_init();
        std::string readBuffer;
        long http_code = 0;
        std::string errorMsg;
        std::string requestUrl = job.url;
        
        if (curl) {
            curl_easy_setopt(curl, CURLOPT_URL, job.url.c_str());
            curl_easy_setopt(curl, CURLOPT_USERAGENT, RAUserAgent());
            if (!job.post_data.empty()) {
                curl_easy_setopt(curl, CURLOPT_POSTFIELDS, job.post_data.c_str());
            }
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteCallback);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
            
            CURLcode res = curl_easy_perform(curl);
            if (res == CURLE_OK) {
                curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
            } else {
                errorMsg = curl_easy_strerror(res);
                http_code = 500;
            }
            curl_easy_cleanup(curl);
        }
        
        // Queue result callback for main thread
        {
            std::lock_guard<std::mutex> lock(self->m_raCallbackMutex);
            self->m_raPendingCallbacks.push_back(
                [job, http_code, readBuffer, errorMsg, requestUrl]() {
                    tico_debug_log("RA: HTTP Request -> %s", requestUrl.c_str());
                    if (!errorMsg.empty()) {
                        tico_debug_log("RA HTTP Error: %s", errorMsg.c_str());
                    }
                    tico_debug_log("RA: HTTP Response %ld (size: %zu)", http_code, readBuffer.size());
                    
                    rc_api_server_response_t response;
                    memset(&response, 0, sizeof(response));
                    response.body = readBuffer.c_str();
                    response.body_length = readBuffer.size();
                    response.http_status_code = http_code;
                    
                    rc_client_server_callback_t cb = (rc_client_server_callback_t)job.callback;
                    if (cb) {
                        cb(&response, job.callback_data);
                    }
                }
            );
        }
    }
}

void TicoCore::StartRAWorker() {
#ifdef __SWITCH__
    m_raWorkerRunning = true;
    memset(&m_raThread, 0, sizeof(m_raThread));
    // Pin to core 0 (free for emulators), priority 0x2C (normal), stack 256KB
    Result rc = threadCreate(&m_raThread, RAWorkerEntry, this, NULL, 0x40000, 0x2C, 0);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&m_raThread);
        if (R_SUCCEEDED(rc)) {
            m_raThreadCreated = true;
            tico_debug_log("RA: Worker thread started (core 0, 256KB stack)");
        } else {
            tico_debug_log("RA: threadStart failed: 0x%x", rc);
            threadClose(&m_raThread);
            m_raWorkerRunning = false;
        }
    } else {
        tico_debug_log("RA: threadCreate failed: 0x%x", rc);
        m_raWorkerRunning = false;
    }
#else
    // Stub
#endif
}

void TicoCore::StopRAWorker() {
#ifdef __SWITCH__
    if (!m_raThreadCreated) return;
    
    {
        std::lock_guard<std::mutex> lock(m_raJobMutex);
        m_raWorkerRunning = false;
    }
    m_raJobCond.notify_one();
    
    threadWaitForExit(&m_raThread);
    threadClose(&m_raThread);
    m_raThreadCreated = false;
    tico_debug_log("RA: Worker thread stopped");
#endif
}

#ifndef TICO_APP_VERSION
#define TICO_APP_VERSION "dev"
#endif

// How RetroAchievements identifies this client: the frontend, the libretro
// core and the rcheevos integration, like other libretro frontends report it.
static const char *RAUserAgent()
{
    static std::string agent;
    if (agent.empty())
    {
        retro_system_info info = {};
        retro_get_system_info(&info);
        agent = std::string("WoPlay-" WOPLAY_CORE_ID "/") + TICO_APP_VERSION + " (Nintendo Switch) mgba_libretro/" +
                (info.library_version ? info.library_version : "unknown");
        char clause[64] = "";
        if (rc_client_get_user_agent_clause(nullptr, clause, sizeof(clause)) > 0)
            agent += std::string(" ") + clause;
    }
    return agent.c_str();
}

static void RC_CCONV RAServerCall(const rc_api_request_t* request, rc_client_server_callback_t callback, void* callback_data, rc_client_t* client)
{
    if (!s_instance) return;
    
    TicoCore::RAJob job;
    job.url = request->url;
    if (request->post_data) job.post_data = request->post_data;
    job.callback = (void*)callback;
    job.callback_data = callback_data;
    
#ifdef __SWITCH__
    if (s_instance->m_raWorkerRunning) {
        std::lock_guard<std::mutex> lock(s_instance->m_raJobMutex);
        s_instance->m_raJobQueue.push_back(std::move(job));
        s_instance->m_raJobCond.notify_one();
    } else {
        // Fallback: synchronous if worker not running
        tico_debug_log("RA: HTTP Request (sync) -> %s", request->url);
        CURL *curl = curl_easy_init();
        std::string readBuffer;
        long http_code = 0;
        if (curl) {
            curl_easy_setopt(curl, CURLOPT_URL, request->url);
            curl_easy_setopt(curl, CURLOPT_USERAGENT, RAUserAgent());
            if (request->post_data) curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request->post_data);
            curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteCallback);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
            curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
            curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
            CURLcode res = curl_easy_perform(curl);
            if (res == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
            else { tico_debug_log("RA HTTP Error: %s", curl_easy_strerror(res)); http_code = 500; }
            curl_easy_cleanup(curl);
        }
        tico_debug_log("RA: HTTP Response %ld (size: %zu)", http_code, readBuffer.size());
        rc_api_server_response_t response;
        memset(&response, 0, sizeof(response));
        response.body = readBuffer.c_str();
        response.body_length = readBuffer.size();
        response.http_status_code = http_code;
        if (callback) callback(&response, callback_data);
    }
#else
    // On non-Switch: just do it synchronously
    tico_debug_log("RA: HTTP Request -> %s", request->url);
    CURL *curl = curl_easy_init();
    std::string readBuffer;
    long http_code = 0;
    if (curl) {
        curl_easy_setopt(curl, CURLOPT_URL, request->url);
        if (request->post_data) curl_easy_setopt(curl, CURLOPT_POSTFIELDS, request->post_data);
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, CurlWriteCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &readBuffer);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
        curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
        CURLcode res = curl_easy_perform(curl);
        if (res == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        else { tico_debug_log("RA HTTP Error: %s", curl_easy_strerror(res)); http_code = 500; }
        curl_easy_cleanup(curl);
    }
    tico_debug_log("RA: HTTP Response %ld (size: %zu)", http_code, readBuffer.size());
    rc_api_server_response_t response;
    memset(&response, 0, sizeof(response));
    response.body = readBuffer.c_str();
    response.body_length = readBuffer.size();
    response.http_status_code = http_code;
    if (callback) callback(&response, callback_data);
#endif
}

//==============================================================================
// Content paths
//==============================================================================

namespace {
std::string ContentRoot(const char *key, const char *defaultRoot)
{
    static nlohmann::json config = [] {
#ifdef __SWITCH__
        std::ifstream f("sdmc:/tico/config/cores/mgba.jsonc");
#else
        std::ifstream f("tico/config/cores/mgba.jsonc");
#endif
        nlohmann::json j = f.good() ? nlohmann::json::parse(f, nullptr, false, true)
                                    : nlohmann::json::object();
        return j.is_object() ? j : nlohmann::json::object();
    }();

    std::string root = defaultRoot;
    auto it = config.find(key);
    if (it != config.end() && it->is_string() && !it->get<std::string>().empty())
        root = it->get<std::string>();
    if (root.back() != '/')
        root += '/';
    return root;
}
} // namespace

namespace TicoConfig {
// BIOS files (gba_bios.bin, gb_bios.bin, gbc_bios.bin, sgb_bios.bin) live in
// <system>/gba/, the module's system_dir, for every console it runs.
std::string SystemPath()
{
    if (woplay_host::active()) {
        const std::string_view id=WOPLAY_CORE_ID;
        return woplay_host::directory((id=="mgba"||id=="snes9x"||id=="fceumm"||id=="genesis_plus_gx")?"bios":"system");
    }
    // The emulator's own BIOS folder; before 3.0.1 it was named after the
    // console. tico moves it too, but this core may start without tico.
    const std::string root = ContentRoot("tico_system_path", "sdmc:/tico/system/");
    struct stat st;
    if (stat((root + "mgba").c_str(), &st) != 0 && stat((root + "gba").c_str(), &st) == 0)
        rename((root + "gba").c_str(), (root + "mgba").c_str());
    return root + "mgba/";
}
std::string SavesPath() { if (woplay_host::active()) return woplay_host::directory("save"); return tico::UserContentRoot(ContentRoot("tico_saves_path", "sdmc:/tico/saves/"), true) + CURRENT_SLUG + "/"; }
std::string StatesPath() { if (woplay_host::active()) return woplay_host::directory("state"); return tico::UserContentRoot(ContentRoot("tico_states_path", "sdmc:/tico/states/"), false) + CURRENT_SLUG + "/"; }

void MakeDirs(const std::string &path)
{
    TicoSafeFile::MakeDirs(path);
}
} // namespace TicoConfig

//==============================================================================
// Construction
//==============================================================================

TicoCore::TicoCore()
{
    memset(m_inputState, 0, sizeof(m_inputState));
    memset(m_analogState, 0, sizeof(m_analogState));

    m_systemDir = TicoConfig::SystemPath();
    m_saveDir = TicoConfig::SavesPath();
    TicoConfig::MakeDirs(m_systemDir);
    TicoConfig::MakeDirs(m_saveDir);
}

//==============================================================================
// Motion sensors (gyro and tilt cartridges: WarioWare: Twisted!, Yoshi
// Topsy-Turvy, Kirby Tilt 'n' Tumble), from the Switch's six-axis sensor
//==============================================================================
#ifdef __SWITCH__
static HidSixAxisSensorHandle s_sixAxisHandheld;
static HidSixAxisSensorHandle s_sixAxisFullKey;
static HidSixAxisSensorHandle s_sixAxisJoyDual[2];
static bool s_sixAxisStarted = false;

static void StartSixAxis()
{
    if (s_sixAxisStarted)
        return;
    hidGetSixAxisSensorHandles(&s_sixAxisHandheld, 1, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld);
    hidGetSixAxisSensorHandles(&s_sixAxisFullKey, 1, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey);
    hidGetSixAxisSensorHandles(s_sixAxisJoyDual, 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual);
    hidStartSixAxisSensor(s_sixAxisHandheld);
    hidStartSixAxisSensor(s_sixAxisFullKey);
    hidStartSixAxisSensor(s_sixAxisJoyDual[0]);
    hidStartSixAxisSensor(s_sixAxisJoyDual[1]);
    s_sixAxisStarted = true;
}

static void StopSixAxis()
{
    if (!s_sixAxisStarted)
        return;
    hidStopSixAxisSensor(s_sixAxisHandheld);
    hidStopSixAxisSensor(s_sixAxisFullKey);
    hidStopSixAxisSensor(s_sixAxisJoyDual[0]);
    hidStopSixAxisSensor(s_sixAxisJoyDual[1]);
    s_sixAxisStarted = false;
}

// The sensor player 1 is holding: the console in handheld mode, otherwise the
// Pro Controller, or the right Joy-Con of a pair.
static bool ReadSixAxis(HidSixAxisSensorState &state)
{
    if (!s_sixAxisStarted)
        return false;
    HidSixAxisSensorHandle handle;
    if (hidGetNpadStyleSet(HidNpadIdType_Handheld) & HidNpadStyleTag_NpadHandheld)
        handle = s_sixAxisHandheld;
    else
    {
        const u32 style = hidGetNpadStyleSet(HidNpadIdType_No1);
        if (style & HidNpadStyleTag_NpadFullKey)
            handle = s_sixAxisFullKey;
        else if (style & HidNpadStyleTag_NpadJoyDual)
            handle = s_sixAxisJoyDual[1];
        else
            return false;
    }
    return hidGetSixAxisSensorStates(handle, &state, 1) > 0;
}
#endif

static bool RETRO_CALLCONV SetSensorState(unsigned port, enum retro_sensor_action action, unsigned rate)
{
    (void)rate;
    if (port != 0)
        return false;
    switch (action)
    {
    case RETRO_SENSOR_ACCELEROMETER_ENABLE:
    case RETRO_SENSOR_GYROSCOPE_ENABLE:
#ifdef __SWITCH__
        StartSixAxis();
        return true;
#else
        return false;
#endif
    case RETRO_SENSOR_ACCELEROMETER_DISABLE:
    case RETRO_SENSOR_GYROSCOPE_DISABLE:
        return true; // stopped with the game
    default:
        return false; // no light sensor: Boktai uses the Solar Sensor setting
    }
}

// libretro: acceleration in g, rotation in radians per second. The Switch
// reports rotation in turns per second.
static float RETRO_CALLCONV GetSensorInput(unsigned port, unsigned id)
{
#ifdef __SWITCH__
    HidSixAxisSensorState state;
    if (port != 0 || !ReadSixAxis(state))
        return 0.0f;
    constexpr float kTurn = 6.28318530718f;
    switch (id)
    {
    case RETRO_SENSOR_ACCELEROMETER_X: return state.acceleration.x;
    case RETRO_SENSOR_ACCELEROMETER_Y: return state.acceleration.y;
    case RETRO_SENSOR_ACCELEROMETER_Z: return state.acceleration.z;
    case RETRO_SENSOR_GYROSCOPE_X: return state.angular_velocity.x * kTurn;
    case RETRO_SENSOR_GYROSCOPE_Y: return state.angular_velocity.y * kTurn;
    case RETRO_SENSOR_GYROSCOPE_Z: return state.angular_velocity.z * kTurn;
    default: return 0.0f;
    }
#else
    (void)port;
    (void)id;
    return 0.0f;
#endif
}

TicoCore::~TicoCore()
{
    tico_debug_log("~TicoCore: destroying (gameLoaded=%d, initialized=%d)",
             m_gameLoaded, m_initialized);

    UnloadGame();

    if (m_initialized)
    {
        tico_debug_log("Calling retro_deinit...");
        retro_deinit();
        tico_debug_log("retro_deinit done");
        m_initialized = false;
    }

    StopRAWorker();

    if (m_trophySound) {
        Mix_FreeChunk(m_trophySound);
        m_trophySound = nullptr;
    }

    if (m_rcClient) {
        rc_client_destroy(m_rcClient);
        m_rcClient = nullptr;
    }

    if (s_instance == this)
    {
        s_instance = nullptr;
    }

    tico_debug_log("~TicoCore: done");
}

//==============================================================================
// Initialization
//==============================================================================

bool TicoCore::Init()
{
    if (m_initialized)
        return true;

    s_instance = this;

    tico_debug_log("=== TicoCore::Init() ===");


    // Ensure the system directory exists (BS-X and Sufami Turbo BIOS)
    TicoConfig::MakeDirs(m_systemDir);
    tico_debug_log("System dir: %s", m_systemDir.c_str());

    // Load configuration to ensure variables are ready for init
    LoadConfig();
    tico_debug_log("Config loaded, %lu options", m_configOptions.size());

    bool soundEnabled = false;
    tico::SettingsStream audioIn("audio"); // The user's, from tico
    if (audioIn.is_open()) {
        nlohmann::json j = nlohmann::json::parse(audioIn, nullptr, false, true); // allow_exceptions = false, allow_comments = true
        if (!j.is_discarded() && j.contains("sound_enabled")) {
            if (j["sound_enabled"].is_boolean()) {
                soundEnabled = j["sound_enabled"].get<bool>();
            }
        }
        audioIn.close();
    }
    if (soundEnabled) {
#ifdef __SWITCH__
        m_trophySound = Mix_LoadWAV("romfs:/assets/trophy.mp3");
#else
        m_trophySound = Mix_LoadWAV("tico/assets/trophy.mp3");
#endif
        if (m_trophySound) tico_debug_log("RA: Loaded trophy.mp3 successfully.");
        else tico_debug_log("RA: Failed to load trophy.mp3 -> %s", Mix_GetError());
    }

    // Environment callback must be set before retro_init
    tico_debug_log("Calling retro_set_environment...");
    retro_set_environment(EnvironmentCallback);
    tico_debug_log("retro_set_environment done");

    // Initialize core
    tico_debug_log("Calling retro_init...");
    retro_init();
    tico_debug_log("retro_init done");

    // Set all callbacks
    retro_set_video_refresh(VideoRefreshCallback);
    retro_set_audio_sample(AudioSampleCallback);
    retro_set_audio_sample_batch(AudioSampleBatchCallback);
    retro_set_input_poll(InputPollCallback);
    retro_set_input_state(InputStateCallback);

    // Get core info
    struct retro_system_info sysInfo = {};
    retro_get_system_info(&sysInfo);

    tico_debug_log("Initialized: %s %s",
             sysInfo.library_name ? sysInfo.library_name : "Unknown",
             sysInfo.library_version ? sysInfo.library_version : "");

    // ------------------------------------------------------------------
    // Setup RetroAchievements Client
    // ------------------------------------------------------------------
    LoadRAConfig();
    
    m_rcClient = rc_client_create(RAReadMemory, RAServerCall);
    if (m_rcClient) {
        rc_client_set_event_handler(m_rcClient, [](const rc_client_event_t* event, rc_client_t* client) {
            if (!s_instance) return;
            switch (event->type) {
                case RC_CLIENT_EVENT_ACHIEVEMENT_TRIGGERED:
                    if (event->achievement) {
                        std::string title = event->achievement->title;
                        std::string desc = event->achievement->description;
                        std::string badge = event->achievement->badge_name;
                        s_instance->PushRANotification(title, desc, badge);
                        if (s_instance->m_trophySound) {
                            Mix_PlayChannel(-1, s_instance->m_trophySound, 0);
                        }
                        tico_debug_log("RA: Achievement triggered: %s (badge: %s)", title.c_str(), badge.c_str());
                    }
                    break;
                case RC_CLIENT_EVENT_GAME_COMPLETED:
                    s_instance->PushRANotification("Game Mastered!", "All achievements unlocked!", "ra_icon");
                    if (s_instance->m_trophySound) {
                        Mix_PlayChannel(-1, s_instance->m_trophySound, 0);
                    }
                    break;
                case RC_CLIENT_EVENT_LEADERBOARD_SUBMITTED:
                    if (event->leaderboard) {
                        s_instance->PushRANotification("Leaderboard", event->leaderboard->title, "ra_icon");
                    }
                    break;
                case RC_CLIENT_EVENT_RESET:
                    // rc_client asks for a reset when hardcore turns on mid-game,
                    // so nothing from the softcore session carries over.
                    tico_debug_log("RA: reset requested by rc_client");
                    s_instance->Reset();
                    break;
                case RC_CLIENT_EVENT_SERVER_ERROR:
                    if (event->server_error) {
                        tico_debug_log("RA: Server error: %s", event->server_error->error_message);
                    }
                    break;
                default:
                    break;
            }
        });
        rc_client_set_hardcore_enabled(m_rcClient, m_raHardcore);
        
        StartRAWorker();
        
        if (!m_raUsername.empty() && !m_raToken.empty()) {
            tico_debug_log("RA: Existent token found. Auto login as %s...", m_raUsername.c_str());
            rc_client_begin_login_with_token(m_rcClient, m_raUsername.c_str(), m_raToken.c_str(),
                [](int res, const char* err, rc_client_t* c, void* ud) {
                    TicoCore* self = (TicoCore*)ud;
                    if (res == RC_OK) {
                        tico_debug_log("RA login success with token!");
                        // Token valid, let's identify the game
                        if (self->m_gameLoaded && !self->m_gamePath.empty()) {
                            RAIdentifyGame(c, self);
                        }
                    } else if (res == RC_INVALID_CREDENTIALS && !self->m_raPassword.empty()) {
                        tico_debug_log("RA token invalid or expired. Trying password...");
                        RALoginWithPassword(c, self);
                    } else {
                        tico_debug_log("RA login failed -> %s", err ? err : "Unknown");
                        self->PushRANotification("Login Failed", "Check your credentials.", "ra_icon");
                    }
                }, this);
        } else if (!m_raUsername.empty() && !m_raPassword.empty()) {
            tico_debug_log("RA: Auto login using password...");
            RALoginWithPassword(m_rcClient, this);
        }
    }

    m_initialized = true;
    return true;
}

//==============================================================================
// ROM files
//==============================================================================

static bool HasExtension(const std::string &name, const char *ext)
{
    const size_t n = strlen(ext);
    if (name.size() < n)
        return false;
    for (size_t i = 0; i < n; ++i)
        if (std::tolower((unsigned char)name[name.size() - n + i]) != ext[i])
            return false;
    return true;
}

bool TicoCore::IsArchivePath(const std::string &path)
{
    return HasExtension(path, ".zip") || HasExtension(path, ".7z") || HasExtension(path, ".rar");
}

// A file the core loads: the extensions the module lists for gba.
static bool IsRomName(const std::string &name)
{
#ifdef WOPLAY_GENESIS
    for (const char *ext : {".md", ".bin", ".gen", ".smd", ".sms", ".gg", ".sg"})
#elif defined(WOPLAY_SNES9X)
    for (const char *ext : {".sfc", ".smc", ".fig", ".swc", ".bs", ".st"})
#elif defined(WOPLAY_FCEUMM)
    for (const char *ext : {".nes", ".fds", ".unf", ".unif"})
#else
    for (const char *ext : {".gba", ".gb", ".gbc", ".sgb"})
#endif
        if (HasExtension(name, ext))
            return true;
    return false;
}

#ifdef __ANDROID__
namespace {
class AndroidRomDocument {
public:
    explicit AndroidRomDocument(const std::string& path) {
        auto* env = static_cast<JNIEnv*>(SDL_AndroidGetJNIEnv());
        const auto activity = static_cast<jobject>(SDL_AndroidGetActivity());
        if (!env || !activity) return;
        const auto type = env->GetObjectClass(activity);
        const auto method = env->GetMethodID(type, "openWoPlayRom", "([B)I");
        if (method) {
            const auto size = static_cast<jsize>(path.size());
            if (const auto bytes = env->NewByteArray(size)) {
                env->SetByteArrayRegion(bytes, 0, size, reinterpret_cast<const jbyte*>(path.data()));
                descriptor = env->CallIntMethod(activity, method, bytes);
                env->DeleteLocalRef(bytes);
            }
        }
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            descriptor = unavailable;
        }
        env->DeleteLocalRef(type);
        env->DeleteLocalRef(activity);
    }
    AndroidRomDocument(const AndroidRomDocument&) = delete;
    AndroidRomDocument& operator=(const AndroidRomDocument&) = delete;
    ~AndroidRomDocument() { if (descriptor >= 0) close(descriptor); }

    static constexpr int unavailable = -1;
    int descriptor = unavailable;
};
}
#endif

bool TicoCore::ReadRomFile(const std::string &path, std::vector<uint8_t> &out, [[maybe_unused]] int descriptor)
{
    FILE *fp = nullptr;
#ifdef __ANDROID__
    if (descriptor >= 0) {
        const int input = dup(descriptor);
        if (input >= 0) {
            fp = fdopen(input, "rb");
            if (!fp) close(input);
        }
    } else
#endif
        fp = TicoSafeFile::Open(path, "rb");
    if (!fp)
    {
        tico_debug_log("ERROR: Failed to open file: %s", path.c_str());
        return false;
    }
    fseek(fp, 0, SEEK_END);
    const long fileSize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fileSize <= 0)
    {
        fclose(fp);
        tico_debug_log("ERROR: File is empty: %s", path.c_str());
        return false;
    }
    out.resize((size_t)fileSize);
    const size_t bytesRead = fread(out.data(), 1, out.size(), fp);
    fclose(fp);
    if (bytesRead != out.size())
    {
        tico_debug_log("ERROR: Short read: %zu of %zu bytes", bytesRead, out.size());
        return false;
    }
    return true;
}

// The first GBA/GB/GBC ROM in a .zip, .7z or .rar (libarchive from portlibs).
bool TicoCore::ReadRomFromArchive(const std::string &path, std::vector<uint8_t> &out, [[maybe_unused]] int descriptor, std::string& member)
{
    struct archive *ar = archive_read_new();
    archive_read_support_format_zip(ar);
    archive_read_support_format_7zip(ar);
    archive_read_support_format_rar(ar);
    archive_read_support_format_rar5(ar);
    archive_read_support_filter_all(ar);
#ifdef _WIN32
    const auto result = archive_read_open_filename_w(ar, std::filesystem::u8path(path).c_str(), 64 * 1024);
#elif defined(__ANDROID__)
    const auto result = descriptor >= 0 ? archive_read_open_fd(ar, descriptor, 64 * 1024) :
        archive_read_open_filename(ar, path.c_str(), 64 * 1024);
#else
    const auto result = archive_read_open_filename(ar, path.c_str(), 64 * 1024);
#endif
    if (result != ARCHIVE_OK)
    {
        tico_debug_log("ERROR: Not a readable archive: %s (%s)", path.c_str(),
                       archive_error_string(ar));
        archive_read_free(ar);
        return false;
    }
    constexpr size_t kMaxRom = 64u * 1024u * 1024u;
    bool found = false;
    struct archive_entry *entry = nullptr;
    int headerResult;
    while (!found && (headerResult = archive_read_next_header(ar, &entry)) != ARCHIVE_EOF &&
           headerResult >= ARCHIVE_WARN)
    {
        const char *name = archive_entry_pathname_utf8(entry);
        if (!name) name = archive_entry_pathname(entry);
        if (!name || archive_entry_filetype(entry) != AE_IFREG)
            continue;
        const std::string entryName = name;
        if (!IsRomName(entryName))
            continue;
        const auto expectedSize = archive_entry_size(entry);
        if (archive_entry_size_is_set(entry) && expectedSize > static_cast<la_int64_t>(kMaxRom))
            continue;
        out.clear();
        if (expectedSize > 0)
            out.reserve(static_cast<size_t>(expectedSize));
        uint8_t chunk[64 * 1024];
        la_ssize_t read;
        while ((read = archive_read_data(ar, chunk, sizeof(chunk))) > 0 &&
               static_cast<size_t>(read) <= kMaxRom - out.size())
            out.insert(out.end(), chunk, chunk + read);
        found = read == 0 && !out.empty() && out.size() <= kMaxRom;
        if (found) {
            member = std::filesystem::u8path(entryName).filename().u8string();
            tico_debug_log("Loaded %s from %s", entryName.c_str(), path.c_str());
        }
    }
    archive_read_free(ar);
    return found;
}

//==============================================================================
// Game Loading
//==============================================================================

bool TicoCore::LoadGame(const std::string &path)
{
    tico_debug_log("=== TicoCore::LoadGame ===");
    tico_debug_log("  path: %s", path.c_str());

    m_gamePath = path;

    if (!m_initialized)
    {
        tico_debug_log("Not initialized, calling Init()");
        if (!Init())
        {
            tico_debug_log("ERROR: Init() failed");
            return false;
        }
    }

    tico_debug_log("Opening ROM file...");

    // need_fullpath = false: load ROM into memory. A .zip, .7z or .rar holds
    // the ROM, which the core needs unpacked.
#ifdef WOPLAY_GENESIS
    // CD descriptors must keep their sibling tracks. Cartridge archives need a physical member path.
    m_contentPath = path;
    if (IsArchivePath(path)) {
        std::string member;
        if (!ReadRomFromArchive(path, m_romData, -1, member)) return false;
        const auto dir = std::filesystem::u8path(woplay_host::directory("cache")) / "content" / woplay_host::currentGameId();
        TicoSafeFile::MakeDirs(dir.u8string());
        m_contentPath = (dir / std::filesystem::u8path(member).filename()).u8string();
        if (!TicoSafeFile::Write(m_contentPath, m_romData.data(), m_romData.size(), 0)) return false;
    } else if (TicoConfig::CURRENT_SLUG=="md") {
        if (!ReadRomFile(path,m_romData,-1)) return false;
    }
    retro_game_info gameInfo{};
    gameInfo.path = m_contentPath.c_str();
#elif defined(WOPLAY_DISC_CORE)
    retro_game_info gameInfo{};
    gameInfo.path = path.c_str();
#else
    int descriptor = -1;
#ifdef __ANDROID__
    const AndroidRomDocument document(path);
    descriptor = document.descriptor;
    if (descriptor == AndroidRomDocument::unavailable) {
        tico_debug_log("ERROR: Original ROM document is unavailable: %s", path.c_str());
        return false;
    }
#endif
    std::string member;
    if (IsArchivePath(path))
    {
        if (!ReadRomFromArchive(path, m_romData, descriptor, member))
        {
            tico_debug_log("ERROR: No ROM found in %s", path.c_str());
            return false;
        }
    }
    else if (!ReadRomFile(path, m_romData, descriptor))
    {
        return false;
    }
    tico_debug_log("ROM size: %zu bytes (%.1f MB)", m_romData.size(),
                   m_romData.size() / (1024.0 * 1024.0));

    struct retro_game_info gameInfo = {};
#ifndef WOPLAY_GBA_LINK
    // Region autodetection and HD pack lookup use the name of the actual game.
    const auto contentPath = member.empty() ? path : (std::filesystem::u8path(path).parent_path()/std::filesystem::u8path(member)).u8string();
    gameInfo.path = contentPath.c_str();
#else
    gameInfo.path = path.c_str();
#endif
    gameInfo.data = m_romData.data();
    gameInfo.size = m_romData.size();
#endif


    tico_debug_log("Calling retro_load_game...");
    tico_debug_log("  gameInfo.path = %s", gameInfo.path);
    tico_debug_log("  gameInfo.size = %zu", gameInfo.size);

    if (!retro_load_game(&gameInfo))
    {
        tico_debug_log("ERROR: retro_load_game failed");
        return false;
    }
    tico_debug_log("retro_load_game succeeded");

    // Get AV info
    tico_debug_log("Getting AV info...");
    struct retro_system_av_info avInfo = {};
    retro_get_system_av_info(&avInfo);

    m_frameWidth = avInfo.geometry.base_width;
    m_frameHeight = avInfo.geometry.base_height;
#ifdef WOPLAY_PSP
    if (!m_frameWidth || !m_frameHeight) { m_frameWidth = 480; m_frameHeight = 272; }
#endif
    m_aspectRatio = avInfo.geometry.aspect_ratio > 0
                        ? avInfo.geometry.aspect_ratio
                        : (float)m_frameWidth / m_frameHeight;
    m_fps = avInfo.timing.fps > 0 ? avInfo.timing.fps : 60.0;
    m_sampleRate = avInfo.timing.sample_rate > 0 ? avInfo.timing.sample_rate : 44100.0;

    tico_debug_log("AV info: %dx%d @ %.2f fps, %.0f Hz, aspect %.3f",
             m_frameWidth, m_frameHeight, m_fps, m_sampleRate, m_aspectRatio);

    // Set controller
    tico_debug_log("Setting controller port devices...");
    retro_set_controller_port_device(0, RETRO_DEVICE_JOYPAD);
#if defined(WOPLAY_SATURN)
    for (unsigned port=0; port<TicoInputPorts; ++port) {
        const auto key="yabasanshiro_pad"+std::to_string(port+1);
        retro_set_controller_port_device(port, GetConfigValue(key,"digital")=="analog" ? RETRO_DEVICE_ANALOG : RETRO_DEVICE_JOYPAD);
    }
#elif defined(WOPLAY_PSP)
    // A PSP has one controller.
#elif defined(WOPLAY_SNES9X)
    const auto mouse = GetConfigValue("snes9x_mouse_port", "off");
    m_mousePort = mouse == "1" ? 0 : mouse == "2" ? 1 : -1;
    const bool multitap = GetConfigValue("snes9x_multitap", "disabled") == "enabled";
    if (m_mousePort == 0) retro_set_controller_port_device(0, RETRO_DEVICE_MOUSE);
    retro_set_controller_port_device(1, m_mousePort == 1 ? RETRO_DEVICE_MOUSE :
        multitap ? RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 0) : RETRO_DEVICE_JOYPAD);
#else
    retro_set_controller_port_device(1, RETRO_DEVICE_JOYPAD);
    retro_set_controller_port_device(2, RETRO_DEVICE_JOYPAD);
    retro_set_controller_port_device(3, RETRO_DEVICE_JOYPAD);
#endif

    m_gameLoaded = true;
    m_memoryGame = ++memoryGameSequence;
    m_paused = false;
    tico_debug_log("LoadGame: Complete!");

    // Load native save data, falling back to legacy .srm saves when needed.
    LoadSaveData();
    LoadRtcData();

    LoadCheats();
    std::error_code guardError;
    if (std::filesystem::is_regular_file(std::filesystem::u8path(CheatFilePath(".crashguard")),guardError))
    {
        m_cheatsRecovered = true;
        tico_debug_log("CHEATS: the previous session ended uncleanly with cheats on");
    }
    DisarmCheatGuard();
    if(m_cheatsRecovered)SaveCheatSwitches();
    else RestoreCheatSwitches();

    return true;
}

void TicoCore::UnloadGame()
{
    ClearRewind();
    DiscardLoadUndo();
    ClearSearchFreezes();
#ifdef __SWITCH__
    StopSixAxis();
#endif
    if (!m_gameLoaded)
        return;

    SavePersistent();
    SaveCheatSwitches();
    DisarmCheatGuard(); // a clean exit, whatever cheats were on

    // retro_unload_game must run before DestroyHWRenderContext
    tico_debug_log("Calling retro_unload_game...");
    if (!woplay_host::active()) tico::PlaytimeFlush(); // the game's last seconds
    retro_unload_game();
    m_memoryMaps.clear();
    tico_debug_log("retro_unload_game done");

    m_gameLoaded = false;

}

//==============================================================================
// Frame execution
//==============================================================================

void TicoCore::RunFrame()
{
    if (!m_gameLoaded || m_paused)
        return;

#if defined(WOPLAY_PSP_MEMSTICK) && defined(_WIN32)
    wo_psp_allow_cheats(!IsHardcoreActive());
#endif
    ApplySearchFreezes();
    retro_run();
    ApplySearchFreezes();
    ++m_rewindFrame;
    if (woplay_host::active()) woplay_host::frame();
    else tico::PlaytimeFrame(); // this frame's time to the player's playtime

    // RetroAchievements frame tick
    if (m_rcClient) {
        rc_client_do_frame(m_rcClient);
    }
    
    // Process async badge uploads
    ProcessPendingBadgeUploads();
    
    // Execute pending RA callbacks on main thread
    std::vector<std::function<void()>> cbs;
    {
        std::lock_guard<std::mutex> lock(m_raCallbackMutex);
        cbs = std::move(m_raPendingCallbacks);
    }
    for(auto& cb : cbs) cb();
}

#ifdef WOPLAY_GENESIS
extern "C" size_t tico_netplay_extra_size();
extern "C" void tico_netplay_read_extra(uint8_t*);
extern "C" void tico_netplay_write_extra(const uint8_t*);
extern "C" size_t tico_netplay_sram_size();
#endif

namespace {
constexpr unsigned netplayMemory[]={RETRO_MEMORY_SAVE_RAM,RETRO_MEMORY_RTC};
size_t netplayMemorySize(unsigned kind){
#ifdef WOPLAY_GENESIS
    // Genesis Plus GX reports only the portion of SRAM that has changed during play.
    if (kind==RETRO_MEMORY_SAVE_RAM) return tico_netplay_sram_size();
#endif
    return retro_get_memory_size(kind);
}
size_t netplayStateSize(size_t size){
    for (auto kind:netplayMemory) size+=netplayMemorySize(kind);
#ifdef WOPLAY_GENESIS
    size+=tico_netplay_extra_size();
#endif
    return size;
}
}

std::vector<uint8_t> TicoCore::CaptureNetplayState() const
{
    const auto size=m_gameLoaded?retro_serialize_size():0;
    if (!size || netplayStateSize(size)>4*1024*1024) return {};
    std::vector<uint8_t> state(netplayStateSize(size));
    if (!retro_serialize(state.data(),size)) return {};
    auto* cursor=state.data()+size;
    for (const auto kind:netplayMemory) {
        const auto bytes=netplayMemorySize(kind);
        if (!bytes) continue;
        const auto* memory=retro_get_memory_data(kind);
        if (!memory) return {};
        std::memcpy(cursor,memory,bytes);
        cursor+=bytes;
    }
#ifdef WOPLAY_GENESIS
    tico_netplay_read_extra(cursor);
#endif
    return state;
}

bool TicoCore::RestoreNetplayState(const std::vector<uint8_t>& state)
{
    const auto size=m_gameLoaded?retro_serialize_size():0;
    if (!size || state.size()!=netplayStateSize(size) || !retro_unserialize(state.data(),size)) return false;
    const auto* cursor=state.data()+size;
    for (const auto kind:netplayMemory) {
        const auto bytes=netplayMemorySize(kind);
        if (!bytes) continue;
        auto* memory=retro_get_memory_data(kind);
        if (!memory || bytes>static_cast<size_t>(state.data()+state.size()-cursor)) return false;
        std::memcpy(memory,cursor,bytes);
        cursor+=bytes;
    }
#ifdef WOPLAY_GENESIS
    if (static_cast<size_t>(state.data()+state.size()-cursor)!=tico_netplay_extra_size()) return false;
    tico_netplay_write_extra(cursor);
#endif
    return true;
}

bool TicoCore::CanStartNetplay() const
{
    return m_gameLoaded && !IsHardcoreActive() && m_searchFreezes.empty() &&
        std::none_of(m_cheats.begin(),m_cheats.end(),[](const Cheat& cheat){return cheat.enabled;});
}

void TicoCore::RunNetplayFrame(uint16_t first,uint16_t second)
{
    ClearInputs();
    for (unsigned button=0;button<16;++button) {
        SetInputState(0,button,(first>>button)&1);
        SetInputState(1,button,(second>>button)&1);
    }
    retro_run();
    if (woplay_host::active()) woplay_host::frame();
}

void TicoCore::Reset()
{
    ClearRewind();
    DiscardLoadUndo();
    ClearSearchFreezes();
    if (m_gameLoaded)
    {
        retro_reset();
#ifdef WOPLAY_GBA_LINK
        if (m_audioFlushCallback) m_audioFlushCallback();
#endif
        m_memoryGame = ++memoryGameSequence;
        // achievement progress restarts with the game
        if (m_rcClient)
            rc_client_reset(m_rcClient);
    }
}

//==============================================================================
// Cheats
//==============================================================================
extern "C" {
// mGBA's libretro core (tico additions): each cheat in a set of its own, with
// cheats hooking the same ROM address sharing one hook, and a reset that
// restores the ROM bytes hooks patched. retro_cheat_set/retro_cheat_reset
// merge every cheat into one set and leave breakpoints behind, which freezes
// games combining cheats that share a master code.
int tico_add_cheat_set(const char* name, const char* const* lines, int nLines, const char* directive);
bool tico_validate_cheat_set(const char* const* lines, int nLines, const char* directive);
void tico_cheat_reset(void);
#ifdef WOPLAY_GENESIS
bool tico_validate_genesis_cheat(const char* code);
#endif
}

// sdmc:/tico/cheats/gba/<game><extension>
std::string TicoCore::CheatFilePath(const char *extension) const
{
    if (woplay_host::active()) return woplay_host::cheatsFile(extension);
    std::string name = m_gamePath;
    const size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos)
        name = name.substr(slash + 1);
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos)
        name = name.substr(0, dot);
    const std::string dir = "sdmc:/tico/cheats/" + TicoConfig::CURRENT_SLUG + "/";
    TicoConfig::MakeDirs(dir);
    return dir + name + extension;
}

// mGBA's .cheats: "# Name" starts a cheat, its code lines follow, and "!..."
// lines are directives ("!GSAv1"/"!PARv3" pick the codec, "!disabled" is
// ignored since every cheat starts off).
namespace {
struct InvalidCheatFormat : std::runtime_error {
    using std::runtime_error::runtime_error;
};

std::string invalidCheatMessage(const std::string& examples,bool flashcart=false){
    return std::string(flashcart?"烧录卡格式不兼容。":"")+"金手指代码格式不对，示例 "+
           examples.substr(0,examples.find(" / "));
}

std::size_t cheatNumber(std::string_view text) {
    if(text.empty())throw InvalidCheatFormat("Invalid cheat number");
    std::size_t value=0;
    const auto parsed=std::from_chars(text.data(),text.data()+text.size(),value);
    if(parsed.ec!=std::errc{}||parsed.ptr!=text.data()+text.size()||value>4096)
        throw InvalidCheatFormat("Invalid cheat number");
    return value;
}

#ifdef WOPLAY_GBA_LINK
bool isGbaCheatDirective(std::string_view line) {
    return line=="!GSAv1" || line=="!GSAv1 raw" ||
           line=="!PARv3" || line=="!PARv3 raw";
}

const char* gbaCheatDirective(const TicoCore::Cheat& cheat) {
    if (TicoConfig::CURRENT_SLUG!="gba") return nullptr;
    const auto found=std::find_if(cheat.directives.rbegin(),cheat.directives.rend(),isGbaCheatDirective);
    return found==cheat.directives.rend()?nullptr:found->c_str()+1;
}

std::vector<std::string> gbaCheatLines(const std::vector<std::string>& codes) {
    const auto hex=[](std::string_view digits) {
        return std::all_of(digits.begin(),digits.end(),[](unsigned char ch){return std::isxdigit(ch);});
    };
    std::vector<std::string> lines;
    for (auto code:codes) {
        // A plus can separate the two words of a code or consecutive codes.
        std::replace(code.begin(),code.end(),'+',' ');
        std::istringstream input(code);
        for (std::string word; input>>word;) {
            const auto width=word.size();
            if ((width==11 || width==13 || width==17) && word[8]==':') {
                const std::string_view raw(word);
                if (!hex(raw.substr(0,8)) || !hex(raw.substr(9))) return {};
            } else if (width==8 && hex(word)) {
                std::string operand;
                if (!(input>>operand) || (operand.size()!=4 && operand.size()!=8) || !hex(operand)) return {};
                word+=' ';
                word+=operand;
            } else {
                if ((width!=12 && width!=16) || !hex(word)) return {};
                word.insert(8,1,' ');
            }
            lines.push_back(std::move(word));
        }
    }
    return lines;
}
#endif

std::vector<std::string> splitCheatCodes(const std::string& content)
{
    std::string lines=content;
    std::replace(lines.begin(),lines.end(),'+','\n');
    std::istringstream input(lines);
    std::vector<std::string> result;
    for(std::string line;std::getline(input,line);){
        line=TicoUtils::Trim(line);
        if(!line.empty())result.push_back(std::move(line));
    }
    return result;
}
}

std::vector<TicoCore::Cheat> TicoCore::ReadCheats(const std::string& path)
{
    const auto source=std::filesystem::u8path(path);
    std::ifstream file(source,std::ios::binary);
    if(!file)throw std::runtime_error("无法读取金手指文件");
    const auto length=std::filesystem::file_size(source);
    if(length>2*1024*1024)throw std::runtime_error("Cheat file exceeds 2 MiB");
    std::vector<Cheat> entries;
    std::map<std::string,std::string> records;
    Cheat current;
    bool have=false,retroArch=false,firstLine=true;
#ifdef WOPLAY_GBA_LINK
    const bool gba=TicoConfig::CURRENT_SLUG=="gba";
    std::string nextDirective;
#endif
#ifdef WOPLAY_PSP
    bool cwCheat=false;
#endif
    for(std::string line;std::getline(file,line);){
        if(firstLine && line.compare(0,3,"\xEF\xBB\xBF")==0)line.erase(0,3);
        firstLine=false;
        const auto text=TicoUtils::Trim(line);
        if(text.empty())continue;
        if(text.front()=='[' && text.back()==']')
            throw InvalidCheatFormat("检测到烧录卡或 INI 金手指文件");
        if(text.rfind("//",0)==0||text.front()==';')continue;
#ifdef WOPLAY_PSP
        if(text.rfind("_S ",0)==0 || text.rfind("_G ",0)==0){cwCheat=true;continue;}
        if(text.rfind("//",0)==0 || text[0]==';' || (cwCheat && text[0]=='#'))continue;
        if(text.rfind("_C0 ",0)==0 || text.rfind("_C1 ",0)==0) {
            cwCheat=true;
            if(have)entries.push_back(std::move(current));
            current=Cheat{}; current.name=text.substr(4); have=true;
            continue;
        }
#endif
        if(text[0]=='#'){
            if(have)entries.push_back(std::move(current));
            current=Cheat{};
            current.name=TicoUtils::Trim(text.substr(1));
#ifdef WOPLAY_GBA_LINK
            if (!nextDirective.empty()) {
                current.directives.push_back(std::move(nextDirective));
                nextDirective.clear();
            }
#endif
            have=true;
        }else if(text[0]=='!'){
#ifdef WOPLAY_GBA_LINK
            // Desktop mGBA writes the codec before the header. WoPlay also
            // accepts codec directives directly below the header.
            if (gba && isGbaCheatDirective(text) && (!have || !current.codes.empty())) {
                nextDirective=text;
                continue;
            }
#endif
            if(have && text=="!WoPlayPinned")current.pinned=true;
            else if(have && text!="!disabled")current.directives.push_back(text);
        }else if(const auto eq=text.find('=');eq!=std::string::npos&&text.rfind("cheat",0)==0){
            retroArch=true;
            const auto raw=TicoUtils::Trim(text.substr(eq+1));
            const auto parsed=nlohmann::json::parse(raw,nullptr,false);
            records[TicoUtils::Trim(text.substr(0,eq))]=parsed.is_string()?parsed.get<std::string>():raw;
        }else if(!retroArch){
            if(!have){
                current.name="Cheat";
#ifdef WOPLAY_GBA_LINK
                if (!nextDirective.empty()) {
                    current.directives.push_back(std::move(nextDirective));
                    nextDirective.clear();
                }
#endif
                have=true;
            }
            current.codes.push_back(text);
        }
    }
    if(file.bad())throw std::runtime_error("Cannot read cheat file");
    if(!retroArch){
        if(have)entries.push_back(std::move(current));
        return entries;
    }
    entries.clear();
    std::map<std::size_t,std::string> matches;
    for(const auto& [key,value]:records){
        if(key.size()<=10||key.compare(key.size()-5,5,"_code")!=0)continue;
        const auto number=cheatNumber(std::string_view(key).substr(5,key.size()-10));
        if(!matches.emplace(number,key).second)throw InvalidCheatFormat("Duplicate cheat number");
    }
    if(const auto declared=records.find("cheats");declared!=records.end()){
        if(cheatNumber(declared->second)!=matches.size())
            throw InvalidCheatFormat("金手指条目数量与文件声明不一致");
    }else if(matches.empty())throw InvalidCheatFormat("文件缺少 cheatN_code");
    for(const auto& [number,key]:matches){
        const auto prefix=key.substr(0,key.size()-5);
        Cheat entry;
        entry.name=records[prefix+"_desc"];
#ifdef WOPLAY_GBA_LINK
        if (gba) {
            const auto& code=records.at(key);
            entry.codes=gbaCheatLines({code});
            if (entry.codes.empty() && !code.empty()) entry.codes.push_back(code);
        } else
#endif
        entry.codes=splitCheatCodes(records.at(key));
        entry.directives=splitCheatCodes(records[prefix+"_woplay_directives"]);
        entry.pinned=records[prefix+"_woplay_pinned"]=="true";
        if(entry.name.empty())entry.name="Cheat "+std::to_string(number+1);
        entries.push_back(std::move(entry));
    }
    return entries;
}

#if defined(WOPLAY_PSP_MEMSTICK) && defined(_WIN32)
static void UpdatePspLocalCodes(const std::vector<TicoCore::Cheat>& entries)
{
    std::string text;
    for (const auto& entry : entries) {
        text += "_C0 local\n";
        for (const auto& code : entry.codes) {
            if (code.rfind("_L ", 0) != 0) text += "_L ";
            text += code + "\n";
        }
    }
    wo_psp_local_codes(text.c_str());
}
#endif

void TicoCore::LoadCheats()
{
    m_cheats.clear();
#ifdef WOPLAY_PSP
    m_pspWrites.clear();
#endif
    try {m_cheats=ReadCheats(CheatFilePath(".cheats"));}
    catch(const std::exception& error){tico_debug_log("CHEATS: %s",error.what());}
#if defined(WOPLAY_PSP_MEMSTICK) && defined(_WIN32)
    UpdatePspLocalCodes(m_cheats);
#endif
}

void TicoCore::RestoreCheatSwitches()
{
    if(IsHardcoreActive()||woplay_host::option("remember_cheat_switches","disabled")!="enabled")return;
    try {
        std::ifstream stream(std::filesystem::u8path(woplay_host::cheatSwitchFile()),std::ios::binary);
        if(!stream)return;
        const auto saved=nlohmann::json::parse(stream);
        if(saved.value("file",std::string{})!=CheatFilePath(".cheats"))return;
        for(const auto& entry:saved.at("enabled")){
            const auto index=entry.at("index").get<std::size_t>();
            if(index>=m_cheats.size())continue;
            auto& cheat=m_cheats[index];
            if(entry.at("name")==cheat.name&&entry.at("codes")==cheat.codes)cheat.enabled=true;
        }
        ApplyCheats();
    } catch(const std::exception& error) {
        tico_debug_log("CHEATS: could not restore switch states: %s",error.what());
    }
}

void TicoCore::SaveCheatSwitches()
{
    const auto path=woplay_host::cheatSwitchFile();
    if(path.empty()||IsHardcoreActive())return;
    if(woplay_host::option("remember_cheat_switches","disabled")!="enabled"){
        std::error_code ignored;
        std::filesystem::remove(std::filesystem::u8path(path),ignored);
        return;
    }
    std::error_code directoryError;
    std::filesystem::create_directories(std::filesystem::u8path(path).parent_path(),directoryError);
    if(directoryError){
        tico_debug_log("CHEATS: could not create switch state directory: %s",directoryError.message().c_str());
        return;
    }
    auto enabled=nlohmann::json::array();
    for(std::size_t i=0;i<m_cheats.size();++i){
        const auto& cheat=m_cheats[i];
        if(cheat.enabled)enabled.push_back({{"index",i},{"name",cheat.name},{"codes",cheat.codes}});
    }
    const auto record=nlohmann::json{{"file",CheatFilePath(".cheats")},{"enabled",std::move(enabled)}}.dump();
    if(!TicoSafeFile::Write(path,record.data(),record.size(),0))
        tico_debug_log("CHEATS: could not save switch states");
}

void TicoCore::OpenCheats(const std::string& path)
{
    if(IsHardcoreActive())return;
    std::vector<Cheat> imported;
    try{
        if(!path.empty()){
            imported=ReadCheats(path);
            for(auto& entry:imported)ValidateCheat(entry);
        }
    }catch(const InvalidCheatFormat& error){
        const std::string detail=error.what();
        throw std::runtime_error(invalidCheatMessage(CheatFormatExamples(),detail.find("烧录卡")!=std::string::npos));
    }
    const auto chosen=woplay_host::chooseCheatFile(path);
    m_cheats=path.empty()?ReadCheats(chosen):std::move(imported);
    ApplyCheats();
    RestoreCheatSwitches();
}

void TicoCore::SaveCheats(std::vector<Cheat> entries)
{
    if(IsHardcoreActive())return;
    std::ostringstream out;
    const auto file=CheatFilePath(".cheats");
    if(std::filesystem::u8path(file).extension()==".cheats"){
        for(const auto& entry:entries){
            out<<"# "<<entry.name<<'\n';
            if(entry.pinned)out<<"!WoPlayPinned\n";
            for(const auto& line:entry.directives)out<<line<<'\n';
            for(const auto& line:entry.codes)out<<line<<'\n';
            out<<'\n';
        }
    }else{
        out<<"cheats = "<<nlohmann::json(std::to_string(entries.size())).dump()<<'\n';
        for(std::size_t i=0;i<entries.size();++i){
            const auto& entry=entries[i];
            const auto prefix="cheat"+std::to_string(i);
            const auto joined=[](const auto& lines){
                std::string text;
                for(const auto& line:lines){if(!text.empty())text+='+';text+=line;}
                return text;
            };
            out<<prefix<<"_desc = "<<nlohmann::json(entry.name).dump()<<'\n';
            out<<prefix<<"_code = "<<nlohmann::json(joined(entry.codes)).dump()<<'\n';
            out<<prefix<<"_enable = \"false\"\n";
            if(entry.pinned)out<<prefix<<"_woplay_pinned = \"true\"\n";
            if(!entry.directives.empty())
                out<<prefix<<"_woplay_directives = "<<nlohmann::json(joined(entry.directives)).dump()<<'\n';
        }
    }
    const auto data=out.str();
    if(!TicoSafeFile::Write(file,data.data(),data.size(),1))throw std::runtime_error("Cannot save cheat file");
    m_cheats=std::move(entries);
    ApplyCheats();
    SaveCheatSwitches();
}

std::vector<TicoCore::WorkRam> TicoCore::SearchableMemory() const
{
    std::vector<WorkRam> regions;
    if(!m_gameLoaded||IsHardcoreActive())return regions;
    // The menu runs on the emulation thread between frames. Copy RAM without retaining pointers.
    for(unsigned i=0;i<2;++i){
        const std::uint8_t* data=nullptr;
        std::size_t size=0;
        std::uint32_t address=0,bank=0;
        if(tico_work_ram(i,&data,&size,&address,&bank))
            regions.push_back({address,bank,{data,data+size}});
    }
    return regions;
}

bool TicoCore::WriteSearchMemory(std::uint32_t address,std::uint32_t bank,unsigned width,std::uint32_t value)
{
    if(!m_gameLoaded||IsHardcoreActive()||!tico_write_work_ram(address,bank,width,value))return false;
    if(const auto it=m_searchFreezes.find({address,bank});it!=m_searchFreezes.end())
        it->second={width,value};
    return true;
}

bool TicoCore::SetSearchFreeze(std::uint32_t address,std::uint32_t bank,unsigned width,
                               std::uint32_t value,bool enabled)
{
    if(!enabled){m_searchFreezes.erase({address,bank});return true;}
    if(!m_gameLoaded||IsHardcoreActive()||!tico_write_work_ram(address,bank,width,value))return false;
    m_searchFreezes[{address,bank}]={width,value};
    return true;
}

void TicoCore::ApplySearchFreezes()
{
    if(IsHardcoreActive()) return;
#ifdef WOPLAY_PSP
    for (const auto& write : m_pspWrites)
        tico_write_work_ram(write.address, 0, write.width, write.value);
#endif
    for(const auto& [key,freeze]:m_searchFreezes)
        tico_write_work_ram(key.first,key.second,freeze.width,freeze.value);
}

#ifdef WOPLAY_PSP
bool TicoCore::DecodePspWrite(const std::string& code, PspWrite& write)
{
    const auto word = [](std::string token, std::uint32_t& value) {
        if (token.rfind("0x", 0)==0 || token.rfind("0X", 0)==0) token.erase(0,2);
        if (token.size()!=8 || token.find_first_not_of("0123456789abcdefABCDEF")!=std::string::npos) return false;
        value = static_cast<std::uint32_t>(std::stoul(token, nullptr, 16));
        return true;
    };
    std::istringstream input(code);
    std::string first, second, extra;
    if (!(input>>first) || (first=="_L" && !(input>>first))) return false;
    std::uint32_t command;
    if (!(input>>second) || input>>extra || !word(first,command) || !word(second,write.value)) return false;
    const auto type = command >> 28;
    if (type > 2) return false;
    write.width = type==2 ? 4 : type==1 ? 2 : write.value>0xffff ? 4 : write.value>0xff ? 2 : 1;
    const auto offset = command & 0x0fffffff;
    if (offset > 0x03800000 - write.width) return false;
    write.address = 0x08800000 + offset;
    return true;
}
#endif
#ifdef WOPLAY_DISC_CORE
bool TicoCore::ValidDiscCheat(const std::string& code)
{
#ifdef WOPLAY_PSP
    PspWrite write{};
    return DecodePspWrite(code, write);
#else
    const auto hex = [](unsigned char ch) { return std::isxdigit(ch) != 0; };
    return code.size()==13 && code[8]==' ' && (code[0]=='1'||code[0]=='3'||code[0]=='D'||code[0]=='d')
        && std::all_of(code.begin(),code.begin()+8,hex) && std::all_of(code.begin()+9,code.end(),hex);
#endif
}
#endif
#ifdef WOPLAY_SNES9X
bool TicoCore::ValidSnesCheat(const std::string& code)
{
    const auto hex = [](unsigned char c) { return std::isxdigit(c) != 0; };
    if (code.size() == 8) return std::all_of(code.begin(),code.end(),hex);
    if (code.size() != 9) return false;
    const unsigned split = code[4] == '-' ? 4 : 6;
    return (split == 4 || code[6] == ':') &&
        std::all_of(code.begin(),code.begin()+split,hex) &&
        std::all_of(code.begin()+split+1,code.end(),hex);
}
#endif
#ifdef WOPLAY_FCEUMM
bool TicoCore::ValidNesCheat(std::string& code)
{
    std::transform(code.begin(), code.end(), code.begin(), [](unsigned char c) {return char(std::toupper(c));});
    const auto hex = [](unsigned char c) {return std::isxdigit(c) != 0;};
    if (code.size() == 7 && code[4] == ':')
        return std::all_of(code.begin(),code.begin()+4,hex) && std::all_of(code.begin()+5,code.end(),hex);
    if (code.size() == 10 && code[4] == '?' && code[7] == ':')
        return std::all_of(code.begin(),code.begin()+4,hex) && std::all_of(code.begin()+5,code.begin()+7,hex) && std::all_of(code.begin()+8,code.end(),hex);
    if ((code.size() == 6 || code.size() == 8) && code.find_first_not_of("APZLGITYEOXUKSVN") == std::string::npos)
        return true;
    return code.size() == 8 && std::all_of(code.begin(),code.end(),hex);
}
#endif

std::string TicoCore::CheatFormatExamples() const
{
#if defined(WOPLAY_FCEUMM)
    return "0010:03 / 0010?00:03 / Game Genie SXIOPO / PAR 00001003";
#elif defined(WOPLAY_SNES9X)
    return "7E0010:03 / Game Genie C2A0-AD6D / PAR 7E001003";
#elif defined(WOPLAY_GENESIS)
    if(TicoConfig::CURRENT_SLUG=="md")return "FF0010:0003 / Game Genie AJBT-AA4Y / PAR";
    return "C010:03 / Game Genie 123-456-789";
#elif defined(WOPLAY_PSP)
    return "CWCheat _L 0x00000010 0x00000003";
#elif defined(WOPLAY_SATURN)
    return "Action Replay 36000010 0003";
#else
    if(TicoConfig::CURRENT_SLUG!="gba")return "C010:03 / Game Genie 00A-17B-C49 / GameShark 010310C0";
    return "02000000:01 / CodeBreaker 82000000 0001 / GameShark、PAR 12345678 9ABCDEF0";
#endif
}

void TicoCore::ValidateCheat(Cheat& cheat) const
{
    bool valid=!cheat.codes.empty();
#ifdef WOPLAY_GBA_LINK
    if (TicoConfig::CURRENT_SLUG=="gba") {
        auto normalized=gbaCheatLines(cheat.codes);
        if (normalized.empty()) throw InvalidCheatFormat(invalidCheatMessage(CheatFormatExamples()));
        cheat.codes=std::move(normalized);
    }
    std::vector<const char*> lines;
    for(const auto& code:cheat.codes){
        if(code.find_first_not_of("0123456789ABCDEFabcdef:- \t")!=std::string::npos)valid=false;
        lines.push_back(code.c_str());
    }
    valid=valid&&tico_validate_cheat_set(lines.data(),static_cast<int>(lines.size()),gbaCheatDirective(cheat));
#else
    for(auto& code:cheat.codes){
#if defined(WOPLAY_FCEUMM)
        valid=valid&&ValidNesCheat(code);
#elif defined(WOPLAY_SNES9X)
        valid=valid&&ValidSnesCheat(code);
#elif defined(WOPLAY_GENESIS)
        std::transform(code.begin(),code.end(),code.begin(),[](unsigned char ch){return char(std::toupper(ch));});
        valid=valid&&tico_validate_genesis_cheat(code.c_str());
#elif defined(WOPLAY_DISC_CORE)
        valid=valid&&ValidDiscCheat(code);
#endif
    }
#endif
    if(!valid)throw InvalidCheatFormat(invalidCheatMessage(CheatFormatExamples()));
}

void TicoCore::ApplyCheats()
{
    if (!m_gameLoaded)
        return;
#if defined(WOPLAY_PSP)
#if defined(WOPLAY_PSP_MEMSTICK) && defined(_WIN32)
    UpdatePspLocalCodes(m_cheats);
#endif
    m_pspWrites.clear();
#elif !defined(WOPLAY_GBA_LINK)
    retro_cheat_reset();
#else
    tico_cheat_reset(); // also restores what the previous batch patched
#endif
    int applied = 0;
    for (const Cheat &cheat : m_cheats)
    {
        if (!cheat.enabled || cheat.codes.empty())
            continue;
#ifdef WOPLAY_DISC_CORE
        if (!std::all_of(cheat.codes.begin(),cheat.codes.end(),ValidDiscCheat)) continue;
#ifdef WOPLAY_PSP
        for (const auto& code : cheat.codes) {
            PspWrite write{};
            if (DecodePspWrite(code,write)) m_pspWrites.push_back(write);
        }
        ++applied;
#else
        for (const auto& code : cheat.codes) retro_cheat_set(applied++,true,code.c_str());
#endif
#elif defined(WOPLAY_GENESIS)
        for (auto code : cheat.codes) {
            std::transform(code.begin(),code.end(),code.begin(),[](unsigned char ch){return char(std::toupper(ch));});
            if(tico_validate_genesis_cheat(code.c_str()))retro_cheat_set(applied++,true,code.c_str());
        }
#elif defined(WOPLAY_SNES9X)
        for (const auto& code : cheat.codes)
            if (ValidSnesCheat(code)) retro_cheat_set(applied++, true, code.c_str());
#elif defined(WOPLAY_FCEUMM)
        for (auto code : cheat.codes) {
            if (ValidNesCheat(code)) retro_cheat_set(applied++, true, code.c_str());
        }
#else
        const bool gba=TicoConfig::CURRENT_SLUG=="gba";
        const auto normalized=gba?gbaCheatLines(cheat.codes):std::vector<std::string>{};
        const auto& codes=gba?normalized:cheat.codes;
        std::vector<const char *> lines;
        for (const auto& code:codes)
            lines.push_back(code.c_str());
        const int result=tico_add_cheat_set(cheat.name.c_str(),lines.data(),static_cast<int>(lines.size()),
                                           gbaCheatDirective(cheat));
        tico_debug_log("CHEATS: '%s' -> %d",cheat.name.c_str(),result);
        if (result==0) ++applied;
#endif
    }
    if (applied > 0)
        ArmCheatGuard();
    else
        DisarmCheatGuard();
}

void TicoCore::ToggleCheat(size_t index)
{
    if (index >= m_cheats.size() || IsHardcoreActive())
        return;
#ifdef WOPLAY_GBA_LINK
    if (!m_cheats[index].enabled && TicoConfig::CURRENT_SLUG=="gba") ValidateCheat(m_cheats[index]);
#endif
    m_cheats[index].enabled = !m_cheats[index].enabled;
    ApplyCheats();
    SaveCheatSwitches();
}

// A marker listing the cheats on, removed on a clean exit: found at the next
// launch, it means the session froze or was killed with them on.
void TicoCore::ArmCheatGuard()
{
    const auto marker=std::filesystem::u8path(CheatFilePath(".crashguard"));
    std::error_code ignored;
    std::filesystem::create_directories(marker.parent_path(),ignored);
    std::ofstream out(marker,std::ios::trunc);
    for (const Cheat &cheat : m_cheats)
        if (cheat.enabled)
            out << cheat.name << "\n";
}

void TicoCore::DisarmCheatGuard()
{
    if (!m_gamePath.empty()){
        std::error_code ignored;
        std::filesystem::remove(std::filesystem::u8path(CheatFilePath(".crashguard")),ignored);
    }
}

bool TicoCore::IsHardcoreActive() const
{
    return m_rcClient && rc_client_get_hardcore_enabled(m_rcClient);
}

bool TicoCore::CanPause(int &secondsRemaining)
{
    secondsRemaining = 0;
    if (!m_gameLoaded || !IsHardcoreActive())
        return true;
    uint32_t framesRemaining = 0;
    if (rc_client_can_pause(m_rcClient, &framesRemaining))
        return true;
    const double fps = m_fps > 0.0 ? m_fps : 60.0;
    secondsRemaining = (int)((framesRemaining + fps - 1.0) / fps);
    if (secondsRemaining < 1)
        secondsRemaining = 1;
    return false;
}

void TicoCore::Idle()
{
    ProcessPendingBadgeUploads();
    std::vector<std::function<void()>> cbs;
    {
        std::lock_guard<std::mutex> lock(m_raCallbackMutex);
        cbs = std::move(m_raPendingCallbacks);
    }
    for (auto &cb : cbs)
        cb();
    if (m_rcClient)
        rc_client_idle(m_rcClient);
}

void TicoCore::Pause() { m_paused = true; }
void TicoCore::Resume() { m_paused = false; }

//==============================================================================
// Input
//==============================================================================

void TicoCore::SetInputState(unsigned port, unsigned id, bool pressed)
{
    if (port < TicoInputPorts && id < 16)
    {
        m_inputState[port][id] = pressed;
    }
}

void TicoCore::SetAnalogState(unsigned port, unsigned index, unsigned id, int16_t value)
{
#ifdef WOPLAY_SATURN
    if (port < TicoInputPorts && index == RETRO_DEVICE_INDEX_ANALOG_BUTTON &&
        (id == RETRO_DEVICE_ID_JOYPAD_L2 || id == RETRO_DEVICE_ID_JOYPAD_R2))
        m_triggerPressure[port][id - RETRO_DEVICE_ID_JOYPAD_L2] = value;
#endif
    if (port < TicoInputPorts && index < 2 && id < 2)
    {
        m_analogState[port][index][id] = value;
    }
}

void TicoCore::ClearInputs()
{
#ifdef WOPLAY_SATURN
    memset(m_triggerPressure, 0, sizeof(m_triggerPressure));
#endif
    memset(m_inputState, 0, sizeof(m_inputState));
    memset(m_analogState, 0, sizeof(m_analogState));
}

//==============================================================================
// Save States
//==============================================================================

// rc_client's achievement progress (hit counts, measured values) for a state
// file, so loading it restores where every achievement stood.
static std::string ProgressPath(const std::string &statePath)
{
    return statePath + ".ra";
}

bool TicoCore::SaveState(const std::string &path)
{
    if (!m_gameLoaded)
        return false;

    size_t size = retro_serialize_size();
    if (size == 0)
    {
        tico_debug_log("SaveState: size 0");
        return false;
    }

    std::vector<uint8_t> data(size);
    if (!retro_serialize(data.data(), size))
    {
        tico_debug_log("ERROR: retro_serialize failed");
        return false;
    }

    // the slot's previous state stays in backups/ (one level)
    const bool written = TicoSafeFile::Write(path, data.data(), size, kStateBackups);
    if (!written)
    {
        tico_debug_log("ERROR: Failed to write save state: %s", path.c_str());
        return false;
    }
    tico_debug_log("Saved state to %s", path.c_str());

    const std::string progressPath = ProgressPath(path);
    const size_t progressSize = m_rcClient ? rc_client_progress_size(m_rcClient) : 0;
    std::vector<uint8_t> progress(progressSize);
    if (progressSize > 0 &&
        rc_client_serialize_progress_sized(m_rcClient, progress.data(), progressSize) == RC_OK)
    {
        if (FILE *pf = TicoSafeFile::Open(progressPath, "wb"))
        {
            fwrite(progress.data(), 1, progressSize, pf);
            fclose(pf);
        }
    }
    else
    {
        // a stale file would restore progress from an older state
        TicoSafeFile::Remove(progressPath);
    }
    return written;
}

TicoCore::RuntimeSnapshot TicoCore::CaptureRuntimeSnapshot() const
{
    RuntimeSnapshot snapshot;
    snapshot.state.resize(retro_serialize_size());
    if(snapshot.state.empty()||!retro_serialize(snapshot.state.data(),snapshot.state.size()))return {};
    if(m_rcClient){
        snapshot.progress.resize(rc_client_progress_size(m_rcClient));
        if(!snapshot.progress.empty()&&
           rc_client_serialize_progress_sized(m_rcClient,snapshot.progress.data(),snapshot.progress.size())!=RC_OK)
            snapshot.progress.clear();
    }
    return snapshot;
}

bool TicoCore::RestoreRuntimeSnapshot(const RuntimeSnapshot& snapshot)
{
    if(snapshot.state.empty()||!retro_unserialize(snapshot.state.data(),snapshot.state.size()))return false;
    if(m_rcClient&&(snapshot.progress.empty()||
       rc_client_deserialize_progress_sized(m_rcClient,snapshot.progress.data(),snapshot.progress.size())!=RC_OK))
        rc_client_deserialize_progress_sized(m_rcClient,nullptr,0);
    return true;
}

bool TicoCore::UndoLoadState()
{
    if(!m_gameLoaded||IsHardcoreActive()||!CanUndoLoadState())return false;
    const auto snapshot=std::move(m_beforeLoad);
    DiscardLoadUndo();
    if(m_audioFlushCallback)m_audioFlushCallback();
    if(!RestoreRuntimeSnapshot(snapshot))return false;
    ClearInputs();
    ClearRewind();
    ApplySearchFreezes();
    retro_run();
    ApplySearchFreezes();
    return true;
}

bool TicoCore::LoadState(const std::string &path, bool rememberBeforeLoad)
{
    if (!m_gameLoaded)
        return false;

    // RetroAchievements hardcore forbids loading states.
    if (IsHardcoreActive())
    {
        tico_debug_log("LoadState: refused, hardcore mode is active");
        return false;
    }

    std::vector<uint8_t> data;
    if (!TicoSafeFile::ReadAll(path,data) || data.empty())
    {
        tico_debug_log("LoadState: File not found: %s", path.c_str());
        return false;
    }

    const size_t fileSize = data.size();

    // Flush audio
    if (m_audioFlushCallback)
    {
        tico_debug_log("Resetting SDL audio device...");
        m_audioFlushCallback();
    }

    auto before=rememberBeforeLoad ? CaptureRuntimeSnapshot() : RuntimeSnapshot{};
    bool success = retro_unserialize(data.data(), fileSize);

    if (success)
    {
        m_beforeLoad=std::move(before);
        ClearRewind();
        tico_debug_log("Loaded state from %s", path.c_str());
        // Restore achievement progress with the state; a state saved without
        // it resets progress, so nothing from the abandoned timeline counts.
        if (m_rcClient)
        {
            std::vector<uint8_t> progress;
            if (FILE *pf = TicoSafeFile::Open(ProgressPath(path), "rb"))
            {
                fseek(pf, 0, SEEK_END);
                const long progressSize = ftell(pf);
                fseek(pf, 0, SEEK_SET);
                if (progressSize > 0)
                {
                    progress.resize((size_t)progressSize);
                    if (fread(progress.data(), 1, progress.size(), pf) != progress.size())
                        progress.clear();
                }
                fclose(pf);
            }
            if (progress.empty() ||
                rc_client_deserialize_progress_sized(m_rcClient, progress.data(), progress.size()) != RC_OK)
                rc_client_deserialize_progress_sized(m_rcClient, nullptr, 0);
        }
        tico_debug_log("Running one frame to force display update...");
        retro_run();
    }
    else
    {
        if(!before.state.empty())RestoreRuntimeSnapshot(before);
        tico_debug_log("ERROR: retro_unserialize failed");
    }
    return success;
}

void TicoCore::RewindImage::pixel(unsigned x, unsigned y, uint8_t *out) const
{
    const uint8_t *row = data.data() + y * pitch;
    switch (format)
    {
    case RETRO_PIXEL_FORMAT_XRGB8888:
    {
        uint32_t p;
        memcpy(&p, row + x * 4, 4);
        out[0] = (p >> 16) & 0xFF;
        out[1] = (p >> 8) & 0xFF;
        out[2] = p & 0xFF;
        break;
    }
    case RETRO_PIXEL_FORMAT_0RGB1555:
    {
        uint16_t p;
        memcpy(&p, row + x * 2, 2);
        out[0] = ((p >> 10) & 0x1F) * 255 / 31;
        out[1] = ((p >> 5) & 0x1F) * 255 / 31;
        out[2] = (p & 0x1F) * 255 / 31;
        break;
    }
    default: // RGB565
    {
        uint16_t p;
        memcpy(&p, row + x * 2, 2);
        out[0] = ((p >> 11) & 0x1F) * 255 / 31;
        out[1] = ((p >> 5) & 0x3F) * 255 / 63;
        out[2] = (p & 0x1F) * 255 / 31;
        break;
    }
    }
    out[3] = 255;
}

void TicoCore::ClearRewind()
{
#ifdef WOPLAY_PSP
    m_pendingRewind = {};
#endif
    m_rewind.clear();
    m_rewindBytes=0;
    m_rewindFrame=0;
}

void TicoCore::RecordRewind(const RewindImage& image, int intervalMs, int maximum)
{
    if(!m_gameLoaded||IsHardcoreActive()){
        ClearRewind();
        return;
    }
    constexpr std::size_t byteLimit=RewindByteLimit;
    const auto pointLimit=static_cast<std::size_t>(std::clamp(maximum,1,600));
    const auto interval=std::max(1L,std::lround(intervalMs*.001*std::max(1.0,m_fps)));
    const auto discardOldest=[&]{
        m_rewindBytes-=m_rewind.front().size();
        m_rewind.pop_front();
    };
    while(m_rewind.size()>pointLimit)discardOldest();
#ifdef WOPLAY_PSP
    // PSP states can exceed the entire history budget. Keep only one uncompressed job in flight.
    if(m_pendingRewind.valid()){
        if(m_pendingRewind.wait_for(std::chrono::seconds(0))!=std::future_status::ready)return;
        auto saved=m_pendingRewind.get();
        if(!saved.state.empty()&&saved.size()<=byteLimit){
            while(!m_rewind.empty()&&(m_rewindBytes+saved.size()>byteLimit||m_rewind.size()>=pointLimit))discardOldest();
            m_rewindBytes+=saved.size();
            m_rewind.push_back(std::move(saved));
        }
    }
#endif
    if(image.data.empty()||(!m_rewind.empty()&&m_rewindFrame-m_rewind.back().frame<static_cast<std::uint64_t>(interval)))return;
    const auto stateSize=retro_serialize_size();
    const auto progressSize=m_rcClient?rc_client_progress_size(m_rcClient):0;
#ifdef WOPLAY_PSP
    if(!stateSize||stateSize>128*1024*1024)return;
#else
    if(!stateSize||image.data.size()>byteLimit||stateSize>byteLimit-image.data.size()||
       progressSize>byteLimit-image.data.size()-stateSize)return;
#endif
    RewindPoint point;
    point.state.resize(stateSize);
    if(!retro_serialize(point.state.data(),stateSize))return;
    if(progressSize){
        point.progress.resize(progressSize);
        if(rc_client_serialize_progress_sized(m_rcClient,point.progress.data(),progressSize)!=RC_OK)
            point.progress.clear();
    }
    point.frame=m_rewindFrame;
    point.image=image;
#ifdef WOPLAY_PSP
    m_pendingRewind=std::async(std::launch::async,[point=std::move(point)]() mutable {
        std::vector<uint8_t> compressed(ZSTD_compressBound(point.state.size()));
        auto n=ZSTD_compress(compressed.data(),compressed.size(),point.state.data(),point.state.size(),1);
        if(ZSTD_isError(n))return RewindPoint{};
        compressed.resize(n);
        compressed.shrink_to_fit();
        point.state=std::move(compressed);
        return std::move(point);
    });
#else
    while(!m_rewind.empty()&&(m_rewindBytes+point.size()>byteLimit||m_rewind.size()>=pointLimit))discardOldest();
    m_rewindBytes+=point.size();
    m_rewind.push_back(std::move(point));
#endif
}

bool TicoCore::RewindStep()
{
    return !m_rewind.empty()&&RestoreRewind(m_rewind.size()-1,false);
}

double TicoCore::RewindSeconds(std::size_t index) const
{
    return (m_rewindFrame-m_rewind.at(index).frame)/std::max(1.0,m_fps);
}

bool TicoCore::RestoreRewind(std::size_t index, bool protectCurrent)
{
    if(!m_gameLoaded||IsHardcoreActive()||index>=m_rewind.size())return false;
    std::vector<std::uint8_t> backup;
    if(protectCurrent){
        backup.resize(retro_serialize_size());
        if(backup.empty()||!retro_serialize(backup.data(),backup.size()))return false;
    }
    const auto& point=m_rewind[index];
#ifdef WOPLAY_PSP
    const auto n=ZSTD_getFrameContentSize(point.state.data(),point.state.size());
    if(!n||n>128*1024*1024)return false;
    std::vector<uint8_t> decoded(n);
    if(ZSTD_decompress(decoded.data(),n,point.state.data(),point.state.size())!=n)return false;
    m_pendingRewind={};
    if(!retro_unserialize(decoded.data(),decoded.size())){
#else
    if(!retro_unserialize(point.state.data(),point.state.size())){
#endif
        if(!backup.empty())retro_unserialize(backup.data(),backup.size());
        else ClearRewind();
        return false;
    }
    if(m_rcClient&&(point.progress.empty()||rc_client_deserialize_progress_sized(m_rcClient,point.progress.data(),point.progress.size())!=RC_OK))
        rc_client_deserialize_progress_sized(m_rcClient,nullptr,0);
    ClearInputs();
    m_rewindFrame=point.frame;
    const auto& frame=point.image;
    m_frameWidth=frame.width;
    m_frameHeight=frame.height;
    if(m_videoCallback)m_videoCallback(frame.data.data(),frame.width,frame.height,frame.pitch,frame.format);
    while(m_rewind.size()>index){
        m_rewindBytes-=m_rewind.back().size();
        m_rewind.pop_back();
    }
    return true;
}

//==============================================================================
// Libretro Callbacks
//==============================================================================

bool TicoCore::EnvironmentCallback(unsigned cmd, void *data)
{
    if (!s_instance)
        return false;
    return s_instance->HandleEnvironment(cmd, data);
}

void TicoCore::VideoRefreshCallback(const void *data, unsigned width,
                                    unsigned height, size_t pitch)
{
    if (!s_instance)
        return;
    s_instance->HandleVideoRefresh(data, width, height, pitch);
}

void TicoCore::AudioSampleCallback(int16_t left, int16_t right)
{
    if (s_instance && s_instance->m_audioSampleCallback)
    {
        s_instance->m_audioSampleCallback(left, right);
    }
}

size_t TicoCore::AudioSampleBatchCallback(const int16_t *data, size_t frames)
{
    if (s_instance && s_instance->m_audioSampleBatchCallback)
    {
        return s_instance->m_audioSampleBatchCallback(data, frames);
    }
    return frames;
}

void TicoCore::InputPollCallback()
{
#ifdef WOPLAY_SNES9X
    auto* core = s_instance;
    if (!core || !core->UsingMouse()) return;
    int dx = 0, dy = 0;
    const auto buttons = SDL_GetRelativeMouseState(&dx, &dy);
    const int port = core->m_mousePort;
    const auto motion = [&](int delta, unsigned axis) {
        const int stick = core->m_analogState[port][0][axis];
        return int16_t(std::clamp(delta + (std::abs(stick) > 6000 ? stick / 4096 : 0), -127, 127));
    };
    core->m_mouseInput[RETRO_DEVICE_ID_MOUSE_X] = motion(dx, 0);
    core->m_mouseInput[RETRO_DEVICE_ID_MOUSE_Y] = motion(dy, 1);
    core->m_mouseInput[RETRO_DEVICE_ID_MOUSE_LEFT] = (buttons & SDL_BUTTON_LMASK) || core->m_inputState[port][RETRO_DEVICE_ID_JOYPAD_B];
    core->m_mouseInput[RETRO_DEVICE_ID_MOUSE_RIGHT] = (buttons & SDL_BUTTON_RMASK) || core->m_inputState[port][RETRO_DEVICE_ID_JOYPAD_A];
#endif
}

int16_t TicoCore::InputStateCallback(unsigned port, unsigned device,
                                     unsigned index, unsigned id)
{
    if (!s_instance)
        return 0;
    return s_instance->HandleInputState(port, device, index, id);
}

void TicoCore::LogCallback(enum retro_log_level level, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);

    char buffer[1024];
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);

    size_t len = strlen(buffer);
    if (len > 0 && buffer[len - 1] == '\n')
        buffer[len - 1] = '\0';

    switch (level)
    {
    case RETRO_LOG_ERROR:
        LOG_ERROR("CORE", "%s", buffer);
        break;
    case RETRO_LOG_WARN:
        LOG_WARN("CORE", "%s", buffer);
        break;
    case RETRO_LOG_INFO:
        LOG_INFO("CORE", "%s", buffer);
        break;
    default:
        LOG_DEBUG("CORE", "%s", buffer);
        break;
    }
}

#ifdef __SWITCH__
namespace
{
// The vibration motors of the controller a port reads, set up again whenever
// another controller (or the same one held differently) takes it.
struct RumblePad
{
    HidNpadIdType id = HidNpadIdType_No1;
    u32 style = 0;
    s32 count = 0;
    HidVibrationDeviceHandle handles[2] = {};
    HidVibrationValue values[2] = {};
};
RumblePad s_rumble[4];

// The controller a port reads: player 1 is the handheld Joy-Con when no
// controller is player 1, as the input does.
bool RumbleTarget(unsigned port, HidNpadIdType &id, u32 &style)
{
    id = static_cast<HidNpadIdType>(HidNpadIdType_No1 + port);
    u32 styles = hidGetNpadStyleSet(id);
    if (port == 0 && !styles)
    {
        id = HidNpadIdType_Handheld;
        styles = hidGetNpadStyleSet(id);
    }
    for (u32 tag : {(u32)HidNpadStyleTag_NpadHandheld, (u32)HidNpadStyleTag_NpadFullKey,
                    (u32)HidNpadStyleTag_NpadJoyDual, (u32)HidNpadStyleTag_NpadJoyLeft,
                    (u32)HidNpadStyleTag_NpadJoyRight})
        if (styles & tag)
        {
            style = tag;
            return true;
        }
    return false; // nothing there, or a controller without HD rumble
}
} // namespace
#endif

bool TicoCore::SetRumbleStateCallback(unsigned port, enum retro_rumble_effect effect, uint16_t strength)
{
#ifdef __SWITCH__
    if (port >= 4)
        return false;
    HidNpadIdType id;
    u32 style;
    if (!RumbleTarget(port, id, style))
        return false;
    RumblePad &pad = s_rumble[port];
    if (!pad.count || pad.id != id || pad.style != style)
    {
        pad = RumblePad();
        const s32 count = (style == HidNpadStyleTag_NpadJoyLeft || style == HidNpadStyleTag_NpadJoyRight) ? 1 : 2;
        if (R_FAILED(hidInitializeVibrationDevices(pad.handles, count, id, (HidNpadStyleTag)style)))
            return false;
        pad.id = id;
        pad.style = style;
        pad.count = count;
        for (HidVibrationValue &value : pad.values)
        {
            value.freq_low = 160.0f;
            value.freq_high = 320.0f;
        }
    }
    // Controls > Vibration and Vibration strength
    float amplitude = 0.0f;
    if (SwitchFrontend::TicoConfig::GetConfigValue("vibration", "enabled") != "disabled")
    {
        const int percent = std::clamp(
            std::atoi(SwitchFrontend::TicoConfig::GetConfigValue("vibration_strength", "100").c_str()), 0, 100);
        amplitude = (float)strength / 65535.0f * (float)percent / 100.0f;
    }
    for (s32 i = 0; i < pad.count; ++i)
    {
        if (effect == RETRO_RUMBLE_STRONG)
            pad.values[i].amp_low = amplitude;
        else if (effect == RETRO_RUMBLE_WEAK)
            pad.values[i].amp_high = amplitude;
    }
    return R_SUCCEEDED(hidSendVibrationValues(pad.handles, pad.values, pad.count));
#else
    (void)port;
    (void)effect;
    (void)strength;
    return false;
#endif
}

void TicoCore::StopRumble()
{
#ifdef __SWITCH__
    for (RumblePad &pad : s_rumble)
    {
        if (!pad.count)
            continue;
        for (HidVibrationValue &value : pad.values)
            value.amp_low = value.amp_high = 0.0f;
        hidSendVibrationValues(pad.handles, pad.values, pad.count);
    }
#endif
}

//==============================================================================
// Thread waits callback
//==============================================================================
bool TicoCore::ClearThreadWaitsCallback(unsigned cmd, void *data)
{
    // No-op stub — must exist to prevent NULL dereference in threaded renderer
    (void)cmd;
    (void)data;
    return true;
}

//==============================================================================
// Instance Callbacks - Environment Handler
//==============================================================================

bool TicoCore::HandleEnvironment(unsigned cmd, void *data)
{
    unsigned base_cmd = cmd & 0xFF;
    
    switch (cmd)
    {
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
    {
        auto *cb = (struct retro_log_callback *)data;
        cb->log = LogCallback;
        return true;
    }

    case RETRO_ENVIRONMENT_GET_CURRENT_SOFTWARE_FRAMEBUFFER:
        return false; // The frontend uploads the software frame supplied by the core.
    case RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE:
    {
        auto *sensors = (struct retro_sensor_interface *)data;
        if (!sensors)
            return false;
        sensors->set_sensor_state = SetSensorState;
        sensors->get_sensor_input = GetSensorInput;
        return true;
    }

    case RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE:
    {
        auto *cb = (retro_rumble_interface *)data;
        if (cb) {
            cb->set_rumble_state = SetRumbleStateCallback;
            tico_debug_log("ENV: Provided Rumble Interface");
            return true;
        }
        return false;
    }

    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
    {
        // mGBA joins "<dir>/<bios>": hand it the directory without its slash
        static std::string dir;
#ifdef WOPLAY_PSP
        dir = woplay_host::directory("module") + "/system";
#else
        dir = m_systemDir;
#endif
        while (dir.size() > 1 && dir.back() == '/')
            dir.pop_back();
        *(const char **)data = dir.c_str();
        tico_debug_log("ENV: GET_SYSTEM_DIRECTORY -> %s", m_systemDir.c_str());
        return true;
    }

    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
    {
        *(const char **)data = m_saveDir.c_str();
        tico_debug_log("ENV: GET_SAVE_DIRECTORY -> %s", m_saveDir.c_str());
        return true;
    }

    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
    {
        const enum retro_pixel_format *fmt = (const enum retro_pixel_format *)data;
        if (fmt) {
            m_pixelFormat = *fmt;
            tico_debug_log("ENV: SET_PIXEL_FORMAT to %d", m_pixelFormat);
            return true;
        }
        return false;
    }

    case RETRO_ENVIRONMENT_SET_HW_RENDER:
        // Software rendering only: frames go through TicoShaderChain.
        return false;

    case RETRO_ENVIRONMENT_SET_MEMORY_MAPS:
    {
        const struct retro_memory_map *mem_map = (const struct retro_memory_map *)data;
        m_memoryMaps.clear();
        if (mem_map) {
            for (unsigned i = 0; i < mem_map->num_descriptors; i++) {
                const auto& desc = mem_map->descriptors[i];
                if (desc.ptr) {
                    TicoMemoryMap map;
                    map.start = desc.start;
                    map.length = desc.len;
                    map.ptr = (uint8_t*)desc.ptr;
                    m_memoryMaps.push_back(map);
                }
            }
            tico_debug_log("ENV: SET_MEMORY_MAPS (%u descriptors processed)", mem_map->num_descriptors);
        }
        return true;
    }

    case RETRO_ENVIRONMENT_GET_VARIABLE:
    {
        auto *var = (struct retro_variable *)data;
        if (!var || !var->key)
            return false;

        if (!m_configLoaded)
            LoadConfig();

#ifdef WOPLAY_PSP
        if (std::strcmp(var->key,"ppsspp_backend")==0) { var->value="none"; return true; }
#endif
        auto it = m_configOptions.find(var->key);
        if (it != m_configOptions.end())
        {
            // Settings from older tico builds stored tico's enabled/disabled
            // for every switch; mGBA spells most of its switches ON/OFF (and
            // one yes/no), and reads anything else as off.
            static const std::map<std::string, std::pair<const char *, const char *>> kSwitches = {
                {"mgba_use_bios", {"ON", "OFF"}},          {"mgba_skip_bios", {"ON", "OFF"}},
                {"mgba_sgb_borders", {"ON", "OFF"}},       {"mgba_color_correction", {"GBA", "OFF"}},
                {"mgba_interframe_blending", {"mix", "OFF"}}, {"mgba_force_gbp", {"ON", "OFF"}},
                {"mgba_allow_opposing_directions", {"yes", "no"}},
            };
            const auto sw = kSwitches.find(var->key);
            if (sw != kSwitches.end() && (it->second == "enabled" || it->second == "disabled"))
                it->second = it->second == "enabled" ? sw->second.first : sw->second.second;
            var->value = it->second.c_str();
            return true;
        }

        // Key not found in config - return false so the core uses defaults
        var->value = nullptr;
        return false;
    }

    case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:
    {
        auto *avInfo = (struct retro_system_av_info *)data;
        m_frameWidth = avInfo->geometry.base_width;
        m_frameHeight = avInfo->geometry.base_height;
        if (avInfo->geometry.aspect_ratio > 0)
        {
            m_aspectRatio = avInfo->geometry.aspect_ratio;
        }
        m_fps = avInfo->timing.fps > 0 ? avInfo->timing.fps : 60.0;
        if (avInfo->timing.sample_rate > 0) m_sampleRate = avInfo->timing.sample_rate;
        tico_debug_log("ENV: SET_SYSTEM_AV_INFO: %dx%d @ %.2f fps", m_frameWidth, m_frameHeight, m_fps);
        return true;
    }

    case RETRO_ENVIRONMENT_SET_GEOMETRY:
    {
        auto *geom = (struct retro_game_geometry *)data;
        m_frameWidth = geom->base_width;
        m_frameHeight = geom->base_height;
        if (geom->aspect_ratio > 0)
        {
            m_aspectRatio = geom->aspect_ratio;
        }
        return true;
    }
    
    case RETRO_ENVIRONMENT_SET_MESSAGE:
    {
        auto *msg = (const retro_message *)data;
        if (msg && msg->msg)
        {
            m_osdMessage = msg->msg;
            m_osdFrames = msg->frames;
        }
        return true;
    }
    
    case RETRO_ENVIRONMENT_SET_MESSAGE_EXT:
    {
        auto *msg = (const retro_message_ext *)data;
        if (msg && msg->msg)
        {
            m_osdMessage = msg->msg;
            m_osdFrames = msg->duration;
        }
        return true;
    }

    case RETRO_ENVIRONMENT_GET_CAN_DUPE:
        *(bool *)data = true;
        return true;

    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
        *(bool *)data = m_variablesUpdated;
        m_variablesUpdated = false;
        return true;

    //==================================================================
    // Additional environment commands required by mgba
    //==================================================================

    // GLSM/core options - accept silently
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY:
        return true;

    case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
        return true;

    case RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO:
        return true;

    // Perf interface - return false (no perf counters, core handles NULL gracefully)
    case RETRO_ENVIRONMENT_GET_PERF_INTERFACE:
        return false;

    // Clear thread waits callback - critical for threaded renderer
    // Without this, retro_unload_game crashes on NULL dereference
    case RETRO_ENVIRONMENT_GET_CLEAR_ALL_THREAD_WAITS_CB:
    {
        if (data) {
            *(retro_environment_t *)data = ClearThreadWaitsCallback;
            tico_debug_log("ENV: GET_CLEAR_ALL_THREAD_WAITS_CB provided");
            return true;
        }
        return false;
    }

    // Poll type override - accept silently (used by threaded renderer)
    case RETRO_ENVIRONMENT_POLL_TYPE_OVERRIDE:
        return true;

    // Core options V2 - accept to signal category support
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_V2:
        return true;

    // Core options update display callback
    case RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK:
        return true;

    // Input descriptors - accept silently
    case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
        return true;

    // Support no game - not applicable
    case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
        return true;

    // Get username
    case RETRO_ENVIRONMENT_GET_USERNAME:
        *(const char**)data = "Player";
        return true;

    // Get language
    case RETRO_ENVIRONMENT_GET_LANGUAGE:
        *(unsigned*)data = 0; // English
        return true;

    // Frame time callback
    case RETRO_ENVIRONMENT_SET_FRAME_TIME_CALLBACK:
        return true;



    // Save state in background
    case RETRO_ENVIRONMENT_SET_SAVE_STATE_IN_BACKGROUND:
        return true;

    case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE:
    {
        if (data)
        {
            // 1 = video enabled, 2 = audio enabled
            *(int*)data = 1 | 2;
        }
        return true;
    }

    default:
        // Log unhandled commands for debugging
        static bool logged[100]{};
        if (base_cmd != 47 && base_cmd < 100 && !logged[base_cmd]) {
            logged[base_cmd]=true;
            tico_debug_log("ENV: Unhandled cmd %u (0x%x) -> false", cmd, cmd);
        }
        break;
    }

    return false;
}

void TicoCore::HandleVideoRefresh(const void *data, unsigned width,
                                  unsigned height, size_t pitch)
{
    // NULL data is a frame dupe: the chain keeps showing the previous frame.
    if (!data)
        return;
    m_frameWidth = width;
    m_frameHeight = height;
    if (m_videoCallback)
        m_videoCallback(data, width, height, pitch, m_pixelFormat);
}

int16_t TicoCore::HandleInputState(unsigned port, unsigned device,
                                   unsigned index, unsigned id)
{
    if (port >= TicoInputPorts)
        return 0;

#ifdef WOPLAY_SNES9X
    if (device == RETRO_DEVICE_MOUSE && int(port) == m_mousePort && id < 4)
        return m_mouseInput[id];
#elif defined(WOPLAY_SATURN)
    if (device == RETRO_DEVICE_ANALOG && index == RETRO_DEVICE_INDEX_ANALOG_BUTTON &&
        (id == RETRO_DEVICE_ID_JOYPAD_L2 || id == RETRO_DEVICE_ID_JOYPAD_R2))
        return m_triggerPressure[port][id - RETRO_DEVICE_ID_JOYPAD_L2];
#endif
    if (device == RETRO_DEVICE_JOYPAD)
    {
        if (id < 16)
        {
            return m_inputState[port][id] ? 1 : 0;
        }
    }
    else if (device == RETRO_DEVICE_ANALOG)
    {
        if (index < 2 && id < 2)
        {
            return m_analogState[port][index][id];
        }
    }

    return 0;
}

//==============================================================================
// Configuration
//==============================================================================

void TicoCore::SetOption(const std::string &key, const std::string &value)
{
    std::string &stored = m_configOptions[key];
    if (stored == value)
        return;
#ifdef WOPLAY_PSP
    if (m_gameLoaded && key=="ppsspp_search_page") m_memoryGame=++memoryGameSequence;
#endif
    stored = value;
    m_variablesUpdated = true;
}

void TicoCore::LoadConfig()
{
    if (m_configLoaded) return;
    if (woplay_host::active()) {
        m_configLoaded = true;
        return;
    }

    const char *configPath;
#ifdef __SWITCH__
    configPath = "sdmc:/tico/config/cores/mgba.jsonc";
#else
    configPath = "tico/config/cores/mgba.jsonc";
#endif

    std::ifstream f(configPath);
    if (!f.good())
    {
        tico_debug_log("No config found at %s. Using defaults.", configPath);
        m_configLoaded = true; // Mark as loaded so we don't retry
        return;
    }

    nlohmann::json j = nlohmann::json::parse(f, nullptr, false, true);
    if (j.is_discarded())
    {
        tico_debug_log("ERROR: Failed to parse config at %s", configPath);
        m_configLoaded = true;
        return;
    }

    for (auto &el : j.items())
    {
        if (el.value().is_string())
        {
            m_configOptions[el.key()] = el.value().get<std::string>();
        }
        else if (el.value().is_boolean())
        {
            m_configOptions[el.key()] = el.value().get<bool>() ? "true" : "false";
        }
        else if (el.value().is_number())
        {
            m_configOptions[el.key()] = std::to_string(el.value().get<float>());
        }
    }

    m_configLoaded = true;
    tico_debug_log("Loaded %lu options from %s", m_configOptions.size(), configPath);
}

std::string TicoCore::GetConfigValue(const std::string &key, const std::string &defaultVal)
{
    auto it = m_configOptions.find(key);
    if (it != m_configOptions.end())
    {
        return it->second;
    }
    return defaultVal;
}

bool TicoCore::GetVariable(const char *key, const char **value)
{
    auto it = m_configOptions.find(key);
    if (it != m_configOptions.end())
    {
        *value = it->second.c_str();
        return true;
    }
    return false;
}

void TicoCore::LoadRAConfig()
{
    if (woplay_host::active()) return;
    // tico hands over only a token, in the sealed session (TicoSession.h);
    // the password stays with tico.
    const tico::Session& session = tico::CurrentSession();
    m_raEnabled = session.valid && session.raEnabled && !session.raToken.empty();
    m_raUsername = session.raUsername;
    m_raToken = session.raToken;
    m_raPassword.clear();
    m_raHardcore = session.raHardcore;
    tico_debug_log("RA: Session %s (Enabled: %d, User: %s)",
        session.valid ? "opened" : "missing", m_raEnabled, m_raUsername.c_str());
}

void TicoCore::SaveRAToken(const std::string& token)
{
    // A refreshed token lives for this run only; tico keeps the account's own.
    m_raToken = token;
}

void TicoCore::RAIdentifyGame(rc_client_t* c, TicoCore* core)
{
#ifdef WOPLAY_PSP
    const uint32_t console_id = 41;
#elif defined(WOPLAY_SATURN)
    const uint32_t console_id = 39;
#elif defined(WOPLAY_GENESIS)
    const auto slug = woplay_host::platform();
    const uint32_t console_id = slug == "master-system" ? 11 : slug == "game-gear" ? 15 :
        slug == "sega-cd" ? 9 : slug == "sg-1000" ? 33 : 1;
#elif defined(WOPLAY_SNES9X)
    const uint32_t console_id = 3;
#elif defined(WOPLAY_FCEUMM)
    const uint32_t console_id = 7; // RC_CONSOLE_NINTENDO
#else
    // mGBA runs three consoles: tell them apart from the ROM itself, so a game
    // in an archive is identified too. A GBA header has 0x96 at 0xB2; a Game
    // Boy one sets bit 7 of 0x143 for Color games.
    const std::vector<uint8_t> &rom = core->m_romData;
    uint32_t console_id = 5; // RC_CONSOLE_GAMEBOY_ADVANCE
    if (rom.size() > 0xB2 && rom[0xB2] == 0x96)
        console_id = 5;
    else if (rom.size() > 0x143)
        console_id = (rom[0x143] & 0x80) ? 6 : 4; // RC_CONSOLE_GAMEBOY_COLOR : RC_CONSOLE_GAMEBOY
#endif
    core->m_consoleId = console_id;

    tico_debug_log("RA: Identifying game... (Console ID: %u)", console_id);
    // hashed from the loaded ROM, so a zipped game is recognized too
    rc_client_begin_identify_and_load_game(c, console_id, core->m_gamePath.c_str(),
        core->m_romData.empty() ? nullptr : core->m_romData.data(), core->m_romData.size(),
        [](int result, const char* error_message, rc_client_t* client, void* userdata) {
            TicoCore* core = (TicoCore*)userdata;
            if (result == RC_OK) {
                tico_debug_log("RA: Game loaded and identified!");
                const rc_client_game_t* game = rc_client_get_game_info(client);
                if (game && game->title) {
                    core->PushRANotification("RetroAchievements",
                        std::string("Playing: ") + game->title, "ra_icon");
                }
            } else {
                tico_debug_log("RA: Failed to identify game: %s", error_message ? error_message : "Unknown");
                core->PushRANotification("RetroAchievements", 
                    "Rom hash doesn't match or unable to recognize the game, achievements disabled.", "ra_icon");
            }
        }, core);
}

void TicoCore::RALoginWithPassword(rc_client_t* c, TicoCore* core)
{
    if (core->m_raPassword.empty()) {
        tico_debug_log("RA: No password configured. Continuing without RA.");
        return;
    }
    
    tico_debug_log("RA: Logging in with password...");
    rc_client_begin_login_with_password(c, core->m_raUsername.c_str(), core->m_raPassword.c_str(),
        [](int res, const char* err, rc_client_t* c, void* ud) {
            TicoCore* core = (TicoCore*)ud;
            if (res == RC_OK) {
                const rc_client_user_t* user = rc_client_get_user_info(c);
                if (user && user->token) {
                    tico_debug_log("RA: Password login successful! Saving token...");
                    core->SaveRAToken(user->token);
                } else {
                    tico_debug_log("RA: Password login OK but no token returned");
                }
                RAIdentifyGame(c, core);
            } else {
                tico_debug_log("RA: Password login failed: %s. Continuing without RA.", err ? err : "Unknown");
                core->PushRANotification("RetroAchievements", 
                    "Failed to authenticate, check your username/password and try again.", "ra_icon");
            }
        }, core);
}

void TicoCore::PushRANotification(const std::string& title, const std::string& desc,
                                   const std::string& badge)
{
    RANotification n;
    n.title = title;
    n.description = desc;
    n.badge_name = badge;
    // Badge fetching off in tico: the pop-up shows the placeholder.
    if (!tico::CurrentSession().raBadges) n.badge_name = "ra_icon";
    n.timer = 0.0f;
    
    // Look up badge texture
    if (n.badge_name == "ra_icon") {
        n.textureId = m_raIconTexture;
    } else if (!badge.empty()) {
        n.textureId = GetRABadgeTexture(n.badge_name);
    }
    
    // Cap at 5 visible notifications
    if (m_raNotifications.size() >= 5) {
        m_raNotifications.erase(m_raNotifications.begin());
    }
    m_raNotifications.push_back(std::move(n));
    tico_debug_log("RA: Notification pushed: %s - %s (badge: %s)",
        title.c_str(), desc.c_str(), badge.c_str());
}

ImTextureID TicoCore::GetRABadgeTexture(const std::string& badge_name)
{
    // Check cache first
    auto it = m_raBadgeCache.find(badge_name);
    if (it != m_raBadgeCache.end()) return it->second;
    
    // Try loading from SD card cache
    std::string path = "sdmc:/tico/assets/ra/" + badge_name + ".png";
    int w, h, ch;
    unsigned char* data = stbi_load(path.c_str(), &w, &h, &ch, 4);
    if (data) {
        ImTextureID tex = TicoVulkan::CreateTextureRGBA(data, w, h);
        stbi_image_free(data);
        m_raBadgeCache[badge_name] = tex;
        return tex;
    }
    return ImTextureID_Invalid;
}



void TicoCore::LoadRAIcon()
{
    // Try loading ra.svg - but nanosvg is only in the overlay.
    // Instead, try loading a cached PNG version, or just skip if not available.
    // The SVG will be loaded by the overlay, which has nanosvg.
    tico_debug_log("RA: LoadRAIcon called (will be loaded by overlay)");
}

void TicoCore::ProcessPendingBadgeUploads()
{
    std::vector<std::pair<std::string, std::vector<unsigned char>>> uploads;
    {
        std::lock_guard<std::mutex> lock(m_raBadgeUploadMutex);
        if (m_raPendingBadgeUploads.empty()) return;
        uploads = std::move(m_raPendingBadgeUploads);
    }
    
    for (auto& [name, data] : uploads) {
        int w, h, ch;
        unsigned char* pixels = stbi_load_from_memory(data.data(), (int)data.size(), &w, &h, &ch, 4);
        if (pixels) {
            m_raBadgeCache[name] = TicoVulkan::CreateTextureRGBA(pixels, w, h);
            stbi_image_free(pixels);
        }
    }
}
