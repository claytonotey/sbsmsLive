#include "audio_file.h"
#include "engine.h"
#include "display.h"
#include "overlays.h"
#include <iostream>
#ifdef SBSMS_PULSE
#include "monitor.h"
#endif

namespace sbsms_live::player {

// Batch device I/O in roughly 8 ms blocks, including the 4 ms scrub crossfade.
constexpr int audioBlockFrames(int fs){return (fs+119)/120;}

struct Audio {
    SDL_AudioDeviceID device{};
    ~Audio() { if (device) SDL_CloseAudioDevice(device); }
};
struct SDLSession {
    SDLSession() { checkSDL(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) == 0); }
    ~SDLSession() { SDL_Quit(); }
};
std::vector<std::string> inputNames() {
    std::vector<std::string> names{""};
    const int count=SDL_GetNumAudioDevices(1);
    for(int i=0;i<count;++i) {
        const char* name=SDL_GetAudioDeviceName(i,1);
        if(name && *name && std::find(names.begin(),names.end(),name)==names.end()) names.emplace_back(name);
    }
    return names;
}
std::string inputLabel(const std::string& name,bool loopback) {
    if(!name.empty())return name;
    return loopback?"System output (loopback)":"System default";
}

// Only explicit named inputs use SDL recording in feedback mode. The first
// picker entry always re-queries the monitor, even after a sink change.
class Capture {
    using Clock=std::chrono::steady_clock;
    Audio input;
    SDL_AudioSpec spec{};
    std::string current;
    bool initial=true;
    const bool loopback;
#ifdef SBSMS_PULSE
    const std::string sink;
    std::unique_ptr<OutputMonitor> monitor;
    Clock::time_point opened;
    bool detected=false,reported=false;

    void report(DisplayState& state,const std::string& message){
        const auto text=message+"  |  "+monitor->name();
        std::cerr<<"sbsms --fb: "<<text<<'\n';
        std::lock_guard<std::mutex> lock(state.mutex);
        state.inputStatus=text;
    }
#endif
    void closeInput(){
        if(input.device)SDL_CloseAudioDevice(std::exchange(input.device,0));
    }
public:
    Capture(int rate,const Options& options):loopback(options.outputLoopback)
#ifdef SBSMS_PULSE
        ,sink(options.feedbackSink)
#endif
    {
        spec.freq=rate;spec.format=AUDIO_F32SYS;spec.channels=2;spec.samples=256;
    }
    bool poll(DisplayState& state){
        std::string name;
        bool restart=initial;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if(state.selectInput){
                restart=true;name=state.requestedInput;state.selectInput=false;
            }
        }
#ifdef SBSMS_PULSE
        if(restart && loopback && name.empty()){
            // Leave an existing working device intact until its replacement is ready.
            try{
                auto next=std::make_unique<OutputMonitor>(spec.freq,sink);
                closeInput();
                monitor=std::move(next);
                current.clear();initial=false;
                opened=Clock::now();detected=reported=false;
                report(state,"Monitoring");
                return true;
            }catch(const std::exception& e){
                const std::string msg=std::string("Cannot open output monitor. ")+e.what();
                if(initial)throw std::runtime_error("--fb: "+msg);
                std::cerr<<"sbsms --fb: "<<msg<<'\n';
                std::lock_guard<std::mutex> lock(state.mutex);
                state.inputStatus=msg+"  |  I to retry";
                return false;
            }
        }
#endif
        bool changed=false;
        if(restart && (initial || !input.device || name!=current)) {
            auto open=[&](const std::string& n){
                return SDL_OpenAudioDevice(n.empty()?nullptr:n.c_str(),1,&spec,nullptr,0);
            };
            const bool previous=input.device!=0;
            closeInput();
            input.device=open(name);
            std::string notice;
            if(input.device){
#ifdef SBSMS_PULSE
                monitor.reset();
#endif
                current=name;changed=true;
            }else{
                notice="  Cannot open "+inputLabel(name,loopback)+" ("+SDL_GetError()+")";
                std::cerr<<"sbsms:"<<notice<<'\n';
                if(previous)input.device=open(current);
            }
            initial=false;
            if(input.device)SDL_PauseAudioDevice(input.device,0);
            std::string status=input.device?inputLabel(current,loopback):"No capture, press I";
#ifdef SBSMS_PULSE
            if(monitor)status=monitor->name();
#endif
            std::lock_guard<std::mutex> lock(state.mutex);
            state.inputStatus=status+notice;
        }
        if(input.device && SDL_GetAudioDeviceStatus(input.device)==SDL_AUDIO_STOPPED){
            closeInput();
            std::lock_guard<std::mutex> lock(state.mutex);
            state.inputStatus="Disconnected, press I";
        }
        return changed;
    }
    std::size_t read(float* data,std::size_t floats,DisplayState& state,Controls& control){
#ifdef SBSMS_PULSE
        if(monitor){
            try {
                const auto n=monitor->read(data,floats);
                if(!detected){
                    detected=std::any_of(data,data+2*n,[](float x){return std::abs(x)>1e-6f;});
                    if(detected)report(state,"Signal detected");
                    else if(!reported && Clock::now()-opened>std::chrono::seconds(3)){
                        reported=true;
                        report(state,"Waiting for audio. Check the playing app's output");
                    }
                }
                return n;
            }catch(const std::exception& e){
                control.outputGain=0.;
                monitor.reset();
                const std::string msg=std::string(e.what())+"  |  I then Enter to reconnect";
                std::cerr<<"sbsms --fb: "<<msg<<'\n';
                std::lock_guard<std::mutex> lock(state.mutex);
                state.inputStatus=msg;
                return 0;
            }
        }
#else
        (void)state;(void)control;
#endif
        return input.device?SDL_DequeueAudio(input.device,data,Uint32(floats*sizeof(float)))/(2*sizeof(float)):0;
    }
};

// Display observations share the same source-sample clock as TrackHistory.
// Keep half-dB levels so archived pixels can be recolored without a transform.
template<int Ch> class SourceDisplay {
    struct Row {int first,end,center;float fraction;};
    int rate;
    I64 start=0,tick=1,next,limit;
    const double top,rowScale;
    DisplayState& state;
    std::array<Row,bins> rows;
    MelSpectrum peak{};
    HarmonicDetector detector;

    void publish(I64 end){
        SpectrumColumn column{start,end,{}};
        for(int y=0;y<bins;++y){
            const auto& r=rows[y];
            const float a=peak[r.center],b=peak[r.center+1];
            float level=a+r.fraction*(b-a);
            for(int k=r.first;k<r.end;++k)level=std::max(level,peak[k]);
            column.levels[y]=powerCode(level);
        }
        peak.fill(0.f);
        start=end;
        std::lock_guard<std::mutex> lock(state.mutex);
        if(limit)while(!state.pending.empty() && state.pending.front().end<=end-limit)state.pending.pop_front();
        state.pending.push_back(std::move(column));
    }
public:
    SourceDisplay(int fs,I64 retained,DisplayState& ui,Engine<float,Ch>& engine):
        rate(fs),next(boundary(1,fs,displayHz)),limit(retained),top(std::min(20000.,.49*fs)),
        rowScale(1./std::log(top/10.)),state(ui){
        const MelAxis axis(fs);
        auto cell=[&](double y){
            const double fraction=std::clamp(1.-y/(bins-1),0.,1.);
            return axis.cell(10.*std::pow(top/10.,fraction));
        };
        for(int y=0;y<bins;++y){
            const double middle=cell(y);
            const int k=std::min(int(middle),melSize-2);
            rows[y]={int(std::ceil(cell(y+.5))),int(std::floor(cell(y-.5)))+1,k,float(middle-k)};
        }
        engine.observeSpectrum([this](I64 stamp,const MelSpectrum& power){
            while(stamp>=next){publish(next);next=boundary(++tick,rate,displayHz);}
            for(int i=0;i<melSize;++i)peak[i]=std::max(peak[i],power[i]);
        });
        engine.observeFrames([this](I64 t,I64,double,const Tracks& tracks,const Endpoint* fitted){
            PartialFrame f{t,{}};
            f.harmony=detector.observe(t,rate,tracks,[&](std::size_t j){
                double power=0.;for(int c=0;c<Ch;++c)power+=sq(fitted[j].gain[c]);
                return std::sqrt(power/Ch);
            });
            f.points.reserve(tracks.size());
            for(std::size_t j=0;j<tracks.size();++j){
                const auto& tr=tracks[j];
                if(tr.hits<2)continue;
                const double hz=tr.frequency(double(t)/rate);
                if(hz<10. || hz>top)continue;
                double power=0.;
                for(int c=0;c<Ch;++c)power+=sq(fitted[j].gain[c]);
                f.points.push_back({std::uint32_t(tr.id),float(1.-std::log(hz/10.)*rowScale),powerCode(power/Ch)});
            }
            std::sort(f.points.begin(),f.points.end(),[](const auto& a,const auto& b){return a.id<b.id;});
            std::lock_guard<std::mutex> lock(state.mutex);
            if(limit)while(state.partials.size()>1 && state.partials[1].sample<=t-limit)state.partials.pop_front();
            state.partials.push_back(std::move(f));
        });
    }
    void finish(I64 end){if(end>start)publish(end);}
};

// Only the input producer can invalidate a source epoch. A transport request
// has no path back to the analyzer, its measurements or the file decoder.
template<int Ch> void analyze(const Options& o,AudioReader* file,TrackHistory<Ch>& history,
                              Controls& control,DisplayState& state){
    const int rate=file?file->fs:o.fs;
    std::vector<float> data(Ch*audioBlockFrames(rate));
    std::unique_ptr<Capture> capture;
    if(!file){capture=std::make_unique<Capture>(rate,o);capture->poll(state);}
    while(!control.stop){
        Engine<float,Ch> engine(rate,o.config,history);
        SourceDisplay<Ch> display(rate,file?0:I64(rate)*o.historySeconds,state,engine);
        while(!control.stop){
            if(capture && capture->poll(state)){
                if(o.outputLoopback)control.outputGain=0.;
                else control.muted=true;
                control.speed=std::abs(control.speed.load());
                history.reset();
                const auto epoch=history.bounds().epoch;
                std::lock_guard<std::mutex> lock(state.mutex);
                state.generation=epoch;state.pending.clear();state.partials.clear();
                state.loop.clear();++state.loopRevision;
                state.position=state.first=state.last=state.ready=0;state.seek=-1;state.scrubHeld=false;state.done=false;
                break;
            }
            const auto n=file?file->read(data,2048):capture->read(data.data(),data.size(),state,control);
            if(n)engine.push(data.data(),n);
            else if(file){
                engine.finish();
                display.finish(engine.committedFrames());
                return;
            }
            else std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

// Pin source time and let each fitted sinusoid continue at its local frequency.
// The audio clock runs independently even while the transport is paused.
template<int Ch> class ScrubSynth {
    using Slice=typename TrackHistory<Ch>::Slice;
    struct Tone {
        std::uint32_t id;
        Pair<double> step;
        std::array<Pair<double>,Ch> phase;
        std::array<double,Ch> gain;
    };
    const int rate,block,fade;
    std::vector<Tone> tones,previous;
    std::vector<float> output,tail;
    bool crossfade=false;
    static Pair<double> unit(double angle){return {std::cos(angle),std::sin(angle)};}
    static void mix(std::vector<Tone>& bank,int frames,float* dst){
        std::fill_n(dst,frames*Ch,0.f);
        for(auto& tone:bank){
            for(int c=0;c<Ch;++c){
                auto z=tone.phase[c];
                for(int i=0;i<frames;++i){
                    dst[i*Ch+c]+=float(tone.gain[c]*z.x);
                    z=multiply(z,tone.step);
                }
                // Renormalize once a block so an indefinite hold keeps its level.
                const double scale=1./std::sqrt(z.x*z.x+z.y*z.y);
                tone.phase[c]={z.x*scale,z.y*scale};
            }
        }
    }
public:
    explicit ScrubSynth(int fs):rate(fs),block(audioBlockFrames(fs)),fade(std::max(1,fs/250)),
                                 output(block*Ch),tail(fade*Ch){
        tones.reserve(maxTracks);previous.reserve(maxTracks);
    }
    void reset(){tones.clear();previous.clear();crossfade=false;}
    void select(const Slice* slice,I64 at,double pitch,double preserve=0.){
        previous.swap(tones);tones.clear();crossfade=true;
        if(!slice)return;
        const I64 length=slice->end-slice->begin;
        const double u=std::clamp(double(at-slice->begin)/length,0.,1.);
        const double knot=u*segments;
        const int k=std::min(segments-1,int(knot));
        for(int i=0;i<slice->count;++i){
            const auto& curve=(*slice)[i];
            const double sourceHz=curve.f0+u*(curve.f1-curve.f0),hz=sourceHz*pitch;
            double taper=aliasGain(hz,rate);
            if(preserve>0.)taper*=slice->formants.gain(sourceHz,hz,u,rate,preserve);
            Tone tone{};tone.id=curve.id;
            bool audible=false;
            for(int c=0;c<Ch;++c){
                const double a=curve.gain[k][c],b=curve.gain[k+1][c];
                tone.gain[c]=(a+(knot-k)*(b-a))*taper;
                audible|=tone.gain[c]!=0.;
            }
            if(!audible)continue;
            tone.step=unit(tau*hz/rate);
            const double phaseAdvance=tau*(double(length)/rate)*u*(curve.f0+.5*u*(curve.f1-curve.f0));
            for(int c=0;c<Ch;++c)
                tone.phase[c]=unit(curve.angle[c]+phaseAdvance+u*u*(3.-2.*u)*curve.pull[c]);
            tones.push_back(tone);
        }
        auto byId=[](const Tone& a,const Tone& b){return a.id<b.id;};
        std::sort(tones.begin(),tones.end(),byId);
        auto old=previous.begin();
        for(auto& tone:tones){
            while(old!=previous.end() && old->id<tone.id)++old;
            if(old==previous.end() || old->id!=tone.id)continue;
            // Keep the stronger channel in phase and preserve the newly measured stereo angle.
            int c=0;
            if constexpr(Ch==2)c=std::abs(tone.gain[1])>std::abs(tone.gain[0]);
            const auto rotation=multiply(old->phase[c],Pair<double>{tone.phase[c].x,-tone.phase[c].y});
            for(auto& z:tone.phase)z=multiply(z,rotation);
        }
    }
    const float* render(){
        mix(tones,block,output.data());
        if(crossfade){
            mix(previous,fade,tail.data());
            for(int i=0;i<fade;++i){
                const double w=double(i)/std::max(1,fade-1);
                for(int c=0;c<Ch;++c){
                    const int j=i*Ch+c;output[j]=float(tail[j]+w*(output[j]-tail[j]));
                }
            }
            previous.clear();crossfade=false;
        }
        return output.data();
    }
};

// The playback fader acts on the summed PCM for both ordinary playback and
// scrubbing. Both control scales supply a linear target gain here.
template<int Ch> class PlaybackVolume {
    const int rampFrames;
    int remaining=0;
    double gain,target;
public:
    PlaybackVolume(int rate,double initial):rampFrames(std::max(1,rate/200)),gain(initial),target(initial){}
    double setting()const{return target;}
    const float* apply(const float* in,float* out,int n,double desired,bool muted){
        if(muted){gain=target=0.;remaining=0;}
        else if(desired!=target){
            target=desired;
            remaining=rampFrames;
        }
        if(!remaining && gain==1.)return in;
        const int moving=std::min(n,remaining);
        if(moving){
            const double step=(target-gain)/remaining;
            for(int i=0;i<moving;++i){
                gain+=step;
                for(int c=0;c<Ch;++c)out[i*Ch+c]=float(in[i*Ch+c]*gain);
            }
            remaining-=moving;
            if(!remaining)gain=target;
        }
        if(gain==0.)std::fill(out+moving*Ch,out+n*Ch,0.f);
        else for(int i=moving*Ch;i<n*Ch;++i)out[i]=float(in[i]*gain);
        return out;
    }
};

// SDL may hold several hops of PCM ahead of the audible playhead. On a turn,
// keep the next 2.5 ms as a crossfade and replace the rest at that playhead.
template<int Ch> class QueueHandoff {
    std::vector<float> recent,tail,mixed;
    const int capacity;
    PlaybackVolume<Ch> volume;
    int left=0,used=0;
    I64 written=0;
public:
    QueueHandoff(int queueFrames,int rate,int hop,double initialGain):recent(queueFrames*Ch),tail((rate/400)*Ch),
        mixed(hop*Ch),capacity(queueFrames),volume(rate,initialGain){}
    double volumeSetting()const{return volume.setting();}
    bool pending()const{return used<left;}
    void capture(I64 queued){
        used=0;left=0;
        if(queued<=0 || queued>written || queued>capacity)return;
        left=int(std::min<I64>(queued,tail.size()/Ch));
        for(int i=0;i<left;++i){
            const int k=int((written-queued+i)%capacity);
            std::copy_n(recent.data()+k*Ch,Ch,tail.data()+i*Ch);
        }
    }
    void submit(SDL_AudioDeviceID device,const float* audio,int n,const Controls& control){
        if(pending()){
            const int m=std::min(n,left-used);
            std::copy_n(audio,n*Ch,mixed.data());
            for(int i=0;i<m;++i){
                const float u=float(used+i)/std::max(1,left-1);
                for(int c=0;c<Ch;++c){
                    const float a=tail[(used+i)*Ch+c];
                    mixed[i*Ch+c]=a+u*(audio[i*Ch+c]-a);
                }
            }
            used+=m;audio=mixed.data();
        }
        const int at=int(written%capacity),first=std::min(n,capacity-at);
        std::copy_n(audio,first*Ch,recent.data()+at*Ch);
        std::copy_n(audio+first*Ch,(n-first)*Ch,recent.data());written+=n;
        // Keep the handoff tail at its original level, then apply the common fader once.
        audio=volume.apply(audio,mixed.data(),n,control.outputGain.load(),control.muted.load());
        checkSDL(SDL_QueueAudio(device,audio,Uint32(n*Ch*sizeof(float)))==0);
    }
};

// A button hold temporarily owns the device queue. Retargeting the pointer
// updates the frozen voices. It never advances the normal player's source cursor.
template<int Ch> void auditionHeld(TrackHistory<Ch>& history,ScrubSynth<Ch>& synth,QueueHandoff<Ch>& handoff,
                                  SDL_AudioDeviceID device,Controls& control,DisplayState& state,
                                  int rate,const AudioReader* file,I64 epoch,I64& target,std::uint64_t& applied,bool manual){
    using Slice=typename TrackHistory<Ch>::Slice;
    Slice selected{}; // pin the held observation even if a live history rolls past it
    I64 selectedTarget=-1,sourceSample=0;
    double lastPitch=0.;
    const int hop=audioBlockFrames(rate),bytes=sizeof(float)*Ch;
    bool playing=false;
    double lastFormants=0.;
    synth.reset();
    while(!control.stop){
        const auto range=history.bounds();
        if(range.epoch!=epoch){target=0;handoff.capture(0);return;}
        bool released=false;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if(state.generation!=epoch){target=0;handoff.capture(0);return;}
            if(state.seek>=0){
                target=std::exchange(state.seek,I64(-1));applied=state.request;
                manual=state.scrubHeld;
            }
            released=!manual && (control.speed!=0. || control.paused);
            if(!released){
                state.applied=applied;state.first=range.first;state.ready=range.last;
                state.analysisComplete=range.complete;
                state.last=file?file->timelineEnd(range.last,range.complete):range.last;
                if(file)target=std::clamp(target,range.first,state.last);
                state.position=target;state.done=false;
            }
        }
        if(released){
            SDL_PauseAudioDevice(device,1);
            handoff.capture(control.paused?0:SDL_GetQueuedAudioSize(device)/bytes);
            return;
        }
        if(SDL_GetQueuedAudioSize(device)>=Uint32(hop*bytes)){
            std::this_thread::sleep_for(std::chrono::milliseconds(1));continue;
        }
        const bool changed=target!=selectedTarget;
        if(changed){selected={};selectedTarget=target;}
        bool found=false;
        if(!selected.page && target<=range.last && range.first<range.last){
            sourceSample=std::clamp(target,range.first,range.last-1);
            found=history.read(sourceSample,false,epoch,selected);
        }
        const double pitch=control.pitch.ratio;
        const double preserve=control.formants;
        if(changed || found || pitch!=lastPitch || preserve!=lastFormants){
            synth.select(selected.page?&selected:nullptr,sourceSample,pitch,preserve);
            lastPitch=pitch;lastFormants=preserve;
        }
        handoff.submit(device,synth.render(),hop,control);
        if(!playing){SDL_PauseAudioDevice(device,0);playing=true;}
    }
}

// Playback only resynthesizes and reports its audible source position.
template<int Ch> void playback(const Options& o,AudioReader* file,SDL_AudioDeviceID output,
                              Controls& control,DisplayState& state){
    const int rate=file?file->fs:o.fs,hop=audioBlockFrames(rate),bytes=sizeof(float)*Ch;
    const int low=std::max(512,2*hop),high=low+hop;
    TrackHistory<Ch> history(file?0:I64(rate)*o.historySeconds);
    TrackPlayer<Ch> player(rate);
    ScrubSynth<Ch> scrub(rate);
    QueueHandoff<Ch> handoff(high+hop+1,rate,hop,control.audibleGain());
    bool holding=false,manual=false,startAtEnd=file && control.speed<0.;
    I64 heldEpoch=0;
    std::thread producer([&]{
        try{analyze(o,file,history,control,state);}
        catch(const std::exception& e){
            std::lock_guard<std::mutex> lock(state.mutex);
            state.error=e.what();
        }
    });
    struct Join {
        Controls& c;std::thread& t;
        ~Join(){c.stop=true;t.join();}
    } join{control,producer};
    std::vector<float> faded(hop*Ch);
    I64 target=0;std::uint64_t applied=0,loopRevision=0;
    LoopRegion loop;
    while(!control.stop){
        SDL_PauseAudioDevice(output,1);
        SDL_ClearQueuedAudio(output);
        const auto initial=history.bounds();
        if(holding){
            auditionHeld(history,scrub,handoff,output,control,state,rate,file,heldEpoch,target,applied,manual);
            holding=false;
            continue;
        }
        const I64 end=file?file->timelineEnd(initial.last,initial.complete):initial.last;
        const I64 start=std::clamp(target,initial.first,end);
        player.seek(start);
        I64 sent=0;
        bool playing=false,queuedReverse=false;
        const bool smoothStart=handoff.pending();
        bool wasPaused=false,pausedDirection=false;
        Warp pausedWarp{};
        std::deque<std::pair<I64,I64>> positions{{0,start}};
        while(!control.stop){
            const auto range=history.bounds();
            if(range.epoch!=initial.epoch){target=0;break;}
            const double speed=control.speed;
            const bool pause=control.paused,reverse=speed<0.;
            Warp warp=control.warp(speed);
            const bool turn=speed!=0. && sent>0 && queuedReverse!=reverse;
            if(!pause && (turn || speed==0.) && playing){
                SDL_PauseAudioDevice(output,1);playing=false;
            }
            const I64 queued=SDL_GetQueuedAudioSize(output)/bytes,played=std::max<I64>(0,sent-queued);
            if(turn && !queued)queuedReverse=reverse;
            while(positions.size()>1 && positions[1].first<=played)positions.pop_front();
            const auto [x,y]=positions.front();
            I64 position=y;
            if(positions.size()>1){
                const auto [u,v]=positions[1];
                position+=I64(double(v-y)*(played-x)/(u-x));
            }
            if(pause && !wasPaused){
                pausedWarp=warp;pausedDirection=reverse;
            }
            if(!pause && wasPaused && queued && !turn && speed!=0.){
                if(reverse!=pausedDirection || handoff.volumeSetting()!=control.audibleGain() ||
                   warp.stretch!=pausedWarp.stretch || warp.pitch!=pausedWarp.pitch){
                    target=position;
                    break;
                }
            }
            wasPaused=pause;
            const I64 cursor=player.position(reverse);
            if(file && range.complete && cursor>range.last){target=range.last;break;}
            const I64 timelineEnd=file?file->timelineEnd(range.last,range.complete):range.last;
            const bool markedLoop=loop.enabled && loop.paired() && loop.a>=range.first && loop.b<=timelineEnd;
            const bool repeat=markedLoop || (file && loop.enabled && range.complete && range.last>range.first);
            const I64 lower=markedLoop?loop.a:range.first,upper=markedLoop?loop.b:range.last;
            const bool edge=reverse?cursor<=lower:((markedLoop || (file && range.complete)) && cursor>=upper);
            {
                std::lock_guard<std::mutex> lock(state.mutex);
                if(state.generation==range.epoch){
                    const bool loopChanged=loopRevision!=state.loopRevision;
                    loop=state.loop;loopRevision=state.loopRevision;
                    if(state.seek>=0){
                        target=std::exchange(state.seek,I64(-1));applied=state.request;
                        if(state.scrubHeld && playing)SDL_PauseAudioDevice(output,1);
                        handoff.capture(state.scrubHeld && !pause?SDL_GetQueuedAudioSize(output)/bytes:0);
                        startAtEnd=false;manual=holding=state.scrubHeld;heldEpoch=range.epoch;break;
                    }
                    if(loopChanged){
                        // Discard any old wraps already queued and restart at the audible sample.
                        if(playing)SDL_PauseAudioDevice(output,1);
                        handoff.capture(pause?0:SDL_GetQueuedAudioSize(output)/bytes);
                        target=position;break;
                    }
                    state.applied=applied;
                    state.first=range.first;state.last=file?file->timelineEnd(range.last,range.complete):range.last;
                    state.ready=range.last;state.analysisComplete=range.complete;
                    state.position=std::max(range.first,position);state.done=edge && !queued && !repeat;
                }
            }
            if(!reverse)startAtEnd=false;
            if(startAtEnd){
                if(range.complete){startAtEnd=false;target=range.last;break;}
                std::this_thread::sleep_for(std::chrono::milliseconds(1));continue;
            }
            if(!pause && (speed==0. || (turn && queued))){
                handoff.capture(queued);target=position;
                heldEpoch=range.epoch;manual=false;holding=speed==0.;
                break;
            }
            if(!pause && repeat && (edge || (reverse?cursor>upper:cursor<lower))){
                const I64 restart=reverse?upper:lower;
                player.wrapTo(restart);
                // Two positions at one device frame describe the jump without interpolating across it.
                if(positions.back().second!=restart)positions.emplace_back(sent,restart);
                continue;
            }
            if(!file && !markedLoop && !pause && !reverse){
                // At either moving edge the only sustainable forward speed is 1x.
                double expected=speed;
                if((speed>1. && cursor+hop>=range.last && queued<=low) ||
                   (speed>0. && speed<1. && range.first>0 && position<=range.first+2*hop))
                {
                    if(o.outputLoopback)warp.stretch=1.;
                    else control.speed.compare_exchange_strong(expected,1.);
                }
                if(position<range.first || cursor<range.first){
                    target=std::min(range.last,range.first+high+hop);
                    break;
                }
            }
            const bool run=!pause && (playing || queued>=low || edge);
            if(run!=playing){SDL_PauseAudioDevice(output,!run);playing=run;}
            typename TrackHistory<Ch>::Slice slice;
            if(pause || edge || queued>=high || !history.read(cursor,reverse,range.epoch,slice)){
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            auto block=player.play(slice,reverse,warp,lower,hop,control.formants,markedLoop?upper:slice.end);
            const int n=block.frames;
            if(!n)continue;
            const float* audio=block.data;
            const int fade=rate/400;
            if(start && sent<fade && !smoothStart){
                for(int i=0;i<n;++i){
                    const float gain=std::min(1.f,float(sent+i)/fade);
                    for(int c=0;c<Ch;++c)faded[i*Ch+c]=gain*audio[i*Ch+c];
                }
                audio=faded.data();
            }
            handoff.submit(output,audio,n,control);
            queuedReverse=reverse;sent+=n;positions.emplace_back(sent,block.source);
        }
    }
}

void run(const Options& o) {
    SDL_SetMainReady();
    if (o.paths.size()>1) throw std::invalid_argument("--ui takes an optional audio file");
    const bool live=o.paths.empty();
    auto file=live ? nullptr : std::make_unique<AudioReader>(o.paths.front());
    const int rate=live ? o.fs : file->fs;
    if (rate<8000 || rate>192000)
        throw std::invalid_argument("Use 8000–192000 Hz");
    if (o.explicitRate && o.fs!=rate) throw std::invalid_argument("--rate must match the input sample rate in --ui mode");
#ifdef _WIN32
    SDL_SetHint("SDL_WINDOWS_DPI_AWARENESS","permonitorv2");
#endif
#ifndef SBSMS_PULSE
    if(o.outputLoopback)throw std::runtime_error("--fb requires a Linux SDL2 build with libpulse. Install libpulse and pkg-config, then rerun CMake.");
#endif
    SDLSession session;
    auto window=std::unique_ptr<SDL_Window,decltype(&SDL_DestroyWindow)>(
        SDL_CreateWindow(appTitle,SDL_WINDOWPOS_CENTERED,SDL_WINDOWPOS_CENTERED,1050,570,SDL_WINDOW_RESIZABLE|SDL_WINDOW_ALLOW_HIGHDPI),SDL_DestroyWindow);
    checkSDL(bool(window));
    SDL_SetWindowMinimumSize(window.get(),640,320);
    auto renderer=std::unique_ptr<SDL_Renderer,decltype(&SDL_DestroyRenderer)>(
        SDL_CreateRenderer(window.get(),-1,0),SDL_DestroyRenderer);
    checkSDL(bool(renderer));
    SDL_AudioSpec format{};
    format.freq=rate;format.format=AUDIO_F32SYS;format.channels=Uint8(live?2:file->ch);format.samples=256;
    Audio audio{SDL_OpenAudioDevice(nullptr,0,&format,nullptr,0)};
    if(!audio.device)throw std::runtime_error(std::string("Cannot open playback device. ")+SDL_GetError());
    if(o.outputLoopback){
        const auto* driver=SDL_GetCurrentAudioDriver();
        std::cerr<<appTitle<<" --fb  |  Playback "<<(driver?driver:"unknown")<<"  |  "<<rate<<" Hz  |  RETURN "<<o.returnLevel*100<<"%";
        if(!o.returnLevel)std::cerr<<"  |  Raise RETURN to hear SBSMS";
        std::cerr<<'\n';
    }
    const I64 initialEnd=file?file->timelineEnd(0,false):0;
    DisplayState state;state.last=initialEnd;
    if(o.outputLoopback)state.inputStatus="Opening output monitor";
    Controls control(o);
    control.muted=live && !o.outputLoopback;
    std::thread worker([&] {
        try {
            if(file && file->ch==1)playback<1>(o,file.get(),audio.device,control,state);
            else playback<2>(o,file.get(),audio.device,control,state);
        } catch(const std::exception& e) {
            std::lock_guard<std::mutex> lock(state.mutex);
            state.error=e.what();
        }
    });
    struct Join {
        std::atomic<bool>& stop;
        std::thread& worker;
        ~Join() {stop=true;worker.join();}
    } join{control.stop,worker};
    DisplayScale displayScale;
    HistoryView history(rate);
    I64 generation=0,position=0,first=0,last=initialEnd,preview=-1,ready=0;
    const double fileSpan=initialEnd>0?double(initialEnd)/rate:16.;
    const double maxSpan=live?double(o.historySeconds):fileSpan;
    TimeView view{rate,maxSpan,std::min(16.,maxSpan),0.,true,live};
    Appearance look;
    bool grid=true,picker=false,settings=false,done=false;
    bool helpOpen=false,hud=false;
    std::vector<std::string> choices;
    int selected=0;
    using Slider=TransportBar::Slider;
    enum class Drag {none,plot,bar,navigate,warp,slider};
    Slider selectedSlider=Slider::speed;
    double rememberedFormants=o.config.formants>0.?o.config.formants:1.;
    auto setFormants=[&](double value){
        if(value>0.)rememberedFormants=value;
        control.formants=value;
    };
    Drag drag=Drag::none;
    bool relativeMouse=false,relativeScrub=false,panning=false;
    double scrubPosition=0.;
    double dragSpeed=0.,dragPitch=0.;
    HarmonicAnchor anchorNote{};
    int modifiers=SDL_GetModState();
    auto applyDragPitch=[&]{
        control.pitch.setTotal((modifiers&KMOD_SHIFT)?std::round(dragPitch):dragPitch);
    };
    auto applyWarpDrag=[&]{
        const bool lock=(modifiers&KMOD_CTRL)!=0;
        const double speed=o.outputLoopback?speedAtScale(dragSpeed,control.speed):coordinateSpeed(dragSpeed);
        control.speed=lock?snapTempo(speed):speed;
        if(lock)control.pitch.setTotal(snapPitch(dragPitch,anchorNote));
        else applyDragPitch();
    };
    int startX=0,startY=0;
    double anchor=0,startSpan=0;
    I64 barFirst=0,barLast=0;
    I64 requested=-1;
    auto isScrub=[&]{return drag==Drag::plot || drag==Drag::bar;};
    std::uint64_t request=0;
    I64 transportTarget=0;
    auto requestSeek=[&](I64 t,bool hold=false){
        std::lock_guard<std::mutex> lock(state.mutex);
        transportTarget=state.seek=t;state.scrubHeld=hold;request=++state.request;
    };
    LoopRegion loop;
    auto publishLoop=[&]{
        std::lock_guard<std::mutex> lock(state.mutex);
        state.loop=loop;++state.loopRevision;
    };
    auto toggleLoop=[&]{
        loop.enabled=!loop.enabled;publishLoop();
        if(loop.enabled && loop.paired())view.liveEdge=false;
    };
    auto currentCursor=[&]{
        if(preview>=0)return preview;
        std::lock_guard<std::mutex> lock(state.mutex);
        const I64 t=state.applied<request?transportTarget:state.position;
        return std::clamp(t,state.first,state.last);
    };
    auto endDrag=[&]{
        relativeScrub=false;
        if(relativeMouse){SDL_SetRelativeMouseMode(SDL_FALSE);relativeMouse=false;}
        drag=Drag::none;preview=-1;SDL_CaptureMouse(SDL_FALSE);
    };
    auto jumpTo=[&](I64 t){
        if(isScrub())endDrag();
        t=std::clamp(t,first,last);
        view.liveEdge=false;view.reveal(t,first,last);
        requestSeek(t);
    };
    auto release=[&](bool commit=true){
        if(commit && isScrub() && preview>=0)jumpTo(preview);
        else endDrag();
    };
    auto play=[&] {
        if(done && control.speed!=0.){jumpTo(control.speed<0.?last:first);control.paused=false;}
        else {control.paused=!control.paused;if(control.paused)view.liveEdge=false;}
    };
    auto turn=[&]{
        view.liveEdge=false;
        const double current=control.speed;
        const bool reverse=current>=0.;
        if(reverse && position<=first)jumpTo(last);
        else if(!reverse && position>=last && !live)jumpTo(first);
        control.speed=current==0.?-minSpeed:-current;
    };
    auto goLive=[&]{
        if(isScrub())endDrag();
        if(loop.marked()){loop.clear();publishLoop();}
        view.follow=view.liveEdge=true;control.speed=1.;
        requestSeek(std::numeric_limits<I64>::max());control.paused=false;
    };
    auto stepSpeed=[&](int step){
        view.liveEdge=false;
        if(o.outputLoopback)control.speed=speedAtScale(durationScale(control.speed)-step*.05,control.speed);
        else control.speed=coordinateSpeed(speedCoordinate(control.speed)+step/12.);
    };
    const double ceiling=std::min(20000.,.49*rate);
    auto next=std::chrono::steady_clock::now();
    while(!control.stop){
        int width,height,logicalW,logicalH;
        checkSDL(SDL_GetRendererOutputSize(renderer.get(),&width,&height)==0);
        SDL_GetWindowSize(window.get(),&logicalW,&logicalH);
        const auto style=displayScale.measure(window.get(),width,height);
        TransportBar bar{renderer.get(),width,height,std::max(1,std::min({width/315,height/110,style.px(2)})),o.outputLoopback};
        SDL_Rect plot{0,0,width,std::max(1,bar.top())};
        auto fraction=[&](int x){return std::clamp(double(x)/std::max(1,logicalW-1),0.,1.);};
        auto scrub=[&](int x){
            if(preview>=0 && x==startX)return;
            startX=x;
            const double u=fraction(x);
            // The plot may have scrolled since button-down. Only actual pointer
            // movement retargets the held sample, never a repaint or a release.
            const double t=drag==Drag::bar?first+u*(last-first):view.sample(u);
            const I64 sample=std::llround(t);
            preview=std::clamp(sample,first,last);
        };
        auto publishScrub=[&]{
            if(!isScrub() || preview==requested)return;
            if(!view.follow || preview<view.left || preview>view.sample(1.))view.liveEdge=false;
            if(!view.liveEdge)view.reveal(preview,first,last);
            requestSeek(preview,true);requested=preview;
        };
        auto slide=[&](int x){
            const double u=bar.fraction(selectedSlider,int(I64(x)*width/std::max(1,logicalW)));
            if(selectedSlider==Slider::speed){
                control.speed=o.outputLoopback?speedAtScale(fbMinScale+u*(fbMaxScale-fbMinScale),control.speed):bar.speedFromSlider(u);
                if(control.speed<0.)view.liveEdge=false;
            }
            else if(selectedSlider==Slider::octave)
                control.pitch.set(int(std::lround((2.*u-1.)*PitchControl::octaveLimit)),control.pitch.semitones);
            else if(selectedSlider==Slider::pitch){
                dragPitch=12.*control.pitch.octave+24.*u-12.;
                applyDragPitch();
            }
            else if(selectedSlider==Slider::formants)setFormants(u);
            else control.outputGain=o.outputLoopback?u:gainFromDb(volumeFromSlider(u));
        };
        auto motion=[&](int x,int y,int relativeX,int relativeY){
            if(drag==Drag::slider){slide(x);return;}
            const int dx=relativeMouse?relativeX:x-startX,dy=relativeMouse?relativeY:y-startY;
            if(isScrub()){
                if(relativeScrub){
                    const double span=drag==Drag::bar?double(barLast-barFirst):startSpan*rate;
                    scrubPosition=std::clamp(scrubPosition+dx*span/std::max(1,logicalW-1),double(first),double(last));
                    preview=std::llround(scrubPosition);
                    startX=x;
                }else scrub(x);
            }
            if(drag==Drag::navigate && (dx || dy)){
                if(!panning && std::abs(dx)>3){
                    panning=true;
                    view.follow=view.liveEdge=false;
                }
                view.zoom(startSpan*std::exp2(-4.*dy/std::max(1,logicalH)),anchor,
                          double(x)/std::max(1,logicalW-1),first,last);
            }
            if(drag==Drag::warp){
                dragPitch=std::clamp(dragPitch-24.*dy/std::max(1,logicalH),
                                     -double(PitchControl::semitoneRange),double(PitchControl::semitoneRange));
                if(o.outputLoopback)dragSpeed=std::clamp(dragSpeed-(fbMaxScale-fbMinScale)*dx/std::max(1,logicalW),fbMinScale,fbMaxScale);
                else dragSpeed=std::clamp(dragSpeed+2.*speedTravel*dx/std::max(1,logicalW),-speedTravel,speedTravel);
                applyWarpDrag();
                if(control.speed<0.)view.liveEdge=false;
                startX=x;startY=y;
            }
        };
        SDL_Event event;
        // Give rendering a turn even when a high-rate mouse keeps feeding SDL.
        for(int count=0;count<512 && SDL_PollEvent(&event);++count){
            if(event.type==SDL_QUIT)control.stop=true;
            if(event.type==SDL_WINDOWEVENT && event.window.event==SDL_WINDOWEVENT_FOCUS_LOST)release();
            if(event.type==SDL_WINDOWEVENT && event.window.event==SDL_WINDOWEVENT_FOCUS_GAINED)modifiers=SDL_GetModState();
            if(event.type==SDL_KEYDOWN || event.type==SDL_KEYUP){
                const int changed=modifiers^event.key.keysym.mod;
                modifiers=event.key.keysym.mod;
                if(drag==Drag::warp && (changed&(KMOD_SHIFT|KMOD_CTRL)))applyWarpDrag();
                else if((changed&KMOD_SHIFT) && drag==Drag::slider && selectedSlider==Slider::pitch)applyDragPitch();
            }
            if(event.type==SDL_MOUSEMOTION && drag!=Drag::none)
                motion(event.motion.x,event.motion.y,event.motion.xrel,event.motion.yrel);
            if(event.type==SDL_MOUSEBUTTONUP && drag!=Drag::none){
                const int button=drag==Drag::warp?int(SDL_BUTTON_MIDDLE):drag==Drag::navigate?SDL_BUTTON_RIGHT:SDL_BUTTON_LEFT;
                if(event.button.button==button){
                    if(!relativeMouse)motion(event.button.x,event.button.y,0,0);
                    release();
                }
            }
            if(event.type==SDL_MOUSEBUTTONDOWN && drag==Drag::none && !picker){
                if(helpOpen){helpOpen=false;continue;}
                const int x=event.button.x,y=event.button.y,button=event.button.button;
                const int px=int(I64(x)*width/std::max(1,logicalW)),py=int(I64(y)*height/std::max(1,logicalH));
                const int hit=bar.displayHit(px,py,settings);
                const int unit=int(I64(x)*100/std::max(1,logicalW));
                if(button==SDL_BUTTON_LEFT && hit>=0){
                    if(hit==0)settings=!settings;
                    if(hit>=1 && hit<=8)look.change((hit-1)/2,hit%2?-1:1);
                    if(hit==9)look={};
                }else if(button==SDL_BUTTON_LEFT && py>=bar.sliderTop()){
                    selectedSlider=bar.sliderAt(px);
                    if(event.button.clicks>=2){
                        if(selectedSlider==Slider::speed){control.speed=1.;}
                        else if(selectedSlider==Slider::octave)control.pitch.set(0,control.pitch.semitones);
                        else if(selectedSlider==Slider::pitch)control.pitch.set(control.pitch.octave,0.);
                        else if(selectedSlider==Slider::formants)setFormants(0.);
                        else control.outputGain=o.outputLoopback?0.:1.;
                    }else{drag=Drag::slider;SDL_CaptureMouse(SDL_TRUE);slide(x);}
                }else if(py<bar.top() || (py<bar.split() && button==SDL_BUTTON_LEFT)){
                    if(button==SDL_BUTTON_RIGHT){drag=Drag::navigate;panning=false;}
                    else if(button==SDL_BUTTON_MIDDLE)drag=Drag::warp;
                    else if(button==SDL_BUTTON_LEFT)drag=py<bar.top()?Drag::plot:Drag::bar;
                    if(drag!=Drag::none){
                        startX=x;startY=y;startSpan=view.span;anchor=view.sample(fraction(x));
                        barFirst=first;barLast=last;requested=-1;
                        if(isScrub()){
                            relativeScrub=modifiers&KMOD_CTRL;
                            if(relativeScrub){
                                preview=currentCursor();scrubPosition=double(preview);
                                relativeMouse=SDL_SetRelativeMouseMode(SDL_TRUE)==0;
                            }else scrub(x);
                            publishScrub();
                        }
                        if(drag==Drag::warp){
                            dragSpeed=o.outputLoopback?durationScale(control.speed):speedCoordinate(control.speed);
                            dragPitch=control.pitch.total();
                            anchorNote=history.harmonyAt(position);
                            applyWarpDrag();
                            relativeMouse=SDL_SetRelativeMouseMode(SDL_TRUE)==0;
                        }
                        if(!relativeMouse)SDL_CaptureMouse(SDL_TRUE);
                    }
                }else if(button==SDL_BUTTON_LEFT && py>=bar.split()){
                    if(unit<16)play();
                    else if(unit<31)control.muted=!control.muted;
                    else if(unit<46)turn();
                    else if(live)goLive();
                    else if(unit<72)toggleLoop();
                    else jumpTo(0);
                }
            }
            if(event.type!=SDL_KEYDOWN)continue;
            const int key=event.key.keysym.sym;
            const bool shift=event.key.keysym.mod&KMOD_SHIFT;
            if(key==SDLK_TAB){
                if(!event.key.repeat){helpOpen=!helpOpen;picker=settings=false;}
                continue;
            }
            if(helpOpen && key==SDLK_ESCAPE){if(!event.key.repeat)helpOpen=false;continue;}
            if(live && key==SDLK_i && !event.key.repeat){
                helpOpen=false;
                release();choices=inputNames();selected=0;picker=!picker;continue;
            }
            if(picker){
                const int n=int(choices.size());
                if(key==SDLK_UP)selected=(selected+n-1)%n;
                if(key==SDLK_DOWN)selected=(selected+1)%n;
                if(key==SDLK_ESCAPE)picker=false;
                if(key==SDLK_RETURN && !event.key.repeat){
                    std::lock_guard<std::mutex> lock(state.mutex);
                    state.requestedInput=choices[selected];state.selectInput=true;picker=false;
                }
                continue;
            }
            const I64 jump=shift?rate/10:5*I64(rate);
            switch(key){
                case SDLK_ESCAPE:
                    if(!event.key.repeat){
                        if(loop.marked()){loop.clear();publishLoop();}
                        else if(settings)settings=false;
                        else control.stop=true;
                    }
                    break;
                case 'a': case 'b':
                    if(!event.key.repeat){
                        loop.mark(key=='a',currentCursor());publishLoop();
                        if(loop.paired() && loop.enabled)view.liveEdge=false;
                    }
                    break;
                case 'l': if(!event.key.repeat)toggleLoop();break;
                case SDLK_SPACE: if(!event.key.repeat)play();break;
                case SDLK_r: if(!event.key.repeat)turn();break;
                case SDLK_m: if(!event.key.repeat)control.muted=!control.muted;break;
                case 'h': if(!event.key.repeat){hud=!hud;helpOpen=false;}break;
                case 'f':
                    if(!event.key.repeat){
                        if(shift)setFormants(control.formants>0.?0.:rememberedFormants);
                        else view.toggleFollow();
                    }
                    break;
                case SDLK_UP: case SDLK_DOWN:
                    control.pitch.setTotal(control.pitch.total()+(key==SDLK_UP?1.:-1.));
                    dragPitch=control.pitch.total();break;
                case SDLK_EQUALS: case SDLK_PLUS: case SDLK_KP_PLUS: stepSpeed(1);break;
                case SDLK_MINUS: case SDLK_KP_MINUS: stepSpeed(-1);break;
                case SDLK_BACKSPACE: control.pitch.set(0,0.);dragPitch=0.;control.speed=1.;break;
                case '7': case '8': look.change(2+shift,key=='7'?-1:1);break;
                case '9': case '0': look.change(shift,key=='9'?-1:1);break;
                case SDLK_LEFT: case SDLK_RIGHT:
                    position=std::clamp(position+(key==SDLK_LEFT?-jump:jump),first,last);
                    jumpTo(position);break;
                case SDLK_HOME: jumpTo(first);break;
                case SDLK_END: if(live)goLive();else jumpTo(last);break;
                case SDLK_LEFTBRACKET: case SDLK_RIGHTBRACKET:
                    view.zoom(view.span*(key==SDLK_LEFTBRACKET?.5:2.),view.sample(.5),.5,first,last);break;
                case 't': if(!event.key.repeat)view.toggleFollow();break;
                case 'v': if(!event.key.repeat){settings=!settings;helpOpen=false;}break;
                case SDLK_g: grid=!grid;break;
            }
        }
        publishScrub(); // coalesce SDL motion events to the latest source position
        bool reset;
        std::deque<SpectrumColumn> freshColumns;
        std::deque<PartialFrame> freshFrames;
        std::string inputStatus;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if(!state.error.empty())throw std::runtime_error(state.error);
            reset=generation!=state.generation;generation=state.generation;
            freshColumns.swap(state.pending);freshFrames.swap(state.partials);
            position=state.position;first=state.first;last=state.last;ready=state.ready;
            done=state.done;inputStatus=state.inputStatus;
            if(file){
                const double minSpan=file->frames<0 && !state.analysisComplete?16.:1./rate;
                view.maxSpan=std::max(minSpan,double(last)/rate);
                view.span=std::min(view.span,view.maxSpan);
            }
            if(!reset && request && state.applied<request){
                if(!view.liveEdge)position=std::clamp(transportTarget,first,last);
                done=false;
            }
        }
        if(reset){request=0;release(false);history.reset();view.left=0.;view.follow=true;view.liveEdge=live;}
        if(file && (loop.a>last || loop.b>last)){
            if(loop.a>=last)loop.clear();
            else loop.b=last;
            publishLoop();
        }
        if(reset || (live && ((loop.a>=0 && loop.a<first) || (loop.b>=0 && loop.b<first)))){
            loop.clear();publishLoop();
        }
        const I64 cursor=preview<0?position:preview;
        view.update(cursor,first,last,isScrub() || control.speed==0.);
        SDL_SetRenderDrawColor(renderer.get(),1,2,2,255);
        SDL_RenderClear(renderer.get());
        history.draw(renderer.get(),plot,style,view.span,I64(std::llround(view.left)),first,look,freshColumns,freshFrames);
        if(grid)drawGrid(bar,plot,style,view,ceiling);
        drawCursor(bar,plot,view,cursor,style.px(1));
        bar.draw(control,cursor,first,last,rate,live,done,ready,loop);
        bar.displayPanel(settings,look);
        if(helpOpen)drawShortcuts(bar,live,view.follow,hud);
        else if(hud)drawHud(bar,view,control,o,history.frameAt(cursor),cursor,last,live,isScrub(),settings);
        SDL_RenderPresent(renderer.get());
        std::ostringstream title;
        if(picker)title<<"Input "<<selected+1<<"/"<<choices.size()<<"  "<<inputLabel(choices[selected],o.outputLoopback)
                       <<"  |  Up/Down select   Enter apply   Esc cancel";
        else{
            title<<appTitle;
            if(o.outputLoopback)title<<"  |  "<<inputStatus<<"  |  RETURN "<<std::lround(100.*control.audibleGain())<<"%";
            title<<"  |  Map "<<mappingLetter(o.config.mapping)<<"  |  "<<std::fixed<<std::setprecision(2)<<view.span<<" s view"
                 <<(view.follow?"  |  Follow":"  |  Panned")<<"  |  "
                 <<TransportBar::number(control.speed,std::abs(control.speed.load())<.1?4:2)<<"x speed";
            if(drag==Drag::warp && (modifiers&KMOD_CTRL)){
                title<<"  |  Locked ";
                if(control.speed==0.)title<<"hold";
                else for(auto r:tempoRatios())if(r.value()==std::abs(control.speed.load())){
                    if(control.speed<0.)title<<"-";
                    title<<r.numerator<<"/"<<r.denominator;break;
                }
                title<<"  "<<std::showpos<<control.pitch.total()<<std::noshowpos<<" st";
                if(anchorNote.known)title<<"  "<<std::lround(440.*std::exp2((anchorNote.note-69.)/12.))<<" Hz source";
                else title<<"  relative";
            }
            if(loop.marked()){
                if(loop.a>=0)title<<"  |  A "<<TransportBar::stamp(loop.a,rate);
                if(loop.b>=0)title<<"  |  B "<<TransportBar::stamp(loop.b,rate);
                title<<(loop.enabled?"  |  Repeat on":"  |  Repeat off")<<"  |  Esc clear";
            }
            title<<"  |  Formants "<<std::lround(100.*control.formants.load())<<"%";
            if(!live && last>0 && ready<last)title<<"  |  Analyzed "<<100*ready/last<<"%";
            if(live && !o.outputLoopback)title<<"  |  "<<inputStatus;
            if(live)title<<"  |  I input   M mute   End live";
            title<<"  |  Tab controls   H HUD   F follow   V display";
        }
        SDL_SetWindowTitle(window.get(),title.str().c_str());
        next=std::max(next+std::chrono::milliseconds(20),std::chrono::steady_clock::now());
        std::this_thread::sleep_until(next);
    }
}

} // namespace sbsms_live::player
