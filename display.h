#pragma once

#include "app.h"
#include "harmony.h"

#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <numeric>
#include <cstring>
#include <deque>
#include <iomanip>
#include <iterator>
#include <memory>
#include <sstream>

namespace sbsms_live::player {

constexpr int bins = 256, displayHz = 20;
using Column = std::array<Uint8,bins>;

inline void checkSDL(bool ok) {
    if (!ok) throw std::runtime_error(SDL_GetError());
}
inline Uint8 powerCode(double power) {
    // Half-dB input bins, independent of the current display settings. Zero is silence.
    if (!(power>1e-12)) return 0;
    return Uint8(std::clamp(1L+std::lround(2.*(120.+10.*std::log10(power))),1L,255L));
}
inline double displayLevel(double db) {
    const double above=db+66.;
    if (above<=0.) return 0.;
    return above<24. ? above*above/(48.*48.) : std::min(1.,(above-12.)/48.);
}
constexpr Uint32 spectrumBlack=0xff010202u;
// paukn's cone-response rainbow, indexed by log pitch and display intensity.
// All cone fits and arctangents are evaluated once, outside the paint loop.
class PitchColors {
    static constexpr int stepsPerNote=64, octave=12*stepsPerNote;
    using Triple=std::array<double,3>;
    using Matrix=std::array<Triple,3>;
    std::vector<std::array<Uint32,256>> wheel{octave};
    const double octavesShown;
    const double bottom=std::log2(10./440.)+.75; // A is nine semitones above C.
    static Triple cones(double omega) {
        auto lobe=[&](double center,double width) {
            return 1./(1.+sq((omega-center)/width));
        };
        constexpr Triple center{.25,.45,.75},width{.20,.25,.15},gain{.9,1.1,1.9};
        Triple cone{};
        for (int c=0;c<3;++c)
            for (int shift=-1;shift<=1;++shift) cone[c]+=2.*gain[c]*lobe(center[c]+shift,width[c]);
        const double indigo=.5*(lobe(-1.,.2)+lobe(0.,.2)+lobe(1.,.2)+lobe(2.,.2));
        cone[0]+=indigo; cone[2]+=indigo;
        return cone;
    }
    // Solve a three-channel positive definite system (lower triangle).
    static Triple solvePositive(Matrix h,Triple v){
        for(int i=0;i<3;++i){
            for(int j=0;j<=i;++j){
                double s=h[i][j];
                for(int k=0;k<j;++k)s-=h[i][k]*h[j][k];
                h[i][j]=i==j?std::sqrt(std::max(s,1.e-18)):s/h[j][j];
            }
            for(int k=0;k<i;++k)v[i]-=h[i][k]*v[k];
            v[i]/=h[i][i];
        }
        for(int i=2;i>=0;--i){
            for(int k=i+1;k<3;++k)v[i]-=h[k][i]*v[k];
            v[i]/=h[i][i];
        }
        return v;
    }
    static Triple coneToRGB(const Triple& target) {
        static constexpr Matrix A{{{1.,.35,.01},{.35,1.,.03},{.01,.05,1.}}};
        // Three primaries have only seven nonempty active sets. Solve each
        // feasible face and keep the least residual, including the black vertex.
        Triple best{};
        double least=std::inner_product(target.begin(),target.end(),target.begin(),0.);
        for (int mask=7;mask>0;--mask) {
            Matrix gram{}; Triple rhs{};
            for (int c=0;c<3;++c) {
                if (!(mask&(1<<c))) { gram[c][c]=1.; continue; }
                for (int k=0;k<3;++k) {
                    rhs[c]+=A[k][c]*target[k];
                    for (int j=0;j<=c;++j) if (mask&(1<<j)) gram[c][j]+=A[k][c]*A[k][j];
                }
            }
            const auto x=solvePositive(gram,rhs);
            if (*std::min_element(x.begin(),x.end())<0.) continue;
            if (mask==7) return x;
            double error=0.;
            for (int k=0;k<3;++k)
                error+=sq(std::inner_product(A[k].begin(),A[k].end(),x.begin(),0.)-target[k]);
            if (error<least) {least=error;best=x;}
        }
        return best;
    }
public:
    explicit PitchColors(int rate):octavesShown(std::log2(std::min(20000.,.49*rate)/10.)) {
        for (int i=0;i<octave;++i) {
            const double phase=double(i)/octave;
            auto cone=cones(phase);
            // The supplied sum has finite tails. Blend their two evaluations
            // over the last quarter-semitone so a glide crosses C continuously.
            constexpr double seam=1./48.;
            if (phase>1.-seam) {
                const double u=(phase-(1.-seam))/seam,w=u*u*(3.-2.*u);
                const auto wrapped=cones(phase-1.);
                for (int c=0;c<3;++c) cone[c]+=w*(wrapped[c]-cone[c]);
            }
            const auto rgb=coneToRGB(cone);
            for (int level=0;level<256;++level) {
                const double z=level/255.;
                Uint32 pixel=0;
                for (double channel:rgb)
                    pixel=(pixel<<8)|Uint32(std::lround(255.*(2./pi)*std::atan(6.*z*channel)));
                wheel[i][level]=pixel;
            }
        }
    }
    int index(double row) const {
        return int(std::lround((bottom+(1.-row)*octavesShown)*octave));
    }
    Uint32 color(int index,Uint8 level) const {
        const int i=index%octave;
        return wheel[i<0 ? i+octave : i][level];
    }
};
struct Appearance {
    // Spectrum brightness (dB), contrast (six steps per doubling), then the same pair for tracks.
    std::array<int,4> values{};
    void change(int index,int direction){
        const bool contrast=(index&1)!=0;
        const int bound=contrast?12:48;
        values[index]=std::clamp(values[index]+(contrast?1:3)*direction,-bound,bound);
    }
    double db(int layer,double input)const{
        return -36.+(input+values[layer*2]+36.)*std::exp2(values[layer*2+1]/6.);
    }
};
struct PartialPoint {std::uint32_t id;float row;Uint8 level;};
struct PartialFrame {I64 sample;std::vector<PartialPoint> points;HarmonicAnchor harmony{};};
struct SpectrumColumn {I64 begin,end;Column levels;};
struct LoopRegion {
    I64 a=-1,b=-1;
    bool enabled=true;
    bool marked()const{return a>=0 || b>=0;}
    bool paired()const{return a>=0 && b>a;}
    void clear(){a=b=-1;}
    void mark(bool start,I64 sample){
        if(start){a=sample;if(b<=a)b=-1;}
        else{b=sample;if(a>=b)a=-1;}
    }
};
struct DisplayState {
    std::mutex mutex;
    std::deque<SpectrumColumn> pending;
    std::deque<PartialFrame> partials;
    std::string error, requestedInput, inputStatus;
    bool selectInput=false;
    I64 generation=0,position=0,first=0,last=0,ready=0;
    LoopRegion loop;
    std::uint64_t loopRevision=0;
    I64 seek=-1;
    bool scrubHeld=false; // part of the same transport request as seek
    std::uint64_t request=0,applied=0; // guarded with the reported audible position
    bool done = false,analysisComplete = false;
};
// Signed octaves from a small, finite zero detent. Keep the drag coordinate
// across events so single-pixel movements can traverse the whole detent.
constexpr double holdWidth=1./12.,speedTravel=10.+holdWidth;
inline double speedCoordinate(double speed){
    return speed==0.?0.:std::copysign(holdWidth+std::log2(std::abs(speed)/minSpeed),speed);
}
inline double coordinateSpeed(double coordinate){
    const double x=std::abs(coordinate);
    if(x<holdWidth-1e-12)return 0.;
    double s=minSpeed*std::exp2(std::clamp(x-holdWidth,0.,10.));
    if(std::abs(s-1.)<1.e-12)s=1.;
    return std::copysign(s,coordinate);
}
// Uniform half-dB steps. The detent immediately below -60 dB is silence.
constexpr double volumeOffDb=-60.5,volumeMaxDb=12.;
inline double volumeFraction(double db){return (db-volumeOffDb)/(volumeMaxDb-volumeOffDb);}
inline double volumeFromSlider(double u){return .5*std::lround(2.*(volumeOffDb+u*(volumeMaxDb-volumeOffDb)));}
constexpr double fbMinScale=.5,fbMaxScale=2.;
inline double durationScale(double speed){return speed==0.?1.:1./std::abs(speed);}
inline double speedAtScale(double scale,double direction){
    return std::copysign(1./std::clamp(scale,fbMinScale,fbMaxScale),direction);
}
inline double gainFromDb(double db){return db==volumeOffDb?0.:std::pow(10.,db/20.);}
struct PitchControl {
    static constexpr int octaveLimit=maxPitchOctaves-1, semitoneRange=12*maxPitchOctaves;
    int octave;
    double semitones;
    std::atomic<double> ratio; // The UI owns both offsets. Playback reads only their combined ratio.

    explicit PitchControl(double initial):ratio(initial){
        const double octaves=std::log2(initial);
        octave=std::clamp(int(octaves),-octaveLimit,octaveLimit);
        semitones=12.*(octaves-octave);
    }
    double total()const{return 12.*octave+semitones;}
    void set(int coarse,double fine){
        octave=coarse;
        semitones=fine==0.?0.:fine;
        ratio=std::exp2(total()/12.);
    }
    void setTotal(double value){
        const double st=std::clamp(value,-double(semitoneRange),double(semitoneRange));
        int coarse=octave;
        while(st-12*coarse>12.)++coarse;
        while(st-12*coarse< -12.)--coarse;
        set(coarse,st-12*coarse);
    }
};
struct Controls {
    const bool feedback;
    std::atomic<double> outputGain;
    std::atomic<bool> stop{false},paused{false},muted{false};
    std::atomic<double> formants,speed;
    PitchControl pitch;
    explicit Controls(const Options& o):feedback(o.outputLoopback),outputGain(feedback?o.returnLevel:1.),formants(o.config.formants),speed(o.speed),pitch(o.warp.pitch){}
    double audibleGain()const{return muted?0.:outputGain.load();}
    Warp warp(double s)const{return {s==0.?1.:1./std::abs(s),pitch.ratio.load()};}
};
// All dimensions here are renderer pixels. Monitor density sets a legibility
// floor for a small window; drawable size also scales up a large plot.
struct PlotStyle {
    double scale;
    int px(double units) const { return std::max(1,int(std::lround(units*scale))); }
    int glyph() const { return px(3); }
    int track() const { return px(1.5); }
};
class DisplayScale {
    int display=-2;
    double density=1.;
    Uint32 checked=0;
public:
    PlotStyle measure(SDL_Window* window,int w,int h) {
        const int index=SDL_GetWindowDisplayIndex(window);
        const Uint32 now=SDL_GetTicks();
        if (display!=index || now-checked>=1000) {
            checked=now; display=index; density=1.;
            float dpi=0;
            if (index>=0 && SDL_GetDisplayDPI(index,&dpi,nullptr,nullptr)==0 &&
                std::isfinite(dpi) && dpi>=48 && dpi<=768) density=dpi/96.;
        }
        int logicalW=0,logicalH=0;
        SDL_GetWindowSize(window,&logicalW,&logicalH);
        const double backing=std::min(double(w)/std::max(1,logicalW),double(h)/std::max(1,logicalH));
        const double fit=std::min(w/1050.,h/570.);
        return {std::max({fit,.75*density,.75*backing})};
    }
};

// A sample-indexed history owns the measurements. The two circular image layers
// only cache the current viewport. Zooming rebuilds them from the original data.
class HistoryView {
    using Texture=std::unique_ptr<SDL_Texture,decltype(&SDL_DestroyTexture)>;
    struct Layer {
        Texture texture{nullptr,SDL_DestroyTexture};
        std::vector<Uint32> pixels;
        int rows=0;
        Uint32 background=0;
        void create(SDL_Renderer* r,int w,int h,Uint32 color) {
            rows=h; background=color; pixels.assign(std::size_t(w)*h,color);
            texture.reset(SDL_CreateTexture(r,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_STREAMING,w,h));
            checkSDL(bool(texture));
            checkSDL(SDL_SetTextureBlendMode(texture.get(),color?SDL_BLENDMODE_NONE:SDL_BLENDMODE_BLEND)==0);
        }
        void clear(int width,int first,int count) {
            if (!count) return;
            for (int y=0;y<rows;++y) {
                auto* row=pixels.data()+std::size_t(y)*width;
                const int tail=std::min(count,width-first);
                std::fill_n(row+first,tail,background);
                std::fill_n(row,count-tail,background);
            }
        }
        void upload(int width,int first,int count){
            auto part=[&](int x,int n){
                if(n){SDL_Rect rect{x,0,n,rows};checkSDL(SDL_UpdateTexture(texture.get(),&rect,pixels.data()+x,width*sizeof(Uint32))==0);}
            };
            const int tail=std::min(count,width-first);
            part(first,tail);part(0,count-tail);
        }
        void draw(SDL_Renderer* r,const SDL_Rect& plot,int first) {
            const int w=plot.w;
            auto copy=[&](int source,int dest,int count) {
                if (!count) return;
                SDL_Rect src{source,0,count,rows}, dst{plot.x+dest,plot.y,count,plot.h};
                checkSDL(SDL_RenderCopy(r,texture.get(),&src,&dst)==0);
            };
            copy(first,0,w-first); copy(0,w-first,first);
        }
    };
    int rate,width=0,height=0,stroke=1,radius=0;
    double span=0;
    I64 origin=0,clipLo=0,clipHi=0,firstSample=0;
    bool valid=false;
    std::deque<SpectrumColumn> spectra;
    std::deque<PartialFrame> frames;
    Layer spectrum,partials;
    PitchColors wheel;
    Appearance appearance;
    std::vector<std::array<Uint32,256>> palette{bins};
    std::array<Uint8,256> alpha{},weight{};
    void colorTables(){
        std::array<Uint8,256> background{};
        for(int i=1;i<256;++i){
            const double db=(i-1)*.5-120.;
            background[i]=Uint8(std::lround(255.*displayLevel(appearance.db(0,db))));
            const double u=std::clamp((appearance.db(1,db)+60.)/54.,0.,1.);
            alpha[i]=Uint8(std::lround(255.*u*u*(3.-2.*u)));
            weight[i]=Uint8(std::lround(255.*std::pow(std::clamp((db+54.)/48.,0.,1.),1.6)));
        }
        for(int y=0;y<bins;++y){
            const int pitch=wheel.index(double(y)/(bins-1));
            for(int i=0;i<256;++i){
                const auto rgb=wheel.color(pitch,background[i]);
                const double v=.40*background[i]/255.;
                auto channel=[&](int shift){return Uint32(std::lround(v*((rgb>>shift)&255)))<<shift;};
                palette[y][i]=spectrumBlack+channel(16)+channel(8)+channel(0);
            }
        }
    }
    I64 xAt(I64 t)const{return I64(std::floor(double(t)*std::max(1,width-1)/(span*rate)));}
    int slot(I64 x)const{return int((x%width+width)%width);}
    void column(const SpectrumColumn& c){
        const I64 a=std::max(xAt(c.begin),clipLo),b=std::min(std::max(xAt(c.begin),xAt(c.end)-1),clipHi);
        if(a>b)return;
        const int start=slot(a),count=int(b-a+1),tail=std::min(count,width-start);
        for(int y=0;y<bins;++y){
            const auto ink=palette[y][c.levels[y]];
            auto* row=spectrum.pixels.data()+std::size_t(y)*width;
            for(int i=0;i<tail;++i)row[start+i]=std::max(row[start+i],ink);
            for(int i=0;i<count-tail;++i)row[i]=std::max(row[i],ink);
        }
    }
    void mark(I64 x,int y,Uint32 color){
        if(x<clipLo || x>clipHi || y<0 || y>=height)return;
        auto& dest=partials.pixels[std::size_t(y)*width+slot(x)];
        if((color>>24)>=(dest>>24))dest=color;
    }
    void line(I64 x0,const PartialPoint& a,I64 x1,const PartialPoint& b){
        int y0=int(std::lround(a.row*(height-1))),y1=int(std::lround(b.row*(height-1)));
        const int dx=int(x1-x0),dy=std::abs(y1-y0),sgn=y0<y1?1:-1,steps=std::max(dx,dy);
        const int al=alpha[a.level],bl=alpha[b.level],pa=wheel.index(a.row),pb=wheel.index(b.row);
        if(!al && !bl)return;
        int error=dx-dy;
        for(int i=0;;++i){
            const double u=steps?double(i)/steps:1.;
            const auto op=Uint32(std::lround(al+u*(bl-al)));
            const auto rgb=wheel.color(pa+int(std::lround(u*(pb-pa))),Uint8(op));
            const int thick=stroke+(weight[a.level]+(weight[b.level]-weight[a.level])*u>=160.);
            for(int k=-thick/2;k< -thick/2+thick;++k)
                mark(x0+(dx<dy?k:0),y0+(dx>=dy?k:0),(op<<24)|rgb);
            if(x0==x1 && y0==y1)break;
            const int twice=2*error;
            if(twice>-dy){error-=dy;++x0;}
            if(twice< dx){error+=dx;y0+=sgn;}
        }
    }
    void frame(const PartialFrame& f,const PartialFrame* prior){
        const I64 x=xAt(f.sample),from=prior?xAt(prior->sample):x;
        std::size_t j=0;
        for(const auto& p:f.points){
            bool linked=false;
            if(prior){
                const auto& old=prior->points;
                while(j<old.size() && old[j].id<p.id)++j;
                linked=j<old.size() && old[j].id==p.id;
                if(linked)line(from,old[j],x,p);
            }
            const auto op=alpha[p.level];
            if(!op || (linked && radius==0) || x+radius<clipLo || x-radius>clipHi)continue;
            const int y=int(std::lround(p.row*(height-1)));
            const auto ink=(Uint32(op)<<24)|wheel.color(wheel.index(p.row),Uint8(std::min(255,op+op/8)));
            for(int dy=-radius;dy<=radius;++dy)for(int dx=-radius;dx<=radius;++dx)
                if(dx*dx+dy*dy<=radius*radius)mark(x+dx,y+dy,ink);
        }
    }
    void repaint(I64 a,I64 b){
        const int start=slot(a),count=int(b-a+1),margin=std::max(radius,stroke+1);
        spectrum.clear(width,start,count);partials.clear(width,start,count);
        clipLo=std::max(a,xAt(firstSample));clipHi=b;
        if(clipLo<=clipHi){
            auto c=std::lower_bound(spectra.begin(),spectra.end(),clipLo,
                [&](const SpectrumColumn& v,I64 x){return xAt(v.end)<x;});
            for(;c!=spectra.end() && xAt(c->begin)<=b;++c)column(*c);
            auto f=std::lower_bound(frames.begin(),frames.end(),clipLo-margin,
                [&](const PartialFrame& v,I64 x){return xAt(v.sample)<x;});
            for(;f!=frames.end();++f){
                const auto* prev=f==frames.begin()?nullptr:&*(f-1);
                if(xAt(prev?prev->sample:f->sample)>b+margin)break;
                frame(*f,prev);
            }
        }
        spectrum.upload(width,start,count);partials.upload(width,start,count);
    }
public:
    explicit HistoryView(int fs):rate(fs),wheel(fs){colorTables();}
    const PartialFrame* frameAt(I64 sample)const {
        auto it=std::upper_bound(frames.begin(),frames.end(),sample,
            [](I64 t,const PartialFrame& f){return t<f.sample;});
        return it!=frames.begin() && sample>=firstSample?&*std::prev(it):nullptr;
    }
    HarmonicAnchor harmonyAt(I64 sample)const {
        const auto* frame=frameAt(sample);
        return frame?frame->harmony:HarmonicAnchor{};
    }
    void reset(){spectra.clear();frames.clear();valid=false;firstSample=0;}
    void draw(SDL_Renderer* r,const SDL_Rect& plot,PlotStyle style,double seconds,I64 left,I64 oldest,
              const Appearance& look,std::deque<SpectrumColumn>& cols,std::deque<PartialFrame>& points){
        if(plot.w<=0 || plot.h<=0)return;
        const int pen=style.track(),dot=plot.w>=seconds*60.*style.px(3)?style.px(1.5):0;
        const bool size=plot.w!=width || plot.h!=height;
        const bool recolor=look.values!=appearance.values;
        const bool full=!valid || size || recolor || span!=seconds || pen!=stroke || dot!=radius;
        if(recolor){appearance=look;colorTables();}
        width=plot.w;height=plot.h;span=seconds;stroke=pen;radius=dot;
        if(size){spectrum.create(r,width,bins,spectrumBlack);partials.create(r,width,height,0);}
        const I64 old=origin,prevFirst=firstSample;
        origin=xAt(left);firstSample=oldest;
        const I64 right=origin+width-1;
        // A seek in the displayed range never invalidates any pixels. Scroll or
        // repaint only newly exposed columns, arrivals, or expired live samples.
        std::array<std::pair<I64,I64>,4> dirty{};
        int n=0;
        auto add=[&](I64 a,I64 b){
            a=std::max(a,origin);b=std::min(b,right);
            if(a<=b)dirty[n++]={a,b};
        };
        if(full)add(origin,right);
        else{
            if(origin>old)add(old+width,right);
            if(origin<old)add(origin,old-1);
            if(oldest>prevFirst)add(xAt(prevFirst),xAt(oldest));
            if(!cols.empty())add(xAt(cols.front().begin),xAt(cols.back().end));
            if(!points.empty()){
                const int m=std::max(radius,stroke+1);
                add(xAt(frames.empty()?points.front().sample:frames.back().sample)-m,xAt(points.back().sample)+m);
            }
        }
        for(auto& c:cols)spectra.push_back(std::move(c));
        for(auto& f:points)frames.push_back(std::move(f));
        while(!spectra.empty() && spectra.front().end<=oldest)spectra.pop_front();
        while(frames.size()>1 && frames[1].sample<=oldest)frames.pop_front();
        // At most four small intervals. Merge overlaps before touching pixels.
        for(int i=1;i<n;++i)for(int j=i;j>0 && dirty[j]<dirty[j-1];--j)std::swap(dirty[j],dirty[j-1]);
        for(int i=0;i<n;++i){
            auto range=dirty[i];
            while(i+1<n && dirty[i+1].first<=range.second+1)range.second=std::max(range.second,dirty[++i].second);
            repaint(range.first,range.second);
        }
        valid=true;spectrum.draw(r,plot,slot(origin));partials.draw(r,plot,slot(origin));
    }
};

// All viewport and gesture anchors are in source samples, independent of the transport.
struct TimeView {
    int rate;
    double maxSpan,span,left=0;
    bool follow=true,liveEdge=false;
    double length()const{return span*rate;}
    double sample(double fraction)const{return left+fraction*length();}
    void constrain(I64 first,I64 last){left=std::clamp(left,double(first),std::max(double(first),last-length()));}
    // Toggling the view does not change the transport or leave LIVE mode.
    void toggleFollow(){follow=!follow;}
    // Always run on a display tick, including ticks with no mouse motion.
    void update(I64 cursor,I64 first,I64 last,bool held){
        if(!follow){left=std::max(left,double(first));return;}
        const double margin=std::min(double(rate)/displayHz,.1*length());
        if(liveEdge){
            // Keep receiving new columns while a held oscillator stays at its
            // source time. At other speeds the audible playhead drives scrolling.
            left=std::max(double(first),double(held?last:cursor)-length()+margin);
            return;
        }
        // Follow smoothly in either direction instead of waiting for the
        // cursor to leave the plot and re-centering half a screen at a time.
        left=std::clamp(left,cursor-length()+margin,cursor-margin);
        constrain(first,last);
    }
    void zoom(double seconds,double anchor,double fraction,I64 first,I64 last){
        span=std::clamp(seconds,std::min(.125,maxSpan),maxSpan);
        left=anchor-fraction*length();constrain(first,last);
    }
    void reveal(I64 t,I64 first,I64 last){
        if(t<left || t>sample(1.))left=t-.5*length();
        constrain(first,last);
    }
};


// Small transport strip in renderer pixels. No font or SDL_ttf dependency.
struct TransportBar {
    SDL_Renderer* r;
    int width,height,cell;
    bool feedback;
    int top()const{return height-47*cell;}
    int split()const{return top()+9*cell;}
    int x(int unit)const{return width*unit/100;}
    void box(int left,int y,int w,int h,Uint32 rgb)const{
        SDL_SetRenderDrawColor(r,Uint8(rgb>>16),Uint8(rgb>>8),Uint8(rgb),255);
        SDL_Rect rect{left,y,w,h};SDL_RenderFillRect(r,&rect);
    }
    void text(int a,int b,int size,const std::string& s,Uint32 rgb)const{
        constexpr char alphabet[]="0123456789+-.:/ADEILMPSTUVXYCHROFWBGKNZ%JQ[]";
        constexpr Uint8 letters[][5]={
            {62,81,73,69,62},{0,66,127,64,0},{98,81,73,73,70},{34,65,73,73,54},{24,20,18,127,16},
            {39,69,69,69,57},{60,74,73,73,48},{1,113,9,5,3},{54,73,73,73,54},{6,73,73,41,30},
            {8,8,62,8,8},{8,8,8,8,8},{0,96,96,0,0},{0,54,54,0,0},{32,16,8,4,2},
            {126,9,9,9,126},{127,65,65,34,28},{127,73,73,73,65},{0,65,127,65,0},{127,64,64,64,64},
            {127,2,12,2,127},{127,9,9,9,6},{38,73,73,73,50},{1,1,127,1,1},{63,64,64,64,63},
            {31,32,64,32,31},{99,20,8,20,99},{3,4,120,4,3},{62,65,65,65,34},{127,8,8,8,127},{127,9,25,41,70},{62,65,65,65,62},
            {127,9,9,9,1},{63,64,56,64,63},{127,73,73,73,54},{62,65,73,73,122},
            {127,8,20,34,65},{127,2,12,16,127},{97,81,73,69,67},{99,19,8,100,99},
            {32,64,65,63,1},{62,65,81,33,94},{0,127,65,65,0},{0,65,65,127,0}
        };
        static_assert(sizeof(alphabet)-1==std::size(letters));
        for(char ch:s){
            if(auto p=std::strchr(alphabet,ch))
                for(int i=0;i<5;++i)for(int j=0;j<7;++j)
                    if(letters[p-alphabet][i]&(1<<j))box(a+i*size,b+j*size,size,size,rgb);
            a+=6*size;
        }
    }
    void label(int left,int right,const std::string& s,Uint32 rgb)const{
        const int size=std::clamp((x(right)-x(left))/std::max(1,int(s.size())*6),1,cell);
        text((x(left)+x(right)-(6*int(s.size())-1)*size)/2,(sliderTop()+split()-7*size)/2,size,s,rgb);
    }
    enum class Slider {speed,octave,pitch,formants,volume};
    static constexpr int sliderEdges[]={0,20,34,64,82,100};
    int sliderTop()const{return split()+14*cell;}
    Slider sliderAt(int px)const{
        for(int i=0;i<int(Slider::volume);++i)
            if(px<x(sliderEdges[i+1]))return Slider(i);
        return Slider::volume;
    }
    std::pair<int,int> rail(Slider s)const{
        return {x(sliderEdges[int(s)])+8*cell,x(sliderEdges[int(s)+1])-8*cell};
    }
    double fraction(Slider s,int px)const{
        const auto [lo,hi]=rail(s);
        return std::clamp(double(px-lo)/std::max(1,hi-lo),0.,1.);
    }
    // A visible zero detent works at all window and monitor sizes.
    double speedFromSlider(double u)const{
        const auto [lo,hi]=rail(Slider::speed);
        const double half=std::min(.1,3.*cell/std::max(1,hi-lo)),d=u-.5;
        if(std::abs(d)<=half)return 0.;
        const double octaves=10.*(std::abs(d)-half)/(.5-half);
        return std::copysign(minSpeed*std::exp2(std::clamp(octaves,0.,10.)),d);
    }
    double speedFraction(double speed)const{
        if(speed==0.)return .5;
        const auto [lo,hi]=rail(Slider::speed);
        const double half=std::min(.1,3.*cell/std::max(1,hi-lo));
        return .5+std::copysign(half+(.5-half)*std::log2(std::abs(speed)/minSpeed)/10.,speed);
    }
    void slider(Slider s,const std::string& name,const std::string& value,double u,double neutral,Uint32 accent)const{
        const auto [lo,hi]=rail(s);
        const int y=sliderTop()+17*cell;
        const int size=std::clamp((hi-lo)/(6*int(name.size()+value.size()+1)),1,cell);
        const int labelY=sliderTop()+3*cell+(7*(cell-size))/2;
        text(lo,labelY,size,name,0xdbe8f4);
        text(hi-(6*int(value.size())-1)*size,labelY,size,value,accent);
        const auto point=[&](double f){return lo+int(std::lround(std::clamp(f,0.,1.)*(hi-lo)));};
        const int knob=point(u),origin=point(neutral);
        box(lo,y-cell,hi-lo+1,2*cell,0x344759);
        box(std::min(knob,origin),y-cell,std::abs(knob-origin)+1,2*cell,accent);
        box(origin,y-3*cell,cell,6*cell,0x96a9b4);
        if(s==Slider::speed && !feedback)for(double v:{-1.,1.})box(point(speedFraction(v)),y+2*cell,cell,2*cell,0x96a9b4);
        if(s==Slider::octave)for(int i=0;i<=2*PitchControl::octaveLimit;++i)
            box(point(double(i)/(2*PitchControl::octaveLimit)),y+2*cell,cell,2*cell,0x96a9b4);
        box(knob-2*cell,y-4*cell,4*cell,8*cell,0xf2f6f8);
    }
    int menuX()const{return width-177*cell;}
    int rowHeight()const{return 13*cell;}
    // -1 outside, 0 toggle, 1..8 adjustments, 9 reset, 10 panel background.
    int displayHit(int mx,int my,bool open)const{
        if(my<3*cell || mx<menuX() || my>=3*cell+(open?9:1)*rowHeight())return -1;
        const int row=(my-3*cell)/rowHeight();
        if(row==0)return mx>=width-40*cell?0:(open?10:-1);
        if(!open)return -1;
        if(row<=4 && mx>=width-50*cell)return 1+(row-1)*2+(mx>=width-26*cell);
        return row==5?9:10;
    }
    void displayPanel(bool open,const Appearance& look)const{
        const int x0=menuX(),topY=3*cell,row=rowHeight(),w=width-x0;
        const Uint32 ink=0xe3edf5,accent=0x72ead6;
        if(open){
            box(x0,topY,w-2*cell,9*row,0x122232);
            text(x0+4*cell,topY+3*cell,cell,"DISPLAY",ink);
        }
        box(width-40*cell,topY,38*cell,row,0x2b4859);
        text(width-37*cell,topY+3*cell,cell,open?"CLOSE":"VIEW",accent);
        if(!open)return;
        const char* names[]={"SPEC BRIGHT","SPEC CONTRAST","TRACK BRIGHT","TRACK CONTRAST"};
        for(int i=0;i<4;++i){
            const int y=topY+(i+1)*row;
            text(x0+4*cell,y+3*cell,cell,names[i],ink);
            box(width-50*cell,y+cell,18*cell,row-2*cell,0x263c4b);
            box(width-26*cell,y+cell,20*cell,row-2*cell,0x263c4b);
            text(width-44*cell,y+3*cell,cell,"-",accent);text(width-19*cell,y+3*cell,cell,"+",accent);
            const std::string val=(i&1)?std::to_string(int(std::lround(100.*std::exp2(look.values[i]/6.))))+"%"
                                        :std::to_string(look.values[i])+"DB";
            text(width-54*cell-int(val.size())*6*cell,y+3*cell,cell,val,ink);
        }
        text(x0+4*cell,topY+5*row+3*cell,cell,"RESET DISPLAY",accent);
        text(x0+4*cell,topY+6*row+3*cell,cell,"RIGHT DRAG  PAN / ZOOM",ink);
        text(x0+4*cell,topY+7*row+3*cell,cell,"MID DRAG  SPEED",ink);
        text(x0+4*cell,topY+8*row+3*cell,cell,"CTRL+MID DRAG  PITCH",ink);
    }
    static std::string number(double v,int precision,bool sign=false){
        std::ostringstream s;
        if(sign)s<<std::showpos;
        s<<std::fixed<<std::setprecision(precision)<<v;return s.str();
    }
    static std::string stamp(I64 pos,int rate){
        const I64 ds=pos*10/rate;
        std::ostringstream s;
        s<<ds/600<<":"<<std::setfill('0')<<std::setw(2)<<ds/10%60<<"."<<ds%10;
        return s.str();
    }
    void draw(const Controls& c,I64 pos,I64 first,I64 last,int rate,bool live,bool done,I64 ready,const LoopRegion& loop)const{
        const Uint32 accent=0x61e3cb,ink=0xdbe8f4,warm=0xffbe89;
        box(0,top(),width,height-top(),0x101924);
        const int progress=int(std::clamp(double(pos-first)/std::max<I64>(1,last-first),0.,1.)*width);
        box(0,top()+3*cell,width,2*cell,0x202938);
        const int available=int(std::clamp(double(ready-first)/std::max<I64>(1,last-first),0.,1.)*width);
        box(0,top()+3*cell,available,2*cell,0x536779);
        box(0,top()+3*cell,std::min(progress,available),2*cell,accent);
        if(loop.marked()){
            auto markerX=[&](I64 t){
                return int(std::lround(std::clamp(double(t-first)/std::max<I64>(1,last-first),0.,1.)*(width-1)));
            };
            const Uint32 marker=loop.enabled?warm:0x89929b;
            if(loop.paired())box(markerX(loop.a),top()+6*cell,markerX(loop.b)-markerX(loop.a)+1,cell,marker);
            for(I64 mark:{loop.a,loop.b})if(mark>=0)
                box(std::clamp(markerX(mark)-cell,0,width-2*cell),top(),2*cell,7*cell,marker);
        }
        box(std::clamp(progress-cell,0,std::max(0,width-2*cell)),top()+cell,2*cell,6*cell,ink);
        for(int i:{16,31,46})box(x(i),split()+cell,1,11*cell,0x344759);
        label(0,16,done?"REPLAY":c.paused?"PLAY":"PAUSE",accent);
        const bool zeroReturn=c.feedback && c.outputGain==0.;
        label(16,31,c.muted?"MUTED":zeroReturn?"RETURN OFF":"AUDIO",c.muted || zeroReturn?warm:ink);
        const double speed=c.speed,amount=c.formants;
        label(31,46,speed==0.?"HOLD":speed<0.?"REV":"FWD",speed<=0.?warm:accent);
        if(live)label(46,100,"-"+stamp(std::max<I64>(0,last-pos),rate)+"  LIVE",last-pos<rate/6?accent:warm);
        else{
            label(46,72,loop.enabled?(loop.paired()?"LOOP A-B":"LOOP FULL"):"LOOP OFF",loop.enabled?accent:ink);
            label(72,100,stamp(pos,rate)+" / "+stamp(last,rate),ink);
        }
        box(0,sliderTop(),width,cell,0x344759);
        if(c.feedback){
            const double scale=durationScale(speed);
            slider(Slider::speed,"SCALE",speed==0.?"HOLD":number(scale,2)+"X",
                   (scale-fbMinScale)/(fbMaxScale-fbMinScale),(1.-fbMinScale)/(fbMaxScale-fbMinScale),accent);
        }else slider(Slider::speed,"SPEED",number(speed,speed!=0. && std::abs(speed)<.1?4:2)+"X",speedFraction(speed),.5,accent);
        slider(Slider::octave,"OCTAVE",number(c.pitch.octave,0,true),.5+.5*c.pitch.octave/PitchControl::octaveLimit,.5,0xadd1ff);
        slider(Slider::pitch,"PITCH",number(c.pitch.semitones,2,true)+" ST",.5+c.pitch.semitones/24.,.5,0xadd1ff);
        slider(Slider::formants,"FORMANTS",std::to_string(int(std::lround(amount*100)))+"%",amount,0.,warm);
        const double gain=c.outputGain;
        if(c.feedback){
            slider(Slider::volume,"RETURN",number(100.*gain,0)+"%",gain,0.,0xcbb6ff);
        }else{
            const double db=gain>0.?.5*std::round(40.*std::log10(gain)):volumeOffDb;
            const std::string level=db==volumeOffDb?"MUTE":(db>0.?"+":"")+number(db,db==std::round(db)?0:1)+" DB";
            slider(Slider::volume,"VOLUME",level,volumeFraction(db),volumeFraction(0.),0xcbb6ff);
        }
    }
};

inline void drawGrid(const TransportBar& bar,const SDL_Rect& plot,const PlotStyle& style,
                     const TimeView& view,double ceiling){
    const int gridWidth=style.px(1);
    SDL_SetRenderDrawBlendMode(bar.r,SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(bar.r,230,240,255,55);
    const int cell=style.glyph(),labelHeight=9*cell;
    int previousLabelTop=plot.h;
    for (double hz:{20.,50.,100.,200.,500.,1000.,2000.,5000.,10000.}) if (hz<ceiling) {
        const int y=int(plot.h*(1.-std::log(hz/10.)/std::log(ceiling/10.)));
        SDL_SetRenderDrawColor(bar.r,230,240,255,55);
        SDL_Rect line{0,y-gridWidth/2,bar.width,gridWidth};
        SDL_RenderFillRect(bar.r,&line);
        if (plot.h>=labelHeight && bar.width>=16*cell) {
            const int top=std::clamp(y-labelHeight/2,0,plot.h-labelHeight);
            if (top+labelHeight<=previousLabelTop) {
                const bool khz=hz>=1000.;
                const auto label=std::to_string(int(khz?hz/1000:hz))+(khz?"K":"");
                bar.box(style.px(8)-cell,top,int(label.size())*6*cell+cell,9*cell,0x101923);
                bar.text(style.px(8),top+cell,cell,label,0xe6f0ff);
                previousLabelTop=top;
            }
        }
    }
    SDL_SetRenderDrawColor(bar.r,230,240,255,55);
    // Grid labels are absolute source times and stay attached to their audio.
    const double minStep=view.span/std::max(1,bar.width/std::max(1,style.px(115)));
    const double base=std::pow(10.,std::floor(std::log10(minStep))),m=minStep/base;
    const double step=(m<=1.?1.:m<=2.?2.:m<=5.?5.:10.)*base;
    for(I64 i=I64(std::ceil(view.left/(view.rate*step)));i*step*view.rate<=view.sample(1.);++i){
        const int x=int(std::lround((i*step*view.rate-view.left)*(bar.width-1)/view.length()));
        SDL_SetRenderDrawColor(bar.r,230,240,255,55);
        SDL_Rect line{x-gridWidth/2,0,gridWidth,plot.h};SDL_RenderFillRect(bar.r,&line);
        const auto label=TransportBar::number(i*step,step>=1.?0:step>=.1?1:step>=.01?2:3)+"S";
        const int cell=bar.cell,w=int(label.size())*6*cell,yy=plot.h-10*cell;
        if(x+4*cell+w<bar.width){
            bar.box(x+cell,yy-cell,w+2*cell,9*cell,0x101923);
            bar.text(x+2*cell,yy,cell,label,0xb4c6d7);
        }
    }
}

inline void drawCursor(const TransportBar& bar,const SDL_Rect& plot,const TimeView& view,I64 cursor,int stroke){
    const double cursorFraction=(cursor-view.left)/view.length();
    if(cursorFraction>=0. && cursorFraction<=1.){
        const int x=int(std::lround(cursorFraction*(bar.width-1))),p=stroke;
        bar.box(x-p,0,3*p,plot.h,0x24202b);
        bar.box(x,0,p,plot.h,0xffdfa0);
        for(int i=0;i<5*p;++i)bar.box(x-5*p+i,i,2*(5*p-i)+p,1,0xffdfa0);
    }
}

} // namespace sbsms_live::player
