// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <spdlog/spdlog.h>

#include <oci/client.h>
#include <oci/manifest.h>
#include <oci/reference.h>
#include <oci/repository.h>
#include <oci/types.h>
#include <uenv/image.h>
#include <uenv/lookup.h>
#include <uenv/name.h>
#include <uenv/oci_format.h>
#include <uenv/parse.h>
#include <uenv/record_print.h>
#include <uenv/registry.h>
#include <uenv/store.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/url.h>

namespace uenv::registry {

using util::unexpected;

util::expected<oci::repository, util::parse_error>
target::repository(const uenv::name& image) const {
    if (prefix) {
        return prefix->append(image.string());
    }
    return oci::repository::parse(image.string());
}

namespace {

// The target of the url of a registry, with a namespace after its path.
util::expected<target, std::string>
make_target(std::string name, const registry_url& url,
            const std::optional<oci::repository>& ns) {
    auto prefix = url.path;
    if (ns) {
        if (prefix) {
            // two valid names joined with '/' are a valid name, unless the
            // result is too long
            auto joined = prefix->append(ns->string());
            if (!joined) {
                return unexpected{
                    fmt::format("the repository of the registry '{}': {}", name,
                                joined.error().message())};
            }
            prefix = std::move(*joined);
        } else {
            prefix = ns;
        }
    }
    return target{.name = std::move(name),
                  .origin = url.origin,
                  .prefix = std::move(prefix)};
}

// The registry with this name in the configuration. ns, if given, replaces
// its namespace.
util::expected<target, std::string>
named_target(const configuration& cfg, const uenv::name& name,
             const std::optional<oci::repository>& ns) {
    auto it = std::ranges::find_if(
        cfg.registries, [&](const auto& r) { return r.name == name; });
    if (it == cfg.registries.end()) {
        std::vector<std::string> names;
        for (const auto& r : cfg.registries) {
            names.push_back(r.name.string());
        }
        return unexpected{fmt::format(
            "there is no registry '{}': the registries are {}", name,
            names.empty() ? std::string{"(none)"}
                          : fmt::format("{}", fmt::join(names, ", ")))};
    }
    return make_target(it->name.string(), it->url,
                       ns ? ns : it->namespace_path);
}

} // namespace

util::expected<target, std::string>
resolve_target(const configuration& cfg,
               const std::optional<registry_selector>& selector) {
    if (!selector) {
        if (!cfg.default_registry) {
            return unexpected{std::string{
                "there is no default registry: set default_registry in the "
                "configuration, or use --registry"}};
        }
        return named_target(cfg, *cfg.default_registry, std::nullopt);
    }
    if (auto* url = std::get_if<registry_url>(&*selector)) {
        return make_target(url->string(), *url, std::nullopt);
    }
    return named_target(cfg, std::get<uenv::name>(*selector), std::nullopt);
}

util::expected<address, std::string>
parse_address(std::string_view text, const configuration& cfg,
              const std::optional<registry_selector>& selector) {
    auto parsed = parse_address_text(text);
    if (!parsed) {
        return unexpected{
            fmt::format("invalid address {}", parsed.error().message())};
    }
    auto with_label =
        [&](util::expected<target, std::string> where,
            const std::string& label) -> util::expected<address, std::string> {
        if (!where) {
            return unexpected{std::move(where.error())};
        }
        auto q = parse_label_query(label, cfg.label, cfg.system_name);
        if (!q) {
            return unexpected{std::move(q.error())};
        }
        return address{.where = std::move(*where), .what = std::move(*q)};
    };

    if (auto* l = std::get_if<address_text::label>(&parsed->form)) {
        return with_label(resolve_target(cfg, selector), l->text);
    }
    if (auto* n = std::get_if<address_text::named>(&parsed->form)) {
        return with_label(named_target(cfg, n->registry, n->ns), n->label);
    }
    auto& e = std::get<address_text::exact>(parsed->form);
    // the url is only a host, so the target has no prefix
    target where{.name = e.host.host_port(), .origin = e.host, .prefix = {}};
    return address{.where = std::move(where),
                   .what = exact_object{.repository = std::move(e.repository),
                                        .reference = std::move(e.reference)}};
}

util::expected<destination, std::string>
parse_destination(std::string_view text, const configuration& cfg,
                  const std::optional<registry_selector>& selector) {
    auto parsed = parse_address_text(text);
    if (!parsed) {
        return unexpected{
            fmt::format("invalid destination {}", parsed.error().message())};
    }
    if (std::holds_alternative<address_text::exact>(parsed->form)) {
        return unexpected{fmt::format(
            "invalid destination '{}': give a registry and a label, not a "
            "full reference: the tag of a copy comes from its label",
            text)};
    }
    auto where = [&]() -> util::expected<target, std::string> {
        if (auto* n = std::get_if<address_text::named>(&parsed->form)) {
            return named_target(cfg, n->registry, n->ns);
        }
        return resolve_target(cfg, selector);
    }();
    if (!where) {
        return unexpected{std::move(where.error())};
    }
    const auto& label_text =
        std::holds_alternative<address_text::named>(parsed->form)
            ? std::get<address_text::named>(parsed->form).label
            : std::get<address_text::label>(parsed->form).text;
    auto label = parse_uenv_label(label_text);
    if (!label) {
        return unexpected{fmt::format("invalid destination '{}': {}", text,
                                      label.error().message())};
    }
    auto fields = label_fields_of(*label, cfg.label);
    if (!fields) {
        return unexpected{
            fmt::format("invalid destination '{}': {}", text, fields.error())};
    }
    return destination{.where = std::move(*where),
                       .relabel = std::move(*fields)};
}

bool travels(const std::vector<referrer_rule>& rules,
             const std::optional<std::string>& artifact_type, referrer_op op) {
    if (artifact_type) {
        for (const auto& r : rules) {
            if (r.artifact_type == *artifact_type) {
                return r.travel.contains(op);
            }
        }
    }
    return true;
}

namespace {

// A repository of a registry, and a client of it.
struct repo {
    util::url origin;
    oci::repository name;
    oci::client client;
};

// A client of the repository r of e. A cross-repository mount reads from a
// repository of pull_scopes: the tokens of the client must have their scope,
// so they are given before the first request.
util::expected<repo, std::string>
open_repo(const endpoint& e, oci::repository r,
          const std::vector<oci::repository>& pull_scopes = {}) {
    auto c = oci::client::create(e.where.origin, r, e.credentials);
    if (!c) {
        return unexpected{
            fmt::format("unable to connect to the registry {}: {}",
                        e.where.name, c.error())};
    }
    for (const auto& s : pull_scopes) {
        c->add_pull_scope(s);
    }
    return repo{.origin = e.where.origin,
                .name = std::move(r),
                .client = std::move(*c)};
}

bool is_manifest(const oci::descriptor& d) {
    return d.media_type == oci::media_type_manifest ||
           d.media_type == oci::media_type_index;
}

// the bytes of a blob that uenv writes, and never reads from the source
std::optional<std::string> known_bytes(const oci::digest& d) {
    if (d == oci::empty_config_descriptor().digest) {
        return std::string{oci::empty_config_body};
    }
    return std::nullopt;
}

// The repository of an object, the tag or the digest that gives it, and its
// record in the listing, if the listing found it.
struct located {
    oci::repository repository;
    oci::reference reference;
    std::optional<object_record> record;
};

util::expected<located, std::string>
locate(const endpoint& from,
       const std::variant<label_query, exact_object>& what) {
    if (const auto* e = std::get_if<exact_object>(&what)) {
        return located{.repository = e->repository, .reference = e->reference};
    }
    auto rec = find_unique_record(from.objects, std::get<label_query>(what));
    if (!rec) {
        return unexpected{std::move(rec.error())};
    }
    auto r = rec->repository ? oci::repository::parse(*rec->repository)
                             : from.where.repository(rec->label.name);
    if (!r) {
        return unexpected{fmt::format("the repository of {} in {}: {}",
                                      rec->label, from.where.name,
                                      r.error().message())};
    }
    const auto d = rec->digest;
    return located{.repository = std::move(*r),
                   .reference = oci::reference::digest(d),
                   .record = std::move(*rec)};
}

// The top object that a reference gives in a repository: the index of an
// image, or a layer manifest.
struct top_object {
    oci::descriptor descriptor;
    std::string body;
    bool is_layer() const {
        return descriptor.media_type == oci::media_type_manifest;
    }
};

util::expected<top_object, std::string> read_top(repo& r,
                                                 const oci::reference& ref) {
    auto m = r.client.get_manifest(ref);
    if (!m) {
        return unexpected{fmt::format("unable to read {} from {}: {}",
                                      ref.string(), r.name, m.error())};
    }
    // the media type of the body, not of the response
    std::string media_type;
    if (oci_format::parse_image_index(m->body)) {
        media_type = oci::media_type_index;
    } else if (oci_format::parse_layer_manifest(m->body)) {
        media_type = oci::media_type_manifest;
    } else {
        return unexpected{fmt::format("{} in {} is not the index of an image "
                                      "or a layer manifest",
                                      ref.string(), r.name)};
    }
    return top_object{.descriptor = {.media_type = std::move(media_type),
                                     .digest = m->digest,
                                     .size = m->body.size()},
                      .body = std::move(m->body)};
}

// The object that an operation reads from a registry, with the bytes of each
// manifest and config.
struct source_object {
    repo from;
    oci::digest digest;
    // the bytes of each manifest and config that was read, by digest
    std::map<oci::digest, std::string> known;
    oci_format::loaded_object loaded;
};

// Find and read the object, and check it: each object against its digest,
// and the object against the label that found it. The file system images are
// not read.
util::expected<source_object, std::string>
read_source(const endpoint& from,
            const std::variant<label_query, exact_object>& what) {
    auto loc = locate(from, what);
    if (!loc) {
        return unexpected{std::move(loc.error())};
    }
    auto src = open_repo(from, loc->repository);
    if (!src) {
        return unexpected{std::move(src.error())};
    }
    auto top = src->client.get_manifest(loc->reference);
    if (!top) {
        return unexpected{fmt::format("unable to read {} from {}: {}",
                                      loc->reference.string(), loc->repository,
                                      top.error())};
    }
    const auto digest = top->digest;

    // the manifests, read first: load_object reads each object by its digest,
    // and a registry gives a manifest and a blob with different requests
    std::map<oci::digest, std::string> known{{digest, std::move(top->body)}};
    if (auto entries = oci_format::parse_image_index(known.at(digest))) {
        std::vector<oci::digest> manifests{entries->wrapper.digest};
        for (const auto& e : entries->layers) {
            manifests.push_back(e.manifest.digest);
        }
        for (const auto& d : manifests) {
            if (known.contains(d)) {
                continue;
            }
            auto m = src->client.get_manifest(oci::reference::digest(d));
            if (!m) {
                return unexpected{
                    fmt::format("unable to read the manifest {} of {}: {}", d,
                                digest, m.error())};
            }
            known.emplace(d, std::move(m->body));
        }
    }
    auto loaded = oci_format::load_object(
        digest,
        [&](const oci::digest& d) -> util::expected<std::string, std::string> {
            if (auto it = known.find(d); it != known.end()) {
                return it->second;
            }
            auto bytes = src->client.get_blob(d);
            if (!bytes) {
                return unexpected{fmt::format("{}", bytes.error())};
            }
            known.emplace(d, *bytes);
            return std::move(*bytes);
        },
        [](const oci::digest&) { return std::nullopt; });
    if (!loaded) {
        return unexpected{fmt::format("{} in {}: {}", digest, loc->repository,
                                      loaded.error())};
    }
    const auto& object = loaded->object;
    if (const auto* q = std::get_if<label_query>(&what);
        q && !matches(*q, object.is_layer(), object.label(), digest)) {
        return unexpected{fmt::format(
            "the listing of {} gives {} for '{}', and its config is {}: the "
            "listing is not correct",
            from.where.name, digest, q->text, object.label())};
    }
    return source_object{.from = std::move(*src),
                         .digest = digest,
                         .known = std::move(known),
                         .loaded = std::move(*loaded)};
}

// Writes objects to one repository. A blob that the repository has is not
// written again. The writes of an object come after the writes of the objects
// that it refers to: the blobs, then the manifests, then the tag.
class writer {
  public:
    writer(repo to, transfer t) : to_(std::move(to)), t_(std::move(t)) {
    }

    const oci::repository& name() const {
        return to_.name;
    }

    // An error if the tag points at an object that is not d: uenv does not
    // change a tag.
    util::expected<void, std::string> check_tag(const oci::tag& tag,
                                                const oci::digest& d) {
        auto current = to_.client.get_manifest(oci::reference::tag(tag));
        if (current) {
            if (current->digest != d) {
                return unexpected{fmt::format(
                    "the tag {} in {} points at {}: uenv does not change a tag",
                    tag, to_.name, current->digest)};
            }
            return {};
        }
        if (current.error().http_status != 404) {
            return unexpected{fmt::format("unable to read the tag {} in {}: {}",
                                          tag, to_.name, current.error())};
        }
        return {};
    }

    // Write the objects of an object: each blob with blob, then each manifest
    // that is not top, then top with the tag. body gives the bytes of a
    // manifest.
    util::expected<void, std::string>
    write_object(const std::vector<oci::descriptor>& objects,
                 const oci::descriptor& top, const oci::tag& tag,
                 const std::function<util::expected<void, std::string>(
                     const oci::descriptor&)>& blob,
                 const std::function<util::expected<std::string, std::string>(
                     const oci::descriptor&)>& body) {
        for (const auto& d : objects) {
            if (is_manifest(d)) {
                continue;
            }
            if (aborted()) {
                return stopped();
            }
            if (auto r = blob(d); !r) {
                return r;
            }
        }
        for (const auto& d : objects) {
            if (!is_manifest(d) || d.digest == top.digest) {
                continue;
            }
            auto bytes = body(d);
            if (!bytes) {
                return unexpected{std::move(bytes.error())};
            }
            if (auto r = put_manifest(d, *bytes); !r) {
                return r;
            }
        }
        auto bytes = body(top);
        if (!bytes) {
            return unexpected{std::move(bytes.error())};
        }
        return put_tag(tag, top, *bytes);
    }

    // Write the blob d from its bytes.
    util::expected<void, std::string> put_bytes(const oci::descriptor& d,
                                                const std::string& bytes) {
        auto exists = has(d);
        if (!exists || *exists) {
            return done(std::move(exists));
        }
        if (auto r = to_.client.put_blob_bytes(d.digest, bytes); !r) {
            return unexpected{
                fmt::format("unable to write the blob {} to {}: {}", d.digest,
                            to_.name, r.error())};
        }
        return {};
    }

    // Write the blob d from a file.
    util::expected<void, std::string>
    put_file(const oci::descriptor& d, const std::filesystem::path& file) {
        auto exists = has(d);
        if (!exists || *exists) {
            return done(std::move(exists));
        }
        if (auto r = to_.client.put_blob(
                d.digest, file, progress(transfer_progress::step::upload, d));
            !r) {
            return unexpected{
                fmt::format("unable to write the blob {} to {}: {}", d.digest,
                            to_.name, r.error())};
        }
        return {};
    }

    // Link the blob d from a repository of the same registry with a
    // cross-repository mount. False if the registry does not link it.
    util::expected<bool, std::string> mount(const oci::descriptor& d,
                                            const oci::repository& from) {
        auto mounted = to_.client.mount_blob(d.digest, from);
        if (!mounted) {
            spdlog::debug("the mount of {} from {} to {} failed: {}", d.digest,
                          from, to_.name, mounted.error());
            return false;
        }
        return *mounted;
    }

    // Write the blob d of the repository from: a mount, if the two are in the
    // same registry, else a download to a temporary file and an upload.
    util::expected<void, std::string> copy_blob(repo& from,
                                                const oci::descriptor& d) {
        if (aborted()) {
            return stopped();
        }
        auto exists = has(d);
        if (!exists || *exists) {
            return done(std::move(exists));
        }
        if (from.origin == to_.origin) {
            if (auto m = mount(d, from.name); m && *m) {
                return {};
            }
        }
        auto dir = temp_dir();
        if (!dir) {
            return unexpected{std::move(dir.error())};
        }
        const auto file = *dir / d.digest.hex();
        auto down = from.client.get_blob_to_file(
            d.digest, file, progress(transfer_progress::step::download, d),
            t_.should_abort);
        if (!down) {
            std::error_code ec;
            std::filesystem::remove(file, ec);
            if (aborted()) {
                return stopped();
            }
            return unexpected{
                fmt::format("unable to read the blob {} of {}: {}", d.digest,
                            from.name, down.error())};
        }
        auto up = put_file(d, file);
        std::error_code ec;
        std::filesystem::remove(file, ec);
        return up;
    }

    // Write the manifest d, with the bytes body, by its digest.
    util::expected<void, std::string> put_manifest(const oci::descriptor& d,
                                                   const std::string& body) {
        if (auto r = to_.client.put_manifest(oci::reference::digest(d.digest),
                                             body, d.media_type);
            !r) {
            return unexpected{fmt::format("unable to write the manifest {} to "
                                          "{}: {}",
                                          d.digest, to_.name, r.error())};
        }
        return {};
    }

    // Copy each referrer of the subject in the repository from that travels
    // with op. A referrer is a manifest: its blobs are written first.
    util::expected<void, std::string>
    copy_referrers(repo& from, const oci::digest& subject, referrer_op op,
                   const std::vector<referrer_rule>& rules) {
        auto list = from.client.referrers(subject);
        if (!list) {
            return unexpected{fmt::format("unable to list the referrers of {} "
                                          "in {}: {}",
                                          subject, from.name, list.error())};
        }
        for (const auto& r : *list) {
            if (!travels(rules, r.artifact_type, op)) {
                continue;
            }
            if (r.media_type != oci::media_type_manifest) {
                spdlog::warn("the referrer {} of {} is not an image manifest, "
                             "and is not copied",
                             r.digest, subject);
                continue;
            }
            auto m = from.client.get_manifest(oci::reference::digest(r.digest));
            if (!m) {
                return unexpected{fmt::format("unable to read the referrer {} "
                                              "of {}: {}",
                                              r.digest, subject, m.error())};
            }
            auto parsed = oci::parse_manifest(m->body);
            if (!parsed) {
                return unexpected{fmt::format("the referrer {} of {}: {}",
                                              r.digest, subject,
                                              parsed.error())};
            }
            std::vector<oci::descriptor> blobs{parsed->config};
            blobs.insert(blobs.end(), parsed->layers.begin(),
                         parsed->layers.end());
            for (const auto& b : blobs) {
                if (auto e = copy_blob(from, b); !e) {
                    return e;
                }
            }
            if (auto e = put_manifest(r, m->body); !e) {
                return e;
            }
        }
        return {};
    }

  private:
    bool aborted() const {
        return t_.should_abort && t_.should_abort();
    }

    static util::expected<void, std::string> stopped() {
        return unexpected{std::string{"the transfer was stopped"}};
    }

    // the result of a write of a blob that the repository has, or of an error
    // of has
    static util::expected<void, std::string>
    done(util::expected<bool, std::string> exists) {
        if (!exists) {
            return unexpected{std::move(exists.error())};
        }
        return {};
    }

    // the repository has the blob d, or not
    util::expected<bool, std::string> has(const oci::descriptor& d) {
        auto exists = to_.client.blob_exists(d.digest);
        if (!exists) {
            return unexpected{
                fmt::format("unable to find the blob {} in {}: {}", d.digest,
                            to_.name, exists.error())};
        }
        return *exists;
    }

    // Put the top object with the tag. put_tag checks that the list of tags
    // shows it.
    util::expected<void, std::string> put_tag(const oci::tag& tag,
                                              const oci::descriptor& top,
                                              const std::string& body) {
        auto state = to_.client.put_tag(tag, body, top.media_type);
        if (!state) {
            return unexpected{
                fmt::format("unable to write the tag {} to {}: {}", tag,
                            to_.name, state.error())};
        }
        if (*state == oci::tag_state::gone) {
            return unexpected{fmt::format("the tag {} in {} was deleted by a "
                                          "different client during the write",
                                          tag, to_.name)};
        }
        if (*state == oci::tag_state::unlisted) {
            spdlog::warn("the registry has the tag {} in {}, but does not list "
                         "it",
                         tag, to_.name);
        }
        return {};
    }

    // the temporary directory of the downloads, made when it is first used
    util::expected<std::filesystem::path, std::string> temp_dir() {
        if (!dir_) {
            auto d = util::make_temp_dir();
            if (!d) {
                return unexpected{std::move(d.error())};
            }
            dir_ = std::move(*d);
        }
        return *dir_;
    }

    // a function for the progress of the transfer of the blob d, or none
    std::function<void(std::uint64_t, std::uint64_t)>
    progress(transfer_progress::step what, const oci::descriptor& d) const {
        if (!t_.progress) {
            return {};
        }
        return [this, what, digest = d.digest](std::uint64_t done,
                                               std::uint64_t total) {
            t_.progress(
                {.what = what, .blob = digest, .done = done, .total = total});
        };
    }

    repo to_;
    transfer t_;
    std::optional<std::filesystem::path> dir_;
};

// The repository of the name of the object in to, and the tag of its label
// and the digest d.
struct placement {
    oci::repository repository;
    oci::tag tag;
};

util::expected<placement, std::string>
place(const endpoint& to, const label_config& label, const oci::digest& d) {
    auto r = to.where.repository(label.name);
    if (!r) {
        return unexpected{fmt::format("the name {} can not be a repository "
                                      "name: {}",
                                      label.name, r.error().message())};
    }
    auto tag = oci_format::make_tag(label, d);
    if (!tag) {
        return unexpected{std::move(tag.error())};
    }
    return placement{.repository = std::move(*r), .tag = std::move(*tag)};
}

// Add the record of the object that was written to the listing of to. An
// error is a warning: the tags are the truth.
void add_to_listing(const endpoint& to, const image_or_layer& object,
                    const oci::digest& d,
                    const std::vector<oci::descriptor>& objects,
                    const placement& p) {
    auto record = object_record_of(object, d);
    for (const auto& o : objects) {
        record.size += o.size;
    }
    record.time = uenv_date::now();
    record.repository = p.repository.string();
    record.tag = p.tag.string();
    if (auto r = to.objects.added(record); !r) {
        spdlog::warn("the listing of {} was not updated: {}", to.where.name,
                     r.error());
    }
}

// What a copy writes.
struct copy_plan {
    image_or_layer object;
    // the index of the image, or the manifest of the layer: what the tag
    // points at
    oci::descriptor top;
    // each blob and manifest of the object
    std::vector<oci::descriptor> objects;
    // the bytes of each manifest and config of objects, by digest. The file
    // system images are not in it.
    std::map<oci::digest, std::string> known;
    // the object is a new image
    bool changed = false;
};

// The plan of a copy of src with the fields of relabel: the same objects, or
// a new image of the same layers.
util::expected<copy_plan, std::string> plan_copy(const source_object& src,
                                                 const label_fields& relabel) {
    const auto& object = src.loaded.object;
    copy_plan same{.object = object,
                   .top = src.loaded.descriptors.front(),
                   .objects = src.loaded.descriptors,
                   .known = src.known};
    if (relabel.empty()) {
        return same;
    }
    if (object.is_layer()) {
        return unexpected{fmt::format(
            "{} is a layer: a copy can change the label only of an image",
            object.label())};
    }
    const auto& img = object.as_image();
    auto relabeled = uenv::relabel(img, relabel);
    if (!relabeled) {
        return unexpected{std::move(relabeled.error())};
    }
    if (relabeled->label() == img.label()) {
        return same;
    }
    auto made = oci_format::make_image_objects(*relabeled);
    if (!made) {
        return unexpected{std::move(made.error())};
    }
    // the new index, wrapper manifest, image config and empty blob, and the
    // blobs of the layers, which do not change
    copy_plan plan{
        .object = *relabeled,
        .top = made->index.descriptor_of(std::string{oci::media_type_index}),
        .objects = {},
        .known = src.known,
        .changed = true};
    plan.objects.push_back(plan.top);
    plan.objects.push_back(
        made->wrapper.descriptor_of(std::string{oci::media_type_manifest}));
    plan.objects.push_back(made->config.descriptor_of(
        std::string{oci_format::media_type_image_config}));
    plan.objects.push_back(oci::empty_config_descriptor());
    plan.objects.insert(plan.objects.end(),
                        src.loaded.layer_descriptors.begin(),
                        src.loaded.layer_descriptors.end());
    for (const auto* b : {&made->index, &made->wrapper, &made->config}) {
        plan.known.insert_or_assign(b->digest(), std::string{b->text()});
    }
    return plan;
}

// the subjects of the referrers that travel with a copy or a compose of the
// object d: the object itself, if it does not change, and each of its layers
std::vector<std::pair<oci::digest, referrer_op>>
referrer_subjects(const image_or_layer& object, const oci::digest& d,
                  bool changed) {
    std::vector<std::pair<oci::digest, referrer_op>> subjects;
    if (!changed) {
        subjects.emplace_back(d, referrer_op::copy);
    }
    if (!object.is_layer()) {
        const auto op = changed ? referrer_op::compose : referrer_op::copy;
        for (const auto& l : object.layers()) {
            const auto ld = *l.layer.digest();
            if (std::ranges::none_of(
                    subjects, [&](const auto& s) { return s.first == ld; })) {
                subjects.emplace_back(ld, op);
            }
        }
    }
    return subjects;
}

// An image or a layer on a local file system, to push: in a store, or in an
// OCI image layout directory.
struct local_object {
    oci_format::loaded_object loaded;
    oci::digest digest;
    // the bytes of a manifest or a config
    oci_format::blob_reader read;
};

util::expected<written, std::string>
push_local(const local_object& src, const endpoint& to,
           const std::vector<referrer_rule>& rules, const transfer& t) {
    const auto& object = src.loaded.object;
    auto p = place(to, object.label(), src.digest);
    if (!p) {
        return unexpected{std::move(p.error())};
    }
    // the file of each file system image
    std::map<oci::digest, std::filesystem::path> files;
    // the repositories of the building blocks of the layers of an image,
    // which can have the blobs of a layer and its referrers
    std::vector<oci::repository> blocks;
    for (const auto& l : object.layers()) {
        if (l.layer.store.digest && l.layer.store.file) {
            files.emplace(*l.layer.store.digest, *l.layer.store.file);
        }
        if (object.is_layer()) {
            continue;
        }
        auto r = to.where.repository(l.layer.label.name);
        if (r && *r != p->repository &&
            std::ranges::find(blocks, *r) == blocks.end()) {
            blocks.push_back(std::move(*r));
        }
    }
    auto dst = open_repo(to, p->repository, blocks);
    if (!dst) {
        return unexpected{std::move(dst.error())};
    }
    writer w{std::move(*dst), t};
    if (auto r = w.check_tag(p->tag, src.digest); !r) {
        return unexpected{std::move(r.error())};
    }
    if (auto r = to.objects.prepare(object.label().name); !r) {
        return unexpected{std::move(r.error())};
    }
    auto bytes_of = [&src](const oci::descriptor& d)
        -> util::expected<std::string, std::string> {
        if (auto b = known_bytes(d.digest)) {
            return std::move(*b);
        }
        return src.read(d.digest);
    };
    auto blob =
        [&](const oci::descriptor& d) -> util::expected<void, std::string> {
        const auto file = files.find(d.digest);
        if (file == files.end()) {
            auto b = bytes_of(d);
            if (!b) {
                return unexpected{std::move(b.error())};
            }
            return w.put_bytes(d, *b);
        }
        // a file system image: linked from a building block, if one has it
        for (const auto& b : blocks) {
            if (auto m = w.mount(d, b); m && *m) {
                return {};
            }
        }
        return w.put_file(d, file->second);
    };
    const auto& top = src.loaded.descriptors.front();
    if (auto r =
            w.write_object(src.loaded.descriptors, top, p->tag, blob, bytes_of);
        !r) {
        return unexpected{std::move(r.error())};
    }

    // the referrers of the layers, in the repositories of their building
    // blocks, that travel with a compose
    for (const auto& b : blocks) {
        auto from = open_repo(to, b);
        if (!from) {
            return unexpected{std::move(from.error())};
        }
        for (const auto& l : object.layers()) {
            if (to.where.repository(l.layer.label.name).value_or(b) != b) {
                continue;
            }
            if (auto r = w.copy_referrers(*from, *l.layer.digest(),
                                          referrer_op::compose, rules);
                !r) {
                return unexpected{std::move(r.error())};
            }
        }
    }

    add_to_listing(to, object, src.digest, src.loaded.descriptors, *p);
    return written{.repository = std::move(p->repository),
                   .tag = std::move(p->tag),
                   .digest = src.digest};
}

// The image or the layer of an OCI image layout directory: the one entry of
// its index.json.
util::expected<local_object, std::string>
read_layout(const std::filesystem::path& dir) {
    auto index = util::read_file(dir / "index.json");
    if (!index) {
        return unexpected{fmt::format("{} is not an OCI image layout: {}",
                                      dir.string(), index.error())};
    }
    auto parsed = oci::parse_index(*index);
    if (!parsed) {
        return unexpected{fmt::format("the index.json of {}: {}", dir.string(),
                                      parsed.error())};
    }
    if (parsed->manifests.size() != 1u) {
        return unexpected{fmt::format("the index.json of {} must list one "
                                      "image or layer, and it lists {}",
                                      dir.string(), parsed->manifests.size())};
    }
    const auto d = parsed->manifests.front().digest;
    auto path = [dir](const oci::digest& b) {
        return dir / "blobs" / b.algorithm() / b.hex();
    };
    oci_format::blob_reader read =
        [path](
            const oci::digest& b) -> util::expected<std::string, std::string> {
        return util::read_file(path(b));
    };
    auto loaded = oci_format::load_object(
        d, read,
        [path](const oci::digest& b) -> std::optional<std::filesystem::path> {
            std::error_code ec;
            if (std::filesystem::is_regular_file(path(b), ec)) {
                return path(b);
            }
            return std::nullopt;
        });
    if (!loaded) {
        return unexpected{
            fmt::format("the object in {}: {}", dir.string(), loaded.error())};
    }
    for (const auto& l : loaded->object.layers()) {
        if (!l.layer.store.file) {
            return unexpected{fmt::format(
                "the layout {} has no file system image {} of the layer {}",
                dir.string(), *l.layer.store.digest, l.layer.label)};
        }
    }
    return local_object{
        .loaded = std::move(*loaded), .digest = d, .read = std::move(read)};
}

// The label of the image whose index has the bytes body in r, read from its
// image config.
util::expected<label_config, std::string>
label_of_image(repo& r, const oci_format::image_entries& entries) {
    auto w =
        r.client.get_manifest(oci::reference::digest(entries.wrapper.digest));
    if (!w) {
        return unexpected{fmt::format("{}", w.error())};
    }
    auto wrapper = oci_format::parse_wrapper_manifest(w->body);
    if (!wrapper) {
        return unexpected{std::move(wrapper.error())};
    }
    auto config = r.client.get_blob(wrapper->config.digest);
    if (!config) {
        return unexpected{fmt::format("{}", config.error())};
    }
    auto cfg = oci_format::parse_image_config(*config);
    if (!cfg) {
        return unexpected{std::move(cfg.error())};
    }
    return std::move(cfg->label);
}

// An error if an image with a tag in r uses the layer manifest d: in one
// repository, the image and the building block share one manifest, which a
// delete would take from the image. Each tag is read, not the listing, which
// can be old. A push can still add an image after the check.
util::expected<void, std::string> check_unused(repo& r, const oci::digest& d) {
    auto tags = r.client.list_tags();
    if (!tags) {
        return unexpected{fmt::format("unable to list the tags of {}: {}",
                                      r.name, tags.error())};
    }
    for (const auto& text : *tags) {
        auto tag = oci::tag::parse(text);
        if (!tag) {
            continue;
        }
        auto m = r.client.get_manifest(oci::reference::tag(*tag));
        if (!m) {
            if (m.error().http_status == 404) {
                continue;
            }
            return unexpected{fmt::format("unable to read the tag {} of {}: {}",
                                          text, r.name, m.error())};
        }
        auto entries = oci_format::parse_image_index(m->body);
        if (!entries ||
            std::ranges::none_of(entries->layers, [&](const auto& e) {
                return e.manifest.digest == d;
            })) {
            continue;
        }
        auto label = label_of_image(r, *entries);
        return unexpected{fmt::format(
            "the image {} in {} uses the layer: delete the image first",
            label ? fmt::format("{}", *label)
                  : fmt::format("with the tag {}", text),
            r.name)};
    }
    return {};
}

const referrer_rule* rule_named(const std::vector<referrer_rule>& rules,
                                std::string_view name) {
    const auto it = std::ranges::find_if(
        rules, [name](const referrer_rule& r) { return r.name == name; });
    return it == rules.end() ? nullptr : &*it;
}

} // namespace

util::expected<written, std::string>
copy(const endpoint& from, const std::variant<label_query, exact_object>& what,
     const endpoint& to, const label_fields& relabel,
     const std::vector<referrer_rule>& rules, const transfer& t) {
    auto src = read_source(from, what);
    if (!src) {
        return unexpected{std::move(src.error())};
    }
    auto plan = plan_copy(*src, relabel);
    if (!plan) {
        return unexpected{std::move(plan.error())};
    }
    auto p = place(to, plan->object.label(), plan->top.digest);
    if (!p) {
        return unexpected{std::move(p.error())};
    }
    const bool same_registry = from.where.origin == to.where.origin;
    auto dst =
        open_repo(to, p->repository,
                  same_registry ? std::vector<oci::repository>{src->from.name}
                                : std::vector<oci::repository>{});
    if (!dst) {
        return unexpected{std::move(dst.error())};
    }
    writer w{std::move(*dst), t};
    if (auto r = w.check_tag(p->tag, plan->top.digest); !r) {
        return unexpected{std::move(r.error())};
    }
    if (auto r = to.objects.prepare(plan->object.label().name); !r) {
        return unexpected{std::move(r.error())};
    }
    auto bytes_of = [&plan](const oci::descriptor& d)
        -> util::expected<std::string, std::string> {
        if (auto b = known_bytes(d.digest)) {
            return std::move(*b);
        }
        if (auto it = plan->known.find(d.digest); it != plan->known.end()) {
            return it->second;
        }
        return unexpected{fmt::format("the copy has no bytes of {}", d.digest)};
    };
    auto blob =
        [&](const oci::descriptor& d) -> util::expected<void, std::string> {
        if (auto b = bytes_of(d)) {
            return w.put_bytes(d, *b);
        }
        return w.copy_blob(src->from, d);
    };
    if (auto r =
            w.write_object(plan->objects, plan->top, p->tag, blob, bytes_of);
        !r) {
        return unexpected{std::move(r.error())};
    }
    for (const auto& [subject, op] :
         referrer_subjects(src->loaded.object, src->digest, plan->changed)) {
        if (auto r = w.copy_referrers(src->from, subject, op, rules); !r) {
            return unexpected{std::move(r.error())};
        }
    }
    add_to_listing(to, plan->object, plan->top.digest, plan->objects, *p);
    return written{.repository = std::move(p->repository),
                   .tag = std::move(p->tag),
                   .digest = plan->top.digest};
}

util::expected<written, std::string>
push(store& s, const oci::digest& d, const endpoint& to,
     const std::vector<referrer_rule>& rules, const transfer& t) {
    auto loaded = s.load(d);
    if (!loaded) {
        return unexpected{std::move(loaded.error())};
    }
    return push_local(
        {.loaded = std::move(*loaded),
         .digest = d,
         .read = [&s](const oci::digest& b) { return s.read_blob(b); }},
        to, rules, t);
}

util::expected<written, std::string>
push_layout(const std::filesystem::path& dir, const endpoint& to,
            const std::vector<referrer_rule>& rules, const transfer& t) {
    auto src = read_layout(dir);
    if (!src) {
        return unexpected{std::move(src.error())};
    }
    return push_local(*src, to, rules, t);
}

util::expected<oci::digest, std::string>
pull(const endpoint& from, const std::variant<label_query, exact_object>& what,
     store& s, const transfer& t) {
    auto src = read_source(from, what);
    if (!src) {
        return unexpected{std::move(src.error())};
    }
    // the manifests and the configs, which add stores with the record
    std::vector<oci::blob> blobs;
    for (const auto& d : src->loaded.descriptors) {
        if (auto it = src->known.find(d.digest); it != src->known.end()) {
            blobs.push_back(oci::blob::make(it->second));
        } else if (auto b = known_bytes(d.digest)) {
            blobs.push_back(oci::blob::make(*b));
        }
    }
    // each file system image that the store does not have
    for (const auto& l : src->loaded.object.layers()) {
        const auto& d = *l.layer.store.digest;
        if (s.has_blob(d)) {
            continue;
        }
        if (t.should_abort && t.should_abort()) {
            return unexpected{std::string{"the transfer was stopped"}};
        }
        auto stored = s.put_download(
            d,
            [&](const std::filesystem::path& part)
                -> util::expected<void, std::string> {
                std::function<void(std::uint64_t, std::uint64_t)> progress;
                if (t.progress) {
                    progress = [&t, &d](std::uint64_t done,
                                        std::uint64_t total) {
                        t.progress({.what = transfer_progress::step::download,
                                    .blob = d,
                                    .done = done,
                                    .total = total});
                    };
                }
                auto r = src->from.client.get_blob_to_file(d, part, progress,
                                                           t.should_abort);
                if (!r) {
                    if (t.should_abort && t.should_abort()) {
                        return unexpected{
                            std::string{"the transfer was stopped"}};
                    }
                    return unexpected{fmt::format(
                        "unable to read the file system image {} of {}: {}", d,
                        src->from.name, r.error())};
                }
                return {};
            });
        if (!stored) {
            return unexpected{std::move(stored.error())};
        }
    }
    if (auto r = s.add(blobs, src->digest); !r) {
        return unexpected{std::move(r.error())};
    }
    return src->digest;
}

util::expected<removed, std::string>
remove(const endpoint& at,
       const std::variant<label_query, exact_object>& what) {
    auto loc = locate(at, what);
    if (!loc) {
        return unexpected{std::move(loc.error())};
    }
    auto r = open_repo(at, loc->repository);
    if (!r) {
        return unexpected{std::move(r.error())};
    }
    auto top = read_top(*r, loc->reference);
    if (!top) {
        return unexpected{std::move(top.error())};
    }
    const auto& d = top->descriptor.digest;
    if (const auto* q = std::get_if<label_query>(&what);
        q && q->layer != top->is_layer()) {
        return unexpected{fmt::format(
            "the listing of {} gives {} for '{}', which is not {}: the listing "
            "is not correct",
            at.where.name, d, q->text, q->layer ? "a layer" : "an image")};
    }
    if (top->is_layer()) {
        if (auto c = check_unused(*r, d); !c) {
            return unexpected{std::move(c.error())};
        }
    }
    if (auto e = r->client.delete_manifest(oci::reference::digest(d)); !e) {
        return unexpected{fmt::format("unable to delete {} from {}: {}", d,
                                      r->name, e.error())};
    }
    // the record of the object, also for an exact object: the listing is
    // told only of an object that it has
    auto record = loc->record;
    if (!record) {
        auto found = at.objects.find(record_query{.id = d});
        if (found && !found->empty()) {
            record = found->front();
        }
    }
    if (record) {
        if (auto e = at.objects.deleted(*record); !e) {
            spdlog::warn("the listing of {} was not updated: {}", at.where.name,
                         e.error());
        }
    }
    return removed{.repository = std::move(r->name), .digest = d};
}

util::expected<oci::descriptor, std::string>
attach(const endpoint& at,
       const std::variant<label_query, exact_object>& subject,
       std::string_view kind, const std::string& content,
       const std::vector<referrer_rule>& rules) {
    const auto* rule = rule_named(rules, kind);
    if (!rule) {
        return unexpected{fmt::format(
            "there is no rule for the kind of referrer '{}': uenv attaches "
            "only a kind that the site configures",
            kind)};
    }
    auto loc = locate(at, subject);
    if (!loc) {
        return unexpected{std::move(loc.error())};
    }
    auto r = open_repo(at, loc->repository);
    if (!r) {
        return unexpected{std::move(r.error())};
    }
    auto top = read_top(*r, loc->reference);
    if (!top) {
        return unexpected{std::move(top.error())};
    }
    const auto on =
        top->is_layer() ? referrer_subject::layer : referrer_subject::image;
    if (!rule->subjects.contains(on)) {
        return unexpected{
            fmt::format("a referrer of the kind '{}' can not be "
                        "attached to {}",
                        kind, top->is_layer() ? "a layer" : "an image")};
    }
    const auto blob = oci::blob::make(content);
    const oci::manifest m{.artifact_type = rule->artifact_type,
                          .layers = {blob.descriptor_of(rule->artifact_type)},
                          .subject = top->descriptor};
    const auto body = oci::serialize_manifest(m);
    const auto referrer = oci::blob::make(body).descriptor_of(
        std::string{oci::media_type_manifest});
    writer w{std::move(*r), {}};
    for (const auto& [d, bytes] :
         {std::pair{oci::empty_config_descriptor(),
                    std::string{oci::empty_config_body}},
          std::pair{blob.descriptor_of(rule->artifact_type), content}}) {
        if (auto e = w.put_bytes(d, bytes); !e) {
            return unexpected{std::move(e.error())};
        }
    }
    if (auto e = w.put_manifest(referrer, body); !e) {
        return unexpected{std::move(e.error())};
    }
    auto out = referrer;
    out.artifact_type = rule->artifact_type;
    return out;
}

} // namespace uenv::registry
