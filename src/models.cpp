#include "models.hpp"
#include "file_lock.hpp"

#include <gguf.h>
#include <ggml.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <system_error>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#else
#include <curl/curl.h>
#include <sys/stat.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <fcntl.h>
#include <linux/fs.h>
#include <openssl/evp.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif
#endif

namespace xsl {
namespace {

constexpr char download_lock[] = ".xsl-download.lock";
constexpr char download_partial[] = ".xsl-download.part";

bool remove_download_partial(const fs::path& path) {
    std::error_code error;
    const auto type = fs::symlink_status(path, error).type();
    if (type == fs::file_type::not_found) return true;
    return type == fs::file_type::regular && !error && fs::remove(path, error);
}

bool stale_download_partial(const fs::directory_entry& item, const Json& catalog) {
    const auto filename = item.path().filename().u8string();
    if (filename == download_partial) return true;
    const auto separator = filename.rfind('.', filename.size() - 6);
    if (separator == std::string::npos) return false;
    const auto timestamp = std::string_view(filename).substr(separator + 1, filename.size() - separator - 6);
    if (timestamp.empty() || timestamp.find_first_not_of("0123456789") != std::string_view::npos) return false;
    const auto model = std::string_view(filename).substr(0, separator);
    const bool known = std::any_of(catalog.begin(), catalog.end(), [&](const Json& entry) {
        const auto file = entry.find("file");
        return file != entry.end() && file->is_string() &&
            std::string_view(file->get_ref<const std::string&>()) == model;
    });
    if (!known) return false;
    // Older builds did not lock the directory. Give any remaining transfers time to finish.
    std::error_code error;
    const auto modified = item.last_write_time(error);
    return !error && fs::file_time_type::clock::now() - modified >= 24h;
}

#ifdef _WIN32
struct Digest {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    Digest() {
        if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0)
            BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
    }
    ~Digest() {
        if (hash) BCryptDestroyHash(hash);
        if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    }
    bool add(char* data, size_t size) {
        return hash && BCryptHashData(hash, reinterpret_cast<PUCHAR>(data), ULONG(size), 0) == 0;
    }
    bool finish(unsigned char* out) { return hash && BCryptFinishHash(hash, out, 32, 0) == 0; }
};
#elif defined(__APPLE__)
struct Digest {
    CC_SHA256_CTX context{};
    bool ready = CC_SHA256_Init(&context) == 1;
    bool add(char* data, size_t size) { return ready && CC_SHA256_Update(&context, data, CC_LONG(size)) == 1; }
    bool finish(unsigned char* out) { return ready && CC_SHA256_Final(out, &context) == 1; }
};
#else
struct Digest {
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    bool ready = context && EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1;
    ~Digest() { EVP_MD_CTX_free(context); }
    bool add(char* data, size_t size) { return ready && EVP_DigestUpdate(context, data, size) == 1; }
    bool finish(unsigned char* out) { return ready && EVP_DigestFinal_ex(context, out, nullptr) == 1; }
};
#endif

std::string hex_digest(Digest& digest) {
    unsigned char raw[32];
    if (!digest.finish(raw)) return {};
    static constexpr char hex[] = "0123456789abcdef";
    std::string text;
    for (const auto byte : raw) {
        text.push_back(hex[byte >> 4]);
        text.push_back(hex[byte & 15]);
    }
    return text;
}

std::string file_digest(const fs::path& path, const std::atomic<bool>& stop) {
    std::ifstream input(path, std::ios::binary);
    Digest digest;
    std::vector<char> block(256 * 1024);
    while (!stop && input) {
        input.read(block.data(), block.size());
        if (!digest.add(block.data(), size_t(input.gcount()))) return {};
    }
    return !stop && input.eof() && !input.bad() ? hex_digest(digest) : std::string{};
}

size_t read_metadata(void* userdata, void* data, uint64_t offset, size_t count) {
    constexpr uint64_t limit = 32 * 1024 * 1024;
    if (offset > limit || count > limit - offset) return 0;
    auto& input = *static_cast<std::ifstream*>(userdata);
    input.clear();
    if (input.tellg() != std::streamoff(offset)) input.seekg(std::streamoff(offset));
    input.read(static_cast<char*>(data), count);
    return size_t(input.gcount());
}

std::string meta(const gguf_context* context, const char* name) {
    const auto index = gguf_find_key(context, name);
    return index >= 0 && gguf_get_kv_type(context, index) == GGUF_TYPE_STRING ?
        gguf_get_val_str(context, index) : "";
}

bool granite_multilingual(const gguf_context* context) {
    constexpr std::string_view languages[] = {"en", "fr", "de", "es", "pt", "it", "ja"};
    const auto index = gguf_find_key(context, "general.languages");
    if (meta(context, "tokenizer.ggml.model") != "bpe" || index < 0 ||
        gguf_get_kv_type(context, index) != GGUF_TYPE_ARRAY || gguf_get_arr_type(context, index) != GGUF_TYPE_STRING ||
        gguf_get_arr_n(context, index) != std::size(languages)) return false;
    return std::all_of(std::begin(languages), std::end(languages), [&](std::string_view wanted) {
        for (size_t i = 0; i < std::size(languages); ++i) {
            if (wanted == gguf_get_arr_str(context, index, i)) return true;
        }
        return false;
    });
}

Json inspect(const fs::path& path, const Json& catalog) {
    std::ifstream input(path, std::ios::binary);
    char signature[4];
    if (!input.read(signature, sizeof(signature))) return {};
    if (std::string_view(signature, 4) != "GGUF") return {};
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec) return {};
    Json answer = {{"path", path.u8string()}, {"bytes", size}, {"state", "incompatible"}};
    std::unique_ptr<gguf_context, decltype(&gguf_free)> context(
        gguf_init_from_callback(read_metadata, &input, 0, size, {true, nullptr}), gguf_free);
    if (!context) {
        answer["state"] = "invalid";
        return answer;
    }
    const auto* gguf = context.get();
    const auto architecture = meta(gguf, "general.architecture");
    const auto variant = meta(gguf, "stt.variant");
    std::string id;
    if (architecture == "parakeet" && variant == "tdt-0.6b-v2") id = parakeet_v2_id;
    if (architecture == "parakeet" && variant == "tdt-0.6b-v3") id = parakeet_v3_id;
    if (architecture == "parakeet" && variant == "tdt_ctc-110m") id = parakeet_110m_id;
    if (architecture == "parakeet" && variant == "tdt-0.6b-ultra") id = parakeet_ultra_id;
    if (architecture == "gigaam" && (variant == gigaam_v4_id || variant == gigaam_multilingual_v2_id)) id = variant;
    if (architecture == "granite_speech5_ctc" && variant == "granite-speech-5.0-470m-turboctc" &&
        granite_multilingual(gguf)) id = granite_multilingual_id;
    if (architecture == "parakeet" && variant == nemotron_id) id = nemotron_id;
    if (architecture == "parakeet" && variant.empty()) {
        const auto name = meta(gguf, "general.name");
        if (name == "fluid-speech-mini") id = fluid_mini_id;
        if (name == "Fluid Speech Pro") id = fluid_pro_id;
        const auto clean = gguf_find_key(gguf, "parakeet.fluid_clean_mode");
        if (clean >= 0 && gguf_get_kv_type(gguf, clean) == GGUF_TYPE_BOOL &&
            !gguf_get_val_bool(gguf, clean) && gguf_find_tensor(gguf, "encoder.fv_insert.ln.weight") >= 0)
            id = fluid_pro_id;
    }
    if (!Profile{id, {}, {}, {}, {}}.supported()) return answer;
    const auto type_key = gguf_find_key(gguf, "general.file_type");
    const uint32_t type = type_key >= 0 && gguf_get_kv_type(gguf, type_key) == GGUF_TYPE_UINT32 ?
        gguf_get_val_u32(gguf, type_key) : UINT32_MAX;
    bool q2 = false, q4 = false, q6 = false, q8 = false;
    const auto start = gguf_get_data_offset(gguf);
    const auto tensors = gguf_get_n_tensors(gguf);
    if (!tensors || start >= size) {
        answer["state"] = "invalid";
        return answer;
    }
    for (int64_t i = 0; i < tensors; ++i) {
        const auto offset = gguf_get_tensor_offset(gguf, i);
        const auto length = gguf_get_tensor_size(gguf, i);
        if (offset > size - start || length > size - start - offset) {
            answer["state"] = "invalid";
            return answer;
        }
        const auto tensor_type = gguf_get_tensor_type(gguf, i);
        q2 |= tensor_type == GGML_TYPE_Q2_K;
        q4 |= tensor_type == GGML_TYPE_Q4_K;
        q6 |= tensor_type == GGML_TYPE_Q6_K;
        q8 |= tensor_type == GGML_TYPE_Q8_0;
    }
    std::string quant;
    if (type == 7 && q8 && !q4 && !q6) quant = "Q8_0";
    if (type == 15 && q4) quant = "Q4_K_M";
    if (type == 18 && q6 && !q4) quant = "Q6_K";
    if (id == fluid_mini_id && q2 && q4) quant = "Q2_K/Q4_K";
    if (id == fluid_pro_id && !q2 && !q6) {
        // CrispASR stores the GGML tensor type in general.file_type.
        if (type == GGML_TYPE_Q4_K && q4) quant = "Q4_K";
        if (q8 && !q4) quant = "Q8_0";
    }
    for (const auto& entry : catalog) {
        if (id != entry.at("id") || quant != entry.at("quant")) continue;
        if (Profile{id, {}, {}, {}, {}}.fluid() && size != entry.at("bytes")) {
            const auto previous = entry.find("previous");
            if (previous == entry.end() || !previous->is_object() || size != previous->at("bytes")) continue;
            answer["previous"] = true;
        }
        answer["state"] = "candidate";
        answer["id"] = id;
        answer["quant"] = quant;
        break;
    }
    return answer;
}

struct Transfer {
    std::ofstream output;
    Digest digest;
    const std::atomic<bool>& stop;
    const std::function<void(uint64_t)>& progress;
    uint64_t limit;
    uint64_t received = 0;
    Clock::time_point last_progress{};

    bool write(char* data, size_t size) {
        if (stop || size > limit - received || !digest.add(data, size)) return false;
        output.write(data, size);
        if (!output) return false;
        received += size;
        const auto now = Clock::now();
        if (now - last_progress >= 200ms || received == limit) {
            last_progress = now;
            progress(received);
        }
        return true;
    }
};

#ifdef _WIN32
struct HttpHandle {
    HINTERNET handle;
    ~HttpHandle() { if (handle) WinHttpCloseHandle(handle); }
    explicit operator bool() const { return handle != nullptr; }
};
bool get(const std::string& url, Transfer& transfer) {
    const auto wide = fs::u8path(url).wstring();
    URL_COMPONENTS components{};
    components.dwStructSize = sizeof(components);
    components.dwHostNameLength = DWORD(-1);
    components.dwUrlPathLength = DWORD(-1);
    components.dwExtraInfoLength = DWORD(-1);
    if (!WinHttpCrackUrl(wide.c_str(), DWORD(wide.size()), 0, &components) ||
        components.nScheme != INTERNET_SCHEME_HTTPS) return false;
    const std::wstring host(components.lpszHostName, components.dwHostNameLength);
    std::wstring path(components.lpszUrlPath, components.dwUrlPathLength);
    if (components.dwExtraInfoLength) path.append(components.lpszExtraInfo, components.dwExtraInfoLength);

    HttpHandle session{WinHttpOpen(L"X-Speech-Listen/0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0)};
    if (!session || !WinHttpSetTimeouts(session.handle, 5000, 5000, 5000, 3000)) return false;
    HttpHandle connection{WinHttpConnect(session.handle, host.c_str(), components.nPort, 0)};
    if (!connection) return false;
    HttpHandle request{WinHttpOpenRequest(connection.handle, L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)};
    if (!request) return false;
    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    DWORD features = WINHTTP_DISABLE_COOKIES | WINHTTP_DISABLE_AUTHENTICATION;
    if (!WinHttpSetOption(request.handle, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy)) ||
        !WinHttpSetOption(request.handle, WINHTTP_OPTION_DISABLE_FEATURE, &features, sizeof(features)) ||
        !WinHttpSendRequest(request.handle, WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.handle, nullptr)) return false;
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request.handle, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             nullptr, &status, &size, nullptr) || status != 200) return false;
    std::array<char, 64 * 1024> bytes{};
    while (!transfer.stop) {
        DWORD received = 0;
        if (!WinHttpReadData(request.handle, bytes.data(), DWORD(bytes.size()), &received)) return false;
        if (!received) return true;
        if (!transfer.write(bytes.data(), received)) return false;
    }
    return false;
}
#else
bool get(const std::string& url, Transfer& transfer) {
    static const bool initialized = curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK;
    if (!initialized) return false;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) return false;
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
#ifdef __APPLE__
    // The system libcurl on older macOS releases accepts the protocol bitmask.
    if (curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS, long(CURLPROTO_HTTPS)) != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_REDIR_PROTOCOLS, long(CURLPROTO_HTTPS)) != CURLE_OK) return false;
#else
    if (curl_easy_setopt(curl.get(), CURLOPT_PROTOCOLS_STR, "https") != CURLE_OK ||
        curl_easy_setopt(curl.get(), CURLOPT_REDIR_PROTOCOLS_STR, "https") != CURLE_OK) return false;
#endif
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(curl.get(), CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_LOW_SPEED_TIME, 10L);
    curl_easy_setopt(curl.get(), CURLOPT_USERAGENT, "X-Speech-Listen/0.1");
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION,
        +[](char* buffer, size_t size, size_t count, void* userdata) -> size_t {
            const auto bytes = size * count;
            return static_cast<Transfer*>(userdata)->write(buffer, bytes) ? bytes : 0;
        });
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &transfer);
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION,
        +[](void* userdata, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return *static_cast<const std::atomic<bool>*>(userdata) ? 1 : 0;
        });
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, &transfer.stop);
    const auto result = curl_easy_perform(curl.get());
    long status = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    return result == CURLE_OK && status == 200;
}
#endif

} // namespace

std::optional<ModelScan::FileIdentity> ModelScan::file_identity(const fs::path& path) {
#ifdef _WIN32
    const auto handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION file{};
    FILE_BASIC_INFO times{};
    const bool valid = GetFileInformationByHandle(handle, &file) &&
        GetFileInformationByHandleEx(handle, FileBasicInfo, &times, sizeof(times));
    CloseHandle(handle);
    if (!valid || (!file.nFileIndexHigh && !file.nFileIndexLow) ||
        !times.LastWriteTime.QuadPart || !times.ChangeTime.QuadPart) return {};
    return FileIdentity{file.dwVolumeSerialNumber, file.nFileIndexHigh, file.nFileIndexLow,
        file.nFileSizeHigh, file.nFileSizeLow, uint64_t(times.LastWriteTime.QuadPart), uint64_t(times.ChangeTime.QuadPart)};
#else
    struct stat info{};
    if (stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || !info.st_ino) return {};
#ifdef __APPLE__
    const auto modified = info.st_mtimespec, changed = info.st_ctimespec;
#else
    const auto modified = info.st_mtim, changed = info.st_ctim;
#endif
    return FileIdentity{uint64_t(info.st_dev), uint64_t(info.st_ino), uint64_t(info.st_size),
        uint64_t(modified.tv_sec), uint64_t(modified.tv_nsec), uint64_t(changed.tv_sec), uint64_t(changed.tv_nsec)};
#endif
}

static Json identify_candidate(Json model, const fs::path& path, const Json& catalog, const std::atomic<bool>& stop);

Json ModelScan::scan(const fs::path& folder, const Json& catalog, const std::atomic<bool>& stop,
                     bool require_directory, bool* truncated) {
    auto previous = std::exchange(verified_, {});
    if (folder != folder_ || catalog != catalog_) previous.clear();
    folder_ = folder;
    catalog_ = catalog;
    Json compatible = Json::array(), issues = Json::array();
    if (require_directory && !folder.is_absolute()) throw std::invalid_argument("Expected an absolute folder path");
    std::error_code ec;
    size_t visited = 0;
    bool omitted = false;
    fs::directory_iterator it(folder, ec), end;
    if (!require_directory && ec == std::errc::no_such_file_or_directory) ec.clear();
    bool clean_partials = true;
    for (; !ec && it != end && !stop && visited < 2048; it.increment(ec), ++visited) {
        std::error_code item_error;
        if (it->path().extension() == ".part") {
            if (clean_partials && stale_download_partial(*it, catalog)) {
                const FileLock lock(folder / download_lock);
                if (lock) remove_download_partial(it->path());
                else clean_partials = false;
            }
            continue;
        }
        if (it->path().filename() == download_lock || !it->is_regular_file(item_error)) continue;
        auto model = inspect(it->path(), catalog);
        if (!model.is_object()) continue;
        if (model.value("state", "") == "candidate" &&
            Profile{model.at("id"), {}, {}, {}, {}}.fluid()) {
            const auto before = file_identity(it->path());
            const auto cached = previous.find(it->path());
            auto verified = before && cached != previous.end() && cached->second.identity == *before ?
                std::move(cached->second.profile) : identify_candidate(model, it->path(), catalog, stop);
            if (verified.is_object()) {
                const auto after = file_identity(it->path());
                if (before && before != after) {
                    // Skip the changing file until the next scan.
                    continue;
                }
                if (before && compatible.size() < 64)
                    verified_.emplace(it->path(), VerifiedModel{*before, verified});
                model = std::move(verified);
                model["state"] = "verified";
            } else {
                model["state"] = "corrupt";
            }
        }
        const auto state = model.value("state", "");
        auto& group = state == "candidate" || state == "verified" ? compatible : issues;
        if (group.size() < 64) group.push_back(std::move(model));
        else omitted = true;
    }
    if (stop || ec) verified_.clear();
    if (ec) throw fs::filesystem_error("Could not scan models folder", folder, ec);
    Json visible = Json::array();
    size_t bytes = 0;
    const auto append = [&](Json& items) {
        for (auto& item : items) {
            const auto size = item.dump(-1, ' ', false, Json::error_handler_t::replace).size() + 1;
            if (bytes + size > max_frame - 1024) {
                omitted = true;
                continue;
            }
            bytes += size;
            visible.push_back(std::move(item));
        }
    };
    append(compatible);
    append(issues);
    if (truncated) *truncated = omitted || (!ec && it != end);
    std::sort(visible.begin(), visible.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.at("path") < rhs.at("path");
    });
    return visible;
}

Json ModelScan::identify(const fs::path& path, const Json& catalog, const std::atomic<bool>& stop, bool force) {
    if (stop) return {};
    const auto cached = verified_.find(path);
    if (cached != verified_.end()) {
        if (!force && catalog == catalog_ && file_identity(path) == cached->second.identity)
            return cached->second.profile;
        verified_.erase(cached);
    }
    return identify_candidate(inspect(path, catalog), path, catalog, stop);
}

static Json identify_candidate(Json model, const fs::path& path, const Json& catalog, const std::atomic<bool>& stop) {
    if (!model.is_object() || model.value("state", "") != "candidate") return {};
    const auto hash = file_digest(path, stop);
    if (hash.empty()) return {};
    model["sha256"] = hash;
    model["revision"] = "sha256:" + hash;
    for (const auto& entry : catalog) {
        if (entry.at("id") != model.at("id") || entry.at("quant") != model.at("quant")) continue;
        const auto* artifact = &entry;
        if (model.value("previous", false)) {
            const auto previous = entry.find("previous");
            if (previous == entry.end() || !previous->is_object()) continue;
            artifact = &*previous;
        }
        if (artifact->at("sha256") == hash && artifact->at("bytes") == model.at("bytes")) {
            model["revision"] = artifact->at("revision");
            return model;
        }
    }
    if (Profile{model.at("id"), {}, {}, {}, {}}.fluid()) return {};
    return model;
}

bool matches_digest(const fs::path& path, const std::string& expected, const std::atomic<bool>& stop) {
    return expected.size() == 64 && file_digest(path, stop) == expected;
}

static bool publish_download(const fs::path& temporary, const fs::path& destination) {
#ifdef _WIN32
    return MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH) != 0;
#else
    // Both paths are in the same directory. Rename atomically without replacing
    // a file that arrived while the download was in progress.
#if defined(__APPLE__)
    if (renamex_np(temporary.c_str(), destination.c_str(), RENAME_EXCL) == 0) return true;
#elif defined(SYS_renameat2)
    if (syscall(SYS_renameat2, AT_FDCWD, temporary.c_str(), AT_FDCWD, destination.c_str(),
                RENAME_NOREPLACE) == 0) return true;
#endif
#if defined(__APPLE__) || defined(SYS_renameat2)
    if (errno != ENOSYS && errno != EINVAL && errno != ENOTSUP && errno != EOPNOTSUPP) return false;
#endif
    std::error_code error;
    fs::create_hard_link(temporary, destination, error);
    if (error) return false;
    fs::remove(temporary, error);
    return true;
#endif
}

static std::string download_part(const fs::path& folder, const Json& entry,
                                 const std::atomic<bool>& stop, const std::function<void(uint64_t)>& progress) {
    std::error_code ec;
    const auto name = fs::u8path(entry.at("file").get<std::string>());
    auto final = folder / name;
    // Keep the user's existing file. Look for a previously verified alternate
    // before downloading another copy.
    for (unsigned alternate = 0; fs::exists(final, ec); ++alternate) {
        if (fs::is_regular_file(final, ec) && fs::file_size(final, ec) == entry.at("bytes") &&
            file_digest(final, stop) == entry.at("sha256")) return "ok";
        if (stop) return "cancelled";
        if (alternate == 64) return "exists";
        const auto suffix = alternate ? "-verified-" + std::to_string(alternate) : "-verified";
        final = folder / fs::u8path(name.stem().u8string() + suffix + name.extension().u8string());
    }
    if (ec) return "destination";
    if (stop) return "cancelled";
    const auto temp = folder / download_partial;
    std::string status = "network";
    for (const auto& item : entry.at("urls")) {
        if (stop) break;
        const auto url = item.get<std::string>();
        Transfer transfer{std::ofstream(temp, std::ios::binary | std::ios::trunc), {},
                          stop, progress, entry.at("bytes").get<uint64_t>()};
        if (!transfer.output) return "destination";
        const bool received = get(url, transfer);
        transfer.output.close();
        if (stop) break;
        if (!received || transfer.received != transfer.limit) continue;
        if (transfer.output.fail() || hex_digest(transfer.digest) != entry.at("sha256")) {
            status = "integrity";
            continue;
        }
        if (publish_download(temp, final)) return "ok";
        status = "destination";
        break;
    }
    fs::remove(temp, ec);
    return stop ? "cancelled" : status;
}

std::string download_model(const fs::path& folder, const Json& entry,
                           const std::atomic<bool>& stop, const std::function<void(uint64_t)>& progress) {
    const auto name = fs::u8path(entry.at("file").get<std::string>());
    if (name.empty() || name.has_parent_path() || name.extension() != ".gguf" ||
        !Profile{entry.at("id"), {}, {}, {}, {}}.supported()) return "destination";
    std::error_code ec;
    fs::create_directories(folder, ec);
    if (ec) return "destination";
    const FileLock lock(folder / download_lock);
    if (!lock || !remove_download_partial(folder / download_partial)) return "destination";
    return download_part(folder, entry, stop, progress);
}

} // namespace xsl
