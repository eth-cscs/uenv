// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <filesystem>

#include <unistd.h>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <util/fs.h>
#include <util/subprocess.h>

namespace matchers = Catch::Matchers;

TEST_CASE("error", "[subprocess]") {
    // test that execve error is handled correctly by running an binary that
    // does not exist
    {
        auto proc = util::run({"/wombat/soup", "--garbage"});
        REQUIRE(proc->wait() == 1);
        auto line = proc->err.getline();
        REQUIRE(line);
        REQUIRE_THAT(*line,
                     matchers::ContainsSubstring("No such file or directory"));
    }
    // check that errors are handled correctly when an application launches,
    // then fails with an error
    {
        auto proc = util::run({"ls", "--garbage"});
        // ls returns 2 for "serious trouble, e.g. can't access comand line
        // argument"
        REQUIRE(proc->wait() == 2);
        auto line = proc->err.getline();
        REQUIRE(line);
        REQUIRE_THAT(*line,
                     matchers::Equals("ls: unrecognized option '--garbage'"));
    }
}

TEST_CASE("wait", "[subprocess]") {
    Catch::Timer t;
    // sleep for 100 ms
    t.start();
    // wait 50 ms
    auto proc = util::run({"sleep", "0.1s"});
    while (t.getElapsedMilliseconds() < 50) {
    }
    REQUIRE(!proc->finished());
    REQUIRE(proc->wait() == 0);
    REQUIRE(proc->finished());
    REQUIRE(t.getElapsedMicroseconds() > 100'000);
}

TEST_CASE("runpath", "[subprocess]") {
    // test that the sub process is run in the provided (optional) runpath
    // in this case call `pwd` in the root directory
    auto proc = util::run({"pwd"}, "/");
    REQUIRE(proc->wait() == 0);
    REQUIRE(proc->finished());
    REQUIRE(proc->out.getline() == "/");
}

TEST_CASE("invalid runpath", "[subprocess]") {
    // the error is returned to the caller, and only to the caller: a child
    // that returned it too would run the rest of this test a second time
    const auto pid = getpid();
    auto proc = util::run({"pwd"}, "/wombat/soup");
    REQUIRE(getpid() == pid);
    REQUIRE(!proc);
    REQUIRE_THAT(proc.error(), matchers::ContainsSubstring("/wombat/soup"));
}

TEST_CASE("runpath that can't be examined", "[subprocess]") {
    if (geteuid() == 0) {
        SKIP("root ignores file permissions");
    }
    namespace fs = std::filesystem;

    auto dir = util::make_temp_dir();
    REQUIRE(dir);
    const auto runpath = *dir / "wombat";
    fs::create_directory(runpath);
    fs::permissions(*dir, fs::perms::none);

    auto proc = util::run({"pwd"}, runpath);
    fs::permissions(*dir, fs::perms::owner_all);

    REQUIRE(!proc);
    REQUIRE_THAT(proc.error(), matchers::ContainsSubstring("denied"));
}

TEST_CASE("kill", "[subprocess]") {
    // sleep 100 ms
    auto proc = util::run({"sleep", "0.1s"});
    // the following will be called while the process is running
    proc->kill();
    REQUIRE(proc->finished());
    // se set return value to -1 when the process is killed
    REQUIRE(proc->rvalue() == 9);
}

TEST_CASE("stdin", "[subprocess]") {
    // `cat` runs until its stdin reaches EOF, so each of these would hang
    // forever if close() failed to close the underlying pipe.
    {
        auto proc = util::run({"cat"});
        REQUIRE(proc);
        proc->in.putline("hello");
        proc->in.close();
        REQUIRE(proc->wait() == 0);
        REQUIRE(proc->out.getline() == "hello");
        REQUIRE(!proc->out.getline());
    }
    // several lines, and writes made through stream() rather than putline().
    {
        auto proc = util::run({"cat"});
        REQUIRE(proc);
        proc->in.putline("one");
        proc->in.stream() << "two\n";
        proc->in.close();
        REQUIRE(proc->wait() == 0);
        REQUIRE(proc->out.getline() == "one");
        REQUIRE(proc->out.getline() == "two");
        REQUIRE(!proc->out.getline());
    }
    // close() is idempotent: the destructor closes too, and callers that
    // close early must not double-close the file descriptor.
    {
        auto proc = util::run({"cat"});
        REQUIRE(proc);
        proc->in.putline("once");
        proc->in.close();
        proc->in.close();
        REQUIRE(proc->wait() == 0);
        REQUIRE(proc->out.getline() == "once");
    }
    // a child that consumes stdin and ignores it still terminates.
    {
        auto proc = util::run({"wc", "-c"});
        REQUIRE(proc);
        proc->in.stream() << "12345";
        proc->in.close();
        REQUIRE(proc->wait() == 0);
        auto line = proc->out.getline();
        REQUIRE(line);
        REQUIRE_THAT(*line, matchers::ContainsSubstring("5"));
    }
}

TEST_CASE("stdout", "[subprocess]") {
    {
        auto proc = util::run({"echo", "hello world"});
        REQUIRE(proc);
        REQUIRE(proc->wait() == 0);
        auto line = proc->out.getline();
        REQUIRE(line);
        REQUIRE_THAT(*line, matchers::Equals("hello world"));
        // only one line of ourput is expected
        REQUIRE(!proc->out.getline());
        REQUIRE(!proc->err.getline());
    }
    {
        auto proc = util::run({"echo", "-e", "hello\nworld"});
        REQUIRE(proc);
        REQUIRE(proc->wait() == 0);
        auto line = proc->out.getline();
        REQUIRE(line);
        REQUIRE_THAT(*line, matchers::Equals("hello"));
        line = proc->out.getline();
        REQUIRE(line);
        REQUIRE_THAT(*line, matchers::Equals("world"));
        // only one line of ourput is expected
        REQUIRE(!proc->out.getline());
        REQUIRE(!proc->err.getline());
    }
}
