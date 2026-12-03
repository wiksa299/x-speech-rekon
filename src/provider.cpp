#include "provider.hpp"

#include "localization.hpp"

#include <XPLMDataAccess.h>
#include <XPLMProcessing.h>
#include <XPLMUtilities.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <thread>
#include <utility>

namespace xsl {
namespace {
fs::path plugin_root() {
    char file[1024]{};
    XPLMGetPluginInfo(XPLMGetMyID(), nullptr, file, nullptr, nullptr);
    return fs::u8path(file).parent_path().parent_path();
}

fs::path engine_path(const fs::path& root) {
#ifdef _WIN32
    return root / "bin" / "xsl-engine.exe";
#elif defined(__APPLE__)
    return root / "bin" / "xsl-engine.app" / "Contents" / "MacOS" / "xsl-engine";
#else
    return root / "bin" / "xsl-engine";
#endif
}

std::string plugin_string(int id, bool signature) {
    char name[256]{}, sig[256]{};
    XPLMGetPluginInfo(id, name, nullptr, sig, nullptr);
    return signature ? sig : name;
}
} // namespace

Provider::Provider() : root_(plugin_root()), preferences_(preferences_path()),
    writer_(preferences_, engine_path(root_)),
    engine_(engine_path(root_), [&](uint64_t session, uint32_t rate, std::string_view pcm) {
        monitor_.offer(session, rate, pcm);
    }),
    broker_([&](const Json& command) { return send_engine_command(command); },
            [&](const Delivery& delivery) { pending_events_.push_back(delivery); }),
    window_([&] { draw(); }, 720, 610, root_ / "NotoSans-Regular.ttf", xplm_WindowDecorationRoundRectangle, true, 480) {
    load_catalog();
    initialize_interface(false);
    available_cpu_threads_ = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    preferences_settings_.cpu_threads = default_cpu_threads(available_cpu_threads_);
    load_preferences();
    if (engine_mode_ == EngineMode::disabled) {
        engine_status_ = XSL_ENGINE_DISABLED;
        broker_.engine_lost(Clock::now(), engine_status_);
    }
    folder_draft_ = folder_.u8string();
    XPLMHostApplicationID host{};
    XPLMGetVersions(&xplane_version_, &sdk_version_, &host);
    menu_index_ = XPLMAppendMenuItem(XPLMFindPluginsMenu(), "X-Speech Listen", nullptr, 0);
    menu_ = XPLMCreateMenu("X-Speech Listen", XPLMFindPluginsMenu(), menu_index_, menu_callback, this);
    settings_item_ = XPLMAppendMenuItem(menu_, tr("settings"), nullptr, 0);
    XPLMRegisterFlightLoopCallback(tick_callback, -1, this);
    if (show_micro_indicator_) update_micro_indicator();
}

Provider::~Provider() {
    shutting_down_ = true;
    monitor_.stop();
    XPLMUnregisterFlightLoopCallback(tick_callback, this);
    maintain_preferences(Clock::time_point::max());
    broker_.shutdown();
    dispatch_events();
    if (!writer_.close()) XPLMDebugString("X-Speech Listen: final preferences write did not complete\n");
    engine_.close();
    XPLMDestroyMenu(menu_);
    XPLMRemoveMenuItem(XPLMFindPluginsMenu(), menu_index_);
}

bool Provider::send_engine_command(const Json& command) {
    const auto& type = command.at("type");
    if (type == "end" || type == "cancel") monitor_.stop(command.value("session", uint64_t(0)));
    if (type != "begin" || !command.value("sidetone", false)) {
        const bool sent = engine_.send(command);
        if (sent && type == "begin" && command.contains("wav") && command.at("wav") == "") last_monitoring_ = {};
        return sent;
    }

    auto capture = command;
    const auto session = command.at("session").get<uint64_t>();
    const auto low_latency = command.value("low_latency_monitoring", false);
    const auto* route = monitor_.arm(session, broker_.settings().monitor_radio, low_latency);
    capture["sidetone"] = false;
    capture["stream_monitor"] = route != nullptr;
    if (!engine_.send(capture)) {
        monitor_.stop(session);
        return false;
    }
    last_monitoring_ = {{"mode", route ? (low_latency ? "low_latency" : "standard") : "capture_only"}};
    if (route) last_monitoring_["route"] = route;
    return true;
}

void Provider::audio_bank_unloading() {
    if (!monitor_.session()) return;
    monitor_.stop();
    last_monitoring_ = {{"mode", "capture_only"}};
}

void Provider::request(int sender, XslRequest& command) {
    if (shutting_down_ || sender < 0 || !XPLMIsPluginEnabled(sender)) return;
    const auto previous = subscribers_.find(sender);
    if (previous != subscribers_.end() && plugin_string(sender, true) != previous->second.second) {
        broker_.forget(sender, Clock::now());
        cancel_activity(sender);
        subscribers_.erase(previous);
    }
    if (receive_engine()) restart_engine(true);
    const auto now = Clock::now();
    broker_.request(sender, command, now);
    if (command.struct_size < sizeof(command) || command.version != XSL_ABI_VERSION) return;
    if (command.operation == XSL_SUBSCRIBE && command.status == XSL_OK) {
        subscribers_[sender] = {plugin_string(sender, false), plugin_string(sender, true)};
        if (subscribers_[sender].second == diagnostic_signature) notify_diagnostic(sender);
    } else if (command.operation == XSL_UNSUBSCRIBE && command.status == XSL_OK) {
        subscribers_.erase(sender);
        cancel_activity(sender);
    } else if (command.operation == XSL_PTT_BEGIN) {
        if (command.status == XSL_OK) wake_flight_loop();
        add_activity(sender, command.session, command.status, plugin_string(sender, false),
                     TestSource::microphone, broker_.model_state() == XSL_MODEL_READY, now);
    } else if (command.operation == XSL_PTT_END && command.status == XSL_OK) {
        if (auto* row = pending_activity(sender, command.session)) row->progress.processing_since = now;
    }
}

void Provider::menu_callback(void* owner, void*) {
    auto& self = *static_cast<Provider*>(owner);
    self.window_.show("X-Speech Listen");
    if (self.broker_.ready()) self.engine_.send({{"type", "microphones"}});
}

float Provider::tick_callback(float, float, int, void* owner) {
    auto& self = *static_cast<Provider*>(owner);
    self.ticking_ = true;
    struct ClearFlag {
        bool& flag;
        ~ClearFlag() { flag = false; }
    } clear{self.ticking_};
    try { return self.tick(); }
    catch (const std::exception&) {
        XPLMDebugString("X-Speech Listen: provider update failed\n");
        self.protocol_fault_ = true;
        self.engine_failure_ = "engine_communication_failed";
        return 0.05f;
    }
}

void Provider::record_incident(uint32_t status, uint32_t stage, TestSource source) {
    switch (status) {
    case XSL_BAD_REQUEST:
    case XSL_MODEL_UNAVAILABLE:
    case XSL_MIC_UNAVAILABLE:
    case XSL_ENGINE_LOST:
    case XSL_ENGINE_RESTARTING:
    case XSL_TIMEOUT:
    case XSL_NO_AUDIO:
    case XSL_OUTPUT_TRUNCATED:
    case XSL_ENGINE_ERROR:
        break;
    default:
        return;
    }
    const auto now = std::time(nullptr);
    if (!incidents_.empty()) {
        const auto& last = incidents_.front();
        if (last.status == status && last.stage == stage && last.source == source &&
            last.when == now) return;
    }
    incidents_.push_front({now, status, stage, source});
    if (incidents_.size() > 8) incidents_.pop_back();
}

void Provider::restart_engine(bool recovery) {
    const auto now = Clock::now();
    if (engine_mode_ != EngineMode::enabled) return;
    const bool had_connection = broker_.ready() || engine_.connecting();
    const bool scheduled = engine_.restart(now, recovery);
    if (!scheduled && (!recovery || recovery_pending_ || engine_.transitioning())) return;
    // Report the service loss even if the next launch is still on cooldown.
    if (!recovery_pending_ || !recovery) {
        const bool preload_timeout = recovery && broker_.preload_timed_out(now);
        if (!recovery || preload_timeout) broker_.defer_preload(preload_timeout);
        if (preload_timeout) record_incident(XSL_TIMEOUT);
        else if (recovery && had_connection) record_incident(XSL_ENGINE_LOST);
        reset_engine(XSL_ENGINE_RESTARTING, now);
    }
    recovery_pending_ = !scheduled;
}

void Provider::reset_engine(uint32_t status, Clock::time_point now) {
    monitor_.stop();
    broker_.engine_lost(now, status);
    const bool microphone_interrupted = microphone_test_.session != 0;
    microphone_test_ = {};
    if (microphone_interrupted) microphone_test_.status = XSL_ENGINE_LOST;
    last_monitoring_ = {};
    memory_ticket_ = {};
    engine_memory_ = {};
    next_memory_sample_ = {};
    protocol_fault_ = false;
    recovery_pending_ = false;
    clear_file_requests();
    boot_selection_ = !broker_.settings().profile.available();
    if (!startup_profile_) {
        startup_candidates_.clear();
        startup_candidate_.reset();
        broker_.allow_profile_rollback(true);
    }
    engine_status_ = status;
}

bool Provider::engine_controls_busy() const {
    return engine_.transitioning() || engine_.connecting() || broker_.busy() ||
        (broker_.ready() && !broker_.service_ready()) || broker_.model_state() == XSL_MODEL_LOADING ||
        microphone_test_.playing || scan_ticket_ || identify_ticket_ || browse_ticket_ || wav_ticket_ || download_ticket_;
}

void Provider::change_engine_mode(EngineMode mode) {
    if (mode == engine_mode_ || engine_controls_busy()) return;
    const auto previous = engine_mode_;
    if (mode == EngineMode::enabled) {
        engine_mode_ = mode;
        restart_engine();
    } else {
        if (!engine_.suspend()) return;
        engine_mode_ = mode;
        engine_failure_ = nullptr;
        reset_engine(mode == EngineMode::disabled ? XSL_ENGINE_DISABLED : XSL_ENGINE_SUSPENDED, Clock::now());
    }
    if (previous == EngineMode::disabled || mode == EngineMode::disabled) save_preferences();
}

void Provider::clear_file_requests() {
    if (scan_ticket_) scan_error_ = true;
    if (identify_ticket_) model_error_ = true;
    if (browse_ticket_) folder_picker_failed_ = true;
    if (wav_ticket_) wav_picker_failed_ = true;
    if (download_ticket_) download_state_ = "error";
    scan_ticket_ = identify_ticket_ = browse_ticket_ = wav_ticket_ = download_ticket_ = {};
    folder_change_.reset();
    scan_deferred_ = false;
}

void Provider::notify_diagnostic(XPLMPluginID id) {
    if (id != XPLM_NO_PLUGIN_ID && XPLMIsPluginEnabled(id)) {
        auto preference = interface_locale().preference();
        XPLMSendMessageToPlugin(id, interface_language_message, preference.data());
    }
}

void Provider::refresh_language() {
    if (interface_locale().refresh())
        XPLMSetMenuItemName(menu_, settings_item_, tr("settings"), 0);
}

void Provider::sample_engine_memory(Clock::time_point now) {
    if (!window_.visible()) {
        memory_ticket_ = {};
        engine_memory_ = {};
        next_memory_sample_ = {};
        return;
    }
    if (memory_ticket_.expired(now)) {
        memory_ticket_ = {};
        engine_memory_ = {};
    }
    if (!broker_.ready() || memory_ticket_ || now < next_memory_sample_) return;
    next_memory_sample_ = now + 2s;
    const auto ticket = ++next_ticket_;
    const auto compute = broker_.model_state() == XSL_MODEL_READY && !broker_.cpu_fallback() ?
        broker_.settings().compute : "";
    if (engine_.send({{"type", "memory"}, {"ticket", ticket}, {"compute", compute}}))
        memory_ticket_ = {ticket, now + 4s};
}

void Provider::wake_flight_loop() {
    if (!ticking_) XPLMSetFlightLoopCallbackInterval(tick_callback, -1.0f, 1, this);
}

bool Provider::receive_engine() {
    if (engine_mode_ != EngineMode::enabled || protocol_fault_ || recovery_pending_) return false;
    auto update = engine_.drain(Clock::now());
    if (update.hello) {
        engine_version_ = std::move(update.hello->version);
        compute_devices_ = std::move(update.hello->devices);
        engine_status_ = XSL_OK;
        engine_failure_ = nullptr;
        manually_restarting_ = false;
        broker_.engine_online(update.hello->received);
        scan();
        if (window_.visible()) engine_.send({{"type", "microphones"}});
    }
    for (const auto& frame : update.frames) {
        broker_.expire_session(frame.received);
        try {
            on_engine_event(frame.message, frame.received);
        } catch (const std::exception&) {
            protocol_fault_ = true;
            engine_failure_ = "engine_communication_failed";
            return true;
        }
    }
    switch (update.fault) {
    case EngineSupervisor::Fault::none: return false;
    case EngineSupervisor::Fault::start:
        if (engine_status_ != XSL_ENGINE_LOST) record_incident(XSL_ENGINE_LOST);
        engine_status_ = XSL_ENGINE_LOST;
        engine_failure_ = "engine_could_not_start";
        break;
    case EngineSupervisor::Fault::hello_timeout:
        engine_failure_ = "engine_start_timed_out";
        record_incident(XSL_TIMEOUT);
        break;
    case EngineSupervisor::Fault::protocol:
        engine_failure_ = "engine_communication_failed";
        break;
    case EngineSupervisor::Fault::disconnected:
        engine_failure_ = "engine_disconnected";
        break;
    }
    return true;
}

float Provider::tick() {
    refresh_language();
    const auto now = Clock::now();
    if (microphone_page_active_ && !window_.visible()) leave_microphone_page();
    for (auto it = subscribers_.begin(); it != subscribers_.end();) {
        if (!XPLMIsPluginEnabled(it->first) || plugin_string(it->first, true) != it->second.second) {
            broker_.forget(it->first, now);
            cancel_activity(it->first);
            it = subscribers_.erase(it);
        } else {
            ++it;
        }
    }
    const bool failed = receive_engine();
    if (monitor_.session() && !monitor_.advance()) audio_bank_unloading();
    broker_.tick(now);
    maintain_preferences(now);
    const bool recover = recovery_pending_ || protocol_fault_ || failed || broker_.restart_due(now);
    engine_.observe_service(!recover && broker_.service_ready(), now);
    if (engine_mode_ == EngineMode::enabled && recover) {
        if (!recovery_pending_ && !protocol_fault_ && !failed) engine_failure_ = "engine_response_timed_out";
        restart_engine(true);
        dispatch_events();
        return 0.05f;
    }
    sample_engine_memory(now);
    if (scan_deferred_ && !scan_ticket_) scan();
    expire_file_requests(now);
    if (local_held_ && !window_.visible()) {
        broker_.cancel_local(now);
        local_held_ = false;
    }
    dispatch_events();
    if (micro_window_ && micro_window_->visible() && !micro_window_->pointer_pressed() &&
        micro_window_->bounds() != micro_bounds_) {
        micro_bounds_ = micro_window_->bounds();
        save_preferences();
    }
    return broker_.busy() ? -1.0f : 0.05f;
}

void Provider::on_engine_event(const Json& message, Clock::time_point now) {
    const auto type = message.value("type", "");
    const auto ticket = message.value("ticket", uint64_t(0));
    if (type == "memory") {
        if (!memory_ticket_.matches(ticket)) return;
        memory_ticket_ = {};
        engine_memory_ = message;
    } else if (const auto event = InferenceEvent::parse(message)) {
        on_inference_event(*event, message, now);
    } else if (type == "mic_playback") {
        if (message.value("session", uint64_t(0)) == microphone_test_.session && microphone_test_.playing) {
            microphone_test_.playing = false;
            microphone_test_.playback_failed = !message.at("ok").get<bool>();
        }
    } else if (type == "microphones") {
        if (message.value("status", "ok") != "ok") return;
        const auto& items = message.at("items");
        if (!items.is_array() || !std::all_of(items.begin(), items.end(), [](const Json& item) {
            return string_fields(item, {"id", "name"});
        })) throw std::runtime_error("Invalid engine microphone list");
        microphones_ = items;
    } else {
        on_file_event(type, message, now);
    }
}

void Provider::start_test(TestSource source, std::string wav) {
    if (source == TestSource::reference) {
        const auto& settings = broker_.settings();
        const auto simulator = XPLMGetLanguage();
        const char* file = simulator == xplm_Language_French ? "test-fr.wav" :
                           simulator == xplm_Language_Spanish ? "test-es.wav" : "test-en.wav";
        if (settings.profile.nemotron()) {
            if (settings.language == "en-US") file = "test-en.wav";
            if (settings.language == "fr-FR") file = "test-fr.wav";
            if (settings.language == "es-ES") file = "test-es.wav";
        } else if (settings.profile.english_only() || settings.profile.id == gigaam_v4_id) {
            file = "test-en.wav";
        }
        wav = (root_ / file).u8string();
    }
    const auto now = Clock::now();
    test_text_.clear();
    test_source_ = source;
    test_stage_ = XSL_STAGE_NONE;
    test_latency_ms_.reset();
    wav_picker_failed_ = false;
    test_level_ = 0;
    test_status_ = broker_.begin_local(std::move(wav), now, test_session_);
    add_activity(local_client, test_session_, test_status_, "", source,
                 broker_.model_state() == XSL_MODEL_READY, now);
    test_pending_ = test_status_ == XSL_OK;
    local_held_ = test_pending_ && source == TestSource::microphone;
    if (local_held_) wake_flight_loop();
    listening_ = false;
}

} // namespace xsl

namespace {
std::unique_ptr<xsl::Provider> provider;

struct StatusDataRef {
    const char* name;
    XPLMGetDatai_f read;
    XPLMDataRef handle = nullptr;
};

StatusDataRef status_datarefs[] = {
    {XSL_DATAREF_SERVICE_READY, [](void*) -> int { return provider && provider->service_ready(); }},
    {XSL_DATAREF_MODEL_STATE, [](void*) -> int { return provider ? provider->model_state() : XSL_MODEL_MISSING; }},
    {XSL_DATAREF_PTT_BUSY, [](void*) -> int { return provider && provider->ptt_busy(); }},
};
}

PLUGIN_API int XPluginStart(char* name, char* signature, char* description) {
    std::strcpy(name, "X-Speech Listen");
    std::strcpy(signature, XSL_PROVIDER_SIGNATURE);
    XPLMEnableFeature("XPLM_USE_NATIVE_PATHS", 1);
    xsl::initialize_interface(false);
    xsl::copy_plugin_description(description, "provider_description");
    for (auto& ref : status_datarefs) {
        ref.handle = XPLMRegisterDataAccessor(ref.name, xplmType_Int, 0, ref.read, nullptr,
            nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
            nullptr, nullptr);
        if (!ref.handle) XPLMDebugString("X-Speech Listen: could not register a status dataref\n");
    }
    return 1;
}

PLUGIN_API void XPluginStop() {
    provider.reset();
    for (auto& ref : status_datarefs) {
        if (ref.handle) XPLMUnregisterDataAccessor(ref.handle);
        ref.handle = nullptr;
    }
}
PLUGIN_API int XPluginEnable() {
    try {
        provider = std::make_unique<xsl::Provider>();
        return 1;
    } catch (const std::exception&) {
        XPLMDebugString("X-Speech Listen: enable failed\n");
        return 0;
    }
}
PLUGIN_API void XPluginDisable() { provider.reset(); }
PLUGIN_API void XPluginReceiveMessage(XPLMPluginID sender, int message, void* parameter) {
    if (provider && sender == XPLM_PLUGIN_XPLANE && message == XPLM_MSG_FMOD_BANK_UNLOADING)
        provider->audio_bank_unloading();
    if (provider && message == XSL_MESSAGE_REQUEST && parameter) {
        try { provider->request(sender, *static_cast<XslRequest*>(parameter)); }
        catch (const std::exception&) { XPLMDebugString("X-Speech Listen: invalid request\n"); }
    }
}
