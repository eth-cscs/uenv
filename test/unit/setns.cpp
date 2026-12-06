// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <dirent.h>
#include <sched.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <string>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <util/setns.h>

// process_start_time() is how join_namespaces() tells a process from a later
// one with the same pid: it must not change while a process lives, and must
// fail once the process is gone.

TEST_CASE("process_start_time is stable for a live process", "[setns]") {
    auto a = util::process_start_time(getpid());
    REQUIRE(a);
    auto b = util::process_start_time(getpid());
    REQUIRE(b);
    REQUIRE(a.value() == b.value());
}

TEST_CASE("process_start_time fails once a process has exited", "[setns]") {
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        _exit(0);
    }
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    // reaped, so /proc/pid is gone -- too soon for the kernel to have
    // recycled the pid onto a new process of its own.
    REQUIRE_FALSE(util::process_start_time(pid));
}

// A start time that does not match stands in for a process that exited and
// whose pid was given to another process. The check is made before setns(),
// so this needs no namespaces.
TEST_CASE("join_namespaces refuses a pid whose start time does not match",
          "[setns]") {
    auto start = util::process_start_time(getpid());
    REQUIRE(start);
    REQUIRE_FALSE(util::join_namespaces(getpid(), start.value() + 1));
}

TEST_CASE("join_namespaces refuses a process that has exited", "[setns]") {
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        _exit(0);
    }
    REQUIRE(waitpid(pid, nullptr, 0) == pid);
    REQUIRE_FALSE(util::join_namespaces(pid, 0));
}

namespace {

ino_t ns_inode(pid_t pid, const char* ns) {
    struct stat st{};
    if (stat(fmt::format("/proc/{}/ns/{}", pid, ns).c_str(), &st) != 0) {
        return 0;
    }
    return st.st_ino;
}

// true if a descriptor of this process refers to a namespace or a process
bool holds_namespace_or_pidfd() {
    DIR* d = opendir("/proc/self/fd");
    if (d == nullptr) {
        return true;
    }
    bool found = false;
    while (auto* e = readdir(d)) {
        char buf[256] = {};
        auto path = fmt::format("/proc/self/fd/{}", e->d_name);
        auto n = readlink(path.c_str(), buf, sizeof(buf) - 1);
        if (n <= 0) {
            continue;
        }
        std::string target(buf, n);
        if (target.starts_with("user:") || target.starts_with("mnt:") ||
            target == "anon_inode:[pidfd]") {
            found = true;
        }
    }
    closedir(d);
    return found;
}

} // namespace

// The joining process is a child, so that the test process stays in its own
// namespaces. Needs unprivileged user namespaces.
TEST_CASE("join_namespaces joins the user and mount namespaces", "[setns]") {
    int ready[2];
    int go[2];
    REQUIRE(pipe(ready) == 0);
    REQUIRE(pipe(go) == 0);

    pid_t leader = fork();
    REQUIRE(leader >= 0);
    if (leader == 0) {
        close(ready[0]);
        close(go[1]);
        char ok = unshare(CLONE_NEWUSER | CLONE_NEWNS) == 0 ? 'y' : 'n';
        (void)!write(ready[1], &ok, 1);
        char c;
        (void)!read(go[0], &c, 1);
        _exit(0);
    }
    close(ready[1]);
    close(go[0]);

    char ok = 'n';
    REQUIRE(read(ready[0], &ok, 1) == 1);
    close(ready[0]);
    if (ok != 'y') {
        close(go[1]);
        waitpid(leader, nullptr, 0);
        SKIP("unprivileged user namespaces are not available");
    }

    const auto start = util::process_start_time(leader);
    const ino_t user = ns_inode(leader, "user");
    const ino_t mnt = ns_inode(leader, "mnt");
    REQUIRE(start);
    REQUIRE(user != ns_inode(getpid(), "user"));
    REQUIRE(mnt != ns_inode(getpid(), "mnt"));

    pid_t joiner = fork();
    REQUIRE(joiner >= 0);
    if (joiner == 0) {
        if (!util::join_namespaces(leader, start.value())) {
            _exit(1);
        }
        if (ns_inode(getpid(), "user") != user) {
            _exit(2);
        }
        if (ns_inode(getpid(), "mnt") != mnt) {
            _exit(3);
        }
        if (holds_namespace_or_pidfd()) {
            _exit(4);
        }
        _exit(0);
    }

    int status = 0;
    REQUIRE(waitpid(joiner, &status, 0) == joiner);
    close(go[1]);
    waitpid(leader, nullptr, 0);

    REQUIRE(WIFEXITED(status));
    INFO("1: join failed, 2: user namespace, 3: mount namespace, 4: a "
         "descriptor was left open");
    REQUIRE(WEXITSTATUS(status) == 0);
}
