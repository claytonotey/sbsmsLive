#pragma once

#if defined(__AVX2__)
#include <immintrin.h>
#endif
#include "dsp.h"
#include <iterator>
#include <numeric>

namespace sbsms_live {

struct Path {float phase[2],pull[2],linear,quadratic;};
struct Voice {Path path; float gain[9][2];};

template<class Gains> float gainAtRenderKnot(const Gains& gains,int k,int channel){
    float gain=float(gains[k/gainStride][channel]);
    if constexpr(gainStride==2)
        if(k&1)gain+=.5f*(float(gains[k/2+1][channel])-gain);
    return gain;
}

// One preallocated column per active oscillator. Preparation writes the initial
// gain and the solver updates that same array, including the carried boundary.
template<int Ch> struct FitVoice {
    using Gains=std::array<std::array<double,Ch>,segments+1>;
    Gains prior{},gain{},diagonal{},cross{};
    std::array<double,Ch> peak{};
    std::array<double,segments+1> alias{};
    double smooth=0.;
    bool terminal=false,detail=false;
    Path trial{},render{};
    std::array<double,9> taper{};
    const float* carrier=nullptr;
};
// Ranges are measured in cycles per source interval. The inverse knot spacing
// is exactly "segments" in these units, independent of rate and packet length.
class GainBlockPlan {
public:
    static constexpr int limit=16;
    struct Group {int count=0,offset=0,first=-1,last=-1;bool detail=false;};
private:
    struct Entry {double lo,hi;int next;};
    std::vector<Entry> entries;
    std::vector<Group> groups;
    static Entry frequencyRange(const Path& v,int channels,int frames) {
        double lo=std::numeric_limits<double>::infinity(),hi=-lo;
        auto include=[&](double radians){lo=std::min(lo,radians);hi=std::max(hi,radians);};
        for(int c=0;c<channels;++c) {
            const double pull=v.pull[c];
            const auto slope=[&](double u){return v.linear+2.*u*v.quadratic+6.*u*(1.-u)*pull;};
            include(slope(0.));include(slope(1.));
            if(pull) {
                const double u=.5+v.quadratic/(6.*pull);
                if(u>0. && u<1.) include(slope(u));
            }
        }
        const double high=std::max(std::abs(lo),std::abs(hi))/tau;
        // The real sampled carrier can fold at Nyquist. Keep it apart from
        // other voices if its unfolded trajectory leaves the measured band.
        if(high>.5*frames) return {0.,.5*frames,-1};
        return {lo<=0. && hi>=0.?0.:std::min(std::abs(lo),std::abs(hi))/tau,high,-1};
    }
public:
    explicit GainBlockPlan(int capacity) {entries.reserve(capacity);groups.reserve(capacity);}
    const auto& blocks() const {return groups;}
    template<int Ch> void build(const FitVoice<Ch>* voices,int frames,std::vector<std::size_t>& order) {
        groups.clear();entries.resize(order.size());
        for(auto index:order) {
            auto& v=entries[index];
            v=frequencyRange(voices[index].trial,Ch,frames);
            auto it=std::find_if(groups.begin(),groups.end(),[&](const Group& g) {
                if(g.count==limit || g.detail!=voices[index].detail) return false;
                for(int j=g.first;j>=0;j=entries[j].next)
                    if(v.lo<=entries[j].hi+segments && entries[j].lo<=v.hi+segments) return false;
                return true;
            });
            if(it==groups.end()) {groups.emplace_back();it=std::prev(groups.end());it->detail=voices[index].detail;}
            const int j=static_cast<int>(index);
            if(it->last>=0) entries[it->last].next=j;
            else it->first=j;
            it->last=j;++it->count;
        }
        int rank=0;
        for(auto& g:groups) {
            g.offset=rank;
            for(int j=g.first;j>=0;j=entries[j].next) order[rank++]=j;
        }
    }
};

// Compile two inner loops. The source trial writes one carrier directly,
// playback accumulates the interpolated envelope in deterministic voice order.
template<int Ch,bool trial>
void oscillator(const Path& v,const Voice* command,int frames,float* y,int first,int stop,int origin=0) {
    for(int c=0;c<Ch;++c){
        // Cubic phase has constant third difference. Restart the recurrence every 64 samples.
        const double inv = 1. / frames;
        const double b = (v.linear) * inv, q = (v.quadratic + 3. * v.pull[c]) * inv * inv;
        const double r = -2. * v.pull[c] * inv * inv * inv;
        const auto unit = [](double a) {
            return Pair<double>{std::cos(a), std::sin(a)};
        };
        const auto third = unit(6 * r);
        for (int start = first; start < stop; start += 64) {
            const double t = start;
            auto z = unit(v.phase[c] + t * (b + t * (q + t * r)));
            auto step = unit(b + (2 * t + 1) * q + (3 * t * t + 3 * t + 1) * r);
            auto second = unit(2 * q + (6 * t + 6) * r);
            const int end = std::min(start + 64, stop);
            for (int i = start; i < end; ++i) {

                if constexpr(trial) y[(i-origin)*Ch+c]=float(z.x);
                else {
                    const double pos=i*inv*8.;
                    const int k=std::min(7,int(pos));
                    const auto& a=command->gain;
                    const double amp=a[k][c]+(pos-k)*(a[k+1][c]-a[k][c]);
                    y[(i-origin)*Ch+c]+=float(z.x*amp);
                }
                z = multiply(z, step);
                step = multiply(step, second);
                second = multiply(second, third);

            }
        }
    }
}

// Advance independent oscillators in SIMD lanes. Each lane uses the cubic phase
// recurrence above. Contributions enter the float output in original track order.
#if defined(__AVX2__)
struct Oscillators4 {
    __m256d re, im;
};
inline Oscillators4 advance4(Oscillators4 a,Oscillators4 b){
#if defined(__FMA__)
    return {_mm256_fmsub_pd(a.re,b.re,_mm256_mul_pd(a.im,b.im)),
            _mm256_fmadd_pd(a.re,b.im,_mm256_mul_pd(a.im,b.re))};
#else
    return {_mm256_sub_pd(_mm256_mul_pd(a.re,b.re),_mm256_mul_pd(a.im,b.im)),
            _mm256_add_pd(_mm256_mul_pd(a.re,b.im),_mm256_mul_pd(a.im,b.re))};
#endif
}
inline Oscillators4 phases4(const double* radians){
    double re[4],im[4];
    for(int i=0;i<4;++i){re[i]=std::cos(radians[i]);im[i]=std::sin(radians[i]);}
    return {_mm256_loadu_pd(re),_mm256_loadu_pd(im)};
}
template<int Ch> void mixPack(const Voice* voices,int frames,float* out,int first,int stop,int origin=0){
    const double inv=1./frames;
    double initial[4],linear[4],quadratic[4],cubic[4],angles[4];
    __m256d gain[8],difference[8];
    for(int lane=0;lane<4;++lane){
        const auto& p=voices[lane/Ch].path;
        initial[lane]=p.phase[lane%Ch];
        linear[lane]=p.linear*inv;
        quadratic[lane]=(p.quadratic+3.*p.pull[lane%Ch])*inv*inv;
        cubic[lane]=-2.*p.pull[lane%Ch]*inv*inv*inv;
        angles[lane]=6.*cubic[lane];
    }
    const auto third=phases4(angles);
    for(int k=0;k<8;++k){
        float a[4],d[4];
        for(int lane=0;lane<4;++lane){
            const auto& g=voices[lane/Ch].gain;
            a[lane]=g[k][lane%Ch];
            d[lane]=g[k+1][lane%Ch]-a[lane];
        }
        gain[k]=_mm256_cvtps_pd(_mm_loadu_ps(a));
        difference[k]=_mm256_cvtps_pd(_mm_loadu_ps(d));
    }
    for(int start=first;start<stop;start+=64){
        const double t=start;
        double z[4],one[4],two[4];
        for(int lane=0;lane<4;++lane){
            const double b=linear[lane],q=quadratic[lane],r=cubic[lane];
            z[lane]=initial[lane]+t*(b+t*(q+t*r));
            one[lane]=b+(2*t+1)*q+(3*t*t+3*t+1)*r;
            two[lane]=2*q+(6*t+6)*r;
        }
        auto phase=phases4(z),step=phases4(one),second=phases4(two);
        for(int i=start,end=std::min(start+64,stop);i<end;++i){
            const double pos=i*inv*8.;
            const int k=std::min(7,int(pos));
            const auto amp=_mm256_add_pd(gain[k],_mm256_mul_pd(_mm256_set1_pd(pos-k),difference[k]));
            const auto samples=_mm256_cvtpd_ps(_mm256_mul_pd(phase.re,amp));
            if constexpr(Ch==2){
                auto pair=_mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(out+2*(i-origin))));
                pair=_mm_add_ps(pair,samples);
                pair=_mm_add_ps(pair,_mm_movehl_ps(samples,samples));
                _mm_storel_epi64(reinterpret_cast<__m128i*>(out+2*(i-origin)),_mm_castps_si128(pair));
            }else{
                float v[4];_mm_storeu_ps(v,samples);
                out[i-origin]=(((out[i-origin]+v[0])+v[1])+v[2])+v[3];
            }
            phase=advance4(phase,step);step=advance4(step,second);second=advance4(second,third);
        }
    }
}
#endif
template<int Ch> void mixVoices(const Voice* voices,int count,int frames,float* out,int first,int stop,int origin=0){
    int i=0;
#if defined(__AVX2__)
    constexpr int pack=4/Ch;
    for(;i+pack<=count;i+=pack)mixPack<Ch>(voices+i,frames,out,first,stop,origin);
#endif
    for(;i<count;++i)oscillator<Ch,false>(voices[i].path,voices+i,frames,out,first,stop,origin);
}

struct PartialEnvelope {
    int parent=-1;
    double f0=0.,f1=0.,stereoAngle=0.,seconds=0.,attack=-1.,attackWeight=0.;
    bool continues=false,stereoLocked=false,detail=false;
    std::array<double,2> angle{},pull{},amp0{},amp1{};
    double stereoWeight()const{
        if(!stereoLocked)return -1.;
        const double l=amp1[0],r=amp1[1];
        return std::clamp((r-1.5*l)/(std::max(l,r)*.5+1.e-12),0.,1.);
    }
};
// Time reassignment shifts only the rising gain prior of a new track.
template<class Gains> void alignBirth(Gains& prior,const PartialEnvelope& p,double t) {
    if(p.attackWeight<=0. || !p.continues || p.seconds<=0.)return;
    const double shift=std::clamp(.65*p.attackWeight*(p.attack-t-.25*p.seconds),-.0035,.0035);
    if(std::abs(shift)<1.e-7)return;
    const auto measured=prior;
    for(int k=1;k<8;++k){
        const double pos=std::clamp(k-8.*shift/p.seconds,0.,8.);
        const int j=std::min(7,int(pos));
        for(std::size_t c=0;c<prior[k].size();++c)
            prior[k][c]=measured[j][c]+(pos-j)*(measured[j+1][c]-measured[j][c]);
    }
}

inline double aliasGain(double f,int fs) {
    return std::clamp((.5 * fs - f) / (.012 * fs), 0., 1.) * std::clamp(f / 4., 0., 1.);
}

// The assignment already supplies the previous dense slot. Two fixed banks
// carry endpoints across observations, with neither ID hashing nor ownership
// traffic. Newborns have parent -1. Dying voices occupy the trailing slots.
using Phase=std::array<double,2>;
struct Endpoint {Phase source{},output{},gain{};};
template<int Ch,class Curve> Path transport(const Curve& p,double seconds,Warp left,Warp right,
                                const Phase* prior,Phase& next){
    Path voice{};
    const double f0=p.f0*left.pitch,f1=p.f1*right.pitch;
    const double linear=tau*seconds*f0,quadratic=pi*seconds*(f1-f0);
    voice.linear=float(linear);voice.quadratic=float(quadratic);
    for(int c=0;c<Ch;++c) {
        double start=prior?(*prior)[c]:p.angle[c];
        const double pull=p.pull[c]*.5*(left.stretch*left.pitch+right.stretch*right.pitch);
        voice.phase[c]=float(start); voice.pull[c]=float(pull);
        next[c]=wrap(start+linear+quadratic+pull);
    }
    if constexpr(Ch==2)if(p.stereoWeight()>=0.){
        const double correction=wrap(p.stereoAngle-(next[1]-next[0]));
        const double fromRight=p.stereoWeight();
        voice.pull[0]-=float(correction*fromRight);
        voice.pull[1]+=float(correction*(1.-fromRight));
        next[0]=wrap(next[0]-correction*fromRight);
        next[1]=wrap(next[1]+correction*(1.-fromRight));
    }

    return voice;
}

// Nine positions set peak bounds and onset timing. Fit the selected knots on that grid.
template<int Ch> void prepareVoice(const PartialEnvelope& p,int rate,int frames,int out,
                                  double start,Warp left,Warp right,const Endpoint* prev,
                                  Endpoint& next,FitVoice<Ch>& m,bool record,const FormantSpan* formants,double amount){
    const double seconds=double(frames)/rate;
    m.trial=transport<Ch>(p,seconds,{},{},prev?&prev->source:nullptr,next.source);
    if(!record)m.render=transport<Ch>(p,double(out)/rate,left,right,prev?&prev->output:nullptr,next.output);
    m.terminal=!p.continues;
    m.detail=p.detail;
    const double cycles=std::max(.05,.5*(p.f0+p.f1)*seconds/segments);
    m.smooth=(double(frames)/segments)*(.06+.07/std::min(25.,cycles*cycles));
    std::array<std::array<double,Ch>,9> prior{};
    float a0[Ch],da[Ch];
    for(int c=0;c<Ch;++c) {
        a0[c]=float(p.amp0[c]*aliasGain(p.f0,rate));
        da[c]=float(p.amp1[c]*aliasGain(p.f1,rate)-a0[c]);
        m.peak[c]=0.;
    }
    for(int k=0;k<=8;++k){
        const double u=k/8.,hz=p.f0+u*(p.f1-p.f0);
        const double alias=aliasGain(hz,rate);
        if(!record){
            const double shifted=hz*(left.pitch+u*(right.pitch-left.pitch));
            m.taper[k]=aliasGain(shifted,rate);
            if(formants)m.taper[k]*=formants->gain(hz,shifted,u,rate,amount);
        }
        if(k%gainStride==0)m.alias[k/gainStride]=alias;
        for(int c=0;c<Ch;++c){
            const double a=alias>.02?(a0[c]+u*da[c])/alias:p.amp0[c]+u*(p.amp1[c]-p.amp0[c]);
            prior[k][c]=a;
            m.peak[c]=std::max(m.peak[c],a);
            if(k%gainStride==0)m.gain[k/gainStride][c]=a;
        }
    }
    if(!prev)alignBirth(prior,p,start);
    for(int c=0;c<Ch;++c){
        m.gain[0][c]=prev?prev->gain[c]:0.;
        if(m.terminal)m.gain[segments][c]=0.;
        for(int k=0;k<=segments;++k)m.prior[k][c]=prior[gainStride*k][c];
    }
}

template<int Ch> class AmplitudeFit {
    using Column=FitVoice<Ch>;
    using Gains=typename Column::Gains;
    struct Position {double l,r;};
    std::array<int,segments+1> edge{}; // first source sample in each gain interval

    std::vector<Column> columns;
    std::vector<Position> pos;
    std::vector<double> error,mixDirection;
    std::vector<float> bank;
    std::vector<Voice> commands;
    Gains propose(const Column& col) const {
        Gains grad{},delta{};
        for(int k=0;k<segments;++k){
            auto left=grad[k],right=grad[k+1];
            for(int i=edge[k];i<edge[k+1];++i){
                const double l=pos[i].l*col.alias[k],r=pos[i].r*col.alias[k+1];
                for(int c=0;c<Ch;++c){
                    const double v=col.carrier[i*Ch+c]*error[i*Ch+c];
                    left[c]+=l*v;right[c]+=r*v;
                }
            }
            grad[k]=left;grad[k+1]=right;
        }
        // A fraction of one cycle gives weak evidence for rapid gain motion.
        // Regularize changes to the measured envelope more strongly there.
        const double mass=double(pos.size())/segments;
        const double smooth=col.smooth;
        const double prior=mass*.09;
        for(int c=0;c<Ch;++c) {
            if(col.peak[c]<1e-10) continue;
            for(int k=1;k<=segments;++k) {
                const double v=col.gain[k][c]-col.prior[k][c];
                grad[k][c]+=prior*v;
                const double left=col.gain[k-1][c]-col.prior[k-1][c];
                grad[k][c]+=smooth*(v-left);grad[k-1][c]-=smooth*(v-left);
            }
            for(int sweep=0;sweep<4;++sweep) for(int j=1;j<=segments;++j) {
                const int k=(sweep&1)?segments+1-j:j;
                if(k==segments && col.terminal) continue;
                double g=grad[k][c]+(col.cross[k-1][c]-smooth)*delta[k-1][c];
                if(k<segments) g+=(col.cross[k][c]-smooth)*delta[k+1][c];
                const double h=col.diagonal[k][c]+prior+(k<segments?2.:1.)*smooth;
                delta[k][c]=std::clamp(-g/h,-col.gain[k][c],3.*col.peak[c]-col.gain[k][c]);
            }
        }
        return delta;
    }

    void refineBlock(const GainBlockPlan::Group& block,const std::vector<std::size_t>& order){
        std::array<Gains,GainBlockPlan::limit> changes;
        // Small groups share a running error. No worker barrier per group.
        for(int g=0;g<block.count;++g){
            const int j=int(order[block.offset+g]);
            changes[g]=propose(columns[j]);
        }
        std::fill(mixDirection.begin(),mixDirection.end(),0.);
        std::array<double,Ch> linear{},quadratic{},alpha{};
        const double mass=double(pos.size())/segments,prior=mass*.09;
        for(int g=0;g<block.count;++g) {
            const auto j=order[block.offset+g];
            const auto& col=columns[j];const auto& delta=changes[g];
            const double smooth=col.smooth;
            Gains scaled;
            for(int k=0;k<=segments;++k) for(int c=0;c<Ch;++c) {
                scaled[k][c]=col.alias[k]*delta[k][c];
                if(k) {
                    const double v=col.gain[k][c]-col.prior[k][c];
                    const double left=col.gain[k-1][c]-col.prior[k-1][c];
                    const double d=delta[k][c],dd=d-delta[k-1][c];
                    linear[c]+=prior*v*d+smooth*(v-left)*dd;
                    quadratic[c]+=prior*d*d+smooth*dd*dd;
                }
            }
            for(int k=0;k<segments;++k)for(int i=edge[k];i<edge[k+1];++i){
                const auto& b=pos[i];
                for(int c=0;c<Ch;++c){
                    const int q=i*Ch+c;
                    mixDirection[q]+=col.carrier[q]*(b.l*scaled[k][c]+b.r*scaled[k+1][c]);
                }
            }
        }
        for(std::size_t i=0;i<pos.size();++i) for(int c=0;c<Ch;++c) {
            const auto q=i*Ch+c;const double d=mixDirection[q];
            linear[c]+=error[q]*d;quadratic[c]+=d*d;
        }
        for(int c=0;c<Ch;++c) alpha[c]=quadratic[c]>0.?std::clamp(-linear[c]/quadratic[c],0.,1.):0.;
        for(std::size_t i=0;i<pos.size();++i) for(int c=0;c<Ch;++c)
            error[i*Ch+c]+=alpha[c]*mixDirection[i*Ch+c];
        for(int g=0;g<block.count;++g) {
            auto& col=columns[order[block.offset+g]];
            for(int k=1;k<=segments;++k) for(int c=0;c<Ch;++c) col.gain[k][c]+=alpha[c]*changes[g][k][c];
        }
    }

public:
    explicit AmplitudeFit(int n):columns(maxTracks),bank(maxTracks*n*Ch),commands(maxTracks){
        pos.reserve(n);error.reserve(n*Ch);mixDirection.reserve(n*Ch);
    }
    FitVoice<Ch>* voices(){return columns.data();}
    double fitted(int j,int k,int c)const{return columns[j].gain[k][c];}
    void run(const GainBlockPlan& plan,const std::vector<std::size_t>& order,const AudioRing<Ch>& raw,
             I64 start,int frames,int out,Endpoint* next,std::vector<float>& pcm,bool record){
        const int count=int(order.size());
        const int stride=frames*Ch;
        pos.resize(frames);error.resize(stride);mixDirection.resize(stride);
        for(int k=0;k<=segments;++k)edge[k]=(k*frames+segments-1)/segments;
        for(int k=0;k<segments;++k)for(int i=edge[k];i<edge[k+1];++i){
            const double u=double(segments)*i/frames-k;
            pos[i]={1.-u,u};
        }
        // A worker owns a whole carrier and its tridiagonal curvature.
        TickWorkers::ranges(count,8,[&](int a,int b){
            for(int j=a;j<b;++j){
                auto& col=columns[j];
                float* row=bank.data()+j*stride;
                oscillator<Ch,true>(col.trial,nullptr,frames,row,0,frames);
                col.carrier=row;col.diagonal={};col.cross={};
                for(int k=0;k<segments;++k){
                    auto left=col.diagonal[k],right=col.diagonal[k+1],cross=col.cross[k];
                    for(int i=edge[k];i<edge[k+1];++i){
                        const double l=pos[i].l*col.alias[k],r=pos[i].r*col.alias[k+1];
                        for(int c=0;c<Ch;++c){
                            const double power=sq(row[i*Ch+c]);
                            left[c]+=l*l*power;right[c]+=r*r*power;cross[c]+=l*r*power;
                        }
                    }
                    col.diagonal[k]=left;col.diagonal[k+1]=right;col.cross[k]=cross;
                }
            }
        });
        // Time tiles preserve the exact summation order for every sample.
        TickWorkers::ranges(frames,count>=48?64:frames,[&](int a,int b){
            for(int i=a;i<b;++i){
                const auto& sample=raw[start+i];
                for(int c=0;c<Ch;++c)error[i*Ch+c]=-sample[c];
            }
            for(int j=0;j<count;++j){
                const auto& col=columns[j];
                for(int k=0;k<segments;++k){
                    const int begin=std::max(a,edge[k]),end=std::min(b,edge[k+1]);
                    for(int i=begin;i<end;++i){
                        const double l=pos[i].l*col.alias[k],r=pos[i].r*col.alias[k+1];
                        for(int c=0;c<Ch;++c){
                            const int q=i*Ch+c;
                            error[q]+=col.carrier[q]*(l*col.gain[k][c]+r*col.gain[k+1][c]);
                        }
                    }
                }
            }
        });
        // Every oscillator contributes to the trial waveform. Save iterative
        // refinement for foreground voices, then fit the quieter detail in
        // the last sweep, using the same knots and carried endpoint.
        for(int pass=0;pass<fitPasses;++pass){
            for(const auto& block:plan.blocks())
                if(!block.detail || pass==fitPasses-1)refineBlock(block,order);
        }
        if(record){
            for(int j=0;j<count;++j)for(int c=0;c<Ch;++c)next[j].gain[c]=columns[j].gain[segments][c];
            return;
        }
        for(int j=0;j<count;++j){
            const auto& col=columns[j];
            auto& v=commands[j];v.path=col.render;
            for(int c=0;c<Ch;++c){
                next[j].gain[c]=col.gain[segments][c];
                for(int k=0;k<=8;++k)
                    v.gain[k][c]=float(gainAtRenderKnot(col.gain,k,c)*col.taper[k]);
            }
        }
        pcm.assign(out*Ch,0.f);
        TickWorkers::sampleTiles(out,count,[&](int a,int b){
            mixVoices<Ch>(commands.data(),count,out,pcm.data(),a,b);
        });
    }
};

template<int Ch> class Renderer {
    AmplitudeFit<Ch> fit;
    GainBlockPlan plan{maxTracks};
    std::vector<std::size_t> order;
    std::vector<Endpoint> prev,next;
    bool primed=false;
public:
    explicit Renderer(int rate):fit(tickSamples(rate)),prev(maxTracks),next(maxTracks){
        order.reserve(maxTracks);
    }
    const Endpoint* endpoints()const{return prev.data();}
    float fitted(int j,int k,int c)const{return float(fit.fitted(j,k,c));}
    void process(const std::vector<PartialEnvelope>& partials,I64 start,int frames,int out,
                 int rate,const AudioRing<Ch>& raw,Warp left,Warp right,
                 std::vector<float>& pcm,bool record,const FormantSpan* formants=nullptr,double amount=1.){
        const int count=int(partials.size());
        if(!count){pcm.assign(out*Ch,0.f);primed=false;return;}
        auto* input=fit.voices();
        order.resize(count);
        TickWorkers::ranges(count,48,[&](int a,int b){
            for(int j=a;j<b;++j){
                order[j]=j;
                const auto& p=partials[j];
                const Endpoint* last=primed&&p.parent>=0?&prev[p.parent]:nullptr;
                prepareVoice<Ch>(p,rate,frames,out,double(start)/rate,left,right,last,next[j],input[j],record,formants,amount);
            }
        });
        const auto strength=[&](std::size_t j) {
            const auto& peak=input[j].peak;
            return *std::max_element(peak.begin(),peak.end());
        };
        // Break equal-strength ties by voice index.
        std::sort(order.begin(),order.end(),[&](auto a,auto b) {
            const auto x=strength(a),y=strength(b);
            return x==y?a<b:x>y;
        });

        plan.build(input,frames,order);
        fit.run(plan,order,raw,start,frames,out,next.data(),pcm,record);
        prev.swap(next);primed=true;
    }
};

} // namespace sbsms_live
