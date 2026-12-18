#pragma once

#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#define SBSMS_SIMD4 1
#endif
#include "dsp.h"
#include "pair_fit.h"
#include <complex>
#include <memory>
#include <numeric>

namespace sbsms_live {

using C = Pair<float>;
static_assert(sizeof(C)==2*sizeof(float)); // SIMD loads adjacent real and imaginary values.
constexpr int melSize=8192, fftN=512, viewCount=10, shortRows=3;
constexpr int maxLongN=4*fftN;
constexpr int bassViews=4, firstTrebleView=7; // Midrange views cover 250 Hz through 2 kHz.
struct MelTap {int base,bin;float u,w;int band,complexSize;};
struct MelCell {MelTap tap[2];};
using MelTable=std::array<MelCell,melSize>;
constexpr int mappingTaps=6;
struct CellFilter {C tap[2][mappingTaps];};
using ProjectionTable=std::array<CellFilter,melSize>;
using MelSpectrum=std::array<float,melSize>;

inline const std::array<C,fftN/2>& roots() {
    static const auto table=[] {
        std::array<C,fftN/2> values;
        for(int i=0;i<fftN/2;++i)
            values[i]={float(std::cos(-tau*i/fftN)),float(std::sin(-tau*i/fftN))};
        return values;
    }();
    return table;
}

#ifndef SBSMS_SIMD4
inline void fft512(C* data) {
    const auto& twiddles=roots();
    for(int half=1;half<fftN;half*=2) {
        const int step=fftN/(2*half);
        for(int j=0;j<fftN;j+=2*half) for(int k=0;k<half;++k) {
            const C a=data[j+k], b=multiply(data[j+k+half],twiddles[k*step]);
            data[j+k]={a.x+b.x,a.y+b.y};
            data[j+k+half]={a.x-b.x,a.y-b.y};
        }
    }
}
#endif

inline int packedIndex(int t,int size=fftN) {
    int r=0;
    for(int n=1;n<size;n*=2){r=2*r+(t&1);t>>=1;}
    return r;
}
#ifdef SBSMS_SIMD4
// A four-sample tile from every row stays in those same sixteen complex slots.
// Inside the butterflies each slot group packs the four views of one sample
// as two vectors. No signal-sized temporary is needed.
struct FourComplex {__m128 re,im;};
inline void fftButterfly(FourComplex& a,FourComplex& b,C w) {
    const auto wr=_mm_set1_ps(w.x),wi=_mm_set1_ps(w.y);
    const auto r=_mm_sub_ps(_mm_mul_ps(b.re,wr),_mm_mul_ps(b.im,wi));
    const auto i=_mm_add_ps(_mm_mul_ps(b.re,wi),_mm_mul_ps(b.im,wr));
    b={_mm_sub_ps(a.re,r),_mm_sub_ps(a.im,i)};
    a={_mm_add_ps(a.re,r),_mm_add_ps(a.im,i)};
}
inline FourComplex readFour(const C* x) {return {_mm_loadu_ps(&x[0].x),_mm_loadu_ps(&x[2].x)};}
inline void writeFour(C* x,FourComplex a) {_mm_storeu_ps(&x[0].x,a.re);_mm_storeu_ps(&x[2].x,a.im);}
template<int Half> inline void fftPackedStages(C* x,int sample,const C* w) {
    for(int block=0;block<fftN;block+=2*Half) for(int k=0;k<Half;k+=4) {
        C* pos=x+block+k;
        auto a=readFour(pos),b=readFour(pos+Half);
        fftButterfly(a,b,w[(sample+k)*(fftN/(2*Half))]);
        writeFour(pos,a);writeFour(pos+Half,b);
    }
    if constexpr(2*Half<fftN) fftPackedStages<2*Half>(x,sample,w);
}
inline void fourFFTs(const std::array<C*,4>& row) {
    const C* w=roots().data();
    auto loadPair=[&](int k,FourComplex& a,FourComplex& b) {
        a={_mm_loadu_ps(&row[0][k].x),_mm_loadu_ps(&row[1][k].x)};
        b={_mm_loadu_ps(&row[2][k].x),_mm_loadu_ps(&row[3][k].x)};
        _MM_TRANSPOSE4_PS(a.re,a.im,b.re,b.im);
    };
    auto storePair=[&](int k,FourComplex a,FourComplex b) {
        _MM_TRANSPOSE4_PS(a.re,a.im,b.re,b.im);
        _mm_storeu_ps(&row[0][k].x,a.re);_mm_storeu_ps(&row[1][k].x,a.im);
        _mm_storeu_ps(&row[2][k].x,b.re);_mm_storeu_ps(&row[3][k].x,b.im);
    };
    for(int k=0;k<fftN;k+=4) {
        FourComplex a,b,c,d;loadPair(k,a,b);loadPair(k+2,c,d);
        fftButterfly(a,b,w[0]);fftButterfly(c,d,w[0]);
        fftButterfly(a,c,w[0]);fftButterfly(b,d,w[fftN/4]);
        writeFour(row[0]+k,a);writeFour(row[1]+k,b);
        writeFour(row[2]+k,c);writeFour(row[3]+k,d);
    }
    for(int r=0;r<4;++r) {
        C* x=row[r];fftPackedStages<4>(x,r,w);
    }
    for(int k=0;k<fftN;k+=4) {
        auto a=readFour(row[0]+k),b=readFour(row[1]+k),c=readFour(row[2]+k),d=readFour(row[3]+k);
        storePair(k,a,b);storePair(k+2,c,d);
    }
}
#endif
inline float fftPower(const C* bins,int k,int channels){
    float power=0.f;
    for(int c=0;c<channels;++c){
        const C bin=bins[c*fftN+(k&(fftN-1))];
        power+=bin.x*bin.x+bin.y*bin.y;
    }
    return power;
}
inline float referenceTapPower(const C* z,const MelTap& t,int ch) {
    const C* a=z+t.base;const int k=t.bin;
    const float x=fftPower(a,k-1,ch),y=fftPower(a,k,ch),b=fftPower(a,k+1,ch),c=fftPower(a,k+2,ch);
    const float u=t.u;
    // Interpolate each bass view on a dB scale to avoid extra maxima
    // on steep skirts. Convert back before blending the overlap in power.
    float p;
    if(t.band<bassViews){
        const float a0=logf(x+1e-24f),a1=logf(y+1e-24f),a2=logf(b+1e-24f),a3=logf(c+1e-24f);
        p=expf(a1+.5f*u*(a2-a0+u*(2*a0-5*a1+4*a2-a3+u*(3*(a1-a2)+a3-a0))));
    }else{
        p=y+.5f*u*(b-x+u*(2*x-5*y+4*b-c+u*(3*(y-b)+c-x)));
    }
    return p>0.f?p:0.f;
}
inline float complexTapPower(const C* row,const MelTap& tap,const C* filter,int channels){
    float power=0.f;
    for(int c=0;c<channels;++c){
        float re=0.f,im=0.f;
        for(int j=0;j<mappingTaps;++j){
            const C bin=row[(tap.bin+1-mappingTaps/2+j)&(tap.complexSize-1)],h=filter[j];
            re+=bin.x*h.x-bin.y*h.y;
            im+=bin.x*h.y+bin.y*h.x;
        }
        power+=re*re+im*im;
        row+=tap.complexSize;
    }
    return power;
}

// Overlapping windows contribute independent powers to one global cell.
inline float cellPower(const C* bank,const MelCell& cell,int channels,const CellFilter* filter){
    float power=0.f;
    for(int side=0;side<2;++side){
        const auto& tap=cell.tap[side];
        if(tap.w==0.f)continue;
        const float native=filter && tap.complexSize
            ? complexTapPower(bank+tap.base,tap,filter->tap[side],channels)
            : referenceTapPower(bank,tap,channels);
        power+=tap.w*native;
    }
    return power;
}

inline void transform512(C* data,int rows) {
    TickWorkers::ranges(rows/4,2,[&](int first,int last){
        for(int q=first;q<last;++q){
            C* base=data+4*q*fftN;
#ifdef SBSMS_SIMD4
            fourFFTs({base,base+fftN,base+2*fftN,base+3*fftN});
#else
            for(int i=0;i<4;++i)fft512(base+i*fftN);
#endif
        }
    });
}
// A bit-reversed 1024/2048 row consists of two/four contiguous 512-point
// subtransforms. Run those through the existing SIMD batch, then join them.
inline const std::array<C,maxLongN/2>& longRoots(){
    static const auto table=[]{
        std::array<C,maxLongN/2> values;
        for(int k=0;k<maxLongN/2;++k)
            values[k]={float(std::cos(-tau*k/maxLongN)),float(std::sin(-tau*k/maxLongN))};
        return values;
    }();
    return table;
}
inline void finishLongFFT(C* row,int size){
    const auto& w=longRoots();
    for(int half=fftN;half<size;half*=2){
        const int step=maxLongN/(2*half);
        for(int j=0;j<size;j+=2*half)for(int k=0;k<half;++k){
            const C a=row[j+k],b=multiply(row[j+k+half],w[k*step]);
            row[j+k]={a.x+b.x,a.y+b.y};
            row[j+k+half]={a.x-b.x,a.y-b.y};
        }
    }
}
template<int Ch> class RecentInputRms {
    struct Maximum {I64 at;double power;};
    int rate,hop,untilSnapshot,slot=0;
    I64 seen=0;
    std::array<double,Ch> power{};
    std::vector<std::array<double,Ch>> ring;
    // At most 609 snapshots fit in three seconds plus one processing tick.
    std::array<Maximum,640> maxima{};
    int head=0,size=0;
    Maximum& relative(int i){return maxima[(head+i)%maxima.size()];}
public:
    explicit RecentInputRms(int fs):rate(fs),hop(std::max(1,int(std::lround(.005*fs)))),untilSnapshot(hop),
        ring(std::max(1,int(std::lround(.020*fs)))) {}
    double advance(const AudioRing<Ch>& source,I64 end) {
        for(;seen<end;) {
            const auto& x=source[seen++];
            for(int c=0;c<Ch;++c) {
                const double next=sq(x[c]);
                power[c]+=next-ring[slot][c];ring[slot][c]=next;
            }
            if(++slot==int(ring.size())) slot=0;
            if(--untilSnapshot==0) {
                const double value=std::max(0.,*std::max_element(power.begin(),power.end()))/ring.size();
                while(size && relative(size-1).power<=value)--size;
                relative(size++)={seen,value};untilSnapshot=hop;
            }
        }
        while(size && relative(0).at<=end-I64(3)*rate){head=(head+1)%maxima.size();--size;}
        return !size?std::sqrt(std::max(0.,*std::max_element(power.begin(),power.end()))/ring.size()):
                              std::sqrt(relative(0).power);
    }
};
struct ReassignedBin {
    double timeOffset,frequencyOffset;
    static ReassignedBin fromProducts(double moment,double gradient,double power,double sampleRate) {
        return {moment/power,-sampleRate/tau*gradient/power};
    }
};
struct WindowSupport {
    int past=0,future=0;
    int span() const {return past+future;}
};
// Continuous half-area solve of the source exponential Hann. The original
// occupies [-past,future). Keeping a zero at the right endpoint is equivalent.
inline std::vector<float> sourceHann(WindowSupport s,double balance) {
    const int length=s.span();
    const double split=(s.past+balance)/length;
    const double x=std::max(split,1.-split);
    double tilt=0.;
    if (x>.5) {
        const double c=2.*sq(std::sin(pi*x)),sn=std::sin(tau*x);
        // Sign of twice the integral to x minus the full integral.
        // Common positive factors cancel. All exponential arguments are <= 0.
        auto imbalance=[&](double a) {
            const double u=a/tau;
            return 2.*std::exp(-a*(1.-x))*(1.+u*(u*c-sn))-(1.+std::exp(-a));
        };
        double lo=0.,hi=1.;
        while (imbalance(hi)>0.) hi*=2.;
        for (int i=0;i<52;++i) {
            const double mid=.5*(lo+hi);
            if (imbalance(mid)>0.) lo=mid; else hi=mid;
        }
        tilt=(split>.5?1.:-1.)*.5*(lo+hi);
    }
    std::vector<float> taps(length+1);
    double area=0.;
    for (int i=1;i<length;++i) {
        const double u=double(i)/length;
        taps[i]=float(sq(std::sin(pi*u))*std::exp(tilt*u-std::max(0.,tilt)));
        area+=taps[i];
    }
    for (auto& w:taps) w=float(w/area);
    return taps;
}
struct ShortWindowBasis {
    std::vector<float> base,moment,derivative;
    double mean=0.,radius=0.,variance=0.;
    ShortWindowBasis(WindowSupport s,double fs,double exponent) {
        base=sourceHann(s,0.);
        const double peak=*std::max_element(base.begin(),base.end());
        double sum=0.;
        for(auto& a:base) {a=float(std::pow(a/peak,exponent));sum+=a;}
        for(int j=0;j<int(base.size());++j) {base[j]=float(base[j]/sum);mean+=base[j]*(j-s.past)/fs;}
        sum=std::accumulate(base.begin(),base.end(),0.);
        mean/=sum;radius=std::max(s.past/fs+mean,s.future/fs-mean);
        moment.resize(base.size());derivative.resize(base.size());
        for(int j=0;j<int(base.size());++j) {
            const double t=(j-s.past)/fs-mean;
            moment[j]=float(base[j]*t/radius);
            const float prev=j?base[j-1]:0.f,next=j+1<int(base.size())?base[j+1]:0.f;
            derivative[j]=.5f*(next-prev);
            variance+=base[j]*t*t/sum;
        }
    }
};
struct MelAxis {
    double scale;
    explicit MelAxis(int fs):scale(std::log((700.+std::min(20000.,fs*.5))/710.)/(melSize-1)){}
    double hz(double i)const{return 710.*std::exp(i*scale)-700.;}
    double cell(double f)const{return std::clamp(std::log((f+700.)/710.)/scale,0.,double(melSize-1));}
};
// Recover the short-time autocorrelation from the power spectrum on a
// linear-Hz grid. Bandwidth-expanded LPC follows broad resonances while
// reducing the influence of individual harmonics. The tables are per rate.
class FormantAnalysis {
    static constexpr int bands=160,order=16,points=FormantEnvelope::points;
    std::array<int,bands+1> edge;
    std::array<std::array<double,order+1>,bands> moments;
    std::array<std::array<Pair<double>,order>,points> response;
public:
    explicit FormantAnalysis(int rate){
        const MelAxis axis(rate);
        const double top=FormantEnvelope::ceiling(rate);
        for(int i=0;i<=bands;++i){
            const double hz=top*i/bands;
            edge[i]=std::clamp(int(std::ceil(std::log((700.+hz)/710.)/axis.scale)),0,melSize);
        }
        for(int i=0;i<bands;++i){
            const double angle=pi*(i+.5)/bands;
            const double preemphasis=1.+.94*.94-1.88*std::cos(angle);
            for(int k=0;k<=order;++k)moments[i][k]=preemphasis*std::cos(k*angle)/std::max(1,edge[i+1]-edge[i]);
        }
        for(int i=0;i<points;++i)for(int k=1;k<=order;++k){
            const double angle=pi*i*k/(points-1),damp=std::pow(.982,k);
            response[i][k-1]={damp*std::cos(angle),damp*std::sin(angle)};
        }
    }
    FormantEnvelope measure(const MelSpectrum& spectrum)const{
        std::array<double,order+1> r{},a{};
        double squared=0.;
        for(int i=0;i<bands;++i){
            const double band=std::accumulate(spectrum.begin()+edge[i],spectrum.begin()+edge[i+1],0.);
            squared+=sq(band*moments[i][0]);
            for(int k=0;k<=order;++k)r[k]+=band*moments[i][k];
        }
        FormantEnvelope out;
        if(!(r[0]>1.e-15) || squared<=0.)return out;
        // A lone partial provides little evidence for a vocal-tract envelope.
        const double confidence=std::clamp((sq(r[0])/squared-2.)/4.,0.,1.);
        if(confidence==0.)return out;
        double error=r[0]*1.002;
        for(int n=1;n<=order;++n){
            double corr=r[n];
            for(int j=1;j<n;++j)corr+=a[j]*r[n-j];
            const double reflection=std::clamp(-corr/error,-.99,.99);
            const auto prev=a;
            for(int j=1;j<n;++j)a[j]+=reflection*prev[n-j];
            a[n]=reflection;error*=1.-reflection*reflection;
        }
        std::array<double,points> levels{};
        for(int i=0;i<points;++i){
            double re=1.,im=0.;
            for(int k=1;k<=order;++k){
                re+=a[k]*response[i][k-1].x;im+=a[k]*response[i][k-1].y;
            }
            levels[i]=-.5*std::log2(std::max(1.e-16,re*re+im*im));
        }
        const double peak=*std::max_element(levels.begin(),levels.end());
        for(int i=0;i<points;++i)out.level[i]=std::uint8_t(std::lround(std::clamp(255.+24.*confidence*(levels[i]-peak),0.,255.)));
        return out;
    }
};
struct WindowSpec {
    double lo,hi,left,right,fc,rate,tilt,exponent;
    double balance=0.;
    bool tapered=false;
    bool nativeCenter=false;
    double floorScale=1.;
    int fs,stride,radius;
    int longN=fftN;
    WindowSupport shortView,longView;
    double weight(double f)const {
        if(f<lo-left-1.e-7||f>hi+right+1.e-7)return 0.;
        if(left>0.&&f<lo+left)return .5+.5*std::sin(.5*pi*(f-lo)/left);
        if(right>0.&&f>hi-right)return .5-.5*std::sin(.5*pi*(f-hi)/right);
        return 1.;
    }
};
using WindowLayout=std::array<WindowSpec,viewCount>;
// The original 512-point bank at 46080 Hz, in descending frequency order.
// minBin/maxBin are its kMinPeak/kMaxPeak. Two rows with the same clock
// still cover different frequency ranges and have different time supports.
struct SourceBand {
    int divisor,minBin,maxBin;
    double rate() const { return 46080./divisor; }
    double center() const { return rate()/512.*std::sqrt(double(minBin)*maxBin); }
};
inline constexpr std::array<SourceBand,8> sourceBands{{
    { 1,101,256}, { 2,95,212},
    { 4, 87,200}, { 8,70,184},
    {16, 59,151}, {16,41,128},
    {32, 27, 92}, {32, 5, 64}
}};
inline int sourceBandIndex(double lo,double hi) {
    const double center=lo>0. ? std::sqrt(lo*hi) : .5*hi;
    for (int i=0;i+1<int(sourceBands.size());++i)
        if (center>=std::sqrt(sourceBands[i].center()*sourceBands[i+1].center())) return i;
    return int(sourceBands.size())-1;
}
inline double octaveBandPosition(double centerHz) {
    const double low=std::sqrt(10.*20.);
    const double high=std::sqrt(8000.*20000.);
    return std::clamp(std::log2(centerHz/low)/std::log2(high/low),0.,1.);
}
inline int balancedDivisor(double center,int fast,int slow) {
    if(fast>=slow) return fast;
    const double octaves=std::log2(center/std::sqrt(10.*20.));
    const double share=1.-.5*std::clamp(octaves/3.,0.,1.);
    const double target=fast*std::pow(double(slow)/fast,share);
    int best=fast;
    double error=std::abs(std::log(target/fast));
    for(int d:{1,2,3,4,6,8,12,16,24,32}) {
        if(d<=fast || d>slow) continue;
        const double e=std::abs(std::log(target/d));
        if(e+1e-12<error) {best=d;error=e;}
    }
    return best;
}
// Window durations and native decimation are independent of the tracking hop.
inline WindowLayout layout(int fs,SpectrumMapping mapping=defaultMapping) {
    if(fs<8000||fs>192000)throw std::invalid_argument("Expected 8000 to 192000 Hz");
    std::array<double,11> edge{10,20,62.5,125,250,500,1000,2000,4300,8000,20000};
    if(fs<40000){
        for(auto& f:edge)if(f>2000.)f=2000.*std::pow((fs*.5)/2000.,std::log10(f/2000.));
        edge.back()=fs*.5;
    }
    std::array<double,11> guard{};
    for(int i=1;i<viewCount;++i)
        guard[i]=.24*std::min(edge[i]-edge[i-1],edge[i+1]-edge[i]);
    guard[0]=std::min(edge[0],.4*(edge[1]-edge[0]));
    guard[10]=std::min(std::max(0.,fs*.5-edge[10]),.12*(edge[10]-edge[9]));
    WindowLayout views{};
    for(int i=0;i<viewCount;++i){
        auto& b=views[i];b.fs=fs;b.lo=edge[i];b.hi=edge[i+1];
        // Outside the requested range the guard extends the filter only.
        // There is no adjacent window to crossfade with at either endpoint.
        b.left=i?guard[i]:0.;b.right=i+1<viewCount?guard[i+1]:0.;
        b.fc=.5*((b.lo-guard[i])+(b.hi+guard[i+1]));
        const double width=b.hi-b.lo+guard[i]+guard[i+1];
        const double core=std::sqrt(b.lo*b.hi);
        const double pos=octaveBandPosition(core);
        const double targetMs=93.*std::pow(34./93.,pos);
        const double target=.001*fs*targetMs/fftN;
        int ref=1;
        while(double(fs)/(ref+1)>=1.25*width && target>std::sqrt(double(ref)*(ref+1)))++ref;
        const double refRate=double(fs)/ref;
        int source=sourceBands[sourceBandIndex(b.lo,b.hi)].divisor;
        while(source>1 && double(fs)/source<1.25*width)source/=2;
        b.stride=balancedDivisor(core,ref,source);
        const bool extend=jointTracking(mapping) && i>=bassViews && b.lo<2000.;
        const double midSpan=extend ? .100*std::pow(core/250.,-.16) : 0.;
        if(extend){
            // Fit the longer analysis window into the same 512-point native FFT.
            const int need=int(std::ceil(midSpan*fs/fftN));
            const int limit=int(fs/(1.6*width));
            b.stride=std::max(b.stride,std::min(need,limit));
        }
        b.rate=double(fs)/b.stride;
        b.exponent=1.431+pos*(.756-1.431);b.tilt=.774+pos*(.749-.774);
        const double ms=34.*std::pow(22./34.,pos);
        const int shortRef=2*std::clamp(int(std::lround(.0005*ms*refRate)),4,192);
        constexpr double reach=.02475;  // short-window future support, seconds
        constexpr double maxFirRadius=.00625;
        constexpr double fftLookahead=double(windowLookaheadTicks)/trackingHz;
        const int interpolationGuard=i==0?1:0;
        b.radius=std::max(6,std::min(int(std::ceil(4.2*fs/b.rate)),int(maxFirRadius*fs)));
        // The lower extraction floor can expose decimation images from strong
        // low tones. Give the treble anti-alias filter a longer stopband taper.
        if(mapping==SpectrumMapping::localTreble && i>=firstTrebleView)
            b.radius=std::min(int(maxFirRadius*fs),12*b.stride);
        const int cap=int(std::floor((reach-(2.+interpolationGuard)/b.rate)*fs))-2;
        b.radius=std::min(b.radius,std::max(6,cap));
        const double available=reach-double(b.radius+2)/fs-interpolationGuard/b.rate;
        const int maxFuture=int(b.rate*available);
        if(maxFuture<2)throw std::logic_error("Window beyond packet horizon");
        auto support=[&](int refLength,int limit) {
            const int half=std::clamp(int(std::lround(.5*refLength*b.rate/refRate)),4,limit);
            const int future=std::min(half,maxFuture);
            return WindowSupport{2*half-future,future};
        };
        b.shortView=support(shortRef,192);b.longView=support(fftN,256);
        if(i<bassViews) {
            // A common time span and a common half-area point keep the skirts
            // of a single low sinusoid continuous where the views cross.
            // Round to native samples and respect the finite FFT capacity.
            constexpr double length=.098, future=.029, skew=.82;
            const int half=std::clamp(int(std::lround(.5*length*b.rate)),6,fftN/2);
            // Leave room for filter support, native interpolation and rounding.
            const int fullReach=int(std::floor((fs*fftLookahead-b.radius-3)/b.stride))-1;
            if(fullReach<2)throw std::logic_error("Insufficient bass aperture");
            const int F=std::min({half,fullReach,int(std::lround(b.rate*future))});
            b.longView={2*half-F,F};
            b.balance=(F-half)*(1.-skew);
        }
        else if(extend){
            // Preserve the capture deadline and balance the long window at the tick.
            const int half=std::min(fftN/2,int(std::lround(.5*midSpan*b.rate)));
            if(2*half>b.longView.span()){
                const int available=int(std::floor((fs*fftLookahead-b.radius-3)/b.stride))-1;
                const int future=std::min({half,available,int(std::lround(.030*b.rate))});
                b.longView={2*half-future,future};
                b.balance=0.;b.tapered=true;
            }
        }
        else if(fineWindows(mapping) && i>=firstTrebleView){
            // Only the long measurement grows. The three short measurements
            // retain their original clock, support and 512-point FFT.
            constexpr double span=.064;
            b.nativeCenter=true;
            const int oldSpan=b.longView.span();
            const int half=std::max(oldSpan/2,int(std::lround(.5*span*b.rate)));
            while(b.longN<2*half && b.longN<maxLongN)b.longN*=2;
            if(2*half>b.longN)throw std::logic_error("Treble window exceeds FFT capacity");
            const int available=int(std::floor((fs*fftLookahead-b.radius-3)/b.stride))-1;
            const int future=std::min(half,available);
            b.longView={2*half-future,future};
            // Broadband power per peak falls as the window narrows in Hz.
            // Scale only the detection floor by the ratio of equivalent noise
            // bandwidths. Leave measured powers and oscillator gains alone.
            constexpr double hann=1.5,blackman=1.+(.5*.5+.08*.08)/(2.*.42*.42);
            b.floorScale=std::min(1.,(blackman/hann)*oldSpan/b.longView.span());
        }
    }
    return views;
}
inline std::vector<float> trackingWindow(const WindowSpec& b){
    auto taps=sourceHann(b.longView,b.balance);
    if(b.nativeCenter){
        // Hann * (0.68 - 0.32 cos) gives the three-term Blackman window.
        // Keep a loud partial's sidelobes below the treble detection floor.
        double area=0.;
        for(int n=0;n<=b.longView.span();++n){
            taps[n]*=float(.68-.32*std::cos(tau*n/b.longView.span()));
            area+=taps[n];
        }
        for(auto& w:taps)w=float(w/area);
    }else if(b.tapered){
        double area=0.;
        for(auto& w:taps){w=float(std::pow(w,1.2));area+=w;}
        for(auto& w:taps)w=float(w/area);
    }
    return taps;
}
using Z=std::complex<double>;
inline Z complexBin(C z){return {z.x,z.y};}
// Interpolate the complex long-window FFT at a global cell's actual frequency.
// The fit weights time samples by their squared window coefficient. This gives
// the skewed and symmetric windows their own fractional-bin filters.
class FractionalBin {
    static constexpr int phases=64,first=1-mappingTaps/2;
    using Filter=std::array<C,mappingTaps>;
    std::array<Filter,phases+1> bank{};
public:
    explicit FractionalBin(const WindowSpec& b){
        std::array<Z,(mappingTaps-1)*phases+1> correlation{};
        const auto window=trackingWindow(b);
        for(int n=0;n<int(window.size());++n){
            const auto step=std::polar(1.,-tau*(n-b.longView.past)/(b.longN*phases));
            Z value=sq(window[n]);
            for(auto& v:correlation){v+=value;value*=step;}
        }
        auto moment=[&](int k){return k<0?std::conj(correlation[-k]):correlation[k];};
        // The small diagonal term conditions narrow time supports. Bias that
        // term toward the two-bin linear interpolant, exact at either endpoint.
        const double ridge=1.e-8*correlation[0].real();
        Z lower[mappingTaps][mappingTaps]{};
        for(int j=0;j<mappingTaps;++j)for(int k=0;k<=j;++k){
            Z a=moment((k-j)*phases);
            for(int m=0;m<k;++m)a-=lower[j][m]*std::conj(lower[k][m]);
            lower[j][k]=j==k?std::sqrt(a.real()+ridge):a/lower[k][k].real();
        }
        for(int p=0;p<=phases;++p){
            std::array<Z,mappingTaps> x{};
            const double u=double(p)/phases;
            for(int j=0;j<mappingTaps;++j){
                const int offset=j+first;
                Z v=moment(p-offset*phases);
                if(offset==0)v+=ridge*(1.-u);
                if(offset==1)v+=ridge*u;
                for(int k=0;k<j;++k)v-=lower[j][k]*x[k];
                x[j]=v/lower[j][j].real();
            }
            for(int j=mappingTaps-1;j>=0;--j){
                for(int k=j+1;k<mappingTaps;++k)x[j]-=std::conj(lower[k][j])*x[k];
                x[j]/=lower[j][j].real();
                bank[p][j]={float(x[j].real()),float(x[j].imag())};
            }
        }
    }
    void set(C (&filter)[mappingTaps],double u)const{
        const double pos=u*phases;
        const int p=std::min(int(pos),phases-1);
        const float frac=float(pos-p);
        for(int j=0;j<mappingTaps;++j){
            const auto a=bank[p][j],b=bank[p+1][j];
            filter[j]={a.x+frac*(b.x-a.x),a.y+frac*(b.y-a.y)};
        }
    }
};

struct Response {
    static constexpr int half=64;
    std::array<Z,2*half+1> correction{};
    void build(const std::vector<float>& w,int past,int size=fftN) {
        for(int i=-half;i<=half;++i){
            const double angle=tau*i/(2.*half*size);
            Z sum=0.,ph=std::polar(1.,-angle*past),step=std::polar(1.,angle);
            for(float a:w){sum+=double(a)*ph;ph*=step;}
            correction[i+half]=1./sum;
        }
    }
    Z at(double off)const{
        const double t=std::clamp((off+.5)*(2*half),0.,double(2*half));
        const int i=std::min(2*half-1,int(t));
        return correction[i]+(t-i)*(correction[i+1]-correction[i]);
    }
};
// These views have a sampling ratio and a frequency response, but no local
// scheduler, peaks, candidates, persistent voices or ownership decisions.
template<int Ch> class NativeView {
    using Frame=std::array<C,Ch>;
    WindowSpec b;
    ShortWindowBasis shortBasis;
    std::vector<float> window;
    Response shortCorrection,longCorrection;
    std::vector<C> taps;
    Ring<Frame> samples;
    Z carrier=1.,advance;
    double powerNorm=0.;
    std::array<int,fftN> bitrev{};
    std::vector<int> longRev;
    I64 nativeSample(I64 position)const{
        return (position+(b.nativeCenter?b.stride/2:0))/b.stride;
    }
public:
    explicit NativeView(const WindowSpec& v):b(v),
        shortBasis(b.shortView,b.rate,b.exponent),window(trackingWindow(b)),
        taps(b.radius+1),samples(b.longN+std::size_t(std::ceil(b.rate*.060))+16),
        advance(std::polar(1.,-tau*b.fc/b.rate)),longRev(b.longN) {
        for(int k=0;k<fftN;++k)bitrev[k]=packedIndex(k);
        for(int k=0;k<b.longN;++k)longRev[k]=packedIndex(k,b.longN);
        shortCorrection.build(shortBasis.base,b.shortView.past);
        longCorrection.build(window,b.longView.past,b.longN);
        for(float t:window)powerNorm+=t*t;
        powerNorm=4./(b.longN*powerNorm);
        const double half=std::max(b.fc-b.lo+b.left,b.hi+b.right-b.fc);
        const double cutoff=std::min(.48*b.fs,.5*(half+.5*b.rate));
        double sum=0.;
        for(int j=0;j<=b.radius;++j){
            const double a=pi*j/(b.radius+1.);
            const double w=.42+.5*std::cos(a)+.08*std::cos(2*a);
            const double h=w*(j?std::sin(tau*cutoff*j/b.fs)/(pi*j):2*cutoff/b.fs);
            const double phi=-tau*b.fc*j/b.fs;
            taps[j]={float(h*std::cos(phi)),float(h*std::sin(phi))};sum+=(j?2.:1.)*h;
        }
        for(auto& h:taps){h.x/=float(sum);h.y/=float(sum);}
    }
    // Expected power of a unit exponential on this native row at a global
    // cell center. Evaluate the actual FIR and the linear center interpolator.
    // Calibration applies to the assignment spectrum only, once at setup.
    double centerPower(double f,double meanFractionProduct)const{
        const Z step=std::polar(1.,tau*f/b.fs);
        Z phase=step;
        double fir=taps[0].x;
        for(std::size_t j=1;j<taps.size();++j){
            fir+=2.*(taps[j].x*phase.real()-taps[j].y*phase.imag());
            phase*=step;
        }
        const double angle=tau*(f-b.fc)/b.rate;
        return fir*fir*(1.-2.*meanFractionProduct*(1.-std::cos(angle)));
    }
    void sample(const AudioRing<Ch>& input) {
        for(I64 mid=samples.next()*b.stride;mid+b.radius<input.next();mid+=b.stride){
            if((samples.next()&4095)==0)carrier=std::polar(1.,-tau*std::remainder(b.fc*mid/b.fs,1.));
            const C osc{float(carrier.real()),float(carrier.imag())};Frame z{};
            for(int c=0;c<Ch;++c)z[c].x=input[mid][c]*taps[0].x;
            for(int j=1;j<=b.radius;++j){
                const auto& l=input[mid-j];const auto& r=input[mid+j];
                for(int c=0;c<Ch;++c){
                    z[c].x+=(r[c]+l[c])*taps[j].x;
                    z[c].y+=(r[c]-l[c])*taps[j].y;
                }
            }
            for(auto& v:z)v=multiply(v,osc);
            samples.push(z);carrier*=advance;
        }
    }
    void pack(C* dst,I64 position)const {
        // Linear interpolation between decimated samples periodically suppresses
        // outer treble bins. Use the nearest sample there and correct its phase
        // at the measured frequency in measure().
        const I64 center=nativeSample(position);
        const float frac=b.nativeCenter?0.f:float(position%b.stride)/b.stride;
        const int start=std::max(b.shortView.past,b.longView.past);
        const int stop=std::max(b.shortView.future,b.longView.future);
        if(center+stop+(frac>0.f)>=samples.next())throw std::logic_error("Window missed capture deadline");
        C* tracking=dst+shortRows*Ch*fftN;
        for(int j=-start;j<=stop;++j){
            const auto& l=samples[center+j];const auto& r=frac?samples[center+j+1]:l;
            int i=bitrev[j&(fftN-1)],k=longRev[j&(b.longN-1)],a=j+b.shortView.past,d=j+b.longView.past;
            for(int c=0;c<Ch;++c){
                const float x=l[c].x+frac*(r[c].x-l[c].x),y=l[c].y+frac*(r[c].y-l[c].y);
                auto put=[&](int row,float w){dst[(row*Ch+c)*fftN+i]={x*w,y*w};};
                if(a>=0&&a<=b.shortView.span()){
                    put(0,shortBasis.base[a]);put(1,shortBasis.moment[a]);put(2,shortBasis.derivative[a]);
                }
                if(d>=0&&d<=b.longView.span())tracking[c*b.longN+k]={x*window[d],y*window[d]};
            }
        }
    }

    void measure(const C* bins,double f,double low,double high,double t,I64 stamp,
                 std::array<Z,Ch>& out,double& move,double& confidence)const{
        const double step=b.rate/fftN,k=(f-b.fc)/step;const int nearest=int(std::lround(k));
        const int bin=nearest&(fftN-1);
        const double slowStep=b.rate/b.longN,slowK=(f-b.fc)/slowStep;
        const int slowNearest=int(std::lround(slowK)),slowBin=slowNearest&(b.longN-1);
        const double mainWidth=2.*b.rate/b.longView.span();
        const int bound=b.longN/2-1;
        const int lo=std::max(-bound,int(std::ceil((std::max(low,f-mainWidth)-b.fc)/slowStep)));
        const int hi=std::min(bound,int(std::floor((std::min(high,f+mainWidth)-b.fc)/slowStep)));
        const double frac=k-nearest;
        const Z slowGain=longCorrection.at(slowK-slowNearest),quickGain=shortCorrection.at(frac);
        const double shift=b.nativeCenter?double(nativeSample(stamp)*b.stride-stamp)/b.fs:0.;
        const Z rotate=std::polar(2.,tau*(std::remainder(b.fc*t,1.)-(f-b.fc)*shift));
        const double freeSpace=std::min(f-low,high-f);
        const double isolated=std::clamp(freeSpace*b.shortView.span()/b.rate,0.,1.);
        const double w=.32*isolated*std::clamp((f-45.)/125.,0.,1.);
        double power=0.,moment=0.,grad=0.;
        for(int c=0;c<Ch;++c){

            const C* row=bins+c*fftN;
            const C* tracking=bins+shortRows*Ch*fftN+c*b.longN;
            const Z base=complexBin(row[bin]),m=complexBin(row[Ch*fftN+bin]);
            const Z derivative=complexBin(row[2*Ch*fftN+bin]);
            power+=std::norm(base);
            moment+=std::real(m*std::conj(base));
            grad+=std::imag(derivative*std::conj(base));
            const Z slow=rotate*slowGain*complexBin(tracking[slowBin]);
            const Z quick=rotate*quickGain*base;
            const double level=std::abs(slow);

            double energy=0.;
            for(int j=lo;j<=hi;++j){
                const C v=tracking[j&(b.longN-1)];
                energy+=sq(v.x)+sq(v.y);
            }
            const double area=std::clamp(std::sqrt(energy*powerNorm),.55*level,1.35*level);
            const double prior=level+.5*(area-level);
            // The two tilted short measurements recover a local envelope as well as a time moment.
            const double early=std::abs(rotate*quickGain*(base-b.tilt*m));
            const double late=std::abs(rotate*quickGain*(base+b.tilt*m));
            const double gain=prior+w*(std::min(.5*(early+late),2.*level)-prior);
            const Z phasor=slow+w*(quick-slow);
            out[c]=phasor*(gain/std::max(1.e-15,std::abs(phasor)));
        }
        if(power>1.e-13) {
            const auto coord=ReassignedBin::fromProducts(moment,grad,power,b.rate);
            const double width=b.rate/b.shortView.span();
            const double df=coord.frequencyOffset-frac*step;
            const double dt=shortBasis.radius*coord.timeOffset;
            if(std::abs(df)<width && dt>0. && dt<b.shortView.future/b.rate){
                move=shortBasis.mean+dt+shift;
                confidence=isolated*std::clamp((dt/std::sqrt(shortBasis.variance)-.18)/.85,0.,1.)*(1-sq(df/width));
            }
        }
    }
};
struct Candidate {
    double hz,power;int cell;
    bool used=false,claimedByPair=false;
    bool detail=false,continuationOnly=false;
};
// A strong low note must not set the threshold for an entire cymbal decay.
// Taper the influence of adjacent 400 Hz regions at their shared edges.
struct LocalThreshold {
    static constexpr int width=400,count=20000/width+3;
    static double level(double f,const std::array<double,count>& maxima){
        const double u=f/width;
        const int k=int(u);
        return std::max({maxima[k+1],maxima[k]*(1.-(u-k)),maxima[k+2]*(u-k)});
    }
};
struct PeakList {
    std::array<Candidate,melSize/2> values;
    int size=0;
    int lower(double hz)const{
        return int(std::lower_bound(values.begin(),values.begin()+size,hz,[](const auto& v,double f){return v.hz<f;})-values.begin());
    }
    bool near(double hz,double tolerance)const{
        const int i=lower(hz-tolerance);return i<size && values[i].hz<=hz+tolerance;
    }
    // Two resolved partials may be closer than the spacing used to seed
    // diffuse detail. Require local prominence and stable support 3 ticks
    // ahead before admitting both. The existing lookahead covers these ticks.
    bool distinct(const Candidate& q,const PeakList* future)const{
        if(!future)return false;
        const int next=future->lower(q.hz-2.5);
        if(next>=future->size)return false;
        const auto& p=future->values[next];
        if(p.hz>q.hz+2.5 || p.power<.8*q.power || q.power<.8*p.power)return false;
        double sum=0.;
        for(int i=lower(q.hz-320.);i<size && values[i].hz<=q.hz+320.;++i){
            sum+=values[i].power;
            if(sum>5.*q.power)return false;
        }
        return true;
    }
    void scan(const MelSpectrum& spectrum,MelAxis axis,double minimum,const MelSpectrum& floorScale,bool local) {
        size=0;
        const double maximum=*std::max_element(spectrum.begin(),spectrum.end());
        const double threshold=std::max(minimum,1.e-4*maximum);
        std::array<double,LocalThreshold::count> maxima{};
        // The global safeguard is 80 dB below the largest peak, with an
        // absolute minimum near -89 dBFS before bandwidth correction.
        const double quiet=local?std::max(1.4e-9,maximum*1.e-8):threshold;
        const double scanFloor=local?.5*quiet:threshold;
        for(int i=1;i<melSize-1;++i) {
            const double p=spectrum[i],l=spectrum[i-1],r=spectrum[i+1];
            if(p<l || p<=r || p<scanFloor*floorScale[i])continue;
            const auto d=std::clamp(.5*(l-r)/std::min(-1.e-30,l-2*p+r),-.5,.5);
            const double hz=axis.hz(i+d);
            if(local){
                auto& pk=maxima[1+int(hz/LocalThreshold::width)];
                pk=std::max(pk,p);
            }
            values[size++]={hz,p,i,false};
        }
        if(local){
            const int end=size;size=0;
            for(int i=0;i<end;++i){
                auto& q=values[i];
                const double old=threshold*floorScale[q.cell];
                if(q.power<old){
                    if(q.hz<1800.)continue;
                    const double base=std::max(quiet*floorScale[q.cell],LocalThreshold::level(q.hz,maxima)*.0007);
                    const double limit=std::max(base,old*std::exp2(-.006*(q.hz-1800.)));
                    // A continuing track gets another 3 dB before losing its
                    // measurement. A peak in that margin can't start a voice.
                    if(q.power<.5*limit)continue;
                    q.continuationOnly=q.power<limit;
                    q.detail=true;
                }
                values[size++]=q;
            }
        }
    }
};
struct AnalysisPacket {
    I64 stamp=-1;
    std::vector<C> bank;
    PeakList peaks;
    FormantEnvelope formants;
};
using SpectrumObserver=std::function<void(I64,const MelSpectrum&)>;
template<int Ch> class AnalysisBank {
    SpectrumObserver spectrumObserver;
    std::array<int,viewCount+1> offsets{};
    MelAxis axis;
    MelTable table{};
    std::unique_ptr<ProjectionTable> filters;
    WindowLayout specs;
    MelSpectrum power{},floorScale{};
    std::unique_ptr<FormantAnalysis> formants;
    std::array<std::unique_ptr<NativeView<Ch>>,viewCount> views;
    bool local;
    int fs;
public:
    int bankSize()const{
        // Pad the end of the whole packet to one group of four 512-point FFTs.
        constexpr int group=4*fftN;
        return (offsets.back()+group-1)/group*group;
    }
    void observeSpectrum(SpectrumObserver observer){spectrumObserver=std::move(observer);}
    bool measuresFormants()const{return bool(formants);}
    void enableFormants(){if(!formants)formants=std::make_unique<FormantAnalysis>(fs);}

    explicit AnalysisBank(int rate,SpectrumMapping mapping=defaultMapping)
        :axis(rate),specs(layout(rate,mapping)),local(mapping==SpectrumMapping::localTreble),fs(rate){
        const bool joint=jointTracking(mapping);
        const int complexEnd=fineWindows(mapping)?viewCount:firstTrebleView;
        std::array<double,viewCount> fractionProduct{};
        for(int i=0;i<viewCount;++i){
            offsets[i+1]=offsets[i]+Ch*(shortRows*fftN+specs[i].longN);
            views[i]=std::make_unique<NativeView<Ch>>(specs[i]);
            if(specs[i].longN>fftN)(void)longRoots();
            if(joint && !specs[i].nativeCenter){
                // Average the actual fractional centers of the tracking clock,
                // including sample-locked native rows with zero attenuation.
                const int hop=specs[i].stride,period=trackingHz*hop/std::gcd(rate,trackingHz*hop);
                for(int t=0;t<period;++t){
                    const double u=double(boundary(t,rate)%hop)/hop;
                    fractionProduct[i]+=u*(1.-u);
                }
                fractionProduct[i]/=period;
            }
        }
        for(int i=0;i<melSize;++i) {
            const double f=axis.hz(i);
            int count=0;double norm=0.,floorWeight=0.;
            for(int j=0;j<viewCount;++j) {
                const auto& b=specs[j];const double w=b.weight(f);if(w<1.e-12)continue;
                const double exact=(f-b.fc)*b.longN/b.rate;
                const int k=int(std::floor(exact));
                if(std::abs(k)>b.longN/2-mappingTaps/2||count>=2)throw std::logic_error("Mel projection out of support");
                double gain=w*4./Ch;
                // Bound inverse power correction to +3 dB at a native passband edge.
                if(joint)gain/=std::max(.5,views[j]->centerPower(f,fractionProduct[j]));
                const bool complex=joint && j>=bassViews && j<complexEnd;
                table[i].tap[count++]={offsets[j]+shortRows*Ch*fftN,k,float(exact-k),float(gain),j,complex?b.longN:0};
                norm+=w;
                floorWeight+=w*b.floorScale;
            }
            if(!count||std::abs(norm-1.)>1.e-6)throw std::logic_error("Incomplete crossover coverage");
            floorScale[i]=float(floorWeight/norm);
        }

        if(joint){
            filters=std::make_unique<ProjectionTable>();
            for(int band=bassViews;band<complexEnd;++band){
                const FractionalBin kernel(specs[band]);
                for(int i=0;i<melSize;++i)for(int side=0;side<2;++side){
                    const auto& tap=table[i].tap[side];
                    if(tap.w>0.f && tap.band==band)kernel.set((*filters)[i].tap[side],tap.u);
                }
            }
        }
    }
    void analyze(AnalysisPacket& block,const AudioRing<Ch>& raw,I64 stamp,double floor){
        block.stamp=stamp;
        TickWorkers::ranges(viewCount,1,[&](int a,int b){
            for(int i=a;i<b;++i){
                auto& v=*views[i];
                v.sample(raw);
                C* dst=block.bank.data()+offsets[i];
                std::fill_n(dst,offsets[i+1]-offsets[i],C{});
                v.pack(dst,stamp);
            }
        });
        std::fill(block.bank.begin()+offsets.back(),block.bank.end(),C{});
        transform512(block.bank.data(),bankSize()/fftN);
        for(int i=firstTrebleView;i<viewCount;++i)if(specs[i].longN>fftN){
            C* row=block.bank.data()+offsets[i]+shortRows*Ch*fftN;
            for(int c=0;c<Ch;++c)finishLongFFT(row+c*specs[i].longN,specs[i].longN);
        }
        auto project=[&](auto evaluate){
            TickWorkers::ranges(melSize,1024,[&](int a,int b){
                for(int i=a;i<b;++i)power[i]=evaluate(i);
            });
        };
        const C* bins=block.bank.data();
        if(filters)project([&](int i){return cellPower(bins,table[i],Ch,&(*filters)[i]);});
        else project([&](int i){return cellPower(bins,table[i],Ch,nullptr);});
        block.peaks.scan(power,axis,floor,floorScale,local);
        if(formants)block.formants=formants->measure(power);
        if(spectrumObserver)spectrumObserver(stamp,power);
    }
    void measure(Track& tr,const AnalysisPacket& packet,int idx)const{
        const auto& list=packet.peaks;
        const auto& p=list.values[idx];
        tr.detail=p.detail;
        const double f=p.hz;
        const double l=idx?.5*(list.values[idx-1].hz+f):0.;
        const double h=idx+1<list.size?.5*(list.values[idx+1].hz+f):.5*fs;

        std::array<Z,Ch> z{};double sum=0.,weighted=0.;
        for(const auto& tap:table[p.cell].tap)if(tap.w>0.f) {
            const int i=tap.band;

            const double weight=specs[i].weight(f);if(weight<=0.)continue;
            double offset=0.,cue=0.;
            std::array<Z,Ch> value{};

            const C* bins=packet.bank.data()+offsets[i];
            views[i]->measure(bins,f,l,h,tr.t,packet.stamp,value,offset,cue);
            for(int c=0;c<Ch;++c)z[c]+=weight*value[c];
            sum+=weight*cue;weighted+=weight*cue*offset;
        }
        for(int c=0;c<Ch;++c){tr.amp[c]=std::abs(z[c]);tr.phase[c]=std::arg(z[c]);}
        tr.attackWeight=sum;
        tr.attack=sum>0.?tr.t+weighted/sum:-1.;
    }
};

// Persistent track IDs carry phase, slope and gain between successive observations.
class MelTracker {
    I64 nextId=0;
    std::array<int,melSize/2> order{};
    // A single maximum cannot supply two instantaneous frequencies. During
    // a supported crossing, propagate two established trajectories independently
    // until their predicted separation recovers.
    std::array<double,maxTracks> crossingEnd{};
    std::array<int,maxTracks> stableTracks{};
    // Use one frequency-dependent uncertainty across the entire Mel axis.
    static double separationHz(double f){return 44.+.006*f;}

    void predictCrossings(const Tracks& active,double t) {
        int n=0;
        for(int i=0;i<int(active.size());++i) {
            const auto& a=active[i];
            crossingEnd[i]=a.crossingUntil;
            if(!a.detail && a.lastMeasured==a.t && t-a.first>=.080 && a.crossingUntil<t &&
               std::abs(a.trendHzPerSecond)>=150. && a.predictionErrorHz<1.6+.0008*a.f)
                stableTracks[n++]=i;
        }
        std::sort(stableTracks.begin(),stableTracks.begin()+n,[&](int i,int j){return active[i].estimateHz<active[j].estimateHz;});
        for(int k=1;k<n;++k) {
            const int i=stableTracks[k-1],j=stableTracks[k];
            const auto& a=active[i];
            const auto& b=active[j];
            if(a.trendHzPerSecond<=0. || b.trendHzPerSecond>=0. || std::min(a.power,b.power)<.1*std::max(a.power,b.power))continue;
            const double relative=a.trendHzPerSecond-b.trendHzPerSecond;
            const double separation=b.estimateHz-a.estimateHz-relative*(t-a.t);
            const double span=separationHz(a.f);
            if(separation>span || separation>.100*relative)continue;
            crossingEnd[i]=crossingEnd[j]=t+std::min(.200,(separation+span)/relative);
        }
    }

    std::array<int,maxTracks> pairIndex{},byFrequency{};
    std::array<PairTone,maxTracks> joint{};
    template<int Ch> void measurePairs(const Tracks& tracks,PeakList& peaks,double t,I64 stamp,I64 received,
                                       const AudioRing<Ch>& raw,PairFit<Ch>& fit){
        const int n=int(tracks.size());
        if(n<2 || peaks.size==0)return;
        for(int k=0;k<n;++k)byFrequency[k]=k;
        std::sort(byFrequency.begin(),byFrequency.begin()+n,[&](int i,int j){return tracks[i].f<tracks[j].f;});
        // Give an established pair first use of its measurements before testing new neighbors.
        for(int pass=0;pass<2;++pass)for(int k=0;k<n;++k){
            const int i=order[k];const auto& a=tracks[i];
            if(a.detail || pairIndex[i]>=0 || a.hits<4 || t-a.lastMeasured>.020 || (pass==0 && !a.partner))continue;
            const double reach=std::min(100.,1.5*separationHz(a.f));
            auto it=std::lower_bound(byFrequency.begin(),byFrequency.begin()+n,a.f-reach,
                                     [&](int idx,double f){return tracks[idx].f<f;});
            int best=-1;double support=0.;
            for(;it!=byFrequency.begin()+n && tracks[*it].f<=a.f+reach;++it){
                const int j=*it;const auto& b=tracks[j];
                if(i==j || b.detail || pairIndex[j]>=0 || b.hits<4 || t-b.lastMeasured>.020)continue;
                const bool established=a.partner==b.id && b.partner==a.id;
                if(established!=(pass==0) || (established && i>j))continue;
                if(!established){
                    if(t-std::max(a.first,b.first)<.030 ||
                       std::max(a.predictionErrorHz,b.predictionErrorHz)>.20*separationHz(a.f))continue;
                    const double closing=(a.trendHzPerSecond-b.trendHzPerSecond)*(b.f>a.f?1.:-1.);
                    if(b.power>a.power || closing<80. || std::abs(b.f-a.f)>.22*closing ||
                        std::min(a.power,b.power)<.02*std::max(a.power,b.power))continue;
                }
                if(b.power>support){support=b.power;best=j;}
            }
            if(best<0)continue;

            PairTone tones[2]{};
            const int ids[2]={i,best};
            for(int v=0;v<2;++v){
                const auto& old=tracks[ids[v]];
                tones[v].slope=old.trendHzPerSecond;
                tones[v].hz=old.f+(t-old.t)*tones[v].slope;
            }
            if(!fit.measure(raw,stamp,received,tones))continue;
            bool supported=true;
            int cues[2]={-1,-1};
            for(int v=0;v<2;++v){
                const double f=tones[v].hz;
                const auto& old=tracks[ids[v]];
                if(std::abs(f-old.frequency(t))>.45*reach){supported=false;break;}
                const double margin=.5*reach;
                for(int j=peaks.lower(f-margin);j<peaks.size && peaks.values[j].hz<=f+margin;++j){
                    const auto& q=peaks.values[j];
                    if(!q.used && q.power>old.power*.015 &&
                       (cues[v]<0 || std::abs(q.hz-f)<std::abs(peaks.values[cues[v]].hz-f)))cues[v]=j;
                }
            }
            if(!supported || (cues[0]<0 && cues[1]<0))continue;
            for(int v=0;v<2;++v){
                pairIndex[ids[v]]=ids[1-v];joint[ids[v]]=tones[v];
                if(cues[v]>=0){
                    auto& peak=peaks.values[cues[v]];
                    peak.used=peak.claimedByPair=true;
                }
            }
        }
    }

public:
    std::array<int,maxTracks> match{},parent{};
    std::array<bool,maxTracks> linked{};
    template<int Ch> void assign(const Tracks& before,Tracks& after,PeakList& now,const PeakList* future,double t,
                                 PairFit<Ch>* fit,const AudioRing<Ch>& raw,I64 stamp,I64 received) {
        after.clear();linked.fill(false);
        predictCrossings(before,t);
        for(int i=0;i<int(before.size());++i)order[i]=i;
        std::sort(order.begin(),order.begin()+before.size(),[&](int i,int j){
            return before[i].power>before[j].power || (before[i].power==before[j].power && i<j);
        });
        std::fill_n(pairIndex.begin(),before.size(),-1);
        if(fit)measurePairs<Ch>(before,now,t,stamp,received,raw,*fit);
        for(int n=0;n<int(before.size());++n){
            const int i=order[n];
            const Track& old=before[i];
            const double delta=t-old.t;
            const double elapsed=t-old.lastSupported;
            const double forecast=old.frequency(t);
            if(pairIndex[i]>=0){
                const auto& m=joint[i];
                parent[after.size()]=i;match[after.size()]=-1;linked[i]=true;
                after.push_back(old);
                auto& line=after.back();
                line.partner=before[pairIndex[i]].id;
                line.t=line.lastMeasured=line.lastSupported=t;
                line.f=line.estimateHz=m.hz;line.crossingUntil=0.;
                line.slope=line.trendHzPerSecond=m.slope;
                line.power=0.;
                for(int c=0;c<Ch;++c){
                    line.amp[c]=std::abs(m.amplitude[c]);line.phase[c]=std::arg(m.amplitude[c]);
                    line.power+=std::norm(m.amplitude[c])/Ch;
                }
                ++line.hits;
                continue;
            }
            if(crossingEnd[i]>t) {
                const double f=old.estimateHz+old.trendHzPerSecond*delta;
                const double margin=.75*separationHz(f);
                int cue=-1;
                for(int j=now.lower(f-margin);j<now.size&&now.values[j].hz<=f+margin;++j){
                    const auto& q=now.values[j];
                    if(!q.claimedByPair && q.power>old.power*.02 && (cue<0||std::abs(q.hz-f)<std::abs(now.values[cue].hz-f)))cue=j;
                }
                if(cue>=0) {
                    now.values[cue].used=true;
                    parent[after.size()]=i;
                    match[after.size()]=-1;
                    linked[i]=true;
                    after.push_back(old);
                    auto& line=after.back();
                    line.t=line.lastSupported=t;
                    line.estimateHz=line.f=f;
                    line.slope=old.trendHzPerSecond;
                    line.crossingUntil=crossingEnd[i];
                    for(int c=0;c<2;++c)line.phase[c]=wrap(old.phase[c]+pi*delta*(old.f+f));
                    continue;
                }
                crossingEnd[i]=0.;
            }

            const double reach=6.+.0025*old.f+elapsed*(880.+.55*std::abs(old.slope));
            int best=-1;double cost=1.1;
            for(int j=now.lower(forecast-reach);j<now.size&&now.values[j].hz<=forecast+reach;++j){
                const auto& q=now.values[j];if(q.used)continue;
                const double c=sq((q.hz-forecast)/reach)+.028*std::min(8.,sq(std::log(q.power/old.power)));
                if(c<cost){best=j;cost=c;}
            }
            if(best<0&&elapsed>.0125)continue;
            const int k=int(after.size());
            parent[k]=i;
            linked[i]=true;
            match[k]=best;
            after.push_back(old);
            auto& line=after.back();
            line.crossingUntil=0.;line.partner=0;
            if(best>=0){
                auto& q=now.values[best];q.used=true;
                double speed=std::clamp((q.hz-old.f)/delta,-12000.,12000.);
                // Independent constant-velocity estimateHz for a possible crossing.
                const double fade=std::exp(-delta/.030);
                const double prior=old.estimateHz+old.trendHzPerSecond*delta;
                const double offset=q.hz-prior;
                line.estimateHz=prior+(1.-fade*fade)*offset;
                line.trendHzPerSecond+=sq(1.-fade)*offset/delta;
                line.predictionErrorHz+=(1.-fade)*(std::abs(offset)-line.predictionErrorHz);
                line.slope+=(-std::expm1(-delta/.015))*(speed-line.slope);
                line.f=q.hz;
                line.power=q.power;
                line.lastMeasured=line.lastSupported=t;
                ++line.hits;
            }else{
                line.f=forecast;line.estimateHz+=line.trendHzPerSecond*delta;
                for(int c=0;c<2;++c){line.phase[c]=old.angle(c,t);line.amp[c]*=std::exp(-delta/.014);}
            }
            line.t=t;
        }
        int n=0;
        for(int i=0;i<now.size;++i)
            if(!now.values[i].used && !now.values[i].continuationOnly)order[n++]=i;
        std::sort(order.begin(),order.begin()+n,[&](int i,int j){
            return now.values[i].power>now.values[j].power || (now.values[i].power==now.values[j].power && i<j);
        });
        // Each departing oscillator retains its slot through its final fade.
        int room=maxTracks-int(before.size());
        for(int i=0;i<n&&room>0;++i){
            const int j=order[i];auto& q=now.values[j];
            if(q.hz<250. && future && !future->near(q.hz,14.))continue;
            if(q.detail){
                // Only new background tracks need a gap. Existing trajectories
                // can converge or cross, and strong new peaks always compete.
                const double radius=67.+.002*q.hz;
                bool covered=false;
                for(int other=now.lower(q.hz-radius);other<now.size && now.values[other].hz<=q.hz+radius;++other)
                    if(now.values[other].used){covered=true;break;}
                if(covered && !now.distinct(q,future))continue;
            }
            q.used=true;
            parent[after.size()]=-1;match[after.size()]=j;
            auto& line=after.emplace_back();
            line.id=++nextId;
            line.first=line.lastMeasured=line.lastSupported=line.t=t;
            line.estimateHz=line.f=q.hz;
            line.power=q.power;
            line.hits=1;
            --room;
        }
    }
};

} // namespace sbsms_live
