// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <fcntl.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <string>
#include <vector>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>

#include <util/proc_barrier.h>
#include <util/setns.h>

#include "stress.h"

namespace {

constexpr int max_tasks = 8;

// shared, cross-process record of when each task finished its part of the
// rendezvous, indexed by the task's position in the fork loop (known up
// front, so there's no need to work out post-hoc who won the race).
struct timeline {
    struct timespec ts[max_tasks];
    bool is_leader[max_tasks];
    bool set[max_tasks];
};

// shared, cross-process record of the pid (and its start time) each follower
// read out of the barrier, indexed the same way.
struct pid_report {
    pid_t observed[max_tasks];
    unsigned long long observed_start_time[max_tasks];
    bool is_leader[max_tasks];
    bool set[max_tasks];
};

template <typename T> T* shared_alloc() {
    auto* p = static_cast<T*>(mmap(nullptr, sizeof(T), PROT_READ | PROT_WRITE,
                                   MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    REQUIRE(p != MAP_FAILED);
    *p = T{};
    return p;
}

void sleep_ms(int ms) {
    struct timespec t{ms / 1000, (ms % 1000) * 1000000};
    nanosleep(&t, nullptr);
}

void record(timeline* tl, int idx) {
    clock_gettime(CLOCK_MONOTONIC, &tl->ts[idx]);
    tl->set[idx] = true;
}

// fork `ntasks` children, run `body(i)` in each, and require that they all
// exit with status 0.
template <typename Body> void run_tasks(int ntasks, Body&& body) {
    std::vector<pid_t> children;
    for (int i = 0; i < ntasks; ++i) {
        pid_t pid = fork();
        REQUIRE(pid >= 0);
        if (pid == 0) {
            body(i);
            _exit(0);
        }
        children.push_back(pid);
    }

    for (auto pid : children) {
        int status = 0;
        REQUIRE(waitpid(pid, &status, 0) == pid);
        INFO("child pid " << pid);
        REQUIRE(WIFEXITED(status));
        REQUIRE(WEXITSTATUS(status) == 0);
    }
}

bool shm_exists(const std::string& name) {
    const int fd = shm_open(name.c_str(), O_RDWR, 0);
    if (fd >= 0) {
        close(fd);
    }
    return fd >= 0;
}

bool sem_exists(const std::string& name) {
    sem_t* s = sem_open(name.c_str(), 0);
    if (s != SEM_FAILED) {
        sem_close(s);
    }
    return s != SEM_FAILED;
}

// true if any of the IPC objects of the barrier `tag` has a name
bool names_exist(const std::string& tag) {
    return sem_exists(fmt::format("/uenv-join_sem-{}", tag)) ||
           sem_exists(fmt::format("/uenv-join_sem_ready-{}", tag)) ||
           sem_exists(fmt::format("/uenv-join_sem_release-{}", tag)) ||
           shm_exists(fmt::format("/uenv-join_shm-{}", tag));
}

void kill_and_reap(pid_t pid) {
    REQUIRE(kill(pid, SIGKILL) == 0);
    int status = 0;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFSIGNALED(status));
    REQUIRE(WTERMSIG(status) == SIGKILL);
}

// fork a peer that becomes the leader of `tag`/`nprocs`, and SIGKILL it while
// it waits in create() for the other peers, holding the barrier's setup lock --
// a faithful simulation of an OOM-kill or a Slurm time-limit kill, since the
// process never runs any cleanup code of its own.
void kill_leader_holding_lock(const std::string& tag, int nprocs) {
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        auto barrier = util::proc_barrier::create(tag, nprocs);
        _exit(1); // not reached: the other peers never join
    }
    // The leader has the lock when it posts `bootstrap`, which has the value 0
    // while the leader is being elected.
    const auto sem_name = fmt::format("/uenv-join_sem-{}", tag);
    const auto shm_name = fmt::format("/uenv-join_shm-{}", tag);
    bool elected = false;
    for (int i = 0; i < 500 && !elected; ++i) {
        sleep_ms(10);
        if (!shm_exists(shm_name)) {
            continue;
        }
        sem_t* s = sem_open(sem_name.c_str(), 0);
        REQUIRE(s != SEM_FAILED);
        int value = 0;
        REQUIRE(sem_getvalue(s, &value) == 0);
        sem_close(s);
        elected = value == 1;
    }
    REQUIRE(elected);
    kill_and_reap(pid);
}

// remove the names that a failed barrier leaves behind
void remove_names(const std::string& tag) {
    sem_unlink(fmt::format("/uenv-join_sem-{}", tag).c_str());
    sem_unlink(fmt::format("/uenv-join_sem_ready-{}", tag).c_str());
    sem_unlink(fmt::format("/uenv-join_sem_release-{}", tag).c_str());
    shm_unlink(fmt::format("/uenv-join_shm-{}", tag).c_str());
}

} // namespace

// wait_peers() lets the leader safely do something (like
// prctl(PR_SET_DUMPABLE, 0)) that would break the other tasks' access to its
// namespaces only *after* every other task has finished using them.
// This test checks that happens-before relationship directly, without
// touching real namespaces (join_namespaces() needs user namespaces, which
// this test environment may not allow).
TEST_CASE("barrier orders leader after all followers", "[proc_barrier]") {
    const int ntasks = 4;
    REQUIRE(ntasks <= max_tasks);

    auto* tl = shared_alloc<timeline>();
    const auto barrier_tag = fmt::format("unittest-{}", getpid());

    run_tasks(ntasks, [&](int i) {
        auto barrier = util::proc_barrier::create(barrier_tag, ntasks);
        if (!barrier) {
            _exit(1);
        }

        if (barrier->is_leader()) {
            // simulate mount setup taking a while, so a leader that doesn't
            // wait for peers would very likely record its timestamp before at
            // least one (staggered) follower.
            sleep_ms(50);

            if (auto rr = barrier->ready(); !rr) {
                _exit(2);
            }
            if (auto rr = barrier->wait_peers(); !rr) {
                _exit(3);
            }
            tl->is_leader[i] = true;
            record(tl, i);
        } else {
            // stagger followers so a broken barrier fails reliably instead of
            // flaking.
            sleep_ms(20 * i);
            record(tl, i);
            if (auto rr = barrier->signal_done(); !rr) {
                _exit(4);
            }
        }
    });

    int leader_idx = -1;
    for (int i = 0; i < ntasks; ++i) {
        REQUIRE(tl->set[i]);
        if (tl->is_leader[i]) {
            REQUIRE(leader_idx == -1); // exactly one leader
            leader_idx = i;
        }
    }
    REQUIRE(leader_idx != -1);

    const auto& leader_ts = tl->ts[leader_idx];
    for (int i = 0; i < ntasks; ++i) {
        if (i == leader_idx) {
            continue;
        }
        // the leader's timestamp (recorded after wait_peers returned) must
        // not be earlier than any follower's (recorded before signal_done).
        const auto& follower_ts = tl->ts[i];
        bool leader_after_follower = (leader_ts.tv_sec > follower_ts.tv_sec) ||
                                     (leader_ts.tv_sec == follower_ts.tv_sec &&
                                      leader_ts.tv_nsec >= follower_ts.tv_nsec);
        REQUIRE(leader_after_follower);
    }

    munmap(tl, sizeof(timeline));
}

// the Slurm plugin's squashfs-mount path publishes the pid of a *forked
// child* rather than the leader's own pid, so that the other tasks join the
// namespace that child created. Check that followers see exactly the pid the
// leader passed to ready().
TEST_CASE("barrier publishes an explicit pid", "[proc_barrier]") {
    const int ntasks = 4;
    REQUIRE(ntasks <= max_tasks);

    auto* rep = shared_alloc<pid_report>();
    const auto barrier_tag = fmt::format("unittest-pid-{}", getpid());

    // ready() now snapshots the published pid's start time (see
    // leader_start_time()), so it must name a process that is actually alive
    // at the point ready() is called. Use this test process's own pid: it is
    // distinct from every forked child below, and stays alive throughout
    // (this function blocks in run_tasks()'s waitpid() loop until they all
    // exit).
    const pid_t published = getpid();

    run_tasks(ntasks, [&](int i) {
        auto barrier = util::proc_barrier::create(barrier_tag, ntasks);
        if (!barrier) {
            _exit(1);
        }

        if (barrier->is_leader()) {
            rep->is_leader[i] = true;
            rep->set[i] = true;
            if (auto rr = barrier->ready(published); !rr) {
                _exit(2);
            }
            if (auto rr = barrier->wait_peers(); !rr) {
                _exit(3);
            }
        } else {
            rep->observed[i] = barrier->leader_pid();
            rep->observed_start_time[i] = barrier->leader_start_time();
            rep->set[i] = true;
            if (auto rr = barrier->signal_done(); !rr) {
                _exit(4);
            }
        }
    });

    auto expected_start_time = util::process_start_time(published);
    REQUIRE(expected_start_time);

    int followers = 0;
    for (int i = 0; i < ntasks; ++i) {
        REQUIRE(rep->set[i]);
        if (!rep->is_leader[i]) {
            REQUIRE(rep->observed[i] == published);
            REQUIRE(rep->observed_start_time[i] == *expected_start_time);
            ++followers;
        }
    }
    REQUIRE(followers == ntasks - 1);

    munmap(rep, sizeof(pid_report));
}

// ready() snapshots the published pid's start time so that followers can
// later detect it having been recycled (finding 5 of review.md). It can only
// do that for a pid that is still alive at the point ready() is called, so
// it must fail rather than publish a meaningless start time for one that
// isn't.
TEST_CASE("barrier ready fails for a pid that does not exist",
          "[proc_barrier]") {
    const auto tag = fmt::format("unittest-readypid-{}", getpid());

    pid_t dead = fork();
    REQUIRE(dead >= 0);
    if (dead == 0) {
        _exit(0);
    }
    REQUIRE(waitpid(dead, nullptr, 0) == dead);

    auto barrier = util::proc_barrier::create(tag, 1);
    REQUIRE(barrier);
    REQUIRE(barrier->is_leader());
    REQUIRE_FALSE(barrier->ready(dead));
}

// The names are gone as soon as every peer has joined, before any of them can
// leave: an error after that leaks nothing onto the node.
TEST_CASE("barrier removes the names of the IPC objects", "[proc_barrier]") {
    const auto tag = fmt::format("unittest-names-{}", getpid());

    run_tasks(3, [&](int i) {
        sleep_ms(20 * i);
        auto barrier = util::proc_barrier::create(tag, 3);
        if (!barrier || names_exist(tag)) {
            _exit(1);
        }
        if (barrier->is_leader()) {
            if (!barrier->ready() || !barrier->wait_peers()) {
                _exit(2);
            }
        } else if (!barrier->signal_done()) {
            _exit(3);
        }
    });
    REQUIRE(!names_exist(tag));
}

// A leader that fails before ready() -- a mount error, say -- releases the
// followers with an error, and the tag can be used again.
TEST_CASE("barrier fails for every peer when the leader never calls ready",
          "[proc_barrier]") {
    const auto tag = fmt::format("unittest-noready-{}", getpid());

    struct timespec before{};
    struct timespec after{};
    clock_gettime(CLOCK_MONOTONIC, &before);
    run_tasks(4, [&](int) {
        {
            auto barrier = util::proc_barrier::create(tag, 4);
            // only the leader gets a barrier, and it goes out of scope here
            if (barrier && !barrier->is_leader()) {
                _exit(1);
            }
        }
        auto again = util::proc_barrier::create(tag, 4);
        if (!again) {
            _exit(2);
        }
        if (again->is_leader()) {
            if (!again->ready() || !again->wait_peers()) {
                _exit(3);
            }
        } else if (!again->signal_done()) {
            _exit(4);
        }
    });
    clock_gettime(CLOCK_MONOTONIC, &after);

    // must not have waited out the 30s barrier timeout.
    REQUIRE(after.tv_sec - before.tv_sec < 5);
    REQUIRE(!names_exist(tag));
}

// A group can use its tag for one barrier after the other: a job step that runs
// squashfs-mount --join several times does. A fast peer must not get into the
// barrier that a slow one is still in, or has not joined yet.
namespace {

// 4 peers use the same tag for `rounds` barriers one after another. In every
// round one peer is `delay_ms` late to join, and another one late to leave.
// Each round has exactly one leader, and nobody leaves a round before every
// peer has joined it.
void check_tag_reuse(const std::string& tag, unsigned rounds, int delay_ms) {
    const int ntasks = 4;
    // the number of leaders, and of peers that joined, in each round
    struct counts {
        std::atomic<int> leaders;
        std::atomic<int> joined;
    };
    const std::size_t size = rounds * sizeof(counts);
    // zeroed by mmap
    auto* c = static_cast<counts*>(mmap(nullptr, size, PROT_READ | PROT_WRITE,
                                        MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    REQUIRE(c != MAP_FAILED);

    run_tasks(ntasks, [&](int i) {
        for (unsigned round = 0; round < rounds; ++round) {
            if (int(round % ntasks) == i) {
                sleep_ms(delay_ms);
            }
            c[round].joined++;
            auto barrier = util::proc_barrier::create(tag, ntasks);
            if (!barrier) {
                _exit(1);
            }
            // nobody gets here before everybody has joined this round
            if (c[round].joined != ntasks) {
                _exit(2);
            }
            if (barrier->is_leader()) {
                c[round].leaders++;
                if (!barrier->ready() || !barrier->wait_peers()) {
                    _exit(3);
                }
            } else if (!barrier->signal_done()) {
                _exit(4);
            }
            if (int((round + 1) % ntasks) == i) {
                sleep_ms(delay_ms);
            }
        }
    });

    for (unsigned round = 0; round < rounds; ++round) {
        INFO("round " << round);
        REQUIRE(c[round].leaders == 1);
    }
    REQUIRE(!names_exist(tag));
    munmap(c, size);
}

} // namespace

TEST_CASE("barrier tag can be used again", "[proc_barrier]") {
    check_tag_reuse(fmt::format("unittest-again-{}", getpid()), 20, 5);
}

// The same with many more rounds, and peers that are only a little late, so
// that the rounds overlap in many more ways. Only the tag [.stress]: with
// [proc_barrier] as well, `./test/unit "[proc_barrier]"` would run it.
TEST_CASE("barrier tag can be used again: stress", "[.stress]") {
    check_tag_reuse(fmt::format("unittest-again-stress-{}", getpid()),
                    1000 * test::stress_scale(), 1);
}

// nprocs <= 0 must be rejected up front. Left unchecked, it would make
// wait_peers()'s `nprocs - 1` loop bound <= 0, so the leader would return
// from wait_peers() immediately without waiting for any follower -- exactly
// the happens-before guarantee "barrier orders leader after all followers"
// exists to enforce.
TEST_CASE("barrier rejects a non-positive nprocs", "[proc_barrier]") {
    const auto tag = fmt::format("unittest-nprocs-{}", getpid());
    const auto sem_name = fmt::format("/uenv-join_sem-{}", tag);
    const auto shm_name = fmt::format("/uenv-join_shm-{}", tag);

    REQUIRE(!util::proc_barrier::create(tag, 0));
    REQUIRE(!util::proc_barrier::create(tag, -1));

    // rejected before any IPC object was created.
    REQUIRE(sem_open(sem_name.c_str(), 0) == SEM_FAILED);
    REQUIRE(errno == ENOENT);
    REQUIRE(shm_open(shm_name.c_str(), O_RDWR, 0) == -1);
    REQUIRE(errno == ENOENT);
}

// A leader that is SIGKILLed after every peer has joined, while it mounts for
// example: the followers are told, and nothing is left behind.
TEST_CASE("barrier reports a leader killed after every peer has joined",
          "[proc_barrier]") {
    const auto tag = fmt::format("unittest-ownerdead-late-{}", getpid());

    struct timespec before{};
    struct timespec after{};
    clock_gettime(CLOCK_MONOTONIC, &before);
    std::vector<pid_t> peers;
    for (int i = 0; i < 3; ++i) {
        const pid_t pid = fork();
        REQUIRE(pid >= 0);
        if (pid == 0) {
            auto barrier = util::proc_barrier::create(tag, 3);
            if (!barrier) {
                _exit(0);
            }
            if (barrier->is_leader()) {
                kill(getpid(), SIGKILL);
            }
            _exit(1);
        }
        peers.push_back(pid);
    }
    int killed = 0;
    for (const pid_t pid : peers) {
        int status = 0;
        REQUIRE(waitpid(pid, &status, 0) == pid);
        if (WIFSIGNALED(status)) {
            ++killed;
        } else {
            REQUIRE(WEXITSTATUS(status) == 0);
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &after);
    REQUIRE(killed == 1);
    REQUIRE(after.tv_sec - before.tv_sec < 5);
    REQUIRE(!names_exist(tag));
}

// The core crash-safety property: a leader SIGKILLed while holding the
// setup lock (an OOM-kill or a Slurm time-limit kill, no code defect
// involved) must not wedge the tag: silently succeeding or hanging for the
// full 30s barrier timeout are both unacceptable. The next peer to join
// should be told promptly and clearly instead.
TEST_CASE("barrier reports a leader killed while holding the lock",
          "[proc_barrier]") {
    const auto tag = fmt::format("unittest-ownerdead-{}", getpid());

    kill_leader_holding_lock(tag, 2);

    struct timespec before{};
    struct timespec after{};
    clock_gettime(CLOCK_MONOTONIC, &before);
    auto follower = util::proc_barrier::create(tag, 2);
    clock_gettime(CLOCK_MONOTONIC, &after);

    // reported promptly, not after the 30s barrier timeout.
    REQUIRE(after.tv_sec - before.tv_sec < 5);
    REQUIRE_FALSE(follower);

    // a later attempt on the same tag also fails cleanly, rather than racing
    // to become a bogus new leader for state nobody finished writing (the
    // IPC objects are deliberately left in place rather than unlinked here
    // -- see fail_after_owner_death() -- since a peer that hasn't looked them
    // up yet could otherwise win that race).
    REQUIRE_FALSE(util::proc_barrier::create(tag, 2));
    remove_names(tag);
}

// Only one peer ever observes EOWNERDEAD; check that every *other* peer
// racing to join after the leader died also comes back with a clear error
// (via ENOTRECOVERABLE), rather than one succeeding on state nobody
// finished writing.
TEST_CASE("barrier: every peer fails cleanly after the leader dies, not "
          "just the first",
          "[proc_barrier]") {
    const auto tag = fmt::format("unittest-ownerdead-multi-{}", getpid());

    kill_leader_holding_lock(tag, 3);

    run_tasks(2, [&](int) {
        auto barrier = util::proc_barrier::create(tag, 3);
        _exit(barrier ? 1 : 0);
    });
    remove_names(tag);
}

//
// peers that fail after ready(): either every peer goes on, or none does
//

namespace {

// what the peers that did not fail on purpose saw
struct outcomes {
    std::atomic<int> victims;
    std::atomic<int> leader_ok;
    std::atomic<int> leader_failed;
    std::atomic<int> followers_ok;
    std::atomic<int> followers_failed;
};

// The barrier's timeout in these tests: the failures below are only noticed
// when it runs out, so it is short. Joining a barrier takes a few ms.
constexpr std::chrono::milliseconds short_timeout{300};
// how late each follower is after the one before, with failure::followers_late
constexpr int late_step_ms = int(short_timeout.count()) * 6 / 10;

enum class failure {
    follower_dies,
    follower_can_not_join,
    leader_dies,
    // the followers report one after another, each well within the
    // timeout of the one before, but the last one after it
    followers_late
};

// run 4 peers, one of which fails in the way given after the leader has
// released the followers, and return what the others saw
outcomes* run_with_failure(const std::string& tag, failure how) {
    // zeroed by mmap
    auto* o = static_cast<outcomes*>(mmap(nullptr, sizeof(outcomes),
                                          PROT_READ | PROT_WRITE,
                                          MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    REQUIRE(o != MAP_FAILED);
    run_tasks(4, [&](int) {
        auto barrier = util::proc_barrier::create(tag, 4, short_timeout);
        if (!barrier) {
            _exit(1);
        }
        if (barrier->is_leader()) {
            if (!barrier->ready()) {
                _exit(2);
            }
            if (how == failure::leader_dies) {
                // no destructors, as when the process is killed
                _exit(0);
            }
            if (barrier->wait_peers()) {
                ++o->leader_ok;
            } else {
                ++o->leader_failed;
            }
            return;
        }
        if (how == failure::followers_late) {
            sleep_ms(late_step_ms * o->victims++);
        } else if (how != failure::leader_dies && o->victims++ == 0) {
            if (how == failure::follower_dies) {
                // joined the barrier, then killed before signal_done()
                _exit(0);
            }
            barrier->signal_done(false);
            return;
        }
        if (barrier->signal_done()) {
            ++o->followers_ok;
        } else {
            ++o->followers_failed;
        }
    });
    return o;
}

double seconds_since(const struct timespec& t0) {
    struct timespec t1{};
    clock_gettime(CLOCK_MONOTONIC, &t1);
    return double(t1.tv_sec - t0.tv_sec) + 1e-9 * (t1.tv_nsec - t0.tv_nsec);
}

} // namespace

// A follower that has joined the barrier and is killed before signal_done():
// the leader can not tell it from a slow one until the barrier timeout, and
// then no peer goes on, the leader included.
TEST_CASE("barrier: a follower that dies after joining fails every peer",
          "[proc_barrier]") {
    const auto tag = fmt::format("unittest-follower-dies-{}", getpid());
    auto* o = run_with_failure(tag, failure::follower_dies);
    REQUIRE(o->leader_ok == 0);
    REQUIRE(o->leader_failed == 1);
    REQUIRE(o->followers_ok == 0);
    REQUIRE(o->followers_failed == 2);
    REQUIRE(!names_exist(tag));
}

// A follower that could not join the leader's namespaces says so: no peer
// goes on, and nobody waits for a timeout.
TEST_CASE("barrier: a follower that can not join fails every peer at once",
          "[proc_barrier]") {
    const auto tag = fmt::format("unittest-follower-fails-{}", getpid());
    struct timespec t0{};
    clock_gettime(CLOCK_MONOTONIC, &t0);
    auto* o = run_with_failure(tag, failure::follower_can_not_join);
    REQUIRE(seconds_since(t0) < 5);
    REQUIRE(o->leader_ok == 0);
    REQUIRE(o->leader_failed == 1);
    REQUIRE(o->followers_ok == 0);
    REQUIRE(o->followers_failed == 2);
    REQUIRE(!names_exist(tag));
}

// A leader that dies after ready(), before its verdict: the followers notice
// within a few seconds, and none of them goes on.
TEST_CASE("barrier: a leader that dies after ready fails every follower",
          "[proc_barrier]") {
    const auto tag = fmt::format("unittest-leader-dies-ready-{}", getpid());
    struct timespec t0{};
    clock_gettime(CLOCK_MONOTONIC, &t0);
    auto* o = run_with_failure(tag, failure::leader_dies);
    REQUIRE(seconds_since(t0) < 5);
    REQUIRE(o->followers_ok == 0);
    REQUIRE(o->followers_failed == 3);
    REQUIRE(!names_exist(tag));
}

// The leader waits for the followers for the timeout in all, not for each of
// them, so that it gives its verdict before any follower stops waiting for it.
// Followers that report 0, 0.6 and 1.2 timeouts after ready() fail every
// peer.
TEST_CASE("barrier: followers that report too late in all fail every peer",
          "[proc_barrier]") {
    const auto tag = fmt::format("unittest-followers-late-{}", getpid());
    auto* o = run_with_failure(tag, failure::followers_late);
    REQUIRE(o->leader_ok == 0);
    REQUIRE(o->leader_failed == 1);
    REQUIRE(o->followers_ok == 0);
    REQUIRE(o->followers_failed == 3);
    REQUIRE(!names_exist(tag));
}
