// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <uenv/lookup.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/session.h>
#include <util/expected.h>

namespace uenv {

// One uenv of the list of uenv run, uenv start and srun --uenv, after the
// parse: [alias=][+]label[:mount] is a label to look up, and path[:mount] is a
// squashfs file.
struct uenv_request {
    // the uenv as the user gave it, for messages
    std::string text;
    std::optional<uenv::name> alias;
    // a label, or the absolute path of a squashfs file
    std::variant<label_query, std::filesystem::path> what;
    std::optional<mount_point> mount;
};

// Parse the list. Each label is a query (see query_of_label), with the label
// keys and the default system. An empty list is an error of the parse.
util::expected<std::vector<uenv_request>, std::string>
parse_uenv_list(std::string_view text, const label_keys& keys,
                const std::optional<std::string>& default_system);

// Resolve one uenv of the list: find its label in the stores and load the
// image or the layer, or make the layer of its squashfs file.
util::expected<resolved_uenv, std::string>
resolve_uenv(std::vector<opened_store>& stores, const uenv_request& request);

// Resolve each uenv of the list with resolve_uenv, in order. The first error
// stops the list. The result is the input of make_session.
util::expected<std::vector<resolved_uenv>, std::string>
resolve_uenvs(std::vector<opened_store>& stores,
              const std::vector<uenv_request>& requests);

} // namespace uenv
