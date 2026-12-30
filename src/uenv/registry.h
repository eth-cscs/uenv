// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <oci/reference.h>
#include <oci/repository.h>
#include <uenv/lookup.h>
#include <uenv/name.h>
#include <uenv/settings.h>
#include <util/expected.h>
#include <util/parse.h>
#include <util/url.h>

namespace uenv::registry {

// A registry and a namespace: where uenv reads and writes repositories.
//
// For the registry
//
//   [[registries]]
//   name      = 'deploy'
//   url       = 'ghcr.io/me'
//   namespace = 'deploy/drafts'
//
// the address deploy::tools/1.0:v1 gives
//
//   name   = "deploy"
//   origin = https://ghcr.io
//   prefix = "me/deploy/drafts"
//
// and the image tools is in the repository "me/deploy/drafts/tools", at
// https://ghcr.io/v2/me/deploy/drafts/tools/...
struct target {
    // The registry as the user spelled it, for messages only. It is one of:
    // - the name of a registry of the configuration: "deploy";
    // - the value of --registry, as typed: "ghcr.io/lab";
    // - the host of a full reference: "localhost:5000".
    // uenv never parses it again: use origin and prefix.
    std::string name;

    // scheme://host[:port], with no path: https://ghcr.io
    util::url origin;

    // The repository path before the name of an image: the path of the url
    // of the registry, then the namespace. Empty if the url has no path and
    // there is no namespace.
    std::optional<oci::repository> prefix;

    // The OCI repository of the image or the layer with this name:
    // "{prefix}/{image}", or "{image}" with no prefix. A repository path, not
    // a url: "me/deploy/drafts/tools". An error if the name is not a valid
    // component of a repository name, for example "Tools": a uenv name can
    // have uppercase letters, and a repository name can not.
    util::expected<oci::repository, util::parse_error>
    repository(const uenv::name& image) const;
};

// An object that the user gives exactly, with a full reference such as
// ghcr.io/lab/foo:v1 or ghcr.io/lab/foo@sha256:...: there is no lookup. The
// host is in the target of the address.
struct exact_object {
    // "lab/foo"
    oci::repository repository;
    // the tag v1, or the digest
    oci::reference reference;
};

// What an address of a registry gives: the registry, and a query of a label
// or an exact object. For an exact object the target has no prefix: the
// whole repository is in the object.
struct address {
    target where;
    std::variant<label_query, exact_object> what;
};

// Parse the url of a registry: [scheme://]host[:port][/path]. With no scheme,
// a loopback host (localhost, 127.x.x.x or [::1]) is http, and each other
// host is https. A scheme other than http or https is an error.
util::expected<util::url, std::string>
parse_registry_url(std::string_view text);

// The registry of an address with no registry. registry_option is the value
// of --registry: the name of a registry of the configuration, or a host or a
// url, which gives a registry with no namespace. A value is a host if its
// host part contains a '.' or a port, or is localhost, or if it has a scheme.
// With no option, the default registry of the configuration is used.
//
// A name that is not a registry of the configuration is an error, that lists
// the registries.
util::expected<target, std::string>
resolve_target(const configuration& cfg,
               const std::optional<std::string>& registry_option);

// Parse an address of a registry, in one of the three forms (see
// parse_address_text):
//
//   label            the registry of resolve_target
//   reg[/ns]::label  the registry reg of the configuration. ns, if given,
//                    replaces the namespace of reg.
//   full reference   the host of the reference, and an exact object
//
// A label is parsed as a query, with the label keys and the system of the
// configuration. An empty label matches each image, and "+" each layer.
util::expected<address, std::string>
parse_address(std::string_view text, const configuration& cfg,
              const std::optional<std::string>& registry_option);

} // namespace uenv::registry
