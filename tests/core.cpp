#include "core.hpp"
#include "activity.hpp"
#include "preferences_writer.hpp"
#include "file_lock.hpp"

#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>

using namespace xsl;

static void require(bool condition, const char* description) {
    if (!condition) throw std::runtime_error(description);
}

template<class Ready>
static void wait_for(Ready ready, const char* description) {
    const auto limit = Clock::now() + 3s;
    while (!ready() && Clock::now() < limit) std::this_thread::sleep_for(2ms);
    require(ready(), description);
}

static int blocked_preferences_fixture() {
    Json request;
    while (read_frame(std::cin, request)) {
        const auto& contents = request.at("contents");
        const auto state = fs::u8path(contents.at("state").get<std::string>());
        const auto value = contents.at("value").get<int>();
        std::ofstream(state / std::to_string(value)) << "started";
        if (value == 4) {
            auto temp = fs::u8path(request.at("path").get<std::string>());
            temp += ".tmp";
            std::ofstream(temp) << "{";
            std::ofstream(state / "blocked") << "partial write";
            for (;;) std::this_thread::sleep_for(1s);
        }
        if (value == 1 || value == 3) {
            const auto release = state / ("release-" + std::to_string(value));
            wait_for([&] { return fs::exists(release); }, "release simulated disk writer");
        }
        std::cout << wire_frame({{"type", "preferences_saved"}, {"revision", request.at("revision")},
                                 {"saved", value == 3}}) << std::flush;
    }
    return 0;
}

static void test_preferences_writer(const fs::path& fixture, const fs::path& engine, const fs::path& folder) {
    const auto file = folder / "prefs.json";
    const auto temporary = folder / "prefs.json.tmp";
    const Json initial = {{"folder", "models"}, {"value", 1}};
    std::ofstream(file) << initial;

    {
        PreferencesWriter writer(file, fixture);
        const auto queue = [&](int value) { writer.save({{"state", folder.u8string()}, {"value", value}}); };
        queue(1);
        wait_for([&] { return fs::exists(folder / "1"); }, "first settings write is running");
        queue(2);
        queue(3);
        require(writer.status().requested == 3 && writer.status().pending(), "edits progress while the disk worker waits");
        std::ofstream(folder / "release-1") << "continue";
        wait_for([&] { return fs::exists(folder / "3"); }, "latest revision is written next");
        const auto writing = writer.status();
        require(writing.completed == 1 && writing.pending() && !writing.failed(), "obsolete failure cannot fail newer revision");
        require(!fs::exists(folder / "2"), "only the newest queued snapshot is written");
        std::ofstream(folder / "release-3") << "continue";
        require(writer.close(), "shutdown flushes the last revision when storage responds");
    }

    {
        PreferencesWriter writer(file, fixture);
        writer.save({{"state", folder.u8string()}, {"value", 4}});
        wait_for([&] { return fs::exists(folder / "blocked"); }, "auxiliary is blocked during a partial write");
        const auto started = Clock::now();
        require(!writer.close(), "shutdown reports an interrupted final write");
        require(Clock::now() - started < 1s, "shutdown returns while the auxiliary is blocked");
        require(Json::parse(std::ifstream(file)) == initial, "the last committed preferences survive the interruption");
    }

    auto changed = initial;
    changed["value"] = 5;
    {
        PreferencesWriter writer(file, engine);
        writer.save(changed);
        wait_for([&] { return !writer.status().pending(); }, "wait for recovery on a newly started helper");
        require(writer.close(), "a new helper can replace an interrupted temporary file");
        require(Json::parse(std::ifstream(file)) == changed && !fs::exists(temporary),
                "the recovered preferences retain the model folder");
    }

    {
        fs::create_directory(temporary);
        PreferencesWriter writer(file, engine);
        writer.save(initial);
        wait_for([&] { return !writer.status().pending(); }, "storage error is returned");
        require(writer.status().failed() && Json::parse(std::ifstream(file)) == changed,
                "failed writes preserve the previous file");
        require(fs::remove(temporary), "remove storage blocker");
        writer.save(initial);
        wait_for([&] { return !writer.status().pending(); }, "wait for the retry after restoring storage");
        require(writer.close() && Json::parse(std::ifstream(file)) == initial,
                "retry succeeds after restoring storage");
    }
}

static void test_download_cleanup(const fs::path& engine, const fs::path& folder) {
    const auto staging = folder / ".xsl-download.part";
    const auto previous = folder / "model.gguf.123.part";
    const auto recent = folder / "model.gguf.456.part";
    const auto unrelated = folder / "other.gguf.123.part";
    for (const auto& file : {staging, previous, recent, unrelated}) std::ofstream(file) << "incomplete";
    fs::last_write_time(previous, fs::file_time_type::clock::now() - 25h);
    fs::last_write_time(unrelated, fs::file_time_type::clock::now() - 25h);
    Process process(engine);
    require(process.start(), "start model scanner");
    const auto scan = [&](uint64_t ticket, const fs::path& path, bool require_directory, bool success) {
        require(process.send({{"type", "scan"}, {"ticket", ticket}, {"path", path.u8string()},
                              {"catalog", Json::array({{{"file", "model.gguf"}}})},
                              {"require_directory", require_directory}}), "request model scan");
        bool scanned = false;
        wait_for([&] {
            for (const auto& reply : process.receive()) {
                if (reply.value("type", "") == "scan" && reply.value("ticket", uint64_t{}) == ticket) {
                    require(reply.at("status") == (success ? "ok" : "error"), "model scan reports the expected folder status");
                    scanned = true;
                }
            }
            return scanned;
        }, "receive model scan");
    };
    {
        const FileLock active_transfer(folder / ".xsl-download.lock");
        require(bool(active_transfer), "lock partial file for an active transfer");
        scan(1, folder, true, true);
        require(fs::exists(staging) && fs::exists(previous), "a scan preserves the active staging file");
    }
    scan(2, folder, true, true);
    require(!fs::exists(staging) && !fs::exists(previous), "scan reclaims the two orphan formats");
    require(fs::exists(recent) && fs::exists(unrelated), "scan preserves recent legacy and unrelated partial files");

    const auto verified = folder / "already-verified.gguf";
    std::ofstream(verified, std::ios::binary) << "abc";
    std::ofstream(staging) << "new orphan";
    require(process.send({{"type", "download"}, {"ticket", 3}, {"path", folder.u8string()},
                          {"entry", {{"id", parakeet_v2_id}, {"file", verified.filename().u8string()},
                                     {"bytes", 3u}, {"urls", Json::array()}, {"sha256",
                                     "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"}}}}),
            "request download with a previously verified model");
    bool downloaded = false;
    wait_for([&] {
        for (const auto& reply : process.receive()) {
            if (reply.value("type", "") == "download") {
                require(reply.at("status") == "ok", "existing verified model is still accepted");
                downloaded = true;
            }
        }
        return downloaded;
    }, "receive download result");
    require(!fs::exists(staging) && fs::file_size(verified) == 3, "retry clears only its temporary file");

    const auto custom = folder / "custom-models";
    fs::create_directory(custom);
    scan(4, custom, true, true);
    fs::remove(custom);
    scan(5, custom, true, false);
    scan(6, folder / "new-default-models", false, true);
    scan(7, verified, false, false);
    fs::create_directory(custom);
    scan(8, custom, true, true);
}

static void test_engine_control_recovery() {
    std::vector<Json> sent;
    bool reject_audio = false;
    bool reject_unload = false;
    Broker broker([&](const Json& command) {
        if (reject_audio && command.at("type") == "prepare_audio") return false;
        if (reject_unload && command.at("type") == "unload") return false;
        sent.push_back(command);
        return true;
    }, [](const Delivery&) {});
    const auto now = Clock::now();
    Settings settings;
    settings.prepare_microphone = true;
    settings.idle_minutes = 1;
    settings.profile = {"parakeet-tdt-0.6b-v3", "Q8_0", "revision", "/fixture"};
    broker.set_settings(settings, now);
    broker.engine_online(now);
    require(sent.back().at("type") == "prepare_audio" && sent.back().at("enabled") == true,
            "initial audio preparation sent");
    const auto generation = sent.front().at("generation").get<uint64_t>();
    const auto confirm = [&](uint32_t state, uint64_t confirmed, Clock::time_point at) {
        broker.accept({{"type", "state"}, {"state", state}, {"generation", confirmed},
                       {"compute", "Vulkan"}, {"gpu_weight_bytes", uint64_t(512)}}, at);
    };
    confirm(XSL_MODEL_READY, generation, now);
    reject_audio = true;
    settings.microphone = "previous";
    broker.set_settings(settings, now);
    settings.microphone = "latest";
    settings.prepare_microphone = false;
    broker.set_settings(settings, now);
    reject_audio = false;
    broker.tick(now + 100ms);
    require(sent.size() == 3 && sent.back().at("enabled") == false && sent.back().at("microphone") == "latest",
            "a temporary transport refusal retries only the latest settings");

    const auto idle = now + 1min;
    reject_unload = true;
    broker.tick(idle);
    require(!broker.service_ready() && !broker.restart_due(idle + 100ms),
            "a rejected first unload reserves the transition without restarting immediately");
    reject_unload = false;
    broker.tick(idle + 100ms);
    require(sent.back().at("type") == "unload" && !broker.service_ready() &&
            broker.model_state() == XSL_MODEL_READY && broker.gpu_weight_bytes() == 512 &&
            broker.actual_compute() == "Vulkan", "unload preserves the last confirmed state while pending");
    const auto commands = sent.size();
    broker.tick(idle + 1s);
    confirm(XSL_MODEL_UNLOADED, generation - 1, idle + 1s);
    require(sent.size() == commands && !broker.service_ready() && !broker.restart_due(idle + 1s),
            "an unload in flight is sent once and ignores obsolete states");
    confirm(XSL_MODEL_UNLOADED, generation, idle + 2s);
    require(broker.service_ready() && broker.model_state() == XSL_MODEL_UNLOADED &&
            broker.actual_compute().empty() && !broker.gpu_weight_bytes(),
            "engine confirmation publishes the unloaded state");
    confirm(XSL_MODEL_READY, generation, idle + 3s);
    broker.tick(idle + 3s);
    broker.accept({{"type", "inference_rejected"}, {"operation", "unload"}, {"generation", generation}}, idle + 3s);
    auto deactivate = settings;
    deactivate.unload = UnloadPolicy::on_deactivate;
    broker.set_settings(deactivate, idle + 3s);
    require(broker.service_ready() && !broker.restart_due(idle + 8s),
            "an unload refused by the helper is obsolete after an unload policy change");
    broker.set_settings(settings, idle + 3s);
    const auto next_idle = idle + 63s;
    reject_unload = true;
    broker.tick(next_idle);
    require(!broker.restart_due(next_idle + 4s) && broker.restart_due(next_idle + 5s),
            "even a permanently rejected unload triggers engine recovery");
    const auto rejected_deadline = next_idle + 5s;
    confirm(XSL_MODEL_UNLOADED, generation, rejected_deadline);
    require(!broker.service_ready() && broker.model_state() == XSL_MODEL_READY,
            "a late confirmation does not clear the expired unload");
    broker.engine_lost(next_idle + 5s);
    broker.engine_online(next_idle + 6s);
    require(sent.back().at("type") == "configure" && !broker.restart_due(next_idle + 6s),
            "a new helper uses current audio settings and clears the old deadline");
}

static void test_cpu_memory_reload() {
    for (const auto policy : {LoadPolicy::on_use, LoadPolicy::on_activate}) {
        std::vector<Json> sent;
        std::vector<Delivery> delivered;
        Broker broker([&](const Json& command) {
            sent.push_back(command);
            return true;
        }, [&](const Delivery& event) { delivered.push_back(event); });
        const auto now = Clock::now();
        Settings preference;
        preference.profile = {parakeet_110m_id, "Q6_K", "fixture", "/model"};
        preference.load = policy;
        broker.set_settings(preference, now);
        broker.engine_online(now);
        const auto generation = sent.back().at("generation").get<uint64_t>();
        broker.accept({{"type", "state"}, {"state", XSL_MODEL_READY}, {"generation", generation},
                       {"compute", "CPU"}, {"reduced_cpu_memory", false}}, now);

        uint64_t session = 0;
        require(broker.begin_local("/sample.wav", now, session) == XSL_OK, "warm model accepts WAV test");
        const auto count = sent.size();
        preference.reduce_cpu_memory = true;
        broker.set_settings(preference, now);
        require(sent.size() == count && broker.model_state() == XSL_MODEL_READY, "memory change waits for the current request");
        broker.accept({{"type", "result"}, {"session", session}, {"status", XSL_OK}}, now);
        require(delivered.back().status == XSL_OK && sent.size() == count + 1 &&
                sent.back().at("type") == "configure" && sent.back().at("reduce_cpu_memory") == true,
                "memory change reconfigures the model after the successful request");
        require(sent.back().at("generation") > generation && sent.back().at("preload") == (policy == LoadPolicy::on_activate) &&
                !broker.service_ready(), "reload follows the selected load policy");
    }
}

static void test_new_model_decoding_settings() {
    for (const auto* model : {parakeet_ultra_id, gigaam_multilingual_v2_id, granite_multilingual_id}) {
        std::vector<Json> sent;
        Broker broker([&](const Json& command) {
            sent.push_back(command);
            return true;
        }, [](const Delivery&) {});
        const auto now = Clock::now();
        Settings preference;
        preference.profile = {model, "Q6_K", "fixture", "/model"};
        preference.language = "fr-FR";
        preference.gigaam_language = "en";
        preference.early = true;
        preference.stream_profiles_ms[gigaam_multilingual_v2_id] = 640;
        preference.beam_width = 4;
        preference.vocabulary_weight = 2.0f;
        broker.set_settings(preference, now);
        broker.engine_online(now);
        const auto generation = sent.back().at("generation").get<uint64_t>();
        broker.accept({{"type", "state"}, {"state", XSL_MODEL_READY}, {"generation", generation}}, now);

        const bool gigaam = preference.profile.gigaam_multilingual_v2();
        require(preference.profile.supports_vocabulary(), "new model advertises its vocabulary support");
        uint64_t session = 0;
        require(broker.begin_local("/sample.wav", now, session) == XSL_OK, "new model accepts the built-in test");
        const auto& begin = sent.back();
        require(begin.at("beam_width") == 1 && begin.at("early") == gigaam && begin.at("stream_ms") == (gigaam ? 640 : 0),
                "the saved beam and streaming preferences only affect models that support them");
        require(begin.at("language") == (gigaam ? "en" : "") && begin.at("vocabulary_weight") == 2.0f,
                "the GigaAM language is independent of the vocabulary weight");
    }

    std::vector<Json> sent;
    Broker broker([&](const Json& command) { sent.push_back(command); return true; }, [](const Delivery&) {});
    const auto now = Clock::now();
    Settings preference;
    preference.profile = {gigaam_v4_id, "Q6_K", "fixture", "/model"};
    preference.stream_profiles_ms[gigaam_v4_id] = 160;
    preference.beam_width = 3;
    broker.set_settings(preference, now);
    broker.engine_online(now);
    const auto generation = sent.back().at("generation").get<uint64_t>();
    broker.accept({{"type", "state"}, {"state", XSL_MODEL_READY}, {"generation", generation}}, now);

    auto verify_request = [&](int paths, int context, bool prefer_english) {
        uint64_t session = 0;
        require(broker.begin_local("/sample.wav", now, session) == XSL_OK, "GigaAM v4 accepts test");
        const auto& begin = sent.back();
        require(begin.at("generation") == generation && begin.at("beam_width") == paths &&
                begin.at("early") == (context != 0) && begin.at("stream_ms") == context &&
                begin.at("prefer_english") == prefer_english && begin.at("language") == "",
                "the next request uses the new recognition settings without reconfiguration or a language hint");
        broker.accept({{"type", "result"}, {"session", session}, {"status", XSL_NO_AUDIO}}, now);
    };
    verify_request(3, 0, false);
    preference.early = true;
    preference.gigaam_prefer_english = true;
    broker.set_settings(preference, now);
    verify_request(1, 160, true);
    preference.early = false;
    broker.set_settings(preference, now);
    verify_request(3, 0, true);
}

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--write-preferences")
            return blocked_preferences_fixture();
        require(argc == 2, "engine path required");
        Profile vocabulary_profile;
        require(!vocabulary_profile.supports_vocabulary(), "an unknown model has no vocabulary capability");
        vocabulary_profile.id = nemotron_id;
        require(vocabulary_profile.supports_vocabulary() && vocabulary_profile.supports_vocabulary_weight(),
                "Nemotron has adjustable vocabulary bias");
        require(nemotron_supports_chunk(320, 1u << 3) && !nemotron_supports_chunk(160, 1u << 3),
                "Nemotron advertises only the block sizes present in its GGUF");
        vocabulary_profile.id = parakeet_110m_id;
        require(vocabulary_profile.supports_vocabulary() && vocabulary_profile.supports_vocabulary_weight() &&
                !vocabulary_profile.streaming(), "Parakeet 110M has adjustable bias and decodes after release");
        const auto folder = fs::temp_directory_path() / ("xsl-storage-" + std::to_string(Clock::now().time_since_epoch().count()));
        require(fs::create_directory(folder), "create storage fixture directory");
        struct Cleanup {
            fs::path path;
            ~Cleanup() { std::error_code error; fs::remove_all(path, error); }
        } cleanup{folder};
        test_preferences_writer(fs::absolute(argv[0]), argv[1], folder);
        const auto models = folder / "models";
        fs::create_directory(models);
        test_download_cleanup(argv[1], models);
        test_engine_control_recovery();
        test_cpu_memory_reload();
        test_new_model_decoding_settings();
        auto now = Clock::time_point{};
        ActivityProgress microphone;
        microphone.requested_at = now;
        microphone.microphone = true;
        require(microphone.phase() == ActivityPhase::awaiting_audio, "PTT acceptance is not audio");
        microphone.confirm_audio(now + 320ms);
        require(microphone.phase() == ActivityPhase::capturing && microphone.capture_delay_ms() == 320,
                "first audio confirms capture and records its delay");
        microphone.confirm_audio(now + 500ms);
        microphone.processing_since = now + 650ms;
        require(microphone.phase() == ActivityPhase::transcribing && microphone.capture_delay_ms() == 320,
                "release retains the first audio delay");
        ActivityProgress quick_press;
        quick_press.microphone = true;
        quick_press.processing_since = now + 40ms;
        quick_press.confirm_audio(now + 350ms);
        require(quick_press.phase() == ActivityPhase::released_before_audio && !quick_press.capture_delay_ms(),
                "late audio does not turn a released PTT into listening");
        ActivityProgress late_notice;
        late_notice.microphone = true;
        late_notice.processing_since = now + 30ms;
        late_notice.confirm_audio(now + 32ms, now + 20ms);
        require(late_notice.phase() == ActivityPhase::transcribing && late_notice.first_audio_ms() == 20 &&
                late_notice.confirmation_ms() == 12, "PCM and UI confirmation use different clocks in the timeline");
        ActivityProgress terminal_only;
        terminal_only.microphone = true;
        terminal_only.processing_since = now + 30ms;
        terminal_only.record_audio(now + 32ms, now + 20ms);
        require(terminal_only.phase() == ActivityPhase::transcribing && terminal_only.first_audio_ms() == 20 &&
                !terminal_only.confirmation_ms(), "terminal metadata carries PCM without inventing a confirmation");
        ActivityProgress no_audio;
        no_audio.microphone = true;
        no_audio.processing_since = now + 30ms;
        require(no_audio.phase() == ActivityPhase::released_before_audio && !no_audio.first_audio_ms(),
                "release with no audio remains distinct");
        ActivityProgress wave;
        wave.processing_since = now;
        require(wave.phase() == ActivityPhase::transcribing, "WAV tests skip microphone startup");
        std::vector<Json> requests;
        std::vector<Delivery> deliveries;
        std::string blocked;
        Broker broker([&](const Json& value) {
                          requests.push_back(value);
                          return value.at("type") != blocked;
                      },
                      [&](const Delivery& value) { deliveries.push_back(value); });
        const auto request = [&](int sender, uint32_t op, uint64_t session = 0,
                                 const XslString* terms = nullptr, uint32_t n = 0) {
            XslRequest command{};
            command.version = XSL_ABI_VERSION;
            command.struct_size = sizeof(command);
            command.operation = op;
            command.session = session;
            command.terms = terms;
            command.term_count = n;
            broker.request(sender, command, now);
            return command;
        };
        const auto confirm_configuration = [&](uint32_t state = XSL_MODEL_UNLOADED) {
            require(requests.back().at("type") == "configure", "configuration sent");
            broker.accept({{"type", "state"}, {"generation", requests.back().at("generation")}, {"state", state}}, now);
        };
        {
            Json config;
            Broker preload([&](const Json& value) { config = value; return true; }, [](const Delivery&) {});
            const auto state = [&](uint32_t model_state, Clock::time_point when, uint64_t generation) {
                preload.accept({{"type", "state"}, {"generation", generation}, {"state", model_state}}, when);
            };
            Settings preference;
            preference.profile = {parakeet_v2_id, "Q8_0", "test", "/model", std::string(64, 'a')};
            preference.load = LoadPolicy::on_activate;
            preload.set_settings(preference, now);
            preload.engine_online(now);
            require(config.at("preload") == true && preload.restart_due(now + 20s),
                    "a silent configuration has a twenty-second deadline");
            const auto generation = config.at("generation").get<uint64_t>();
            state(XSL_MODEL_LOADING, now + 1s, generation);
            state(XSL_MODEL_LOADING, now + 58s, generation);
            require(!preload.service_ready() && !preload.restart_due(now + 60s) &&
                    preload.preload_timed_out(now + 61s), "duplicate loading cannot extend the preload deadline");
            state(XSL_MODEL_READY, now + 61s, generation);
            require(!preload.service_ready() && preload.restart_due(now + 62s), "late success from hung generation ignored");
            preload.defer_preload(true);
            preload.engine_lost(now + 62s);
            preload.engine_online(now + 63s);
            const auto retry = config.at("generation").get<uint64_t>();
            require(config.at("preload") == false && preload.settings().load == LoadPolicy::on_activate,
                    "timeout recovery starts on demand without changing the saved preference");
            state(XSL_MODEL_LOADING, now + 64s, generation);
            state(XSL_MODEL_UNLOADED, now + 64s, retry);
            require(preload.service_ready() && !preload.restart_due(now + 200s), "recovery does not loop");
            preload.defer_preload(false);
            preload.engine_lost(now + 200s);
            preload.engine_online(now + 201s);
            require(config.at("preload") == true, "manual restart re-enables configured preload");
            const auto manual = config.at("generation").get<uint64_t>();
            state(XSL_MODEL_LOADING, now + 202s, manual);
            state(XSL_MODEL_READY, now + 245s, manual);
            require(preload.service_ready() && !preload.preload_timed_out(now + 266s), "slow preload can finish");
        }
        const auto offline = request(1, XSL_GET_STATUS);
        require(offline.status == XSL_OK && offline.service_status == XSL_ENGINE_RESTARTING &&
                offline.model_state == XSL_MODEL_MISSING && !broker.subscription(1),
                "GET_STATUS reports engine state without subscribing");
        require(request(1, XSL_PTT_BEGIN).status == XSL_NOT_SUBSCRIBED, "no subscription");
        const auto subscription = request(1, XSL_SUBSCRIBE);
        require(subscription.status == XSL_OK && subscription.service_status == XSL_ENGINE_RESTARTING,
                "subscription succeeds independently of engine readiness");
        require(request(2, XSL_SUBSCRIBE).status == XSL_OK, "second subscription");
        const auto first_subscription = broker.subscription(1);
        require(request(1, XSL_SUBSCRIBE).status == XSL_OK && broker.subscription(1) == first_subscription,
                "repeated subscribe preserves the live subscription");
        require(request(1, XSL_UNSUBSCRIBE).status == XSL_OK && !broker.subscription(1) &&
                request(1, XSL_SUBSCRIBE).status == XSL_OK && broker.subscription(1) != first_subscription,
                "a replacement subscription has its own identity");

        std::vector<std::string> vocabulary;
        for (int i = 0; i < 170; ++i) {
            auto term = std::to_string(i);
            term.resize(XSL_MAX_TERM_BYTES, 'a');
            vocabulary.push_back(std::move(term));
        }
        std::vector<XslString> entries;
        for (const auto& term : vocabulary) entries.push_back({term.data(), XSL_MAX_TERM_BYTES});
        entries.push_back(entries.front());
        require(request(1, XSL_SET_VOCABULARY, 0, entries.data(), uint32_t(entries.size())).status == XSL_OK,
                "duplicate terms do not consume the vocabulary byte budget");
        XslString over_budget{entries.front().data, XSL_MAX_TERM_BYTES};
        auto extra = std::string(XSL_MAX_TERM_BYTES, 'z');
        over_budget.data = extra.data();
        entries.back() = over_budget;
        require(request(1, XSL_SET_VOCABULARY, 0, entries.data(), uint32_t(entries.size())).status ==
                XSL_VOCABULARY_LIMIT, "distinct terms still obey the vocabulary byte budget");
        require(request(1, XSL_SET_VOCABULARY).status == XSL_OK, "clear the limit-test vocabulary");
        require(request(1, XSL_PTT_BEGIN).status == XSL_MODEL_UNAVAILABLE, "no default model");
        require(!broker.service_ready(), "service unavailable before handshake");

        broker.engine_online(now);
        confirm_configuration(XSL_MODEL_MISSING);
        uint64_t microphone_session = 0;
        require(broker.begin_microphone_test(now, microphone_session) == XSL_OK &&
                requests.back().value("microphone_test", false), "guided microphone test runs without a model");
        require(request(1, XSL_PTT_BEGIN).status == XSL_BUSY, "guided test owns the only capture slot");
        require(broker.end_local(microphone_session, now) == XSL_STALE_SESSION, "recognition test cannot end guided test");
        broker.accept({{"type", "capture"}, {"session", microphone_session}}, now);
        require(deliveries.back().client == microphone_client, "guided test capture is private");
        const auto sent_during_test = requests.size();
        broker.accept({{"type", "result"}, {"session", microphone_session}, {"status", XSL_OK},
                       {"peak_dbfs", -5.7}}, now);
        require(deliveries.back().client == microphone_client && deliveries.back().result.at("peak_dbfs") == -5.7 &&
                !broker.busy() && requests.size() == sent_during_test, "guided test returns levels without changing model state");
        deliveries.clear();

        Settings settings;
        settings.cpu_threads = 3;
        settings.profile = {"parakeet-tdt-0.6b-v3", "Q8_0", "revision", "/fixture"};
        broker.set_settings(settings, now);
        const auto sent_before_pause = requests.size();
        for (auto status : {XSL_ENGINE_DISABLED, XSL_ENGINE_SUSPENDED}) {
            broker.engine_lost(now, status);
            require(request(1, XSL_GET_STATUS).service_status == status &&
                    request(1, XSL_PTT_BEGIN).status == status &&
                    broker.begin_microphone_test(now, microphone_session) == status,
                    "paused engine rejects requests and reports its mode");
        }
        require(requests.size() == sent_before_pause && broker.subscription(1) != 0,
                "pausing sends no capture and preserves subscriptions");
        broker.engine_online(now);
        require(request(1, XSL_PTT_BEGIN).status == XSL_ENGINE_RESTARTING, "wait for configuration acknowledgement");
        require(requests.back().at("type") == "configure" && requests.back().at("reduce_cpu_memory") == false,
                "model preload defaults to the speed policy");
        confirm_configuration();
        require(broker.service_ready(), "engine online");
        XslString initial{"flight level", 12};
        XslString replace{"ready", 5};
        XslString invalid{"x", XSL_MAX_TERM_BYTES + 1};
        require(request(1, XSL_SET_VOCABULARY, 0, &initial, 1).status == XSL_OK, "terms");
        require(request(2, XSL_SET_VOCABULARY, 0, &replace, 1).status == XSL_OK, "second terms");
        require(request(1, XSL_SET_VOCABULARY, 0, &invalid, 1).status == XSL_VOCABULARY_LIMIT, "term limit");

        settings.beam_width = 3;
        settings.vocabulary_weight = 1.5f;
        broker.set_settings(settings, now);

        const auto one = request(1, XSL_PTT_BEGIN);
        require(one.status == XSL_OK && one.session > 0, "begin one");
        require(requests.back().at("terms") == Json::array({"flight level"}), "snapshot");
        require(requests.back().at("beam_width") == 3 && requests.back().at("vocabulary_weight") == 1.5f,
                "decode settings snapshot");
        require(requests.back().at("cpu_threads") == 3, "PTT snapshots the configured CPU threads");
        require(requests.back().at("reduce_cpu_memory") == false, "lazy model loads default to the speed policy");
        const auto sent_before_thread_change = requests.size();
        settings.cpu_threads = 2;
        settings.reduce_cpu_memory = true;
        broker.set_settings(settings, now);
        require(requests.size() == sent_before_thread_change && broker.settings().cpu_threads == 3 &&
                !broker.settings().reduce_cpu_memory, "CPU settings wait for the current PTT to finish");
        require(request(1, XSL_SET_VOCABULARY, 0, &replace, 1).status == XSL_OK, "replace in flight");
        require(request(2, XSL_PTT_BEGIN).status == XSL_BUSY, "busy");
        require(request(2, XSL_PTT_END, one.session).status == XSL_STALE_SESSION, "owner only");
        broker.accept({{"type", "capture"}, {"session", one.session}}, now);
        require(request(1, XSL_PTT_END, one.session).status == XSL_OK, "release");
        require(request(2, XSL_GET_STATUS).service_status == XSL_OK &&
                request(2, XSL_PTT_BEGIN).status == XSL_BUSY,
                "engine ready and PTT busy are independent through transcription");
        const auto sent_before_result = requests.size();
        broker.accept({{"type", "result"}, {"session", one.session}, {"status", XSL_OK},
                       {"text", "FL250."}, {"candidates", Json::array({"FL250.", "FL 250."})},
                       {"vocabulary", XSL_VOCAB_APPLIED}}, now);
        require(deliveries.size() == 2 && deliveries.back().client == 1 &&
                deliveries.back().result.at("quant") == "Q8_0" &&
                deliveries.back().result.at("candidates") == Json::array({"FL250.", "FL 250."}),
                "targeted delivery of ranked text");
        require(requests.size() == sent_before_result && broker.service_ready() && broker.settings().cpu_threads == 2 &&
                broker.settings().reduce_cpu_memory, "CPU settings apply without restarting or reconfiguring the engine");
        const auto two = request(1, XSL_PTT_BEGIN);
        require(two.status == XSL_OK && requests.back().at("terms") == Json::array({"ready"}),
                "new vocabulary");
        require(requests.back().at("cpu_threads") == 2, "the next PTT uses the new thread count");
        require(requests.back().at("reduce_cpu_memory") == true, "the next PTT carries the saved model load policy");
        now += 3s;
        broker.tick(now);
        require(deliveries.back().status == XSL_TIMEOUT &&
                deliveries.back().stage == XSL_STAGE_CAPTURE_START, "capture timeout");
        broker.accept({{"type", "result"}, {"session", two.session}, {"status", XSL_CANCELLED}}, now);
        require(deliveries.size() == 3, "ignore late result");

        settings.vocabulary_enabled = false;
        broker.set_settings(settings, now);
        const auto three = request(2, XSL_PTT_BEGIN);
        require(three.status == XSL_OK, "begin without lexical bias");
        require(requests.back().at("terms").empty() && !requests.back().value("vocabulary_requested", false),
                "lexical bias switch suppresses terms without changing the registration");
        broker.accept({{"type", "capture"}, {"session", three.session}}, now);
        now += 30s;
        broker.tick(now);
        require(deliveries.back().stage == XSL_STAGE_CAPTURE && deliveries.back().client == 2, "hold timeout");
        require(broker.restart_due(now + 1s) && !broker.service_ready(), "draining service requests restart");
        broker.engine_lost(now);
        require(deliveries.size() == 5, "one terminal per session");
        broker.engine_online(now);
        confirm_configuration();
        settings.vocabulary_enabled = true;
        settings.beam_width = 1;
        settings.vocabulary_weight = -1.0f;
        broker.set_settings(settings, now);
        const auto early = request(2, XSL_PTT_BEGIN);
        require(early.status == XSL_OK && request(2, XSL_PTT_END, early.session).status == XSL_OK, "early end");
        const auto before_late_capture = deliveries.size();
        broker.accept({{"type", "capture"}, {"session", early.session}}, now + 100ms);
        require(deliveries.size() == before_late_capture, "capture after release is not delivered");
        broker.accept({{"type", "result"}, {"session", early.session}, {"status", XSL_NO_AUDIO}}, now);
        require(deliveries.back().status == XSL_NO_AUDIO, "no audio");
        require(request(2, XSL_PTT_BEGIN).status == XSL_OK, "restarted");
        broker.engine_lost(now);
        require(deliveries.back().status == XSL_ENGINE_LOST, "engine loss");
        broker.engine_online(now);
        const auto generation = requests.back().at("generation");
        broker.accept({{"type", "state"}, {"generation", generation}, {"state", XSL_MODEL_READY}}, now);
        uint64_t local = 0;
        require(broker.begin_local({}, now, local) == XSL_OK, "local PTT starts");
        broker.accept({{"type", "result"}, {"session", local}, {"status", XSL_NO_AUDIO}}, now);
        const auto warm = request(1, XSL_PTT_BEGIN);
        broker.accept({{"type", "capture"}, {"session", warm.session}}, now);
        require(request(1, XSL_PTT_END, warm.session).status == XSL_OK, "warm end");
        now += 10s;
        broker.tick(now);
        require(deliveries.back().status == XSL_TIMEOUT &&
                deliveries.back().stage == XSL_STAGE_TRANSCRIPTION, "warm decode deadline");
        broker.accept({{"type", "result"}, {"session", warm.session}, {"status", XSL_CANCELLED}}, now);
        broker.accept({{"type", "state"}, {"generation", generation}, {"state", XSL_MODEL_UNLOADED}}, now);
        const auto cold = request(1, XSL_PTT_BEGIN);
        broker.accept({{"type", "capture"}, {"session", cold.session}}, now);
        require(request(1, XSL_PTT_END, cold.session).status == XSL_OK, "cold end");
        now += 10s;
        broker.tick(now);
        require(broker.busy(), "cold uses longer deadline");
        now += 10s;
        broker.tick(now);
        require(deliveries.back().status == XSL_TIMEOUT, "cold decode deadline");
        broker.accept({{"type", "result"}, {"session", cold.session}, {"status", XSL_CANCELLED}}, now);

        Settings replacement = settings;
        replacement.profile.path = "/bad-model";
        broker.set_settings(replacement, now);
        confirm_configuration();
        const auto failed = request(1, XSL_PTT_BEGIN);
        require(failed.status == XSL_OK, "new model attempted at first use");
        broker.accept({{"type", "result"}, {"session", failed.session}, {"status", XSL_MODEL_UNAVAILABLE}}, now);
        require(broker.settings().profile.path == settings.profile.path, "rollback to previous model");

        confirm_configuration();
        const auto lost_end = request(1, XSL_PTT_BEGIN);
        require(lost_end.status == XSL_OK, "release test begins");
        broker.accept({{"type", "capture"}, {"session", lost_end.session}}, now);
        blocked = "end";
        require(request(1, XSL_PTT_END, lost_end.session).status == XSL_ENGINE_RESTARTING, "rejected release");
        require(!broker.busy() && !broker.service_ready() && broker.restart_due(now + 1s) &&
                deliveries.back().status == XSL_ENGINE_RESTARTING && requests.back().at("type") == "cancel",
                "rejected release aborts and drains immediately");
        const auto count = deliveries.size();
        broker.accept({{"type", "result"}, {"session", cold.session}, {"status", XSL_CANCELLED}}, now);
        require(!broker.service_ready(), "older result does not end drain");
        broker.accept({{"type", "result"}, {"session", lost_end.session}, {"status", XSL_CANCELLED}}, now);
        require(broker.service_ready() && deliveries.size() == count, "single terminal for aborted session");

        blocked = "configure";
        broker.set_settings(replacement, now);
        require(request(1, XSL_PTT_BEGIN).status == XSL_ENGINE_RESTARTING, "rejected configuration blocks new PTT");
        const auto rejected_generation = requests.back().at("generation");
        blocked.clear();
        broker.tick(now + 100ms);
        require(requests.back().at("generation") == rejected_generation, "retry the desired configuration");
        confirm_configuration();
        require(broker.service_ready(), "service resumes after confirmation");
        broker.accept({{"type", "inference_rejected"}, {"operation", "configure"}, {"generation", rejected_generation}}, now);
        require(!broker.service_ready(), "engine-level refusal suspends PTT");
        broker.tick(now + 100ms);
        confirm_configuration();

        Broker reopened([&](const Json& value) { requests.push_back(value); return true; }, [](const Delivery&) {});
        reopened.restore_last_good(broker.last_good());
        reopened.set_settings(replacement, now);
        reopened.engine_online(now);
        reopened.accept({{"type", "state"}, {"generation", requests.back().at("generation")}, {"state", XSL_MODEL_MISSING}}, now);
        require(reopened.settings().profile.path == settings.profile.path, "last good model restored across providers");

        require(Profile{parakeet_v2_id, {}, {}, {}, {}}.supported() &&
                !Profile{"unknown-profile", {}, {}, {}, {}}.supported(), "supported profile set");
        const XslString registered{"autopilot", 9}, override_term{"gear", 4};
        require(request(1, XSL_SET_VOCABULARY, 0, &registered, 1).status == XSL_OK, "register ordinary vocabulary");
        struct ExtendedRequest { XslRequest request; uint64_t extension; } hints{};
        hints.request = {XSL_ABI_VERSION, sizeof(hints), XSL_PTT_BEGIN};
        hints.request.terms = &override_term;
        hints.request.term_count = 1;
        hints.extension = 0xff;
        broker.request(1, hints.request, now);
        require(hints.request.status == XSL_OK && requests.back().at("terms") == Json::array({"autopilot"}) &&
                hints.extension == 0xff, "larger ABI v1 payload uses only the base request");
        broker.accept({{"type", "result"}, {"session", hints.request.session}, {"status", XSL_NO_AUDIO}}, now);

        auto streaming_settings = broker.settings();
        streaming_settings.profile = {nemotron_id, "Q8_0", "revision", "/nemotron-fixture"};
        streaming_settings.early = true;
        streaming_settings.stream_profiles_ms[nemotron_id] = 320;
        broker.set_settings(streaming_settings, now);
        confirm_configuration();
        require(request(2, XSL_GET_STATUS).supports_vocabulary, "early decoding supports vocabulary");
        const auto at_stop = request(2, XSL_PTT_BEGIN);
        require(at_stop.status == XSL_OK && requests.back().at("early") == true &&
                requests.back().at("stream_ms") == 320 && requests.back().at("terms") == Json::array({"ready"}),
                "early decoding carries its block size and subscriber vocabulary");
        const auto before_stop = deliveries.size();
        broker.shutdown();
        require(deliveries.size() == before_stop + 2 &&
                deliveries[before_stop].kind == XSL_SERVICE_STOPPED &&
                deliveries[before_stop + 1].kind == XSL_SERVICE_STOPPED,
                "each subscriber receives the shutdown event, with no redundant result");
        require(broker.subscription(1) == 0 && broker.subscription(2) == 0 && deliveries.back().kind == XSL_SERVICE_STOPPED, "shutdown");

        require(valid_utf8("Réglages micrófono") && !valid_utf8("\xed\xa0\x80") &&
                !valid_utf8("\xf0\x80\x80\x80"), "UTF-8");
        std::istringstream stream(wire_frame({{"type", "hello"}, {"protocol", 1}}));
        Json message;
        require(read_frame(stream, message) && message.at("protocol") == 1, "IPC frame");
        std::istringstream oversized(std::string(max_frame + 1, 'a') + "\n");
        require(!read_frame(oversized, message), "IPC bound");
        std::cout << "Broker and IPC checks passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
