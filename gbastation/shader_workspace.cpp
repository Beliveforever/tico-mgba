#include "shader_workspace.hpp"
#include "menu_page_layout.hpp"
#include "woplay/menus/file_picker.hpp"
#include "woplay/ui_components/design_system.hpp"
#include "woplay/menus/preset_save.hpp"
#include "session_data.hpp"
#include "TicoSlang.h"
#include "core_identity.hpp"
#include <imgui_internal.h>
#include "woplay/emulation/local_profiles.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <set>

namespace shader_workspace {
namespace {
namespace fs=std::filesystem;
namespace em=gbastation::emulation;
namespace res=gbastation::resources;
namespace ui=gbastation::ui;
namespace layout=woplay_menu::layout;
using Json=em::Json;
using Api=gbastation::rendering::GraphicsApi;
using layout::Board;
enum class Mode { Off, Builtin, Preset, Local };
enum class Page { List, PickMain, PickOverlay, Parameters, Save, Delete };
constexpr const char* titles[]={"关闭","内置","预设","本地"};
constexpr const char* keys[]={"off","builtin","preset","local"};
struct Asset {fs::path file;Mode mode;std::string detail;};
struct Stack {std::vector<fs::path> labels;fs::path original;};
struct Layer {fs::path source,label;int group;};
struct Editor {
    fs::path file;
    Stack stack;
    TicoSlang::Preset preset;
    Json values=Json::object();
    std::vector<std::vector<size_t>> layerParameters;
    std::string focusedParameter;
    bool restoreFocus=true;
};
struct Workspace {
    Api api=Api::Vulkan;
    Keyboard keyboard;
    Page page=Page::List;
    std::vector<Asset> assets;
    std::future<std::vector<Asset>> scan;
    bool dirty=true,focus=false;
    res::FileBrowser browser{res::FileFilter::Shaders};
    bool resetScroll=false,focusFile=false;
    std::string focusPath,focusedFile;
    ImGuiID focusedId=0;
    int format=0;
    int focusLayer=-1;
    char search[120]{},name[160]{};
    fs::path target,displayedStack;
    Stack displayedLayers;
    Editor editor;
};
Workspace ws;
fs::path root(){return fs::u8path(woplay_host::directory("root"));}
fs::path shared(){return root()/"shaders";}
std::string lower(std::string s){for(char& c:s)c=char(std::tolower(static_cast<unsigned char>(c)));return s;}
std::string ext(const fs::path& f){return lower(f.extension().u8string());}
std::string stem(const fs::path& f){return f.stem().u8string();}
std::string backend(){return ws.api==Api::Vulkan?"Vulkan":"未支持的后端";}
fs::path presetDir(){return shared()/"presets"/lower(backend());}
bool ownedPreset(const fs::path& p){return p.parent_path()==presetDir()||p.parent_path()==shared()/"presets";}
bool supported(const fs::path& p){const auto e=ext(p);return ws.api==Api::Vulkan&&(e==".slang"||e==".slangp");}
std::string reference(const fs::path& p){return em::displayAssetReference(woplay_host::module(),root(),"shaders",p);}
fs::path resolve(const std::string& ref){return em::displayAssetPath(woplay_host::module(),root(),"shaders",ref);}
Stack readStack(const fs::path& p){
    if(p.empty())return {};
    Stack stack{{p},p};
    std::ifstream in(p);std::string line;
    if(!std::getline(in,line)||line.rfind("#woplay-layers ",0)!=0)return stack;
    auto meta=Json::parse(line.substr(15),nullptr,false);
    if(!meta.is_object()||!meta.contains("layers")||!meta["layers"].is_array())return stack;
    std::vector<fs::path> labels;
    for(const auto& l:meta["layers"]){if(!l.is_string())return stack;labels.push_back((p.parent_path()/fs::u8path(l.get<std::string>())).lexically_normal());}
    if(!labels.empty())stack.labels=std::move(labels);
    if(em::insideDirectory(p,shared()/"drafts")&&meta.contains("original")&&meta["original"].is_string())
        stack.original=(p.parent_path()/fs::u8path(meta["original"].get<std::string>())).lexically_normal();
    return stack;
}
std::string effects(const Stack& s){
    std::string value;
    for(auto& l:s.labels){if(!value.empty())value+=" + ";value+=stem(l);}
    return value+"  ·  "+std::to_string(s.labels.size())+" 层";
}
std::string builtinDetail(const fs::path& p){
    static const std::map<std::string,std::string> info={{"crt-easymode","CRT · 扫描线与荧光屏效果"},{"dot","点阵 · 模拟像素点间距"},{"eagle","像素平滑 · 保留图像轮廓"},{"lcd-grid-v2","掌机 LCD · 液晶子像素网格"},{"lcd","掌机 LCD · 液晶屏纹理"},{"xbrz","像素放大 · 平滑斜线与边缘"}};
    auto it=info.find(stem(p));return it==info.end()?"核心内置滤镜":it->second;
}
std::vector<Asset> scanAssets(fs::path built,fs::path presets){
    std::vector<Asset> assets;
    for(const auto& folder:{built,presets,presets.parent_path()}){
        std::error_code ec;
        for(fs::recursive_directory_iterator it(folder,fs::directory_options::skip_permission_denied,ec),end;!ec&&it!=end;it.increment(ec)){
            const auto p=it->path();
            if(it->is_directory(ec)){if(folder!=built)it.disable_recursion_pending();continue;}
            if(ext(p)!=".slangp"||!fs::is_regular_file(it->symlink_status(ec)))continue;
            assets.push_back({p,folder==built?Mode::Builtin:Mode::Preset,folder==built?builtinDetail(p):effects(readStack(p))});
        }
    }
    std::sort(assets.begin(),assets.end(),[](const Asset& a,const Asset& b){return a.file<b.file;});
    return assets;
}
void catalog(){
    if(ws.scan.valid()&&ws.scan.wait_for(std::chrono::seconds(0))==std::future_status::ready)ws.assets=ws.scan.get();
    if(ws.dirty&&!ws.scan.valid()){
        ws.dirty=false;
        ws.scan=std::async(std::launch::async,scanAssets,woplay_host::module().root/"shaders",presetDir());
    }
}
Mode classify(const std::string& ref){
    if(ref.empty())return Mode::Off;
    if(ref.rfind("module/",0)==0)return Mode::Builtin;
    if(ref.rfind("user/presets/",0)==0)return Mode::Preset;
    return Mode::Local;
}
Mode mode(){
    const auto& v=woplay_host::displayPreferences().values;
    auto key=v.value("shaderMode",std::string{});
    for(int i=0;i<4;++i)if(key==keys[i])return Mode(i);
    return v.value("shaderEnabled",true)?classify(v.value("shaderPreset",std::string{})):Mode::Off;
}
Json memory(){
    const auto& v=woplay_host::displayPreferences().values;
    Json m=v.value("shaderSelections",Json::object());
    auto ref=v.value("shaderPreset",std::string{});
    if(!ref.empty()){auto inferred=classify(ref);if(!m.contains(keys[int(inferred)]))m[keys[int(inferred)]]=ref;}
    return m;
}
void select(Mode next,std::string ref){
    auto mem=memory();
    if(next!=Mode::Off)mem[keys[int(next)]]=ref;
    woplay_host::updateShaderSettings({{"shaderSelections",mem},{"shaderMode",keys[int(next)]},{"shaderPreset",ref},{"shaderEnabled",next!=Mode::Off&&!ref.empty()}});
}
void switchMode(Mode m){
    auto ref=memory().value(keys[int(m)],std::string{});
    if(!ref.empty()&&resolve(ref).empty())ref.clear();
    if(ref.empty()&&(m==Mode::Builtin||m==Mode::Preset)){
        auto it=std::find_if(ws.assets.begin(),ws.assets.end(),[&](const Asset& a){return a.mode==m;});
        if(it!=ws.assets.end())ref=reference(it->file);
    }
    select(m,ref);
}
bool managed(const fs::path& file){
    return em::insideDirectory(file,shared())||em::insideDirectory(file,woplay_host::module().root/"shaders")||
        em::insideDirectory(file,woplay_host::module().configFile.parent_path()/"assets");
}
Json overrides(const fs::path& file){
    if(!managed(file))return Json::object();
    return woplay_host::displayPreferences().values.at("shaderParameters").value(reference(file),Json::object());
}
TicoSlang::Preset load(const fs::path& p,bool validate=false){
    TicoSlang::Preset result;std::string error;
    if(!supported(p)||!TicoSlang::LoadPreset(p.generic_u8string(),result,error))
        throw std::runtime_error(error.empty()?"渲染后端不支持此格式":error);
    if(validate)for(const auto& pass:result.passes){TicoSlang::CompiledPass binary;if(!TicoSlang::Compile(pass.source,binary,error))throw std::runtime_error(error);}
    return result;
}
std::vector<Layer> layers(const fs::path& file){
    auto stack=readStack(file);std::vector<Layer> list;
    for(size_t i=0;i<stack.labels.size();++i)list.push_back({file,stack.labels[i],stack.labels.size()==1?-1:int(i+1)});
    return list;
}
std::string portable(const fs::path& file,const fs::path& base){
    const auto relative=file.lexically_relative(base);
    return (relative.empty()?file:relative).generic_u8string();
}
void writeStack(const fs::path& out,const std::vector<Layer>& list,const fs::path& original){
    std::vector<std::string> sources;std::vector<int> groups;std::map<std::string,float> edits;
    Json meta={{"original",portable(original,out.parent_path())},{"layers",Json::array()}};
    for(size_t i=0;i<list.size();++i){
        const auto& l=list[i];
        sources.push_back(l.source.generic_u8string());groups.push_back(l.group);
        meta["layers"].push_back(portable(l.label,out.parent_path()));
        // Per-file overrides are scoped to the old layer ID. Carry them with the layer when it moves.
        if(ext(l.source)!=".slangp")continue;
        const auto old=overrides(l.source);
        const auto prefix=l.group>0?"Layer"+std::to_string(l.group)+"_":"";
        for(const auto& item:old.items()){
            if(!item.value().is_number()||item.key().rfind(prefix,0)!=0)continue;
            auto id=item.key().substr(prefix.size());
            edits[(list.size()>1?"Layer"+std::to_string(i+1)+"_":"")+id]=item.value();
        }
    }
    fs::create_directories(out.parent_path());
    TicoSlang::SaveCombinedPreset(out.generic_u8string(),sources,edits,meta.dump(),groups);
}
void local(const std::vector<Layer>& list,const fs::path& original){
    auto id=woplay_host::currentGameId();auto dir=shared()/"drafts"/WOPLAY_CORE_ID/(id.empty()?"default":id);
    auto previous=resolve(memory().value("local",std::string{}));
    auto file=dir/(previous.filename()=="stack-a.slangp"?"stack-b.slangp":"stack-a.slangp");
    writeStack(file,list,original);const auto ref=reference(file);
    woplay_host::clearShaderValues(ref);select(Mode::Local,ref);
}
void browseDirectory(const std::string& path){
    std::string error;
    const auto previous=ws.browser.directory();
    if(!(path.empty()?ws.browser.up(error):ws.browser.open(path,error)))throw std::runtime_error(error);
    ws.focusPath=path.empty()?previous:std::string{};
    ws.focusedId=0;
    ws.resetScroll=true;ws.focusFile=true;ws.search[0]=0;
}
void openPage(Page p){
    if(p==Page::PickMain||p==Page::PickOverlay){
        std::error_code ec;fs::create_directories(shared(),ec);
        std::string error;
        const auto& values=woplay_host::displayPreferences().values;
        const auto original=values.value("shaderLocalOriginal",std::string{});
        const auto last=p==Page::PickOverlay?memory().value("overlaySource",original):original;
        ws.focusPath.clear();ws.focusedId=0;
        bool restored=false;
        if(!last.empty()){
            const auto source=(root()/fs::u8path(last)).lexically_normal();
            if(supported(source)&&ws.browser.open(source.parent_path().u8string(),error)){
                restored=true;
                ws.focusPath=source.u8string();
            }
        }
        if(!restored&&(ec||!ws.browser.open(shared().u8string(),error)))
            throw std::runtime_error(ec?ec.message():error);
        ws.resetScroll=ws.focusFile=true;ws.search[0]=0;ws.format=0;
    }
    ws.page=p;ws.focus=true;ws.displayedStack.clear();
}
void edit(const fs::path& file){
    Editor e;e.file=file;e.stack=readStack(file);e.preset=load(file);
    auto stored=overrides(file);
    e.layerParameters.resize(e.stack.labels.size());
    std::map<std::string,size_t> owners;
    for(const auto& pass:e.preset.passes){
        const size_t group=pass.layer && pass.layer<=e.layerParameters.size()?pass.layer-1:0;
        for(const auto& param:pass.source.parameters)owners.emplace(param.id,group);
    }
    for(size_t i=0;i<e.preset.parameters.size();++i){
        const auto& param=e.preset.parameters[i];
        e.values[param.id]=stored.value(param.id,param.value);
        e.layerParameters[owners.at(param.id)].push_back(i);
    }
    ws.editor=std::move(e);openPage(Page::Parameters);
    woplay_host::previewShader(file.generic_u8string(),ws.editor.values);
}
void finishEdit(){
    auto& e=ws.editor;
    woplay_host::previewShader("",Json::object());
    Json changes=Json::object();
    auto stored=overrides(e.file);
    for(const auto& param:e.preset.parameters){
        float value=e.values.at(param.id);
        if(value!=stored.value(param.id,param.value))changes[param.id]=value==param.value?Json(nullptr):Json(value);
    }
    woplay_host::editShaderValues(reference(e.file),changes);
    openPage(Page::List);
}
void save(bool named){
    auto file=ws.target;auto stack=readStack(file);
    fs::path dest;
    if(named){
        std::string name=ws.name;
        if(name.empty()||name.size()>150||name.find_first_of("/\\:*?\"<>|")!=std::string::npos||name.front()=='.'||name.back()=='.'||name.back()==' ')
            throw std::runtime_error("请输入有效的预设名称");
        dest=presetDir()/fs::u8path(name+".slangp");
        if(fs::exists(dest))throw std::runtime_error("同名预设已存在，请更换名称");
    }else{
        dest=stack.original;
        if(ext(dest)==".slang")dest+=fs::u8path(".woplay.slangp");
        const auto assets=woplay_host::module().configFile.parent_path()/"assets";
        auto selected=woplay_host::displayPreferences().values.value("shaderLocalOriginal",std::string{});
        const bool picked=!selected.empty()&&(root()/fs::u8path(selected)).lexically_normal()==stack.original.lexically_normal();
        if(ext(dest)!=".slangp"||em::insideDirectory(dest,woplay_host::module().root/"shaders")||
           (!picked&&!em::insideDirectory(dest,shared())&&!em::insideDirectory(dest,assets)))
            throw std::runtime_error("原文件不可写，请另存为预设");
    }
    writeStack(dest,layers(file),named?dest:stack.original);
    woplay_host::shaderFileChanged(dest.generic_u8string());
    if(managed(dest))woplay_host::clearShaderValues(reference(dest));
    ws.dirty=true;openPage(Page::List);
    woplay_menu::notify(named?"预设已保存":"已覆盖本地配置");
}

void textField(const Board& b,const char* id,const char* title,char* buf,size_t n,float width){
    if(ws.keyboard){
        // The system keyboard owns this edit. An active InputText would copy its old
        // private buffer over the returned name on the following frame.
        const auto pos=ImGui::GetCursorScreenPos();
        const ui::Rect bounds{pos,{pos.x+width,pos.y+36*b.scale}};
        const auto hit=b.control(id,bounds,layout::card);
        b.label((pos.x-b.point(0,0).x)/b.scale+10,(pos.y-b.point(0,0).y)/b.scale+6,17,
                *buf?buf:title,*buf?layout::ink:layout::muted,width/b.scale-20);
        if(hit.activated){
            if(auto value=ws.keyboard(title,buf,int(n/2))){
                if(value->size()>=n)woplay_menu::notify("输入内容过长");
                else std::snprintf(buf,n,"%s",value->c_str());
            }
        }
        return;
    }
    ImGui::SetNextItemWidth(width);
    ImGui::InputTextWithHint(id,title,buf,n);
}
bool pressed(ImGuiKey pad,ImGuiKey keyboard){
    return ImGui::IsKeyPressed(pad,false)||ImGui::IsKeyPressed(keyboard,false);
}
void section(const Board& b,float y,const std::string& title,const std::string& detail){
    b.label(5,y,22,title);b.label(5,y+29,18,detail,layout::muted,b.width-10);
}
void top(const Board& b,Mode m){
    b.label(6,0,25,"游戏画面效果");
    b.label(b.width-237,6,16,backend()+"  ·  Slang  (.slangp / .slang)",layout::muted);
    const auto& colors=gbastation::menus::menuPalette();
    const auto track=b.rect(0,43,b.width,48);
    ui::design::panel(b.draw,track,15*b.scale,b.scale,ui::SurfaceKind::Tab,
                      ui::apple_tokens::MaterialRole::NavigationGlass,gbastation::menus::menuDark());
    const float w=(b.width-8)/4;
    for(int i=0;i<4;++i){
        const auto rect=b.rect(4+i*w,47,w,40);
        if(ws.focus&&i==int(m)){ImGui::SetKeyboardFocusHere();ws.focus=false;}
        ImGui::SetCursorScreenPos(rect.min);
        const bool pressed=ImGui::InvisibleButton(keys[i],rect.size(),ImGuiButtonFlags_EnableNav);
        const bool focused=ImGui::IsItemFocused();
        const bool activate=ui::itemActivation(pressed,rect,focused);
        if(i==int(m)||ImGui::IsItemHovered()||focused)
            b.draw.AddRectFilled(rect.min,rect.max,i==int(m)?colors.accent:colors.accentSoft,12*b.scale);
        if(focused)ui::focusRing(b.draw,rect,12*b.scale,b.scale);
        b.center(rect,19,titles[i],i==int(m)?IM_COL32_WHITE:colors.textPrimary);
        if(activate&&i!=int(m)){switchMode(Mode(i));ws.focus=false;}
    }
}
void catalogList(const Board& b,Mode m,const fs::path& current){
    bool preset=m==Mode::Preset;
    section(b,105,preset?"预设着色器":"内置着色器",preset?"A 应用　 X 参数　 − 删除预设":"A 应用当前项　 X 调整参数");
    ImGui::SetCursorScreenPos(b.point(0,164));
    fs::path chosen;bool editParameters=false;
    if(ImGui::BeginChild("##effect_list",{0,0},ImGuiChildFlags_NavFlattened,
                         ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoScrollbar)){
        Board l{b.scale};int i=0;
        for(const auto& a:ws.assets){
            if(a.mode!=m)continue;
            ImGui::PushID(a.file.generic_u8string().c_str());
            float y=i++*80.f+3;float rowWidth=l.width-(preset?179:103);
            const auto name=stem(a.file);
            const bool selected=current==a.file;
            const auto row=ui::design::listRow("apply",l.rect(3,y,rowWidth-5,71),woplay_menu::menuFonts(),
                {"",nullptr,selected?"已选用":nullptr},selected,gbastation::menus::menuDark(),l.scale);
            const float space=rowWidth-(selected?128:36);
            l.label(18,y+4,20,name,layout::ink,space);
            l.label(18,y+36,18,a.detail,layout::muted,space);
            const bool param=l.action("params",rowWidth+3,y+12,92,46,"X 参数");
            bool focused=row.focused||ImGui::IsItemFocused();
            bool remove=false;
            if(preset){
                remove=l.action("delete",rowWidth+102,y+12,70,46,"− 删除");focused=focused||ImGui::IsItemFocused();
            }
            ImGui::PopID();
            if(remove||(preset&&focused&&(pressed(ImGuiKey_GamepadBack,ImGuiKey_Minus)||ImGui::IsKeyPressed(ImGuiKey_Delete,false)))){
                ws.target=a.file;openPage(Page::Delete);break;
            }
            if(param||(focused&&pressed(ImGuiKey_GamepadFaceLeft,ImGuiKey_X))){chosen=a.file;editParameters=true;break;}
            if(row.activated){chosen=a.file;break;}
        }
        if(!i)l.label(6,9,18,ws.scan.valid()?"正在读取列表…":preset?"暂无预设。在本地页面保存组合后会出现在这里。":"这台设备尚未安装内置着色器。",layout::muted);
        l.finish(std::max(48.f,i*80.f+3));
    }
    ImGui::EndChild();
    if(!chosen.empty()){if(editParameters)edit(chosen);else {load(chosen,true);select(m,reference(chosen));}}
}
void localPage(const Board& b,const fs::path& path){
    if(ws.displayedStack!=path||path.empty()){ws.displayedStack=path;ws.displayedLayers=readStack(path);}
    const auto& stack=ws.displayedLayers;
    b.label(4,107,22,"本地着色器");b.label(b.width-112,112,16,"共 "+std::to_string(stack.labels.size())+" 层",layout::muted);
    const char* buttons[]={"选择本地着色器","添加叠加着色器","调整参数","保存"};
    const float w=(b.width-24)/4;
    for(int i=0;i<4;++i){
        ImGui::BeginDisabled(i!=0&&path.empty());auto hit=b.action(buttons[i],i*(w+8),149,w,48,buttons[i],i==3?layout::primary:layout::card);ImGui::EndDisabled();
        if(hit){
            if(i==0||i==1)openPage(i==0?Page::PickMain:Page::PickOverlay);
            if(i==2)edit(path);
            if(i==3){ws.target=path;ws.name[0]=0;openPage(Page::Save);}
        }
    }
    ImGui::SetCursorScreenPos(b.point(0,211));
    std::vector<Layer> changedLayers;
    int movedTo=-1;
    if(ImGui::BeginChild("##stack",{0,0},ImGuiChildFlags_NavFlattened,
                         ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoScrollbar)){
        Board l{b.scale};float y=3;
        for(size_t i=0;i<stack.labels.size();++i){
            if(i<2){l.label(4,y,18,i==0?"主着色器":"叠加着色器",layout::gold);y+=32;}
            const auto& file=stack.labels[i];l.box(l.rect(3,y,l.width-6,64));
            l.label(17,y+6,20,(i?std::to_string(i)+"  ":"")+file.filename().u8string(),layout::ink,l.width-253);
            l.label(17,y+37,14,ext(file)+"  ·  "+backend()+"  ·  格式兼容",layout::muted);
            ImGui::PushID(int(i));int change=0;
            if(i==0){
                if(l.action("replace",l.width-82,y+11,65,42,"更换"))openPage(Page::PickMain);
            }else{
                const char* ops[]={"上移","下移","移除"};
                for(int k=0;k<3;++k){
                    const auto r=l.rect(l.width-228+73*k,y+11,65,42);
                    const bool available=k==0?i>1:k==1?i+1<stack.labels.size():true;
                    if(!available){
                        l.center(r,17,ops[k],layout::line);
                        continue;
                    }
                    if(ws.focusLayer==int(i)){ImGui::SetKeyboardFocusHere();ws.focusLayer=-1;}
                    const auto item=l.control(ops[k],r);
                    l.center(r,19,ops[k]);
                    if(item.focused)l.draw.AddRect(r.min,r.max,layout::accent,12*l.scale,2*l.scale);
                    if(item.activated)change=k+1;
                }
            }
            ImGui::PopID();y+=75;
            if(change){
                auto chain=layers(path);
                if(change==3)chain.erase(chain.begin()+i);
                else{
                    const size_t target=change==1?i-1:i+1;
                    std::swap(chain[i],chain[target]);
                    movedTo=int(target);
                }
                changedLayers=std::move(chain);
            }
        }
        if(stack.labels.empty())l.label(5,10,18,"选择本地文件以设置主着色器。",layout::muted);
        l.finish(std::max(48.f,y));
    }
    ImGui::EndChild();
    if(!changedLayers.empty()){local(changedLayers,stack.original);ws.focusLayer=movedTo;}
}
void pick(const Board& b,bool append){
    const char* formats[]={"全部",".slangp",".slang",".glslp",".glsl"};
    const bool ready=!(ImGui::GetCurrentContext()->CurrentItemFlags&ImGuiItemFlags_Disabled);
    if(ready&&!ImGui::GetIO().WantTextInput&&(pressed(ImGuiKey_GamepadBack,ImGuiKey_Minus)||ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract,false))){
        openPage(Page::List);return;
    }
    const auto button=[&](const char* id,ui::Rect row){
        ImGui::SetCursorScreenPos(row.min);
        ui::CapsuleOptions opt;opt.shape=ui::CapsuleShape::RoundedRectangle;opt.cornerRadius=10;
        opt.textColor=opt.selectedTextColor=gbastation::menus::menuPalette().textPrimary;
        auto paper=ui::design::material(ui::SurfaceKind::Capsule,ui::apple_tokens::MaterialRole::InteractiveGlass,
                                        gbastation::menus::menuDark());
        return ui::capsule(id,row,woplay_menu::menuFonts(),"",nullptr,nullptr,false,b.scale,paper,opt).activated;
    };
    const auto toolbar=[&](ImVec2 start,float width){
        ImGui::SetCursorScreenPos(start);
        textField(b,"##search","搜索当前目录",ws.search,sizeof(ws.search),width*.40f);
        const float step=width*.58f/5;
        for(int i=0;i<5;++i){
            ImVec2 at{start.x+width*.42f+i*step,start.y};
            ui::Rect r{at,{at.x+step-3*b.scale,at.y+35*b.scale}};
            auto hit=b.control(formats[i],r,layout::card,ws.format==i);
            b.center(r,14,formats[i]);if(hit.activated){ws.format=i;ws.resetScroll=true;}
        }
    };
    const auto visible=[&](const res::FileEntry& e){
        return e.parent||((e.directory||!ws.format||ext(fs::u8path(e.name))==formats[ws.format])&&
            lower(e.name).find(lower(ws.search))!=std::string::npos);
    };
    const auto status=[&](const res::FileEntry& e){
        const auto file=fs::u8path(e.path);const bool ok=supported(file);
        return gbastation::menus::FileStatus{ext(file)+" · "+(ok?backend()+" 兼容":"需要 OpenGL · 当前 "+backend()),ok};
    };
    const auto& entries=ws.browser.entries();
    if(ready&&ws.focusFile&&!ws.focusPath.empty()&&
       std::none_of(entries.begin(),entries.end(),[&](const auto& e){
           return e.path==ws.focusPath&&visible(e)&&(e.directory||supported(fs::u8path(e.path)));
       }))ws.focusPath.clear();
    if(ready&&!ws.focusFile&&ws.focusedId&&ImGui::GetCurrentContext()->NavId==ws.focusedId&&!ImGui::GetIO().WantTextInput){
        const int delta=int(ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight)||ImGui::IsKeyPressed(ImGuiKey_RightArrow))
                       -int(ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft)||ImGui::IsKeyPressed(ImGuiKey_LeftArrow));
        if(delta){
            std::vector<const res::FileEntry*> files;
            int current=-1;
            for(const auto& e:entries){
                if(e.directory||!visible(e)||!supported(fs::u8path(e.path)))continue;
                if(e.path==ws.focusedFile)current=int(files.size());
                files.push_back(&e);
            }
            if(current>=0){
                ws.focusPath=files[std::clamp(current+10*delta,0,int(files.size())-1)]->path;
                ws.focusFile=true;
            }
        }
    }
    const auto focus=[&](const res::FileEntry& e){
        if(ws.focusFile&&(ws.focusPath.empty()||ws.focusPath==e.path)){
            auto* window=ImGui::GetCurrentWindow();
            ImGui::FocusWindow(window);ImGui::SetFocusID(ImGui::GetItemID(),window);
            ImGui::NavMoveRequestCancel();ImGui::SetNavCursorVisible(true);
            ImGui::GetCurrentContext()->NavInitRequest=false;
            ImGui::SetScrollHereY(.5f);
            ws.focusFile=false;ws.focusPath.clear();
        }
        if(ImGui::IsItemFocused()){
            ws.focusedId=e.directory?0:ImGui::GetItemID();
            ws.focusedFile=e.path;
        }
    };
    auto selected=gbastation::menus::filePickerRows(ws.browser,ws.resetScroll,b.scale,woplay_menu::menuFonts(),ready,
        append?"选择叠加着色器 · 左右跳 10 项":"选择主着色器 · 左右跳 10 项","上一级","此目录没有匹配的着色器文件",button,43,toolbar,visible,status,nullptr,focus);
    if(!selected)return;
    if(selected->directory){browseDirectory(selected->path);return;}
    const auto chosen=fs::u8path(selected->path);
    if(supported(chosen)){
        auto effective=chosen;
        if(ext(chosen)==".slang"){
            auto companion=chosen;companion+=".woplay.slangp";
            if(fs::is_regular_file(companion))effective=companion;
        }
        load(effective,true);
        auto current=fs::u8path(woplay_host::configuredShaderPath());
        auto chain=layers(current);auto added=layers(effective);auto original=readStack(current).original;
        if(append)chain.insert(chain.end(),added.begin(),added.end());
        else{
            if(!chain.empty()){
                chain.erase(chain.begin());
                if(effective!=chosen&&original==chosen)added.resize(1);
            }
            chain.insert(chain.begin(),added.begin(),added.end());original=chosen;
        }
        local(chain,original);
        if(!append)woplay_host::updateShaderSettings({{"shaderLocalOriginal",portable(chosen,root())}});
        else{
            auto selections=memory();
            selections["overlaySource"]=portable(chosen,root());
            woplay_host::updateShaderSettings({{"shaderSelections",selections}});
        }
        openPage(Page::List);
    }
}
void parameterRow(const Board& l,float top,Editor& e,const TicoSlang::Parameter& p){
    float v=e.values[p.id].get<float>();char range[100];
    std::snprintf(range,sizeof(range),"%.4g – %.4g    ·    步长 %.4g",p.minimum,p.maximum,p.step);
    ImGui::PushID(p.id.c_str());
    const bool toggle=p.minimum==0&&p.maximum==1&&p.step==1;
    const float step=p.step>0?p.step:(p.maximum-p.minimum)/100.f;
    if(e.restoreFocus && !(ImGui::GetCurrentContext()->CurrentItemFlags&ImGuiItemFlags_Disabled) &&
       (e.focusedParameter.empty()||e.focusedParameter==p.id)){
        ImGui::SetKeyboardFocusHere();e.restoreFocus=false;
    }
    const auto r=l.rect(3,top,l.width-6,66);
    auto row=l.control("parameter",r);
    const float left=l.width*.52f,right=l.width-22;
    const float old=v;
    if(row.focused){
        if(!e.restoreFocus)e.focusedParameter=p.id;
        const bool dec=ImGui::IsKeyPressed(ImGuiKey_LeftArrow)||ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft);
        const bool inc=ImGui::IsKeyPressed(ImGuiKey_RightArrow)||ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight);
        if(dec||inc){
            ImGui::NavMoveRequestCancel();
            v=toggle?(inc?1.f:0.f):std::clamp(v+(inc?step:-step),p.minimum,p.maximum);
        }
    }
    if(toggle&&row.activated)v=old>=.5f?0.f:1.f;
    if(!toggle&&ImGui::IsItemActive()&&ImGui::IsMouseDown(0)){
        float mouse=(ImGui::GetIO().MousePos.x-l.origin.x)/l.scale;
        const auto start=(ImGui::GetIO().MouseClickedPos[0].x-l.origin.x)/l.scale;
        if(start>=left-8){
            const float fraction=std::clamp((mouse-left)/(right-left),0.f,1.f);
            v=p.minimum+fraction*(p.maximum-p.minimum);
            if(step>0)v=std::clamp(p.minimum+std::round((v-p.minimum)/step)*step,p.minimum,p.maximum);
        }
    }
    if(row.focused)l.draw.AddRect(r.min,r.max,layout::accent,12*l.scale,2*l.scale);
    l.label(16,top+4,19,p.description,layout::ink,l.width*.5f-18);
    l.label(16,top+37,14,range,layout::muted);
    char value[36];std::snprintf(value,sizeof(value),"%.5g",double(v));
    l.center(l.rect(left,top+4,right-left,29),18,toggle?(v>=.5f?"开启":"关闭"):value);
    const auto track=l.rect(left,top+45,right-left,4);
    l.draw.AddRectFilled(track.min,track.max,layout::line,2*l.scale);
    const float fraction=p.maximum>p.minimum?std::clamp((v-p.minimum)/(p.maximum-p.minimum),0.f,1.f):0.f;
    const ImVec2 knob{track.min.x+fraction*track.size().x,track.min.y+2*l.scale};
    l.draw.AddLine({track.min.x,knob.y},knob,layout::accent,3*l.scale);
    l.draw.AddCircleFilled(knob,6*l.scale,row.focused?layout::gold:layout::ink);
    const bool changed=v!=old;
    ImGui::PopID();
    if(changed){e.values[p.id]=v;woplay_host::previewShader(e.file.generic_u8string(),e.values);}
}
bool parameters(const Board& b){
    auto& e=ws.editor;
    b.label(4,0,24,"调整参数");b.label(4,37,16,em::insideDirectory(e.file,shared()/"drafts")?"本地组合":stem(e.file),layout::muted,b.width-540);
    const bool show=b.action("show",b.width-444,2,78,40,"Y 预览");
    if(show||(!(ImGui::GetCurrentContext()->CurrentItemFlags&ImGuiItemFlags_Disabled)&&
              pressed(ImGuiKey_GamepadFaceUp,ImGuiKey_Y))){e.restoreFocus=true;return true;}
    if(b.action("defaults",b.width-357,2,110,40,"全部重置")){
        for(const auto& p:e.preset.parameters)e.values[p.id]=p.initial;
        woplay_host::previewShader(e.file.generic_u8string(),e.values);
    }
    if(b.action("apply",b.width-238,2,112,40,"确认应用",layout::primary)){finishEdit();return false;}
    bool preset=ownedPreset(e.file);
    if(b.action("done",b.width-116,2,113,40,preset?"保存…":"返回")){
        if(preset){auto file=e.file;finishEdit();ws.target=file;ws.name[0]=0;openPage(Page::Save);}
        else back();
        return false;
    }
    ImGui::SetCursorScreenPos(b.point(0,78));
    if(ImGui::BeginChild("##parameters",{0,0},ImGuiChildFlags_NavFlattened,
                         ImGuiWindowFlags_NoBackground|ImGuiWindowFlags_NoScrollbar)){
        Board list{b.scale};
        float y=3;
        for(size_t i=0;i<e.stack.labels.size();++i){
            const auto title=(i?"叠加层 "+std::to_string(i):std::string("主着色器"))+"  ·  "+stem(e.stack.labels[i]);
            list.label(6,y,19,title,layout::gold,list.width-12);
            y+=36;
            const auto& indices=e.layerParameters[i];
            for(size_t index:indices){
                parameterRow(list,y,e,e.preset.parameters[index]);
                y+=77;
            }
            if(indices.empty()){
                list.label(16,y,16,"此层没有可调整的参数。",layout::muted);
                y+=34;
            }
            y+=10;
        }
        list.finish(y);
    }
    ImGui::EndChild();return false;
}
void savePage(const Board& b){
    using namespace gbastation::menus;
    const bool preset=ownedPreset(ws.target);
    const auto original=preset?ws.target:readStack(ws.target).original;
    const bool companion=!preset&&ext(original)==".slang";
    const auto title=preset?"保存预设":"保存着色器";
    const auto source=preset?stem(original):original.filename().u8string()+(companion?".woplay.slangp":"");
    const auto action=presetSavePanel(woplay_menu::menuFonts(),b.scale,
        {title,"取消","另存为预设","输入新预设名称","保存预设",
         preset?"当前预设":"本地配置",source,preset?"覆盖当前预设":companion?"保存本地配置":"覆盖本地配置"},
        ws.name,sizeof(ws.name),int(sizeof(ws.name)/2),ws.keyboard,ws.focus);
    ws.focus=false;
    if(action==PresetSaveAction::Cancel)back();
    else if(action==PresetSaveAction::TooLong)woplay_menu::notify("输入内容过长");
    else if(action==PresetSaveAction::Replace||action==PresetSaveAction::Create)
        save(action==PresetSaveAction::Create);
}
void deletePage(const Board& b){
    section(b,0,"删除预设","删除后，同一渲染后端的其他核心也将无法读取此预设。");
    b.label(5,86,22,stem(ws.target),layout::gold);
    if(b.action("cancel",4,145,(b.width-18)/2,52,"取消")){back();return;}
    if(b.action("delete",b.width/2+6,145,(b.width-18)/2,52,"确认删除",layout::danger)){
        if(!ownedPreset(ws.target)||!em::insideDirectory(ws.target,shared()/"presets"))throw std::runtime_error("预设路径无效");
        bool active=fs::u8path(woplay_host::configuredShaderPath())==ws.target;
        if(!fs::remove(ws.target))throw std::runtime_error("预设已不存在");
        if(active)select(Mode::Preset,"");
        ws.assets.erase(std::remove_if(ws.assets.begin(),ws.assets.end(),[](auto& a){return a.file==ws.target;}),ws.assets.end());
        ws.dirty=true;openPage(Page::List);woplay_menu::notify("已删除预设");
    }
    b.finish(210);
}
}
void initialize(Api api,Keyboard keyboard){ws=Workspace{};ws.api=api;ws.keyboard=std::move(keyboard);}
void close(){woplay_host::previewShader("",Json::object());ws.page=Page::List;ws.focusLayer=-1;ws.editor={};ws.displayedStack.clear();ws.dirty=true;}
int listMode(){return ws.page==Page::List?int(mode()):ws.page==Page::Parameters?-3:(ws.page==Page::PickMain||ws.page==Page::PickOverlay)?-2:-1;}
bool back(){
    if(listMode()==-2&&!ImGui::IsKeyPressed(ImGuiKey_Escape,false)&&!ws.browser.atRoot()){
        try{browseDirectory({});}catch(const std::exception& e){woplay_menu::notify(e.what());}
        return true;
    }
    if(ws.page==Page::List){close();return false;}woplay_host::previewShader("",Json::object());openPage(Page::List);return true;}
bool draw(float scale){
    bool preview=false;
    const Page page=ws.page;
    // Keep navigation scopes separate and balance ImGui state even when a file operation fails.
    ImGui::PushID(int(page));
    if(ws.focus&&page!=Page::List&&page!=Page::Save){if(page!=Page::Parameters||ws.editor.preset.parameters.empty())ImGui::SetKeyboardFocusHere();ws.focus=false;}
    Board b{scale};
    try{
        catalog();
        if(page==Page::List){
            auto m=mode();top(b,m);m=mode();auto current=fs::u8path(woplay_host::configuredShaderPath());
            if(m==Mode::Off){
                section(b,111,"关闭着色器","使用核心的原始画面输出。");
                auto r=b.rect(4,176,b.width-8,74);b.box(r);b.label(22,188,21,"着色器已关闭");b.label(22,221,15,"内置、预设和本地组合均已保留。",layout::muted);
                b.label(b.width-110,201,16,"已选择",layout::mint);b.finish(261);
            }else if(m==Mode::Local)localPage(b,current);else catalogList(b,m,current);
        }else if(page==Page::Parameters)preview=parameters(b);
        else if(page==Page::Save)savePage(b);
        else if(page==Page::Delete)deletePage(b);
        else pick(b,page==Page::PickOverlay);
    }catch(const std::exception& e){woplay_menu::notify(e.what());}
    ImGui::PopID();
    return preview;
}
}
