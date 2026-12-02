#include "monitor_output.hpp"
#include "monitor_pcm.hpp"

#include <XPLMSound.h>

#include <cstddef>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#include <windows.h>
#define XSL_FMOD_CALL __stdcall
#else
#include <dlfcn.h>
#define XSL_FMOD_CALL
#endif

// XPLMSound declares this entry point when the full FMOD header is available.
extern "C" XPLM_API void* XPLMGetFMODChannelGroup(XPLMAudioBus bus);

namespace xsl {
namespace {

struct FmodSystem;
struct FmodSound;
struct DeviceId {
    uint32_t first;
    uint16_t second, third;
    uint8_t tail[8];
};
static_assert(sizeof(DeviceId) == 16, "FMOD driver GUID ABI");
using ReadCallback = FMOD_RESULT (XSL_FMOD_CALL *)(FmodSound*, void*, unsigned);
using UnusedCallback = void (XSL_FMOD_CALL *)();

// The public FMOD 2.02 sound parameters, matching the layout used by X-Copilote.
struct StreamInfo {
    int size;
    unsigned length, file_offset;
    int channels, frequency, format;
    unsigned decode_frames;
    int initial_subsound, subsound_count;
    int* inclusion_list;
    int inclusion_count;
    ReadCallback read;
    UnusedCallback unused_sound_callbacks[2];
    const char *dls_name, *encryption_key;
    int max_polyphony;
    void* context;
    int suggested_type;
    UnusedCallback unused_file_callbacks[6];
    void* file_context;
    int file_buffer_size, channel_order;
    void* initial_sound_group;
    unsigned initial_seek_position, initial_seek_unit;
    int ignore_file_system;
    unsigned audio_queue_policy, midi_granularity;
    int nonblocking_thread;
    void* fsb_guid;
};
static_assert(sizeof(StreamInfo) == 224 && offsetof(StreamInfo, read) == 56 &&
              offsetof(StreamInfo, context) == 104, "FMOD 2.02 stream ABI");

template<typename Function>
bool bind(Function& function, const char* name) {
    if (function) return true;
#ifdef _WIN32
    FARPROC symbol = nullptr;
    for (const auto* library : {L"fmod.dll", L"fmod64.dll", L"fmodL.dll", L"fmodL64.dll",
                                L"fmodstudio.dll", L"fmodstudio64.dll"}) {
        const auto module = GetModuleHandleW(library);
        if (module && (symbol = GetProcAddress(module, name))) break;
    }
#else
    const auto symbol = dlsym(RTLD_DEFAULT, name);
#endif
    static_assert(sizeof(Function) == sizeof(symbol), "FMOD symbol ABI");
    std::memcpy(&function, &symbol, sizeof(symbol));
    return function != nullptr;
}

struct Fmod {
    FMOD_RESULT (XSL_FMOD_CALL *system)(void*, FmodSystem**) = nullptr;
    FMOD_RESULT (XSL_FMOD_CALL *version)(FmodSystem*, unsigned*) = nullptr;
    FMOD_RESULT (XSL_FMOD_CALL *driver)(FmodSystem*, int*) = nullptr;
    FMOD_RESULT (XSL_FMOD_CALL *driver_info)(FmodSystem*, int, char*, int, DeviceId*, int*, int*, int*) = nullptr;
    FMOD_RESULT (XSL_FMOD_CALL *create)(FmodSystem*, const char*, unsigned, StreamInfo*, FmodSound**) = nullptr;
    FMOD_RESULT (XSL_FMOD_CALL *play)(FmodSystem*, FmodSound*, void*, int, FMOD_CHANNEL**) = nullptr;
    FMOD_RESULT (XSL_FMOD_CALL *context)(FmodSound*, void**) = nullptr;
    FMOD_RESULT (XSL_FMOD_CALL *is_playing)(FMOD_CHANNEL*, int*) = nullptr;
    FMOD_RESULT (XSL_FMOD_CALL *stop)(FMOD_CHANNEL*) = nullptr;
    FMOD_RESULT (XSL_FMOD_CALL *release)(FmodSound*) = nullptr;

    bool load() {
        return bind(system, "FMOD_ChannelGroup_GetSystemObject") &&
            bind(version, "FMOD_System_GetVersion") && bind(driver, "FMOD_System_GetDriver") &&
            bind(driver_info, "FMOD_System_GetDriverInfo") && bind(create, "FMOD_System_CreateStream") &&
            bind(play, "FMOD_System_PlaySound") && bind(context, "FMOD_Sound_GetUserData") &&
            bind(is_playing, "FMOD_Channel_IsPlaying") && bind(stop, "FMOD_Channel_Stop") &&
            bind(release, "FMOD_Sound_Release");
    }
};

Fmod fmod;

FmodSystem* output_system(XPLMAudioBus bus) {
    const auto group = XPLMGetFMODChannelGroup(bus);
    FmodSystem* system = nullptr;
    return group && fmod.system(group, &system) == FMOD_OK ? system : nullptr;
}

bool device_id(FmodSystem* system, DeviceId& id) {
    const DeviceId empty{};
    int driver;
    return fmod.driver(system, &driver) == FMOD_OK &&
        fmod.driver_info(system, driver, nullptr, 0, &id, nullptr, nullptr, nullptr) == FMOD_OK &&
        std::memcmp(&id, &empty, sizeof(id)) != 0;
}

bool compatible(FmodSystem* system) {
    constexpr unsigned fmod_202 = 0x00020200;
    unsigned version = 0;
    return system && fmod.version(system, &version) == FMOD_OK && (version & ~0xffu) == fmod_202;
}

struct OutputPair {
    FmodSystem *main = nullptr, *radio = nullptr;

    AudioOutputs kind() const {
        if (!compatible(main) || (main != radio && !compatible(radio))) return AudioOutputs::unavailable;
        if (main == radio) return AudioOutputs::shared;
        DeviceId main_id{}, radio_id{};
        if (!device_id(main, main_id) || !device_id(radio, radio_id)) return AudioOutputs::unavailable;
        return std::memcmp(&main_id, &radio_id, sizeof(main_id)) == 0 ? AudioOutputs::shared : AudioOutputs::separate;
    }
};

OutputPair query_outputs() {
    if (!fmod.load()) return {};
    return {output_system(xplm_AudioInterior), output_system(xplm_AudioRadioPilot)};
}

} // namespace

struct MonitorOutput::Stream {
    MonitorPcm pcm;
    std::mutex producer;
    uint64_t session = 0;
    FmodSound* sound = nullptr;
    FMOD_CHANNEL* channel = nullptr;

    static FMOD_RESULT XSL_FMOD_CALL read(FmodSound* sound, void* output, unsigned bytes) {
        void* context = nullptr;
        if (fmod.context(sound, &context) == FMOD_OK && context)
            static_cast<Stream*>(context)->pcm.read(static_cast<int16_t*>(output), bytes / sizeof(int16_t));
        else std::memset(output, 0, bytes);
        return FMOD_OK;
    }
};

MonitorOutput::MonitorOutput() : stream_(std::make_unique<Stream>()) {}
MonitorOutput::~MonitorOutput() { stop(); }

AudioOutputs MonitorOutput::outputs() const { return query_outputs().kind(); }

const char* MonitorOutput::start(uint64_t session, bool radio, bool low_latency) {
    stop();
    const auto outputs = query_outputs();
    const auto kind = outputs.kind();
    if (kind == AudioOutputs::unavailable) return nullptr;
    auto system = radio && kind == AudioOutputs::separate ? outputs.radio : outputs.main;
    constexpr unsigned open_user = 0x400, mode_2d = 0x8, loop_off = 0x1;
    StreamInfo info{};
    info.size = sizeof(info);
    info.length = (max_samples + sample_rate) * sizeof(int16_t);
    info.channels = 1;
    info.frequency = sample_rate;
    info.format = FMOD_SOUND_FORMAT_PCM16;
    info.decode_frames = sample_rate / (low_latency ? 100 : 50);
    info.read = Stream::read;
    info.context = stream_.get();
    if (fmod.create(system, nullptr, open_user | mode_2d | loop_off, &info, &stream_->sound) != FMOD_OK ||
        !stream_->sound) {
        stream_->sound = nullptr;
        return nullptr;
    }
    // The FMOD system selects the device. A private channel in its master group
    // keeps the monitoring gain independent of the aircraft's COM bus effects.
    if (fmod.play(system, stream_->sound, nullptr, 0, &stream_->channel) != FMOD_OK || !stream_->channel) {
        stop();
        return nullptr;
    }
    {
        std::lock_guard lock(stream_->producer);
        stream_->session = session;
    }
    return kind == AudioOutputs::shared ? "shared" : radio ? "radio" : "main";
}

void MonitorOutput::stop() {
    {
        std::lock_guard lock(stream_->producer);
        stream_->session = 0;
    }
    if (stream_->channel) fmod.stop(stream_->channel);
    if (stream_->sound) fmod.release(stream_->sound);
    stream_->channel = nullptr;
    stream_->sound = nullptr;
    stream_->pcm.reset();
}

void MonitorOutput::stop(uint64_t session) {
    if (session && stream_->session == session) stop();
}

uint64_t MonitorOutput::session() const { return stream_->session; }

bool MonitorOutput::playing() const {
    int active = 0;
    return stream_->channel && fmod.is_playing(stream_->channel, &active) == FMOD_OK && active;
}

void MonitorOutput::offer(uint64_t session, std::string_view pcm) {
    std::lock_guard lock(stream_->producer);
    if (session && session == stream_->session) stream_->pcm.offer(pcm);
}

} // namespace xsl
