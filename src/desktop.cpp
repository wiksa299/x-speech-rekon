#include "desktop.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include "core.hpp"

#include <istream>
#include <ostream>
#include <windows.h>
#include <shobjidl.h>
#else
#include <array>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

namespace xsl {

namespace {
constexpr std::size_t max_paste_bytes = 128 * 1024;
}

#ifdef _WIN32
FileSelection browse_path(bool folder, const std::atomic<bool>& stopping) {
    if (stopping) return {};
    if (FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE))) return {{}, true};
    struct Uninitialize { ~Uninitialize() { CoUninitialize(); } } uninitialize;
    IFileDialog* raw = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&raw)))) return {{}, true};
    const auto release = [](auto* value) { if (value) value->Release(); };
    std::unique_ptr<IFileDialog, decltype(release)> dialog(raw, release);
    const auto options = FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_PATHMUSTEXIST |
        (folder ? FOS_PICKFOLDERS : FOS_FILEMUSTEXIST);
    if (FAILED(dialog->SetOptions(options))) return {{}, true};
    const COMDLG_FILTERSPEC filter{L"WAV", L"*.wav"};
    if (!folder && FAILED(dialog->SetFileTypes(1, &filter))) return {{}, true};
    // The shell dialog pumps messages in this STA. Close it on that same thread.
    struct DialogCancellation {
        const std::atomic<bool>& stop;
        IFileDialog* dialog;
    } cancellation{stopping, dialog.get()};
    const auto window = CreateWindowExW(0, L"Static", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE,
                                        nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!window) return {{}, true};
    struct DestroyWindowOnExit { HWND window; ~DestroyWindowOnExit() { DestroyWindow(window); } } cleanup{window};
    SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&cancellation));
    const auto timer = SetTimer(window, 1, 100, +[](HWND owner, UINT, UINT_PTR, DWORD) {
        const auto* state = reinterpret_cast<const DialogCancellation*>(GetWindowLongPtrW(owner, GWLP_USERDATA));
        if (state && state->stop) state->dialog->Close(HRESULT_FROM_WIN32(ERROR_CANCELLED));
    });
    if (!timer) return {{}, true};
    const auto shown = dialog->Show(nullptr);
    KillTimer(window, timer);
    if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return {};
    if (FAILED(shown)) return {{}, true};
    IShellItem* selected = nullptr;
    if (FAILED(dialog->GetResult(&selected))) return {{}, true};
    std::unique_ptr<IShellItem, decltype(release)> item(selected, release);
    PWSTR path = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return {{}, true};
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> text(path, CoTaskMemFree);
    return {std::filesystem::path(text.get()).u8string()};
}

static bool copy_clipboard_text(const std::string& text) {
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.c_str(), -1, nullptr, 0);
    if (!length) return false;
    const auto handle = GlobalAlloc(GMEM_MOVEABLE, static_cast<SIZE_T>(length) * sizeof(wchar_t));
    if (!handle) return false;
    auto* buffer = static_cast<wchar_t*>(GlobalLock(handle));
    const bool converted = buffer &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.c_str(), -1, buffer, length) != 0;
    if (buffer) GlobalUnlock(handle);

    bool copied = false;
    if (converted) {
        const auto owner = CreateWindowExW(0, L"Static", nullptr, 0, 0, 0, 0, 0,
                                          HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
        if (owner && OpenClipboard(owner)) {
            copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, handle);
            CloseClipboard();
        }
        if (owner) DestroyWindow(owner);
    }
    if (!copied) GlobalFree(handle);
    return copied;
}

static std::optional<std::string> paste_clipboard_text() {
    if (!OpenClipboard(nullptr)) return std::nullopt;
    struct CloseOnExit { ~CloseOnExit() { CloseClipboard(); } } close;
    const auto handle = GetClipboardData(CF_UNICODETEXT);
    if (!handle) return std::nullopt;
    const auto* text = static_cast<const wchar_t*>(GlobalLock(handle));
    if (!text) return std::nullopt;
    struct UnlockOnExit { HGLOBAL handle; ~UnlockOnExit() { GlobalUnlock(handle); } } unlock{handle};
    const auto count = std::min(GlobalSize(handle) / sizeof(wchar_t), max_paste_bytes + 1);
    const auto* end = std::find(text, text + count, L'\0');
    if (end == text + count) return std::nullopt;
    if (end == text) return std::string{};
    const auto length = static_cast<int>(end - text);
    const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, length, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0 || static_cast<std::size_t>(bytes) > max_paste_bytes) return std::nullopt;
    std::string result(bytes, '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, length, result.data(), bytes, nullptr, nullptr))
        return std::nullopt;
    return result;
}

namespace {

bool clipboard_chunks(std::string_view text, const std::function<bool(const Json&)>& send) {
    if (text.size() > max_paste_bytes || !valid_utf8(text)) return false;
    while (!text.empty()) {
        size_t count = std::min<size_t>(text.size(), 4096);
        while (count < text.size() && (static_cast<unsigned char>(text[count]) & 0xc0) == 0x80) --count;
        if (!send({{"type", "clipboard_text"}, {"text", text.substr(0, count)}})) return false;
        text.remove_prefix(count);
    }
    return true;
}

bool append_clipboard_chunk(std::string& text, const Json& message) {
    const auto& chunk = message.at("text").get_ref<const std::string&>();
    if (chunk.size() > max_paste_bytes - text.size()) return false;
    text += chunk;
    return true;
}

std::optional<std::string> clipboard_exchange(const std::filesystem::path& helper, const std::atomic<bool>& stopping,
                                              const std::optional<std::string>& copy_text) {
    if (stopping) return {};
    Process process(helper, Process::Mode::clipboard);
    if (!process.start()) return {};
    if (copy_text && !clipboard_chunks(*copy_text, [&](const Json& frame) { return process.send(frame); })) return {};
    if (!process.send({{"type", copy_text ? "clipboard_copy" : "clipboard_paste"}})) return {};

    const auto deadline = Clock::now() + 2s;
    std::string text;
    while (!stopping && Clock::now() < deadline) {
        auto inbox = process.drain();
        for (const auto& frame : inbox.frames) {
            const auto& message = frame.message;
            if (message.at("type") == "clipboard_done")
                return message.at("ok") == true ? std::optional<std::string>(std::move(text)) : std::nullopt;
            if (copy_text || message.at("type") != "clipboard_text" || !append_clipboard_chunk(text, message)) return {};
        }
        if (inbox.failed) break;
        std::this_thread::sleep_for(5ms);
    }
    return {};
}

} // namespace

int run_clipboard_helper(std::istream& input, std::ostream& output) {
    const auto send = [&](const Json& frame) -> bool { return bool(output << wire_frame(frame)); };
    std::string text;
    Json request;
    while (read_frame(input, request)) {
        const auto& type = request.at("type");
        if (type == "clipboard_text" && append_clipboard_chunk(text, request)) continue;
        if (type == "clipboard_copy") {
            return send({{"type", "clipboard_done"}, {"ok", copy_clipboard_text(text)}}) ? 0 : 1;
        }
        if (type == "clipboard_paste" && text.empty()) {
            const auto pasted = paste_clipboard_text();
            const bool ok = pasted && clipboard_chunks(*pasted, send);
            return send({{"type", "clipboard_done"}, {"ok", ok}}) ? 0 : 1;
        }
        return 1;
    }
    return 1;
}
#else

namespace {
constexpr int command_unavailable = -1;
constexpr int command_failed = -2;

int run_tool(std::vector<const char*> args, FILE* input, FILE* output,
             const std::atomic<bool>& stopping, std::chrono::milliseconds timeout = {},
             std::size_t max_output = 0, bool own_group = false) {
    if (stopping) return command_failed;
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions) != 0) return command_failed;
    const auto redirect = [&](FILE* file, int descriptor, int flags) {
        return file ? posix_spawn_file_actions_adddup2(&actions, fileno(file), descriptor) :
                      posix_spawn_file_actions_addopen(&actions, descriptor, "/dev/null", flags, 0);
    };
    pid_t child = -1;
    int launched = 0;
    if (redirect(input, STDIN_FILENO, O_RDONLY) || redirect(output, STDOUT_FILENO, O_WRONLY) ||
        redirect(nullptr, STDERR_FILENO, O_WRONLY)) {
        launched = EIO;
    } else {
        std::vector<char*> argv;
        for (auto* arg : args) argv.push_back(const_cast<char*>(arg));
        argv.push_back(nullptr);
#ifdef __APPLE__
        auto* environment = *_NSGetEnviron();
#else
        auto* environment = environ;
#endif
        if (own_group) {
            posix_spawnattr_t group;
            launched = posix_spawnattr_init(&group);
            if (!launched) {
                launched = posix_spawnattr_setpgroup(&group, 0);
                if (!launched) launched = posix_spawnattr_setflags(&group, POSIX_SPAWN_SETPGROUP);
                if (!launched) launched = posix_spawnp(&child, argv.front(), &actions, &group, argv.data(), environment);
                posix_spawnattr_destroy(&group);
            }
        } else {
            launched = posix_spawnp(&child, argv.front(), &actions, nullptr, argv.data(), environment);
        }
    }
    posix_spawn_file_actions_destroy(&actions);
    if (launched) return launched == ENOENT ? command_unavailable : command_failed;

    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    int status = 0;
    for (;;) {
        const pid_t result = waitpid(child, &status, WNOHANG);
        if (result == child) return WIFEXITED(status) ? WEXITSTATUS(status) : command_failed;
        if (result < 0 && errno != EINTR) return command_failed;
        struct stat info{};
        const bool oversized = output && max_output && fstat(fileno(output), &info) == 0 && info.st_size >= 0 &&
            static_cast<std::uintmax_t>(info.st_size) > max_output;
        if (oversized || stopping ||
            (timeout.count() && std::chrono::steady_clock::now() >= deadline)) {
            kill(own_group ? -child : child, SIGKILL);
            while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            return command_failed;
        }
        std::this_thread::sleep_for(15ms);
    }
}

struct CloseFile {
    void operator()(FILE* file) const { std::fclose(file); }
};
using TemporaryFile = std::unique_ptr<FILE, CloseFile>;
}

FileSelection browse_path(bool folder, const std::atomic<bool>& stopping) {
#ifndef __APPLE__
    if (folder || (!std::getenv("DISPLAY") && !std::getenv("WAYLAND_DISPLAY"))) return {{}, true};
#endif
    TemporaryFile output(std::tmpfile());
    if (!output) return {{}, true};
#ifdef __APPLE__
    const char* selection = folder ? "return POSIX path of (choose folder)" : "return POSIX path of (choose file)";
    const int result = run_tool({"/usr/bin/osascript", "-e", "try", "-e", selection,
        "-e", "on error number -128", "-e", "return \"\"", "-e", "end try"},
        nullptr, output.get(), stopping);
#else
    int result = run_tool({"zenity", "--file-selection", "--file-filter=WAV | *.wav *.WAV"},
                          nullptr, output.get(), stopping);
    if (result == command_unavailable) {
        result = run_tool({"kdialog", "--getopenfilename", ".", "*.wav *.WAV|WAV"},
                          nullptr, output.get(), stopping);
    }
    if (result == 1) return {};
#endif
    if (result != 0 || std::fseek(output.get(), 0, SEEK_SET) != 0) return {{}, true};
    std::array<char, 16384> bytes{};
    const auto count = std::fread(bytes.data(), 1, bytes.size(), output.get());
    if (!count || count == bytes.size() || std::ferror(output.get())) return {{}, true};
    std::string path(bytes.data(), count);
    if (path.back() == '\n') path.pop_back();
    return {std::move(path)};
}

static bool copy_clipboard_text(const std::string& text, const std::atomic<bool>& stopping) {
    if (stopping) return false;
    TemporaryFile input(std::tmpfile());
    if (!input || std::fwrite(text.data(), 1, text.size(), input.get()) != text.size()) return false;
    const auto copy = [&](std::vector<const char*> command) {
        return std::fseek(input.get(), 0, SEEK_SET) == 0 &&
               run_tool(std::move(command), input.get(), nullptr, stopping, std::chrono::seconds(3), 0, true) == 0;
    };
#ifdef __APPLE__
    return copy({"/usr/bin/env", "LC_ALL=en_US.UTF-8", "/usr/bin/pbcopy"});
#else
    return (std::getenv("WAYLAND_DISPLAY") && copy({"wl-copy", "--type", "text/plain;charset=utf-8"})) ||
           (std::getenv("DISPLAY") && copy({"xclip", "-selection", "clipboard", "-in", "-silent"}));
#endif
}

static std::optional<std::string> paste_clipboard_text(const std::atomic<bool>& stopping) {
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    const auto paste = [&](std::vector<const char*> command) -> std::optional<std::string> {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        if (stopping || remaining.count() <= 0) return std::nullopt;
        TemporaryFile output(std::tmpfile());
        if (!output || fcntl(fileno(output.get()), F_SETFD, FD_CLOEXEC) < 0 ||
            run_tool(std::move(command), nullptr, output.get(), stopping, remaining, max_paste_bytes, true) != 0 ||
            std::fseek(output.get(), 0, SEEK_SET) != 0)
            return std::nullopt;
        std::string text(max_paste_bytes + 1, '\0');
        const auto count = std::fread(text.data(), 1, text.size(), output.get());
        if (count > max_paste_bytes || std::ferror(output.get())) return std::nullopt;
        text.resize(count);
        if (text.find('\0') != std::string::npos) return std::nullopt;
        return text;
    };
#ifdef __APPLE__
    return paste({"/usr/bin/env", "LC_ALL=en_US.UTF-8", "/usr/bin/pbpaste", "-Prefer", "txt"});
#else
    if (std::getenv("WAYLAND_DISPLAY")) {
        auto text = paste({"wl-paste", "--no-newline", "--type", "text"});
        if (text) return text;
    }
    if (std::getenv("DISPLAY")) return paste({"xclip", "-selection", "clipboard", "-out", "-target", "UTF8_STRING"});
    return std::nullopt;
#endif
}
#endif

bool ClipboardTask::start(std::optional<std::string> copy_text) {
    if (busy() || stopping_) return false;
    try {
        result_ = std::async(std::launch::async,
            [this, copy_text = std::move(copy_text)]() -> std::optional<std::string> {
#ifdef _WIN32
                return clipboard_exchange(helper_, stopping_, copy_text);
#else
                if (!copy_text) return paste_clipboard_text(stopping_);
                return copy_clipboard_text(*copy_text, stopping_) ? std::optional<std::string>("") : std::nullopt;
#endif
            });
        return true;
    } catch (const std::system_error&) {
        return false;
    }
}

bool ClipboardTask::poll(std::optional<std::string>& result) {
    if (!busy() || result_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
    try { result = result_.get(); }
    catch (const std::exception&) { result.reset(); }
    return true;
}

void ClipboardTask::stop() {
    stopping_ = true;
    if (busy()) result_.wait();
}

} // namespace xsl
