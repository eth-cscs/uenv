// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

// Live registry round-trip tests for the native OCI client.
//
// These drive the client against a real registry. A zot
// binary is started lazily on the first [registry] case and killed at process
// exit; each test uses a unique repository path, so OCI's per-repository
// namespacing keeps them isolated. If no zot binary is found the cases SKIP, so
// a normal `./test/unit` run is unaffected.
//
// The binary is located via -DUENV_TEST_ZOT_PATH (set by meson), the
// UENV_TEST_ZOT env override, or the PATH.

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include <catch2/catch_all.hpp>
#include <fmt/format.h>

#include <oci/client.h>
#include <oci/digest.h>
#include <oci/manifest.h>
#include <oci/reference.h>
#include <oci/util.h>
#include <util/backoff.h>
#include <util/curl.h>
#include <util/fs.h>
#include <util/sha.h>
#include <util/subprocess.h>
#include <util/url.h>

#include "zot_fixtures.h"

using fixtures::free_port;
using fixtures::ready;
using fixtures::registry_base;

namespace {

// the same base as a url. Only valid once registry_base() is known non-empty,
// i.e. after the SKIP check.
util::url registry_url() {
    return *util::parse_url(registry_base());
}

// A lying registry: a plain static file server whose directory tree mimics the
// distribution API, so a manifest body can be served at a path naming a digest
// the body does not hash to. A content-addressed registry such as zot cannot
// produce that response, which is the point — this stands in for a compromised
// or malicious registry. Needs only python3; the cases SKIP without it.
struct static_registry {
    std::optional<util::subprocess> proc;
    std::string base; // http://127.0.0.1:PORT, empty when unavailable
    std::filesystem::path root;

    static_registry() {
        root = util::make_temp_dir().value();
        // GET /v2/ must answer 200 for the client to bind anonymously; a
        // directory listing does.
        std::filesystem::create_directories(root / "v2");
        const int port = free_port();
        auto p =
            util::run({"python3", "-m", "http.server", std::to_string(port),
                       "--bind", "127.0.0.1", "--directory", root.string()});
        if (!p) {
            return; // no python3 -> tests skip
        }
        const auto url = fmt::format("http://127.0.0.1:{}", port);
        for (int i = 0; i < 2000; ++i) { // up to ~20s
            if (p->finished()) {
                return;
            }
            if (ready(url)) {
                proc = std::move(*p);
                base = url;
                return;
            }
            ::usleep(10 * 1000);
        }
        p->kill();
    }

    ~static_registry() {
        if (proc) {
            proc->kill();
        }
    }
};

// the shared static server, or empty base when one could not be started.
const static_registry& lying_registry() {
    static static_registry instance;
    return instance;
}

void write_file(const std::filesystem::path& path, std::string_view content) {
    std::ofstream f{path, std::ios::binary};
    f << content;
}

// a repository name that the test knows is valid
oci::repository repo(std::string_view text) {
    auto r = oci::repository::parse(text);
    REQUIRE(r);
    return *r;
}

// Push the file as the one layer of a manifest, with the reference ref: the
// blob, the empty config and the manifest. Gives the digest of the manifest.
oci::digest push_file(oci::client& c, const std::filesystem::path& file,
                      const oci::reference& ref) {
    const auto hex = util::sha256_file(file);
    REQUIRE(hex);
    const auto d = oci::digest::sha256(*hex);
    REQUIRE(c.put_blob(d, file));
    REQUIRE(c.put_blob_bytes(oci::empty_config_descriptor().digest,
                             std::string{oci::empty_config_body}));
    const oci::manifest m{
        .layers = {{.media_type = "application/octet-stream",
                    .digest = d,
                    .size = std::filesystem::file_size(file)}}};
    const auto body = oci::serialize_manifest(m);
    REQUIRE(c.put_manifest(ref, body));
    return oci::blob::make(body).digest();
}

std::string read_file(const std::filesystem::path& path) {
    std::ifstream f{path, std::ios::binary};
    return std::string{std::istreambuf_iterator<char>(f),
                       std::istreambuf_iterator<char>()};
}

} // namespace

TEST_CASE("oci registry a blob and a manifest round-trip", "[registry]") {
    const auto base = registry_base();
    if (base.empty()) {
        SKIP("no zot binary available for the registry tests");
    }

    auto dir = util::make_temp_dir().value();
    const auto sqfs = dir / "store.squashfs";
    const std::string payload = "squashfs-bytes-round-trip";
    write_file(sqfs, payload);

    auto c = oci::client::create(registry_url(), repo("test/app/1.0"));
    REQUIRE(c.has_value());

    const auto pushed =
        push_file(*c, sqfs, oci::reference::tag(oci::tag::parse("v1").value()));

    // the pushed digest is the sha256 of the manifest the registry stores.
    auto resp =
        c->get_manifest(oci::reference::tag(oci::tag::parse("v1").value()));
    REQUIRE(resp.has_value());
    const auto local = oci::digest::sha256(util::sha256_string(resp->body));
    REQUIRE(local == pushed);
    // get_manifest computes the digest itself rather than reading the
    // registry's Docker-Content-Digest header.
    REQUIRE(resp->digest == pushed);

    // fetching by that digest is a pin: the same bytes come back, and the
    // response reports the digest that was asked for.
    auto by_digest = c->get_manifest(oci::reference::digest(pushed));
    REQUIRE(by_digest.has_value());
    REQUIRE(by_digest->body == resp->body);
    REQUIRE(by_digest->digest == pushed);

    // the layer, back into a file: get_blob_to_file checks its digest
    auto image = oci::parse_manifest(resp->body);
    REQUIRE(image.has_value());
    REQUIRE(image->layers.size() == 1u);
    const auto pulled = dir / "pulled";
    REQUIRE(c->get_blob_to_file(image->layers[0].digest, pulled));
    REQUIRE(read_file(pulled) == payload);
}

TEST_CASE("oci registry get_blob reads a blob into memory", "[registry]") {
    const auto base = registry_base();
    if (base.empty()) {
        SKIP("no zot binary available for the registry tests");
    }
    auto c = oci::client::create(registry_url(), repo("test/getblob/1.0"));
    REQUIRE(c.has_value());

    const std::string content = R"({"name":"tools"})";
    const auto b = oci::blob::make(content);
    REQUIRE(c->put_blob_bytes(b.digest(), content));
    auto got = c->get_blob(b.digest());
    REQUIRE(got.has_value());
    REQUIRE(*got == content);

    auto missing = c->get_blob(oci::blob::make("not pushed").digest());
    REQUIRE_FALSE(missing.has_value());
    REQUIRE(missing.error().http_status == 404);
}

TEST_CASE("oci registry failed blob download leaves no file", "[registry]") {
    const auto base = registry_base();
    if (base.empty()) {
        SKIP("no zot binary available for the registry tests");
    }

    auto c = oci::client::create(registry_url(), repo("test/app/1.0"));
    REQUIRE(c.has_value());

    // a valid digest that no blob in the registry has: the download must
    // fail, and must not leave anything at the destination path (or a
    // .partial next to it) that a later pull would mistake for a complete
    // blob.
    const auto missing =
        oci::digest::sha256(util::sha256_string("no-such-blob"));
    auto store = util::make_temp_dir().value();
    const auto dest = store / "store.squashfs";

    auto pulled = c->get_blob_to_file(missing, dest);
    REQUIRE(!pulled.has_value());
    REQUIRE(!std::filesystem::exists(dest));
    REQUIRE(!std::filesystem::exists(store / "store.squashfs.partial"));
}

TEST_CASE("oci registry referrers lists a referrer", "[registry]") {
    const auto base = registry_base();
    if (base.empty()) {
        SKIP("no zot binary available for the registry tests");
    }

    auto dir = util::make_temp_dir().value();
    const auto sqfs = dir / "store.squashfs";
    write_file(sqfs, "sqfs");
    auto c = oci::client::create(registry_url(), repo("test/referrers/1.0"));
    REQUIRE(c.has_value());
    const auto subject =
        push_file(*c, sqfs, oci::reference::tag(oci::tag::parse("v1").value()));
    REQUIRE(c->referrers(subject).value().empty());

    // a referrer: a manifest with the subject, and an artifact type
    const std::string notes = R"({"note":"x"})";
    const auto b = oci::blob::make(notes);
    REQUIRE(c->put_blob_bytes(b.digest(), notes));
    const auto top = c->get_manifest(oci::reference::digest(subject)).value();
    const oci::manifest m{
        .artifact_type = "application/vnd.example.notes",
        .layers = {b.descriptor_of("application/json")},
        .subject =
            oci::descriptor{.media_type = std::string{oci::media_type_manifest},
                            .digest = subject,
                            .size = top.body.size()}};
    const auto body = oci::serialize_manifest(m);
    const auto d = oci::blob::make(body).digest();
    REQUIRE(c->put_manifest(oci::reference::digest(d), body));

    auto refs = c->referrers(subject);
    REQUIRE(refs.has_value());
    REQUIRE(refs->size() == 1u);
    REQUIRE(refs->at(0).digest == d);
    REQUIRE(refs->at(0).artifact_type == "application/vnd.example.notes");
}

// The registry is the one thing a pull cannot take on trust: every layer
// digest that get_blob_to_file verifies against is read out of the manifest,
// so a manifest accepted without checking makes every check below it
// self-referential.
TEST_CASE("oci registry a manifest is rejected unless it hashes to the "
          "requested digest",
          "[registry]") {
    const auto& reg = lying_registry();
    if (reg.base.empty()) {
        SKIP("no python3 available to serve the static registry");
    }

    const auto lying = repo("test/lying/1.0");
    const std::string body = R"({"schemaVersion":2,"layers":[]})";
    const auto dir =
        reg.root / "v2" / std::filesystem::path{lying.string()} / "manifests";
    REQUIRE(util::ensure_directory(dir).has_value());

    auto c = oci::client::create(*util::parse_url(reg.base), lying);
    REQUIRE(c.has_value());

    // the caller pins a digest; the registry answers with different bytes.
    const auto pinned =
        oci::digest::sha256(util::sha256_string("the manifest that was asked "
                                                "for"));
    write_file(dir / pinned.string(), body);
    auto swapped = c->get_manifest(oci::reference::digest(pinned));
    REQUIRE(!swapped.has_value());
    REQUIRE(swapped.error().message.find("digest mismatch") !=
            std::string::npos);

    // the same bytes under their own digest are accepted, and the response
    // carries the locally computed digest.
    const auto honest = oci::digest::sha256(util::sha256_string(body));
    write_file(dir / honest.string(), body);
    auto ok = c->get_manifest(oci::reference::digest(honest));
    REQUIRE(ok.has_value());
    REQUIRE(ok->body == body);
    REQUIRE(ok->digest == honest);

    // a digest the client cannot compute is a hard error, not an unverified
    // pass-through.
    const auto sha512 = oci::digest::parse("sha512:" + std::string(128, 'a'));
    REQUIRE(sha512.has_value());
    write_file(dir / sha512->string(), body);
    auto unsupported = c->get_manifest(oci::reference::digest(*sha512));
    REQUIRE(!unsupported.has_value());
    REQUIRE(unsupported.error().message.find("unsupported digest algorithm") !=
            std::string::npos);

    // the same for a blob that is read into memory
    const auto blobs =
        reg.root / "v2" / std::filesystem::path{lying.string()} / "blobs";
    REQUIRE(util::ensure_directory(blobs).has_value());
    write_file(blobs / pinned.string(), body);
    auto swapped_blob = c->get_blob(pinned);
    REQUIRE(!swapped_blob.has_value());
    REQUIRE(swapped_blob.error().message.find("digest mismatch") !=
            std::string::npos);
    write_file(blobs / honest.string(), body);
    auto blob = c->get_blob(honest);
    REQUIRE(blob.has_value());
    REQUIRE(*blob == body);
}

// uenv deletes a *label*, which is a tag, and several tags can point at one
// manifest. Deleting a tag must therefore remove only that pointer — deleting
// the digest instead would silently take every sibling tag with it.
TEST_CASE("oci registry deleting a tag leaves its siblings", "[registry]") {
    const auto base = registry_base();
    if (base.empty()) {
        SKIP("no zot binary available for the registry tests");
    }

    auto dir = util::make_temp_dir().value();
    const auto sqfs = dir / "store.squashfs";
    write_file(sqfs, "squashfs-bytes-delete-tag");

    auto c = oci::client::create(registry_url(), repo("test/deltag/1.0"));
    REQUIRE(c.has_value());

    const auto v1 = oci::reference::tag(oci::tag::parse("v1").value());
    const auto v2 = oci::reference::tag(oci::tag::parse("v2").value());

    const auto pushed = push_file(*c, sqfs, v1);

    // point a second tag at the very same manifest bytes, so both tags share
    // one digest - the situation the tag-scoped rule exists for.
    auto body = c->get_manifest(v1);
    REQUIRE(body.has_value());
    REQUIRE(c->put_manifest(v2, body->body).has_value());
    REQUIRE(c->get_manifest(v2).value().digest == pushed);

    REQUIRE(c->delete_manifest(v1).has_value());

    // the sibling tag, and the manifest itself, survive.
    auto survivor = c->get_manifest(v2);
    REQUIRE(survivor.has_value());
    REQUIRE(survivor->digest == pushed);
    REQUIRE(c->get_manifest(oci::reference::digest(pushed)).has_value());

    // the deleted tag does not.
    auto gone = c->get_manifest(v1);
    REQUIRE(!gone.has_value());
    REQUIRE(gone.error().http_status == 404);
}

TEST_CASE("oci registry put_tag writes a tag that the list shows",
          "[registry]") {
    const auto base = registry_base();
    if (base.empty()) {
        SKIP("no zot binary available for the registry tests");
    }

    auto dir = util::make_temp_dir().value();
    const auto sqfs = dir / "store.squashfs";
    write_file(sqfs, "squashfs-bytes-put-tag");

    auto c = oci::client::create(registry_url(), repo("test/puttag/1.0"));
    REQUIRE(c.has_value());

    const auto v1 = oci::tag::parse("v1").value();
    const auto v2 = oci::tag::parse("v2").value();
    const auto pushed = push_file(*c, sqfs, oci::reference::tag(v1));
    const auto body = c->get_manifest(oci::reference::tag(v1)).value().body;

    // zot lists a tag at once: put_tag needs no second try
    auto r = c->put_tag(v2, body, oci::media_type_manifest,
                        util::backoff{{.tries = 0}});
    REQUIRE(r.has_value());
    REQUIRE(*r == oci::tag_state::listed);
    REQUIRE(c->get_manifest(oci::reference::tag(v2)).value().digest == pushed);

    // the same bytes again: the tag does not change
    r = c->put_tag(v2, body);
    REQUIRE(r.has_value());
    REQUIRE(*r == oci::tag_state::listed);
}

// The case a stale listing produces: the repository is there, the tag is not.
// It has to be distinguishable from a transport failure, because `image delete`
// reports it as "the listing may be out of date" rather than as an error.
TEST_CASE("oci registry deleting an absent tag reports 404", "[registry]") {
    const auto base = registry_base();
    if (base.empty()) {
        SKIP("no zot binary available for the registry tests");
    }

    auto dir = util::make_temp_dir().value();
    const auto sqfs = dir / "store.squashfs";
    write_file(sqfs, "squashfs-bytes-delete-missing");

    auto c = oci::client::create(registry_url(), repo("test/delmissing/1.0"));
    REQUIRE(c.has_value());

    // the repository has to exist first: a registry asked to delete from a
    // repository it has never heard of answers NAME_UNKNOWN, which zot reports
    // as 400 rather than 404.
    push_file(*c, sqfs, oci::reference::tag(oci::tag::parse("v1").value()));

    auto missing = c->delete_manifest(
        oci::reference::tag(oci::tag::parse("nosuchtag").value()));
    REQUIRE(!missing.has_value());
    REQUIRE(missing.error().http_status == 404);
}
