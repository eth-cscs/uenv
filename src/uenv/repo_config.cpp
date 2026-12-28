// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <iterator>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <uenv/repo_config.h>
#include <util/envvars.h>
#include <util/expected.h>
#include <util/fs.h>

#include <fmt/core.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>

namespace fs = std::filesystem;

namespace uenv {

using util::unexpected;

// Returns the built-in fallback location for the uenv repository.
//
// Site-specific locations are not chosen here: they are set by a
// [[repositories]] entry named "default" in a configuration file, which
// replaces this fallback when the configuration layers are merged.
std::optional<std::filesystem::path>
default_repo_path(const envvars::state& env) {
    if (const auto scratch = env.get("SCRATCH")) {
        const auto p = fs::path(*scratch) / ".uenv-images";
        spdlog::debug("default_repo_path: using $SCRATCH {}", p);
        return p;
    }
    if (const auto home = env.get("HOME")) {
        const auto p = fs::path(*home) / ".uenv" / "repo";
        spdlog::debug("default_repo_path: using $HOME {}", p);
        return p;
    }
    spdlog::debug("default_repo_path: neither SCRATCH nor HOME is set");
    return std::nullopt;
}

util::expected<std::filesystem::path, std::string>
validate_repo_path(const std::filesystem::path& path, bool is_absolute,
                   bool exists) {
    if (is_absolute && !path.is_absolute()) {
        return unexpected(
            fmt::format("'{}' is not an absolute path.", path.string()));
    }
    if (exists) {
        const auto type = util::path_type(path);
        if (!type) {
            return unexpected(fmt::format("'{}' can't be accessed: {}.",
                                          path.string(),
                                          type.error().message()));
        }
        if (*type == fs::file_type::not_found) {
            return unexpected(
                fmt::format("'{}' does not exist.", path.string()));
        }
    }
    return util::absolute_path(path);
}

namespace {

// The form of a repository path used to decide whether two repositories are
// the same: symlinks are resolved, so that two paths to the same directory
// compare equal. A path that can't be resolved (too long for the file system,
// a component that can't be read) is compared in its lexically normal form.
fs::path comparable_path(const fs::path& p) {
    std::error_code ec;
    auto c = fs::weakly_canonical(p, ec);
    return ec ? p.lexically_normal() : c;
}

} // namespace

bool operator<(const repo_description& lhs, const repo_description& rhs) {
    return lhs.priority < rhs.priority;
}

bool operator==(const repo_description& lhs, const repo_description& rhs) {
    return comparable_path(lhs.path) == comparable_path(rhs.path);
}

//
// repo_list implementation
//

namespace {

// Derive a valid repo name from a filesystem path.
// Extracts only alphanumeric, '-', and '_' characters from the filename,
// skipping leading '-' and '_' until the first alphanumeric is seen.
// Falls back to "anonymous" if no valid characters are found.
std::string name_from_path(const std::filesystem::path& path) {
    const auto fname = path.filename().string();
    bool seen_alnum = false;
    std::string result;
    result.reserve(fname.size());
    std::copy_if(fname.begin(), fname.end(), std::back_inserter(result),
                 [&seen_alnum](unsigned char c) {
                     if (std::isalnum(c)) {
                         seen_alnum = true;
                         return true;
                     }
                     return seen_alnum && (c == '-' || c == '_');
                 });
    return result.empty() ? "anonymous" : result;
}

// Generate a name unique among reserved, using name_from_path as the base.
std::string make_unique_name(const std::filesystem::path& path,
                             const std::set<std::string>& reserved) {
    const std::string base = name_from_path(path);
    if (!reserved.count(base)) {
        return base;
    }
    for (unsigned i = 0;; ++i) {
        auto candidate = fmt::format("{}{}", base, i);
        if (!reserved.count(candidate)) {
            return candidate;
        }
    }
}

} // namespace

void repo_list::accumulate(const std::vector<repo_description>& incoming) {
    // Remove existing entries that conflict with any incoming entry.
    // Incoming wins: same name → update path; same path → rename.
    for (const auto& inc : incoming) {
        const auto path = comparable_path(inc.path);
        repos_.erase(std::remove_if(repos_.begin(), repos_.end(),
                                    [&](const auto& existing) {
                                        return existing.name == inc.name ||
                                               comparable_path(existing.path) ==
                                                   path;
                                    }),
                     repos_.end());
    }

    // Prepend incoming so that after stable_sort, equal-priority incoming
    // entries appear before existing entries (incoming = more-specific layer).
    repos_.insert(repos_.begin(), incoming.begin(), incoming.end());

    std::stable_sort(repos_.begin(), repos_.end());
}

void repo_list::accumulate(const repo_list& other) {
    accumulate(other.repos_);
}

util::expected<void, std::string>
repo_list::replace(const std::vector<repo_label>& labels) {
    std::set<std::string> used_names;
    std::vector<repo_description> result;
    result.reserve(labels.size());

    for (const auto& label : labels) {
        repo_description desc;
        desc.priority = repo_description::default_priority;

        if (label.is_name()) {
            const auto& name = label.as_name();
            auto it =
                std::find_if(repos_.begin(), repos_.end(),
                             [&](const auto& r) { return r.name == name; });
            if (it == repos_.end()) {
                return util::unexpected{
                    fmt::format("no repository named '{}'", name)};
            }
            desc.name = it->name;
            desc.path = it->path;
        } else if (label.is_path()) {
            desc.path = label.as_path();
            desc.name = make_unique_name(label.as_path(), used_names);
            if (auto v = validate_repo_path(desc.path, false, true); !v) {
                return util::unexpected{
                    fmt::format("the repository {}", v.error())};
            }
        } else {
            const auto& np = label.as_name_path();
            desc.name = np.name;
            desc.path = np.path;
            if (auto v = validate_repo_path(desc.path, false, true); !v) {
                return util::unexpected{
                    fmt::format("the repository {}", v.error())};
            }
        }

        used_names.insert(desc.name);
        result.push_back(std::move(desc));
    }

    repos_ = std::move(result);
    return {};
}

util::expected<repo_description, std::string>
repo_list::pick(const repo_label& label) const {
    if (label.is_name()) {
        const auto& name = label.as_name();
        auto it = std::find_if(repos_.begin(), repos_.end(),
                               [&](const auto& r) { return r.name == name; });
        if (it == repos_.end()) {
            return util::unexpected{
                fmt::format("there is no repo with the name '{}'", name)};
        }
        return repo_description{.name = it->name,
                                .path = it->path,
                                .priority = repo_description::default_priority};
    } else if (label.is_path()) {
        return repo_description{.name = name_from_path(label.as_path()),
                                .path = label.as_path(),
                                .priority = repo_description::default_priority};
    } else {
        const auto& np = label.as_name_path();
        return repo_description{.name = np.name,
                                .path = np.path,
                                .priority = repo_description::default_priority};
    }
}

repo_list::const_iterator repo_list::begin() const {
    return repos_.begin();
}
repo_list::const_iterator repo_list::end() const {
    return repos_.end();
}
bool repo_list::empty() const {
    return repos_.empty();
}
std::size_t repo_list::size() const {
    return repos_.size();
}
const repo_description& repo_list::operator[](std::size_t i) const {
    return repos_[i];
}
const repo_description& repo_list::front() const {
    return repos_.front();
}

//
// repo_label implementation
//

bool repo_label::is_name() const {
    return std::holds_alternative<std::string>(value_);
}

bool repo_label::is_path() const {
    return std::holds_alternative<std::filesystem::path>(value_);
}

bool repo_label::is_name_path() const {
    return std::holds_alternative<repo_name_path>(value_);
}

const std::string& repo_label::as_name() const {
    return std::get<std::string>(value_);
}

const std::filesystem::path& repo_label::as_path() const {
    return std::get<std::filesystem::path>(value_);
}

const repo_name_path& repo_label::as_name_path() const {
    return std::get<repo_name_path>(value_);
}

} // namespace uenv
