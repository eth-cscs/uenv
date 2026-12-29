// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <variant>

#include <oci/reference.h>
#include <uenv/lookup.h>
#include <uenv/settings.h>
#include <util/expected.h>
#include <util/url.h>

namespace uenv::registry {

// A registry and a namespace: where uenv reads and writes repositories.
struct target {
    // the name of the registry in the configuration, or the host or the url
    // that gave it
    std::string name;
    // the origin: scheme://host[:port]
    util::url base;
    // the path of the url and the namespace, separated by '/'. Can be empty.
    std::string prefix;

    // the repository of the image or the layer with this name:
    // {prefix}/{name}, or {name} with no prefix
    std::string repository(std::string_view name) const;
};

// A repository and a tag or a digest, given in full by the user. There is no
// lookup.
struct full_reference {
    std::string repository;
    oci::reference reference;
};

// What an address of a registry gives: the registry, and a query of a label
// or a full reference. For a full reference the prefix of the target is
// empty, and the repository is in the reference.
struct address {
    target where;
    std::variant<label_query, full_reference> what;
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
//   full reference   the host of the reference, with no namespace
//
// A label is parsed as a query, with the label keys and the system of the
// configuration. An empty label matches each image, and "+" each layer.
util::expected<address, std::string>
parse_address(std::string_view text, const configuration& cfg,
              const std::optional<std::string>& registry_option);

} // namespace uenv::registry
