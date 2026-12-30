// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <filesystem>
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
#include <uenv/parse.h>
#include <util/defer.h>
#include <util/expected.h>
#include <util/fs.h>

namespace uenv {

namespace {
// The canonical form of the path of an image or a --bind-mount source. These
// are taken from the host before anything is mounted, so their symlinks can be
// resolved at once. A destination is not resolved: see destination_path.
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

// true if `inner` is a path below `outer`: /a/b is below /a, and /a is not
// below /a
bool is_below(const std::filesystem::path& inner,
              const std::filesystem::path& outer) {
    return inner != outer && util::is_child(inner, outer);
}

// Turn one --sqfs entry, as it was written, into a mount_pair: the image path
// in canonical form and checked, and the mount point from destination_path.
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
make_mount_pair(const mount_description& d) {
    const auto mount = destination_path(d.mount_path);
    if (!mount) {
        return util::unexpected{mount.error()};
    }
    const auto sqfs = canonical_path(d.sqfs_path);
    if (!sqfs) {
        return util::unexpected{
            fmt::format("invalid squashfs {} ({})", d.sqfs_path, sqfs.error())};
    }

    // The images of a plan are written as a mount list (see images()), which
    // the Slurm plugin and nested commands parse again.
    if (auto r = check_mount_list_path(sqfs.value()); !r) {
        return util::unexpected{r.error()};
    }
    if (auto r = check_mount_list_path(mount.value()); !r) {
        return util::unexpected{r.error()};
    }

    // Open the image and check it on the descriptor, which is then closed:
    // the backends open the image again when they mount it. Give the reason
    // for a failure: "unable to read" on its own sends users looking for a
    // corrupt image when they have no permission to read it.
    if (auto fd = open_squashfs(sqfs.value()); !fd) {
        return util::unexpected{fmt::format("unable to read squashfs {} ({})",
                                            sqfs->string(), fd.error())};
    }

    return mount_pair{.sqfs = sqfs.value(), .mount = mount.value()};
}

// Turn one --bind-mount entry, as it was written, into a bindmount_pair: the
// source in canonical form, and the destination from destination_path.
util::expected<bindmount_pair, std::string>
make_bindmount_pair(const bindmount_description& d) {
    auto dst = destination_path(d.dst);
    if (!dst) {
        return util::unexpected{dst.error()};
    }
    auto src = canonical_path(d.src);
    if (!src) {
        return util::unexpected{fmt::format("invalid bind-mount source {} ({})",
                                            d.src, src.error())};
    }
    return bindmount_pair{.src = std::move(src.value()),
                          .dst = std::move(dst.value())};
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

// the entries of `plan` that are a T (a bindmount_pair, for example), in the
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

util::expected<void, std::string>
check_mount_list_path(const std::filesystem::path& path) {
    if (auto r = parse_path(path.native()); !r) {
        return util::unexpected{
            fmt::format("{} can not be written in a mount list: {}",
                        path.string(), r.error().message())};
    }
    return {};
}

util::expected<std::filesystem::path, std::string>
destination_path(const std::string& text) {
    namespace fs = std::filesystem;
    auto invalid = [&text](const std::string& reason) {
        return util::unexpected{
            fmt::format("invalid mount point {} ({})", text, reason)};
    };
    std::error_code ec;
    auto result = fs::absolute(fs::path(text), ec).lexically_normal();
    if (ec) {
        return invalid(ec.message());
    }
    if (!result.has_filename() && result != result.root_path()) {
        result = result.parent_path();
    }

    // Removing a ".." from the text names another directory when the ".."
    // comes after a symlink: if /a/link is a symlink to /b/sub, then /a/link/..
    // is /b, and not /a.
    const auto written = canonical_path(text);
    if (!written) {
        return invalid(written.error());
    }
    const auto without_dots = canonical_path(result);
    if (!without_dots) {
        return invalid(without_dots.error());
    }
    if (written.value() != without_dots.value()) {
        return invalid("it has a '..' after a symlink");
    }
    return result;
}

util::expected<util::unique_fd, std::string>
open_mount_point(const std::filesystem::path& dst) {
    auto error = [&dst](std::string_view reason) {
        return util::unexpected{
            fmt::format("the mount point {} {}", dst.string(), reason)};
    };
    // with O_PATH and O_NOFOLLOW, the open of a symlink gives a descriptor of
    // the symlink itself
    util::unique_fd fd{::open(dst.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC)};
    struct stat st = {};
    if (!fd || ::fstat(fd.get(), &st) != 0) {
        if (errno == ENOENT || errno == ENOTDIR) {
            return error("does not exist");
        }
        return error(fmt::format("can't be accessed: {}", strerror(errno)));
    }
    if (S_ISLNK(st.st_mode)) {
        return error("is a symlink");
    }
    if (!S_ISDIR(st.st_mode)) {
        return error("is not a directory");
    }
    return fd;
}

util::expected<util::unique_fd, std::string>
open_mount_point(const std::filesystem::path& dst,
                 const std::optional<std::filesystem::path>& provider) {
    auto fd = open_mount_point(dst);
    if (!fd && provider) {
        return util::unexpected{fmt::format("{} (inside the mount on {})",
                                            fd.error(), provider->string())};
    }
    return fd;
}

util::expected<made_mount, std::string>
record_mount(const std::filesystem::path& dst) {
    const auto root = open_mount_point(dst);
    if (!root) {
        return util::unexpected{root.error()};
    }
    struct stat st = {};
    if (::fstat(root->get(), &st) != 0) {
        return util::unexpected{
            fmt::format("unable to examine the mount on {}: {}", dst.string(),
                        strerror(errno))};
    }
    return made_mount{
        .destination = dst, .device = st.st_dev, .inode = st.st_ino};
}

util::expected<void, std::string>
check_visible(const std::vector<made_mount>& mounts) {
    for (const auto& m : mounts) {
        const auto now = record_mount(m.destination);
        if (!now || now->device != m.device || now->inode != m.inode) {
            return util::unexpected{fmt::format(
                "the mount on {} is hidden by another requested mount, which "
                "leads to the same place through a symlink: write the mount "
                "points without symlinks",
                m.destination.string())};
        }
    }
    return {};
}

mount_kind kind_of(const mount_entry& entry) {
    struct kind {
        mount_kind operator()(const mount_pair&) const {
            return mount_kind::sqfs;
        }
        mount_kind operator()(const image_stack&) const {
            return mount_kind::sqfs_stack;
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
        const std::filesystem::path& operator()(const image_stack& s) const {
            return s.mount;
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

namespace {
// Replace the images that have the same destination with one image_stack.
// `entries` are sorted by destination. Entries of another kind are not changed,
// so a destination that they share with an image is still a duplicate.
std::vector<mount_entry> stack_images(std::vector<mount_entry> entries) {
    std::vector<mount_entry> result;
    for (auto& entry : entries) {
        const auto* image = std::get_if<mount_pair>(&entry);
        if (image && !result.empty() &&
            destination_of(result.back()) == image->mount) {
            auto& below = result.back();
            if (auto* stack = std::get_if<image_stack>(&below)) {
                stack->sqfs.push_back(image->sqfs);
                continue;
            }
            if (const auto* first = std::get_if<mount_pair>(&below)) {
                below = image_stack{.sqfs = {first->sqfs, image->sqfs},
                                    .mount = image->mount};
                continue;
            }
        }
        result.push_back(std::move(entry));
    }
    return result;
}
} // namespace

// Sorting by destination is all that the order needs. A mount has to come
// after the mount that its mount point is inside, and the sort puts /a before
// /a/b: paths are compared one component at a time, so a path comes before
// everything that is below it, with nothing else in between:
//   /a  /a/b  /a/b/c  /a-b  /z
//
// Sources have no effect on the order. --bind-mount=/a/src:/b does not have
// to wait for a mount on /a, because every image and bind source is taken
// from the host before anything is mounted (capture_sources in
// mount_rootless.cpp, open_images in mount_kernel.cpp).
//
// The sort is stable: images that share a destination keep the order in which
// they were requested, which is the order of the layers in an image_stack.
util::expected<mount_plan, std::string>
impl::plan_from_entries(std::vector<mount_entry> entries,
                        shared_mount_point shared) {
    std::ranges::stable_sort(entries, {}, destination_of);
    if (shared == shared_mount_point::stack) {
        entries = stack_images(std::move(entries));
    }

    const auto duplicate =
        std::ranges::adjacent_find(entries, {}, destination_of);
    if (duplicate != entries.end()) {
        return util::unexpected{
            fmt::format("{} is the destination of more than one mount",
                        destination_of(*duplicate).string())};
    }

    mount_plan plan;
    // The entries that the current one is below, outermost first: the last one
    // is its provider. An entry that the current one is not below is dropped,
    // because the sort puts nothing that is below it any later.
    std::vector<mount_entry> enclosing;
    for (const auto& entry : entries) {
        while (!enclosing.empty() &&
               !is_below(destination_of(entry),
                         destination_of(enclosing.back()))) {
            enclosing.pop_back();
        }
        plan.steps_.push_back(
            {.entry = entry,
             .provider = enclosing.empty() ? std::nullopt
                                           : std::optional{enclosing.back()}});
        enclosing.push_back(entry);
    }
    return plan;
}

bool mount_plan::has_images() const {
    return std::ranges::any_of(steps_, [](const mount_step& step) {
        const auto kind = kind_of(step.entry);
        return kind == mount_kind::sqfs || kind == mount_kind::sqfs_stack;
    });
}

mount_list mount_plan::images() const {
    mount_list result;
    for (const auto& step : steps_) {
        if (const auto* image = std::get_if<mount_pair>(&step.entry)) {
            result.push_back(*image);
        } else if (const auto* stack = std::get_if<image_stack>(&step.entry)) {
            for (const auto& sqfs : stack->sqfs) {
                result.push_back({.sqfs = sqfs, .mount = stack->mount});
            }
        }
    }
    return result;
}

//
// A step of mount_plan::create that the unit tests call directly. The tests
// declare it: it is not part of the interface in mount.h.
//
namespace impl {

// Check what can be checked on disk before anything is mounted: every mount
// point on the host (open_mount_point), and every --bind-mount source, which
// must be an existing directory. The error is the first check that fails.
//
// This is here to give a clear error early. The backends open every mount
// point again when its turn comes. One that is inside another requested mount
// can only be checked then.
util::expected<void, std::string> check_mount_points(const mount_plan& plan) {
    for (const auto& step : plan.steps()) {
        if (step.provider) {
            continue;
        }
        if (auto r = open_mount_point(destination_of(step.entry)); !r) {
            return util::unexpected{r.error()};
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
    return {};
}

} // namespace impl

util::expected<mount_plan, std::string>
mount_plan::create(const mount_request& request, shared_mount_point shared) {
    const auto requested =
        request.sqfs.size() + request.bind_mounts.size() + request.tmpfs.size();
    if (requested > max_mounts) {
        return util::unexpected{
            fmt::format("{} mounts were requested: the maximum is {}",
                        requested, max_mounts)};
    }

    std::vector<mount_entry> entries;
    for (const auto& d : request.sqfs) {
        auto m = make_mount_pair(d);
        if (!m) {
            return util::unexpected{
                fmt::format("invalid squashfs mount {}:{} - {}", d.sqfs_path,
                            d.mount_path, m.error())};
        }
        entries.push_back(std::move(m.value()));
    }
    for (const auto& d : request.bind_mounts) {
        auto b = make_bindmount_pair(d);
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
        auto mount = destination_path(d.mount);
        if (!mount) {
            return util::unexpected{mount.error()};
        }
        entries.push_back(tmpfs_mount{.mount = std::move(mount.value()),
                                      .size = size.value()});
    }

    auto plan = impl::plan_from_entries(std::move(entries), shared);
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

namespace {
// Mount a new tmpfs on the directory that the descriptor `mount_point` is open
// on. Only root can enter it. Returns a descriptor of its root.
util::expected<util::unique_fd, std::string> mount_staging(int mount_point) {
    auto error = [](const char* what) {
        return util::unexpected(fmt::format("{}: {}", what, strerror(errno)));
    };
    util::unique_fd fs{::fsopen("tmpfs", FSOPEN_CLOEXEC)};
    if (!fs) {
        return error("fsopen");
    }
    if (::fsconfig(fs.get(), FSCONFIG_SET_STRING, "mode", "0700", 0) != 0 ||
        ::fsconfig(fs.get(), FSCONFIG_SET_STRING, "size", "1m", 0) != 0 ||
        ::fsconfig(fs.get(), FSCONFIG_CMD_CREATE, nullptr, nullptr, 0) != 0) {
        return error("fsconfig");
    }
    util::unique_fd staging{
        ::fsmount(fs.get(), FSMOUNT_CLOEXEC,
                  MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV | MOUNT_ATTR_NOEXEC)};
    if (!staging) {
        return error("fsmount");
    }
    if (::move_mount(staging.get(), "", mount_point, "",
                     MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_EMPTY_PATH) != 0) {
        return error("move_mount");
    }
    return staging;
}
} // namespace

util::expected<void, std::string>
mount_stack(const std::filesystem::path& destination, int mount_point,
            std::size_t layers, const mount_layer_fn& mount_layer) {
    auto error = [&destination](const char* what) {
        return util::unexpected(
            fmt::format("unable to stack images at {}: {}: {}",
                        destination.string(), what, strerror(errno)));
    };
    spdlog::trace("mount_stack: {} images at {}", layers, destination);

    auto staging = mount_staging(mount_point);
    if (!staging) {
        return util::unexpected(
            fmt::format("unable to stack images at {}: staging area: {}",
                        destination.string(), staging.error()));
    }
    const auto root = fmt::format("/proc/self/fd/{}", staging->get());
    auto unstage =
        util::defer([&root] { ::umount2(root.c_str(), MNT_DETACH); });

    // lowerdir lists the layers top first: the last image is on top. The
    // layer paths are fixed, so they need no escaping.
    std::string lowerdir;
    for (std::size_t i = 0; i < layers; ++i) {
        const auto name = std::to_string(i);
        if (::mkdirat(staging->get(), name.c_str(), 0700) != 0) {
            return error("mkdir");
        }
        const auto layer = fmt::format("{}/{}", root, name);
        if (auto r = mount_layer(i, layer); !r) {
            return r;
        }
        // overlayfs copies the mode of the root of a layer from the inode that
        // the kernel has in memory. For a fuse mount that is a directory
        // without any permissions, until the first time that its attributes
        // are requested: the user would not be able to enter the overlay.
        struct stat st = {};
        if (::stat(layer.c_str(), &st) != 0) {
            return error("unable to examine a layer");
        }
        lowerdir = lowerdir.empty() ? layer : layer + ":" + lowerdir;
    }

    // overlayfs reads its markers from extended attributes of the files in the
    // layers. With userxattr these are the user.overlay.* attributes, which
    // can be read without privilege, so that both backends see the same
    // markers. The default, trusted.overlay.*, can only be read by the kernel
    // backend, which mounts as root.
    //
    // An image can have the extended attributes with which overlayfs marks a
    // directory as a renamed one, or a file as meta data without content. A
    // layer is an image that a user built, not the upper layer of another
    // overlay, so these are not followed.
    //
    // mount(2) takes up to a page of options. fsconfig would limit lowerdir to
    // 255 characters.
    const auto options = fmt::format(
        "userxattr,redirect_dir=nofollow,metacopy=off,lowerdir={}", lowerdir);
    if (::mkdirat(staging->get(), "overlay", 0700) != 0) {
        return error("mkdir");
    }
    if (::mount("overlay", fmt::format("{}/overlay", root).c_str(), "overlay",
                MS_RDONLY | MS_NOSUID | MS_NODEV, options.c_str()) != 0) {
        return error(errno == EINVAL
                         ? "overlay (the kernel log has the overlayfs reason)"
                         : "overlay");
    }
    const util::unique_fd overlay{::open_tree(
        staging->get(), "overlay", OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC)};
    if (!overlay) {
        return error("open_tree");
    }

    unstage.release();
    if (::umount2(root.c_str(), MNT_DETACH) != 0) {
        return error("unable to detach the staging area");
    }
    if (::move_mount(overlay.get(), "", mount_point, "",
                     MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_EMPTY_PATH) != 0) {
        return error("move_mount");
    }
    return {};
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
