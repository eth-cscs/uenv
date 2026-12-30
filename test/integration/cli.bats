# SPDX-FileCopyrightText: ETH Zürich
# SPDX-License-Identifier: BSD-3-Clause

function setup() {
    # set the cluster name to be arapiles
    # this is required for tests to work when run on a vCluster
    # that sets this variable
    set -u
    # USER may be unset in privileged containers (e.g. GitHub Actions with --privileged)
    export USER="${USER:-$(whoami)}"
    export CLUSTER_NAME=arapiles

    #echo "BATS_LIB_PATH $BATS_LIB_PATH" 1>&3
    bats_load_library bats-support
    bats_load_library bats-assert
    load ./common

    export PATH="$UENV_BIN_PATH:$PATH"

    unset UENV_MOUNT_LIST

    # set up location for creation of working repos
    export TMP=$DATA/scratch
    rm -rf $TMP
    mkdir -p $TMP

    # force the system name to arapiles via a user config file.
    # a system config (e.g. /etc/uenv/config.toml on Alps) sets system_name and
    # takes priority over the CLUSTER_NAME environment variable, so tests point
    # XDG_CONFIG_HOME at a throwaway user config that wins over the system one.
    export XDG_CONFIG_HOME=$TMP/user-config
    mkdir -p $XDG_CONFIG_HOME/uenv
    cat > $XDG_CONFIG_HOME/uenv/config.toml <<EOF
system_name = 'arapiles'
EOF
    # the registry listings fetched by the tests are cached here, not in the
    # user's home
    export XDG_CACHE_HOME=$TMP/cache

    # remove the bash function uenv, if an older version of uenv is installed on
    # the system
    unset -f uenv
}

function teardown() {
    :
}

@test "noargs" {
    run uenv
    assert_output --partial "uenv version $(cat $SRC_PATH/VERSION)"
    assert_success
}

@test "--version" {
    run uenv --version
    assert_output "$(cat $SRC_PATH/VERSION)"
    assert_success
}

@test "config" {
    cat >> $XDG_CONFIG_HOME/uenv/config.toml <<EOF
default_registry = 'cscs'

[[registries]]
name = 'cscs'
url = 'https://jfrog.svc.cscs.ch/uenv'
namespace = 'production/deploy'

[[registries]]
name = 'local'
url = 'http://localhost:5000'

[label]
at = 'cluster'
EOF
    run uenv --no-color config
    assert_success
    assert_line "  system:      arapiles"
    assert_line "  registries:  cscs:https://jfrog.svc.cscs.ch/uenv production/deploy (default)"
    assert_line "               local:http://localhost:5000"
    assert_line "  label:       @cluster %uarch"
}

@test "repo create" {
    RP=$(mktemp -d $TMP/create-XXXXXX)
    rmdir $RP
    run uenv repo create $RP
    assert_success
    assert_output --partial "the repository $RP has been created"
    assert [ -e $RP/v2/index.db ]
    run uenv repo status $RP
    assert_line --index 0 "cli:$RP is readwrite"

    # create a repo in the same location: this is an error
    run uenv repo create $RP
    assert_failure
    assert_line --partial "unable to create repository"

    RP=$TMP/ro
    mkdir --mode=-w $RP
    run uenv repo create $RP/test
    assert_failure
    assert_line --partial "error: unable to create repository"
    if [ "$(id -u)" -ne 0 ]; then
        assert_line --partial "Permission denied"
    fi
}

@test "repo status" {
    local RP=$TMP/apptool
    uenv repo create $RP > /dev/null

    # using --repo flag to uenv: name is derived from the path basename
    run uenv --repo=$RP repo status
    assert_success
    assert_line --index 0 "apptool:$RP is readwrite"

    # as a positional argument to the repo status command itself
    run uenv repo status $RP
    assert_success
    assert_line --index 0 "cli:$RP is readwrite"

    # no error for a path that does not exist
    run uenv repo status /wombat
    assert_success
    assert_line --index 0 "cli:/wombat is not a repository"

    # a repository of uenv 10
    run uenv repo status $REPOS/apptool
    assert_success
    assert_line --index 0 "cli:$REPOS/apptool is out of date"

    # a --repo flag that can't be parsed is reported with the reason
    run uenv --repo='a=b=c' repo status
    assert_failure
    assert_output --partial "invalid --repo argument: expected a path"

    run uenv repo status --json $RP
    assert_success
    [ "$(echo "$output" | jq -r '.repos[0].status')" = readwrite ]
    [ "$(echo "$output" | jq -r '.repos[0].name')" = cli ]
    [ "$(echo "$output" | jq -c '.repos[0].updates')" = '[]' ]

    if [ "$(id -u)" -ne 0 ]; then
        chmod -w $RP
        run uenv repo status $RP
        chmod +w $RP
        assert_success
        assert_line --index 0 "cli:$RP is readonly"

        chmod -w $RP
        run uenv repo update $RP
        chmod +w $RP
        assert_failure
        assert_output --partial "is read only"
    fi
}

@test "repo update deletes unused files" {
    local RP=$TMP/prune
    uenv repo create $RP > /dev/null
    # a blob that no image uses, and a download that did not complete
    local blob=$RP/v2/blobs/sha256/$(printf 'a%.0s' {1..64})
    head -c 5000 /dev/zero > $blob
    mkdir -p $RP/v2/tmp
    touch $RP/v2/tmp/x.part

    # new files are kept: an add or a pull can be writing them
    run uenv repo status $RP
    assert_success
    assert_output --partial "has 2 unused files that changed in the last 24 hours"
    run uenv repo update $RP
    assert_success
    assert_output --partial "kept 2 unused files"
    [ -e $blob ]
    [ -e $RP/v2/tmp/x.part ]

    # files that did not change in the last 24 hours are deleted
    touch -d '2 days ago' $blob
    run uenv repo status --json $RP
    [ "$(echo "$output" | jq -c '.repos[0].updates')" = '["prune"]' ]
    [ "$(echo "$output" | jq -c '.repos[0].prune')" = '{"bytes":5000,"files":1,"recent":1}' ]
    run uenv repo update $RP
    assert_success
    assert_output --partial "deleted 1 unused files"
    [ ! -e $blob ]
    [ -e $RP/v2/tmp/x.part ]

    # --force also deletes the new files
    run uenv repo update --force $RP
    assert_success
    assert_output --partial "deleted 1 unused files"
    [ ! -e $RP/v2/tmp/x.part ]

    run uenv repo update /wombat
    assert_failure
    assert_output --partial "there is no repository at /wombat"
}

@test "image ls" {
    local RP=$TMP/apptool
    make_apptool_repo $RP

    run uenv --repo=$RP image ls
    assert_success
    assert_line --index 0 --partial "repo apptool"
    assert_line --index 1 --regexp "^uenv\s+meta\s+id\s+size"
    assert_output --regexp "app/42.0:v1\s+system=arapiles,uarch=zen3"
    assert_output --regexp "app/43.0:v1\s+system=arapiles,uarch=zen3"
    assert_output --regexp "tool/17.3.2:v1\s+system=arapiles,uarch=zen3"

    # use space instead of = for the --repo option, to check
    # that both methods work.
    run uenv --repo $RP image ls --no-header
    assert_success
    refute_line --regexp "^uenv\s+meta"
    assert_line --partial "app/42.0:v1"
    assert_line --partial "app/43.0:v1"
    assert_line --partial "tool/17.3.2:v1"
    [ "${#lines[@]}" -eq 3 ]

    # a label of the form "@system" with no name, and "@*" for each system
    for label in @arapiles @'*'; do
        run uenv --repo=$RP image ls --no-header $label
        assert_success
        [ "${#lines[@]}" -eq 3 ]
    done
    run uenv --repo=$RP image ls --no-header @daint
    assert_success
    assert_output ""

    # a name matches each name that starts with it, unless --no-partials
    run uenv --repo=$RP image ls --no-header ap
    assert_success
    assert_line --partial "app/42.0:v1"
    assert_line --partial "app/43.0:v1"
    refute_line --partial "tool/17.3.2:v1"
    run uenv --repo=$RP image ls --no-header --no-partials ap
    assert_success
    assert_output ""
    run uenv --repo=$RP image ls --no-header --no-partials app
    assert_success
    [ "${#lines[@]}" -eq 2 ]

    run uenv --repo=$RP image ls --no-header app/43.0
    assert_success
    refute_line --partial "app/42.0:v1"
    assert_line --partial "app/43.0:v1"
    refute_line --partial "tool/17.3.2:v1"

    # an id
    local id=$(uenv --repo=$RP image ls --no-header --format='{id}' tool)
    run uenv --repo=$RP image ls --no-header $id
    assert_success
    assert_line --partial "tool/17.3.2:v1"
    [ "${#lines[@]}" -eq 1 ]

    # empty output if --no-header is used and there are no matches
    run uenv --repo=$RP image ls wombat --no-header
    assert_success
    assert_output ""

    run uenv --repo=/wombat image ls --no-header
    assert_failure
    assert_output --partial "the repository '/wombat' does not exist"

    # a repository of uenv 10 must be updated first
    run uenv --repo=$REPOS/apptool image ls
    assert_failure
    assert_output --partial "is out of date"

    run uenv --repo=$RP image ls --format='{name}/{version}:{tag}@{system}%{uarch}' app
    assert_success
    assert_line --index 0 "app/42.0:v1@arapiles%zen3"
    assert_line --index 1 "app/43.0:v1@arapiles%zen3"

    run uenv --repo=$RP image ls --json --format='{name}' app
    assert_failure
    assert_output --partial "can't be set at the same time"

    # test --json output
    run uenv --repo=$RP image ls --json app
    assert_success
    assert_equal "$(echo "$output" | jq 'length')" "2"
    # each record carries a repo field identifying its source
    assert_equal "$(echo "$output" | jq -r '.[0].repo.name')" "apptool"

    # empty results is not an error
    run uenv --repo=$RP image ls --json doesnotexist
    assert_success
    assert_equal "$(echo "$output" | jq 'length')" "0"
}

@test "image ls of layers" {
    local RP=$TMP/layers
    local sqfs=$SQFS_LIB/apptool/standalone
    uenv repo create $RP > /dev/null
    uenv --repo=$RP image add tool/1.0:v1@arapiles%zen3 $sqfs/tool.squashfs > /dev/null
    uenv --repo=$RP image add +app/42.0:v1%zen3 $sqfs/app42.squashfs > /dev/null

    # a bare + lists the layers on their own
    run uenv --repo=$RP image ls --no-header +
    assert_success
    assert_line --regexp '^\+app/42.0:v1\s+uarch=zen3'
    [ "${#lines[@]}" -eq 1 ]

    # --all also lists the layers that are only inside images
    run uenv --repo=$RP image ls --no-header + --all
    assert_success
    assert_line --partial "+app/42.0:v1"
    assert_line --partial "+tool/1.0:v1"
    [ "${#lines[@]}" -eq 2 ]

    # a label lists each layer that matches it
    run uenv --repo=$RP image ls --no-header +tool
    assert_success
    assert_line --partial "+tool/1.0:v1"

    # images and layers are not mixed
    run uenv --repo=$RP image ls --no-header
    assert_success
    assert_line --partial "tool/1.0:v1"
    [ "${#lines[@]}" -eq 1 ]

    run uenv --repo=$RP image ls --json +
    assert_success
    assert_equal "$(echo "$output" | jq -r '.[0].kind')" "layer"
}

@test "image add" {
    local RP=$(mktemp -d $TMP/create-XXXXXX)
    rmdir $RP
    local sqfs=$SQFS_LIB/apptool/standalone
    run uenv repo create $RP
    assert_success

    run uenv --repo=$RP image add wombat/24:v1@arapiles%zen3 $sqfs/tool.squashfs
    assert_success
    assert_output --regexp "added wombat/24:v1 id=[0-9a-f]{16} digest=sha256:[0-9a-f]{64}"
    refute_output --partial "warning"
    refute_output --partial "error"

    # trying to add the same image should be a failure
    run uenv --repo=$RP image add wombat/24:v1@arapiles%zen3 $sqfs/tool.squashfs
    assert_failure
    assert_output --partial "uenv already exists"

    # the same file with a different label is a different image, and its
    # squashfs file is stored once
    run uenv --repo=$RP image add numbat/24:v1@arapiles%zen3 $sqfs/tool.squashfs
    assert_success
    local wombat=$(uenv --repo=$RP image inspect --json wombat/24:v1 | jq -r '.layers[0].squashfs')
    local numbat=$(uenv --repo=$RP image inspect --json numbat/24:v1 | jq -r '.layers[0].squashfs')
    [ -f "$wombat" ]
    [ "$wombat" = "$numbat" ]
    # the blob of the squashfs file is the file
    [ "$(basename $wombat)" = "$(sha256sum $sqfs/tool.squashfs | cut -d' ' -f1)" ]
    cmp $wombat $sqfs/tool.squashfs

    # the system and the uarch are optional
    run uenv --repo=$RP image add bilby/24:v1 $sqfs/app42.squashfs
    assert_success

    run uenv --repo=$RP image ls --no-header @'*'
    assert_success
    assert_line --partial 'wombat/24:v1'
    assert_line --partial 'numbat/24:v1'
    assert_line --partial 'bilby/24:v1'
    [ "${#lines[@]}" -eq "3" ]

    # test that moving an image into place works
    # we have to move the image from the same file system as the repo
    # so we use a copy in TMP/scratch
    local sqfs_file=$TMP/app43.squashfs
    cp $sqfs/app43.squashfs $sqfs_file
    run uenv --repo=$RP image add --move quokka/24:v1@arapiles%zen3 $sqfs_file
    assert_success
    refute_output --partial "warning"
    refute_output --partial "error"
    # assert that the input file was moved properly
    [ ! -f $sqfs_file ]
    run uenv --repo=$RP image ls --no-header quokka
    assert_line --partial 'quokka/24:v1'

    # labels that are not complete or not valid, and files that are not there
    run uenv --repo=$RP image add wombat $sqfs/tool.squashfs
    assert_failure
    assert_output --partial "must provide at least name/version:tag"
    run uenv --repo=$RP image add wombat/24 $sqfs/tool.squashfs
    assert_failure
    assert_output --partial "must provide at least name/version:tag"
    run uenv --repo=$RP image add 'wombat/24:v1 2' $sqfs/tool.squashfs
    assert_failure
    assert_output --partial "is not valid"
    run uenv --repo=$RP image add dingo/24:v1 $TMP/wombat.squashfs
    assert_failure
    assert_output --partial "does not exist"
    # a squashfs file with no meta/env.json
    run uenv --repo=$RP image add dingo/24:v1 $DATA/v1-repos/no-meta.squashfs
    assert_failure
    assert_output --partial "has no meta/env.json"
}

@test "image add with --meta" {
    local RP=$TMP/meta
    uenv repo create $RP > /dev/null
    local env=$TMP/env.json
    cat > $env <<EOF
{
    "name": "ignored",
    "description": "from --meta",
    "mount": "/opt/custom",
    "relocatable": true,
    "views": {"custom": {"description": "a custom view", "env": {"version": 1, "values": {"list": {}, "scalar": {"CUSTOM": "yes"}}}}},
    "default-view": "custom"
}
EOF

    # a squashfs file with no meta/env.json
    run uenv --repo=$RP image add dingo/24:v1@arapiles%zen3 $DATA/v1-repos/no-meta.squashfs
    assert_failure
    assert_output --partial "give one with --meta"
    run uenv --repo=$RP image add --meta=$env dingo/24:v1@arapiles%zen3 $DATA/v1-repos/no-meta.squashfs
    assert_success
    run uenv --repo=$RP image inspect --json dingo/24:v1
    assert_success
    # the label gives the name: the name in env.json is not used
    assert_equal "$(echo "$output" | jq -r '.label')" "dingo/24:v1"
    assert_equal "$(echo "$output" | jq -r '.description')" "from --meta"
    assert_equal "$(echo "$output" | jq -r '.layers[0].mount')" "/opt/custom"
    assert_equal "$(echo "$output" | jq -r '.layers[0].relocatable')" "true"
    assert_equal "$(echo "$output" | jq -r '.layers[0].overlay')" "false"
    assert_equal "$(echo "$output" | jq -r '.default_views[0]')" "custom"

    # the env.json replaces the meta/env.json of the file
    run uenv --repo=$RP image add --meta $env wombat/24:v1 $SQFS_LIB/apptool/standalone/tool.squashfs
    assert_success
    run uenv --repo=$RP image inspect --json wombat/24:v1
    assert_equal "$(echo "$output" | jq -r '.layers[0].mount')" "/opt/custom"
    assert_equal "$(echo "$output" | jq -c '[.views | keys[]]')" '["custom"]'
    # the same file with its own meta/env.json is a different layer
    run uenv --repo=$RP image add numbat/24:v1 $SQFS_LIB/apptool/standalone/tool.squashfs
    assert_success
    run uenv --repo=$RP image inspect --json numbat/24:v1
    assert_equal "$(echo "$output" | jq -r '.layers[0].mount')" "/user-tools"
    assert_equal "$(echo "$output" | jq -r '.layers[0].relocatable')" "false"

    # an overlay layer on its own
    sed -e 's/"relocatable": true/"overlay": true/' $env > $TMP/overlay.json
    run uenv --repo=$RP image add --meta=$TMP/overlay.json +patch/1:v1 $SQFS_LIB/apptool/standalone/app42.squashfs
    assert_success
    run uenv --repo=$RP image inspect --json +patch/1:v1
    assert_equal "$(echo "$output" | jq -r '.layers[0].overlay')" "true"

    # an env.json that is not there, or not valid
    run uenv --repo=$RP image add --meta=$TMP/none.json bilby/24:v1 $SQFS_LIB/apptool/standalone/app42.squashfs
    assert_failure
    assert_output --partial "invalid --meta file"
    echo '{"mount": "/opt/x", "relocatable": "yes"}' > $TMP/bad.json
    run uenv --repo=$RP image add --meta=$TMP/bad.json bilby/24:v1 $SQFS_LIB/apptool/standalone/app42.squashfs
    assert_failure
    assert_output --partial "the field 'relocatable' is not true or false"
    run uenv --repo=$RP image ls --no-header bilby
    assert_output ""
}

@test "image add a layer" {
    local RP=$TMP/layer
    local sqfs=$SQFS_LIB/apptool/standalone
    uenv repo create $RP > /dev/null

    run uenv --repo=$RP image add +tools/1.0:v1%zen3 $sqfs/tool.squashfs
    assert_success
    assert_output --partial "added +tools/1.0:v1"

    # a layer is not an image
    run uenv --repo=$RP image ls --no-header
    assert_output ""
    run uenv --repo=$RP image inspect --json +tools/1.0:v1
    assert_success
    assert_equal "$(echo "$output" | jq -r '.kind')" "layer"
    assert_equal "$(echo "$output" | jq -c '.meta')" '{"uarch":"zen3"}'

    # the label of a layer and of an image can be the same
    run uenv --repo=$RP image add tools/1.0:v1@arapiles%zen3 $sqfs/tool.squashfs
    assert_success
    run uenv --repo=$RP image add +tools/1.0:v1%zen3 $sqfs/tool.squashfs
    assert_failure
    assert_output --partial "uenv already exists"

    # a layer on its own has no system
    run uenv --repo=$RP image add +app/1.0:v1@arapiles $sqfs/app42.squashfs
    assert_failure
    assert_output --partial "a layer on its own has no system"
}

@test "image inspect" {
    local RP=$TMP/apptool
    make_apptool_repo $RP

    run uenv --repo=$RP image inspect tool
    assert_success
    assert_line --index 0 "image tool/17.3.2:v1"
    assert_output --partial "repo: apptool:$RP"
    assert_output --regexp "digest: sha256:[0-9a-f]{64}"
    assert_output --partial "system: arapiles"
    assert_output --partial "uarch: zen3"
    assert_output --regexp "tool\s+[0-9a-f]{16}\s+tool/17.3.2:v1\s+/user-tools"

    # uenv inspect is the same command
    run uenv --repo=$RP inspect tool
    assert_success
    assert_line --index 0 "image tool/17.3.2:v1"

    run uenv --repo=$RP image inspect --json tool
    assert_success
    assert_equal "$(echo "$output" | jq -r '.kind')" "image"
    assert_equal "$(echo "$output" | jq -r '.label')" "tool/17.3.2:v1"
    assert_equal "$(echo "$output" | jq -r '.repo')" "apptool:$RP"
    assert_equal "$(echo "$output" | jq -r '.layers | length')" "1"
    assert_equal "$(echo "$output" | jq -r '.layers[0].mount')" "/user-tools"
    local id=$(echo "$output" | jq -r '.id')
    local digest=$(echo "$output" | jq -r '.digest')
    [ "$id" = "${digest:7:16}" ]

    # the squashfs file of the layer exists, and its name is its sha256
    local sqfs=$(echo "$output" | jq -r '.layers[0].squashfs')
    [ -f $sqfs ]
    [ "$(sha256sum $sqfs | cut -d' ' -f1)" = "$(basename $sqfs)" ]

    # by id, and by digest
    run uenv --repo=$RP image inspect --json $id
    assert_success
    assert_equal "$(echo "$output" | jq -r '.digest')" "$digest"
    run uenv --repo=$RP image inspect --json $digest
    assert_success
    assert_equal "$(echo "$output" | jq -r '.label')" "tool/17.3.2:v1"

    # a squashfs file is a layer with no digest
    run uenv image inspect --json $SQFS_LIB/apptool/standalone/app42.squashfs
    assert_success
    assert_equal "$(echo "$output" | jq -r '.kind')" "layer"
    assert_equal "$(echo "$output" | jq -r '.digest')" "null"

    # a list is the session that uenv would start
    run uenv --repo=$RP image inspect --json tool,app/42.0
    assert_success
    assert_equal "$(echo "$output" | jq -r '.kind')" "session"
    assert_equal "$(echo "$output" | jq -r '.label')" "tool,app"
    assert_equal "$(echo "$output" | jq -r '.layers | length')" "2"

    # a label that matches more than one image, and one that matches none
    run uenv --repo=$RP image inspect app
    assert_failure
    assert_output --partial "app/42.0:v1"
    assert_output --partial "app/43.0:v1"
    run uenv --repo=$RP image inspect wombat
    assert_failure
    assert_output --partial "no image matches 'wombat'"
}

@test "image rm" {
    local RP=$(mktemp -d $TMP/create-XXXXXX)
    rmdir $RP
    local sqfs=$SQFS_LIB/apptool/standalone
    uenv repo create $RP > /dev/null

    # the wombat images have the same squashfs file
    uenv --repo=$RP image add wombat/24:rc1@arapiles%zen3 $sqfs/tool.squashfs > /dev/null
    uenv --repo=$RP image add wombat/24:v1@arapiles%zen3  $sqfs/tool.squashfs > /dev/null
    uenv --repo=$RP image add bilby/24:v1@arapiles%zen3   $sqfs/app42.squashfs > /dev/null
    uenv --repo=$RP image add +numbat/24:v1%zen3          $sqfs/app43.squashfs > /dev/null

    # removing a uenv that is not in the repo is an error
    for pattern in dingo/24:rc1@arapiles%zen3 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa aaaaaaaaaaaaaaaa
    do
        run uenv --repo=$RP image rm $pattern
        assert_failure
        assert_output --partial "no image matches '$pattern'"
    done
    # a label must give at least name/version:tag
    run uenv --repo=$RP image rm wombat
    assert_failure
    assert_output --partial "does not provide at least name/version:tag"
    run uenv --repo=$RP image rm wombat/24
    assert_failure
    assert_output --partial "does not provide at least name/version:tag"

    # the squashfs file that two images use is deleted with the last of them
    local file=$(uenv --repo=$RP image inspect --json wombat/24:rc1 | jq -r '.layers[0].squashfs')
    [ -f $file ]
    run uenv --repo=$RP image rm wombat/24:rc1
    assert_success
    assert_output --regexp "removed wombat/24:rc1 id=[0-9a-f]{16}"
    [ -f $file ]
    run uenv --repo=$RP image ls --no-header wombat
    assert_line --partial "wombat/24:v1"
    [ "${#lines[@]}" -eq 1 ]

    # remove by id
    local id=$(uenv --repo=$RP image ls --no-header --format='{id}' wombat)
    run uenv --repo=$RP image rm $id
    assert_success
    [ ! -f $file ]
    run uenv --repo=$RP image ls --no-header wombat
    assert_output ""

    # remove by digest
    local digest=$(uenv --repo=$RP image ls --no-header --format='{digest}' bilby)
    run uenv --repo=$RP image rm $digest
    assert_success
    run uenv --repo=$RP image ls --no-header
    assert_output ""

    # a layer on its own, which needs the layer marker
    run uenv --repo=$RP image rm numbat/24:v1
    assert_failure
    run uenv --repo=$RP image rm +numbat/24:v1
    assert_success
    run uenv --repo=$RP image ls --no-header + --all
    assert_output ""

    # nothing is left in the repository
    [ -z "$(ls $RP/v2/blobs/sha256)" ]

    # a layer that is only inside an image is removed with the image
    uenv --repo=$RP image add bilby/24:v1@arapiles%zen3 $sqfs/app42.squashfs > /dev/null
    run uenv --repo=$RP image rm +bilby/24:v1
    assert_failure
    assert_output --partial "is part of an image"
}

@test "image rm with files that can't be deleted" {
    [ "$(id -u)" -ne 0 ] || skip "root ignores file permissions"

    local RP=$TMP/locked
    uenv repo create $RP > /dev/null
    uenv --repo=$RP image add wombat/24:v1@arapiles%zen3 $SQFS_LIB/apptool/standalone/tool.squashfs > /dev/null
    local file=$(uenv --repo=$RP image inspect --json wombat/24:v1 | jq -r '.layers[0].squashfs')

    # the files can't be deleted from a read-only blob directory
    chmod 555 $RP/v2/blobs/sha256
    run uenv --repo=$RP image rm wombat/24:v1
    chmod 755 $RP/v2/blobs/sha256

    # the record is removed before the files, so the uenv is no longer listed,
    # and the files are left for repo update
    assert_success
    assert_output --partial "removed wombat/24:v1"
    run uenv --repo=$RP image ls --no-header wombat
    assert_output ""
    [ -f $file ]

    run uenv repo update --force $RP
    assert_success
    [ ! -f $file ]
}

@test "repo update removes stale records" {
    local RP=$TMP/stale
    local sqfs=$SQFS_LIB/apptool/standalone
    uenv repo create $RP > /dev/null
    uenv --repo=$RP image add wombat/24:v1@arapiles%zen3 $sqfs/tool.squashfs > /dev/null
    uenv --repo=$RP image add bilby/24:v1@arapiles%zen3  $sqfs/app42.squashfs > /dev/null
    local stale=$(uenv --repo=$RP image ls --no-header --format='{digest}' wombat)

    # the squashfs file of wombat is missing: the record is stale
    rm $(uenv --repo=$RP image inspect --json wombat/24:v1 | jq -r '.layers[0].squashfs')

    run uenv repo status $RP
    assert_success
    assert_output --partial "has missing uenv images"
    assert_output --partial "$stale wombat/24:v1"
    run uenv repo status --json $RP
    assert_equal "$(echo "$output" | jq -r '.repos[0]."digest-remove"[0].digest')" "$stale"

    run uenv repo update $RP
    assert_success
    assert_output --partial "removing stale ref $stale"

    run uenv --repo=$RP image ls --no-header
    refute_output --partial "wombat/24:v1"
    assert_output --partial "bilby/24:v1"
}

@test "multi repo --repo flag" {
    local RP1=$TMP/repo1
    local RP2=$TMP/repo2
    run uenv repo create $RP1
    assert_success
    run uenv repo create $RP2
    assert_success

    # two paths: names are derived from the path basenames
    run uenv --repo=$RP1,$RP2 repo status
    assert_success
    assert_line "repo1:$RP1 is readwrite"
    assert_line "repo2:$RP2 is readwrite"
    [ "${#lines[@]}" -eq 2 ]

    # name=path syntax assigns explicit names
    run uenv --repo=first=$RP1,second=$RP2 repo status
    assert_success
    assert_line "first:$RP1 is readwrite"
    assert_line "second:$RP2 is readwrite"
    [ "${#lines[@]}" -eq 2 ]

    # a non-existent path in the list is an error
    run uenv --repo=$RP1,/wombat repo status
    assert_failure

    # populate repos with distinct images and verify image ls returns both
    run uenv --repo=first=$RP1 image add app/1.0:v1@arapiles%zen3 $SQFS_LIB/apptool/standalone/app42.squashfs
    assert_success
    run uenv --repo=second=$RP2 image add tool/1.0:v1@arapiles%zen3 $SQFS_LIB/apptool/standalone/tool.squashfs
    assert_success

    run uenv --repo=first=$RP1,second=$RP2 image ls --no-header
    assert_success
    assert_line --partial "app/1.0:v1"
    assert_line --partial "tool/1.0:v1"

    # table output has a section header per repo
    run uenv --repo=first=$RP1,second=$RP2 image ls
    assert_success
    assert_output --partial "repo first"
    assert_output --partial "repo second"

    # json output: each record carries a repo field
    run uenv --repo=first=$RP1,second=$RP2 image ls --json
    assert_success
    assert_equal "$(echo "$output" | jq -r '[.[].repo.name] | sort | join(",")')" "first,second"

    # the first repository is the one that add and rm change
    run uenv --repo=first=$RP1,second=$RP2 image rm tool/1.0:v1
    assert_failure
}

@test "multi repo toml config" {
    local RP1=$TMP/repo1
    local RP2=$TMP/repo2
    uenv repo create $RP1 > /dev/null
    uenv repo create $RP2 > /dev/null

    XDG=$TMP/xdg
    mkdir -p $XDG/uenv
    cat > $XDG/uenv/config.toml <<EOF
system_name = 'arapiles'

[[repositories]]
name = 'first'
path = '$RP1'

[[repositories]]
name = 'second'
path = '$RP2'
EOF

    # use XDG_CONFIG_HOME to redirect user config, and a fake HOME to suppress
    # default repo detection.
    FAKE_HOME=$(mktemp -d $TMP/home-XXXXXX)
    run env HOME=$FAKE_HOME XDG_CONFIG_HOME=$XDG uenv repo status
    assert_success
    assert_line "first:$RP1 is readwrite"
    assert_line "second:$RP2 is readwrite"

    # populate repos with distinct images and verify image ls searches both
    run env HOME=$FAKE_HOME XDG_CONFIG_HOME=$XDG uenv --repo=first=$RP1 image add \
        app/1.0:v1@arapiles%zen3 $SQFS_LIB/apptool/standalone/app42.squashfs
    assert_success
    run env HOME=$FAKE_HOME XDG_CONFIG_HOME=$XDG uenv --repo=second=$RP2 image add \
        tool/1.0:v1@arapiles%zen3 $SQFS_LIB/apptool/standalone/tool.squashfs
    assert_success

    run env HOME=$FAKE_HOME XDG_CONFIG_HOME=$XDG uenv image ls --no-header
    assert_success
    assert_line --partial "app/1.0:v1"
    assert_line --partial "tool/1.0:v1"
}

@test "user config that can't be examined is not fatal" {
    [ "$(id -u)" -ne 0 ] || skip "root ignores file permissions"

    local config_home=$TMP/noaccess
    mkdir -p $config_home/uenv
    echo "color = false" > $config_home/uenv/config.toml
    chmod 000 $config_home

    XDG_CONFIG_HOME=$config_home run uenv
    chmod 700 $config_home

    assert_success
    assert_output --partial "unable to examine"
    # the existing configuration must not have been replaced by the default
    assert_equal "$(cat $config_home/uenv/config.toml)" "color = false"
}

@test "malformed user config is reported, not fatal" {
    # a broken user config is a warning and uenv keeps working: a DEL where a
    # key is expected, a dotted key deeper than the parser's nesting limit, an
    # empty repositories array, and a non-ascii byte in a key position.
    local cfg=$XDG_CONFIG_HOME/uenv/config.toml

    printf '[\n\x7f' > $cfg
    run uenv
    assert_success
    assert_output --partial "config.toml"
    assert_output --partial "line 1"

    python3 -c "print('[' + '.'.join(['a']*100000) + ']\nx = 1')" > $cfg
    run uenv
    assert_success
    assert_output --partial "dotted key depth"

    printf 'system_name = "arapiles"\nrepositories = []\n' > $cfg
    run uenv
    assert_success
    refute_output --partial "config.toml"

    # a non-ascii byte in a key position
    printf '1\xc3\x81\t' > $cfg
    run uenv
    assert_success
    assert_output --partial "config.toml"
}

@test "licenses prints the licence and the third-party notices" {
    run uenv licenses
    assert_success
    diff <(uenv licenses) <(cat $SRC_PATH/LICENSE $SRC_PATH/THIRD-PARTY-NOTICES)
}

@test "licenses --summary lists the components of this build" {
    local backend
    backend=$(jq -r '.[] | select(.name == "mount_backend") | .value' \
        $BUILD_PATH/meson-info/intro-buildoptions.json)

    run uenv licenses --summary
    assert_success
    assert_line --regexp '^uenv +[0-9][^ ]* +BSD-3-Clause$'
    assert_line --regexp '^OpenSSL +3\.[0-9.]+ +Apache-2\.0$'
    if [[ $backend == fuse ]]; then
        assert_line --regexp '^squashfuse +[0-9.]+ +BSD-2-Clause$'
        assert_line --regexp '^zstd '
    else
        refute_line --regexp '^squashfuse '
        refute_line --regexp '^zstd '
    fi
}
