// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <optional>
#include <string>
#include <vector>

#include <uenv/env.h>
#include <util/expected.h>

namespace uenv {

// One entry of UENV_TELEMETRY: a layer of a session. The fields from item on
// describe the uenv of the list that gave the layer, and the request of the
// session. A session of v1 does not have them: to_string does not write a
// field that is absent, and parse_telemetry reads a field that is absent or
// null as absent.
struct telemetry_data {
    std::string mount;
    std::string sqfs;
    std::optional<std::string> digest;
    std::vector<std::string> views;
    std::optional<std::string> label;
    std::string name;
    // the name of the uenv, image, layer or file, its label and its digest
    std::optional<std::string> item;
    std::optional<std::string> item_kind;
    std::optional<std::string> item_label;
    std::optional<std::string> item_digest;
    // name:path
    std::optional<std::string> item_repo;
    // the text of the uenv list, --view and --repo, from UENV_REQUEST
    std::optional<std::string> request_uenv;
    std::optional<std::string> request_view;
    std::optional<std::string> request_repo;
};

std::string to_string(const std::vector<telemetry_data>&);

util::expected<std::vector<telemetry_data>, std::string>
parse_telemetry(const std::string&);

std::vector<telemetry_data> make_telemetry(const env&);

util::expected<std::vector<telemetry_data>, std::string>
telemetry_from_env(const envvars::state& calling_environment);

} // namespace uenv
