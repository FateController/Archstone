#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetEnvironmentVariableA(const char*,char*,unsigned long);
#endif
namespace ArchSettings {
inline int read(const char* key, int fallback, int limit=100) {
#ifdef _WIN32
    char text[8]{};
    auto n=GetEnvironmentVariableA(key,text,sizeof(text));
    if (!n || n>=sizeof(text)) return fallback;
    char* end=nullptr;
    auto value=std::strtol(text,&end,10);
    if(end==text+n && value>=0 && value<=limit) return int(value);
#endif
    return fallback;
}
inline std::uint32_t gain(std::uint32_t base, int port=-1) {
    int bus=100;
    if(port==1) bus=read("ARCH_MUSIC",100);
    if(port==2) bus=read("ARCH_VOICE",100);
    if(port==4) bus=read("ARCH_SPEAKER",1,1)*100;
    return std::uint32_t(std::uint64_t(base)*read("ARCH_MASTER",100)*bus/10000);
}
inline void stick(std::uint8_t& a, std::uint8_t& b,int dead,int speed,bool invert) {
    if(!dead && speed==100 && !invert) return;
    const double x=int(a)-128, y=int(b)-128;
    const double radius=std::sqrt(x*x+y*y), inner=1.27*dead;
    const double scale=radius<=inner ? 0.0 : (radius-inner)/radius*speed/(100-dead);
    a=std::clamp(std::lround(128+x*scale),0L,255L);
    b=std::clamp(std::lround(128+y*(invert?-scale:scale)),0L,255L);
}
inline bool vibration(){return read("ARCH_VIB",1,1)!=0;}
}
