#include "preferences_writer.hpp"
#include "file_lock.hpp"

#include <algorithm>
#include <fstream>

namespace xsl {
namespace {

bool replace_preferences(const fs::path& path, const Json& contents) {
    auto lock_path = path;
    lock_path += ".lock";
    const FileLock lock(lock_path);
    if (!lock) return false;
    const auto text = contents.dump(2, ' ', false, Json::error_handler_t::replace);
    auto temporary = path;
    temporary += ".tmp";
    // Discard an interrupted write before opening a new file.
    std::error_code error;
    const auto type = fs::symlink_status(temporary, error).type();
    if (type != fs::file_type::not_found) {
        if (error || type != fs::file_type::regular || !fs::remove(temporary, error)) return false;
    }
    std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output << text;
    output.close();
    if (output) {
#ifdef _WIN32
        if (MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return true;
#else
        fs::rename(temporary, path, error);
        if (!error) return true;
#endif
    }
    fs::remove(temporary, error);
    return false;
}

} // namespace

int run_preferences_writer(std::istream& input, std::ostream& output) {
    Json request;
    while (read_frame(input, request)) {
        if (request.value("type", "") != "save_preferences") return 1;
        const auto revision = request.at("revision").get<uint64_t>();
        bool saved = false;
        try {
            const auto path = fs::u8path(request.at("path").get<std::string>());
            const auto& contents = request.at("contents");
            saved = path.is_absolute() && contents.is_object() && replace_preferences(path, contents);
        } catch (const std::exception&) {}
        output << wire_frame({{"type", "preferences_saved"}, {"revision", revision}, {"saved", saved}}) << std::flush;
        if (!output) return 1;
    }
    return 0;
}

PreferencesWriter::PreferencesWriter(fs::path path, fs::path executable)
    : path_(fs::absolute(path)), executable_(std::move(executable)),
      worker_([this] { run(); }) {}

PreferencesWriter::~PreferencesWriter() { close(); }

bool PreferencesWriter::close() {
    {
        std::lock_guard lock(mutex_);
        if (!shutdown_deadline_) shutdown_deadline_ = Clock::now() + 350ms;
    }
    changed_.notify_one();
    if (worker_.joinable()) worker_.join();
    const auto final = status();
    return final.saved == final.requested;
}

PreferencesWriter::Status PreferencesWriter::status() const {
    std::lock_guard lock(mutex_);
    return status_;
}

void PreferencesWriter::save(Json contents) {
    {
        std::lock_guard lock(mutex_);
        if (shutdown_deadline_) return;
        pending_ = Update{++status_.requested, std::move(contents)};
    }
    changed_.notify_one();
}

bool PreferencesWriter::write(Process& process, const Update& update) {
    const auto deadline = Clock::now() + 2s;
    if (process.failed() && !process.start()) return false;
    if (!process.send({{"type", "save_preferences"}, {"revision", update.revision},
                       {"path", path_.u8string()}, {"contents", update.contents}})) return false;
    for (;;) {
        const auto inbox = process.drain();
        for (const auto& reply : inbox.frames) {
            const auto& message = reply.message;
            if (message.at("type") == "preferences_saved" &&
                message.value("revision", uint64_t(0)) == update.revision)
                return message.value("saved", false);
        }
        if (inbox.failed || inbox.invalid_protocol) return false;
        std::unique_lock lock(mutex_);
        const auto now = Clock::now();
        const auto limit = std::min(deadline, shutdown_deadline_.value_or(deadline));
        if (now >= limit) {
            lock.unlock();
            process.stop();
            return false;
        }
        changed_.wait_until(lock, std::min(limit, now + 10ms));
    }
}

void PreferencesWriter::run() {
    Process process(executable_, Process::Mode::preferences);
    for (;;) {
        std::optional<Update> next;
        {
            std::unique_lock lock(mutex_);
            changed_.wait(lock, [&] { return shutdown_deadline_ || pending_.has_value(); });
            if (!pending_) return;
            if (shutdown_deadline_ && Clock::now() >= *shutdown_deadline_) {
                status_.completed = pending_->revision;
                pending_.reset();
                return;
            }
            next = std::exchange(pending_, std::nullopt);
        }
        bool saved = false;
        try { saved = write(process, *next); }
        catch (const std::exception&) { process.stop(); }
        std::lock_guard lock(mutex_);
        status_.completed = next->revision;
        if (saved) status_.saved = next->revision;
    }
}

} // namespace xsl
