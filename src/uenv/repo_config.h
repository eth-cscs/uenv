// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <algorithm>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <fmt/format.h>

#include <util/envvars.h>
#include <util/expected.h>

namespace uenv {

// A name=path pair from the CLI (e.g. --repo myrepo=/path/to/repo).
// Distinct from repo_description, which carries priority for config-layer
// ordering and is the fully resolved form used everywhere else.
struct repo_name_path {
    std::string name;
    std::filesystem::path path;
};

struct repo_description {
    static constexpr std::uint32_t default_priority = 10;

    std::string name;
    std::filesystem::path path;
    std::uint32_t priority = default_priority;
    friend bool operator<(const repo_description& lhs,
                          const repo_description& rhs);
    friend bool operator==(const repo_description& lhs,
                           const repo_description& rhs);
};

template <typename T>
concept repo_label_type =
    std::same_as<T, std::string> || std::same_as<T, std::filesystem::path> ||
    std::same_as<T, repo_name_path>;

class repo_label {
  public:
    template <repo_label_type T>
    repo_label(T value) : value_{std::move(value)} {
    }

    bool is_name() const;
    bool is_path() const;
    bool is_name_path() const;
    const std::string& as_name() const;
    const std::filesystem::path& as_path() const;
    const repo_name_path& as_name_path() const;

  private:
    std::variant<std::string, std::filesystem::path, repo_name_path> value_;
};

// An ordered list of repo_description entries, maintained sorted by priority.
// Provides two write modes:
//   accumulate - merges repos from a less-specific config layer, with the
//                incoming repos winning all conflicts (rename, update, dedup).
//   replace    - replaces the list entirely by resolving repo_label values
//                against the current contents.
class repo_list {
  public:
    repo_list() = default;

    // Accumulate repos from a less-specific config layer.
    // Incoming repos are the more-specific layer and win all conflicts:
    //   - same canonical path (different name): rename to incoming name
    //   - same name (different path):           update to incoming path
    //   - same name AND path:                   deduplicate
    // Among non-conflicting equal-priority repos, incoming entries sort
    // before existing entries (so more-specific layers appear first).
    void accumulate(const std::vector<repo_description>& incoming);
    void accumulate(const repo_list& other);

    // Replace the list by resolving labels against the current contents:
    //   - name-only:  look up by name; error if not found
    //   - name+path:  use directly
    //   - path-only:  generate a valid name from the path basename
    // All resulting entries get default_priority; input order is preserved.
    util::expected<void, std::string>
    replace(const std::vector<repo_label>& labels);

    // Resolve a label to a repo_description against the current contents:
    //   - name-only:  look up by name; error if not found
    //   - name+path:  use name and path directly
    //   - path-only:  derive a name from the path basename
    util::expected<repo_description, std::string>
    pick(const repo_label& label) const;

    template <std::predicate<const repo_description&> F> void filter(F&& f) {
        if (auto end = std::stable_partition(repos_.begin(), repos_.end(), f);
            end != repos_.end()) {
            repos_.erase(end, repos_.end());
        }
    }

    using const_iterator = std::vector<repo_description>::const_iterator;
    const_iterator begin() const;
    const_iterator end() const;
    bool empty() const;
    std::size_t size() const;
    const repo_description& operator[](std::size_t i) const;
    const repo_description& front() const;

  private:
    std::vector<repo_description> repos_;
};

/// get the built-in fallback location for the user's repository, used when no
/// configuration file defines a repository named "default":
/// - $SCRATCH/.uenv-images if SCRATCH is set
/// - else $HOME/.uenv/repo if HOME is set
/// - else nothing
/// The path is not checked: it may not exist.
std::optional<std::filesystem::path>
default_repo_path(const envvars::state& env);

// used to validate whether a string represents a valid path for a repo.
// parses the string, then performs additional optional checks for whether
// the path is absolute / already exists. e.g.
// validate_repository("/home/bob/.uenv", true, false);
// - the path is valid and absolute
// - so it will return true always (because no check for existance is
// performed)
util::expected<std::filesystem::path, std::string>
validate_repo_path(const std::filesystem::path& path, bool is_absolute = true,
                   bool exists = true);

} // namespace uenv

template <> class fmt::formatter<uenv::repo_description> {
  public:
    // parse format specification and store it:
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.end();
    }
    // format a value using stored specification:
    template <typename FmtContext>
    constexpr auto format(uenv::repo_description const& d,
                          FmtContext& ctx) const {
        return fmt::format_to(ctx.out(), "repo(name={}, path={}, priority={})",
                              d.name, d.path.string(), d.priority);
    }
};

template <> class fmt::formatter<uenv::repo_label> {
  public:
    // parse format specification and store it:
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.end();
    }
    // format a value using stored specification:
    template <typename FmtContext>
    constexpr auto format(uenv::repo_label const& d, FmtContext& ctx) const {
        return d.is_name()
                   ? fmt::format_to(ctx.out(), "repo(name={})", d.as_name())
               : d.is_path()
                   ? fmt::format_to(ctx.out(), "repo(path={})",
                                    d.as_path().string())
                   : fmt::format_to(ctx.out(), "repo(name={}, path={})",
                                    d.as_name_path().name,
                                    d.as_name_path().path.string());
    }
};
