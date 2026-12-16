#include "core_identity.hpp"
#include "woplay/common/log.hpp"
#ifdef WOPLAY_PSP_MEMSTICK
#include "psp_memstick.hpp"
#endif
#include "session_host.hpp"
#include "session_data.hpp"
#include "woplay/emulation/display_config.hpp"
#include "woplay/emulation/game_storage.hpp"
#include "woplay/emulation/local_profiles.hpp"
#include "woplay/emulation/play_session.hpp"
#include "woplay/emulation/core_logging.hpp"
#include "woplay/emulation/user_storage.hpp"
#include "woplay/emulation/switch_return_heap.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>
#ifdef __SWITCH__
#include <switch.h>
#endif

namespace woplay_host {
namespace fs = std::filesystem;
using emulation::Json;
namespace {
using Clock = std::chrono::steady_clock;
fs::path root, dataRoot, profileDirectory, moduleDirectory;
std::optional<emulation::Session> launch;
emulation::Module core;
emulation::GameStoragePaths storage;
#ifdef WOPLAY_PSP_MEMSTICK
fs::path pspMemoryStick;
#endif
std::string profile, uuid, system, romPath, gameTitle, iconPath, backgroundPath, avatarPath;
std::optional<StateStore> states;
std::string stateError;
Json coreOptions, gameOptions, gameOverrides, themeSnapshot;
RewindSettings rewindPreferences;
std::string globalResumePolicy = "never";
emulation::DisplayConfig displayConfig;
std::uint64_t displayRevision = 0, shaderRevision = 0;
std::string shaderPath, overlayFile, previewPath;
Json previewValues;
bool loaded = false;
emulation::PlaySession play;
fs::path legacyState(int index);
bool present(const fs::path& path);

void reload() {
    Json revisions;
    coreOptions = emulation::resolveConfig(root, core, {}, revisions, false);
    globalResumePolicy = emulation::readJson(core.configFile).value("resume_on_launch",Json("never")) == "always" ? "always" : "never";
    gameOptions = emulation::resolveConfig(root, core, uuid, revisions);
    const auto speed = gameOptions.value("rewind_speed",std::string("2"));
    rewindPreferences = {gameOptions.value("rewind_interval_ms",200),gameOptions.value("rewind_max_frames",90),
                         speed=="0.5"? .5 : speed=="1"? 1. : speed=="4"? 4. : 2.,
                         gameOptions.value("rewind_mode",std::string("hold"))=="visual"};
#ifdef WOPLAY_PSP
    rewindPreferences.intervalMs = 1000 * std::clamp(gameOptions.value("rewind_interval_seconds",2),1,10);
    rewindPreferences.maximum = std::clamp(gameOptions.value("rewind_max_frames",10),5,20);
    rewindPreferences.visual = true;
#endif
    gameOverrides = launchingGame() ? emulation::readJson(emulation::coreGameConfigFile(core,uuid)) : Json::object();
    displayConfig = emulation::resolveDisplay(core,uuid);
    shaderPath = emulation::displayAssetPath(core,root,"shaders",displayConfig.values.at("shaderPreset")).generic_u8string();
    overlayFile = emulation::displayAssetPath(core,root,"overlays",displayConfig.values.at("overlay")).generic_u8string();
    ++displayRevision;
}

void migrateSharedGameFiles() {
    const auto legacy = profileDirectory/"cheats/" WOPLAY_CORE_ID/uuid;
    const auto target = emulation::libraryCheatFile(root,system,uuid);
    fs::create_directories(dataRoot/"cache/cheats"/system);
    if (!emulation::insideDirectory(legacy,profileDirectory)) return;
    const auto oldDisplay = legacy/"game.display.json";
    if (present(oldDisplay) || present(fs::u8path(oldDisplay.generic_u8string()+".bak")))
        emulation::migrateGameDisplay(core,uuid,oldDisplay);
    const auto oldCheats = legacy/"game.cheats";
    if (!fs::exists(target) && present(oldCheats)) {
        fs::create_directories(target.parent_path());
        emulation::copySaveFile(oldCheats,target);
    }
}

std::string text(const Json& value) {
    return value.is_string() ? value.get<std::string>() : value.dump();
}

fs::path importedBatteryFile(const fs::path& directory,const char* extension) {
    auto named=directory/fs::u8path(romPath).stem();
    named+=extension;
    const auto checked=[&](const fs::path& file){
        if(!emulation::insideDirectory(file,directory))throw std::runtime_error("Invalid WoPlay save path");
        return fs::is_regular_file(fs::symlink_status(file));
    };
    // The same legacy file must be selected for both load and save.
    if(checked(named))return named;
    if(std::string_view(extension)==".srm"){
        auto legacy=directory/fs::u8path(romPath).stem();
        legacy+=".sav";
        if(checked(legacy))return legacy;
    }
    auto standard=directory/(std::string("save")+extension);
    if(checked(standard))return standard;
    if(std::string_view(extension)==".srm"){
        standard.replace_extension(".sav");
        if(checked(standard))return standard;
    }
    return named;
}

bool present(const fs::path& path) {
    return (emulation::insideDirectory(path, profileDirectory) ||
           (!storage.savepath.empty()&&emulation::insideDirectory(path,storage.savepath)) ||
           (!storage.stateWritePath.empty()&&emulation::insideDirectory(path,storage.stateWritePath))) && fs::is_regular_file(fs::symlink_status(path));
}


}

bool active() { return launch.has_value(); }
bool launchingGame() { return !uuid.empty(); }
std::string platform() { return system; }
std::string currentProfileId(){return profile;}
std::string currentGameId(){return uuid;}
std::string seatSavePath(const std::string& id){
    emulation::ensureGameStorage(root,system,{uuid},{},id);
    const auto paths=emulation::resolveGameStorage(root,system,uuid,core.id,id);
    const auto& folder=paths.savepath;
    fs::create_directories(folder);
    if(paths.importedSavePath)return importedBatteryFile(folder,".srm").generic_u8string();
    auto path=folder/"save.srm";
    if(!emulation::insideDirectory(path,folder))throw std::runtime_error("无效的机位存档路径");
    return path.generic_u8string();
}
std::string rom() { return romPath; }
std::string title() { return gameTitle; }
RewindSettings rewindSettings() { return rewindPreferences; }
std::string resumePolicy() {
    return gameOverrides.value("resume_on_launch",Json(globalResumePolicy)) == "always" ? "always" : "never";
}
const emulation::Module& module() { return core; }
const Json& theme() { return themeSnapshot; }
std::optional<emulation::LaunchWindow> windowPlacement() {
    return launch ? emulation::launchWindow(*launch) : std::nullopt;
}

bool initialize(int argc, char**) {
    // Homebrew loaders can omit argv[0] when launching without arguments.
    if (argc > 1) return false;
    // On iOS this host is entered repeatedly in the frontend process.
    launch.reset();
    states.reset();
    storage = {};
    stateError.clear();
    uuid.clear();
    romPath.clear();
    gameTitle.clear();
    iconPath.clear();
    backgroundPath.clear();
    avatarPath.clear();
    loaded = false;
    play = {};

#ifdef __SWITCH__
    root = "sdmc:/WoPlay";
#else
#ifdef _WIN32
    const auto* selected = _wgetenv(L"WOPLAY_DATA_ROOT");
#else
    const char* selected = std::getenv("WOPLAY_DATA_ROOT");
#endif
    if (!selected || !*selected) return false;
    root = selected;
#endif
    const auto file = root / "launch/session.bin";
    if (!fs::exists(file)) return false;
    auto current = emulation::readSession(file);
    const auto& request = current.request;
    const auto where = request.find("host");
    if (where == request.end() || !where->is_object() || where->value("core", "") != WOPLAY_CORE_ID)
        return false;
    launch = std::move(current);
    launch->moduleLease = emulation::lockModule(root, WOPLAY_CORE_ID, false);
    const auto& saved = launch->request;
#ifdef __SWITCH__
    emulation::reserveSwitchReturnImage(saved.at("returnProgram").get<std::string>());
#endif
    const auto& host = saved.at("host");
    if (host.at("version") != 1) throw std::runtime_error("Unsupported WoPlay core session");
    system = saved.at("platform");
    emulation::startCoreLogging(root,system,WOPLAY_CORE_ID);
    gbastation::common::log(gbastation::common::LogLevel::Info,"core.session","start id=%s",launch->id.c_str());
    profile = saved.at("profileId");
    profileDirectory = emulation::profileDirectory(root, profile);
    if (!fs::is_regular_file(profileDirectory / "profile.json"))
        throw std::runtime_error("WoPlay player profile is missing");
    const auto player = emulation::readJson(profileDirectory / "profile.json");
    if (player.contains("avatar") && player["avatar"].is_string()) {
        const auto candidate = profileDirectory / fs::u8path(player["avatar"].get<std::string>());
        if (present(candidate)) avatarPath = candidate.generic_u8string();
    }
    try{
        const auto online=emulation::readJson(profileDirectory/"online-account.json");
        if(online.contains("account_id")&&(online.contains("token")||online.contains("protected_token"))){
            const auto info=emulation::readJson(profileDirectory/"online-profile.json");
            if(info.contains("account_id")&&info["account_id"]==online["account_id"]&&info.value("has_avatar",false)){
                const auto cached=profileDirectory/("online-avatar-"+std::to_string(info.value("avatar_revision",0)));
                if(present(cached))avatarPath=cached.generic_u8string();
            }
        }
    }catch(const std::exception&){/* A damaged optional account cache must not prevent a local game from launching. */}
    const auto& status=saved.at("status");
    if(status.is_object()){
        const auto avatar=status.value("playerAvatar",std::string{});
        if(!avatar.empty()&&present(fs::u8path(avatar)))avatarPath=avatar;
    }
    moduleDirectory = root / "modules/" WOPLAY_CORE_ID;
    core = emulation::readModule(moduleDirectory, emulation::hostPlatform());
    dataRoot = root / "system/" WOPLAY_CORE_ID;
    themeSnapshot = host.value("ui", Json::object());
    if (saved.at("enter") == "game") {
        uuid = saved.at("uuid");
        romPath = fs::u8path(host.at("rom").get<std::string>()).generic_u8string();
        gameTitle = host.at("title");
        iconPath = host.value("icon", std::string{});
        backgroundPath = host.value("background", std::string{});
        const auto romFile = fs::u8path(romPath);
        if (!fs::is_regular_file(romFile) || !emulation::supports(core, system, romPath))
            throw std::runtime_error("WoPlay ROM is missing or unsupported");
        if (gameTitle.empty()) gameTitle = romFile.stem().u8string();
        storage = emulation::resolveGameStorage(root, system, uuid, core.id, profile);
#ifdef WOPLAY_PSP_MEMSTICK
        pspMemoryStick = woplay_psp::memoryStick(root, profile, storage, true);
#else
        fs::create_directories(storage.savepath);
#endif
        fs::create_directories(storage.stateWritePath);
        try {
            StateStore store;
            store.open(storage.stateWritePath, legacyState);
            states = std::move(store);
        } catch (const std::exception& error) {
            stateError = error.what();
            std::fprintf(stderr, "WoPlay save states: %s\n", error.what());
        }
        try { migrateSharedGameFiles(); }
        catch (const std::exception& error) { std::fprintf(stderr,"WoPlay game settings migration: %s\n",error.what()); }
        if (storage.stateFallback)
            emulation::writeCoreGameStorage(root, system, uuid, core.id,
                {{"statePath", storage.stateWritePath.generic_u8string()}}, profile);
    }
    fs::create_directories(dataRoot / "cache");
    reload();
    return true;
}

std::string directory(const char* name) {
    const std::string_view kind(name);
    if (kind == "bios") return emulation::biosDirectory(root,WOPLAY_CORE_ID).generic_u8string()+"/";
    if (kind == "cheats") return emulation::cheatDirectory(root,system).generic_u8string();
#ifdef WOPLAY_PSP_MEMSTICK
    if (kind == "save") return pspMemoryStick.generic_u8string() + "/";
#else
    if (kind == "save") return storage.savepath.generic_u8string() + "/";
#endif
    if (kind == "state") return storage.stateWritePath.generic_u8string() + "/";
    if (kind == "cache") return (dataRoot / "cache").generic_u8string();
    if (kind == "module") return moduleDirectory.generic_u8string();
    if (kind == "ui-assets") {
#if defined(WOPLAY_EMBEDDED_IOS)
        return (fs::u8path(launch->request.at("returnProgram").get<std::string>()).parent_path() / "assets").generic_u8string();
#elif defined(__ANDROID__)
        return (root / "assets").generic_u8string();
#else
        return (moduleDirectory / "ui/assets").generic_u8string();
#endif
    }
    if (kind == "overlays") return (root / "overlays").generic_u8string();
    if (kind == "shaders") return (root / "shaders").generic_u8string();
    if (kind == "root") return root.generic_u8string();
    return dataRoot.generic_u8string() + "/";
}

std::string screenshotDirectory() {
    const auto path=storage.savepath/"screenshots";
    if(!launchingGame()||!emulation::insideDirectory(path,storage.savepath))
        throw std::runtime_error("Invalid WoPlay screenshot path");
    return path.generic_u8string();
}

std::string batteryFile(const char* extension, bool loading) {
    if(storage.importedSavePath)return importedBatteryFile(storage.savepath,extension).generic_u8string();
    const auto file = storage.savepath / (std::string("save") + extension);
    if (!emulation::insideDirectory(file, storage.savepath))
        throw std::runtime_error("Invalid WoPlay save path");
    if (!loading || present(file)) return file.generic_u8string();
    auto named = storage.savepath / fs::u8path(romPath).stem();
    named += extension;
    if (present(named)) return named.generic_u8string();
    if (std::string_view(extension) == ".srm") {
        named.replace_extension(".sav");
        if (present(named)) return named.generic_u8string();
    }
    fs::path candidate;
    for (const auto& entry : fs::directory_iterator(storage.savepath)) {
        const auto ext = entry.path().extension();
        if ((ext != extension && (std::string_view(extension) != ".srm" || ext != ".sav")) || !present(entry.path()))
            continue;
        if (!candidate.empty()) return file.generic_u8string();
        candidate = entry.path();
    }
    return candidate.empty() ? file.generic_u8string() : candidate.generic_u8string();
}

namespace {
fs::path legacyState(int index) {
    const auto filename = "slot-" + std::to_string(index + 1) + ".state";
    const auto file = storage.stateWritePath / filename;
    if (!emulation::insideDirectory(file, storage.stateWritePath))
        throw std::runtime_error("Invalid WoPlay state path");
    if (present(file)) return file;
    const auto oldSuffix = ".state" + std::to_string(index);
    auto oldName = fs::u8path(romPath).stem();
    oldName += oldSuffix;
    for (const auto& dir : {storage.stateWritePath, storage.savepath}) {
        for (const auto& name : {fs::path(filename), oldName})
            if (dir==storage.savepath&&storage.importedSavePath){
                const auto file=dir/name;
                if(emulation::insideDirectory(file,dir)&&fs::is_regular_file(fs::symlink_status(file)))return file;
            }else if(present(dir/name))return dir/name;
    }
    return {};
}

StateStore& stateStore() {
    if (!states) throw std::runtime_error(stateError.empty() ? "Save states unavailable" : stateError);
    return *states;
}
}

const StateStore& savedStates() { return stateStore(); }
std::string stateFile(StateGroup group, int slot) {
    return stateStore().entry(group,slot).file.generic_u8string();
}
int saveState(StateGroup group, int slot, const StateStore::Writer& write) {
    return stateStore().save(group, slot, write);
}
void deleteState(StateGroup group, int slot) { stateStore().erase(group, slot); }
void expandStates(StateGroup group) { stateStore().expand(group); }
void renameState(StateGroup group,int slot,const std::string& name) { stateStore().rename(group,slot,name); }
std::string gameIcon() { return iconPath; }
std::string gameBackground() { return backgroundPath; }
std::string playerAvatar() { return avatarPath; }
std::uint64_t sessionSeconds() { return play.seconds(); }

std::string cheatsFile(const char* extension) {
    if (std::string_view(extension) == ".cheats") {
        const auto base=emulation::cheatDirectory(root,system);
        const auto setting=gameOverrides.find("cheatFile");
        const auto value=setting!=gameOverrides.end()&&setting->is_string()?setting->get<std::string>():std::string{};
        if(!value.empty()){
            const auto selected=(base/fs::u8path(value)).lexically_normal();
            if(emulation::insideDirectory(selected,base)&&fs::is_regular_file(fs::symlink_status(selected)))
                return selected.generic_u8string();
        }
        return emulation::libraryCheatFile(root,system,uuid).generic_u8string();
    }
    return (dataRoot/"cache/cheats"/system/(uuid+extension)).generic_u8string();
}

std::string cheatSwitchFile() {
    if(!launchingGame())return {};
    return (profileDirectory/"cheat-switches"/system/(uuid+".json")).generic_u8string();
}

std::string chooseCheatFile(const std::string& source) {
    if(!launchingGame())throw std::runtime_error("No active game");
    const auto base=emulation::cheatDirectory(root,system);
    const auto directory=base/uuid;
    const auto input=fs::u8path(source);
    auto name=input.empty()?fs::u8path(romPath).stem().generic_u8string()+".cht":input.filename().generic_u8string();
#ifdef WOPLAY_PSP
    auto extension=input.extension().u8string();
    std::transform(extension.begin(),extension.end(),extension.begin(),[](unsigned char ch){return char(std::tolower(ch));});
    const bool importingIni=extension==".ini";
    if(importingIni)name=input.stem().u8string()+".cht";
#else
    constexpr bool importingIni=false;
#endif
    auto destination=directory/fs::u8path(name);
    if(name.empty()||!emulation::insideDirectory(directory,base)||
       !emulation::insideDirectory(destination,directory))
        throw std::runtime_error("Invalid cheat file location");
    if(!input.empty()&&!fs::is_regular_file(fs::symlink_status(input)))
        throw std::runtime_error("Cheat file is unavailable");
    fs::create_directories(directory);
    if(!input.empty()&&(importingIni||!emulation::insideDirectory(input,directory))){
        const auto filename=fs::u8path(name);
        for(int i=2;emulation::copySaveFile(input,destination)==emulation::SaveCopy::Conflict;++i)
            destination=directory/fs::u8path(filename.stem().generic_u8string()+"-"+std::to_string(i)+filename.extension().generic_u8string());
    }else if(!input.empty()){
        destination=input;
    }else if(!fs::exists(destination)){
        std::ofstream empty(destination);
        if(!empty)throw std::runtime_error("Cannot create cheat file");
    }
    emulation::updateCoreConfig(core,uuid,[&](Json& config){
        config["cheatFile"]=destination.lexically_relative(base).generic_u8string();
    });
    gameOverrides=emulation::readJson(emulation::coreGameConfigFile(core,uuid));
    return destination.generic_u8string();
}

Json setting(const std::string& key, bool game) {
    const auto& options = game ? gameOptions : coreOptions;
    return options.value(key, Json{});
}

bool overrides(const std::string& key) {
    return gameOverrides.contains(key);
}

std::string option(std::string_view key, std::string_view fallback) {
    const auto found = gameOptions.find(std::string(key));
    return found == gameOptions.end() ? std::string(fallback) : text(*found);
}

std::string optionJson(std::string_view key) {
    if (key == "shader_preset") return Json(previewPath.empty()?shaderPath:previewPath).dump();
    if (key=="shader_parameters" && !previewPath.empty()) return Json{{"@preview",previewValues}}.dump();
    if (key == "shader_parameters") return displayConfig.values.at("shaderParameters").dump();
    return {};
}

void setOptionJson(const std::string& key, const std::string& value) {
    try {
        const auto parsed = Json::parse(value);
        if (key == "resume_on_launch" && launchingGame()) {
            emulation::updateCoreConfig(core,uuid,[&](Json& next) { next[key] = parsed; });
        } else if (key == "shader_preset") {
            changeDisplay("shaderPreset",parsed);
            return;
        } else if (key == "shader_parameters") {
            changeDisplay("shaderParameters",parsed);
            return;
        }
        reload();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "WoPlay display settings: %s\n", error.what());
    }
}

void changeSetting(const std::string& key, const Json& value, bool game) {
    if (game && !launchingGame()) throw std::runtime_error("No active game for this setting");
    emulation::saveOption(core, key, value, game ? uuid : std::string{});
    reload();
}

std::size_t promoteSettings(const std::vector<std::string>& keys) {
    if(!launchingGame())throw std::runtime_error("没有正在运行的游戏");
    const auto count=emulation::promoteGameOptions(core,uuid,keys);
    if(count)reload();
    return count;
}

void changeSettingScope(const std::string& key, bool apply) {
    if (!launchingGame()) return;
    if (key == "resume_on_launch") {
        if (apply && overrides(key))
            emulation::updateCoreConfig(core,{},[](Json& next){next["resume_on_launch"] = resumePolicy();});
        emulation::updateCoreConfig(core,uuid,[&](Json& next){next.erase(key);});
        reload();
        return;
    }
    if (apply && overrides(key)) emulation::saveOption(core,key,gameOptions.at(key));
    changeSetting(key,nullptr,true);
}

Json displaySetting(const std::string& key) {
    const auto& prefs = displayConfig.values;
    if (key == "integer") return std::clamp(prefs.value(key,0), 0, 8);
    if (key == "offsetX") return std::clamp(prefs.value(key,0.F), -1280.F,1280.F);
    if (key == "offsetY") return std::clamp(prefs.value(key,0.F), -720.F,720.F);
    if (key == "scale") return std::clamp(prefs.value(key,1.F), .25F,4.F);
    if (key == "customFrame") return prefs.value(key,Json::object());
    if (key == "keepAspect") return prefs.value("customFrame",Json::object()).value(key,true);
    if (key == "overlayEnabled") return prefs.value(key,false);
    if (key == "shaderEnabled") return prefs.value(key,true);
    if (key == "overlay") return overlayFile;
    if (prefs.contains(key)) return prefs.at(key);
    return prefs.value(key,std::string{});
}

void changeDisplay(const std::string& key, const Json& value) {
    auto stored = value;
    if (!value.is_null() && (key == "overlay" || key == "shaderPreset"))
        stored = emulation::displayAssetReference(core,root,key == "overlay" ? "overlays" : "shaders",
                                                   fs::u8path(value.get<std::string>()));
    if (!stored.is_null()) emulation::editDisplayValues(core,launchingGame()?uuid:std::string{},{{key,stored}});
    else if(launchingGame())emulation::editGameDisplayValue(core,uuid,key,nullptr);
    else emulation::saveDisplayValue(core,{},key,nullptr);
    reload();
}

void setDisplaySyncExcluded(bool excluded) {
    emulation::setDisplaySyncExcluded(core,uuid,excluded);
    reload();
}

void applyDisplayEffects(emulation::DisplayEffectsScope scope) {
    emulation::applyDisplayEffects(core,displayConfig.values,scope);
    reload();
}

const emulation::DisplayConfig& displayPreferences() { return displayConfig; }
std::uint64_t shaderFileRevision(){return shaderRevision;}
void shaderFileChanged(const std::string& path){if(path==shaderPath||path==previewPath){++shaderRevision;++displayRevision;}}
void previewShader(const std::string& path,const Json& values){
    if(path==previewPath&&values==previewValues)return;
    previewPath=path;previewValues=values;++displayRevision;
}
void updateShaderSettings(const Json& values){
    emulation::editDisplayValues(core,launchingGame()?uuid:std::string{},values);reload();
}
void editShaderValues(const std::string& ref,const Json& values){
    emulation::editDisplayShaderValues(core,launchingGame()?uuid:std::string{},ref,values);
    reload();
}
void clearShaderValues(const std::string& ref){emulation::resetDisplayShaderParameters(core,launchingGame()?uuid:std::string{},ref);reload();}
const std::string& configuredShaderPath() { return shaderPath; }
void changeDisplayScope(const std::string& key, bool apply, const std::string& parameter) {
    if (!launchingGame()) return;
    if (key == "preset") {
        if (apply && emulation::resolveDisplay(core).preset != displayConfig.preset)
            emulation::selectDisplayPreset(core,{},displayConfig.preset);
        emulation::restoreGameDisplayPreset(core,uuid);
    } else if (!parameter.empty()) {
        const auto preset = shaderPreferenceKey();
        if (apply) {
            const auto values = displayConfig.values.at("shaderParameters").value(preset,Json::object());
            emulation::editDisplayShaderParameter(core,{},preset,parameter,values.value(parameter,Json{}));
        }
        emulation::editDisplayShaderParameter(core,uuid,preset,parameter,nullptr,true);
    } else {
        if (apply && displayConfig.independent) emulation::saveDisplayValue(core,{},key,displayConfig.values.at(key));
        emulation::editGameDisplayValue(core,uuid,key,nullptr);
    }
    reload();
}

void changeShaderParameter(const std::string& id, const Json& value) {
    emulation::editDisplayShaderParameter(core,launchingGame()?uuid:std::string{},shaderPreferenceKey(),id,value);
    reload();
}
void resetShaderParameters() { emulation::resetDisplayShaderParameters(core,uuid,shaderPreferenceKey()); reload(); }
void chooseDisplayPreset(const std::string& id) {
    if (launchingGame() && id.empty()) emulation::saveDisplayScope(core,uuid,false);
    else emulation::selectDisplayPreset(core,uuid,id);
    reload();
}
void changeCurrentDisplayPreset(const std::string& id,bool remove) {
    emulation::changeDisplayPreset(core,uuid,id,remove);
    reload();
}
void saveCurrentDisplayPreset(const std::string& name) {
    emulation::saveDisplayPreset(core,uuid,name);
    reload();
}
std::string shaderPreferenceKey() { return previewPath.empty()?displayConfig.values.value("shaderPreset",std::string{}):"@preview"; }
std::uint64_t displayConfigRevision() { return displayRevision; }

DisplayGeometry displayGeometry() {
    DisplayGeometry geometry{displaySetting("mode"),displaySetting("integer"),displaySetting("offsetX"),
                             displaySetting("offsetY"),displaySetting("scale")};
    if (geometry.mode == "custom") {
        const auto frame = displaySetting("customFrame");
        const auto width = std::clamp(frame.value("width",0.F),0.F,1.F);
        const auto height = std::clamp(frame.value("height",0.F),0.F,1.F);
        geometry.customFrame = {std::clamp(frame.value("x",0.F),0.F,1.F-width),
                                std::clamp(frame.value("y",0.F),0.F,1.F-height),width,height};
    }
    return geometry;
}

bool shaderEnabled() { return !previewPath.empty() || displaySetting("shaderEnabled").get<bool>(); }
std::string overlayPath() {
    if (!displaySetting("overlayEnabled").get<bool>()) return {};
    return displaySetting("overlay");
}

std::vector<std::pair<std::string, std::string>> nativeOptions(bool running) {
    std::vector<std::pair<std::string, std::string>> values;
    for (const auto& definition : core.options)
        if (definition.key.rfind(WOPLAY_OPTION_PREFIX, 0) == 0 && (!running || !definition.definition.value("restart", false)))
            values.emplace_back(definition.key, option(definition.key));
    return values;
}

void beginGame() {
    loaded = launchingGame();
    play.pause();
}

void frame() {
    if(loaded)play.frame(root,launch->request);
}

void pause() { play.pause(); }

void finish(const std::string& error) {
    if (!launch) return;
    try {
        gbastation::common::log(gbastation::common::LogLevel::Info,"core.session","finish id=%s success=%d return=%d",
            launch->id.c_str(),int(error.empty()),int(launch->request.value("return",false)));
        play.finish(root,launch->request,error.empty());
        loaded=false;
        if (!error.empty()) emulation::status(*launch, "failed", 0, 0, error);
#ifdef __ANDROID__
        std::ofstream(launch->directory / "android-core-complete") << "complete\n";
#endif
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "WoPlay session close: %s\n", failure.what());
    }
#ifdef __SWITCH__
    const auto program = launch->request.value("returnProgram", std::string{});
    if (launch->request.value("return", false) && !program.empty()) {
        const auto args = emulation::switchReturnArguments(*launch,program);
        const Result rc=envSetNextLoad(program.c_str(),args.c_str());
        gbastation::common::log(R_FAILED(rc)?gbastation::common::LogLevel::Error:gbastation::common::LogLevel::Info,
            "core.session","handoff id=%s program=%s result=0x%x",launch->id.c_str(),program.c_str(),unsigned(rc));
    }
#endif
}
}
