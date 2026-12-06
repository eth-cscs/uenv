// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// vim: ts=4 sts=4 sw=4 et
#include <string>

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <nlohmann/json.hpp>
#include <spdlog/spdlog.h>

#include <filesystem>

#include "build.h"
#include "cli/terminal.h"
#include "fmt/base.h"
#include "help.h"
#include "site/site.h"
#include "uenv/parse.h"
#include "util/archive.h"
#include "util/curl.h"
#include "util/fs.h"

namespace uenv {

namespace {

struct build_args {
    bool spack_develop = false;
    std::string uenv_recipe_path;
    std::string uenv_label;
    std::optional<std::string> system;
};

std::string build_footer();
std::string format_reply(const std::string&);
int build(const build_args& args, const global_settings& settings);

} // namespace

std::string format_reply(const std::string&);

argparse::command build_command(const global_settings& settings) {
    using argparse::completion;
    argparse::command_builder<build_args> build_cli(
        "build", "build a uenv from a local recipe");
    build_cli.add_flag("develop", &build_args::spack_develop,
                       "Assume spack@develop");
    build_cli
        .add_positional("recipe", &build_args::uenv_recipe_path,
                        "Path to uenv recipe")
        .required()
        .complete(completion::directory());
    build_cli
        .add_positional("label", &build_args::uenv_label,
                        "UENV description: <name>/<version>@<system>%<uarch>")
        .required()
        .complete(completion::none());
    build_cli.footer(build_footer);
    build_cli.action(
        [&settings](const build_args& args) { return build(args, settings); });

    return std::move(build_cli).build();
}

namespace {

std::string build_footer() {
    using enum help::block::admonition;
    using help::lst;
    std::vector<help::item> items{
        // clang-format off
        help::block{none, "Build uenv images." },
        help::linebreak{},
        help::block{none, fmt::format("For more information on how to use individual commands use the {} flag.", lst("--help")) },
        help::linebreak{},
        help::block{xmpl, "Build QuantumESPRESSO UENV" },
        help::block{code, "uenv build /path/to/QE/recipe quantumespresso/v7.3.1@daint%gh200"},
        help::linebreak{},
        // clang-format on
    };

    return fmt::format("{}", fmt::join(items, "\n"));
}

int build(const build_args& args,
          [[maybe_unused]] const global_settings& settings) {

    auto label = parse_uenv_label(args.uenv_label);

    if (!label) {
        term::error("Couldn't parse label: {}", label.error().message());
        return 1;
    }

    if (!(label->name && label->version && label->system && label->uarch &&
          !label->tag)) {
        term::error(
            "description must be given in the form name/version@system%uarch");
        return 1;
    }

    std::filesystem::path recipe_path{args.uenv_recipe_path};

    if (auto r = util::check_dir(recipe_path); !r) {
        term::error("the recipe path {} {}", recipe_path, r.error());
        return 1;
    }

    // check the directory contains the expected files
    for (std::string f :
         {"compilers.yaml", "config.yaml", "environments.yaml"}) {
        const auto type = util::path_type(recipe_path / f);
        if (type && *type == std::filesystem::file_type::not_found) {
            term::error("{} doesn't contain {}", recipe_path, f);
            return 1;
        }
        if (auto r = util::check_file(recipe_path / f); !r) {
            term::error("{} {}", recipe_path / f, r.error());
            return 1;
        }
    }

    // get system from args or autodetect
    auto system =
        apply_system(label.value(), settings.config.system_name).system;
    if (!system) {
        term::error("Couldn't auto-detect system name. Please specify it "
                    "explicitly using desc@<system>");
        return 1;
    }

    auto tmp_dir = util::make_temp_dir();
    if (!tmp_dir) {
        term::error("{}", tmp_dir.error());
        return 1;
    }
    // pack the recipe in-process. strip_root + dereference reproduce the
    // `tar --dereference -czf - .` that this used to shell out to: the recipe
    // files sit at the root of the archive, and a symlinked recipe file is
    // uploaded as its contents.
    auto packed = util::pack_directory_targz(
        recipe_path, *tmp_dir, {.strip_root = true, .dereference = true});
    if (!packed) {
        term::error("unable to pack the recipe: {}", packed.error());
        return 1;
    }
    const auto& recipe_tar_path = packed->gz_path;

    std::vector<std::string> vars{fmt::format("system={}", *system),
                                  fmt::format("uarch={}", *label->uarch),
                                  fmt::format("name={}", *label->name),
                                  fmt::format("version={}", *label->version)};

    if (args.spack_develop) {
        vars.push_back("SPACK_DEVELOP=-d");
    }

    auto cicd_endpoint = fmt::format("https://cicd-ext-mw.cscs.ch/ci/uenv/build"
                                     "?{}",
                                     fmt::join(vars, "&"));
    auto res = util::curl::upload(cicd_endpoint, recipe_tar_path);

    if (!res) {
        term::error("uenv build submission failed: {}", res.error().message);
        return 1;
    }

    // print summary returned by CICD-ext
    try {
        term::msg("{}", format_reply(res.value()));
    } catch (nlohmann::json::exception& e) {
        term::error("unable to parse build service reply - please forward this "
                    "error message along with the arguments to the CSCS "
                    "Service Desk.\n{}\n{}",
                    e.what(), res.value());
        return 1;
    }
    return 0;
}

std::string format_reply(const std::string& reply) {
    auto data = nlohmann::json::parse(reply);
    return fmt::format(
        R"(
Log         : {log}
Status      : {status}

Destination
Registry    : {registry}
Namespace   : {namespace}
Label       : {label}
)",
        fmt::arg("log", data.at("build_log_url").get<std::string>()),
        fmt::arg("status", data.at("status").get<std::string>()),
        fmt::arg("registry",
                 data.at("destination").at("registry").get<std::string>()),
        fmt::arg("namespace",
                 data.at("destination").at("namespace").get<std::string>()),
        fmt::arg("label",
                 data.at("destination").at("label").get<std::string>()));
}

} // namespace

} // namespace uenv
