#pragma once

#include <atomic>
#include <filesystem>
#include <future>
#include <iosfwd>
#include <optional>
#include <string>
#include <utility>

namespace xsl {

struct FileSelection {
    std::string path;
    bool failed = false;
};

FileSelection browse_path(bool folder, const std::atomic<bool>& stopping);

class ClipboardTask {
public:
    explicit ClipboardTask(std::filesystem::path helper) : helper_(std::move(helper)) {}
    ~ClipboardTask() { stop(); }

    bool start(std::optional<std::string> copy_text);
    bool busy() const { return result_.valid(); }
    bool poll(std::optional<std::string>& result);
    void stop();

private:
    std::filesystem::path helper_;
    std::atomic<bool> stopping_{false};
    std::future<std::optional<std::string>> result_;
};

#ifdef _WIN32
int run_clipboard_helper(std::istream& input, std::ostream& output);
#endif

} // namespace xsl
