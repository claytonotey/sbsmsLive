// Standalone DSP regression test. No SDL device or audio files required.
#include "../engine.h"
#include <iostream>

using namespace sbsms_live;

static void require(bool ok,const char* what){
    if(!ok)throw std::runtime_error(what);
}

static void lengths(){
    for(int fs=8000;fs<=192000;++fs){
        const auto views=layout(fs);
        for(int i=firstTrebleView;i<viewCount;++i){
            const auto& v=views[i];
            const int ahead=(v.longView.future+1)*v.stride+v.radius;
            require(ahead<=int(std::floor(double(fs)*windowLookaheadTicks/trackingHz)),"late window");
            require(v.longView.span()<=v.longN && v.longN<=maxLongN,"invalid transform length");
            require(v.longView.span()+1>=.064*v.rate,"insufficient real samples");
        }
    }
}

// Validate the packed transforms, including signed offsets relative to the tick.
static void transforms(){
    for(int size:{fftN,2*fftN,4*fftN}){
        std::vector<C> data(4*size);
        auto signal=[](int i,int r){return C{float(std::sin(.137*i+.17*r)),float(std::cos(.31*i-.23*r))};};
        for(int r=0;r<4;++r)for(int i=0;i<size;++i)data[r*size+packedIndex(i,size)]=signal(i,r);
        transform512(data.data(),4*size/fftN);
        for(int r=0;r<4;++r){
            auto row=data.data()+r*size;
            finishLongFFT(row,size);
            for(int k:{-size/2+1,-101,-1,0,3,11,45,size/2-1}){
                Z expected{};
                for(int i=0;i<size;++i)expected+=complexBin(signal(i,r))*std::polar(1.,-tau*k*i/size);
                require(std::abs(expected-complexBin(row[k&(size-1)]))<.0005,"FFT differs from direct DFT");
            }
        }
    }
}

template<int Ch> static void tones(int fs,int gap){
    auto bank=std::make_unique<AnalysisBank<Ch>>(fs);
    AnalysisPacket packet;
    packet.bank.resize(bank->bankSize());
    AudioRing<Ch> source(sourceHistorySize(fs));
    constexpr double f=10000.;
    for(int tick=0;tick<85;++tick){
        const I64 stamp=boundary(tick,fs);
        while(source.next()<boundary(tick+windowLookaheadTicks,fs)){
            const double x=tau*source.next()/fs;
            std::array<float,Ch> frame{};
            for(int c=0;c<Ch;++c)
                frame[c]=float(.3*std::cos(f*x+c*.6)+(gap?.3*std::cos((f+gap)*x+.4+c*.6):0.));
            source.push(frame);
        }
        bank->analyze(packet,source,stamp,std::pow(10.,-5.9));
        if(tick<24)continue;
        int count=0,idx=-1;
        for(int j=0;j<packet.peaks.size;++j){
            if(std::abs(packet.peaks.values[j].hz-f)<200.){++count;idx=j;}
        }
        require(count==(gap?2:1),"extra or missing peak near 10 kHz");
        require(packet.peaks.near(f,3.) && packet.peaks.near(f+gap,3.),"frequency error above 3 Hz");
        if(!gap){
            Track track;
            track.t=double(stamp)/fs;
            bank->measure(track,packet,idx);
            for(int c=0;c<Ch;++c){
                require(std::abs(track.amp[c]-.3)<.01,"unstable level");
                require(std::abs(wrap(track.phase[c]-tau*f*track.t-.6*c))<.01,"phase error");
            }
        }
    }
}

// Compare actual source and synthesized high-band power over the same
// source-time interval. The 512-point rows are packed in groups of four.
static double treblePower(const std::vector<float>& signal,int first,int end,int fs){
    std::array<C,4*fftN> bins{};
    double energy=0.;
    int count=0;
    for(int pos=first;pos+4*fftN<=end;pos+=4*fftN){
        for(int r=0;r<4;++r)for(int k=0;k<fftN;++k){
            const double w=.5-.5*std::cos(tau*k/fftN);
            bins[r*fftN+packedIndex(k)]={float(w*signal[pos+r*fftN+k]),0.f};
        }
        transform512(bins.data(),4);
        for(int r=0;r<4;++r)for(int k=1;k<fftN/2;++k){
            double f=double(k)*fs/fftN;
            if(f>=8000. && f<=12000.)energy+=std::norm(complexBin(bins[r*fftN+k]));
        }
        count+=4;
    }
    require(count>0,"short test signal");
    return energy/count;
}

// A loud bass note must not erase either a quiet pair or the decay of a
// broadband high-frequency strike. No files, random seeds or device required.
static void maskedTreble(int fs,bool pair){
    std::vector<float> input(fs),output;
    for(int n=0;n<fs;++n){
        const double t=double(n)/fs,x=tau*t;
        double high=0.;
        if(pair) high=.00035*(std::cos(10000*x)+std::cos(10040*x+.4));
        else if(t>.08){
            for(int j=0;j<97;++j)
                high+=std::cos((8245.+36.4*j+7.*std::sin(j*1.7))*x+.31*j*j);
            high*=.002*std::exp(-5.4*(t-.08));
        }
        input[n]=float(.35*std::cos(170*x)+high);
    }
    Config cfg;cfg.threads=2;
    auto engine=std::make_unique<Engine<float,1>>(fs,cfg,[](double){return Warp{2.,1.};},
        [&](const float* y,std::size_t n){output.insert(output.end(),y,y+n);});
    int held=0,observed=0;
    engine->observeFrames([&](I64 time,I64,double,const Tracks& tracks,const Endpoint*){
        if(!pair || time<fs/5 || time>fs*4/5)return;
        int mask=0;
        for(const auto& track:tracks){
            if(std::abs(track.f-10000.)<3.)mask|=1;
            if(std::abs(track.f-10040.)<3.)mask|=2;
        }
        held+=(mask==3);++observed;
    });
    engine->push(input.data(),input.size());
    engine->finish();
    require(output.size()==2*input.size(),"wrong stretched length");
    if(pair)require(observed>0 && held>.95*observed,"lost a weak resolved tone");
    for(int i=3;i<9;++i){
        const int a=fs*i/10,b=fs*(i+1)/10;
        const double delta=10.*std::log10(treblePower(output,2*a,2*b,fs)/treblePower(input,a,b,fs));
        require(std::abs(delta)<3.,"masked treble level differs by over 3 dB");
    }
}

int main(){
    try{
        require(mappingLetter(defaultMapping)=='G',"default mapping changed");
        lengths();
        transforms();
        for(int fs:{44100,48000})for(int gap:{0,40}){
            tones<1>(fs,gap);
            tones<2>(fs,gap);
        }
        for(int fs:{44100,48000}){
            maskedTreble(fs,true);
            maskedTreble(fs,false);
        }
        std::cout<<"PASS  Window support, packed FFTs, tone pairs and masked treble decay\n";
    }catch(const std::exception& ex){
        std::cerr<<ex.what()<<'\n';
        return 1;
    }
}
