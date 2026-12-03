#pragma once

#include "core.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <vector>

namespace xsl {

constexpr uint32_t max_monitor_rate = 384000;
constexpr size_t monitor_packet_frames(uint32_t rate) { return rate / 25; }
constexpr bool valid_monitor_rate(uint64_t rate) { return rate >= 8000 && rate <= max_monitor_rate; }
static_assert(4 * monitor_packet_frames(max_monitor_rate) + 128 < max_frame, "monitor packets fit the engine channel");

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

// Single producer, single consumer. Resize only while both ends are stopped.
template<typename Sample>
class MonitorRing {
public:
    void reset(size_t capacity) {
        samples_.resize(capacity);
        written_ = read_ = 0;
    }

    size_t available() const {
        const auto read = read_.load(std::memory_order_relaxed);
        return written_.load(std::memory_order_acquire) - read;
    }

    bool write(const Sample* samples, size_t frames, size_t limit = SIZE_MAX) {
        const auto written = written_.load(std::memory_order_relaxed);
        const auto queued = written - read_.load(std::memory_order_acquire);
        const auto capacity = std::min(samples_.size(), limit);
        if (!frames || queued > capacity || frames > capacity - queued) return false;
        const size_t offset = written % samples_.size();
        const auto first = std::min(frames, samples_.size() - offset);
        std::copy_n(samples, first, samples_.data() + offset);
        if (first < frames) std::copy_n(samples + first, frames - first, samples_.data());
        written_.store(written + frames, std::memory_order_release);
        return true;
    }

    size_t read(Sample* output, size_t frames) {
        const auto read = read_.load(std::memory_order_relaxed);
        const auto count = std::min(frames, written_.load(std::memory_order_acquire) - read);
        if (!count) return 0;
        const size_t offset = read % samples_.size();
        const auto first = std::min(count, samples_.size() - offset);
        std::copy_n(samples_.data() + offset, first, output);
        if (first < count) std::copy_n(samples_.data(), count - first, output + first);
        read_.store(read + count, std::memory_order_release);
        return count;
    }

private:
    std::vector<Sample> samples_;
    std::atomic<size_t> written_{0}, read_{0};
};

class MonitorPcm {
public:
    void reset(uint32_t rate) {
        ring_.reset(rate / 4);
        rate_ = rate;
        reserve_ = 0;
        limit_ = rate / 10;
        primed_ = false;
    }

    bool configure(size_t decode_frames) {
        // Leave room for a full producer packet above the refill threshold.
        if (2 * decode_frames + monitor_packet_frames(rate_) > rate_ / 4) return false;
        reserve_ = 2 * decode_frames;
        limit_ = reserve_ + monitor_packet_frames(rate_);
        return true;
    }

    bool ready() const { return reserve_ && ring_.available() >= reserve_; }

    void offer(std::string_view pcm) {
        if (pcm.empty() || pcm.size() % 4 || pcm.size() > 4 * monitor_packet_frames(rate_)) return;
        const auto frames = pcm.size() / 4;
        std::array<int16_t, monitor_packet_frames(max_monitor_rate)> samples;
        for (size_t i = 0; i < frames; ++i) {
            unsigned value = 0;
            for (const char digit : pcm.substr(i * 4, 4)) {
                if (digit >= '0' && digit <= '9') value = value * 16 + (digit - '0');
                else if (digit >= 'a' && digit <= 'f') value = value * 16 + (digit - 'a') + 10;
                else return;
            }
            samples[i] = static_cast<int16_t>(
                value <= 0x7fff ? int(value) : int(value) - 0x10000);
        }
        ring_.write(samples.data(), frames, limit_);
    }

    void read(int16_t* output, size_t frames) {
        // After a gap, retain the available samples until two decoder blocks are ready.
        if (ring_.available() < (primed_ ? frames : std::max(frames, reserve_))) {
            std::fill_n(output, frames, int16_t{0});
            primed_ = false;
            return;
        }
        ring_.read(output, frames);
        primed_ = true;
    }

private:
    MonitorRing<int16_t> ring_;
    uint32_t rate_ = 0;
    size_t reserve_ = 0, limit_ = 0;
    bool primed_ = false;
};

} // namespace xsl
