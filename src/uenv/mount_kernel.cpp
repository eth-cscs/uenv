#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sched.h>

#include <linux/loop.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <fmt/format.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>

#include <uenv/mount.h>
#include <uenv/mount_kernel.h>
#include <uenv/parse.h>
#include <util/defer.h>
#include <util/expected.h>
#include <util/privilege.h>

namespace uenv {

util::expected<void, std::string> unshare_mount_namespace() {
    // unshare(CLONE_NEWNS) and the MS_SLAVE remount both need CAP_SYS_ADMIN in
    // the effective set, which only an effective uid of 0 provides
    // (capabilities(7), "Effect of user ID changes").
    if (unshare(CLONE_NEWNS) != 0) {
        return util::unexpected(fmt::format(
            "failed to unshare the mount namespace: {}", strerror(errno)));
    }

    if (auto r = uenv::mount(std::nullopt, "/", std::nullopt, MS_SLAVE | MS_REC,
                             nullptr);
        !r) {
        return r;
    }

    return {};
}

//
// open_images
//

util::expected<std::vector<opened_image>, std::string>
open_images(const mount_plan& plan) {
    for (const auto& step : plan.steps()) {
        const auto kind = kind_of(step.entry);
        if (kind != mount_kind::sqfs && kind != mount_kind::sqfs_stack) {
            return util::unexpected("--bind-mount and --tmpfs are not "
                                    "supported by the kernel mount backend");
        }
    }
    const mount_list mount_entries = plan.images();

    // Precondition: the calling thread has the identity of the user whose
    // images these are. An effective uid of 0 with a different real uid means
    // that privilege has not been dropped, and opening the images would bypass
    // the user's access check.
    auto ids = util::current_ids();
    if (!ids) {
        return util::unexpected(ids.error());
    }
    if (ids->effective.uid == 0 && ids->real.uid != 0) {
        return util::unexpected(
            "internal error: refusing to open uenv images as root on behalf of "
            "another user");
    }

    std::vector<opened_image> images;
    images.reserve(mount_entries.size());

    for (const auto& entry : mount_entries) {
        // open_squashfs checks the image on the descriptor that is bound to
        // the loop device, and does not block if the path names a FIFO.
        //
        // O_NOFOLLOW rejects a final-component symlink swap. entry.sqfs is the
        // already-canonicalized path (see mount_plan::create), so under honest
        // use the final component is a regular file and O_NOFOLLOW never
        // triggers. This guarantees that the open is made with the
        // caller's credentials, a symlink the caller can create points only
        // at things the caller could have named directly, but it costs
        // nothing and mirrors util-linux's loopdev symlink-attack fix
        // (LOOPDEV_FL_NOFOLLOW, advisory GHSA-qq4x-vfq4-9h9g).
        auto fd = open_squashfs(entry.sqfs, O_NOFOLLOW);
        if (!fd) {
            return util::unexpected(
                fmt::format("unable to open the uenv image {}: {}", entry.sqfs,
                            fd.error()));
        }
        spdlog::debug("open_images: opened {} as uid {}", entry.sqfs,
                      ids->real.uid);
        images.push_back(opened_image{.fd = std::move(fd.value()),
                                      .sqfs = entry.sqfs,
                                      .mount = entry.mount});
    }

    return images;
}

namespace {

// Retry an ioctl while it returns EAGAIN: udev and blkid briefly open loop
// devices when their state changes, and the kernel returns EAGAIN while such
// a transient opener holds the device.
// Mirrors util-linux repeat_on_eagain (lib/loopdev.c): 10 tries at 250ms.
template <typename F> int retry_on_eagain(F&& f) {
    constexpr int max_tries = 10;
    int rc = 0;
    for (int i = 0; i <= max_tries; ++i) {
        errno = 0;
        rc = f();
        if (rc == 0 || errno != EAGAIN) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    return rc;
}

struct loop_device {
    std::string path;
    // A read-only fd that keeps the device attached until it is mounted:
    // LO_FLAGS_AUTOCLEAR detaches the device as soon as the last reference
    // (open fd or mount) is dropped.
    int fd;
};

// Attach a squashfs image, already opened read-only, to a free loop device.
//
// The descriptor is supplied by the caller rather than opened here:
// open_images() opens the image with the *calling user's* credentials, and this
// function then binds that descriptor with LOOP_CONFIGURE while running as
// root. DAC is checked at open(2) only, so the mount inherits the caller's
// authority over the image and no privileged re-open of a caller-named path
// ever happens. `display_name` is the canonical path, used for lo_file_name and
// diagnostics.
//
// We use direct loop ioctls + mount(2) instead of libmount's context API
// because libmount >= 2.42 marks any setuid process as "restricted" (via
// AT_SECURE / is_privileged_execution) and refuses to mount without a
// matching /etc/fstab entry, even after setreuid(0,0).
//
// The acquire sequence is retried on EBUSY: LOOP_CTL_GET_FREE does not
// reserve the device it returns, and the loop device pool is global to the
// node, so a concurrent process (another job step or uenv invocation) can
// claim the device before our LOOP_CONFIGURE.
util::expected<loop_device, std::string>
attach_loop_device(const int sqfs_fd, const std::string& squashfs_file) {
    // Validate the image on the fd we are about to bind.
    // Binding the fd we validated, rather than re-opening the path, closes the
    // time-of-check/time-of-use gap that would otherwise let the path be
    // swapped between validation and bind.
    // open_images made the same check when it opened the image. It is made
    // again here because this function binds whatever descriptor it is
    // given: it is the authoritative validation of a caller-provided fd.
    if (auto r = check_squashfs_fd(sqfs_fd); !r) {
        return util::unexpected(
            fmt::format("{}: {}", squashfs_file, r.error()));
    }

    constexpr int max_acquire_attempts = 16;
    for (int attempt = 0; attempt < max_acquire_attempts; ++attempt) {
        int ctrl_fd = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
        if (ctrl_fd < 0) {
            return util::unexpected(
                fmt::format("open /dev/loop-control: {}", strerror(errno)));
        }
        const int loopnum = ioctl(ctrl_fd, LOOP_CTL_GET_FREE);
        const int get_free_errno = errno;
        close(ctrl_fd);
        if (loopnum < 0) {
            return util::unexpected(
                fmt::format("LOOP_CTL_GET_FREE: {}", strerror(get_free_errno)));
        }

        const std::string loopdev = fmt::format("/dev/loop{}", loopnum);

        // When LOOP_CTL_GET_FREE allocates a new device the /dev/loopN node
        // is created asynchronously by udev, so wait out ENOENT (node not
        // yet created) and EACCES (permissions not yet applied).
        // The device is opened O_RDWR, as required by LOOP_CONFIGURE.
        int loop_fd = -1;
        for (int i = 0; i < 16; ++i) {
            loop_fd = open(loopdev.c_str(), O_RDWR | O_CLOEXEC);
            if (loop_fd >= 0 || (errno != ENOENT && errno != EACCES)) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        if (loop_fd < 0) {
            return util::unexpected(
                fmt::format("open {}: {}", loopdev, strerror(errno)));
        }
        auto close_loop = util::defer([loop_fd] { close(loop_fd); });

        // Bind the backing file and set the flags in one atomic
        // LOOP_CONFIGURE (Linux >= 5.8):
        // - LO_FLAGS_READ_ONLY makes the block device read-only (also
        //   implied by the O_RDONLY backing fd);
        // - LO_FLAGS_AUTOCLEAR detaches the device automatically once the
        //   last reference (mount or open fd) is gone, so no explicit
        //   LOOP_CLR_FD cleanup is needed on any path after this point.
        struct loop_config config = {};
        config.fd = static_cast<unsigned int>(sqfs_fd);
        config.info.lo_flags = LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR;
        strncpy(reinterpret_cast<char*>(config.info.lo_file_name),
                squashfs_file.c_str(), LO_NAME_SIZE - 1);

        if (retry_on_eagain(
                [&] { return ioctl(loop_fd, LOOP_CONFIGURE, &config); }) != 0) {
            if (errno == EBUSY) {
                // the device was claimed by another process between
                // LOOP_CTL_GET_FREE and LOOP_CONFIGURE - try the next one
                spdlog::debug("attach_loop_device: {} stolen, retrying",
                              loopdev);
                continue;
            }
            return util::unexpected(fmt::format("{}: LOOP_CONFIGURE: {}",
                                                loopdev, strerror(errno)));
        }

        // Swap the setup fd for a read-only one before mounting: the kernel
        // blocks mounting a block device that has writable openers.
        const int ro_fd = open(loopdev.c_str(), O_RDONLY | O_CLOEXEC);
        if (ro_fd < 0) {
            // closing loop_fd (close_loop) drops the last reference and
            // AUTOCLEAR detaches the device
            return util::unexpected(
                fmt::format("open {} read-only: {}", loopdev, strerror(errno)));
        }
        return loop_device{loopdev, ro_fd};
    }

    return util::unexpected(fmt::format(
        "unable to acquire a free loop device for {} after {} attempts",
        squashfs_file, max_acquire_attempts));
}

// Attach `image` to a loop device and mount it read-only at `target`: the mount
// point of the image, or the directory of a layer in the staging area of
// mount_overlay.
util::expected<void, std::string> mount_squashfs(const opened_image& image,
                                                 const std::string& target) {
    const std::string squashfs_file = image.sqfs;

    auto loop = attach_loop_device(image.fd.get(), squashfs_file);
    if (!loop) {
        return util::unexpected(
            fmt::format("{}: {}", image.mount.string(), loop.error()));
    }
    // The mount takes its own reference to the loop device, after which
    // the fd is no longer needed; if the mount fails, closing the fd
    // drops the last reference and AUTOCLEAR detaches the device.
    auto close_loop = util::defer([fd = loop->fd] { close(fd); });

    // Ask for parallel decompression: the default (threads=single) has
    // one decompressor per mount behind a mutex, which serialises every
    // page-cache miss when many ranks on a node read the image at once.
    // "multi" adds decompressors only under contention, whereas
    // "percpu" would allocate one per CPU for every mount.
    //
    // threads= needs Linux >= 6.2 built with
    // CONFIG_SQUASHFS_CHOICE_DECOMP_BY_MOUNT; anywhere else the option is
    // rejected with EINVAL, so retry once without it. A corrupt image
    // fails the retry too, so the error reported below is still accurate.
    const auto flags = MS_RDONLY | MS_NOSUID | MS_NODEV;
    int rc = ::mount(loop->path.c_str(), target.c_str(), "squashfs", flags,
                     "threads=multi");
    if (rc != 0 && errno == EINVAL) {
        spdlog::debug("mount {}: threads=multi rejected, retrying with "
                      "the kernel's default decompressor",
                      target);
        rc = ::mount(loop->path.c_str(), target.c_str(), "squashfs", flags,
                     nullptr);
    }
    if (rc != 0) {
        const int saved_errno = errno;
        const char* hint =
            saved_errno == EINVAL
                ? " (bad superblock - corrupt or truncated squashfs?)"
                : "";
        return util::unexpected(fmt::format(
            "failed to mount {} at {} via {}: {}{}", squashfs_file,
            image.mount.string(), loop->path, strerror(saved_errno), hint));
    }
    return {};
}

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

// Mount two or more images as one read-only overlayfs, with the last image of
// `images` on top, on the directory that the descriptor `mount_point` is open
// on.
//
// overlayfs takes its layers as paths, so each image has to be mounted
// somewhere before the overlay can be created. That is done in a tmpfs on the
// mount point itself, which needs no other directory on the host:
//
//  1. mount a tmpfs, the staging area, on the mount point;
//  2. mount each image i on the directory i of the staging area;
//  3. mount the overlay on the directory "overlay" of the staging area, and
//     make a detached copy of that mount;
//  4. detach the staging area, with everything mounted in it: the overlay keeps
//     private references to its layers, and with them the AUTOCLEAR loop
//     devices, alive;
//  5. attach the copy of the overlay to the mount point.
//
// The user can own the mount point and the directories above it, and can rename
// or replace them at any time. So root never resolves the path of the mount
// point here: every path starts at the descriptor of the staging area. If the
// user removes the mount point, the kernel detaches what is mounted on it, and
// the next step fails.
//
// The staging area is in the private mount namespace, and is detached on every
// path out of this function.
util::expected<void, std::string>
mount_overlay(std::span<const opened_image> images, int mount_point) {
    const std::string target = images.front().mount;
    auto error = [&target](const char* what) {
        return util::unexpected(fmt::format("unable to stack images at {}: {}: "
                                            "{}",
                                            target, what, strerror(errno)));
    };
    spdlog::trace("mount_overlay: stacking {} images at {}", images.size(),
                  target);

    auto staging = mount_staging(mount_point);
    if (!staging) {
        return util::unexpected(
            fmt::format("unable to stack images at {}: staging area: {}",
                        target, staging.error()));
    }
    const auto root = fmt::format("/proc/self/fd/{}", staging->get());
    auto unstage =
        util::defer([&root] { ::umount2(root.c_str(), MNT_DETACH); });

    // lowerdir lists the layers top first: the last image is on top. The
    // layer paths are fixed, so they need no escaping.
    std::string lowerdir;
    for (std::size_t i = 0; i < images.size(); ++i) {
        const auto name = std::to_string(i);
        if (::mkdirat(staging->get(), name.c_str(), 0700) != 0) {
            return error("mkdir");
        }
        const auto layer = fmt::format("{}/{}", root, name);
        if (auto r = mount_squashfs(images[i], layer); !r) {
            return r;
        }
        lowerdir = lowerdir.empty() ? layer : layer + ":" + lowerdir;
    }

    // An image can have the extended attributes with which overlayfs marks a
    // directory as a renamed one, or a file as meta data without content. A
    // layer is an image that a user built, not the upper layer of another
    // overlay, so these are not followed.
    //
    // mount(2) takes up to a page of options. fsconfig would limit lowerdir to
    // 255 characters.
    const auto options =
        fmt::format("redirect_dir=nofollow,metacopy=off,lowerdir={}", lowerdir);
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
    spdlog::trace("mount_overlay: overlay mounted at {}", target);

    return {};
}

} // namespace

util::expected<void, std::string>
do_mount(const std::vector<opened_image>& images) {
    // Images that share a mount point are next to each other (see open_images).
    // Each run of them is one mount: a single image directly, several as an
    // overlay.
    const std::span<const opened_image> all{images};
    std::vector<made_mount> made;
    for (std::size_t first = 0; first < all.size();) {
        std::size_t last = first + 1;
        while (last < all.size() && all[last].mount == all[first].mount) {
            ++last;
        }
        const auto run = all.subspan(first, last - first);
        first = last;

        // Check the mount point inside the mount loop, because it may be
        // provided by a previous mount.
        const auto& destination = run.front().mount;
        const auto mount_point = open_mount_point(destination);
        if (!mount_point) {
            return util::unexpected(mount_point.error());
        }

        if (auto r = run.size() == 1 ? mount_squashfs(run.front(), destination)
                                     : mount_overlay(run, mount_point->get());
            !r) {
            return r;
        }

        auto m = record_mount(destination);
        if (!m) {
            return util::unexpected(m.error());
        }
        made.push_back(std::move(m.value()));
    }

    return check_visible(made);
}

} // namespace uenv
