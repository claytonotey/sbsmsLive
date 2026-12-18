#include "app.h"
#include "audio_file.h"
#include "engine.h"
#include "track_codec.h"
#include <iomanip>
#include <iostream>

namespace sbsms_live {

double number(const std::string& s) {
    std::size_t used = 0;
    double x = std::stod(s, &used);
    if (used != s.size() || !std::isfinite(x)) throw std::invalid_argument("Invalid number " + s);
    return x;
}
int integer(const std::string& s) {
    double x = number(s);
    if (x != std::floor(x) || std::abs(x) > 10000000) throw std::invalid_argument("Invalid integer " + s);
    return int(x);
}
Options parse(int argc, char** argv) {
    Options o;
    bool hasReturn=false;
    for (int i = 1; i < argc; ++i) {
        std::string k = argv[i];
        if (k.rfind("--", 0) != 0) {
            o.paths.push_back(k);
            continue;
        }
        auto eq = k.find('=');
        std::string inlineValue;
        if (eq != std::string::npos) {
            inlineValue = k.substr(eq + 1);
            k.resize(eq);
        }
        auto val = [&]() {
            if (eq != std::string::npos) return inlineValue;
            if (++i == argc) throw std::invalid_argument("Missing value for " + k);
            return std::string(argv[i]);
        };
        if (k == "--help") o.help = true;
        else if(k=="--encode"){o.encodeFile=val();if(o.encodeFile.empty())throw std::invalid_argument("--encode needs a filename");}
        else if(k=="--decode"){o.decodeFile=val();if(o.decodeFile.empty())throw std::invalid_argument("--decode needs a filename");}
        else if(k=="--codec-gain-bits")o.codecGainBits=integer(val());
        else if(k=="--codec-frequency-bits")o.codecFrequencyBits=integer(val());
        else if(k=="--codec-phase-bits")o.codecPhaseBits=integer(val());
        else if(k=="--codec-bitrate")o.codecBitrate=integer(val());
        else if(k=="--codec-tolerance")o.codecTolerance=integer(val());
        else if (k == "--ui") o.ui = true;
        else if (k == "--fb") {
            if(eq!=std::string::npos)throw std::invalid_argument("--fb takes no value");
            o.ui=true;
            o.outputLoopback=true;
        }
        else if(k=="--return"){
            hasReturn=true;
            o.returnLevel=number(val());
            if(o.returnLevel<0. || o.returnLevel>1.)throw std::invalid_argument("--return expects a gain from 0 to 1");
        }
        else if(k=="--fb-sink"){
            o.feedbackSink=val();
            if(o.feedbackSink.empty())throw std::invalid_argument("--fb-sink expects an output name");
        }
        else if(k=="--backend"){
            if(val()!="cpu")throw std::invalid_argument("This build supports only CPU audio processing");
        }
        else if(k=="--mapping"){
            const auto m=val();
            if(m=="A" || m=="a")o.config.mapping=SpectrumMapping::reference;
            else if(m=="E" || m=="e")o.config.mapping=SpectrumMapping::jointCrossover;
            else if(m=="F" || m=="f")o.config.mapping=SpectrumMapping::fineTreble;
            else if(m=="G" || m=="g")o.config.mapping=SpectrumMapping::localTreble;
            else throw std::invalid_argument("--mapping expects A, E, F or G");
        }
        else if(k=="--formants"){
            // A bare switch still means full preservation. Consume a following
            // token only if it is entirely numeric, leaving ordinary paths alone.
            bool hasAmount=eq!=std::string::npos;
            if(!hasAmount && i+1<argc){
                char* end=nullptr;std::strtod(argv[i+1],&end);
                hasAmount=end!=argv[i+1] && *end=='\0';
            }
            o.config.formants=hasAmount?number(val()):1.;
            if(!(o.config.formants>=0. && o.config.formants<=1.))
                throw std::invalid_argument("--formants expects 0 to 1");
        }
        else if (k == "--stretch"){
            o.warp.stretch=number(val());
            if(o.warp.stretch<1./maxSpeed || o.warp.stretch>maxStretch)throw std::invalid_argument("--stretch expects 0.125 to 128");
            o.speed=1./o.warp.stretch;
        }else if(k=="--speed"){
            const auto value=val();
            const auto slash=value.find('/');
            o.speed=number(value.substr(0,slash));
            if(slash!=std::string::npos){
                const double denominator=number(value.substr(slash+1));
                if(denominator==0.)throw std::invalid_argument("Speed denominator must be nonzero");
                o.speed/=denominator;
            }
            const double magnitude=std::abs(o.speed);
            if(magnitude>maxSpeed || (magnitude>0. && magnitude<minSpeed))
                throw std::invalid_argument("--speed expects zero or a magnitude from 1/128 to 8");
            o.warp.stretch=magnitude?1./magnitude:1.;
        }
        else if (k == "--pitch") o.warp.pitch = number(val());
        else if (k == "--semitones") o.warp.pitch = std::exp2(number(val())/12.);
        else if (k == "--threads") o.config.threads = integer(val());
        else if (k == "--history") o.historySeconds = integer(val());
        else if (k == "--rate") {o.fs=integer(val());o.explicitRate=true;}
        else throw std::invalid_argument("Unknown option "+k);
    }
    if(!o.outputLoopback && (hasReturn || !o.feedbackSink.empty()))
        throw std::invalid_argument("--return and --fb-sink require --fb");
    if(o.outputLoopback && !o.paths.empty())
        throw std::invalid_argument("--fb captures live system output and takes no file paths");
    if(o.historySeconds<1)throw std::invalid_argument("--history needs a positive number of seconds");
    if(o.config.threads<1||o.config.threads>16)throw std::invalid_argument("--threads expects 1..16");
    if(!(o.warp.pitch>=minPitchRatio && o.warp.pitch<=maxPitchRatio))throw std::invalid_argument("Pitch factor must be 0.0625 to 16");
    if(!o.encodeFile.empty()&&!o.decodeFile.empty())throw std::invalid_argument("Choose --encode or --decode");
    if(o.codecGainBits<6||o.codecGainBits>12||o.codecFrequencyBits<12||o.codecFrequencyBits>18||
       o.codecPhaseBits<2||o.codecPhaseBits>5||o.codecTolerance<0||o.codecTolerance>32||o.codecBitrate<0||o.codecBitrate>100000)
        throw std::invalid_argument("Codec settings: gain 6..12, frequency 12..18, phase 2..5, tolerance 0..32, bitrate 0..100000 kbps");
    return o;
}
void help(){
    std::cout<<appTitle<<R"HELP(  |  Fixed 360 Hz tracking  |  50 ms input buffer
sbsms INPUT OUTPUT --stretch 2          output format follows the filename
sbsms --encode INPUT [OUTPUT.sbs]       encode native SBSMS tracks (default INPUT.sbs)
sbsms INPUT --encode OUTPUT.sbs         alternative syntax
sbsms --decode INPUT.sbs [OUTPUT.wav]   synthesize compressed tracks without analysis
sbsms INPUT.sbs OUTPUT.wav              same as --decode, supports speed/pitch
--codec-gain-bits N                      signed residual of mu-law gain, 6..12 (default 9)
--codec-frequency-bits N                 mel frequency precision, 12..18 (default 16)
--codec-phase-bits N                     small phase correction bits, 2..5 (default 3)
--codec-bitrate N                        average target kbps, 0 keeps all tracks (default 256)
--codec-tolerance N                      adaptive gain knot error in quantizer steps, 0..32 (default 2)
sbsms --ui [INPUT]                      SDL2 capture or file player
sbsms --fb                              Linux desktop output monitor, RETURN starts at 0%
  --return 0.10                         start with a 10% linear return (range 0 to 1)
  --fb-sink NAME                        monitor a named output from pactl list short sinks
Files    WAV, MP3, Ogg Vorbis (.ogg/.oga), Opus (.opus), FLAC, AAC, M4A/MP4 and AIFF.
         Native PCM/float WAV. Other formats use ffmpeg and ffprobe on PATH.
         The first audio stream supplies the source rate. Multichannel sources are mixed to stereo.
--threads N                               DSP threads including caller (default 4)
--mapping G|F|E|A                         G local treble tracking and cymbal decay (default)
                                          F 1.1.4 high-resolution treble above 2 kHz
                                          E 1.1.3 calibrated crossovers, longer mids and close-pair tracking
                                          A reference projection and original windows
--speed X   --stretch X                    signed speed from -8 to +8 or duration multiplier 0.125 to 128
--pitch X   --semitones N                  independent pitch factor from 0.0625 to 16 (-48 to +48 semitones)
--formants [0..1]                          envelope correction in dB: 0 off, 0.5 half, 1 full (bare flag)
--rate HZ   --history SECONDS              capture rate and player history

Player   Click to seek. Hold the left button on the plot or bar to sustain that instant.
         Ctrl+left-drag moves from the current playhead by the horizontal drag distance.
         Drag to audition other ticks. Release returns to the prior play/pause state. Space pauses. R reverses.
         Right-drag horizontally to pan. Drag down to zoom in at the pointer, up to zoom out.
         Middle-drag right to increase signed speed. Drag left through 1/128x and HOLD into reverse.
         Drag up to raise pitch. Hold Ctrl to snap both axes to harmonic ratios. Zero speed sustains the sound.
         OCTAVE steps from -3 to +3. PITCH adds -12 to +12 semitones. Hold Shift on a pitch drag to snap to semitones.
         Drag any bottom slider. Double-click resets its value. Volume runs from mute through -60 dB up to +12 dB.
         +/- speed   Up/Down pitch   Shift+F toggle formants   Backspace reset speed and pitch
         L repeat (files loop by default)   A mark start   B mark end   Esc clear marks
         Tab controls   H toggle HUD   F toggle follow (T also works)   [ ] time zoom
         Left/Right seek 5 s (Shift 0.1 s)   Home start   End latest   G grid   M mute   I input
Display  Follow continues while dragging. Pan horizontally with the right button to leave Follow.
         Click VIEW or press V for layer controls. 7/8 track brightness, 9/0 spectrum brightness.
         Hold Shift with either pair for its contrast. Both layers use the original pitch-class rainbow.
         File input is analyzed once. The plot shows source time and pitch at every playback speed.
         Files keep their whole track history in RAM. Live capture keeps --history seconds (default 1024)
         and starts silent unless --return is set. Interactive playback reads the analyzed tracks from history.
The device queue adds playback delay. Floating-point output may exceed full scale.
)HELP";
}

template<int Ch> I64 convert(const Options& o,AudioReader& file,AudioWriter& output){
    auto analyzeFile=[&](Engine<float,Ch>& engine){
        std::vector<float> input;
        while(const auto n=file.read(input,4096))engine.push(input.data(),n);
        engine.finish();
    };
    if(o.speed<0.){
        TrackHistory<Ch> history;
        {
            Engine<float,Ch> engine(file.fs,o.config,history);
            analyzeFile(engine);
        }
        TrackPlayer<Ch> player(file.fs);
        const auto range=history.bounds();
        player.seek(range.last);
        typename TrackHistory<Ch>::Slice slice;
        I64 count=0;
        while(history.read(player.position(true),true,range.epoch,slice)){
            const auto b=player.play(slice,true,o.warp,range.first,tickSamples(file.fs),o.config.formants);
            if(b.frames)output.write(b.data,b.frames);
            count+=b.frames;
        }
        return count;
    }
    Engine<float,Ch> engine(file.fs,o.config,[&](double){return o.warp;},
        [&](const float* data,std::size_t n){output.write(data,n);});
    analyzeFile(engine);
    return engine.outputFrames();
}
int mainProgram(int argc,char** argv){
    auto o=parse(argc,argv);
    if(o.help){help();return 0;}
    const bool encoding=!o.encodeFile.empty();
    const bool decoding=!o.decodeFile.empty()||(!encoding&&!o.ui&&o.paths.size()==2&&trackcodec::isSbs(o.paths[0]));
    if(encoding||decoding){
        if(o.ui||o.outputLoopback)throw std::invalid_argument("Codec export is a command-line operation");
        std::string source,dest;
        if(encoding){
            if(o.paths.size()>1)throw std::invalid_argument("Use --encode INPUT [OUTPUT.sbs]");
            if(o.paths.size()==1&&trackcodec::isSbs(o.encodeFile)&&!trackcodec::isSbs(o.paths[0])){
                source=o.paths[0];dest=o.encodeFile;
            }else{
                source=o.encodeFile;
                if(o.paths.size()==1)dest=o.paths[0];
                else{auto p=std::filesystem::path(source);p.replace_extension(".sbs");dest=p.string();}
            }
            if(trackcodec::isSbs(source)||!trackcodec::isSbs(dest))throw std::invalid_argument("Encode audio to a .sbs destination");
            if(o.speed!=1.||o.warp.pitch!=1.||o.config.formants!=0.)throw std::invalid_argument("Encode source-time tracks; apply speed/pitch while decoding");
        }else{
            if(!o.decodeFile.empty()){
                if(o.paths.size()>1)throw std::invalid_argument("Use --decode INPUT.sbs [OUTPUT.wav]");
                source=o.decodeFile;
                if(o.paths.empty()){auto p=std::filesystem::path(source);p.replace_extension(".decoded.wav");dest=p.string();}
                else dest=o.paths[0];
            }else{source=o.paths[0];dest=o.paths[1];}
            if(o.speed==0.||o.config.formants!=0.)throw std::invalid_argument("SBS export requires nonzero speed; formant envelope not stored in SBS1");
        }
        if(samePath(source,dest))throw std::invalid_argument("Input and output paths coincide");
        if(encoding){
            AudioReader input(source);
            if(o.explicitRate&&o.fs!=input.fs)throw std::invalid_argument("--rate must match source");
            if(input.ch==1)trackcodec::encode<1>(input,o.config,dest,o.codecGainBits,o.codecFrequencyBits,o.codecPhaseBits,o.codecTolerance,o.codecBitrate);
            else trackcodec::encode<2>(input,o.config,dest,o.codecGainBits,o.codecFrequencyBits,o.codecPhaseBits,o.codecTolerance,o.codecBitrate);
        }else{
            std::ifstream in(source,std::ios::binary);
            if(!in)throw std::runtime_error("Cannot open SBS file");
            auto h=trackcodec::readHeader(in);
            if(o.explicitRate&&o.fs!=h.rate)throw std::invalid_argument("--rate must match source");
            if(h.ch==1)trackcodec::decode<1>(in,h,dest,o.warp,o.speed);
            else trackcodec::decode<2>(in,h,dest,o.warp,o.speed);
        }
        return 0;
    }
#ifdef SBSMS_SDL
    if(o.paths.empty())o.ui=true;
#endif
    if(o.help || (o.paths.empty()&&!o.ui)){help();return 0;}
    if(o.ui){
#ifdef SBSMS_SDL
        player::run(o);
        return 0;
#else
        throw std::runtime_error(std::string(o.outputLoopback?"--fb":"--ui")+" requires the SDL2 build (SBSMS_UI=ON)");
#endif
    }
    if(o.paths.size()!=2)throw std::invalid_argument("Supply an input and output audio file");
    if(o.speed==0.)throw std::invalid_argument("Zero speed sustains indefinitely in --ui. A file export needs a nonzero speed");
    if(samePath(o.paths[0],o.paths[1]))throw std::invalid_argument("Input and output paths coincide");
    const auto format=outputFormat(o.paths[1]);
    using Clock=std::chrono::steady_clock;
    const auto inputStart=Clock::now();
    AudioReader input(o.paths[0]);
    if(o.explicitRate && o.fs!=input.fs)throw std::invalid_argument("--rate must match the input sample rate");
    if(!format.mux && input.hasExactLength() &&
       std::llround(input.frames*static_cast<long double>(o.warp.stretch))*input.ch*4>0xffffffffu-36)
        throw std::runtime_error("Output would exceed the RIFF limit");
    StagedAudioFile staged(o.paths[1]);
    I64 frames;
    {
        AudioWriter output(staged.workingPath(),input.fs,input.ch,format);
        frames=input.ch==1 ? convert<1>(o,input,output) : convert<2>(o,input,output);
        output.finish();
    }
    staged.publish();
    const auto end=Clock::now();
    using Milliseconds=std::chrono::duration<double,std::milli>;
    std::cerr<<"CPU, mapping "<<mappingLetter(o.config.mapping)<<", "<<input.samplesRead()<<" -> "<<frames<<" sample frames";
    if(format.mux)std::cerr<<" at "<<input.fs<<" Hz before encoding";
    std::cerr<<std::fixed<<std::setprecision(2)<<", export "<<Milliseconds(end-inputStart).count()<<" ms\n";
    return 0;
}

} // namespace sbsms_live

int main(int argc, char** argv) {
    try {
        return sbsms_live::mainProgram(argc, argv);
    } catch (const std::exception& e) {
        std::cerr << "sbsms: " << e.what() << '\n';
        return 1;
    }
}
