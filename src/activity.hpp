#pragma once

#include "core.hpp"

namespace xsl {

enum class ActivityPhase { awaiting_audio, capturing, released_before_audio, transcribing };

struct ActivityProgress {
    Clock::time_point requested_at{};
    std::optional<Clock::time_point> processing_since;
    std::optional<Clock::time_point> first_audio_at, confirmed_at;
    bool microphone = false;

    ActivityPhase phase() const {
        if (!microphone) return ActivityPhase::transcribing;
        if (processing_since) {
            const auto audio = first_audio_at ? first_audio_at : confirmed_at;
            return audio && *audio <= *processing_since ? ActivityPhase::transcribing :
                ActivityPhase::released_before_audio;
        }
        return confirmed_at ? ActivityPhase::capturing : ActivityPhase::awaiting_audio;
    }

    void record_audio(Clock::time_point observed, std::optional<Clock::time_point> captured) {
        if (microphone && !first_audio_at && captured && *captured >= requested_at && *captured <= observed)
            first_audio_at = captured;
    }

    void confirm_audio(Clock::time_point now, std::optional<Clock::time_point> captured = {}) {
        record_audio(now, captured);
        if (microphone && !confirmed_at && now >= requested_at) confirmed_at = now;
    }

    std::optional<uint32_t> first_audio_ms() const { return elapsed(first_audio_at, requested_at); }
    std::optional<uint32_t> confirmation_ms() const {
        return first_audio_at ? elapsed(confirmed_at, *first_audio_at) : std::nullopt;
    }
    std::optional<uint32_t> capture_delay_ms() const {
        if (processing_since && confirmed_at && *confirmed_at > *processing_since) return {};
        return elapsed(confirmed_at, requested_at);
    }

private:
    static std::optional<uint32_t> elapsed(std::optional<Clock::time_point> end, Clock::time_point start) {
        if (!end || *end < start) return {};
        return static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(*end - start).count());
    }
};

} // namespace xsl
