#pragma once

#include "dsp.h"
#include <string>

namespace sbsms_live {

inline constexpr char appTitle[] = "SBSMS Live 1.2.0";

struct Options {
    Config config;
    Warp warp;
    double speed=1.;
    double returnLevel=0.;
    std::string feedbackSink,encodeFile,decodeFile;
    int codecGainBits=9,codecFrequencyBits=16,codecPhaseBits=3,codecTolerance=2,codecBitrate=256;
    int fs=48000, historySeconds=1024;
    bool ui=false, outputLoopback=false, explicitRate=false, help=false;
    std::vector<std::string> paths;
};

namespace player { void run(const Options& options); }

} // namespace sbsms_live
