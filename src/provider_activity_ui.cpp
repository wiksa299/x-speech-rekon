#include "provider.hpp"
#include "localization.hpp"

#include <algorithm>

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
void transcript_preview(const std::string& text) {
    const char* begin = text.c_str();
    const auto newline = text.find_first_of("\r\n");
    const char* end = begin + std::min(newline, text.size());
    const auto room = ImGui::GetContentRegionAvail().x;
    if (end == begin + text.size() && ImGui::CalcTextSize(begin, end).x <= room) {
        ImGui::TextDisabled("%s", begin);
        return;
    }
    const char* visible_end = begin;
    ImGui::GetFont()->CalcTextSizeA(ImGui::GetFontSize(), std::max(0.f, room - ImGui::CalcTextSize("…").x),
                                   0.f, begin, end, &visible_end);
    ImGui::TextDisabled("%.*s…", static_cast<int>(visible_end - begin), begin);
}

void activity_field(const char* label, const char* value) {
    ImGui::TableNextColumn();
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("%s", label);
    ImGui::PopStyleColor();
    ImGui::TableNextColumn();
    const auto offset = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(value).x;
    if (offset > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset);
    ImGui::TextWrapped("%s", value);
}

void activity_time(const char* label, uint32_t milliseconds) {
    const auto value = std::to_string(milliseconds) + " ms";
    activity_field(label, value.c_str());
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
    if (history_.empty()) ImGui::TextDisabled("%s", tr("no_requests"));
    for (const auto& row : history_) {
        ImGui::PushID(static_cast<int>(row.sequence));
        if (ImGui::BeginChild("request", {}, settings_panel_flags)) {
            const char* source = row.client != local_client ? row.name.c_str() : test_source_label(row.source);
            const auto phase = row.progress.phase();
            const auto* state = row.pending ? activity_phase_label(phase) :
                row.status == XSL_OK ? tr("transcribed") : activity_status(row.status, row.stage, row.source);
            const auto state_color = row.pending && phase == ActivityPhase::transcribing ?
                ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled) :
                row.status == XSL_OK && (!row.pending || phase == ActivityPhase::capturing) ? green_text : amber_text;
            const bool released_without_audio = phase == ActivityPhase::released_before_audio && !row.pending;
            const bool has_details = !row.text.empty() || !row.model.empty() || row.latency_ms ||
                row.progress.first_audio_ms() || row.progress.capture_delay_ms() || released_without_audio;
            const auto indent = ImGui::GetTreeNodeToLabelSpacing();
            const auto state_width = ImGui::CalcTextSize(state).x;
            const auto state_column = std::min(state_width + 2.f, ImGui::GetContentRegionAvail().x * .45f);
            bool open = false;
            if (ImGui::BeginTable("request-heading", 2, ImGuiTableFlags_NoPadOuterX)) {
                ImGui::TableSetupColumn("source", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("status", ImGuiTableColumnFlags_WidthFixed, state_column);
                ImGui::TableNextColumn();
                const bool clipped = ImGui::CalcTextSize(source).x + indent > ImGui::GetContentRegionAvail().x;
                ImGui::PushStyleColor(ImGuiCol_HeaderHovered, {1, 1, 1, .06f});
                ImGui::PushStyleColor(ImGuiCol_HeaderActive, {1, 1, 1, .11f});
                ImGui::PushStyleColor(ImGuiCol_Text, {0.76f, 0.84f, 0.96f, 1});
                auto flags = ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_NoTreePushOnOpen;
                if (!has_details) flags |= ImGuiTreeNodeFlags_Leaf;
                open = ImGui::TreeNodeEx("detail", flags, "%s", source) && has_details;
                ImGui::PopStyleColor(3);
                if (clipped) ImGui::SetItemTooltip("%s", source);
                ImGui::TableNextColumn();
                const auto offset = ImGui::GetContentRegionAvail().x - state_width;
                if (offset > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset);
                ImGui::PushStyleColor(ImGuiCol_Text, state_color);
                ImGui::TextWrapped("%s", state);
                ImGui::PopStyleColor();
                ImGui::EndTable();
            }

            ImGui::Indent(indent);
            if (open) {
                if (!row.text.empty()) emphasized_text(row.text.c_str());
                if (released_without_audio)
                    ImGui::TextDisabled("%s", activity_phase_label(phase));
                draw_request_details(row);
            } else if (!row.text.empty()) {
                transcript_preview(row.text);
            }
            ImGui::Unindent(indent);
        }
        ImGui::EndChild();
        ImGui::PopID();
    }
}

void Provider::draw_request_details(const Activity& row) {
    const auto first = row.progress.first_audio_ms();
    const auto confirmation = row.progress.confirmation_ms();
    const auto delay = first ? std::nullopt : row.progress.capture_delay_ms();
    const bool timings = first || delay || row.latency_ms;
    const bool paired = !row.model.empty() && timings && ImGui::GetContentRegionAvail().x >= 510.f &&
        ImGui::BeginTable("request-details", 2, ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_SizingStretchSame);
    ImGui::PushStyleColor(ImGuiCol_ChildBg, {0.137f, 0.149f, 0.169f, 1});
    if (!row.model.empty()) {
        if (paired) ImGui::TableNextColumn();
        if (ImGui::BeginChild("request-recognition", {}, settings_panel_flags)) {
            ImGui::TextColored({0.50f, 0.74f, 1.f, 1.f}, "%s", tr("recognition"));
            if (ImGui::BeginTable("recognition-fields", 2, ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_SizingStretchSame)) {
                const auto model = std::string(model_label(row.model)) + " " + row.quant;
                activity_field(tr("model"), model.c_str());
                activity_field(tr("activity_model_at_start"),
                    tr(row.model_was_loaded ? "activity_model_loaded" : "activity_model_unloaded"));
                const auto* vocab = row.vocabulary == XSL_VOCAB_APPLIED ? "activity_bias_applied" :
                    row.vocabulary == XSL_VOCAB_UNSUPPORTED ? "vocabulary_unsupported" : "no_vocabulary";
                activity_field(tr("vocabulary_bias"), tr(vocab));
                ImGui::EndTable();
            }
        }
        ImGui::EndChild();
    }
    if (timings) {
        if (paired) ImGui::TableNextColumn();
        if (ImGui::BeginChild("request-timings", {}, settings_panel_flags)) {
            ImGui::TextColored({0.50f, 0.74f, 1.f, 1.f}, "%s", tr("activity_timings"));
            if (ImGui::BeginTable("timing-fields", 2, ImGuiTableFlags_NoPadOuterX)) {
                ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("999999 ms").x);
                if (first) activity_time(tr("activity_first_audio"), *first);
                if (confirmation) activity_time(tr("capture_confirmation"), *confirmation);
                if (delay) activity_time(tr("activity_audio_confirmed"), *delay);
                if (row.latency_ms) {
                    const auto* result = row.source == TestSource::microphone ?
                        "activity_result_after_release" : "activity_result_from_test_start";
                    activity_time(tr(result), *row.latency_ms);
                }
                ImGui::EndTable();
            }
        }
        ImGui::EndChild();
    }
    ImGui::PopStyleColor();
    if (paired) ImGui::EndTable();
}

} // namespace xsl
