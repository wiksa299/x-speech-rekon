#pragma once

#include "core.hpp"
#include <array>
#include <atomic>

namespace xsl {


// Owned by the engine's file worker. The inference loader still verifies its input independently.
class ModelScan {
public:
    Json scan(const fs::path& folder, const Json& catalog, const std::atomic<bool>& stop,
              bool require_directory, bool* truncated = nullptr);
    Json identify(const fs::path& path, const Json& catalog, const std::atomic<bool>& stop, bool force);

private:
    using FileIdentity = std::array<uint64_t, 7>;
    struct VerifiedModel {
        FileIdentity identity;
        Json profile;
    };
    static std::optional<FileIdentity> file_identity(const fs::path& file);
    std::map<fs::path, VerifiedModel> verified_;
    fs::path folder_;
    Json catalog_;
};
bool matches_digest(const fs::path& path, const std::string& expected, const std::atomic<bool>& stop);
std::string download_model(const fs::path& folder, const Json& entry,
                           const std::atomic<bool>& stop, const std::function<void(uint64_t)>& progress);

} // namespace xsl
