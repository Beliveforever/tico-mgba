#pragma once
#include "state_store.hpp"

#include "woplay/emulation/display_config.hpp"

namespace woplay_host {
const StateStore& savedStates();
std::string gameIcon();
std::string gameBackground();
std::string playerAvatar();
namespace emulation = gbastation::emulation;
std::optional<emulation::LaunchWindow> windowPlacement();
const emulation::Module& module();
const emulation::Json& theme();
emulation::Json displaySetting(const std::string& key);
void changeDisplay(const std::string& key, const emulation::Json& value);
void setDisplaySyncExcluded(bool excluded);
void applyDisplayEffects(emulation::DisplayEffectsScope scope);
const emulation::DisplayConfig& displayPreferences();
const std::string& configuredShaderPath();
void updateShaderSettings(const emulation::Json& values);
void editShaderValues(const std::string& reference,const emulation::Json& values);
void shaderFileChanged(const std::string& path);
void clearShaderValues(const std::string& reference);
void previewShader(const std::string& path,const emulation::Json& values);
void changeDisplayScope(const std::string& key, bool apply, const std::string& parameter);
void changeShaderParameter(const std::string& id, const emulation::Json& value);
void resetShaderParameters();
void chooseDisplayPreset(const std::string& id);
void changeCurrentDisplayPreset(const std::string& id,bool remove);
void saveCurrentDisplayPreset(const std::string& name);
emulation::Json setting(const std::string& key, bool game);
bool overrides(const std::string& key);
void changeSetting(const std::string& key, const emulation::Json& value, bool game);
std::size_t promoteSettings(const std::vector<std::string>& keys);
void changeSettingScope(const std::string& key, bool apply);
}
