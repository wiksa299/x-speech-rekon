#include "provider.hpp"
#include "localization.hpp"

#include <XPLMUtilities.h>
#include <algorithm>
#include <cstdio>

namespace xsl {

namespace {
void status_heading(Window& window, const char* heading, const char* status, ImVec4 color) {
    constexpr float dot_width = 8.f, dot_gap = 6.f;
    const float room = ImGui::GetContentRegionAvail().x;
    const float right = ImGui::GetCursorPosX() + room;
    const float status_width = ImGui::CalcTextSize(status).x + dot_width + dot_gap + 1.f;
    window.section_heading(heading);
    if (ImGui::GetItemRectSize().x + ImGui::GetStyle().ItemSpacing.x + status_width <= room)
        ImGui::SameLine(right - status_width);

    const auto pos = ImGui::GetCursorScreenPos();
    const float height = ImGui::GetTextLineHeight();
    ImGui::GetWindowDrawList()->AddCircleFilled({pos.x + dot_width / 2, pos.y + height / 2},
                                               3.5f, ImGui::GetColorU32(color));
    ImGui::Dummy({dot_width, height});
    ImGui::SameLine(0, dot_gap);
    ImGui::TextWrapped("%s", status);
}

bool next_action_button(const char* label) {
    const auto& style = ImGui::GetStyle();
    const float width = ImGui::CalcTextSize(label, nullptr, true).x + 2 * style.FramePadding.x;
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <= right) ImGui::SameLine();
    return ImGui::Button(label);
}

bool reset_weight_button() {
    const float size = ImGui::GetFrameHeight();
    ImGui::PushStyleColor(ImGuiCol_Button, {0, 0, 0, 0});
    const bool reset = ImGui::Button("##reset-vocabulary-weight", {size, size});
    ImGui::PopStyleColor();
    const auto min = ImGui::GetItemRectMin();
    const ImVec2 center{min.x + size / 2, min.y + size / 2};
    const auto color = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    auto* draw = ImGui::GetWindowDrawList();
    draw->PathArcToFast(center, 5, 7, 17);
    draw->PathStroke(color, ImDrawFlags_None, 1.5f);
    draw->AddLine({center.x - 4.5f, center.y - 5.5f}, {center.x - 4.5f, center.y - 2.5f}, color, 1.5f);
    draw->AddLine({center.x - 4.5f, center.y - 2.5f}, {center.x - 1.5f, center.y - 2.5f}, color, 1.5f);
    return reset;
}
} // namespace

const Json* Provider::selected_entry() const {
    for (const auto& entry : catalog_) {
        if (entry.at("id") == selected_id_ && entry.at("quant") == selected_quant_) return &entry;
    }
    return nullptr;
}

std::string Provider::compute_label(const std::string& id) const {
    if (id == "cpu") return "CPU";
    for (const auto& device : compute_devices_) if (device.at("id") == id) return device.at("label");
    if (id.compare(0, 6, "metal/") == 0) return tr("metal_unavailable");
    return tr("vulkan_unavailable");
}

void Provider::draw_model_heading() {
    const auto& active = broker_.settings().profile;
    const auto state = broker_.model_state();
    if (state == XSL_MODEL_READY) {
        const auto status = std::string(tr("model_loaded")) + " · " + model_label(active.id) + " · " + active.quant;
        status_heading(window_, tr("models"), status.c_str(), green_text);
    } else if (state == XSL_MODEL_LOADING) {
        status_heading(window_, tr("models"), tr("loading_model"), amber_text);
    } else {
        const auto* label = state == XSL_MODEL_UNLOADED ? tr("unloaded") : tr("model_unavailable");
        status_heading(window_, tr("models"), label, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    }
}

const char* Provider::engine_state_label() const {
    if (broker_.service_ready()) return tr("ready");
    if (manually_restarting_ && (engine_status_ == XSL_ENGINE_RESTARTING || engine_status_ == XSL_OK))
        return tr("engine_restarting");
    return status_label(broker_.ready() ? XSL_ENGINE_RESTARTING : engine_status_);
}

bool Provider::draw_engine_settings() {
    const bool ready = broker_.service_ready();
    const bool enabled = engine_mode_ != EngineMode::disabled;
    const bool suspended = engine_mode_ == EngineMode::suspended;
    const bool busy = engine_controls_busy();
    const bool wide = ImGui::GetContentRegionAvail().x >= 430;
    const auto color = !enabled || suspended ? ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled) :
        engine_failure_ ? ImVec4{0.93f, 0.58f, 0.59f, 1.f} : ready ? green_text : amber_text;
    std::string status = engine_state_label();
    if (ready) status += " · transcribe.cpp";
    status_heading(window_, tr("engine"), status.c_str(), color);
    if (enabled && engine_failure_) ImGui::TextWrapped("%s", tr(engine_failure_));

    ImGui::BeginDisabled(busy);
    ImGui::PushStyleColor(ImGuiCol_Button, enabled ? ImVec4{.17f, .36f, .25f, 1} : ImVec4{.42f, .20f, .22f, 1});
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, enabled ? ImVec4{.22f, .43f, .31f, 1} : ImVec4{.51f, .26f, .28f, 1});
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, enabled ? ImVec4{.25f, .48f, .34f, 1} : ImVec4{.58f, .30f, .32f, 1});
    const auto toggle = std::string(tr(enabled ? "engine_enabled" : "engine_disabled")) + "###engine-enabled";
    if (ImGui::Button(toggle.c_str()))
        change_engine_mode(enabled ? EngineMode::disabled : EngineMode::enabled);
    ImGui::PopStyleColor(3);
    ImGui::SetItemTooltip("%s", tr(enabled ? "disable_engine" : "enable_engine"));
    ImGui::BeginDisabled(!enabled);
    if (next_action_button(ui_label(suspended ? "resume_engine" : "suspend_engine")))
        change_engine_mode(suspended ? EngineMode::enabled : EngineMode::suspended);
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!enabled || suspended || engine_.transitioning() || broker_.busy());
    if (next_action_button(ui_label("restart_engine"))) {
        manually_restarting_ = true;
        restart_engine();
    }
    ImGui::EndDisabled();
    ImGui::BeginDisabled(!ready || busy);
    const bool show_threads = preferences_settings_.compute == "cpu";
    const bool columns = show_threads && wide &&
        ImGui::BeginTable("engine-compute", 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX);
    if (columns) ImGui::TableNextColumn();
    bool changed = draw_compute();
    if (show_threads) {
        if (columns) ImGui::TableNextColumn();
        ImGui::TextUnformatted(tr("cpu_threads"));
        ImGui::SetItemTooltip("%s", tr("cpu_threads_next_transcription"));
        char available[96];
        std::snprintf(available, sizeof(available), tr("cpu_threads_available"), unsigned(available_cpu_threads_));
        const float room = ImGui::GetContentRegionAvail().x;
        const float count_width = ImGui::CalcTextSize(available).x + ImGui::GetStyle().ItemSpacing.x;
        const bool inline_count = room >= count_width + 80.0f;
        ImGui::SetNextItemWidth(std::min(180.0f, room - (inline_count ? count_width : 0.0f)));
        const auto preview = std::to_string(preferences_settings_.cpu_threads);
        if (ImGui::BeginCombo("##cpu-threads", preview.c_str())) {
            for (int count = 1; count <= available_cpu_threads_; ++count) {
                if (ImGui::Selectable(std::to_string(count).c_str(), count == preferences_settings_.cpu_threads) &&
                    count != preferences_settings_.cpu_threads) {
                    preferences_settings_.cpu_threads = count;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("%s", tr("cpu_threads_next_transcription"));
        if (inline_count) ImGui::SameLine();
        ImGui::TextDisabled("%s", available);
    }
    if (columns) ImGui::EndTable();
    ImGui::EndDisabled();

    const auto& actual = broker_.actual_compute();
    const bool show_effective = broker_.cpu_fallback() ||
        (!actual.empty() && actual != compute_label(preferences_settings_.compute));
    if (broker_.model_state() == XSL_MODEL_READY && show_effective) {
        const char* device = broker_.cpu_fallback() ? tr("cpu_fallback") : actual.c_str();
        ImGui::TextWrapped("%s · %s", tr("effective_compute"), device);
    }
    const auto memory = engine_memory_fields();
    const auto spacing = ImGui::GetStyle().ItemSpacing.x;
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    for (size_t index = 0; index < memory.size(); ++index) {
        const auto& [label, value] = memory[index];
        const auto width = ImGui::CalcTextSize(label.c_str()).x + spacing + ImGui::CalcTextSize(value.c_str()).x;
        if (wide && index && ImGui::GetItemRectMax().x + 2 * spacing + width <= right) ImGui::SameLine(0, 2 * spacing);
        ImGui::BeginGroup();
        ImGui::TextDisabled("%s", label.c_str());
        ImGui::SameLine();
        ImGui::TextUnformatted(value.c_str());
        ImGui::EndGroup();
        const auto* hint = index == 0 ? "engine_ram_hint" :
            label == tr("engine_gpu_shared") ? "engine_gpu_shared_hint" :
            label == tr("engine_gpu_weights") ? "engine_gpu_weights_hint" : "engine_gpu_memory_hint";
        ImGui::SetItemTooltip("%s", tr(hint));
    }
    return changed;
}

void Provider::draw_settings() {
    if (!ImGui::BeginChild("settings-scroll", {}, ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground)) {
        ImGui::EndChild();
        return;
    }
    bool changed = false;
    if (ImGui::BeginChild("engine-settings", {}, settings_panel_flags)) changed = draw_engine_settings();
    ImGui::EndChild();
    if (ImGui::BeginChild("model", {}, settings_panel_flags)) changed |= draw_models();
    ImGui::EndChild();
    if (ImGui::BeginChild("models-folder", {}, settings_panel_flags)) draw_models_folder();
    ImGui::EndChild();
    if (ImGui::BeginChild("recognition", {}, settings_panel_flags)) changed |= draw_recognition_settings();
    ImGui::EndChild();
    if (ImGui::BeginChild("microphone-settings", {}, settings_panel_flags)) {
        window_.section_heading(tr("microphone"));
        ImGui::TextWrapped("%s", microphone_label().c_str());
        draw_microphone_button();
        ImGui::BeginDisabled(broker_.busy());
        changed |= ImGui::Checkbox(ui_label("prepare_microphone"), &preferences_settings_.prepare_microphone);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("prepare_microphone_hint"));
        changed |= ImGui::Checkbox(ui_label("microphone_monitoring"), &preferences_settings_.sidetone);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("monitoring_tooltip"));
        if (preferences_settings_.sidetone) {
            int gain = static_cast<int>(preferences_settings_.monitor_gain_percent);
            if (ImGui::SliderInt(ui_label("monitoring_volume"),
                                 &gain, 0, XSL_MAX_MONITOR_GAIN_PERCENT, "%d%%", ImGuiSliderFlags_AlwaysClamp)) {
                preferences_settings_.monitor_gain_percent = static_cast<uint32_t>(gain);
                changed = true;
            }
            const char* modes[] = {ui_label("standard"),
                                   ui_label("low_latency")};
            int selected = preferences_settings_.low_latency_monitoring ? 1 : 0;
            ImGui::TextUnformatted(tr("monitoring_mode"));
            ImGui::SetNextItemWidth(-1);
            if (ImGui::Combo("##monitoring-mode", &selected, modes, IM_ARRAYSIZE(modes))) {
                preferences_settings_.low_latency_monitoring = selected == 1;
                changed = true;
            }
        }
        ImGui::EndDisabled();
    }
    ImGui::EndChild();
    if (changed) commit_settings();
    if (ImGui::BeginChild("micro-indicator-settings", {}, settings_panel_flags)) draw_micro_settings();
    ImGui::EndChild();
    if (ImGui::BeginChild("interface-settings", {}, settings_panel_flags)) {
        window_.section_heading(tr("interface_language"));
        auto& locale = interface_locale();
        const auto& current = locale.preference();
        const char* preview = current == "auto" ? tr("follow_xplane") : locale.languages().at(current).c_str();
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##interface-language", preview)) {
            std::string next;
            if (ImGui::Selectable(ui_label("follow_xplane"), current == "auto")) next = "auto";
            for (const auto& [code, name] : locale.languages()) {
                const auto label = name + "###" + code;
                if (ImGui::Selectable(label.c_str(), current == code)) next = code;
            }
            ImGui::EndCombo();
            if (!next.empty() && next != current) {
                locale.select(next);
                XPLMSetMenuItemName(menu_, settings_item_, tr("settings"), 0);
                notify_diagnostic(XPLMFindPluginBySignature(diagnostic_signature));
                save_preferences();
            }
        }
    }
    ImGui::EndChild();
    ImGui::EndChild();
}

bool Provider::draw_models() {
    draw_model_heading();
    ImGui::BeginDisabled(!broker_.ready() || identify_ticket_);
    ImGui::TextUnformatted(tr("model"));
    ImGui::SetNextItemWidth(-1);
    if (ImGui::BeginCombo("##model", model_label(selected_id_))) {
        for (const auto& model : model_options) {
            auto quantization = default_quantization_for(model.id);
            if (quantization.empty()) continue;
            if (ImGui::Selectable(model.label, selected_id_ == model.id)) {
                selected_id_ = model.id;
                selected_quant_ = std::move(quantization);
                model_picker_edited_ = true;
            }
        }
        ImGui::EndCombo();
    }
    if (const auto* model = find_model_info(selected_id_)) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        const auto* artifact = selected_entry();
        const auto measured_ram = artifact ? artifact->find("peak_cpu_ram_mib") : Json::const_iterator{};
        if (artifact && measured_ram != artifact->end() && measured_ram->is_number_unsigned() && *measured_ram > 0) {
            const auto peak = measured_ram->get<uint64_t>();
            const char* level = peak < 600 ? "model_ram_light" : peak < 1000 ? "model_ram_medium" : "model_ram_heavy";
            ImGui::TextWrapped("%s · %s", tr(level), tr(model->description_key));
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip) && ImGui::BeginTooltip()) {
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 26 * ImGui::GetFontSize());
                ImGui::TextUnformatted(tr("model_ram_tooltip"));
                ImGui::PopTextWrapPos();
                ImGui::EndTooltip();
            }
        } else {
            ImGui::TextWrapped("%s", tr(model->description_key));
        }
        ImGui::PopStyleColor();
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(tr("quantization"));
    const bool label_hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip);
    ImGui::SameLine(0, 5);
    ImGui::TextDisabled("(?)");
    if ((label_hovered || ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip)) && ImGui::BeginTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 24 * ImGui::GetFontSize());
        ImGui::TextUnformatted(tr("quantization_tooltip"));
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    if (ImGui::GetContentRegionAvail().x >= 345) ImGui::SameLine();
    const auto quantizations = selected_id_ == fluid_mini_id ? std::vector<const char*>{"Q2_K/Q4_K"} :
        std::vector<const char*>{"Q4_K_M", "Q6_K", "Q8_0"};
    for (const char* quant : quantizations) {
        const bool available = std::any_of(catalog_.begin(), catalog_.end(), [&](const Json& entry) {
            return entry.at("id") == selected_id_ && entry.at("quant") == quant;
        });
        const bool selected = selected_quant_ == quant;
        if (selected) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        ImGui::BeginDisabled(!available);
        if (ImGui::Button(quant)) {
            selected_quant_ = quant;
            model_picker_edited_ = true;
        }
        ImGui::EndDisabled();
        if (selected) ImGui::PopStyleColor();
        if (quant != quantizations.back()) ImGui::SameLine();
    }
    ImGui::EndDisabled();
    const auto* artifact = selected_entry();
    const auto installed = candidate_path(false);
    const auto candidate = installed.empty() ? candidate_path() : installed;
    if (artifact) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%.1f %s · %s", artifact->at("bytes").get<double>() / 1000000.0,
            tr("mb"),
            installed.empty() ? tr("not_installed") :
                                tr("found_locally"));
        ImGui::PopStyleColor();
    }
    const auto& active = broker_.settings().profile;
    const bool repair = (broker_.model_state() == XSL_MODEL_MISSING || broker_.preload_deferred()) &&
        !candidate.empty() && candidate == active.path;
    const bool selection_changed = selected_id_ != active.id || selected_quant_ != active.quant ||
        (!candidate.empty() && candidate != active.path) || repair;
    if (selection_changed) {
        ImGui::BeginDisabled(!broker_.ready() || engine_controls_busy() || candidate.empty());
        ImGui::PushStyleColor(ImGuiCol_Button, primary_button);
        if (ImGui::Button(ui_label("use_this_model"))) identify(candidate, repair || model_error_);
        ImGui::PopStyleColor();
        ImGui::EndDisabled();
    }
    if (artifact && installed.empty() && !scan_ticket_) {
        if (selection_changed) ImGui::SameLine();
        ImGui::BeginDisabled(!broker_.ready() || download_ticket_ || browse_ticket_ || folder_change_);
        if (ImGui::Button(ui_label("download"))) {
            if (file_request(download_ticket_, {{"type", "download"}, {"path", folder_.u8string()}, {"entry", *artifact}},
                             30min)) {
                download_total_ = artifact->at("bytes").get<uint64_t>();
                downloaded_ = 0;
                download_state_.clear();
            } else download_state_ = "error";
        }
        ImGui::EndDisabled();
    }
    if (download_ticket_) {
        ImGui::ProgressBar(download_total_ ? float(double(downloaded_) / double(download_total_)) : 0.f);
        if (ImGui::Button(ui_label("cancel_transfer")))
            engine_.send({{"type", "cancel_file"}, {"ticket", download_ticket_.id}});
    } else if (download_state_ == "ok") {
        ImGui::TextUnformatted(tr("download_verified"));
    } else if (download_state_ == "cancelled") {
        ImGui::TextUnformatted(status_label(XSL_CANCELLED));
    } else if (download_state_ == "exists") {
        ImGui::TextWrapped("%s", tr("model_filename_conflict"));
    } else if (!download_state_.empty()) {
        ImGui::TextWrapped("%s", tr("could_not_install_the_download"));
    }
    if (catalog_error_) ImGui::TextWrapped("%s", tr("invalid_model_catalog"));
    if (model_error_) ImGui::TextWrapped("%s", status_label(XSL_MODEL_UNAVAILABLE));
    if (profile_recovered_) ImGui::TextWrapped("%s", tr("restored_the_last_working_model"));

    return draw_model_memory();
}

void Provider::draw_models_folder() {
    window_.section_heading(tr("models_folder"));
    const auto active_path = folder_.u8string();
    const bool unavailable = !broker_.ready() || browse_ticket_ || wav_ticket_ || scan_ticket_ || identify_ticket_;
    const bool downloading = bool(download_ticket_);
    ImGui::BeginDisabled(unavailable || downloading);
    ImGui::SetNextItemWidth(-1);
    window_.edit_text("##models-folder-path", tr("models_folder_path_hint"), folder_draft_);
    ImGui::EndDisabled();
    if (!active_path.empty() && folder_draft_ != active_path) {
        window_.include_glyphs(active_path);
        ImGui::TextWrapped("%s · %s", tr("active_models_folder"), active_path.c_str());
    }
    ImGui::BeginDisabled(unavailable);
    ImGui::BeginDisabled(downloading);
    ImGui::BeginDisabled(folder_draft_.empty() || folder_draft_ == active_path);
    if (ImGui::Button(ui_label("apply_models_folder"))) change_models_folder(folder_draft_, true);
    ImGui::EndDisabled();
#if defined(_WIN32) || defined(__APPLE__)
    if (next_action_button(ui_label("browse"))) {
        folder_picker_failed_ = !file_request(browse_ticket_, {{"type", "browse"}}, 10min);
    }
#endif
    ImGui::EndDisabled();
    if (next_action_button(ui_label("rescan"))) scan();
    ImGui::BeginDisabled(downloading);
    if (next_action_button(ui_label("default_models_folder"))) change_models_folder((root_ / "models").u8string(), false);
    ImGui::EndDisabled();
    ImGui::EndDisabled();
    if (scan_ticket_ || browse_ticket_)
        ImGui::TextDisabled("%s", tr("models_folder_pending"));
    if (scan_truncated_) ImGui::TextWrapped("%s", tr("model_scan_truncated"));
    if (scan_error_) ImGui::TextWrapped("%s", tr("could_not_scan_the_models_folder"));
    if (folder_picker_failed_) ImGui::TextWrapped("%s", tr("could_not_open_the_folder_picker"));
    if (broker_.ready() && !scan_ticket_ && !browse_ticket_ && !scan_error_ && !folder_picker_failed_ &&
        std::none_of(models_.begin(), models_.end(), [](const Json& model) { return usable_model(model); }))
        ImGui::TextWrapped("%s", tr("no_compatible_models_found"));
    const bool incompatible = std::any_of(models_.begin(), models_.end(), [](const Json& model) {
        return !usable_model(model);
    });
    if (incompatible && ImGui::TreeNode(ui_label("incompatible_files"))) {
        for (const auto& model : models_) {
            if (usable_model(model)) continue;
            const auto path = fs::u8path(model.at("path").get<std::string>()).filename().u8string();
            if (model.value("state", "") == "corrupt")
                ImGui::TextWrapped("%s · %s", path.c_str(), tr("corrupt_model_file"));
            else
                ImGui::TextWrapped("%s", path.c_str());
        }
        ImGui::TreePop();
    }
}

bool Provider::draw_recognition_settings() {
    window_.section_heading(tr("recognition"));
    ImGui::BeginDisabled(broker_.busy());
    bool changed = false;
    const auto& active = broker_.settings().profile;
    if (active.nemotron()) {
        const char* ids[] = {"auto", "en-US", "fr-FR", "es-ES"};
        const char* languages[] = {ui_label("auto"), "English", "Français", "Español"};
        int index = 0;
        for (int i = 1; i < 4; ++i) if (preferences_settings_.language == ids[i]) index = i;
        ImGui::TextUnformatted(tr("recognition_language"));
        ImGui::SetNextItemWidth(-1);
        if (ImGui::Combo("##recognition-language", &index, languages, 4)) {
            preferences_settings_.language = ids[index];
            changed = true;
        }
    }
    bool early = active.streaming() && preferences_settings_.early;
    if (active.streaming() && ImGui::Checkbox(ui_label("early_decoding"), &early)) {
        preferences_settings_.early = early;
        changed = true;
    }
    if (active.supports_beam()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(tr("decoding_paths"));
        ImGui::SetItemTooltip("%s", tr("decoding_paths_hint"));
        const auto button_width = ImGui::GetFrameHeight() + 6.f;
        const auto spacing = ImGui::GetStyle().ItemSpacing.x;
        const auto right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
        if (ImGui::GetItemRectMax().x + XSL_MAX_CANDIDATES * (spacing + button_width) <= right) ImGui::SameLine();
        for (int paths = 1; paths <= int(XSL_MAX_CANDIDATES); ++paths) {
            const bool selected = preferences_settings_.beam_width == paths;
            if (selected) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
            if (ImGui::Button(std::to_string(paths).c_str(), {button_width, 0}) && !selected) {
                preferences_settings_.beam_width = paths;
                changed = true;
            }
            ImGui::SetItemTooltip("%s", tr("decoding_paths_hint"));
            if (selected) ImGui::PopStyleColor();
            if (paths < int(XSL_MAX_CANDIDATES)) ImGui::SameLine();
        }
    }
    if (active.supports_vocabulary()) {
        bool enabled = preferences_settings_.vocabulary_enabled.value_or(!active.moonshine_small());
        ImGui::BeginDisabled(early);
        bool shown = enabled && !early;
        if (ImGui::Checkbox(ui_label("vocabulary_bias"), &shown)) {
            preferences_settings_.vocabulary_enabled = enabled = shown;
            changed = true;
        }
        if (active.supports_vocabulary_weight()) {
            ImGui::BeginDisabled(!enabled);
            const auto* label = tr("vocabulary_weight");
            const float spacing = ImGui::GetStyle().ItemSpacing.x;
            const float button_width = ImGui::GetFrameHeight();
            const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
            if (ImGui::GetItemRectMax().x + ImGui::CalcTextSize(label).x + 3 * spacing + button_width + 120 <= right)
                ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(label);
            ImGui::SetItemTooltip("%s", tr("vocabulary_weight_help"));
            ImGui::SameLine();
            float weight = preferences_settings_.vocabulary_weight < 0.0f ? (active.moonshine_small() ? 2.0f : 3.0f) :
                preferences_settings_.vocabulary_weight;
            ImGui::SetNextItemWidth(-(button_width + spacing));
            if (ImGui::SliderFloat("##vocabulary-weight", &weight, 0.0f, 4.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp)) {
                preferences_settings_.vocabulary_weight = weight;
                changed = true;
            }
            ImGui::SetItemTooltip("%s", tr("vocabulary_weight_help"));
            ImGui::SameLine();
            ImGui::BeginDisabled(preferences_settings_.vocabulary_weight < 0.0f);
            if (reset_weight_button()) {
                preferences_settings_.vocabulary_weight = -1.0f;
                changed = true;
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("%s", tr("reset_vocabulary_weight"));
            ImGui::EndDisabled();
            ImGui::EndDisabled();
        }
        ImGui::EndDisabled();
    }
    if (early) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", tr("vocabulary_requires_decoding_after_release"));
        ImGui::PopStyleColor();
    }

    ImGui::EndDisabled();
    return changed;
}

bool Provider::draw_compute() {
    bool changed = false;
    ImGui::TextUnformatted(tr("compute_device"));
    const auto compute = compute_label(preferences_settings_.compute);
    ImGui::SetNextItemWidth(-1);
    ImGui::BeginDisabled(!broker_.ready() || (compute_devices_.empty() && preferences_settings_.compute == "cpu"));
    if (ImGui::BeginCombo("##compute", compute.c_str())) {
        if (ImGui::Selectable("CPU", preferences_settings_.compute == "cpu")) {
            preferences_settings_.compute = "cpu";
            changed = true;
        }
        for (const auto& device : compute_devices_) {
            const auto id = device.at("id").get<std::string>();
            const auto label = device.at("label").get<std::string>();
            ImGui::PushID(id.c_str());
            if (ImGui::Selectable(label.c_str(), preferences_settings_.compute == id)) {
                preferences_settings_.compute = id;
                changed = true;
            }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    return changed;
}

bool Provider::draw_model_memory() {
    ImGui::BeginDisabled(!broker_.ready() || broker_.busy());
    bool changed = false;
    int load = int(preferences_settings_.load), unload = int(preferences_settings_.unload);
    const char* loads[] = {
        ui_label("on_first_use"),
        ui_label("on_activation")
    };
    const char* unloads[] = {
        ui_label("after_each_use"),
        ui_label("on_deactivation"),
        ui_label("after_inactivity")
    };
    const float room = ImGui::GetContentRegionAvail().x;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const bool two_columns = room >= 430;
    const float combo_width = (room - gap) / 2;
    const float second_column = ImGui::GetCursorPosX() + combo_width + gap;
    const char* unload_label = tr("unload_model");
    ImGui::TextUnformatted(tr("load_model"));
    if (two_columns) {
        ImGui::SameLine(second_column);
        ImGui::TextUnformatted(unload_label);
    }
    ImGui::SetNextItemWidth(two_columns ? combo_width : -1);
    changed |= ImGui::Combo("##load", &load, loads, 2);
    if (two_columns) ImGui::SameLine(second_column);
    else ImGui::TextUnformatted(unload_label);
    ImGui::SetNextItemWidth(-1);
    changed |= ImGui::Combo("##unload", &unload, unloads, 3);
    preferences_settings_.load = static_cast<LoadPolicy>(load);
    preferences_settings_.unload = static_cast<UnloadPolicy>(unload);
    if (preferences_settings_.unload == UnloadPolicy::after_idle) {
        ImGui::TextUnformatted(tr("idle_time_min"));
        ImGui::SetNextItemWidth(-1);
        ImGui::SliderInt("##idle-minutes", &idle_minutes_draft_, 1, 60);
        if (ImGui::IsItemDeactivatedAfterEdit() && preferences_settings_.idle_minutes != idle_minutes_draft_) {
            preferences_settings_.idle_minutes = idle_minutes_draft_;
            changed = true;
        }
    } else {
        idle_minutes_draft_ = preferences_settings_.idle_minutes;
    }
    ImGui::EndDisabled();
    return changed;
}

} // namespace xsl
