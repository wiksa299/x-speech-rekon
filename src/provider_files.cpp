#include "provider.hpp"

#include <algorithm>
#include <set>
#include <stdexcept>
#include <utility>

namespace xsl {

bool Provider::usable_model(const Json& model) {
    const auto state = model.value("state", "");
    return state == "candidate" || state == "verified";
}

void Provider::expire_file_requests(Clock::time_point now) {
    const auto expire = [&](FileRequest& request, const char* message_key) {
        if (!request.expired(now)) return false;
        engine_.send({{"type", "cancel_file"}, {"ticket", request.id}});
        request = {};
        record_incident(XSL_TIMEOUT, message_key);
        return true;
    };
    if (expire(scan_ticket_, "model_scan_timed_out")) {
        scan_error_ = true;
        if (!folder_change_) models_folder_unavailable_ = true;
        folder_change_.reset();
        if (boot_selection_) select_startup_model();
    }
    if (expire(identify_ticket_, "model_verification_timed_out")) {
        model_error_ = true;
        if (startup_candidate_) try_startup_model();
    }
    if (expire(browse_ticket_, "folder_picker_timed_out")) folder_picker_failed_ = true;
    if (expire(wav_ticket_, "wav_picker_timed_out")) wav_picker_failed_ = true;
    if (expire(download_ticket_, "model_download_timed_out")) download_state_ = "error";
}

void Provider::on_file_event(const std::string& type, const Json& message, Clock::time_point now) {
    const auto ticket = message.value("ticket", uint64_t(0));
    if (type == "scan" && scan_ticket_.matches(ticket) && !scan_ticket_.expired(now)) {
        scan_ticket_ = {};
        const auto folder_change = std::exchange(folder_change_, std::nullopt);
        scan_error_ = message.value("status", "error") != "ok";
        if (scan_error_) {
            if (!folder_change) models_folder_unavailable_ = true;
            record_incident(XSL_ENGINE_ERROR, "could_not_scan_the_models_folder");
            if (boot_selection_) select_startup_model();
            return;
        }
        const auto& items = message.at("items");
        if (!items.is_array() || !std::all_of(items.begin(), items.end(), [](const Json& item) {
            return string_fields(item, {"state", "path"}) && (!usable_model(item) ||
                string_fields(item, {"id", "quant"}));
        })) throw std::runtime_error("Invalid engine scan result");
        if (folder_change) {
            folder_ = fs::u8path(*folder_change);
            save_preferences();
        }
        scan_truncated_ = message.value("truncated", false);
        models_folder_unavailable_ = false;
        models_ = items;
        if (boot_selection_) select_startup_model();
    } else if (type == "identify" && identify_ticket_.matches(ticket) && !identify_ticket_.expired(now)) {
        identify_ticket_ = {};
        if (message.value("status", "ok") != "ok") {
            model_error_ = true;
            record_incident(XSL_MODEL_UNAVAILABLE, "could_not_verify_model_file");
            if (startup_candidate_) try_startup_model();
            return;
        }
        const auto profile = decode_profile(message.value("model", Json{}));
        if (profile.available() && (!startup_candidate_ || startup_candidate_->expected_hash.empty() ||
                                    profile.sha256 == startup_candidate_->expected_hash)) {
            if (!model_picker_edited_) {
                selected_id_ = profile.id;
                selected_quant_ = profile.quant;
            }
            if (startup_candidate_) startup_profile_ = profile;
            else preferences_settings_.profile = profile;
            auto next = runtime_settings();
            next.profile = profile;
            broker_.set_settings(std::move(next), now, broker_.model_state() == XSL_MODEL_MISSING || broker_.preload_deferred());
            if (!startup_candidate_) save_preferences();
            model_error_ = profile_recovered_ = false;
        } else {
            const auto requested = message.value("path", "");
            for (auto& model : models_) {
                if (!profile.available() && !requested.empty() && model.value("path", "") == requested &&
                    usable_model(model))
                    model["state"] = "corrupt";
            }
            model_error_ = true;
            record_incident(XSL_MODEL_UNAVAILABLE, "could_not_verify_model_file");
            if (startup_candidate_) try_startup_model();
        }
    } else if (type == "browse" && browse_ticket_.matches(ticket) && !browse_ticket_.expired(now)) {
        browse_ticket_ = {};
        folder_picker_failed_ = message.value("status", "error") != "ok";
        if (folder_picker_failed_) record_incident(XSL_ENGINE_ERROR, "could_not_open_the_folder_picker");
        auto path = message.value("path", "");
        if (!folder_picker_failed_ && !path.empty()) change_models_folder(std::move(path), true);
    } else if (type == "browse_wav" && wav_ticket_.matches(ticket) && !wav_ticket_.expired(now)) {
        wav_ticket_ = {};
        wav_picker_failed_ = message.value("status", "error") != "ok";
        if (wav_picker_failed_) record_incident(XSL_ENGINE_ERROR, "could_not_open_the_wav_file_picker");
        auto path = message.value("path", "");
        if (!wav_picker_failed_ && !path.empty()) start_test(TestSource::wav, std::move(path));
    } else if (type == "download_progress" && download_ticket_.matches(ticket) && !download_ticket_.expired(now)) {
        const auto bytes = message.value("bytes", uint64_t(0));
        // A new mirror reports its own byte count.
        if (bytes && bytes != downloaded_ && bytes <= download_total_) {
            downloaded_ = bytes;
            download_ticket_.deadline = now + download_inactivity_limit;
        }
    } else if (type == "download" && download_ticket_.matches(ticket) && !download_ticket_.expired(now)) {
        download_ticket_ = {};
        download_state_ = message.value("status", "error");
        if (download_state_ == "ok") {
            download_state_.clear();
            scan();
        } else if (download_state_ != "cancelled") {
            record_incident(XSL_ENGINE_ERROR, download_state_ == "exists" ? "model_filename_conflict" :
                "could_not_install_the_download");
        }
    }
}
bool Provider::file_request(FileRequest& pending, Json command, Clock::duration timeout) {
    const auto ticket = ++next_ticket_;
    command["ticket"] = ticket;
    if (!engine_.send(command)) return false;
    pending = {ticket, Clock::now() + timeout};
    return true;
}

void Provider::scan() {
    scan_deferred_ = bool(scan_ticket_);
    if (scan_deferred_) return;
    const bool require_directory = folder_ != root_ / "models";
    scan_error_ = !file_request(scan_ticket_, {{"type", "scan"}, {"path", folder_.u8string()},
                                              {"catalog", catalog_}, {"require_directory", require_directory}}, 90s);
    if (scan_error_) models_folder_unavailable_ = true;
}

void Provider::change_models_folder(std::string path, bool require_directory) {
    folder_draft_ = path;
    folder_picker_failed_ = false;
    if (path == folder_.u8string()) {
        scan();
        return;
    }
    scan_error_ = !file_request(scan_ticket_, {{"type", "scan"}, {"path", path}, {"catalog", catalog_},
                                              {"require_directory", require_directory}}, 90s);
    if (!scan_error_) folder_change_ = std::move(path);
}

bool Provider::identify(const std::string& path, bool force) {
    profile_recovered_ = false;
    model_error_ = !file_request(identify_ticket_, {{"type", "identify"}, {"path", path},
                                                   {"catalog", catalog_}, {"force", force}}, 3min);
    return !model_error_;
}

void Provider::select_startup_model() {
    boot_selection_ = false;
    std::set<std::string> queued;
    const auto add = [&](const std::string& path, const std::string& expected_hash = {}) {
        if (!path.empty() && queued.insert(path).second) startup_candidates_.push_back({path, expected_hash});
    };
    const auto& preferred = preferences_settings_.profile;
    const auto selected = [&](const Json& model) {
        return usable_model(model) && model.value("id", "") == preferred.id &&
               model.value("quant", "") == preferred.quant;
    };
    for (const auto& model : models_)
        if (selected(model) && model.value("path", "") == preferred.path) add(preferred.path);
    for (bool previous : {false, true})
        for (const auto& model : models_)
            if (selected(model) && model.value("previous", false) == previous) add(model.at("path"));
    const auto& last_good = broker_.last_good();
    add(last_good.path, last_good.sha256);
    for (bool previous : {false, true})
        for (const auto& model : models_)
            if (usable_model(model) && model.value("previous", false) == previous) add(model.at("path"));
    if (scan_error_) add(preferred.path);
    try_startup_model();
}

void Provider::try_startup_model() {
    startup_profile_.reset();
    while (!startup_candidates_.empty()) {
        startup_candidate_ = std::move(startup_candidates_.front());
        startup_candidates_.pop_front();
        if (identify(startup_candidate_->path)) {
            broker_.allow_profile_rollback(false);
            return;
        }
    }
    startup_candidate_.reset();
    broker_.allow_profile_rollback(true);
}

void Provider::finish_startup_model(uint32_t state) {
    if (!startup_profile_ || !broker_.service_ready()) return;
    const auto& active = broker_.settings().profile;
    if (active.path != startup_profile_->path || active.sha256 != startup_profile_->sha256) return;
    if (state == XSL_MODEL_MISSING) {
        model_error_ = true;
        try_startup_model();
        return;
    }
    if (state != XSL_MODEL_UNLOADED && state != XSL_MODEL_READY) return;
    const bool restored = !startup_candidate_->expected_hash.empty();
    preferences_settings_.profile = *startup_profile_;
    startup_candidates_.clear();
    try_startup_model();
    profile_recovered_ = restored;
    save_preferences();
}

std::pair<std::string, std::string> Provider::candidate_paths() const {
    std::string previous;
    for (const auto& model : models_) {
        if (usable_model(model) && model.at("id") == selected_id_ && model.at("quant") == selected_quant_) {
            const auto& path = model.at("path").get_ref<const std::string&>();
            if (!model.value("previous", false)) return {path, {}};
            if (previous.empty()) previous = path;
        }
    }
    return {{}, std::move(previous)};
}

} // namespace xsl
