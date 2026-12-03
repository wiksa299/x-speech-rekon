#include "provider.hpp"
#include "localization.hpp"

#include <cstdio>

namespace xsl {

void Provider::draw_test_page() {
    if (ImGui::BeginChild("recognition-test", {}, settings_panel_flags)) draw_tests();
    ImGui::EndChild();
}

void Provider::draw_tests() {
    window_.section_heading(tr("recognition_test"));
    const bool engine_ready = broker_.service_ready();
    const bool unavailable = !engine_ready || broker_.model_state() == XSL_MODEL_MISSING;
    if (!engine_ready) {
        const auto tone = engine_mode_ != EngineMode::enabled ? TextTone::muted :
            engine_failure_ || engine_status_ == XSL_ENGINE_LOST ? TextTone::error : TextTone::warning;
        wrapped_text(tone, engine_state_label());
    }
    ImGui::BeginDisabled(unavailable || wav_ticket_ || (broker_.busy() && !local_held_));
    ImGui::PushStyleColor(ImGuiCol_Button, primary_button);
    ImGui::Button(ui_label("hold_to_talk"), {-1, 40});
    ImGui::PopStyleColor();
    if (ImGui::IsItemActivated() && !local_held_) start_test(TestSource::microphone);
    ImGui::EndDisabled();

    ImGui::TextDisabled("%s", tr("microphone_level"));
    ImGui::ProgressBar(local_held_ ? test_level_ : 0.0f, {-1, 7}, "");
    ImGui::BeginDisabled(unavailable || broker_.busy() || wav_ticket_);
    if (ImGui::Button(ui_label("test_the_built_in_recording"), {-1, 0}))
        start_test(TestSource::reference);
    ImGui::BeginDisabled(bool(browse_ticket_));
    if (ImGui::Button(ui_label("choose_a_wav_file"), {-1, 0})) {
        wav_picker_failed_ = !file_request(wav_ticket_, {{"type", "browse_wav"}}, 10min);
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (wav_ticket_)
        ImGui::TextDisabled("%s", tr("waiting_for_a_file"));
    else if (wav_picker_failed_)
        wrapped_text(TextTone::error, tr("could_not_open_the_wav_file_picker"));

    ImGui::Separator();
    ImGui::TextUnformatted(tr("transcript"));
    if (local_held_) {
        wrapped_text(listening_ ? TextTone::muted : TextTone::warning,
            tr(listening_ ? "provider_listening" : "starting_microphone"));
    } else if (test_pending_) {
        wrapped_text(TextTone::warning, tr("test_transcribing"));
    } else if (!test_text_.empty()) {
        window_.transcript(test_text_.c_str());
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        if (test_latency_ms_) {
            char duration[96]{};
            std::snprintf(duration, sizeof(duration), latency_label(test_source_), *test_latency_ms_);
            ImGui::TextWrapped("%s · %s", test_source_label(test_source_), duration);
        } else {
            ImGui::TextWrapped("%s", test_source_label(test_source_));
        }
        ImGui::PopStyleColor();
    } else if (test_status_ != XSL_OK) {
        wrapped_text(request_status_tone(test_status_), activity_status(test_status_, test_stage_, test_source_));
    } else if (unavailable && engine_ready) {
        wrapped_text(TextTone::warning, tr("test_requires_model"));
    } else if (engine_ready) {
        ImGui::TextDisabled("%s", tr("no_result_yet"));
    }
}

} // namespace xsl
