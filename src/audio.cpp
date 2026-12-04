#define MA_NO_ENGINE
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_ENCODING
#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio.h>

#include "audio.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace xsl {
namespace {

class AudioContext {
public:
    AudioContext() {
#ifdef _WIN32
        ma_backend backends[] = {ma_backend_wasapi};
#elif defined(__APPLE__)
        ma_backend backends[] = {ma_backend_coreaudio};
#else
        ma_backend backends[] = {ma_backend_pulseaudio, ma_backend_alsa};
#endif
        ready = ma_context_init(backends, sizeof(backends) / sizeof(*backends), nullptr, &value) == MA_SUCCESS;
    }
    ~AudioContext() { if (ready) ma_context_uninit(&value); }
    ma_context value{};
    bool ready = false;
};

std::string microphone_id(const ma_device_info& device) {
    const auto* data = reinterpret_cast<const unsigned char*>(&device.id);
    static constexpr char hex[] = "0123456789abcdef";
    std::string id;
    for (size_t i = 0; i < sizeof(ma_device_id); ++i) {
        id.push_back(hex[data[i] >> 4]);
        id.push_back(hex[data[i] & 15]);
    }
    return id;
}

struct CaptureState {
    Recording& target;
    const std::atomic<bool>& released;
    const std::atomic<bool>& cancelled;
    const bool interval_peaks;
    std::atomic<float> level{0};
    void append(const float* samples, size_t frames) {
        if (!samples || released || cancelled) return;
        const auto offset = target.count.load(std::memory_order_relaxed);
        const auto available = std::min(frames, target.samples.size() - offset);
        if (!available) return;
        std::memcpy(target.samples.data() + offset, samples, available * sizeof(float));
        float peak = 0;
        for (size_t i = 0; i < available; ++i) peak = std::max(peak, std::abs(samples[i]));
        if (interval_peaks) {
            auto last = level.load(std::memory_order_relaxed);
            while (last < peak && !level.compare_exchange_weak(last, peak, std::memory_order_relaxed)) {}
        } else {
            level.store(std::min(1.0f, peak), std::memory_order_relaxed);
        }
        if (!offset) target.first_audio_ns.store(monotonic_ns(), std::memory_order_relaxed);
        target.count.store(offset + available, std::memory_order_release);
    }

};

struct CaptureEndpoint {
    std::atomic<CaptureState*> active{nullptr};
    std::atomic<bool> invalidated{false};
};

void capture_callback(ma_device* device, void*, const void* samples, ma_uint32 count) {
    auto& endpoint = *static_cast<CaptureEndpoint*>(device->pUserData);
    auto* state = endpoint.active.load(std::memory_order_acquire);
    if (state) state->append(static_cast<const float*>(samples), count);
}

void notify_callback(const ma_device_notification* notification) {
    auto& endpoint = *static_cast<CaptureEndpoint*>(notification->pDevice->pUserData);
    if (notification->type == ma_device_notification_type_rerouted) endpoint.invalidated = true;
    if (notification->type != ma_device_notification_type_stopped) return;
    auto* state = endpoint.active.load(std::memory_order_acquire);
    if (state && !state->released && !state->cancelled) {
        state->target.disconnected = true;
        endpoint.invalidated = true;
    }
}

struct TakePlayback {
    const std::vector<float>& samples;
    uint64_t session;
    const std::atomic<uint64_t>& playing;
    size_t offset = 0;
    std::atomic<bool> done{false};
    std::atomic<bool> stopped{false};
};

void play_take_callback(ma_device* device, void* output, const void*, ma_uint32 frames) {
    auto& state = *static_cast<TakePlayback*>(device->pUserData);
    auto* pcm = static_cast<float*>(output);
    std::fill_n(pcm, frames, 0.0f);
    if (state.playing != state.session) return;
    const auto count = std::min(size_t(frames), state.samples.size() - state.offset);
    for (size_t i = 0; i < count; ++i)
        pcm[i] = std::clamp(state.samples[state.offset + i], -1.0f, 1.0f) * 0.5f;
    state.offset += count;
    if (state.offset == state.samples.size()) state.done = true;
}

} // namespace

Json microphone_list() {
    Json result = Json::array();
    AudioContext context;
    ma_device_info* microphones = nullptr;
    ma_uint32 count = 0;
    if (context.ready && ma_context_get_devices(&context.value, nullptr, nullptr,
                                                 &microphones, &count) == MA_SUCCESS) {
        for (ma_uint32 i = 0; i < count && i < 40; ++i) {
            result.push_back({{"id", microphone_id(microphones[i])}, {"name", microphones[i].name},
                              {"default", microphones[i].isDefault != 0}});
        }
    }
    return result;
}

std::vector<float> read_wav(const fs::path& path) {
    ma_decoder decoder{};
    auto config = ma_decoder_config_init(ma_format_f32, 1, sample_rate);
#ifdef _WIN32
    const auto opened = ma_decoder_init_file_w(path.c_str(), &config, &decoder);
#else
    const auto opened = ma_decoder_init_file(path.c_str(), &config, &decoder);
#endif
    if (opened != MA_SUCCESS) return {};
    std::vector<float> result(max_samples + 1);
    ma_uint64 count = 0;
    const auto status = ma_decoder_read_pcm_frames(&decoder, result.data(), result.size(), &count);
    ma_decoder_uninit(&decoder);
    if ((status != MA_SUCCESS && status != MA_AT_END) || count > max_samples) return {};
    result.resize(size_t(count));
    return result;
}

bool contains_audio(const float* samples, size_t count) {
    constexpr size_t frame_size = 320;
    constexpr double minimum_energy = 0.00001;
    unsigned audible = 0;
    for (size_t offset = 0; offset < count; offset += frame_size) {
        const auto end = std::min(count, offset + frame_size);
        double energy = 0.0;
        for (size_t i = offset; i < end; ++i) energy += double(samples[i]) * samples[i];
        if (energy / (end - offset) > minimum_energy && ++audible == 3) return true;
    }
    return false;
}

Json microphone_measurement(const float* samples, size_t count) {
    constexpr size_t window = sample_rate / 50;
    constexpr size_t quiet_windows = 2 * sample_rate / window;
    const auto dbfs = [](double amplitude) { return 20 * std::log10(std::max(amplitude, 0.000001)); };
    std::vector<double> quiet;
    quiet.reserve(quiet_windows);
    float peak = 0;
    unsigned clipped = 0, voice_windows = 0;
    size_t voice_samples = 0;
    double voice_energy = 0, voice_gate = 0.000001;
    for (size_t offset = 0; offset < count; offset += window) {
        const auto size = std::min(window, count - offset);
        float window_peak = 0;
        double energy = 0;
        for (size_t i = 0; i < size; ++i) {
            const float sample = samples[offset + i];
            if (!std::isfinite(sample)) continue;
            window_peak = std::max(window_peak, std::abs(sample));
            energy += double(sample) * sample;
        }
        peak = std::max(peak, window_peak);
        if (window_peak >= 0.999f) ++clipped;
        const double mean_energy = energy / size;
        if (quiet.size() < quiet_windows) {
            quiet.push_back(mean_energy);
            if (quiet.size() == quiet_windows) {
                auto median = quiet.begin() + quiet.size() / 2;
                std::nth_element(quiet.begin(), median, quiet.end());
                voice_gate = std::max(voice_gate, *median * 10);
            }
        } else if (mean_energy >= voice_gate) {
            ++voice_windows;
            voice_samples += size;
            voice_energy += energy;
        }
    }
    const bool has_voice = voice_windows >= 5;
    return {{"peak_dbfs", dbfs(std::min(peak, 1.0f))}, {"clipped", clipped},
            {"rms_dbfs", has_voice ? Json(dbfs(std::sqrt(voice_energy / voice_samples))) : Json(nullptr)},
            {"capture_ms", count * 1000 / sample_rate}};
}

struct MicrophonePlayback::Device {
    Device(const std::vector<float>& samples, uint64_t session, const std::atomic<uint64_t>& playing)
        : state{samples, session, playing} {}
    ~Device() { if (opened) ma_device_uninit(&device); }

    AudioContext context;
    TakePlayback state;
    ma_device device{};
    bool opened = false;
    Clock::time_point deadline{};
    std::optional<Clock::time_point> drain_until;
};

MicrophonePlayback::MicrophonePlayback() = default;
MicrophonePlayback::~MicrophonePlayback() = default;

bool MicrophonePlayback::start(const std::vector<float>& samples, uint64_t session,
                               const std::atomic<uint64_t>& playing) {
    auto next = std::make_unique<Device>(samples, session, playing);
    if (!next->context.ready || playing != session) return false;
    auto config = ma_device_config_init(ma_device_type_playback);
    config.playback.format = ma_format_f32;
    config.playback.channels = 1;
    config.sampleRate = sample_rate;
    config.periodSizeInMilliseconds = 10;
    config.dataCallback = play_take_callback;
    config.notificationCallback = [](const ma_device_notification* event) {
        if (event->type == ma_device_notification_type_stopped)
            static_cast<TakePlayback*>(event->pDevice->pUserData)->stopped = true;
    };
    config.pUserData = &next->state;
    if (ma_device_init(&next->context.value, &config, &next->device) != MA_SUCCESS) return false;
    next->opened = true;
    if (playing != session || ma_device_start(&next->device) != MA_SUCCESS) return false;
    next->deadline = Clock::now() + std::chrono::seconds(microphone_test_seconds + 2);
    device_ = std::move(next);
    return true;
}

std::optional<bool> MicrophonePlayback::poll() {
    auto& playback = *device_;
    const auto now = Clock::now();
    const auto& state = playback.state;
    const bool cancelled = state.playing != state.session;
    const bool stopped = state.stopped;
    const bool done = state.done;
    if (done && !playback.drain_until) playback.drain_until = now + 100ms;
    if (!cancelled && !stopped && now < playback.drain_until.value_or(playback.deadline)) return std::nullopt;
    const bool ok = cancelled || (done && !stopped);
    device_.reset();
    return ok;
}

struct MicrophoneCapture::Device {
    explicit Device(std::string id) : microphone(std::move(id)) {}
    ~Device() { close(); }

    void close() {
        endpoint.active = nullptr;
        if (opened) ma_device_uninit(&device);
        opened = false;
    }

    std::optional<ma_device_id> default_microphone() {
        // ALSA's "default" is an alias and cannot identify the resolved device.
        if (context.value.backend == ma_backend_alsa) return {};
        ma_device_info* devices = nullptr;
        ma_uint32 count = 0;
        if (ma_context_get_devices(&context.value, nullptr, nullptr, &devices, &count) != MA_SUCCESS) return {};
        for (ma_uint32 i = 0; i < count; ++i)
            if (devices[i].isDefault) return devices[i].id;
        return {};
    }

    bool matches(const std::string& requested) {
        if (!opened || endpoint.invalidated || microphone != requested) return false;
        if (!microphone.empty()) return true;
        const auto current = default_microphone();
        return current && prepared_default && ma_device_id_equal(&*current, &*prepared_default);
    }

    bool open(CaptureState* state = nullptr) {
        if (!context.ready) return false;
        std::optional<ma_device_id> chosen;
        if (microphone.empty()) {
            chosen = default_microphone();
            if (!state) {
                if (!chosen) return false;
                prepared_default = chosen;
            }
        } else {
            ma_device_info* devices = nullptr;
            ma_uint32 count = 0;
            if (ma_context_get_devices(&context.value, nullptr, nullptr, &devices, &count) == MA_SUCCESS) {
                for (ma_uint32 i = 0; i < count; ++i) {
                    if (microphone_id(devices[i]) == microphone) { chosen = devices[i].id; break; }
                }
            }
            if (!chosen) return false;
        }

        if (state && (state->released || state->cancelled)) return false;
        auto config = ma_device_config_init(ma_device_type_capture);
        config.capture.pDeviceID = chosen ? &*chosen : nullptr;
        config.capture.shareMode = ma_share_mode_shared;
        config.capture.format = ma_format_f32;
        config.capture.channels = 1;
        config.sampleRate = sample_rate;
        config.periodSizeInMilliseconds = 10;
        config.dataCallback = capture_callback;
        config.notificationCallback = notify_callback;
        config.pUserData = &endpoint;
        opened = ma_device_init(&context.value, &config, &device) == MA_SUCCESS;
        if (!opened) return false;
        if (state && !start(*state)) {
            close();
            return false;
        }
        return true;
    }

    bool start(CaptureState& state) {
        if (state.released || state.cancelled) return false;
        state.target.disconnected = false;
        endpoint.active.store(&state, std::memory_order_release);
        if (ma_device_start(&device) == MA_SUCCESS) return true;
        endpoint.active = nullptr;
        return false;
    }

    void stop() {
        // A normal stop must not report a disconnect. The callback owns no
        // reference after ma_device_stop() has returned.
        endpoint.active = nullptr;
        if (ma_device_stop(&device) != MA_SUCCESS) {
            endpoint.invalidated = true;
            close();
        }
    }

    std::string microphone;
    AudioContext context;
    ma_device device{};
    CaptureEndpoint endpoint;
    std::optional<ma_device_id> prepared_default;
    bool opened = false;
};

MicrophoneCapture::MicrophoneCapture() = default;
MicrophoneCapture::~MicrophoneCapture() = default;

void MicrophoneCapture::reset() {
    prepared_.reset();
}

void MicrophoneCapture::prepare(const std::string& microphone) {
    if (prepared_ && prepared_->matches(microphone)) return;
    reset();
    auto device = std::make_unique<Device>(microphone);
    if (device->open()) prepared_ = std::move(device);
}

void MicrophoneCapture::record(Recording& target, const std::string& microphone, const fs::path& injection, bool interval_peaks,
                              const std::atomic<bool>& released, const std::atomic<bool>& cancelled,
                              const std::function<void(float, bool, size_t)>& report) {
    struct CloseFlag { Recording& value; ~CloseFlag() { value.closed = true; } } close{target};
    CaptureState state{target, released, cancelled, interval_peaks};
    if (released || cancelled) return;
    if (!injection.empty()) {
        const auto samples = read_wav(injection);
        if (samples.empty()) { target.error = XSL_BAD_REQUEST; return; }
        state.append(samples.data(), samples.size());
        if (target.count) report(std::min(1.0f, state.level.load(std::memory_order_relaxed)), true, target.count);
        if (target.microphone_test) return;
        while (!released && !cancelled) std::this_thread::sleep_for(5ms);
        return;
    }

    bool warm = prepared_ && prepared_->matches(microphone) && prepared_->start(state);
    Device* active = warm ? prepared_.get() : nullptr;
    std::unique_ptr<Device> on_demand;
    const auto start_on_demand = [&] {
        reset();
        if (released || cancelled) return false;
        on_demand = std::make_unique<Device>(microphone);
        if (!on_demand->open(&state)) {
            if (!released && !cancelled) target.error = XSL_MIC_UNAVAILABLE;
            return false;
        }
        active = on_demand.get();
        return true;
    };
    if (!active && !start_on_demand()) return;
    struct StopCapture {
        Device*& active;
        ~StopCapture() { if (active) active->stop(); }
    } stop{active};

    bool started = false;
    auto next_level = Clock::now();
    const auto warm_deadline = next_level + 150ms;
    while (!released && !cancelled) {
        const auto now = Clock::now();
        const auto count = target.count.load(std::memory_order_acquire);
        if (warm && !count && (target.disconnected || now >= warm_deadline)) {
            active->stop();
            active = nullptr;
            warm = false;
            if (!start_on_demand()) return;
            continue;
        }
        if (target.disconnected) break;
        if (count && (!started || now >= next_level)) {
            const auto level = interval_peaks ? state.level.exchange(0, std::memory_order_relaxed) :
                state.level.load(std::memory_order_relaxed);
            report(level, !started, count);
            started = true;
            next_level = now + 100ms;
        }
        if (target.microphone_test && count == target.samples.size()) break;
        std::this_thread::sleep_for(5ms);
    }
    const bool disconnected = target.disconnected;
    active->stop();
    active = nullptr;
    if (disconnected) {
        if (warm) reset();
        target.error = XSL_MIC_UNAVAILABLE;
    }
}

} // namespace xsl
