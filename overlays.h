#pragma once

#include "display.h"

namespace sbsms_live::player {

namespace overlay {
constexpr Uint32 ink=0xeff5fc,muted=0xa0b6c9,mint=0x67e7cf,blue=0x96caff;
constexpr Uint32 gold=0xffc582,lavender=0xd0bcff,panel=0x0e1b29,line=0x2b4053;

inline void shade(const TransportBar& bar,int x,int y,int w,int h,Uint8 alpha){
    SDL_SetRenderDrawBlendMode(bar.r,SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(bar.r,4,11,19,alpha);
    SDL_Rect rect{x,y,w,h};
    SDL_RenderFillRect(bar.r,&rect);
}
inline void right(const TransportBar& bar,int edge,int y,int s,const std::string& value,Uint32 color){
    bar.text(edge-(6*int(value.size())-1)*s,y,s,value,color);
}
} // namespace overlay

// A single non-blocking sheet. Each section is laid out in glyph pixels so
// it remains aligned with the transport at fractional desktop DPI settings.
inline void drawShortcuts(const TransportBar& bar,bool live,bool follow,bool hud){
    using namespace overlay;
    const int s=std::max(1,std::min(bar.width/494,bar.top()/230));
    const int w=482*s,h=220*s,x=(bar.width-w)/2,y=(bar.top()-h)/2;
    shade(bar,0,0,bar.width,bar.top(),155);
    bar.box(x-s,y-s,w+2*s,h+2*s,line);
    bar.box(x,y,w,h,panel);
    bar.box(x,y,w,30*s,0x152738);
    const int wave[]{4,9,15,8,12,6};
    for(int i=0;i<6;++i)
        bar.box(x+(11+3*i)*s,y+(30-wave[i])*s/2,2*s,wave[i]*s,i<4?mint:blue);
    bar.text(x+36*s,y+8*s,2*s,"CONTROLS",ink);
    right(bar,x+w-12*s,y+12*s,s,"TAB / ESC   CLOSE",muted);
    bar.box(x+240*s,y+39*s,s,170*s,line);
    struct Entry{const char* key;const char* action;int state=-1;};
    auto group=[&](int ax,int ay,const char* name,Uint32 color,const std::array<Entry,6>& entries){
        const int a=x+ax*s,b=y+ay*s;
        bar.text(a,b,s,name,color);
        const int rule=(6*int(std::strlen(name))+6)*s;
        bar.box(a+rule,b+3*s,217*s-rule,s,line);
        int row=b+14*s;
        for(const auto& entry:entries){
            const int cap=(6*int(std::strlen(entry.key))+6)*s;
            bar.box(a,row-2*s,cap,11*s,0x203448);
            bar.text(a+3*s,row,s,entry.key,color);
            bar.text(a+84*s,row,s,entry.action,ink);
            if(entry.state>=0)right(bar,a+217*s,row,s,entry.state?"ON":"OFF",entry.state?mint:muted);
            row+=12*s;
        }
    };
    group(12,39,"TRANSPORT",mint,{{
        {"SPACE","PLAY / PAUSE"},
        {"M / R","MUTE / REVERSE"},
        {"LEFT / RIGHT","SEEK 5 SECONDS"},
        {"SHIFT + L/R","SEEK 0.1 SECOND"},
        {live?"HOME / END":"HOME",live?"START / GO LIVE":"GO TO START"},
        {live?"I":"ESC",live?"CHOOSE INPUT":"CLEAR MARKS / EXIT"}
    }});
    group(253,39,"MOUSE",blue,{{
        {"LEFT DRAG","AUDITION / SEEK"},
        {"CTRL + LEFT","RELATIVE SCRUB"},
        {"RIGHT DRAG","PAN / ZOOM"},
        {"MIDDLE DRAG","SPEED / PITCH"},
        {"CTRL + MID","LOCK RATIOS"},
        {"DOUBLE CLICK","RESET SLIDER"}
    }});
    group(12,130,"SOUND AND LOOPS",lavender,{{
        {"+ / -",bar.feedback?"CHANGE SCALE":"CHANGE SPEED"},
        {"UP / DOWN","PITCH BY SEMITONE"},
        {"SHIFT + F","TOGGLE FORMANTS"},
        {"BACKSPACE","RESET SPEED AND PITCH"},
        {"A / B","MARK LOOP START / END"},
        {"L / ESC","REPEAT / CLEAR MARKS"}
    }});
    group(253,130,"DISPLAY",gold,{{
        {"F","FOLLOW",follow},
        {"H","HUD",hud},
        {"G / V","GRID / DISPLAY PANEL"},
        {"[ / ]","ZOOM IN / OUT"},
        {"7/8   9/0","TRACK / SPEC BRIGHT."},
        {"ADD SHIFT","ADJUST CONTRAST"}
    }});
}

// Read only UI-owned measurements at the same sample used by the cursor.
inline void drawHud(const TransportBar& bar,const TimeView& view,const Controls& control,
                    const Options& options,const PartialFrame* frame,I64 cursor,I64 last,
                    bool live,bool scrubbing,bool settings){
    using namespace overlay;
    const int space=settings?bar.menuX():bar.width-40*bar.cell;
    const int s=std::max(1,std::min(bar.cell,space/300));
    const int x=43*s,y=3*s,w=246*s;
    shade(bar,x,y,w,58*s,227);
    bar.box(x,y,2*s,58*s,view.follow?mint:gold);
    const char* mode=scrubbing?"SCRUB":control.paused?"PAUSED":control.speed==0.?"HOLD":
                     bar.feedback?"LOOPBACK":live?"CAPTURE":"FILE";
    bar.text(x+8*s,y+5*s,s,mode,ink);
    bar.text(x+72*s,y+5*s,s,view.follow?"FOLLOW ON":"FOLLOW OFF",view.follow?mint:gold);
    const std::string info=std::string("MAP ")+mappingLetter(options.config.mapping)+"  "+std::to_string(view.rate)+" HZ";
    right(bar,x+w-7*s,y+5*s,s,info,muted);
    bar.box(x+8*s,y+16*s,w-15*s,s,line);
    const auto tone=frame && frame->harmony.known?
        std::to_string(std::lround(440.*std::exp2((frame->harmony.note-69.)/12.)))+" HZ":"--";
    auto field=[&](int at,const char* name,const std::string& value,Uint32 color){
        bar.text(x+at*s,y+21*s,s,name,muted);
        bar.text(x+at*s,y+33*s,s,value,color);
    };
    field(8,"CURSOR",bar.stamp(cursor,view.rate),ink);
    field(72,"TRACKS",frame?std::to_string(frame->points.size()):"--",blue);
    field(119,"TONE",tone,lavender);
    const I64 behind=std::max<I64>(0,last-cursor);
    const auto delay=behind<view.rate?std::to_string(std::lround(1000.*behind/view.rate))+" MS":
                                     bar.stamp(behind,view.rate);
    field(179,live?"BEHIND":"VIEW",live?delay:bar.number(view.span,view.span<10.?3:2)+"S",gold);
    // This strip is the fader gain after mute, not a peak meter.
    const int rail=w-91*s;
    const double gain=control.audibleGain();
    const auto label=std::string(bar.feedback?"RETURN ":"GAIN ")+(control.muted?"MUTE":bar.number(100.*gain,0)+"%");
    bar.text(x+8*s,y+46*s,s,label,muted);
    bar.box(x+84*s,y+48*s,rail,2*s,line);
    if(gain>0.)bar.box(x+84*s,y+48*s,int(std::lround(rail*std::min(1.,gain))),2*s,gain>1.?gold:mint);
}

} // namespace sbsms_live::player
