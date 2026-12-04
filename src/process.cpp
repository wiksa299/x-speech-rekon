#include "core.hpp"
#include "monitor_pcm.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <random>
#include <thread>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

namespace xsl {

namespace {
constexpr size_t inbox_capacity = 128;
constexpr size_t telemetry_limit = 32;

struct TelemetryKey {
    enum class Kind { level, download_progress };
    Kind kind;
    uint64_t id;
};

std::optional<TelemetryKey> telemetry_key(const Json& message) {
    const auto& type = message.at("type");
    const bool level = type == "level";
    if (!level && type != "download_progress") return std::nullopt;
    const auto key = message.find(level ? "session" : "ticket");
    if (key == message.end() || !key->is_number_unsigned() || *key == 0) return std::nullopt;
    return TelemetryKey{level ? TelemetryKey::Kind::level : TelemetryKey::Kind::download_progress, key->get<uint64_t>()};
}
} // namespace

#ifdef _WIN32
using Pipe = HANDLE;
constexpr Pipe no_pipe = nullptr;
static void close_pipe(Pipe& pipe) {
    if (pipe) CloseHandle(std::exchange(pipe, no_pipe));
}
#else
using Pipe = int;
constexpr Pipe no_pipe = -1;
static void close_pipe(Pipe& pipe) {
    if (pipe != no_pipe) close(std::exchange(pipe, no_pipe));
}
#endif

struct Process::Impl {
    explicit Impl(fs::path executable, Mode process_mode, MonitorSink sink)
        : path(std::move(executable)), mode(process_mode), monitor(std::move(sink)) {}
    fs::path path;
    Mode mode;
    MonitorSink monitor;
    Pipe from_engine = no_pipe;
    Pipe to_engine = no_pipe;
#ifdef _WIN32
    HANDLE child = nullptr;
    HANDLE job = nullptr;
#else
    pid_t child = -1;
    Pipe wake[2] = {no_pipe, no_pipe};
    bool wait_for_pipe(Pipe pipe, short events) const;
#endif
    std::thread reader;
    std::thread writer;
    std::mutex mutex;
    std::condition_variable available;
    std::deque<std::string> outbound;
    std::vector<EngineFrame> inbound;
    fs::path scratch;
    std::atomic<bool> dead{true};
    bool invalid_protocol = false;

    bool spawn();
    void terminate(std::chrono::milliseconds grace);
    void read_messages();
    void write_messages();
    bool enqueue_frame(EngineFrame frame);
    void fail(bool invalid = false) {
        {
            std::lock_guard lock(mutex);
            invalid_protocol |= invalid;
            dead = true;
        }
        available.notify_all();
    }
};

#ifdef _WIN32
bool Process::Impl::spawn() {
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    HANDLE input = nullptr, output = nullptr, error = nullptr;
    bool success = false;
    if (CreatePipe(&input, &to_engine, &security, 0) &&
        CreatePipe(&from_engine, &output, &security, 0) &&
        SetHandleInformation(from_engine, HANDLE_FLAG_INHERIT, 0) &&
        SetHandleInformation(to_engine, HANDLE_FLAG_INHERIT, 0)) {
        error = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            &security, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (error != INVALID_HANDLE_VALUE) {
            STARTUPINFOEXW startup{};
            startup.StartupInfo.cb = sizeof(startup);
            startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            startup.StartupInfo.hStdInput = input;
            startup.StartupInfo.hStdOutput = output;
            startup.StartupInfo.hStdError = error;
            SIZE_T size = 0;
            InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
            std::vector<unsigned char> storage(size);
            startup.lpAttributeList = reinterpret_cast<PPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
            if (InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) {
                HANDLE handles[] = {input, output, error};
                if (UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                        PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles, sizeof(handles), nullptr, nullptr)) {
                    job = CreateJobObjectW(nullptr, nullptr);
                    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
                    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                    PROCESS_INFORMATION process{};
                    auto executable = path.wstring();
                    auto command = L"\"" + executable + L"\"";
                    if (mode == Mode::preferences) command += L" --write-preferences";
                    if (mode == Mode::clipboard) command += L" --clipboard";
                    if (job && SetInformationJobObject(job, JobObjectExtendedLimitInformation,
                                                       &limits, sizeof(limits)) &&
                        CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE,
                            CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT,
                            nullptr, nullptr, &startup.StartupInfo, &process)) {
                        child = process.hProcess;
                        success = AssignProcessToJobObject(job, child) &&
                                  ResumeThread(process.hThread) != DWORD(-1);
                        if (!success) TerminateProcess(child, 1);
                        CloseHandle(process.hThread);
                    }
                }
                DeleteProcThreadAttributeList(startup.lpAttributeList);
            }
            close_pipe(error);
        }
    }
    close_pipe(input);
    close_pipe(output);
    return success;
}

void Process::Impl::terminate(std::chrono::milliseconds grace) {
    if (child) {
        if (WaitForSingleObject(child, static_cast<DWORD>(grace.count())) != WAIT_OBJECT_0) {
            if (!job || !TerminateJobObject(job, 1)) TerminateProcess(child, 1);
            WaitForSingleObject(child, mode == Mode::engine ? 500 : 50);
        }
        close_pipe(child);
    }
    close_pipe(job);
}

#else
static bool pipe_cloexec(int (&ends)[2]) {
#ifdef __APPLE__
    return pipe(ends) == 0 && fcntl(ends[0], F_SETFD, FD_CLOEXEC) == 0 &&
           fcntl(ends[1], F_SETFD, FD_CLOEXEC) == 0;
#else
    return pipe2(ends, O_CLOEXEC) == 0;
#endif
}

bool Process::Impl::spawn() {
    if (child >= 0) return false; // A cancelled storage operation may still be completing in the kernel.
    int input[2] = {-1, -1};
    int output[2] = {-1, -1};
    bool success = false;
    if (pipe_cloexec(input) && pipe_cloexec(output)) {
        posix_spawn_file_actions_t actions;
        if (posix_spawn_file_actions_init(&actions) == 0) {
            posix_spawnattr_t attributes;
            const bool attr_ready = posix_spawnattr_init(&attributes) == 0;
            auto executable = path.string();
            char preferences_arg[] = "--write-preferences";
            char clipboard_arg[] = "--clipboard";
            char* args[] = {executable.data(), mode == Mode::engine ? nullptr :
                mode == Mode::preferences ? preferences_arg : clipboard_arg, nullptr};
            if (attr_ready && posix_spawnattr_setpgroup(&attributes, 0) == 0 &&
                posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP) == 0 &&
                (mode == Mode::engine || (pipe_cloexec(wake) && fcntl(input[1], F_SETFL, O_NONBLOCK) == 0)) &&
                posix_spawn_file_actions_adddup2(&actions, input[0], STDIN_FILENO) == 0 &&
                posix_spawn_file_actions_adddup2(&actions, output[1], STDOUT_FILENO) == 0 &&
                posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0) {
                pid_t pid = -1;
#ifdef __APPLE__
                auto* environment = *_NSGetEnviron();
#else
                auto* environment = environ;
#endif
                if (posix_spawn(&pid, executable.c_str(), &actions, &attributes, args, environment) == 0) {
                    child = pid;
                    to_engine = std::exchange(input[1], no_pipe);
                    from_engine = std::exchange(output[0], no_pipe);
                    success = true;
                }
            }
            if (attr_ready) posix_spawnattr_destroy(&attributes);
            posix_spawn_file_actions_destroy(&actions);
        }
    }
    for (int& fd : input) close_pipe(fd);
    for (int& fd : output) close_pipe(fd);
    return success;
}

void Process::Impl::terminate(std::chrono::milliseconds grace) {
    if (child < 0) return;
    const auto deadline = Clock::now() + grace;
    bool owned = true;
    for (;;) {
        siginfo_t status{};
        const auto result = waitid(P_PID, static_cast<id_t>(child), &status, WEXITED | WNOHANG | WNOWAIT);
        if (result < 0 && errno == ECHILD) { owned = false; break; }
        if ((result == 0 && status.si_pid) || Clock::now() >= deadline) break;
        if (result == 0 || errno != EINTR) std::this_thread::sleep_for(5ms);
    }
    // Keep the group ID reserved until any dialog descendants have been stopped.
    if (owned) {
        if (kill(-child, SIGKILL) != 0) kill(child, SIGKILL);
        const auto reap_deadline = Clock::now() + 50ms;
        for (;;) {
            const auto result = waitpid(child, nullptr, mode == Mode::engine ? 0 : WNOHANG);
            if (result > 0 || (result < 0 && errno == ECHILD)) break;
            if (mode != Mode::engine && Clock::now() >= reap_deadline) return;
            if (result < 0 && errno != EINTR) break;
            if (result == 0) std::this_thread::sleep_for(1ms);
        }
    }
    child = -1;
}

bool Process::Impl::wait_for_pipe(Pipe pipe, short events) const {
    pollfd descriptors[] = {{pipe, events, 0}, {wake[0], POLLIN, 0}};
    int result;
    do { result = poll(descriptors, 2, -1); } while (result < 0 && errno == EINTR);
    return result > 0 && !descriptors[1].revents;
}
#endif

bool Process::Impl::enqueue_frame(EngineFrame frame) {
    std::lock_guard lock(mutex);
    const auto incoming = telemetry_key(frame.message);
    if (!incoming && inbound.size() < inbox_capacity) {
        inbound.push_back(std::move(frame));
        return true;
    }
    auto oldest_sample = inbound.end();
    auto previous_sample = inbound.end();
    size_t sample_count = 0;
    for (auto it = inbound.begin(); it != inbound.end(); ++it) {
        const auto key = telemetry_key(it->message);
        if (!key) continue;
        if (oldest_sample == inbound.end()) oldest_sample = it;
        if (incoming && incoming->kind == key->kind && incoming->id == key->id) {
            previous_sample = it;
            break;
        }
        ++sample_count;
    }
    if (previous_sample != inbound.end()) {
        // Keep the remaining frames in arrival order, including confirmations and results.
        inbound.erase(previous_sample);
    } else if (inbound.size() >= inbox_capacity || (incoming && sample_count >= telemetry_limit)) {
        if (oldest_sample != inbound.end()) inbound.erase(oldest_sample);
        else return incoming.has_value(); // Drop telemetry when all the space is needed for reliable frames.
    }
    inbound.push_back(std::move(frame));
    return true;
}

void Process::Impl::read_messages() {
    std::string pending;
    char buffer[4096];
    while (!dead) {
#ifdef _WIN32
        DWORD count = 0;
        if (!ReadFile(from_engine, buffer, sizeof(buffer), &count, nullptr) || !count) break;
#else
        if (mode != Mode::engine && !wait_for_pipe(from_engine, POLLIN)) break;
        const auto count = read(from_engine, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
#endif
        bool invalid = false;
        for (size_t offset = 0; offset < size_t(count); ++offset) {
            if (buffer[offset] != '\n') {
                pending.push_back(buffer[offset]);
                if (pending.size() > max_frame) { invalid = true; break; }
                continue;
            }
            const auto received = Clock::now();
            auto message = Json::parse(pending, nullptr, false);
            pending.clear();
            if (!message.is_object() || !message.contains("type") || !message["type"].is_string()) { invalid = true; break; }
            if (message["type"] == "monitor_pcm") {
                const auto session = message.find("session");
                const auto pcm = message.find("pcm");
                const auto rate = message.find("rate");
                const auto frequency = rate == message.end() ? uint64_t(sample_rate) :
                    rate->is_number_unsigned() ? rate->get<uint64_t>() : 0;
                if (monitor && session != message.end() && session->is_number_unsigned() &&
                    pcm != message.end() && pcm->is_string() && valid_monitor_rate(frequency))
                    monitor(session->get<uint64_t>(), static_cast<uint32_t>(frequency), pcm->get_ref<const std::string&>());
                continue;
            }
            if (!enqueue_frame({std::move(message), received})) { invalid = true; break; }
        }
        if (invalid) { fail(true); return; }
    }
    fail();
}

void Process::Impl::write_messages() {
#ifndef _WIN32
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &signals, nullptr);
#endif
    while (!dead) {
        std::string next;
        {
            std::unique_lock lock(mutex);
            available.wait(lock, [&] { return dead || !outbound.empty(); });
            if (dead) break;
            next = std::move(outbound.front());
            outbound.pop_front();
        }
        size_t offset = 0;
        while (offset < next.size()) {
#ifdef _WIN32
            DWORD count = 0;
            if (!WriteFile(to_engine, next.data() + offset, DWORD(next.size() - offset), &count, nullptr) ||
                !count) { fail(); break; }
#else
            if (mode != Mode::engine && !wait_for_pipe(to_engine, POLLOUT)) break;
            const auto count = write(to_engine, next.data() + offset, next.size() - offset);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && errno == EAGAIN && mode != Mode::engine) continue;
            if (count <= 0) { fail(); break; }
#endif
            offset += size_t(count);
        }
    }
}

Process::Process(fs::path executable, Mode mode, MonitorSink monitor)
    : impl_(std::make_unique<Impl>(fs::absolute(executable), mode, std::move(monitor))) {}
Process::~Process() { stop(); }

bool Process::start() {
    stop();
    auto& state = *impl_;
    std::error_code error;
    const auto temporary = state.mode == Mode::engine ? fs::temp_directory_path(error) : fs::path{};
    if (!temporary.empty() && !error) {
#ifdef _WIN32
        std::random_device random;
        for (int attempt = 0; attempt < 8 && state.scratch.empty(); ++attempt) {
            const auto folder = temporary / ("xsl-engine-" + std::to_string(random()) + "-" + std::to_string(random()));
            if (fs::create_directory(folder, error)) state.scratch = folder;
        }
#else
        auto pattern = (temporary / "xsl-engine-XXXXXX").string();
        if (mkdtemp(pattern.data())) state.scratch = fs::path(pattern);
#endif
    }
    if (!state.spawn()) {
        stop();
        return false;
    }
    {
        std::lock_guard lock(state.mutex);
        state.invalid_protocol = false;
        state.dead = false;
    }
    try {
        state.reader = std::thread([&state] { state.read_messages(); });
        state.writer = std::thread([&state] { state.write_messages(); });
    } catch (const std::system_error&) {
        stop();
        return false;
    }
    return true;
}

bool Process::send(const Json& message) {
    auto& state = *impl_;
    const auto type = message.value("type", "");
    auto line = wire_frame(message);
    std::lock_guard lock(state.mutex);
    if (state.dead) return false;
    if (type == "configure" && !state.scratch.empty()) {
        auto configuration = message;
        configuration["scratch"] = state.scratch.u8string();
        line = wire_frame(configuration);
    }
    const bool control = type == "end" || type == "cancel" || type == "shutdown" ||
        type == "mic_stop" || type == "mic_clear" || type == "cancel_file";
    if (line.empty() || state.outbound.size() >= (control ? 68u : 64u)) return false;
    state.outbound.push_back(std::move(line));
    state.available.notify_one();
    return true;
}

EngineInbox Process::drain() {
    auto& state = *impl_;
    std::lock_guard lock(state.mutex);
    EngineInbox inbox{{}, state.dead, state.invalid_protocol};
    inbox.frames.swap(state.inbound);
    return inbox;
}

std::vector<Json> Process::receive() {
    auto inbox = drain();
    std::vector<Json> messages;
    messages.reserve(inbox.frames.size());
    for (auto& frame : inbox.frames) messages.push_back(std::move(frame.message));
    return messages;
}

bool Process::failed() const { return impl_->dead; }

void Process::stop() {
    auto& state = *impl_;
    const bool graceful = state.mode == Mode::engine && !state.dead && state.writer.joinable() &&
                          send({{"type", "shutdown"}});
#ifdef _WIN32
    state.terminate(graceful ? 275ms : 0ms);
#else
    state.terminate(graceful ? 125ms : 0ms);
#endif
    state.fail();
    if (state.mode != Mode::engine) {
#ifdef _WIN32
        // A child stuck in filesystem I/O may still hold its pipe ends during process termination.
        const auto interrupt = [](std::thread& thread) {
            if (!thread.joinable()) return;
            const auto handle = thread.native_handle();
            while (WaitForSingleObject(handle, 0) == WAIT_TIMEOUT) {
                CancelSynchronousIo(handle);
                WaitForSingleObject(handle, 1);
            }
        };
        interrupt(state.writer);
        interrupt(state.reader);
#else
        if (state.wake[1] != no_pipe) {
            const char signal = 1;
            ssize_t written;
            do { written = write(state.wake[1], &signal, 1); } while (written < 0 && errno == EINTR);
        }
#endif
    }
    if (state.writer.joinable()) state.writer.join();
    if (state.reader.joinable()) state.reader.join();
#ifndef _WIN32
    for (auto& pipe : state.wake) close_pipe(pipe);
#endif
    close_pipe(state.to_engine);
    close_pipe(state.from_engine);
    if (!state.scratch.empty()) {
        std::error_code error;
        fs::remove_all(state.scratch, error);
        state.scratch.clear();
    }
    std::lock_guard lock(state.mutex);
    state.outbound.clear();
    state.inbound.clear();
}

} // namespace xsl
