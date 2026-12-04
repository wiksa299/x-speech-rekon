#include "core.hpp"

#include <algorithm>
#include <cstring>
#include <set>
#include <stdexcept>

namespace xsl {

std::string status_name(uint32_t status) {
    static constexpr const char* names[] = {
        "OK", "SERVICE_UNAVAILABLE", "BAD_VERSION", "BAD_REQUEST", "NOT_SUBSCRIBED",
        "BUSY", "MODEL_UNAVAILABLE", "MIC_UNAVAILABLE", "ENGINE_LOST",
        "ENGINE_RESTARTING", "TIMEOUT", "CANCELLED", "NO_AUDIO", "NO_SPEECH",
        "STALE_SESSION", "OUTPUT_TRUNCATED", "ENGINE_ERROR", "VOCABULARY_LIMIT",
        "ENGINE_DISABLED", "ENGINE_SUSPENDED"
    };
    return status < sizeof(names) / sizeof(*names) ? names[status] : "UNKNOWN";
}

int default_cpu_threads(unsigned available) {
    return static_cast<int>(std::clamp(available / 2, 1u, 6u));
}

bool valid_utf8(std::string_view input) {
    for (size_t index = 0; index < input.size();) {
        auto first = static_cast<unsigned char>(input[index++]);
        if (first < 0x80) {
            if (!first) return false;
            continue;
        }
        const int length = first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
        if (first < 0xc2 || first > 0xf4 || input.size() - index < size_t(length - 1)) return false;
        uint32_t code = first & (0x7f >> length);
        for (int i = 1; i < length; ++i) {
            auto next = static_cast<unsigned char>(input[index++]);
            if ((next & 0xc0) != 0x80) return false;
            code = (code << 6) | (next & 0x3f);
        }
        if ((length == 3 && code < 0x800) || (length == 4 && code < 0x10000) ||
            (code >= 0xd800 && code <= 0xdfff) || code > 0x10ffff) return false;
    }
    return true;
}

bool read_frame(std::istream& stream, Json& message) {
    std::string line;
    for (int byte; (byte = stream.get()) != EOF;) {
        if (byte == '\n') {
            message = Json::parse(line, nullptr, false);
            return message.is_object() && message.contains("type");
        }
        if (line.size() == max_frame) return false;
        line.push_back(static_cast<char>(byte));
    }
    return false;
}

std::string wire_frame(const Json& message) {
    auto line = message.dump(-1, ' ', false, Json::error_handler_t::replace);
    if (line.size() > max_frame) return {};
    line.push_back('\n');
    return line;
}

uint64_t protocol_id(const Json& message, const char* field) {
    const auto& id = message.at(field);
    if (!id.is_number_unsigned() && (!id.is_number_integer() || id.get<int64_t>() <= 0))
        throw std::invalid_argument("Invalid engine protocol identifier");
    const auto value = id.get<uint64_t>();
    if (!value) throw std::invalid_argument("Zero engine protocol identifier");
    return value;
}

std::optional<InferenceEvent> InferenceEvent::parse(const Json& message) {
    const auto type = message.value("type", "");
    const auto code = [&](const char* field, uint32_t maximum) {
        const auto& value = message.at(field);
        if (!value.is_number_integer() || value.get<uint64_t>() > maximum)
            throw std::invalid_argument("Invalid engine protocol status");
        return value.get<uint32_t>();
    };
    if (type == "state") return InferenceEvent{Kind::state, protocol_id(message, "generation"), code("state", XSL_MODEL_READY)};
    if (type == "inference_rejected") {
        const auto operation = message.value("operation", "");
        if (operation != "configure" && operation != "unload") throw std::invalid_argument("Invalid inference operation");
        return InferenceEvent{operation == "configure" ? Kind::configure_rejected : Kind::unload_rejected,
                              protocol_id(message, "generation")};
    }
    if (type == "capture") return InferenceEvent{Kind::capture, protocol_id(message, "session")};
    if (type == "level") return InferenceEvent{Kind::level, protocol_id(message, "session")};
    if (type == "result") return InferenceEvent{Kind::result, protocol_id(message, "session"), code("status", XSL_VOCABULARY_LIMIT)};
    return std::nullopt;
}

Broker::Broker(Send send, Deliver deliver) : send_(std::move(send)), deliver_(std::move(deliver)) {}

bool Broker::preload_timed_out(Clock::time_point now) const {
    return ready_ && configuration_ == Configuration::preloading && now >= configure_deadline_;
}

bool Broker::restart_due(Clock::time_point now) const {
    return (draining_session_ && now >= drain_deadline_) ||
           (unload_deadline_ && now >= *unload_deadline_) ||
           (ready_ && configuration_ != Configuration::confirmed && now >= configure_deadline_);
}

void Broker::status(XslRequest& out) const {
    out.model_state = model_state_;
    out.service_status = service_status();
    out.supports_vocabulary = settings_.lexical_bias_enabled() && settings_.profile.supports_vocabulary(settings_.early);
    std::memset(out.model_id, 0, sizeof(out.model_id));
    std::memset(out.quantization, 0, sizeof(out.quantization));
    settings_.profile.id.copy(out.model_id, sizeof(out.model_id) - 1);
    settings_.profile.quant.copy(out.quantization, sizeof(out.quantization) - 1);
}

static uint32_t read_terms(const XslRequest& request, std::vector<std::string>& terms) {
    if (request.term_count > XSL_MAX_TERMS) return XSL_VOCABULARY_LIMIT;
    if (request.term_count && !request.terms) return XSL_BAD_REQUEST;
    std::set<std::string> seen;
    size_t bytes = 0;
    for (uint32_t i = 0; i < request.term_count; ++i) {
        const auto term = request.terms[i];
        if (term.bytes > XSL_MAX_TERM_BYTES)
            return XSL_VOCABULARY_LIMIT;
        if (!term.data || !term.bytes || !valid_utf8({term.data, term.bytes})) return XSL_BAD_REQUEST;
        std::string word(term.data, term.bytes);
        if (seen.insert(word).second) {
            if (bytes + term.bytes > XSL_MAX_VOCABULARY_BYTES) return XSL_VOCABULARY_LIMIT;
            bytes += term.bytes;
            terms.push_back(std::move(word));
        }
    }
    return XSL_OK;
}

uint64_t Broker::subscription(int client) const {
    const auto found = subscribers_.find(client);
    return found == subscribers_.end() ? 0 : found->second.id;
}

void Broker::request(int sender, XslRequest& out, Clock::time_point now) {
    if (out.struct_size < offsetof(XslRequest, status) + sizeof(out.status)) return;
    if (out.version != XSL_ABI_VERSION || out.struct_size < sizeof(XslRequest)) {
        out.status = XSL_BAD_VERSION;
        return;
    }
    tick(now);
    out.status = XSL_OK;
    if (out.operation == XSL_SUBSCRIBE) {
        if (!subscription(sender)) subscribers_.emplace(sender, Subscription{++next_subscription_, {}});
        status(out);
        return;
    }
    if (out.operation == XSL_GET_STATUS) {
        status(out);
        return;
    }
    auto subscriber = subscribers_.find(sender);
    if (subscriber == subscribers_.end()) {
        out.status = XSL_NOT_SUBSCRIBED;
        return;
    }
    switch (out.operation) {
    case XSL_UNSUBSCRIBE:
        forget(sender, now);
        return;
    case XSL_SET_VOCABULARY: {
        std::vector<std::string> terms;
        out.status = read_terms(out, terms);
        if (out.status == XSL_OK) subscriber->second.terms = std::move(terms);
        return;
    }
    case XSL_PTT_BEGIN: {
        out.session = 0;
        const auto monitor_gain = out.struct_size >= sizeof(XslPttBeginRequest) ?
            reinterpret_cast<const XslPttBeginRequest&>(out).monitor_gain_percent : settings_.monitor_gain_percent;
        if (monitor_gain > XSL_MAX_MONITOR_GAIN_PERCENT) {
            out.status = XSL_BAD_REQUEST;
            return;
        }
        out.status = begin(sender, {}, now, out.session, monitor_gain);
        return;
    }
    case XSL_PTT_END:
        out.status = release(sender, out.session, now);
        return;
    case XSL_PTT_CANCEL:
        if (!active_ || active_->client != sender || active_->id != out.session) {
            out.status = XSL_STALE_SESSION;
            return;
        }
        abort_session(XSL_CANCELLED, XSL_STAGE_NONE, now);
        return;
    default:
        out.status = XSL_BAD_REQUEST;
    }
}

uint32_t Broker::begin(int client, std::string wav, Clock::time_point now, uint64_t& session,
                       uint32_t monitor_gain_percent) {
    if (active_) return XSL_BUSY;
    if (engine_unavailable_ != XSL_ENGINE_RESTARTING) return engine_unavailable_;
    if (!settings_.profile.available() || model_state_ == XSL_MODEL_MISSING) return XSL_MODEL_UNAVAILABLE;
    if (!service_ready()) return XSL_ENGINE_RESTARTING;
    const auto id = ++next_session_;
    const bool sample = !wav.empty();
    const bool monitoring = !sample && settings_.sidetone && monitor_gain_percent != 0;
    const auto& profile = settings_.profile;
    std::string language;
    if (profile.parakeet_v2() || profile.id == parakeet_110m_id) language = "en";
    else if (profile.nemotron()) language = settings_.language;
    Json request = {
        {"type", "begin"}, {"session", id}, {"generation", generation_},
        {"wav", std::move(wav)}, {"microphone", settings_.microphone},
        {"stream_monitor", monitoring}, {"low_latency_monitoring", monitoring && settings_.low_latency_monitoring},
        {"native_capture", !sample && settings_.sidetone},
        {"monitor_gain_percent", monitor_gain_percent},
        {"diagnostic_timings", client == local_client},
        {"cpu_threads", settings_.cpu_threads},
        {"reduce_cpu_memory", settings_.reduce_cpu_memory && profile.supports_reduced_cpu_memory()},
        {"early", settings_.early && profile.streaming()},
        {"beam_width", profile.supports_beam() ? settings_.beam_width : 1},
        {"vocabulary_weight", profile.supports_vocabulary_weight() ? settings_.vocabulary_weight : -1.0f},
        {"language", std::move(language)},
        {"terms", client == local_client || !settings_.lexical_bias_enabled() ?
            std::vector<std::string>{} : subscribers_.at(client).terms}
    };
    if (!send_(request)) return XSL_ENGINE_RESTARTING;
    session = id;
    const auto limit = model_state_ == XSL_MODEL_READY ? 10s : 20s;
    active_ = Session{client, id, now, now + (sample ? limit : 2s), settings_.profile,
                      false, sample};
    return XSL_OK;
}

uint32_t Broker::release(int client, uint64_t session, Clock::time_point now) {
    if (!active_ || active_->client != client || active_->id != session || active_->released) {
        return XSL_STALE_SESSION;
    }
    if (!send_({{"type", "end"}, {"session", session}})) {
        abort_session(XSL_ENGINE_RESTARTING, XSL_STAGE_NONE, now);
        return XSL_ENGINE_RESTARTING;
    }
    active_->released = true;
    active_->deadline = now + (client == microphone_client ? 2s : model_state_ == XSL_MODEL_READY ? 10s : 20s);
    return XSL_OK;
}

uint32_t Broker::begin_local(std::string wav, Clock::time_point now, uint64_t& session) {
    tick(now);
    return begin(local_client, std::move(wav), now, session, settings_.monitor_gain_percent);
}

uint32_t Broker::end_local(uint64_t session, Clock::time_point now) {
    tick(now);
    return release(local_client, session, now);
}

void Broker::cancel_local(Clock::time_point now) {
    forget(local_client, now);
}

uint32_t Broker::begin_microphone_test(Clock::time_point now, uint64_t& session) {
    tick(now);
    session = 0;
    if (active_) return XSL_BUSY;
    if (!service_ready()) return service_status();
    const auto id = ++next_session_;
    if (!send_({{"type", "begin"}, {"session", id}, {"microphone_test", true},
                {"microphone", settings_.microphone}, {"native_capture", settings_.sidetone}}))
        return XSL_ENGINE_RESTARTING;
    session = id;
    active_ = Session{microphone_client, id, now, now + 2s, {}};
    return XSL_OK;
}

void Broker::cancel_microphone_test(Clock::time_point now) {
    if (active_ && active_->client == microphone_client) abort_session(XSL_CANCELLED, XSL_STAGE_NONE, now);
}

uint32_t Broker::end_microphone_test(uint64_t session, Clock::time_point now) {
    tick(now);
    return release(microphone_client, session, now);
}

void Broker::forget(int client, Clock::time_point now) {
    if (client != local_client) subscribers_.erase(client);
    if (active_ && active_->client == client) abort_session(XSL_CANCELLED, XSL_STAGE_NONE, now);
}

void Broker::abort_session(uint32_t status, uint32_t stage, Clock::time_point now) {
    draining_session_ = active_->id;
    drain_deadline_ = now + 1s;
    send_({{"type", "cancel"}, {"session", draining_session_}});
    finish(status, stage, {}, now);
}

void Broker::unload(Clock::time_point now) {
    if (!unload_deadline_) unload_deadline_ = now + 5s;
    if (send_({{"type", "unload"}, {"generation", generation_}})) {
        unload_retry_.reset();
    } else {
        unload_retry_ = now + 100ms;
    }
}

void Broker::finish(uint32_t status_code, uint32_t stage, Json result, Clock::time_point now) {
    if (!active_) return;
    auto session = std::move(*active_);
    active_.reset();
    if (session.client != microphone_client) last_use_ = now;
    const auto settled_generation = generation_;
    if (pending_) {
        auto updated = std::move(*pending_);
        pending_.reset();
        set_settings(std::move(updated), now, std::exchange(pending_reidentify_, false));
    }
    if (session.client == microphone_client) {
        deliver_({session.client, XSL_RESULT, status_code, session.id, stage, std::move(result)});
        return;
    }
    if (ready_ && settled_generation == generation_ && model_state_ != XSL_MODEL_MISSING &&
        settings_.unload == UnloadPolicy::after_use) {
        if (draining_session_) unload_retry_ = now;
        else unload(now);
    }
    if (session.client == local_client || subscribers_.count(session.client)) {
        if (status_code == XSL_OK) {
            result["id"] = session.profile.id;
            result["quant"] = session.profile.quant;
            result["revision"] = session.profile.revision;
        }
        deliver_({session.client, XSL_RESULT, status_code, session.id, stage, std::move(result), subscription(session.client)});
    }
}

void Broker::accept(const Json& event, Clock::time_point now) {
    if (const auto decoded = InferenceEvent::parse(event)) accept(*decoded, event, now);
}

bool Broker::tracks(InferenceEvent event) const {
    using Kind = InferenceEvent::Kind;
    if (event.kind == Kind::state || event.kind == Kind::configure_rejected || event.kind == Kind::unload_rejected)
        return ready_ && event.id == generation_;
    return (active_ && event.id == active_->id) ||
           (event.kind == Kind::result && event.id == draining_session_);
}

void Broker::accept(InferenceEvent event, const Json& payload, Clock::time_point now) {
    if (!tracks(event)) return;
    using Kind = InferenceEvent::Kind;
    if (event.kind == Kind::configure_rejected) {
        if (configuration_ != Configuration::preloading) {
            if (configuration_ == Configuration::confirmed) configure_deadline_ = now + 20s;
            configuration_ = Configuration::awaiting_state;
            configure_retry_ = now + 100ms;
        }
    } else if (event.kind == Kind::unload_rejected) {
        if (unload_deadline_ && now < *unload_deadline_) {
            if (settings_.unload == UnloadPolicy::on_deactivate) {
                unload_retry_.reset();
                unload_deadline_.reset();
            } else unload_retry_ = now + 100ms;
        }
    } else if (event.kind == Kind::state) {
        if (configuration_ != Configuration::confirmed && now >= configure_deadline_) return;
        configure_retry_.reset();
        const auto state = event.code;
        if (unload_deadline_ && (state == XSL_MODEL_UNLOADED || state == XSL_MODEL_MISSING)) {
            if (now >= *unload_deadline_) return;
            unload_deadline_.reset();
            unload_retry_.reset();
        }
        if (state == XSL_MODEL_LOADING) {
            if (configuration_ == Configuration::awaiting_state) {
                configuration_ = Configuration::preloading;
                configure_deadline_ = now + 60s;
            }
        } else {
            configuration_ = Configuration::confirmed;
        }
        model_state_ = state;
        gpu_weight_bytes_ = state == XSL_MODEL_READY ? payload.value("gpu_weight_bytes", uint64_t(0)) : 0;
        if (model_state_ == XSL_MODEL_READY) {
            actual_compute_ = payload.value("compute", "");
            cpu_fallback_ = payload.value("cpu_fallback", false);
            reduced_cpu_memory_ = payload.value("reduced_cpu_memory", false);
            last_good_ = settings_.profile;
            if (std::exchange(rollback_pending_, false)) rollback_confirmed_ = true;
        } else {
            actual_compute_.clear();
            cpu_fallback_ = false;
            reduced_cpu_memory_ = false;
        }
        if (model_state_ == XSL_MODEL_MISSING && !active_) {
            rollback_pending_ = false;
            recover_profile(now);
        }
    } else if (event.kind == Kind::result) {
        const auto session = event.id;
        if (session == draining_session_) draining_session_ = 0;
        if (!active_ || session != active_->id) return;
        const auto code = event.code;
        const bool revert = active_->client != microphone_client && code == XSL_MODEL_UNAVAILABLE && !pending_;
        Json result = code == XSL_OK ? payload : Json::object();
        if (code != XSL_OK && payload.contains("first_audio_ns"))
            result["first_audio_ns"] = payload["first_audio_ns"];
        if (revert) {
            model_state_ = XSL_MODEL_MISSING;
            rollback_pending_ = false;
        }
        finish(code, XSL_STAGE_NONE, std::move(result), now);
        if (revert) recover_profile(now);
    } else if (event.kind == Kind::capture && !active_->released && !active_->captured) {
        active_->captured = true;
        active_->deadline = active_->client == microphone_client ? now + std::chrono::seconds(microphone_test_seconds + 2) :
            active_->accepted + 30s;
        deliver_({active_->client, XSL_CAPTURE_STARTED, XSL_OK, active_->id, XSL_STAGE_NONE, payload, subscription(active_->client)});
    }
}

void Broker::expire_session(Clock::time_point now) {
    if (active_ && now >= active_->deadline) {
        const auto stage = active_->released ? XSL_STAGE_TRANSCRIPTION :
            active_->captured ? XSL_STAGE_CAPTURE : XSL_STAGE_CAPTURE_START;
        abort_session(XSL_TIMEOUT, stage, now);
    }
}

void Broker::tick(Clock::time_point now) {
    expire_session(now);
    if (!ready_ || active_ || draining_session_ || restart_due(now)) return;
    if (audio_retry_ && now >= *audio_retry_) configure_audio(now);
    if (configure_retry_) {
        if (now >= *configure_retry_) send_configuration(now);
        return;
    }
    if (unload_retry_ ? now >= *unload_retry_ : !unload_deadline_ && model_state_ == XSL_MODEL_READY &&
        settings_.unload == UnloadPolicy::after_idle &&
        now - last_use_ >= std::chrono::minutes(settings_.idle_minutes)) unload(now);
}

void Broker::recover_profile(Clock::time_point now) {
    if (rollback_allowed_ && settings_.profile.available() && last_good_.available() &&
        last_good_.path != settings_.profile.path) {
        settings_.profile = last_good_;
        preload_deferred_ = false;
        rollback_pending_ = true;
        configure(now);
    }
}

void Broker::configure(Clock::time_point now) {
    ++generation_;
    configuration_ = Configuration::awaiting_state;
    configure_deadline_ = now + 20s;
    gpu_weight_bytes_ = 0;
    actual_compute_.clear();
    cpu_fallback_ = false;
    reduced_cpu_memory_ = false;
    last_use_ = now;
    const bool load = ready_ && should_preload();
    model_state_ = !settings_.profile.available() ? XSL_MODEL_MISSING :
        load ? XSL_MODEL_LOADING : XSL_MODEL_UNLOADED;
    configure_retry_.reset();
    unload_retry_.reset();
    unload_deadline_.reset();
    if (ready_) send_configuration(now);
}

bool Broker::should_preload() const {
    return settings_.profile.available() && !preload_deferred_ &&
           (settings_.load == LoadPolicy::on_activate || rollback_pending_);
}

void Broker::send_configuration(Clock::time_point now) {
    const auto& profile = settings_.profile;
    if (send_({{"type", "configure"}, {"generation", generation_}, {"path", profile.path},
               {"sha256", profile.sha256}, {"model", profile.id}, {"preload", should_preload()},
               {"compute", settings_.compute},
               {"reduce_cpu_memory", settings_.reduce_cpu_memory && profile.supports_reduced_cpu_memory()}}))
        configure_retry_.reset();
    else configure_retry_ = now + 100ms;
}

void Broker::set_settings(Settings settings, Clock::time_point now, bool reidentify) {
    if (active_) {
        pending_reidentify_ = reidentify || (pending_reidentify_ && pending_ &&
            settings.profile.path == pending_->profile.path && settings.profile.sha256 == pending_->profile.sha256);
        pending_ = std::move(settings);
        return;
    }
    const bool audio_changed = settings.prepare_microphone != settings_.prepare_microphone ||
        settings.microphone != settings_.microphone || settings.sidetone != settings_.sidetone;
    const bool model_changed = settings_.profile.id != settings.profile.id || settings_.profile.path != settings.profile.path ||
        settings_.profile.sha256 != settings.profile.sha256 || settings_.compute != settings.compute ||
        settings_.load != settings.load;
    const bool resident_cpu_weights_differ = model_state_ == XSL_MODEL_READY && actual_compute_ == "CPU" &&
        reduced_cpu_memory_ != settings.reduce_cpu_memory;
    const bool memory_changed = settings_.reduce_cpu_memory != settings.reduce_cpu_memory &&
        settings.compute == "cpu" && settings.profile.supports_reduced_cpu_memory() &&
        (resident_cpu_weights_differ || configuration_ != Configuration::confirmed);
    if (settings_.unload != settings.unload && unload_retry_) {
        unload_retry_.reset();
        unload_deadline_.reset();
    }
    settings_ = std::move(settings);
    last_use_ = now;
    if (model_changed || reidentify) {
        preload_deferred_ = false;
        rollback_pending_ = rollback_confirmed_ = false;
    }
    if (model_changed || reidentify || memory_changed) configure(now);
    if (audio_changed && ready_) configure_audio(now);
}

void Broker::configure_audio(Clock::time_point now) {
    if (send_({{"type", "prepare_audio"}, {"enabled", settings_.prepare_microphone},
               {"microphone", settings_.microphone}, {"native_capture", settings_.sidetone}}))
        audio_retry_.reset();
    else audio_retry_ = now + 100ms;
}

void Broker::engine_online(Clock::time_point now) {
    ready_ = true;
    engine_unavailable_ = XSL_ENGINE_RESTARTING;
    draining_session_ = 0;
    configure(now);
    if (settings_.prepare_microphone) configure_audio(now);
}

void Broker::engine_lost(Clock::time_point now, uint32_t unavailable) {
    ready_ = false;
    engine_unavailable_ = unavailable;
    gpu_weight_bytes_ = 0;
    actual_compute_.clear();
    cpu_fallback_ = false;
    reduced_cpu_memory_ = false;
    draining_session_ = 0;
    configure_retry_.reset();
    audio_retry_.reset();
    unload_retry_.reset();
    unload_deadline_.reset();
    model_state_ = settings_.profile.available() ? XSL_MODEL_UNLOADED : XSL_MODEL_MISSING;
    finish(XSL_ENGINE_LOST, XSL_STAGE_NONE, {}, now);
}

void Broker::shutdown() {
    ready_ = false;
    draining_session_ = 0;
    pending_.reset();
    if (active_) send_({{"type", "cancel"}, {"session", active_->id}});
    active_.reset();
    for (const auto& subscriber : subscribers_) {
        deliver_({subscriber.first, XSL_SERVICE_STOPPED, XSL_SERVICE_UNAVAILABLE, 0,
                  XSL_STAGE_NONE, {}, subscriber.second.id});
    }
    subscribers_.clear();
}

} // namespace xsl
