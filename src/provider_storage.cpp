#include "provider.hpp"

#include "localization.hpp"
#include "model_catalog.hpp"

#include <algorithm>
#include <fstream>

namespace xsl {
namespace {
Json json_file(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return file ? Json::parse(file, nullptr, false) : Json();
}

template<class T>
T preference(const Json& source, const char* key, T fallback) {
    try {
        return source.value(key, fallback);
    } catch (const Json::exception&) {
        return fallback;
    }
}

bool valid_digest(std::string_view digest) {
    return digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
} // namespace

bool Provider::string_fields(const Json& value, std::initializer_list<const char*> fields) {
    return value.is_object() && std::all_of(fields.begin(), fields.end(), [&](const char* key) {
        const auto field = value.find(key);
        return field != value.end() && field->is_string();
    });
}

bool Provider::valid_catalog_entry(const Json& entry) {
    if (!string_fields(entry, {"id", "quant", "revision", "file", "sha256"}) ||
        !entry.contains("bytes") || !entry["bytes"].is_number_unsigned() || entry["bytes"] == 0 ||
        !entry.contains("urls") || !entry["urls"].is_array() || entry["urls"].empty()) return false;
    if (const auto preferred = entry.find("preferred"); preferred != entry.end() && !preferred->is_boolean())
        return false;
    if (const auto previous = entry.find("previous"); previous != entry.end() &&
        (entry["id"] != fluid_pro_id || !string_fields(*previous, {"revision", "sha256"}) ||
         !previous->contains("bytes") || !previous->at("bytes").is_number_unsigned() ||
         previous->at("bytes") == 0 || previous->at("bytes") == entry["bytes"] ||
         !valid_digest(previous->at("sha256").get_ref<const std::string&>()))) return false;
    const Profile profile{entry.at("id"), {}, {}, {}, {}};
    return profile.supported() && valid_digest(entry["sha256"].get_ref<const std::string&>()) &&
        std::all_of(entry["urls"].begin(), entry["urls"].end(), [](const Json& url) {
            return url.is_string() && url.get_ref<const std::string&>().rfind("https://", 0) == 0;
        });
}

Profile Provider::decode_profile(const Json& value) {
    if (!string_fields(value, {"id", "quant", "revision", "path", "sha256"}) ||
        !valid_digest(value["sha256"].get_ref<const std::string&>())) return {};
    Profile profile{value["id"], value["quant"], value["revision"], value["path"], value["sha256"]};
    return profile.supported() ? profile : Profile{};
}

void Provider::load_catalog() {
    catalog_ = json_file(root_ / "catalog.json");
    catalog_error_ = !catalog_.is_array() || catalog_.empty() ||
        !std::all_of(catalog_.begin(), catalog_.end(), valid_catalog_entry);
    if (catalog_error_) catalog_ = Json::parse(built_in_model_catalog);
}

std::string Provider::default_quantization_for(const std::string& model) const {
    std::string fallback;
    for (const auto& entry : catalog_) {
        if (entry.at("id") != model) continue;
        const auto quantization = entry.at("quant").get<std::string>();
        if (entry.value("preferred", false)) return quantization;
        if (fallback.empty() || quantization == "Q6_K" || (quantization == "Q8_0" && fallback != "Q6_K"))
            fallback = quantization;
    }
    return fallback;
}

void Provider::load_preferences() {
    folder_ = root_ / "models";
    selected_quant_ = default_quantization_for(selected_id_);
    preferences_settings_.profile = {selected_id_, selected_quant_, {}, {}, {}};
    const auto saved = json_file(preferences_);
    if (!saved.is_object()) return;
    folder_ = fs::u8path(preference(saved, "folder", folder_.u8string()));
    const auto model = preference(saved, "id", selected_id_);
    const Profile preferred{model, preference(saved, "quant", default_quantization_for(model)), {},
                            preference(saved, "path", std::string("")), {}};
    if (preferred.supported()) {
        selected_id_ = preferred.id;
        selected_quant_ = preferred.quant;
        preferences_settings_.profile = preferred;
    }
    const auto last_good = decode_profile(preference(saved, "last_good", Json{}));
    broker_.restore_last_good(last_good);
    last_queued_good_ = last_good;
    preferences_settings_.microphone = preference(saved, "microphone", std::string(""));
    preferences_settings_.compute = preference(saved, "compute", std::string("cpu"));
    if (preferences_settings_.compute.compare(0, 7, "vulkan/") != 0 && preferences_settings_.compute.compare(0, 6, "metal/") != 0)
        preferences_settings_.compute = "cpu";
    preferences_settings_.language = preference(saved, "language", std::string("auto"));
    if (preferences_settings_.language != "en-US" && preferences_settings_.language != "fr-FR" && preferences_settings_.language != "es-ES")
        preferences_settings_.language = "auto";
    preferences_settings_.gigaam_language = preference(saved, "gigaam_language", std::string("auto"));
    const auto& gigaam_language = preferences_settings_.gigaam_language;
    if (gigaam_language != "en" && gigaam_language != "fr" && gigaam_language != "es")
        preferences_settings_.gigaam_language = "auto";
    preferences_settings_.early = preference(saved, "early", false);
    preferences_settings_.gigaam_prefer_english = preference(saved, "gigaam_prefer_english", false);
    preferences_settings_.stream_profiles_ms = preference(saved, "stream_profiles_ms", std::map<std::string, int>{});
    preferences_settings_.reduce_cpu_memory = preference(saved, "reduce_cpu_memory", false);
    preferences_settings_.beam_width = std::clamp(preference(saved, "beam_width", 1), 1, int(XSL_MAX_CANDIDATES));
    preferences_settings_.vocabulary_enabled = preference(saved, "vocabulary_enabled", true);
    preferences_settings_.vocabulary_weight = std::clamp(preference(saved, "vocabulary_weight", -1.0f), -1.0f, 4.0f);
    preferences_settings_.prepare_microphone = preference(saved, "prepare_microphone", false);
    show_micro_indicator_ = preference(saved, "show_micro_indicator", false);
    show_micro_requester_ = preference(saved, "show_micro_requester", false);
    micro_opacity_ = std::clamp(preference(saved, "micro_opacity", 65), 0, 100);
    micro_border_opacity_ = std::clamp(preference(saved, "micro_border_opacity", 50), 0, 100);
    micro_bounds_ = preference(saved, "micro_bounds", Window::Bounds{});
    preferences_settings_.load = preference(saved, "load", 0) == 1 ? LoadPolicy::on_activate : LoadPolicy::on_use;
    preferences_settings_.unload = static_cast<UnloadPolicy>(std::clamp(preference(saved, "unload", 2), 0, 2));
    preferences_settings_.idle_minutes = std::clamp(preference(saved, "idle_minutes", 5), 1, 60);
    idle_minutes_draft_ = preferences_settings_.idle_minutes;
    if (saved.value("engine_enabled", Json(true)) == false) engine_mode_ = EngineMode::disabled;
    const auto threads = saved.value("cpu_threads", Json());
    if (threads.is_number_integer() && threads >= 1 && threads <= available_cpu_threads_)
        preferences_settings_.cpu_threads = threads.get<int>();
    broker_.set_settings(runtime_settings(), Clock::now());
}

Settings Provider::runtime_settings() const {
    auto settings = preferences_settings_;
    settings.profile = broker_.requested_profile();
    return settings;
}

void Provider::commit_settings() {
    broker_.set_settings(runtime_settings(), Clock::now());
    save_preferences();
}

void Provider::maintain_preferences(Clock::time_point now) {
    const auto& last_good = broker_.last_good();
    const bool reference_changed = last_good.path != last_queued_good_.path || last_good.sha256 != last_queued_good_.sha256;
    if ((!startup_candidate_ && reference_changed) || (writer_.status().failed() && now >= preferences_retry_at_))
        save_preferences();
}

void Provider::save_preferences() {
    const auto& settings = preferences_settings_;
    const auto& last_good = broker_.last_good();
    last_queued_good_ = last_good;
    preferences_retry_at_ = Clock::now() + 5s;
    Json saved = {{"interface_language", interface_locale().preference()}, {"folder", folder_.u8string()}, {"path", settings.profile.path}, {"id", settings.profile.id}, {"quant", settings.profile.quant},
        {"engine_enabled", engine_mode_ != EngineMode::disabled}, {"cpu_threads", preferences_settings_.cpu_threads},
        {"microphone", settings.microphone}, {"compute", settings.compute}, {"language", settings.language},
        {"gigaam_language", settings.gigaam_language},
        {"gigaam_prefer_english", settings.gigaam_prefer_english},
        {"reduce_cpu_memory", settings.reduce_cpu_memory},
        {"early", settings.early}, {"stream_profiles_ms", settings.stream_profiles_ms}, {"beam_width", settings.beam_width},
        {"vocabulary_enabled", settings.vocabulary_enabled},
        {"vocabulary_weight", settings.vocabulary_weight}, {"prepare_microphone", settings.prepare_microphone},
        {"load", int(settings.load)},
        {"unload", int(settings.unload)}, {"idle_minutes", settings.idle_minutes},
        {"show_micro_indicator", show_micro_indicator_}, {"show_micro_requester", show_micro_requester_},
        {"micro_opacity", micro_opacity_}, {"micro_border_opacity", micro_border_opacity_}, {"micro_bounds", micro_bounds_}};
    if (last_good.available()) saved["last_good"] = {{"id", last_good.id}, {"quant", last_good.quant},
        {"revision", last_good.revision}, {"path", last_good.path}, {"sha256", last_good.sha256}};
    writer_.save(std::move(saved));
}

} // namespace xsl
