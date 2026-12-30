// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// vim: ts=4 sts=4 sw=4 et
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <uenv/parse.h>
#include <uenv/record_print.h>
#include <uenv/repo_config.h>
#include <uenv/store.h>
#include <util/expected.h>
#include <util/fs.h>

#include "help.h"
#include "repo.h"
#include "terminal.h"
#include "uenv.h"

namespace uenv {

namespace {

struct repo_create_args {
    std::optional<std::string> path;
};

struct repo_status_args {
    std::optional<std::string> repo;
    // print output in json format
    bool json = false;
};

struct repo_update_args {
    std::string repo;
    // prune without the grace period
    bool force = false;
};

std::string repo_footer();

int repo_create(const repo_create_args& args, const global_settings& settings);
int repo_status(const repo_status_args& args, const global_settings& settings);
int repo_update(const repo_update_args& args, const global_settings& settings);

} // namespace

argparse::command repo_command(const global_settings& settings) {
    using argparse::completion;
    argparse::command_builder<> repo_cli(
        "repo", "manage and query uenv image repositories");

    // add the create command, i.e. `uenv repo create ...`
    argparse::command_builder<repo_create_args> create_cli(
        "create", "create a new uenv repository");

    create_cli
        .add_positional("path", &repo_create_args::path,
                        "path of the repo to create")
        .complete(completion::directory());
    create_cli.action([&settings](const repo_create_args& args) {
        return repo_create(args, settings);
    });

    // add the status command, i.e. `uenv repo status ...`
    argparse::command_builder<repo_status_args> status_cli(
        "status", "status of an existing uenv repository");
    status_cli
        .add_positional("repo", &repo_status_args::repo,
                        "the repo (one of [path] or [name])")
        .complete(completion::custom("repo"));
    status_cli.add_flag("json", &repo_status_args::json,
                        "output in json format");
    status_cli.action([&settings](const repo_status_args& args) {
        return repo_status(args, settings);
    });

    // add the update command, i.e. `uenv repo update ...`
    argparse::command_builder<repo_update_args> update_cli(
        "update", "update an existing uenv repository");

    update_cli
        .add_positional("repo", &repo_update_args::repo, "repository to update")
        .required()
        .complete(completion::custom("repo"));
    update_cli.add_flag(
        "force", &repo_update_args::force,
        "also delete unused files that changed in the last 24 "
        "hours: use only when nothing writes to the repository");
    update_cli.action([&settings](const repo_update_args& args) {
        return repo_update(args, settings);
    });

    repo_cli.add_subcommand(std::move(create_cli).build());
    repo_cli.add_subcommand(std::move(status_cli).build());
    repo_cli.add_subcommand(std::move(update_cli).build());
    repo_cli.footer(repo_footer);

    return std::move(repo_cli).build();
}

namespace {

util::expected<repo_description, std::string>
resolve_repo(std::optional<std::string> path, const global_settings& settings) {
    if (path) {
        if (auto result = parse_path(*path); !result) {
            return util::unexpected(result.error().message());
        }
        return repo_description{.name = "cli",
                                .path = std::filesystem::path(*path)};
    }

    if (auto repo = settings.config.user_repo()) {
        return repo.value();
    }
    return util::unexpected("no repo path provided");
}

// parse a CLI repo argument string and resolve it against the configured repo
// list. Returns a fully resolved repo_description or an error message.
// altname: if non-empty, used as the repo name when the argument is a bare
// path (no explicit name), e.g. "cli".
util::expected<repo_description, std::string>
resolve_repo_arg(const std::string& arg, const repo_list& repos,
                 const std::string& altname = "") {
    auto label = uenv::parse_repo_label(arg);
    if (!label) {
        return util::unexpected(fmt::format(
            "invalid repository description: {}", label.error().message()));
    }
    auto result = repos.pick(label.value());
    if (result && !altname.empty() && label->is_path()) {
        result->name = altname;
    }
    return result;
}

// the label of a record that update deletes, with the layer marker
std::string label_of(const update_report::missing_record& r) {
    return fmt::format("{}{}", r.layer ? "+" : "", format_as(r.label));
}

int repo_create(const repo_create_args& args, const global_settings& settings) {
    auto repo = resolve_repo(args.path, settings);
    if (!repo) {
        term::error("invalid repository path: {}", repo.error());
        return 1;
    }
    spdlog::info("attempting to create uenv repo at {}", repo->path);

    // store::create opens a repository that exists: creating one again is an
    // error, as it always was
    if (inspect_repo(repo->path) != repo_layout::none) {
        term::error("unable to create repository: {} is already a repository "
                    "or is not a directory",
                    repo->path);
        return 1;
    }
    if (auto result = store::create(repo->path); !result) {
        term::error("unable to create repository: {}", result.error());
        return 1;
    }
    term::msg("the repository {} has been created.",
              color::yellow(repo->path.string()));
    return 0;
}

// The state of one repository, for repo status.
struct repo_state {
    // readwrite, readonly, no_exist, invalid or out-of-date
    std::string status;
    // what repo update would do: absent if the repository can not be read
    std::optional<update_report> report;
};

util::expected<repo_state, std::string>
state_of(const std::filesystem::path& path) {
    switch (inspect_repo(path)) {
    case repo_layout::none:
        return repo_state{.status = "no_exist"};
    case repo_layout::invalid:
        return repo_state{.status = "invalid"};
    case repo_layout::v1_only:
        return repo_state{.status = "out-of-date"};
    case repo_layout::v2:
        break;
    }
    const auto writable =
        util::file_access_level(path) == util::file_level::readwrite;
    auto s = store::open(path, util::sqlite::open_mode::readonly);
    if (!s) {
        return util::unexpected{std::move(s.error())};
    }
    auto report = s->update({.dry_run = true});
    if (!report) {
        return util::unexpected{std::move(report.error())};
    }
    return repo_state{.status = writable ? "readwrite" : "readonly",
                      .report = std::move(*report)};
}

// JSON output generates a json string like the following
// {
//  "repos": [
//     {
//       "name": "default",
//       "path": "/scratch/.repo",
//       "priority": 10,
//       "status": "readwrite",
//       // the changes that `uenv repo update` would make: "storage" (records
//       // with missing files), "prune" (unused files) and "convert" (a v1
//       // repository)
//       "updates": ["storage", "prune"],
//       // the records with missing files, that update would delete
//       "digest-remove": [{
//           "digest": "sha256:aa78...",
//           "labels": ["bilby/23:v2"]
//         }
//       ],
//       // the unused files that update would delete, and their size in
//       // bytes, and the unused files that it keeps because they changed in
//       // the last 24 hours
//       "prune": {"files": 2, "bytes": 1024, "recent": 0}
//     }
//   ]
// }
int repo_status(const repo_status_args& args, const global_settings& settings) {
    repo_list repos{};
    if (args.repo) {
        auto repo =
            resolve_repo_arg(args.repo.value(), settings.config.repos, "cli");
        if (!repo) {
            term::error("{}", repo.error());
            return 1;
        }
        repos.accumulate(std::vector<repo_description>{repo.value()});
    } else {
        repos.accumulate(settings.config.repos);
    }

    using nlohmann::json;
    auto json_repos = json::array();
    for (auto& repo : repos) {
        auto state = state_of(repo.path);
        if (!state) {
            term::error("the repository at {} could not be opened: {}",
                        repo.path, state.error());
            return 1;
        }

        std::vector<std::string> updates;
        if (state->status == "out-of-date") {
            updates.push_back("convert");
        }
        if (state->report && !state->report->missing.empty()) {
            updates.push_back("storage");
        }
        if (state->report && !state->report->pruned.empty()) {
            updates.push_back("prune");
        }

        // output the results as json
        if (args.json) {
            json json_entry;
            json_entry["name"] = repo.name;
            json_entry["path"] = repo.path.string();
            json_entry["priority"] = repo.priority;
            json_entry["status"] = state->status;
            json_entry["updates"] = updates;
            json_entry["digest-remove"] = json::array();
            if (const auto& r = state->report) {
                for (const auto& m : r->missing) {
                    json_entry["digest-remove"].push_back(
                        {{"digest", m.digest.string()},
                         {"labels", json::array({label_of(m)})}});
                }
                json_entry["prune"] = {{"files", r->pruned.size()},
                                       {"bytes", r->released},
                                       {"recent", r->recent.size()}};
            }
            json_repos.push_back(json_entry);
            continue;
        }

        // output the results in human readable form (the default)
        const auto where = fmt::format("{}:{}", color::yellow(repo.name),
                                       color::cyan(repo.path.string()));
        if (state->status == "no_exist") {
            term::msg("{} is not a repository", where);
        } else if (state->status == "out-of-date") {
            term::msg("{} is out of date", where);
        } else {
            term::msg("{} is {}", where, state->status);
        }
        if (const auto& r = state->report) {
            if (!r->missing.empty()) {
                term::msg("  - has missing uenv images:");
                for (const auto& m : r->missing) {
                    term::msg("    {} {}", m.digest, label_of(m));
                }
            }
            if (!r->pruned.empty()) {
                term::msg("  - has {} unused files ({})", r->pruned.size(),
                          size_string(r->released));
            }
            if (!r->recent.empty()) {
                term::msg("  - has {} unused files that changed in the last "
                          "24 hours, which update keeps",
                          r->recent.size());
            }
        }
        if (!updates.empty()) {
            term::msg(
                "\nrun '{}' to apply updates to the repository",
                color::yellow(fmt::format("uenv repo update {}", repo.path)));
        }
    }

    // print a user-friendly message if not outputing json and there are no
    // repos
    if (!args.json && repos.empty()) {
        term::warn("{}", messages::no_repos());
    }

    if (args.json) {
        json output;
        output["repos"] = json_repos;
        term::msg("{}", output.dump());
    }

    return 0;
}

int repo_update(const repo_update_args& args, const global_settings& settings) {
    auto repo = resolve_repo_arg(args.repo, settings.config.repos, "cli");
    if (!repo) {
        term::error("{}", repo.error());
        return 1;
    }

    if (util::file_access_level(repo->path) != util::file_level::readwrite &&
        inspect_repo(repo->path) == repo_layout::v2) {
        term::error("the repository at {} is read only", repo->path);
        return 1;
    }
    auto s = store::open(repo->path, util::sqlite::open_mode::readwrite);
    if (!s) {
        term::error("{}", s.error());
        return 1;
    }
    auto report = s->update({.force = args.force});
    if (!report) {
        term::error("{}", report.error());
        return 1;
    }

    if (!report->missing.empty()) {
        term::msg("the repository at {} has missing uenv images:", repo->path);
        for (const auto& m : report->missing) {
            term::msg("  removing stale ref {} {}", m.digest, label_of(m));
        }
    }
    if (!report->pruned.empty()) {
        term::msg("deleted {} unused files ({})", report->pruned.size(),
                  size_string(report->released));
    }
    if (!report->recent.empty()) {
        term::msg("kept {} unused files that changed in the last 24 hours: "
                  "use --force to delete them",
                  report->recent.size());
    }

    term::msg("The repository {} is up to date", repo->path);
    return 0;
}

std::string repo_footer() {
    using enum help::block::admonition;
    using help::block;
    using help::linebreak;
    using help::lst;
    std::vector<help::item> items{
        // clang-format off
        block{none, "Create, query and update uenv image repositories."},
        linebreak{},
        block{none, "Uenv repositories (repos) are a directory on the file system that contains"},
        block{none, "an sqlite database with information about uenv in the repo and the files"},
        block{none, "of each uenv in the repo."},
        linebreak{},
        block{note, "The default uenv repository is the repository named 'default' in the uenv"},
        block{none, "configuration files. If none is configured, it is $SCRATCH/.uenv-images if SCRATCH"},
        block{none, "is defined, otherwise $HOME/.uenv/repo."},
        linebreak{},
        block{xmpl, "To get the status of a repository"},
        block{code,   "# status of the default repository"},
        block{code,   "uenv repo status"},
        block{code,   "# pass the path of a repository as an additional argument"},
        block{code,   "uenv repo status $HOME/custom-repo"},
        linebreak{},
        block{note, "The 'repo status' command provides information including whether"},
        block{none, "  - it is read-only or read-write."},
        block{none, "  - image files have been deleted without updating the database,"},
        block{none, "    e.g. by scratch cleanup policies."},
        block{none, "  - it has files that no image uses."},
        block{none, "See the repo update command to synchronise the database and delete unused files."},
        linebreak{},
        block{xmpl, "The --json flag returns output in JSON format for integration into tools and scripts"},
        block{code,   "uenv repo status --json"},
        linebreak{},
        block{xmpl, "The 'repo create' sub-command creates a new empty repository:"},
        block{code,   "uenv repo create $HOME/my-repo"},
        block{none, "will create a new repository at $HOME/my-repo."},
        linebreak{},
        block{note, "The path argument is optional: if it is not passed uenv will attempt to create"},
        block{none, "a repo in the default location."},
        linebreak{},
        block{xmpl, "The 'repo update' sub-command applies updates to a repository:"},
        block{code,   "uenv repo update default"},
        block{none, "will update the default repo."},
        linebreak{},
        block{code,   "uenv repo update $HOME/my-repo"},
        block{none, "will update the repository at the custom location ~/my-repo."},
        linebreak{},
        block{note, "An update:"},
        block{none, "  - removes uenv from the database if their files do not exist, which can"},
        block{none, "    occur to repos on non-default locations that are subject to clean up"},
        block{none, "    policies."},
        block{none, "  - deletes the files that no uenv uses. A file that changed in the last"},
        block{none, "    24 hours is kept, because an image add or pull can be writing it: the"},
        block{none, "    --force flag also deletes these. Use it only when nothing writes to"},
        block{none, "    the repository."},
        // clang-format on
    };

    return fmt::format("{}", fmt::join(items, "\n"));
}

} // namespace

} // namespace uenv
