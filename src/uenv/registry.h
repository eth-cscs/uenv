// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <oci/auth.h>
#include <oci/digest.h>
#include <oci/reference.h>
#include <oci/repository.h>
#include <oci/tag.h>
#include <uenv/label_config.h>
#include <uenv/listing.h>
#include <uenv/lookup.h>
#include <uenv/name.h>
#include <uenv/parse.h>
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
    // The registry as the user gave it, for messages only. It is one of:
    // - the name of a registry of the configuration: "deploy";
    // - the url of a registry selector: "https://ghcr.io/lab";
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

// The registry of an address with no registry: the registry that selector
// gives, else the default registry of the configuration. A url gives a
// registry with no namespace. A name that is not a registry of the
// configuration is an error, that lists the registries.
util::expected<target, std::string>
resolve_target(const configuration& cfg,
               const std::optional<registry_selector>& selector);

// Parse an address of a registry (see parse_address_text), and find its
// registry:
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
              const std::optional<registry_selector>& selector);

// Where a copy writes, and the fields of the label that it changes. For
// example deploy:: gives the registry deploy and no change, and
// deploy:::v2@santis gives the release v2 and the system santis.
struct destination {
    target where;
    label_fields relabel;
};

// Parse the destination of a copy: a label, or reg[/ns]::label (see
// parse_address), where each field that the label gives replaces the field of
// the source. The system and the uarch are the values of the label keys of the
// configuration. A full reference is an error: a copy makes the tag from the
// label and the digest.
util::expected<destination, std::string>
parse_destination(std::string_view text, const configuration& cfg,
                  const std::optional<registry_selector>& selector);

// A registry that an operation uses: the target, the listing of its images,
// and its credentials. With no credentials the operation is anonymous.
struct endpoint {
    target where;
    listing& objects;
    std::optional<oci::credentials> credentials;
};

// The progress of the transfer of one blob: the bytes done, of total.
struct transfer_progress {
    enum class step { download, upload };
    step what;
    oci::digest blob;
    std::uint64_t done = 0;
    std::uint64_t total = 0;
};

// What an operation reports while it transfers blobs, and how to stop it.
// Each function is optional.
struct transfer {
    std::function<void(const transfer_progress&)> progress;
    // polled during each transfer, and before each blob: true stops the
    // operation with an error
    std::function<bool()> should_abort;
};

// What a copy wrote: the repository and the tag in the registry of the
// destination, and the digest of the object that the tag points at.
struct copied {
    oci::repository repository;
    oci::tag tag;
    oci::digest digest;
};

// Does a referrer with this artifact type travel with an operation? The rule
// of the kind decides. A kind with no rule follows the defaults: a copy copies
// each referrer, and a compose each referrer of a layer.
bool travels(const std::vector<referrer_rule>& rules,
             const std::optional<std::string>& artifact_type, referrer_op op);

// Copy an image or a layer on its own from one registry to another, or to a
// different repository of the same registry. The object is what in from: a
// label, which the listing of from finds, or an exact object. It goes to the
// repository of its name in to, with the tag of its label and digest.
//
// With no fields in relabel, the copy has the same objects and the same digest,
// and copies each referrer that travels with a copy. With fields, the copy is
// a new image with the same layers, and copies each referrer of a layer that
// travels with a compose: a layer can not be changed.
//
// Each object that is read is checked against its digest, and the object
// against the label that found it. A blob that the destination has is not
// written; a blob of the same registry is linked with a cross-repository
// mount; else it is downloaded and uploaded. The tag is written last, and an
// existing tag that points at a different object is an error.
//
// The copy does not refresh a listing: the caller does, if it must. It calls
// prepare before it writes, and added after: an error of added is a warning,
// because the tags are the truth.
util::expected<copied, std::string>
copy(const endpoint& from, const std::variant<label_query, exact_object>& what,
     const endpoint& to, const label_fields& relabel,
     const std::vector<referrer_rule>& rules, const transfer& t = {});

} // namespace uenv::registry
