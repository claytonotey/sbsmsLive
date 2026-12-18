// Build with g++ -std=c++17 -O2 tests/follow.cpp $(pkg-config --cflags --libs sdl2) -o follow-test
#include "../display.h"
#include <iostream>

using namespace sbsms_live;
using namespace sbsms_live::player;

static void check(bool ok,const char* message){
    if(!ok)throw std::runtime_error(message);
}

int main()try{
    constexpr int fs=48000;
    const auto visible=[](const TimeView& v,I64 t){return v.left<=t && t<=v.sample(1.);};
    TimeView live{fs,60.,1.,0.,true,true};
    for(I64 t=2*fs;t<5*fs;t+=960){
        const auto old=live.left;
        live.update(t,0,t+1000,false);
        check(live.left>old && visible(live,t),"Live playhead failed to advance");
    }
    const I64 held=5*fs-2400;
    for(I64 t=5*fs;t<8*fs;t+=960){
        const auto old=live.left;
        live.update(held,0,t,true);
        check(live.left>old && visible(live,t),"Held audio stopped live scrolling");
    }
    live.toggleFollow();
    const auto pinned=live.left;
    live.update(held,0,9*fs,true);
    check(live.left==pinned,"Follow off moved the view");
    live.toggleFollow();
    live.update(held,0,10*fs,true);
    check(visible(live,10*fs),"Follow did not resume while held");
    live.update(3*fs,15*fs,16*fs,false);
    check(live.left>=15*fs,"Expired samples visible");

    TimeView file{fs,12.,.5,0.,true,false};
    for(int sign:{1,-1}){
        const I64 start=sign>0?0:12*fs;
        for(I64 i=0;i<=12*fs;i+=960){
            const I64 t=start+sign*i;
            const double old=file.left;
            file.update(t,0,12*fs,false);
            check(visible(file,t),"Playback left the view");
            check(std::abs(file.left-old)<=960.001,"Viewport jumped while following");
        }
    }
    file.update(9*fs,0,12*fs,true);
    check(visible(file,9*fs),"File scrub lost selected time");
    file.toggleFollow();
    file.zoom(.25,6*fs,.5,0,12*fs);
    const double panned=file.left;
    file.update(11*fs,0,12*fs,false);
    check(file.left==panned,"Manual pan was overwritten");
    file.toggleFollow();
    file.update(11*fs,0,12*fs,false);
    check(visible(file,11*fs),"Follow did not resume after pan");
    std::cout<<"PASS  Scrolling, live hold, forward/reverse, pan, history rollover and Follow\n";
    return 0;
}catch(const std::exception& e){
    std::cerr<<e.what()<<'\n';return 1;
}
