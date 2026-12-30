# `src/oci` — a native OCI registry client

This module talks to an OCI container registry over HTTP: it reads and writes
the blobs, the manifests, the tags and the referrers of a repository. It is the
native replacement for the external `oras` binary that uenv used to shell out
to. The operations of uenv on a registry (push, pull, copy, delete, attach) are
in `uenv::registry` (`src/uenv/registry.h`), which uses this client.

The module is deliberately self-contained. It depends only on `src/util/` and on
external libraries (fmt, nlohmann_json, libcurl, spdlog, zlib), and it must
**not** include `src/uenv/`, `src/site/` or `src/cli/`. Anything both `uenv` and
`oci` need — the lexer, the parsing scaffolding, the sha helpers, the url type —
lives in `src/util/` for exactly this reason. The rule is enforced by a grep that
must return nothing:

```bash
grep -rn '#include <\(uenv\|site\|cli\)/' src/oci/
```

Everything lives in namespace `oci`. Fallible operations return
`util::expected<T, E>` rather than throwing.

---

## Glossary

Registries speak a vocabulary of near-synonyms that are easy to confuse. This
module gives most of these terms a distinct C++ type precisely so that they
cannot be mixed up, so it is worth pinning down what each one means.

**Registry** — the server that stores artifacts, e.g.
`https://jfrog.svc.cscs.ch`. It speaks the OCI distribution API under the `/v2/`
path. In uenv's config this is the `url` of a `[[registries]]` entry, which may
include a path prefix (`jfrog.svc.cscs.ch/uenv`): the prefix is the start of
each repository name.

**Repository** — a named collection of artifacts on one registry, e.g.
`uenv/deploy/prgenv-gnu`. uenv puts an image or a layer in the repository of
its name: `<prefix>/<namespace>/<name>` (`uenv::registry::target::repository`).
Everything in the distribution API is scoped to a repository:
blobs, manifests, tags and auth tokens all live under one.

**Blob** — an opaque byte payload stored in a repository and addressed only by
its digest. A squashfs file system image is a blob; so is each config. Blobs
are content-addressed, which means a registry can dedupe them and can serve a blob from backing storage via a
redirect.

**Digest** — the content address of a blob or manifest: an algorithm plus a
lowercase-hex hash of the bytes, written `sha256:abc123…`. A digest is
*immutable* and *self-verifying*: fetch the bytes, hash them, and you can prove
you got the right thing. Represented by `oci::digest`.

**Tag** — a mutable, human-readable name for a manifest within a repository,
e.g. `v1`. A tag can be moved to point at different content tomorrow; a digest
cannot. Represented by `oci::tag`, which validates the OCI tag grammar
(`[a-zA-Z0-9_][a-zA-Z0-9._-]{0,127}`).

**Reference** — whatever goes in the `/manifests/<reference>` slot of a registry
URL: *either* a tag *or* a digest. The two are interchangeable positionally but
mean quite different things, so `oci::reference` keeps them distinct at the type
level while allowing either to be passed where a manifest is addressed.

**Descriptor** — a small record that points at content: a media type, a digest,
a size, and optionally an artifact type, inline data and annotations.
Descriptors are how a manifest names its layers, how a referrer names its
subject, and how an index (for example the referrers list) names each manifest.
Represented by `oci::descriptor`.

**Manifest** — the JSON document that *is* the image: it lists the layer
descriptors, the config descriptor, an optional subject, and annotations. A
manifest is itself content-addressed, and the digest of its bytes is the image's
canonical identity — this is the sha uenv stores in its repository database and
displays as the image id.

**Layer** — one entry in a manifest's `layers` array: a blob descriptor, with
its annotations. The objects of a uenv image and their layers are in
`uenv::oci_format` (`src/uenv/oci_format.h`).

**Artifact type** — a manifest-level label saying what kind of thing this is,
analogous to a file extension. Each kind of referrer has one, for example
`application/spdx+json` for an SBOM.

**Referrer / attachment** — a manifest whose `subject` field points at another
manifest, i.e. side-data attached to an image or a layer, for example an SBOM
or a signature. Listing the referrers of an object is the equivalent of `oras
discover`.

**Referrers tag schema** — the fallback for registries that do not implement the
OCI 1.1 Referrers API: an index manifest under the tag `<algo>-<hex>` naming
the subject, which the client that writes a referrer keeps. `client::referrers`
reads the API first and falls back to this tag. uenv needs the Referrers API,
and does not write the tag: the fallback reads the referrers that other tools
wrote.

**Bearer challenge** — the `WWW-Authenticate` header a registry returns with a
401, naming a token endpoint (`realm`), a `service`, and the `scopes` at issue.
The client answers it by fetching a token and retrying.

**Scope** — the permission a token carries, written
`repository:<repo>:<actions>`, e.g. `repository:uenv/deploy/…:pull,push`. A
token is scoped to specific repositories and actions, which is why copying
between two repositories needs a token carrying scopes for both.

**Empty config** — OCI requires every manifest to have a config descriptor, but
an artifact like a referrer has no meaningful config. The convention
(followed by oras) is a canonical descriptor for the two-byte body `{}`, which
this module exposes as `empty_config_descriptor()`.

---

## API

### `digest.h` — content addresses

```cpp
class digest {
    static digest sha256(const util::sha256& hex);
    static util::expected<digest, util::parse_error> parse(std::string_view);
    const std::string& algorithm() const;
    const std::string& hex() const;
    std::string string() const;   // "sha256:abc…"
};
```

A `digest` is always syntactically valid — there is no public constructor, so the
only ways to get one are parsing (which validates the algorithm and the hex) or
promoting an already-validated hash via `digest::sha256`. That means callers
never have to wonder whether a given string is bare hex or prefixed, or whether
it might actually be a tag. Comparison and `fmt` formatting are supported.

`digest::sha256` is the bridge from the rest of uenv: a `uenv::record`'s `sha` is
a `util::sha256`, and `oci::digest::sha256(record.sha)` turns it into the
manifest digest that identifies the image in the registry.

### `tag.h` — mutable names

```cpp
class tag {
    static util::expected<tag, util::parse_error> parse(std::string_view);
    const std::string& string() const;
};
```

Same discipline as `digest`: only obtainable by parsing, so a `tag` value always
satisfies the OCI tag grammar. Rejects an empty value, a leading `.` or `-`, an
out-of-grammar character, and anything over 128 characters.

### `repository.h` — repository names

```cpp
class repository {
    static util::expected<repository, util::parse_error> parse(std::string_view);
    util::expected<repository, util::parse_error> append(std::string_view) const;
    const std::string& string() const;
};
```

Same discipline again: a `repository` always satisfies the grammar of the
distribution spec, components separated by `/`, each
`[a-z0-9]+((\.|_|__|-+)[a-z0-9]+)*`, at most 255 characters. Lowercase only,
no empty component, and no separator at the start or end of a component.
`append("tools")` on `me/deploy` gives `me/deploy/tools`, and parses the
result. The client takes a `repository` wherever it names one (`create`,
`mount_blob`, `add_pull_scope`), so a name that the registry would refuse is
an error before any request.

### `reference.h` — "tag or digest"

```cpp
class reference {
    static reference tag(oci::tag);
    static reference digest(oci::digest);
    static util::expected<reference, util::parse_error> parse(std::string_view);
    bool is_tag() const;  bool is_digest() const;
    const oci::tag& as_tag() const;  const oci::digest& as_digest() const;
    std::string string() const;
};
```

`reference::parse` resolves the ambiguity by trying the digest grammar first:
text that parses as `<algo>:<hex>` becomes a digest reference, anything else is
validated as a tag. Client operations that address a manifest
(`get_manifest`, `put_manifest`, `delete_manifest`) take a `reference`, so a
caller can supply whichever it holds.

### URLs — `util::url`

Every url in this module is a `util::url` (`src/util/url.h`), not a string. It
lives in `src/util` rather than here because uenv's configuration holds urls too,
and `src/oci` must never be something `src/uenv` depends on.

Like `digest` and `tag`, it is parse-don't-validate: the only way to get one is
`util::parse_url`, so a `url` is always well-formed. It canonicalises on parse —
scheme and host are lowercased, which RFC 3986 permits because both are
case-insensitive — but touches nothing else: percent-encoded octets pass through
verbatim and the path keeps its case, because repository names and digests travel
there and must survive byte-exact.

Three operations carry the weight:

| operation | replaces |
| --- | --- |
| `origin()` — `scheme://host[:port]`, no path, no trailing `/` | a trailing-slash strip hand-rolled at three call sites |
| `resolve(path)` — join with exactly one `/` | `base + path` concatenation |
| `query_param(k, v)` — encode, and pick `?` or `&` | the separator dance open-coded at each query builder |

`query_param`'s encoder keeps the unreserved set plus `:` `/` `,` — the exact
alphabet of every value uenv sends (`repository:<repo>:pull,push`,
`sha256:<hex>`, `a/b/c`), so it is a no-op on them and changes no bytes on the
wire. It escapes `&`, `=`, `#`, `+`, space and control characters: what a
registry-supplied `service` or `scope` would otherwise use to inject query
parameters of its own.

**Where urls are parsed.** At the boundaries they enter:

- *configuration* — the `url` of each `[[registries]]` entry is parsed in
  `uenv::parse_config_toml`, so a malformed url fails at startup with the
  offending key named, rather than half way through a push. Each is guaranteed
  http or https, with https assumed when the config omits a scheme (the form the
  CSCS deployment uses). The `[registry]` table of uenv 10 is accepted and
  ignored, with a `spdlog::warn`, so that a build can run on a system whose
  deployed config still sets it.
- *response headers* — a Bearer challenge `realm` is parsed by
  `parse_bearer_challenge`; an upload `Location` by `detail::resolve_upload_url`.

**Transport policy.** `util::curl` already refuses to let a *redirect* downgrade
the transport or carry credentials across hosts. A `realm` and an absolute
`Location` are fresh requests rather than redirects, so they never reach that
guard — and both are about to be handed credentials (the realm gets the user's
password; the Location gets the push token and the blob body).
`detail::check_transport` applies the same policy to them by hand: the target
must speak http or https, and may not be weaker than the registry's own scheme.
A different *host* is deliberately allowed — Docker Hub challenges
`registry-1.docker.io` with `realm=auth.docker.io`, and uploads legitimately
redirect to blob storage.

### `types.h` — the connection-independent vocabulary

The OCI types that mean something without a registry connection: the media-type
constants, `descriptor`, and the raw result of a
manifest fetch. They live apart from `client.h` so that a consumer which only
speaks about OCI *content* — `manifest.h`, the response parsers in `util.h` —
does not have to see the client, and through it libcurl.

```cpp
struct descriptor {
    std::string media_type;
    oci::digest digest;
    std::size_t size = 0;
    std::optional<std::string> artifact_type;
    std::optional<std::string> data;   // inline base64, on the empty config
    std::map<std::string, std::string> annotations = {};
};

class blob {                           // content in memory, with its digest
    static blob make(std::span<const std::byte> content);
    static blob make(std::string_view content);   // the same, for text
    std::span<const std::byte> bytes() const;
    const oci::digest& digest() const;
    std::size_t size() const;
    descriptor descriptor_of(std::string media_type) const;
};

struct manifest_response {
    std::string body;
    oci::digest digest;                  // computed over body, never a header
    std::string media_type;
};
```

`manifest_response` keeps the raw bytes alongside their digest, which
`get_manifest` computes over those bytes. The `Docker-Content-Digest` header is
never used for it: the header is the registry's assertion about its own
response, so trusting it would let a registry name content it did not send.

### `client.h` — the registry connection

The central type. A `client` is bound to **one repository on one registry** and
handles authentication, retries and the HTTP mechanics of the distribution API.
It is **move-only**: obtain one from `create` and pass it around by reference
(every function in this module takes `client&`). Its implementation — the curl
requests and the token cache — sits behind a pimpl, so this header stays free of
`<curl/curl.h>`.

```cpp
static util::expected<client, client_error>
client::create(util::url registry_url, oci::repository repository,
               std::optional<credentials> creds = std::nullopt);
```

`create` probes the registry, parses its auth challenge, and binds to the
repository. Supply credentials for push or private pull; omit them for anonymous
pull. Authentication is **lazy**: no token is fetched until an operation needs
one, and the client caches a pull token and a pull,push token separately, so an
anonymous-capable read never triggers a credentialed handshake. Tokens are
refreshed when they approach their advertised expiry, and a 401 on a cached token
(common when a token quietly lapses during a long multi-GB transfer) triggers one
transparent refresh-and-retry.

Read operations:

| method | purpose |
| --- | --- |
| `blob_exists(digest)` | HEAD a blob; 200 → true, 404 → false |
| `get_blob_to_file(digest, path, progress, should_abort)` | stream a blob to disk, following redirects to backing storage |
| `get_manifest(reference)` | fetch a manifest by tag or digest, verifying the bytes against the digest |
| `list_tags()` | list the repository's tags |
| `referrers(digest)` | list artifacts attached to a manifest |

Write operations:

| method | purpose |
| --- | --- |
| `put_blob(digest, path, progress)` | upload a blob, streamed from disk |
| `put_blob_bytes(digest, data)` | upload a small in-memory blob |
| `put_manifest(reference, body, media_type)` | PUT a manifest under a tag or digest |
| `delete_manifest(reference)` | DELETE a tag, or a manifest by digest — see below |
| `mount_blob(digest, from_repository)` | cross-repo mount; true if mounted, false if the registry wants a full upload |
| `add_pull_scope(repository)` | add a repository to this client's token scopes |

`get_blob_to_file` and `put_blob` never hold the payload in memory, which is what
makes multi-GB squashfs images workable. Both take an optional progress callback
receiving `(bytes_so_far, bytes_total)`; `get_blob_to_file` also takes an abort
predicate, polled during the transfer, for Ctrl-C handling. `put_blob` and
`put_blob_bytes` are no-ops when the registry already has the blob.

Errors are `client_error`:

```cpp
struct client_error {
    std::string message;
    std::optional<long> http_status = std::nullopt;
};
```

`http_status` is set when an HTTP response was received and `nullopt` otherwise —
transport failures (DNS, connect, TLS, dropped connection), token-fetch failures
and local errors (unwritable destination, digest mismatch). Callers that must
distinguish "not found" (often an expected outcome) from a transient failure
branch on `http_status`; everyone else just prints `message`, for which a `fmt`
formatter is provided.

#### Deletion by tag or by digest

`delete_manifest` takes a `reference`, and the two forms do materially different
things:

| reference | effect |
| --- | --- |
| a **tag** | removes that tag only; the manifest and every other tag pointing at it survive |
| a **digest** | removes the manifest, and with it *every* tag that points at it |

A tag is only a pointer to a manifest digest, and several tags can share one
manifest. `uenv::registry::remove` deletes an image or a building block by
digest: the tag that uenv writes has the id of the digest in it, so it names
one object, and the delete of the object takes each of its tags with it, also
on JFrog.

Two consequences worth knowing:

- **Deletion is optional in the distribution spec**, and tag deletion is optional
  *separately* from digest deletion: CNCF `distribution` accepts digests only,
  while zot accepts both. A registry that does not implement it answers `405` or
  `501`, which callers read off `client_error::http_status`. A `404` means the
  reference was already absent.
- **Blobs are not touched.** After the last tag on a manifest goes, that
  manifest, its referrers and its blobs are all left for the registry's garbage
  collector. uenv does not chase them, and never has.

#### Writing a tag

```cpp
util::expected<tag_state, client_error>
put_tag(const tag&, const std::string& body,
        std::string_view media_type = media_type_manifest,
        util::backoff policy = util::backoff{});
```

`put_tag` is the one way that uenv writes a tag. It puts a manifest under the
tag, and then checks that `tags/list` shows the tag. If the list does not show
it, `put_tag` waits with the policy, gets the tag, and puts the same bytes
again. JFrog can store a tag and not list it, and a second put of the same
bytes makes the list complete.

- `tag_state::listed`: a list shows the tag.
- `tag_state::unlisted`: the registry has the tag, but no list showed it when
  the policy had no tries left.
- `tag_state::gone`: the tag is not in the registry, because a different client
  deleted it. `put_tag` does not put it again.

A tag that points at a different manifest before a new put is an error. The
caller decides what each state means. `util::backoff` owns the count of tries
and the waits, with jitter.

### `manifest.h` — the image document

`manifest` models an OCI image manifest, and `image_index` an OCI image
index. Each layer of a manifest, and each entry of an index, is a `descriptor`.
Both types are used for reading and for writing:

```cpp
nlohmann::ordered_json to_json(const manifest&);
nlohmann::ordered_json to_json(const image_index&);
std::string serialize_manifest(const manifest&);   // to_json(m).dump()
util::expected<manifest, std::string> parse_manifest(std::string_view body);
util::expected<image_index, std::string> parse_index(std::string_view body);
```

`to_json` puts the keys in the order of the OCI image specification, which is
the order that oras writes. So `serialize_manifest` emits the same byte shape
oras produces (annotations live in a sorted `std::map` so serialization is
deterministic and matches Go's sorted-key map output) — which matters, because
the manifest bytes *are* the image identity. A writer that needs the canonical
form instead (RFC 8785) gives the same value to `util::jcs`.

`parse_manifest` refuses an image index, and `parse_index` refuses an image
manifest. Both fail on a descriptor with an invalid digest, and both use the
same descriptor parser as `detail::parse_referrers`, which skips such an entry
instead.

The header also carries the media type of the empty config, its bytes, and
`empty_config_descriptor()`.

### `auth.h` — credentials and tokens

```cpp
struct credentials { std::string username, password; };  // password or PAT
struct bearer_challenge { util::url realm; std::string service; std::vector<std::string> scopes; };
struct token_response { std::string token; std::optional<long> expires_in; };
```

`credentials` has a `fmt` formatter that redacts the password, so it is safe to
log.

Every field of a `bearer_challenge` is supplied by the registry, so it is an
untrusted-input boundary: `realm` is parsed into a `util::url` as the challenge
is parsed, and `service`/`scopes` are percent-encoded when they are built into
the token url. The realm must additionally clear `detail::check_transport`
before it is fetched — see "URLs" below.

Network operations — `discover_challenge` and `fetch_token` — are used
internally by `client` and are exposed mainly for testing; ordinary callers
never need them.

Credential *resolution* is the part callers do use:

```cpp
struct credential_sources {
    std::optional<std::filesystem::path> explicit_token;   // --token
    std::optional<std::string> username;                   // username for the token sources
    std::optional<std::filesystem::path> uenv_token_dir;   // $XDG_CONFIG_HOME/uenv/tokens
    std::optional<std::filesystem::path> docker_config;    // ~/.docker/config.json
};

util::expected<std::optional<credentials>, std::string>
resolve_credentials(std::string_view registry_host, const credential_sources&);
```

`resolve_credentials` tries, in order: the explicit `--token` path, the uenv
token store (`<uenv_token_dir>/<registry_host>`), then the docker
`config.json` — including its credential helpers, where a per-registry
`credHelpers` entry beats the global `credsStore`, as in docker itself. It
returns `std::nullopt` when nothing is found, which means anonymous access, and
an error only when a source was present but unusable.

Note the split of responsibility: `credential_sources` is populated by the
*caller*, because knowing where uenv keeps its tokens is uenv's business, not the
registry client's. In the CLI that assembly lives in
`uenv::resolve_registry_credentials` (`src/cli/util.h`). This is what keeps
`src/oci` free of any dependency on `src/uenv`.

The split extends to the username. `resolve_credentials` never guesses one:
sources 1 and 2 fail with `oci::username_required_error` when `username` is
unset, and the caller — which knows what its own flags are called, and where it
keeps its environment — turns that into actionable advice. Source 3 carries its
own username and ignores the field.

### `parse.h` — string parsers

Lexer-based parsers for the character-level string types, following the same
idiom as `src/uenv/parse.*` and sharing the `util::parse_error` / `PARSE` /
`util::parse_string` scaffolding from `src/util/parse.h`:

- `parse_digest`, `parse_tag`, `parse_reference`, `parse_repository` — the
  primitives behind the `parse` static members of `digest`, `tag`,
  `reference` and `repository`. `parse_repository` reads characters, not
  tokens: the lexer joins `.`, `_` and `-` with the letters around them.
- `parse_url` → `struct url` with the RFC-3986 components. Accepts a bare
  `host/prefix` with no scheme, as registry configs are written.
- `parse_media_type` — a media type, `type/subtype`, each a restricted name of
  RFC 6838, as an `artifactType` holds it. A `^` is an error: the lexer has no
  token for it, and no artifact type uses it.
- `parse_bearer_challenge` — parses a `WWW-Authenticate: Bearer …` header.
- `parse_scopes` — splits a space-separated scope list; never fails.

JSON documents are parsed with nlohmann_json, not with these; the parsers here
handle string types only.

### `util.h` — internal helpers

`oci::detail` holds pure helpers — URL/path builders, checked JSON field
accessors, response-body parsers, token-handshake helpers, docker config.json
helpers. They are deliberately kept out of the public interfaces: include this
header only from `src/oci/*.cpp` and `test/unit/oci_*.cpp`.

Worth knowing about even if you never call them: `json_string_or` and
`json_size_or` exist because registry responses are untrusted input and
nlohmann's `value()` *throws* when a key is present with the wrong type. Reach
for these rather than `value()` when reading anything off the wire.

---

## Use cases

### A client of a repository

```cpp
// credentials: nullopt is anonymous
auto creds = oci::resolve_credentials(host, sources);
// the origin of the registry, and the repository, both parsed
auto client = oci::client::create(origin, repository, creds);
```

The client is the same object in both directions. It is not a "pull client" or a
"push client": what determines whether a request is authenticated as a reader or
a writer is the *operation*, which internally asks for a `pull` or a `pull,push`
scoped token. A client created with credentials still reads anonymously-available
content without ever fetching a write token, and a client created without
credentials works fine until something needs to write. Callers do not manage any
of this.

Credentials are resolved against the **registry**, while a client is bound to a
**repository**. One set of credentials typically outlives several clients, as a
copy between two repositories of one registry shows. `uenv::registry::target`
gives the origin and the repository of an image or a layer.

### Reading an object

A digest reference is a **pin**, and `get_manifest` enforces it: it hashes the
response body and fails unless it matches the requested digest, so the response
either holds the bytes that were asked for or is an error. This is the trust
anchor of a pull: the digests of the blobs are read out of this body, so a
manifest taken on trust would make every check below it self-referential.
`response->digest` is that computed digest.

`get_blob` reads a small blob, such as a config, into memory, and
`get_blob_to_file` streams a file system image of some GB to a file, with a
progress callback and an abort predicate. Both check the bytes against the
digest.

### Writing an object

A registry refuses a manifest whose blobs it does not have, so the blobs come
first (`put_blob`, `put_blob_bytes`), then the manifests by digest
(`put_manifest`), and the tag last (`put_tag`). Each of these is a no-op for
what the repository has.

A copy needs two clients, one for each repository. `add_pull_scope` tells the
destination client to request pull scope on the *source* repository as well, so
that its tokens are acceptable for a cross-repo mount: call it before the first
operation that fetches a token. `mount_blob` then asks the registry to link the
blob rather than move bytes, returning `false` when the registry declines, at
which point the copy falls back to streaming through local disk.

See `uenv::registry` in `src/uenv/registry.cpp` for push, pull, copy, delete
and attach.

### Discovering what is attached to an object

```cpp
auto refs = client->referrers(subject);
for (const auto& r : *refs) {
    if (r.artifact_type == "application/spdx+json") { /* … */ }
}
```

This replaces `oras discover`. The Referrers API and the tag-schema fallback are
handled inside `referrers`, and an object with no referrers yields an empty
list rather than an error — so any error returned here is a real failure and
should be surfaced, not swallowed.

---

## Tests

- `test/unit/oci_*.cpp` — unit tests for parsers, digests, tags, manifests and
  auth. `oci_registry.cpp` covers the client against a real registry by
  starting its own [zot](https://zotregistry.dev) instance, and
  `registry_copy.cpp` and `registry_ops.cpp` the operations of
  `uenv::registry`.
- `test/integration/registry.bats` — end-to-end `uenv push`/`pull` against a
  throwaway local zot registry, driven by the `registry_ctl` and `listing_mock`
  helpers. Self-skips when no zot binary is available.

```bash
./test/unit "[registry]"          # the OCI round-trip unit tests
./test/bats ./test/registry.bats  # end-to-end push/pull
```
