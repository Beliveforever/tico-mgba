#include "core_identity.hpp"
#if defined(WOPLAY_PSP_MEMSTICK) && defined(_WIN32)
#include "psp_cheat_bridge.h"
#endif
#include "woplay/common/log.hpp"
#include <SDL.h>
#include "menu_host.hpp"
#ifdef WOPLAY_SATURN
#include "saturn_discs.h"
#endif
#include "link_play.hpp"
#if defined(WOPLAY_HOST) && (defined(WOPLAY_SHARED_NETPLAY) || defined(WOPLAY_GBA_LINK))
#define WOPLAY_LOCAL_PADS
#include "local_play.hpp"
#endif
#ifdef WOPLAY_SHADER_WORKSPACE
#include "shader_workspace.hpp"
#include "netplay.hpp"
#endif
#include "menu_effects.hpp"
#include "session_host.hpp"
#include "session_data.hpp"
#include "TicoCore.h"
#include "TicoSlang.h"
#include "overlay_submission.hpp"
#include <zlib.h>
#include "TicoSafeFile.h"
#include "woplay/emulation/local_profiles.hpp"
#include "TicoUtils.h"
#include "TicoVulkan.h"
#include "woplay/menus/core_menu.hpp"
#include "woplay/common/thread_role.hpp"
#include "woplay/ui_components/opacity.hpp"
#include "woplay/ui_components/text_color_policy.hpp"
#include <algorithm>
#include <ctime>
#include <chrono>
#include <future>
#include <map>
#include <sstream>
#include <sys/stat.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

#ifdef WOPLAY_EMBEDDED_IOS
#include <TargetConditionals.h>
#endif
namespace woplay_menu {
namespace {
using namespace gbastation;
namespace fs = std::filesystem;

class VulkanTextures final : public rendering::RenderBackend {
public:
    rendering::GraphicsApi api() const noexcept override { return rendering::GraphicsApi::Vulkan; }
    const char* name() const noexcept override { return WOPLAY_CORE_NAME " Vulkan"; }
    bool initialize(void*, ImGuiContext&) override { return isReady(); }
    bool isReady() const noexcept override { return TicoVulkan::Ctx().device != VK_NULL_HANDLE; }
    bool beginFrame(const rendering::FrameInfo&) override { return false; }
    void renderDrawData(ImDrawData&) override {}
    bool present() override { return false; }
    void waitIdle() noexcept override { TicoVulkan::WaitIdle(); }
    rendering::TextureHandle createTexture(const rendering::PixelView& pixels) override {
        const std::size_t stride = pixels.size.width * 4;
        if (!pixels.pixels || (pixels.rowStride && pixels.rowStride != stride) ||
            pixels.byteCount < stride * pixels.size.height) return {};
        const auto texture = TicoVulkan::CreateTextureRGBA(pixels.pixels, pixels.size.width, pixels.size.height);
        if (texture == ImTextureID_Invalid) return {};
        textures_.emplace(next_, texture);
        return {next_++};
    }
    bool updateTexture(rendering::TextureHandle, const rendering::PixelView&) override { return false; }
    void destroyTexture(rendering::TextureHandle& handle) noexcept override {
        const auto entry = textures_.find(handle.value);
        if (entry != textures_.end()) {
            TicoVulkan::DestroyTexture(entry->second);
            textures_.erase(entry);
        }
        handle = {};
    }
    ImTextureRef textureRef(rendering::TextureHandle handle) const noexcept override {
        const auto entry = textures_.find(handle.value);
        return entry == textures_.end() ? ImTextureRef{} : ImTextureRef(entry->second);
    }
    void shutdown() noexcept override {
        for (const auto& entry : textures_) TicoVulkan::DestroyTexture(entry.second);
        textures_.clear();
    }
private:
    std::map<std::uint64_t, ImTextureID> textures_;
    std::uint64_t next_ = 1;
};

VulkanTextures textures;
resources::Fonts fonts;
rendering::TextureHandle focusGradient, gameIcon, playerAvatar, overlayTexture, pauseBackgroundTexture;
std::future<resources::Image> pauseBackgroundDecode;
ui::ImageRegion pauseBackground;
std::string overlayFile;
std::map<std::string,ui::ImageRegion> overlayThumbs;
std::future<void> submission;
std::future<std::pair<std::string,resources::Image>> pendingThumbnail;
std::optional<woplay_host::StateRequest> pendingState;
using woplay_host::StateGroup;
using woplay_host::StateOperation;
ui::UiStyle style;
ui::ReadableText readableText;
bool automaticText = false;
std::unique_ptr<menus::CoreMenu> menu;
std::unique_ptr<VulkanMenuEffects> effects;
TicoCore* running = nullptr;
Action pending = Action::None;
#if defined(WOPLAY_EMBEDDED_IOS) && TARGET_OS_SIMULATOR
std::optional<menus::CoreActions> smokeActions;
#endif
ShaderCallbacks shader;
emulation::Json translations;
bool chinese = true;

struct Preview {
    fs::path path;
    rendering::TextureHandle texture;
    menus::StateSlot entry;
};
std::map<std::pair<StateGroup,int>,Preview> previews;

rendering::TextureHandle upload(const resources::Image& image) {
    if (!image) return {};
    return textures.createTexture({image.rgba.data(), image.rgba.size(), 0,
                                  {static_cast<unsigned>(image.width), static_cast<unsigned>(image.height)}});
}

StateGroup groupFor(menus::SlotGroup group) {
    if(group==menus::SlotGroup::Cycle)return StateGroup::Cycle;
    if(group==menus::SlotGroup::Auto)return StateGroup::Resume;
    return StateGroup::Manual;
}

rendering::TextureHandle picture(const std::string& path) {
    if (path.empty()) return {};
    std::string error;
    return upload(resources::loadImageFile(path,error));
}

menus::StateSlot slotPreview(menus::SlotGroup group, int slot) {
    const auto kind = groupFor(group);
    const auto state = woplay_host::savedStates().entry(kind,slot);
    auto& cache = previews[{kind,slot}];
    const auto name=woplay_host::savedStates().name(kind,slot);
    if (cache.path == state.file) {
        cache.entry.name=name;
        return cache.entry;
    }
    textures.destroyTexture(cache.texture);
    cache.path = state.file;
    cache.entry = {};
    cache.entry.name=name;
    if (!state.file.empty()) {
        cache.entry.occupied = true;
        cache.entry.savedAt = translate("已保存");
        const auto time = static_cast<std::time_t>(state.savedAt);
        std::tm local{};
        char formatted[32]{};
#ifdef _WIN32
        const bool localTime = localtime_s(&local, &time) == 0;
#else
        const bool localTime = localtime_r(&time, &local) != nullptr;
#endif
        if (localTime && std::strftime(formatted,sizeof(formatted),"%Y-%m-%d %H:%M:%S",&local))
            cache.entry.savedAt = formatted;
        std::string error;
        const auto image = resources::loadImageFile((state.file.parent_path() / "preview.png").string(),error);
        cache.texture = upload(image);
        if (cache.texture.value)
            cache.entry.image = {textures.textureRef(cache.texture),{0,0},{1,1},{float(image.width),float(image.height)}};
    }
    return cache.entry;
}

void runCommand(menus::CoreCommand command, menus::SlotGroup group, int slot) {
    using C = menus::CoreCommand;
    if(command==C::Exit||command==C::Restart||command==C::Reset)
        common::log(common::LogLevel::Info,"core.menu","command=%s",command==C::Exit?"exit":command==C::Restart?"restart":"reset");
    if(pending==Action::Exit)return;
    switch (command) {
    case C::Resume: pending = Action::Resume; break;
    case C::Reset: pending = Action::Reset; break;
    case C::Restart: pending = Action::Restart; break;
    case C::Exit: pending = Action::Exit; break;
    case C::SaveState: pendingState = {StateOperation::Save,groupFor(group),slot}; break;
    case C::LoadState: pendingState = {StateOperation::Load,groupFor(group),slot}; break;
    case C::DeleteState: pendingState = {StateOperation::Delete,groupFor(group),slot}; break;
    case C::ExpandStates: pendingState = {StateOperation::Expand,groupFor(group)}; break;
    case C::Continue: pendingState = {StateOperation::Load,StateGroup::Resume}; break;
    case C::None: break;
    }
}

std::vector<std::pair<std::string,std::string>> overlays() {
    std::vector<std::pair<std::string,std::string>> result{{"未选择",""}};
    const auto base=fs::u8path(woplay_host::directory("overlays"));
    const auto system=woplay_host::platform();
    for (const auto& file : emulation::listDisplayAssets(woplay_host::module(),woplay_host::directory("root"),"overlays")) {
        const auto rel=file.lexically_relative(base);
        if (!system.empty() && !rel.empty() && *rel.begin()!="..") {
            bool matches=false;
            for (const auto& part:rel.parent_path()) {
                auto folder=part.u8string();
                std::transform(folder.begin(),folder.end(),folder.begin(),[](unsigned char c){return std::tolower(c);});
                if(folder.rfind(system,0)==0 && (folder.size()==system.size() ||
                    !std::isalnum(static_cast<unsigned char>(folder[system.size()]))))matches=true;
            }
            if (!matches) continue;
        }
        result.emplace_back(file.filename().u8string(),file.generic_u8string());
    }
    return result;
}

struct ShaderStack {
    std::vector<std::string> layers;
    fs::path original;
};

ShaderStack shaderStack(const fs::path& file) {
    if(file.empty())return {};
    ShaderStack stack{{file.generic_u8string()},file};
    std::ifstream in(file);
    std::string header;
    if(!std::getline(in,header) || header.rfind("#woplay-layers ",0)!=0)return stack;
    auto meta=emulation::Json::parse(header.substr(15),nullptr,false);
    if(!meta.is_object() || !meta.contains("layers") || !meta["layers"].is_array())return stack;
    std::vector<std::string> layers;
    for(const auto& layer:meta["layers"]){
        if(!layer.is_string())return stack;
        layers.push_back((file.parent_path()/fs::u8path(layer.get<std::string>())).lexically_normal().generic_u8string());
    }
    if(!layers.empty())stack.layers=std::move(layers);
    const auto rel=file.lexically_relative(fs::u8path(woplay_host::directory("shaders")));
    if(!rel.empty() && *rel.begin()=="drafts" && meta.contains("original") && meta["original"].is_string())
        stack.original=(file.parent_path()/fs::u8path(meta["original"].get<std::string>())).lexically_normal();
    return stack;
}

std::vector<std::pair<std::string,std::string>> presets() {
    std::vector<std::pair<std::string,std::string>> result{{"关闭", ""}};
    const auto& module=woplay_host::module();
    const auto downloads=fs::u8path(woplay_host::directory("shaders"));
    for (const auto& file:emulation::listDisplayAssets(module,woplay_host::directory("root"),"shaders")) {
        auto rel=file.lexically_relative(downloads);
        std::string label;
        if(rel.empty() || *rel.begin()=="..") label="内置滤镜/"+file.stem().u8string();
        else if (*rel.begin()=="drafts") continue;
        else if (*rel.begin()=="presets") {
            const auto parent=rel.parent_path();
            if(parent!="presets" && parent!="presets/vulkan")continue;
            label="预设滤镜/"+file.stem().u8string();
        } else label="下载滤镜/"+rel.generic_u8string();
        result.emplace_back(label,file.generic_u8string());
    }
    return result;
}
}

std::string translate(const std::string& key) {
    const auto found = translations.find(key);
    if (found != translations.end() && found->is_string()) return found->get<std::string>();
    if (key == "Hold" || key == "Toggle" || key == "Visual") {
        const auto* value = key == "Hold" ? "hold" : key == "Toggle" ? "toggle" : "visual";
        const auto option = translations.find(std::string("settings_mgba_value_")+value);
        if (option != translations.end() && option->is_string()) return option->get<std::string>();
    }
    if (chinese) return key;
    static const std::map<std::string,std::string> common{
        {"返回游戏并继续游玩","Resume this game"}, {"保存当前进度","Save current progress"},
        {"读取存档进度","Load a save state"}, {"修改游戏数据","Modify game data"},
        {"显示与渲染设置","Display and rendering"}, {"控制器映射","Controller mapping"},
        {"模拟器配置","Emulator configuration"},
        {"当前滤镜","Current filters"},{"滤镜文件","Filter files"},{"预设滤镜","Saved presets"},{"下载滤镜","Downloaded filters"},
        {"内置滤镜","Built-in filters"},{"保存到原文件","Save to original file"},{"保存为预设","Save as preset"},
        {"滤镜已保存","Filter saved"},{"已叠加滤镜","Layer added"},
        {"暂停菜单","Pause menu"}, {"继续游戏","Resume"}, {"即时存档","Save states"}, {"按键设置","Controls"},
        {"游戏操作","Game actions"}, {"画面与系统","Display and system"}, {"游戏","Game"},
        {"返回游戏","Resume"}, {"关闭暂停菜单，继续当前游戏。","Close the pause menu and resume the game."},
        {"将当前画面和进度存到选定档位。","Save the current progress to the selected slot."},
        {"从选定的即时存档恢复游戏进度。","Restore progress from the selected save state."},
        {"管理当前游戏的金手指文件和内存搜索。","Manage cheats and search the current game's memory."},
        {"调整游戏画面的尺寸、位置、遮罩和着色器。","Adjust size, position, overlay, and shaders."},
        {"调整游戏按键、快捷键和摇杆输入。","Edit buttons, shortcuts and stick input."},
        {"调整核心选项和当前游戏的运行行为。","Edit core options and game behavior."},
        {"保存游戏进度并返回 WoPlay。","Save game progress and return to WoPlay."},
        {"可以重置当前游戏，或退出并返回 WoPlay。","Reset the current game, or exit and return to WoPlay."},
        {"双击 ZL 取消读档","Double-tap ZL to undo load"},
        {"双击 ZL 或 F9 取消读档","Double-tap ZL or F9 to undo load"},
        {"已取消读档","State load undone"}, {"取消读档失败","Could not undo state load"},
        {"打开菜单","Open menu"}, {"菜单快捷键未设置","Menu shortcut is unassigned"},
        {"恢复为全局设置","Restore global setting"}, {"应用到全局","Apply globally"}, {"全局设置","Global setting"},
        {"映射为：","Mapped to:"}, {"或","or"}, {" 键"," button"}, {"加号","Plus"}, {"减号","Minus"},
        {"方向键上","D-pad Up"}, {"方向键下","D-pad Down"}, {"方向键左","D-pad Left"}, {"方向键右","D-pad Right"},
        {"向上","Up"}, {"向下","Down"}, {"向左","Left"}, {"向右","Right"},
        {"倒带","Rewind"}, {"回到过去的时间点","Go back to an earlier moment"},
        {"将恢复到该时间点的游戏状态","Restore the game state from this point"},
        {"现在（0.0 秒）","Now (0.0 s)"}, {"秒","s"}, {"选择时间点","Select time"},
        {"长按连续移动","Hold to scrub"}, {"倒带快捷键","Rewind shortcut"}, {"回到此处","Return here"},
        {"还没有可用的倒带记录","No rewind history yet"}, {"无法恢复所选的倒带记录","Could not restore the rewind point"},
        {"左摇杆","Left stick"}, {"右摇杆","Right stick"}, {"按下左摇杆","Left stick press"}, {"按下右摇杆","Right stick press"},
        {"核心设置","Core settings"}, {"游戏设置","Game settings"}, {"退出游戏","Quit game"},
        {"确认","Confirm"}, {"取消","Cancel"}, {"返回","Back"}, {"进入子页","Enter page"}, {"自动存档","Auto save"},
        {"未设置","Unassigned"}, {"当前绑定","Current binding"}, {"替换绑定","Replace"},
        {"添加一组","Add binding"}, {"清除绑定","Clear"}, {"长按取消","Hold to cancel"},
        {"先松开确认键","Release the confirm button first"},
        {"按住按键、组合键或拨动摇杆，松开后保存","Hold the buttons or move a stick. Release to save."},
        {"绑定过长，请替换或清除后重试","Too many inputs. Replace or clear a binding first."},
        {"内存搜索","RAM search"}, {"金手指文件","Cheat file"}, {"等待游戏内存","Waiting for game RAM"},
        {"数值位宽","Width"}, {"无符号","Unsigned"}, {"有符号","Signed"}, {"十进制","Decimal"}, {"十六进制","Hex"},
        {"自动对齐","Aligned"}, {"逐字节","Every byte"}, {"首次扫描","First scan"}, {"再次筛选","Next scan"},
        {"精确数值","Exact value"}, {"未知初始值","Unknown initial value"}, {"等于","Equal"},
        {"不等于","Not equal"}, {"已变化","Changed"}, {"未变化","Unchanged"}, {"增加","Increased"},
        {"减少","Decreased"}, {"增加指定量","Increased by"}, {"减少指定量","Decreased by"}, {"变化量","Delta"},
        {"数值 · 十进制","Value · decimal"}, {"数值 · 十六进制","Value · hex"}, {"重置扫描","Reset scan"},
        {"返回游戏改变数值，再继续筛选。","Return to the game, change the value, then filter again."},
        {"搜索结果","Results"}, {"候选地址","Matches"}, {"筛选前","Before filter"},
        {"地址","Address"}, {"当前值","Current"}, {"上次值","Previous"}, {"没有匹配的地址","No matches"},
        {"已添加到金手指","Added to cheats"}, {"当前核心不支持内存搜索","RAM search is unavailable"},
        {"锁定／解锁","Toggle freeze"}, {"多选","Multi-select"}, {"退出多选","Exit multi-select"},
        {"勾选","Mark"}, {"已选","Selected"}, {"修改内存数值","Edit memory value"},
        {"请先勾选地址","Mark at least one address"}, {"部分地址当前不可用","Some addresses are unavailable"},
        {"项。修改、锁定和添加会作用于所选地址。","addresses. Actions apply to the selection."},
        {"当前值每秒刷新。锁定在游戏运行时持续生效。","Values refresh every second. Frozen values persist during play."},
        {"上一级","Parent folder"}, {"此目录没有金手指文件","No cheat files in this folder"},
        {"切换金手指文件","Switch cheat file"},
        {"可导入 .cht 和 .cheats。代码按当前机种填写，例如","Import .cht or .cheats files. Use codes for this system, such as"},
        {"此目录没有 PNG 遮罩图片","No PNG overlays in this folder"},
        {"添加金手指","Add cheat"}, {"打开","Open"}, {"关闭","Close"}, {"应用","Apply"},
        {"当前游戏没有可搜索的内存","No searchable game RAM"},
        {"游戏已重载，请重新扫描","The game was reloaded. Start a new scan."},
        {"请输入该位宽内的正整数变化量","Enter a positive delta within the selected width."},
        {"请输入符合位宽与符号类型的数值","Enter a value within the selected width and signedness."},
        {"槽位","Slot"}, {"空槽位","Empty"}, {"无缩略图","No preview"}, {"已保存","Saved"}, {"读取即时存档","Load state"},
        {"只读","Read only"}, {"覆盖存档","Overwrite"},
        {"保存即时存档","Save state"}, {"保存后退出游戏并返回 WoPlay？","Save and return to WoPlay?"},
        {"覆盖选中的即时存档？","Overwrite this save state?"}, {"画面滤镜","Video filters"},
        {"Slang 画面滤镜","Slang video filters"}, {"滤镜预设","Filter preset"},
        {"组合预设","Combined preset"}, {"选择预设","Choose preset"}, {"叠加","Append"}, {"另存为","Save as"},
        {"当前预设","Current preset"}, {"预设库","Preset library"}, {"预设","Preset"}, {"核心内置","Built-in"},
        {"开启","On"}, {"选择着色器预设","Choose preset"}, {"叠加着色器","Append preset"}, {"另存为预设","Save as preset"},
        {"调整参数","Adjust parameters"}, {"预览游戏画面","Preview game"}, {"返回着色器设置","Back to shaders"},
        {"搜索预设","Search presets"}, {"没有匹配的预设","No matching presets"}, {"清除选择","Clear selection"},
        {"当前预设没有可调参数","This preset has no adjustable parameters."}, {"预设名称","Preset name"},
        {"保存预设","Save preset"}, {"正在读取预设目录…","Loading presets…"}, {"着色器参数","Shader parameters"},
        {"恢复滤镜参数","Reset filter parameters"}, {"金手指","Cheats"},
        {"此游戏没有金手指文件","No cheat file for this game"}, {"确认操作","Confirm action"},
        {"重置游戏","Reset game"}, {"重新启动","Restart"}, {"重启生效","Restart required"},
        {"继承","Inherited"}, {"恢复继承","Inherit default"}, {"开启","On"}, {"关闭","Off"},
        {"读取上次自动保存的进度？","Load the last automatic save?"},
        {"保存失败，请重试","Save failed. Please retry."},
        {"核心默认","Core defaults"}, {"此游戏","This game"}, {"自动续玩","Resume on launch"},
        {"自动读取","Load automatically"}, {"询问","Ask"},
        {"继续上次游戏","Load auto save"}, {"重新开始","Start from the beginning"},
        {"保存","Save"}, {"读取","Load"}, {"画面","Display"}, {"设置","Settings"}, {"退出","Quit"},
        {"本次游玩","Session time"}, {"循环存档","Rolling saves"}, {"手动存档","Manual saves"},
        {"＋ 扩充档位","+ Add slot"}, {"删除","Delete"}, {"删除选中的即时存档？","Delete this save state?"},
        {"即时存档不可用","Save states unavailable"}, {"没有循环存档","No rolling save"},
        {"读取存档失败","Could not load save"}, {"已读取存档","Save loaded"},
        {"已保存到槽位 %d","Saved to slot %d"}, {"删除存档","Delete save"},
        {"保存当前进度并返回 WoPlay。","Save the current progress and return to WoPlay."},
        {"读取上次退出时保存的进度。","Load the progress saved on exit."},
        {"删除后将无法从此槽位读取。","This slot will become empty."},
        {"当前进度将替换此槽位的存档。","Replace this save with the current progress."},
        {"整数倍缩放倍率 · 0 为自动","Integer scale · 0 is automatic"}, {"自定义参数","Custom values"},
        {"着色器参数","Shader parameters"}, {"自定义画面设置","Custom framing"},
        {"宽度","Width"}, {"高度","Height"}, {"X 坐标","X position"}, {"Y 坐标","Y position"},
        {"快捷存档共用，先填空位，存满覆盖最早一档","Also used by quick save. Fills empty slots, then replaces the oldest."},
        {"与快捷读档共用，只读取最新一档","Also used by quick load. Loads the newest save only."},
        {"存档已删除","Save deleted"}, {"已扩充档位","Slot added"},
        {"尺寸与比例","Size and aspect"}, {"画面模式","Screen mode"}, {"保持比例","Fit"}, {"填充","Fill"}, {"原始","Native"},
        {"整数倍","Integer"}, {"自定义","Custom"}, {"整数倍缩放倍率","Integer scale"}, {"自动","Auto"},
        {"水平偏移","Horizontal offset"}, {"垂直偏移","Vertical offset"},
        {"缩放比例","Scale"}, {"复原","Restore defaults"}, {"个性化设置","Appearance"},
        {"预设","Presets"}, {"保存当前画面设置为预设","Save current display as preset"},
        {"保存画面预设","Save display preset"}, {"使用全局画面","Use global display"},
        {"恢复默认画面","Restore default display"},
        {"遮罩","Overlay"}, {"着色器","Shader"}, {"启用遮罩","Enable overlay"}, {"选择遮罩图片","Choose overlay"}, {"未选择","None"},
        {"着色器设置","Shader settings"}, {"启用着色器","Enable shader"},
        {"无法读取遮罩图片","Cannot read overlay image"},
        {"重置当前游戏？","Reset the game?"}, {"重新启动以应用核心设置？","Restart to apply core settings?"}
    };
    const auto english = common.find(key);
    return english == common.end() ? key : english->second;
}

bool loadFonts() {
    return resources::Assets(woplay_host::directory("ui-assets")).loadFonts(fonts);
}

bool initialize(std::function<void()> settingsChanged) {
    try {
#ifdef WOPLAY_GBA_LINK
        ImGui::GetStyle().Colors[ImGuiCol_ModalWindowDimBg]=ImVec4(0,0,0,.55f);
#endif
        const auto& module = woplay_host::module();
        const auto& saved = woplay_host::theme();
        ui::loadStyleJson(saved.dump(), style);
        automaticText=saved.value("text",emulation::Json::object()).value("automatic",false);
        const auto needsEffects = [](ui::Material material) {
            return material == ui::Material::Shader;
        };
        for (auto* layer : {static_cast<ui::SurfaceAppearance*>(&style.card), static_cast<ui::SurfaceAppearance*>(&style.tab),
                            static_cast<ui::SurfaceAppearance*>(&style.capsule), static_cast<ui::SurfaceAppearance*>(&style.container),
                            static_cast<ui::SurfaceAppearance*>(&style.button), static_cast<ui::SurfaceAppearance*>(&style.verticalTab),
                            static_cast<ui::SurfaceAppearance*>(&style.toast)}) {
            const auto material = layer->material == ui::Material::Inherit ? style.material : layer->material;
            if (needsEffects(material)) {
                layer->material = layer == &style.container ? ui::Material::Transparent :
                                  layer == &style.card ? ui::Material::Flat : ui::Material::LiquidGlass;
                layer->flatColor.w = std::max(.86f, layer->flatColor.w);
            }
        }
        if (needsEffects(style.material)) style.material = ui::Material::Flat;
        effects = std::make_unique<VulkanMenuEffects>();
        if (!effects->initialize())
            std::fprintf(stderr,"WoPlay Vulkan glass: initialization failed\n");
        // The live game behind the popup has no guaranteed contrast.
        style.container.flatColor.w = std::max(.84f, style.container.flatColor.w);
        // The pause menu uses light labels when automatic contrast is disabled.
        auto& inkBackground = style.card.flatColor;
        const float luminance = .2126f*inkBackground.x + .7152f*inkBackground.y + .0722f*inkBackground.z;
        if (!automaticText && luminance > .42f) {
            const float factor = .30f/luminance;
            inkBackground.x *= factor;
            inkBackground.y *= factor;
            inkBackground.z *= factor;
        }
        auto language = saved.value("locale", std::string("zh-CN"));
        language.resize(std::min<std::size_t>(language.size(), 2));
        chinese = language == "zh";
        translations = emulation::readJson(module.root/"lang/en.json");
        const auto local=emulation::readJson(module.root/"lang"/(language+".json"));
        if(local.is_object())translations.update(local);
        const resources::Assets assets(woplay_host::directory("ui-assets"));
        focusGradient = upload(assets.loadImage("frontend/focus_ring_gradient.png"));
        gameIcon = picture(woplay_host::gameIcon());
        if (const auto path=woplay_host::gameBackground(); !path.empty()) {
            pauseBackgroundDecode=std::async(std::launch::async,[path]{
                common::setThreadRole("pause-background");
                std::string error;
                return resources::loadImageFile(path,error);
            });
        }
        playerAvatar = picture(woplay_host::playerAvatar());
        if (!playerAvatar.value) playerAvatar = upload(assets.loadImage("frontend/avatar-default.webp"));
        menus::CoreActions actions;
#ifdef WOPLAY_SATURN
        actions.discLabels=[]{
            std::vector<std::string> labels;
            if (running) for (unsigned i=0;i<woplay_disc_count();++i) labels.emplace_back(woplay_disc_label(i));
            return labels;
        };
        actions.currentDisc=woplay_disc_index;
        actions.changeDisc=woplay_select_disc;
#endif
#ifdef WOPLAY_GBA_LINK
        if(woplay_host::platform()=="gba"&&woplay_host::launchingGame())actions.multiplayer=[]{
            if(running&&running->IsGBARom())linkplay::open();
            else notify("当前游戏不支持 GBA 通信线");
        };
#elif defined(WOPLAY_SHARED_NETPLAY)
        if(woplay_host::launchingGame()
#ifdef WOPLAY_GENESIS
           &&woplay_host::platform()=="md"
#endif
        )actions.multiplayer=[]{
            if(!running)return;
#ifdef WOPLAY_SNES9X
            const bool multi=std::string_view(WOPLAY_CORE_ID)=="snes9x" &&
                woplay_host::option("snes9x_multitap","disabled")=="enabled";
            localplay::open(multi?5:2,running->UsingMouse());
#else
            localplay::open(2,false);
#endif
        };
#endif
        actions.resumePolicy = woplay_host::resumePolicy;
        actions.setResumePolicy = [](const std::string& mode) {
            woplay_host::setOptionJson("resume_on_launch", emulation::Json(mode).dump());
        };
        actions.command = runCommand;
        actions.capacity = [](menus::SlotGroup group) {
            try { return woplay_host::savedStates().capacity(groupFor(group)); }
            catch (const std::exception&) { return 0; }
        };
        actions.state = [](menus::SlotGroup group, int slot) {
            try { return slotPreview(group,slot); }
            catch (const std::exception&) { return menus::StateSlot{}; }
        };
        actions.renameState=[](menus::SlotGroup group,int slot,const std::string& name){
            try{woplay_host::renameState(groupFor(group),slot,name);}
            catch(const std::exception& error){notify(error.what());}
        };
#ifdef __SWITCH__
        actions.textInput=[](const std::string& title,const std::string& initial,int limit)->std::optional<std::string>{
            SwkbdConfig keyboard{};
            if(R_FAILED(swkbdCreate(&keyboard,0)))return {};
            swkbdConfigMakePresetDefault(&keyboard);
            swkbdConfigSetHeaderText(&keyboard,title.c_str());
            swkbdConfigSetInitialText(&keyboard,initial.c_str());
            swkbdConfigSetStringLenMax(&keyboard,std::min(limit,500));
            char buffer[2048]{};
            const auto result=swkbdShow(&keyboard,buffer,sizeof(buffer));
            swkbdClose(&keyboard);
            if(R_FAILED(result))return {};
            return std::string(buffer);
        };
#endif
        actions.displaySetting = woplay_host::displaySetting;
        actions.displayPreferences = woplay_host::displayPreferences;
        if (woplay_host::launchingGame()) actions.setDisplaySyncExcluded = [](bool excluded) {
            try { woplay_host::setDisplaySyncExcluded(excluded); }
            catch (const std::exception& error) { notify(error.what()); }
        };
        actions.applyDisplayEffects = [](emulation::DisplayEffectsScope scope) {
            try { woplay_host::applyDisplayEffects(scope); notify("全局画面设置已更新"); }
            catch (const std::exception& error) { notify(error.what()); }
        };
        if (woplay_host::launchingGame()) actions.changeDisplayScope = [](const std::string& key,bool apply,const std::string& parameter) {
            try { woplay_host::changeDisplayScope(key,apply,parameter); notify(apply?"已应用到全局":"已恢复为全局设置"); }
            catch (const std::exception& error) { notify(error.what()); }
        };
        actions.selectDisplayPreset = [](const std::string& id) {
            try { woplay_host::chooseDisplayPreset(id); }
            catch (const std::exception& error) { notify(error.what()); }
        };
        actions.changeDisplayPreset = [](const std::string& id,bool remove) {
            try { woplay_host::changeCurrentDisplayPreset(id,remove); return true; }
            catch (const std::exception& error) { notify(error.what()); return false; }
        };
        actions.saveDisplayPreset = [](const std::string& name) {
            try { woplay_host::saveCurrentDisplayPreset(name); return true; }
            catch (const std::exception& error) { notify(error.what()); return false; }
        };
        actions.setDisplaySetting = [](const std::string& key, const emulation::Json& value) {
            try { woplay_host::changeDisplay(key,value); }
            catch (const std::exception& error) { notify(error.what()); }
        };
        actions.saveDisplayFrame = [](ui::Rect frame, bool keepAspect) {
            try {
                woplay_host::changeDisplay("customFrame",{{"x",frame.min.x},{"y",frame.min.y},
                    {"width",frame.size().x},{"height",frame.size().y},{"keepAspect",keepAspect}});
                return true;
            } catch (const std::exception& error) {
                notify(error.what());
                return false;
            }
        };
        actions.overlays = overlays;
        actions.overlayDirectory=[] {return woplay_host::directory("overlays");};
        actions.overlayThumbnail=[](const std::string& path){
            if(pendingThumbnail.valid() && pendingThumbnail.wait_for(std::chrono::seconds(0))==std::future_status::ready){
                auto [file,image]=pendingThumbnail.get();
                overlayThumbs.emplace(file,ui::ImageRegion{textures.textureRef(upload(image)),{0,0},{1,1},{float(image.width),float(image.height)}});
            }
            auto it=overlayThumbs.find(path);
            if(it!=overlayThumbs.end())return it->second;
            if(!pendingThumbnail.valid())pendingThumbnail=std::async(std::launch::async,[path]{
                std::string error;auto image=resources::loadImageFile(path,error);
                resources::Image thumb;
                if(image){
                    float ratio=std::min(1.F,std::min(192.F/image.width,108.F/image.height));
                    thumb.width=std::max(1,int(image.width*ratio));thumb.height=std::max(1,int(image.height*ratio));
                    thumb.rgba.resize(thumb.width*thumb.height*4);
                    for(int y=0;y<thumb.height;++y)for(int x=0;x<thumb.width;++x)
                        memcpy(&thumb.rgba[4*(y*thumb.width+x)],&image.rgba[4*((y*image.height/thumb.height)*image.width+x*image.width/thumb.width)],4);
                }
                return std::make_pair(path,std::move(thumb));
            });
            return ui::ImageRegion{};
        };
        actions.importOverlay=[](const std::string& path){
            try{
                auto src=fs::u8path(path);
                const auto bytes=overlay_submission::fileBytes(src);
                const auto hash=std::to_string(crc32(0,reinterpret_cast<const Bytef*>(bytes.data()),bytes.size()));
                auto folder=woplay_host::module().configFile.parent_path()/"assets"/hash/"imported";
                fs::create_directories(folder);auto dest=folder/src.filename();
                if(!TicoSafeFile::Write(dest.generic_u8string(),bytes.data(),bytes.size(),1))throw std::runtime_error("无法导入遮罩");
                woplay_host::changeDisplay("overlay",dest.generic_u8string());
                return true;
            }catch(const std::exception& e){notify(e.what());return false;}
        };
        actions.submitOverlay=[](){
            if(submission.valid()){notify("正在上传遮罩");return;}
            const auto file=fs::u8path(woplay_host::displaySetting("overlay").get<std::string>());
            if(file.parent_path().filename()!="imported")return;
            const auto profile=emulation::profileDirectory(fs::u8path(woplay_host::directory("root")),woplay_host::currentProfileId());
            submission=std::async(std::launch::async,overlay_submission::submit,
                                  profile/"online-account.json",file,"overlay-"+emulation::newProfileId(),woplay_host::platform());
            notify("正在上传遮罩");
        };
#ifdef WOPLAY_PSP
        actions.rewindMemory = []{
            return menus::CoreActions::RewindMemory{running ? running->RewindCount() : 0,
                running ? running->RewindBytes() : 0, 0, TicoCore::RewindByteLimit};
        };
#endif
        actions.translate = translate;
        actions.setting = woplay_host::setting;
        actions.overridden = woplay_host::overrides;
        actions.setSetting = [changed = settingsChanged](const std::string& key, const emulation::Json& value, bool game) {
            try {
                woplay_host::changeSetting(key, value, game);
                changed();
            } catch (const std::exception& error) { notify(error.what()); }
        };
        if (woplay_host::launchingGame()) actions.promoteSettings = [changed=settingsChanged](const auto& keys) {
            const auto count=woplay_host::promoteSettings(keys);
            if(count)changed();
            return count;
        };
        if (woplay_host::launchingGame()) actions.changeSettingScope =
            [changed = std::move(settingsChanged)](const std::string& key,bool apply) {
                try { woplay_host::changeSettingScope(key,apply); changed(); notify(apply?"已应用到全局":"已恢复为全局设置"); }
                catch (const std::exception& error) { notify(error.what()); }
            };
        actions.cheats = [] {
            std::vector<menus::CheatEntry> entries;
            if (running&&!running->IsHardcoreActive())
                for (const auto& entry : running->GetCheats()){
                    std::string codes;
                    for(const auto& line:entry.codes){if(!codes.empty())codes+='\n';codes+=line;}
                    entries.push_back({entry.name,entry.enabled,std::move(codes),entry.pinned});
                }
#if defined(WOPLAY_PSP_MEMSTICK) && defined(_WIN32)
            if (running && !running->IsHardcoreActive()) {
                const int count=wo_psp_code_count();
                for(int i=0;i<count;++i){
                    int enabled=0;
                    const char* name=wo_psp_code_at(i,&enabled);
                    if(name)entries.push_back({name,enabled!=0,{}});
                }
            }
#endif
            return entries;
        };
        actions.toggleCheat = [](int index) {
#if defined(WOPLAY_PSP_MEMSTICK) && defined(_WIN32)
            if(!running || running->IsHardcoreActive())return;
            const int first=int(running->GetCheats().size());
            if(index>=first){
                if(!wo_psp_toggle_code(index-first))notify("无法保存金手指开关");
                return;
            }
#endif
            try { if (running) running->ToggleCheat(index); }
            catch (const std::exception& error) { notify(error.what()); }
        };
        actions.cheatFile=[]{
            if(!running||running->IsHardcoreActive())return std::string{};
#if defined(WOPLAY_PSP_MEMSTICK) && defined(_WIN32)
            if(wo_psp_code_count()>0)return std::string("cheat.db");
#endif
            const auto file=woplay_host::cheatsFile(".cheats");
            return fs::is_regular_file(fs::symlink_status(file))?file:std::string{};
        };
        actions.cheatBrowseDirectory=[]{
            if (woplay_host::active()) return woplay_host::directory("cheats");
            return running?fs::u8path(running->GetGamePath()).parent_path().u8string():std::string{};
        };
        actions.openCheatFile=[](const std::string& path){
            try{
                if(!running||running->IsHardcoreActive())throw std::runtime_error("金手指不可用");
                running->OpenCheats(path);
                return true;
            }catch(const std::exception& error){notify(error.what());return false;}
        };
#if defined(WOPLAY_SHADER_WORKSPACE) && !defined(WOPLAY_PSP)
        actions.cheatFormatHint=[]{
            if(!running)return std::string{};
            return translate("可导入 .cht 和 .cheats。代码按当前机种填写，例如")+" "+running->CheatFormatExamples();
        };
#endif
        actions.editCheat=[](int index,const std::string& name,const std::string& codes){
            try{
                if(!running||running->IsHardcoreActive())return false;
                const auto title=TicoUtils::Trim(name);
                if(title.empty()||title.find_first_of("\r\n")!=std::string::npos)
                    throw std::runtime_error("请输入金手指名称");
                std::string separated=codes;
                std::replace(separated.begin(),separated.end(),'+','\n');
                std::istringstream stream(separated);
                std::vector<std::string> lines;
                for(std::string line;std::getline(stream,line);){
                    line=TicoUtils::Trim(line);
                    if(!line.empty())lines.push_back(std::move(line));
                }
                if(lines.empty())throw std::runtime_error("请输入金手指内容");
                auto entries=running->GetCheats();
                if(index<0){index=static_cast<int>(entries.size());entries.emplace_back();}
                auto& entry=entries.at(index);
                entry.name=title;entry.codes=std::move(lines);
                running->ValidateCheat(entry);
                running->SaveCheats(std::move(entries));
                return true;
            }catch(const std::exception& error){notify(error.what());return false;}
        };
        actions.pinCheat=[](int index){
            try{
                if(!running||running->IsHardcoreActive())return false;
                auto entries=running->GetCheats();
                auto& entry=entries.at(index);
                entry.pinned=!entry.pinned;
                running->SaveCheats(std::move(entries));
                return true;
            }catch(const std::exception& error){notify(error.what());return false;}
        };
        actions.deleteCheat=[](int index){
            try{
                if(!running||running->IsHardcoreActive())return false;
                auto entries=running->GetCheats();
                if(index<0||index>=static_cast<int>(entries.size()))return false;
                entries.erase(entries.begin()+index);
                running->SaveCheats(std::move(entries));
                return true;
            }catch(const std::exception& error){notify(error.what());return false;}
        };
        actions.memoryGame=[] { return running ? running->MemoryGame() : 0; };
        actions.writeMemory=[](std::uint32_t address,std::uint32_t bank,unsigned width,std::uint32_t value){
            return running&&running->WriteSearchMemory(address,bank,width,value);
        };
        actions.setMemoryFreeze=[](std::uint32_t address,std::uint32_t bank,unsigned width,std::uint32_t value,bool enabled){
            return running&&running->SetSearchFreeze(address,bank,width,value,enabled);
        };
        actions.clearMemoryFreezes=[] { if(running)running->ClearSearchFreezes(); };
        actions.readMemory=[] {
            menus::MemorySnapshot snapshot;
            if(running) {
                snapshot.game=running->MemoryGame();
                for(auto& [base,bank,bytes]:running->SearchableMemory()) {
#ifdef WOPLAY_SATURN
                    snapshot.regions.push_back({base,std::move(bytes),bank,base==0x00200000?"Low WRAM":"High WRAM",true});
#elif defined(WOPLAY_PSP)
                    snapshot.regions.push_back({base,std::move(bytes),bank,"PSP RAM"});
#elif defined(WOPLAY_GENESIS)
                    snapshot.regions.push_back({base,std::move(bytes),bank,"Work RAM",base==0xFF0000});
#elif defined(WOPLAY_SNES9X)
                    snapshot.regions.push_back({base,std::move(bytes),bank,"WRAM ($7E–$7F)"});
#else
                    const std::string name=base==0?"CPU RAM":base==0x02000000?"EWRAM":base==0x03000000?"IWRAM":
                        base==0xC000?"WRAM 0":"WRAM "+std::to_string(bank);
                    snapshot.regions.push_back({base,std::move(bytes),bank,name});
#endif
                }
            }
            return snapshot;
        };
#ifdef WOPLAY_SHADER_WORKSPACE
        shader_workspace::initialize(textures.api(),actions.textInput);
        actions.shaderWorkspace=shader_workspace::draw;
        actions.shaderWorkspaceBack=shader_workspace::back;
        actions.shaderListMode=shader_workspace::listMode;
        actions.closeShaderWorkspace=shader_workspace::close;
#endif
        actions.shaderPresets = [] {
            using Choices=std::vector<std::pair<std::string,std::string>>;
            static std::future<Choices> scan;
            if(!scan.valid())scan=std::async(std::launch::async,presets);
            if(scan.wait_for(std::chrono::seconds(0))==std::future_status::ready)return scan.get();
            return Choices{};
        };
        actions.shaderLayers = [] {return shaderStack(fs::u8path(woplay_host::configuredShaderPath())).layers;};
        actions.shaderPresetPath = woplay_host::configuredShaderPath;
        actions.setShaderPreset = [](const std::string& path) {
            try { woplay_host::changeDisplay("shaderPreset",path); }
            catch (const std::exception& error) { notify(error.what()); }
        };
        actions.saveShaderPreset = [](const std::string& append,const std::string& name) {
            try {
                std::vector<std::string> inputs;
                if (!woplay_host::configuredShaderPath().empty()) inputs.push_back(woplay_host::configuredShaderPath());
                if (!append.empty()) inputs.push_back(append);
                const auto active=fs::u8path(woplay_host::configuredShaderPath());
                const auto base=fs::u8path(woplay_host::directory("shaders"));
                auto stack=shaderStack(active);
                if (!append.empty()){
                    auto next=shaderStack(fs::u8path(append));
                    stack.layers.insert(stack.layers.end(),next.layers.begin(),next.layers.end());
                }
                fs::path path;
                if (!append.empty()) {
                    auto id=woplay_host::currentGameId();
                    const auto folder=base/"drafts"/WOPLAY_CORE_ID/(id.empty()?"default":id);
                    path=folder/(active.filename()=="edit-a.slangp"?"edit-b.slangp":"edit-a.slangp");
                } else if(name.empty()) {
                    path=stack.original;
                    if (emulation::displayAssetPath(woplay_host::module(),woplay_host::directory("root"),"shaders",path.generic_u8string()).empty())
                        throw std::runtime_error("原文件不可用");
                } else {
                    if(name.find_first_of("/\\:*?\"<>|")!=std::string::npos || name.front()=='.' || name.back()=='.' || name.back()==' ' || name.size()>160)
                        throw std::runtime_error("预设名称无效");
                    path=base/"presets"/"vulkan"/fs::u8path(name+".slangp");
                    if(fs::exists(path))throw std::runtime_error("同名预设已存在");
                }
                fs::create_directories(path.parent_path());
                std::map<std::string,float> edits;
                const auto overrides=woplay_host::displaySetting("shaderParameters").value(woplay_host::shaderPreferenceKey(),emulation::Json::object());
                for(const auto& item:overrides.items())if(item.value().is_number())edits[item.key()]=item.value().get<float>();
                auto relative=[&](const fs::path& input){
                    const auto rel=input.lexically_relative(path.parent_path());
                    return (rel.empty()?input:rel).generic_u8string();
                };
                emulation::Json meta={{"original",relative(stack.original)},{"layers",emulation::Json::array()}};
                for(const auto& layer:stack.layers)meta["layers"].push_back(relative(fs::u8path(layer)));
                TicoSlang::SaveCombinedPreset(path.generic_u8string(),inputs,edits,meta.dump());
                woplay_host::changeDisplay("shaderPreset",path.generic_u8string());
                if(!append.empty())woplay_host::resetShaderParameters();
                notify(translate(append.empty()?"滤镜已保存":"已叠加滤镜"));
                return true;
            } catch(const std::exception& error){notify(error.what());return false;}
        };
        actions.shaderParameters = [] {
            std::vector<menus::ShaderParameter> parameters;
            if (shader.parameters)
                for (const auto& entry : shader.parameters())
                    parameters.push_back({entry.id, entry.label, entry.value, entry.minimum, entry.maximum, entry.step});
            return parameters;
        };
        actions.setShaderParameter = [](const std::string& name, float value) {
            try { woplay_host::changeShaderParameter(name,value); }
            catch (const std::exception& error) { notify(error.what()); }
        };
        actions.resetShaderParameters = [] {
            try { woplay_host::resetShaderParameters(); }
            catch (const std::exception& error) { notify(error.what()); }
        };
#if defined(WOPLAY_EMBEDDED_IOS) && TARGET_OS_SIMULATOR
        if (std::getenv("WOPLAY_SMOKE_ROM")) smokeActions = actions;
#endif
        menu = std::make_unique<menus::CoreMenu>(textures, fonts, module, std::move(actions));
        if (!woplay_host::launchingGame()) menu->showSettings();
        return true;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "WoPlay menu: %s\n", error.what());
        return false;
    }
}

void visible(bool show) {
#ifdef WOPLAY_SHADER_WORKSPACE
    if(!show)shader_workspace::close();
#endif
    if(menu)menu->setVisible(show);
}
void offerResume() { if (menu) menu->offerResume(); }
void showMenuTip(std::string binding) { if (menu) menu->showMenuTip(std::move(binding)); }
void shaders(ShaderCallbacks callbacks) { shader = std::move(callbacks); }
void draw(TicoCore* core, ImVec4 frame, const std::function<float(ImVec2)>& backdrop,
          const gbastation::menus::CoreSubpage* subpage) {
    if (!menu) return;
    if(submission.valid() && submission.wait_for(std::chrono::seconds(0))==std::future_status::ready){
        try{submission.get();notify("已提交社区审核");}catch(const std::exception& error){notify(error.what());}
    }
    running = core;
    if(pauseBackgroundDecode.valid()&&pauseBackgroundDecode.wait_for(std::chrono::seconds(0))==std::future_status::ready){
        try {
            const auto image=pauseBackgroundDecode.get();
            pauseBackgroundTexture=upload(image);
            if(pauseBackgroundTexture)
                pauseBackground={textures.textureRef(pauseBackgroundTexture),{0,0},{1,1},{float(image.width),float(image.height)}};
        } catch(const std::exception& error) {
            std::fprintf(stderr,"WoPlay pause background: %s\n",error.what());
        }
    }
    ui::ScopedUiStyle config(style);
    ui::ScopedEffects material(effects.get());
    ui::ScopedFocusGradient focus(textures.textureRef(focusGradient));
    readableText.beginFrame(ImGui::GetTime(),0,automaticText);
    if(automaticText)readableText.setBackdrop(backdrop);
    const ui::ScopedTextColorPolicy textPolicy(automaticText?&readableText:nullptr);
    menu->draw({woplay_host::title(),{textures.textureRef(gameIcon)},{textures.textureRef(playerAvatar)},
                woplay_host::sessionSeconds(),{{frame.x,frame.y},{frame.x+frame.z,frame.y+frame.w}},
                woplay_host::platform(),
#ifndef WOPLAY_GBA_LINK
                pauseBackground
#else
                subpage && linkplay::playing() ? ui::ImageRegion{} : pauseBackground
#endif
                },subpage);
}

void drawLoadUndoHint(float seconds) {
    if(!menu||seconds<=0)return;
    const auto canvas=ui::Canvas::current();
    const float s=canvas.scale;
    const auto label=translate(
#ifdef __SWITCH__
        "双击 ZL 取消读档"
#else
        "双击 ZL 或 F9 取消读档"
#endif
    );
    const auto right=canvas.viewportOrigin.x+canvas.viewportSize.x-28*s;
    const auto bottom=canvas.viewportOrigin.y+canvas.viewportSize.y-27*s;
    const auto width=fonts.text->CalcTextSizeA(ui::fontSize(17*s),10000,0,label.c_str()).x+94*s;
    auto& draw=*ImGui::GetForegroundDrawList();
    ui::ScopedUiStyle config(style);
    ui::ScopedEffects material(effects.get());
    ui::ScopedDrawOpacity opacity(draw,std::min(1.F,std::min(3.F-seconds,seconds)*7.F));
    ui::toast(draw,{{right-width,bottom-52*s},{right,bottom}},fonts,label.c_str(),s,
              u8"\uE166",IM_COL32_WHITE,true);
}

std::optional<ImVec4> previewFrame(ImVec2 size) {
    if (menu) {
        if (const auto frame = menu->previewFrame())
            return ImVec4{frame->min.x*size.x,frame->min.y*size.y,frame->size().x*size.x,frame->size().y*size.y};
    }
    return {};
}

bool gamePointer(ImVec2 position, bool down) {
    return menu && menu->gamePointer(position,down);
}

void beginEffectFrame() { if (effects) effects->beginFrame(); }
void prepareEffects(VkCommandBuffer_T* cmd, ImDrawData& frame) {
    if (effects) effects->prepare(cmd,frame);
}

void drawGlassOverlay(const std::function<void()>& draw) {
    auto neutral=style;
    neutral.liquidGlass.chromaticAberration=0;
    neutral.card.border.color={1.F,1.F,1.F,.36F};
    ui::ScopedUiStyle theme(neutral);
    ui::ScopedEffects material(effects.get());
    draw();
}

void drawOverlay(ImDrawList& draw, ImVec2 bounds) {
    const auto path = woplay_host::overlayPath();
    if (path != overlayFile) {
        textures.destroyTexture(overlayTexture);
        overlayFile = path;
        overlayTexture = picture(path);
        if (!path.empty() && !overlayTexture.value) notify(translate("无法读取遮罩图片"));
    }
    if (overlayTexture.value)
        draw.AddImage(textures.textureRef(overlayTexture),{0,0},bounds);
}

std::optional<woplay_host::StateRequest> takeStateAction() { return std::exchange(pendingState,{}); }
void invalidateStatePreview(woplay_host::StateGroup group,int slot) {
    // Slot zero is the newest snapshot alias. Invalidate it with the physical
    // slot only after the new index has committed, including quick saves.
    for(auto it=previews.begin();it!=previews.end();){
        if(it->first.first==group&&(!slot||!it->first.second||it->first.second==slot)){
            textures.destroyTexture(it->second.texture);
            it=previews.erase(it);
        }else ++it;
    }
}

void hud(float fps, int width, int height, bool fast,bool backward) {
    constexpr std::array<const char*,4> positions{"top_left","top_right","bottom_left","bottom_right"};
#ifdef WOPLAY_GBA_LINK
    const auto hudMode=woplay_host::option("hud_visibility","normal");
    if(hudMode=="hidden")return;
    if(hudMode=="quiet")fast=backward=false;
#endif
    const auto counter = woplay_host::option("fps_counter_position", "hidden");
    const auto size = woplay_host::option("rendered_ir_position", "hidden");
    const auto canvas = ui::Canvas::current();
    const float scale = canvas.scale;
    ui::ScopedUiStyle config(style);
    auto& draw = *ImGui::GetBackgroundDrawList();
    for (std::size_t index = 0; index < positions.size(); ++index) {
        std::string label;

        if (counter == positions[index]) label += (label.empty() ? "" : "   ") +
            std::to_string(static_cast<int>(fps + .5f)) + " FPS";
        if (size == positions[index] && width > 0 && height > 0) label +=
            (label.empty() ? "" : "   ") + std::to_string(width) + " × " + std::to_string(height);
        float offset=16*scale;
        const auto badge=[&](const std::string& value,ImU32 color){
            if(value.empty())return;
            const auto measured=fonts.text->CalcTextSizeA(ui::fontSize(18*scale),10000,0,value.c_str());
            const ImVec2 box{measured.x+28*scale,measured.y+14*scale};
            const ImVec2 pos{canvas.viewportOrigin.x+(index%2?canvas.viewportSize.x-box.x-16*scale:16*scale),
                canvas.viewportOrigin.y+(index>=2?canvas.viewportSize.y-box.y-offset:offset)};
            draw.AddRectFilled(pos,{pos.x+box.x,pos.y+box.y},IM_COL32(12,20,30,240),9*scale);
            draw.AddRect(pos,{pos.x+box.x,pos.y+box.y},color,9*scale);
            ui::text(draw,fonts.text,18*scale,{pos.x+14*scale,pos.y+7*scale},color,value.c_str());
            offset+=box.y+5*scale;
        };
        badge(label,IM_COL32(118,248,155,255));
        if(index==1 && fast){
#ifdef WOPLAY_PSP
            const auto rate=woplay_host::option("fast_forward_speed","200");
            const auto text=rate=="unlimited"?translate("无限制"):rate=="150"?"1.5×":rate=="300"?"3×":rate=="400"?"4×":"2×";
            badge(text,IM_COL32(121,203,255,255));
#else
            badge(translate("快进"),IM_COL32(121,203,255,255));
#endif
        }
        if(index==1 && backward)badge(translate("倒带"),IM_COL32(255,178,86,255));
    }
}
void input(SDL_GameController* pad) {
    auto& io = ImGui::GetIO();
    if (pad) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    else io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
#ifdef WOPLAY_LOCAL_PADS
    const bool sideways=localplay::single(localplay::style(pad));
#else
    constexpr bool sideways=false;
#endif
    const auto key = [&](ImGuiKey code, SDL_GameControllerButton button, bool alternate = false) {
#ifdef WOPLAY_LOCAL_PADS
        io.AddKeyEvent(code, alternate || localplay::button(pad,button));
#else
        io.AddKeyEvent(code, alternate || (pad && SDL_GameControllerGetButton(pad, button)));
#endif
    };
    if (menu) {
        const auto axis = [pad](SDL_GameControllerAxis axis) {
            return pad ? SDL_GameControllerGetAxis(pad,axis)/32768.F : 0.F;
        };
        menu->setDisplayPanelStick({axis(SDL_CONTROLLER_AXIS_RIGHTX),axis(SDL_CONTROLLER_AXIS_RIGHTY)});
    }
    const auto x = pad ? SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX) : 0;
    const auto y = pad ? SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY) : 0;
    const bool capture=menu&&menu->bindingListening();
    key(ImGuiKey_GamepadDpadUp, SDL_CONTROLLER_BUTTON_DPAD_UP, !capture&&y < -16000);
    key(ImGuiKey_GamepadDpadDown, SDL_CONTROLLER_BUTTON_DPAD_DOWN, !capture&&y > 16000);
    key(ImGuiKey_GamepadDpadLeft, SDL_CONTROLLER_BUTTON_DPAD_LEFT, !capture&&x < -16000);
    key(ImGuiKey_GamepadDpadRight, SDL_CONTROLLER_BUTTON_DPAD_RIGHT, !capture&&x > 16000);
    const bool nintendo=
#ifdef __SWITCH__
        true;
#else
        capture||sideways;
#endif
    key(ImGuiKey_GamepadFaceDown,nintendo?SDL_CONTROLLER_BUTTON_B:SDL_CONTROLLER_BUTTON_A);
    key(ImGuiKey_GamepadFaceRight,nintendo?SDL_CONTROLLER_BUTTON_A:SDL_CONTROLLER_BUTTON_B);
    // Menu hints name X/Y by label. Binding capture reads the physical positions.
#ifdef __SWITCH__
    const bool swapXY=!capture;
#else
    constexpr bool swapXY=false;
#endif
    key(ImGuiKey_GamepadFaceUp,swapXY?SDL_CONTROLLER_BUTTON_X:SDL_CONTROLLER_BUTTON_Y);
    key(ImGuiKey_GamepadFaceLeft,swapXY?SDL_CONTROLLER_BUTTON_Y:SDL_CONTROLLER_BUTTON_X);
    key(ImGuiKey_GamepadL1, SDL_CONTROLLER_BUTTON_LEFTSHOULDER);
    key(ImGuiKey_GamepadR1, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER);
    key(ImGuiKey_GamepadL3,SDL_CONTROLLER_BUTTON_LEFTSTICK);
    key(ImGuiKey_GamepadR3,SDL_CONTROLLER_BUTTON_RIGHTSTICK);
    key(ImGuiKey_GamepadStart,SDL_CONTROLLER_BUTTON_START);
    key(ImGuiKey_GamepadBack,SDL_CONTROLLER_BUTTON_BACK);
    const auto axis=[&](SDL_GameControllerAxis line){return pad?SDL_GameControllerGetAxis(pad,line):0;};
    io.AddKeyEvent(ImGuiKey_GamepadL2,!sideways&&axis(SDL_CONTROLLER_AXIS_TRIGGERLEFT)>16000);
    io.AddKeyEvent(ImGuiKey_GamepadR2,!sideways&&axis(SDL_CONTROLLER_AXIS_TRIGGERRIGHT)>16000);
    io.AddKeyEvent(ImGuiKey_GamepadLStickUp,capture&&y<-16000);
    io.AddKeyEvent(ImGuiKey_GamepadLStickDown,capture&&y>16000);
    io.AddKeyEvent(ImGuiKey_GamepadLStickLeft,capture&&x<-16000);
    io.AddKeyEvent(ImGuiKey_GamepadLStickRight,capture&&x>16000);
    io.AddKeyEvent(ImGuiKey_GamepadRStickUp,capture&&axis(SDL_CONTROLLER_AXIS_RIGHTY)<-16000);
    io.AddKeyEvent(ImGuiKey_GamepadRStickDown,capture&&axis(SDL_CONTROLLER_AXIS_RIGHTY)>16000);
    io.AddKeyEvent(ImGuiKey_GamepadRStickLeft,capture&&axis(SDL_CONTROLLER_AXIS_RIGHTX)<-16000);
    io.AddKeyEvent(ImGuiKey_GamepadRStickRight,capture&&axis(SDL_CONTROLLER_AXIS_RIGHTX)>16000);
}
bool bindingActive() { return menu&&menu->bindingActive(); }
bool settingShortcuts(bool yShortcut) { return menu&&menu->settingShortcuts(yShortcut); }
bool memoryMarkShortcut() { return menu&&menu->memoryMarkShortcut(); }
bool stateShortcut(bool rename) { return menu&&menu->stateShortcut(rename); }
const resources::Fonts& menuFonts() { return fonts; }
void touch(const SwitchFrontend::OverlayUI::TouchInput& input) {
    if (gamePointer({input.x,input.y},input.down)) return;
    auto& io = ImGui::GetIO();
    io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
    if (input.down) io.AddMousePosEvent(input.x, input.y);
    io.AddMouseButtonEvent(0, input.down);
}
void notify(const std::string& text) { if (menu) menu->notify(text); }
Action takeAction() { return std::exchange(pending, Action::None); }
#if defined(WOPLAY_EMBEDDED_IOS) && TARGET_OS_SIMULATOR
void checkIosMenu() {
    const auto& a = smokeActions.value();
    const auto require = [](bool ok, const char* detail) {
        if (!ok) throw std::runtime_error(detail);
    };
    require(running && running->IsGameLoaded(), "No loaded game in menu");
    require(a.state(menus::SlotGroup::Manual,1).occupied == false, "Unexpected slot in fresh test game");
    require(a.cheats().empty(), "Cheats leaked between games");
    require(a.openCheatFile("") && a.editCheat(-1,"Smoke test","02000000:01"), "Cannot create cheat");
    require(a.pinCheat(0) && a.cheats().at(0).pinned, "Cannot pin cheat");
    a.toggleCheat(0);
    require(a.cheats().at(0).enabled, "Cannot enable cheat");
    require(a.deleteCheat(0) && a.cheats().empty(), "Cannot delete cheat");
    const auto memory = a.readMemory();
    require(!memory.regions.empty() && a.memoryGame(), "No game memory");
    const auto& region = memory.regions.front();
    require(a.setMemoryFreeze(region.address,region.bank,1,42,true) &&
            a.readMemory().regions.front().bytes.at(0)==42, "Memory write failed");
    a.clearMemoryFreezes();
    a.setSetting("map_a","X",true);
    require(a.setting("map_a",true)=="X", "Control binding failed");
    a.setSetting("mgba_solar_sensor_level","3",true);
    const char* value = nullptr;
    require(running->GetVariable("mgba_solar_sensor_level",&value) && value &&
            std::string(value)=="3", "Core option did not reach mGBA");
    a.setDisplaySetting("mode","integer");
    require(woplay_host::displayGeometry().mode=="integer", "Display geometry failed");
    const auto presets = woplay_menu::presets();
    const auto lcd = std::find_if(presets.begin(),presets.end(),[](const auto& preset) {
        return fs::u8path(preset.second).filename() == "lcd.slangp";
    });
    require(lcd != presets.end() && a.multiplayer, "Missing LCD preset or multiplayer menu");
    a.setShaderPreset(lcd->second);
    require(!a.shaderPresetPath().empty(), "LCD preset selection was not saved");
    a.command(menus::CoreCommand::SaveState,menus::SlotGroup::Manual,1);
}
#endif

void shutdown() {
#if defined(WOPLAY_EMBEDDED_IOS) && TARGET_OS_SIMULATOR
    smokeActions.reset();
#endif
    previews.clear();
    pendingThumbnail={};
    overlayThumbs.clear();
    overlayFile.clear();
    overlayTexture = {};
    pending = Action::None;
    pendingState.reset();
    style = {};
    menu.reset();
    if(pauseBackgroundDecode.valid())pauseBackgroundDecode={};
    pauseBackground={};
    textures.destroyTexture(pauseBackgroundTexture);
    effects.reset();
    textures.shutdown();
    shader = {};
    running = nullptr;
}
}
