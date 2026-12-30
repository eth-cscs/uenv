# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) and other coding
agents when working with code in this repository. It is the single source of
truth; `AGENTS.md` is a symlink to this file.

## Project Overview

uenv2 is a C++20 rewrite of uenv, a tool for managing user environments on HPC systems (specifically CSCS Alps). It provides:
- CLI tool (`uenv`) for managing and running environments from SquashFS images
- Slurm plugin for environment integration with job scheduling
- Optional `squashfs-mount` helper for mounting SquashFS images, built with one
  of two backends chosen at compile time — a setuid kernel-driver backend, or
  a rootless FUSE backend (see "Mounting backends: kernel vs FUSE" below)

The software is deployed as static binaries.
All environment modifications must be done via `uenv run`, `uenv start`, or Slurm integration.

## Build System

This project uses **Meson** (>= 1.4) as its build system with **Ninja** as the backend.

### Building

```bash
# Configure build (from repository root)
mkdir build && cd build
meson setup -Dtests=enabled ..

# Compile
meson compile

# Install (requires sudo for system installation)
sudo meson install --no-rebuild --skip-subprojects

# Install to staging directory (for testing)
sudo meson install --destdir=$PWD/staging --no-rebuild --skip-subprojects
```

### Build Options

Configure via `-Doption=value` with `meson setup`:
- `tests=enabled|disabled` - Enable test suite (default: disabled)
- `cli=true|false` - Build CLI tool (default: true)
- `slurm_plugin=true|false` - Build Slurm plugin (default: true)
- `squashfs_mount=true|false` - Build squashfs-mount helper (default: false)
- `mount_backend=kernel|fuse` - Which mounting backend the CLI, Slurm plugin,
  and squashfs-mount helper are all built against (default: `kernel`). A
  compile-time, exclusive choice — a single build links one backend, never
  both. See "Mounting backends: kernel vs FUSE" below. `squashfs_mount`'s
  install mode also depends on this: setuid (`rwsr-xr-x`, root-owned) for
  `kernel`, plain executable for `fuse`.

### Subproject options and stale build directories

The `default_options` passed to a `subproject()` call in `meson.build` are applied
**only the first time that subproject is configured**. Editing them and running
`meson setup --reconfigure` does *nothing*: the build directory keeps the option
values it was created with, the build succeeds, and the only symptom is a binary
that was built the old way.

This matters most for the `curl` subproject, where every feature is pinned
explicitly so that the shipped binary has no runtime dependencies beyond libc,
libstdc++, libm and libgcc_s. Most of curl's options default to `auto`, meaning
they switch on wherever the build host happens to have the matching dev package
installed — leaving any of them unpinned makes `ldd` output a property of the
build machine rather than of the source tree.

After changing a subproject's options, recreate the build directory:

```bash
meson setup --wipe build          # or: rm -rf build && meson setup ... build
```

Check the result rather than assuming it took — `meson setup` prints a feature
summary per subproject, and the finished binary should show only the four system
libraries:

```bash
ldd build/uenv
```

CI and the RPM build always start from a fresh directory, so they are unaffected;
this only bites developers with a long-lived local build directory.

Note that `meson setup --wipe` deletes the whole build directory, which fails if
it contains a root-owned `staging/` from an earlier
`sudo meson install --destdir=...`. Remove that with `sudo` first.

## Testing

Six test suites exist:
1. **unit** - C++ unit tests using Catch2 (in `test/unit/`); slow stress tests and benchmarks are hidden from the default run, see "Hidden unit tests" below
2. **cli** - CLI integration tests using BATS (in `test/integration/cli.bats`)
3. **completion** - tab completion (`uenv __complete` and the bash and zsh scripts) using BATS (in `test/integration/completion.bats`)
4. **slurm** - Slurm plugin tests using BATS (in `test/integration/slurm.bats`)
5. **squashfs-mount** - setuid helper tests using BATS (in `test/integration/squashfs-mount.bats`)
6. **registry** - `uenv push`/`pull` against a throwaway local zot registry (in `test/integration/registry.bats`); self-skips when no zot binary is available

### Running Tests

To run the tests, run the tests directly instead of running them through meson.

```bash
# Run tests directly
./test/unit                      # Unit tests
./test/bats ./test/cli.bats      # CLI tests
./test/bats ./test/completion.bats # Tab completion tests
./test/bats ./test/slurm.bats    # Slurm tests
./test/bats ./test/registry.bats # Registry (push/pull) tests
```

### Hidden unit tests: stress tests and benchmarks

Some unit tests are too slow for the default run, and are hidden: their tag
starts with a dot. `./test/unit` leaves them out. To find and run them without
knowing their names:

```bash
./test/unit --list-tests '[.]'                  # list every hidden test
./test/unit '[.]'                               # run every hidden test
./test/unit '[stress]'                          # run every stress test
./test/unit '[stress]' --stress-scale 100       # ... with 100 times the repetitions
./test/unit '[stress]barrier*'                  # the stress tests whose name starts "barrier"
./test/unit '*'                                 # everything, hidden tests included
```

A **stress test** repeats something many times to catch a problem that only
happens now and then, such as a race. Write one like this:

- Give it the tag `[.stress]` and **no other tag**. Catch2 runs a hidden test
  whenever a filter on the command line matches it
  (`TestSpec::Filter::matches()` in `catch_test_spec.cpp`), so a stress test
  that is also tagged `[proc_barrier]` would run with `./test/unit
  '[proc_barrier]'`. Start its name with the module instead
  (`"barrier tag can be used again: stress"`), so that it can be selected by
  name.
- Multiply its number of repetitions by `test::stress_scale()`
  (`test/unit/stress.h`), the value of `--stress-scale` (1 by default). Keep
  the run at scale 1 to a few seconds.

`--stress-scale` is an option that `test/unit/main.cpp` adds to Catch2's
command line, which is why the unit tests have their own `main()` and link
`catch2_dep`, not `catch2_with_main_dep`.

A benchmark that only reports a number, such as `sha256 throughput` in
`test/unit/sha.cpp` (`[.sha-bench]`), is hidden too, but has its own tag
instead of `[.stress]`.

### System name in tests

Most CLI/Slurm tests resolve uenvs by a bare label (`app/42.0`, `tool`) and rely
on the default system being `arapiles` (the repo records are stored `@arapiles`).

The default system name comes from the config layers, merged in this order (later
wins): `CLUSTER_NAME` env var → system config (`/etc/uenv/config.toml`) → user
config (`$XDG_CONFIG_HOME/uenv/config.toml` or `$HOME/.config/uenv/config.toml`) →
the `--system` CLI flag. On Alps the deployed system config sets
`system_name = 'eiger'`, which **overrides `CLUSTER_NAME=arapiles`**. So exporting
`CLUSTER_NAME` in a test is not sufficient.

To force the system name, `cli.bats` and `slurm.bats` `setup()` write a throwaway
user config that sets `system_name = 'arapiles'` and point `XDG_CONFIG_HOME` at it
(user config beats system config). A test that writes its own `config.toml` must
include `system_name = 'arapiles'` (or append to the file created in `setup()`
with `>>` rather than clobbering it with `>`). Alternatively, pass `--system` on
the command line.

### Elastic mock (`elastic_mock`)

The slurm tests include an elastic telemetry test that uses a standalone mock server at `test/integration/elastic_mock`. The meson build copies it to `$BUILD_PATH/test/elastic_mock` (with execute permissions), and `setup_suite.bash` adds `$BUILD_PATH/test` to `PATH` so it is available by name in all BATS tests.

The script supports subcommands and is also useful for manual testing:

```bash
# pick a free port, start the server (backgrounds itself with &)
port=$(elastic_mock free-port)
elastic_mock serve /tmp/cap.json "$port" &
elastic_mock wait-server "$port"        # wait until accepting connections

# send a request and inspect results
curl -s -X POST http://127.0.0.1:$port -d '{"name":"tool"}'
elastic_mock count /tmp/cap.json        # → 1
elastic_mock get /tmp/cap.json          # pretty-print last record
elastic_mock assert /tmp/cap.json name tool   # exits 0
elastic_mock assert /tmp/cap.json name wrong  # exits 1 + diagnostic

# stop the server (or use `kill %1` / stop_elastic_mock in BATS)
elastic_mock kill /tmp/cap.json
```

In BATS tests the helper functions in `common.bash` wrap the common lifecycle: `start_elastic_mock CAPTURE_FILE PORT` (backgrounds `serve` and calls `wait-server`), `stop_elastic_mock` (kills by PID), and `wait_elastic_post CAPTURE_FILE [TIMEOUT]`.

### Registry mock (`registry_ctl`, `listing_mock`)

The `registry` suite exercises the native OCI client (`src/oci`) end-to-end against
a real registry, without containers or the old `oras` binary. Two helper scripts
are built into `$BUILD_PATH/test` (and so are on `PATH` in all BATS tests):

- `registry_ctl` — manages the lifecycle of a throwaway [zot](https://zotregistry.dev)
  registry (a single static binary). Subcommands include `runtime` (report
  the zot binary, empty if unavailable → suite self-skips), `free-port`, `serve
  STATE PORT` (backgrounds itself), `wait PORT --timeout N`, `digest PORT REPO REF`,
  and `kill STATE`.
  The zot binary is fetched at build time by `test/integration/install-zot`.
- `listing_mock` — stands in for the CSCS uenv listing service
  (`https://uenv-list.svc.cscs.ch/list`); same `free-port`/`serve`/`wait-server`/`kill`
  lifecycle. Point uenv at it with `registry.listing_url` in the config.

`registry.bats` drives `registry_ctl serve` / `listing_mock serve` directly from
its `setup_file` (the servers must outlive individual tests, so their state is
exported rather than held in `common.bash` helper vars). It writes a user
`config.toml` whose `[registry]` block sets `url`, `default_namespace`, and
`listing_url` to point at the local zot + listing_mock. The `[registry]` unit tests
in `test/unit/oci_registry.cpp` cover the OCI round-trip directly by starting their
own zot, those in `test/unit/registry_copy.cpp` cover `registry::copy` on two
zot instances (`test/unit/zot_fixtures.h`), and those in
`test/unit/registry_ops.cpp` cover push, pull, remove and attach.

### Testing squashfs-mount

The `squashfs-mount` helper requires setuid installation to test:

```bash
# Set up staging path
export STAGE=$PWD/staging
export STAGING_PATH=$STAGE/usr/local

# Build with squashfs-mount enabled
meson setup -Dtests=enabled -Dsquashfs_mount=true
meson compile

# Install as root (for setuid bit)
sudo meson install --destdir=$STAGE --no-rebuild --skip-subprojects

# Run tests (STAGING_PATH tells tests where to find the setuid binary)
./test/bats ./test/cli.bats
./test/bats ./test/squashfs-mount.bats
```

**IMPORTANT**: Never build with sudo (`sudo meson compile` or `sudo ninja`). Always build as normal user, then install with sudo.

A few cases in `squashfs-mount.bats` and `slurm.bats` need a *root-owned*,
mode-600 image as a fixture, to check that the privileged mount paths refuse an
image the calling user cannot read (see "Who opens the image (kernel backend)").
They create it with `sudo -n` and `skip` when passwordless sudo is unavailable,
so they are silently skipped in CI and in a normal developer run — if you are
changing that code path, check they are actually running rather than skipping.

## Architecture

### Source Structure

- `src/cli/` - CLI command implementations (add_remove, build, completion, config, copy, delete, find, help, image, inspect, licenses, ls, pull, push, repo, run, start, status), the tree of commands they are registered in (`cli.h/cpp`), and tab completion (`complete.h/cpp`, and the shell scripts in `src/cli/completion/`). See "Tab completion" below.
- `src/argparse/` - Command line argument parser used by the CLI and `squashfs-mount`. See "The `argparse` command line parser" below.
- `src/uenv/` - Core library shared between CLI and Slurm plugin
  - Environment management (`env.h/cpp`, `uenv.h/cpp`)
  - Repository/database operations (`repository.h/cpp`)
  - Configuration of repositories: `repo_list`, `repo_label`,
    `default_repo_path()` (`repo_config.h/cpp`)
  - Parsing (`parse.h/cpp`, `lex.h` in util)
  - Mounting (`mount.h/cpp`, plus exactly one of `mount_kernel.h/cpp` or
    `mount_rootless.h/cpp` — chosen by the `mount_backend` build option, see
    "Mounting backends: kernel vs FUSE" below)
  - Multi-task rendezvous tag/count derivation for the FUSE backend
    (`join_context.h/cpp`)
  - Meta data (`meta.h/cpp`)
  - Views (`view.h/cpp`)
  - Telemetry (`telemetry.h/cpp`, `elastic.h/cpp`)
  - Logging (`log.h/cpp`, `print.h/cpp`)
  - Settings management (`settings.h/cpp`)
  - Tab completion of labels, uenv lists, views, repos and paths (`complete.h/cpp`)
- `src/oci/` - Native OCI registry client (container registry interaction: blobs, manifests, tags, referrers, delete, auth); replaces the external `oras` binary. See "Self-contained `src/oci`" below. The operations of uenv on a registry are in `uenv::registry` (`src/uenv/registry.h`): `push` (from a store, or `push_layout` from an OCI image layout directory), `pull` (into a store, with `store::put_download`), `copy`, `remove` and `attach`. Each takes an `endpoint` (the target, its listing and its credentials), and the ones that transfer blobs a `transfer` (progress and stop). They write through one `writer`: the blobs, then the manifests, then the tag. `remove` deletes the index or the layer manifest by digest, which takes its tags with it, and refuses a layer that an image in its repository uses. It no longer uses JFrog Artifactory's REST API. Registries are configured with `[[registries]]` (`name`, `url`, optional `namespace`) and `default_registry`; the uenv 10 `[registry]` table is accepted-and-ignored (with an `spdlog::warn`) only so a build runs on a system whose deployed config still sets it. Addresses (`label`, `reg[/ns]::label`, full reference) and `--registry` selectors are parsed into typed fields by `parse_address_text` and `parse_registry_selector` (`src/uenv/parse.h`); `src/uenv/registry.h` only looks them up in the configuration. A copy between repositories or registries is `uenv::registry::copy` (`src/uenv/registry.h`): the destination of `uenv image copy` (`parse_destination`) gives the fields of the label that change, and the `[[referrers]]` rules of the system configuration (never of a user's) decide which referrers travel. Each tag that uenv writes goes through `oci::client::put_tag`, which checks that `tags/list` shows it, and puts it again with the waits of a `util::backoff` if not.
- `src/util/` - Utility libraries (color, curl, envvars, fs, lex, lustre, privilege, semver, shell, signal, strings, subprocess, toml, unique_fd), plus the FUSE backend's IPC/process-coordination primitives (`proc_barrier.h/cpp`, `named_semaphore.h`, `shared_mapping.h`, `robust_mutex.h`, `setns.h/cpp`, `ready_fork.h/cpp`) — see "Multi-task rendezvous and IPC error model" below
- `src/site/` - Site-specific configuration (CSCS-specific logic)
- `src/slurm/` - Slurm plugin implementation; `plugin_kernel.cpp` or `plugin_fuse.cpp` is compiled in depending on `mount_backend`
- `src/squashfs-mount/` - Helper for mounting SquashFS images; built from `squashfs-mount-kernel.cpp` (installed setuid) or `squashfs-mount-fuse.cpp` (installed as a plain executable) depending on `mount_backend`

### Key Concepts

**uenv_label**: Represents a uenv identifier with optional fields:
- Format: `name/version:tag@system%uarch`
- Example: `prgenv-gnu/24.11:v2@daint%gh200`

**uenv_description**: Describes a uenv either by label or by filename, with optional mount point.

**concrete_uenv**: Fully resolved uenv with paths (mount_path, sqfs_path, meta_path) and loaded metadata.

**repository**: SQLite-backed database tracking available uenvs. Operations: query, add, remove, contains.

**default repository**: uenv has no site-specific knowledge of where repositories
live. The default is the `[[repositories]]` entry named `default` in a config
layer, which a site sets in `/etc/uenv/config.toml`, e.g.
`path = "/ritom/scratch/cscs/${USER}/.uenv-images"` with `priority = 9`.
Repository paths expand `${VAR}` (not bare `$VAR`) and are then validated with
`parse_path`. With no such entry, `default_repo_path()`
(`src/uenv/repo_config.cpp`) falls back to `$SCRATCH/.uenv-images`, then
`$HOME/.uenv/repo`. The name matters: `repo_list::accumulate` lets an entry from
a more specific layer replace one with the same name, so the configured
`default` entry replaces the built-in fallback.

**view**: Named environment configurations within a uenv (stored in env.json metadata).

### Data Flow

1. User provides uenv description (label or file path)
2. Parse into `uenv_description` using `parse.h` functions
3. Resolve to `concrete_uenv` (find squashfs image, mount location, metadata)
4. Load view from metadata (env.json) and configure update to the environment variables
    - the CLI performs this by updating the environment variable store that is used to create `environ` for the call to exec in step 5
    - the Slurm plugin sets environment variables using setenv/getenv in the local context, and letting Slurm forward the environment to the remote context
5. Mount squashfs image at mount point
    - the CLI does this by execing the `squashfs-mount` helper, which in turn runs step 6 below
    - the Slurm plugin performs the mount in the remote context before the daemon forks the MPI processes
    - on the `kernel` backend, both paths go through the setuid helper as root; on the `fuse` backend, the mount happens rootlessly in a user/mount namespace, and if multiple Slurm tasks share the node, only one ("the leader") actually mounts — see the next two sections
    - on the `kernel` backend the image is always **opened with the calling user's credentials** and only then mounted as root — see "Who opens the image (kernel backend)" below
6. Execute command with environment from view

### Mounting backends: kernel vs FUSE

Two mutually exclusive backends implement the actual squashfs mount, selected
by the `mount_backend` build option (`kernel` default, or `fuse`). A single
binary only ever contains one — `meson.build` compiles in exactly one of each
pair (`mount_kernel.cpp`/`mount_rootless.cpp` into the shared library,
`plugin_kernel.cpp`/`plugin_fuse.cpp` into the Slurm plugin,
`squashfs-mount-kernel.cpp`/`squashfs-mount-fuse.cpp` into the helper binary).
There is no runtime switch between them.

- **`kernel`**: mounts the squashfs image via the kernel's loop-device +
  squashfs driver, using the loop ioctls (`LOOP_CTL_GET_FREE`,
  `LOOP_CONFIGURE`) and `mount(2)` directly. libmount is deliberately not
  used: from util-linux 2.42 it treats any setuid process as "restricted"
  and refuses to mount without a matching `/etc/fstab` entry. Requires root
  for the mount syscalls. The CLI
  path (`uenv run`/`uenv start`) is an unprivileged process, so it execs the
  setuid `squashfs-mount` helper to get there. The Slurm plugin does not go
  through that helper at all: its mount runs inside
  `slurm_spank_init_post_opt` in the remote context (`src/slurm/plugin_kernel.cpp`),
  a hook Slurm itself invokes as root, so `uenv::do_mount()` is called
  directly with the privilege the plugin already has. Neither path opens the
  image with that privilege — see the next section.
- **`fuse`**: mounts via `squashfuse_ll` inside a fresh user + mount
  namespace, entirely unprivileged — no setuid bit needed
  (`src/uenv/mount_rootless.cpp`). Since Slurm can co-locate several tasks
  from the same job/step on one node, and each task's namespace is otherwise
  private, the tasks that share a node rendezvous around a single leader's
  mount (elected among themselves) and the rest join that leader's
  namespaces with `setns()` rather than each mounting independently. That
  rendezvous is what the next section documents.

  `squashfs-mount` on this backend also takes `--tmpfs` and `--bind-mount`.
  A missing mount point is only ever created inside a `--tmpfs`; one on the
  host must already exist. Every source is taken from the host before anything is
  mounted (`capture_sources()`): each image is opened by fd, and each bind
  source is a detached `open_tree(OPEN_TREE_CLONE)` copy. A bind source inside
  an `--sqfs` destination is therefore the *host's* directory, not the
  image's. Because of that, the mount order is just the lexical order of the
  destinations (`uenv::mount_plan::create()`). This needs Linux 5.12 or later
  (`mount_setattr`).

  Every mount on this backend is made on a descriptor of its mount point
  (`apply_mounts()` in `mount_rootless.cpp`): a bind uses `move_mount()`, a
  tmpfs the new mount API (`fsopen`/`fsmount`), and a squashfuse daemon calls
  `fchdir()` to the descriptor and mounts on `"."`. The mount points inside a
  `--tmpfs` are created on the descriptor from `fsmount()`, before the tmpfs is
  attached, so that nothing can be created anywhere else. The kernel backend
  also mounts on a descriptor, through `/proc/self/fd`, which it opens as the
  calling user.

  **A destination is the path that was requested.** `destination_path()`
  (`src/uenv/mount.h`) makes it absolute and tidies the text, and nothing
  resolves its symlinks: where they lead depends on the mounts that are made
  first. Do not canonicalise a destination, in the plan or in a frontend. With
  `--tmpfs=/x --bind-mount=/src:/x/data`, that would follow a symlink on the
  host at `/x/data`, which the tmpfs hides. Sources are the opposite: they are
  taken from the host before any mount, and are canonicalised.

  Both backends then apply the same checks, with functions from `mount.h`:

  - `open_mount_point()`, when the turn of a mount comes: the mount point
    exists, is a directory, and is not a symlink. A symlink earlier in the
    path is followed, on the host and inside another mount. The plan makes the
    same check early for the mount points on the host.
  - `record_mount()` after each mount, and `check_visible()` after the last:
    every destination still shows its own mount. The order comes from the text
    of the destinations, so with `/s -> /mnt/s`, a mount on `/s` is made after
    one on `/mnt/s/x`, and hides it. This check is what makes that an error.

  **Images that share a mount point are stacked**, on both backends:
  `--sqfs=A:/ue,B:/ue` mounts one read-only overlayfs with the image given
  **last on top**. Only `squashfs-mount` does this so far, by creating its
  `mount_plan` with `shared_mount_point::stack`. The default is to refuse a
  shared mount point, which is what the Slurm plugin and `uenv run/start` do.

  `uenv::mount_stack()` (`src/uenv/mount.cpp`) does the work for both backends,
  which only provide the function that mounts one layer. overlayfs takes its
  layers as paths, so they are staged, in the unshared mount namespace, in a
  root-only tmpfs mounted on the target itself. The overlay is mounted in there
  too, and copied as a detached mount (`open_tree(OPEN_TREE_CLONE)`). Then the
  tmpfs is detached, and the copy is attached to the target with
  `move_mount()`. Three details look optional and are not:

  - The user can own the target and replace it at any time, and the kernel
    backend does this as root. So the target is opened once, and after that only
    that descriptor and paths below the descriptor of the tmpfs
    (`/proc/self/fd/<n>/...`) are used. Do not replace those with paths below
    the target.
  - The `stat()` of every layer before the overlay is mounted. overlayfs copies
    the mode of a layer's root from the inode in memory, which for a new fuse
    mount has no permissions until its attributes are first requested. Without
    the `stat()` the user gets `EACCES` for everything in the overlay.
  - The overlay is mounted with `mount(2)`, because `fsconfig()` limits a string,
    and so the list of layers, to 255 characters.

  The oldest system this has to work on is SLES 15.6 (Linux 6.4, glibc 2.38).

  overlayfs checks the modes of the files in an image, which the kernel does not
  do for a plain fuse mount. So on the fuse backend, the daemon of a layer
  reports every file as owned by the caller (`image_role::layer` in
  `mount_rootless.cpp`). With the owners in the image, nobody could read a
  `0600` file through the overlay: no uid but the caller's is mapped in the
  namespace.

  **What an image in a stack can take away from the images below it** is the
  same on both backends, and is what the layers of an OCI image can do:

  - delete a name, with a character device that has the device number 0:0 and
    that name (an overlayfs whiteout, `.wh.<name>` in an OCI layer);
  - replace a directory instead of adding to it, with the attribute
    `user.overlay.opaque=y` on the directory (`.wh..wh..opq` in an OCI layer).

  No other overlayfs marker is supported, and `image_stack` in
  `src/uenv/mount.h` says so. The overlay is mounted with `userxattr`, so that
  overlayfs reads its markers from `user.overlay.*`. The default,
  `trusted.overlay.*`, can only be read by the kernel backend, which mounts as
  root: without the option the two backends show different files for the same
  images. Do not remove it, and do not turn on `redirect_dir` or `metacopy`: a
  redirect reads from the images below without their permission checks. The
  attribute form of a whiteout (`user.overlay.whiteout`) needs Linux 6.7, so
  what it does depends on the system, and nothing may rely on it. overlayfs
  does not read the `.wh.` files of an OCI layer: whatever turns a layer into
  an image has to convert them.

  The images for the tests of this are made by `setup_layers()` in
  `test/setup/setup_repos.bash` when the test data is generated, not in the
  tests, so that no test is skipped where `mksquashfs` is missing or older
  than 4.6 (the first version that can add an attribute with `-p`).

  Both backends describe what to mount the same way. The parsers
  (`parse_mount_request()` in `src/uenv/parse.h`) turn the command line or
  `UENV_MOUNT_LIST` into a `mount_request`: paths as written, nothing
  examined. `uenv::mount_plan::create()` (`src/uenv/mount.h`) turns that into a
  `mount_plan`: absolute paths, validated, with the order to mount in. Raw
  strings never reach `mount.cpp`, and nothing but a `mount_plan` reaches a
  backend. The kernel backend only produces requests with `--sqfs` entries,
  and `open_images()` refuses a plan that has any other kind.

  A `mount_plan` is one list of steps, already in the order to mount them.
  Each step is a `mount_entry` (a variant of the kinds of mount) and
  the entry that provides its mount point, if any. A backend iterates
  `steps()` and never has to sort, look an entry up, or work out a provider.
  No two steps have the same destination: images that share one are a single
  step, an `image_stack`, with its layers in the order they were requested.
  That order depends on the sort in `plan_from_entries()` being stable.

  `mount_plan::create()` is the only public way to get a plan with steps, so
  a plan that reaches a backend has been validated. Its ordering step,
  `impl::plan_from_entries()`, is declared in `mount.h` only because it has
  to be a friend: the unit tests use it to build a plan from entries that do
  not exist on disk. Do not call it from anywhere else, and do not add
  another way to build a plan.

### Who opens the image (kernel backend)

Both privileged entry points — the setuid helper and the root SPANK hook —
mount an image that an unprivileged user named. The rule that keeps that safe:

**the image is opened with the calling user's credentials; only the loop-device
and `mount(2)` syscalls run as root.**

`LOOP_CONFIGURE` binds a *file descriptor*, not a path, and DAC is checked at
`open(2)` only. So `uenv::open_images()` (`src/uenv/mount_kernel.cpp`) opens
each image as the user, and `do_mount()` then binds those descriptors as root.
The mount therefore inherits exactly the user's authority over the image — file
modes *and* directory traversal — and there is no window in which the path
could be swapped, because the path is never re-opened. `open_images()` enforces
this rather than documenting it: it refuses to run when the effective user is
root and the real user is not.

`mount_plan::create()` (`src/uenv/mount.cpp`), which validates the mount list, runs
inside the same unprivileged window at both sites. That is deliberate and must
not be moved back above the elevation: as root, its `weakly_canonical`, open,
`fstat` and magic-read sequence is an existence/type/first-4-bytes oracle for
arbitrary paths.

The same goes for the mount points. `mount_plan::create()` can only check the
ones that are on the host; one that is inside an image exists when that image is
mounted, which is after the elevation. An image is made by the user, and a
symlink in it can lead anywhere: with `link -> /root` in an image on `/ue`, a
mount on `/ue/link/x` would tell whether `/root/x` exists, and mount on it. So
`do_mount()` takes the user's identity, and makes every lookup of a mount point
(`open_mount_point()`, `record_mount()`, `check_visible()`) with
`util::run_as_user()`. The mount is then made on the descriptor. Do not give
`mount(2)` the path of a mount point, and do not look one up as root.

Every open of a user-named image goes through `uenv::open_squashfs()`
(`src/uenv/mount.cpp`): the check in `mount_plan::create()`, `open_images()`, and
the FUSE backend's `capture_sources()`. It opens with `O_NONBLOCK` and checks
the image on the descriptor. Do not replace it with a plain `open()` or a
stream: opening a FIFO for reading blocks until it has a writer, and a user can
swap a FIFO in for an image after any check that is made by path. On the kernel
backend that open runs inside `slurmstepd`, where a hook that never returns
leaves a step that Slurm can not clean up.

Every change to a process's uids and gids, and the read-back verification of
each change, lives in `src/util/privilege.{h,cpp}`: `util::ids` is a uid/gid
pair, `util::process_ids` the real/effective/saved triple plus supplementary
groups, and `util::user_ids` a user's uid, gid and groups. `mount_kernel.cpp`
contains no `set*id` calls; it only elevates to the mount namespace with
`uenv::unshare_mount_namespace()`, which both privileged sites call once they
are root.

How each site reaches the user's credentials differs, and the difference is all
about gids:

- **Setuid helper** (`squashfs-mount-kernel.cpp`): `util::set_effective_uid()`
  to the real uid at the top of `main()`, and that is all that is needed. The
  binary is setuid but not setgid, so the egid and the supplementary groups are
  *already* the caller's — which is both what makes the check complete and what
  the exec'd command must keep. **Never add `setegid()`/`setgroups()` here.**
  Privilege comes back in `util::become_root()`, which `seteuid(0)`s and then
  `setreuid(0, 0)`s *before* the namespace is unshared: dropping euid from 0
  clears the effective capability set, so `unshare(CLONE_NEWNS)` would
  otherwise fail `EPERM`. It is given up for good in
  `util::drop_privileges()`, gid before uid and both with `setres*id`, because
  the saved-set-gid survives `execve` and `PR_SET_NO_NEW_PRIVS` does not prevent
  regaining a saved id.
- **Slurm plugin** (`plugin_kernel.cpp`): slurmstepd is full root with *root's*
  supplementary groups, so all of `S_JOB_UID`, `S_JOB_GID` and
  `S_JOB_SUPPLEMENTARY_GIDS` must be assumed together — the uid alone leaves
  root's groups in the credential set (too permissive) while omitting the job's
  groups refuses images the user reaches through a project group (too
  restrictive, and a common Alps case). It uses `util::run_as_user()`
  (`src/util/privilege.cpp`), which does the drop **on a dedicated thread using
  raw syscalls**. Credentials are per-task on Linux; it is glibc that broadcasts
  `setuid`/`setgid` to every thread. Confining the change to one thread leaves
  slurmstepd itself root, which matters because this hook runs before Slurm
  drops privileges, with the step's message thread already serving RPCs, and
  Slurm serialises its own euid changes behind `auth_setuid_lock()` — a lock a
  SPANK plugin cannot take. Do not "clean up" those raw syscalls into the glibc
  wrappers: that silently turns a one-thread change into a whole-process one.

A consequence worth knowing when debugging a site: an image that only root can
read, or one under a directory the user cannot traverse, is now refused. That is
the point of the check, but it does mean an image store deployed with
restrictive modes will stop working where it used to.

### Slurm plugin error policy

**The plugin must never cause Slurm to drain a node.** A SPANK hook that
returns an error on the compute node can make Slurm treat the node as faulty (a
failed batch step drains it), and nearly every error the plugin meets there is
the job's fault: an image the user cannot read, a bad mount list.

So `slurm_spank_init_post_opt` never returns an error in the remote context
(slurmstepd). It records the error with `defer_remote_error()` and returns
success, and `slurm_spank_task_init` then fails each task before its command is
exec'd. Slurm `_exit(1)`s a task whose `task_init` fails (`exec_task()` in
slurmstepd's `task.c`, the same from at least 23.02 to 25.11): an ordinary
job failure, and the error printed there reaches the user's stderr or batch
output. On the submit side (srun, sbatch, salloc) errors are returned as usual,
since they can only fail the user's command. The full rule, hook by hook,
including exceptions, is the "Error policy" comment in `src/slurm/plugin.cpp`.

Do not "fix" this back into returning errors from the remote hook, and do not
use `ESPANK_JOB_FAILURE` instead: it exists only from Slurm 25.05, and is only
documented for `slurm_spank_init` (via `slurm_spank_init_failure_mode`). Do not
handle exceptions with a single helper that chooses what to return from
`spank_context()` either: the context is `S_CTX_REMOTE` both in slurmstepd
before the tasks fork and inside each task, where returning success would run
the command without its uenv.

The plugin has to be `required` in `plugstack.conf`, because Slurm ignores a
`task_init` error from an optional plugin.

### Mount lifetime (FUSE backend)

Who owns a mount's lifetime differs between the solo and the `--join` path,
because what the mount should die with differs.

- **Solo (`ntasks == 1`: `uenv run`, `uenv start`)**: the squashfuse daemon is
  `PR_SET_PDEATHSIG`-tied to the process that goes on to `exec` the command.
  There is exactly one user, and this path also has to work outside Slurm (a
  login node), where nothing else would clean up after it.
- **`--join` (`ntasks > 1`)**: the leader forks a **mount supervisor**
  (`fork_mount_supervisor()`/`supervisor_main()` in `mount_rootless.cpp`) which
  forks the daemons, reports readiness over a `util::ready_fork` pipe, detaches
  its stdio and then sleeps forever. The daemons are `PDEATHSIG`-tied to *it*,
  not to any rank.

  The leader is an arbitrary rank, so anchoring the daemons to the leader's
  command — as the code originally did — took the uenv away from every other
  rank on the node the moment that one rank finished, reported only as
  `Transport endpoint is not connected`.

  **What ends the supervisor is Slurm, and that is deliberate.** `--join` only
  exists inside a job step; every process a step creates is in the step's
  cgroup, membership is inherited across `fork` and cannot be escaped from user
  space, and `slurmstepd` `SIGKILL`s whatever remains in that cgroup as soon as
  the last task exits — measured at ~3 ms on Alps, including for a
  signal-ignoring process in its own namespaces. The mount's lifetime is
  therefore the step's lifetime on that node. Forks, orphans, nested containers
  and fd-closing commands are all irrelevant to it, unlike any scheme where
  uenv tries to work out for itself whether anyone still needs the mount.

  The cost is about one second at the end of every `--join` step. When the
  last task has exited, `slurmstepd` (`proctrack/cgroup`) finds the supervisor
  and its daemons still in the cgroup, kills them, and sleeps for a second
  before it checks again; `srun` returns only after that. A step whose tasks
  leave nothing behind ends without the wait. Measured on a workstation (Slurm,
  `proctrack/cgroup`, cgroup v2): `srun -n4` of `true` takes 0.13 s, and with
  `squashfs-mount --join` 1.1 s. This matters only to jobs that run many short
  steps.

  Three consequences that must not be "tidied up":

  - the supervisor arms **no** `PR_SET_PDEATHSIG` of its own — outliving the
    task that forked it is the point;
  - it must **never** `setsid()` or otherwise leave the cgroup it was forked
    into, since that cgroup is the entire termination mechanism;
  - it **blocks every signal**. On a time limit or `scancel`, Slurm signals
    every process in the cgroup and *then* gives the ranks `KillWait` seconds to
    shut down cleanly; a supervisor that died on that signal would pull the
    mount out from under ranks that are still flushing or checkpointing.

  The squashfuse daemons also block every signal, on both paths
  (`block_signals()` in `mount_rootless.cpp`), and their `PDEATHSIG` is
  `SIGKILL`. They are in the process group of the command, which can handle or
  ignore a signal that is sent to the whole group and go on to use the mount.
  So do not install libfuse's signal handlers (`fuse_set_signal_handlers()`):
  they end the daemon on `SIGTERM`, `SIGINT` and `SIGHUP`.

  The blocked signals and the `SIGKILL` death signal belong together: with a
  `PDEATHSIG` that can be blocked, the daemons would outlive their command. As a
  result, only `SIGKILL` ends a daemon or the supervisor: `kill <pid>` without
  `-9` has no effect, which matters to anyone cleaning up a stuck mount by hand.
  `SIGSTOP` can't be blocked, so it still stops them, and every access to the
  mount waits until `SIGCONT`. This also keeps a solo mount alive through the
  `SIGTERM` that Slurm sends every process in the step at a time limit, while
  the task writes a checkpoint.

  The supervisor and its daemons hold none of the task's descriptors, so that a
  process outliving the ranks can never hold a pipe open: not the step's
  stdout/stderr, and not that of a shell that captures the output of one command
  with `$(...)`. They close every descriptor they do not need when they start
  (`util::close_fds_except()`), and each points stdin, stdout and stderr at
  `/dev/null` once its mount is up. Mount failures are reported before that
  point. libfuse does not do this: `fuse_daemonize()` leaves the descriptors
  alone in the foreground mode that is used here. A daemon on the solo path keeps
  stderr, because it ends with the command.

  A step with only `--tmpfs`/`--bind-mount` and no `--sqfs` forks no
  supervisor: the leader mounts in-process, because kernel mounts live as long
  as the mount namespace, which every follower has joined.

  Because that termination mechanism is Slurm's rather than uenv's, the leader
  checks for it instead of assuming it: `util::cgroup_is_slurm_managed()`
  (`src/util/cgroup.h`) looks for Slurm's `/job_<id>/` component in
  `/proc/self/cgroup`, present in both the cgroup v1 and v2 layouts. Where it
  is absent — a site running `proctrack/linuxproc` or `proctrack/pgid`, where a
  process reparented away from its task is not reliably reaped — the leader
  warns and mounts in-process instead, falling back to the solo model. A leaked
  fuse daemon and the namespace pinning its image is worse than the mount
  ending with the leader's command.

  Observed on Alps (Slurm 25.05.4, `proctrack/cgroup`, cgroup v2,
  `PrologFlags=...,Contain`): the supervisor lands in
  `.../slurmstepd.scope/job_<id>/step_<n>/user/task_0`. Re-check this on a new
  system or Slurm version.

### Multi-task rendezvous and IPC error model (FUSE backend)

`src/util/proc_barrier.{h,cpp}` implements the rendezvous the `fuse` backend
uses to elect one mount leader among the Slurm tasks sharing a node
(`src/uenv/mount_rootless.cpp`). It's built from POSIX IPC objects named
after a `tag` string: three named semaphores (`bootstrap`, serializing the
leader-election race; `followers`, which each follower posts when it has joined
and again when it has finished acting on the leader; `release`, which the
leader posts for every follower with its verdict) plus one POSIX
shared-memory segment holding a `robust_mutex`
(`src/util/robust_mutex.h`, `PTHREAD_PROCESS_SHARED | PTHREAD_MUTEX_ROBUST`),
the leader pid, the number of followers that could not join, and the
verdict. `tag` and the peer count (`nprocs`) are always
derived together from the same source (`uenv::local_join_context()` in
`src/uenv/join_context.h`, scoped to `SLURM_JOBID`-`SLURM_STEPID`) — a tag
must never be paired with a peer count computed some other way, or unrelated
groups can collide on the same IPC names.

**A tag is used again when a step runs `squashfs-mount --join` more than once**,
for example in a script that every rank runs. So no peer may leave a barrier
before every peer has joined it and its names are gone: a fast rank would find
the objects of the barrier that a slower rank is still in, and take that rank's
place. The leader enforces this in `proc_barrier::create()`, which returns to it
only when every follower has joined and it has unlinked the names. The followers
are released later, by `ready()`. It is also done before anything is mounted,
because a `--tmpfs` or `--bind-mount` can hide `/dev/shm`. Do not move the unlink
to the last peer that leaves. (A rank can't run two `--join` commands at the same
time: nothing tells the two apart.)

**The governing correctness rule for this whole subsystem: if any one peer
fails while the barrier is still being set up, the entire rendezvous must
fail for every peer — never let the survivors proceed on fewer than
`nprocs`.** Three mechanisms enforce this, for the three points at which a
peer can fail:

- **After the leader has taken `setup` (the robust mutex) and started
  setup**: if it dies (SIGKILLed, OOM-killed, hits a job time limit — all
  ordinary HPC events), the kernel's robust-mutex machinery reports
  `EOWNERDEAD` to the next `lock()` instead of wedging forever. The peer that
  observes it deliberately does *not* call `pthread_mutex_consistent()`, so
  the mutex stays permanently `ENOTRECOVERABLE` — every peer, present or
  future, that touches this tag's mutex fails cleanly rather than one
  quietly resuming on state nobody finished writing.
- **Before that point** — `create_exclusive()`, `setup.init()`, or the
  leader's first `setup.lock()` failing (all node-resource-exhaustion class:
  `ENOSPC`/`EMFILE`/`ENOMEM`) — there is no mutex yet to report anything, so
  `proc_barrier::create()` deliberately leaves the `bootstrap` semaphore held
  at 0 on every one of those error paths instead of posting it back (see the
  comment at its `wait()` call in `proc_barrier.cpp`). Every other peer,
  whenever it arrives — even long after a transient cause has cleared —
  blocks on its own `wait()` and times out (`barrier_timeout`, 30s) rather
  than racing past this point to a rendezvous that no longer includes the
  failed peer.
- **After `ready()`**, while the followers join the leader's namespaces: a
  follower that has joined can't go on as soon as it is in, or the others
  would run without a peer that dies, or fails to join, a moment later. So
  `signal_done()` reports whether the follower's join worked and then waits
  for the leader's verdict, which `wait_peers()` posts once every follower has
  reported: go only if all of them joined. A follower that dies before it
  reports is noticed when `wait_peers()` times out (`barrier_timeout` for all
  of the followers together, not for each), and then no peer goes on, the
  leader included. A follower waits for the verdict for twice as long, so
  that it never gives up while the leader can still say go. A leader that dies before its
  verdict is noticed by the followers, which check its pid and start time
  while they wait.

**Do not "fix" either of these by releasing the held resource on error.**
Both look, in isolation, like a plain resource leak: an IPC object acquired
and never released on an early-return error path. The natural-looking fix —
post the semaphore back, or `pthread_mutex_consistent()` the mutex, so the
next peer isn't blocked by this one's failure — is wrong here, because it
lets a peer that arrives *after* the failure retry the election and succeed
alongside the survivors, while the peer that actually hit the error has
already returned its own error and exited. The barrier would then quietly
complete with fewer than `nprocs` peers, which is exactly the outcome the
governing rule above forbids. The held resource being unreleased is what
stops that: it is the mechanism, not an oversight. Before changing any error
path in this subsystem (`proc_barrier.cpp`, `shared_mapping.h`,
`robust_mutex.h`, `setns.cpp`), check whether the group's all-or-nothing
guarantee depends on that path leaving the resource held before treating it
as a leak to close.

The accepted cost of both mechanisms is abandoned `/dev/shm` objects
(semaphores + the shared-memory segment) for a tag whose barrier failed this
way, plus up to `barrier_timeout` of latency. A later `--join` in the same step
then fails too. This is bounded, not an unbounded leak: a tag is scoped to one
job step, so nothing looks the abandoned names up after the step; at CSCS
specifically the Slurm prologue clears `/dev/shm` before every job, bounding it
further. A failure after every peer has joined, such as a mount error or a
leader that is killed while it mounts, leaves nothing behind.

### Dependencies

All dependencies are built as static libraries via meson wrap:
- fmt - formatting library
- spdlog - logging
- nlohmann_json - JSON parsing
- sqlite3 - database
- libcurl - HTTP operations
- zlib - gzip handling in the native OCI registry client (`src/oci`)
- libarchive - tar packing of the recipe that `uenv build` uploads, in-process via `src/util/archive.*` (replaces the external `tar`/`gzip` binaries)
- tomlplusplus (toml++) - TOML parsing for the config files; carries a local patch, see "The toml++ subproject is patched" below
- Catch2 - testing (when tests enabled)
- barkeep - progress indicators (header-only in `extern/`)
- OpenSSL - the TLS backend for libcurl; no uenv code calls it directly

### The OpenSSL subproject is not a meson build

Every other dependency above is built by meson. OpenSSL is not: upstream ships no
meson build, and wrapdb's third-party port is frozen at 3.0.8 (Feb 2023), a series
whose security support ends 2026-09-07. `subprojects/openssl.wrap` is therefore
ours rather than wrapdb's, and `subprojects/packagefiles/openssl/` drives
OpenSSL's own `Configure` + `make`.

Consequences worth knowing:

- **`perl` and `make` are build requirements**, in addition to meson/ninja/g++.
- OpenSSL is configured *and compiled* during `meson setup`, not `meson compile`
  (about 10-40 s on a cold build directory, a second on a warm one). It has to be:
  most of OpenSSL 3.x's public headers are generated from `.h.in` templates, and
  curl probes `openssl/ssl.h` while *it* is being configured; and a `custom_target`
  output cannot be linked into the installed `libcurl` static library.
- Because OpenSSL is linked statically, no distro update can ever patch it. The
  version users run is the version built into the release, so bumping it is a
  security task, not housekeeping. CI asserts the exact version to keep that
  deliberate.
- **Bumping the version**: change the URL, filename, directory and hash in
  `subprojects/openssl.wrap` (verify the hash against the `.sha256` published
  beside the release asset), the `version:` in
  `subprojects/packagefiles/openssl/meson.build`, and the version assertion in
  `.github/workflows/build_and_test.yml`, then regenerate `THIRD-PARTY-NOTICES`
  (see "Licences and borrowed code"). Nothing else should need to change.
- **Editing `subprojects/packagefiles/openssl/*` has no effect on an already
  extracted subproject** - the packagefiles are copied over the unpacked tarball
  only when it is first extracted. Delete `subprojects/openssl-<version>/` to pick
  changes up.

### The toml++ subproject is patched

`subprojects/tomlplusplus.wrap` applies
`subprojects/packagefiles/tomlplusplus-3.4.0-parser-fixes.diff` (a `diff_files`
entry) when the tarball is extracted. The header of the diff describes the
parser defects it fixes - assertions on unexpected input, a stack overflow and
an unreachable branch, all reachable from a user-written `config.toml` and all
found by fuzzing. Regression tests live in `test/unit/settings.cpp` ("read config files
v2 malformed") and `test/integration/cli.bats` ("malformed user config").

- **Editing the diff has no effect on an already extracted subproject**: delete
  `subprojects/tomlplusplus-3.4.0/` and run `meson setup --reconfigure build`
  to re-extract and re-apply it (the tarball is cached in
  `subprojects/packagecache`).
- **Bumping toml++** means re-checking each hunk against the new version and
  dropping the ones upstream has fixed; a hunk that no longer applies fails the
  extraction.
- `subprojects/.gitignore` anchors the `tomlplusplus-*` pattern so that the
  diff under `packagefiles/` is tracked.

### Licences and borrowed code

uenv is BSD-3-Clause. The code from other projects in its binaries, and the
licence of each, is listed in `THIRD-PARTY-NOTICES`, which is installed in
`share/licenses/uenv`, marked `%license` in the RPM, and compiled into `uenv`
(`uenv licenses`, `uenv licenses --summary`).

- **Never copy code from an LGPL or GPL project** (bubblewrap, libfuse,
  util-linux other than the public domain `lib/loopdev.c`, crun, Slurm, ...).
  Its terms can't be carried by a BSD-3-Clause project. Read such code for
  ideas only, and write from the specification.
- **Code adapted from a permissive project** keeps its copyright notice: say
  so at the top of the file, add the holder as an `SPDX-FileCopyrightText`
  line and the licence to the `SPDX-License-Identifier` line
  (`BSD-3-Clause AND <id>`), and add an entry to `ADAPTED` in
  `meson-scripts/third-party-notices.py`. `src/util/expected.h` (arbor) and
  `src/uenv/mount_rootless.cpp` (squashfuse) are the examples.
- **An idea, protocol or format** taken from another project gets a line in
  `ACKNOWLEDGEMENTS.md`, which carries no licence obligation.
- **Adding or bumping a dependency** means updating `COMPONENTS` in
  `meson-scripts/third-party-notices.py`, and regenerating the notices. So
  does editing `ACKNOWLEDGEMENTS.md`, which the notices include. `meson setup`
  extracts only the subprojects that the build uses (a kernel build has no
  squashfuse or zstd), so extract them all first:

  ```bash
  meson subprojects download
  meson-scripts/third-party-notices.py notices . > THIRD-PARTY-NOTICES
  ```

  CI fails if the file is out of date. The `used_in` of each component, and
  the claim that none of libarchive's files under other licences is linked,
  were measured with a linker map (`-Wl,-Map`) of a release build of each
  backend, and with `nm` for the header-only libraries: measure again after a
  change. The `License:` tag in `packaging/uenv.spec` is the SPDX expression
  for a kernel build, and must follow.

## Development Notes

### Code Style

Every source file starts with two SPDX lines, after a `#!` line (or the
`#compdef` line of `_uenv`), followed by a blank line:

```cpp
// SPDX-FileCopyrightText: ETH Zürich
// SPDX-License-Identifier: BSD-3-Clause
```

with `#` in scripts, meson files, YAML and the spec. The copyright line has no
year, so that it never goes stale; `LICENSE` has the year range.

- A file with code adapted from another project adds the original copyright
  holder as a second `SPDX-FileCopyrightText` line, and its licence to the
  licence line, as `src/uenv/mount_rootless.cpp` does (see "Licences and
  borrowed code").
- Everyone who has contributed so far works for ETH Zürich, which holds the
  copyright. A contributor from outside keeps the copyright in their work:
  they add their own `SPDX-FileCopyrightText` line to each file they change
  substantially, and do not remove the existing ones.
- Code written with an AI assistant gets no line of its own: the line names
  the holder, the person's employer.

CI runs `meson-scripts/check-spdx.sh`, which lists the files that need the
lines.

Always use braces `{}` on `if`, `for`, `while`, and other control flow statements, even for single-statement bodies.

Do not use banner-style section comments with trailing dashes
(`// --- section ------`). Prefer a three-line block comment:

```cpp
//
// section
//
```

All C++ is formatted with clang-format, using `.clang-format` at the repository
root (`subprojects/` and `extern/barkeep` are excluded by `.clang-format-ignore`).
CI checks this (`.github/workflows/clang_format.yml`) and fails the PR on any
difference, so format every changed file before committing:

```bash
clang-format -i <changed .cpp/.h files>
```

### Error Handling

Use `util::expected<T, E>` (similar to std::expected) for fallible operations. This is defined in `src/util/expected.h`.

### Parsing

The codebase has a custom lexer in `src/util/lex.h/cpp` for tokenizing inputs.
The shared parsing scaffolding — the `parse_error` type, the `PARSE` macro, and
the `parse_string` primitive — lives in `src/util/parse.h/cpp` (namespace `util`)
so that it can be reused by any module.
Parse functions return `util::expected<T, util::parse_error>`. The `uenv` parsers
are in `src/uenv/parse.h/cpp`; the OCI client has its own parsers in
`src/oci/parse.h/cpp` (see "Self-contained `src/oci`" below).
All inputs are parsed instead of using regex or simple string processing.
When we have to parse a new input type:
1. update the lexer (if needed)
2. add a `parse` function in the relevant `parse.h`/`parse.cpp`
3. write unit tests in the matching `test/unit/*.cpp`
4. run the unit tests, and repeat the process until they pass.

### Self-contained `src/oci`

The `src/oci/` module is a native OCI registry client written to replace the
external `oras` binary. It is intended to be reusable and independently testable,
so it must depend **only** on `src/util/` and external libraries (fmt,
nlohmann_json, libcurl, spdlog, zlib).

`src/oci/` must **not** include or depend on `src/uenv/`, `src/site/`, or
`src/cli/`. Code that both `uenv` and `oci` need (for example the lexer and the
parsing scaffolding) lives in `src/util/` precisely so that `oci` never has to
reach up into `uenv`:

- `src/util/lex.*` — the shared tokenizer.
- `src/util/parse.*` — `util::parse_error`, the `PARSE` macro, and
  `util::parse_string`.

Parsing in `src/oci` follows the same lexer-based idiom as the rest of the
codebase; JSON documents are parsed with nlohmann_json, while
`src/oci/parse.*` handles the character-level string types (digests, references,
URLs, the bearer challenge).

Enforcement: this command must return nothing.

```bash
grep -rn '#include <\(uenv\|site\|cli\)/' src/oci/
```

### The `argparse` command line parser

`src/argparse/` is the command line parser used by `uenv` and both
`squashfs-mount` variants (it replaced CLI11). `src/argparse/argparse.h`
documents the grammar.

Each command has an **arguments type**: a plain struct whose fields hold what
was given on the command line. A `command_builder<T>` binds each option and
positional to a field of `T` by pointer-to-member (`&run_args::view`), and
sets the command's action, which receives a filled-in `const T&`. The builder
produces an untyped `argparse::command`, added to its parent with
`add_subcommand(...)`. The root is wrapped in an `argparse::program<Globals>`,
where `Globals` is the root's arguments type (uenv's `global_args`).

Nothing is bound by reference and nothing is mutated as a side effect of
parsing:

- `argparse::parse()` only reads the tree: it classifies every word and
  returns a `parse_result` (a trace of which word went where, the parser state
  after the last word, and every error), and does not stop at the first
  error. This is what lets tab completion run the exact parser used for real
  invocations on an incomplete command line.
- `program::parse()` turns an error-free result into an `invocation`: new
  values of the root's arguments type (the global options) and of the
  selected command's, copied from their defaults and filled in, the latter
  bound to the command's action. `main()` reads `globals()`, loads the
  configuration, and then calls `run()`, which runs the action.

Each command's `detail::model<T>` holds its typed setters and action behind a
small virtual interface; the action, bound to the filled-in values, is
returned as a `std::function<int()>`. `program<Globals>` keeps a typed pointer
to the root's model, which is how `globals()` is typed without a cast.
Because only the builder and the action ever see `T`, each command's
arguments struct, implementation and footer are private to its `.cpp` file,
and its header declares a single function, e.g.
`argparse::command run_command(const global_settings&)`.

`command::validate()` checks that a tree is well formed, including that every
option or positional that takes a value declares how it is completed
(`.complete(...)`); `uenv` runs it at start-up, so a malformed tree fails every
test.

Like `src/oci`, it depends only on `src/util/` and fmt. Enforcement: this
command must return nothing.

```bash
grep -rn '#include <\(uenv\|site\|cli\|oci\)/' src/argparse/
```

Behaviour that differs from CLI11, on purpose:

- once a `rest` positional (the command in `uenv run <uenv> <command...>`) has
  its first word, every later word belongs to it, options included;
- flags never take a value (`--json=false` is an error), and `--opt=` gives
  an empty value instead of consuming the next word;
- `-h/--help` takes precedence over every other error;
- a word is only matched against the subcommands of the current command:
  CLI11 would also jump to a parent's or sibling's subcommand
  (`uenv image find ls` ran `uenv image ls`);
- `-5` is an unknown option, not a positional;
- `--color`/`--no-color` is one negatable flag: the last one given wins
  (CLI11 applied them in the order they were defined).

### Tab completion

uenv completes its own command lines, with the same parser and command tree
as a real invocation. The shell scripts contain no knowledge of the CLI: on
every TAB they run

```
uenv __complete --cword=N -- <the words on the command line, as typed>
```

and give the shell what it prints: one `value<TAB>description` line per
candidate (the value replaces the whole word at the cursor), then a line of
directives, `:` followed by any of `nospace`, `filenames` and
`command-offset=K` (see `src/cli/complete.h`). `__complete` is not in the
command tree: `main()` hands over to `complete_main()` before parsing. Try it
directly when debugging, e.g.
`uenv __complete --cword=3 -- uenv start --view= prgenv-gnu/24.11:v1`.

The work is split in three layers:

1. `argparse::complete()` (`src/argparse/complete.{h,cpp}`) works out what
   the word at the cursor is: a subcommand or option name, the value of an
   option (`--view x`, `--view=x`, `-vx`), or a positional, by applying the
   parser's word rules to the words before it. It offers subcommand and
   option names and choices, and returns the parse of the whole line
   (including words after the cursor) as context.
2. `src/uenv/complete.{h,cpp}` are pure functions that complete labels, uenv
   lists (commas, squashfs files, `:mount`), views, systems, repos and paths
   from data that has already been loaded. They are unit tested.
3. `src/cli/complete.cpp` dispatches on the argument's `completion` kind, and
   for `custom("tag")` on the tag (`uenv_list`, `view_list`, `local_label`,
   ...). It loads the configuration and opens the repositories lazily, with
   `--repo`/`--system` taken from the command line (`program::globals()` on
   the context).

Rules for anything on the completion path:

- **Silent.** Its output lands in the middle of the user's command line.
  `complete_main()` points stderr at `/dev/null` and turns logging off, and
  nothing may print to stdout except the candidates. Every test in
  `completion.bats` checks that stderr is empty.
- **Read-only.** It must not create or modify files: the configuration is
  loaded with `user_config_mode::read_only`, so a missing user config file is
  not created, and repositories are opened read-only. The one exception is
  the registry listing cache, see below: completion touches a refresh stamp
  and starts a detached process that rewrites a listing.
- **Fast and local.** Nothing is read until a candidate needs it (a
  subcommand name reads no configuration), and there is no network access.
  Views are read from the `meta/env.json` next to an image, never by
  extracting a squashfs file. Registry labels come from a cache, see below.
- **Labels are completed in C++.** Completion reads every record of the
  repository and filters them; it does not make a query from the word that
  is typed.

Registry labels are completed from a cache of the listing service, never
from the network (a request per TAB would be slow, can hang, and would load a
site-specific service). `site::registry_listing()` saves every listing it
fetches, so any `uenv image find/pull/copy/push/delete` fills it, to
`$XDG_CACHE_HOME/uenv/listing/<hash of listing URL>/<namespace>.json`
(`site::listing_cache_dir()`); a listing older than
`site::listing_cache_max_age` is ignored. With nothing cached, only namespace
names are offered, and the first TAB starts the fetch (see below). The tag of
the argument decides how namespaces are handled:

- `registry_label` (`image pull`, `image find`): labels in the configured
  default namespace, and `ns::` once something has been typed;
- `registry_nslabel` (`image delete`, the source of `image copy`): `ns::`
  first, then the labels in that namespace;
- `registry_dest` (the destination of `image copy` and `image push`): `ns::`,
  then `ns::name/version:` of the source, leaving the tag to the user, then
  the source's `@system%uarch` after an `@`.

The namespaces offered are `site::registry_namespaces`, the default namespace
and any namespace in the cache. Tests that run `image` commands against a
listing service set `XDG_CACHE_HOME` so that they never write to the user's
cache.

#### Refreshing the listing cache (stale-while-revalidate)

When completion reads a listing that is missing, invalid, or older than
`site::listing_refresh_interval` (60 s), it answers from what is cached and
starts a refresh for the next TAB: `site::claim_listing_refresh()` decides,
and `util::spawn_detached()` (`src/util/detach.h`) runs
`site::refresh_registry_listing()` in a detached grandchild. A namespace with
no usable listing is only fetched if it is one of the offered namespaces, so
that typing `typo::` sends no request.

The requirement that shapes this: **a TAB must never hang, and no state of the
cache may ever need to be deleted by hand** (the failure mode of the Tcl
modules cache). The rules that guarantee it, which must not be "simplified"
away:

- **Completion never waits.** It reads at most one listing per namespace,
  through `read_cache_file()`: a regular file only (a FIFO would block the
  reader) of at most `site::listing_cache_max_size` bytes. It never waits on
  the network, a lock, or the refresh.
- **No locks.** A refresh is claimed by touching `.<namespace>.refresh`, and
  not again until the stamp is an interval old, whether or not it succeeded:
  at most one request per namespace per minute, also while the service is
  down. A race only costs a second request. Never replace this with `flock`
  or a pid file: a lock left by a killed process is exactly what makes a
  cache need repairing by hand.
- **Every state of the cache is used or replaced.** Listings are written to a
  temporary file and renamed into place, and only after they parse; a listing
  that is invalid, too large or not a regular file is treated as missing and
  refreshed, and a directory in its place is removed. A stamp that is not a
  regular file is replaced. A time further than the interval in the future
  (a wrong clock) is not recent (`modified_within()`), so that it can't
  suppress refreshes. Temporary files older than an hour are removed by the
  next refresh. If the stamp can't be written (a read-only cache), no refresh
  is started, so a broken cache can't cause a fork per TAB.
- **The refresh holds nothing of the caller's.** `spawn_detached` forks twice
  and calls `setsid`, points stdin/stdout/stderr at `/dev/null` and closes
  every other descriptor. The shell scripts read `uenv __complete` with
  `$(...)`, which waits for EOF on stdout: a refresh that kept stdout would
  make every TAB wait for the network. `util::curl::get` gives up after 5 s,
  and a `SIGALRM` timer kills the refresh after `listing_refresh_limit` (15 s)
  whatever it is doing. It runs in-process after `fork`, which is safe because
  the completion process is single-threaded: keep it so.

`completion.bats` checks each of these: a broken cache in every state, a
listing service that accepts connections and never answers, and a read-only
cache directory, each with a time limit on the TAB.

The shell scripts (`src/cli/completion/uenv.bash`, `src/cli/completion/_uenv`)
are installed with `install_data`, and compiled into the binary (meson reads
them into `completion_scripts.h`), so that `uenv completion bash|zsh` prints
them. The bash script does not depend on bash-completion. It has to put back
together the words that bash splits at `COMP_WORDBREAKS` (`=`, `:` and `@`
occur in uenv arguments), and give readline only the part of each candidate
after the last break character; `@` is kept in the word by bash, `=` and `:`
are not.

### Environment Variables

Use `envvars::state` to access environment variables (from `src/util/envvars.h`). Available as `settings.calling_environment` in most CLI commands.

The tool follows the philosophy of not reading environment variables directly using `getenv`, instead we grab a read only copy of the environment at startup, stored in `settings.calling_environment`.
When calling `exec` to run a new command with a modified environment, we copy this initial state, modify it, then pass the modified copy to `exec`.

### Logging

Use spdlog for logging. Set verbosity via `settings.verbose`. Format output using fmt library.

### File System Operations

Prefer using functions from `src/util/fs.h` which provide expected-based error handling over raw std::filesystem operations.

### Adding CLI Commands

1. Create header/source in `src/cli/` (e.g., `foo.h`, `foo.cpp`)
2. Implement command function returning `int` (exit code)
3. Add source to `cli_src` array in `meson.build`
4. In `foo.cpp`, put the command's arguments struct and its implementation in
   an anonymous namespace, and add
   `argparse::command foo_command(const global_settings& settings)`, the only
   declaration in `foo.h`. It builds the command with a
   `argparse::command_builder<foo_args>`: bind options and positionals to
   fields (`&foo_args::field`), give every one that takes a value a
   `.complete(...)`, set the action
   (`cmd.action([&settings](const foo_args& args) { return foo(args, settings); })`)
   and `return std::move(cmd).build();`. A new `completion::custom("tag")`
   needs a provider in `complete_custom()` (`src/cli/complete.cpp`); tags
   without one complete nothing.
5. Add it to its parent with `add_subcommand(...)`: top-level commands in
   `make_cli()` (`src/cli/cli.cpp`), `uenv image ...` commands in
   `image_command()`
6. Add integration tests in `test/integration/cli.bats`, and completion
   tests for new kinds of argument in `test/integration/completion.bats`
7. Add unit tests for any new library functions in `test/unit/`

### Testing New Features

- Add unit tests in `test/unit/` for library functions
- Add BATS integration tests in `test/integration/` for CLI behavior
- BATS tests use test data generated in `test/data/` and setup scripts in `test/setup/`
