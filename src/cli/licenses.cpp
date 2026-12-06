// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <string>
#include <vector>

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <spdlog/spdlog.h>

#include <uenv/config.h>

#include "help.h"
#include "license_notices.h"
#include "licenses.h"
#include "uenv.h"

namespace uenv {

namespace {

struct licenses_args {
    bool summary = false;
};

std::string format_as(const licenses_args& args) {
    return fmt::format("{{summary: {}}}", args.summary);
}

// print one line for uenv and for each component in this build: its name,
// version and SPDX licence identifier
void print_summary() {
    struct row {
        std::string_view name;
        std::string_view version;
        std::string_view spdx;
    };
    std::vector<row> rows{{"uenv", UENV_VERSION, "BSD-3-Clause"}};
    for (const auto& c : license_notices::components) {
        rows.push_back({c.name, c.version, c.spdx});
    }
    std::size_t name_width = 0;
    std::size_t version_width = 0;
    for (const auto& r : rows) {
        name_width = std::max(name_width, r.name.size());
        version_width = std::max(version_width, r.version.size());
    }
    for (const auto& r : rows) {
        fmt::print("{:<{}}  {:<{}}  {}\n", r.name, name_width, r.version,
                   version_width, r.spdx);
    }
}

int licenses(const licenses_args& args) {
    spdlog::info("licenses with options {}", args);

    if (args.summary) {
        print_summary();
        return 0;
    }
    fmt::print("{}{}", license_notices::license, license_notices::third_party);
    return 0;
}

std::string licenses_footer() {
    using enum help::block::admonition;
    using help::block;
    using help::linebreak;
    std::vector<help::item> items{
        // clang-format off
        block{none, "Print the licence of uenv, and the licences of the code from other"},
        block{none, "projects that uenv, squashfs-mount and the Slurm plugin contain."},
        linebreak{},
        block{xmpl, "print the full text of every licence"},
        block{code,   "uenv licenses"},
        linebreak{},
        block{xmpl, "list the components of this build and their licences"},
        block{code,   "uenv licenses --summary"},
        // clang-format on
    };
    return fmt::format("{}", fmt::join(items, "\n"));
}

} // namespace

argparse::command
licenses_command([[maybe_unused]] const global_settings& settings) {
    argparse::command_builder<licenses_args> licenses_cli(
        "licenses", "print the licences of uenv and the code it contains");
    licenses_cli.add_flag("summary", &licenses_args::summary,
                          "list each component and its licence");
    licenses_cli.action(licenses);
    licenses_cli.footer(licenses_footer);

    return std::move(licenses_cli).build();
}

} // namespace uenv
