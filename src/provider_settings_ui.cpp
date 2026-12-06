#include "provider.hpp"
#include "localization.hpp"

#include <XPLMUtilities.h>
#include <algorithm>
#include <cstdio>
#include <iterator>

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

bool blue_tree_node(const char* key, ImGuiTreeNodeFlags flags = ImGuiTreeNodeFlags_None) {
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_Text, blue_text);
    const bool open = ImGui::TreeNodeEx(ui_label(key), flags);
    ImGui::PopStyleColor(3);
    return open;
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
        const auto status = std::string(tr("model_loaded")) + " · " + model_label(active.id) + " " + active.quant;
        status_heading(window_, tr("models"), status.c_str(), green_text);
    } else if (state == XSL_MODEL_LOADING) {
        status_heading(window_, tr("models"), tr("loading_model"), amber_text);
    } else {
        const auto* label = state == XSL_MODEL_UNLOADED ? tr("unloaded") : tr("model_unavailable");
        const auto color = model_error_ ? red_text : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled);
        status_heading(window_, tr("models"), label, color);
    }
}

const char* Provider::engine_state_label() const {
    if (broker_.service_ready()) return tr("ready");
    if (broker_.ready()) return tr("engine_preparing");
    if (engine_status_ == XSL_ENGINE_RESTARTING && (manually_restarting_ || engine_failure_))
        return tr("engine_restarting");
    return status_label(engine_status_);
}

bool Provider::draw_engine_settings() {
    const bool ready = broker_.service_ready();
    const bool enabled = engine_mode_ != EngineMode::disabled;
    const bool suspended = engine_mode_ == EngineMode::suspended;
    const bool busy = engine_controls_busy();
    const bool wide = ImGui::GetContentRegionAvail().x >= paired_fields_min_width;
    const auto color = !enabled || suspended ? ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled) :
        engine_failure_ ? red_text : ready ? green_text : amber_text;
    std::string status = engine_state_label();
    if (ready) status += " · transcribe.cpp";
    status_heading(window_, tr("engine"), status.c_str(), color);
    if (enabled && engine_failure_) wrapped_text(TextTone::error, tr(engine_failure_));

    ImGui::BeginDisabled(busy);
    ImGui::PushStyleColor(ImGuiCol_Button, enabled ? ImVec4{.42f, .20f, .22f, 1} : ImVec4{.17f, .36f, .25f, 1});
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, enabled ? ImVec4{.51f, .26f, .28f, 1} : ImVec4{.22f, .43f, .31f, 1});
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, enabled ? ImVec4{.58f, .30f, .32f, 1} : ImVec4{.25f, .48f, .34f, 1});
    const auto toggle = std::string(tr(enabled ? "disable_engine" : "enable_engine")) + "###engine-enabled";
    if (ImGui::Button(toggle.c_str()))
        change_engine_mode(enabled ? EngineMode::disabled : EngineMode::enabled);
    ImGui::PopStyleColor(3);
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
    const bool columns = show_threads && begin_paired_fields("engine-compute");
    if (columns) ImGui::TableNextColumn();
    settings_label("compute_device", "compute_device_help");
    if (columns) {
        ImGui::TableNextColumn();
        settings_label("cpu_threads", "cpu_threads_next_transcription");
        ImGui::TableNextColumn();
    }
    bool changed = draw_compute();
    if (show_threads) {
        if (columns) ImGui::TableNextColumn();
        else settings_label("cpu_threads", "cpu_threads_next_transcription");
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
        if (inline_count) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
        }
        ImGui::TextDisabled("%s", available);
    }
    const auto& profile = broker_.settings().profile;
    const bool show_cpu_memory = show_threads && profile.supported();
    if (show_cpu_memory) {
        if (columns) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            const auto row_spacing = ImGui::GetStyle().ItemSpacing.y;
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + row_spacing - control_label_gap);
        }
        const bool compatible = profile.supports_reduced_cpu_memory();
        settings_label("cpu_memory", compatible ? "cpu_memory_help" : "cpu_memory_unsupported");
        auto& reduce = preferences_settings_.reduce_cpu_memory;
        const char* const modes[] = {"cpu_memory_speed", "cpu_memory_reduced"};
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        ImGui::BeginDisabled(!compatible);
        if (ImGui::BeginCombo("##cpu-memory", tr(modes[reduce]))) {
            for (int mode = 0; mode < 2; ++mode) {
                if (ImGui::Selectable(tr(modes[mode]), mode == reduce) && mode != reduce) {
                    reduce = mode != 0;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
    }
    if (columns) end_paired_fields();
    ImGui::EndDisabled();

    const auto& actual = broker_.actual_compute();
    const bool fallback = broker_.cpu_fallback();
    const bool show_effective = fallback ||
        (!actual.empty() && actual != compute_label(preferences_settings_.compute));
    if (broker_.model_state() == XSL_MODEL_READY && show_effective) {
        const auto text = std::string(tr("effective_compute")) + " · " + (fallback ? tr("cpu_fallback") : actual.c_str());
        wrapped_text(fallback ? TextTone::warning : TextTone::muted, text.c_str());
    }
    const auto memory = engine_memory_fields();
    const auto spacing = ImGui::GetStyle().ItemSpacing.x;
    const float right = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    for (size_t index = 0; index < memory.size(); ++index) {
        const auto& label = memory[index].label;
        const auto& value = memory[index].value;
        const auto width = ImGui::CalcTextSize(label.c_str()).x + spacing + ImGui::CalcTextSize(value.c_str()).x;
        if (wide && index && ImGui::GetItemRectMax().x + 2 * spacing + width <= right) ImGui::SameLine(0, 2 * spacing);
        ImGui::BeginGroup();
        const auto* hint = index == 0 ? "engine_ram_hint" :
            label == tr("engine_gpu_shared") ? "engine_gpu_shared_hint" :
            label == tr("engine_gpu_weights") ? "engine_gpu_weights_hint" : "engine_gpu_memory_hint";
        ImGui::TextDisabled("%s", label.c_str());
        setting_tooltip(hint);
        ImGui::SameLine();
        ImGui::TextUnformatted(value.c_str());
        ImGui::EndGroup();
    }
    return changed;
}

void Provider::draw_settings() {
    bool changed = false;
    if (ImGui::BeginChild("engine-settings", {}, settings_panel_flags)) changed = draw_engine_settings();
    ImGui::EndChild();
    if (ImGui::BeginChild("model", {}, settings_panel_flags)) changed |= draw_models();
    ImGui::EndChild();
    if (ImGui::BeginChild("models-folder", {}, settings_panel_flags)) draw_models_folder();
    ImGui::EndChild();
    if (ImGui::BeginChild("recognition", {}, settings_panel_flags)) changed |= draw_recognition_settings();
    ImGui::EndChild();
    if (changed) commit_settings();
    if (ImGui::BeginChild("interface-settings", {}, settings_panel_flags)) {
        window_.section_heading(tr("interface_language"), true);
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
}

bool Provider::draw_models() {
    draw_model_heading();
    ImGui::BeginDisabled(!broker_.ready() || identify_ticket_);
    const bool paired = begin_paired_fields("model-selection");
    if (paired) ImGui::TableNextColumn();
    settings_label("model", "model_selection_help");
    if (paired) {
        ImGui::TableNextColumn();
        settings_label("quantization", "quantization_tooltip");
        ImGui::TableNextColumn();
    }
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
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
    if (paired) ImGui::TableNextColumn();
    else settings_label("quantization", "quantization_tooltip");
    const auto quantizations = selected_id_ == fluid_mini_id ? std::vector<const char*>{"Q2_K/Q4_K"} :
        std::vector<const char*>{selected_id_ == fluid_pro_id ? "Q4_K" : "Q4_K_M", "Q6_K", "Q8_0"};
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
    if (paired) end_paired_fields();
    ImGui::EndDisabled();
    const auto* artifact = selected_entry();
    const auto [installed, previous] = candidate_paths();
    const auto& candidate = installed.empty() ? previous : installed;
    if (const auto* model = find_model_info(selected_id_))
        draw_model_details(*model, artifact, !installed.empty());
    if (artifact && !previous.empty()) {
        char size[32];
        std::snprintf(size, sizeof(size), "%.0f", artifact->at("previous").at("bytes").get<double>() / 1000000.0);
        const auto note = std::string(size) + " " + tr("mb") + " · " + tr("previous_model_found_locally");
        wrapped_text(TextTone::muted, note.c_str());
    }
    const auto& active = broker_.settings().profile;
    const bool repair = (broker_.model_state() == XSL_MODEL_MISSING || broker_.preload_deferred()) &&
        !candidate.empty() && candidate == active.path;
    const bool selection_changed = selected_id_ != active.id || selected_quant_ != active.quant ||
        (!candidate.empty() && candidate != active.path) || repair;
    if (selection_changed) {
        ImGui::BeginDisabled(!broker_.ready() || engine_controls_busy() || candidate.empty() || models_folder_unavailable_);
        ImGui::PushStyleColor(ImGuiCol_Button, primary_button);
        if (ImGui::Button(ui_label("use_this_model"))) identify(candidate, repair || model_error_);
        ImGui::PopStyleColor();
        ImGui::EndDisabled();
    }
    if (artifact && installed.empty() && !scan_ticket_) {
        if (selection_changed) ImGui::SameLine();
        ImGui::BeginDisabled(!broker_.ready() || download_ticket_ || browse_ticket_ || folder_change_ || models_folder_unavailable_);
        if (ImGui::Button(ui_label("download"))) {
            if (file_request(download_ticket_, {{"type", "download"}, {"path", folder_.u8string()}, {"entry", *artifact}},
                             download_inactivity_limit)) {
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
    } else if (download_state_ == "cancelled") {
        wrapped_text(TextTone::muted, status_label(XSL_CANCELLED));
    } else if (download_state_ == "exists") {
        wrapped_text(TextTone::error, tr("model_filename_conflict"));
    } else if (!download_state_.empty()) {
        wrapped_text(TextTone::error, tr("could_not_install_the_download"));
    }
    if (catalog_error_) wrapped_text(TextTone::error, tr("invalid_model_catalog"));
    if (model_error_) wrapped_text(TextTone::error, status_label(XSL_MODEL_UNAVAILABLE));
    if (profile_recovered_) wrapped_text(TextTone::warning, tr("restored_the_last_working_model"));

    return draw_model_memory();
}

void Provider::draw_model_details(const ModelInfo& model, const Json* artifact, bool installed) {
    const char* language = model.english_only ? "model_language_english" :
        selected_id_ == gigaam_v4_id ? "model_language_english_russian" : "model_language_multilingual";
    std::string summary = tr(language);
    bool has_resource_class = false;
    if (artifact) {
        const auto measured_ram = artifact->find("peak_cpu_ram_mib");
        if (measured_ram != artifact->end() && measured_ram->is_number_unsigned() && *measured_ram > 0) {
            const auto peak = measured_ram->get<uint64_t>();
            const char* level = peak < 300 ? "model_ram_very_light" :
                peak < 600 ? "model_ram_light" : peak < 1000 ? "model_ram_medium" : "model_ram_heavy";
            summary += std::string(" · ") + tr(level);
            has_resource_class = true;
        }
        char size[32];
        std::snprintf(size, sizeof(size), "%.0f", artifact->at("bytes").get<double>() / 1000000.0);
        summary += std::string(" · ") + size + " " + tr("mb") + " · " + tr(installed ? "found_locally" : "not_installed");
    }

    const float room = ImGui::GetContentRegionAvail().x;
    const float right = ImGui::GetCursorPosX() + room;
    const float details_width = ImGui::GetTreeNodeToLabelSpacing() + ImGui::CalcTextSize(tr("model_details")).x;
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    wrapped_text(TextTone::muted, summary.c_str());
    if (has_resource_class) setting_tooltip("model_ram_tooltip");
    if (ImGui::GetItemRectSize().x + spacing + details_width <= room) ImGui::SameLine(right - details_width);
    if (blue_tree_node("model_details", ImGuiTreeNodeFlags_NoTreePushOnOpen)) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_FrameBg));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {12.f, 10.f});
        if (ImGui::BeginChild("model-description", {}, settings_panel_flags)) {
            const auto* label = tr("model_decoder_head");
            const float head_width = ImGui::CalcTextSize(label).x + control_label_gap +
                ImGui::CalcTextSize(model.decoder_head).x;
            const bool head_fits = head_width <= ImGui::GetContentRegionAvail().x;
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {control_label_gap, 6.f});
            wrapped_text(TextTone::muted, label);
            if (head_fits) ImGui::SameLine(0.f, control_label_gap);
            wrapped_text(TextTone::normal, model.decoder_head);
            wrapped_text(TextTone::muted, tr(model.description_key));
            ImGui::PopStyleVar();
        }
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }
}

void Provider::draw_models_folder() {
    window_.section_heading(tr("models_folder"), true);
    const auto active_path = folder_.u8string();
    const bool unavailable = !broker_.ready() || browse_ticket_ || wav_ticket_ || scan_ticket_ || identify_ticket_;
    const bool downloading = bool(download_ticket_);
    ImGui::BeginDisabled(unavailable || downloading);
    ImGui::SetNextItemWidth(-1);
    window_.edit_text("##models-folder-path", tr("models_folder_path_hint"), folder_draft_);
    ImGui::EndDisabled();
    if (!active_path.empty() && folder_draft_ != active_path) {
        window_.include_glyphs(active_path);
        const auto text = std::string(tr("active_models_folder")) + " · " + active_path;
        wrapped_text(TextTone::muted, text.c_str());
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
    if (scan_truncated_) wrapped_text(TextTone::warning, tr("model_scan_truncated"));
    if (scan_error_) wrapped_text(TextTone::error, tr("could_not_scan_the_models_folder"));
    if (folder_picker_failed_) wrapped_text(TextTone::error, tr("could_not_open_the_folder_picker"));
    if (broker_.ready() && !scan_ticket_ && !browse_ticket_ && !scan_error_ && !folder_picker_failed_ &&
        std::none_of(models_.begin(), models_.end(), [](const Json& model) { return usable_model(model); }))
        wrapped_text(TextTone::muted, tr("no_compatible_models_found"));
    const bool incompatible = std::any_of(models_.begin(), models_.end(), [](const Json& model) {
        return !usable_model(model);
    });
    if (!incompatible) return;
    if (!blue_tree_node("incompatible_files")) return;
    for (const auto& model : models_) {
        if (usable_model(model)) continue;
        const auto path = fs::u8path(model.at("path").get<std::string>()).filename().u8string();
        if (model.value("state", "") == "corrupt") {
            const auto text = path + " · " + tr("corrupt_model_file");
            wrapped_text(TextTone::error, text.c_str());
        } else {
            wrapped_text(TextTone::muted, path.c_str());
        }
    }
    ImGui::TreePop();
}

bool Provider::draw_recognition_settings() {
    window_.section_heading(tr("recognition"));
    ImGui::BeginDisabled(broker_.busy());
    bool changed = false;
    const auto& active = broker_.settings().profile;
    const bool alphabet_preference = active.id == gigaam_v4_id;
    if (alphabet_preference || active.nemotron() || active.gigaam_multilingual_v2()) {
        const bool paired = begin_paired_fields("recognition-language-field");
        if (paired) ImGui::TableNextColumn();
        settings_label("recognition_language", alphabet_preference ? "alphabet_preference_hint" : nullptr);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        if (alphabet_preference) {
            const char* modes[] = {tr("alphabet_auto"), tr("alphabet_prefer_english")};
            int mode = preferences_settings_.gigaam_prefer_english ? 1 : 0;
            if (ImGui::Combo("##alphabet-preference", &mode, modes, IM_ARRAYSIZE(modes))) {
                preferences_settings_.gigaam_prefer_english = mode == 1;
                changed = true;
            }
        } else {
            const char* nemotron_ids[] = {"auto", "en-US", "fr-FR", "es-ES"};
            const char* gigaam_ids[] = {"auto", "en", "fr", "es"};
            const auto* ids = active.nemotron() ? nemotron_ids : gigaam_ids;
            auto& language = active.nemotron() ? preferences_settings_.language : preferences_settings_.gigaam_language;
            const char* languages[] = {ui_label("auto"), "English", "Français", "Español"};
            int index = 0;
            for (int i = 1; i < IM_ARRAYSIZE(languages); ++i) if (language == ids[i]) index = i;
            if (ImGui::Combo("##recognition-language", &index, languages, IM_ARRAYSIZE(languages))) {
                language = ids[index];
                changed = true;
            }
        }
        if (paired) end_paired_fields();
    }
    bool early = active.streaming() && preferences_settings_.early;
    if (active.streaming()) {
        const char* modes[] = {tr("early_decoding_disabled"), tr("early_decoding_enabled")};
        int mode = early ? 1 : 0;
        const bool paired = begin_paired_fields("streaming-controls");
        if (paired) ImGui::TableNextColumn();
        settings_label("early_decoding");
        if (paired) {
            ImGui::TableNextColumn();
            settings_label("stream_block_duration", "stream_block_duration_hint");
            ImGui::TableNextColumn();
        }
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        if (ImGui::Combo("##early-decoding", &mode, modes, IM_ARRAYSIZE(modes))) {
            preferences_settings_.early = early = mode == 1;
            changed = true;
        }
        if (paired) ImGui::TableNextColumn();
        else settings_label("stream_block_duration", "stream_block_duration_hint");

        const bool nemotron = active.nemotron();
        const auto mask = broker_.nemotron_chunk_mask().value_or(nemotron_catalog_contexts);
        const auto supports_context = [&](int ms) {
            return nemotron ? nemotron_supports_chunk(ms, mask) : gigaam_supports_context(ms);
        };
        const auto saved = preferences_settings_.stream_profiles_ms.find(active.id);
        const int default_context = nemotron ? 0 : gigaam_default_context_ms;
        const int chosen = saved != preferences_settings_.stream_profiles_ms.end() && supports_context(saved->second)
            ? saved->second : default_context;
        const auto duration_label = [](int ms) {
            char text[48];
            std::snprintf(text, sizeof(text), tr("stream_duration_ms"), static_cast<unsigned>(ms));
            return std::string(text);
        };
        const auto preview = chosen ? duration_label(chosen) : std::string(tr("stream_model_default"));
        ImGui::BeginDisabled(!early);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        if (ImGui::BeginCombo("##stream-profile", preview.c_str())) {
            if (nemotron && ImGui::Selectable(tr("stream_model_default"), chosen == 0) && chosen != 0) {
                preferences_settings_.stream_profiles_ms.erase(active.id);
                changed = true;
            }
            const auto count = nemotron ? nemotron_context_count : std::size(gigaam_contexts_ms);
            for (size_t i = 0; i < count; ++i) {
                const int ms = nemotron ? (static_cast<int>(i) + 1) * nemotron_frame_ms : gigaam_contexts_ms[i];
                if (!supports_context(ms)) continue;
                const auto label = duration_label(ms);
                if (ImGui::Selectable(label.c_str(), ms == chosen) && ms != chosen) {
                    preferences_settings_.stream_profiles_ms[active.id] = ms;
                    changed = true;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (paired) end_paired_fields();
    }
    if (active.supports_beam()) {
        settings_label("decoding_paths", early ? "decoding_paths_stream_hint" : "decoding_paths_hint");
        ImGui::BeginDisabled(early);
        const auto button_width = ImGui::GetFrameHeight() + 6.f;
        for (int paths = 1; paths <= int(XSL_MAX_CANDIDATES); ++paths) {
            const bool selected = (early ? 1 : preferences_settings_.beam_width) == paths;
            if (selected) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
            if (ImGui::Button(std::to_string(paths).c_str(), {button_width, 0}) && !selected) {
                preferences_settings_.beam_width = paths;
                changed = true;
            }
            if (selected) ImGui::PopStyleColor();
            if (paths < int(XSL_MAX_CANDIDATES)) ImGui::SameLine();
        }
        ImGui::EndDisabled();
    }
    if (active.supports_vocabulary()) {
        bool enabled = preferences_settings_.vocabulary_enabled;
        const bool has_weight = active.supports_vocabulary_weight();
        const auto& style = ImGui::GetStyle();
        const auto spacing = style.ItemSpacing.x;
        const auto room = ImGui::GetContentRegionAvail().x;
        const auto column_width = (room - paired_fields_gap) * .5f;
        const auto* reset = has_weight ? ui_label("restore_default_weight") : nullptr;
        const float button_width = reset ? ImGui::CalcTextSize(reset, nullptr, true).x + 2 * style.FramePadding.x : 0.f;
        constexpr float min_slider_width = 88.f;
        const bool columns = has_weight &&
            column_width >= min_slider_width + button_width + spacing &&
            column_width >= ImGui::CalcTextSize(tr("vocabulary_bias")).x;
        const auto mode_width = has_weight ? room : std::min(120.f, room);
        const char* modes[] = {tr("vocabulary_bias_enabled"), tr("vocabulary_bias_disabled")};
        int mode = enabled ? 0 : 1;
        const bool paired = columns && begin_paired_fields("vocabulary-controls");
        if (paired) ImGui::TableNextColumn();
        settings_label("vocabulary_bias", "vocabulary_bias_help");
        if (paired) {
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!enabled);
            settings_label("vocabulary_weight", "vocabulary_weight_help");
            ImGui::EndDisabled();
            ImGui::TableNextColumn();
        }
        ImGui::SetNextItemWidth(has_weight ? ImGui::GetContentRegionAvail().x : mode_width);
        if (ImGui::Combo("##vocabulary-bias", &mode, modes, IM_ARRAYSIZE(modes))) {
            preferences_settings_.vocabulary_enabled = enabled = mode == 0;
            changed = true;
        }
        if (has_weight) {
            if (paired) ImGui::TableNextColumn();
            ImGui::BeginDisabled(!enabled);
            if (!paired) settings_label("vocabulary_weight", "vocabulary_weight_help");
            float weight = preferences_settings_.vocabulary_weight < 0.0f ? 3.0f :
                preferences_settings_.vocabulary_weight;
            const auto reserved = button_width + spacing;
            ImGui::SetNextItemWidth(-reserved);
            if (ImGui::SliderFloat("##vocabulary-weight", &weight, 0.0f, 4.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp)) {
                preferences_settings_.vocabulary_weight = weight;
                changed = true;
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(preferences_settings_.vocabulary_weight < 0.0f);
            if (ImGui::Button(reset)) {
                preferences_settings_.vocabulary_weight = -1.0f;
                changed = true;
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("%s", tr("reset_vocabulary_weight"));
            ImGui::EndDisabled();
            ImGui::EndDisabled();
        }
        if (paired) end_paired_fields();
    }

    ImGui::EndDisabled();
    return changed;
}

bool Provider::draw_compute() {
    bool changed = false;
    const auto compute = compute_label(preferences_settings_.compute);
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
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
    const bool two_columns = begin_paired_fields("model-memory");
    if (two_columns) ImGui::TableNextColumn();
    settings_label("load_model");
    if (two_columns) {
        ImGui::TableNextColumn();
        settings_label("unload_model");
        ImGui::TableNextColumn();
    }
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    changed |= ImGui::Combo("##load", &load, loads, 2);
    if (two_columns) ImGui::TableNextColumn();
    else settings_label("unload_model");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    changed |= ImGui::Combo("##unload", &unload, unloads, 3);
    if (two_columns) end_paired_fields();
    preferences_settings_.load = static_cast<LoadPolicy>(load);
    preferences_settings_.unload = static_cast<UnloadPolicy>(unload);
    if (preferences_settings_.unload == UnloadPolicy::after_idle) {
        settings_label("idle_time_min");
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
