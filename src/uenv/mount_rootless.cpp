// SPDX-FileCopyrightText: ETH Zürich
// SPDX-FileCopyrightText: 2012 Dave Vasilevsky <dave@vasilevsky.ca>
// SPDX-License-Identifier: BSD-3-Clause AND BSD-2-Clause

// Parts of this file are adapted from squashfuse
// (https://github.com/vasi/squashfuse), Copyright (c) 2012 Dave Vasilevsky
// <dave@vasilevsky.ca>, under the BSD-2-Clause licence in THIRD-PARTY-NOTICES:
// do_sqfs_ll_mount() and make_fuse_lowlevel_options() from ll_main.c, and
// sqfs_ll_open_fd(), layer_ll_op_lookup() and layer_ll_op_getattr() from ll.c.

#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include <err.h>
#include <fcntl.h>
#include <sched.h>
#include <stddef.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fmt/format.h>
#include <fmt/std.h>
extern "C" {
#include <squashfuse/ll.h>
#include <squashfuse/stat.h>
}
#include <spdlog/spdlog.h>

#include <uenv/mount.h>
#include <uenv/mount_rootless.h>
#include <util/cgroup.h>
#include <util/detach.h>
#include <util/expected.h>
#include <util/proc_barrier.h>
#include <util/ready_fork.h>
#include <util/setns.h>
#include <util/shell.h>
#include <util/unique_fd.h>

namespace {
util::expected<int, std::string>
openat_wrap(int dirfd, std::filesystem::path file, int oflag) {
    int fd = ::openat(dirfd, file.c_str(), oflag);
    if (fd < 0) {
        return util::unexpected(fmt::format("opening {} failed with {}",
                                            file.string(), strerror(errno)));
    }
    return fd;
}

util::expected<void, std::string> write_wrap(int fd, const void* buf,
                                             size_t count) {
    ssize_t n = ::write(fd, buf, count);
    if (n < 0) {
        return util::unexpected(fmt::format("write({}, {}, {}) failed with {}",
                                            fd, (char*)buf, count,
                                            strerror(errno)));
    }
    if (static_cast<size_t>(n) != count) {
        return util::unexpected(
            fmt::format("short write: wrote {} of {} bytes", n, count));
    }
    return {};
}

} // namespace

namespace uenv {

namespace rootless {

bool daemon_process_will_cleanup() {
    // The supervisor is cleaned up by slurmstepd sweeping the step's cgroup
    // (see supervisor_main), so it is only safe to fork where Slurm
    // tracks processes with cgroups. Under proctrack/linuxproc or
    // proctrack/pgid a supervisor reparented away from its task may never
    // be reaped, and a leaked daemon plus the namespace pinning its image
    // is worse than the mount ending with this rank's command: mount
    // in-process there instead, loudly.
    const auto cgroup = util::current_cgroup();
    if (!cgroup || !util::cgroup_is_slurm_managed(cgroup.value())) {
        return false;
    }
    return true;
}

util::expected<void, std::string> clone_new_ns_and_set_dumpable() {
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0) {
        return util::unexpected(
            fmt::format("unshare failed: {}", strerror(errno)));
    }
    // enable coredumps, otherwise we cannot write to uid_map/gid_map etc.
    if (prctl(PR_SET_DUMPABLE, 1) != 0) {
        return util::unexpected(
            fmt::format("prctl(PR_SET_DUMPABLE) failed: {}", strerror(errno)));
    }

    return {};
}

// Same effect as `unshare --mount --map-root-user`
util::expected<void, std::string> unshare_mount_map_root() {
    spdlog::trace("become fake root");
    int uid = getuid(); // get current uid
    int gid = getgid();

    if (auto r = clone_new_ns_and_set_dumpable(); !r) {
        return r;
    }

    if (auto r = mount(std::nullopt, "/", std::nullopt, MS_REC | MS_PRIVATE,
                       nullptr);
        !r) {
        return r;
    }

    // map current uid to root
    char buf[256];
    auto proc_uid_map = openat_wrap(AT_FDCWD, "/proc/self/uid_map", O_WRONLY);
    if (!proc_uid_map) {
        return util::unexpected(proc_uid_map.error());
    }
    snprintf(buf, sizeof(buf), "0 %d 1", uid);
    if (auto r = write_wrap(proc_uid_map.value(), buf, strlen(buf)); !r) {
        return r;
    }
    if (close(proc_uid_map.value()) != 0) {
        return util::unexpected(
            fmt::format("close failed: {}", strerror(errno)));
    }

    // write /proc/self/gid_setgroups -> deny
    auto proc_setgroups =
        openat_wrap(AT_FDCWD, "/proc/self/setgroups", O_WRONLY);
    if (!proc_setgroups) {
        return util::unexpected(proc_setgroups.error());
    }
    if (auto r = write_wrap(proc_setgroups.value(), "deny", 4); !r) {
        return r;
    }
    if (close(proc_setgroups.value()) != 0) {
        return util::unexpected(
            fmt::format("close failed: {}", strerror(errno)));
    }

    // map gid  to root group
    auto proc_gid_map = openat_wrap(AT_FDCWD, "/proc/self/gid_map", O_WRONLY);
    if (!proc_gid_map) {
        return util::unexpected(proc_gid_map.error());
    }
    snprintf(buf, sizeof(buf), "0 %d 1", gid);
    if (auto r = write_wrap(proc_gid_map.value(), buf, strlen(buf)); !r) {
        return r;
    }
    if (close(proc_gid_map.value()) != 0) {
        return util::unexpected(
            fmt::format("close failed: {}", strerror(errno)));
    }

    return {};
}

// go back to effective user
util::expected<void, std::string> map_effective_user(uid_t uid, gid_t gid) {
    if (auto r = clone_new_ns_and_set_dumpable(); !r) {
        return r;
    }

    // map current user id to root
    char buf[256];
    spdlog::trace("map_effective_user({}, {})", uid, gid);
    auto proc_uid_map = openat_wrap(AT_FDCWD, "/proc/self/uid_map", O_WRONLY);
    if (!proc_uid_map) {
        return util::unexpected(proc_uid_map.error());
    }
    sprintf(buf, "%d 0 1", uid);
    if (auto r = write_wrap(proc_uid_map.value(), buf, strlen(buf)); !r) {
        return r;
    }
    if (close(proc_uid_map.value()) != 0) {
        return util::unexpected(
            fmt::format("close failed: {}", strerror(errno)));
    }

    // note: setgroups is already "deny" here, inherited from the enclosing
    // fake-root namespace (unshare_mount_map_root) -- once a namespace's
    // setgroups is "deny", all descendant namespaces are permanently locked
    // to "deny" too, so writing "allow" here would always fail with EPERM.

    auto proc_gid_map = openat_wrap(AT_FDCWD, "/proc/self/gid_map", O_WRONLY);
    if (!proc_gid_map) {
        return util::unexpected(proc_gid_map.error());
    }
    sprintf(buf, "%d 0 1", gid);
    if (auto r = write_wrap(proc_gid_map.value(), buf, strlen(buf)); !r) {
        return r;
    }
    if (close(proc_gid_map.value()) != 0) {
        return util::unexpected(
            fmt::format("close failed: {}", strerror(errno)));
    }

    return {};
}

// restore `dumps_allowed` (the caller's dumpable state before it was forced
// on -- see mount_and_join_ns) and disallow gaining any new privileges. Not
// safe to call until every peer has joined the namespaces of this process:
// once dumpable goes to 0, setns() on its pidfd is refused.
util::expected<void, std::string> lock_down(const bool dumps_allowed) {
    // set explicitly rather than only clearing: map_effective_user's own
    // unshare(CLONE_NEWUSER) already reset DUMPABLE to 0 once, so it cannot
    // be assumed to still be 1 here even when dumps_allowed is true.
    if (prctl(PR_SET_DUMPABLE, dumps_allowed ? 1 : 0) != 0) {
        return util::unexpected(
            fmt::format("prctl(PR_SET_DUMPABLE) failed: {}", strerror(errno)));
    }
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        return util::unexpected("PR_SET_NO_NEW_PRIVS failed");
    }
    return {};
}

// The forked child shares the parent's entire call stack. A plain `return`
// from an error path here would unwind back into the caller's normal control
// flow *inside the child*, which would then go on to do whatever the parent
// is supposed to do next (e.g. mount further images, exec the target
// command) -- running it twice, once in each process. Error paths in the
// child must therefore terminate the child directly instead of returning.
[[noreturn]] static void child_fail(const std::string& msg) {
    spdlog::error("{}", msg);
    _exit(1);
}

// Block every signal that can be blocked, in a process that serves a mount: the
// mount has to last as long as the command that uses it. The process is in the
// process group of the command, and so it gets every signal that is sent to the
// group, also one that the command handles or ignores (a checkpoint signal, or
// the hangup of a closed terminal). Only SIGKILL ends it: from PDEATHSIG, or
// from slurmstepd.
//
// Threads and processes that are created after the call inherit the mask.
static void block_signals() {
    sigset_t all;
    sigfillset(&all);
    if (sigprocmask(SIG_SETMASK, &all, nullptr) != 0) {
        child_fail(fmt::format("unable to block signals: {}", strerror(errno)));
    }
}

namespace {

// The image is read-only, so directory handles carry no state worth a round
// trip. If the kernel supports it, answer OPENDIR with ENOSYS: the kernel then
// stops sending OPENDIR/RELEASEDIR altogether and caches readdir results as if
// opendir had returned FOPEN_KEEP_CACHE | FOPEN_CACHE_DIR. Otherwise reply to
// OPENDIR with those flags and no handle. RELEASEDIR then has nothing to
// free, so it is left to libfuse, which replies with success.

// Set by init and read by opendir, which the session loop runs on other
// threads.
std::atomic<bool> no_opendir{false};

void uenv_ll_op_init(void*, struct fuse_conn_info* conn) {
    no_opendir = conn->capable & FUSE_CAP_NO_OPENDIR_SUPPORT;
}

void uenv_ll_op_opendir(fuse_req_t req, fuse_ino_t, struct fuse_file_info* fi) {
    if (no_opendir) {
        fuse_reply_err(req, ENOSYS);
        return;
    }
    fi->cache_readdir = 1;
    fi->keep_cache = 1;
    fuse_reply_open(req, fi);
}

void uenv_ll_op_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                        struct fuse_file_info* fi) {
    // no handle from opendir: look up the inode for this request.
    // sqfs_ll_op_readdir replies before returning, so a stack handle is fine.
    sqfs_ll_i lli;
    if (sqfs_ll_iget(req, &lli, ino) != SQFS_OK) {
        return; // sqfs_ll_iget already replied ENOENT
    }
    fi->fh = (intptr_t)&lli;
    sqfs_ll_op_readdir(req, ino, size, off, fi);
}

//
// The layers of a stack report every file as owned by the caller.
//
// The kernel does not check the modes of the files in a fuse mount, but
// overlayfs does. The only user that exists in the user namespace in which the
// image is mounted is the caller, who is root there. With the owners that are
// in the image, a file with mode 0600 could not be read through the overlay by
// anybody, not even by the user who built the image. The caller can read the
// whole image, so this gives no access that they do not have.
//

const double layer_timeout = std::numeric_limits<double>::max();

// the attributes of `inode`, owned by root in the user namespace of the mount
sqfs_err layer_stat(sqfs_ll* ll, sqfs_inode* inode, struct stat* st) {
    const auto err = sqfs_stat(&ll->fs, inode, st);
    st->st_uid = 0;
    st->st_gid = 0;
    return err;
}

// sqfs_ll_op_getattr with the attributes from layer_stat
void layer_ll_op_getattr(fuse_req_t req, fuse_ino_t ino,
                         struct fuse_file_info*) {
    sqfs_ll_i lli;
    if (sqfs_ll_iget(req, &lli, ino) != SQFS_OK) {
        return; // sqfs_ll_iget already replied
    }
    struct stat st = {};
    if (layer_stat(lli.ll, &lli.inode, &st) != SQFS_OK) {
        fuse_reply_err(req, ENOENT);
        return;
    }
    st.st_ino = ino;
    fuse_reply_attr(req, &st, layer_timeout);
}

// sqfs_ll_op_lookup with the attributes from layer_stat
void layer_ll_op_lookup(fuse_req_t req, fuse_ino_t parent, const char* name) {
    sqfs_ll_i lli;
    if (sqfs_ll_iget(req, &lli, parent) != SQFS_OK) {
        return; // sqfs_ll_iget already replied
    }
    if (!S_ISDIR(lli.inode.base.mode)) {
        fuse_reply_err(req, ENOTDIR);
        return;
    }

    sqfs_name namebuf;
    sqfs_dir_entry entry;
    bool found = false;
    sqfs_dentry_init(&entry, namebuf);
    if (sqfs_dir_lookup(&lli.ll->fs, &lli.inode, name, strlen(name), &entry,
                        &found) != SQFS_OK) {
        fuse_reply_err(req, EIO);
        return;
    }

    // a reply with inode 0 is "not found", which the kernel caches
    fuse_entry_param reply = {};
    reply.attr_timeout = layer_timeout;
    reply.entry_timeout = layer_timeout;
    if (found) {
        sqfs_inode inode;
        if (sqfs_inode_get(&lli.ll->fs, &inode, sqfs_dentry_inode(&entry)) !=
            SQFS_OK) {
            fuse_reply_err(req, ENOENT);
            return;
        }
        if (layer_stat(lli.ll, &inode, &reply.attr) != SQFS_OK) {
            fuse_reply_err(req, EIO);
            return;
        }
        reply.ino = lli.ll->ino_register(lli.ll, &entry);
        reply.attr.st_ino = reply.ino;
    }
    fuse_reply_entry(req, &reply);
}

// what an image is mounted as: on its own, or as a layer of a stack
enum class image_role { single, layer };

fuse_lowlevel_ops make_fuse_lowlevel_options(image_role role) {
    fuse_lowlevel_ops options;
    memset(&options, 0, sizeof(fuse_lowlevel_ops));

    options.init = uenv_ll_op_init;
    options.getattr = sqfs_ll_op_getattr;
    options.opendir = uenv_ll_op_opendir;
    options.readdir = uenv_ll_op_readdir;
    options.lookup = sqfs_ll_op_lookup;
    options.open = sqfs_ll_op_open;
    options.create = sqfs_ll_op_create;
    options.release = sqfs_ll_op_release;
    options.read = sqfs_ll_op_read;
    options.readlink = sqfs_ll_op_readlink;
    options.listxattr = sqfs_ll_op_listxattr;
    options.getxattr = sqfs_ll_op_getxattr;
    options.forget = sqfs_ll_op_forget;
    options.statfs = stfs_ll_op_statfs;

    if (role == image_role::layer) {
        options.getattr = layer_ll_op_getattr;
        options.lookup = layer_ll_op_lookup;
    }

    return options;
}

} // namespace

// One step of the plan, with the source of its mount taken from the host
// before anything is mounted (see capture_sources): a squashfs image and a
// --bind-mount source always refer to the host, never to another of the
// requested mounts.
struct captured_step {
    uenv::mount_step step;
    // The open image of a --sqfs entry, one for each image of a stack, or a
    // detached copy of the source of a --bind-mount entry. A --tmpfs entry has
    // no source.
    std::vector<util::unique_fd> sources;
};

// every step of a plan, in the order to mount them
using captured_sources = std::vector<captured_step>;

// the descriptors of every source
std::vector<int> descriptors_of(const captured_sources& sources) {
    std::vector<int> fds;
    for (const auto& s : sources) {
        for (const auto& fd : s.sources) {
            if (fd) {
                fds.push_back(fd.get());
            }
        }
    }
    return fds;
}

// The process that the squashfuse daemons are tied to, and end with:
//   command     the process that execs the command;
//   supervisor  the supervisor of --join, which outlives the command.
enum class daemon_owner { command, supervisor };

// What to mount (the entries of the plan, in the order it gives) and how.
struct mount_job {
    const uenv::mount_plan& plan;
    bool fuse_single_threaded;
};

// sqfs_ll_open(), but from an image that is already open: squashfuse would
// open it by path, inside the mount namespace that is being built, where an
// earlier --tmpfs or --bind-mount may hide it.
util::expected<sqfs_ll*, std::string> sqfs_ll_open_fd(int fd) {
    auto ll = static_cast<sqfs_ll*>(calloc(1, sizeof(sqfs_ll)));
    if (ll == nullptr) {
        return util::unexpected("unable to allocate memory");
    }
    // sqfs_init cleans up after itself on error
    if (auto err = sqfs_init(&ll->fs, fd, 0); err != SQFS_OK) {
        free(ll);
        switch (err) {
        case SQFS_BADFORMAT:
            return util::unexpected("not a squashfs image");
        case SQFS_BADVERSION:
            return util::unexpected("unsupported squashfs version");
        case SQFS_BADCOMP:
            return util::unexpected("unsupported squashfs compression");
        default:
            return util::unexpected(
                fmt::format("unable to read the image: {}", strerror(errno)));
        }
    }
    if (sqfs_ll_init(ll) != SQFS_OK) {
        sqfs_destroy(&ll->fs);
        free(ll);
        return util::unexpected("unable to initialise the file system");
    }
    return ll;
}

// Mount a squashfs image in the background (forked process), unmount the image
// when the parent process exits (shell is closed).
// Adapted from ll_main.c of squashfuse: see the top of this file.
//
// `image` is the open image, opened before anything was mounted.
//
// The daemon closes every descriptor that it does not need, and points stdin
// and stdout at /dev/null once the image is mounted: a process that reads the
// output of the command waits until nobody has it open for writing. A daemon
// that ends with the command keeps stderr, to report that the file system
// failed. A daemon of the supervisor can not, because it outlives the command.
//
// The image is mounted on the directory that the descriptor `mount_point` is
// open on (see uenv::open_mount_point), not on the path entry.mount.
// libfuse takes the mount point as a path, so the daemon makes that directory
// its working directory and mounts on ".": the one path that names a
// directory without a walk to it. fuse_daemonize() then moves the daemon to
// the root directory.
//
// Returns the pid of the forked daemon, which is PDEATHSIG-tied to the
// caller: the caller owns the mount's lifetime.
util::expected<pid_t, std::string> do_sqfs_ll_mount(const mount_pair& entry,
                                                    int image, int mount_point,
                                                    bool fuse_single_threaded,
                                                    image_role role,
                                                    daemon_owner owner) {
    spdlog::trace("do_sqfs_ll_mount");

    // the child process starts fuse, and informs this process via a pipe when
    // the image is mounted
    auto pid = util::fork_and_wait_ready([&](util::ready_fork& rf) {
        // only the exit of the parent ends this process
        block_signals();
        if (auto ok = rf.die_with_parent(SIGKILL); !ok) {
            child_fail(ok.error());
        }

        util::close_fds_except({STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO,
                                image, mount_point, rf.ready_fd()});

        if (::fchdir(mount_point) != 0) {
            child_fail(fmt::format("unable to enter the mount point: {}",
                                   strerror(errno)));
        }
        ::close(mount_point);

        // setup fuse_args: a dummy program name to make sqfs_ll_open happy,
        // and a read-only mount. On a writable mount the kernel invalidates
        // an inode's cached atime after every READ and READDIR, so the next
        // stat of that inode costs a GETATTR; a read-only mount keeps the
        // cached attributes valid.
        std::string dummy{"dummy"};
        std::string read_only{"-oro"};
        std::vector<char*> fuse_argv{const_cast<char*>(dummy.c_str()),
                                     const_cast<char*>(read_only.c_str()),
                                     nullptr};
        fuse_args args{.argc = 2, .argv = fuse_argv.data(), .allocated = 0};

        // define squashfs file system operations
        auto sqfs_ll_ops = make_fuse_lowlevel_options(role);

        auto opened = sqfs_ll_open_fd(image);
        if (!opened) {
            child_fail(opened.error());
        } else {
            auto ll = *opened;
            // startup fuse
            sqfs_ll_chan ch;
            sqfs_err sqfs_ret = sqfs_ll_mount(&ch, ".", &args, &sqfs_ll_ops,
                                              sizeof(sqfs_ll_ops), ll);
            if (sqfs_ret == SQFS_OK) {
                if (sqfs_ll_daemonize(true /*foreground*/) != -1) {
                    // No error is reported on the descriptors that are
                    // redirected after this. Not fatal if it fails.
                    auto detached =
                        owner == daemon_owner::supervisor
                            ? util::redirect_to_null(
                                  {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO})
                            : util::redirect_to_null(
                                  {STDIN_FILENO, STDOUT_FILENO});
                    if (!detached) {
                        spdlog::warn("fuse daemon could not detach stdio: {}",
                                     detached.error());
                    }

                    // inform parent process that sqfs has been mounted
                    if (auto ok = rf.notify_ready(); !ok) {
                        child_fail(ok.error());
                    }

                    // This process is normally killed inside the loop. The
                    // loop returns 0 when the image is unmounted.
                    int err;
                    if (!fuse_single_threaded) {
                        fuse_loop_config config{.clone_fd = 1,
                                                .max_idle_threads = 10};
                        err = fuse_session_loop_mt(ch.session, &config);
                    } else {
                        err = fuse_session_loop(ch.session);
                    }
                    // nonzero means the loop faulted (e.g. a pthread_create
                    // failure under a node's thread/process limits, an I/O
                    // error on /dev/fuse). Nothing waits on this child's exit
                    // status, so this log -- not the exit code -- is what's
                    // actually observable.
                    if (err != 0) {
                        spdlog::warn(
                            "fuse session loop exited with an error: {}", err);
                    }
                } else {
                    child_fail("daemonize failed");
                }
                sqfs_ll_destroy(ll);
                free(ll);

                // Rely on OS cleanup for the actual unmount, to avoid
                // additional synchronization when mounts are nested:
                // `sqfs_ll_unmount` would have to be executed in reverse
                // order. When this line is reached, the computational tasks
                // have already finished.
                // `sqfs_ll_unmount` doesn't fail, but it calls
                // `fuse_session_unmount`, which prints an error message
                // `fuse: failed to unmount ...: No such file or directory`
                //
                // sqfs_ll_unmount(&ch, entry.mount.c_str());
                //
                // Still free the `fuse_session` allocated by
                // `sqfs_ll_mount`/`fuse_session_new`, otherwise it leaks.
                fuse_session_destroy(ch.session);
            } else {
                switch (sqfs_ret) {
                case SQFS_ERR:
                    child_fail(fmt::format("SQFS_ERR {} ", strerror(errno)));
                case SQFS_BADFORMAT:
                    child_fail("SQFS_BADFORMAT (unsupported file format)");
                case SQFS_BADVERSION:
                    child_fail("SQFS_BADVERSION");
                case SQFS_BADCOMP:
                    child_fail("SQFS_BADCOMP");
                case SQFS_UNSUP:
                    child_fail("SQFS_UNSUP, unsupported feature");
                default:
                    child_fail("SQFS unknown failure");
                }
            }
        }
        fuse_opt_free_args(&args);
        _exit(0);
    });

    if (!pid) {
        return util::unexpected(fmt::format(
            "mounting squashfs image {} at {} failed: {}", entry.sqfs.string(),
            entry.mount.string(), pid.error()));
    }

    return pid;
}

// Open a squashfs image, so that a --tmpfs or --bind-mount that is mounted
// before it can not hide it from the fuse daemon.
util::expected<util::unique_fd, std::string>
open_image(const std::filesystem::path& sqfs) {
    // checked on the descriptor that the fuse daemon reads, and opened
    // without blocking if the path names a FIFO
    auto image = uenv::open_squashfs(sqfs);
    if (!image) {
        return util::unexpected(
            fmt::format("unable to open the squashfs image {}: {}",
                        sqfs.string(), image.error()));
    }
    return std::move(image.value());
}

// Make a detached, recursive copy of a --bind-mount source: the host's
// directory with its host submounts, but without any --sqfs, --tmpfs or
// --bind-mount. The copy is made nosuid, recursively.
util::expected<util::unique_fd, std::string>
copy_bind_source(const uenv::bindmount_pair& b) {
    // AT_RECURSIVE: a mount inherited from the parent namespace is locked
    // to its submounts, and can only be copied together with them
    util::unique_fd fd(
        ::open_tree(AT_FDCWD, b.src.c_str(),
                    OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC | AT_RECURSIVE));
    if (fd.get() < 0) {
        const int err = errno;
        return util::unexpected(fmt::format(
            "unable to copy the bind-mount source {}: {}{}", b.src.string(),
            strerror(err),
            err == ENOSYS ? " (open_tree needs Linux 5.2 or later)" : ""));
    }
    mount_attr attr{};
    attr.attr_set = MOUNT_ATTR_NOSUID;
    if (::mount_setattr(fd.get(), "", AT_EMPTY_PATH | AT_RECURSIVE, &attr,
                        sizeof(attr)) != 0) {
        const int err = errno;
        return util::unexpected(fmt::format(
            "unable to make the bind-mount source {} nosuid: {}{}",
            b.src.string(), strerror(err),
            err == ENOSYS ? " (mount_setattr needs Linux 5.12 or later)" : ""));
    }
    return fd;
}

// The sources of one entry of a plan (see captured_step).
struct capture_entry {
    using result = util::expected<std::vector<util::unique_fd>, std::string>;

    result operator()(const uenv::mount_pair& m) const {
        return all(std::vector{m.sqfs}, open_image);
    }
    result operator()(const uenv::image_stack& s) const {
        return all(s.sqfs, open_image);
    }
    result operator()(const uenv::bindmount_pair& b) const {
        return all(std::vector{b}, copy_bind_source);
    }
    result operator()(const uenv::tmpfs_mount&) const {
        return {};
    }

  private:
    template <typename T, typename F>
    static result all(const std::vector<T>& sources, const F& capture) {
        std::vector<util::unique_fd> fds;
        for (const auto& source : sources) {
            auto fd = capture(source);
            if (!fd) {
                return util::unexpected(fd.error());
            }
            fds.push_back(std::move(fd.value()));
        }
        return fds;
    }
};

// Take the source of every step of `req.plan` from the host, as it was before
// anything was mounted, for apply_mounts() (see open_image and copy_bind_source
// above). So this must be called after unshare_mount_map_root() and before
// any mount. Inside the user namespace this process has no more access to the
// host's files than the calling user.
util::expected<captured_sources, std::string>
capture_sources(const mount_job& req) {
    captured_sources sources;
    for (const auto& step : req.plan.steps()) {
        auto fds = std::visit(capture_entry{}, step.entry);
        if (!fds) {
            return util::unexpected(fds.error());
        }
        sources.push_back({.step = step, .sources = std::move(fds.value())});
    }
    return sources;
}

// Create the directory `path`, relative to the directory `root`, and the
// directories that are missing on the way to it.
util::expected<void, std::string>
create_directories_at(int root, const std::filesystem::path& path) {
    std::filesystem::path partial;
    for (const auto& name : path) {
        partial /= name;
        if (::mkdirat(root, partial.c_str(), 0777) != 0 && errno != EEXIST) {
            return util::unexpected(fmt::format(
                "create {}: {}", partial.string(), strerror(errno)));
        }
    }
    return {};
}

// Mount a new tmpfs on the directory that the descriptor `mount_point` is
// open on. The new mount API is used, not mount(2), because it takes the
// mount point as a descriptor.
//
// `directories` are created in the tmpfs, which is otherwise empty. They are
// relative to its root. This is done before the tmpfs is attached to the
// mount point: no path leads to it yet, and nothing can be created elsewhere.
util::expected<void, std::string>
mount_tmpfs_on(int mount_point, std::optional<std::uint64_t> size,
               const std::vector<std::filesystem::path>& directories) {
    auto error = [](const char* what) {
        return util::unexpected(fmt::format("{}: {}", what, strerror(errno)));
    };
    util::unique_fd fs{::fsopen("tmpfs", FSOPEN_CLOEXEC)};
    if (!fs) {
        return error("fsopen");
    }
    if (::fsconfig(fs.get(), FSCONFIG_SET_STRING, "mode", "0755", 0) != 0) {
        return error("fsconfig mode");
    }
    if (size && ::fsconfig(fs.get(), FSCONFIG_SET_STRING, "size",
                           std::to_string(size.value()).c_str(), 0) != 0) {
        return error("fsconfig size");
    }
    if (::fsconfig(fs.get(), FSCONFIG_CMD_CREATE, nullptr, nullptr, 0) != 0) {
        return error("fsconfig create");
    }
    util::unique_fd mnt{::fsmount(fs.get(), FSMOUNT_CLOEXEC,
                                  MOUNT_ATTR_NOSUID | MOUNT_ATTR_NODEV)};
    if (!mnt) {
        return error("fsmount");
    }
    for (const auto& d : directories) {
        if (auto r = create_directories_at(mnt.get(), d); !r) {
            return r;
        }
    }
    if (::move_mount(mnt.get(), "", mount_point, "",
                     MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_EMPTY_PATH) != 0) {
        return error("move_mount");
    }
    return {};
}

// The mount points in `plan` that are inside another requested mount: the
// destination of that mount, with the mount points it provides, relative to it.
std::map<std::filesystem::path, std::vector<std::filesystem::path>>
provided_mount_points(const uenv::mount_plan& plan) {
    std::map<std::filesystem::path, std::vector<std::filesystem::path>> result;
    for (const auto& step : plan.steps()) {
        if (step.provider) {
            const auto& outer = uenv::destination_of(step.provider.value());
            result[outer].push_back(
                uenv::destination_of(step.entry).lexically_relative(outer));
        }
    }
    return result;
}

// Mount every step of `sources`, in order: that is the order of the plan, in
// which a parent destination is always mounted before anything nested under
// it, whichever flag either came from. Each squashfs image is mounted by its
// own fuse daemon, PDEATHSIG-tied to this process, whose pid is returned.
//
// Every mount is made on a descriptor of its mount point, not on a path. The
// mount point is opened when its turn comes, in the tree as the earlier
// mounts have left it (uenv::open_mount_point), so the directory that was
// checked is the directory that is mounted on.
//
// A mount point inside a --tmpfs is created together with the tmpfs. One on
// the host, inside a squashfs image or inside a --bind-mount is never created:
// it must already exist on the host, in the image, or in the bind mount's
// source.
//
// Every image and bind source is the one in `sources` (see capture_sources),
// taken from the host before anything was mounted.
//
// On failure the daemons started so far are killed.
util::expected<std::vector<pid_t>, std::string>
apply_mounts(const mount_job& req, const captured_sources& sources,
             daemon_owner owner) {
    std::vector<pid_t> daemons;
    auto fail = [&daemons](std::string msg)
        -> util::expected<std::vector<pid_t>, std::string> {
        for (auto pid : daemons) {
            ::kill(pid, SIGKILL);
        }
        return util::unexpected(std::move(msg));
    };

    auto provided = provided_mount_points(req.plan);
    std::vector<uenv::made_mount> made;

    for (const auto& s : sources) {
        const auto& entry = s.step.entry;
        const auto& dst = uenv::destination_of(entry);

        const auto mount_point = uenv::open_mount_point(dst);
        if (!mount_point) {
            // the path can be a directory on the host and still be missing
            // inside the mount that covers it
            const auto& provider = s.step.provider;
            return fail(
                provider
                    ? fmt::format(
                          "{} (inside the mount on {})", mount_point.error(),
                          uenv::destination_of(provider.value()).string())
                    : mount_point.error());
        }

        switch (uenv::kind_of(entry)) {
        case uenv::mount_kind::sqfs: {
            auto pid = do_sqfs_ll_mount(
                std::get<uenv::mount_pair>(entry), s.sources.front().get(),
                mount_point->get(), req.fuse_single_threaded,
                image_role::single, owner);
            if (!pid) {
                return fail(pid.error());
            }
            daemons.push_back(*pid);
            break;
        }
        case uenv::mount_kind::sqfs_stack: {
            const auto& stack = std::get<uenv::image_stack>(entry);
            auto mount_layer = [&](std::size_t i, const std::string& path)
                -> util::expected<void, std::string> {
                const util::unique_fd layer{
                    ::open(path.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC)};
                if (!layer) {
                    return util::unexpected(
                        fmt::format("unable to open the directory of a layer "
                                    "at {}: {}",
                                    dst.string(), strerror(errno)));
                }
                auto pid = do_sqfs_ll_mount(
                    {.sqfs = stack.sqfs[i], .mount = stack.mount},
                    s.sources[i].get(), layer.get(), req.fuse_single_threaded,
                    image_role::layer, owner);
                if (!pid) {
                    return util::unexpected(pid.error());
                }
                daemons.push_back(*pid);
                return {};
            };
            if (auto r = uenv::mount_stack(dst, mount_point->get(),
                                           stack.sqfs.size(), mount_layer);
                !r) {
                return fail(r.error());
            }
            break;
        }
        case uenv::mount_kind::bind_mount: {
            const auto& bind = std::get<uenv::bindmount_pair>(entry);
            spdlog::trace("move_mount({}, {})", bind.src.string(),
                          bind.dst.string());
            if (::move_mount(
                    s.sources.front().get(), "", mount_point->get(), "",
                    MOVE_MOUNT_F_EMPTY_PATH | MOVE_MOUNT_T_EMPTY_PATH) != 0) {
                return fail(fmt::format("bind mount {} at {} failed: {}",
                                        bind.src.string(), bind.dst.string(),
                                        strerror(errno)));
            }
            break;
        }
        case uenv::mount_kind::tmpfs: {
            const auto& tmpfs = std::get<uenv::tmpfs_mount>(entry);
            spdlog::trace("tmpfs on {}", tmpfs.mount.string());
            if (auto r = mount_tmpfs_on(mount_point->get(), tmpfs.size,
                                        provided[dst]);
                !r) {
                return fail(fmt::format("tmpfs mount at {} failed: {}",
                                        tmpfs.mount.string(), r.error()));
            }
            break;
        }
        }

        auto m = uenv::record_mount(dst);
        if (!m) {
            return fail(m.error());
        }
        made.push_back(std::move(m.value()));
    }

    if (auto r = uenv::check_visible(made); !r) {
        return fail(r.error());
    }
    return daemons;
}

// Mount everything in `req` (forking one squashfuse daemon per image), report
// readiness to the task that forked this process, then sleep until killed.
[[noreturn]] void supervisor_main(util::ready_fork& rf, const mount_job& req,
                                  const captured_sources& sources) {
    // Deliberately no PR_SET_PDEATHSIG: this process must outlive the task
    // that forked it, which goes on to exec the user's command.
    //
    // Slurm ends it instead. --join only exists inside a job step, every
    // process a step creates is in the step's cgroup, and slurmstepd SIGKILLs
    // whatever is left in that cgroup once the last task exits. The mount's
    // lifetime is therefore the step's lifetime on this node. So never
    // setsid() or otherwise leave that cgroup.
    //
    // Block the signals Slurm sends the step first: on a time limit or
    // scancel it signals the whole cgroup, then gives the ranks KillWait
    // seconds to shut down. Dying on that SIGTERM would unmount under ranks
    // that are still flushing or checkpointing.
    block_signals();

    // This process outlives the task that forked it, so it and the daemons can
    // not keep any of the task's descriptors: whoever is at the other end of a
    // pipe would wait for the end of the step.
    auto keep = descriptors_of(sources);
    keep.insert(keep.end(),
                {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO, rf.ready_fd()});
    util::close_fds_except(std::move(keep));

    auto daemons = apply_mounts(req, sources, daemon_owner::supervisor);
    if (!daemons) {
        child_fail(daemons.error());
    }
    // every bind source is attached and every daemon has its own image fd:
    // this process, which lives as long as the step, needs none of them
    for (int fd : descriptors_of(sources)) {
        ::close(fd);
    }

    spdlog::info("mount supervisor {} owns {} mount(s) in cgroup {}", getpid(),
                 daemons->size(), util::current_cgroup().value_or("<unknown>"));

    // Point fds 0-2 at /dev/null, as the daemons did (see do_sqfs_ll_mount).
    // Only now: every mount is up and any error already reported. Not fatal
    // if it fails.
    if (auto r = util::redirect_to_null(
            {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO});
        !r) {
        spdlog::warn("mount supervisor could not detach stdio: {}", r.error());
    }

    if (auto ok = rf.notify_ready(); !ok) {
        // the daemons end with this process
        child_fail(ok.error());
    }

    while (true) {
        pause();
    }
}

// Fork the supervisor that owns the mounts and block until it reports every
// image mounted. Must be called after unshare_mount_map_root(), so that the
// supervisor and its daemons live in the namespaces the mounts belong to.
util::expected<void, std::string>
fork_mount_supervisor(const mount_job& req, const captured_sources& sources) {
    auto pid = util::fork_and_wait_ready(
        [&](util::ready_fork& rf) { supervisor_main(rf, req, sources); });
    if (!pid) {
        return util::unexpected(
            fmt::format("mount supervisor failed: {}", pid.error()));
    }

    return {};
}

util::expected<void, std::string> unshare_and_mount(const mount_job& req) {
    if (auto r = unshare_mount_map_root(); !r) {
        return r;
    }
    // open fd to sqfs, open_tree for bind-mounts
    auto sources = capture_sources(req);
    if (!sources) {
        return util::unexpected(sources.error());
    }
    if (auto r = apply_mounts(req, *sources, daemon_owner::command); !r) {
        return util::unexpected(r.error());
    }
    return {};
}

util::expected<void, std::string>
mount_and_join_ns(const std::string& tag, int ntasks,
                  const uenv::mount_plan& plan, bool fuse_single_threaded,
                  uid_t uid, gid_t gid) {
    // capture the caller's dumpable state before unshare_and_mount forces it
    // on, so that lock_down can restore it once the mounts are ready.
    // Any non-zero result (SUID_DUMP_USER or SUID_DUMP_ROOT) counts as
    // "dumpable"; only SUID_DUMP_DISABLE (0) means lock_down must turn it
    // back off.
    const int dumpable = prctl(PR_GET_DUMPABLE);
    if (dumpable < 0) {
        return util::unexpected(
            fmt::format("prctl(PR_GET_DUMPABLE) failed: {}", strerror(errno)));
    }
    const bool dumps_allowed = dumpable != 0;

    const mount_job req{.plan = plan,
                        .fuse_single_threaded = fuse_single_threaded};

    // No image, pipe or fuse device may get the number of a standard
    // descriptor: the daemons point those at /dev/null.
    if (auto r = util::reserve_standard_fds(); !r) {
        return r;
    }

    if (ntasks == 1) {
        // no peers to join, just mount and drop privileges
        if (auto r = unshare_and_mount(req); !r) {
            return r;
        }
        if (auto r = map_effective_user(uid, gid); !r) {
            return r;
        }
        return lock_down(dumps_allowed);
    }

    auto barrier = util::proc_barrier::create(tag, ntasks);
    if (!barrier) {
        return util::unexpected(barrier.error());
    }

    if (barrier->is_leader()) {
        if (auto r = unshare_mount_map_root(); !r) {
            return r;
        }
        auto sources = capture_sources(req);
        if (!sources) {
            return util::unexpected(sources.error());
        }

        // A supervisor process owns the mounts, not this process: this
        // process execs the user's command, and the leader is an arbitrary
        // rank, so tying the daemons here would take the mount away from
        // every other rank on the node when that one rank's command returns.
        if (!req.plan.has_images()) {
            // only --tmpfs and --bind-mount: kernel mounts, which live as long
            // as the mount namespace does, and every follower joins it below.
            // There is no daemon to own, so no supervisor.
            if (auto r = apply_mounts(req, *sources, daemon_owner::command);
                !r) {
                return util::unexpected(r.error());
            }
        } else if (!daemon_process_will_cleanup()) {
            spdlog::warn(
                "squashfuse daemon will not get cleaned up automatically.");
            if (auto r = apply_mounts(req, *sources, daemon_owner::command);
                !r) {
                return util::unexpected(r.error());
            }
        } else if (auto r = fork_mount_supervisor(req, *sources); !r) {
            return r;
        }

        // exit fake-root. Note: this does its own unshare(CLONE_NEWUSER |
        // CLONE_NEWNS), so it moves us into a *new* mount namespace (a copy
        // of the current one) -- the other tasks must join this final
        // namespace, not the one from before this call, so ready() below
        // must come after it.
        if (auto r = map_effective_user(uid, gid); !r) {
            return r;
        }

        // publish our pid and release the tasks blocked in the barrier so
        // they can join our (now final) namespaces *before* we lock down
        // below.
        if (auto r = barrier->ready(); !r) {
            return r;
        }

        // wait until every other local task has finished joining our
        // namespaces -- only then is it safe to change our dumpable state --
        // and tell them whether all of them did: either every task goes on,
        // or none does.
        if (auto r = barrier->wait_peers(); !r) {
            return r;
        }

    } else {
        // setns() into a mount namespace drops the working directory: the
        // cwd this process holds belongs to the namespace it is leaving, and
        // the kernel leaves it sitting on the new namespace's root instead.
        // Every relative path the command was given -- `./a.out`, the usual
        // way a job names its binary -- would then resolve against "/" in
        // the followers while resolving normally in the leader. Capture it
        // before the join so it can be restored after.
        const auto cwd = util::cwd();

        // the leader publishes the PID that entered the squashfs namespace,
        // so joining its namespaces gives us the same view
        auto r = util::join_namespaces(barrier->leader_pid(),
                                       barrier->leader_start_time());

        // Tell the leader whether the join worked, whatever happened, so that
        // it isn't left waiting out the barrier timeout. Then wait for its
        // verdict: no peer goes on unless every one of them joined.
        auto verdict = barrier->signal_done(r.has_value());
        if (!r) {
            return r;
        }
        if (!verdict) {
            return verdict;
        }

        // restore the working directory inside the joined namespace. Not
        // fatal if it fails: the command may not care about its cwd, and
        // failing the whole task would be a worse outcome than the warning.
        if (!cwd) {
            spdlog::warn("unable to determine the working directory to "
                         "restore after joining the mount namespace");
        } else {
            std::error_code ec;
            std::filesystem::current_path(*cwd, ec);
            if (ec) {
                spdlog::warn("unable to restore the working directory {}: {}",
                             cwd->string(), ec.message());
            }
        }
    }

    // drop capabilities for every process
    return lock_down(dumps_allowed);
}
} // namespace rootless
} // namespace uenv
