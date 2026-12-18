#pragma once
#include "dsp.h"
#include <numeric>

namespace sbsms_live {
// MIDI-note coordinates retain tuning offsets. Unknown observations stay invalid.
struct HarmonicAnchor { float note=0, root=0; bool known=false; };

class HarmonicDetector {
    std::array<double,12> chroma{},tuning{};
    HarmonicAnchor last{};
    I64 measured=-1;
public:
    template<class Tracks,class Level>
    HarmonicAnchor observe(I64 t,int fs,const Tracks& tracks,Level level) {
        if(measured>=0 && t-measured<fs/20)return last;
        const double dt=measured<0?.05:double(t-measured)/fs;
        measured=t;
        const double decay=std::exp(-dt/2.);
        for(int k=0;k<12;++k){chroma[k]*=decay;tuning[k]*=decay;}
        std::array<double,77> score{},tuned{};
        for(std::size_t j=0;j<tracks.size();++j){
            const auto& tr=tracks[j];
            if(tr.hits<2)continue;
            const double hz=tr.frequency(double(t)/fs),amp=level(j);
            if(hz<40. || hz>4800. || amp<1e-5)continue;
            const double midi=69.+12.*std::log2(hz/440.);
            constexpr double offsets[]{0.,12.,19.019550,24.,27.863137,31.019550};
            for(int h=0;h<6;++h){
                const double note=midi-offsets[h];const int key=int(std::lround(note));
                if(key<27 || key>=27+int(score.size()))continue;
                const double distance=note-key;
                const double w=amp*(1.-1.4*std::abs(distance))/(h+1);
                score[key-27]+=w;tuned[key-27]+=w*note;
            }
        }
        const int k=int(std::max_element(score.begin(),score.end())-score.begin());
        if(score[k]<.0008){last={};return last;}
        const double note=tuned[k]/score[k];
        const int nearest=int(std::lround(note)),pc=nearest%12;
        const double weight=(1.-decay)*std::sqrt(score[k]);
        chroma[pc]+=weight;tuning[pc]+=weight*(note-nearest);
        const int root=int(std::max_element(chroma.begin(),chroma.end())-chroma.begin());
        last={float(note),float(60+root+tuning[root]/chroma[root]),true};return last;
    }
};

struct Ratio { int numerator=1,denominator=1; double value()const{return double(numerator)/denominator;} };
inline const std::vector<Ratio>& tempoRatios(){
    static const auto ratios=[]{
        std::vector<Ratio> result;
        constexpr int factors[]{1,2,3,4,5,6,8};
        for(int a:factors)for(int b:factors)if(std::gcd(a,b)==1)result.push_back({a,b});
        std::sort(result.begin(),result.end(),[](Ratio a,Ratio b){return a.value()<b.value();});
        return result;
    }();
    return ratios;
}
inline double snapTempo(double speed) {
    if(speed==0.)return 0.;
    const double x=std::abs(speed);
    const auto& ratios=tempoRatios();
    const auto hi=std::lower_bound(ratios.begin(),ratios.end(),x,[](Ratio r,double y){return r.value()<y;});
    const double upper=hi==ratios.end()?ratios.back().value():hi->value();
    const double lower=hi==ratios.begin()?upper:(hi-1)->value();
    return std::copysign(x*x<upper*lower?lower:upper,speed);
}
inline double snapPitch(double semitones,HarmonicAnchor anchor){
    // Project the transposed local note onto just intervals above the recent tonal center.
    const double offset=anchor.known?anchor.root-anchor.note:0.;
    const double octave=std::floor((semitones-offset)/12.);
    double best=0.; // The unshifted source is always available.
    for(auto ratio:tempoRatios())if(ratio.value()>=1. && ratio.value()<=2.){
        const double st=offset+12.*(octave+std::log2(ratio.value()));
        if(std::abs(st)<=12.*maxPitchOctaves && std::abs(st-semitones)<std::abs(best-semitones))best=st;
    }
    return best;
}
} // namespace sbsms_live
