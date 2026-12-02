#include "provider.hpp"
#include "localization.hpp"

#include "desktop.hpp"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace xsl {

namespace {
std::string incident_time(std::time_t when) {
    std::tm clock{};
#ifdef _WIN32
    if (localtime_s(&clock, &when) != 0) return {};
#else
    if (!localtime_r(&when, &clock)) return {};
#endif
    char formatted[32]{};
    std::strftime(formatted, sizeof(formatted), "%Y-%m-%d %H:%M:%S", &clock);
    return formatted;
}
} // namespace

std::vector<std::pair<std::string, std::string>> Provider::engine_memory_fields() const {
    const auto format_memory = [&](double bytes) -> std::string {
        char buffer[48];
        std::snprintf(buffer, sizeof(buffer), "%.0f %s", bytes / (1024 * 1024), tr("memory_unit"));
        return buffer;
    };
    const auto memory_value = [&](const char* key) -> std::string {
        if (!broker_.ready() || !engine_memory_.contains(key) || !engine_memory_.at(key).is_number_unsigned())
            return "—";
        return format_memory(engine_memory_.at(key).get<double>());
    };
    std::vector<std::pair<std::string, std::string>> fields = {{tr("engine_ram"), memory_value("ram_bytes")}};
    const auto& compute = broker_.settings().compute;
    if (compute == "cpu") return fields;

    const auto device = std::find_if(compute_devices_.begin(), compute_devices_.end(),
                                     [&](const Json& item) { return item.at("id") == compute; });
    bool shared = device != compute_devices_.end() && device->value("shared_memory", false);
    const bool current = broker_.model_state() == XSL_MODEL_READY && !broker_.cpu_fallback() &&
        engine_memory_.contains("compute") && engine_memory_.at("compute") == compute;
    if (current && engine_memory_.contains("gpu_shared") && engine_memory_.at("gpu_shared").is_boolean())
        shared = engine_memory_.at("gpu_shared").get<bool>();
    const auto measured = current ? memory_value("gpu_bytes") : "—";
    if (measured == "—" && broker_.gpu_weight_bytes() && !broker_.cpu_fallback()) {
        fields.emplace_back(tr("engine_gpu_weights"), format_memory(double(broker_.gpu_weight_bytes())));
    } else {
        fields.emplace_back(tr(shared ? "engine_gpu_shared" : "engine_vram"), measured);
    }
    return fields;
}

std::vector<std::pair<std::string, std::string>> Provider::last_test_timing_fields() const {
    if (!last_test_timings_.is_object()) return {};
    const auto duration = [&](const char* key) -> std::string {
        const auto it = last_test_timings_.find(key);
        if (it == last_test_timings_.end() || !it->is_number() || it->get<double>() <= 0) return "—";
        char buffer[48];
        std::snprintf(buffer, sizeof(buffer), "%.1f ms", it->get<double>());
        return buffer;
    };
    return {
        {tr("timing_load"), last_test_timings_.value("already_loaded", false) ?
            tr("model_already_loaded") : duration("load_ms")},
        {tr("timing_audio"), duration("audio_ms")},
        {tr("timing_encode"), duration("encode_ms")},
        {tr("timing_decode"), duration("decode_ms")}
    };
}

std::string Provider::last_test_timing_summary() const {
    if (!last_test_timings_.is_object()) return tr("no_result_yet");
    const auto model = last_test_timings_.value("id", "");
    auto summary = std::string(test_source_label(last_timed_test_source_)) + " · " + model_label(model) + " · " +
        last_test_timings_.value("quant", "") + " · " + last_test_timings_.value("compute", "");
    if (last_test_timings_.value("cpu_fallback", false)) summary += tr("cpu_fallback_suffix");
    return summary;
}

std::vector<std::pair<std::string, std::string>> Provider::diagnostic_fields() const {
    const auto& profile = broker_.settings().profile;
    const char* missing = tr("unavailable");
    const char* model_state = missing;
    switch (broker_.model_state()) {
    case XSL_MODEL_READY: model_state = tr("loaded"); break;
    case XSL_MODEL_LOADING: model_state = tr("loading"); break;
    case XSL_MODEL_UNLOADED: model_state = tr("unloaded"); break;
    }

    auto actual = broker_.model_state() == XSL_MODEL_READY ? broker_.actual_compute() : "";
    if (actual.empty()) actual = missing;
    else if (broker_.cpu_fallback())
        actual += tr("cpu_fallback_suffix");

    std::string monitoring = missing;
    if (last_monitoring_.is_object()) {
        const auto mode = last_monitoring_.at("mode").get<std::string>();
        if (mode == "capture_only") {
            monitoring = tr("capture_only_monitoring_unavailable");
        } else {
            monitoring = mode == "low_latency" ? tr("low_latency") :
                last_monitoring_.at("fallback").get<bool>() ? tr("standard_fallback") :
                tr("standard");
            const auto output_rate = last_monitoring_.at("output_rate").get<uint32_t>();
            const auto frames = last_monitoring_.at("output_period_frames").get<uint32_t>();
            char detail[112];
            std::snprintf(detail, sizeof(detail), tr("monitoring_stream_details"),
                last_monitoring_.at("stream_rate").get<uint32_t>(), output_rate, frames);
            monitoring += detail;
        }
    }
    std::vector<std::pair<std::string, std::string>> fields = {
        {"X-Speech Listen", XSL_VERSION},
        {"X-Plane / SDK", std::to_string(xplane_version_) + " / " + std::to_string(sdk_version_)},
        {tr("engine"), engine_state_label()},
        {tr("engine_version"),
         engine_version_.empty() ? missing : "transcribe.cpp " + engine_version_},
        {tr("model"),
         broker_.model_state() == XSL_MODEL_READY ? std::string(model_label(profile.id)) + " · " + profile.quant : missing},
        {tr("model_state"), model_state},
        {tr("selected_microphone"), microphone_label()},
        {tr("last_microphone_monitoring"), std::move(monitoring)},
        {tr("requested_compute"), compute_label(preferences_settings_.compute)},
        {tr("effective_compute"), std::move(actual)},
    };
    const auto storage = writer_.status();
    fields.emplace_back(tr("settings_storage"), storage.pending() ? tr("settings_saving") :
                        storage.failed() ? tr("write_failed_retrying") : "OK");
    if (broker_.service_ready() && preferences_settings_.compute == "cpu")
        fields.insert(fields.begin() + 4, {tr("cpu_threads"), std::to_string(broker_.settings().cpu_threads)});
    if (broker_.preload_deferred())
        fields.emplace_back(tr("engine_recovery"), tr("preload_deferred_after_timeout"));
    if (last_capture_) {
        const auto milliseconds = [](uint32_t value) { return std::to_string(value) + " ms"; };
        if (const auto first = last_capture_->first_audio_ms())
            fields.emplace_back(tr("capture_first_block"), milliseconds(*first));
        if (const auto confirmation = last_capture_->confirmation_ms())
            fields.emplace_back(tr("capture_confirmation"), milliseconds(*confirmation));
    }
    const auto memory = engine_memory_fields();
    fields.insert(fields.begin() + 4, memory.begin(), memory.end());
    return fields;
}

void Provider::draw_diagnostic() {
    if (!ImGui::BeginChild("diagnostic-scroll", {}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground)) {
        ImGui::EndChild();
        return;
    }
    const auto fields = diagnostic_fields();
    const auto timings = last_test_timing_fields();
    if (clipboard_copy_.valid() && clipboard_copy_.wait_for(0ms) == std::future_status::ready) {
        try { clipboard_result_ = clipboard_copy_.get(); }
        catch (const std::exception&) { clipboard_result_ = false; }
    }
    ImGui::BeginDisabled(clipboard_copy_.valid());
    if (ImGui::Button(ui_label("copy_diagnostics"))) {
        std::string report;
        for (const auto& [label, value] : fields) report += label + ": " + value + "\n";
        if (!timings.empty()) {
            report += "\n" + std::string(tr("last_test_timings")) + "\n" + last_test_timing_summary() + "\n";
            for (const auto& [label, value] : timings) report += label + ": " + value + "\n";
        }
        if (!incidents_.empty()) {
            report += "\n";
            report += tr("recent_incidents");
            report += "\n";
            for (const auto& incident : incidents_) {
                report += incident_time(incident.when) + " " + status_name(incident.status) + " " +
                    activity_status(incident.status, incident.stage, incident.source) + "\n";
            }
        }
        clipboard_result_.reset();
        try {
            clipboard_copy_ = std::async(std::launch::async, [report = std::move(report)] {
                return copy_clipboard_text(report);
            });
        } catch (const std::system_error&) {
            clipboard_result_ = false;
        }
    }
    ImGui::EndDisabled();
    if (clipboard_result_) {
        const char* feedback = *clipboard_result_ ?
            tr("copied") :
            tr("could_not_copy_to_the_system_clipboard");
        ImGui::TextWrapped("%s", feedback);
    }

    const auto draw_fields = [](const char* table, const auto& rows) {
        const float label_width = std::min(174.f, ImGui::GetContentRegionAvail().x * 0.44f);
        if (ImGui::BeginTable(table, 2, ImGuiTableFlags_NoPadOuterX)) {
            ImGui::TableSetupColumn(ui_label("field"), ImGuiTableColumnFlags_WidthFixed, label_width);
            ImGui::TableSetupColumn(ui_label("value"), ImGuiTableColumnFlags_WidthStretch);
            for (const auto& [label, value] : rows) {
                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s", label.c_str());
                ImGui::PopStyleColor();
                ImGui::TableNextColumn();
                ImGui::TextWrapped("%s", value.c_str());
            }
            ImGui::EndTable();
        }
    };
    if (ImGui::BeginChild("diagnostic-state", {}, settings_panel_flags)) {
        window_.section_heading(tr("current_state"));
        draw_fields("diagnostic-fields", fields);
    }
    ImGui::EndChild();
    if (ImGui::BeginChild("diagnostic-timings", {}, settings_panel_flags)) {
        window_.section_heading(tr("last_test_timings"));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", last_test_timing_summary().c_str());
        ImGui::PopStyleColor();
        if (!timings.empty()) draw_fields("last-test-fields", timings);
    }
    ImGui::EndChild();

    if (ImGui::BeginChild("diagnostic-incidents", {}, settings_panel_flags)) {
        window_.section_heading(tr("recent_incidents"));
        if (incidents_.empty()) {
            ImGui::TextDisabled("%s", tr("no_incidents"));
        }
        for (const auto& incident : incidents_) {
            ImGui::TextDisabled("%s", incident_time(incident.when).c_str());
            ImGui::TextWrapped("%s", activity_status(incident.status, incident.stage, incident.source));
        }
    }
    ImGui::EndChild();
    ImGui::EndChild();
}

} // namespace xsl
