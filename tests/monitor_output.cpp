#include "monitor_output.hpp"
#include "monitor_pcm.hpp"

#include <XPLMSound.h>

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {

struct TestSound {
    using Read = FMOD_RESULT (*)(void*, void*, unsigned);
    Read read = nullptr;
    void* context = nullptr;
    unsigned decode_frames = 0;
    int rate = 0;
};

int main_device = 1, radio_device = 2;
bool available = false, separate_systems = true;
unsigned version = 0x00020200;
bool refused = false, stopped = false;
bool mixer_info_available = true;
int* played_device = nullptr;
TestSound sound;

void require_monitor(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

} // namespace

extern "C" {
XPLM_API void* XPLMGetFMODChannelGroup(XPLMAudioBus bus) {
    if (!available) return nullptr;
    return bus == xplm_AudioRadioPilot && separate_systems ? &radio_device : &main_device;
}
FMOD_RESULT FMOD_ChannelGroup_GetSystemObject(void* group, void** system) {
    *system = group;
    return FMOD_OK;
}
FMOD_RESULT FMOD_System_GetVersion(void*, unsigned* out) {
    *out = version;
    return FMOD_OK;
}
FMOD_RESULT FMOD_System_GetDriver(void* device, int* driver) {
    *driver = *static_cast<int*>(device);
    return FMOD_OK;
}
FMOD_RESULT FMOD_System_GetDriverInfo(void*, int driver, char*, int, void* id, int*, int*, int*) {
    std::memset(id, 0, 16);
    std::memcpy(id, &driver, sizeof(driver));
    return FMOD_OK;
}
FMOD_RESULT FMOD_System_GetDSPBufferSize(void* device, unsigned* frames, int*) {
    if (!mixer_info_available) return FMOD_RESULT(1);
    *frames = device == &radio_device ? 1024 : 256;
    return FMOD_OK;
}
FMOD_RESULT FMOD_System_GetSoftwareFormat(void* device, int* rate, int*, int*) {
    *rate = device == &radio_device ? 44100 : 48000;
    return FMOD_OK;
}
FMOD_RESULT FMOD_System_CreateStream(void*, const char*, unsigned, const char* info, void** out) {
    if (refused) return FMOD_RESULT(1);
    // The test decoder consumes the callback and user pointer from the 2.02 ABI.
    std::memcpy(&sound.rate, info + 16, sizeof(sound.rate));
    std::memcpy(&sound.decode_frames, info + 24, sizeof(sound.decode_frames));
    std::memcpy(&sound.read, info + 56, sizeof(sound.read));
    std::memcpy(&sound.context, info + 104, sizeof(sound.context));
    *out = &sound;
    return FMOD_OK;
}
FMOD_RESULT FMOD_System_PlaySound(void* device, void*, void*, int, FMOD_CHANNEL** channel) {
    played_device = static_cast<int*>(device);
    stopped = false;
    *channel = reinterpret_cast<FMOD_CHANNEL*>(&played_device);
    return FMOD_OK;
}
FMOD_RESULT FMOD_Sound_GetUserData(void* handle, void** user) {
    *user = static_cast<TestSound*>(handle)->context;
    return FMOD_OK;
}
FMOD_RESULT FMOD_Channel_IsPlaying(FMOD_CHANNEL*, int* playing) {
    *playing = !stopped;
    return FMOD_OK;
}
FMOD_RESULT FMOD_Channel_Stop(FMOD_CHANNEL*) {
    stopped = true;
    return FMOD_OK;
}
FMOD_RESULT FMOD_Sound_Release(void*) {
    sound = {};
    return FMOD_OK;
}
}

void test_monitor_output() {
    using namespace xsl;
    MonitorOutput monitor;
    require_monitor(monitor.outputs() == AudioOutputs::unavailable && !monitor.arm(1, true, true),
                    "unavailable X-Plane audio cannot select an unrelated system output");
    available = true;
    require_monitor(monitor.outputs() == AudioOutputs::separate, "distinct driver IDs expose two routes");
    constexpr uint32_t capture_rate = 48000;
    constexpr size_t radio_block = 1115; // Ceiling of 1024 mixer frames at 44.1 kHz.
    const auto radio = monitor.arm(1, true, true);
    require_monitor(radio && std::string_view(radio) == "radio" && monitor.advance() && !monitor.playing(),
                    "the armed stream waits for the capture rate and audio");
    const std::vector<float> samples(radio_block, -.5f);
    const auto chunk = encode_monitor_pcm(samples.data(), samples.size(), 1);
    std::vector<int16_t> output(samples.size());
    const auto read = [&](int16_t expected) {
        sound.read(&sound, output.data(), static_cast<unsigned>(output.size() * sizeof(int16_t)));
        return std::all_of(output.begin(), output.end(), [expected](int16_t actual) { return actual == expected; });
    };
    monitor.offer(2, 96000, chunk);
    monitor.offer(1, capture_rate, chunk);
    require_monitor(monitor.advance() && !monitor.playing(), "startup waits for two blocks of the active session");
    monitor.offer(1, capture_rate, chunk);
    require_monitor(monitor.advance() && monitor.playing() && played_device == &radio_device,
                    "radio starts on the radio system");
    require_monitor(sound.rate == capture_rate && sound.decode_frames == radio_block,
                    "FMOD uses the capture rate and covers one output mixer block");
    require_monitor(read(-16383) && read(-16383), "the mixer can read two consecutive blocks");
    const size_t half = samples.size() / 2;
    const auto first_half = encode_monitor_pcm(samples.data(), half, 1);
    const auto second_half = encode_monitor_pcm(samples.data() + half, samples.size() - half, 1);
    monitor.offer(1, capture_rate, first_half);
    require_monitor(read(0), "a partial block plays silence and keeps the available samples");
    monitor.offer(1, capture_rate, second_half);
    require_monitor(read(0) && read(0), "a gap re-primes before playing the next full block");
    monitor.offer(1, capture_rate, chunk);
    require_monitor(read(-16383) && read(-16383), "playback resumes after rebuffering");
    monitor.offer(1, capture_rate, chunk);
    monitor.stop(2);
    require_monitor(monitor.playing(), "a stale stop does not end the active monitoring stream");
    monitor.stop(1);
    require_monitor(!monitor.playing() && stopped && !sound.context && !monitor.session(),
                    "release ends monitoring and releases FMOD's callback context");
    constexpr uint32_t next_rate = 44100;
    const auto main = monitor.arm(2, false, true);
    require_monitor(main && std::string_view(main) == "main", "main is an explicit choice");
    monitor.offer(2, next_rate, encode_monitor_pcm(samples.data(), 441, 1));
    require_monitor(monitor.advance() && !monitor.playing(), "rapidly restarting PTT discards the previous session's samples");
    monitor.offer(2, next_rate, encode_monitor_pcm(samples.data(), 441, 1));
    require_monitor(monitor.advance() && played_device == &main_device && sound.rate == next_rate &&
                    sound.decode_frames == 441, "low latency remains available on a fast mixer at a new capture rate");
    mixer_info_available = false;
    require_monitor(monitor.arm(3, false, true), "arm playback with unreadable mixer settings");
    monitor.offer(3, capture_rate, chunk);
    monitor.offer(3, capture_rate, chunk);
    require_monitor(monitor.advance() && sound.decode_frames == 960,
                    "low latency uses the standard block size when mixer information is unavailable");
    mixer_info_available = true;
    radio_device = main_device;
    require_monitor(monitor.outputs() == AudioOutputs::shared, "driver IDs detect shared physical output across systems");
    separate_systems = false;
    const auto shared = monitor.arm(4, true, false);
    require_monitor(shared && std::string_view(shared) == "shared", "shared playback uses the main system");
    monitor.offer(4, capture_rate, chunk);
    monitor.offer(4, capture_rate, chunk);
    require_monitor(monitor.advance() && played_device == &main_device && sound.decode_frames == 960,
                    "standard keeps the requested 20 ms on a fast mixer");
    refused = true;
    require_monitor(monitor.arm(5, true, false), "arm playback before the simulated FMOD failure");
    monitor.offer(5, capture_rate, chunk);
    monitor.offer(5, capture_rate, chunk);
    require_monitor(!monitor.advance() && !monitor.playing(), "FMOD open failure leaves capture available");
    monitor.stop(5);
    refused = false;
    version = 0x00020300;
    require_monitor(monitor.outputs() == AudioOutputs::unavailable && !monitor.arm(6, true, false),
                    "unknown FMOD sound ABI is rejected");
    available = false;
}
