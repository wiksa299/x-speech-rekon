#pragma once

#include "core.hpp"

namespace xsl {

enum class AudioOutputs { unavailable, shared, separate };

// Owns a private FMOD stream on the selected X-Plane output.
class MonitorOutput {
public:
    MonitorOutput();
    ~MonitorOutput();
    AudioOutputs outputs() const;
    const char* start(uint64_t session, bool radio, bool low_latency);
    void stop();
    void stop(uint64_t session);
    bool playing() const;
    uint64_t session() const;
    void offer(uint64_t session, std::string_view pcm);

private:
    struct Stream;
    std::unique_ptr<Stream> stream_;
};

} // namespace xsl
