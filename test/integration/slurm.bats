# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

function setup() {
    # set the cluster name to be arapiles
    # this is required for tests to work when run on a vCluster
    # that sets this variable
    set -u
    export CLUSTER_NAME=arapiles

    # use an isolated XDG_CONFIG_HOME so tests are not affected by the
    # developer's real uenv config (e.g. an elastic URL that would cause
    # unexpected telemetry posts).
    # this must come first: teardown() runs even if setup() fails part way, and
    # it only removes the directory recorded in SLURM_TEST_XDG_CONFIG - never
    # whatever XDG_CONFIG_HOME was inherited from the caller.
    export SLURM_TEST_XDG_CONFIG=$(mktemp -d)
    export XDG_CONFIG_HOME=$SLURM_TEST_XDG_CONFIG

    bats_load_library bats-support
    bats_load_library bats-assert
    load ./common

    unset UENV_MOUNT_LIST

    export PATH="$UENV_BIN_PATH:$PATH"

    unset UENV_MOUNT_LIST

    # set up location for creation of working repos
    export TMP=$DATA/scratch
    reset_scratch_dir $TMP

    # force the system name to arapiles via the isolated user config.
    # a system config (e.g. /etc/uenv/config.toml on Alps) sets system_name and
    # takes priority over the CLUSTER_NAME environment variable, so the user
    # config must set it to override the system one. tests that write their own
    # config.toml append to this file (>>) to keep system_name.
    mkdir -p "${XDG_CONFIG_HOME}/uenv"
    cat > "${XDG_CONFIG_HOME}/uenv/config.toml" <<EOF
system_name = 'arapiles'
EOF

    # remove the bash function uenv, if an older version of uenv is installed on
    # the system
    unset -f uenv
}

function teardown() {
    stop_elastic_mock
    if [[ -n "${SLURM_TEST_XDG_CONFIG:-}" ]]; then
        rm -rf "$SLURM_TEST_XDG_CONFIG"
    fi
    # root-owned fixtures: setup()'s rm -rf cannot remove what root created
    if [ -d "${TMP:-}/rootowned" ] && sudo -n true 2>/dev/null; then
        sudo -n rm -rf "$TMP/rootowned"
    fi
}

@test "noargs" {
    # nothing is done if no --uenv is present and UENV_MOUNT_LIST is empty
    unset UENV_MOUNT_LIST
    run_srun_unchecked  bash -c 'findmnt -r | grep /user-environment'
    refute_output --partial '/user-environment'
}

@test "mount uenv" {
    export RP=$REPOS/apptool

    # if no mount point is provided the default provided by the uenv's meta
    # data should be used.

    # app has default mount /user-environment
    run_srun_unchecked --repo=$RP  --uenv=app/42.0 bash -c 'findmnt -r | grep /user-environment'
    assert_output --partial '/user-environment'

    SBATCH_UENV=app/42.0 run_srun_unchecked --repo=$RP bash -c 'findmnt -r | grep /user-environment'
    assert_output --partial '/user-environment'

    # tool has default mount /user-tools
    run_srun_unchecked --repo=$RP  --uenv=tool bash -c 'findmnt -r | grep /user-tools'
    assert_output --partial '/user-tools'

    # if the view is mounted, the app should be visible
    run_srun_unchecked --repo=$RP --uenv=app/42.0 --view=app app
    assert_output --partial 'hello app'

    # check SLURM_UENV, SBATCH_UENV_VIEW, SBATCH_UENV_REPO env variables
    # if the view is mounted, the app should be visible
    SBATCH_UENV=app/42.0 SBATCH_UENV_REPO=$RP SBATCH_UENV_VIEW=app run_srun_unchecked app
    assert_output --partial 'hello app'

    # if the view is mounted, the app should be visible
    run_srun_unchecked --repo=$RP --uenv=tool --view=tool tool
    assert_output --partial 'hello tool'

    # check that the correct uenv with name app is chosen
    run_srun_unchecked --repo=$RP --uenv=app/43.0 --view=app app --version
    assert_output --partial '43.0'
    run_srun_unchecked --repo=$RP --uenv=app/42.0 --view=app app --version
    assert_output --partial '42.0'

    # an error should be generated if an ambiguous uenv is requested
    run_srun_unchecked --repo=$RP  --uenv=app --view=app app --version
    assert_output --partial "error: more than one uenv matches the uenv description"

    run_srun_unchecked  --uenv=app/43.0 --repo=$REPOS/apptool --view=app app
    assert_output --partial 'hello app'
    run_srun_unchecked  --uenv=app/42.0:v1@arapiles%zen3,tool --repo=$REPOS/apptool --view=app,tool tool
    assert_output --partial 'hello tool'
}

@test "views" {
    export RP=$REPOS/apptool

    # if the view is mounted, the app should be visible
    run_srun_unchecked --repo=$RP --uenv=app/42.0 --view=app app
    assert_output --partial 'hello app'

    # if the view is mounted, the app should be visible
    run_srun_unchecked --repo=$RP --uenv=tool --view=tool tool
    assert_output --partial 'hello tool'

    # check multiple views + uenv
    run_srun_unchecked --repo=$RP --uenv=app/42.0,tool --view=app,tool bash -c "tool; app"
    assert_output --partial 'hello tool'
    assert_output --partial 'hello app'
    run_srun_unchecked --repo=$RP --uenv=app/42.0,tool --view=app:app,tool:tool bash -c "tool; app"
    assert_output --partial 'hello tool'
    assert_output --partial 'hello app'

    # check that default views load correctly
    unset WOMBAT
    run_srun_unchecked --repo=$RP --uenv=tool bash -c 'echo WOMBAT=$WOMBAT'
    assert_output --partial "WOMBAT=soup"
    run_srun_unchecked --repo=$RP --uenv=tool --no-default-view bash -c 'echo WOMBAT=$WOMBAT'
    assert_output --partial "WOMBAT="

    # check that invalid view names are caught
    run_srun_unchecked --repo=$RP --uenv=tool --view=tools true
    assert_output --partial "the view 'tools' does not exist"
    run_srun_unchecked --repo=$RP --uenv=app/42.0,tool --view=app:app,tool:tools true
    assert_output --partial "the view 'tools' does not exist"
    run_srun_unchecked --repo=$RP --uenv=app/42.0,tool --view=app:app,wombat:tool true
    assert_output --partial "the view 'wombat:tool' does not exist"

    # the tool view in the tool environment:
    # - sets TOOLVAR=SET
    # - unsets TOOLCONFLICT
    # check that this is the case
    export TOOLCONFLICT="yes"
    export TOOLCONFLICTS="yes"
    unset TOOLVAR
    run_srun_unchecked --repo=$REPOS/apptool --view=tool --uenv=tool -- printenv
    assert_success
    assert_line "TOOLVAR=SET"
    assert_line "TOOLCONFLICTS=yes"
    refute_line "TOOLCONFLICT=yes"
    unset TOOLCONFLICT
}

@test "fwd_non_posix_envvars" {
    export RP=$REPOS/apptool

    # check that exported bash functions (which have non-posix names) are forwarded correctly
    hello() { echo "hello world $1"; }
    export -f hello
    run_srun_unchecked --repo=$RP --uenv=app/42.0 --view=app bash -c 'hello hpc'
    assert_output "hello world hpc"
}

# check for invalid arguments passed to --uenv
@test "faulty --uenv argument" {
    export RP=$REPOS/apptool

    run_srun_unchecked --uenv=a:b:c true
    assert_output --partial 'expected a path'

    run_srun_unchecked --uenv=a? true
    assert_output --partial "invalid uenv description: unexpected symbol '?'"

    run_srun_unchecked --uenv=app: true
    assert_output --partial 'invalid uenv description:'

    run_srun_unchecked --uenv=app/42.0:v1@arapiles%zen3+ ls /user-environment
    assert_output --partial "invalid uenv description: unexpected symbol '+'"
}

@test "custom mount point" {
    export RP=$REPOS/apptool

    run_srun_unchecked --repo=$RP --uenv=app/42.0:/user-environment bash -c 'findmnt -r | grep /user-environment'
    assert_output --partial "/user-environment"
}

@test "duplicate mount fails" {
    export RP=$REPOS/apptool

    # duplicate images fail
    run_srun_unchecked  --repo=$RP --uenv=tool:/user-environment,app/42.0:/user-environment true
    assert_output --partial "more than one image mounted at the mount point '/user-environment'"
}

@test "duplicate image fails" {
    export RP=$REPOS/apptool

    # duplicate images fail
    run_srun_unchecked --repo=$RP --uenv=tool:/user-environment,tool true
    assert_output --partial "uenv is mounted more than once"
}

@test "empty --uenv argument" {
    run_srun_unchecked --repo=$REPOS/apptool --uenv='' true
    assert_output --partial 'invalid uenv description'
}

@test "sbatch" {
    run_sbatch <<EOF
#!/bin/bash
#SBATCH --uenv=app/42.0,tool
#SBATCH --repo=$REPOS/apptool
set -e

# this returns non-zero if nothing is mounted
srun findmnt /user-environment
srun findmnt /user-tools

# fails if the env var is not set
env | grep ^UENV_MOUNT_LIST=
env | grep ^UENV_REPO=
env | grep ^UENV_VIEW=
env | grep ^UENV_TELEMETRY=
env | grep ^UENV_LABEL=
env | grep ^SLURM_UENV=
env | grep ^SLURM_UENV_VIEW=
env | grep ^SLURM_UENV_REPO=
EOF

    slurm_log=$(mktemp)
    run uenv --repo=$REPOS/apptool run --view=tool tool -- sbatch --wait --output "${slurm_log}" --uenv-passthrough=use <<'EOF'
#!/bin/bash
set -e
tool
EOF
    assert_success

    # no need to wait because this should faile hard and fast
    slurm_log=$(mktemp)
    run uenv --repo=$REPOS/apptool run --view=tool tool -- sbatch <<'EOF'
#!/bin/bash
echo "should not get here"
EOF
    assert_failure

    slurm_log=$(mktemp)
    run uenv --repo=$REPOS/apptool run --view=tool tool -- sbatch --wait --output "${slurm_log}" --uenv-passthrough=ignore <<'EOF'
#!/bin/bash
set -e
# squashfs must not be mounted: PATH still has view entries but the
# mount point is empty, so findmnt must find nothing
srun bash -c '! findmnt /user-tools'
EOF
    assert_success
}

@test "sbatch override in srun" {
    # check that images mounted via sbatch --uenv are overriden when `--uenv` flag is given to srun
    run_sbatch <<EOF
#!/bin/bash
#SBATCH --uenv=app/42.0
#SBATCH --repo=$REPOS/apptool

set -e

# override --uenv and mount under /user-tools instead
srun --repo=$REPOS/apptool --uenv=tool findmnt /user-tools

# override, /user-environment must not be mounted
srun --repo=$REPOS/apptool --uenv=tool bash -c '! findmnt /user-environment'
EOF
}

@test "uenv start in sbatch should fail" {
    export UENV_REPO_PATH=$REPOS/apptool
    # check that images mounted via sbatch --uenv are overriden when `--uenv` flag is given to srun
    run run_sbatch <<EOF
#!/bin/bash

set -e

uenv --repo=$UENV_REPO_PATH start app/42.0
EOF
    [ "${status}" -eq "1" ]
    assert_output --partial "'uenv start' must be run in an interactive shell"
}

@test "srun does not re-apply view inside sbatch job" {
    # Verify two things when srun is called inside an sbatch job that has a uenv:
    #   1. the squashfs IS mounted in the remote context (srun's job)
    #   2. the view's PATH entries are NOT prepended again by srun
    #      (patches were applied once at allocation time; re-applying would push
    #      any PATH modifications made inside the job back behind the view entries)
    run_sbatch --repo=$REPOS/apptool <<'EOF'
#!/bin/bash
#SBATCH --uenv=tool
#SBATCH --view=tool
set -e

# the tool view has prepended its entries to PATH; now prepend /usr/wombat
export PATH=/usr/wombat:$PATH

# capture PATH as seen inside the srun remote context
srun_path=$(srun -n1 bash -c 'echo $PATH')

# /usr/wombat must still lead: if srun had re-applied the view it would have
# been pushed behind the view's entries
if [[ "$srun_path" != /usr/wombat:* ]]; then
    echo "FAIL: view was re-applied by srun, PATH=$srun_path"
    exit 1
fi

# squashfs must be mounted in the remote context
srun -n1 findmnt /user-tools
EOF
}

@test "elastic telemetry" {
    local RP=$REPOS/apptool

    local elastic_port
    elastic_port=$(elastic_mock free-port)

    local elastic_capture
    elastic_capture=$(mktemp)

    start_elastic_mock "$elastic_capture" "$elastic_port"

    # append elastic config to the isolated config created in setup()
    # (>> keeps the system_name written there)
    mkdir -p "${XDG_CONFIG_HOME}/uenv"
    printf '[elastic]\nurl = "http://127.0.0.1:%s"\n' "$elastic_port" \
        >> "${XDG_CONFIG_HOME}/uenv/config.toml"

    # run a full-setup srun (explicit --uenv triggers new-mount path which loads
    # config and populates config_g.elastic_config)
    run_srun_unchecked --repo="$RP" --uenv=tool --view=tool echo hello
    assert_success

    # wait for the asynchronous child process to POST to the mock server
    assert wait_elastic_post "$elastic_capture" 10

    run elastic_mock count "$elastic_capture"
    assert_output "1"

    run elastic_mock assert "$elastic_capture" name tool
    assert_success
    run elastic_mock assert "$elastic_capture" mount /user-tools
    assert_success
}

@test "elastic: srun passthrough" {
    # srun called inside a uenv run session (no --uenv flag to srun).
    # The plugin takes the passthrough path: telemetry is reconstructed from
    # UENV_MOUNT_LIST/UENV_VIEW (UENV_TELEMETRY is not set by the CLI), so
    # name="unknown" but mount is recoverable.
    local RP=$REPOS/apptool

    local elastic_port
    elastic_port=$(elastic_mock free-port)
    local elastic_capture
    elastic_capture=$(mktemp)

    start_elastic_mock "$elastic_capture" "$elastic_port"

    mkdir -p "${XDG_CONFIG_HOME}/uenv"
    printf '[elastic]\nurl = "http://127.0.0.1:%s"\n' "$elastic_port" \
        >> "${XDG_CONFIG_HOME}/uenv/config.toml"

    run uenv --repo="$RP" run --view=tool tool -- srun -n1 --oversubscribe echo hello
    assert_success

    assert wait_elastic_post "$elastic_capture" 10

    run elastic_mock count "$elastic_capture"
    assert_output "1"

    # UENV_TELEMETRY is set by uenv run so name is fully resolved
    run elastic_mock assert "$elastic_capture" name tool
    assert_success
    run elastic_mock assert "$elastic_capture" mount /user-tools
    assert_success
}

@test "elastic: sbatch uenv preamble with nested srun" {
    # sbatch with #SBATCH --uenv preamble, then srun inside with no flags.
    # sbatch runs in S_CTX_ALLOCATOR so slurm_spank_local_user_init is never
    # called for it — only the nested srun (S_CTX_LOCAL) posts telemetry.
    # One record expected.
    local RP=$REPOS/apptool

    local elastic_port
    elastic_port=$(elastic_mock free-port)
    local elastic_capture
    elastic_capture=$(mktemp)

    start_elastic_mock "$elastic_capture" "$elastic_port"

    mkdir -p "${XDG_CONFIG_HOME}/uenv"
    printf '[elastic]\nurl = "http://127.0.0.1:%s"\n' "$elastic_port" \
        >> "${XDG_CONFIG_HOME}/uenv/config.toml"

    run_sbatch --repo="$RP" <<'EOF'
#!/bin/bash
#SBATCH --uenv=tool
#SBATCH --view=tool
srun echo hello
EOF

    # one record: srun step inside the batch job (passthrough path)
    assert wait_elastic_post "$elastic_capture" 15

    run elastic_mock count "$elastic_capture"
    assert_output "1"

    run elastic_mock assert "$elastic_capture" name tool
    assert_success
    run elastic_mock assert "$elastic_capture" mount /user-tools
    assert_success
}

@test "elastic: sbatch multiple explicit srun steps" {
    # sbatch with no --uenv preamble; each srun step uses an explicit --uenv.
    # Two records expected, one per srun step (both take the new-mount path).
    local RP=$REPOS/apptool

    local elastic_port
    elastic_port=$(elastic_mock free-port)
    local elastic_capture
    elastic_capture=$(mktemp)

    start_elastic_mock "$elastic_capture" "$elastic_port"

    mkdir -p "${XDG_CONFIG_HOME}/uenv"
    printf '[elastic]\nurl = "http://127.0.0.1:%s"\n' "$elastic_port" \
        >> "${XDG_CONFIG_HOME}/uenv/config.toml"

    run_sbatch <<EOF
#!/bin/bash
srun --repo=$RP --uenv=tool --view=tool echo hello
srun --repo=$RP --uenv=app/42.0 --view=app app
EOF

    # wait for both async POSTs (one per srun step, sequential so order is deterministic)
    assert wait_elastic_post "$elastic_capture" 15 2

    run elastic_mock count "$elastic_capture"
    assert_output "2"

    run elastic_mock assert "$elastic_capture" name tool --record 0
    assert_success
    run elastic_mock assert "$elastic_capture" mount /user-tools --record 0
    assert_success

    run elastic_mock assert "$elastic_capture" name app --record 1
    assert_success
    run elastic_mock assert "$elastic_capture" mount /user-environment --record 1
    assert_success
}

#
# the job user's access to the image is what governs the mount
#
# The plugin mounts from a SPANK hook that Slurm runs as root, before it drops
# privileges. `--uenv=<file>:<mount>` is what carries a caller-named image to
# that hook: the submit-side checks only stat the file, so an image the user can
# see but not read passes them and reaches the compute node. The hook must
# refuse it there.
#
# Note that setting UENV_MOUNT_LIST directly is not a way in - with no uenv
# requested and none loaded, the local context unsets it before the step is
# launched.
#
# A refused image must fail the job, never the node: the plugin does not return
# the error from the hook that mounts (Slurm can drain the node for that), but
# fails each task before its command is exec'd, and prints the error to the
# task's stderr. See "Error policy" in src/slurm/plugin.cpp.
#

# The name of a node to run on, so that a test can check that node's state
# after running a job that fails on it.
function test_node() {
    srun -n1 --oversubscribe printenv SLURMD_NODENAME
}

function assert_node_not_drained() {
    run scontrol show node "$1"
    assert_success
    refute_output --partial "DRAIN"
}

@test "unreadable image is refused" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    cp $SQFS_PATH/app42.squashfs $TMP/unreadable.squashfs
    chmod 000 $TMP/unreadable.squashfs

    run_srun_unchecked --uenv=$TMP/unreadable.squashfs:/user-environment echo should-not-run
    assert_failure
    # the user sees why, and the command never ran
    assert_output --partial "unreadable.squashfs"
    refute_output --partial "should-not-run"
}

@test "a refused image in sbatch fails the job without draining the node" {
    # A failed batch step is the case where slurmctld drains the node ("batch
    # job complete failure") if the plugin returns an error from its hook. A
    # failed srun step does not drain the node either way, so there is no srun
    # version of this test.
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    cp $SQFS_PATH/app42.squashfs $TMP/unreadable.squashfs
    chmod 000 $TMP/unreadable.squashfs

    node=$(test_node)
    [ -n "$node" ]

    # --no-requeue: if the plugin regresses, Slurm blames the node and
    # requeues the job, which would then drain the node again as soon as it
    # was resumed.
    run_sbatch_unchecked -w "$node" --no-requeue \
        --uenv=$TMP/unreadable.squashfs:/user-environment \
        --wrap 'echo should-not-run'
    local sbatch_status=$status

    # checked first, so that a regression is reported as the drain itself,
    # rather than as one of its side effects on the job
    assert_node_not_drained "$node"

    # the job failed, the error is in its output, and the script never ran
    [ "$sbatch_status" -ne 0 ]
    run cat "$slurm_log"
    assert_output --partial "unreadable.squashfs"
    refute_output --partial "should-not-run"
}

@test "root-owned image is refused" {
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    make_root_owned_image $SQFS_PATH/app42.squashfs $TMP/rootowned/image.squashfs

    run_srun_unchecked --uenv=$ROOT_OWNED_IMAGE:/user-environment ls /user-environment
    remove_root_only_image $TMP/rootowned

    assert_failure
    # the contents of an image the user cannot read must not come back
    refute_output --partial "meta"
}

@test "a failed mount leaves slurmstepd's credentials intact" {
    # The hook assumes the job user's credentials on a thread of its own, so
    # that slurmstepd itself stays root. If it ever dropped the whole process
    # instead, the next step on the node would misbehave in ways that are hard
    # to attribute - so check the obvious end-to-end consequence here.
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    cp $SQFS_PATH/app42.squashfs $TMP/unreadable.squashfs
    chmod 000 $TMP/unreadable.squashfs

    run_srun_unchecked --uenv=$TMP/unreadable.squashfs:/user-environment true
    assert_failure

    run_srun_unchecked --repo=$REPOS/apptool --uenv=app/42.0 \
        bash -c 'findmnt -r | grep /user-environment'
    assert_output --partial "/user-environment"
}

@test "group-readable image mounts" {
    # Positive control for the supplementary-group half of the check: an image
    # the job user reaches only through a secondary group must still mount,
    # without the job having to pass --gid. This is what a check using the
    # primary gid alone would wrongly refuse.
    SQFS_PATH=$SQFS_LIB/apptool/standalone
    make_group_readable_image $SQFS_PATH/app42.squashfs $TMP/group.squashfs

    run_srun_unchecked --uenv=$GROUP_IMAGE:/user-environment /user-environment/env/app/bin/app
    assert_output --partial "hello app"
}

# The other tests start one task. With several tasks on a node the fuse backend
# takes another path: one task is elected to mount, from a supervisor process,
# and the others join its namespaces. On the kernel backend the tasks inherit
# the mounts of slurmstepd. Either way every task must see every image.
@test "several tasks on a node all see the uenv" {
    export RP=$REPOS/apptool

    run srun -n4 --oversubscribe --repo=$RP --uenv=app/42.0:/user-environment \
        bash -c 'echo "task $SLURM_PROCID $(/user-environment/env/app/bin/app) $(readlink /proc/self/ns/mnt)"'
    log "${output}"
    assert_success
    for task in 0 1 2 3; do
        assert_line --regexp "^task $task hello app mnt:"
    done
    # one set of mounts, shared by every task
    [ "$(printf '%s\n' "${lines[@]}" | grep '^task' | awk '{print $NF}' | sort -u | wc -l)" -eq 1 ]

    # the mount has to outlive the first task that finishes
    run srun -n3 --oversubscribe --repo=$RP --uenv=app/42.0:/user-environment \
        bash -c 'sleep $SLURM_PROCID; /user-environment/env/app/bin/app > /dev/null && echo "task $SLURM_PROCID done"'
    log "${output}"
    assert_success
    assert_line "task 2 done"
}

# Images nested in each other, in a step with several tasks: each image after
# the first is mounted on a directory of the image that it is inside. The
# mount list is given out of order, as a uenv session that srun inherits.
@test "several tasks on a node all see nested images" {
    SQFS=$SQFS_LIB/apptool/standalone/tool.squashfs
    export UENV_VIEW=
    export UENV_MOUNT_LIST=$SQFS:/user-environment/meta/meta,$SQFS:/user-environment/meta,$SQFS:/user-environment

    run srun -n4 --oversubscribe \
        bash -c 'echo "task $SLURM_PROCID $(findmnt -r -n -o TARGET | grep -c "^/user-environment") $(test -d /user-environment/meta/meta/meta && echo nested)"'
    log "${output}"
    assert_success
    for task in 0 1 2 3; do
        assert_line "task $task 3 nested"
    done

    # a mount point that is missing in the image fails the step, and leaves
    # the node in service
    export UENV_MOUNT_LIST=$SQFS:/user-environment,$SQFS:/user-environment/absent
    run srun -n2 --oversubscribe true
    log "${output}"
    assert_failure
    run sinfo -h -o "%T"
    assert_output "idle"
}
