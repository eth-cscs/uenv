// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include "util/expected.h"
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <linux/capability.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include <fmt/core.h>
#include <fmt/ranges.h>
#include <fmt/std.h>
#include <spdlog/spdlog.h>

#include <argparse/argparse.h>
#include <uenv/config.h>
#include <uenv/log.h>
#include <uenv/mount.h>
#include <uenv/mount_kernel.h>
#include <uenv/parse.h>
#include <util/color.h>
#include <util/envvars.h>
#include <util/privilege.h>
#include <util/shell.h>

namespace {

namespace {

// the command line arguments
struct squashfs_mount_args {
    bool print_version = false;
    int verbosity = 0;
    std::optional<std::string> raw_mounts;
    std::optional<std::vector<std::string>> commands;
};

} // namespace

// The calling user's real ids, recorded before any privilege change so that
// an exit can give up root.
std::optional<util::ids> caller_ids;

// Give up root for good, as the exec path does. The result of the drop is not
// checked, as this is only called on the way out, where there is nothing left
// to protect.
void drop_to_caller() {
    if (caller_ids) {
        [[maybe_unused]] auto r = util::drop_privileges(caller_ids.value());
    }
}

// Exit without exec'ing a command.
//
// The only exits that do not exec are --version and errors, and both are
// reached with root still available from the saved set-user-id. Give it up
// exactly as the exec path does, so that the process ends as an ordinary one
// of the caller: a sanitizer build runs its leak check at exit, and the
// check can only attach to such a process.
[[noreturn]] void exit_as_caller(int code) {
    drop_to_caller();
    exit(code);
}

// Print a formatted error message and exit with return code 1.
//
// The message is written as the caller, and with fwrite, which reports an
// error instead of throwing one as fmt::print does. A write to stderr fails
// when the caller closed it: glibc then points descriptor 2 of a setuid
// program at /dev/null, opened for reading only. It blocks while a pipe is
// full, and a process that the caller can't signal must not be left waiting.
template <typename... T>
[[noreturn]] void error_and_exit(fmt::format_string<T...> fmt, T&&... args) {
    const auto message =
        fmt::format("{}: {}\n", ::color::red("error"),
                    fmt::vformat(fmt, fmt::make_format_args(args...)));
    drop_to_caller();
    std::fwrite(message.data(), 1, message.size(), stderr);
    exit(1);
}

//
// why squashfs-mount can't mount
//

constexpr const char* in_user_namespace =
    "squashfs-mount is running in a user namespace (in a container, for "
    "example), where its setuid bit has no effect";

// The reason that the setuid bit did not make this process root: for a caller
// that is not root itself. The bit has to be there before a nosuid mount or
// no_new_privs can be what stops it.
std::string why_not_setuid_root() {
    struct stat st{};
    if (stat("/proc/self/exe", &st) != 0) {
        return "squashfs-mount is not installed setuid root (mode 4755, owned "
               "by root)";
    }
    if ((st.st_mode & S_ISUID) == 0 || st.st_uid != 0) {
        return fmt::format("squashfs-mount is not installed setuid root (mode "
                           "4755, owned by root): it has mode {:04o} and is "
                           "owned by uid {}",
                           st.st_mode & 07777, st.st_uid);
    }
    struct statvfs fs{};
    if (statvfs("/proc/self/exe", &fs) == 0 && (fs.f_flag & ST_NOSUID) != 0) {
        return "squashfs-mount is on a file system that is mounted nosuid, so "
               "its setuid bit has no effect";
    }
    if (util::no_new_privs()) {
        return "no_new_privs is set for this process, so the setuid bit of "
               "squashfs-mount has no effect (squashfs-mount and uenv run set "
               "it for the command that they run, and so do some container "
               "runtimes)";
    }
    return "the setuid bit of squashfs-mount had no effect";
}

// The first capability that mounting needs and that the bounding set of this
// process lacks, if any.
std::optional<std::string> missing_capability() {
    const std::pair<int, const char*> needed[] = {
        {CAP_SYS_ADMIN, "CAP_SYS_ADMIN"},
        {CAP_SETUID, "CAP_SETUID"},
        {CAP_SETGID, "CAP_SETGID"},
    };
    for (const auto& [capability, name] : needed) {
        if (!util::in_capability_bounding_set(capability)) {
            return name;
        }
    }
    return std::nullopt;
}

} // namespace

// squashfs-mount --sqfs=file:mount[,file:mount] -- cmd [args]
//
// --version --verbose=2, -v, -vv, -vvv
int main(int argc, char** argv, char** envp) {
    //
    // Capture the environment variables
    //

    const auto calling_env = envvars::state(envp);

    // read the ids before performing any privilege/namespace changes
    const auto caller = util::current_ids();
    if (!caller) {
        error_and_exit("{}", caller.error());
    }
    caller_ids = caller->real;

    //
    // Drop the effective uid to the calling user
    //

    // A setuid-root binary starts with euid 0. Everything below - argument
    // parsing, mount-list validation, and above all opening the caller's
    // squashfs images - is then done with the caller's own authority, so the
    // kernel decides at open(2) whether this user may read this image. Root
    // privilege is needed only for the loop device and mount(2) syscalls, and
    // util::become_root() reclaims it there from the saved set-user-id.
    //
    // Only the uid moves. This binary is setuid but not setgid, so the egid
    // and the supplementary groups are already the caller's: the access check
    // requires them, and the exec'd command keeps them. Do not add
    // setegid()/setgroups() here.
    if (caller->effective.gid != caller->real.gid) {
        error_and_exit("refusing to run: squashfs-mount must not be installed "
                       "setgid (egid {} is not the calling gid {})",
                       caller->effective.gid, caller->real.gid);
    }
    // Record whether root can be reclaimed later, while the effective uid
    // still shows it. Only mounting requires root, so a binary that is not
    // installed setuid can still run a command with no images: the check is
    // made when a mount is requested.
    const bool can_become_root =
        caller->effective.uid == 0 || caller->real.uid == 0;
    if (auto r = util::set_effective_uid(caller->real.uid); !r) {
        // in a user namespace that does not map the caller, its uid is unmapped
        // and can not be set
        if (!util::in_initial_user_namespace()) {
            error_and_exit("{} ({})", in_user_namespace, r.error());
        }
        error_and_exit("{}", r.error());
    }

    //
    // Command line argument parsing
    //

    argparse::command_builder<squashfs_mount_args> builder(
        "squashfs-mount", fmt::format("squashfs-mount {}", UENV_VERSION));
    builder.add_flag({'v', "verbose"}, &squashfs_mount_args::verbosity,
                     "enable verbose output");
    builder.add_flag("version", &squashfs_mount_args::print_version,
                     "print version");
    builder
        .add_option("sqfs", &squashfs_mount_args::raw_mounts,
                    "squashfs images to mount at DST: images with the same DST "
                    "are stacked, with the last one on top")
        .metavar("IMG:DST,...")
        .complete(argparse::completion::custom("mount_list"));
    builder
        .add_rest("commands", &squashfs_mount_args::commands,
                  "the command to run, including with arguments")
        .complete(argparse::completion::command());
    const argparse::program<squashfs_mount_args> cli(std::move(builder));

    const auto command_line = cli.parse(argc, argv);
    if (!command_line) {
        error_and_exit("{}", command_line.error().message);
    }
    if (command_line->help_requested()) {
        fmt::print("{}", command_line->help());
        exit_as_caller(0);
    }
    const auto& args = command_line->globals();
    const bool print_version = args.print_version;
    const int verbosity = args.verbosity;
    const auto& raw_mounts = args.raw_mounts;
    const auto& commands = args.commands;

    //
    // print version and quit if --version flag was used
    //

    if (print_version) {
        fmt::println("{}", UENV_VERSION);
        exit_as_caller(0);
    }

    //
    // check that required arguments have been set.
    //
    if (!commands) {
        error_and_exit("no command given");
    }

    //
    // set logging level
    //

    // By default there is no logging to the console
    // The level of logging is increased by adding --verbose
    spdlog::level::level_enum console_log_level = spdlog::level::off;
    if (verbosity == 1) {
        console_log_level = spdlog::level::info;
    } else if (verbosity == 2) {
        console_log_level = spdlog::level::debug;
    } else if (verbosity >= 3) {
        console_log_level = spdlog::level::trace;
    }
    // note: syslog uses level::info to capture key events
    uenv::init_log(console_log_level);

    //
    // parse the mounts, then validate and order them
    //

    const auto request = uenv::parse_mount_request(raw_mounts);
    if (!request) {
        error_and_exit("{}", request.error());
    }
    const auto plan = uenv::mount_plan::create(request.value(),
                                               uenv::shared_mount_point::stack);
    if (!plan) {
        error_and_exit("{}", plan.error());
    }
    const std::string uenv_mount_list =
        fmt::format("{}", fmt::join(plan->images(), ","));

    spdlog::info("uenv_mount_list {}", uenv_mount_list);
    spdlog::info("commands ['{}']", fmt::join(*commands, "', '"));

    //
    // open the images, still as the calling user
    //

    // This is the access check: the images are opened here, before any
    // privilege is reclaimed, and it is these descriptors - not the paths -
    // that are bound to the loop devices further down.
    std::vector<uenv::opened_step> images;
    if (plan->has_images()) {
        auto r = uenv::open_images(plan.value());
        if (!r) {
            error_and_exit("{}", r.error());
        }
        images = std::move(r).value();
    }

    //
    // mount the squashfs images with the kernel squashfs driver:
    //  * become the real root user and unshare the mount namespace, so that
    //    the images can be mounted;
    //  * attach each image to a loop device and mount it with mount(2), on a
    //    mount point that is looked up with the caller's authority;
    //  * drop back to the calling user and disallow gaining new privileges.
    //
    if (!images.empty()) {
        // Name the cause when root, or what root needs, is out of reach: the
        // syscalls that would fail report only EPERM or EINVAL. In a user
        // namespace a caller can be root there and still not mount.
        if (!util::in_initial_user_namespace()) {
            error_and_exit("unable to mount: {}", in_user_namespace);
        }
        if (!can_become_root) {
            error_and_exit("unable to mount: {}", why_not_setuid_root());
        }
        if (auto name = missing_capability()) {
            error_and_exit("unable to mount: squashfs-mount needs {}, which "
                           "is not in the capability bounding set of this "
                           "process (a container can remove it)",
                           name.value());
        }
        if (auto r = util::become_root(); !r) {
            error_and_exit("{}", r.error());
        }
        if (auto r = uenv::unshare_mount_namespace(); !r) {
            error_and_exit("{}", r.error());
        }
        if (auto r = uenv::do_mount(
                images, {.id = caller->real, .groups = caller->groups});
            !r) {
            error_and_exit("mount failed: {}", r.error());
        }
        // the mounts hold their own references to the backing files now: after
        // LOOP_CONFIGURE the kernel keeps a reference, and LO_FLAGS_AUTOCLEAR
        // releases the loop device when the mount goes away.
        images.clear();
    } else {
        spdlog::warn("nothing mounted (no --sqfs flag provided)");
    }

    // Give up root for good before the exec. The saved uid is 0 on both paths,
    // and the real uid is also 0 after mounting.
    if (auto r = util::drop_privileges(caller->real); !r) {
        error_and_exit("{}", r.error());
    }

    //
    // Generate the runtime environment variables
    //

    envvars::state runtime_env{};

    // forward all environment variables not prefixed with SQFSMNT_FWD_
    for (auto& [name, v] : calling_env.variables()) {
        if (!name.starts_with("SQFSMNT_FWD_")) {
            // use forward instead of set, becase set drops environment
            // variables that do not have valid POSIX compliant names.
            // In this context we need to tolerate all possible names to fully
            // reproduce the calling environment.
            // For example: bash function exports do not follow the POSIX
            // standard.

            runtime_env.forward(name, v);
        }
    }
    // add the forwarded variables in a second loop, in case a variable with the
    // same name was already in the calling environment.
    for (auto& [name, v] : calling_env.variables()) {
        if (name.starts_with("SQFSMNT_FWD_")) {
            // use set, which will still drop environment variables with invalid
            // names, because an invalid name in this context is certainly a bug
            // in the caller.
            runtime_env.set(name.substr(12), v);
        }
    }

    runtime_env.set("UENV_MOUNT_LIST", uenv_mount_list);

    auto cenv = runtime_env.c_env();
    auto error = util::exec(*commands, cenv);

    // it is always an error if this code is executed, because that implies that
    // execvp failed.
    envvars::c_env_free(cenv);
    error_and_exit("{}", error.message);

    return error.rcode;
}
