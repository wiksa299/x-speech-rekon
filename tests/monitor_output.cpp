#include "monitor_output.hpp"
#include "monitor_pcm.hpp"

#include <XPLMSound.h>

#include <cstring>
#include <stdexcept>

namespace {

struct TestSound {
    using Read = FMOD_RESULT (*)(void*, void*, unsigned);
    Read read = nullptr;
    void* context = nullptr;
};

int main_device = 1, radio_device = 2;
bool available = false, separate_systems = true;
unsigned version = 0x00020200;
bool refused = false, stopped = false;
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
FMOD_RESULT FMOD_System_CreateStream(void*, const char*, unsigned, const char* info, void** out) {
    if (refused) return FMOD_RESULT(1);
    // The test decoder consumes the callback and user pointer from the 2.02 ABI.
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
    require_monitor(monitor.outputs() == AudioOutputs::unavailable && !monitor.start(1, true, true),
                    "unavailable X-Plane audio cannot select an unrelated system output");
    available = true;
    require_monitor(monitor.outputs() == AudioOutputs::separate, "distinct driver IDs expose two routes");
    const auto radio = monitor.start(1, true, true);
    require_monitor(radio && std::string_view(radio) == "radio" && played_device == &radio_device &&
                    monitor.playing(), "radio starts on the radio system");
    const float samples[] = {1.f, -.5f};
    const auto chunk = encode_monitor_pcm(samples, 2, 1);
    monitor.offer(2, chunk);
    monitor.offer(1, chunk);
    int16_t output[3]{};
    sound.read(&sound, output, sizeof(output));
    require_monitor(output[0] == 32767 && output[1] == -16383 && output[2] == 0,
                    "the mixer reads only the active PTT's samples and then silence");
    monitor.stop(2);
    require_monitor(monitor.playing(), "a stale stop does not end the active monitoring stream");
    monitor.stop(1);
    require_monitor(!monitor.playing() && stopped && !sound.context && !monitor.session(),
                    "release ends monitoring and releases FMOD's callback context");
    const auto main = monitor.start(2, false, false);
    require_monitor(main && std::string_view(main) == "main" && played_device == &main_device,
                    "main is an explicit choice");
    radio_device = main_device;
    require_monitor(monitor.outputs() == AudioOutputs::shared, "driver IDs detect shared physical output across systems");
    separate_systems = false;
    const auto shared = monitor.start(3, true, false);
    require_monitor(shared && std::string_view(shared) == "shared" && played_device == &main_device,
                    "shared playback uses the main system whichever route was selected earlier");
    refused = true;
    require_monitor(!monitor.start(4, true, false) && !monitor.session(), "FMOD open failure leaves capture available");
    refused = false;
    version = 0x00020300;
    require_monitor(monitor.outputs() == AudioOutputs::unavailable && !monitor.start(5, true, false),
                    "unknown FMOD sound ABI is rejected");
    available = false;
}
