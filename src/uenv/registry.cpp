// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <filesystem>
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

// A repository, and a client of it.
struct repo {
    oci::repository name;
    oci::client client;
};

// A client of the repository r of e. pull_scope is a repository of the same
// registry that a cross-repository mount reads from: the tokens of the client
// must have the scope, so it is given before the first request.
util::expected<repo, std::string>
open_repo(const endpoint& e, oci::repository r,
          const std::optional<oci::repository>& pull_scope) {
    auto c = oci::client::create(e.where.origin, r, e.credentials);
    if (!c) {
        return unexpected{
            fmt::format("unable to connect to the registry {}: {}",
                        e.where.name, c.error())};
    }
    if (pull_scope) {
        c->add_pull_scope(*pull_scope);
    }
    return repo{.name = std::move(r), .client = std::move(*c)};
}

bool is_manifest(const oci::descriptor& d) {
    return d.media_type == oci::media_type_manifest ||
           d.media_type == oci::media_type_index;
}

// the repository of an object, and the tag or the digest that gives it
struct located {
    oci::repository repository;
    oci::reference reference;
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
    return located{.repository = std::move(*r),
                   .reference = oci::reference::digest(rec->digest)};
}

// The object of a copy, as it was read from the source.
struct source_object {
    repo from;
    oci::digest digest;
    // the bytes of each manifest and config that was read, by digest
    std::map<oci::digest, std::string> known;
    oci_format::loaded_object loaded;
};

// Find and read the object, and check it: each object against its digest,
// and the object against the label that found it.
util::expected<source_object, std::string>
read_source(const endpoint& from,
            const std::variant<label_query, exact_object>& what) {
    auto loc = locate(from, what);
    if (!loc) {
        return unexpected{std::move(loc.error())};
    }
    auto src = open_repo(from, loc->repository, std::nullopt);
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
    if (!object.is_layer()) {
        same.known.emplace(oci::empty_config_descriptor().digest,
                           std::string{oci::empty_config_body});
    }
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
    for (const auto* b :
         {&made->index, &made->wrapper, &made->config, &made->empty}) {
        plan.known.insert_or_assign(b->digest(), std::string{b->text()});
    }
    return plan;
}

// Writes the objects of a copy from the repository from to the repository to.
// A blob that to has is not written. A blob of the same registry is linked
// with a cross-repository mount; else it is downloaded to a file in dir, and
// uploaded.
class copier {
  public:
    copier(repo from, repo to, bool same_registry, std::filesystem::path dir,
           transfer t)
        : from_(std::move(from)), to_(std::move(to)),
          same_registry_(same_registry), dir_(std::move(dir)),
          t_(std::move(t)) {
    }

    // The objects of the plan: the blobs, then the manifests, then the tag,
    // which put_tag writes and checks.
    util::expected<void, std::string> write(const copy_plan& plan,
                                            const oci::tag& tag) {
        for (const auto& d : plan.objects) {
            if (is_manifest(d)) {
                continue;
            }
            const auto it = plan.known.find(d.digest);
            auto r =
                it == plan.known.end() ? copy_blob(d) : put_blob(d, it->second);
            if (!r) {
                return r;
            }
        }
        for (const auto& d : plan.objects) {
            if (!is_manifest(d) || d.digest == plan.top.digest) {
                continue;
            }
            if (auto r = put_manifest(d, plan.known.at(d.digest)); !r) {
                return r;
            }
        }
        auto state = to_.client.put_tag(tag, plan.known.at(plan.top.digest),
                                        plan.top.media_type);
        if (!state) {
            return unexpected{
                fmt::format("unable to write the tag {} to {}: {}", tag,
                            to_.name, state.error())};
        }
        if (*state == oci::tag_state::gone) {
            return unexpected{fmt::format("the tag {} in {} was deleted by a "
                                          "different client during the copy",
                                          tag, to_.name)};
        }
        if (*state == oci::tag_state::unlisted) {
            spdlog::warn("the registry has the tag {} in {}, but does not list "
                         "it",
                         tag, to_.name);
        }
        return {};
    }

    // Copy each referrer of the subject that travels with op. A referrer is a
    // manifest: its blobs are written first.
    util::expected<void, std::string>
    copy_referrers(const oci::digest& subject, referrer_op op,
                   const std::vector<referrer_rule>& rules) {
        auto list = from_.client.referrers(subject);
        if (!list) {
            return unexpected{fmt::format("unable to list the referrers of {} "
                                          "in {}: {}",
                                          subject, from_.name, list.error())};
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
            auto m =
                from_.client.get_manifest(oci::reference::digest(r.digest));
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
                if (auto e = copy_blob(b); !e) {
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

    util::expected<void, std::string> stopped() const {
        return unexpected{std::string{"the copy was stopped"}};
    }

    // to has the blob d, or not
    util::expected<bool, std::string> has(const oci::descriptor& d) {
        auto exists = to_.client.blob_exists(d.digest);
        if (!exists) {
            return unexpected{
                fmt::format("unable to find the blob {} in {}: {}", d.digest,
                            to_.name, exists.error())};
        }
        return *exists;
    }

    // Write the blob d of from to to: a mount, if the two are in the same
    // registry, else a download and an upload.
    util::expected<void, std::string> copy_blob(const oci::descriptor& d) {
        if (aborted()) {
            return stopped();
        }
        auto exists = has(d);
        if (!exists) {
            return unexpected{std::move(exists.error())};
        }
        if (*exists) {
            return {};
        }
        if (same_registry_) {
            auto mounted = to_.client.mount_blob(d.digest, from_.name);
            if (mounted && *mounted) {
                return {};
            }
            if (!mounted) {
                spdlog::debug("the mount of {} from {} to {} failed: {}",
                              d.digest, from_.name, to_.name, mounted.error());
            }
        }
        const auto file = dir_ / d.digest.hex();
        auto down = from_.client.get_blob_to_file(
            d.digest, file, progress(transfer_progress::step::download, d),
            t_.should_abort);
        if (!down) {
            if (aborted()) {
                return stopped();
            }
            return unexpected{
                fmt::format("unable to read the blob {} of {}: {}", d.digest,
                            from_.name, down.error())};
        }
        auto up = to_.client.put_blob(
            d.digest, file, progress(transfer_progress::step::upload, d));
        std::error_code ec;
        std::filesystem::remove(file, ec);
        if (!up) {
            return unexpected{
                fmt::format("unable to write the blob {} to {}: {}", d.digest,
                            to_.name, up.error())};
        }
        return {};
    }

    // Write the bytes of the blob d to to.
    util::expected<void, std::string> put_blob(const oci::descriptor& d,
                                               const std::string& bytes) {
        if (aborted()) {
            return stopped();
        }
        auto exists = has(d);
        if (!exists) {
            return unexpected{std::move(exists.error())};
        }
        if (*exists) {
            return {};
        }
        if (auto r = to_.client.put_blob_bytes(d.digest, bytes); !r) {
            return unexpected{
                fmt::format("unable to write the blob {} to {}: {}", d.digest,
                            to_.name, r.error())};
        }
        return {};
    }

    // Write the manifest d, with the bytes body, to to, by its digest.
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

    repo from_;
    repo to_;
    bool same_registry_;
    std::filesystem::path dir_;
    transfer t_;
};

} // namespace

util::expected<copied, std::string>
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

    // the repository and the tag
    const auto& label = plan->object.label();
    auto dst_name = to.where.repository(label.name);
    if (!dst_name) {
        return unexpected{fmt::format("the name {} can not be a repository "
                                      "name: {}",
                                      label.name, dst_name.error().message())};
    }
    auto tag = oci_format::make_tag(label, plan->top.digest);
    if (!tag) {
        return unexpected{std::move(tag.error())};
    }
    const bool same_registry = from.where.origin == to.where.origin;
    auto dst =
        open_repo(to, *dst_name,
                  same_registry ? std::optional{src->from.name} : std::nullopt);
    if (!dst) {
        return unexpected{std::move(dst.error())};
    }
    if (auto current = dst->client.get_manifest(oci::reference::tag(*tag))) {
        if (current->digest != plan->top.digest) {
            return unexpected{fmt::format(
                "the tag {} in {} points at {}: uenv does not change a tag",
                *tag, *dst_name, current->digest)};
        }
    } else if (current.error().http_status != 404) {
        return unexpected{fmt::format("unable to read the tag {} in {}: {}",
                                      *tag, *dst_name, current.error())};
    }
    if (auto r = to.objects.prepare(label.name); !r) {
        return unexpected{std::move(r.error())};
    }
    auto dir = util::make_temp_dir();
    if (!dir) {
        return unexpected{std::move(dir.error())};
    }
    copier c{std::move(src->from), std::move(*dst), same_registry,
             std::move(*dir), t};
    if (auto r = c.write(*plan, *tag); !r) {
        return unexpected{std::move(r.error())};
    }

    // the referrers: of the object, if it is the same, and of its layers
    const auto& object = src->loaded.object;
    std::vector<std::pair<oci::digest, referrer_op>> subjects;
    if (!plan->changed) {
        subjects.emplace_back(src->digest, referrer_op::copy);
    }
    if (!object.is_layer()) {
        const auto op =
            plan->changed ? referrer_op::compose : referrer_op::copy;
        for (const auto& l : object.layers()) {
            const auto d = *l.layer.digest();
            if (std::ranges::none_of(
                    subjects, [&](const auto& s) { return s.first == d; })) {
                subjects.emplace_back(d, op);
            }
        }
    }
    for (const auto& [subject, op] : subjects) {
        if (auto r = c.copy_referrers(subject, op, rules); !r) {
            return unexpected{std::move(r.error())};
        }
    }

    // the listing
    auto record = object_record_of(plan->object, plan->top.digest);
    for (const auto& d : plan->objects) {
        record.size += d.size;
    }
    record.time = uenv_date::now();
    record.repository = dst_name->string();
    record.tag = tag->string();
    if (auto r = to.objects.added(record); !r) {
        spdlog::warn("the listing of {} was not updated: {}", to.where.name,
                     r.error());
    }
    return copied{.repository = std::move(*dst_name),
                  .tag = std::move(*tag),
                  .digest = plan->top.digest};
}

} // namespace uenv::registry
