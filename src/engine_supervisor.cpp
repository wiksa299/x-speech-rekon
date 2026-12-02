#include "engine_supervisor.hpp"

#include <algorithm>

namespace xsl {

namespace {
constexpr auto maximum_retry = 8000ms;
constexpr auto stable_service = 10s;
} // namespace

EngineSupervisor::EngineSupervisor(fs::path executable, Process::MonitorSink monitor)
    : process_(std::move(executable), Process::Mode::engine, std::move(monitor)), worker_([this] { run(); }) {}

EngineSupervisor::~EngineSupervisor() { close(); }

bool EngineSupervisor::restart(Clock::time_point now, bool automatic) {
    std::lock_guard lock(mutex_);
    if (phase_ == Phase::starting || phase_ == Phase::stopping || (automatic && now < retry_at_)) return false;
    if (automatic && phase_ != Phase::stopped) retry_interval_ = std::min(retry_interval_ * 2, maximum_retry);
    phase_ = Phase::starting;
    fault_ = Fault::none;
    healthy_since_.reset();
    retry_at_ = now + retry_interval_;
    request_ = Request::restart;
    changed_.notify_one();
    return true;
}

bool EngineSupervisor::suspend() {
    std::lock_guard lock(mutex_);
    if (phase_ == Phase::starting || phase_ == Phase::stopping) return false;
    phase_ = Phase::stopping;
    request_ = Request::suspend;
    changed_.notify_one();
    return true;
}

bool EngineSupervisor::transitioning() const {
    std::lock_guard lock(mutex_);
    return phase_ == Phase::starting || phase_ == Phase::stopping;
}

bool EngineSupervisor::connecting() const {
    std::lock_guard lock(mutex_);
    return phase_ == Phase::starting || phase_ == Phase::waiting_for_hello;
}

bool EngineSupervisor::send(const Json& command) {
    std::lock_guard lock(mutex_);
    return phase_ == Phase::online && process_.send(command);
}

void EngineSupervisor::observe_service(bool healthy, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    if (!healthy || phase_ != Phase::online) {
        healthy_since_.reset();
    } else if (!healthy_since_) {
        healthy_since_ = now;
    } else if (retry_interval_ != first_retry && now - *healthy_since_ >= stable_service) {
        retry_interval_ = first_retry;
        retry_at_ = now;
    }
}

void EngineSupervisor::fail(Fault fault) {
    phase_ = Phase::failed;
    fault_ = fault;
}

EngineSupervisor::Update EngineSupervisor::drain(Clock::time_point now) {
    std::lock_guard lock(mutex_);
    Update update;
    if (phase_ == Phase::stopped) update.fault = Fault::disconnected;
    if (phase_ == Phase::failed) update.fault = fault_;
    if (phase_ != Phase::waiting_for_hello && phase_ != Phase::online) return update;

    auto inbox = process_.drain();
    // Lifecycle transitions close this gate and join the reader before a new instance opens it.
    for (auto& frame : inbox.frames) {
        const bool hello = frame.message.at("type") == "hello";
        if (hello && phase_ == Phase::waiting_for_hello) {
            if (frame.received >= hello_deadline_) { fail(Fault::hello_timeout); break; }
            const auto& message = frame.message;
            const auto devices = message.find("devices");
            const auto version = message.find("version");
            if (message.value("protocol", Json{}) != 1 || version == message.end() || !version->is_string() ||
                devices == message.end() || !devices->is_array() ||
                !std::all_of(devices->begin(), devices->end(), [](const Json& device) {
                    return device.contains("id") && device["id"].is_string() &&
                           device.contains("label") && device["label"].is_string();
                })) { fail(Fault::protocol); break; }
            update.hello = Hello{version->get<std::string>(), std::move(frame.message["devices"]), frame.received};
            phase_ = Phase::online;
        } else if (hello || phase_ != Phase::online) {
            fail(Fault::protocol);
            break;
        } else {
            update.frames.push_back(std::move(frame));
        }
    }
    if (phase_ == Phase::waiting_for_hello && now >= hello_deadline_) fail(Fault::hello_timeout);
    if (inbox.failed && phase_ != Phase::failed)
        fail(inbox.invalid_protocol ? Fault::protocol : Fault::disconnected);
    if (phase_ == Phase::failed) update.fault = fault_;
    return update;
}

void EngineSupervisor::run() {
    for (;;) {
        Request request;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [&] { return request_.has_value(); });
            request = *request_;
            request_.reset();
        }
        bool started = false;
        if (request == Request::restart) {
            try { started = process_.start(); }
            catch (const std::exception&) { process_.stop(); }
        } else {
            process_.stop();
        }
        if (request == Request::close) return;

        const auto now = Clock::now();
        std::lock_guard lock(mutex_);
        if (request_ == Request::close) continue;
        if (started) {
            phase_ = Phase::waiting_for_hello;
            hello_deadline_ = now + 5s;
        } else if (request == Request::restart) {
            retry_at_ = std::max(retry_at_, now + 2s);
            fail(Fault::start);
        } else {
            phase_ = Phase::stopped;
        }
    }
}

void EngineSupervisor::close() {
    if (!worker_.joinable()) return;
    {
        std::lock_guard lock(mutex_);
        phase_ = Phase::stopping;
        request_ = Request::close;
    }
    changed_.notify_one();
    worker_.join();
}

} // namespace xsl
