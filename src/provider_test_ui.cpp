#include "provider.hpp"
#include "localization.hpp"

namespace xsl {

void Provider::draw_test_page() {
    if (ImGui::BeginChild("recognition-test", {}, settings_panel_flags)) draw_tests();
    ImGui::EndChild();
}

void Provider::draw_tests() {
    const bool engine_ready = broker_.service_ready();
    const bool missing_model = !broker_.settings().profile.available() || broker_.model_state() == XSL_MODEL_MISSING;
    const bool loading_model = broker_.model_state() == XSL_MODEL_LOADING;
    const bool blocked = !engine_ready || missing_model || loading_model || wav_ticket_ || test_pending_ || broker_.busy();
    const char* status = tr("ready");
    auto tone = TextTone::success;
    if (!engine_ready) {
        status = engine_state_label();
        tone = engine_mode_ != EngineMode::enabled ? TextTone::muted :
            engine_failure_ || engine_status_ == XSL_ENGINE_LOST ? TextTone::error : TextTone::warning;
    } else if (local_held_) {
        status = tr(listening_ ? "provider_listening" : "starting_microphone");
        tone = listening_ ? TextTone::success : TextTone::warning;
    } else if (test_pending_) {
        status = tr("test_transcribing");
        tone = TextTone::warning;
    } else if (missing_model) {
        status = tr("model_unavailable");
        tone = TextTone::warning;
    } else if (wav_ticket_ || broker_.busy() || loading_model) {
        status = tr(wav_ticket_ ? "waiting_for_a_file" : broker_.busy() ? "microphone_in_use" : "loading_model");
        tone = TextTone::warning;
    }
    window_.section_status_heading(tr("recognition_test"), status, text_color(tone));
    ImGui::BeginDisabled(blocked && !local_held_);
    ImGui::PushStyleColor(ImGuiCol_Button, primary_button);
    ImGui::Button(ui_label("hold_to_talk"), {-1, 40});
    ImGui::PopStyleColor();
    if (ImGui::IsItemActivated() && !local_held_) start_test(TestSource::microphone);
    ImGui::EndDisabled();

    draw_microphone_meter(local_held_ ? test_level_dbfs_ : -60.f);
    ImGui::BeginDisabled(blocked);
    if (ImGui::Button(ui_label("test_the_built_in_recording"), {-1, 0}))
        start_test(TestSource::reference);
    ImGui::BeginDisabled(bool(browse_ticket_));
    if (ImGui::Button(ui_label("choose_a_wav_file"), {-1, 0})) {
        wav_picker_failed_ = !file_request(wav_ticket_, {{"type", "browse_wav"}}, 10min);
    }
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (wav_picker_failed_)
        wrapped_text(TextTone::error, tr("could_not_open_the_wav_file_picker"));

    ImGui::Separator();
    ImGui::TextUnformatted(tr("transcript"));
    if (test_pending_) return;
    if (!test_text_.empty()) {
        window_.transcript(test_text_.c_str());
    } else if (test_status_ != XSL_OK) {
        wrapped_text(request_status_tone(test_status_), activity_status(test_status_, test_stage_, test_source_));
    } else if (missing_model && engine_ready) {
        wrapped_text(TextTone::warning, tr("test_requires_model"));
    } else if (engine_ready) {
        ImGui::TextDisabled("%s", tr("no_result_yet"));
    }
}

} // namespace xsl
