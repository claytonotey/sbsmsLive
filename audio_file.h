#pragma once

#include "dsp.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <sstream>
#include <string>

namespace sbsms_live {

// File codecs run outside the DSP engine. A file producer only reads forward.
struct WaveReader {
    std::ifstream file;
    int fs = 0, ch = 0, format = 0, bits = 0, align = 0;
    I64 remaining = 0, frames = 0;
    std::vector<unsigned char> readBuffer;
    static unsigned le16(const unsigned char* s) {
        return s[0] | unsigned(s[1]) << 8;
    }
    static std::uint32_t le32(const unsigned char* s) {
        return le16(s) | (std::uint32_t(le16(s + 2)) << 16);
    }
    void readExact(char* p, std::size_t n) {
        if (!file.read(p, std::streamsize(n))) throw std::runtime_error("Truncated WAV");
    }
    explicit WaveReader(const std::string& path) : file(path, std::ios::binary) {
        if (!file) throw std::runtime_error("Cannot open input audio file " + path);
    }
    bool readHeader() {
        char hdr[12];
        if (!file.read(hdr, 12) || std::memcmp(hdr, "RIFF", 4) || std::memcmp(hdr + 8, "WAVE", 4))
            return false;
        for (;;) {
            unsigned char head[8];
            readExact((char*) head, 8);
            const auto n = le32(head + 4);
            if (!std::memcmp(head, "fmt ", 4)) {
                if (n < 16 || n > 65536) throw std::runtime_error("Bad WAV format chunk");
                std::vector<unsigned char> d(n);
                readExact((char*) d.data(), n);
                format = int(le16(d.data()));
                ch = int(le16(d.data() + 2));
                fs = int(le32(d.data() + 4));
                align = int(le16(d.data() + 12));
                bits = int(le16(d.data() + 14));
                if (format == 65534 && n >= 40) format = int(le16(d.data() + 24));
                if (n&1) file.ignore(1);
            } else if (!std::memcmp(head, "data", 4)) {
                if (ch > 2 || (format != 0 && format != 1 && format != 3)) return false;
                if ((ch != 1 && ch != 2) || fs < 8000 || fs > 192000 || align != ch * ((bits + 7) / 8) ||
                    !((format == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) || (format == 3 && (bits == 32 || bits == 64))) || n % align)
                    throw std::runtime_error("Expected mono/stereo PCM or IEEE-float WAV at 8–192 kHz");
                remaining = n;
                frames = remaining / align;
                return true;
            } else {
                file.seekg(std::streamoff(n) + (n&1), std::ios::cur);
                if (!file) throw std::runtime_error("Invalid WAV chunk");
            }
        }
    }
    std::size_t read(std::vector<float>& out, std::size_t maxFrames) {
        auto count = std::min<I64>(remaining / align, I64(maxFrames));
        auto& d=readBuffer;
        d.resize(std::size_t(count)*align);
        if (count) readExact((char*) d.data(), d.size());
        remaining -= d.size();
        out.resize(std::size_t(count) * ch);
        for (std::size_t i = 0; i < out.size(); ++i) {
            const auto* p = d.data() + i * (bits / 8);
            double x = 0;
            if (format == 3) {
                if (bits == 32) {
                    auto u = le32(p);
                    float y;
                    std::memcpy(&y, &u, 4);
                    x = y;
                } else {
                    std::uint64_t u = le32(p) | (std::uint64_t(le32(p + 4)) << 32);
                    std::memcpy(&x, &u, 8);
                }
            }
            else if (bits == 8) x = (int(p[0]) - 128) / 128.;
            else {
                const int bytes = bits / 8;
                std::int64_t u = 0;
                for (int j = 0; j < bytes; ++j) u |= I64(p[j]) << (8 * j);
                const I64 sign = I64(1) << (bits - 1);
                if (u&sign) u -= 2 * sign;
                x = double(u) / double(sign);
            }
            out[i] = std::isfinite(x) ? float(x) : 0.f;
        }
        return std::size_t(count);
    }
};
// One local child and one binary pipe. Paths are passed as individual arguments.
class CodecPipe {
    std::string program;
#ifdef _WIN32
    HANDLE pipe=nullptr,process=nullptr;
    static std::wstring quote(const std::string& arg) {
        std::wstring out=L"\"";
        std::size_t slashes=0;
        for(wchar_t c:std::filesystem::path(arg).wstring()) {
            if(c==L'\\'){++slashes;continue;}
            out.append(c==L'"'?2*slashes+1:slashes,L'\\');
            out+=c;slashes=0;
        }
        out.append(2*slashes,L'\\');
        return out+L'"';
    }
#else
    int pipe=-1;
    pid_t process=-1;
#endif
    int closeAndWait(bool cancel) noexcept {
#ifdef _WIN32
        if(!process)return 0;
        if(cancel)TerminateProcess(process,1);
        CloseHandle(pipe);
        DWORD code=1;
        if(WaitForSingleObject(process,INFINITE)==WAIT_OBJECT_0)GetExitCodeProcess(process,&code);
        CloseHandle(process);process=nullptr;
        return int(code);
#else
        if(process<0)return 0;
        if(cancel)kill(process,SIGKILL);
        close(pipe);
        int status=0;
        pid_t done;
        do{done=waitpid(process,&status,0);}while(done<0 && errno==EINTR);
        process=-1;
        return done>=0 && WIFEXITED(status)?WEXITSTATUS(status):-1;
#endif
    }
public:
    enum class Mode { read,write };
    CodecPipe(const std::vector<std::string>& args,Mode mode):program(args.front()) {
        const bool reading=mode==Mode::read;
#ifdef _WIN32
        std::wstring command;
        for(const auto& arg:args){if(!command.empty())command+=L' ';command+=quote(arg);}
        SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES),nullptr,TRUE};
        HANDLE reader,writer;
        if(!CreatePipe(&reader,&writer,&security,0))throw std::runtime_error("Cannot create audio codec pipe");
        pipe=reading?reader:writer;
        STARTUPINFOW start{};start.cb=sizeof(start);start.dwFlags=STARTF_USESTDHANDLES;
        start.hStdInput=reading?GetStdHandle(STD_INPUT_HANDLE):reader;
        start.hStdOutput=reading?writer:GetStdHandle(STD_OUTPUT_HANDLE);
        start.hStdError=GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION info{};
        const bool ok=SetHandleInformation(pipe,HANDLE_FLAG_INHERIT,0)
            && CreateProcessW(nullptr,command.data(),nullptr,nullptr,TRUE,0,nullptr,nullptr,&start,&info);
        CloseHandle(reading?writer:reader);
        if(!ok){CloseHandle(pipe);throw std::runtime_error("Cannot start "+program+" (install FFmpeg and check PATH)");}
        CloseHandle(info.hThread);process=info.hProcess;
#else
        std::vector<char*> argv;
        for(const auto& arg:args)argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        int fd[2];
#ifdef SOCK_CLOEXEC
        if(socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,fd)<0)
#else
        if(socketpair(AF_UNIX,SOCK_STREAM,0,fd)<0)
#endif
            throw std::runtime_error("Cannot create audio codec pipe");
        const int target=reading?STDOUT_FILENO:STDIN_FILENO;
        posix_spawn_file_actions_t actions;
        int error=posix_spawn_file_actions_init(&actions);
        if(!error){
#ifndef SOCK_CLOEXEC
            if(fcntl(fd[0],F_SETFD,FD_CLOEXEC)<0 || fcntl(fd[1],F_SETFD,FD_CLOEXEC)<0)error=errno;
#endif
#if defined(SO_NOSIGPIPE) && !defined(MSG_NOSIGNAL)
            const int on=1;
            if(setsockopt(fd[0],SOL_SOCKET,SO_NOSIGPIPE,&on,sizeof(on))<0)error=errno;
#endif
            if(!error)error=posix_spawn_file_actions_addclose(&actions,fd[0]);
            if(!error)error=posix_spawn_file_actions_adddup2(&actions,fd[1],target);
            if(!error && fd[1]!=target)error=posix_spawn_file_actions_addclose(&actions,fd[1]);
            if(!error)error=posix_spawnp(&process,argv[0],&actions,nullptr,argv.data(),::environ);
            posix_spawn_file_actions_destroy(&actions);
        }
        close(fd[1]);
        if(error){
            close(fd[0]);
            throw std::runtime_error("Cannot start "+program+" ("+std::strerror(error)+"). Install FFmpeg and check PATH");
        }
        pipe=fd[0];
#endif
    }
    CodecPipe(const CodecPipe&)=delete;
    ~CodecPipe(){closeAndWait(true);}
    std::size_t readSome(void* dst,std::size_t capacity) {
#ifdef _WIN32
        DWORD n=0;
        if(ReadFile(pipe,dst,DWORD(capacity),&n,nullptr))return n;
        if(GetLastError()==ERROR_BROKEN_PIPE)return 0;
#else
        ssize_t n;
        do{n=recv(pipe,dst,capacity,0);}while(n<0 && errno==EINTR);
        if(n>=0)return std::size_t(n);
#endif
        throw std::runtime_error("Failed reading from "+program);
    }
    void writeAll(const void* src,std::size_t bytes) {
        const char* p=static_cast<const char*>(src);
        while(bytes){
#ifdef _WIN32
            DWORD n=0;
            if(!WriteFile(pipe,p,DWORD(bytes),&n,nullptr) || !n)
#else
#ifdef MSG_NOSIGNAL
            constexpr int flags=MSG_NOSIGNAL;
#else
            constexpr int flags=0;
#endif
            const auto n=send(pipe,p,bytes,flags);
            if(n<0 && errno==EINTR)continue;
            if(n<=0)
#endif
                throw std::runtime_error("Audio encoder stopped accepting samples");
            bytes-=std::size_t(n);p+=n;
        }
    }
    void finish() {
        const int code=closeAndWait(false);
        if(code)throw std::runtime_error(program+" failed (exit "+std::to_string(code)+")");
    }
};

inline const char* pcmPipeFormat() {
    const std::uint16_t one=1;
    return *reinterpret_cast<const unsigned char*>(&one)?"f32le":"f32be";
}
class AudioReader {
    std::unique_ptr<WaveReader> wave;
    std::unique_ptr<CodecPipe> decoder;
    I64 decoded=0;
public:
    int fs=0,ch=0;
    I64 frames=-1; // exact for native WAV, otherwise a duration hint for the initial timeline
    explicit AudioReader(const std::string& path):wave(std::make_unique<WaveReader>(path)) {
        if(wave->readHeader()){fs=wave->fs;ch=wave->ch;frames=wave->frames;return;}
        wave.reset();
        const auto input=std::filesystem::absolute(path).string();
        CodecPipe probe({"ffprobe","-v","error","-select_streams","a:0","-show_entries",
                         "stream=sample_rate,channels,codec_name,duration:format=format_name,duration",input},
                        CodecPipe::Mode::read);
        std::string details;
        char buf[512];
        while(auto n=probe.readSome(buf,sizeof(buf)))details.append(buf,n);
        probe.finish();
        std::istringstream info(details);
        double trackSeconds=-1,containerSeconds=-1;
        bool inFormat=false,aac=false,mov=false;
        for(std::string line;std::getline(info,line);){
            if(!line.empty() && line.back()=='\r')line.pop_back();
            if(line=="[FORMAT]"){inFormat=true;continue;}
            const auto eq=line.find('=');
            if(eq==std::string::npos)continue;
            const auto key=line.substr(0,eq),value=line.substr(eq+1);
            if(value=="N/A")continue;
            if(key=="sample_rate")fs=std::stoi(value);
            else if(key=="channels")ch=std::stoi(value);
            else if(key=="duration")(inFormat?containerSeconds:trackSeconds)=std::stod(value);
            else if(key=="codec_name")aac=value=="aac";
            else if(key=="format_name")mov=(","+value+",").find(",mov,")!=std::string::npos;
        }
        if(ch<=0)throw std::runtime_error("No audio stream in "+path);
        if(fs<8000 || fs>192000)throw std::runtime_error("Input audio sample rate must be 8000–192000 Hz");
        ch=std::min(ch,2);
        const double seconds=trackSeconds>=0?trackSeconds:containerSeconds;
        if(seconds>=0 && seconds<double(std::numeric_limits<I64>::max())/fs)frames=std::llround(seconds*fs);
        std::vector<std::string> args{"ffmpeg","-nostdin","-v","error","-xerror","-filter_threads","1",
            "-i",input,"-map","0:a:0","-ar",std::to_string(fs),"-ac",std::to_string(ch)};
        // The MOV edit list can end partway through the last decoded AAC frame.
        if(mov && aac && trackSeconds>0 && frames>0)args.insert(args.end(),{"-af","atrim=end_sample="+std::to_string(frames)});
        args.insert(args.end(),{"-f",pcmPipeFormat(),"pipe:1"});
        decoder=std::make_unique<CodecPipe>(args,CodecPipe::Mode::read);
    }
    bool hasExactLength()const{return bool(wave);}
    I64 samplesRead()const{return decoded;}
    I64 timelineEnd(I64 ready,bool complete)const{return complete?ready:std::max(ready,frames);}
    std::size_t read(std::vector<float>& out,std::size_t capacity) {
        std::size_t count=0;
        if(wave)count=wave->read(out,capacity);
        else if(decoder){
            const auto frameBytes=ch*sizeof(float);
            out.resize(capacity*ch);
            char* data=reinterpret_cast<char*>(out.data());
            std::size_t used=0,bytes=capacity*frameBytes;
            while(used<bytes){
                const auto n=decoder->readSome(data+used,bytes-used);
                if(!n){decoder->finish();decoder.reset();break;}
                used+=n;
            }
            if(used%frameBytes)throw std::runtime_error("Decoder returned a partial audio frame");
            count=used/frameBytes;
            out.resize(count*ch);
            for(float& x:out)if(!std::isfinite(x))x=0.f;
        }
        decoded+=I64(count);
        return count;
    }
};

class WaveWriter {
    std::ofstream out;
    int fs, ch;
    std::uint64_t count = 0;
    void u32(std::uint32_t n) {
        char p[4] = {char(n), char(n >> 8), char(n >> 16), char(n >> 24)};
        out.write(p, 4);
    }
    void u16(int n) {
        char p[2] = {char(n), char(n >> 8)};
        out.write(p, 2);
    }
public:
    WaveWriter(const std::string& path, int rate, int channels) : out(path, std::ios::binary), fs(rate), ch(channels) {
        if (!out) throw std::runtime_error("Cannot open output WAV");
        out.write("RIFF", 4);
        u32(0);
        out.write("WAVEfmt ", 8);
        u32(16);
        u16(3);
        u16(ch);
        u32(fs);
        u32(fs * ch * 4);
        u16(ch * 4);
        u16(32);
        out.write("data", 4);
        u32(0);
    }
    void write(const float* pcm, std::size_t n) {
        const auto bytes = n * ch * 4;
        if (count + bytes > 0xffffffffu - 36) throw std::runtime_error("Output exceeds RIFF size limit");
        out.write((const char*) pcm, std::streamsize(bytes));
        if (!out) throw std::runtime_error("WAV output write failed");
        count += bytes;
    }
    void finish() {
        out.seekp(4);
        u32(std::uint32_t(count + 36));
        out.seekp(40);
        u32(std::uint32_t(count));
        out.flush();
        if (!out) throw std::runtime_error("WAV header write failed");
    }
};
struct OutputFormat {
    const char *mux=nullptr,*codec=nullptr,*option=nullptr,*value=nullptr;
};
inline OutputFormat outputFormat(const std::string& path) {
    auto ext=std::filesystem::path(path).extension().string();
    for(char& c:ext)if(c>='A' && c<='Z')c=char(c-'A'+'a');
    if(ext.empty() || ext==".wav" || ext==".wave")return {};
    if(ext==".mp3")return {"mp3","libmp3lame","-q:a","2"};
    if(ext==".ogg" || ext==".oga")return {"ogg","libvorbis","-q:a","6"};
    if(ext==".opus")return {"opus","libopus","-b:a","160k"};
    if(ext==".flac")return {"flac","flac","-sample_fmt","s32"};
    if(ext==".aif" || ext==".aiff")return {"aiff","pcm_s24be"};
    if(ext==".m4a" || ext==".mp4")return {"mp4","aac","-b:a","192k"};
    if(ext==".aac")return {"adts","aac","-b:a","192k"};
    throw std::invalid_argument("Unknown output format "+ext+". Use WAV, FLAC, MP3, Ogg, Opus, M4A, AAC or AIFF");
}
class AudioWriter {
    int channels;
    std::unique_ptr<WaveWriter> wave;
    std::unique_ptr<CodecPipe> encoder;
public:
    AudioWriter(const std::string& path,int rate,int ch,OutputFormat format):channels(ch) {
        if(!format.mux){wave=std::make_unique<WaveWriter>(path,rate,ch);return;}
        std::vector<std::string> args{"ffmpeg","-nostdin","-v","error","-xerror","-n","-filter_threads","1",
            "-f",pcmPipeFormat(),"-ar",std::to_string(rate),"-ac",std::to_string(ch),"-i","pipe:0",
            "-map","0:a:0","-c:a",format.codec};
        if(format.option)args.insert(args.end(),{format.option,format.value});
        if(std::strcmp(format.mux,"mp4")==0)args.insert(args.end(),{"-movie_timescale",std::to_string(rate)});
        args.insert(args.end(),{"-f",format.mux,std::filesystem::absolute(path).string()});
        encoder=std::make_unique<CodecPipe>(args,CodecPipe::Mode::write);
    }
    void write(const float* pcm,std::size_t frames) {
        if(wave)wave->write(pcm,frames);
        else encoder->writeAll(pcm,frames*channels*sizeof(float));
    }
    void finish(){if(wave)wave->finish();else encoder->finish();}
};
class StagedAudioFile {
    std::filesystem::path destination, directory;
public:
    explicit StagedAudioFile(const std::string& path) : destination(path) {
        auto parent = destination.parent_path();
        if (parent.empty()) parent = ".";
        if (std::filesystem::is_directory(destination)) throw std::invalid_argument("Audio destination is a directory");
        std::random_device random;
        for (int attempt = 0; attempt < 32; ++attempt) {
            auto candidate = parent / (".sbsms-" + std::to_string(random()) + "-" + std::to_string(random()));
            if (std::filesystem::create_directory(candidate)) {
                directory = std::move(candidate);
                return;
            }
        }
        throw std::runtime_error("Cannot reserve temporary audio destination");
    }
    std::string workingPath() const {
        return (directory / "audio").string();
    }
    void publish() {
        std::filesystem::rename(workingPath(), destination);
    }
    ~StagedAudioFile() {
        std::error_code ec;
        std::filesystem::remove(directory / "audio", ec);
        std::filesystem::remove(directory, ec);
    }
    StagedAudioFile(const StagedAudioFile&) = delete;
};
inline bool samePath(const std::string& a, const std::string& b) {
    std::error_code ec;
    if (std::filesystem::exists(a, ec) && std::filesystem::exists(b, ec) && std::filesystem::equivalent(a, b, ec)) return true;
    return std::filesystem::weakly_canonical(a) == std::filesystem::weakly_canonical(b);
}

} // namespace sbsms_live
