#include "audio.hpp"
#include "desktop.hpp"
#include "fluid_weights.hpp"
#include "models.hpp"
#include "monitor_pcm.hpp"
#include "preferences_writer.hpp"

#include <transcribe.h>
#include <transcribe/listen.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <mutex>
#include <thread>
#include <variant>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <psapi.h>
#else
#include <unistd.h>
#ifdef __APPLE__
#include <libproc.h>
#endif
#endif

namespace xsl {
namespace {

AudioInput audio_input(const Json& request) {
    return {request.value("microphone", ""), request.value("sidetone", false),
            request.value("low_latency_monitoring", false), request.value("native_capture", false)};
}

struct Begin {
    explicit Begin(const Json& request)
        : session(protocol_id(request, "session")),
          generation(request.contains("generation") ? protocol_id(request, "generation") : 0),
          input(audio_input(request)), wav(fs::u8path(request.value("wav", ""))),
          injection(fs::u8path(request.value("injection", ""))),
          terms(request.value("terms", std::vector<std::string>{})), language(request.value("language", "")),
          gain(std::min(request.value("monitor_gain_percent", XSL_DEFAULT_MONITOR_GAIN_PERCENT),
                        XSL_MAX_MONITOR_GAIN_PERCENT)),
          cpu_threads(request.value("cpu_threads", 0)),
          beam(std::clamp(request.value("beam_width", 1), 1, int(XSL_MAX_CANDIDATES))),
          boost(std::clamp(request.value("vocabulary_weight", -1.0f), -1.0f, 4.0f)),
          microphone_test(request.value("microphone_test", false)), timings(request.value("diagnostic_timings", false)),
          early(request.value("early", false)), stream_monitor(request.value("stream_monitor", false)),
          reduce_cpu_memory(request.value("reduce_cpu_memory", false)) {
        if (microphone_test && !wav.empty()) throw std::invalid_argument("Invalid begin request");
    }
    uint64_t session, generation;
    AudioInput input;
    fs::path wav, injection;
    std::vector<std::string> terms;
    std::string language;
    uint32_t gain;
    int cpu_threads, beam;
    float boost;
    bool microphone_test, timings, early, stream_monitor, reduce_cpu_memory;
};

struct Configure {
    explicit Configure(const Json& request)
        : generation(protocol_id(request, "generation")), path(request.value("path", "")),
          sha256(request.value("sha256", "")), compute(request.value("compute", "cpu")),
          model(request.value("model", "")), scratch(fs::u8path(request.value("scratch", ""))),
          preload(request.value("preload", false)), reduce_cpu_memory(request.value("reduce_cpu_memory", false)) {}
    uint64_t generation;
    std::string path, sha256, compute, model;
    fs::path scratch;
    bool preload, reduce_cpu_memory;
};

struct Unload { uint64_t generation; };
struct AudioPreparation { bool enabled; AudioInput input; };

std::optional<uint64_t> resident_bytes() {
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS memory{};
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)) && memory.WorkingSetSize)
        return memory.WorkingSetSize;
#elif defined(__APPLE__)
    proc_taskinfo memory{};
    if (proc_pidinfo(getpid(), PROC_PIDTASKINFO, 0, &memory, sizeof(memory)) == sizeof(memory) &&
        memory.pti_resident_size) return memory.pti_resident_size;
#else
    const auto page_size = sysconf(_SC_PAGESIZE);
    std::ifstream statm("/proc/self/statm");
    uint64_t total_pages = 0, resident_pages = 0;
    if (page_size > 0 && (statm >> total_pages >> resident_pages) && resident_pages)
        return resident_pages * static_cast<uint64_t>(page_size);
#endif
    return std::nullopt;
}

class Engine {
public:
    ~Engine() { unload(); }

    int run() {
        static constexpr struct {
            std::string_view kind;
            const char* label;
            transcribe_backend_request request;
        } backends[] = {
            {"vulkan", "Vulkan", TRANSCRIBE_BACKEND_VULKAN},
            {"metal", "Metal", TRANSCRIBE_BACKEND_METAL},
        };
        Json devices = Json::array();
        for (int i = 0; i < transcribe_device_count(); ++i) {
            const auto device = transcribe_device_get(i);
            transcribe_device_info info{};
            transcribe_device_info_init(&info);
            if (transcribe_device_get_info(device, &info) != TRANSCRIBE_OK || !info.kind || !info.name || !*info.name ||
                info.device_type == TRANSCRIBE_DEVICE_TYPE_CPU) continue;
            const auto backend = std::find_if(std::begin(backends), std::end(backends),
                [&](const auto& item) { return item.kind == info.kind; });
            if (backend == std::end(backends)) continue;
            const auto id = std::string(backend->kind) + "/" +
                (info.device_id && *info.device_id ? info.device_id : info.name);
            const auto label = std::string(backend->label) + " · " +
                (info.description && *info.description ? info.description : info.name);
            gpu_devices_.emplace(id, ComputeDevice{device, label, backend->request});
            bool shared = info.device_type == TRANSCRIBE_DEVICE_TYPE_IGPU;
#if defined(__APPLE__) && defined(__aarch64__)
            shared = shared || backend->request == TRANSCRIBE_BACKEND_METAL;
#endif
            devices.push_back({{"id", id}, {"label", label}, {"shared_memory", shared}});
        }
        Json hello = {{"type", "hello"}, {"protocol", 1}, {"version", transcribe_version()},
                      {"devices", std::move(devices)}};
        publish(hello);
        std::vector<std::thread> workers;
        Json message;
        int status = 0;
        try {
            workers.reserve(7);
            workers.emplace_back([this] { inference_loop(); });
            workers.emplace_back([this] { capture_loop(); });
            workers.emplace_back([this] { audio_loop(); });
            workers.emplace_back([this] { file_loop(false); });
            workers.emplace_back([this] { file_loop(true); });
            workers.emplace_back([this] { memory_loop(); });
            workers.emplace_back([this] { download_loop(); });
            while (read_frame(std::cin, message)) {
                const auto type = message.value("type", "");
                if (type == "shutdown") break;
                auto rejection = enqueue(type, std::move(message));
                if (!rejection.is_null()) publish(rejection);
            }
        } catch (const std::exception& error) {
            std::cerr << "Engine control loop: " << error.what() << '\n';
            status = 1;
        }
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            for (auto& job : file_controls_) *job.second = true;
            if (download_control_) *download_control_ = true;
            microphone_playing_ = 0;
            if (active_) active_->cancelled = true;
        }
        available_.notify_all();
        for (auto& worker : workers) worker.join();
        return status;
    }

private:
    struct Control {
        explicit Control(Begin request) : request(std::move(request)), recording(this->request.microphone_test) {}
        ~Control() { stop_capture(); }
        void stop_capture() {
            released = true;
            if (capture.valid()) capture.wait();
        }
        const Begin request;
        std::atomic<bool> released{false};
        std::atomic<bool> cancelled{false};
        Recording recording;
        std::promise<void> capture_done;
        std::future<void> capture;
    };
    using InferenceJob = std::variant<Configure, Unload, std::shared_ptr<Control>>;
    struct FileJob {
        Json request;
        std::shared_ptr<std::atomic<bool>> cancelled;
    };

    FileJob file_job(Json message) {
        auto cancelled = std::make_shared<std::atomic<bool>>(false);
        file_controls_[message.value("ticket", uint64_t(0))] = cancelled;
        return {std::move(message), std::move(cancelled)};
    }

    void forget_file(uint64_t ticket, const FileJob& job) {
        const auto found = file_controls_.find(ticket);
        if (found != file_controls_.end() && found->second == job.cancelled) file_controls_.erase(found);
    }

    Json enqueue(const std::string& type, Json message) {
        std::lock_guard lock(mutex_);
        if (type == "begin") {
            Begin request(message);
            if (active_) return {{"type", "result"}, {"session", request.session}, {"status", XSL_BUSY}};
            if (!request.microphone_test && (!request.generation || request.generation != queued_generation_))
                return {{"type", "result"}, {"session", request.session}, {"status", XSL_MODEL_UNAVAILABLE}};
            microphone_playing_ = 0;
            active_ = std::make_shared<Control>(std::move(request));
            if (active_->request.wav.empty()) {
                active_->capture = active_->capture_done.get_future();
                capture_job_ = active_;
            }
            if (active_->request.microphone_test) {
                microphone_take_ = active_->request.session;
                microphone_test_ = active_;
            } else {
                inference_.push_back(active_);
            }
        } else if (type == "end" || type == "cancel") {
            if (active_ && active_->request.session == protocol_id(message, "session")) {
                if (type == "end") active_->released = true;
                else active_->cancelled = true;
            }
        } else if (type == "mic_play") {
            const auto session = protocol_id(message, "session");
            if (!session || active_ || playback_session_ || microphone_take_ != session)
                return {{"type", "mic_playback"}, {"session", session}, {"ok", false}};
            microphone_playing_ = session;
            playback_session_ = session;
            playback_requested_ = true;
        } else if (type == "mic_stop" || type == "mic_clear") {
            const auto session = protocol_id(message, "session");
            if (microphone_playing_ == session) microphone_playing_ = 0;
            if (type == "mic_clear" && microphone_take_ == session) microphone_take_ = 0;
        } else if (type == "prepare_audio") {
            pending_audio_ = AudioPreparation{message.value("enabled", false), audio_input(message)};
        } else if (type == "microphones") {
            enumerate_microphones_ = true;
        } else if (type == "cancel_file") {
            const auto control = file_controls_.find(message.value("ticket", uint64_t(0)));
            if (control != file_controls_.end()) *control->second = true;
        } else if (type == "download") {
            if (download_control_) return file_error(type, message, "busy");
            download_job_ = file_job(std::move(message));
            download_control_ = download_job_->cancelled;
        } else if (type == "memory") {
            memory_job_ = std::move(message);
        } else if (type == "scan" || type == "identify" || type == "browse" || type == "browse_wav") {
            const bool dialog = type == "browse" || type == "browse_wav";
            auto& jobs = dialog ? dialog_jobs_ : file_jobs_;
            if (jobs.size() >= (dialog ? 1u : 8u)) return file_error(type, message, "busy");
            jobs.push_back(file_job(std::move(message)));
        } else if (type == "configure" || type == "unload") {
            InferenceJob next = type == "configure" ? InferenceJob{Configure(message)} :
                InferenceJob{Unload{protocol_id(message, "generation")}};
            const auto* configuration = std::get_if<Configure>(&next);
            const auto generation = configuration ? configuration->generation : 0;
            if (generation && generation < queued_generation_) return {};
            // A begin or unload is a barrier between distinct configurations.
            if (!inference_.empty() && inference_.back().index() == next.index()) {
                inference_.back() = std::move(next);
            } else if (inference_.size() < 16) {
                inference_.push_back(std::move(next));
            } else {
                return {{"type", "inference_rejected"}, {"operation", type}, {"generation", message.at("generation")}};
            }
            if (generation) queued_generation_ = generation;
        }
        available_.notify_all();
        return {};
    }

    static Json file_error(const std::string& type, const Json& request, const char* status) {
        return {{"type", type}, {"ticket", request.value("ticket", uint64_t(0))}, {"status", status}};
    }

    void publish(const Json& event) {
        auto text = wire_frame(event);
        if (text.empty() && event.contains("ticket"))
            text = wire_frame(file_error(event.at("type"), event, "too_large"));
        std::lock_guard lock(output_);
        if (!text.empty()) std::cout << text << std::flush;
    }

    void state(uint32_t value) {
        Json message{{"type", "state"}, {"generation", generation_}, {"state", value}};
        if (value == XSL_MODEL_READY) {
            message["compute"] = actual_compute_;
            message["cpu_fallback"] = requested_compute_ != "cpu" && actual_compute_ == "CPU";
            message["reduced_cpu_memory"] = reduced_cpu_memory_;
            const auto weights = transcribe_listen_gpu_weight_bytes(model_.get());
            if (weights) message["gpu_weight_bytes"] = weights;
        }
        publish(message);
    }

    bool loaded() const {
        return model_ != nullptr;
    }

    void unload() {
        model_.reset();
    }

    bool load(bool reduce_cpu_memory) {
        if (loaded()) return true;
        if (path_.empty()) return false;
        state(XSL_MODEL_LOADING);
        if (!matches_digest(fs::u8path(path_), sha256_, stopping_)) {
            state(XSL_MODEL_MISSING);
            return false;
        }
        std::string inference_path = path_;
        const Profile profile{model_id_, {}, {}, {}, {}};
        if (profile.fluid()) {
            if (!fluid_weights_.prepare(model_id_, fs::u8path(path_), sha256_, stopping_, scratch_)) {
                std::cerr << "Could not prepare verified Fluid weights\n";
                state(XSL_MODEL_MISSING);
                return false;
            }
            inference_path = fluid_weights_.path().u8string();
        }
        transcribe_model_load_params params{};
        transcribe_model_load_params_init(&params);
        transcribe_model* candidate = nullptr;
        const auto gpu = gpu_devices_.find(requested_compute_);
        if (gpu != gpu_devices_.end()) {
            params.backend = gpu->second.backend;
            params.device = gpu->second.handle;
            if (transcribe_model_load_file(inference_path.c_str(), &params, &candidate) == TRANSCRIBE_OK)
                actual_compute_ = gpu->second.label;
        }
        reduced_cpu_memory_ = false;
        if (!candidate) {
            params.backend = TRANSCRIBE_BACKEND_CPU;
            params.device = nullptr;
            const bool keep_f16 = reduce_cpu_memory && profile.supports_reduced_cpu_memory();
            if (transcribe_listen_model_load_file(inference_path.c_str(), &params, keep_f16, &candidate) != TRANSCRIBE_OK) {
                state(XSL_MODEL_MISSING);
                return false;
            }
            actual_compute_ = "CPU";
            reduced_cpu_memory_ = keep_f16;
        }
        model_.reset(candidate);
        state(XSL_MODEL_READY);
        return true;
    }

    void configure(Configure next) {
        const Profile profile{next.model, {}, {}, {}, {}};
        if (!profile.supported()) next.path.clear();
        const bool new_weights = next.path != path_ || next.sha256 != sha256_ || next.model != model_id_;
        const bool memory_changed = loaded() && actual_compute_ == "CPU" && profile.supports_reduced_cpu_memory() &&
            next.reduce_cpu_memory != reduced_cpu_memory_;
        if (new_weights || next.compute != requested_compute_ || memory_changed) unload();
        if (new_weights) fluid_weights_.reset();
        scratch_ = std::move(next.scratch);
        path_ = std::move(next.path);
        sha256_ = std::move(next.sha256);
        requested_compute_ = std::move(next.compute);
        model_id_ = std::move(next.model);
        generation_ = next.generation;
        if (path_.empty()) state(XSL_MODEL_MISSING);
        else if (loaded()) state(XSL_MODEL_READY);
        else if (next.preload) load(next.reduce_cpu_memory);
        else state(XSL_MODEL_UNLOADED);
    }

    void finish(Control& control, Json result) {
        control.stop_capture();
        {
            std::lock_guard lock(mutex_);
            if (active_.get() == &control) active_.reset();
        }
        result["type"] = "result";
        result["session"] = control.request.session;
        const auto first_audio = control.recording.first_audio_ns.load();
        if (first_audio > 0) result["first_audio_ns"] = first_audio;
        publish(result);
    }

    void inference_loop() {
        for (;;) {
            auto next = take_inference();
            if (!next) return;
            if (auto* configuration = std::get_if<Configure>(&*next)) {
                configure(std::move(*configuration));
            } else if (const auto* request = std::get_if<Unload>(&*next)) {
                if (request->generation != generation_) continue;
                unload();
                state(path_.empty() ? XSL_MODEL_MISSING : XSL_MODEL_UNLOADED);
            } else {
                auto& control = *std::get<std::shared_ptr<Control>>(*next);
                finish(control, transcribe(control));
            }
        }
    }

    std::optional<InferenceJob> take_inference() {
        std::unique_lock lock(mutex_);
        available_.wait(lock, [&] { return stopping_ || !inference_.empty(); });
        if (stopping_) return std::nullopt;
        auto next = std::move(inference_.front());
        inference_.pop_front();
        return next;
    }

    void finish_playback(uint64_t session, bool ok) {
        {
            std::lock_guard lock(mutex_);
            ok = ok || !microphone_playing_;
            microphone_playing_ = 0;
            playback_session_ = 0;
        }
        publish({{"type", "mic_playback"}, {"session", session}, {"ok", ok}});
    }

    void audio_loop() {
        MicrophonePlayback playback;
        uint64_t playing = 0;
        for (;;) {
            std::shared_ptr<Control> test;
            uint64_t play = 0;
            bool enumerate = false;
            {
                std::unique_lock lock(mutex_);
                const auto ready = [&] {
                    return stopping_ || enumerate_microphones_ || playback_requested_ ||
                        (playing && !microphone_playing_) ||
                        (stored_take_ && stored_take_ != microphone_take_) ||
                        (microphone_test_ && (microphone_test_->recording.closed || microphone_test_->cancelled));
                };
                if (playing) available_.wait_for(lock, 5ms, ready);
                else available_.wait(lock, ready);
                if (stopping_) return;
                enumerate = std::exchange(enumerate_microphones_, false);
                if (std::exchange(playback_requested_, false)) play = playback_session_;
                if (microphone_test_ && (microphone_test_->recording.closed || microphone_test_->cancelled))
                    test = std::exchange(microphone_test_, {});
            }
            if (playing) {
                if (const auto completed = playback.poll()) {
                    finish_playback(playing, *completed);
                    playing = 0;
                }
            }
            if (!playing && stored_take_ && stored_take_ != microphone_take_) {
                std::vector<float>().swap(take_samples_);
                stored_take_ = 0;
            }
            if (play) {
                if (stored_take_ == play && microphone_playing_ == play &&
                        playback.start(take_samples_, play, microphone_playing_)) playing = play;
                else finish_playback(play, false);
            }
            if (test) finish(*test, measure_microphone(*test));
            if (enumerate) publish({{"type", "microphones"}, {"items", microphone_list()}});
        }
    }

    void memory_loop() {
        for (;;) {
            Json next;
            {
                std::unique_lock lock(mutex_);
                available_.wait(lock, [&] { return stopping_ || memory_job_; });
                if (stopping_) return;
                next = std::move(*memory_job_);
                memory_job_.reset();
            }
            const auto compute = next.value("compute", "");
            Json result{{"type", "memory"}, {"ticket", next.value("ticket", uint64_t(0))}, {"compute", compute}};
            if (const auto ram = resident_bytes()) result["ram_bytes"] = *ram;
            if (const auto device = gpu_devices_.find(compute); device != gpu_devices_.end()) {
                uint64_t bytes = 0;
                bool shared = false;
                if (transcribe_listen_gpu_memory(device->second.handle, &bytes, &shared)) {
                    result["gpu_bytes"] = bytes;
                    result["gpu_shared"] = shared;
                }
            }
            publish(result);
        }
    }

    void file_loop(bool dialog) {
        auto& jobs = dialog ? dialog_jobs_ : file_jobs_;
        ModelScan model_scan;
        for (;;) {
            FileJob next;
            {
                std::unique_lock lock(mutex_);
                available_.wait(lock, [&] { return stopping_ || !jobs.empty(); });
                if (stopping_) return;
                next = std::move(jobs.front());
                jobs.pop_front();
            }
            const auto& request = next.request;
            const auto type = request.value("type", "");
            const auto ticket = request.value("ticket", uint64_t(0));
            const auto& cancelled = *next.cancelled;
            auto response = file_error(type, request, "ok");
            try {
                if (!cancelled && dialog) {
                    const auto selected = browse_path(type == "browse", cancelled);
                    response["path"] = selected.path;
                    if (selected.failed) response["status"] = "error";
                } else if (!cancelled) {
                    const auto path = fs::u8path(request.at("path").get<std::string>());
                    const auto& catalog = request.at("catalog");
                    if (type == "scan") {
                        bool truncated = false;
                        response["items"] = model_scan.scan(path, catalog, cancelled,
                                                        request.value("require_directory", false), &truncated);
                        response["truncated"] = truncated;
                    } else {
                        response["model"] = model_scan.identify(path, catalog, cancelled, request.value("force", false));
                        response["path"] = path.u8string();
                    }
                }
            } catch (const std::exception&) {
                response = file_error(type, request, "error");
            }
            {
                std::lock_guard lock(mutex_);
                forget_file(ticket, next);
            }
            publish(cancelled ? file_error(type, request, "cancelled") : response);
        }
    }

    void download_loop() {
        for (;;) {
            FileJob next;
            {
                std::unique_lock lock(mutex_);
                available_.wait(lock, [&] { return stopping_ || download_job_.has_value(); });
                if (stopping_) return;
                next = std::move(*download_job_);
                download_job_.reset();
            }
            const auto& request = next.request;
            const auto ticket = request.value("ticket", uint64_t(0));
            std::string status = "error";
            try {
                const auto path = fs::u8path(request.at("path").get<std::string>());
                const auto progress = [&](uint64_t bytes) {
                    publish({{"type", "download_progress"}, {"ticket", ticket}, {"bytes", bytes}});
                };
                status = download_model(path, request.at("entry"), *next.cancelled, progress);
            } catch (const std::exception&) {}
            {
                std::lock_guard lock(mutex_);
                forget_file(ticket, next);
                download_control_.reset();
            }
            publish({{"type", "download"}, {"ticket", ticket}, {"status", status}});
        }
    }

    Json measure_microphone(Control& control) {
        auto& recording = control.recording;
        control.stop_capture();
        const auto count = recording.count.load(std::memory_order_acquire);
        uint32_t status = recording.error;
        if (control.cancelled) status = XSL_CANCELLED;
        else if (status == XSL_OK && !count) status = XSL_NO_AUDIO;
        Json result = {{"status", status}, {"microphone_test", true}};
        if (status != XSL_OK) return result;
        result.update(microphone_measurement(recording.samples.data(), count));
        if (microphone_take_ == control.request.session) {
            recording.samples.resize(count);
            take_samples_ = std::move(recording.samples);
            stored_take_ = control.request.session;
        }
        return result;
    }

    void capture_loop() {
        MicrophoneCapture microphone;
        std::optional<AudioInput> preferred;
        for (;;) {
            std::optional<AudioPreparation> settings;
            std::shared_ptr<Control> job;
            {
                std::unique_lock lock(mutex_);
                available_.wait(lock, [&] { return stopping_ || pending_audio_ || capture_job_; });
                if (stopping_ && !capture_job_) return;
                settings = std::move(pending_audio_);
                pending_audio_.reset();
                job = std::exchange(capture_job_, {});
            }
            if (settings) {
                preferred = settings->enabled ? std::optional<AudioInput>{std::move(settings->input)} : std::nullopt;
                if (preferred && !job && !stopping_) microphone.prepare(*preferred);
                if (!preferred) microphone.reset();
            }
            if (!job) continue;
            auto& control = *job;
            try {
                if (!stopping_) capture_audio(microphone, control);
            } catch (const std::exception&) {
                control.recording.error = XSL_MIC_UNAVAILABLE;
            }
            {
                std::lock_guard lock(mutex_);
                control.recording.closed = true;
                control.capture_done.set_value();
            }
            if (control.request.microphone_test) available_.notify_all();
            if (preferred && !stopping_) microphone.prepare(*preferred);
        }
    }

    void capture_audio(MicrophoneCapture& microphone, Control& control) {
        const auto& request = control.request;
        const float gain = request.input.monitoring ? request.gain / 100.0f : 0.0f;
        std::function<void(uint32_t, const float*, size_t)> monitor;
        if (request.stream_monitor && request.gain && !request.microphone_test) {
            monitor = [&](uint32_t rate, const float* samples, size_t count) {
                if (control.released || control.cancelled) return;
                std::unique_lock lock(output_, std::try_to_lock);
                if (!lock) return;
                const Json event{{"type", "monitor_pcm"}, {"session", request.session}, {"rate", rate},
                                 {"pcm", encode_monitor_pcm(samples, count, request.gain / 100.f)}};
                std::cout << wire_frame(event) << std::flush;
            };
        }
        microphone.record(control.recording, request.input, request.injection, gain, control.released, control.cancelled,
            [&](float level, bool started, size_t count, const std::string& name, const CaptureMonitoring& monitoring) {
                Json event = {{"type", started ? "capture" : "level"}, {"session", control.request.session}, {"level", level}};
                if (started) event["first_audio_ns"] = control.recording.first_audio_ns.load();
                if (control.recording.microphone_test) {
                    event["capture_ms"] = count * 1000 / sample_rate;
                    if (started) event["microphone"] = name;
                }
                if (started && monitoring.mode) {
                    event["monitoring"] = {{"mode", monitoring.mode}, {"fallback", monitoring.fallback},
                        {"stream_rate", monitoring.stream_rate}, {"output_rate", monitoring.output_rate},
                        {"output_period_frames", monitoring.output_period_frames}};
                }
                publish(event);
            }, monitor);
    }

    Json transcribe(Control& control);

    std::mutex mutex_, output_;
    std::condition_variable available_;
    std::deque<InferenceJob> inference_;
    uint64_t queued_generation_ = 0;
    std::shared_ptr<Control> capture_job_, microphone_test_;
    std::optional<AudioPreparation> pending_audio_;
    std::deque<FileJob> file_jobs_, dialog_jobs_;
    std::optional<FileJob> download_job_;
    std::optional<Json> memory_job_;
    std::map<uint64_t, std::shared_ptr<std::atomic<bool>>> file_controls_;
    std::shared_ptr<std::atomic<bool>> download_control_;
    std::shared_ptr<Control> active_;
    std::atomic<bool> stopping_{false};
    std::atomic<uint64_t> microphone_take_{0}, microphone_playing_{0};
    uint64_t playback_session_ = 0;
    bool playback_requested_ = false, enumerate_microphones_ = false;
    std::vector<float> take_samples_;
    uint64_t stored_take_ = 0;
    struct ComputeDevice {
        transcribe_device_t handle;
        std::string label;
        transcribe_backend_request backend;
    };
    std::map<std::string, ComputeDevice> gpu_devices_;
    FluidWeights fluid_weights_;
    fs::path scratch_;
    std::unique_ptr<transcribe_model, decltype(&transcribe_model_free)> model_{nullptr, transcribe_model_free};
    std::string path_, sha256_, model_id_;
    std::string requested_compute_ = "cpu", actual_compute_;
    bool reduced_cpu_memory_ = false;
    uint64_t generation_ = 0;
};

Json Engine::transcribe(Control& control) {
    const auto& request = control.request;
    const auto error = [](uint32_t status) { return Json{{"status", status}}; };
    if (request.generation != generation_) return error(XSL_MODEL_UNAVAILABLE);
    if (control.cancelled) return error(XSL_CANCELLED);
    const auto& sample = request.wav;
    auto& recording = control.recording;
    if (sample.empty()) {
        while (!recording.count && !recording.closed && !control.cancelled && !control.released)
            std::this_thread::sleep_for(5ms);
        if (!recording.count) {
            if (control.cancelled) return error(XSL_CANCELLED);
            return error(recording.error != XSL_OK ? uint32_t(recording.error) : XSL_NO_AUDIO);
        }
    } else {
        recording.samples = read_wav(sample);
        recording.count = recording.samples.size();
        if (!recording.count) return error(XSL_BAD_REQUEST);
    }

    const bool diagnostics = request.timings;
    const bool already_loaded = loaded();
    const auto load_started = diagnostics && !already_loaded ? Clock::now() : Clock::time_point{};
    if (!load(request.reduce_cpu_memory)) return error(XSL_MODEL_UNAVAILABLE);
    const auto load_ms = diagnostics && !already_loaded ?
        std::chrono::duration<double, std::milli>(Clock::now() - load_started).count() : 0.0;
    if (control.cancelled) return error(XSL_CANCELLED);
    transcribe_session_params session_parameters{};
    transcribe_session_params_init(&session_parameters);
    const auto cores = std::max(1u, std::thread::hardware_concurrency());
    session_parameters.n_threads = requested_compute_ == "cpu" && request.cpu_threads > 0 ?
        std::min(request.cpu_threads, static_cast<int>(cores)) : default_cpu_threads(cores);
    transcribe_session* raw_session = nullptr;
    if (transcribe_session_init(model_.get(), &session_parameters, &raw_session) != TRANSCRIBE_OK)
        return error(XSL_ENGINE_ERROR);
    std::unique_ptr<transcribe_session, decltype(&transcribe_session_free)> session(raw_session, transcribe_session_free);
    transcribe_set_abort_callback(session.get(), +[](void* pointer) {
        return static_cast<Control*>(pointer)->cancelled.load();
    }, &control);

    const auto& terms = request.terms;
    std::vector<const char*> pointers;
    for (const auto& term : terms) pointers.push_back(term.c_str());
    uint32_t vocabulary = XSL_VOCAB_NONE;
    transcribe_run_params params{};
    transcribe_run_params_init(&params);
    const bool streaming = request.early;
    transcribe_listen_decode_params decode_options{};
    transcribe_listen_decode_params_init(&decode_options);
    decode_options.beam_width = request.beam;
    decode_options.vocabulary_boost = request.boost;
    if (!streaming && (decode_options.beam_width > 1 || decode_options.vocabulary_boost >= 0.0f))
        params.family = &decode_options.ext;
    const auto& language_hint = request.language;
    if (!language_hint.empty() && language_hint != "auto") params.language = language_hint.c_str();
    if (!pointers.empty() && decode_options.vocabulary_boost != 0.0f) {
        const bool supported = !streaming && transcribe_model_supports(model_.get(), TRANSCRIBE_FEATURE_VOCABULARY);
        vocabulary = supported ? XSL_VOCAB_APPLIED : XSL_VOCAB_UNSUPPORTED;
        if (supported) {
            params.vocabulary = pointers.data();
            params.n_vocabulary = int32_t(pointers.size());
        }
    }

    Clock::duration compute_time{};
    const auto timed = [&](auto operation) {
        const auto start = Clock::now();
        const auto result = operation();
        compute_time += Clock::now() - start;
        return result;
    };
    if (streaming && timed([&] { return transcribe_stream_begin(session.get(), &params, nullptr); }) != TRANSCRIBE_OK)
        return error(XSL_ENGINE_ERROR);
    size_t fed = 0;
    auto status = TRANSCRIBE_OK;
    while (sample.empty() && !recording.closed && !control.cancelled && status == TRANSCRIBE_OK) {
        const auto count = recording.count.load(std::memory_order_acquire);
        if (streaming && count - fed >= sample_rate / 4) {
            status = timed([&] {
                return transcribe_stream_feed(session.get(), recording.samples.data() + fed, int(count - fed), nullptr);
            });
            fed = count;
        } else {
            std::this_thread::sleep_for(10ms);
        }
    }
    if (control.cancelled) return error(XSL_CANCELLED);
    if (recording.error != XSL_OK) return error(recording.error);
    const auto count = recording.count.load(std::memory_order_acquire);
    if (!contains_audio(recording.samples.data(), count)) return error(XSL_NO_SPEECH);
    if (streaming) {
        if (status == TRANSCRIBE_OK && count > fed) {
            status = timed([&] {
                return transcribe_stream_feed(session.get(), recording.samples.data() + fed, int(count - fed), nullptr);
            });
        }
        if (status == TRANSCRIBE_OK)
            status = timed([&] { return transcribe_stream_finalize(session.get(), nullptr); });
    } else {
        status = timed([&] { return transcribe_run(session.get(), recording.samples.data(), int(count), &params); });
    }
    if (control.cancelled) return error(XSL_CANCELLED);
    if (status == TRANSCRIBE_ERR_OUTPUT_TRUNCATED || transcribe_was_truncated(session.get()))
        return error(XSL_OUTPUT_TRUNCATED);
    if (status != TRANSCRIBE_OK) return error(XSL_ENGINE_ERROR);
    if (vocabulary == XSL_VOCAB_APPLIED && !transcribe_listen_vocabulary_applied(session.get()))
        vocabulary = XSL_VOCAB_NONE;
    std::string text = transcribe_full_text(session.get());
    if (text.find_first_not_of(" \r\t\n") == std::string::npos) return error(XSL_NO_SPEECH);
    if (text.size() > max_result_size) return error(XSL_OUTPUT_TRUNCATED);
    if (!valid_utf8(text)) return error(XSL_ENGINE_ERROR);
    const char* detected = transcribe_detected_language(session.get());
    const std::string language = detected && *detected ? detected : params.language ? params.language : "";
    Json candidates = Json::array();
    // Leave room for escaping, the primary text, and the rest of the frame.
    auto remaining = max_frame - 1024 - Json(text).dump().size();
    for (int i = 0; i < std::min(int(XSL_MAX_CANDIDATES), transcribe_n_hypotheses(session.get())); ++i) {
        const std::string_view candidate = transcribe_hypothesis_text(session.get(), i);
        if (candidate.empty() || candidate.size() > max_result_size || !valid_utf8(candidate)) continue;
        Json value = candidate;
        const auto bytes = value.dump().size() + 1;
        if (bytes > remaining) break;
        remaining -= bytes;
        candidates.push_back(std::move(value));
    }
    Json result{{"status", XSL_OK}, {"text", std::move(text)}, {"candidates", std::move(candidates)},
            {"language", language},
            {"vocabulary", vocabulary}, {"capture_ms", count * 1000 / sample_rate},
            {"compute_ms", std::chrono::duration_cast<std::chrono::milliseconds>(compute_time).count()}};
    if (diagnostics) {
        transcribe_timings timings{};
        transcribe_timings_init(&timings);
        transcribe_get_timings(session.get(), &timings);
        result["timings"] = {{"already_loaded", already_loaded}, {"load_ms", load_ms}, {"audio_ms", timings.mel_ms},
                             {"encode_ms", timings.encode_ms}, {"decode_ms", timings.decode_ms},
                             {"compute", actual_compute_},
                             {"cpu_fallback", requested_compute_ != "cpu" && actual_compute_ == "CPU"}};
    }
    return result;
}


} // namespace
} // namespace xsl

int main(int argc, char** argv) {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    std::ios::sync_with_stdio(false);
    std::cin.tie(nullptr);
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--write-preferences")
            return xsl::run_preferences_writer(std::cin, std::cout);
        transcribe_backend_init_params backends{};
        transcribe_backend_init_params_init(&backends);
        backends.allowed_backends = TRANSCRIBE_BACKEND_MASK_CPU | TRANSCRIBE_BACKEND_MASK_VULKAN |
            TRANSCRIBE_BACKEND_MASK_METAL;
        if (transcribe_init_backends_ex(&backends) != TRANSCRIBE_OK) return 1;
        return xsl::Engine{}.run();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
