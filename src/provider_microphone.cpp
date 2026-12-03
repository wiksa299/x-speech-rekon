#include "provider.hpp"

#include "localization.hpp"

#include <algorithm>

namespace xsl {
void Provider::update_micro_indicator() {
    if (!show_micro_indicator_) {
        if (micro_window_) micro_window_->hide();
        return;
    }
    constexpr int width = 236;
    const int height = show_micro_requester_ ? 68 : 46;
    Window::Bounds bounds = micro_window_ ? micro_window_->bounds() : micro_bounds_;
    if (bounds == Window::Bounds{}) {
        int left, top, right, bottom;
        XPLMGetScreenBoundsGlobal(&left, &top, &right, &bottom);
        bounds = {left + 24, bottom + 24 + height, left + 24 + width, bottom + 24};
    }
    const auto current = bounds;
    bounds[1] = bounds[3] + height;
    bounds[2] = bounds[0] + width;
    if (!micro_window_) {
        micro_window_ = std::make_unique<Window>([this] { draw_micro_indicator(); }, width, height,
            root_ / "NotoSans-Regular.ttf", xplm_WindowDecorationSelfDecorated);
        micro_window_->set_padding({12.f, 8.f});
        micro_window_->set_scroll_enabled(false);
        micro_window_->set_bounds(bounds);
    } else if (bounds != current) micro_window_->set_bounds(bounds);
    micro_window_->set_drag_area(height);
    micro_window_->set_background_opacity(static_cast<float>(micro_opacity_) / 100.0f);
    micro_window_->set_border_opacity(static_cast<float>(micro_border_opacity_) / 100.0f);
    if (!micro_window_->visible()) micro_window_->show("Listen");
}

void Provider::draw_micro_settings() {
    window_.section_heading(tr("microphone_indicator"));
    bool changed = settings_checkbox("show_in_flight", &show_micro_indicator_);
    changed |= settings_checkbox("show_requesting_plugin", &show_micro_requester_);
    const bool paired = begin_paired_fields("indicator-opacity");
    if (paired) ImGui::TableNextColumn();
    settings_label("background_opacity");
    if (paired) {
        ImGui::TableNextColumn();
        settings_label("border_opacity");
        ImGui::TableNextColumn();
    }
    ImGui::SetNextItemWidth(-1);
    changed |= ImGui::SliderInt("##background-opacity", &micro_opacity_, 0, 100, "%d%%",
                                ImGuiSliderFlags_AlwaysClamp);
    if (paired) ImGui::TableNextColumn();
    else settings_label("border_opacity");
    ImGui::SetNextItemWidth(-1);
    changed |= ImGui::SliderInt("##border-opacity", &micro_border_opacity_, 0, 100, "%d%%",
                                ImGuiSliderFlags_AlwaysClamp);
    if (paired) end_paired_fields();
    if (changed) {
        update_micro_indicator();
        save_preferences();
    }
}

void Provider::draw_micro_indicator() {
    const auto active = std::find_if(history_.begin(), history_.end(), [](const Activity& row) {
        return row.pending && row.progress.microphone && !row.progress.processing_since;
    });
    const bool listening = active != history_.end() && active->progress.phase() == ActivityPhase::capturing;
    const auto color = active == history_.end() ? ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled) :
        listening ? green_text : amber_text;
    const char* state = active == history_.end() ? tr("idle") :
        listening ? tr("capture") :
        tr("waiting_for_audio");
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const auto ink = ImGui::GetColorU32(color);
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddRect({at.x + 6, at.y}, {at.x + 14, at.y + 14}, ink, 4.0f, 0, 1.5f);
    draw->PathArcTo({at.x + 10, at.y + 9}, 7.0f, 0.0f, 3.14159265f);
    draw->PathStroke(ink, 0, 1.5f);
    draw->AddLine({at.x + 10, at.y + 16}, {at.x + 10, at.y + 21}, ink, 1.5f);
    draw->AddLine({at.x + 6, at.y + 21}, {at.x + 14, at.y + 21}, ink, 1.5f);
    ImGui::Indent(27);
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    ImGui::TextWrapped("%s", state);
    ImGui::PopStyleColor();
    if (show_micro_requester_ && active != history_.end()) {
        const char* name = active->client == local_client ? test_source_label(active->source) : active->name.c_str();
        ImGui::TextUnformatted(name);
    }
    ImGui::Unindent(27);
}

std::optional<std::string> Provider::microphone_label() const {
    if (preferences_settings_.microphone.empty())
        return tr("system_default");
    for (const auto& mic : microphones_)
        if (mic.at("id") == preferences_settings_.microphone) return mic.at("name").get<std::string>();
    return std::nullopt;
}

bool Provider::draw_microphone_selector() {
    const char* default_input = ui_label("system_default");
    const auto current = microphone_label();
    bool changed = false;
    if (!current) ImGui::PushStyleColor(ImGuiCol_Text, amber_text);
    const bool open = ImGui::BeginCombo("##microphone", current ? current->c_str() : tr("selected_microphone_missing"));
    if (!current) ImGui::PopStyleColor();
    if (open) {
        if (ImGui::Selectable(default_input, preferences_settings_.microphone.empty()) && !preferences_settings_.microphone.empty()) {
            preferences_settings_.microphone.clear();
            changed = true;
        }
        for (const auto& mic : microphones_) {
            auto id = mic.at("id").get<std::string>();
            const auto name = mic.at("name").get<std::string>();
            ImGui::PushID(id.c_str());
            if (ImGui::Selectable(name.c_str(), preferences_settings_.microphone == id) && preferences_settings_.microphone != id) {
                preferences_settings_.microphone = id;
                changed = true;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    return changed;
}

void Provider::clear_microphone_test() {
    if (microphone_test_.capturing) broker_.cancel_microphone_test(Clock::now());
    if (microphone_test_.session && broker_.ready())
        engine_.send({{"type", "mic_clear"}, {"session", microphone_test_.session}});
    microphone_test_ = {};
}

void Provider::leave_microphone_page() {
    microphone_page_active_ = false;
    clear_microphone_test();
}

void Provider::draw_microphone_page() {
    bool changed = false;
    if (ImGui::BeginChild("mic-input", {}, settings_panel_flags)) {
        window_.section_heading(tr("audio_input"), true);
        ImGui::BeginDisabled(broker_.busy() || microphone_test_.playing);
        const char* refresh = ui_label("refresh_devices");
        const auto button_width = ImGui::CalcTextSize(refresh, nullptr, true).x + 2 * ImGui::GetStyle().FramePadding.x;
        const auto reserved = button_width + ImGui::GetStyle().ItemSpacing.x;
        ImGui::SetNextItemWidth(-reserved);
        if (draw_microphone_selector()) {
            clear_microphone_test();
            changed = true;
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(!broker_.ready());
        if (ImGui::Button(refresh)) engine_.send({{"type", "microphones"}});
        ImGui::EndDisabled();
        if (!microphone_test_.device.empty()) {
            const auto text = std::string(tr("captured_from")) + " · " + microphone_test_.device;
            wrapped_text(TextTone::muted, text.c_str());
        } else if (preferences_settings_.microphone.empty()) {
            const auto device = std::find_if(microphones_.begin(), microphones_.end(),
                [](const Json& item) { return item.value("default", false); });
            if (device != microphones_.end()) {
                const auto text = std::string(tr("detected_default")) + " · " +
                    device->at("name").get_ref<const std::string&>();
                wrapped_text(TextTone::muted, text.c_str());
            }
        }
        changed |= settings_checkbox("prepare_microphone", &preferences_settings_.prepare_microphone,
                                      "prepare_microphone_hint");
        ImGui::EndDisabled();
    }
    ImGui::EndChild();
    if (changed) commit_settings();

    if (ImGui::BeginChild("mic-levels", {}, settings_panel_flags)) draw_microphone_levels();
    ImGui::EndChild();

    if (ImGui::BeginChild("monitoring-settings", {}, settings_panel_flags)) {
        window_.section_heading(tr("monitoring"));
        ImGui::BeginDisabled(broker_.busy());
        changed = settings_checkbox("enable_monitoring", &preferences_settings_.sidetone, "monitoring_tooltip");
        if (preferences_settings_.sidetone) {
            const auto outputs = monitor_.outputs();
            settings_label("monitoring_output");
            if (outputs == AudioOutputs::separate) {
                const char* routes[] = {tr("monitoring_output_radio"), tr("monitoring_output_main")};
                int route = preferences_settings_.monitor_radio ? 0 : 1;
                ImGui::SetNextItemWidth(-1);
                if (ImGui::Combo("##monitoring-output", &route, routes, IM_ARRAYSIZE(routes))) {
                    preferences_settings_.monitor_radio = route == 0;
                    changed = true;
                }
            } else {
                const bool shared = outputs == AudioOutputs::shared;
                wrapped_text(shared ? TextTone::muted : TextTone::warning,
                    tr(shared ? "monitoring_output_shared" : "unavailable"));
            }
            const char* modes[] = {tr("standard"), tr("low_latency")};
            int mode = preferences_settings_.low_latency_monitoring ? 1 : 0;
            int gain = static_cast<int>(preferences_settings_.monitor_gain_percent);
            const bool paired = begin_paired_fields("monitoring-controls");
            if (paired) {
                ImGui::TableNextColumn();
                settings_label("monitoring_mode");
                ImGui::TableNextColumn();
                settings_label("monitoring_volume");
                ImGui::TableNextColumn();
            } else {
                settings_label("monitoring_mode");
            }
            ImGui::SetNextItemWidth(-1);
            if (ImGui::Combo("##monitoring-mode", &mode, modes, IM_ARRAYSIZE(modes))) {
                preferences_settings_.low_latency_monitoring = mode == 1;
                changed = true;
            }
            if (paired) ImGui::TableNextColumn();
            else settings_label("monitoring_volume");
            ImGui::SetNextItemWidth(-1);
            if (ImGui::SliderInt("##monitoring-volume", &gain, 0, XSL_MAX_MONITOR_GAIN_PERCENT, "%d%%",
                                 ImGuiSliderFlags_AlwaysClamp)) {
                preferences_settings_.monitor_gain_percent = static_cast<uint32_t>(gain);
                changed = true;
            }
            if (paired) end_paired_fields();
        }
        ImGui::EndDisabled();
        if (changed) commit_settings();
    }
    ImGui::EndChild();
    if (ImGui::BeginChild("micro-indicator-settings", {}, settings_panel_flags)) draw_micro_settings();
    ImGui::EndChild();
}

void Provider::draw_microphone_levels() {
    auto& take = microphone_test_;
    const auto left = ImGui::GetCursorPosX();
    const auto room = ImGui::GetContentRegionAvail().x;
    window_.section_heading(tr("microphone_check"));
    const char* status = status_label(take.status);
    const char* guide = tr("microphone_test_instructions");
    ImVec4 color = text_color(request_status_tone(take.status));
    if (take.capturing) {
        color = take.capture_ms && !take.ending ? green_text : amber_text;
        status = take.ending ? tr("finishing") :
            take.capture_ms ? tr("listening") :
            tr("starting_microphone");
        if (take.capture_ms < 2000)
            guide = tr("stay_quiet_for_two_seconds");
        else if (take.capture_ms < 7000)
            guide = tr("speak_normally_as_in_flight");
        else
            guide = tr("speak_a_little_louder_now");
    } else if (!broker_.service_ready()) {
        status = engine_state_label();
        color = ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
    } else if (take.has_take) {
        color = amber_text;
        if (take.clipped || take.peak >= -2) {
            color = take.clipped ? red_text : amber_text;
            status = take.clipped ? tr("clipping_detected") :
                tr("close_to_clipping");
            guide = tr("lower_input_gain");
        } else if (take.capture_ms < 2200) {
            status = tr("test_too_short");
            guide = tr("repeat_the_test_and_speak_when_prompted");
        } else if (!take.rms) {
            status = status_label(XSL_NO_SPEECH);
            guide = tr("check_input_permissions");
        } else if (*take.rms < -40 || take.peak < -30) {
            status = tr("signal_is_weak");
            guide = tr("raise_input_gain");
        } else {
            color = green_text;
            status = tr("good_level");
            guide = tr("your_voice_has_room_before_clipping");
        }
    } else if (take.status == XSL_MIC_UNAVAILABLE || take.status == XSL_NO_AUDIO) {
        guide = tr("check_input_permissions");
    } else if (broker_.busy()) {
        status = status_label(XSL_BUSY);
        color = amber_text;
    }
    const auto status_width = ImGui::CalcTextSize(status).x;
    if (ImGui::GetItemRectSize().x + ImGui::GetStyle().ItemSpacing.x + status_width <= room)
        ImGui::SameLine(left + room - status_width);
    ImGui::TextColored(color, "%s", status);

    const auto pos = ImGui::GetCursorScreenPos();
    const float width = std::max(1.f, ImGui::GetContentRegionAvail().x);
    constexpr float height = 12.f;
    const auto x = [&](float db) { return pos.x + width * (1 + std::clamp(db, -60.f, 0.f) / 60.f); };
    auto* draw = ImGui::GetWindowDrawList();
    draw->AddRectFilled(pos, {pos.x + width, pos.y + height}, ImGui::GetColorU32(ImGuiCol_FrameBg), 3);
    const float level = take.capturing ? take.level : take.peak;
    const auto segment = [&](float low, float high, ImU32 fill) {
        if (level > low) draw->AddRectFilled({x(low), pos.y}, {x(std::min(high, level)), pos.y + height}, fill);
    };
    segment(-60, -18, IM_COL32(99, 150, 209, 255));
    segment(-18, -6, IM_COL32(111, 195, 155, 255));
    segment(-6, -2, IM_COL32(234, 192, 117, 255));
    segment(-2, 0, IM_COL32(239, 143, 143, 255));
    if (take.peak > -60) draw->AddLine({x(take.peak), pos.y - 2}, {x(take.peak), pos.y + height + 2}, IM_COL32_WHITE, 2);
    ImGui::Dummy({width, height});
    ImGui::TextDisabled("-60");
    ImGui::SameLine(std::max(10.f, ImGui::GetCursorPosX() + width - ImGui::CalcTextSize("0 dBFS").x));
    ImGui::TextDisabled("0 dBFS");

    if (ImGui::BeginTable("mic-stats", 3, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
        ImGui::TableNextColumn();
        ImGui::TextWrapped("%s", tr("max_peak"));
        if (take.has_take || take.capture_ms) ImGui::Text("%.1f dBFS", take.peak);
        else ImGui::TextDisabled("—");
        ImGui::TableNextColumn();
        ImGui::TextWrapped("%s", tr("average_voice_level"));
        setting_tooltip("speech_rms_tooltip");
        if (take.rms) ImGui::Text("%.1f dBFS", *take.rms);
        else ImGui::TextDisabled("—");
        ImGui::TableNextColumn();
        ImGui::TextWrapped("%s", tr("clipping"));
        ImGui::TextUnformatted(take.clipped ? tr("yes") : take.has_take ?
            tr("none") : "—");
        ImGui::EndTable();
    }
    wrapped_text(TextTone::muted, guide);
    const bool can_start = broker_.service_ready() && !broker_.busy() && !take.playing;
    ImGui::BeginDisabled(take.capturing ? take.ending : !can_start);
    ImGui::PushStyleColor(ImGuiCol_Button, primary_button);
    if (ImGui::Button(take.capturing ? ui_label("finish_test") :
                                      ui_label("start_test"))) {
        const auto now = Clock::now();
        if (take.capturing) {
            take.ending = broker_.end_microphone_test(take.session, now) == XSL_OK;
        } else {
            clear_microphone_test();
            take.status = broker_.begin_microphone_test(now, take.session);
            if (take.status == XSL_OK) wake_flight_loop();
            take.capturing = take.status == XSL_OK;
        }
    }
    ImGui::PopStyleColor();
    ImGui::EndDisabled();
    const auto seconds = microphone_test_seconds - std::min(microphone_test_seconds, take.capture_ms / 1000);
    if (take.capturing) {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled(tr("seconds_remaining"), seconds);
    } else {
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%u s", microphone_test_seconds);
        const auto label = take.playing ? ui_label("stop_playback") : ui_label("play_recording");
        const float button_width = ImGui::CalcTextSize(label, nullptr, true).x + 2 * ImGui::GetStyle().FramePadding.x;
        const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        if (ImGui::GetItemRectMax().x + ImGui::GetStyle().ItemSpacing.x + button_width <= right) ImGui::SameLine();
        ImGui::BeginDisabled(!take.has_take || (!take.playing && broker_.busy()));
        if (ImGui::Button(label)) {
            const auto sent = engine_.send({{"type", take.playing ? "mic_stop" : "mic_play"}, {"session", take.session}});
            if (!take.playing) take.playing = sent;
            take.playback_failed = !sent;
        }
        ImGui::EndDisabled();
        if (take.playback_failed || take.has_take)
            wrapped_text(take.playback_failed ? TextTone::error : TextTone::muted,
                tr(take.playback_failed ? "audio_output_unavailable" : "recording_retention"));
    }
}

} // namespace xsl
