// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <util/expected.h>

#include <oci/reference.h>
#include <oci/repository.h>
#include <uenv/name.h>
#include <uenv/registry_url.h>
#include <util/url.h>

#include <uenv/elastic.h>
#include <uenv/mount.h>
#include <uenv/repo_config.h>
#include <uenv/settings.h>
#include <uenv/uenv.h>
#include <uenv/view.h>
#include <util/lex.h>
#include <util/parse.h>
#include <util/semver.h>

namespace uenv {

// the parsing scaffolding (parse_error, the PARSE macro, parse_string) lives in
// util so that it can be shared with other parsers (e.g. src/oci). uenv keeps
// the familiar unqualified name via this alias.
using parse_error = util::parse_error;

util::expected<std::vector<view_description>, parse_error>
parse_view_args(std::string_view arg);

util::expected<std::vector<env_view_description>, parse_error>
parse_env_view_description(std::string_view arg);

util::expected<std::vector<uenv_description>, parse_error>
parse_uenv_args(std::string_view arg);

// A label that can have the layer marker: [+]label. The '+' is the layer
// marker.
struct marked_label {
    bool layer = false;
    uenv_label label;
};
util::expected<marked_label, parse_error>
parse_marked_label(std::string_view in);

// A view of a session, [prefix:]view, as in UENV_VIEW and UENV_SESSION.
util::expected<view_request, parse_error>
parse_view_request(std::string_view in);

// The list of --view, as parse_view_args reads it, as views of a session.
util::expected<std::vector<view_request>, parse_error>
parse_view_requests(std::string_view in);

// One uenv of the list of uenv run, uenv start and srun --uenv, as it is
// written: [alias=][+](label|path)[:mount]. The '+' is the layer marker.
struct uenv_list_entry {
    std::optional<std::string> alias;
    bool layer = false;
    uenv_description what;
};

// The list of uenv run, uenv start and srun --uenv: entries separated by
// commas. A comma at the end is ignored, as by parse_uenv_args.
util::expected<std::vector<uenv_list_entry>, parse_error>
parse_uenv_list_entries(std::string_view arg);

// parse the value of --sqfs or UENV_MOUNT_LIST: a comma-separated list of at
// least one <sqfs>:<mount> item (an empty string is an error). Paths are
// returned as written.
util::expected<std::vector<mount_description>, parse_error>
parse_mount_list(std::string_view arg);

// Parse everything that describes the mounts to perform: the value of --sqfs
// (or of UENV_MOUNT_LIST), of --bind-mount and of --tmpfs. An option that was
// not given contributes no entries.
//
// --bind-mount is a list of <src>:<dst> items and --tmpfs a list of
// <mount>[:<size>] items, with the same list syntax as --sqfs.
//
// Paths are returned as written, and nothing on the file system is examined:
// uenv::mount_plan::create (mount.h) turns the result into the mounts to
// perform.
util::expected<mount_request, std::string>
parse_mount_request(const std::optional<std::string>& sqfs,
                    const std::optional<std::string>& bind_mounts = {},
                    const std::optional<std::string>& tmpfs = {});

util::expected<uenv_date, parse_error> parse_uenv_date(std::string_view arg);

util::expected<std::string, parse_error> parse_path(std::string_view in);

// a name, [A-Za-z0-9_][A-Za-z0-9_.-]*: the whole input
util::expected<std::string, parse_error> parse_name(std::string_view in);

util::expected<uenv_label, parse_error> parse_uenv_label(std::string_view in);

// the name of a kind of referrer: names separated by '/', for example
// uenv/sbom
util::expected<std::string, parse_error>
parse_referrer_name(std::string_view in);

// a reference to a layer view, "alias:view", as an image view includes it: the
// whole input
util::expected<layer_view_ref, parse_error>
parse_layer_view_ref(std::string_view in);

util::expected<uenv_description, parse_error>
parse_uenv_description(std::string_view in);

util::expected<uenv_nslabel, parse_error>
parse_uenv_nslabel(std::string_view in);

util::expected<uenv_registry_entry, parse_error>
parse_registry_entry(std::string_view in);

// TODO: remove as soon as the old config file format is dropped
util::expected<config_line, parse_error>
parse_config_line(std::string_view arg);

util::expected<std::optional<std::string>, parse_error>
parse_cluster_name(std::string_view in);

util::expected<std::string, parse_error> parse_xthostname(std::string_view in);

util::expected<std::string, parse_error> parse_repo_name(std::string_view in);

util::expected<std::vector<repo_label>, parse_error>
parse_repo_list(std::string_view in);

util::expected<repo_label, parse_error> parse_repo_label(std::string_view in);

util::expected<util::semver, parse_error> parse_semver(std::string_view arg);

// Parse the url of a registry: [scheme://]host[:port][/path]. With no scheme,
// a loopback host (localhost, 127.x.x.x or [::1]) is http, and each other
// host is https. A scheme other than http or https is an error, and so is a
// query, a fragment, or a path that is not a repository name.
util::expected<registry_url, parse_error>
parse_registry_url(std::string_view text);

// How the user selects a registry, for example with --registry: the name of
// a registry of the configuration, or the url of a registry.
//
// The text is a url if it starts with a host, by the same rule as a full
// reference of parse_address_text: its first part, before the first '/',
// contains a '.' or a ':', or is localhost. For example "ghcr.io/lab",
// "localhost:5000", "myhost:5000" and "https://jfrog/uenv". Else it must be a
// name: "deploy".
using registry_selector = std::variant<uenv::name, registry_url>;
util::expected<registry_selector, parse_error>
parse_registry_selector(std::string_view text);

// An address of a registry, in one of three forms. The form comes from the
// text alone:
//
//   label            foo/26.3:v2
//   reg[/ns]::label  build::foo/26.3:v2, cscs/wombat/soup::foo/26.3:v2
//   full reference   ghcr.io/lab/foo:26.3-v2, localhost:5000/foo@sha256:...
//
// A full reference starts with a host: the part before the first '/'
// contains a '.' or a ':', or is localhost. It must end with a tag (':' after
// the last '/') or a digest ('@').
//
// Each part is parsed, except the label: its query depends on the label keys
// and the system of the configuration (see registry::parse_address).
struct address_text {
    // foo/26.3:v2: the text of the label, which can be empty
    struct label {
        std::string text;
    };
    // cscs/wombat/soup::foo/26.3:v2
    struct named {
        // cscs: always the name of a registry, never a url
        uenv::name registry;
        // wombat/soup, if given
        std::optional<oci::repository> ns;
        // foo/26.3:v2: the text of the label, which can be empty
        std::string label;
    };
    // ghcr.io/lab/foo:v1
    struct exact {
        // https://ghcr.io (see parse_registry_url)
        util::url host;
        // lab/foo
        oci::repository repository;
        // the tag v1, or a digest
        oci::reference reference;
    };
    std::variant<label, named, exact> form;
};
util::expected<address_text, parse_error>
parse_address_text(std::string_view in);

} // namespace uenv
