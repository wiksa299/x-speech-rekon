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
    constexpr float chevron_half_width = 3.5f, chevron_half_height = 2.f, chevron_gap = 8.f;
    const auto& style = ImGui::GetStyle();
    const float button_width = ImGui::CalcTextSize(subscribers_label.c_str()).x + 2 * style.FramePadding.x +
        chevron_gap + 2 * chevron_half_width;
    const float button_x = ImGui::GetCursorPosX() + room - button_width;
    window_.section_heading(heading);
    if (ImGui::GetItemRectSize().x + button_width + style.ItemSpacing.x <= room) ImGui::SameLine(button_x);
    else if (button_width <= room) ImGui::SetCursorPosX(button_x);
    const auto button = subscribers_label + "###subscribers-menu";
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, {0.f, .5f});
    if (ImGui::Button(button.c_str(), {button_width, 0.f})) ImGui::OpenPopup("subscriber-list");
    ImGui::PopStyleVar();
    const auto button_corner = ImGui::GetItemRectMax();
    const float chevron_x = button_corner.x - style.FramePadding.x - chevron_half_width;
    const float chevron_y = (ImGui::GetItemRectMin().y + button_corner.y) * .5f;
    const float slope = ImGui::IsPopupOpen("subscriber-list") ? -chevron_half_height : chevron_half_height;
    const ImVec2 chevron[] = {{chevron_x - chevron_half_width, chevron_y - slope},
                              {chevron_x, chevron_y + slope},
                              {chevron_x + chevron_half_width, chevron_y - slope}};
    ImGui::GetWindowDrawList()->AddPolyline(chevron, IM_ARRAYSIZE(chevron), ImGui::GetColorU32(ImGuiCol_Text), 0, 1.5f);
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
    constexpr float card_gap = 8.f, preview_gap = 6.f, detail_gap = 12.f;
    const auto spacing = ImGui::GetStyle().ItemSpacing;
    const auto cell_padding = ImGui::GetStyle().CellPadding;
    int slot = 0;
    for (auto& row : history_) {
        ImGui::PushID(slot++);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {16.f, 12.f});
        const bool visible = ImGui::BeginChild("request", {}, settings_panel_flags);
        ImGui::PopStyleVar();
        if (visible) {
            const char* source = row.client != local_client ? row.name.c_str() : test_source_label(row.source);
            const auto phase = row.progress.phase();
            const auto* state = row.pending ? activity_phase_label(phase) :
                row.status == XSL_OK ? tr("transcribed") : activity_status(row.status, row.stage, row.source);
            const auto state_color = row.pending ? (phase == ActivityPhase::capturing ? green_text : amber_text) :
                request_status_color(row.status);
            const bool released_without_audio = phase == ActivityPhase::released_before_audio && !row.pending;
            const bool has_details = !row.text.empty() || !row.model.empty() || row.latency_ms ||
                row.progress.first_audio_ms() || row.progress.capture_delay_ms() || released_without_audio;
            const auto indent = ImGui::GetTreeNodeToLabelSpacing();
            const auto state_width = ImGui::CalcTextSize(state).x;
            const auto state_column = std::min(state_width + 2.f, ImGui::GetContentRegionAvail().x * .45f);
            bool open = false;
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {cell_padding.x, 0.f});
            if (ImGui::BeginTable("request-heading", 2, ImGuiTableFlags_NoPadOuterX)) {
                ImGui::TableSetupColumn("source", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("status", ImGuiTableColumnFlags_WidthFixed, state_column);
                ImGui::TableNextColumn();
                const bool clipped = ImGui::CalcTextSize(source).x + indent > ImGui::GetContentRegionAvail().x;
                ImGui::PushStyleColor(ImGuiCol_HeaderHovered, {1, 1, 1, .06f});
                ImGui::PushStyleColor(ImGuiCol_HeaderActive, {1, 1, 1, .11f});
                auto flags = ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_NoTreePushOnOpen;
                if (!has_details) flags |= ImGuiTreeNodeFlags_Leaf;
                ImGui::SetNextItemOpen(row.expanded, ImGuiCond_Always);
                open = ImGui::TreeNodeEx("detail", flags, "%s", source) && has_details;
                if (has_details) row.expanded = open;
                ImGui::PopStyleColor(2);
                if (clipped) ImGui::SetItemTooltip("%s", source);
                ImGui::TableNextColumn();
                const auto offset = ImGui::GetContentRegionAvail().x - state_width;
                if (offset > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset);
                ImGui::PushStyleColor(ImGuiCol_Text, state_color);
                ImGui::TextWrapped("%s", state);
                ImGui::PopStyleColor();
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {spacing.x, open ? detail_gap : preview_gap});
                ImGui::EndTable();
                ImGui::PopStyleVar();
            }
            ImGui::PopStyleVar();

            if (open) {
                if (!row.text.empty()) window_.transcript(row.text.c_str());
                if (released_without_audio)
                    ImGui::TextDisabled("%s", activity_phase_label(phase));
                draw_request_details(row);
            } else if (!row.text.empty()) {
                transcript_preview(row.text);
            }
        }
        ImGui::EndChild();
        if (&row != &history_.back())
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() - spacing.y + card_gap);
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
            if (ImGui::BeginTable("recognition-fields", 2, ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthStretch, 0.6f);
                ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.4f);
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
            if (ImGui::BeginTable("timing-fields", 2, ImGuiTableFlags_NoPadOuterX | ImGuiTableFlags_SizingStretchProp)) {
                ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthStretch, 0.6f);
                ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.4f);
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
