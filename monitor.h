#pragma once

#include <pulse/pulseaudio.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>

namespace sbsms_live::player {

// All Pulse calls, including callbacks, run on the existing analysis thread.
// SDL owns playback. Its default capture device can be the microphone even
// when the server has an output monitor, so it never opens the loopback.
class OutputMonitor {
    using Clock=std::chrono::steady_clock;
    using Operation=std::unique_ptr<pa_operation,decltype(&pa_operation_unref)>;
    static constexpr std::size_t stride=2*sizeof(float);
    std::unique_ptr<pa_mainloop,decltype(&pa_mainloop_free)> loop{pa_mainloop_new(),pa_mainloop_free};
    std::unique_ptr<pa_context,decltype(&pa_context_unref)> context{nullptr,pa_context_unref};
    std::unique_ptr<pa_stream,decltype(&pa_stream_unref)> stream{nullptr,pa_stream_unref};
    Clock::time_point deadline=Clock::now()+std::chrono::seconds(3);
    std::string sink,source;
    const unsigned char* fragment=nullptr;
    std::size_t remaining=0;

    [[noreturn]] void fail(const std::string& step) const {
        const int error=context?pa_context_errno(context.get()):0;
        throw std::runtime_error(step+(error?" ("+std::string(pa_strerror(error))+")":""));
    }
    void pump(){
        // A header and its payload can arrive in different iterations. Drain
        // pending server work before the producer decides to sleep for 1 ms.
        for(int pass=0;pass<64;++pass){
            const int events=pa_mainloop_iterate(loop.get(),0,nullptr);
            if(events<0)fail("Audio server stopped");
            if(!events)break;
        }
        if(!PA_CONTEXT_IS_GOOD(pa_context_get_state(context.get())))fail("Lost PipeWire-Pulse or PulseAudio");
    }
    template<class Ready> void waitFor(Ready ready,const char* what){
        while(!ready()){
            if(Clock::now()>=deadline)throw std::runtime_error(std::string("Timed out ")+what);
            pump();
            if(!ready())std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    void query(pa_operation* request,const char* what){
        Operation op(request,pa_operation_unref);
        if(!op)fail(what);
        waitFor([&]{return pa_operation_get_state(op.get())!=PA_OPERATION_RUNNING;},what);
        if(pa_operation_get_state(op.get())!=PA_OPERATION_DONE)fail(what);
    }
public:
    OutputMonitor(int rate,const std::string& selected):sink(selected){
        if(!loop)fail("Cannot create PulseAudio main loop");
        context.reset(pa_context_new(pa_mainloop_get_api(loop.get()),"SBSMS output monitor"));
        auto* c=context.get();
        if(!c || pa_context_connect(c,nullptr,PA_CONTEXT_NOAUTOSPAWN,nullptr)<0)
            fail("Cannot connect to PipeWire-Pulse or PulseAudio");
        waitFor([&]{return pa_context_get_state(c)==PA_CONTEXT_READY;},"connecting to the audio server");
        if(sink.empty()){
            query(pa_context_get_server_info(c,[](pa_context*,const pa_server_info* info,void* data){
                if(info && info->default_sink_name)static_cast<OutputMonitor*>(data)->sink=info->default_sink_name;
            },this),"reading the default output");
            if(sink.empty())fail("No default output on the audio server");
        }
        // Query the real monitor name. Do not infer it from the output's display label.
        query(pa_context_get_sink_info_by_name(c,sink.c_str(),[](pa_context*,const pa_sink_info* info,int end,void* data){
            if(!end && info && info->monitor_source_name)
                static_cast<OutputMonitor*>(data)->source=info->monitor_source_name;
        },this),"looking up the output monitor");
        if(source.empty())fail("No monitor for output "+sink+". Check pactl list short sinks");
        const pa_sample_spec spec{PA_SAMPLE_FLOAT32NE,std::uint32_t(rate),2};
        stream.reset(pa_stream_new(c,"SBSMS stereo loopback",&spec,nullptr));
        if(!stream)fail("Cannot create stereo recording stream");
        constexpr auto automatic=std::uint32_t(-1);
        const pa_buffer_attr buffers{automatic,automatic,automatic,automatic,std::uint32_t((rate+119)/120*stride)};
        const auto flags=pa_stream_flags_t(PA_STREAM_DONT_MOVE|PA_STREAM_ADJUST_LATENCY);
        if(pa_stream_connect_record(stream.get(),source.c_str(),&buffers,flags)<0)
            fail("Cannot record "+source);
        waitFor([&]{
            const auto state=pa_stream_get_state(stream.get());
            if(!PA_STREAM_IS_GOOD(state))fail("Cannot open monitor "+source);
            return state==PA_STREAM_READY;
        },"opening the output monitor");
        checkDevice();
    }
    ~OutputMonitor(){
        if(stream)pa_stream_disconnect(stream.get());
        if(context)pa_context_disconnect(context.get());
    }
    const std::string& name() const {return source;}
    void checkDevice() const {
        if(pa_stream_get_state(stream.get())!=PA_STREAM_READY)fail("Disconnected from "+source);
        const char* actual=pa_stream_get_device_name(stream.get());
        if(!actual || source!=actual)
            throw std::runtime_error("Expected monitor "+source+", server selected "+(actual?actual:"an unknown input"));
    }
    // One fragment can span multiple DSP blocks. Pulse holes carry time but no
    // samples, whereas a zero-size peek means there is nothing ready yet.
    std::size_t read(float* dst,std::size_t floats){
        pump();
        checkDevice();
        const std::size_t capacity=floats/2;
        std::size_t frames=0;
        while(frames<capacity){
            if(!remaining){
                const void* bytes=nullptr;
                if(pa_stream_peek(stream.get(),&bytes,&remaining)<0)fail("Cannot read "+source);
                if(!remaining)break;
                if(remaining%stride)throw std::runtime_error("Invalid stereo fragment from "+source);
                fragment=static_cast<const unsigned char*>(bytes);
            }
            const auto count=std::min(capacity-frames,remaining/stride);
            if(fragment){
                std::memcpy(dst+2*frames,fragment,count*stride);
                fragment+=count*stride;
            }else std::fill_n(dst+2*frames,2*count,0.f);
            frames+=count;
            remaining-=count*stride;
            if(!remaining && pa_stream_drop(stream.get())<0)fail("Cannot release samples from "+source);
        }
        return frames;
    }
};

} // namespace sbsms_live::player
