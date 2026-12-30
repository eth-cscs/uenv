// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <oci/auth.h>
#include <oci/digest.h>
#include <oci/reference.h>
#include <oci/repository.h>
#include <oci/tag.h>
#include <oci/types.h>
#include <util/backoff.h>
#include <util/expected.h>
#include <util/url.h>

namespace oci {

// The error type of client registry operations: a human-readable message,
// plus the HTTP status code of the failed request when a response was
// received. `http_status` is nullopt for failures that never produced an
// HTTP response: transport errors (DNS, connect, TLS, dropped connection),
// token-fetch failures, and local errors (unwritable destination, digest
// mismatch). Callers that need to distinguish "not found" (often an expected
// outcome) from a transient failure branch on `http_status`; everything else
// just prints `message`.
struct client_error {
    std::string message;
    std::optional<long> http_status = std::nullopt;
};

// What client::put_tag found:
//  listed:   a list of the tags shows the tag
//  unlisted: the registry has the tag, but no list showed it
//  gone:     the registry does not have the tag: a different client deleted it
//            after the first put
enum class tag_state { listed, unlisted, gone };

// forward-declared pimpl implementation of client
class client_impl;

// A client bound to one repository on one registry.
// Authenticates lazily, caching a pull token and (separately) a pull or push
// token as operations need them.
// Read operations work anonymously when no credentials are supplied.
//
// Move-only: obtain one from create() and pass it around by reference.
class client {
  public:
    // Probe the registry, parse its auth challenge, and bind to `repository`
    // (e.g. "deploy/todi/gh200/app/1.0"). Supply credentials for push or
    // private pull; omit for anonymous pull.
    static util::expected<client, client_error>
    create(util::url registry_url, oci::repository repository,
           std::optional<credentials> creds = std::nullopt);

    ~client();
    client(client&&) noexcept;
    client& operator=(client&&) noexcept;

    // does a blob exist? HEAD; 200 -> true, 404 -> false.
    util::expected<bool, client_error> blob_exists(const digest& d);

    // get a small blob, for example a config, into memory, and check it
    // against d. A file system image is never read with this: use
    // get_blob_to_file.
    util::expected<std::string, client_error> get_blob(const digest& d);

    // stream a blob straight to a file, never holding it in memory (for the
    // multi-GB squashfs layer). follows the 307 redirect to backing storage.
    // an optional progress callback receives (bytes_downloaded, bytes_total);
    // an optional abort predicate, polled during transfer, cancels it.
    util::expected<void, client_error> get_blob_to_file(
        const digest& d, const std::filesystem::path& file,
        std::function<void(std::uint64_t, std::uint64_t)> progress = {},
        std::function<bool()> should_abort = {});

    // fetch a manifest by tag or digest.
    util::expected<manifest_response, client_error>
    get_manifest(const reference& ref);

    // list the repository's tags.
    util::expected<std::vector<std::string>, client_error> list_tags();

    // list artifacts that refer to `d` (replaces `oras discover`). registries
    // that do not implement the OCI 1.1 Referrers API (404) are handled by
    // falling back to the referrers tag schema (the <algo>-<hex> tag that the
    // push side maintains); an absent tag means "no referrers".
    util::expected<std::vector<descriptor>, client_error>
    referrers(const digest& d);

    // attempt a cross-repository blob mount from `from_repository` into this
    // client's repository (POST uploads/?mount=&from=). returns true if the
    // registry mounted the blob (201), false if it declined and wants a full
    // upload instead (202) — the caller should then fall back to copying. no-op
    // (returns true) if the blob already exists here.
    util::expected<bool, client_error>
    mount_blob(const digest& d, const oci::repository& from_repository);

    // upload a blob via the monolithic POST-then-PUT handshake. the file is
    // streamed from disk (not held in memory), so large squashfs layers are
    // fine. no-op if the blob already exists. an optional progress callback
    // receives (bytes_uploaded, bytes_total) during the PUT.
    util::expected<void, client_error>
    put_blob(const digest& d, const std::filesystem::path& file,
             std::function<void(std::uint64_t, std::uint64_t)> progress = {});

    // upload an in-memory blob (config blobs, small payloads).
    util::expected<void, client_error> put_blob_bytes(const digest& d,
                                                      const std::string& data);

    // PUT a manifest under `ref` (tag or digest).
    util::expected<void, client_error>
    put_manifest(const reference& ref, const std::string& body,
                 std::string_view media_type = media_type_manifest);

    // PUT a manifest under the tag t, and check that the list of tags shows
    // it. This is the one way that uenv writes a tag. If the list does not
    // show it, wait with the policy, and put the same bytes again: a registry
    // can store a tag and not list it, and a second put makes the list
    // complete. Before each new put, get the tag: if it is gone, a different
    // client deleted it, and put_tag does not put it again, so that it does
    // not bring back an image that was deleted.
    //
    // An error is a request that failed, or a tag that points at a different
    // manifest before a new put. The caller decides what each tag_state means.
    // When no list shows the tag, the default policy waits 8 to 23 seconds in
    // total.
    util::expected<tag_state, client_error>
    put_tag(const tag& t, const std::string& body,
            std::string_view media_type = media_type_manifest,
            util::backoff policy = util::backoff{});

    // DELETE the manifest addressed by `ref`.
    //
    // The two forms of reference do different things, and the difference
    // matters: a tag is a pointer to a manifest digest, and several tags can
    // point at the same manifest. Deleting a *digest* removes the manifest and
    // takes every tag pointing at it with it; deleting a *tag* removes only
    // that pointer. uenv deletes labels, so it always passes a tag.
    //
    // Deletion is OPTIONAL in the distribution spec, and tag deletion is
    // optional separately from digest deletion: a registry that does not
    // implement it answers 405 or 501, which callers read off
    // client_error::http_status. A 404 means the reference is already absent.
    //
    // Blobs are not touched: an untagged manifest and its layers are left for
    // the registry's garbage collector.
    util::expected<void, client_error> delete_manifest(const reference& ref);

    // grant this client pull access to an additional repository, so its tokens
    // carry the scope a cross-repo blob mount needs (see mount_blob). must be
    // called before the first operation that fetches a token.
    void add_pull_scope(oci::repository repository);

  private:
    explicit client(std::unique_ptr<client_impl> impl);

    std::unique_ptr<client_impl> impl_;
};

} // namespace oci

#include <fmt/core.h>
template <> class fmt::formatter<oci::client_error> {
  public:
    constexpr auto parse(format_parse_context& ctx) {
        return ctx.end();
    }
    template <typename FmtContext>
    auto format(oci::client_error const& e, FmtContext& ctx) const {
        return fmt::format_to(ctx.out(), "{}", e.message);
    }
};
