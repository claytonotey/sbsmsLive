#pragma once

#include "analysis.h"
#include "synthesis.h"
#include <deque>
#include <memory>
#include <type_traits>

namespace sbsms_live {

// The history contains source-time oscillator curves. Keep frequency and phase
// in double precision so a long-lived track does not drift after a speed change.
// Gains use the same float precision as the final mix, before the output taper.
template<int Ch> struct StereoFit {};
template<> struct StereoFit<2> {
    double stereoAngle,weight;
    double stereoWeight()const{return weight;}
};
template<int Ch> struct FittedCurve : StereoFit<Ch> {
    double f0,f1,angle[Ch],pull[Ch];
    float gain[segments+1][Ch];
    std::uint32_t id;
    std::int16_t parent;
    bool continues;
};

// One producer, independent readers. Each interval is contiguous within one
// page. The index lock publishes a completed range, never a half-written fit.
// The newest live page can grow while a player holds any earlier range in it.
template<int Ch> class TrackHistory {
    using Curve=FittedCurve<Ch>;
    static constexpr int pageSize=4096;
    struct Page {Curve rows[pageSize];};
public:
    struct Slice {
        I64 begin,end;
        std::shared_ptr<const Page> page;
        int offset,count;
        FormantSpan formants;
        const Curve& operator[](int j)const{return page->rows[offset+j];}
    };
    struct Range {I64 first=0,last=0,epoch=0;bool complete=false;};
private:
    const I64 limit; // source samples, zero retains a whole file
    mutable std::mutex mutex;
    Range range;
    std::deque<Slice> index;
    std::shared_ptr<Page> writing,spare;
    int used=0;
public:
    explicit TrackHistory(I64 capacity=0):limit(capacity){
        if(limit<0)throw std::invalid_argument("Negative history capacity");
    }
    void reset(){
        std::lock_guard<std::mutex> lock(mutex);
        index.clear();writing.reset();spare.reset();used=0;
        range=Range{0,0,range.epoch+1,false};
    }
    Range bounds()const{std::lock_guard<std::mutex> lock(mutex);return range;}
    bool read(I64 cursor,bool backwards,I64 epoch,Slice& result)const{
        std::lock_guard<std::mutex> lock(mutex);
        const I64 t=cursor-(backwards?1:0);
        if(epoch!=range.epoch || t<range.first || t>=range.last)return false;
        const auto it=std::lower_bound(index.begin(),index.end(),t,
            [](const Slice& a,I64 x){return a.end<=x;});
        if(it==index.end()||t<it->begin)throw std::logic_error("Gap in track history");
        result=*it;
        return true;
    }
    void append(I64 begin,I64 end,const std::vector<PartialEnvelope>& voices,
                const Tracks& left,const Tracks& right,const Renderer<Ch>& fit,const FormantSpan& formants={}){
        const int n=int(voices.size());
        if(!writing || used+n>pageSize){
            if(spare)writing=std::move(spare);
            else writing.reset(new Page);
            used=0;
        }
        for(int j=0;j<n;++j){
            const auto& p=voices[j];
            const auto& t=p.continues?right[j]:left[p.parent];
            auto& a=writing->rows[used+j];
            a.f0=p.f0;a.f1=p.f1;a.parent=std::int16_t(p.parent);
            a.id=std::uint32_t(t.id);a.continues=p.continues;
            if constexpr(Ch==2){a.stereoAngle=p.stereoAngle;a.weight=p.stereoWeight();}
            for(int c=0;c<Ch;++c){
                a.angle[c]=p.angle[c];a.pull[c]=p.pull[c];
                for(int k=0;k<=segments;++k)a.gain[k][c]=fit.fitted(j,k,c);
            }
        }
        std::lock_guard<std::mutex> lock(mutex);
        if(begin!=range.last || end<=begin || range.complete)throw std::logic_error("Track history out of order");
        index.push_back({begin,end,writing,used,n,formants});used+=n;range.last=end;
        if(limit>0){
            range.first=std::max<I64>(0,end-limit);
            while(!index.empty() && index.front().end<=range.first){
                auto& page=index.front().page;
                // A reader pinning an expired page owns it until its mix is complete.
                if(!spare && page.use_count()==1)spare=std::const_pointer_cast<Page>(page);
                index.pop_front();
            }
        }
    }
    // Codec input uses the same immutable page layout as fitted analysis.
    void appendDecoded(I64 begin,I64 end,const std::vector<Curve>& curves){
        const int n=int(curves.size());
        if(n>maxTracks || n<0)throw std::runtime_error("Invalid decoded track count");
        if(!writing || used+n>pageSize){writing=std::make_shared<Page>();used=0;}
        std::copy(curves.begin(),curves.end(),writing->rows+used);
        std::lock_guard<std::mutex> lock(mutex);
        if(begin!=range.last || end<=begin || range.complete)throw std::logic_error("Decoded history out of order");
        index.push_back({begin,end,writing,used,n,{}});used+=n;range.last=end;
    }
    void finish(){std::lock_guard<std::mutex> lock(mutex);range.complete=true;}
};

template<class Sample,int Ch> class Engine {
    static_assert(std::is_floating_point_v<Sample> && (Ch==1||Ch==2),"Use float/double mono or stereo");
public:
    using Sink=std::function<void(const Sample*,std::size_t)>;
    // Track and fitted endpoint arrays share the same dense slots and expire on return.
    using Observer=std::function<void(I64,I64,double,const Tracks&,const Endpoint*)>;
private:
    int fs;
    Automation warp;
    Sink sink;
    Observer inspectFrame;
    TrackHistory<Ch>* history=nullptr;
    AudioRing<Ch> raw;
    TickWorkers workers;
    AnalysisBank<Ch> analysis;
    MelTracker tracker;
    std::unique_ptr<PairFit<Ch>> pairFit;
    RecentInputRms<Ch> levels;

    Renderer<Ch> renderer;
    std::vector<PartialEnvelope> voices;
    std::vector<float> pcm;
    std::vector<Sample> packet;
    static constexpr int pendingCount=delayTicks-windowLookaheadTicks+1;
    std::unique_ptr<AnalysisPacket[]> pending{new AnalysisPacket[pendingCount]};
    Tracks before,after;
    I64 received=0,tick=0,committed=0,packetNumber=0,generated=0,lastObservation=-1;
    long double targetFrames=0;
    bool closed=false;
    double formantAmount=0.;
    FormantSpan envelope;

    static void validateWarp(const Warp& w) {
        if(!(w.stretch>=1./maxSpeed && w.stretch<=maxStretch && w.pitch>=minPitchRatio && w.pitch<=maxPitchRatio))
            throw std::invalid_argument("Stretch range is 0.125 to 128 and pitch range is 0.0625 to 16");
    }
    void emit(const float* signal,std::size_t size) {
        std::size_t offset=0;
        while(offset<size){
            const std::size_t count=Ch*std::size_t(boundary(packetNumber+1,fs)-boundary(packetNumber,fs));
            if constexpr(std::is_same_v<Sample,float>){
                if(packet.empty() && size-offset>=count){
                    sink(signal+offset,count/Ch);
                    ++packetNumber;offset+=count;
                    continue;
                }
            }
            const auto n=std::min(count-packet.size(),size-offset);
            packet.insert(packet.end(),signal+offset,signal+offset+n);
            offset+=n;
            if(packet.size()==count){
                sink(packet.data(),count/Ch);++packetNumber;packet.clear();
            }
        }
    }
    // Only peak assignment writes identity. Fitted gains stay separate from matching.
    void observe(I64 number){
        auto& block=pending[number%pendingCount];
        const I64 stamp=boundary(number,fs);
        if(block.stamp!=stamp || lastObservation>=stamp)
            throw std::logic_error("Missing or nonmonotonic tracking observation");
        if(analysis.measuresFormants()){
            const auto& measured=block.formants;
            if(lastObservation<0)envelope.left=envelope.right=measured;
            else{
                envelope.left=envelope.right;
                const double follow=-std::expm1(-double(stamp-lastObservation)/(.012*fs));
                for(int i=0;i<FormantEnvelope::points;++i)
                    envelope.right.level[i]=std::uint8_t(std::lround(envelope.left.level[i]+follow*(int(measured.level[i])-envelope.left.level[i])));
            }
        }
        lastObservation=stamp;
        const I64 confirmation=number+bassConfirmationTicks;
        const PeakList* next=nullptr;
        if(boundary(confirmation,fs)<received){
            const auto& future=pending[confirmation%pendingCount];
            if(future.stamp!=boundary(confirmation,fs))throw std::logic_error("Missing bass confirmation");
            next=&future.peaks;
        }
        tracker.assign<Ch>(before,after,block.peaks,next,double(stamp)/fs,pairFit.get(),raw,stamp,received);
        TickWorkers::ranges(after.size(),32,[&](int a,int b){
            for(int i=a;i<b;++i)if(tracker.match[i]>=0)analysis.measure(after[i],block,tracker.match[i]);
        });
    }
    void append(int parent,const Track* b,double l,double r){
        const Track* a=parent<0?nullptr:&before[parent];
        const Track& left=a?*a:*b;
        const Track& right=b?*b:*a;
        auto& p=voices.emplace_back();
        p.parent=parent;p.seconds=r-l;p.continues=bool(b);
        p.detail=left.detail && right.detail;
        p.f0=std::clamp(left.frequency(l),0.,.5*fs);
        p.f1=std::clamp(right.frequency(r),0.,.5*fs);
        const double advance=pi*p.seconds*(p.f0+p.f1);
        for(int c=0;c<Ch;++c) {
            p.angle[c]=left.angle(c,l);
            p.pull[c]=wrap(right.angle(c,r)-p.angle[c]-advance);
            p.amp0[c]=a?a->amp[c]:0.;p.amp1[c]=b?b->amp[c]:0.;
        }
        if(b&&!a){p.attack=b->attack;p.attackWeight=b->attackWeight;}
        if constexpr(Ch==2){
            p.stereoLocked=b&&b->amp[0]>.0001&&b->amp[1]>.0001;
            if(p.stereoLocked)p.stereoAngle=b->phase[1]-b->phase[0];
        }
    }
    void render(I64 end,bool tail) {
        if(end<=committed)throw std::logic_error("Empty synthesis interval");
        const double l=double(committed)/fs,r=double(end)/fs;
        const int ni=int(end-committed);
        Warp w0,w1;
        int no=0;
        if(!history){
            w0=warp(l);w1=warp(r);validateWarp(w0);validateWarp(w1);
            targetFrames+=static_cast<long double>(ni)*(.5L*(w0.stretch+w1.stretch));
            no=int(std::llround(targetFrames)-generated);
        }
        voices.clear();
        if(tail){after.clear();tracker.linked.fill(false);}
        for(std::size_t i=0;i<after.size();++i){
            const int j=tracker.parent[i];
            append(j,&after[i],l,r);
        }
        for(std::size_t i=0;i<before.size();++i)if(!tracker.linked[i])append(int(i),nullptr,l,r);
        if(int(voices.size())>maxTracks)throw std::logic_error("Voice capacity exceeded");

        if(tail)envelope.left=envelope.right;
        const auto* formants=formantAmount>0. && !history && (w0.pitch!=1. || w1.pitch!=1.)?&envelope:nullptr;
        renderer.process(voices,committed,ni,no,fs,raw,w0,w1,pcm,history!=nullptr,formants,formantAmount);
        if(history)history->append(committed,end,voices,before,after,renderer,envelope);
        if(inspectFrame)inspectFrame(end,generated+no,w1.pitch,after,renderer.endpoints());
        before.swap(after);
        committed=end;generated+=no;
        if(no)emit(pcm.data(),std::size_t(no)*Ch);
    }
    void processTick(){
        TickWorkers::Binding current(&workers);
        ++tick;
        if(tick>=windowLookaheadTicks){
            const I64 number=tick-windowLookaheadTicks,stamp=boundary(number,fs);
            if(stamp<received){
                const double rms=levels.advance(raw,std::min(received,boundary(number+1,fs)));
                const double floor=std::max(std::pow(10.,-59./10.),2.e-6*sq(rms));
                analysis.analyze(pending[number%pendingCount],raw,stamp,floor);
            }
        }
        if(tick>=delayTicks && committed<received){
            const I64 number=tick-delayTicks;
            if(number==0){observe(0);before.swap(after);}
            const I64 end=std::min(received,boundary(number+1,fs));
            const bool tail=end==received;
            if(!tail)observe(number+1);
            render(end,tail);
        }
    }
    void padTick(){
        const auto end=boundary(tick+1,fs);
        while(raw.next()<end)raw.push({});
        processTick();
    }

public:
    Engine(int sampleRate,const Config& c,Automation automation,Sink output)
        :fs(sampleRate),warp(std::move(automation)),sink(std::move(output)),
         raw(sourceHistorySize(fs)),analysis(fs,c.mapping),
         levels(fs),renderer(fs){
        if(!sink||!warp)throw std::invalid_argument("Engine requires control and output callbacks");
        if(jointTracking(c.mapping))pairFit=std::make_unique<PairFit<Ch>>(fs);
        formantAmount=c.formants;
        if(!(formantAmount>=0. && formantAmount<=1.))throw std::invalid_argument("Formant amount must be 0 to 1");
        if(formantAmount>0.)analysis.enableFormants();
        if(c.threads<1||c.threads>16)throw std::invalid_argument("Use 1 to 16 threads");
        (void)roots();
        for(int j=0;j<pendingCount;++j)
            pending[j].bank.resize(analysis.bankSize());
        before.reserve(maxTracks);after.reserve(maxTracks);
        voices.reserve(maxTracks);
        packet.reserve(tickSamples(fs)*Ch);pcm.reserve((8*tickSamples(fs)+1)*Ch);
        workers.start(c.threads);
    }
    // Recording is source-clock only. A seek or direction change never reaches this engine.
    Engine(int rate,const Config& config,TrackHistory<Ch>& store)
        :Engine(rate,config,[](double){return Warp{};},[](const Sample*,std::size_t){}){
        history=&store;analysis.enableFormants();
    }
    // Spectrum views are in increasing source-sample time and expire when the callback returns.
    void observeSpectrum(SpectrumObserver observer){analysis.observeSpectrum(std::move(observer));}
    void observeFrames(Observer observer){inspectFrame=std::move(observer);}
    void push(const Sample* interleaved, std::size_t frames) {
        if (closed) throw std::logic_error("Input after finish");
        if (frames && !interleaved) throw std::invalid_argument("Null audio");
        while (frames) {
            const auto n = std::min(frames, std::size_t(boundary(tick + 1, fs) - raw.next()));
            for (std::size_t i = 0; i < n; ++i) {
                std::array<float, Ch> x{};
                for (int c = 0; c < Ch; ++c) {
                    float v = float(*interleaved++);
                    x[c] = std::isfinite(v) ? v : 0.f;
                }
                raw.push(x);
            }
            frames -= n;
            received += I64(n);
            if (raw.next() == boundary(tick + 1, fs)) processTick();
        }
    }
    void finish() {
        if (closed) return;
        while (committed < received) padTick();
        if (!packet.empty()) {
            sink(packet.data(), packet.size() / Ch);
            packet.clear();
        }
        if(history)history->finish();
        closed = true;
    }
    I64 committedFrames() const { return committed; }
    I64 outputFrames() const { return generated; }
};

// Replay owns its clock and two phase banks. At an interval's left edge the
// address is the track's parent slot. At its right edge the address is j.
// Reversing simply exchanges which side we read and which side we publish.
template<int Ch> class TrackPlayer {
    using Slice=typename TrackHistory<Ch>::Slice;
    using Curve=FittedCurve<Ch>;
    const int rate;
    std::vector<Phase> previous,next;
    std::vector<float> mix,transition;
    std::vector<Voice> commands;
    double amount=0.,targetAmount=0.;
    int ramp=0;
    bool amountKnown=false;
    double cursor=0.;
    I64 generated=0;
    long double target=0.;
    Warp last{};
    bool continuous=false;
    struct Packet {
        I64 begin=0,end=0,dest=0;
        double start=0.;
        int full=0,lead=0,count=0,used=0;
        bool reverse=false;
        Warp request{},left{},right{};
        int boundary()const{return reverse?full-lead-used:lead+used;}
        bool pending()const{return used<count;}
    } packet;
    static double phaseAt(const Path& v,int c,double u){
        return v.phase[c]+u*(v.linear+u*(v.quadratic+(3.-2.*u)*v.pull[c]));
    }
    // Solve the same forward cubic from its right endpoint. Reversing the
    // synthesized frames afterwards also gets the half-open sample grid right.
    static Path backward(const Curve& p,double inputSeconds,double seconds,Warp l,Warp r,
                         const Phase* prior,Phase& left){
        Path v{};
        const double f0=p.f0*l.pitch,f1=p.f1*r.pitch;
        const double linear=tau*seconds*f0,quadratic=pi*seconds*(f1-f0);
        v.linear=float(linear);v.quadratic=float(quadratic);
        for(int c=0;c<Ch;++c){
            const double end=prior?(*prior)[c]:wrap(p.angle[c]+pi*inputSeconds*(p.f0+p.f1)+p.pull[c]);
            const double pull=p.pull[c]*.5*(l.stretch*l.pitch+r.stretch*r.pitch);
            left[c]=wrap(end-linear-quadratic-pull);
            v.pull[c]=float(pull);
        }
        if constexpr(Ch==2)if(p.weight>=0.){
            const double correction=wrap((p.angle[1]-p.angle[0])-(left[1]-left[0]));
            left[0]=wrap(left[0]-correction*p.weight);
            left[1]=wrap(left[1]+correction*(1.-p.weight));
            v.pull[0]+=float(correction*p.weight);
            v.pull[1]-=float(correction*(1.-p.weight));
        }
        for(int c=0;c<Ch;++c)v.phase[c]=float(left[c]);
        return v;
    }
public:
    struct AudioBlock {const float* data;int frames;I64 source;double pitch;};
    explicit TrackPlayer(int fs):rate(fs),previous(maxTracks),next(maxTracks),commands(maxTracks){
        if(rate<8000 || rate>192000)throw std::invalid_argument("Use 8000–192000 Hz");
        mix.reserve((8*tickSamples(rate)+3)*Ch);transition.reserve(std::size_t(rate/250+1)*Ch);
    }
    I64 position(bool reverse)const{return I64(reverse?std::ceil(cursor):std::floor(cursor));}
    I64 position()const{return position(packet.reverse);}
    void breakContinuity(){continuous=false;}
    void seek(I64 sample){
        if(sample<0)throw std::invalid_argument("Negative source position");
        cursor=double(sample);continuous=false;amountKnown=false;target=0;generated=0;packet={};
    }
    void wrapTo(I64 sample){
        // Carry fractional output frames so even a sub-frame loop keeps time.
        const long double remainder=target-generated;
        seek(sample);
        target=remainder;
    }
private:
    void setGains(const Slice& s,int j,double strength){
        const Curve& a=s[j];Voice& v=commands[j];
        for(int k=0;k<=8;++k){
            const double t=k/8.,f=a.f0+t*(a.f1-a.f0);
            const double shifted=f*(packet.left.pitch+t*(packet.right.pitch-packet.left.pitch));
            double taper=aliasGain(shifted,rate);
            if(strength>0. && f!=shifted)taper*=s.formants.gain(f,shifted,t,rate,strength);
            for(int c=0;c<Ch;++c)v.gain[k][c]=float(gainAtRenderKnot(a.gain,k,c)*taper);
        }
    }
    void prepare(const Slice& s,bool reverse,Warp desired,I64 dest,bool interactive){
        const int frames=int(s.end-s.begin);
        const double length=reverse?cursor-dest:dest-cursor;
        if(length<=0 || cursor<s.begin || cursor>s.end || frames>tickSamples(rate))throw std::logic_error("Cursor outside fitted interval");
        if(!(desired.pitch>=minPitchRatio && desired.pitch<=maxPitchRatio && desired.stretch>=1./maxSpeed && desired.stretch<=maxStretch))
            throw std::invalid_argument("Invalid playback control");
        const bool rephase=packet.pending() && packet.begin==s.begin && packet.end==s.end;
        const double oldU=rephase?double(packet.boundary())/packet.full:0.;
        if(packet.pending()){continuous=false;target=generated;}
        if(!continuous)last=desired;
        constexpr double warpRampSeconds=1./120.;
        const double u=std::min(1.,double(length)/(warpRampSeconds*rate));
        if(interactive)last.stretch=desired.stretch;
        const Warp w{last.stretch+u*(desired.stretch-last.stretch),last.pitch+u*(desired.pitch-last.pitch)};
        const Warp l=reverse?w:last,r=reverse?last:w;
        const long double stretch=.5L*(l.stretch+r.stretch);
        target+=length*stretch;
        const int count=int(std::llround(target)-generated);
        const int lead=int(std::llround((reverse?s.end-cursor:cursor-s.begin)*stretch));
        const int tail=int(std::llround((reverse?dest-s.begin:s.end-dest)*stretch));
        const int out=lead+count+tail;
        packet={s.begin,s.end,dest,cursor,out,lead,count,0,reverse,desired,l,r};
        const double newU=out?double(packet.boundary())/out:0.;
        for(int j=0;j<s.count;++j){
            const Curve& a=s[j];
            const int slot=reverse?(a.continues?j:-1):a.parent;
            const Phase* prior=continuous && slot>=0?&previous[slot]:nullptr;
            const int write=reverse?a.parent:j;
            Phase unused{};
            Phase& phase=write>=0?next[write]:unused;
            Voice& v=commands[j];
            Phase anchor{};
            if(rephase)for(int c=0;c<Ch;++c)anchor[c]=phaseAt(v.path,c,oldU);
            v.path=reverse?backward(a,double(frames)/rate,double(out)/rate,l,r,prior,phase)
                          :transport<Ch>(a,double(out)/rate,l,r,prior,phase);
            if(rephase)for(int c=0;c<Ch;++c){
                const double shift=wrap(anchor[c]-phaseAt(v.path,c,newU));
                v.path.phase[c]=float(wrap(v.path.phase[c]+shift));
                phase[c]=wrap(phase[c]+shift);
            }
            setGains(s,j,amount);
        }
    }
public:
    // A stretched source tick can span many device blocks. Render only the next device
    // block so a rate, direction or pitch change can take effect within it.
    AudioBlock play(const Slice& s,bool reverse,Warp desired,I64 oldest=0,int blockLimit=0,double preserve=0.,
                    I64 newest=std::numeric_limits<I64>::max()){
        if(!(preserve>=0. && preserve<=1.))throw std::invalid_argument("Formant amount must be 0 to 1");
        if(!amountKnown){targetAmount=amount=preserve;ramp=0;amountKnown=true;}
        if(preserve!=targetAmount){targetAmount=preserve;ramp=rate/250;}
        const I64 dest=reverse?std::max(s.begin,oldest):std::min(s.end,newest);
        if(!packet.pending() || packet.reverse!=reverse || packet.dest!=dest ||
           packet.request.stretch!=desired.stretch || packet.request.pitch!=desired.pitch)
            prepare(s,reverse,desired,dest,blockLimit>0);
        const int remaining=packet.count-packet.used;
        const int n=blockLimit>0?std::min(blockLimit,remaining):remaining;
        const int first=packet.boundary()-(reverse?n:0);
        // A knob change only updates gains. Crossfade the same oscillator paths
        // over four output milliseconds, even in a very slow or reverse packet.
        const int m=std::min(n,ramp);
        if(m){
            transition.assign(m*Ch,0.f);
            const int begin=reverse?first+n-m:first;
            mixVoices<Ch>(commands.data(),s.count,packet.full,transition.data(),begin,begin+m,begin);
            amount=m==ramp?targetAmount:amount+(targetAmount-amount)*m/ramp;
            ramp-=m;
            for(int j=0;j<s.count;++j)setGains(s,j,amount);
        }
        mix.assign(n*Ch,0.f);
        if(n)mixVoices<Ch>(commands.data(),s.count,packet.full,mix.data(),first,first+n,first);
        if(reverse)for(int i=0;i<n/2;++i)for(int c=0;c<Ch;++c)
            std::swap(mix[i*Ch+c],mix[(n-1-i)*Ch+c]);
        if(m)for(int i=0;i<m;++i){
            const float u=float(i+1)/m;
            for(int c=0;c<Ch;++c){
                const float old=transition[(reverse?m-1-i:i)*Ch+c];
                mix[i*Ch+c]=old+u*(mix[i*Ch+c]-old);
            }
        }
        packet.used+=n;generated+=n;
        if(packet.pending())cursor=packet.start+(packet.dest-packet.start)*packet.used/packet.count;
        else{cursor=double(dest);previous.swap(next);continuous=true;last=reverse?packet.left:packet.right;}
        return {n?mix.data():nullptr,n,position(reverse),reverse?packet.left.pitch:packet.right.pitch};
    }
};

} // namespace sbsms_live
