#pragma once

#include "core.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>

namespace xsl {

constexpr size_t monitor_chunk_frames = sample_rate / 25;

inline std::string encode_monitor_pcm(const float* samples, size_t count, float gain) {
    constexpr char hex[] = "0123456789abcdef";
    std::string pcm;
    pcm.reserve(4 * count);
    for (size_t i = 0; i < count; ++i) {
        const auto sample = std::isfinite(samples[i]) ? std::clamp(samples[i], -1.f, 1.f) : 0.f;
        const auto value = static_cast<uint16_t>(static_cast<int>(sample * 32767.f * gain));
        for (const int shift : {12, 8, 4, 0}) pcm.push_back(hex[(value >> shift) & 15]);
    }
    return pcm;
}

// Single producer (pipe reader), single consumer (FMOD decoder).
class MonitorPcm {
public:
    void reset() { written_ = read_ = 0; }

    void offer(std::string_view pcm) {
        if (pcm.empty() || pcm.size() % 4 || pcm.size() > 4 * monitor_chunk_frames) return;
        const auto frames = pcm.size() / 4;
        const auto written = written_.load(std::memory_order_relaxed);
        if (frames > samples_.size() - (written - read_.load(std::memory_order_acquire))) return;
        for (size_t i = 0; i < frames; ++i) {
            unsigned value = 0;
            for (const char digit : pcm.substr(i * 4, 4)) {
                if (digit >= '0' && digit <= '9') value = value * 16 + (digit - '0');
                else if (digit >= 'a' && digit <= 'f') value = value * 16 + (digit - 'a') + 10;
                else return;
            }
            samples_[(written + i) % samples_.size()] = static_cast<int16_t>(
                value <= 0x7fff ? int(value) : int(value) - 0x10000);
        }
        written_.store(written + frames, std::memory_order_release);
    }

    void read(int16_t* output, size_t frames) {
        const auto read = read_.load(std::memory_order_relaxed);
        const auto count = std::min(frames, written_.load(std::memory_order_acquire) - read);
        for (size_t i = 0; i < count; ++i) output[i] = samples_[(read + i) % samples_.size()];
        std::fill(output + count, output + frames, int16_t{0});
        read_.store(read + count, std::memory_order_release);
    }

private:
    std::array<int16_t, 1024> samples_{};
    std::atomic<size_t> written_{0}, read_{0};
};

} // namespace xsl
