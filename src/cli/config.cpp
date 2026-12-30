// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// vim: ts=4 sts=4 sw=4 et

#include <argparse/argparse.h>
#include <fmt/core.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>

#include <uenv/settings.h>

#include "config.h"
#include "help.h"

namespace uenv {

namespace {

struct configure_args {};

std::string configure_footer();

int configure(const configure_args& args, const global_settings& settings);

} // namespace

argparse::command config_command(const global_settings& settings) {
    argparse::command_builder<configure_args> configure_cli(
        "config", "print uenv tool configuration");
    configure_cli.action([&settings](const configure_args& args) {
        return configure(args, settings);
    });

    configure_cli.footer(configure_footer);

    return std::move(configure_cli).build();
}

namespace {

int configure([[maybe_unused]] const configure_args& args,
              const global_settings& settings) {
    spdlog::info("uenv config");

    const auto& config = settings.config;

    fmt::println("configuration-files:");
    const auto system_path = system_config_path();
    fmt::println("  system:      {}",
                 (system_path ? color::green(system_path->string())
                              : color::red("none")));
    const auto user_path = user_config_path(settings.calling_environment);
    fmt::println(
        "  user:        {}",
        (user_path ? color::green(user_path->string()) : color::red("none")));

    // print the global configuration
    fmt::println("uenv-configuration:");
    fmt::println("  system:      {}",
                 (config.system_name ? color::green(config.system_name.value())
                                     : color::red("none")));
    if (config.repos.empty()) {
        fmt::println("  repos:       {}", color::red("none"));
    } else {
        fmt::print("  repos:       ");
        bool first = true;
        for (auto& r : config.repos) {
            if (first) {
                fmt::println("{}:{}", color::yellow(r.name),
                             color::cyan(r.path));
                first = false;
            } else {
                fmt::println("               {}:{}", color::yellow(r.name),
                             color::cyan(r.path));
            }
        }
    }
    if (config.registries.empty()) {
        fmt::println("  registries:  {}", color::red("none"));
    } else {
        bool first = true;
        for (const auto& r : config.registries) {
            std::string line =
                fmt::format("{}:{}", color::yellow(r.name.string()),
                            color::cyan(r.url.string()));
            if (r.namespace_path) {
                line +=
                    fmt::format(" {}", color::cyan(r.namespace_path->string()));
            }
            if (config.default_registry == r.name) {
                line += fmt::format(" {}", color::red("(default)"));
            }
            fmt::println("  {:13}{}", first ? "registries:" : "", line);
            first = false;
        }
    }
    fmt::println("  label:       @{} %{}",
                 color::cyan(config.label.at.string()),
                 color::cyan(config.label.percent.string()));
    if (config.referrers.empty()) {
        fmt::println("  referrers:   {}", color::red("none"));
    } else {
        bool first = true;
        for (const auto& r : config.referrers) {
            std::vector<std::string> subjects;
            for (auto x : r.subjects) {
                subjects.push_back(x == referrer_subject::image ? "image"
                                                                : "layer");
            }
            std::vector<std::string> travel;
            for (auto x : r.travel) {
                travel.push_back(x == referrer_op::copy ? "copy" : "compose");
            }
            fmt::println(
                "  {:13}{}:{} subjects={} travel={}{}",
                first ? "referrers:" : "", color::yellow(r.name),
                color::cyan(r.artifact_type),
                color::cyan(fmt::format("{}", fmt::join(subjects, ","))),
                color::cyan(fmt::format("{}", fmt::join(travel, ","))),
                r.fan_out ? " fan_out" : "");
            first = false;
        }
    }
    fmt::println("  color:       {}",
                 (config.color ? color::green("on") : color::red("off")));
    fmt::println("  elastic:     {}",
                 (config.elastic_config
                      ? color::green(config.elastic_config.value())
                      : color::red("none")));

    return 0;
}

std::string configure_footer() {
    using enum help::block::admonition;
    std::vector<help::item> items{
        // clang-format off
        help::block{none, "Display information about the configuration of uenv." },
        help::linebreak{},
        help::block{xmpl, "get configuration:"},
        help::block{code,   "uenv config"},
        // clang-format on
    };

    return fmt::format("{}", fmt::join(items, "\n"));
}

} // namespace

} // namespace uenv
