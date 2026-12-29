// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <concepts>
#include <filesystem>
#include <string>
#include <vector>

#include <fmt/std.h>

#include <fmt/format.h>

#include <uenv/uenv.h>
#include <util/envvars.h>
#include <util/expected.h>

// The repository of uenv v1: the database index.db at the root of a
// repository, and the images in images/<sha>/.
//
// This is v1 code. The update of a repository to v2 (repo_update_v2) reads
// it, and so do the commands that do not use the store yet. Move each caller
// to the store, and remove this file with the v1 support.
namespace uenv::v1 {

class record_set {
    std::vector<uenv_record> records_;

  public:
    record_set() = default;
    record_set(const std::vector<uenv_record> r) : records_(std::move(r)) {
    }
    using iterator = std::vector<uenv_record>::iterator;
    using const_iterator = std::vector<uenv_record>::const_iterator;

    bool empty() const;

    std::size_t size() const;

    // return true if there is one or more record, and they all have
    // the same sha. Otherwise returns false if no records, or if there are at
    // least 2 records with different sha
    bool unique_sha() const;

    // iterator access to the underlying records
    iterator begin();
    iterator end();
    const_iterator begin() const;
    const_iterator end() const;
    const_iterator cbegin() const;
    const_iterator cend() const;
};

enum class repo_state { readonly, readwrite, no_exist, invalid };
// assumes that repo_path satisfies valide_repo_path()
repo_state validate_repository(const std::filesystem::path& repo_path);

enum class repo_open_mode : std::uint8_t { readonly, readwrite };
enum class repo_create_mode : std::uint8_t { create, existsokay };

struct repository_impl;
struct repository {
  private:
    std::unique_ptr<repository_impl> impl_;

  public:
    struct pathset {
        std::filesystem::path root;
        std::filesystem::path store_root;
        std::filesystem::path store;
        std::filesystem::path meta;
        std::filesystem::path squashfs;
        std::filesystem::path manifest;
    };

    using enum repo_open_mode;
    repository() = delete;

    repository(repository&&);
    repository(std::unique_ptr<repository_impl>);

    // copying a repository is not permitted
    repository(const repository&) = delete;

    // returns nullopt if the data base is in memory
    std::optional<std::filesystem::path> path() const;

    util::expected<record_set, std::string>
    // search for all records that match a label.
    // the partial_name parameter toggles on partial matches on the
    // label.name field, which is useful for `image ls`  `image find` searches.
    query(const uenv_label& label, bool partial_name = false) const;

    bool contains(const uenv_record&) const;

    util::expected<void, std::string> add(const uenv_record&);
    util::expected<record_set, std::string> remove(const uenv_record&);
    util::expected<record_set, std::string> remove(const sha256&);

    // return true if the repository is readonly
    bool is_readonly() const;

    // return true if the repository is in memory
    bool is_in_memory() const;

    // return the paths that identify where the uenv image with sha256 and
    // its meta data would be stored in the repository if they were in the
    // repository. An image with sha256 does not need to be in the
    // repository.
    pathset uenv_paths(sha256) const;

    ~repository();

    friend util::expected<repository, std::string>
    open_repository(const std::filesystem::path&, repo_open_mode mode);
};

util::expected<repository, std::string>
open_repository(const std::filesystem::path&,
                repo_open_mode mode = repo_open_mode::readonly);

util::expected<repository, std::string>
create_repository(const std::filesystem::path& repo_path,
                  repo_create_mode mode = repo_create_mode::create);

util::expected<repository, std::string> create_repository();

} // namespace uenv::v1

namespace uenv {

/// Apply a default system name to a uenv_label.
/// - label.system already set to a name: keep it (user's explicit @system)
/// - label.system set to "@*" (wildcard): clear it (match any system)
/// - label.system unset: fill in system_name
uenv_label apply_system(uenv_label label,
                        std::optional<std::string> system_name);

/// Apply system name to a uenv_description's label.
/// No-op for file-path descriptions.
uenv_description apply_system(uenv_description desc,
                              std::optional<std::string> system_name);

} // namespace uenv

template <> class fmt::formatter<uenv::v1::repo_state> {
  public:
    // parse format specification and store it:
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.end();
    }
    // format a value using stored specification:
    template <typename FmtContext>
    constexpr auto format(uenv::v1::repo_state const& e,
                          FmtContext& ctx) const {
        using enum uenv::v1::repo_state;
        switch (e) {
        case readonly:
            return format_to(ctx.out(), "readonly");
        case readwrite:
            return format_to(ctx.out(), "readwrite");
        case no_exist:
            return format_to(ctx.out(), "no_exist");
        case invalid:
            return format_to(ctx.out(), "invalid");
        }
        return format_to(ctx.out(), "unknonwn");
    }
};
