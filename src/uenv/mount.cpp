#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>

#include <uenv/mount.h>
#include <util/expected.h>
#include <util/fs.h>

namespace uenv {

namespace {
// The canonical form for every --sqfs, --tmpfs and --bind-mount path:
//   - absolute: a relative path is resolved against the working directory;
//   - symlinks are replaced by their targets, as far along the path as it
//     exists on disk. From the first component that does not exist, the
//     rest is kept as written;
//   - no "." or ".." components, and no trailing separator.
//
// For example, when
//   - the working directory is /home/bob;
//   - /scratch is a symlink to /mnt/scratch;
//   - /mnt/scratch/new and /home/bob/missing do not exist;
// the canonical forms are
//   ./data/         ->  /home/bob/data
//   /scratch/new/x  ->  /mnt/scratch/new/x
//   ./missing/../b  ->  /home/bob/b
//
// The code below finds duplicates, nesting and the mount order by comparing
// paths as they are spelled, so every path has to be in this form first.
util::expected<std::filesystem::path, std::string>
canonical_path(const std::filesystem::path& p) {
    namespace fs = std::filesystem;
    std::error_code ec;
    // weakly_canonical alone leaves a relative path relative when its first
    // component does not exist. The two errors are checked separately: an
    // empty path is an error of absolute, and the second call resets ec.
    const auto absolute = fs::absolute(p, ec);
    if (ec) {
        return util::unexpected{ec.message()};
    }
    auto result = fs::weakly_canonical(absolute, ec);
    if (ec) {
        return util::unexpected{ec.message()};
    }
    // weakly_canonical keeps a trailing separator when the end of the path
    // does not exist: drop it, so that "/a/missing/" is "/a/missing"
    if (!result.has_filename() && result != result.root_path()) {
        result = result.parent_path();
    }
    return result;
}

// The path `text` as an absolute path without "." or ".." components or a
// trailing separator, worked out from the text alone: nothing is looked up on
// disk, so no symlink is followed. In /home/bob:
//   ./a/../b/  ->  /home/bob/b
util::expected<std::filesystem::path, std::string>
lexical_path(const std::string& text) {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto result = fs::absolute(fs::path(text), ec).lexically_normal();
    if (ec) {
        return util::unexpected{ec.message()};
    }
    if (!result.has_filename() && result != result.root_path()) {
        result = result.parent_path();
    }
    return result;
}

// true if `inner` is a path below `outer`: /a/b is below /a, and /a is not
// below /a
bool is_below(const std::filesystem::path& inner,
              const std::filesystem::path& outer) {
    return inner != outer && util::is_child(inner, outer);
}

// One destination of a request: the mount point of a --sqfs or a --tmpfs, or
// the destination of a --bind-mount.
struct requested_destination {
    // as it is written in the request
    std::string text;
    // The path that decides which other destinations this one is written
    // below: lexical_path(text), in which no symlink is followed.
    //
    // There is one exception. Removing a ".." from the text names another
    // directory when the ".." comes after a symlink: if /a/link is a symlink
    // to /b/sub, then /a/link/.. is /b, and not /a. The text then says
    // nothing about where the destination is, and this is on_host.
    std::filesystem::path lexical;
    // canonical_path(text): symlinks are followed on the host
    std::filesystem::path on_host;
};

util::expected<requested_destination, std::string>
read_destination(const std::string& text) {
    auto lexical = lexical_path(text);
    if (!lexical) {
        return util::unexpected{lexical.error()};
    }
    auto on_host = canonical_path(text);
    if (!on_host) {
        return util::unexpected{on_host.error()};
    }
    // the text can only be used if it names the same directory with its ".."
    // components removed as it does with them resolved on the host
    const auto same_directory = canonical_path(lexical.value());
    if (!same_directory || same_directory.value() != on_host.value()) {
        lexical = on_host;
    }
    return requested_destination{.text = text,
                                 .lexical = std::move(lexical.value()),
                                 .on_host = std::move(on_host.value())};
}

// An item of a list, with the items of the list that enclose it.
template <typename T> struct nested {
    T item;
    // Of the other items that this item is below: the outermost one, and the
    // closest one. Both are empty when the item is below none, and both are
    // the same item when it is below one.
    std::optional<T> outermost;
    std::optional<T> closest;
};

// Sort `items` by path, and find the items that enclose each one. `path_of`
// gives the path of an item. With items on /a/b/c, /z, /a and /a/b the result
// is
//   item     outermost  closest
//   /a       none       none
//   /a/b     /a         /a
//   /a/b/c   /a         /a/b
//   /z       none       none
//
// Paths are compared one component at a time, so the sort puts a path before
// everything that is below it, with nothing else in between: /a, /a/b,
// /a/b/c, /a-b ('-' sorts before '/', but "a" sorts before "a-b"). One pass
// over the sorted items is therefore enough. `open` holds the items that
// enclose the current item, outermost first. An item that the current item
// is not below is dropped from it, because it encloses no later item either.
template <typename T, typename PathOf>
std::vector<nested<T>> sort_and_nest(std::vector<T> items, PathOf path_of) {
    std::ranges::stable_sort(items, {}, path_of);

    std::vector<nested<T>> result;
    std::vector<T> open;
    for (const auto& item : items) {
        while (!open.empty() && !is_below(std::invoke(path_of, item),
                                          std::invoke(path_of, open.back()))) {
            open.pop_back();
        }
        nested<T> n{.item = item, .outermost = {}, .closest = {}};
        if (!open.empty()) {
            n.outermost = open.front();
            n.closest = open.back();
        }
        result.push_back(std::move(n));
        open.push_back(item);
    }
    return result;
}

// The directory that the destination `d` will be mounted on, in canonical
// form. `outermost` is the outermost of the other destinations of the request
// that d is written below, if there is one.
//
// A destination inside another destination is a path in the file system that
// the outer mount provides, not a path on the host, so the host's symlinks
// must not be followed inside the outer mount. For example, when /x/data is a
// symlink to /elsewhere/data on the host:
//   --bind-mount=/src:/x/data              ->  /elsewhere/data
//   --tmpfs=/x --bind-mount=/src:/x/data   ->  /x/data
// In the second line "data" names a directory in the new tmpfs. The host's
// symlink is hidden below the tmpfs, and plays no part.
//
// The rule: what was written decides.
//   - A destination that was written below other destinations is resolved on
//     the host as far as the outermost of them, and the rest is kept as
//     written. With --tmpfs=/x, /x/data/sub is on_host(/x) + data/sub.
//   - Every other destination is resolved on the host.
//
// The rule does not see nesting that only shows once symlinks are resolved.
// When /s is a symlink to /mnt/s, --tmpfs=/s and --tmpfs=/mnt/s/sub are not
// written one below the other, so /mnt/s/sub is resolved on the host. It is
// still recognised as inside /mnt/s afterwards, and is only wrong if
// /mnt/s/sub is itself a symlink on the host.
std::filesystem::path
resolve_destination(const requested_destination& d,
                    const std::optional<requested_destination>& outermost) {
    if (!outermost) {
        return d.on_host;
    }
    return outermost->on_host /
           d.lexical.lexically_relative(outermost->lexical);
}

// The directory that every destination of a request will be mounted on
// (resolve_destination), looked up by the text that the destination was
// written as.
using destination_table = std::map<std::string, std::filesystem::path>;

util::expected<destination_table, std::string>
resolve_destinations(const mount_request& request) {
    std::vector<std::string> texts;
    for (const auto& d : request.sqfs) {
        texts.push_back(d.mount_path);
    }
    for (const auto& d : request.bind_mounts) {
        texts.push_back(d.dst);
    }
    for (const auto& d : request.tmpfs) {
        texts.push_back(d.mount);
    }

    std::vector<requested_destination> all;
    for (const auto& text : texts) {
        auto d = read_destination(text);
        if (!d) {
            return util::unexpected{
                fmt::format("invalid mount point {} ({})", text, d.error())};
        }
        all.push_back(std::move(d.value()));
    }

    destination_table table;
    for (const auto& n :
         sort_and_nest(std::move(all), &requested_destination::lexical)) {
        table.emplace(n.item.text, resolve_destination(n.item, n.outermost));
    }
    return table;
}

// Turn one --sqfs entry, as it was written, into a mount_pair: the image path
// in canonical form and checked, with `mount` as the mount point (from
// resolve_destinations).
//
// The image is checked by opening it: it must be a regular file that the
// caller can read, and start with the squashfs magic number. This check is
// here to give a clear error early. It is not what makes the mount safe,
// because the file at that path can be replaced before a backend opens it.
// The backends check again, on the descriptor that they go on to mount
// (open_squashfs).
//
// This must run with the credentials of the calling user. As root, it would
// tell a user whether any path exists, what type of file it is, and whether
// it starts with "hsqs". Both privileged callers of the kernel backend (the
// setuid helper and the Slurm plugin) call it before they elevate: keep it
// there.
util::expected<mount_pair, std::string>
make_mount_pair(const mount_description& d,
                const std::filesystem::path& mount) {
    const auto sqfs = canonical_path(d.sqfs_path);
    if (!sqfs) {
        return util::unexpected{
            fmt::format("invalid squashfs {} ({})", d.sqfs_path, sqfs.error())};
    }

    // Open the image and check it on the descriptor, which is then closed:
    // the backends open the image again when they mount it. Give the reason
    // for a failure: "unable to read" on its own sends users looking for a
    // corrupt image when they have no permission to read it.
    if (auto fd = open_squashfs(sqfs.value()); !fd) {
        return util::unexpected{fmt::format("unable to read squashfs {} ({})",
                                            sqfs->string(), fd.error())};
    }

    return mount_pair{.sqfs = sqfs.value(), .mount = mount};
}

// Turn one --bind-mount entry, as it was written, into a bindmount_pair: the
// source in canonical form, with `dst` as the destination (from
// resolve_destinations).
util::expected<bindmount_pair, std::string>
make_bindmount_pair(const bindmount_description& d,
                    const std::filesystem::path& dst) {
    auto src = canonical_path(d.src);
    if (!src) {
        return util::unexpected{fmt::format("invalid bind-mount source {} ({})",
                                            d.src, src.error())};
    }
    return bindmount_pair{.src = std::move(src.value()), .dst = dst};
}

// The size of a --tmpfs in a plan, from the size that was written.
//   no size, 0            ->  none: the default size of the kernel
//   1 to max_tmpfs_size   ->  that size
//   larger                ->  an error
// No value is passed on that the kernel reads as "no limit": that is 0, and a
// size so large that it wraps to 0 when the kernel rounds it up to a page.
util::expected<std::optional<std::uint64_t>, std::string>
tmpfs_size(const tmpfs_description& d) {
    if (!d.size || d.size.value() == 0) {
        return std::nullopt;
    }
    if (d.size.value() > max_tmpfs_size) {
        return util::unexpected{
            fmt::format("invalid --tmpfs size {} for {}: the maximum is {}",
                        d.size.value(), d.mount, max_tmpfs_size)};
    }
    return d.size;
}

// the entries of `plan` that are a T (a mount_pair, for example), in the
// order to mount them
template <typename T> std::vector<T> entries_of(const mount_plan& plan) {
    std::vector<T> result;
    for (const auto& step : plan.steps()) {
        if (std::holds_alternative<T>(step.entry)) {
            result.push_back(std::get<T>(step.entry));
        }
    }
    return result;
}
} // namespace

mount_kind kind_of(const mount_entry& entry) {
    struct kind {
        mount_kind operator()(const mount_pair&) const {
            return mount_kind::sqfs;
        }
        mount_kind operator()(const bindmount_pair&) const {
            return mount_kind::bind_mount;
        }
        mount_kind operator()(const tmpfs_mount&) const {
            return mount_kind::tmpfs;
        }
    };
    return std::visit(kind{}, entry);
}

const std::filesystem::path& destination_of(const mount_entry& entry) {
    struct destination {
        const std::filesystem::path& operator()(const mount_pair& m) const {
            return m.mount;
        }
        const std::filesystem::path& operator()(const bindmount_pair& b) const {
            return b.dst;
        }
        const std::filesystem::path& operator()(const tmpfs_mount& t) const {
            return t.mount;
        }
    };
    return std::visit(destination{}, entry);
}

// Sorting by destination is all that the order needs. A mount has to come
// after the mount that its mount point is inside, and the sort puts /a before
// /a/b (sort_and_nest).
//
// Sources have no effect on the order. --bind-mount=/a/src:/b does not have
// to wait for a mount on /a, because every image and bind source is taken
// from the host before anything is mounted (capture_sources in
// mount_rootless.cpp, open_images in mount_kernel.cpp).
//
// The provider of an entry is the closest of the entries that enclose it.
// With entries on /a, /a/b, /a/b/c and /z:
//   /a/b/c  ->  the entry on /a/b
//   /a/b    ->  the entry on /a
//   /a, /z  ->  none: the mount point is a directory on the host
util::expected<mount_plan, std::string>
impl::plan_from_entries(std::vector<mount_entry> entries) {
    const auto sorted = sort_and_nest(std::move(entries), destination_of);

    const auto duplicate = std::ranges::adjacent_find(
        sorted, {}, [](const auto& n) -> const std::filesystem::path& {
            return destination_of(n.item);
        });
    if (duplicate != sorted.end()) {
        return util::unexpected{
            fmt::format("the destination {} is used by more than one --sqfs/"
                        "--bind-mount/--tmpfs",
                        destination_of(duplicate->item).string())};
    }

    mount_plan plan;
    for (const auto& n : sorted) {
        plan.steps_.push_back({.entry = n.item, .provider = n.closest});
    }
    return plan;
}

mount_list mount_plan::images() const {
    return entries_of<mount_pair>(*this);
}

//
// A step of mount_plan::create that the unit tests call directly. The tests
// declare it: it is not part of the interface in mount.h.
//
namespace impl {

// Check everything in `plan` that can be checked on disk before anything is
// mounted. The error is the first check that fails.
//
// Every --bind-mount source must be an existing directory. What is checked
// for a mount point depends on where it is:
//   on the host                  it must be an existing directory
//   inside a --tmpfs or --sqfs   nothing: it can not be seen until that mount
//                                is made. A backend creates a missing mount
//                                point in a tmpfs, and nowhere else.
//   inside a --bind-mount        it must be an existing directory below the
//                                source of the bind
//
// An example of the last case: --bind-mount=/store:/env --tmpfs=/env/tmp.
// Once /store is bound on /env, the path /env/tmp is the directory
// /store/tmp, so /store/tmp is what is checked. It is never created, because
// that would make a directory in /store on the host.
util::expected<void, std::string> check_mount_points(const mount_plan& plan) {
    // a mount point on the host
    for (const auto& step : plan.steps()) {
        if (step.provider) {
            continue;
        }
        const auto& path = destination_of(step.entry);
        if (auto r = util::check_dir(path); !r) {
            return util::unexpected{
                fmt::format("the mount point {} {}", path.string(), r.error())};
        }
    }

    // a bind-mount source is always the host's directory, also when it is
    // inside another destination
    for (const auto& b : entries_of<bindmount_pair>(plan)) {
        if (auto r = util::check_dir(b.src); !r) {
            return util::unexpected{fmt::format("the bind-mount source {} {}",
                                                b.src.string(), r.error())};
        }
    }

    // a mount point inside a --bind-mount
    for (const auto& step : plan.steps()) {
        if (!step.provider ||
            !std::holds_alternative<bindmount_pair>(step.provider.value())) {
            continue;
        }
        const auto& b = std::get<bindmount_pair>(step.provider.value());
        const auto& path = destination_of(step.entry);
        const auto host = b.src / path.lexically_relative(b.dst);
        if (auto r = util::check_dir(host); !r) {
            return util::unexpected{
                fmt::format("the mount point {} is inside the "
                            "--bind-mount {}:{}, where {} {}",
                            path.string(), b.src.string(), b.dst.string(),
                            host.string(), r.error())};
        }
    }
    return {};
}

} // namespace impl

util::expected<mount_plan, std::string>
mount_plan::create(const mount_request& request) {
    // where each entry will be mounted, which depends on the other entries
    const auto destinations = resolve_destinations(request);
    if (!destinations) {
        return util::unexpected{destinations.error()};
    }

    std::vector<mount_entry> entries;
    for (const auto& d : request.sqfs) {
        auto m = make_mount_pair(d, destinations->at(d.mount_path));
        if (!m) {
            return util::unexpected{
                fmt::format("invalid squashfs mount {}:{} - {}", d.sqfs_path,
                            d.mount_path, m.error())};
        }
        entries.push_back(std::move(m.value()));
    }
    for (const auto& d : request.bind_mounts) {
        auto b = make_bindmount_pair(d, destinations->at(d.dst));
        if (!b) {
            return util::unexpected{b.error()};
        }
        entries.push_back(std::move(b.value()));
    }
    for (const auto& d : request.tmpfs) {
        auto size = tmpfs_size(d);
        if (!size) {
            return util::unexpected{size.error()};
        }
        entries.push_back(tmpfs_mount{.mount = destinations->at(d.mount),
                                      .size = size.value()});
    }

    auto plan = impl::plan_from_entries(std::move(entries));
    if (!plan) {
        return util::unexpected{plan.error()};
    }
    if (auto r = impl::check_mount_points(plan.value()); !r) {
        return util::unexpected{r.error()};
    }
    return plan;
}

util::expected<void, std::string> check_squashfs_fd(int fd) {
    struct stat st = {};
    if (::fstat(fd, &st) != 0) {
        return util::unexpected{std::string{strerror(errno)}};
    }
    if (!S_ISREG(st.st_mode)) {
        return util::unexpected{std::string{"is not a regular file"}};
    }

    // a squashfs image starts with the magic number "hsqs"
    constexpr std::string_view squashfs_magic{"hsqs"};
    std::array<char, 4> magic{};
    ssize_t n = 0;
    do {
        n = ::pread(fd, magic.data(), magic.size(), 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        return util::unexpected{std::string{strerror(errno)}};
    }
    if (n != static_cast<ssize_t>(magic.size()) ||
        std::string_view{magic.data(), magic.size()} != squashfs_magic) {
        return util::unexpected{std::string{"not a valid squashfs file"}};
    }
    return {};
}

util::expected<util::unique_fd, std::string>
open_squashfs(const std::filesystem::path& path, int flags) {
    // O_NONBLOCK: the open of a FIFO for reading returns at once instead of
    // waiting for a writer. It has no effect on the open of a regular file.
    // O_NOCTTY: a terminal does not become the controlling terminal.
    util::unique_fd fd{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK |
                                                O_NOCTTY | flags)};
    if (!fd) {
        return util::unexpected{std::string{strerror(errno)}};
    }
    if (auto r = check_squashfs_fd(fd.get()); !r) {
        return util::unexpected{r.error()};
    }

    // O_NONBLOCK was for the open: the descriptor is a regular file's, and is
    // handed on as an ordinary blocking one
    const int status_flags = ::fcntl(fd.get(), F_GETFL);
    if (status_flags < 0 ||
        ::fcntl(fd.get(), F_SETFL, status_flags & ~O_NONBLOCK) != 0) {
        return util::unexpected{std::string{strerror(errno)}};
    }
    return fd;
}

util::expected<void, std::string> mount(std::optional<std::string> source,
                                        const std::string& dest,
                                        std::optional<std::string> fstype,
                                        unsigned long mountflags,
                                        const void* nullable_data) {
    spdlog::trace("mount({}, {}, {}, {:b})",
                  source ? source.value().c_str() : "null", dest,
                  fstype ? fstype.value().c_str() : "null", mountflags);
    if (::mount(source ? source->c_str() : nullptr, dest.c_str(),
                fstype ? fstype->c_str() : nullptr, mountflags,
                nullable_data) != 0) {
        return util::unexpected(
            fmt::format("mount failed: {}", strerror(errno)));
    }
    return {};
}

} // namespace uenv
