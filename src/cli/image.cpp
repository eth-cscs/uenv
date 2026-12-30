// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// vim: ts=4 sts=4 sw=4 et
#include <string>

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>

#include <util/expected.h>

#include "add_remove.h"
#include "help.h"
#include "image.h"
#include "inspect.h"
#include "ls.h"

namespace uenv {

namespace {
std::string image_footer();
}

argparse::command image_command(const global_settings& settings) {
    argparse::command_builder<> image_cli("image",
                                          "manage and query uenv images");

    image_cli.add_subcommand(image_ls_command(settings));
    image_cli.add_subcommand(image_add_command(settings));
    image_cli.add_subcommand(image_rm_command(settings));
    image_cli.add_subcommand(image_inspect_command(settings));
    image_cli.footer(image_footer);

    return std::move(image_cli).build();
}

namespace {

std::string image_footer() {
    using enum help::block::admonition;
    using help::lst;
    std::vector<help::item> items{
        // clang-format off
        help::block{none, "Manage and query uenv images." },
        help::linebreak{},
        help::block{none, fmt::format("For more information on how to use individual commands use the {} flag.", lst("--help")) },
        help::linebreak{},
        help::block{xmpl, fmt::format("get help on the {} command", lst("ls"))},
        help::block{code,   "uenv image ls --help"},
        // clang-format on
    };

    return fmt::format("{}", fmt::join(items, "\n"));
}

} // namespace

} // namespace uenv
