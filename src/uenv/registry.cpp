// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <ctime>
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
#include <oci/put_tag.h>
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

// The target of a url, with a namespace after its path.
util::expected<target, std::string>
make_target(std::string name, const util::url& url,
            const std::optional<oci::repository>& ns) {
    auto loc = oci::split_registry(url);
    std::optional<oci::repository> prefix;
    if (!loc.prefix.empty()) {
        auto p = oci::repository::parse(loc.prefix);
        if (!p) {
            return unexpected{
                fmt::format("the path of the registry '{}' is not a valid "
                            "repository name: {}",
                            name, p.error().message())};
        }
        prefix = std::move(*p);
    }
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
                  .origin = std::move(loc.base),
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
    if (auto* url = std::get_if<util::url>(&*selector)) {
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
    auto where = make_target(e.host.host_port(), e.host, std::nullopt);
    if (!where) {
        return unexpected{std::move(where.error())};
    }
    return address{.where = std::move(*where),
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

// a repository of an endpoint, with a client
struct repo {
    const endpoint* at;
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
    return repo{.at = &e, .name = std::move(r), .client = std::move(*c)};
}

bool aborted(const transfer& t) {
    return t.should_abort && t.should_abort();
}

const std::string stopped = "the copy was stopped";

// a function for the progress of a transfer of the blob d, or none
std::function<void(std::uint64_t, std::uint64_t)>
progress_of(const transfer& t, transfer_progress::step what,
            const oci::digest& d) {
    if (!t.progress) {
        return {};
    }
    return [&t, what, d](std::uint64_t done, std::uint64_t total) {
        t.progress({.what = what, .blob = d, .done = done, .total = total});
    };
}

// The bytes of the blob d of src, through a file in dir: the client checks
// them against d.
util::expected<std::string, std::string>
read_blob(repo& src, const oci::digest& d, const std::filesystem::path& dir,
          const transfer& t) {
    const auto file = dir / d.hex();
    if (auto r = src.client.get_blob_to_file(d, file, {}, t.should_abort); !r) {
        if (aborted(t)) {
            return unexpected{stopped};
        }
        return unexpected{fmt::format("unable to read the blob {} of {}: {}", d,
                                      src.name, r.error())};
    }
    auto bytes = util::read_file(file);
    std::error_code ec;
    std::filesystem::remove(file, ec);
    return bytes;
}

// Make sure that dst has the blob of the descriptor d. In order: dst has it; a
// mount from src, if the two are in the same registry; an upload of bytes, if
// they are given; a download from src and an upload.
util::expected<void, std::string>
ensure_blob(repo& dst, repo& src, bool same_registry, const oci::descriptor& d,
            const std::string* bytes, const std::filesystem::path& dir,
            const transfer& t) {
    if (aborted(t)) {
        return unexpected{stopped};
    }
    auto exists = dst.client.blob_exists(d.digest);
    if (!exists) {
        return unexpected{fmt::format("unable to find the blob {} in {}: {}",
                                      d.digest, dst.name, exists.error())};
    }
    if (*exists) {
        return {};
    }
    if (same_registry) {
        auto mounted = dst.client.mount_blob(d.digest, src.name);
        if (mounted && *mounted) {
            return {};
        }
        if (!mounted) {
            spdlog::debug("the mount of {} from {} to {} failed: {}", d.digest,
                          src.name, dst.name, mounted.error());
        }
    }
    if (bytes) {
        if (auto r = dst.client.put_blob_bytes(d.digest, *bytes); !r) {
            return unexpected{
                fmt::format("unable to write the blob {} to {}: {}", d.digest,
                            dst.name, r.error())};
        }
        return {};
    }
    const auto file = dir / d.digest.hex();
    auto down = src.client.get_blob_to_file(
        d.digest, file,
        progress_of(t, transfer_progress::step::download, d.digest),
        t.should_abort);
    if (!down) {
        if (aborted(t)) {
            return unexpected{stopped};
        }
        return unexpected{fmt::format("unable to read the blob {} of {}: {}",
                                      d.digest, src.name, down.error())};
    }
    auto up = dst.client.put_blob(
        d.digest, file,
        progress_of(t, transfer_progress::step::upload, d.digest));
    std::error_code ec;
    std::filesystem::remove(file, ec);
    if (!up) {
        return unexpected{fmt::format("unable to write the blob {} to {}: {}",
                                      d.digest, dst.name, up.error())};
    }
    return {};
}

bool is_manifest(const oci::descriptor& d) {
    return d.media_type == oci::media_type_manifest ||
           d.media_type == oci::media_type_index;
}

// Copy the referrers of the subject from src to dst that travel with op. A
// referrer is a manifest: its blobs are written first.
util::expected<void, std::string>
copy_referrers(repo& src, repo& dst, bool same_registry,
               const oci::digest& subject, referrer_op op,
               const std::vector<referrer_rule>& rules,
               const std::filesystem::path& dir, const transfer& t) {
    auto list = src.client.referrers(subject);
    if (!list) {
        return unexpected{fmt::format("unable to list the referrers of {} in "
                                      "{}: {}",
                                      subject, src.name, list.error())};
    }
    for (const auto& r : *list) {
        if (!travels(rules, r.artifact_type, op)) {
            continue;
        }
        if (r.media_type != oci::media_type_manifest) {
            spdlog::warn("the referrer {} of {} is not an image manifest, and "
                         "is not copied",
                         r.digest, subject);
            continue;
        }
        auto m = src.client.get_manifest(oci::reference::digest(r.digest));
        if (!m) {
            return unexpected{fmt::format("unable to read the referrer {} of "
                                          "{}: {}",
                                          r.digest, subject, m.error())};
        }
        auto parsed = oci::parse_manifest(m->body);
        if (!parsed) {
            return unexpected{fmt::format("the referrer {} of {}: {}", r.digest,
                                          subject, parsed.error())};
        }
        std::vector<oci::descriptor> blobs{parsed->config};
        blobs.insert(blobs.end(), parsed->layers.begin(), parsed->layers.end());
        for (const auto& b : blobs) {
            if (auto e =
                    ensure_blob(dst, src, same_registry, b, nullptr, dir, t);
                !e) {
                return e;
            }
        }
        if (auto e = dst.client.put_manifest(oci::reference::digest(r.digest),
                                             m->body, oci::media_type_manifest);
            !e) {
            return unexpected{fmt::format("unable to write the referrer {} to "
                                          "{}: {}",
                                          r.digest, dst.name, e.error())};
        }
    }
    return {};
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

std::string text_of(const oci::blob& b) {
    const auto bytes = b.bytes();
    return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

uenv_date now_utc() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    return uenv_date{tm};
}

// The object of a copy, as it was read from the source.
struct source_object {
    repo client;
    oci::digest digest;
    // the manifests, and each blob that the copy has in memory, by digest
    std::map<std::string, std::string> known;
    oci_format::loaded_object loaded;
};

// Find and read the object, and check it: each object against its digest,
// and the object against the label that found it.
util::expected<source_object, std::string>
read_source(const endpoint& from,
            const std::variant<label_query, exact_object>& what,
            const std::filesystem::path& dir, const transfer& t) {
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
    std::map<std::string, std::string> known{
        {digest.string(), std::move(top->body)}};
    if (auto entries =
            oci_format::parse_image_index(known.at(digest.string()))) {
        std::vector<oci::digest> manifests{entries->wrapper.digest};
        for (const auto& e : entries->layers) {
            manifests.push_back(e.manifest.digest);
        }
        for (const auto& d : manifests) {
            if (known.contains(d.string())) {
                continue;
            }
            auto m = src->client.get_manifest(oci::reference::digest(d));
            if (!m) {
                return unexpected{
                    fmt::format("unable to read the manifest {} of {}: {}", d,
                                digest, m.error())};
            }
            known.emplace(d.string(), std::move(m->body));
        }
    }
    auto loaded = oci_format::load_object(
        digest,
        [&](const oci::digest& d) -> util::expected<std::string, std::string> {
            if (auto it = known.find(d.string()); it != known.end()) {
                return it->second;
            }
            return read_blob(*src, d, dir, t);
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
    return source_object{.client = std::move(*src),
                         .digest = digest,
                         .known = std::move(known),
                         .loaded = std::move(*loaded)};
}

// What a copy writes: the object, its digest, and the descriptor of each of
// its objects, the index or the layer manifest first. changed: it is a new
// image.
struct copy_plan {
    image_or_layer object;
    oci::digest digest;
    std::vector<oci::descriptor> objects;
    bool changed = false;
};

// The plan of a copy of src with the fields of relabel. The bytes of the new
// objects are added to src.known.
util::expected<copy_plan, std::string> plan_copy(source_object& src,
                                                 const label_fields& relabel) {
    const auto& object = src.loaded.object;
    const auto empty = oci::empty_config_descriptor();
    src.known.emplace(empty.digest.string(),
                      std::string{oci::empty_config_body});
    copy_plan same{.object = object,
                   .digest = src.digest,
                   .objects = src.loaded.descriptors};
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
    // the old image has objects that are not objects of a layer: the index,
    // the wrapper manifest and the image config. The new image has its own.
    const auto& index = src.known.at(src.digest.string());
    const auto entries = oci_format::parse_image_index(index).value();
    const auto wrapper = oci_format::parse_wrapper_manifest(
                             src.known.at(entries.wrapper.digest.string()))
                             .value();
    copy_plan plan{.object = *relabeled,
                   .digest = made->index.digest(),
                   .objects = src.loaded.descriptors,
                   .changed = true};
    std::erase_if(plan.objects, [&](const oci::descriptor& d) {
        return d.digest == src.digest || d.digest == entries.wrapper.digest ||
               d.digest == wrapper.config.digest;
    });
    plan.objects.insert(
        plan.objects.begin(),
        made->index.descriptor_of(std::string{oci::media_type_index}));
    plan.objects.push_back(
        made->wrapper.descriptor_of(std::string{oci::media_type_manifest}));
    plan.objects.push_back(made->config.descriptor_of(
        std::string{oci_format::media_type_image_config}));
    for (const auto* b : {&made->index, &made->wrapper, &made->config}) {
        src.known.insert_or_assign(b->digest().string(), text_of(*b));
    }
    return plan;
}

// Write the objects of the plan to dst: the blobs, then the manifests, then
// the tag of the object, which put_tag writes and checks.
util::expected<void, std::string>
write_plan(repo& dst, source_object& src, bool same_registry,
           const copy_plan& plan, const oci::tag& tag,
           const std::filesystem::path& dir, const transfer& t) {
    for (const auto& d : plan.objects) {
        if (is_manifest(d)) {
            continue;
        }
        const auto it = src.known.find(d.digest.string());
        if (auto r = ensure_blob(dst, src.client, same_registry, d,
                                 it == src.known.end() ? nullptr : &it->second,
                                 dir, t);
            !r) {
            return r;
        }
    }
    for (const auto& d : plan.objects) {
        if (!is_manifest(d) || d.digest == plan.digest) {
            continue;
        }
        if (auto r = dst.client.put_manifest(oci::reference::digest(d.digest),
                                             src.known.at(d.digest.string()),
                                             d.media_type);
            !r) {
            return unexpected{fmt::format("unable to write the manifest {} to "
                                          "{}: {}",
                                          d.digest, dst.name, r.error())};
        }
    }
    auto state =
        oci::put_tag(dst.client, tag, src.known.at(plan.digest.string()),
                     plan.objects.front().media_type);
    if (!state) {
        return unexpected{fmt::format("unable to write the tag {} to {}: {}",
                                      tag, dst.name, state.error())};
    }
    if (*state == oci::tag_state::gone) {
        return unexpected{fmt::format("the tag {} in {} was deleted by a "
                                      "different client during the copy",
                                      tag, dst.name)};
    }
    if (*state == oci::tag_state::unlisted) {
        spdlog::warn("the registry {} has the tag {} in {}, but does not list "
                     "it",
                     dst.at->where.name, tag, dst.name);
    }
    return {};
}

} // namespace

util::expected<copied, std::string>
copy(const endpoint& from, const std::variant<label_query, exact_object>& what,
     const endpoint& to, const label_fields& relabel,
     const std::vector<referrer_rule>& rules, const transfer& t) {
    auto dir = util::make_temp_dir();
    if (!dir) {
        return unexpected{std::move(dir.error())};
    }
    auto src = read_source(from, what, *dir, t);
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
    auto tag = oci_format::make_tag(label, plan->digest);
    if (!tag) {
        return unexpected{std::move(tag.error())};
    }
    const bool same_registry = from.where.origin == to.where.origin;
    auto dst = open_repo(to, *dst_name,
                         same_registry ? std::optional{src->client.name}
                                       : std::nullopt);
    if (!dst) {
        return unexpected{std::move(dst.error())};
    }
    if (auto current = dst->client.get_manifest(oci::reference::tag(*tag))) {
        if (current->digest != plan->digest) {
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
    if (auto r = write_plan(*dst, *src, same_registry, *plan, *tag, *dir, t);
        !r) {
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
        if (auto r = copy_referrers(src->client, *dst, same_registry, subject,
                                    op, rules, *dir, t);
            !r) {
            return unexpected{std::move(r.error())};
        }
    }

    // the listing
    auto record = object_record_of(plan->object, plan->digest);
    for (const auto& d : plan->objects) {
        record.size += d.size;
    }
    record.time = now_utc();
    record.repository = dst_name->string();
    record.tag = tag->string();
    if (auto r = to.objects.added(record); !r) {
        spdlog::warn("the listing of {} was not updated: {}", to.where.name,
                     r.error());
    }
    return copied{.repository = std::move(*dst_name),
                  .tag = std::move(*tag),
                  .digest = plan->digest};
}

} // namespace uenv::registry
