#pragma once

#include "xspeech_listen.h"
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace xsl {

using Json = nlohmann::json;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr size_t max_frame = 65536;
constexpr int local_client = -2;
constexpr int microphone_client = -3;
constexpr uint32_t sample_rate = 16000;
constexpr uint32_t max_samples = 30 * sample_rate;
constexpr uint32_t microphone_test_seconds = 10;
constexpr uint32_t max_result_size = XSL_MAX_TEXT_BYTES;
int default_cpu_threads(unsigned available);

std::string status_name(uint32_t status);
bool valid_utf8(std::string_view input);
bool read_frame(std::istream& stream, Json& message);
std::string wire_frame(const Json& message);

inline int64_t monotonic_ns(Clock::time_point time = Clock::now()) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
}

inline Clock::time_point monotonic_time(int64_t nanoseconds) {
    return Clock::time_point(std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(nanoseconds)));
}

struct EngineFrame {
    Json message;
    Clock::time_point received;
};

struct EngineInbox {
    std::vector<EngineFrame> frames;
    bool failed;
    bool invalid_protocol = false;
};

uint64_t protocol_id(const Json& message, const char* field);

struct InferenceEvent {
    enum class Kind { state, configure_rejected, unload_rejected, capture, level, result };

    static std::optional<InferenceEvent> parse(const Json& message);
    Kind kind;
    uint64_t id;
    uint32_t code = 0;
};

class Process {
public:
    enum class Mode {
        engine, preferences,
#ifdef _WIN32
        clipboard,
#endif
    };
    explicit Process(fs::path executable, Mode mode = Mode::engine);
    ~Process();
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;
    bool start();
    bool send(const Json& message);
    std::vector<Json> receive();
    EngineInbox drain();
    bool failed() const;
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

inline constexpr char parakeet_v2_id[] = "parakeet-tdt-0.6b-v2";
inline constexpr char parakeet_v3_id[] = "parakeet-tdt-0.6b-v3";
inline constexpr char parakeet_110m_id[] = "parakeet-tdt_ctc-110m";
inline constexpr char parakeet_ultra_id[] = "parakeet-ultra";
inline constexpr char gigaam_v4_id[] = "gigaam-v4-e2e-rnnt";
inline constexpr char gigaam_multilingual_v2_id[] = "gigaam-multilingual-v2-e2e-rnnt";
inline constexpr char granite_multilingual_id[] = "granite-speech-5.0-470m-turboctc-multilingual";
inline constexpr char nemotron_id[] = "nemotron-3.5-asr-streaming-0.6b";
inline constexpr char fluid_mini_id[] = "fluid-speech-mini";
inline constexpr char fluid_pro_id[] = "fluid-speech-pro";
inline constexpr int nemotron_frame_ms = 80;
inline constexpr unsigned nemotron_context_count = 32;
inline constexpr uint32_t nemotron_catalog_contexts = (1u << 0) | (1u << 3) | (1u << 6) | (1u << 13);
inline constexpr int gigaam_contexts_ms[] = {160, 320, 640};
inline constexpr int gigaam_default_context_ms = 320;

inline bool gigaam_supports_context(int ms) {
    for (const int context : gigaam_contexts_ms) if (context == ms) return true;
    return false;
}

inline bool nemotron_supports_chunk(int ms, uint32_t mask) {
    if (ms <= 0 || ms % nemotron_frame_ms != 0) return false;
    const auto index = static_cast<unsigned>(ms / nemotron_frame_ms - 1);
    return index < nemotron_context_count && (mask & (uint32_t{1} << index));
}

enum class VocabularyBias { unsupported, adjustable_weight };

struct ModelInfo {
    const char* id;
    const char* label;
    const char* decoder_head;
    const char* description_key;
    bool beam;
    VocabularyBias vocabulary_bias;
    bool streaming, english_only;
};

inline constexpr ModelInfo model_options[] = {
    {parakeet_v3_id, "Parakeet v3", "TDT", "model_description_parakeet_v3", true, VocabularyBias::adjustable_weight, false, false},
    {parakeet_v2_id, "Parakeet v2", "TDT", "model_description_parakeet_v2", true, VocabularyBias::adjustable_weight, false, true},
    {parakeet_110m_id, "Parakeet 110M", "TDT", "model_description_parakeet_110m", true, VocabularyBias::adjustable_weight, false, true},
    {parakeet_ultra_id, "Parakeet Ultra", "TDT", "model_description_parakeet_ultra", false, VocabularyBias::adjustable_weight, false, false},
    {gigaam_v4_id, "GigaAM v4", "RNN-T", "model_description_gigaam_v4", true, VocabularyBias::adjustable_weight, true, false},
    {gigaam_multilingual_v2_id, "GigaAM Multilingual v2", "RNN-T", "model_description_gigaam_multilingual_v2", false, VocabularyBias::adjustable_weight, true, false},
    {granite_multilingual_id, "Granite Speech 5.0 TurboCTC 470M", "CTC", "model_description_granite_multilingual", false, VocabularyBias::adjustable_weight, false, false},
    {nemotron_id, "Nemotron 3.5 Streaming", "RNN-T", "model_description_nemotron", false, VocabularyBias::adjustable_weight, true, false},
    {fluid_mini_id, "Fluid Speech Mini", "TDT", "model_description_fluid_mini", true, VocabularyBias::adjustable_weight, false, true},
    {fluid_pro_id, "Fluid Speech Pro", "TDT", "model_description_fluid_pro", true, VocabularyBias::adjustable_weight, false, false},
};

inline const ModelInfo* find_model_info(std::string_view id) {
    for (const auto& model : model_options)
        if (id == model.id) return &model;
    return nullptr;
}

inline const char* model_label(std::string_view id) {
    const auto* model = find_model_info(id);
    return model ? model->label : "—";
}

struct Profile {
    std::string id;
    std::string quant;
    std::string revision;
    std::string path;
    std::string sha256;
    bool parakeet_v2() const { return id == parakeet_v2_id; }
    bool nemotron() const { return id == nemotron_id; }
    bool gigaam_multilingual_v2() const { return id == gigaam_multilingual_v2_id; }
    bool supports_reduced_cpu_memory() const {
        return id == parakeet_v2_id || id == parakeet_v3_id || id == parakeet_110m_id || nemotron();
    }
    bool fluid() const { return id == fluid_mini_id || id == fluid_pro_id; }
    bool supports_beam() const { const auto* model = info(); return model && model->beam; }
    bool supports_vocabulary_weight() const {
        const auto* model = info();
        return model && model->vocabulary_bias == VocabularyBias::adjustable_weight;
    }
    bool supported() const { return info() != nullptr; }
    bool english_only() const { const auto* model = info(); return model && model->english_only; }
    bool supports_vocabulary() const {
        const auto* model = info();
        return model && model->vocabulary_bias != VocabularyBias::unsupported;
    }
    bool streaming() const { const auto* model = info(); return model && model->streaming; }
    const ModelInfo* info() const { return find_model_info(id); }
    bool available() const { return !path.empty(); }
};

enum class LoadPolicy { on_use, on_activate };
enum class UnloadPolicy { after_use, on_deactivate, after_idle };

struct Settings {
    Profile profile;
    std::string microphone;
    std::string compute = "cpu";
    std::string language = "auto";
    std::string gigaam_language = "auto";
    std::map<std::string, int> stream_profiles_ms;
    LoadPolicy load = LoadPolicy::on_use;
    UnloadPolicy unload = UnloadPolicy::after_idle;
    int idle_minutes = 5;
    int cpu_threads = 0;
    bool reduce_cpu_memory = false;
    int beam_width = 1;
    bool vocabulary_enabled = true;
    float vocabulary_weight = -1.0f;
    bool early = false;
    bool gigaam_prefer_english = false;
    bool prepare_microphone = false;

    bool lexical_bias_enabled() const {
        return profile.supports_vocabulary() && vocabulary_enabled &&
            (!profile.supports_vocabulary_weight() || vocabulary_weight != 0.0f);
    }
};

struct Delivery {
    int client;
    uint32_t kind;
    uint32_t status;
    uint64_t session;
    uint32_t stage = XSL_STAGE_NONE;
    Json result = Json::object();
    uint64_t subscription = 0;
};

class Broker {
public:
    using Send = std::function<bool(const Json&)>;
    using Deliver = std::function<void(const Delivery&)>;
    Broker(Send send, Deliver deliver);
    void request(int sender, XslRequest& request, Clock::time_point now);
    void accept(const Json& event, Clock::time_point now);
    void accept(InferenceEvent event, const Json& payload, Clock::time_point now);
    bool tracks(InferenceEvent event) const;
    void tick(Clock::time_point now);
    void set_settings(Settings settings, Clock::time_point now, bool reidentify = false);
    void engine_online(Clock::time_point now);
    void restore_last_good(Profile profile) { last_good_ = std::move(profile); }
    const Profile& last_good() const { return last_good_; }
    void engine_lost(Clock::time_point now, uint32_t unavailable = XSL_ENGINE_RESTARTING);
    void shutdown();
    void forget(int client, Clock::time_point now);
    uint32_t begin_local(std::string wav, Clock::time_point now, uint64_t& session);
    uint32_t end_local(uint64_t session, Clock::time_point now);
    void cancel_local(Clock::time_point now);
    uint32_t begin_microphone_test(Clock::time_point now, uint64_t& session);
    uint32_t end_microphone_test(uint64_t session, Clock::time_point now);
    void cancel_microphone_test(Clock::time_point now);
    bool busy() const { return active_.has_value(); }
    bool ready() const { return ready_; }
    bool service_ready() const {
        return ready_ && configuration_ == Configuration::confirmed && !draining_session_ && !unload_deadline_;
    }
    std::optional<int> active_client(uint64_t session) const {
        if (active_ && active_->id == session) return active_->client;
        return {};
    }
    uint32_t service_status() const { return service_ready() ? uint32_t(XSL_OK) : engine_unavailable_; }
    bool restart_due(Clock::time_point now) const;
    bool preload_timed_out(Clock::time_point now) const;
    void defer_preload(bool value) { preload_deferred_ = value; }
    bool preload_deferred() const { return preload_deferred_; }
    bool restoring_profile() const { return rollback_pending_; }
    bool take_profile_restored() { return std::exchange(rollback_confirmed_, false); }
    void allow_profile_rollback(bool allowed) { rollback_allowed_ = allowed; }
    uint32_t model_state() const { return model_state_; }
    const std::string& actual_compute() const { return actual_compute_; }
    bool cpu_fallback() const { return cpu_fallback_; }
    uint64_t gpu_weight_bytes() const { return gpu_weight_bytes_; }
    std::optional<uint32_t> nemotron_chunk_mask() const { return nemotron_chunk_mask_; }
    const Settings& settings() const { return settings_; }
    const Profile& requested_profile() const { return pending_ ? pending_->profile : settings_.profile; }
    uint64_t subscription(int client) const;
    void expire_session(Clock::time_point now);

private:
    enum class Configuration { awaiting_state, preloading, confirmed };
    struct Session {
        int client;
        uint64_t id;
        Clock::time_point accepted;
        Clock::time_point deadline;
        Profile profile;
        bool captured = false;
        bool released = false;
    };

    uint32_t begin(int client, std::string wav, Clock::time_point now, uint64_t& session);
    uint32_t release(int client, uint64_t session, Clock::time_point now);
    void finish(uint32_t status, uint32_t stage, Json result, Clock::time_point now);
    void configure(Clock::time_point now);
    void send_configuration(Clock::time_point now);
    bool should_preload() const;
    void configure_audio(Clock::time_point now);
    void abort_session(uint32_t status, uint32_t stage, Clock::time_point now);
    void recover_profile(Clock::time_point now);
    void unload(Clock::time_point now);
    void status(XslRequest&) const;

    Send send_;
    Deliver deliver_;
    Settings settings_;
    std::optional<Settings> pending_;
    bool pending_reidentify_ = false;
    Profile last_good_;
    std::optional<Session> active_;
    struct Subscription {
        uint64_t id;
        std::vector<std::string> terms;
    };
    std::map<int, Subscription> subscribers_;
    uint64_t next_subscription_ = 0;
    Clock::time_point last_use_{};
    uint64_t next_session_ = 0;
    uint64_t generation_ = 0;
    uint32_t model_state_ = XSL_MODEL_MISSING;
    uint32_t engine_unavailable_ = XSL_ENGINE_RESTARTING;
    std::string actual_compute_;
    bool cpu_fallback_ = false;
    bool reduced_cpu_memory_ = false;
    uint64_t gpu_weight_bytes_ = 0;
    std::optional<uint32_t> nemotron_chunk_mask_;
    bool ready_ = false;
    Configuration configuration_ = Configuration::awaiting_state;
    bool preload_deferred_ = false, rollback_allowed_ = true;
    bool rollback_pending_ = false, rollback_confirmed_ = false;
    uint64_t draining_session_ = 0;
    std::optional<Clock::time_point> configure_retry_, audio_retry_, unload_retry_, unload_deadline_;
    Clock::time_point drain_deadline_{}, configure_deadline_{};
};

} // namespace xsl
