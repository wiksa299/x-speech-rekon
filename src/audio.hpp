#pragma once

#include "core.hpp"
#include <array>
#include <atomic>
#include <thread>

namespace xsl {

Json microphone_list();
std::vector<float> read_wav(const fs::path& path);
bool contains_audio(const float* samples, size_t count);

struct Recording {
    explicit Recording(bool microphone_test = false)
        : samples(microphone_test ? microphone_test_seconds * sample_rate : max_samples), microphone_test(microphone_test) {}
    std::vector<float> samples;
    const bool microphone_test;
    std::atomic<size_t> count{0};
    std::atomic<int64_t> first_audio_ns{0};
    std::atomic<float> level{0};
    std::atomic<uint32_t> error{XSL_OK};
    std::atomic<bool> closed{false};
    std::atomic<bool> disconnected{false};
};

Json microphone_measurement(const float* samples, size_t count);
class MicrophonePlayback {
public:
    MicrophonePlayback();
    ~MicrophonePlayback();
    MicrophonePlayback(const MicrophonePlayback&) = delete;
    MicrophonePlayback& operator=(const MicrophonePlayback&) = delete;
    bool start(const std::vector<float>& samples, uint64_t session, const std::atomic<uint64_t>& playing);
    std::optional<bool> poll();

private:
    struct Device;
    std::unique_ptr<Device> device_;
};

struct CaptureMonitoring {
    const char* mode = nullptr;
    bool fallback = false;
    uint32_t stream_rate = 0;
    uint32_t output_rate = 0;
    uint32_t output_period_frames = 0;
};

struct AudioInput {
    std::string microphone;
    bool monitoring = false;
    bool low_latency = false;
    bool native_capture = false;
};

class MicrophoneCapture {
public:
    MicrophoneCapture();
    ~MicrophoneCapture();
    MicrophoneCapture(const MicrophoneCapture&) = delete;
    MicrophoneCapture& operator=(const MicrophoneCapture&) = delete;

    void prepare(const AudioInput& input);
    void reset();
    void record(Recording& target, const AudioInput& input, const fs::path& injection, float monitor_gain,
                const std::atomic<bool>& released, const std::atomic<bool>& cancelled,
                const std::function<void(float, bool, size_t, const std::string&, const CaptureMonitoring&)>& report,
                const std::function<void(uint32_t, const float*, size_t)>& monitor);

private:
    struct Device;
    std::unique_ptr<Device> prepared_;
};

} // namespace xsl
