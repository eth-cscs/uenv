// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

#include <catch2/catch_all.hpp>
#include <fmt/format.h>

#include <util/detach.h>
#include <util/fs.h>

namespace {

// wait up to `timeout` for `path` to exist
bool wait_for(const std::filesystem::path& path,
              std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (std::filesystem::exists(path)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// whether the process `pid` is running: a zombie is not, which the orphan
// stays in a container whose init does not reap it
bool alive(pid_t pid) {
    if (::kill(pid, 0) != 0) {
        return false;
    }
    std::ifstream stat(fmt::format("/proc/{}/stat", pid));
    std::string line;
    std::getline(stat, line);
    const auto state = line.rfind(')');
    return state == std::string::npos || state + 2 >= line.size() ||
           line[state + 2] != 'Z';
}

} // namespace

TEST_CASE("spawn_detached", "[detach]") {
    namespace fs = std::filesystem;
    using namespace std::chrono_literals;
    const auto dir = *util::make_temp_dir();

    SECTION("does not wait for the work") {
        const auto start = std::chrono::steady_clock::now();
        util::spawn_detached(
            [&] {
                std::this_thread::sleep_for(1s);
                std::ofstream(dir / "done") << "done";
            },
            10s);
        REQUIRE(std::chrono::steady_clock::now() - start < 500ms);
        REQUIRE(!fs::exists(dir / "done"));
        REQUIRE(wait_for(dir / "done", 5s));
    }
    SECTION("holds none of the caller's descriptors") {
        // the read end of a pipe sees EOF once every write end is closed,
        // as a shell reading the output of $(...) does
        int fds[2];
        REQUIRE(::pipe(fds) == 0);
        util::spawn_detached(
            [&] {
                std::this_thread::sleep_for(2s);
                std::ofstream(dir / "done") << "done";
            },
            10s);
        ::close(fds[1]);
        const auto start = std::chrono::steady_clock::now();
        char c;
        REQUIRE(::read(fds[0], &c, 1) == 0);
        REQUIRE(std::chrono::steady_clock::now() - start < 500ms);
        ::close(fds[0]);
        REQUIRE(wait_for(dir / "done", 5s));
    }
    SECTION("is killed after the limit") {
        util::spawn_detached(
            [&] {
                std::ofstream(dir / "pid") << ::getpid();
                // SIGALRM is not delivered while blocked in the caller
                ::pause();
                std::ofstream(dir / "done") << "done";
            },
            1s);
        REQUIRE(wait_for(dir / "pid", 5s));
        pid_t pid = 0;
        // the file can be seen before it has been written
        for (int i = 0; i < 100 && pid == 0; ++i) {
            std::ifstream(dir / "pid") >> pid;
            std::this_thread::sleep_for(10ms);
        }
        REQUIRE(pid > 0);
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (alive(pid) && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(50ms);
        }
        REQUIRE(!alive(pid));
        REQUIRE(!fs::exists(dir / "done"));
    }

    fs::remove_all(dir);
}

TEST_CASE("redirect_to_null", "[detach]") {
    // a pipe stands in for a standard descriptor
    int fds[2];
    REQUIRE(::pipe(fds) == 0);
    REQUIRE(util::redirect_to_null({fds[1]}));

    // the write end was the only one: the read end sees EOF, and what is
    // written to the descriptor is discarded
    char c = 'x';
    REQUIRE(::write(fds[1], &c, 1) == 1);
    REQUIRE(::read(fds[0], &c, 1) == 0);

    ::close(fds[0]);
    ::close(fds[1]);

    // a descriptor that can't be the target of dup2
    REQUIRE(!util::redirect_to_null({-1}));
}

TEST_CASE("close_fds_except", "[detach]") {
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        auto is_open = [](int fd) { return ::fcntl(fd, F_GETFD) >= 0; };
        int fds[5];
        for (int& fd : fds) {
            fd = ::open("/dev/null", O_RDONLY);
        }
        // unordered, with a duplicate and with adjacent descriptors
        util::close_fds_except({fds[3], fds[1], 2, fds[2], fds[1]});
        const bool ok = !is_open(0) && !is_open(1) && is_open(2) &&
                        !is_open(fds[0]) && is_open(fds[1]) &&
                        is_open(fds[2]) && is_open(fds[3]) && !is_open(fds[4]);
        ::_exit(ok ? 0 : 1);
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
}

TEST_CASE("reserve_standard_fds", "[detach]") {
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        ::close(0);
        ::close(2);
        const int flags = ::fcntl(1, F_GETFD);
        if (!util::reserve_standard_fds()) {
            ::_exit(1);
        }
        // the closed ones are open and close-on-exec, the other is unchanged
        ::_exit(::fcntl(0, F_GETFD) == FD_CLOEXEC &&
                        ::fcntl(2, F_GETFD) == FD_CLOEXEC &&
                        ::fcntl(1, F_GETFD) == flags
                    ? 0
                    : 2);
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
}
