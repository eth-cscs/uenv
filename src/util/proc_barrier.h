// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <sys/types.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>

#include <util/expected.h>

namespace util {

// forward-declared pimpl (in the style of util/sha.h's sha256_impl); the
// semaphores and the shared mapping never leak into this header.
class proc_barrier_impl;

// A rendezvous for a group of unrelated processes that independently reach
// the same point: exactly one is elected leader and performs some setup
// while the rest wait.
//
// The barrier knows nothing about what the setup is. The leader publishes a
// single pid -- its own, or any other it chooses -- and that pid's start
// time, which is all the followers get told about it.
//
// Peers find each other by tag: everyone sharing a tag joins the same
// barrier. The POSIX semaphores and shared memory the barrier is built from
// are named after the tag, so it must be unique to the group (a job and step
// id, for example).
//
// No peer leaves the barrier before every peer has joined it and the leader has
// removed the names. So the same group can use a tag again, for a barrier that
// comes after this one: a peer that is fast can't find the objects of the
// barrier that its slower peers are still in. After a barrier that failed
// because a peer never joined, or because the leader was killed, the names stay
// and every later barrier with the same tag fails.
//
// Move-only: obtain one from create() and pass it around by reference.
//
// Protocol:
//
//     auto barrier = proc_barrier::create(tag, nprocs);  // all peers
//     if (barrier->is_leader()) {
//         ... setup ...
//         barrier->ready()        publish the pid, release the followers
//         barrier->wait_peers()   returns once every follower is done, and
//                                 tells them whether every one joined
//         ... work that would break followers if done any earlier ...
//     } else {
//         ... act on barrier->leader_pid() ...
//         barrier->signal_done(ok)  returns once the leader says go
//     }
class proc_barrier {
  public:
    // All peers. Elects the leader: on return exactly one peer has
    // is_leader() set.
    //
    // The leader stays blocked here until every peer has joined, and then
    // removes the names of the IPC objects: do this before anything that can
    // hide /dev/shm. If a peer does not join in time, all of them get an error.
    // Followers stay blocked here until the leader calls ready(), and get an
    // error if it fails before that. `tag` must be unique
    // to the group; `nprocs` is the number of peers that will join this barrier
    // and must be >= 1, or this returns an error.
    //
    // `timeout` bounds every wait in the barrier: for a peer to join, and for
    // every follower to report in wait_peers(). A follower waits twice as long
    // for the leader's verdict.
    static constexpr std::chrono::seconds default_timeout{30};
    static util::expected<proc_barrier, std::string>
    create(std::string tag, int nprocs,
           std::chrono::milliseconds timeout = default_timeout);

    // A leader that did not call ready(), or for which ready() failed, releases
    // the followers here with an error.
    ~proc_barrier();
    proc_barrier(proc_barrier&&) noexcept;
    proc_barrier& operator=(proc_barrier&&) noexcept;

    proc_barrier(const proc_barrier&) = delete;
    proc_barrier& operator=(const proc_barrier&) = delete;

    bool is_leader() const;

    // The pid published by the leader in ready(). Only meaningful to a
    // follower, once create() has returned.
    pid_t leader_pid() const;

    // The start time of leader_pid() at the moment it was published in
    // ready() (see util::process_start_time()). Lets a follower detect
    // leader_pid() having been recycled onto an unrelated process before it
    // gets around to acting on it. Only meaningful to a follower, once
    // create() has returned.
    unsigned long long leader_start_time() const;

    // Leader only. Publish pid (its own, if nullopt) and its current start
    // time, then release the followers blocked in create() so they can act
    // on the leader while it is still in the state they need. Must be called
    // before anything that would invalidate that state. Fails if pid's start
    // time cannot be read -- pid must therefore name a process that is still
    // alive at the point ready() is called.
    util::expected<void, std::string>
    ready(std::optional<pid_t> pid = std::nullopt);

    // Leader only. Block until every follower has called signal_done(), then
    // release the followers with the verdict: they may go on only if every one
    // of them joined. Fails, for the leader too, if a follower reported that it
    // could not join, or did not report in time (it died, for example).
    util::expected<void, std::string> wait_peers();

    // Follower only. Report that this peer is done acting on the leader, and
    // whether that worked (`joined`), then wait for the leader's verdict. Fails
    // unless every follower joined; also if the leader ends first. So either
    // every peer goes on, or none does.
    util::expected<void, std::string> signal_done(bool joined = true);

  private:
    explicit proc_barrier(std::unique_ptr<proc_barrier_impl> impl);

    std::unique_ptr<proc_barrier_impl> impl_;
};

} // namespace util
