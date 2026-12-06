// Minimal protocol peer for testing locale changes during PTT without audio hardware.
#include "core.hpp"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <thread>
#include <unistd.h>

int locale_test_engine() {
    using namespace xsl;
    Json profile = {{"path", "fixture.gguf"}, {"id", parakeet_v2_id}, {"quant", "Q8_0"},
                    {"revision", "fixture"}, {"sha256", std::string(64, 'a')}, {"state", "candidate"}};
    const auto* recovery = std::getenv("XSL_TEST_MODEL_RECOVERY");
    const std::string recovery_case = recovery ? recovery : "";
    const char* trace_path = std::getenv("XSL_TEST_MODEL_TRACE");
    const char* microphone_trace = std::getenv("XSL_TEST_MICROPHONES_TRACE");
    bool first_start = false;
    if (trace_path) {
        first_start = !fs::exists(trace_path);
        std::ofstream(trace_path, std::ios::app) << "start\n";
    }
    auto emit = [](const Json& event) { std::cout << wire_frame(event) << std::flush; };
    if (const auto* mode = std::getenv("XSL_TEST_SUPERVISION")) {
        const std::string_view supervision(mode);
        if (supervision == "silent") {
            Json request;
            while (read_frame(std::cin, request) && request.at("type") != "shutdown") {}
            return 0;
        }
        if (supervision == "bad-hello") {
            emit({{"type", "hello"}, {"protocol", 0}});
            return 0;
        }
    }
    emit({{"type", "hello"}, {"protocol", 1}, {"version", "fixture"}, {"devices", Json::array()}});
    Json cmd;
    Json deferred_identification;
    std::string language;
    bool diagnostic_timings = false;
    bool streamed = false;
    const auto emit_transcript = [&](const Json& session) {
        Json result = {{"type", "result"}, {"status", XSL_OK}, {"session", session},
            {"text", "Heading select."}, {"language", language}, {"vocabulary", XSL_VOCAB_NONE},
            {"capture_ms", 500}, {"compute_ms", 10}, {"streamed", streamed}};
        if (diagnostic_timings)
            result["timings"] = {{"already_loaded", true}, {"audio_ms", 2}, {"encode_ms", 5},
                {"decode_ms", 3}, {"compute", "CPU"}};
        emit(result);
    };
    while (read_frame(std::cin, cmd)) {
        const auto type = cmd.at("type").get<std::string>();
        if (type == "fixture_telemetry_pressure") {
            emit({{"type", "state"}, {"generation", 1}, {"state", XSL_MODEL_READY}});
            emit({{"type", "capture"}, {"session", 1}});
            for (int i = 1; i <= 200; ++i) {
                emit({{"type", "level"}, {"session", i}, {"level", i}});
                emit({{"type", "download_progress"}, {"ticket", i}, {"bytes", i}});
            }
            for (int i = 1; i <= 200; ++i) {
                emit({{"type", "level"}, {"session", 1}, {"level", i}});
                emit({{"type", "download_progress"}, {"ticket", 1}, {"bytes", i}});
            }
            emit({{"type", "result"}, {"session", 1}, {"status", XSL_OK}});
            emit({{"type", "download"}, {"ticket", 1}, {"status", "ok"}});
            return 0;
        }
        if (type == "fixture_control_pressure") {
            emit({{"type", "level"}, {"session", 1}, {"level", 1}});
            for (int i = 1; i <= 126; ++i) emit({{"type", "memory"}, {"ticket", i}});
            emit({{"type", "result"}, {"session", 1}, {"status", XSL_OK}});
            emit({{"type", "level"}, {"session", 2}, {"level", 1}});
            return 0;
        }
        if (type == "fixture_result_then_exit") {
            emit({{"type", "result"}, {"session", 1}, {"status", XSL_CANCELLED}});
            return 0;
        }
        if (type == "configure") {
            const auto scratch = cmd.value("scratch", "");
            if (const auto* trace = std::getenv("XSL_TEST_SCRATCH_TRACE"); trace && !scratch.empty()) {
                std::ofstream(fs::u8path(scratch) / "owned-weights") << "fixture";
                std::ofstream(trace) << scratch;
            }
            const auto path = fs::u8path(cmd.at("path").get<std::string>());
            if (recovery_case == "preferences" && !path.empty())
                std::ofstream(trace_path, std::ios::app) << "configure " << path.filename().u8string() << '\n';
            const auto state = path.empty() || path.filename() == "missing.gguf" ||
                path.filename() == "load-fails.gguf" ? XSL_MODEL_MISSING :
                recovery_case == "restart" && first_start ? XSL_MODEL_LOADING : XSL_MODEL_READY;
            emit({{"type", "state"}, {"generation", cmd.at("generation")}, {"state", state}});
        } else if (type == "scan") {
            auto items = Json::array({profile});
            if (recovery) {
                const auto folder = fs::u8path(cmd.at("path").get<std::string>());
                items.front()["path"] = (folder / "moved.gguf").u8string();
                if (recovery_case == "fallback") {
                    auto alternate = items.front();
                    alternate["id"] = parakeet_v3_id;
                    alternate["path"] = (folder / "load-fails.gguf").u8string();
                    items.push_back(alternate);
                } else if (recovery_case == "preferences") {
                    auto replacement = items.front();
                    replacement["path"] = (folder / "replacement.gguf").u8string();
                    items.insert(items.begin(), replacement);
                }
            }
            emit({{"type", type}, {"ticket", cmd.at("ticket")}, {"status", "ok"}, {"items", items}});
        } else if (type == "identify") {
            Json identified = profile;
            if (recovery) {
                const auto requested = cmd.at("path").get<std::string>();
                const auto name = fs::u8path(requested).filename().u8string();
                std::ofstream(trace_path, std::ios::app) << name << '\n';
                identified["path"] = requested;
                if (name == "load-fails.gguf") identified["id"] = parakeet_v3_id;
                if (name == "missing.gguf") identified = nullptr;
                if (name == "replacement.gguf") identified["sha256"] = std::string(64, 'b');
            }
            Json response = {{"type", type}, {"ticket", cmd.at("ticket")}, {"model", identified}, {"path", cmd.at("path")}};
            if (recovery_case == "preferences" && first_start &&
                fs::u8path(cmd.at("path").get<std::string>()).filename() == "replacement.gguf") {
                deferred_identification = std::move(response);
            } else {
                emit(response);
            }
        } else if (type == "microphones") {
            if (microphone_trace) std::ofstream(microphone_trace, std::ios::app) << '\n';
            emit({{"type", type}, {"items", Json::array()}});
        } else if (type == "begin") {
            if (cmd.value("microphone_test", false)) {
                emit({{"type", "capture"}, {"session", cmd.at("session")}, {"capture_ms", 0}, {"level", 0.0}});
            } else {
                language = cmd.at("language").get<std::string>();
                diagnostic_timings = cmd.value("diagnostic_timings", false);
                streamed = cmd.value("early", false) && cmd.value("wav", "").empty();
                if (cmd.value("wav", "").empty())
                    emit({{"type", "capture"}, {"session", cmd.at("session")},
                          {"first_audio_ns", monotonic_ns()}, {"level", 0.25f}});
                else emit_transcript(cmd.at("session"));
            }
            if (deferred_identification.is_object()) emit(std::exchange(deferred_identification, nullptr));
        } else if (type == "end") {
            emit_transcript(cmd.at("session"));
            if (std::getenv("XSL_TEST_EXIT_AFTER_RESULT")) {
                // Flush the result, close its pipe and simulate a hung helper.
                // Restart must reap this process before removing its scratch files.
                ::close(STDOUT_FILENO);
                std::this_thread::sleep_for(10s);
                return 1;
            }
        } else if (type == "cancel") {
            emit({{"type", "result"}, {"status", XSL_CANCELLED}, {"session", cmd.at("session")}});
        } else if (type == "shutdown") break;
    }
    return 0;
}
