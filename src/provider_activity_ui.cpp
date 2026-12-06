#include "provider.hpp"
#include "localization.hpp"

#include <imgui_internal.h>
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
    const char* heading = tr("recent_requests");
    const auto count = subscribers_.size();
    const auto subscribers_label = std::string(tr("subscribers")) + " (" + std::to_string(count) + ")";
    const float room = ImGui::GetContentRegionAvail().x;
    constexpr float arrow_scale = .70f, arrow_gap = 8.f;
    const float font_size = ImGui::GetFontSize();
    const auto& style = ImGui::GetStyle();
    const float button_width = ImGui::CalcTextSize(subscribers_label.c_str()).x + 2 * style.FramePadding.x +
        arrow_gap + font_size;
    const float button_x = ImGui::GetCursorPosX() + room - button_width;
    window_.section_heading(heading);
    if (ImGui::GetItemRectSize().x + button_width + style.ItemSpacing.x <= room) ImGui::SameLine(button_x);
    else if (button_width <= room) ImGui::SetCursorPosX(button_x);
    const auto button = subscribers_label + "###subscribers-menu";
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, {0.f, .5f});
    if (ImGui::Button(button.c_str(), {button_width, 0.f})) ImGui::OpenPopup("subscriber-list");
    ImGui::PopStyleVar();
    const auto button_corner = ImGui::GetItemRectMax();
    const ImVec2 arrow{button_corner.x - style.FramePadding.x - font_size,
        (ImGui::GetItemRectMin().y + button_corner.y - font_size * arrow_scale) * .5f};
    ImGui::RenderArrow(ImGui::GetWindowDrawList(), arrow, ImGui::GetColorU32(ImGuiCol_TextDisabled),
        ImGui::IsPopupOpen("subscriber-list") ? ImGuiDir_Up : ImGuiDir_Down, arrow_scale);
    ImGui::SetNextWindowPos({button_corner.x, button_corner.y + 6.f}, ImGuiCond_Appearing, {1.f, 0.f});
    ImGui::SetNextWindowSizeConstraints({std::min(240.f, room), 0.f}, {std::min(360.f, room), 300.f});
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {style.ItemSpacing.x, 7.f});
    if (ImGui::BeginPopup("subscriber-list")) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(1.f, std::min(328.f, room - 24.f)));
        wrapped_text(TextTone::muted, tr(count ? "subscribers_help" : "no_subscribers"));
        for (const auto& subscriber : subscribers_) {
            ImGui::Separator();
            const auto& name = subscriber.second.first;
            ImGui::TextWrapped("%s", name.empty() ? subscriber.second.second.c_str() : name.c_str());
        }
        ImGui::PopTextWrapPos();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar();
    draw_recent_requests();
}

void Provider::draw_recent_requests() {
    if (history_.empty()) ImGui::TextDisabled("%s", tr("no_requests"));
    constexpr float card_gap = 8.f, preview_gap = 6.f, detail_gap = 12.f;
    const auto spacing = ImGui::GetStyle().ItemSpacing;
    const auto cell_padding = ImGui::GetStyle().CellPadding;
    constexpr auto mouse_button = ImGuiMouseButton_Left;
    const bool clicked = ImGui::IsMouseClicked(mouse_button);
    const bool released = ImGui::IsMouseReleased(mouse_button);
    if (clicked || (!released && !ImGui::IsMouseDown(mouse_button))) pressed_activity_session_ = 0;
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
                text_color(request_status_tone(row.status));
            const bool released_without_audio = phase == ActivityPhase::released_before_audio && !row.pending;
            const bool has_details = !row.text.empty() || !row.model.empty() || row.latency_ms ||
                row.progress.first_audio_ms() || row.progress.capture_delay_ms() || released_without_audio;
            const auto indent = ImGui::GetTreeNodeToLabelSpacing();
            float source_x = ImGui::GetCursorPosX() + indent;
            const auto state_width = ImGui::CalcTextSize(state).x;
            const auto state_column = std::min(state_width + 2.f, ImGui::GetContentRegionAvail().x * .45f);
            bool open = false;
            bool over_heading = false;
            ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {cell_padding.x, 0.f});
            if (ImGui::BeginTable("request-heading", 2, ImGuiTableFlags_NoPadOuterX)) {
                ImGui::TableSetupColumn("source", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("status", ImGuiTableColumnFlags_WidthFixed, state_column);
                ImGui::TableNextColumn();
                source_x = ImGui::GetCursorPosX() + indent;
                const bool clipped = ImGui::CalcTextSize(source).x + indent > ImGui::GetContentRegionAvail().x;
                ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_HeaderActive, IM_COL32(0, 0, 0, 0));
                auto flags = ImGuiTreeNodeFlags_SpanAllColumns | ImGuiTreeNodeFlags_NoTreePushOnOpen;
                if (!has_details) flags |= ImGuiTreeNodeFlags_Leaf;
                ImGui::SetNextItemOpen(row.expanded, ImGuiCond_Always);
                open = ImGui::TreeNodeEx("detail", flags, "%s", source) && has_details;
                over_heading = ImGui::IsMouseHoveringRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), false);
                if (has_details) row.expanded = open;
                ImGui::PopStyleColor(2);
                if (clipped) ImGui::SetItemTooltip("%s", source);
                ImGui::TableNextColumn();
                const auto offset = ImGui::GetContentRegionAvail().x - state_width;
                if (offset > 0) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + offset);
                ImGui::PushStyleColor(ImGuiCol_Text, state_color);
                ImGui::TextWrapped("%s", state);
                ImGui::PopStyleColor();
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {spacing.x, preview_gap});
                ImGui::EndTable();
                ImGui::PopStyleVar();
            }
            ImGui::PopStyleVar();

            const auto time = local_time(row.when, "%H:%M:%S");
            const char* mode = row.source != TestSource::microphone && row.status == XSL_OK && !row.pending ?
                tr("activity_full_recording") : row.streamed ?
                tr(*row.streamed ? "activity_streaming" : "activity_after_release") : nullptr;
            ImGui::SetCursorPosX(source_x);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {spacing.x, open ? detail_gap : preview_gap});
            if (mode && !time.empty()) ImGui::TextDisabled("%s · %s", mode, time.c_str());
            else ImGui::TextDisabled("%s", mode ? mode : time.c_str());
            ImGui::PopStyleVar();

            if (open) {
                if (!row.text.empty()) ImGui::TextWrapped("%s", row.text.c_str());
                if (released_without_audio)
                    ImGui::TextDisabled("%s", activity_phase_label(phase));
                draw_request_details(row);
            } else if (!row.text.empty()) {
                ImGui::SetCursorPosX(source_x);
                transcript_preview(row.text);
            }
            // The tree node handles its own clicks and keyboard activation.
            if (has_details && (clicked || released) &&
                ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_NoPopupHierarchy)) {
                if (clicked && !over_heading) pressed_activity_session_ = row.session;
                if (released && pressed_activity_session_ && pressed_activity_session_ == row.session &&
                    !ImGui::IsMouseDragPastThreshold(mouse_button)) row.expanded = !open;
            }
        }
        ImGui::EndChild();
        if (&row != &history_.back())
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() - spacing.y + card_gap);
        ImGui::PopID();
    }
    if (released) pressed_activity_session_ = 0;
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
                ImGui::TableSetupColumn("label", ImGuiTableColumnFlags_WidthStretch, 0.5f);
                ImGui::TableSetupColumn("value", ImGuiTableColumnFlags_WidthStretch, 0.5f);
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
