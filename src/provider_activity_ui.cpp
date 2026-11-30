#include "provider.hpp"
#include "localization.hpp"

#include <algorithm>
#include <cstdio>

namespace xsl {

namespace {
const char* activity_phase_label(ActivityPhase phase) {
    switch (phase) {
    case ActivityPhase::awaiting_audio:
        return tr("starting_microphone_waiting_for_audio");
    case ActivityPhase::capturing:
        return tr("listening_audio_received");
    case ActivityPhase::released_before_audio:
        return tr("ptt_released_capture_unconfirmed");
    case ActivityPhase::transcribing:
        return tr("transcribing");
    }
    return "";
}
} // namespace

void Provider::draw_activity() {
    if (!ImGui::BeginChild("activity-scroll", {}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground)) {
        ImGui::EndChild();
        return;
    }
    const char* heading = tr("recent_requests");
    const auto subscribers_label = std::string(tr("subscribers")) +
        " (" + std::to_string(subscribers_.size()) + ")";
    const float room = ImGui::GetContentRegionAvail().x;
    const float button_width = ImGui::CalcTextSize(subscribers_label.c_str()).x + 2 * ImGui::GetStyle().FramePadding.x;
    const float button_x = ImGui::GetCursorPosX() + room - button_width;
    window_.section_heading(heading);
    if (1.2f * ImGui::CalcTextSize(heading).x + button_width + 16 <= room) ImGui::SameLine(button_x);
    const auto button = subscribers_label + "###subscribers-menu";
    if (ImGui::Button(button.c_str())) ImGui::OpenPopup("subscriber-list");
    const auto button_corner = ImGui::GetItemRectMax();
    ImGui::SetNextWindowPos({button_corner.x, button_corner.y + 6}, ImGuiCond_Appearing, {1, 0});
    ImGui::SetNextWindowSizeConstraints({std::min(222.f, room), 0}, {std::min(380.f, room), 295});
    if (ImGui::BeginPopup("subscriber-list")) {
        if (subscribers_.empty()) {
            ImGui::TextDisabled("%s", tr("no_subscribers"));
        }
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(1.f, std::min(344.f, room - 36)));
        for (const auto& item : subscribers_) ImGui::TextUnformatted(item.second.first.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndPopup();
    }
    draw_recent_requests();
    ImGui::EndChild();
}

void Provider::draw_recent_requests() {
    if (history_.empty())
        ImGui::TextDisabled("%s", tr("no_requests"));
    for (const auto& row : history_) {
        ImGui::PushID(static_cast<int>(row.sequence));
        const bool visible = ImGui::BeginChild("request", {}, settings_panel_flags);
        if (visible) {
            const char* source = row.client != local_client ? row.name.c_str() : test_source_label(row.source);
            const auto phase = row.progress.phase();
            const char* state = activity_status(row.status, row.stage, row.source);
            if (row.pending) state = activity_phase_label(phase);
            else if (row.status == XSL_OK)
                state = tr("transcribed");
            constexpr float source_emphasis = 2;
            const float source_scale = (ImGui::GetFontSize() + source_emphasis) / ImGui::GetFontSize();
            const float source_width = ImGui::CalcTextSize(source).x * source_scale;
            const float state_width = ImGui::CalcTextSize(state).x;
            const float room = ImGui::GetContentRegionAvail().x;
            const float state_x = ImGui::GetCursorPosX() + room - state_width;
            ImGui::PushStyleColor(ImGuiCol_Text, {0.76f, 0.84f, 0.96f, 1});
            emphasized_text(source, source_emphasis);
            ImGui::PopStyleColor();
            if (source_width + state_width + 24 <= room) ImGui::SameLine(state_x);
            ImVec4 state_color = row.status == XSL_OK ? green_text : amber_text;
            if (row.pending && phase == ActivityPhase::transcribing)
                state_color = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
            else if (row.pending && phase != ActivityPhase::capturing)
                state_color = amber_text;
            ImGui::PushStyleColor(ImGuiCol_Text, state_color);
            ImGui::TextWrapped("%s", state);
            ImGui::PopStyleColor();
            if (!row.text.empty()) emphasized_text(row.text.c_str());
            if (const auto first = row.progress.first_audio_ms()) {
                ImGui::TextDisabled(tr("capture_first_block_ms"), *first);
                if (const auto confirmation = row.progress.confirmation_ms())
                    ImGui::TextDisabled(tr("capture_confirmation_ms"), *confirmation);
            } else if (const auto delay = row.progress.capture_delay_ms()) {
                ImGui::TextDisabled(tr("first_audio_delay"), *delay);
            }
            if (!row.pending && phase == ActivityPhase::released_before_audio) {
                ImGui::TextDisabled("%s", activity_phase_label(phase));
            }
            if (row.latency_ms) {
                char duration[96]{};
                std::snprintf(duration, sizeof(duration), latency_label(row.source), *row.latency_ms);
                const char* warm = row.model_was_loaded ?
                    tr("model_already_loaded") :
                    tr("model_unloaded_at_start");
                ImGui::TextWrapped("%s · %s", duration, warm);
            }
            if (!row.model.empty()) {
                const char* vocab = row.vocabulary == XSL_VOCAB_APPLIED ?
                    tr("vocabulary_applied") :
                    row.vocabulary == XSL_VOCAB_UNSUPPORTED ?
                    tr("vocabulary_unsupported") :
                    tr("no_vocabulary");
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
                ImGui::TextWrapped("%s %s · %s", model_label(row.model), row.quant.c_str(), vocab);
                ImGui::PopStyleColor();
            }
        }
        ImGui::EndChild();
        ImGui::PopID();
    }
}

} // namespace xsl
