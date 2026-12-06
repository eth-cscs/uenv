// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include <fmt/core.h>
#include <spdlog/spdlog.h>

#include <util/expected.h>
#include <util/named_semaphore.h>
#include <util/proc_barrier.h>
#include <util/robust_mutex.h>
#include <util/setns.h>
#include <util/shared_mapping.h>

namespace util {

namespace {

// A follower waits for the leader's verdict for twice the barrier's timeout.
// The leader gives the verdict at most one timeout after ready(), and a
// follower starts to wait after ready(), so no follower gives up while the
// leader can still say go. A leader that dies is noticed much sooner, in
// steps of verdict_poll.
constexpr int verdict_timeouts = 2;
constexpr std::chrono::milliseconds verdict_poll{500};

} // namespace

// The barrier's state: three IPC objects that own themselves (one of them,
// `shared`, holding a fourth -- the robust mutex embedded in shared_state),
// plus the few scalars describing this peer's role in the rendezvous.
class proc_barrier_impl {
  public:
    struct shared_state {
        // guards the other members, and doubles as the "followers wait here
        // until the leader is ready" gate: held by the leader from create() to
        // ready(). Robust, so a leader that dies while holding it is reported
        // to the next lock() instead of wedging every future peer on this tag.
        robust_mutex setup;
        // 0 until ready() has succeeded: a follower that gets the mutex and
        // finds 0 knows that the leader has failed
        pid_t leader_pid;
        unsigned long long leader_start_time;
        // the followers that could not join the leader, counted in
        // signal_done() with std::atomic_ref (shared_mapping holds only
        // trivial types)
        int failed_followers;
        // written by the leader in wait_peers(), before it posts `release`
        enum class verdict : int { none = 0, go, fail } outcome;
    };

    proc_barrier_impl(bool is_leader, int nprocs,
                      std::chrono::milliseconds barrier_timeout,
                      named_semaphore bootstrap, named_semaphore followers,
                      named_semaphore release,
                      shared_mapping<shared_state> shared)
        : is_leader(is_leader), nprocs(nprocs),
          barrier_timeout(barrier_timeout), holds_setup(is_leader),
          bootstrap(std::move(bootstrap)), followers(std::move(followers)),
          release(std::move(release)), shared(std::move(shared)) {
    }

    // Leader only. Tell every follower whether to go on.
    util::expected<void, std::string> post_verdict(bool go) {
        owes_verdict = false;
        shared->outcome =
            go ? shared_state::verdict::go : shared_state::verdict::fail;
        for (int i = 0; i < nprocs - 1; ++i) {
            if (auto r = release.post(); !r) {
                return r;
            }
        }
        return {};
    }

    // Leader only. Wait until every follower has posted `followers`: for up to
    // barrier_timeout each, or, with a deadline, until the deadline in all.
    util::expected<void, std::string> wait_followers(
        std::optional<std::chrono::steady_clock::time_point> deadline = {}) {
        using namespace std::chrono;
        for (int i = 0; i < nprocs - 1; ++i) {
            milliseconds timeout = barrier_timeout;
            if (deadline) {
                // a wait with no time left still takes a post that is there
                timeout = std::max(duration_cast<milliseconds>(
                                       deadline.value() - steady_clock::now()),
                                   milliseconds{0});
            }
            if (auto r = followers.wait(timeout); !r) {
                return r;
            }
        }
        return {};
    }

    // Leader only, before create() returns. Wait until every follower has
    // joined, and remove the names. Every follower has opened all the objects
    // by then, and none of them can leave before the leader unlocks `setup`.
    //
    // When a follower does not join in time, the names are left in place: it
    // could still arrive, and would otherwise become the leader of a new
    // barrier that nobody else joins.
    util::expected<void, std::string> close_entry() {
        if (auto r = wait_followers(); !r) {
            return util::unexpected(
                fmt::format("proc_barrier: not all of the {} peers joined: {}",
                            nprocs, r.error()));
        }
        // The shared memory first. If the leader is killed between these calls,
        // the semaphores that are left have their initial values again, and can
        // be used by the next barrier. The shared memory can't.
        if (auto r = shared.unlink(); !r) {
            return r;
        }
        if (auto r = bootstrap.unlink(); !r) {
            return r;
        }
        if (auto r = release.unlink(); !r) {
            return r;
        }
        return followers.unlink();
    }

    bool is_leader;
    int nprocs;
    // bounds every wait; see proc_barrier::create()
    std::chrono::milliseconds barrier_timeout;
    bool holds_setup;
    // the leader has released the followers in ready(), and has not yet told
    // them whether to go on: the destructor tells them not to
    bool owes_verdict = false;
    named_semaphore bootstrap; // only used during create()
    // Posted by each follower when it has joined, and again when it is done. No
    // follower can post the second time before the leader has waited for all of
    // the first ones, in close_entry().
    named_semaphore followers;
    // Posted by the leader for every follower, once every follower is done:
    // the outcome in shared_state says whether they may go on.
    named_semaphore release;
    shared_mapping<shared_state> shared;
};

namespace {

using shared_state = proc_barrier_impl::shared_state;

// Reported by every peer that finds the barrier dead, whichever way it
// finds out: EOWNERDEAD for the first one to lock() after the leader died,
// ENOTRECOVERABLE for all the rest, and no leader pid if the leader reported an
// error of its own.
constexpr auto barrier_failed =
    "proc_barrier: the leader failed before finishing setup; the "
    "barrier has failed";

// Called by whichever peer's setup.lock() discovers the leader died holding
// it. Does NOT unlink the shm/semaphore objects, which are still there if the
// leader died before every peer had joined: a not-yet-arrived peer could
// otherwise win the create_exclusive() race and become a bogus second
// leader. They are deliberately abandoned in /dev/shm instead -- same
// accepted trade-off as bootstrap being left held in create() below, but for
// a later failure point (the leader died after its election, not during it).
std::string fail_after_owner_death(robust_mutex& setup) {
    setup.unlock();
    return barrier_failed;
}

} // namespace

// Enter the coordinated section and elect the leader.
util::expected<proc_barrier, std::string>
proc_barrier::create(std::string tag, int nprocs,
                     std::chrono::milliseconds barrier_timeout) {
    if (nprocs < 1) {
        return util::unexpected(
            fmt::format("proc_barrier: nprocs must be >= 1, got {}", nprocs));
    }

    // Serialises access to the shared segment while it is being created and
    // sized: shm_open(O_EXCL) alone picks the leader, but a follower must not
    // open_existing()/mmap() the segment before the leader has finished
    // ftruncate()-ing and initialising it. Not needed again once every peer
    // has passed through this function once, and unlinked together with the
    // other IPC objects when the leader knows that they have.
    auto bootstrap =
        named_semaphore::open(fmt::format("/uenv-join_sem-{}", tag), 1);
    if (!bootstrap) {
        return util::unexpected(bootstrap.error());
    }
    auto followers =
        named_semaphore::open(fmt::format("/uenv-join_sem_ready-{}", tag), 0);
    if (!followers) {
        return util::unexpected(followers.error());
    }
    auto release =
        named_semaphore::open(fmt::format("/uenv-join_sem_release-{}", tag), 0);
    if (!release) {
        return util::unexpected(release.error());
    }
    if (auto r = bootstrap->wait(barrier_timeout); !r) {
        return util::unexpected(r.error());
    }
    // Deliberately not released on any of the error returns below
    // (create_exclusive/setup.init/setup.lock failing). A peer failing here
    // means node-wide resource exhaustion (ENOSPC/EMFILE/ENOMEM), not a bug
    // in one peer -- and any peer of this barrier failing must fail the
    // whole rendezvous, never let the survivors quorate without it. Leaving
    // bootstrap held at 0 is what enforces that: every other peer, whenever
    // it arrives, blocks on its own wait() above and times out instead of
    // racing past this point to a partial rendezvous. The cost is a
    // barrier_timeout-bounded delay and abandoned /dev/shm objects for this
    // tag, the same accepted trade-off as the residual leak in
    // fail_after_owner_death() below. Do not "fix" this by posting bootstrap
    // back on these paths -- that would let a peer arriving after the
    // failure retry create_exclusive() and succeed without the failed peer.

    // Am I the leader? Whoever creates the shared memory object wins; the
    // rest find it already there.
    const auto shm_name = fmt::format("/uenv-join_shm-{}", tag);
    auto created = shared_mapping<shared_state>::create_exclusive(shm_name);
    if (!created) {
        return util::unexpected(created.error());
    }

    const bool is_leader = created->has_value();
    shared_mapping<shared_state> shared;
    if (is_leader) {
        spdlog::trace("barrier: set as leader PID {}", getpid());
        shared = std::move(**created);
        if (auto r = shared->setup.init(); !r) {
            return util::unexpected(r.error());
        }
        auto locked = shared->setup.lock();
        if (!locked) {
            return util::unexpected(locked.error());
        }
        shared->leader_pid = 0;
        shared->failed_followers = 0;
        shared->outcome = shared_state::verdict::none;
        if (auto r = bootstrap->post(); !r) {
            return util::unexpected(r.error());
        }
    } else {
        spdlog::trace("barrier: set as follower");
        auto opened = shared_mapping<shared_state>::open_existing(shm_name);
        if (!opened) {
            return util::unexpected(opened.error());
        }
        shared = std::move(*opened);
        if (auto r = bootstrap->post(); !r) {
            return util::unexpected(r.error());
        }

        // this peer has opened everything that it needs by name
        if (auto r = followers->post(); !r) {
            return util::unexpected(r.error());
        }

        // Block here until the leader calls ready() -- or, if it died first,
        // fail the whole barrier cleanly instead of wedging this tag.
        auto locked = shared->setup.lock();
        if (!locked) {
            return util::unexpected(locked.error());
        }
        if (*locked == robust_mutex::owner_state::previous_owner_died) {
            return util::unexpected(fail_after_owner_death(shared->setup));
        }
        // a peer got here first and left the mutex unrecoverable: same
        // failure, and nothing to unlock since lock() did not acquire it.
        if (*locked == robust_mutex::owner_state::unrecoverable) {
            return util::unexpected(barrier_failed);
        }
        const bool leader_failed = shared->leader_pid == 0;
        if (auto r = shared->setup.unlock(); !r) {
            return util::unexpected(r.error());
        }
        if (leader_failed) {
            return util::unexpected(barrier_failed);
        }
    }

    proc_barrier barrier{std::make_unique<proc_barrier_impl>(
        is_leader, nprocs, barrier_timeout, std::move(*bootstrap),
        std::move(*followers), std::move(*release), std::move(shared))};
    if (is_leader) {
        // on error, the destructor of `barrier` releases the followers
        if (auto r = barrier.impl_->close_entry(); !r) {
            return util::unexpected(r.error());
        }
    }
    return barrier;
}

proc_barrier::proc_barrier(std::unique_ptr<proc_barrier_impl> impl)
    : impl_(std::move(impl)) {
}

proc_barrier::proc_barrier(proc_barrier&&) noexcept = default;
proc_barrier& proc_barrier::operator=(proc_barrier&&) noexcept = default;

// A leader that still holds `setup` has failed: release the followers, which
// find no leader pid. A leader that released them in ready() but never got to
// wait_peers() tells them not to go on. The IPC handles themselves are closed
// by impl_'s members.
proc_barrier::~proc_barrier() {
    if (!impl_) {
        return;
    }
    if (impl_->holds_setup) {
        if (auto r = impl_->shared->setup.unlock(); !r) {
            spdlog::warn("barrier: cleanup failed: {}", r.error());
        }
    } else if (impl_->owes_verdict) {
        if (auto r = impl_->post_verdict(false); !r) {
            spdlog::warn("barrier: cleanup failed: {}", r.error());
        }
    }
}

bool proc_barrier::is_leader() const {
    return impl_->is_leader;
}

pid_t proc_barrier::leader_pid() const {
    return impl_->shared->leader_pid;
}

unsigned long long proc_barrier::leader_start_time() const {
    return impl_->shared->leader_start_time;
}

// Leader only. Publish the pid and its start time, then release the
// followers blocked in create().
util::expected<void, std::string>
proc_barrier::ready(std::optional<pid_t> pid) {
    spdlog::trace("barrier: publishing the leader");
    const pid_t p = pid.value_or(getpid());
    auto start_time = process_start_time(p);
    if (!start_time) {
        return util::unexpected(start_time.error());
    }
    impl_->shared->leader_pid = p;
    impl_->shared->leader_start_time = *start_time;
    if (auto r = impl_->shared->setup.unlock(); !r) {
        return r;
    }
    impl_->holds_setup = false;
    impl_->owes_verdict = true;
    return {};
}

// Leader only. Block until every follower has called signal_done(), then tell
// them whether every one of them joined.
util::expected<void, std::string> proc_barrier::wait_peers() {
    // One deadline for all of them, so that the verdict comes well before any
    // follower stops waiting for it (verdict_timeouts).
    auto done = impl_->wait_followers(std::chrono::steady_clock::now() +
                                      impl_->barrier_timeout);
    const int failed =
        std::atomic_ref<int>(impl_->shared->failed_followers).load();
    if (auto r = impl_->post_verdict(done && failed == 0); !r) {
        return r;
    }
    if (!done) {
        return util::unexpected(fmt::format(
            "proc_barrier: not every one of the {} peers finished joining: {}",
            impl_->nprocs, done.error()));
    }
    if (failed > 0) {
        return util::unexpected(
            fmt::format("proc_barrier: {} of the {} peers could not join",
                        failed, impl_->nprocs));
    }
    spdlog::trace("barrier: all peers done");
    return {};
}

// Follower only. Tell the leader that this peer is done acting on it, and
// whether that worked, then wait for the leader to say whether every peer did.
util::expected<void, std::string> proc_barrier::signal_done(bool joined) {
    if (!joined) {
        std::atomic_ref<int>(impl_->shared->failed_followers).fetch_add(1);
    }
    if (auto r = impl_->followers.post(); !r) {
        return r;
    }

    // Wait in short steps, so that a leader that dies before it gives the
    // verdict is noticed at once rather than at the deadline.
    const pid_t leader = impl_->shared->leader_pid;
    const auto leader_start = impl_->shared->leader_start_time;
    const auto deadline = std::chrono::steady_clock::now() +
                          verdict_timeouts * impl_->barrier_timeout;
    while (!impl_->release.wait(verdict_poll)) {
        auto start = process_start_time(leader);
        if (!start || start.value() != leader_start) {
            return util::unexpected(
                "proc_barrier: the leader ended before every peer had joined");
        }
        if (std::chrono::steady_clock::now() > deadline) {
            return util::unexpected(
                "proc_barrier: timed out waiting for the leader");
        }
    }
    if (impl_->shared->outcome != shared_state::verdict::go) {
        return util::unexpected(
            "proc_barrier: another peer could not join the leader");
    }
    return {};
}

} // namespace util
