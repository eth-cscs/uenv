// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <oci/repository.h>
#include <uenv/label_config.h>
#include <uenv/name.h>
#include <uenv/registry_url.h>
#include <uenv/repo_config.h>
#include <uenv/repository.h>
#include <util/envvars.h>
#include <util/url.h>

namespace uenv {

// A registry, by its name in the configuration:
//
//   [[registries]]
//   name      = 'deploy'
//   url       = 'jfrog.svc.cscs.ch/uenv'
//   namespace = 'deploy'
//
// The url and the namespace are parsed when the configuration is read, so
// that a bad value is an error at start-up, with the name of the key. The url
// has an http or an https scheme, and a path that is a valid OCI repository
// name (see parse_registry_url). The namespace is a repository name too.
struct named_registry {
    uenv::name name;
    registry_url url;
    // the path between the url and the name of an image, for example
    // "production/deploy"
    std::optional<oci::repository> namespace_path;

    friend bool operator==(const named_registry&,
                           const named_registry&) = default;
};

// What a rule of a referrer applies to, and the operations that copy it.
enum class referrer_subject { image, layer };
enum class referrer_op { copy, compose };

// The rule of one kind of referrer:
//
//   [[referrers]]
//   name          = 'uenv/sbom'
//   artifact_type = 'application/spdx+json'
//   subjects      = ['layer']
//   travel        = ['copy', 'compose']
//   fan_out       = true
//
// The rules are a policy of the site: only the system configuration sets them.
// Each key is required, and no two rules have the same name or the same
// artifact type.
struct referrer_rule {
    // the name of the kind on the command line: names separated by '/'
    std::string name;
    // the artifactType of the referrer manifest, which finds the rule
    std::string artifact_type;
    // the objects that a referrer of this kind can be attached to
    std::set<referrer_subject> subjects;
    // the operations that copy a referrer of this kind with its subject
    std::set<referrer_op> travel;
    // an attach writes the referrer to each copy of the subject
    bool fan_out = false;

    friend bool operator==(const referrer_rule&,
                           const referrer_rule&) = default;
};

struct config_base {
    repo_list repos;
    std::optional<bool> color;
    std::optional<std::string> elastic_config;
    std::optional<std::string> system_name;
    // an entry of a more specific layer replaces the entry with the same name
    std::vector<named_registry> registries;
    // the registry of an address with no registry
    std::optional<uenv::name> default_registry;
    // the [label] table: the meta keys of '@' and '%' in a label
    std::optional<uenv::name> label_at;
    std::optional<uenv::name> label_percent;
    // the [[referrers]] of the system configuration
    std::vector<referrer_rule> referrers;

    std::vector<std::string> warnings;
};

// the result of parsing a line in a configuration file
// TODO: This was used in the original configuration file format.
//       Remove once all clusters have been upgraded to use a version of uenv
//       with TOML configuration files.
struct config_line {
    std::string key;
    std::string value;
    operator bool() const {
        return !key.empty();
    }
};

// holds an error message and line number from parsing a TOML configuration.
struct config_error {
    std::string message;
    std::uint32_t line;
};

// whether loading the configuration may create the user configuration file,
// with default contents, if it does not exist
enum class user_config_mode : std::uint8_t { create, read_only };

// find the final configuration
// loads system and user configurations and merges them with the cli
// arguments and default settngs.
//
// the repos list is the list of repository labels provided using the --repo
// flag
util::expected<config_base, std::string>
load_config(const uenv::config_base& cli_config,
            const std::optional<std::vector<repo_label>>& repos,
            const envvars::state& calling_env,
            user_config_mode mode = user_config_mode::create);

struct configuration {
    uenv::repo_list repos;
    bool color;
    std::optional<std::string> elastic_config;
    std::optional<std::string> system_name;
    std::vector<named_registry> registries;
    std::optional<uenv::name> default_registry;
    label_keys label;
    std::vector<referrer_rule> referrers;
    std::optional<repo_description> default_repo;
    configuration& operator=(const configuration&) = default;

    // return:
    // - the default_repo if is is set (may or may not exist)
    // - else the first repo in repos (if repos is not empty)
    // - else nothing
    std::optional<uenv::repo_description> user_repo() const;
};

// performs additional validation on parsed user and config file inputs
configuration generate_configuration(const config_base& base);

std::optional<std::filesystem::path> system_config_path();
std::optional<std::filesystem::path>
user_config_path(const envvars::state& calling_env);

// the directory for the user's cached data: $XDG_CACHE_HOME/uenv, or
// $HOME/.cache/uenv. It may not exist. Returns nullopt if neither variable is
// set.
std::optional<std::filesystem::path>
user_cache_path(const envvars::state& calling_env);

// helper that will return the default writeable repository, if it exists or can
// be created.
// used by modes that update a repo (image add, image rm, image pull, repo
// create) that need to pick one repo to modify.
// it will create the default repo, if one has been specified but has not yet
// been created.
util::expected<v1::repository, std::string>
concretise_user_repo(const configuration&);

} // namespace uenv

template <> class fmt::formatter<uenv::config_error> {
  public:
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.end();
    }

    template <typename FmtContext>
    constexpr auto format(uenv::config_error const& err,
                          FmtContext& ctx) const {
        return fmt::format_to(ctx.out(), "(line {}) {}", err.line, err.message);
    }
};
