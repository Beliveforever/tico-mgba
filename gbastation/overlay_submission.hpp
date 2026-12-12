#pragma once
#include "woplay/emulation/session.hpp"
#include <cstring>
#include <fstream>
#include <curl/curl.h>
#include "resource_service.hpp"
#include "TicoSafeFile.h"
#include <memory>
#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#endif
namespace overlay_submission {
using gbastation::emulation::Json;
namespace fs = std::filesystem;
inline std::string fileBytes(const fs::path& path){
    if(fs::file_size(path)>64*1024*1024)throw std::runtime_error("图片超出 64 MB");
    std::ifstream f(path,std::ios::binary);
    if(!f)throw std::runtime_error("无法打开遮罩图片");
    return std::string(std::istreambuf_iterator<char>(f),{});
}
inline void submit(const fs::path& accountFile,const fs::path& image,const std::string& id,const std::string& system){
    const std::string origin=gbastation::frontend::resourceServiceEndpoint;
    const auto account=gbastation::emulation::readJson(accountFile);
    if(account.value("origin",std::string{})!=origin)throw std::runtime_error("请先在前端登录资源站账号");
    std::string token=account.value("token",std::string{});
#ifdef _WIN32
    if(account.contains("protected_token")){
        auto hex=account.at("protected_token").get<std::string>();std::vector<BYTE> bytes;
        for(size_t i=0;i+1<hex.size();i+=2)bytes.push_back(static_cast<BYTE>(std::stoul(hex.substr(i,2),nullptr,16)));
        DATA_BLOB input{static_cast<DWORD>(bytes.size()),bytes.data()},output{};
        if(CryptUnprotectData(&input,nullptr,nullptr,nullptr,nullptr,CRYPTPROTECT_UI_FORBIDDEN,&output)){
            token.assign(reinterpret_cast<char*>(output.pbData),output.cbData);SecureZeroMemory(output.pbData,output.cbData);LocalFree(output.pbData);
        }
    }
#endif
    if(token.empty())throw std::runtime_error("请先在前端登录资源站账号");
    auto post=[&](std::string route,const std::string& body,const char* content){
        std::unique_ptr<CURL,decltype(&curl_easy_cleanup)> handle(curl_easy_init(),curl_easy_cleanup);
        if(!handle)throw std::runtime_error("网络初始化失败");
        auto* h=handle.get();auto url=origin+"/api/v1/account/"+route;
        auto* headers=curl_slist_append(nullptr,("Authorization: Bearer "+token).c_str());
        headers=curl_slist_append(headers,content);
        std::unique_ptr<curl_slist,decltype(&curl_slist_free_all)> list(headers,curl_slist_free_all);
#ifdef __SWITCH__
        const auto* ca=gbastation::frontend::resourceServiceRootCertificate;
        const auto trust=(accountFile.parent_path()/"resource-service-ca.pem").generic_u8string();
        if(!TicoSafeFile::Write(trust,ca,strlen(ca),0) || curl_easy_setopt(h,CURLOPT_CAINFO,trust.c_str())!=CURLE_OK)
            throw std::runtime_error("无法加载资源站证书");
#endif
        curl_easy_setopt(h,CURLOPT_HTTPHEADER,headers);curl_easy_setopt(h,CURLOPT_URL,url.c_str());
        curl_easy_setopt(h,CURLOPT_POSTFIELDS,body.data());curl_easy_setopt(h,CURLOPT_POSTFIELDSIZE_LARGE,curl_off_t(body.size()));
        curl_easy_setopt(h,CURLOPT_CONNECTTIMEOUT,15L);curl_easy_setopt(h,CURLOPT_TIMEOUT,150L);
        std::string response;
        curl_easy_setopt(h,CURLOPT_WRITEFUNCTION,+[](char* p,size_t s,size_t n,void* dest)->size_t{
            auto& text=*static_cast<std::string*>(dest);if(text.size()+s*n>65536)return 0;text.append(p,s*n);return s*n;
        });curl_easy_setopt(h,CURLOPT_WRITEDATA,&response);
        auto code=curl_easy_perform(h);long http=0;curl_easy_getinfo(h,CURLINFO_RESPONSE_CODE,&http);
        if(code!=CURLE_OK)throw std::runtime_error(curl_easy_strerror(code));
        auto result=Json::parse(response,nullptr,false);
        if(http<200||http>=300||!result.is_object())throw std::runtime_error(result.is_object()?result.value("error",std::string("投稿失败")):"投稿失败");
        return result;
    };
    auto uploaded=post("submission-upload",fileBytes(image),"Content-Type: application/octet-stream");
    auto name=image.filename().u8string();
    Json data={{"resource",id},{"title",image.stem().u8string()},{"version","0.0.1"},{"host","all"},{"kind","overlay"},
        {"mode","file"},{"filename",name},{"systems",Json::array({system})},{"destination","overlays/community/"+system+"/"+id+"/"+name},
        {"uploads",Json::array({{{"name",name},{"upload",uploaded.at("upload")}}})}};
    post("submissions",data.dump(),"Content-Type: application/json");
}
}
