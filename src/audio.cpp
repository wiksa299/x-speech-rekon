#define MA_NO_ENGINE
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_ENCODING
#define MINIAUDIO_IMPLEMENTATION
#include <miniaudio.h>

#include "audio.hpp"
#include "monitor_pcm.hpp"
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
    float monitor_gain;
    MonitorRing<float>* monitor = nullptr;
    uint32_t monitor_rate = 0;
    std::atomic<float> interval_peak{0};
    ma_resampler resampler{};
    bool resampling = false;
    std::array<float, 1024> resampled;

    ~CaptureState() { if (resampling) ma_resampler_uninit(&resampler, nullptr); }

    bool set_rate(ma_uint32 rate) {
        if (resampling) ma_resampler_uninit(&resampler, nullptr);
        resampling = false;
        if (monitor) {
            monitor_rate = valid_monitor_rate(rate) ? rate : 0;
            monitor->reset(monitor_rate / 10);
        }
        if (rate == sample_rate) return true;
        const auto config = ma_resampler_config_init(ma_format_f32, 1, rate, sample_rate, ma_resample_algorithm_linear);
        resampling = ma_resampler_init(&config, nullptr, &resampler) == MA_SUCCESS;
        return resampling;
    }

    void append(const float* samples, size_t frames) {
        if (!samples || released || cancelled) return;
        const auto offset = target.count.load(std::memory_order_relaxed);
        const auto available = std::min(frames, target.samples.size() - offset);
        if (!available) return;
        std::memcpy(target.samples.data() + offset, samples, available * sizeof(float));
        float peak = 0;
        for (size_t i = 0; i < available; ++i) peak = std::max(peak, std::abs(samples[i]));
        target.level = std::min(1.0f, peak);
        if (target.microphone_test) {
            auto last = interval_peak.load(std::memory_order_relaxed);
            while (last < peak && !interval_peak.compare_exchange_weak(last, peak, std::memory_order_relaxed)) {}
        }
        if (!offset) target.first_audio_ns.store(monotonic_ns(), std::memory_order_relaxed);
        target.count.store(offset + available, std::memory_order_release);
    }

    void collect(const float* input, ma_uint64 frames) {
        if (!input || released || cancelled) return;
        if (monitor_rate) monitor->write(input, static_cast<size_t>(frames));
        if (!resampling) {
            append(input, static_cast<size_t>(frames));
            return;
        }
        while (frames && target.count.load(std::memory_order_relaxed) < target.samples.size() && !released && !cancelled) {
            ma_uint64 consumed = frames, produced = resampled.size();
            if (ma_resampler_process_pcm_frames(&resampler, input, &consumed, resampled.data(), &produced) != MA_SUCCESS ||
                (!consumed && !produced)) {
                target.disconnected = true;
                return;
            }
            append(resampled.data(), static_cast<size_t>(produced));
            input += consumed;
            frames -= consumed;
        }
    }
};

struct CaptureEndpoint {
    std::atomic<CaptureState*> active{nullptr};
    std::atomic<bool> invalidated{false};
};

void capture_callback(ma_device* device, void* output, const void* samples, ma_uint32 count) {
    auto& endpoint = *static_cast<CaptureEndpoint*>(device->pUserData);
    auto* state = endpoint.active.load(std::memory_order_acquire);
    const auto* input = static_cast<const float*>(samples);
    if (state) state->collect(input, count);
    if (!output) return;
    auto* playback = static_cast<float*>(output);
    if (!state || !input || state->released || state->cancelled) {
        std::fill_n(playback, count, 0.0f);
        return;
    }
    for (ma_uint32 i = 0; i < count; ++i)
        playback[i] = std::clamp(input[i], -1.0f, 1.0f) * state->monitor_gain;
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

static std::vector<float> decode_wav(const fs::path& path, uint32_t* native_rate) {
    ma_decoder decoder{};
    auto config = ma_decoder_config_init(ma_format_f32, 1, native_rate ? 0 : sample_rate);
#ifdef _WIN32
    const auto opened = ma_decoder_init_file_w(path.c_str(), &config, &decoder);
#else
    const auto opened = ma_decoder_init_file(path.c_str(), &config, &decoder);
#endif
    if (opened != MA_SUCCESS) return {};
    const uint32_t rate = decoder.outputSampleRate;
    if (!valid_monitor_rate(rate)) {
        ma_decoder_uninit(&decoder);
        return {};
    }
    if (native_rate) *native_rate = rate;
    const size_t limit = size_t(max_samples / sample_rate) * rate;
    std::vector<float> result(limit + 1);
    ma_uint64 count = 0;
    const auto status = ma_decoder_read_pcm_frames(&decoder, result.data(), result.size(), &count);
    ma_decoder_uninit(&decoder);
    if ((status != MA_SUCCESS && status != MA_AT_END) || count > limit) return {};
    result.resize(size_t(count));
    return result;
}

std::vector<float> read_wav(const fs::path& path) { return decode_wav(path, nullptr); }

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
    explicit Device(AudioInput settings) : input(std::move(settings)) {}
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

    bool matches(const AudioInput& requested) {
        if (!opened || endpoint.invalidated || input.microphone != requested.microphone ||
            input.monitoring != requested.monitoring || input.native_capture != requested.native_capture ||
            (input.monitoring && input.low_latency != requested.low_latency))
            return false;
        if (!input.microphone.empty()) return true;
        const auto current = default_microphone();
        return current && prepared_default && ma_device_id_equal(&*current, &*prepared_default);
    }

    bool open(CaptureState* state = nullptr) {
        if (!context.ready) return false;
        std::optional<ma_device_id> chosen;
        if (input.microphone.empty()) {
            chosen = default_microphone();
            if (!state) {
                if (!chosen) return false;
                prepared_default = chosen;
            }
        } else if (!input.microphone.empty()) {
            ma_device_info* devices = nullptr;
            ma_uint32 count = 0;
            if (ma_context_get_devices(&context.value, nullptr, nullptr, &devices, &count) == MA_SUCCESS) {
                for (ma_uint32 i = 0; i < count; ++i) {
                    if (microphone_id(devices[i]) == input.microphone) { chosen = devices[i].id; break; }
                }
            }
            if (!chosen) return false;
        }

        const auto try_device = [&](ma_device_type type, ma_uint32 rate, bool low_latency) {
            if (state && (state->released || state->cancelled)) return false;
            auto config = ma_device_config_init(type);
            config.capture.pDeviceID = chosen ? &*chosen : nullptr;
            config.capture.shareMode = config.playback.shareMode = ma_share_mode_shared;
            config.capture.format = config.playback.format = ma_format_f32;
            config.capture.channels = config.playback.channels = 1;
            config.sampleRate = rate;
            config.periodSizeInMilliseconds = low_latency ? 5 : 10;
            if (low_latency) {
                config.periods = 2;
                config.performanceProfile = ma_performance_profile_low_latency;
                config.noFixedSizedCallback = MA_TRUE;
                config.wasapi.usage = ma_wasapi_usage_pro_audio;
            }
            config.dataCallback = capture_callback;
            config.notificationCallback = notify_callback;
            config.pUserData = &endpoint;
            opened = ma_device_init(&context.value, &config, &device) == MA_SUCCESS;
            if (!opened) return false;
            if (!rate && !valid_monitor_rate(device.sampleRate)) {
                close();
                return false;
            }
            if (state && !start(*state)) {
                close();
                return false;
            }
            if (input.monitoring) {
                const bool duplex = type == ma_device_type_duplex;
                monitoring = {low_latency ? "low_latency" : duplex ? "standard" : "capture_only",
                              input.low_latency ? !low_latency : !duplex, device.sampleRate,
                              device.playback.internalSampleRate, device.playback.internalPeriodSizeInFrames};
            }
            return true;
        };

        if (input.monitoring && input.low_latency) {
            ma_device_info output{};
            if (ma_context_get_device_info(&context.value, ma_device_type_playback, nullptr, &output) == MA_SUCCESS) {
                for (ma_uint32 i = 0; i < output.nativeDataFormatCount; ++i) {
                    const auto& format = output.nativeDataFormats[i];
                    if (format.sampleRate && !(format.flags & MA_DATA_FORMAT_FLAG_EXCLUSIVE_MODE)) {
                        if (try_device(ma_device_type_duplex, format.sampleRate, true)) return true;
                        break;
                    }
                }
            }
        }
        if (input.monitoring && try_device(ma_device_type_duplex, sample_rate, false)) return true;
        if (input.native_capture && try_device(ma_device_type_capture, 0, false)) return true;
        return try_device(ma_device_type_capture, sample_rate, false);
    }

    bool start(CaptureState& state) {
        if (state.released || state.cancelled || !state.set_rate(device.sampleRate)) return false;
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

    AudioInput input;
    AudioContext context;
    ma_device device{};
    CaptureEndpoint endpoint;
    std::optional<ma_device_id> prepared_default;
    CaptureMonitoring monitoring;
    bool opened = false;
};

MicrophoneCapture::MicrophoneCapture() = default;
MicrophoneCapture::~MicrophoneCapture() = default;

void MicrophoneCapture::reset() {
    prepared_.reset();
}

void MicrophoneCapture::prepare(const AudioInput& input) {
    if (prepared_ && prepared_->matches(input)) return;
    reset();
    auto device = std::make_unique<Device>(input);
    if (device->open()) prepared_ = std::move(device);
}

void MicrophoneCapture::record(Recording& target, const AudioInput& input, const fs::path& injection, float monitor_gain,
                              const std::atomic<bool>& released, const std::atomic<bool>& cancelled,
                              const std::function<void(float, bool, size_t, const std::string&, const CaptureMonitoring&)>& report,
                              const std::function<void(uint32_t, const float*, size_t)>& monitor) {
    struct CloseFlag { Recording& value; ~CloseFlag() { value.closed = true; } } close{target};
    CaptureState state{target, released, cancelled, monitor_gain};
    MonitorRing<float> monitor_queue;
    state.monitor = monitor ? &monitor_queue : nullptr;
    std::vector<float> monitor_packet(monitor ? monitor_packet_frames(max_monitor_rate) : 0);
    const auto publish_monitor = [&] {
        const auto rate = state.monitor_rate;
        if (!rate || monitor_queue.available() < rate / 200) return;
        const auto count = monitor_queue.read(monitor_packet.data(), monitor_packet_frames(rate));
        if (count) monitor(rate, monitor_packet.data(), count);
    };
    if (released || cancelled) return;
    if (!injection.empty()) {
        if (monitor) {
            uint32_t rate = 0;
            const auto samples = decode_wav(injection, &rate);
            if (samples.empty() || !state.set_rate(rate)) { target.error = XSL_BAD_REQUEST; return; }
            const auto start = Clock::now();
            bool started = false;
            const size_t block = rate / 100;
            for (size_t offset = 0; offset < samples.size() && !released && !cancelled; offset += block) {
                state.collect(samples.data() + offset, std::min(block, samples.size() - offset));
                if (!started && target.count) {
                    report(target.level, true, target.count, {}, {});
                    started = true;
                }
                publish_monitor();
                std::this_thread::sleep_until(start + std::chrono::milliseconds(10 * (offset / block + 1)));
            }
            while (!released && !cancelled) std::this_thread::sleep_for(5ms);
            return;
        }
        const auto samples = read_wav(injection);
        if (samples.empty()) { target.error = XSL_BAD_REQUEST; return; }
        state.append(samples.data(), samples.size());
        if (target.count) report(target.level, true, target.count, {}, {});
        if (target.microphone_test) return;
        while (!released && !cancelled) std::this_thread::sleep_for(5ms);
        return;
    }

    bool warm = prepared_ && prepared_->matches(input) && prepared_->start(state);
    Device* active = warm ? prepared_.get() : nullptr;
    std::unique_ptr<Device> on_demand;
    const auto start_on_demand = [&] {
        reset();
        if (released || cancelled) return false;
        on_demand = std::make_unique<Device>(input);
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
            const auto level = target.microphone_test ? state.interval_peak.exchange(0, std::memory_order_relaxed) :
                target.level.load(std::memory_order_relaxed);
            report(level, !started, count, target.microphone_test ? active->device.capture.name : "", active->monitoring);
            started = true;
            next_level = now + 100ms;
        }
        if (count) publish_monitor();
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
