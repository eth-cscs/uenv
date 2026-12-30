// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

// The OCI vocabulary that does not need a registry connection: media types,
// content descriptors, registry addressing and the raw result of a manifest
// fetch. These live apart from client.h so that a consumer which only speaks
// about OCI content (manifest.h, the response parsers in util.h) does not have
// to see the client — and, through it, libcurl.

#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <oci/digest.h>
#include <util/expected.h>
#include <util/parse.h>
#include <util/url.h>

namespace oci {

// common OCI media types
inline constexpr std::string_view media_type_manifest =
    "application/vnd.oci.image.manifest.v1+json";
inline constexpr std::string_view media_type_index =
    "application/vnd.oci.image.index.v1+json";
inline constexpr std::string_view media_type_octet_stream =
    "application/octet-stream";

// An OCI content descriptor (a manifest entry / referrer record). A descriptor
// is not default-constructible: it must carry a valid `digest`, so a descriptor
// value is always well-formed.
struct descriptor {
    std::string media_type;
    oci::digest digest;
    std::size_t size = 0;
    std::optional<std::string> artifact_type;
    // inline base64 content (`data`), present on the empty config descriptor.
    std::optional<std::string> data;
    // sorted, so that the JSON of a descriptor is deterministic
    std::map<std::string, std::string> annotations = {};

    friend bool operator==(const descriptor&, const descriptor&) = default;
};

// Content in memory, with its digest: for example the JSON of a manifest, an
// index or a config. Only make() makes one, so the digest is always the sha256
// of the bytes. A file system image is never held in memory: it is a file and
// a descriptor.
class blob {
  public:
    // a blob with a copy of content, the exact bytes of the object
    static blob make(std::span<const std::byte> content);
    // the same, for content that is text, for example JSON
    static blob make(std::string_view content);

    std::span<const std::byte> bytes() const;
    // the bytes as text, for content that is text, for example JSON
    std::string_view text() const;
    const oci::digest& digest() const;
    std::size_t size() const;
    // the descriptor of the blob, with the media type media_type
    descriptor descriptor_of(std::string media_type) const;

  private:
    blob(std::vector<std::byte> bytes, oci::digest digest);

    std::vector<std::byte> bytes_;
    oci::digest digest_;
};

// The result of fetching a manifest: the raw bytes plus their locally computed
// digest and the media type.
struct manifest_response {
    std::string body;
    // the digest of `body`, computed locally by client::get_manifest. never
    // the Docker-Content-Digest header: that is the registry's assertion
    // about its own response, so taking it as the manifest's identity would
    // let a registry name content it did not send. a manifest fetched by
    // digest has already been checked against the requested digest, so this
    // is equal to it.
    oci::digest digest;
    std::string media_type;
};

} // namespace oci
