// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// vim: ts=4 sts=4 sw=4 et

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <uenv/image.h>
#include <uenv/lookup.h>
#include <uenv/oci_format.h>
#include <uenv/record_print.h>
#include <uenv/session.h>
#include <uenv/uenv_list.h>
#include <util/color.h>
#include <util/expected.h>

#include "help.h"
#include "inspect.h"
#include "terminal.h"
#include "uenv.h"

namespace uenv {

namespace {

struct image_inspect_args {
    std::string uenv;
    bool json = false;
};

std::string image_inspect_footer();

int image_inspect(const image_inspect_args& args,
                  const global_settings& settings);

} // namespace

argparse::command image_inspect_command(const global_settings& settings) {
    using argparse::completion;
    argparse::command_builder<image_inspect_args> inspect_cli(
        "inspect", "print information about a uenv, or a list of uenv.");
    inspect_cli.add_flag("json", &image_inspect_args::json,
                         "print the information as JSON.");
    inspect_cli
        .add_positional("uenv", &image_inspect_args::uenv,
                        "the uenv to inspect: a label, a list or a file.")
        .required()
        .complete(completion::custom("uenv_list"));
    inspect_cli.action([&settings](const image_inspect_args& args) {
        return image_inspect(args, settings);
    });

    inspect_cli.footer(image_inspect_footer);

    return std::move(inspect_cli).build();
}

namespace {

using nlohmann::json;

// what inspect shows: an image, a layer, or the session of a list
struct shown {
    std::string kind;
    std::string label;
    std::string description;
    std::map<uenv::name, std::string> meta;
    std::optional<oci::digest> digest;
    // the repository where the uenv was found, as name:path
    std::optional<std::string> repo;
    std::vector<named_layer> layers;
    std::vector<std::pair<std::string, image_view>> views;
    std::vector<std::string> default_views;
};

// one uenv as it is: an image, or a layer with the views of its raise
shown show_uenv(const resolved_uenv& u) {
    const auto& source = u.source;
    shown out{.kind = source.is_layer() ? "layer" : "image",
              .label = format_as(source.label()),
              .meta = source.label().meta,
              .repo = u.repo,
              .layers = source.layers()};
    if (source.is_layer()) {
        out.description = source.as_layer().description;
        out.digest = source.as_layer().digest();
    } else {
        out.description = source.as_image().description();
        out.digest = source.as_image().digest();
    }
    for (auto& [name, v] : source.views()) {
        out.views.push_back({name.string(), v});
    }
    if (auto d = source.default_view()) {
        out.default_views.push_back(d->string());
    }
    return out;
}

// a list: the session that uenv would start
shown show_session(const session& s) {
    std::vector<std::string> names;
    for (const auto& u : s.uenvs()) {
        names.push_back(u.name.string());
    }
    shown out{.kind = "session",
              .label = fmt::format("{}", fmt::join(names, ",")),
              .layers = s.layers()};
    for (auto& [name, v] : s.views()) {
        out.views.push_back({format_as(name), v});
    }
    for (auto& d : s.default_views()) {
        out.default_views.push_back(format_as(d));
    }
    return out;
}

std::string id_string(const std::optional<oci::digest>& d) {
    return d ? oci_format::id_of(*d).string() : std::string{};
}

json to_json(const shown& image) {
    json layers = json::array();
    for (const auto& entry : image.layers) {
        const auto& l = entry.layer;
        // the same shape as the image views: name -> {description, env}
        json views = json::object();
        for (const auto& [name, view] : l.views) {
            views[name.string()] = {{"description", view.description},
                                    {"env", oci_format::env_to_json(view.env)}};
        }
        layers.push_back(
            {{"alias", entry.alias.string()},
             {"mount", entry.mount.string()},
             {"build_mount", l.mount.string()},
             {"relocatable", l.relocatable},
             {"overlay", l.overlay},
             {"label", format_as(l.label)},
             {"meta", meta_json(l.label.meta)},
             {"digest", l.digest() ? json(l.digest()->string()) : json()},
             {"id", l.digest() ? json(id_string(l.digest())) : json()},
             {"squashfs", l.store.file ? json(l.store.file->string()) : json()},
             {"views", views}});
    }
    json views = json::object();
    for (const auto& [name, view] : image.views) {
        json include = json::array();
        for (const auto& ref : view.include) {
            include.push_back(format_as(ref));
        }
        views[name] = {{"description", view.description},
                       {"include", include},
                       {"env", oci_format::env_to_json(view.env)}};
    }
    return {{"kind", image.kind},
            {"label", image.label},
            {"description", image.description},
            {"meta", meta_json(image.meta)},
            {"digest", image.digest ? json(image.digest->string()) : json()},
            {"id", image.digest ? json(id_string(image.digest)) : json()},
            {"repo", image.repo ? json(*image.repo) : json()},
            {"layers", layers},
            {"views", views},
            {"default_views", image.default_views}};
}

// the colors of v1: a field in blue, a name in yellow, a value in cyan. The
// views first: they are what a user loads.
void print_text(const shown& image) {
    term::msg("{} {}", color::blue(image.kind), color::yellow(image.label));
    if (!image.description.empty()) {
        term::msg("  {}", image.description);
    }
    if (image.repo) {
        term::msg("  {} {}", color::blue("repo:"), color::cyan(*image.repo));
    }
    if (image.views.empty()) {
        term::msg("  {} none", color::blue("views:"));
    } else {
        term::msg("  {}", color::blue("views:"));
        for (const auto& [name, view] : image.views) {
            const bool is_default =
                std::ranges::find(image.default_views, name) !=
                image.default_views.end();
            term::msg("    {}{}{}", color::yellow(name),
                      is_default ? color::red(" (default)") : std::string{},
                      view.description.empty() ? std::string{}
                                               : ": " + view.description);
        }
    }
    if (image.digest) {
        term::msg("  {} {}", color::blue("digest:"),
                  color::cyan(image.digest->string()));
    }
    if (image.meta.empty()) {
        term::msg("  {} none", color::blue("meta:"));
    } else {
        term::msg("  {}", color::blue("meta:"));
        for (const auto& [key, value] : image.meta) {
            term::msg("    {}: {}", color::yellow(key.string()),
                      color::cyan(value));
        }
    }
    // each layer by its alias, the name that views and compose files use,
    // then its id: a squashfs file that is inspected directly has no id
    std::size_t alias_width = 0;
    std::size_t label_width = 0;
    for (const auto& entry : image.layers) {
        alias_width = std::max(alias_width, entry.alias.string().size());
        label_width =
            std::max(label_width, format_as(entry.layer.label).size());
    }
    term::msg("  {}", color::blue("layers:"));
    for (const auto& entry : image.layers) {
        const auto digest = entry.layer.digest();
        const std::string id =
            digest ? id_string(digest) : std::string(16, '-');
        std::string marks;
        if (entry.layer.relocatable) {
            marks += " (relocatable)";
        }
        if (entry.layer.overlay) {
            marks += " (overlay)";
        }
        term::msg(
            "    {}  {}  {}  {}{}",
            color::yellow(
                fmt::format("{:<{}}", entry.alias.string(), alias_width)),
            id,
            fmt::format("{:<{}}", format_as(entry.layer.label), label_width),
            color::cyan(entry.mount.string()), marks);
    }
}

int image_inspect(const image_inspect_args& args,
                  const global_settings& settings) {
    spdlog::info("image inspect {}", args.uenv);

    auto requests = parse_uenv_list(args.uenv, settings.config.label,
                                    settings.config.system_name);
    if (!requests) {
        term::error("invalid uenv specification: {}", requests.error());
        return 1;
    }
    auto stores = open_stores(settings.config.repos);
    if (!stores) {
        term::error("{}", stores.error());
        return 1;
    }
    auto resolved = resolve_uenvs(*stores, *requests);
    if (!resolved) {
        term::error("{}", resolved.error());
        term::hint("{}",
                   (settings.config.repos.empty() ? messages::no_repos()
                                                  : messages::no_matches()));
        return 1;
    }

    // one uenv with no alias and no mount point: the image or the layer as it
    // is. A list: the session that uenv would start, with the default rules.
    shown image;
    const auto& first = resolved->front();
    if (resolved->size() == 1u && !first.alias && !first.mount) {
        image = show_uenv(first);
    } else {
        auto s = make_session(std::move(*resolved), rule_set{});
        if (!s) {
            term::error("{}", s.error());
            return 1;
        }
        for (const auto& w : s->warnings()) {
            term::warn("{}", w);
        }
        image = show_session(*s);
    }

    if (args.json) {
        term::msg("{}", to_json(image).dump(2));
    } else {
        print_text(image);
    }
    return 0;
}

std::string image_inspect_footer() {
    using enum help::block::admonition;
    std::vector<help::item> items{
        // clang-format off
        help::block{none, "Display detailed information about a uenv." },
        help::linebreak{},
        help::block{xmpl, "inspect a uenv using a label"},
        help::block{code,   "uenv image inspect prgenv-gnu/24.7:v1"},
        help::linebreak{},
        help::block{xmpl, "inspect a layer on its own"},
        help::block{code,   "uenv image inspect +tools/1.0:v1"},
        help::linebreak{},
        help::block{xmpl, "inspect with JSON output"},
        help::block{code,   "uenv image inspect --json prgenv-gnu/24.7:v1"},
        help::block{none, "the JSON output has each field, for example the squashfs file of each layer:"},
        help::block{code,   "uenv image inspect --json prgenv-gnu/24.7:v1 | jq -r '.layers[0].squashfs'"},
        help::linebreak{},
        help::block{xmpl, "inspect a uenv from a squashfs file path"},
        help::block{code,   "uenv image inspect /path/to/store.squashfs"},
        help::linebreak{},
        help::block{xmpl, "inspect the session of a list of uenv, as uenv start would make it"},
        help::block{code,   "uenv image inspect prgenv-gnu/24.7:v1,tools=+tools/1.0:v1:/opt/tools"},
        help::linebreak{},
        help::block{note, "when using a label, it must uniquely identify the uenv."},
        help::block{none, "If more than one uenv matches the label, an error message is printed."},
        // clang-format on
    };

    return fmt::format("{}", fmt::join(items, "\n"));
}

} // namespace

} // namespace uenv
