// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <oci/digest.h>
#include <uenv/concretise.h>
#include <uenv/mount_point.h>
#include <uenv/name.h>
#include <uenv/repo_config.h>
#include <uenv/session.h>
#include <uenv/telemetry.h>
#include <uenv/view.h>
#include <util/envvars.h>
#include <util/expected.h>

namespace uenv {

// UENV_REQUEST: the request of a session, as the user gave it. The text of the
// uenv list (of uenv run, uenv start or --uenv), of --view and of --repo. An
// option that the user does not give is absent, and null in the JSON:
//
//   {"uenv": "solver-viz,+gdb", "view": "viz", "repo": null}
struct session_request {
    std::string uenv;
    std::optional<std::string> view;
    std::optional<std::string> repo;
    friend bool operator==(const session_request&,
                           const session_request&) = default;
};

std::string to_string(const session_request&);

// The request in json. Each text must parse as a uenv list, a list of views
// and a list of repos, but the text is kept as it is.
util::expected<session_request, std::string>
parse_session_request(std::string_view json);

// The request of the session in env: absent if UENV_REQUEST is not set, or is
// not valid, with a warning.
std::optional<session_request> request_from_env(const envvars::state& env);

// true if env is the environment of a uenv session: UENV_MOUNT_LIST and
// UENV_VIEW are set
bool in_uenv_session(const envvars::state& env);

// A setuid program, such as squashfs-mount, does not get the variables that
// the loader thinks are not secure (LD_LIBRARY_PATH, TMPDIR and others). Set
// a copy of each with the prefix prefix, for the program to set again.
void forward_unsecure_variables(envvars::state& env, std::string_view prefix);

// One entry of UENV_SESSION: what uenv status shows of a uenv of the list.
//
//   {"name": "solver-viz", "kind": "image", "label": "solver-viz/1.0:v1",
//    "digest": "sha256:5f61...", "repo": "default:/scratch/repo",
//    "views": ["viz"],
//    "layers": [{"alias": "base", "label": "base/1.0:v1",
//                "mount": "/user-environment"}]}
struct session_entry {
    enum class kind_t { image, layer, file };
    struct layer_t {
        uenv::name alias;
        // name/version:release
        std::string label;
        mount_point mount;
        friend bool operator==(const layer_t&, const layer_t&) = default;
    };
    // the alias of the uenv, or the name of its config
    uenv::name name;
    kind_t kind = kind_t::image;
    // name/version:release, or the path of a squashfs file
    std::string label;
    // the digest of the image or the layer: absent for a squashfs file
    std::optional<oci::digest> digest;
    // the repository where the lookup found it, as name:path: absent for a
    // squashfs file
    std::optional<std::string> repo;
    // the layers of the uenv, with their aliases and mount points in the
    // session
    std::vector<layer_t> layers;
    // the views of the uenv that the session loads, in order: an image view by
    // its name, and a layer view of a layer of the uenv as alias:view
    std::vector<view_request> views;
    friend bool operator==(const session_entry&,
                           const session_entry&) = default;
};

// The entries of a session, one for each uenv of the list, in order. uenvs is
// the list that made the session s, and c is the concretisation of s.
std::vector<session_entry>
session_entries(const std::vector<resolved_uenv>& uenvs, const session& s,
                const concrete_image& c);

std::string to_string(const std::vector<session_entry>&);

util::expected<std::vector<session_entry>, std::string>
parse_session_entries(std::string_view json);

// The entries of UENV_TELEMETRY, one for each layer of the session s, in the
// order of the layers. entries are the session entries of s, c is the
// concretisation of s, and request is the request that made s. The item of a
// layer is the first uenv of the list that has it.
std::vector<telemetry_data>
session_telemetry(const std::vector<session_entry>& entries, const session& s,
                  const concrete_image& c, const session_request& request);

// What makes a session: the options of uenv run, uenv start and srun --uenv.
struct session_options {
    // the uenv list, --view and --repo, as the user gave them
    session_request request;
    // false with --no-default-view
    bool use_default_views = true;
    // --ignore-overlay and --force
    rule_set rules;
};

// A session, ready to start.
struct prepared_session {
    // the environment of the command
    envvars::state environment;
    // the file systems to mount, as file:mount, in the order of the layers
    std::vector<std::string> mounts;
    // the entries of UENV_TELEMETRY, which environment also holds
    std::vector<telemetry_data> telemetry;
    // for the user: a check that the rule set relaxed, and a name in a value
    // that is not set or not valid
    std::vector<std::string> warnings;
    // for the user: a ${@ with no closing @}. The session can start.
    std::vector<std::string> errors;
};

// Make the session of options, and the environment of its command, from the
// calling environment:
//
// 1. Parse the uenv list and the views, look up each label in repos, with the
//    default system system_name, then make and concretise the session. The
//    repositories are opened only if the list has a label.
// 2. Check that each squashfs file of the session exists, and can be written
//    in a mount list.
// 3. Apply the patches of the views (envvars::apply_patches).
// 4. Set UENV_MOUNT_LIST, UENV_VIEW, UENV_REQUEST, UENV_SESSION and
//    UENV_TELEMETRY, and unset UENV_LABEL and UENV_REPO, which v1 sets. These
//    values are set as they are, with no expansion of ${@NAME@}.
// 5. With a forward_prefix, copy the variables that a setuid program does not
//    get (forward_unsecure_variables).
//
// An error stops at the first step that fails.
util::expected<prepared_session, std::string>
prepare_session(const session_options& options, const repo_list& repos,
                const std::optional<std::string>& system_name,
                const envvars::state& calling_environment,
                std::optional<std::string_view> forward_prefix);

} // namespace uenv
