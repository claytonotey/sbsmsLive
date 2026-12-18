#pragma once
#include "engine.h"
#include "audio_file.h"
#include <iomanip>
#include <iostream>
#include <unordered_map>
#include <unordered_set>

// SBS1, revision 1. Bitpacked predictive SBSMS curve stream, little endian.
// Each block resets the codec predictor, not the source analysis.
namespace sbsms_live::trackcodec {
inline void check(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
inline void put(std::ostream& f,uint64_t v,int n){for(int i=0;i<n;++i)f.put(char(v>>(8*i)));}
inline uint64_t get(std::istream& f,int n){uint64_t v=0;for(int i=0;i<n;++i){int b=f.get();check(b!=EOF,"Truncated SBS header/block");v|=uint64_t(b)<<(8*i);}return v;}
inline uint32_t crc(const std::vector<uint8_t>& b){
    uint32_t c=~0u;for(auto x:b){c^=x;for(int j=0;j<8;++j)c=(c>>1)^(0xedb88320u&uint32_t(0-int(c&1)));}return ~c;
}
struct BitsOut {
    std::vector<uint8_t> bytes;unsigned pos=0;
    void bits(unsigned x,int n){for(int j=0;j<n;++j){if(!pos)bytes.push_back(0);bytes.back()|=((x>>j)&1u)<<pos;pos=(pos+1)&7;}}
    void rice(int x,int k,int width){
        unsigned u=x<0?unsigned(-2*x-1):unsigned(2*x),q=u>>k;
        if(q>=7){bits(0,7);bits(u,width);}
        else{bits(0,q);bits(1,1);bits(u,k);}
    }
};
struct BitsIn {
    const std::vector<uint8_t>& bytes;size_t pos=0;
    unsigned bits(int n){check(pos+size_t(n)<=bytes.size()*8,"Truncated SBS payload");unsigned v=0;for(int j=0;j<n;++j,++pos)v|=unsigned((bytes[pos/8]>>(pos%8))&1)<<j;return v;}
    int rice(int k,int width){
        unsigned q=0;while(q<7&&!bits(1))++q;
        unsigned u=q==7?bits(width):(q<<k)|bits(k);
        return (u&1)?-int((u+1)/2):int(u/2);
    }
    void finish(){check(bytes.size()*8-pos<8,"Extra SBS payload");while(pos<bytes.size()*8)check(bits(1)==0,"Nonzero SBS padding");}
};
struct Header {int rate,ch,gainBits,frequencyBits,phaseBits,knots;I64 frames;};
constexpr int blockTicks=360;
constexpr unsigned maxPayload=64u*1024*1024;
inline void writeHeader(std::ostream& f,const Header& h){
    f.write("SBS1",4);put(f,1,2);put(f,h.rate,4);put(f,h.ch,1);put(f,h.gainBits,1);put(f,h.frequencyBits,1);put(f,h.phaseBits,1);put(f,h.knots,1);put(f,h.frames,8);
}
inline Header readHeader(std::istream& f){
    char magic[4];check(bool(f.read(magic,4))&&std::memcmp(magic,"SBS1",4)==0,"Not an SBS1 file");
    check(get(f,2)==1,"Unsupported SBS version");
    Header h{};h.rate=int(get(f,4));h.ch=int(get(f,1));h.gainBits=int(get(f,1));h.frequencyBits=int(get(f,1));h.phaseBits=int(get(f,1));h.knots=int(get(f,1));auto n=get(f,8);
    check(h.rate>=8000&&h.rate<=192000&&(h.ch==1||h.ch==2)&&h.gainBits>=6&&h.gainBits<=12&&h.frequencyBits>=12&&h.frequencyBits<=18&&h.phaseBits>=2&&h.phaseBits<=5&&h.knots==segments+1&&n<=uint64_t(INT64_MAX/2),"Invalid SBS format or gain-knot configuration");
    h.frames=I64(n);return h;
}
struct Quant {
    Header h;double scale,melMax;int fm,am;
    Quant(Header x,int gainExp):h(x),scale(std::ldexp(1.,gainExp)),melMax(std::log1p(x.rate/1400.)),fm((1<<x.frequencyBits)-1),am((1<<x.gainBits)-1){}
    int fq(double hz)const{return int(std::lround(fm*std::log1p(std::clamp(hz,0.,h.rate*.5)/700.)/melMax));}
    double f(int x)const{return 700.*std::expm1(x*melMax/fm);}
    int aq(double x)const{return int(std::lround(am*std::log1p(4095.*std::clamp(x/scale,0.,1.))/std::log(4096.)));}
    double a(int x)const{return scale*std::expm1(x*std::log(4096.)/am)/4095.;}
    int absolute(double angle,int b)const{return int(std::llround(angle*(1<<b)/tau))&((1<<b)-1);}
    double angle(int x,int b)const{return wrap(x*tau/(1<<b));}
};
struct State {
    int f0=0,f1=0,amp[2]{};
    Phase phase{},ref{};
    bool alive=false;
};
inline int bounded(int x,int high){check(x>=0&&x<=high,"SBS quantizer overflow");return x;}
inline int interp(const Quant& q,int a,int b,int k,int n){return q.aq((q.a(a)*(n-k)+q.a(b)*k)/n);}
inline void gainTree(BitsOut& bits,const Quant& q,const int* a,int* decoded,int l,int r,int tol){
    if(r-l<=1)return;
    bool split=false;
    for(int j=l+1;j<r;++j)if(std::abs(a[j]-interp(q,decoded[l],decoded[r],j-l,r-l))>tol){split=true;break;}
    bits.bits(split,1);
    if(!split){for(int j=l+1;j<r;++j)decoded[j]=interp(q,decoded[l],decoded[r],j-l,r-l);return;}
    int m=(l+r)/2,p=interp(q,decoded[l],decoded[r],m-l,r-l);
    bits.rice(a[m]-p,2,q.h.gainBits+1);decoded[m]=a[m];
    gainTree(bits,q,a,decoded,l,m,tol);gainTree(bits,q,a,decoded,m,r,tol);
}
inline void gainTree(BitsIn& bits,const Quant& q,int* a,int l,int r){
    if(r-l<=1)return;
    if(!bits.bits(1)){for(int j=l+1;j<r;++j)a[j]=interp(q,a[l],a[r],j-l,r-l);return;}
    int m=(l+r)/2;a[m]=bounded(interp(q,a[l],a[r],m-l,r-l)+bits.rice(2,q.h.gainBits+1),q.am);
    gainTree(bits,q,a,l,m);gainTree(bits,q,a,m,r);
}
// Encode a small correction with a fine local quantizer, escaping to a coarse
// absolute circle residual only when the phase prediction is poor.
inline double phasePut(BitsOut& b,const Quant& q,double delta){
    delta=wrap(delta);const int M=1<<q.h.phaseBits;const double step=pi/(2*M);
    int k=int(std::llround(delta/step));
    if(k==0){b.bits(0,1);return 0.;}
    b.bits(1,1);
    if(k>=-M/2&&k<M/2){b.bits(0,1);b.bits(unsigned(k+M/2),q.h.phaseBits);return k*step;}
    b.bits(1,1);int x=q.absolute(delta,7);b.bits(x,7);return q.angle(x,7);
}
inline double phaseGet(BitsIn& b,const Quant& q){
    if(!b.bits(1))return 0.;
    if(b.bits(1))return q.angle(b.bits(7),7);
    const int M=1<<q.h.phaseBits;return (int(b.bits(q.h.phaseBits))-M/2)*pi/(2*M);
}
template<int Ch> void encodeHistory(std::ostream& out,TrackHistory<Ch>& hist,Header h,int tolerance,const std::unordered_set<uint32_t>* keep=nullptr){
    writeHeader(out,h);
    using Slice=typename TrackHistory<Ch>::Slice;
    auto range=hist.bounds();I64 cursor=0;
    std::vector<State> previous,reference;std::vector<Slice> slices;std::vector<int> previousMap;
    auto selected=[&](uint32_t id){return !keep||keep->count(id)!=0;};
    while(cursor<h.frames){
        slices.clear();double maximum=0.;
        for(int j=0;j<blockTicks&&cursor<h.frames;++j){
            Slice s;check(hist.read(cursor,false,range.epoch,s),"Missing fitted source interval");cursor=s.end;
            for(int i=0;i<s.count;++i)if(selected(s[i].id))for(int k=0;k<=segments;++k)for(int c=0;c<Ch;++c)maximum=std::max(maximum,double(s[i].gain[k][c]));
            slices.push_back(s);
        }
        check(std::isfinite(maximum)&&maximum<=std::ldexp(1.,32),"SBS amplitude out of range");
        int exponent=maximum>0.?std::clamp(int(std::ceil(std::log2(maximum))),-20,32):0;
        Quant q(h,exponent);BitsOut b;previous.clear();previousMap.clear();
        for(const auto& s:slices){
            const int n=s.count;const double seconds=double(s.end-s.begin)/h.rate;
            int kept=0;for(int i=0;i<n;++i)if(selected(s[i].id))++kept;
            b.bits(kept,10);std::vector<State> next(kept),refNext(n);std::vector<int> nextMap(n,-1);int lastParent=-1,slot=0;
            for(int i=0;i<n;++i){
                const auto& a=s[i];auto& rv=refNext[i];
                const State* r=a.parent>=0&&a.parent<int(reference.size())?&reference[a.parent]:nullptr;
                Phase refEnd{};auto path=transport<Ch>(a,seconds,{},{},r?&r->ref:nullptr,refEnd);
                rv.ref=refEnd;
                if(!selected(a.id))continue;
                nextMap[i]=slot;auto& v=next[slot++];
                const int parent=a.parent<0||a.parent>=int(previousMap.size())?-1:previousMap[a.parent];
                b.bits(parent>=0,1);
                const State* p=nullptr;
                if(parent>=0){check(parent<int(previous.size())&&previous[parent].alive,"Invalid source parent");b.rice(parent-lastParent-1,1,11);lastParent=parent;p=&previous[parent];}
                b.bits(a.continues,1);v.alive=a.continues;
                v.f0=q.fq(a.f0);v.f1=q.fq(a.f1);
                if(p){b.rice(v.f0-p->f1,1,h.frequencyBits+1);b.rice(v.f1-std::clamp(v.f0+p->f1-p->f0,0,q.fm),2,h.frequencyBits+1);}
                else{b.bits(v.f0,h.frequencyBits);b.rice(v.f1-v.f0,2,h.frequencyBits+1);}
                const double advance=pi*seconds*(q.f(v.f0)+q.f(v.f1));
                for(int c=0;c<Ch;++c){
                    double start;
                    if(p)start=p->phase[c];else{int z=q.absolute(path.phase[c],8);b.bits(z,8);start=q.angle(z,8);}
                    const double correction=phasePut(b,q,refEnd[c]-start-advance);
                    v.phase[c]=wrap(start+advance+correction);
                    int g[segments+1],d[segments+1]{};for(int k=0;k<=segments;++k)g[k]=q.aq(a.gain[k][c]);
                    if(p){b.rice(g[0]-p->amp[c],1,h.gainBits+1);}else b.bits(g[0],h.gainBits);
                    d[0]=g[0];d[segments]=g[segments];
                    b.rice(g[segments]-g[0],2,h.gainBits+1);
                    gainTree(b,q,g,d,0,segments,tolerance);v.amp[c]=g[segments];
                }
            }
            previous.swap(next);reference.swap(refNext);previousMap.swap(nextMap);
        }
        check(b.bytes.size()<=maxPayload,"SBS block too large");
        put(out,slices.size(),2);put(out,exponent+20,1);put(out,b.bytes.size(),4);put(out,crc(b.bytes),4);
        out.write(reinterpret_cast<const char*>(b.bytes.data()),std::streamsize(b.bytes.size()));
        check(bool(out),"Cannot write SBS block");
    }
}
template<int Ch> void decodeHistory(std::istream& in,Header h,TrackHistory<Ch>& hist){
    I64 tick=0,cursor=0;std::vector<State> previous;
    while(cursor<h.frames){
        const auto count=get(in,2);int exponent=int(get(in,1))-20;
        const auto size=get(in,4),checksum=get(in,4);
        check(count>=1&&count<=blockTicks&&exponent>=-20&&exponent<=32&&size<=maxPayload,"Invalid SBS block");
        std::vector<uint8_t> bytes(size);check(bool(in.read(reinterpret_cast<char*>(bytes.data()),std::streamsize(size))),"Truncated SBS block");
        check(crc(bytes)==checksum,"SBS block checksum mismatch");BitsIn b{bytes};Quant q(h,exponent);previous.clear();
        for(unsigned j=0;j<count;++j){
            check(cursor<h.frames,"SBS block exceeds source duration");I64 end=std::min(h.frames,boundary(++tick,h.rate));
            check(end>cursor,"Invalid SBS tick length");double seconds=double(end-cursor)/h.rate;
            int n=int(b.bits(10));check(n<=maxTracks,"Invalid SBS track count");
            std::vector<FittedCurve<Ch>> curves(n);std::vector<State> next(n);std::vector<bool> used(previous.size());int lastParent=-1;
            for(int i=0;i<n;++i){
                auto& a=curves[i];auto& v=next[i];int parent=-1;const State* p=nullptr;
                if(b.bits(1)){parent=lastParent+1+b.rice(1,11);check(parent>=0&&parent<int(previous.size())&&!used[parent]&&previous[parent].alive,"Invalid SBS parent");used[parent]=true;p=&previous[parent];lastParent=parent;}
                a.parent=std::int16_t(parent);a.continues=v.alive=b.bits(1);a.id=0;
                if constexpr(Ch==2){a.weight=-1.;a.stereoAngle=0.;}
                v.f0=bounded(p?p->f1+b.rice(1,h.frequencyBits+1):int(b.bits(h.frequencyBits)),q.fm);
                v.f1=bounded((p?std::clamp(v.f0+p->f1-p->f0,0,q.fm):v.f0)+b.rice(2,h.frequencyBits+1),q.fm);
                a.f0=q.f(v.f0);a.f1=q.f(v.f1);const double advance=pi*seconds*(a.f0+a.f1);
                for(int c=0;c<Ch;++c){
                    a.angle[c]=p?p->phase[c]:q.angle(b.bits(8),8);
                    a.pull[c]=phaseGet(b,q);v.phase[c]=wrap(a.angle[c]+advance+a.pull[c]);
                    int g[segments+1]{};
                    g[0]=bounded(p?p->amp[c]+b.rice(1,h.gainBits+1):int(b.bits(h.gainBits)),q.am);
                    g[segments]=bounded(g[0]+b.rice(2,h.gainBits+1),q.am);
                    gainTree(b,q,g,0,segments);v.amp[c]=g[segments];
                    for(int k=0;k<=segments;++k)a.gain[k][c]=float(q.a(g[k]));
                }
            }
            hist.appendDecoded(cursor,end,curves);cursor=end;previous.swap(next);
        }
        b.finish();
        check(cursor==h.frames||count==blockTicks,"Short nonfinal SBS block");
    }
    check(in.peek()==EOF,"Unexpected trailing SBS data");hist.finish();
}
inline bool isSbs(const std::string& path){
    auto e=std::filesystem::path(path).extension().string();for(auto& c:e)if(c>='A'&&c<='Z')c+=32;return e==".sbs";
}
// Average bitrate control: remove complete low-energy track lifetimes, never
// individual interior frames. Trial encodes count the actual bitstream bytes.
class CountBuffer : public std::streambuf {
public:
    uint64_t size=0;
protected:
    std::streamsize xsputn(const char*,std::streamsize n)override{size+=uint64_t(n);return n;}
    int_type overflow(int_type c)override{if(!traits_type::eq_int_type(c,traits_type::eof()))++size;return traits_type::not_eof(c);}
};
template<int Ch> std::unordered_set<uint32_t> selectTracks(TrackHistory<Ch>& hist,Header h,int tolerance,int kbps){
    struct Stats{double power=0.;uint64_t count=0;};
    std::unordered_map<uint32_t,Stats> stats;
    auto range=hist.bounds();typename TrackHistory<Ch>::Slice s;
    for(I64 t=0;t<h.frames;t=s.end){
        check(hist.read(t,false,range.epoch,s),"Missing source slice");
        for(int i=0;i<s.count;++i){
            const auto& a=s[i];auto& v=stats[a.id];++v.count;
            for(int k=0;k<=segments;++k)for(int c=0;c<Ch;++c)v.power+=sq(double(a.gain[k][c]));
        }
    }
    std::vector<uint32_t> order;order.reserve(stats.size());for(auto& x:stats)order.push_back(x.first);
    std::sort(order.begin(),order.end(),[&](auto a,auto b){
        const auto& x=stats.at(a);const auto& y=stats.at(b);
        double u=x.power/x.count,v=y.power/y.count;
        return u==v?a<b:u>v;
    });
    const double budget=h.frames*double(kbps)*125./h.rate;
    std::unordered_set<uint32_t> best;
    auto trial=[&](size_t n){
        std::unordered_set<uint32_t> keep(order.begin(),order.begin()+n);
        CountBuffer buffer;std::ostream sink(&buffer);encodeHistory(sink,hist,h,tolerance,&keep);
        if(buffer.size<=budget&&keep.size()>best.size())best=std::move(keep);
        return buffer.size;
    };
    // Estimate a useful first trial, then refine using actual payload sizes.
    double estimated=25.+h.frames*450./h.rate;size_t guess=0;
    while(guess<order.size()&&estimated<budget){estimated+=stats.at(order[guess]).count*(Ch==1?5.:9.);++guess;}
    size_t lo=0,hi=order.size();
    if(guess){auto bytes=trial(guess);if(bytes<=budget)lo=guess;else hi=guess-1;}
    for(int j=0;j<8&&lo<hi;++j){
        size_t mid=lo+(hi-lo+1)/2;
        if(trial(mid)<=budget)lo=mid;else hi=mid-1;
    }
    if(lo>best.size())trial(lo);
    std::cerr<<"SBS1 bitrate control: "<<best.size()<<"/"<<order.size()<<" track lifetimes retained (target "<<kbps<<" kbps)\n";
    return best;
}
template<int Ch> void encode(AudioReader& input,const Config& config,const std::string& dest,int gainBits,int frequencyBits,int phaseBits,int tolerance,int bitrate){
    TrackHistory<Ch> history;
    {Engine<float,Ch> engine(input.fs,config,history);std::vector<float> buf;while(auto n=input.read(buf,4096))engine.push(buf.data(),n);engine.finish();}
    Header h{input.fs,Ch,gainBits,frequencyBits,phaseBits,segments+1,input.samplesRead()};
    std::unordered_set<uint32_t> keep;
    if(bitrate>0)keep=selectTracks(history,h,tolerance,bitrate);
    StagedAudioFile staged(dest);{std::ofstream out(staged.workingPath(),std::ios::binary);check(bool(out),"Cannot open SBS destination");encodeHistory(out,history,h,tolerance,bitrate>0?&keep:nullptr);out.close();check(bool(out),"Cannot finalize SBS file");}
    staged.publish();const auto size=std::filesystem::file_size(dest);
    std::cerr<<"SBS1: "<<size<<" bytes, "<<h.frames<<" source frames";
    if(h.frames)std::cerr<<", "<<std::fixed<<std::setprecision(2)<<size*8.*h.rate/h.frames/1000.<<" kbps, "<<h.frames*Ch*2./size<<"x vs PCM16";
    std::cerr<<"\n";
}
template<int Ch> void decode(std::istream& in,Header h,const std::string& dest,Warp warp,double speed){
    auto format=outputFormat(dest);
    if(!format.mux&&std::round(h.frames*static_cast<long double>(warp.stretch))*Ch*4>0xffffffffu-36)
        throw std::runtime_error("Output would exceed the RIFF limit");
    TrackHistory<Ch> hist;decodeHistory(in,h,hist);
    StagedAudioFile staged(dest);{
        AudioWriter output(staged.workingPath(),h.rate,Ch,format);
        TrackPlayer<Ch> player(h.rate);const bool reverse=speed<0;auto range=hist.bounds();
        player.seek(reverse?range.last:range.first);typename TrackHistory<Ch>::Slice slice;
        while(hist.read(player.position(reverse),reverse,range.epoch,slice)){
            if(player.position(reverse)%h.rate==0)player.breakContinuity();
            auto b=player.play(slice,reverse,warp,range.first);
            if(b.frames)output.write(b.data,b.frames);
        }
        output.finish();
    }staged.publish();
}
} // namespace sbsms_live::trackcodec
