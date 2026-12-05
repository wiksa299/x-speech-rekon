#include "core.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <regex>
#include <stdexcept>
#include <thread>

namespace {
using namespace xsl;

enum class Reference { none, english, french, spanish };

bool matches_reference(const std::string& text, Reference reference) {
    if (reference == Reference::french) {
        static const std::regex microphone(R"(\bmicrophone[\W_]+fonctionne\b)", std::regex::icase);
        static const std::regex heading(
            u8R"(\bcap[\W_]+(?:sur|a|à)[\W_]+(?:270|2[\W_]+7[\W_]+0|deux[\W_]+sept[\W_]+z(?:é|É|e)ro|deux[\W_]+cents?[\W_]+soixante[\W_]+dix)\b)",
            std::regex::icase);
        return std::regex_search(text, microphone) && std::regex_search(text, heading);
    }
    if (reference == Reference::spanish) {
        static const std::regex microphone(u8R"(\bmicr(?:ó|Ó|o)fono[\W_]+funciona\b)", std::regex::icase);
        static const std::regex heading(
            R"(\brumbo[\W_]+a[\W_]+(?:270|2[\W_]+7[\W_]+0|dos[\W_]+siete[\W_]+cero|doscientos[\W_]+setenta)\b)",
            std::regex::icase);
        return std::regex_search(text, microphone) && std::regex_search(text, heading);
    }
    static const std::regex heading(
        R"(\bheading[\W_]+(?:270|2[\W_]+7[\W_]+0|two[\W_]+seven[\W_]+zero|two[\W_]+hundred[\W_]+(?:and[\W_]+)?seventy)\b)",
        std::regex::icase);
    static const std::regex gear(R"(\b(?:landing[\W_]+)?gear[\W_]+(?:is[\W_]+)?down\b)", std::regex::icase);
    return std::regex_search(text, heading) && std::regex_search(text, gear);
}

class Check {
public:
    explicit Check(fs::path executable)
        : process_(std::move(executable)),
          broker_([&](Json message) {
              if (!injection_.empty() && message.value("type", "") == "begin")
                  message["injection"] = injection_;
              return process_.send(message);
          }, [&](const Delivery& message) { deliveries_.push_back(message); }) {}

    void start() {
        if (!process_.start()) throw std::runtime_error("could not start xsl-engine");
        devices_ = message("hello", 5s).value("devices", Json::array());
    }

    Json message(std::string_view type, Clock::duration timeout) {
        const auto end = Clock::now() + timeout;
        while (Clock::now() < end) {
            poll();
            const auto item = std::find_if(inbox_.begin(), inbox_.end(), [&](const Json& value) {
                return value.value("type", "") == type;
            });
            if (item != inbox_.end()) {
                auto out = std::move(*item);
                inbox_.erase(item);
                return out;
            }
            std::this_thread::sleep_for(5ms);
        }
        throw std::runtime_error("timeout waiting for " + std::string(type));
    }

    void probe_microphone(const fs::path& wav) {
        const auto deadline = Clock::now() + 4s;
        while (!broker_.service_ready() && Clock::now() < deadline) {
            poll();
            std::this_thread::sleep_for(5ms);
        }
        injection_ = wav.u8string();
        uint64_t session = 0;
        check_status(broker_.begin_microphone_test(Clock::now(), session));
        while (Clock::now() < deadline) {
            poll();
            const auto result = std::find_if(deliveries_.begin(), deliveries_.end(), [&](const Delivery& value) {
                return value.session == session && value.kind == XSL_RESULT;
            });
            if (result != deliveries_.end()) {
                check_status(result->status);
                if (result->client != microphone_client || !result->result.value("microphone_test", false) ||
                    result->result.at("capture_ms").get<unsigned>() == 0 ||
                    result->result.at("peak_dbfs").get<float>() <= -60 || broker_.model_state() != XSL_MODEL_MISSING)
                    throw std::runtime_error("unexpected microphone test result");
                const auto metrics = result->result.dump();
                send({{"type", "mic_clear"}, {"session", session}});
                send({{"type", "mic_play"}, {"session", session}});
                const auto playback = message("mic_playback", 2s);
                if (playback.at("session") != session || playback.value("ok", true))
                    throw std::runtime_error("cleared recording can still be played");
                std::cout << "Microphone test OK without a model · " << metrics << '\n';
                return;
            }
            std::this_thread::sleep_for(5ms);
        }
        throw std::runtime_error("timeout waiting for microphone test");
    }

    void fetch(const fs::path& folder, const Json& catalog, const std::string& selection) {
        for (const auto& entry : catalog) {
            if (!matches(entry, selection)) continue;
            send({{"type", "download"}, {"path", folder.u8string()}, {"entry", entry}});
            const auto result = message("download", 5min);
            if (result.value("status", "") != "ok")
                throw std::runtime_error("download failed for " + entry.at("file").get<std::string>() +
                                         " (" + result.value("status", "") + ")");
            std::cout << "Verified " << entry.at("file").get<std::string>() << '\n';
        }
    }

    void transcribe_models(const fs::path& folder, const Json& catalog, const fs::path& wav,
                           const std::string& selection, bool microphone, std::string compute, const std::string& language,
                           int beam_width, Reference reference, bool expect_ranked, int early_context) {
        if (compute == "vulkan" || compute == "metal") {
            const auto prefix = compute + "/";
            const auto device = std::find_if(devices_.begin(), devices_.end(), [&](const Json& item) {
                return item.at("id").get_ref<const std::string&>().compare(0, prefix.size(), prefix) == 0;
            });
            if (device == devices_.end()) throw std::runtime_error("no " + compute + " device available");
            compute = device->at("id");
        }
        const auto device = std::find_if(devices_.begin(), devices_.end(), [&](const Json& item) {
            return item.at("id") == compute;
        });
        const std::string expected_compute = device == devices_.end() ? "CPU" : device->at("label").get<std::string>();
        const bool expected_fallback = compute != "cpu" && device == devices_.end();
        send({{"type", "scan"}, {"path", folder.u8string()}, {"catalog", catalog}});
        const auto found = message("scan", 10s).at("items");
        for (const auto& entry : catalog) {
            const auto name = entry.at("id").get<std::string>() + "/" + entry.at("quant").get<std::string>();
            if (!matches(entry, selection)) continue;
            const auto matches_profile = [&](const Json& item) {
                return item.value("id", "") == entry.at("id") && item.value("quant", "") == entry.at("quant");
            };
            auto file = std::find_if(found.begin(), found.end(), [&](const Json& item) {
                return matches_profile(item) && !item.value("previous", false);
            });
            if (file == found.end()) file = std::find_if(found.begin(), found.end(), matches_profile);
            if (file == found.end()) throw std::runtime_error("model unavailable: " + name);
            send({{"type", "identify"}, {"path", file->at("path")}, {"catalog", catalog}});
            const auto model = message("identify", 20s).at("model");
            if (!model.is_object()) throw std::runtime_error("model inspection failed: " + name);
            Settings settings;
            settings.profile = {model.at("id"), model.at("quant"), model.at("revision"),
                                model.at("path"), model.at("sha256")};
            settings.compute = compute;
            settings.language = language;
            settings.gigaam_language = language;
            settings.vocabulary_enabled = true;
            settings.beam_width = beam_width;
            broker_.set_settings(settings, Clock::now());
            const auto confirmed = Clock::now() + 5s;
            while (!broker_.service_ready() && Clock::now() < confirmed) {
                poll();
                std::this_thread::sleep_for(5ms);
            }

            uint64_t session = 0;
            deliveries_.clear();
            check_status(broker_.begin_local(wav.u8string(), Clock::now(), session));
            const auto paths = settings.profile.supports_beam() ? beam_width : 1;
            const auto expected_language = language != "auto" && (settings.profile.nemotron() ||
                settings.profile.gigaam_multilingual_v2()) ? language : std::string{};
            result(session, XSL_VOCAB_NONE, name + " offline", reference, expected_language, paths, expect_ranked);

            settings.early = settings.profile.nemotron() || early_context > 0;
            if (early_context > 0) {
                const bool valid_context = settings.profile.nemotron() ? nemotron_supports_chunk(early_context, UINT32_MAX) :
                    settings.profile.streaming() && gigaam_supports_context(early_context);
                if (!valid_context) throw std::runtime_error("unsupported early context for " + name);
                settings.stream_profiles_ms[settings.profile.id] = early_context;
            }
            settings.load = LoadPolicy::on_activate;
            broker_.set_settings(settings, Clock::now());
            const auto load_deadline = Clock::now() + 2s;
            while (broker_.model_state() == XSL_MODEL_LOADING && Clock::now() < load_deadline) {
                poll();
                std::this_thread::sleep_for(5ms);
            }
            if (broker_.model_state() != XSL_MODEL_READY)
                throw std::runtime_error("loaded model did not report ready after reconfiguration: " + name);
            const auto model_compute = expected_compute;
            const bool model_fallback = expected_fallback;
            if (broker_.actual_compute() != model_compute || broker_.cpu_fallback() != model_fallback)
                throw std::runtime_error("unexpected compute device for " + name + ": " + broker_.actual_compute());
            std::cout << "Compute device: " << model_compute << (model_fallback ? " (fallback)" : "") << '\n';
            injection_ = microphone ? "" : wav.u8string();
            command(XSL_SUBSCRIBE);
            XslString word{"landing gear", 12};
            command(XSL_SET_VOCABULARY, 0, &word, 1);
            deliveries_.clear();
            session = command(XSL_PTT_BEGIN);
            if (microphone) {
                std::cout << "Speak into the default microphone for four seconds.\n" << std::flush;
                const auto end = Clock::now() + 4s;
                while (Clock::now() < end) {
                    poll();
                    std::this_thread::sleep_for(25ms);
                }
            } else {
                wait_for_capture(session);
            }
            command(XSL_PTT_END, session);
            const auto vocabulary = settings.profile.supports_vocabulary() ? XSL_VOCAB_APPLIED : XSL_VOCAB_NONE;
            result(session, vocabulary, name + " PTT", reference, expected_language,
                   settings.early ? 1 : paths, !settings.early && expect_ranked);
            if (microphone) return;
        }
    }

    void verify_model_discovery(const fs::path& folder, const Json& catalog, const std::string& selection) {
        const auto entry = std::find_if(catalog.begin(), catalog.end(), [&](const Json& model) {
            return selection.empty() ? model.at("id") == parakeet_110m_id && model.at("quant") == "Q6_K" :
                matches(model, selection);
        });
        if (entry == catalog.end()) throw std::runtime_error("Missing model discovery fixture");
        const auto original = folder / fs::u8path(entry->at("file").get<std::string>());
        const auto fixture = fs::temp_directory_path() / fs::u8path(
            "xsl modèles " + std::to_string(Clock::now().time_since_epoch().count()));
        if (!fs::create_directory(fixture)) throw std::runtime_error("cannot create test directory");
        struct RemoveFixture {
            fs::path path;
            ~RemoveFixture() { std::error_code error; fs::remove_all(path, error); }
        } cleanup{fixture};
        const auto renamed = fixture / "recognized-without-extension";
        fs::copy_file(original, renamed);
        {
            std::ifstream input(original, std::ios::binary);
            std::ofstream output(fixture / "truncated.gguf", std::ios::binary);
            char header[128];
            input.read(header, sizeof(header));
            output.write(header, input.gcount());
        }
        for (int i = 0; i < 70; ++i)
            std::ofstream(fixture / ("invalid-" + std::to_string(i) + ".gguf"), std::ios::binary) << "GGUF";
        send({{"type", "scan"}, {"path", fixture.u8string()}, {"catalog", catalog}});
        const auto scanned = message("scan", 10s);
        if (!scanned.value("truncated", false)) throw std::runtime_error("missing scan limit indication");
        const auto& items = scanned.at("items");
        const auto expected_state = Profile{entry->at("id"), {}, {}, {}, {}}.fluid() ? "verified" : "candidate";
        bool valid = false, invalid = false;
        for (const auto& item : items) {
            valid |= item.value("id", "") == entry->at("id") && item.value("state", "") == expected_state;
            invalid |= item.value("state", "") == "invalid";
        }
        if (!valid || !invalid) throw std::runtime_error("unexpected renamed/truncated GGUF states");
        send({{"type", "identify"}, {"path", renamed.u8string()}, {"catalog", catalog}});
        const auto result = message("identify", 20s).at("model");
        if (!result.is_object() || result.at("revision") != entry->at("revision"))
            throw std::runtime_error("renamed model changed its identity");
        std::cout << "Renamed and truncated GGUF checks passed\n";
    }

private:
    static bool matches(const Json& entry, const std::string& selection) {
        return selection.empty() ||
               selection == entry.at("id").get<std::string>() + "/" + entry.at("quant").get<std::string>();
    }
    void send(const Json& message) {
        if (!process_.send(message)) throw std::runtime_error("could not send engine command");
    }
    static void check_status(uint32_t status) {
        if (status != XSL_OK) throw std::runtime_error(status_name(status));
    }
    uint64_t command(uint32_t op, uint64_t id = 0, const XslString* terms = nullptr, uint32_t count = 0) {
        XslRequest request{};
        request.version = XSL_ABI_VERSION;
        request.struct_size = sizeof(request);
        request.operation = op;
        request.session = id;
        request.terms = terms;
        request.term_count = count;
        broker_.request(1, request, Clock::now());
        check_status(request.status);
        return request.session;
    }
    void wait_for_capture(uint64_t session) {
        const auto end = Clock::now() + 3s;
        while (Clock::now() < end) {
            poll();
            for (const auto& event : deliveries_) {
                if (event.session == session && event.kind == XSL_CAPTURE_STARTED) return;
                if (event.session == session && event.kind == XSL_RESULT) check_status(event.status);
            }
            std::this_thread::sleep_for(5ms);
        }
        throw std::runtime_error("no CAPTURE_STARTED");
    }
    void result(uint64_t session, uint32_t vocabulary, const std::string& name, Reference reference,
                const std::string& expected_language, int paths, bool expect_ranked) {
        const auto end = Clock::now() + 22s;
        while (Clock::now() < end) {
            poll();
            for (const auto& event : deliveries_) {
                if (event.session != session || event.kind != XSL_RESULT) continue;
                check_status(event.status);
                const auto& text = event.result.at("text").get_ref<const std::string&>();
                if (event.result.at("vocabulary") != vocabulary || text.empty())
                    throw std::runtime_error("unexpected result for " + name);
                if (reference != Reference::none && !matches_reference(text, reference))
                    throw std::runtime_error("reference mismatch for " + name + ": " + text);
                const auto language = event.result.value("language", "");
                if (!expected_language.empty() && language != expected_language)
                    throw std::runtime_error("expected recognition language " + expected_language + " for " + name +
                                             ", got " + language);
                const auto& candidates = event.result.at("candidates");
                if (!candidates.is_array() || candidates.size() > static_cast<size_t>(paths) ||
                    (expect_ranked && candidates.size() < 2) ||
                    (!candidates.empty() && candidates.front() != event.result.at("text")))
                    throw std::runtime_error("unexpected ranked candidates for " + name);
                std::cout << name << " [" << event.result.value("compute_ms", 0)
                          << " ms, " << language << "] " << text << '\n';
                if (candidates.size() > 1) std::cout << "Candidates: " << candidates.dump() << '\n';
                return;
            }
            std::this_thread::sleep_for(5ms);
        }
        throw std::runtime_error("no transcription result for " + name);
    }
    void poll() {
        for (const auto& event : process_.receive()) {
            const auto type = event.value("type", "");
            const auto now = Clock::now();
            if (type == "hello") {
                if (event.value("protocol", 0) != 1) throw std::runtime_error("wrong engine protocol");
                broker_.engine_online(now);
                inbox_.push_back(event);
            } else if (type == "state" || type == "capture" || type == "result" || type == "inference_rejected") {
                broker_.accept(event, now);
            } else if (type != "level" && type != "download_progress") {
                inbox_.push_back(event);
            }
        }
        broker_.tick(Clock::now());
        if (process_.failed()) throw std::runtime_error("engine stopped");
    }
    Process process_;
    Broker broker_;
    std::vector<Json> inbox_;
    std::vector<Delivery> deliveries_;
    std::string injection_;
    Json devices_ = Json::array();
};

int run(const std::vector<fs::path>& args) {
    try {
        const auto option = [&](const char* flag) {
            const auto item = std::find(args.begin(), args.end(), fs::path(flag));
            return item != args.end() && std::next(item) != args.end() ? *std::next(item) : fs::path{};
        };
        const auto engine = option("--engine");
        if (engine.empty()) throw std::runtime_error("--engine is required");
        Check check(engine);
        check.start();
        if (std::find(args.begin(), args.end(), fs::path("--probe")) != args.end()) {
            std::cout << "Engine protocol 1 OK\n";
            return 0;
        }
        if (const auto wav = option("--probe-microphone"); !wav.empty()) {
            check.probe_microphone(wav);
            return 0;
        }
        std::ifstream input(option("--catalog"));
        const auto catalog = Json::parse(input);
        if (!catalog.is_array() || catalog.empty() || !std::all_of(catalog.begin(), catalog.end(), [](const Json& entry) {
            return entry.is_object() && entry.contains("id") && entry.at("id").is_string() &&
                   !entry.at("id").get_ref<const std::string&>().empty() && entry.contains("quant") &&
                   entry.at("quant").is_string() && !entry.at("quant").get_ref<const std::string&>().empty();
        })) throw std::runtime_error("catalog must be a non-empty array of model profiles");
        const auto models = option("--models");
        if (models.empty()) throw std::runtime_error("--models is required");
        const auto selection = option("--profile").u8string();
        if (!selection.empty() && std::none_of(catalog.begin(), catalog.end(), [&](const Json& entry) {
            return selection == entry.at("id").get<std::string>() + "/" + entry.at("quant").get<std::string>();
        })) throw std::runtime_error("unknown profile: " + selection);
        if (std::find(args.begin(), args.end(), fs::path("--fetch")) != args.end())
            check.fetch(models, catalog, selection);
        if (std::find(args.begin(), args.end(), fs::path("--verify-files")) != args.end())
            check.verify_model_discovery(models, catalog, selection);
        const auto wav = option("--wav");
        const bool expect_reference = std::find(args.begin(), args.end(), fs::path("--expect-reference")) != args.end();
        auto reference = expect_reference ? Reference::english : Reference::none;
        if (std::find(args.begin(), args.end(), fs::path("--reference-language")) != args.end()) {
            if (!expect_reference) throw std::runtime_error("--reference-language requires --expect-reference");
            const auto locale = option("--reference-language").u8string();
            if (locale == "fr") reference = Reference::french;
            else if (locale == "es") reference = Reference::spanish;
            else if (locale != "en") throw std::runtime_error("--reference-language expects en, fr or es");
        }
        const bool expect_ranked = std::find(args.begin(), args.end(), fs::path("--expect-ranked")) != args.end();
        if (expect_reference && wav.empty()) throw std::runtime_error("--expect-reference requires --wav");
        if (expect_ranked && wav.empty()) throw std::runtime_error("--expect-ranked requires --wav");
        if (!wav.empty()) {
            const auto microphone = std::find(args.begin(), args.end(), fs::path("--mic")) != args.end();
            if (microphone && expect_reference) throw std::runtime_error("--expect-reference uses file audio");
            const auto compute = option("--compute").u8string();
            const auto language = option("--language").u8string();
            const auto width = option("--beam").u8string();
            if (!width.empty() && (width.size() != 1 || width[0] < '1' || width[0] > '4'))
                throw std::runtime_error("--beam expects 1, 2, 3 or 4");
            if (expect_ranked && (width.empty() || width == "1"))
                throw std::runtime_error("--expect-ranked requires --beam 2, 3 or 4");
            int early_context = 0;
            if (const auto context = option("--early-context").u8string(); !context.empty()) {
                if (context.size() > 4 || context.front() == '0' || context.find_first_not_of("0123456789") != std::string::npos)
                    throw std::runtime_error("--early-context expects a supported duration in milliseconds");
                early_context = std::stoi(context);
            }
            check.transcribe_models(models, catalog, wav, selection, microphone,
                                    compute.empty() ? "cpu" : compute, language.empty() ? "auto" : language,
                                    width.empty() ? 1 : width[0] - '0', reference, expect_ranked, early_context);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
#else
int main(int argc, char** argv) {
#endif
    return run(std::vector<xsl::fs::path>(argv + 1, argv + argc));
}
