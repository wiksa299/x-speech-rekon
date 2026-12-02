#include "provider.hpp"
#include "localization.hpp"

#include <algorithm>

namespace xsl {

const char* Provider::status_label(uint32_t code) {
    switch (code) {
    case XSL_OK: return tr("ready");
    case XSL_BUSY: return tr("microphone_in_use");
    case XSL_MODEL_UNAVAILABLE: return tr("model_unavailable");
    case XSL_MIC_UNAVAILABLE: return tr("microphone_unavailable");
    case XSL_ENGINE_LOST: return tr("engine_stopped");
    case XSL_ENGINE_RESTARTING: return tr("engine_starting");
    case XSL_ENGINE_DISABLED: return tr("engine_disabled");
    case XSL_ENGINE_SUSPENDED: return tr("engine_suspended");
    case XSL_TIMEOUT: return tr("timed_out");
    case XSL_CANCELLED: return tr("cancelled");
    case XSL_NO_AUDIO: return tr("no_audio_captured");
    case XSL_NO_SPEECH: return tr("no_speech_detected");
    case XSL_OUTPUT_TRUNCATED: return tr("transcript_too_long");
    default: return tr("transcription_failed");
    }
}

const char* Provider::test_source_label(TestSource type) {
    switch (type) {
    case TestSource::reference:
        return tr("built_in_recording");
    case TestSource::wav:
        return tr("wav_file");
    default:
        return tr("microphone");
    }
}

const char* Provider::activity_status(uint32_t status, uint32_t stage, TestSource source) {
    if (status == XSL_TIMEOUT && stage == XSL_STAGE_CAPTURE_START)
        return tr("microphone_start_timed_out");
    if (status == XSL_TIMEOUT && stage == XSL_STAGE_CAPTURE)
        return tr("capture_time_limit_reached");
    if (status == XSL_TIMEOUT && stage == XSL_STAGE_TRANSCRIPTION)
        return tr("transcription_timed_out");
    if (status == XSL_BAD_REQUEST && source != TestSource::microphone)
        return tr("unreadable_wav_or_longer_than_30_seconds");
    return status_label(status);
}

ImVec4 Provider::request_status_color(uint32_t status) {
    switch (status) {
    case XSL_OK: return green_text;
    case XSL_BUSY:
    case XSL_ENGINE_RESTARTING: return amber_text;
    case XSL_CANCELLED:
    case XSL_NO_SPEECH:
    case XSL_ENGINE_DISABLED:
    case XSL_ENGINE_SUSPENDED: return ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    default: return red_text;
    }
}

const char* Provider::latency_label(TestSource source) {
    return source == TestSource::microphone ?
        tr("release_latency") :
        tr("test_latency");
}

void Provider::setting_tooltip(const char* key) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled) &&
        ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 26 * ImGui::GetFontSize());
        ImGui::TextUnformatted(tr(key));
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

void Provider::settings_label(const char* key, const char* hint) {
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {ImGui::GetStyle().ItemSpacing.x, control_label_gap});
    ImGui::TextWrapped("%s", tr(key));
    ImGui::PopStyleVar();
    if (hint) setting_tooltip(hint);
}

bool Provider::begin_paired_fields(const char* id) {
    if (ImGui::GetContentRegionAvail().x < paired_fields_min_width) return false;
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {ImGui::GetStyle().CellPadding.x, control_label_gap * .5f});
    if (ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX)) return true;
    ImGui::PopStyleVar();
    return false;
}

void Provider::end_paired_fields() {
    ImGui::EndTable();
    ImGui::PopStyleVar();
}

bool Provider::settings_checkbox(const char* key, bool* value, const char* hint) {
    const auto font_size = ImGui::GetFontSize();
    const auto height = std::max(16.f, font_size);
    const auto& style = ImGui::GetStyle();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {style.FramePadding.x, (height - font_size) * .5f});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemInnerSpacing, {control_label_gap, style.ItemInnerSpacing.y});
    const bool changed = ImGui::Checkbox(ui_label(key), value);
    ImGui::PopStyleVar(2);
    if (hint) {
        auto label_start = ImGui::GetItemRectMin();
        label_start.x += height + control_label_gap;
        if (ImGui::IsMouseHoveringRect(label_start, ImGui::GetItemRectMax())) setting_tooltip(hint);
    }
    return changed;
}

void Provider::draw_page(const char* id, void (Provider::*body)()) {
    if (ImGui::BeginChild(id, {}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground)) {
        inset_scroll_content();
        (this->*body)();
    }
    ImGui::EndChild();
}

void Provider::draw() {
    refresh_language();
    if (local_held_ && !window_.pointer_pressed()) {
        const auto now = Clock::now();
        const auto status = broker_.end_local(test_session_, now);
        if (status == XSL_OK) {
            if (auto* row = pending_activity(local_client, test_session_)) row->progress.processing_since = now;
        } else if (test_pending_) test_status_ = status;
        local_held_ = false;
        listening_ = false;
    }

    xsl::push_settings_style();
    if (ImGui::BeginTabBar("provider-pages", ImGuiTabBarFlags_DrawSelectedOverline)) {
        if (ImGui::BeginTabItem(ui_label("settings"))) {
            draw_page("settings-scroll", &Provider::draw_settings);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(ui_label("microphone"))) {
            if (!microphone_page_active_ && broker_.ready()) engine_.send({{"type", "microphones"}});
            microphone_page_active_ = true;
            draw_page("microphone-scroll", &Provider::draw_microphone_page);
            ImGui::EndTabItem();
        } else if (microphone_page_active_) {
            leave_microphone_page();
        }
        if (ImGui::BeginTabItem(ui_label("test"))) {
            draw_page("test-scroll", &Provider::draw_test_page);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(ui_label("activity"))) {
            draw_page("activity-scroll", &Provider::draw_activity);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(ui_label("diagnostics"))) {
            draw_page("diagnostic-scroll", &Provider::draw_diagnostic);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    xsl::pop_settings_style();
}

} // namespace xsl
