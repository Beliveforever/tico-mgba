#pragma once
#include "woplay/emulation/session.hpp"
#include <fstream>
#include <cstring>
#include <zlib.h>
namespace overlay_config {
using Json=gbastation::emulation::Json;
namespace fs=std::filesystem;
inline constexpr char tag[]="woplay.cfg";
inline Json parse(const std::string& s){
    auto cfg=Json::parse(s,nullptr,false);
    if(!cfg.is_object())return {};
    auto mode=cfg.find("mode");
    if(mode==cfg.end()||!mode->is_string())return {};
    if(*mode=="custom"){
        auto frame=cfg.find("customFrame");
        if(frame==cfg.end()||!frame->is_object())return {};
        for(auto k:{"x","y","width","height"})
            if(!frame->contains(k)||!(*frame)[k].is_number())return {};
        if(frame->contains("keepAspect")&&!(*frame)["keepAspect"].is_boolean())return {};
        if((*frame)["width"]<=0||(*frame)["height"]<=0)return {};
    }else if(*mode!="fit"&&*mode!="fill"&&*mode!="wide"&&*mode!="integer")return {};
    for(auto k:{"offsetX","offsetY","scale","integer"})
        if(cfg.contains(k)&&!cfg[k].is_number())return {};
    return cfg;
}
inline Json read(fs::path image){
    if(image.empty())return {};
    auto side=image;side.replace_extension(".cfg");
    std::error_code ec;
    if(fs::file_size(side,ec)<=65536 && !ec){
        std::ifstream f(side,std::ios::binary);
        auto cfg=parse(std::string(std::istreambuf_iterator<char>(f),{}));
        if(cfg.is_object())return cfg;
    }
    std::ifstream f(image,std::ios::binary);
    char signature[8];if(!f.read(signature,8)||memcmp(signature,"\x89PNG\r\n\x1a\n",8))return {};
    unsigned char header[8];
    while(f.read(reinterpret_cast<char*>(header),8)){
        uint32_t n=(uint32_t(header[0])<<24)|(uint32_t(header[1])<<16)|(uint32_t(header[2])<<8)|header[3];
        if(!memcmp(header+4,"tEXt",4)&&n>=sizeof(tag)&&n<=65536){
            std::string text(n,'\0');
            if(!f.read(text.data(),n))break;
            if(!memcmp(text.data(),tag,sizeof(tag)))return parse(text.substr(sizeof(tag)));
            f.seekg(4,std::ios::cur);
        }else f.seekg(std::streamoff(n)+4,std::ios::cur);
    }
    return {};
}
inline std::string embed(std::string png,const Json& cfg){
    if(png.size()<33||memcmp(png.data(),"\x89PNG\r\n\x1a\n",8)||png.substr(12,4)!="IHDR")throw std::runtime_error("请选择 PNG 遮罩");
    std::string payload=std::string(tag,sizeof(tag))+cfg.dump();
    std::string chunk="tEXt"+payload;
    auto be=[](uint32_t v){return std::string{char(v>>24),char(v>>16),char(v>>8),char(v)};};
    for(size_t at=33;at+12<=png.size();){
        const auto* bytes=reinterpret_cast<const unsigned char*>(png.data()+at);
        size_t length=(uint32_t(bytes[0])<<24)|(uint32_t(bytes[1])<<16)|(uint32_t(bytes[2])<<8)|bytes[3];
        if(length>png.size()-at-12)throw std::runtime_error("PNG 数据不完整");
        if(!memcmp(bytes+4,"tEXt",4)&&length>=sizeof(tag)&&!memcmp(bytes+8,tag,sizeof(tag)))
            png.erase(at,length+12);
        else at+=length+12;
    }
    png.insert(33,be(payload.size())+chunk+be(crc32(0,reinterpret_cast<const Bytef*>(chunk.data()),chunk.size())));
    return png;
}
}
