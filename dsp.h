#pragma once

#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace sbsms_live {

using I64 = std::int64_t;
constexpr double pi = 3.1415926535897932384626433832795, tau = 2 * pi;
constexpr int trackingHz=360;
constexpr int windowLookaheadTicks=12, bassConfirmationTicks=3, delayTicks=18;
static_assert(windowLookaheadTicks+1+bassConfirmationTicks<=delayTicks);
inline double wrap(double p) {
    return std::remainder(p, tau);
}
inline double sq(double v) {
    return v * v;
}
inline I64 boundary(I64 frame, int fs, int tickHz=trackingHz) {
    return (frame * fs + tickHz / 2) / tickHz;
}
template<class R> struct Pair {
    R x{}, y{};
};
template<class R> Pair<R> multiply(Pair<R> a, Pair<R> b) {
    return {a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x};
}

constexpr double maxSpeed=8.,maxStretch=128.,minSpeed=1./maxStretch;
constexpr int maxPitchOctaves=4;
constexpr double maxPitchRatio=1<<maxPitchOctaves,minPitchRatio=1./maxPitchRatio;
#ifndef SBSMS_GAIN_KNOTS
#define SBSMS_GAIN_KNOTS 9
#endif
#ifndef SBSMS_GAIN_PASSES
#define SBSMS_GAIN_PASSES 3
#endif
constexpr int segments=SBSMS_GAIN_KNOTS-1, fitPasses=SBSMS_GAIN_PASSES;
static_assert((segments==4 || segments==8) && fitPasses>0);
constexpr int gainStride=8/segments; // source prior and playback taper use eight subdivisions
constexpr int maxTracks=512;
constexpr int tickSamples(int rate){return (rate+trackingHz-1)/trackingHz;}

enum class SpectrumMapping { reference, jointCrossover, fineTreble, localTreble };
constexpr SpectrumMapping defaultMapping = SpectrumMapping::localTreble;
constexpr bool fineWindows(SpectrumMapping mapping) {
    return mapping==SpectrumMapping::fineTreble || mapping==SpectrumMapping::localTreble;
}
constexpr bool jointTracking(SpectrumMapping mapping) {
    return mapping != SpectrumMapping::reference;
}
constexpr char mappingLetter(SpectrumMapping mapping) {
    return !jointTracking(mapping) ? 'A' : mapping==SpectrumMapping::localTreble ? 'G' :
           mapping==SpectrumMapping::fineTreble ? 'F' : 'E';
}
struct Config {
    int threads=4; // Includes the DSP caller.
    double formants=0.; // Fraction of the source envelope correction in dB.
    SpectrumMapping mapping=defaultMapping;
};
// A batch belongs to the current processing tick. The caller helps with its jobs
// and waits only for those jobs. Workers never queue audio packets or future ticks.
class TickWorkers {
    std::mutex mutex;
    std::condition_variable ready,finished;
    std::vector<std::thread> workers;
    std::function<void(int)> job;
    std::atomic<int> next{0};
    int count=0,pending=0;
    std::size_t generation=0;
    bool stopping=false;
    std::exception_ptr failure;
    inline static thread_local TickWorkers* current=nullptr;

    void help() {
        Binding nested(nullptr);
        try {
            for(;;) {
                const int i=next.fetch_add(1,std::memory_order_relaxed);
                if(i>=count) return;
                job(i);
            }
        } catch(...) {
            std::lock_guard<std::mutex> lock(mutex);
            if(!failure) failure=std::current_exception();
            next.store(count,std::memory_order_relaxed);
        }
    }
    void worker() {
        std::unique_lock<std::mutex> lock(mutex);
        std::size_t seen=0;
        for(;;) {
            ready.wait(lock,[&]{return stopping || seen!=generation;});
            if(stopping) return;
            seen=generation;
            lock.unlock();help();lock.lock();
            if(--pending==0) finished.notify_one();
        }
    }
    template<class F> void dispatch(int size,F&& f) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            // The caller joins before this stack-owned callable expires.
            job=std::ref(f);count=size;pending=int(workers.size());
            failure=nullptr;next.store(0,std::memory_order_relaxed);++generation;
        }
        ready.notify_all();
        help();
        std::unique_lock<std::mutex> lock(mutex);
        finished.wait(lock,[&]{return pending==0;});
        job={};
        if(failure) std::rethrow_exception(failure);
    }
public:
    struct Binding {
        TickWorkers* previous;
        explicit Binding(TickWorkers* p):previous(current) {current=p;}
        ~Binding() {current=previous;}
    };
    void start(int total) {
        for(int i=1;i<total;++i) workers.emplace_back([this]{worker();});
    }
    ~TickWorkers() {
        {std::lock_guard<std::mutex> lock(mutex);stopping=true;}
        ready.notify_all();
        for(auto& t:workers) t.join();
    }
    int size() const {return 1+int(workers.size());}
    template<class F> static void ranges(std::size_t items,std::size_t grain,F&& f) {
        if(items<=0) return;
        auto* p=current;
        if(!p || p->workers.empty() || items<=grain) {f(0,items);return;}
        const std::size_t target=2*p->size();
        const std::size_t width=std::max(grain,1+(items-1)/target);
        p->dispatch(int(1+(items-1)/width),[&](int j){
            const auto first=j*width;
            f(first,first+std::min(width,items-first));
        });
    }
    template<class F> static void sampleTiles(int frames,std::size_t voices,F&& f) {
        // A cubic-phase oscillator already restarts every 64 samples.
        // A tile therefore starts at precisely the same phase as in the full packet.
        if(voices*std::size_t(frames)<8192 || !current || current->workers.empty()) {f(0,frames);return;}
        ranges((frames+63)/64,1,[&](int a,int b){f(64*a,std::min(frames,64*b));});
    }
};

template<class T> class Ring {
    std::vector<T> a;
    std::size_t mask;
    I64 next_ = 0;
public:
    explicit Ring(std::size_t needed) {
        std::size_t count = 2;
        while (count < needed) count *= 2;
        a.resize(count);
        mask = count - 1;
    }
    void push(const T& v) {
        a[std::size_t(next_++)&mask] = v;
    }
    I64 next() const {
        return next_;
    }
    const T& operator[](I64 i) const {
        if (i < 0) {
            static const T zero{};
            return zero;
        }
        if (i >= next_ || next_ - i > I64(a.size())) throw std::logic_error("Read outside retained audio");
        return a[std::size_t(i)&mask];
    }
};
template<int Ch> using AudioRing=Ring<std::array<float,Ch>>;

inline std::size_t sourceHistorySize(int rate) {
    if (rate < 8000 || rate > 192000)
        throw std::invalid_argument("Use 8000–192000 Hz");
    // The earliest uncommitted interval still needs its own analysis history.
    return std::size_t(std::max<I64>(1024, rate/2+boundary(delayTicks,rate)));
}
struct Track {
    I64 id=0,partner=0;
    int hits=0;
    bool detail=false;
    double t=0, f=0, slope=0, power=0;
    double first=0, lastMeasured=0, lastSupported=0;
    double estimateHz=0., trendHzPerSecond=0., predictionErrorHz=0., crossingUntil=0.;
    double attack=-1.,attackWeight=0.;
    std::array<double,2> amp{},phase{};
    double frequency(double when)const{return std::max(0.,f+slope*(when-t));}
    double angle(int c,double when)const{
        const double dt=when-t;
        return wrap(phase[c]+tau*dt*(f+.5*slope*dt));
    }
};
using Tracks=std::vector<Track>;
struct Warp {
    double stretch = 1, pitch = 1;
};
using Automation = std::function<Warp(double)>;
// A quarter-dB log-amplitude grid over the low and middle spectrum. Only
// differences within a frame are used, so its absolute level cancels.
struct FormantEnvelope {
    static constexpr int points=65;
    std::array<std::uint8_t,points> level{};
    double at(double bin)const {
        const int i=std::min(int(bin),points-2);
        return level[i]+(bin-i)*(int(level[i+1])-level[i]);
    }
    static double ceiling(int rate){return std::min(6000.,rate*.5);}
};
struct FormantSpan {
    FormantEnvelope left{},right{};
    double gain(double hz,double shifted,double time,int rate,double amount=1.)const{
        const double top=FormantEnvelope::ceiling(rate),lowest=std::min(hz,shifted),highest=std::max(hz,shifted);
        if(amount==0. || hz==shifted || lowest<=80. || highest>=top)return 1.;
        const double scale=(FormantEnvelope::points-1)/top;
        const double a=hz*scale,b=shifted*scale;
        const double l=left.at(b)-left.at(a),r=right.at(b)-right.at(a);
        const double weight=std::min({1.,(lowest-80.)/120.,(top-highest)/(.15*top)});
        return std::exp2(amount*(weight*std::clamp((l+time*(r-l))/24.,-2.,2.)));
    }
};

} // namespace sbsms_live
