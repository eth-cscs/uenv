# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

function setup() {
    set -u
    export CLUSTER_NAME=arapiles

    bats_load_library bats-support
    bats_load_library bats-assert
    load ./common

    export PATH="$UENV_BIN_PATH:$PATH"
    unset UENV_MOUNT_LIST

    export TMP=$DATA/scratch
    rm -rf $TMP
    mkdir -p $TMP

    # these tests need more than one task on a node, launched by Slurm, and a
    # squashfs-mount that understands --join (i.e. a fuse build)
    if ! command -v srun >/dev/null 2>&1; then
        skip "srun is not available"
    fi
    if [[ -z "${SLURM_JOB_ID:-}" ]]; then
        skip "not running inside a Slurm allocation"
    fi
    if ! squashfs-mount --help 2>&1 | grep -q -- '--join'; then
        skip "squashfs-mount does not support --join (not a fuse build)"
    fi

    export IMG=$SQFS_LIB/apptool/standalone/tool.squashfs
    export SRUN="srun --oversubscribe -N1"
}

function teardown() {
    # the barrier deliberately abandons its IPC objects when a rendezvous
    # fails, so tests that fail one must clean up after themselves
    srun --oversubscribe -N1 -n1 bash -c \
        'rm -f /dev/shm/uenv-join* /dev/shm/sem.uenv-join*' >/dev/null 2>&1 || true
}

# $TMP/leader-exit.sh: the leader returns at once, and every other rank uses the
# mount some time later
function write_leader_exit_script() {
    cat >$TMP/leader-exit.sh <<'EOF'
#!/bin/bash
mnt=${UENV_MOUNT_LIST##*:}
# the leader is the rank whose command still owns the forked squashfuse daemon
role=follower
if ps -eo ppid=,comm= | awk -v me=$$ '$2=="squashfs-mount" && $1==me{f=1}END{exit !f}'; then
    role=leader
fi
if [[ $role == leader ]]; then
    echo "LEADER rank=${SLURM_PROCID} exiting immediately"
    exit 0
fi
# outlive the leader, then keep using the mount
sleep 5
if out=$(ls -1 "$mnt" 2>&1) && [[ -n $out ]]; then
    echo "FOLLOWER rank=${SLURM_PROCID} ok nfiles=$(echo "$out" | wc -l)"
else
    echo "FOLLOWER rank=${SLURM_PROCID} lost [${out//$'\n'/ }]"
fi
EOF
    chmod +x $TMP/leader-exit.sh
}

@test "--join mounts once and every task shares it" {
    run $SRUN -n4 squashfs-mount --join --sqfs=$IMG:/user-environment -- \
        bash -c 'mp=${UENV_MOUNT_LIST##*:}; echo "SEEN $(stat -c %d $mp) $(ls -1 $mp | wc -l)"'
    assert_success
    # four tasks, all reporting the same device id and a non-empty mount
    [ "$(echo "$output" | grep -c '^SEEN ')" -eq 4 ]
    [ "$(echo "$output" | grep '^SEEN ' | awk '{print $2}' | sort -u | wc -l)" -eq 1 ]
    refute_output --partial "SEEN 0"
}

@test "--join leaves every task in the working directory it started in" {
    # regression: setns() into the leader's mount namespace drops the cwd, so
    # followers used to land on "/" and every relative path -- ./a.out, the
    # usual way a job names its binary -- failed for all but the leader.
    cd $TMP
    touch marker
    run $SRUN -n4 squashfs-mount --join --sqfs=$IMG:/user-environment -- \
        bash -c 'echo "PWD $(pwd) $(test -e marker && echo found || echo missing)"'
    assert_success
    [ "$(echo "$output" | grep -c '^PWD ')" -eq 4 ]
    [ "$(echo "$output" | grep '^PWD ' | awk '{print $2, $3}' | sort -u | wc -l)" -eq 1 ]
    assert_output --partial "found"
    refute_output --partial "missing"
}

@test "--join leaves no namespace descriptor open in the command" {
    # the followers join the namespaces of the leader, and the descriptors that
    # they use for that must not be inherited by the command
    run $SRUN -n4 squashfs-mount --join --sqfs=$IMG:/user-environment -- \
        bash -c 'for fd in /proc/$$/fd/*; do echo "FD $(readlink $fd)"; done'
    assert_success
    [ "$(echo "$output" | grep -c '^FD ')" -ge 12 ]
    refute_output --regexp 'FD (user|mnt):'
    refute_output --partial 'FD anon_inode:[pidfd]'
}

@test "--join rejects a shared memory segment that is too small" {
    # regression: open_existing() used to mmap sizeof(T) bytes of whatever was
    # under the name and every peer died with SIGBUS on first access. The tag
    # is derived from SLURM_JOBID/SLURM_STEPID, so it is plantable.
    local tag=jointest$$
    $SRUN -n1 bash -c \
        "f=/dev/shm/uenv-join_shm-squashfs-mount-\$SLURM_JOBID-$tag; : > \$f; chmod 600 \$f"

    run $SRUN -n2 bash -c \
        "export SLURM_STEPID=$tag; exec squashfs-mount --join --sqfs=$IMG:/user-environment -- true"
    assert_failure
    assert_output --partial "too small to hold"
    refute_output --partial "Bus error"
}

@test "--join without the Slurm environment is refused" {
    run env -u SLURM_STEPID -u SLURM_STEP_ID -u SLURM_JOBID -u SLURM_JOB_ID \
        -u SLURM_STEP_TASKS_PER_NODE -u SLURM_NODEID \
        squashfs-mount --join --sqfs=$IMG:/user-environment -- true
    assert_failure
    assert_output --partial "--join requires SLURM"
}

@test "--join inside a uenv session is refused" {
    # the check is in uenv run, not in squashfs-mount
    if [[ ! -x $UENV_BIN_PATH/uenv ]]; then
        skip "uenv is not built"
    fi
    run uenv run $IMG -- uenv run --join $IMG -- true
    assert_failure
    assert_output --partial "already running"
}

@test "--join keeps the mount alive when the leader exits first" {
    # The leader is an arbitrary rank. If the squashfuse daemons were tied to
    # its command instead of to the supervisor, the leader returning first
    # would leave every other rank with "Transport endpoint is not connected".
    write_leader_exit_script

    run $SRUN -n4 squashfs-mount --join --sqfs=$IMG:/user-environment -- $TMP/leader-exit.sh
    assert_success
    [ "$(echo "$output" | grep -c '^LEADER ')" -eq 1 ]
    [ "$(echo "$output" | grep -c '^FOLLOWER .* ok ')" -eq 3 ]
    refute_output --partial "Transport endpoint"
}

@test "--join shares a stack of images, also when the leader exits first" {
    # every image of the stack has its own squashfuse daemon: they all have to
    # outlive the leader
    local lib=$SQFS_LIB/apptool/standalone
    local stack=$lib/app42.squashfs:/user-environment,$lib/app43.squashfs:/user-environment,$lib/tool.squashfs:/user-environment

    run $SRUN -n4 squashfs-mount --join --sqfs=$stack -- \
        bash -c 'echo "SEEN $(stat -c %d /user-environment) $(echo /user-environment/modules/*/*)"'
    assert_success
    # four tasks, with the same mount and the files of all three images
    [ "$(echo "$output" | grep -c '^SEEN ')" -eq 4 ]
    [ "$(echo "$output" | grep '^SEEN ' | sort -u | wc -l)" -eq 1 ]
    assert_output --partial "/modules/app/42.0"
    assert_output --partial "/modules/app/43.0"
    assert_output --partial "/modules/tool/"

    write_leader_exit_script
    run $SRUN -n4 squashfs-mount --join --sqfs=$stack -- $TMP/leader-exit.sh
    assert_success
    [ "$(echo "$output" | grep -c '^LEADER ')" -eq 1 ]
    [ "$(echo "$output" | grep -c '^FOLLOWER .* ok ')" -eq 3 ]
    refute_output --partial "Transport endpoint"

    run $SRUN -n1 bash -c 'pgrep -x squashfs-mount || echo NO_DAEMONS'
    assert_output --partial "NO_DAEMONS"
}

@test "--join keeps the mount alive when a rank signals its process group" {
    # the supervisor and the daemons are in the process group of the ranks. Give
    # every rank the time to set its traps before the first signal.
    run $SRUN -n4 squashfs-mount --join --sqfs=$IMG:/user-environment -- bash -c '
        mnt=${UENV_MOUNT_LIST##*:}
        signals="TERM HUP INT QUIT USR1 USR2 ALRM"
        trap : $signals
        sleep 1
        for signal in $signals; do
            kill -$signal 0
        done
        sleep 1
        cat $mnt/meta/env.json > /dev/null && echo "ALIVE"'
    assert_success
    [ "$(echo "$output" | grep -c '^ALIVE')" -eq 4 ]

    # a stack has one daemon for each image: read a file of each of them
    local lib=$SQFS_LIB/apptool/standalone
    local stack=$lib/app42.squashfs:/user-environment,$lib/tool.squashfs:/user-environment
    run $SRUN -n4 squashfs-mount --join --sqfs=$stack -- bash -c '
        signals="TERM HUP INT QUIT USR1 USR2 ALRM"
        trap : $signals
        sleep 1
        for signal in $signals; do
            kill -$signal 0
        done
        sleep 1
        /user-environment/env/app/bin/app > /dev/null &&
            /user-environment/env/tool/bin/tool > /dev/null && echo "ALIVE"'
    assert_success
    [ "$(echo "$output" | grep -c '^ALIVE')" -eq 4 ]
}

@test "--join does not hold the output of the command open" {
    # the supervisor and the daemons live until the step ends: $(...) would wait
    # for them if they kept a write end of its pipe, as stdout or as any other
    # descriptor
    local lib=$SQFS_LIB/apptool/standalone
    local stack=$lib/app42.squashfs:/user-environment,$lib/tool.squashfs:/user-environment
    export stack
    run timeout 20 $SRUN -n4 bash -c '
        out=$(squashfs-mount --join --sqfs=$stack -- echo hello 2>&1 9>&1)
        echo "CAPTURED $out"'
    assert_success
    [ "$(echo "$output" | grep -c '^CAPTURED hello$')" -eq 4 ]
}

@test "--join works when the standard descriptors are closed" {
    # the descriptors that uenv opens are then 0, 1 and 2, which the daemons
    # point at /dev/null
    local lib=$SQFS_LIB/apptool/standalone
    local stack=$lib/app42.squashfs:/user-environment,$lib/tool.squashfs:/user-environment
    export stack
    export OUT=$TMP/closed
    run $SRUN -n4 bash -c '
        squashfs-mount --join --sqfs=$stack -- \
            cp /user-environment/meta/env.json $OUT.$SLURM_PROCID <&- >&- 2>&-'
    assert_success
    for rank in 0 1 2 3; do
        [ -s $OUT.$rank ]
    done
}

@test "--join can be repeated in one step, also when a rank is slow" {
    # the barrier has the same name every time: a fast rank must not find the
    # objects of the barrier that a slow rank has not joined, or not left
    export IMG
    run timeout 60 $SRUN -n4 bash -c '
        for round in $(seq 8); do
            if [ $((round % 4)) = $SLURM_PROCID ]; then
                sleep 0.3
            fi
            squashfs-mount --join --sqfs=$IMG:/user-environment -- true && echo "DONE"
        done'
    assert_success
    [ "$(echo "$output" | grep -c '^DONE')" -eq 32 ]

    run $SRUN -n1 bash -c 'ls /dev/shm/*uenv-join* 2>/dev/null || echo NO_IPC'
    assert_output --partial "NO_IPC"
}

@test "--join works when /dev/shm is hidden by one of the mounts" {
    run $SRUN -n2 squashfs-mount --join --tmpfs=/dev/shm -- echo DONE
    assert_success
    [ "$(echo "$output" | grep -c '^DONE')" -eq 2 ]

    run $SRUN -n1 bash -c 'ls /dev/shm/*uenv-join* 2>/dev/null || echo NO_IPC'
    assert_output --partial "NO_IPC"
}

@test "--join releases the mount once the step ends" {
    # The supervisor outlives every rank's command; what ends it is
    # slurmstepd's SIGKILL sweep of the step's cgroup. If that stopped
    # holding, daemons and the namespaces pinning the images would accumulate
    # on the node, one set per step.
    run $SRUN -n4 squashfs-mount --join --sqfs=$IMG:/user-environment -- true
    assert_success

    run $SRUN -n1 bash -c \
        'pgrep -x squashfs-mount || echo NO_DAEMONS; ls /dev/shm/uenv-join* 2>/dev/null || echo NO_IPC'
    assert_success
    assert_output --partial "NO_DAEMONS"
    assert_output --partial "NO_IPC"
}
