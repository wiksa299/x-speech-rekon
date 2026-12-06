#include "provider.hpp"

#include <XPLMUtilities.h>
#include <algorithm>
#include <cmath>
#include <iterator>
#include <stdexcept>

namespace xsl {

namespace {
std::optional<Clock::time_point> first_pcm(const Json& message) {
    const auto stamp = message.find("first_audio_ns");
    if (stamp != message.end() && stamp->is_number_integer() && stamp->get<int64_t>() > 0)
        return monotonic_time(stamp->get<int64_t>());
    return {};
}
}

void Provider::validate_result(const Json& message, bool microphone_test) {
    if (microphone_test) {
        const auto& rms = message.at("rms_dbfs");
        if (!message.at("capture_ms").is_number_unsigned() || !message.at("clipped").is_number_unsigned() ||
            !message.at("peak_dbfs").is_number() || !(rms.is_null() || rms.is_number()))
            throw std::runtime_error("Invalid microphone test result");
        return;
    }
    if (!string_fields(message, {"text", "language"}) || !message.at("vocabulary").is_number_unsigned() ||
        !message.at("capture_ms").is_number_unsigned() || !message.at("compute_ms").is_number_unsigned() ||
        (message.contains("streamed") && !message.at("streamed").is_boolean()))
        throw std::runtime_error("Invalid transcription result");
    if (const auto timings = message.find("timings"); timings != message.end()) {
        if (!timings->is_object() ||
            (timings->contains("compute") && !timings->at("compute").is_string()) ||
            (timings->contains("already_loaded") && !timings->at("already_loaded").is_boolean()) ||
            (timings->contains("cpu_fallback") && !timings->at("cpu_fallback").is_boolean()))
            throw std::runtime_error("Invalid transcription timings");
    }
}

void Provider::on_inference_event(InferenceEvent event, const Json& message, Clock::time_point now) {
    if (!broker_.tracks(event)) return;
    using Kind = InferenceEvent::Kind;
    if (event.kind == Kind::state) {
        memory_ticket_ = {};
        engine_memory_ = {};
        next_memory_sample_ = {};
    }
    const auto session = event.id;
    const bool test_level = local_held_ && session == test_session_;
    const bool guided_level = microphone_test_.capturing && session == microphone_test_.session;
    if ((test_level || guided_level) && (event.kind == Kind::level || event.kind == Kind::capture)) {
        const auto level = std::clamp(message.value("level", 0.0f), 0.000001f, 1.0f);
        const auto dbfs = 20.0f * std::log10(level);
        if (test_level) test_level_dbfs_ = dbfs;
        if (guided_level) {
            microphone_test_.level = dbfs;
            microphone_test_.peak = std::max(microphone_test_.peak, dbfs);
            microphone_test_.capture_ms = message.at("capture_ms").get<uint32_t>();
        }
    }
    const auto client = broker_.active_client(session);
    if (event.kind == Kind::result && event.code == XSL_OK && client) {
        const bool microphone_test = *client == microphone_client;
        if (message.value("microphone_test", false) != microphone_test)
            throw std::runtime_error("Result type does not match the active capture");
        validate_result(message, microphone_test);
        if (!microphone_test) {
            // Inference can fault mapped model pages into RAM after the load completes.
            memory_ticket_ = {};
            next_memory_sample_ = {};
        }
    }
    const auto path = broker_.settings().profile.path;
    const auto hash = broker_.settings().profile.sha256;
    if (event.kind == Kind::state && !path.empty() && message.at("state") == XSL_MODEL_MISSING)
        record_incident(XSL_MODEL_UNAVAILABLE, "could_not_load_model");
    broker_.accept(event, message, now);
    const auto& active = broker_.settings().profile;
    if (active.path != path || active.sha256 != hash) {
        if (!model_picker_edited_) {
            selected_id_ = active.id;
            selected_quant_ = active.quant;
        }
        if (broker_.restoring_profile()) profile_recovered_ = false;
    }
    if (event.kind == Kind::state) finish_startup_model(broker_.model_state());
    if (broker_.take_profile_restored()) profile_recovered_ = true;
}

void Provider::dispatch_events() {
    std::vector<Delivery> events;
    events.swap(pending_events_);
    for (const auto& event : events) {
        if (event.client >= 0 && event.kind != XSL_SERVICE_STOPPED &&
            broker_.subscription(event.client) != event.subscription) continue;
        if (event.client == microphone_client) {
            apply_microphone_result(event);
            continue;
        }
        const auto* activity = update_activity(event);
        if (event.client == local_client) apply_test_event(event, activity);
        else deliver_to_subscriber(event);
    }
}

void Provider::apply_microphone_result(const Delivery& event) {
    if (event.kind != XSL_RESULT || event.session != microphone_test_.session) return;
    auto& test = microphone_test_;
    test.capturing = test.ending = false;
    test.status = event.status;
    if (event.status == XSL_MIC_UNAVAILABLE || event.status == XSL_TIMEOUT)
        record_incident(event.status, activity_status_key(event.status, event.stage, TestSource::microphone));
    test.has_take = event.status == XSL_OK;
    if (test.has_take) {
        test.peak = test.level = event.result.at("peak_dbfs").get<float>();
        test.capture_ms = event.result.at("capture_ms").get<uint32_t>();
        test.clipped = event.result.at("clipped").get<uint32_t>();
        const auto& rms = event.result.at("rms_dbfs");
        if (!rms.is_null()) test.rms = rms.get<float>();
    }
}

const Activity* Provider::update_activity(const Delivery& event) {
    auto* row = pending_activity(event.client, event.session);
    if (event.kind == XSL_CAPTURE_STARTED) {
        if (row)
            row->progress.confirm_audio(Clock::now(), first_pcm(event.result));
    } else if (event.kind == XSL_RESULT) {
        if (event.result.is_object()) {
            const auto text = event.result.find("text");
            if (text != event.result.end() && text->is_string())
                window_.include_glyphs(text->get_ref<const std::string&>());
        }
        if (row) {
            row->progress.record_audio(Clock::now(), first_pcm(event.result));
            row->status = event.status;
            row->stage = event.stage;
            row->pending = false;
            switch (event.status) {
            case XSL_NO_AUDIO:
                if (row->progress.phase() == ActivityPhase::released_before_audio) break;
                [[fallthrough]];
            case XSL_BAD_REQUEST:
            case XSL_MODEL_UNAVAILABLE:
            case XSL_MIC_UNAVAILABLE:
            case XSL_TIMEOUT:
            case XSL_OUTPUT_TRUNCATED:
            case XSL_ENGINE_ERROR:
                record_incident(event.status, activity_status_key(event.status, event.stage, row->source));
                break;
            default:
                break;
            }
            if (event.status == XSL_OK && row->progress.processing_since) {
                row->latency_ms = static_cast<uint32_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        Clock::now() - *row->progress.processing_since).count());
            }
            if (event.result.is_object()) {
                row->model = event.result.value("id", "");
                row->quant = event.result.value("quant", "");
                row->text = event.result.value("text", "");
                row->vocabulary = event.result.value("vocabulary", uint32_t(XSL_VOCAB_NONE));
                if (const auto streamed = event.result.find("streamed"); streamed != event.result.end())
                    row->streamed = streamed->get<bool>();
            }
        }
    }
    return row;
}

void Provider::apply_test_event(const Delivery& event, const Activity* activity) {
    if (event.session != test_session_) return;
    if (event.kind == XSL_CAPTURE_STARTED && local_held_) listening_ = true;
    if (event.kind == XSL_RESULT) {
        listening_ = local_held_ = false;
        test_pending_ = false;
        test_status_ = event.status;
        test_stage_ = event.stage;
        test_text_ = event.result.is_object() ? event.result.value("text", "") : "";
        if (event.status == XSL_OK && event.result.contains("timings") &&
            event.result.at("timings").is_object()) {
            last_test_ = LastTest{test_source_, event.result.at("id").get<std::string>(),
                event.result.at("quant").get<std::string>(), event.result.at("timings"),
                activity ? activity->progress.first_audio_ms() : std::nullopt,
                activity ? activity->progress.confirmation_ms() : std::nullopt,
                activity ? activity->latency_ms : std::nullopt};
        }
    }
}

void Provider::deliver_to_subscriber(const Delivery& event) {
    std::string text, model, revision, quant, language;
    XslString candidates[XSL_MAX_CANDIDATES]{};
    uint32_t candidate_count = 0;
    uint32_t vocab = XSL_VOCAB_NONE, capture_ms = 0, compute_ms = 0;
    if (event.status == XSL_OK && event.kind == XSL_RESULT) {
        text = event.result.value("text", "");
        model = event.result.value("id", "");
        revision = event.result.value("revision", "");
        quant = event.result.value("quant", "");
        language = event.result.value("language", "");
        vocab = event.result.value("vocabulary", uint32_t(XSL_VOCAB_NONE));
        capture_ms = event.result.value("capture_ms", 0u);
        compute_ms = event.result.value("compute_ms", 0u);
        if (!text.empty()) candidates[candidate_count++] = {text.c_str(), uint32_t(text.size())};
        const auto found = event.result.find("candidates");
        if (candidate_count && found != event.result.end() && found->is_array() &&
            !found->empty() && found->front() == text) {
            for (size_t i = 1; i < found->size() && candidate_count < XSL_MAX_CANDIDATES; ++i) {
                const auto& candidate = (*found)[i];
                if (!candidate.is_string()) continue;
                const auto& value = candidate.get_ref<const std::string&>();
                if (!value.empty() && value.size() <= max_result_size)
                    candidates[candidate_count++] = {value.c_str(), uint32_t(value.size())};
            }
        }
    }
    if (event.kind == XSL_RESULT) {
        const auto log = "X-Speech Listen PTT " + status_name(event.status) + " " + model + " " +
            std::to_string(capture_ms) + "ms audio " + std::to_string(compute_ms) + "ms compute\n";
        XPLMDebugString(log.c_str());
    }
    const auto subscriber = subscribers_.find(event.client);
    if (subscriber == subscribers_.end() || !XPLMIsPluginEnabled(event.client)) return;
    char signature[256]{};
    XPLMGetPluginInfo(event.client, nullptr, nullptr, signature, nullptr);
    if (subscriber->second.second != signature) return;
    XslEvent outgoing{XSL_ABI_VERSION, sizeof(XslEvent), event.kind, event.status, event.session,
        vocab, event.stage, capture_ms, compute_ms, text.c_str(), model.c_str(), revision.c_str(),
        quant.c_str(), language.c_str(), candidate_count, candidate_count ? candidates : nullptr};
    XPLMSendMessageToPlugin(event.client, XSL_MESSAGE_EVENT, &outgoing);
}

void Provider::add_activity(int client, uint64_t session, uint32_t status, std::string name,
                            TestSource source, bool model_was_loaded, Clock::time_point now) {
    if ((status == XSL_MODEL_UNAVAILABLE && broker_.service_ready()) || status == XSL_BAD_REQUEST)
        record_incident(status, activity_status_key(status, XSL_STAGE_NONE, source));
    Activity row{};
    row.client = client;
    row.session = session;
    row.status = status;
    row.when = std::time(nullptr);
    row.name = std::move(name);
    row.pending = status == XSL_OK;
    row.source = source;
    row.model_was_loaded = model_was_loaded;
    row.progress.requested_at = now;
    row.progress.microphone = source == TestSource::microphone;
    if (row.pending && !row.progress.microphone) row.progress.processing_since = now;
    history_.push_front(std::move(row));
    if (history_.size() > 12) {
        const auto oldest = std::find_if(history_.rbegin(), history_.rend(), [](const Activity& item) {
            return !item.pending;
        });
        if (oldest != history_.rend()) history_.erase(std::prev(oldest.base()));
    }
}

Activity* Provider::pending_activity(int client, uint64_t session) {
    for (auto& row : history_)
        if (row.pending && row.client == client && row.session == session) return &row;
    return nullptr;
}

void Provider::cancel_activity(int client) {
    for (auto& row : history_) {
        if (!row.pending || row.client != client) continue;
        row.pending = false;
        row.status = XSL_CANCELLED;
    }
}

} // namespace xsl
