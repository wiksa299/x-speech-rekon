#pragma once

#include "core.hpp"

#include <condition_variable>
#include <mutex>
#include <thread>

namespace xsl {

// Entry point for the isolated storage mode of xsl-engine.
int run_preferences_writer(std::istream& input, std::ostream& output);

class PreferencesWriter {
public:
    struct Status {
        uint64_t requested = 0;
        uint64_t completed = 0;
        uint64_t saved = 0;

        bool pending() const { return completed != requested; }
        bool failed() const { return !pending() && saved != requested; }
    };

    PreferencesWriter(fs::path path, fs::path executable);
    ~PreferencesWriter();
    Status status() const;
    void save(Json contents);
    bool close();

private:
    struct Update {
        uint64_t revision;
        Json contents;
    };

    void run();
    bool write(Process& process, const Update& update);
    fs::path path_;
    fs::path executable_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<Update> pending_;
    Status status_;
    std::optional<Clock::time_point> shutdown_deadline_;
    std::thread worker_;
};

} // namespace xsl
