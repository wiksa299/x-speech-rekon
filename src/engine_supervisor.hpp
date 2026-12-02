#pragma once

#include "core.hpp"

#include <condition_variable>
#include <mutex>
#include <thread>

namespace xsl {

class EngineSupervisor {
public:
    enum class Fault { none, start, hello_timeout, protocol, disconnected };
    struct Hello {
        std::string version;
        Json devices;
        Clock::time_point received;
    };
    struct Update {
        std::optional<Hello> hello;
        std::vector<EngineFrame> frames;
        Fault fault = Fault::none;
    };

    explicit EngineSupervisor(fs::path executable, Process::MonitorSink monitor = {});
    ~EngineSupervisor();
    bool restart(Clock::time_point now, bool automatic);
    bool suspend();
    bool transitioning() const;
    bool connecting() const;
    bool send(const Json& command);
    Update drain(Clock::time_point now);
    void observe_service(bool healthy, Clock::time_point now);
    void close();

private:
    enum class Phase { stopped, starting, waiting_for_hello, online, stopping, failed };
    enum class Request { restart, suspend, close };
    static constexpr auto first_retry = 500ms;

    void run();
    void fail(Fault fault);

    Process process_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::optional<Request> request_;
    Phase phase_ = Phase::stopped;
    Fault fault_ = Fault::none;
    Clock::time_point hello_deadline_{}, retry_at_{};
    std::chrono::milliseconds retry_interval_ = first_retry;
    std::optional<Clock::time_point> healthy_since_;
    std::thread worker_;
};

} // namespace xsl
