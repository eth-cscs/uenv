// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <oci/parse.h>
#include <oci/types.h>
#include <util/expected.h>
#include <util/parse.h>
#include <util/sha.h>
#include <util/url.h>

namespace oci {

blob::blob(std::vector<std::byte> bytes, oci::digest digest)
    : bytes_(std::move(bytes)), digest_(std::move(digest)) {
}

blob blob::make(std::span<const std::byte> content) {
    auto d = digest::sha256(util::sha256_bytes(content));
    return blob({content.begin(), content.end()}, std::move(d));
}

blob blob::make(std::string_view content) {
    return make(std::as_bytes(std::span{content}));
}

std::span<const std::byte> blob::bytes() const {
    return bytes_;
}

const oci::digest& blob::digest() const {
    return digest_;
}

std::string_view blob::text() const {
    return {reinterpret_cast<const char*>(bytes_.data()), bytes_.size()};
}

std::size_t blob::size() const {
    return bytes_.size();
}

descriptor blob::descriptor_of(std::string media_type) const {
    return descriptor{
        .media_type = std::move(media_type), .digest = digest_, .size = size()};
}

//
// registry addressing helpers (pure)
//

registry_location split_registry(const util::url& configured_url) {
    // the repository prefix is the url path with its surrounding slashes
    // trimmed.
    std::string prefix = configured_url.path();
    if (!prefix.empty() && prefix.front() == '/') {
        prefix.erase(prefix.begin());
    }
    while (!prefix.empty() && prefix.back() == '/') {
        prefix.pop_back();
    }

    return registry_location{.base = configured_url.origin(),
                             .prefix = std::move(prefix)};
}

std::string repository_path(std::string_view prefix, std::string_view nspace,
                            std::string_view system, std::string_view uarch,
                            std::string_view name, std::string_view version) {
    if (prefix.empty()) {
        return fmt::format("{}/{}/{}/{}/{}", nspace, system, uarch, name,
                           version);
    }
    return fmt::format("{}/{}/{}/{}/{}/{}", prefix, nspace, system, uarch, name,
                       version);
}

} // namespace oci
