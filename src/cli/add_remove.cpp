// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// vim: ts=4 sts=4 sw=4 et

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>

#include <uenv/label_config.h>
#include <uenv/lookup.h>
#include <uenv/meta.h>
#include <uenv/oci_format.h>
#include <uenv/parse.h>
#include <uenv/settings.h>
#include <uenv/squashfs_layer.h>
#include <uenv/store.h>
#include <uenv/v1_meta.h>
#include <util/expected.h>
#include <util/fs.h>

#include "add_remove.h"
#include "help.h"
#include "terminal.h"
#include "util.h"

namespace uenv {

namespace {

struct image_add_args {
    std::string label;
    std::string source;
    bool move = false;
    // an env.json in place of the meta/env.json of the squashfs file
    std::optional<std::string> meta;
};

struct image_rm_args {
    std::string label;
};

std::string image_add_footer();
std::string image_rm_footer();

int image_add(const image_add_args& args, const global_settings& settings);
int image_rm(const image_rm_args& args, const global_settings& settings);

} // namespace

argparse::command image_add_command(const global_settings& settings) {
    using argparse::completion;
    argparse::command_builder<image_add_args> add_cli(
        "add", "add a uenv image to a repository");
    add_cli
        .add_positional("label", &image_add_args::label,
                        "the label of the uenv created in the repo, of the "
                        "form [+]name/version:tag[@system][%uarch]")
        .required()
        .complete(completion::none());
    add_cli.add_flag("move", &image_add_args::move,
                     "move the squahfs image instead of copying it.");
    add_cli
        .add_option("meta", &image_add_args::meta,
                    "an env.json file to use in place of the meta/env.json "
                    "of the squashfs file.")
        .complete(completion::file("*.json"));
    add_cli
        .add_positional("uenv", &image_add_args::source,
                        "the squashfs file to add to the repo.")
        .required()
        .complete(completion::file("*.squashfs"));
    add_cli.action([&settings](const image_add_args& args) {
        return image_add(args, settings);
    });

    add_cli.footer(image_add_footer);

    return std::move(add_cli).build();
}

argparse::command image_rm_command(const global_settings& settings) {
    using argparse::completion;
    argparse::command_builder<image_rm_args> rm_cli(
        "rm", "delete a uenv image from a repository");
    rm_cli.add_positional("uenv", &image_rm_args::label, "the uenv to remove.")
        .required()
        .complete(completion::custom("local_label"));
    rm_cli.action([&settings](const image_rm_args& args) {
        return image_rm(args, settings);
    });

    rm_cli.footer(image_rm_footer);

    return std::move(rm_cli).build();
}

namespace {

namespace fs = std::filesystem;

// the layer config of the squashfs file sqfs, from env_json if it is given,
// else from the meta/env.json of the file, with the name, version and release
// of the label
util::expected<layer_config, std::string>
config_of_squashfs(const fs::path& sqfs,
                   const std::optional<fs::path>& env_json,
                   const uenv_label& label) {
    auto env = env_json;
    if (!env) {
        env = find_meta_path(sqfs).env;
    }
    if (!env) {
        return util::unexpected{fmt::format(
            "{} has no meta/env.json: give one with --meta", sqfs.string())};
    }
    auto meta = v1::load_meta(*env);
    if (!meta) {
        return util::unexpected{std::move(meta.error())};
    }
    return v1::make_layer_config(
        *meta, v1::v1_label{*label.name, *label.version, *label.tag});
}

int image_add(const image_add_args& args, const global_settings& settings) {
    spdlog::info("image_add: trying to add uenv {} with label {}", args.source,
                 args.label);

    //
    // parse the cli args
    //

    // the label is the label that will be given to the uenv added to the repo
    auto marked = parse_marked_label(args.label);
    if (!marked) {
        term::error("the label {} is not valid: {}", args.label,
                    marked.error().message());
        return 1;
    }
    const bool as_layer = marked->layer;
    const auto& label = marked->label;
    if (!label.name || !label.version || !label.tag) {
        term::error("the label {} must provide at least name/version:tag",
                    args.label);
        return 1;
    }
    // only an image holds facts about a deployment, such as the system
    if (as_layer && label.system) {
        term::error("the label {} gives a system: a layer on its own has no "
                    "system",
                    args.label);
        return 1;
    }
    const auto& keys = settings.config.label;
    auto fields = label_fields_of(label, keys);
    if (!fields) {
        term::error("the label {} is not valid: {}", args.label,
                    fields.error());
        return 1;
    }

    auto file = parse_path(args.source);
    if (!file) {
        term::error("invalid squashfs file {}: {}", args.source,
                    file.error().message());
        return 1;
    }
    if (auto r = util::check_file(*file); !r) {
        term::error("invalid squashfs: {} {}", args.source, r.error());
        return 1;
    }
    auto abs = util::absolute_path(*file);
    if (!abs) {
        term::error("invalid squashfs file {}: {}", args.source, abs.error());
        return 1;
    }
    const fs::path sqfs = *abs;

    std::optional<fs::path> env_json;
    if (args.meta) {
        auto meta_file = parse_path(*args.meta);
        if (!meta_file) {
            term::error("invalid --meta file {}: {}", *args.meta,
                        meta_file.error().message());
            return 1;
        }
        if (auto r = util::check_file(*meta_file); !r) {
            term::error("invalid --meta file: {} {}", *args.meta, r.error());
            return 1;
        }
        env_json = *meta_file;
    }

    // the layer config: from env.json, with the label. The uarch is a fact
    // of the layer, and the system a fact of the image.
    auto cfg = config_of_squashfs(sqfs, env_json, label);
    if (!cfg) {
        term::error("invalid source {}: {}", args.source, cfg.error());
        return 1;
    }
    std::map<uenv::name, std::string> image_meta;
    if (auto it = fields->meta.find(keys.at); it != fields->meta.end()) {
        image_meta.insert(*it);
        fields->meta.erase(it);
    }
    cfg->label = with_fields(cfg->label, *fields);

    // Open the repository
    auto store = concretise_user_repo(settings.config);
    if (!store) {
        term::error("unable to open repo: {}", store.error());
        return 1;
    }

    // check whether the label already exists in the repo
    {
        auto q =
            query_of_label(as_layer, label, keys, std::nullopt, args.label);
        if (!q) {
            term::error("the label {} is not valid: {}", args.label, q.error());
            return 1;
        }
        q->by_id.reset();
        auto existing = find_records(*store, *q);
        if (!existing) {
            term::error("unable to query the repository: {}", existing.error());
            return 1;
        }
        if (!existing->empty()) {
            term::error("a uenv already exists with the label {}", args.label);
            return 1;
        }
    }

    // copy the squashfs file into the repository, or link it for a move.
    // Hashing reads the whole file, so show progress for it.
    std::error_code ec;
    const auto size = fs::file_size(sqfs, ec);
    auto bar = make_transfer_bar(
        ec ? 0u : size, fmt::format("adding {}", sqfs.filename().string()));
    auto progress = [&bar](std::uint64_t done) { bar->update(done); };
    auto stored = args.move ? store->link_file(sqfs, progress)
                            : store->put_file(sqfs, progress);
    // stop the bar before anything else is printed, so that an error message
    // does not land on the bar's line.
    if (stored) {
        bar->finish();
    } else {
        bar->stop();
        if (args.move) {
            term::error("unable to add the uenv: {}\n{}", stored.error(),
                        help::item{help::block{
                            help::block::admonition::note,
                            fmt::format("check that the file {} is on the "
                                        "same filesystem as the repository.",
                                        sqfs.string())}});
        } else {
            term::error("unable to add the uenv: {}", stored.error());
        }
        return 1;
    }

    auto objects =
        oci_format::make_added_objects(*cfg, *stored, image_meta, as_layer);
    if (!objects) {
        term::error("unable to add the uenv: {}", objects.error());
        return 1;
    }
    if (auto r = store->add(objects->blobs, objects->digest); !r) {
        term::error("unable to add the uenv: {}", r.error());
        return 1;
    }

    // the file is in the repository: the move removes the source
    if (args.move) {
        if (fs::remove(sqfs, ec); ec) {
            term::warn("the uenv was added, but {} could not be removed: {}",
                       sqfs.string(), ec.message());
        }
    }

    term::msg("added {}{} id={} digest={}", as_layer ? "+" : "",
              format_as(cfg->label), oci_format::id_of(objects->digest),
              objects->digest.string());
    return 0;
}

int image_rm(const image_rm_args& args, const global_settings& settings) {
    spdlog::info("image rm {}", args.label);

    auto query =
        parse_label_query(args.label, settings.config.label, std::nullopt);
    if (!query) {
        term::error("{}", query.error());
        return 1;
    }
    // a label must give at least name/version:tag, so that an rm never
    // deletes a uenv that the user did not name
    if (!query->by_id && (!query->query.version || !query->query.release)) {
        term::error("the label {} does not provide at least name/version:tag",
                    args.label);
        return 1;
    }

    // find/create and open the default repository
    auto user_store = concretise_user_repo(settings.config);
    if (!user_store) {
        term::error("unable to open repo: {}", user_store.error());
        return 1;
    }
    std::vector<opened_store> stores;
    stores.push_back(
        {.repo = *settings.config.user_repo(), .s = std::move(*user_store)});
    auto& store = stores.front().s;

    auto found = find_unique_object(stores, *query);
    if (!found) {
        term::error("{}", found.error());
        return 1;
    }
    if (query->layer) {
        auto standalone = store.standalone_layers({.id = found->digest});
        if (!standalone) {
            term::error("unable to query the repository: {}",
                        standalone.error());
            return 1;
        }
        if (standalone->empty()) {
            term::error(
                "the layer {} is part of an image: remove the image instead",
                format_as(found->label));
            return 1;
        }
    }

    auto deleted = store.remove(found->digest);
    if (!deleted) {
        term::error("unable to remove {}: {}", args.label, deleted.error());
        return 1;
    }
    term::msg("removed {}{} id={} ({} blobs deleted)", query->layer ? "+" : "",
              format_as(found->label), oci_format::id_of(found->digest),
              deleted->size());
    return 0;
}

std::string image_add_footer() {
    using enum help::block::admonition;
    using help::lst;

    std::vector<help::item> items{
        // clang-format off
        help::block{none, "Add a uenv image to a repository." },
        help::linebreak{},
        help::block{xmpl, "add an image to the default repository:"},
        help::block{code,   "uenv image add myenv/24.7:v1@todi%gh200 ./store.squashfs"},
        help::block{none, fmt::format("the label must have the form {}: the system and the uarch are optional.", lst("name/version:tag@system%uarch"))},
        help::linebreak{},
        help::block{xmpl, "add a squashfs file as a layer on its own, a building block of other images:"},
        help::block{code,   "uenv image add +tools/1.0:v1%gh200 ./tools.squashfs"},
        help::block{none, "a layer has no system: only an image is deployed on a system."},
        help::linebreak{},
        help::block{xmpl, "add an image by moving the input image into the repository:"},
        help::block{code,   "uenv image add --move myenv/24.7:v1@todi%gh200 ./store.squashfs"},
        help::block{none, "this method is significantly faster for large image files, however it should"},
        help::block{none, "only be used when the original input squashfs file is no longer needed."},
        help::block{none, "The file must be on the same file system as the repository."},
        help::linebreak{},
        help::block{xmpl, "add a squashfs file with an env.json that is not in the file:"},
        help::block{code,   "uenv image add --meta=./env.json myenv/24.7:v1@todi%gh200 ./store.squashfs"},
        help::block{none, "the env.json replaces the meta/env.json of the squashfs file, if it has one."},
        help::block{none, "Its mount point, description and views make the layer: the label gives the"},
        help::block{none, "name, version and tag. The optional fields \"relocatable\" and \"overlay\""},
        help::block{none, "(true or false, false if absent) are the flags of the layer."},

        // clang-format on
    };

    return fmt::format("{}", fmt::join(items, "\n"));
}

std::string image_rm_footer() {
    using enum help::block::admonition;
    std::vector<help::item> items{
        // clang-format off
        help::block{none, "Remove a uenv image from a repository." },
        help::block{none, "Use this command to remove uenv that have been pulled or added." },
        help::linebreak{},
        help::block{xmpl, "by label"},
        help::block{code,   "uenv image rm prgenv-gnu/24.7:v1"},
        help::block{code,   "uenv image rm prgenv-gnu/24.7:v1@daint%gh200"},
        help::linebreak{},
        help::block{xmpl, "a layer on its own"},
        help::block{code,   "uenv image rm +tools/1.0:v1"},
        help::linebreak{},
        help::block{xmpl, "by sha"},
        help::block{code,   "uenv image rm abcd1234abcd1234abcd1234abcd1234abcd1234abcd1234abcd1234abcd1234"},
        help::linebreak{},
        help::block{xmpl, "by id"},
        help::block{code,   "uenv image rm abcd1234abcd1234"},
        help::linebreak{},
        help::block{note, "the files of the image that no other image uses are deleted."},
        // clang-format on
    };

    return fmt::format("{}", fmt::join(items, "\n"));
}

} // namespace

} // namespace uenv
