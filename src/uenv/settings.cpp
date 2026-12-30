// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <set>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>
#include <toml++/toml.hpp>

#include <oci/parse.h>
#include <oci/repository.h>
#include <oci/types.h>
#include <site/site.h>
#include <uenv/parse.h>
#include <uenv/repo_config.h>
#include <uenv/repository.h>
#include <uenv/settings.h>
#include <util/color.h>
#include <util/envvars.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/strings.h>

namespace uenv {

const std::string config_file_default =
    R"(# uenv configuration file
# in TOML v1.0 format, see https://toml.io

# by default uenv will choose whether to use color based on your environment.
#color = true
#color = false

# set the path to the local uenv repository
# environment variables in the path are expanded using the ${VAR} syntax.
# a repository named 'default' replaces the default repository.
#[[repositories]]
#name = 'team'
#path = '${STORE}/uenv/repo'
)";

util::unexpected<config_error> make_config_error(std::string message,
                                                 std::uint32_t line) {
    return util::unexpected{
        config_error{.message = std::move(message), .line = line}};
}

util::expected<v1::repository, std::string>
concretise_user_repo(const configuration& config) {
    const auto description = config.user_repo();
    if (!description) {
        return util::unexpected{
            "there is no repo specified. Add one with the --repo "
            "flag or configuration file."};
    }

    return v1::create_repository(description->path,
                                 v1::repo_create_mode::existsokay);
}

std::optional<uenv::repo_description> configuration::user_repo() const {
    if (default_repo) {
        return default_repo;
    }
    if (!repos.empty()) {
        return repos[0];
    }
    return std::nullopt;
}

// merge two config_base items
// lhs is the more-specific layer and takes priority.
// For repos: start from rhs, accumulate lhs so lhs wins conflicts and
// equal-priority lhs entries sort before rhs entries.
// For scalar optionals: lhs wins (first set value wins).
config_base merge(const config_base& lhs, const config_base& rhs) {
    config_base result = rhs;
    result.repos.accumulate(lhs.repos);
    result.color = lhs.color ? lhs.color : rhs.color ? rhs.color : std::nullopt;
    result.elastic_config = lhs.elastic_config   ? lhs.elastic_config
                            : rhs.elastic_config ? rhs.elastic_config
                                                 : std::nullopt;
    result.system_name = lhs.system_name   ? lhs.system_name
                         : rhs.system_name ? rhs.system_name
                                           : std::nullopt;
    // an entry of lhs replaces the entry of rhs with the same name
    for (const auto& r : lhs.registries) {
        std::erase_if(result.registries, [&](const named_registry& x) {
            return x.name == r.name;
        });
        result.registries.push_back(r);
    }
    if (lhs.default_registry) {
        result.default_registry = lhs.default_registry;
    }
    if (lhs.label_at) {
        result.label_at = lhs.label_at;
    }
    if (lhs.label_percent) {
        result.label_percent = lhs.label_percent;
    }
    if (!lhs.referrers.empty()) {
        result.referrers = lhs.referrers;
    }
    result.warnings.insert(result.warnings.end(), lhs.warnings.begin(),
                           lhs.warnings.end());
    return result;
}

config_base default_config(const envvars::state& env) {
    config_base cfg;
    cfg.color = color::default_color(env);
    // the built-in fallback for the default repo. A [[repositories]] entry
    // named "default" in a configuration file replaces it when the layers are
    // merged, because repo_list::accumulate lets an incoming entry with the
    // same name win.
    if (auto path = default_repo_path(env)) {
        // priority of the default repo is default_priority-1
        // which will give it higher priority than other repos with default
        // priority
        cfg.repos.accumulate(std::vector<repo_description>{
            {.name = "default",
             .path = std::move(*path),
             .priority = repo_description::default_priority - 1}});
    }
    cfg.system_name = site::get_system_name(env);
    return cfg;
}

configuration generate_configuration(const config_base& base) {
    using enum v1::repo_state;

    configuration config;

    // the first step is to record whether the highest priority input repository
    // does not exist.
    // this information is used later to decide whether to create the repository
    // before operations that modify repositories like `image pull` - in effect
    // automatically creating repositories for users. this is a little awkward,
    // however users find having to explicitly create a repository, particularly
    // the default repository, before they can start using it confusing and
    // inconvenient.
    if (base.repos.size() &&
        uenv::v1::validate_repository(base.repos[0].path) == no_exist) {
        config.default_repo = base.repos[0];
    }

    // filter the list of repos to remove repos that do not exist or are in an
    // invalid state.
    config.repos = base.repos;
    config.repos.filter([](const auto& r) {
        const auto status = uenv::v1::validate_repository(r.path);
        switch (status) {
        case readwrite:
        case readonly:
            return true;
        default:
            spdlog::warn("ignoring repository {} (invalid)", r);
            return false;
        }
    });

    // disable color output if it has not be enabled/disabled
    config.color = base.color.value_or(false);

    // set elastic logging end point
    config.elastic_config = base.elastic_config;

    // set the system name
    if (base.system_name) {
        if (parse_cluster_name(base.system_name.value())) {
            config.system_name = base.system_name;
        } else {
            spdlog::warn("generate_configuration: invalid system name '{}', "
                         "ignoring",
                         base.system_name.value());
        }
    }

    config.registries = base.registries;
    config.default_registry = base.default_registry;
    if (base.label_at) {
        config.label.at = *base.label_at;
    }
    if (base.label_percent) {
        config.label.percent = *base.label_percent;
    }
    config.referrers = base.referrers;

    return config;
}

// forward declare implementation
namespace impl::v1 {
util::expected<config_base, std::string>
read_config_file(const std::filesystem::path& path,
                 const envvars::state& calling_env);
}

namespace impl::v2 {
util::expected<config_base, std::string>
read_config_file(const std::filesystem::path& path,
                 const envvars::state& calling_env);
}

std::optional<std::filesystem::path>
user_config_path(const envvars::state& calling_env) {
    const auto config_home =
        envvars::xdg_dir(calling_env, "XDG_CONFIG_HOME", ".config");
    // return an null if no path available
    if (!config_home) {
        return {};
    }

    const auto config_file = *config_home / "uenv" / "config.toml";

    if (util::path_exists(config_file)) {
        return config_file;
    }

    return {};
}

std::optional<std::filesystem::path>
user_cache_path(const envvars::state& calling_env) {
    if (auto cache_home =
            envvars::xdg_dir(calling_env, "XDG_CACHE_HOME", ".cache")) {
        return *cache_home / "uenv";
    }
    return std::nullopt;
}

// read configuration from the user configuration file
// the location of the config file is determined using XDG_CONFIG_HOME or
// HOME
util::expected<config_base, std::string>
load_user_config(const envvars::state& calling_env, user_config_mode mode) {
    namespace fs = std::filesystem;

    const auto config_home =
        envvars::xdg_dir(calling_env, "XDG_CONFIG_HOME", ".config");
    // return an empty config if no configuration path can be determined
    if (!config_home) {
        spdlog::warn("unable to find default configuration location, neither "
                     "HOME nor XDG_CONFIG_HOME are defined.");
        return config_base{};
    }
    const auto config_path = *config_home / "uenv";
    const auto config_file = config_path / "config.toml";

    auto create_config_file = [](const auto& path) {
        auto fid = std::ofstream(path);
        fid << config_file_default << std::endl;
    };

    // Don't use util::path_exists here: creating the default configuration
    // truncates the file, so a config file that can't be examined must not be
    // mistaken for one that does not exist.
    std::error_code ec;
    const bool config_exists = fs::exists(config_file, ec);
    if (ec) {
        return util::unexpected{fmt::format(
            "unable to examine {}: {}", config_file.string(), ec.message())};
    }
    if (!config_exists) {
        if (mode == user_config_mode::read_only) {
            return config_base{};
        }
        spdlog::debug("load_user_config:: creating configuration path {}",
                      config_path);
        fs::create_directories(config_path, ec);
        if (ec) {
            spdlog::error("load_user_config::unable to create config path: {}",
                          ec.message());
            return config_base{};
        }
        spdlog::debug("load_user_config::creating configuration file {}",
                      config_file);
        create_config_file(config_file);
        return config_base{};
    }

    spdlog::debug("load_user_config:: opening {}", config_file);
    auto result = impl::v2::read_config_file(config_file, calling_env);

    if (!result) {
        return util::unexpected{fmt::format(
            "error opening '{}': {}", config_file.string(), result.error())};
    }

    spdlog::info("load_user_config:: loaded {}", config_path);

    if (!result->referrers.empty()) {
        result->warnings.push_back(fmt::format(
            "[[referrers]] in {} is ignored: the rules of referrers are set by "
            "the site, in /etc/uenv/config.toml",
            config_file.string()));
        result->referrers.clear();
    }

    return *result;
}

std::optional<std::filesystem::path> system_config_path() {
    namespace fs = std::filesystem;
    const auto base = fs::path{"/etc/uenv"};
    if (auto p = base / "config.toml"; util::path_exists(p)) {
        return p;
    }
    if (auto p = base / "config"; util::path_exists(p)) {
        return p;
    }
    return std::nullopt;
}

// read configuration from /etc
util::expected<config_base, std::string>
load_system_config(const envvars::state& calling_env) {
    if (const auto config_path = system_config_path(); !config_path) {
        spdlog::info("load_system_config:: no system config");
        return config_base{};
    } else if (config_path->extension() == ".toml") {
        spdlog::debug("load_system_config:: loading {}", config_path.value());
        auto result =
            impl::v2::read_config_file(config_path.value(), calling_env);
        if (!result) {
            return util::unexpected{fmt::format(
                "load_system_config::error reading config {}", result.error())};
        }
        spdlog::info("load_system_config:: loaded {}", config_path.value());
        return result;
    } else {
        spdlog::debug("load_system_config:: loading v1 configuration in {}",
                      config_path.value());
        auto result =
            impl::v1::read_config_file(config_path.value(), calling_env);
        if (!result) {
            return util::unexpected{fmt::format(
                "load_system_config::error reading config {}", result.error())};
        }
        spdlog::info("load_system_config:: loaded {}", config_path.value());
        return result;
    }
}

util::expected<config_base, std::string>
load_config(const uenv::config_base& cli_config,
            const std::optional<std::vector<repo_label>>& repos,
            const envvars::state& calling_env, user_config_mode mode) {
    auto config = uenv::default_config(calling_env);

    if (auto sys = uenv::load_system_config(calling_env)) {
        config = merge(*sys, config);
    } else {
        // do not treat a broken system configuration as a hard error:
        // users cannot fix system config, and a parse error must not
        // disable the tool for them.
        spdlog::error("load_config:: error reading system config file: {}",
                      sys.error());
    }

    if (auto usr = uenv::load_user_config(calling_env, mode)) {
        config = merge(*usr, config);
    } else {
        // do not treat broken user configuration as a hard error.
        // we could make this a hard error, because users can fix their
        // configuration.
        spdlog::warn("load_config:: did not load user config: {}", usr.error());
        config.warnings.push_back(fmt::format("{}", usr.error()));
    }

    if (repos) {
        // replace errors are hard errors because this implies that the
        // user has explicitly requested an invalid repository list
        if (auto result = config.repos.replace(*repos); !result) {
            return util::unexpected{result.error()};
        }

        spdlog::info("load_config using repositories: {}",
                     fmt::join(config.repos, ", "));

        return merge(cli_config, config);
    }

    spdlog::info("load_config using repositories: {}",
                 fmt::join(config.repos, ", "));

    return merge(cli_config, config);
}

namespace impl::v1 {

util::expected<config_base, std::string>
read_config_file(const std::filesystem::path& path,
                 const envvars::state& calling_env) {
    if (auto r = util::check_file(path); !r) {
        return util::unexpected{fmt::format("the file {}", r.error())};
    }

    // open the configuration file
    std::ifstream fid(path);
    if (!fid.is_open()) {
        return util::unexpected{"unable to open file"};
    }

    // parse the file line by line
    // generate a hash table of (key, value) where all keys and values are
    // strings
    std::string line;
    std::unordered_map<std::string, std::string> settings;
    unsigned lineno = 0;
    while (std::getline(fid, line)) {
        if (const auto result = parse_config_line(line)) {
            if (*result) {
                if (settings.contains(result->key)) {
                    spdlog::warn("the configuration parameter {} is "
                                 "defined more than "
                                 "once (line {})",
                                 result->key, lineno);
                }
                settings[result->key] = result->value;
            }
        } else {
            return util::unexpected{fmt::format("{}:{}\n  {}", lineno, line,
                                                result.error().message())};
        }
        ++lineno;
    }

    fid.close();

    // build a config from the key value
    config_base config;
    for (auto [key, value] : settings) {
        if (key == "repo") {
            config.repos.accumulate(std::vector<repo_description>{
                {.name = "default",
                 .path = std::filesystem::path(calling_env.expand(
                     value, envvars::expand_delim::curly))}});
        } else if (key == "color") {
            if (value == "true") {
                config.color = true;
            } else if (value == "false") {
                config.color = false;
            } else {
                return util::unexpected(
                    fmt::format("invalid configuration value '{}={}': color "
                                "muste be true or false",
                                key, value));
            }
        } else if (key == "elasticsearch") {
            config.elastic_config = value;
        } else {
            return util::unexpected(
                fmt::format("invalid configuration parameter '{}'", key));
        }
    }

    return config;
}

} // namespace impl::v1

namespace impl::v2 {

util::expected<std::vector<repo_description>, config_error>
parse_repository_array(const toml::node& input,
                       const envvars::state& calling_env) {
    const auto arr = input.as_array();
    if (!arr) {
        return make_config_error("repositories is not an array",
                                 input.source().begin.line);
    }

    std::vector<repo_description> result;
    result.reserve(arr->size());
    for (const auto& element : *arr) {
        std::optional<std::string> path{};
        std::optional<std::string> name{};
        auto priority = repo_description::default_priority;
        if (const auto tbl = element.as_table()) {
            for (const auto& entry : *tbl) {
                std::string_view key = entry.first.str();
                const auto& value = entry.second;
                if (key == "path") {
                    if (auto v = value.value<std::string>()) {
                        std::string expanded = calling_env.expand(
                            v.value(), envvars::expand_delim::curly);
                        if (auto parsed = parse_path(expanded)) {
                            path = std::move(expanded);
                        } else {
                            return make_config_error(
                                fmt::format("repository.path is not a valid "
                                            "path: {}",
                                            parsed.error().message()),
                                value.source().begin.line);
                        }
                    } else {
                        return make_config_error(
                            "repository.path must be a string describing a "
                            "valid path",
                            value.source().begin.line);
                    }
                } else if (key == "name") {
                    if (auto v = value.value<std::string>();
                        v && parse_repo_name(v.value())) {
                        name = v.value();
                    } else {
                        return make_config_error("repository.name is not valid",
                                                 value.source().begin.line);
                    }
                } else if (key == "priority") {
                    // lower values have higher priority; the built-in
                    // default repo has default_priority-1
                    const auto v = value.as_integer();
                    if (!v || v->get() < 0 ||
                        v->get() > std::numeric_limits<std::uint32_t>::max()) {
                        return make_config_error(
                            "repository.priority must be a non-negative "
                            "integer",
                            value.source().begin.line);
                    }
                    priority = static_cast<std::uint32_t>(v->get());
                } else {
                    return make_config_error(
                        fmt::format("unexpected key '{}'", key),
                        value.source().begin.line);
                }
            }
            if (!name) {
                return make_config_error("repository.name is not defined",
                                         element.source().begin.line);
            }
            if (!path) {
                return make_config_error("repository.path is not defined",
                                         element.source().begin.line);
            }
            // TODO: validate the inputs here
            // this should only generate warnings if an invalid repo is
            // specified, because an invalid description read from a system
            // configuration can't be modified by the user.
            result.push_back(
                {.name = std::move(name.value()),
                 .path = std::filesystem::path(std::move(path.value())),
                 .priority = priority});
        } else {
            return make_config_error("repositories is not a table",
                                     element.source().begin.line);
        }
    }

    return result;
}

util::expected<std::optional<std::string>, config_error>
parse_system(const toml::node& input) {
    if (const auto v = input.value<std::string>()) {
        if (const auto name = uenv::parse_cluster_name(v.value())) {
            // return the raw representation, which might be "*"
            // the value will be parsed again during generate_configuration()
            return v;
        }
    }

    return make_config_error("not a valid system name",
                             input.source().begin.line);
}

util::expected<std::string, config_error>
parse_elastic(const toml::node& input) {
    const auto tbl = input.as_table();
    if (!tbl) {
        return make_config_error("elastic configuration is not a table",
                                 input.source().begin.line);
    }

    std::optional<std::string> url{};

    // the nested loop is overkill when we only expect a single
    for (const auto& entry : *tbl) {
        std::string_view key = entry.first.str();
        const auto& value = entry.second;
        if (key == "url") {
            if (auto v = value.value<std::string>()) {
                url = v.value();
            } else {
                return make_config_error("elastic.url must be a string",
                                         value.source().begin.line);
            }
        } else {
            return make_config_error(fmt::format("unexpected key '{}'", key),
                                     value.source().begin.line);
        }
    }
    if (!url) {
        return make_config_error("elastic.url is not defined",
                                 input.source().begin.line);
    }

    return url.value();
}

// [[registries]]: a list of tables, each with a name, a url and an optional
// namespace. A name given two times in one file is an error.
util::expected<std::vector<named_registry>, config_error>
parse_registries(const toml::node& input) {
    const auto arr = input.as_array();
    if (!arr) {
        return make_config_error("registries must be an array of tables",
                                 input.source().begin.line);
    }
    std::vector<named_registry> out;
    for (const auto& node : *arr) {
        const auto line = node.source().begin.line;
        const auto tbl = node.as_table();
        if (!tbl) {
            return make_config_error("each entry of registries must be a table",
                                     line);
        }
        std::optional<std::string> name;
        std::optional<std::string> url;
        std::optional<std::string> nspace;
        for (const auto& [k, v] : *tbl) {
            const auto key = k.str();
            auto* field = key == "name"        ? &name
                          : key == "url"       ? &url
                          : key == "namespace" ? &nspace
                                               : nullptr;
            if (!field) {
                return make_config_error(
                    fmt::format("unexpected key 'registries.{}'", key),
                    v.source().begin.line);
            }
            auto value = v.value<std::string>();
            if (!value) {
                return make_config_error(
                    fmt::format("registries.{} must be a string", key),
                    v.source().begin.line);
            }
            *field = std::move(*value);
        }
        if (!name) {
            return make_config_error("registries.name is not defined", line);
        }
        if (!url) {
            return make_config_error(
                fmt::format("registries.url of '{}' is not defined", *name),
                line);
        }
        auto parsed_name = uenv::name::parse(*name);
        if (!parsed_name) {
            return make_config_error(
                fmt::format("registries.name '{}' is not a valid name: {}",
                            *name, parsed_name.error().message()),
                line);
        }
        for (const auto& r : out) {
            if (r.name == *parsed_name) {
                return make_config_error(
                    fmt::format("the registry '{}' is defined two times",
                                *name),
                    line);
            }
        }
        auto parsed_url = parse_registry_url(*url);
        if (!parsed_url) {
            return make_config_error(
                fmt::format("registries.url '{}' is not valid: {}", *url,
                            parsed_url.error().detail),
                line);
        }
        if (auto path = oci::split_registry(*parsed_url).prefix;
            !path.empty()) {
            if (auto r = oci::repository::parse(path); !r) {
                return make_config_error(
                    fmt::format("registries.url: the path '{}' is not a valid "
                                "repository name: {}",
                                path, r.error().detail),
                    line);
            }
        }
        std::optional<oci::repository> namespace_path;
        if (nspace) {
            auto r = oci::repository::parse(*nspace);
            if (!r) {
                return make_config_error(
                    fmt::format("registries.namespace '{}' is not a valid "
                                "repository name: {}",
                                *nspace, r.error().detail),
                    line);
            }
            namespace_path = std::move(*r);
        }
        out.push_back({.name = std::move(*parsed_name),
                       .url = std::move(*parsed_url),
                       .namespace_path = std::move(namespace_path)});
    }
    return out;
}

// [[referrers]]: a list of tables, each the rule of one kind of referrer.
util::expected<std::vector<referrer_rule>, config_error>
parse_referrers(const toml::node& input) {
    const auto arr = input.as_array();
    if (!arr) {
        return make_config_error("referrers must be an array of tables",
                                 input.source().begin.line);
    }
    // a list of strings, each one of the choices
    auto parse_set = [](std::string_view key, const toml::node& v,
                        const auto& choices)
        -> util::expected<std::set<std::decay_t<decltype(choices[0].second)>>,
                          config_error> {
        const auto line = v.source().begin.line;
        const auto values = v.as_array();
        if (!values) {
            return make_config_error(
                fmt::format("referrers.{} must be an array of strings", key),
                line);
        }
        std::set<std::decay_t<decltype(choices[0].second)>> out;
        for (const auto& e : *values) {
            auto text = e.value<std::string>();
            if (!text) {
                return make_config_error(
                    fmt::format("referrers.{} must be an array of strings",
                                key),
                    line);
            }
            auto it = std::ranges::find_if(
                choices, [&](const auto& c) { return c.first == *text; });
            if (it == std::end(choices)) {
                std::vector<std::string_view> names;
                for (const auto& c : choices) {
                    names.push_back(c.first);
                }
                return make_config_error(
                    fmt::format("referrers.{}: '{}' is not one of {}", key,
                                *text, fmt::join(names, ", ")),
                    line);
            }
            out.insert(it->second);
        }
        return out;
    };
    static constexpr std::pair<std::string_view, referrer_subject> subjects[] =
        {{"image", referrer_subject::image},
         {"layer", referrer_subject::layer}};
    static constexpr std::pair<std::string_view, referrer_op> ops[] = {
        {"copy", referrer_op::copy}, {"compose", referrer_op::compose}};

    std::vector<referrer_rule> out;
    for (const auto& node : *arr) {
        const auto line = node.source().begin.line;
        const auto tbl = node.as_table();
        if (!tbl) {
            return make_config_error("each entry of referrers must be a table",
                                     line);
        }
        referrer_rule rule;
        std::set<std::string> seen;
        for (const auto& [k, v] : *tbl) {
            const auto key = k.str();
            const auto vline = v.source().begin.line;
            seen.insert(std::string{key});
            if (key == "name" || key == "artifact_type") {
                auto text = v.value<std::string>();
                if (!text) {
                    return make_config_error(
                        fmt::format("referrers.{} must be a string", key),
                        vline);
                }
                if (key == "name") {
                    if (auto r = parse_referrer_name(*text); !r) {
                        return make_config_error(
                            fmt::format("referrers.name '{}' is not valid: {}",
                                        *text, r.error().detail),
                            vline);
                    }
                    rule.name = std::move(*text);
                } else {
                    if (auto r = oci::parse_media_type(*text); !r) {
                        return make_config_error(
                            fmt::format("referrers.artifact_type '{}' is not a "
                                        "valid media type: {}",
                                        *text, r.error().detail),
                            vline);
                    }
                    rule.artifact_type = std::move(*text);
                }
            } else if (key == "subjects") {
                auto r = parse_set(key, v, subjects);
                if (!r) {
                    return util::unexpected{std::move(r.error())};
                }
                rule.subjects = std::move(*r);
            } else if (key == "travel") {
                auto r = parse_set(key, v, ops);
                if (!r) {
                    return util::unexpected{std::move(r.error())};
                }
                rule.travel = std::move(*r);
            } else if (key == "fan_out") {
                auto b = v.value<bool>();
                if (!b) {
                    return make_config_error(
                        "referrers.fan_out must be boolean (true/false)",
                        vline);
                }
                rule.fan_out = *b;
            } else {
                return make_config_error(
                    fmt::format("unexpected key 'referrers.{}'", key), vline);
            }
        }
        for (const auto* key :
             {"name", "artifact_type", "subjects", "travel", "fan_out"}) {
            if (!seen.contains(key)) {
                return make_config_error(
                    fmt::format("referrers.{} is not defined", key), line);
            }
        }
        if (rule.subjects.empty()) {
            return make_config_error(
                fmt::format("referrers.subjects of '{}' is empty", rule.name),
                line);
        }
        for (const auto& r : out) {
            if (r.name == rule.name) {
                return make_config_error(
                    fmt::format("the referrer '{}' is defined two times",
                                rule.name),
                    line);
            }
            if (r.artifact_type == rule.artifact_type) {
                return make_config_error(
                    fmt::format("the referrers '{}' and '{}' have the same "
                                "artifact_type '{}'",
                                r.name, rule.name, rule.artifact_type),
                    line);
            }
        }
        out.push_back(std::move(rule));
    }
    return out;
}

// a key whose value is a name, for example default_registry or label.at
util::expected<uenv::name, config_error> parse_name_key(std::string_view key,
                                                        const toml::node& v) {
    const auto line = v.source().begin.line;
    auto value = v.value<std::string>();
    if (!value) {
        return make_config_error(fmt::format("{} must be a string", key), line);
    }
    auto n = uenv::name::parse(*value);
    if (!n) {
        return make_config_error(fmt::format("{} '{}' is not a valid name: {}",
                                             key, *value, n.error().message()),
                                 line);
    }
    return std::move(*n);
}

util::expected<config_base, config_error>
parse_config_toml(const toml::table& input, const envvars::state& calling_env) {
    // build a config from the key value
    config_base config;

    for (const auto& entry : input) {
        std::string_view key = entry.first.str();
        const auto& value = entry.second;
        if (key == "color") {
            if (auto v = value.value<bool>()) {
                spdlog::debug("parse_config_toml: added color {}", v.value());
                config.color = v;
            } else {
                return make_config_error(
                    "color field must be boolean (true/false)",
                    value.source().begin.line);
            }
        } else if (key == "elastic") {
            if (auto v = parse_elastic(value)) {
                spdlog::debug("parse_config_toml: added elastic {}", v.value());
                config.elastic_config = v.value();
            } else {
                return util::unexpected{v.error()};
            }
        } else if (key == "system_name") {
            if (auto v = parse_system(value)) {
                spdlog::debug("parse_config_toml: added system {}", v.value());
                config.system_name = v.value();
            } else {
                return util::unexpected{v.error()};
            }
        } else if (key == "repositories") {
            if (const auto v = parse_repository_array(value, calling_env)) {
                spdlog::debug("parse_config_toml: added {} repositories",
                              v.value().size());
                config.repos.accumulate(v.value());
            } else {
                return util::unexpected{v.error()};
            }
        } else if (key == "registries") {
            auto v = parse_registries(value);
            if (!v) {
                return util::unexpected{std::move(v.error())};
            }
            config.registries = std::move(*v);
        } else if (key == "referrers") {
            auto v = parse_referrers(value);
            if (!v) {
                return util::unexpected{std::move(v.error())};
            }
            config.referrers = std::move(*v);
        } else if (key == "default_registry") {
            auto v = parse_name_key("default_registry", value);
            if (!v) {
                return util::unexpected{std::move(v.error())};
            }
            config.default_registry = std::move(*v);
        } else if (key == "label") {
            const auto tbl = value.as_table();
            if (!tbl) {
                return make_config_error("label must be a table",
                                         value.source().begin.line);
            }
            for (const auto& [k, v] : *tbl) {
                const auto sub = k.str();
                auto* field = sub == "at"        ? &config.label_at
                              : sub == "percent" ? &config.label_percent
                                                 : nullptr;
                if (!field) {
                    return make_config_error(
                        fmt::format("unexpected key 'label.{}'", sub),
                        v.source().begin.line);
                }
                auto n = parse_name_key(fmt::format("label.{}", sub), v);
                if (!n) {
                    return util::unexpected{std::move(n.error())};
                }
                *field = std::move(*n);
            }
        } else if (key == "registry") {
            // The [registry] table of uenv 10 (url, default_namespace and
            // listing_url) is replaced by [[registries]] and default_registry.
            // It is ignored, and not an error, because a system configuration
            // that uenv cannot parse is discarded as a whole (see load_config):
            // thus a new uenv still runs on a system whose
            // /etc/uenv/config.toml has not been updated yet.
            //
            // spdlog, and not term::warn: this is a note for whoever maintains
            // the configuration file, and console logging is off unless
            // --verbose is given.
            spdlog::warn("the [registry] table (line {}) is no longer used "
                         "and is ignored: use [[registries]] and "
                         "default_registry.",
                         value.source().begin.line);
        } else {
            const auto error = fmt::format("unexpected key '{}'", key);
            spdlog::error("parse_config_toml: {}", error);
            return make_config_error(error, value.source().begin.line);
        }
    }

    return config;
}

util::expected<config_base, std::string>
read_config_file(const std::filesystem::path& path,
                 [[maybe_unused]] const envvars::state& calling_env) {
    if (auto r = util::check_file(path); !r) {
        return util::unexpected{fmt::format("the file {}", r.error())};
    }

    const auto result = toml::parse_file(path.string());
    if (!result) {
        spdlog::warn("read_config_file:: {} {}", path.string(),
                     result.error().description());
        const auto pos = result.error().source().begin;
        return util::unexpected(fmt::format("(line {} col {}) {}", pos.line,
                                            pos.column,
                                            result.error().description()));
    }

    const auto config = parse_config_toml(result.table(), calling_env);

    if (!config) {
        return util::unexpected{fmt::format("{}", config.error())};
    }
    return config.value();
}

} // namespace impl::v2

} // namespace uenv
