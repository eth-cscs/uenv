#include <algorithm>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <catch2/catch_all.hpp>
#include <fmt/core.h>
#include <fmt/ranges.h>
#include <fmt/std.h>

#include <uenv/mount.h>
#include <uenv/parse.h>
#include <util/defer.h>
#include <util/fs.h>

// a step of uenv::mount_plan::create, which is not declared in mount.h
namespace uenv::impl {
util::expected<void, std::string> check_mount_points(const mount_plan& plan);
} // namespace uenv::impl

namespace {
// from the values of --sqfs, --bind-mount and --tmpfs to the mounts to perform
util::expected<uenv::mount_plan, std::string>
plan_mounts(const std::optional<std::string>& sqfs,
            const std::optional<std::string>& bind_mounts = {},
            const std::optional<std::string>& tmpfs = {}) {
    auto request = uenv::parse_mount_request(sqfs, bind_mounts, tmpfs);
    if (!request) {
        return util::unexpected{request.error()};
    }
    return uenv::mount_plan::create(request.value());
}

// the entries for a plan, from one list for each kind of mount
std::vector<uenv::mount_entry>
entries(const uenv::mount_list& mounts,
        const std::vector<uenv::bindmount_pair>& bind_mounts = {},
        const std::vector<uenv::tmpfs_mount>& tmpfs = {}) {
    std::vector<uenv::mount_entry> result;
    result.insert(result.end(), mounts.begin(), mounts.end());
    result.insert(result.end(), bind_mounts.begin(), bind_mounts.end());
    result.insert(result.end(), tmpfs.begin(), tmpfs.end());
    return result;
}

// the entries of `plan` that are a T, in the order that they are mounted
template <typename T> std::vector<T> entries_of(const uenv::mount_plan& plan) {
    std::vector<T> result;
    for (const auto& step : plan.steps()) {
        if (std::holds_alternative<T>(step.entry)) {
            result.push_back(std::get<T>(step.entry));
        }
    }
    return result;
}

// the destination of every step of `plan`, in the order that they are mounted
std::vector<std::filesystem::path> destinations(const uenv::mount_plan& plan) {
    std::vector<std::filesystem::path> result;
    for (const auto& step : plan.steps()) {
        result.push_back(uenv::destination_of(step.entry));
    }
    return result;
}

// the kind of every step of `plan`, in the order that they are mounted
std::vector<uenv::mount_kind> kinds(const uenv::mount_plan& plan) {
    std::vector<uenv::mount_kind> result;
    for (const auto& step : plan.steps()) {
        result.push_back(uenv::kind_of(step.entry));
    }
    return result;
}

// Where the --tmpfs of `size` bytes is mounted in `plan`. The steps of a plan
// are in mount order, not the order of the request, so tests that have to
// tell one --tmpfs from another give each one a different size.
std::filesystem::path tmpfs_of_size(const uenv::mount_plan& plan,
                                    std::uint64_t size) {
    for (const auto& t : entries_of<uenv::tmpfs_mount>(plan)) {
        if (t.size == size) {
            return t.mount;
        }
    }
    return {};
}

// where the --bind-mount of `src` is mounted in `plan`
std::filesystem::path bind_of_source(const uenv::mount_plan& plan,
                                     const std::filesystem::path& src) {
    for (const auto& b : entries_of<uenv::bindmount_pair>(plan)) {
        if (b.src == src) {
            return b.dst;
        }
    }
    return {};
}

// an entry as text, "tmpfs /a" for example
std::string describe(const uenv::mount_entry& entry) {
    const auto destination = uenv::destination_of(entry).string();
    switch (uenv::kind_of(entry)) {
    case uenv::mount_kind::sqfs:
        return "sqfs " + destination;
    case uenv::mount_kind::bind_mount:
        return "bind-mount " + destination;
    case uenv::mount_kind::tmpfs:
        break;
    }
    return "tmpfs " + destination;
}

// every step of `plan` as text, in the order that they are mounted
std::vector<std::string> describe(const uenv::mount_plan& plan) {
    std::vector<std::string> result;
    for (const auto& step : plan.steps()) {
        result.push_back(describe(step.entry));
    }
    return result;
}

// the checks that mount_plan::create makes on disk, on entries that are already
// in canonical form
util::expected<void, std::string>
check_mount_points(const uenv::mount_list& mounts,
                   const std::vector<uenv::bindmount_pair>& bind_mounts,
                   const std::vector<uenv::tmpfs_mount>& tmpfs) {
    const auto plan =
        uenv::impl::plan_from_entries(entries(mounts, bind_mounts, tmpfs));
    if (!plan) {
        return util::unexpected{plan.error()};
    }
    return uenv::impl::check_mount_points(plan.value());
}
} // namespace

// open_squashfs is what every open of a user-named image goes through: the
// check in mount_plan::create, and the open that each backend mounts from.
TEST_CASE("open_squashfs", "[mount]") {
    using Catch::Matchers::ContainsSubstring;
    namespace fs = std::filesystem;

    const auto dir = util::make_temp_dir().value();
    const auto image = dir / "image.squashfs";
    std::ofstream{image} << "hsqsx";

    // an image, as a path and as a mount in a plan
    auto as_mount = [&dir](const fs::path& sqfs) {
        return plan_mounts(fmt::format("{}:{}", sqfs.string(), dir.string()));
    };

    SECTION("an image") {
        auto fd = uenv::open_squashfs(image);
        REQUIRE(fd);
        REQUIRE(uenv::check_squashfs_fd(fd->get()));
        // O_NONBLOCK is only for the open: the descriptor is a blocking one
        const int flags = fcntl(fd->get(), F_GETFL);
        REQUIRE(flags >= 0);
        REQUIRE((flags & O_NONBLOCK) == 0);
        // and is not inherited by the command that is exec'd
        REQUIRE((fcntl(fd->get(), F_GETFD) & FD_CLOEXEC) != 0);

        REQUIRE(as_mount(image));
    }

    SECTION("a file that does not exist") {
        auto fd = uenv::open_squashfs(dir / "absent.squashfs");
        REQUIRE(!fd);
        REQUIRE_THAT(fd.error(), ContainsSubstring("No such file"));
        REQUIRE(!as_mount(dir / "absent.squashfs"));
    }

    SECTION("a directory") {
        auto fd = uenv::open_squashfs(dir);
        REQUIRE(!fd);
        REQUIRE(fd.error() == "is not a regular file");

        auto plan = as_mount(dir);
        REQUIRE(!plan);
        REQUIRE_THAT(plan.error(), ContainsSubstring("is not a regular file"));
    }

    SECTION("a file that is shorter than the magic number") {
        const auto file = dir / "short.squashfs";
        std::ofstream{file} << "hsq";
        auto fd = uenv::open_squashfs(file);
        REQUIRE(!fd);
        REQUIRE(fd.error() == "not a valid squashfs file");
        REQUIRE(!as_mount(file));
    }

    SECTION("an empty file") {
        const auto file = dir / "empty.squashfs";
        std::ofstream{file};
        REQUIRE(!uenv::open_squashfs(file));
        REQUIRE(!as_mount(file));
    }

    SECTION("a file with the wrong magic number") {
        const auto file = dir / "other.squashfs";
        std::ofstream{file} << "sqshxxxxxxxx";
        auto fd = uenv::open_squashfs(file);
        REQUIRE(!fd);
        REQUIRE(fd.error() == "not a valid squashfs file");

        auto plan = as_mount(file);
        REQUIRE(!plan);
        REQUIRE_THAT(plan.error(),
                     ContainsSubstring("not a valid squashfs file"));
    }

    SECTION("a symlink to an image") {
        const auto link = dir / "link.squashfs";
        fs::create_symlink(image, link);
        REQUIRE(uenv::open_squashfs(link));
        // unless the caller asks for it not to be followed
        REQUIRE(!uenv::open_squashfs(link, O_NOFOLLOW));
        REQUIRE(uenv::open_squashfs(image, O_NOFOLLOW));
    }

    // Opening a FIFO for reading blocks until it has a writer. A user can put
    // a FIFO where an image was, so the open must not wait for one: on the
    // kernel backend it is made inside slurmstepd.
    SECTION("a FIFO is refused without blocking") {
        const auto fifo = dir / "fifo.squashfs";
        REQUIRE(mkfifo(fifo.c_str(), 0600) == 0);

        // an open that blocks would hang the tests: stop them instead
        alarm(30);
        auto disarm = util::defer([]() { alarm(0); });

        auto fd = uenv::open_squashfs(fifo);
        REQUIRE(!fd);
        REQUIRE(fd.error() == "is not a regular file");

        auto plan = as_mount(fifo);
        REQUIRE(!plan);
        REQUIRE_THAT(plan.error(), ContainsSubstring("is not a regular file"));
    }
}

TEST_CASE("validate_mounts", "[mount]") {
    // create some "fake" squashfs images
    // squashfs images start with the magic 4 charachters 'hsqs'
    auto sqfs_root = util::make_temp_dir().value();
    auto sqfs_1 = sqfs_root / "sqfs1.squashfs";
    auto sqfs_2 = sqfs_root / "sqfs2.squashfs";
    auto sqfs_3 = sqfs_root / "sqfs3.squashfs";
    auto sqfs_4 = sqfs_root / "sqfs4.squashfs";
    for (auto f : {sqfs_1, sqfs_2, sqfs_3, sqfs_4}) {
        std::ofstream{f} << "hsqsx";
    }
    // create some fake squashfs
    auto mount = util::make_temp_dir().value();
    auto mount_a_b = mount / "a" / "b";
    auto mount_b = mount / "b";
    auto mount_a = mount / "a";
    auto mount_other = util::make_temp_dir().value();

    // valid inputs
    for (auto input : {
             // a single mount point that exists
             fmt::format("{}:{}", sqfs_1, mount),
             // two mount points, with one existing and the other "inside"
             fmt::format("{}:{},{}:{}", sqfs_1, mount, sqfs_2, mount_a),
             // same as previous, but with mount point order reversed
             fmt::format("{}:{},{}:{}", sqfs_1, mount_a, sqfs_2, mount),
             // two separate mount points that exist
             fmt::format("{}:{},{}:{}", sqfs_1, mount, sqfs_2, mount_other),
             // a more complicated example
             fmt::format("{}:{},{}:{},{}:{},{}:{}", sqfs_1, mount, sqfs_2,
                         mount_a, sqfs_3, mount_a_b, sqfs_4, mount_b),
         }) {
        REQUIRE(plan_mounts(input));
    }
    // invalid inputs
    for (auto input : {
             // a single mount point that does not exist
             fmt::format("{}:{}", sqfs_1, mount_a),
             // two mount points: the second does not exist
             fmt::format("{}:{},{}:{}", sqfs_1, mount_other, sqfs_2, mount_a),
         }) {
        REQUIRE(!plan_mounts(input));
    }
}

TEST_CASE("plan_from_entries", "[mount]") {
    using uenv::bindmount_pair;
    using uenv::mount_pair;
    using uenv::tmpfs_mount;
    using V = std::vector<std::string>;

    // unrelated destinations sort alphabetically by destination path,
    // regardless of which kind they are or what order they were given in
    {
        const std::vector<bindmount_pair> bind_mounts = {{"/src", "/c"},
                                                         {"/src", "/a"}};
        const std::vector<tmpfs_mount> tmpfs = {{"/b", std::nullopt}};
        auto plan =
            uenv::impl::plan_from_entries(entries({}, bind_mounts, tmpfs));
        REQUIRE(plan);
        REQUIRE(describe(*plan) ==
                V{"bind-mount /a", "tmpfs /b", "bind-mount /c"});
        // each step is the entry that was given for that destination
        const auto binds = entries_of<bindmount_pair>(*plan);
        REQUIRE(binds.size() == 2u);
        REQUIRE(binds[0].src == "/src");
        REQUIRE(binds[0].dst == "/a");
        REQUIRE(binds[1].dst == "/c");
    }

    // a parent/child pair always orders the parent first, independent of
    // which is bind-mount vs tmpfs and independent of input order: a parent
    // directory's path is always a string prefix of anything nested under it
    {
        const std::vector<bindmount_pair> bind_mounts = {
            {"/src", "/parent/child"}};
        const std::vector<tmpfs_mount> tmpfs = {{"/parent", std::nullopt}};
        auto plan =
            uenv::impl::plan_from_entries(entries({}, bind_mounts, tmpfs));
        REQUIRE(plan);
        REQUIRE(describe(*plan) ==
                V{"tmpfs /parent", "bind-mount /parent/child"});
    }
    {
        const std::vector<bindmount_pair> bind_mounts = {{"/src", "/parent"}};
        const std::vector<tmpfs_mount> tmpfs = {
            {"/parent/child", std::nullopt}};
        auto plan =
            uenv::impl::plan_from_entries(entries({}, bind_mounts, tmpfs));
        REQUIRE(plan);
        REQUIRE(describe(*plan) ==
                V{"bind-mount /parent", "tmpfs /parent/child"});
    }

    // an identical destination used by both a --bind-mount and a --tmpfs is
    // rejected, rather than picking a winner
    {
        const std::vector<bindmount_pair> bind_mounts = {{"/src", "/same"}};
        const std::vector<tmpfs_mount> tmpfs = {{"/same", std::nullopt}};
        auto plan =
            uenv::impl::plan_from_entries(entries({}, bind_mounts, tmpfs));
        REQUIRE(!plan);
        REQUIRE(plan.error() == "the destination /same is used by more than "
                                "one --sqfs/--bind-mount/--tmpfs");
    }

    // an identical destination used twice by the same kind of mount is also
    // rejected
    {
        const std::vector<bindmount_pair> bind_mounts = {{"/src1", "/same"},
                                                         {"/src2", "/same"}};
        REQUIRE(!uenv::impl::plan_from_entries(entries({}, bind_mounts)));
    }

    // --sqfs takes part in the same order: a --tmpfs or --bind-mount inside
    // a squashfs image is mounted after the image, and an image inside a
    // --tmpfs is mounted after the tmpfs
    {
        const uenv::mount_list mounts = {
            mount_pair{.sqfs = "/img/b.squashfs", .mount = "/data/env"},
            mount_pair{.sqfs = "/img/a.squashfs", .mount = "/user-environment"},
        };
        const std::vector<bindmount_pair> bind_mounts = {
            {"/src", "/user-environment/linux"}};
        const std::vector<tmpfs_mount> tmpfs = {
            {"/user-environment/scratch", std::nullopt},
            {"/data", std::nullopt}};
        auto plan =
            uenv::impl::plan_from_entries(entries(mounts, bind_mounts, tmpfs));
        REQUIRE(plan);
        REQUIRE(describe(*plan) == V{"tmpfs /data", "sqfs /data/env",
                                     "sqfs /user-environment",
                                     "bind-mount /user-environment/linux",
                                     "tmpfs /user-environment/scratch"});
    }

    // only squashfs images, the shape the Slurm plugin passes
    {
        const uenv::mount_list mounts = {
            mount_pair{.sqfs = "/img/b.squashfs", .mount = "/a/b"},
            mount_pair{.sqfs = "/img/a.squashfs", .mount = "/a"},
        };
        auto plan = uenv::impl::plan_from_entries(entries(mounts));
        REQUIRE(plan);
        REQUIRE(describe(*plan) == V{"sqfs /a", "sqfs /a/b"});
        // the images are in the same order
        const auto images = plan->images();
        REQUIRE(images.size() == 2u);
        REQUIRE(images[0].sqfs == "/img/a.squashfs");
        REQUIRE(images[1].sqfs == "/img/b.squashfs");
    }

    // an identical destination used by a --sqfs and a --tmpfs is rejected
    {
        const uenv::mount_list mounts = {
            mount_pair{.sqfs = "/img/a.squashfs", .mount = "/same"},
        };
        const std::vector<tmpfs_mount> tmpfs = {{"/same", std::nullopt}};
        REQUIRE(!uenv::impl::plan_from_entries(entries(mounts, {}, tmpfs)));
    }

    // nothing to mount
    {
        auto plan = uenv::impl::plan_from_entries({});
        REQUIRE(plan);
        REQUIRE(plan->steps().empty());
        REQUIRE(plan->images().empty());
        REQUIRE(uenv::mount_plan{}.steps().empty());
    }
}

// A --bind-mount source is always the host's directory, so it never changes
// the order: only the nesting of the destinations does.
TEST_CASE("plan_from_entries: bind-mount sources do not change the "
          "order",
          "[mount]") {
    using uenv::bindmount_pair;
    using uenv::mount_pair;
    using uenv::tmpfs_mount;
    using V = std::vector<std::string>;

    // a source inside a squashfs mount point
    {
        const uenv::mount_list mounts = {
            mount_pair{.sqfs = "/img/a.squashfs", .mount = "/user-environment"},
        };
        const std::vector<bindmount_pair> bind_mounts = {
            {"/user-environment/env", "/opt/env"}};
        auto plan = uenv::impl::plan_from_entries(entries(mounts, bind_mounts));
        REQUIRE(plan);
        REQUIRE(describe(*plan) ==
                V{"bind-mount /opt/env", "sqfs /user-environment"});
    }

    // a source inside a --tmpfs
    {
        const std::vector<bindmount_pair> bind_mounts = {
            {"/scratch/data", "/a"}};
        const std::vector<tmpfs_mount> tmpfs = {{"/scratch", std::nullopt}};
        auto plan =
            uenv::impl::plan_from_entries(entries({}, bind_mounts, tmpfs));
        REQUIRE(plan);
        REQUIRE(describe(*plan) == V{"bind-mount /a", "tmpfs /scratch"});
    }

    // sources inside each other's destination are not a cycle
    {
        const std::vector<bindmount_pair> bind_mounts = {{"/b/x", "/a"},
                                                         {"/a/y", "/b"}};
        auto plan = uenv::impl::plan_from_entries(entries({}, bind_mounts));
        REQUIRE(plan);
        REQUIRE(describe(*plan) == V{"bind-mount /a", "bind-mount /b"});
    }

    // an image inside a bind destination, whose source is inside the image's
    // mount point
    {
        const uenv::mount_list mounts = {
            mount_pair{.sqfs = "/img/a.squashfs", .mount = "/opt/env"},
        };
        const std::vector<bindmount_pair> bind_mounts = {
            {"/opt/env/x", "/opt"}};
        auto plan = uenv::impl::plan_from_entries(entries(mounts, bind_mounts));
        REQUIRE(plan);
        REQUIRE(describe(*plan) == V{"bind-mount /opt", "sqfs /opt/env"});
    }

    // a source inside its own destination
    {
        const std::vector<bindmount_pair> bind_mounts = {{"/d/sub", "/d"}};
        REQUIRE(uenv::impl::plan_from_entries(entries({}, bind_mounts)));
    }
}

namespace {

// The entries for a plan, for the tests below.
struct mount_input {
    uenv::mount_list mounts;
    std::vector<uenv::bindmount_pair> bind_mounts;
    std::vector<uenv::tmpfs_mount> tmpfs;

    std::vector<uenv::mount_entry> all_entries() const {
        return entries(mounts, bind_mounts, tmpfs);
    }

    util::expected<uenv::mount_plan, std::string> plan() const {
        return uenv::impl::plan_from_entries(all_entries());
    }
};

// The first constraint that `plan` violates, or an empty string. Worked out
// from the inputs alone, not with the implementation's helpers:
// - every entry appears exactly once;
// - an entry comes after every destination its own destination lies in;
// - the provider of an entry is the closest of those destinations.
std::string check_plan(const mount_input& in, const uenv::mount_plan& plan) {
    using uenv::destination_of;
    const auto all = in.all_entries();
    const auto steps = describe(plan);
    if (steps.size() != all.size()) {
        return fmt::format("{} steps, expected {}", steps.size(), all.size());
    }
    // the destinations of an input are distinct, so the text of an entry
    // identifies it
    auto position = [&steps](const uenv::mount_entry& e) {
        return std::ranges::find(steps, describe(e)) - steps.begin();
    };
    for (const auto& e : all) {
        if (position(e) == std::ssize(steps)) {
            return fmt::format("{} is missing", describe(e));
        }
    }
    for (const auto& b : all) {
        // the closest entry that b is inside, if there is one
        std::optional<uenv::mount_entry> closest;
        for (const auto& a : all) {
            const bool parent =
                destination_of(a) != destination_of(b) &&
                util::is_child(destination_of(b), destination_of(a));
            if (!parent) {
                continue;
            }
            if (position(a) > position(b)) {
                return fmt::format("{} is mounted after {}", describe(a),
                                   describe(b));
            }
            if (!closest ||
                destination_of(a).string().size() >
                    destination_of(closest.value()).string().size()) {
                closest = a;
            }
        }
        const auto& provider = plan.steps().at(position(b)).provider;
        const auto got = provider ? describe(provider.value()) : "the host";
        const auto want = closest ? describe(closest.value()) : "the host";
        if (got != want) {
            return fmt::format("the provider of {} is {}, expected {}",
                               describe(b), got, want);
        }
    }
    return {};
}

} // namespace

// plan_from_entries is a topological sort: each entry after the mount
// that provides its mount point, and otherwise in the lexical order of the
// destinations. A --bind-mount source plays no part.
TEST_CASE("plan_from_entries: dependency graph", "[mount]") {
    using uenv::mount_pair;
    using V = std::vector<std::filesystem::path>;

    // the order of a valid input, checked against every constraint
    auto ordered = [](const mount_input& in) {
        auto plan = in.plan();
        REQUIRE(plan);
        INFO(fmt::format("{}", describe(*plan)));
        REQUIRE(check_plan(in, *plan) == "");
        return destinations(*plan);
    };

    // a chain of binds, each source in the next one's destination: the
    // sources are on the host, so the order is lexical
    REQUIRE(ordered({.bind_mounts = {{"/d/x", "/c"},
                                     {"/c/x", "/b"},
                                     {"/b/x", "/a"},
                                     {"/host", "/d"}}}) ==
            V{"/a", "/b", "/c", "/d"});

    // two binds with sources in an image, and a tmpfs in one of them that
    // holds a third bind
    REQUIRE(ordered({.mounts = {mount_pair{.sqfs = "/img", .mount = "/u"}},
                     .bind_mounts = {{"/u/a", "/p"},
                                     {"/u/b", "/q"},
                                     {"/q/x", "/p/t/y"}},
                     .tmpfs = {{"/p/t", std::nullopt}}}) ==
            V{"/p", "/p/t", "/p/t/y", "/q", "/u"});

    // a mount point in a tmpfs that sorts after a sibling of the tmpfs
    REQUIRE(ordered({.mounts = {mount_pair{.sqfs = "/img", .mount = "/z"}},
                     .bind_mounts = {{"/z/x", "/a/b"}},
                     .tmpfs = {{"/a", std::nullopt}}}) ==
            V{"/a", "/a/b", "/z"});

    // what used to be cycles through a source: ordered by nesting alone
    REQUIRE(ordered({.bind_mounts = {{"/b/x", "/a"},
                                     {"/c/x", "/b"},
                                     {"/a/x", "/c"}}}) == V{"/a", "/b", "/c"});
    REQUIRE(ordered({.bind_mounts = {{"/t/in/x", "/t"}},
                     .tmpfs = {{"/t/in", std::nullopt}}}) == V{"/t", "/t/in"});
}

// Every input of up to three entries over a small tree of paths is ordered,
// and the order satisfies every constraint.
TEST_CASE("plan_from_entries: generated inputs", "[mount]") {
    const std::vector<std::string> pool = {"/a", "/a/b", "/a/b/c",
                                           "/b", "/b/a", "/c"};
    // the choices for one entry: an image, a tmpfs, or a bind with a source
    // from the pool or the host
    std::vector<std::string> sources = pool;
    sources.push_back("/host");
    const std::size_t nchoices = 2 + sources.size();

    std::size_t ninputs = 0;
    // every set of distinct destinations, as a bit mask over the pool
    for (unsigned mask = 1; mask < (1u << pool.size()); ++mask) {
        std::vector<std::string> dsts;
        for (std::size_t i = 0; i < pool.size(); ++i) {
            if (mask & (1u << i)) {
                dsts.push_back(pool[i]);
            }
        }
        if (dsts.size() > 3) {
            continue;
        }
        std::size_t ncombinations = 1;
        for (std::size_t i = 0; i < dsts.size(); ++i) {
            ncombinations *= nchoices;
        }
        for (std::size_t c = 0; c < ncombinations; ++c) {
            mount_input in;
            auto rest = c;
            for (const auto& d : dsts) {
                const auto choice = rest % nchoices;
                rest /= nchoices;
                if (choice == 0) {
                    in.mounts.push_back({.sqfs = "/img", .mount = d});
                } else if (choice == 1) {
                    in.tmpfs.push_back({d, std::nullopt});
                } else {
                    in.bind_mounts.push_back({sources[choice - 2], d});
                }
            }
            ++ninputs;
            auto plan = in.plan();
            REQUIRE(plan);
            INFO(fmt::format("{}", describe(*plan)));
            REQUIRE(check_plan(in, *plan) == "");
        }
    }
    REQUIRE(ninputs > 10000);
}

// mount_plan::create puts every path in the same canonical form: absolute,
// lexically normal and without a trailing separator, so that the mount order
// and the duplicate check compare like with like.
TEST_CASE("mount_plan::create: canonical paths", "[mount]") {
    namespace fs = std::filesystem;
    using uenv::bindmount_pair;
    using D = std::vector<fs::path>;
    auto tmpdir = fs::weakly_canonical(util::make_temp_dir().value());
    fs::create_directories(tmpdir / "sub");
    fs::create_directories(tmpdir / "src");
    const auto dir = tmpdir.string();

    // a trailing separator is dropped
    {
        auto plan = plan_mounts({}, {}, dir + "/");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) == D{tmpdir});
    }
    {
        auto plan = plan_mounts({}, dir + "/src/:" + dir + "/sub/");
        REQUIRE(plan);
        const auto binds = entries_of<bindmount_pair>(*plan);
        REQUIRE(binds.size() == 1u);
        REQUIRE(binds[0].src == tmpdir / "src");
        REQUIRE(binds[0].dst == tmpdir / "sub");
    }
    // also after a part of the path that does not exist (which is fine for a
    // mount point inside a --tmpfs)
    {
        auto plan = plan_mounts({}, {}, dir + "," + dir + "/missing/deeper/");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) ==
                D{tmpdir, tmpdir / "missing" / "deeper"});
    }
    // "." and ".." components are resolved
    {
        auto plan = plan_mounts({}, {}, dir + "/./sub/..");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) == D{tmpdir});
    }
    {
        auto plan =
            plan_mounts({}, dir + "/sub/../src/.:" + dir + "/src/../sub/.");
        REQUIRE(plan);
        const auto binds = entries_of<bindmount_pair>(*plan);
        REQUIRE(binds.size() == 1u);
        REQUIRE(binds[0].src == tmpdir / "src");
        REQUIRE(binds[0].dst == tmpdir / "sub");
    }
    // a path relative to the working directory is made absolute, for a
    // --sqfs mount point, a --tmpfs and a --bind-mount alike
    {
        std::ofstream{tmpdir / "img.squashfs"} << "hsqsx";
        fs::create_directories(tmpdir / "mnt");
        fs::create_directories(tmpdir / "dst");
        auto cwd = fs::current_path();
        fs::current_path(tmpdir);
        auto plan = plan_mounts("./img.squashfs:./mnt", "./src:./dst", "./sub");
        fs::current_path(cwd);
        REQUIRE(plan);
        REQUIRE(destinations(*plan) ==
                D{tmpdir / "dst", tmpdir / "mnt", tmpdir / "sub"});
        REQUIRE(kinds(*plan) == std::vector{uenv::mount_kind::bind_mount,
                                            uenv::mount_kind::sqfs,
                                            uenv::mount_kind::tmpfs});
        REQUIRE(plan->images().at(0).sqfs == tmpdir / "img.squashfs");
        REQUIRE(plan->images().at(0).mount == tmpdir / "mnt");
        REQUIRE(bind_of_source(*plan, tmpdir / "src") == tmpdir / "dst");
    }
    // also when the path starts with a directory that does not exist (the
    // first case puts it inside a --tmpfs, where it need not exist)
    {
        auto cwd = fs::current_path();
        fs::current_path(tmpdir);
        auto plan = plan_mounts({}, {}, ".,.absent/deeper");
        auto parent = plan_mounts({}, {}, ".absent/../sub");
        auto self = plan_mounts({}, {}, ".absent/..");
        auto image = plan_mounts(".absent/../img.squashfs:.absent/../mnt");
        // the same directory, spelled in two ways, is a duplicate
        auto duplicate = plan_mounts({}, {}, ".absent/../sub," + dir + "/sub");
        // a destination inside a --tmpfs that was given as a relative path is
        // provided by the tmpfs: it does not have to exist on the host
        auto nested =
            plan_mounts({}, dir + "/src:" + dir + "/sub/new", ".absent/../sub");
        fs::current_path(cwd);

        REQUIRE(plan);
        REQUIRE(destinations(*plan) ==
                D{tmpdir, tmpdir / ".absent" / "deeper"});
        REQUIRE(parent);
        REQUIRE(destinations(*parent) == D{tmpdir / "sub"});
        REQUIRE(self);
        REQUIRE(destinations(*self) == D{tmpdir});
        REQUIRE(image);
        REQUIRE(image->images().at(0).sqfs == tmpdir / "img.squashfs");
        REQUIRE(image->images().at(0).mount == tmpdir / "mnt");
        REQUIRE(!duplicate);
        REQUIRE(nested);
        REQUIRE(destinations(*nested) ==
                D{tmpdir / "sub", tmpdir / "sub" / "new"});
        REQUIRE(kinds(*nested) == std::vector{uenv::mount_kind::tmpfs,
                                              uenv::mount_kind::bind_mount});
    }
    // an empty path is an error. The parsers do not produce one.
    {
        REQUIRE(!uenv::mount_plan::create(
            {.sqfs = {}, .bind_mounts = {}, .tmpfs = {{"", std::nullopt}}}));
        REQUIRE(!uenv::mount_plan::create(
            {.sqfs = {}, .bind_mounts = {{"", dir}}, .tmpfs = {}}));
        REQUIRE(!uenv::mount_plan::create(
            {.sqfs = {{"", dir}}, .bind_mounts = {}, .tmpfs = {}}));
    }

    fs::remove_all(tmpdir);
}

// A destination that is written inside another destination is a path in the
// tree that the other mount provides: symlinks on the host are not resolved
// in the part of it that is inside.
TEST_CASE("mount_plan::create: symlinks and nested destinations", "[mount]") {
    namespace fs = std::filesystem;
    using uenv::mount_kind;
    using D = std::vector<fs::path>;
    using K = std::vector<mount_kind>;
    auto tmpdir = fs::weakly_canonical(util::make_temp_dir().value());
    const auto dir = tmpdir.string();
    fs::create_directories(tmpdir / "x");
    fs::create_directories(tmpdir / "elsewhere" / "data" / "y");
    fs::create_directories(tmpdir / "src");
    fs::create_symlink("../elsewhere/data", tmpdir / "x" / "data");
    fs::create_symlink("elsewhere", tmpdir / "link");

    // a symlink on the host is resolved for a destination on the host
    {
        auto plan = plan_mounts({}, {}, dir + "/link/data");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) == D{tmpdir / "elsewhere" / "data"});
    }
    {
        auto plan = plan_mounts({}, dir + "/src:" + dir + "/x/data");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) == D{tmpdir / "elsewhere" / "data"});
    }
    // and for the part of a destination that leads to another destination
    {
        auto plan = plan_mounts({}, dir + "/src:" + dir + "/link/data/new",
                                dir + "/elsewhere/data");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) ==
                D{tmpdir / "elsewhere" / "data",
                  tmpdir / "elsewhere" / "data" / "new"});
        REQUIRE(kinds(*plan) == K{mount_kind::tmpfs, mount_kind::bind_mount});
        REQUIRE(bind_of_source(*plan, tmpdir / "src") ==
                tmpdir / "elsewhere" / "data" / "new");
    }
    // but not inside another destination: x/data is a directory in the
    // tmpfs on x, whatever x/data is on the host. Either order on the command
    // line.
    {
        auto plan =
            plan_mounts({}, dir + "/src:" + dir + "/x/data", dir + "/x");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) == D{tmpdir / "x", tmpdir / "x" / "data"});
        REQUIRE(kinds(*plan) == K{mount_kind::tmpfs, mount_kind::bind_mount});
    }
    {
        auto plan = plan_mounts({}, {},
                                dir + "/x/data/deeper:1," + dir + "/x/data:2," +
                                    dir + "/x:3");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) == D{tmpdir / "x", tmpdir / "x" / "data",
                                         tmpdir / "x" / "data" / "deeper"});
        REQUIRE(tmpfs_of_size(*plan, 1) == tmpdir / "x" / "data" / "deeper");
        REQUIRE(tmpfs_of_size(*plan, 2) == tmpdir / "x" / "data");
        REQUIRE(tmpfs_of_size(*plan, 3) == tmpdir / "x");
    }
    // the directory that the symlink points to is then not a destination: an
    // entry there is a separate mount, and still resolved on the host
    {
        auto plan = plan_mounts({}, {},
                                dir + "/x/data/y:1," + dir + "/x:2," + dir +
                                    "/link/data/y:3");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) == D{tmpdir / "elsewhere" / "data" / "y",
                                         tmpdir / "x",
                                         tmpdir / "x" / "data" / "y"});
        REQUIRE(tmpfs_of_size(*plan, 1) == tmpdir / "x" / "data" / "y");
        REQUIRE(tmpfs_of_size(*plan, 2) == tmpdir / "x");
        REQUIRE(tmpfs_of_size(*plan, 3) == tmpdir / "elsewhere" / "data" / "y");
    }
    // ".." leaves a destination again
    {
        auto plan = plan_mounts(
            {}, {}, dir + "/x:1," + dir + "/x/data/../../link/data:2");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) ==
                D{tmpdir / "elsewhere" / "data", tmpdir / "x"});
        REQUIRE(tmpfs_of_size(*plan, 1) == tmpdir / "x");
        REQUIRE(tmpfs_of_size(*plan, 2) == tmpdir / "elsewhere" / "data");
    }
    {
        auto plan = plan_mounts({}, {}, dir + "/x," + dir + "/x/a/../b");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) == D{tmpdir / "x", tmpdir / "x" / "b"});
    }
    // the same destination spelled through the symlink and directly
    REQUIRE(
        !plan_mounts({}, {}, dir + "/link/data," + dir + "/elsewhere/data"));
    REQUIRE(!plan_mounts({}, {},
                         dir + "/x," + dir + "/x/data," + dir + "/x/data/"));

    // destinations that are not written one below the other are each
    // resolved on the host
    {
        fs::create_directories(tmpdir / "a");
        fs::create_directories(tmpdir / "b");
        fs::create_symlink("../b", tmpdir / "a" / "l");
        fs::create_symlink("../a", tmpdir / "b" / "m");
        auto plan = plan_mounts({}, {}, dir + "/a/l:1," + dir + "/b/m:2");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) == D{tmpdir / "a", tmpdir / "b"});
        REQUIRE(tmpfs_of_size(*plan, 1) == tmpdir / "b");
        REQUIRE(tmpfs_of_size(*plan, 2) == tmpdir / "a");
    }

    // A ".." after a symlink: the text with the ".." removed names another
    // directory, so it does not decide what the destination is below.
    {
        fs::create_directories(tmpdir / "p" / "data");
        fs::create_directories(tmpdir / "q" / "sub");
        fs::create_symlink("../q/sub", tmpdir / "p" / "link");
        // p/link/.. is q, not p: p/data is not inside the tmpfs
        auto outer = plan_mounts({}, dir + "/src:" + dir + "/p/data",
                                 dir + "/p/link/..");
        REQUIRE(outer);
        REQUIRE(describe(*outer) ==
                std::vector<std::string>{"bind-mount " + dir + "/p/data",
                                         "tmpfs " + dir + "/q"});
        REQUIRE(!outer->steps().at(0).provider);
        REQUIRE(!outer->steps().at(1).provider);
        // either order on the command line
        outer = plan_mounts({}, {}, dir + "/p/data:1," + dir + "/p/link/..:2");
        REQUIRE(outer);
        REQUIRE(tmpfs_of_size(*outer, 1) == tmpdir / "p" / "data");
        REQUIRE(tmpfs_of_size(*outer, 2) == tmpdir / "q");
        // p/link/../new is q/new: inside a tmpfs on q, where it does not have
        // to exist, and not inside a tmpfs on p
        auto inner =
            plan_mounts({}, dir + "/src:" + dir + "/p/link/../new", dir + "/q");
        REQUIRE(inner);
        REQUIRE(describe(*inner) ==
                std::vector<std::string>{"tmpfs " + dir + "/q",
                                         "bind-mount " + dir + "/q/new"});
        REQUIRE(inner->steps().at(1).provider);
        REQUIRE(!plan_mounts({}, dir + "/src:" + dir + "/p/link/../new",
                             dir + "/p"));
        // the same directory written both ways is a duplicate
        REQUIRE(!plan_mounts({}, {}, dir + "/p/link/..," + dir + "/q"));
        // a ".." that is not after a symlink changes nothing: p/data/../new
        // is p/new, inside the tmpfs on p
        auto plain =
            plan_mounts({}, dir + "/src:" + dir + "/p/data/../new", dir + "/p");
        REQUIRE(plain);
        REQUIRE(bind_of_source(*plain, tmpdir / "src") == tmpdir / "p" / "new");
        REQUIRE(plain->steps().at(1).provider);
    }

    fs::remove_all(tmpdir);
}

// Destinations are compared as written: the order and the duplicate check
// only work if every destination is spelled the same way, i.e. absolute,
// lexically normal and without a trailing separator.
TEST_CASE("mount_plan::create: order and duplicates", "[mount]") {
    using uenv::mount_kind;
    using D = std::vector<std::filesystem::path>;
    using K = std::vector<mount_kind>;

    auto base =
        std::filesystem::weakly_canonical(util::make_temp_dir().value());
    std::filesystem::create_directories(base / "a" / "b");
    std::filesystem::create_directories(base / "z");
    std::filesystem::create_directories(base / "host");
    auto sqfs = base / "img.squashfs";
    std::ofstream{sqfs} << "hsqsx";
    const auto dir = base.string();
    const auto host = dir + "/host";

    // a trailing separator: "<base>/a/" and "<base>/a" are the same mount
    // point, so using both is a duplicate
    {
        auto plan = plan_mounts({}, host + ":" + dir + "/a", dir + "/a/");
        REQUIRE(!plan);
        REQUIRE_THAT(plan.error(), Catch::Matchers::ContainsSubstring(
                                       "is used by more than one"));
    }

    // "." and ".." components: "<base>/a/./b" and "<base>/a/b" are the same
    REQUIRE(!plan_mounts({}, host + ":" + dir + "/z/../a/b", dir + "/a/./b"));

    // "<base>/z/../a" is the parent of "<base>/a/b", although it sorts after
    // it as written
    {
        auto plan = plan_mounts({}, host + ":" + dir + "/a/b", dir + "/z/../a");
        REQUIRE(plan);
        REQUIRE(destinations(*plan) == D{base / "a", base / "a" / "b"});
        REQUIRE(kinds(*plan) == K{mount_kind::tmpfs, mount_kind::bind_mount});
    }

    // a --sqfs mount point is normalised the same way: "<base>/a/" duplicates
    // a --tmpfs at "<base>/a"
    {
        auto plan = plan_mounts(sqfs.string() + ":" + dir + "/a/");
        REQUIRE(plan);
        REQUIRE(plan->images().size() == 1);
        REQUIRE(plan->images()[0].mount == base / "a");
        REQUIRE(
            !plan_mounts(sqfs.string() + ":" + dir + "/a/", {}, dir + "/a"));
    }

    // two images at the same mount point
    REQUIRE(
        !plan_mounts(fmt::format("{0}:{1}/a,{0}:{1}/a/", sqfs.string(), dir)));

    // a symlinked spelling: "<base>/link/a" is "<base>/real/a" when
    // link -> real, for a --sqfs mount point and a --tmpfs alike
    {
        std::filesystem::create_directories(base / "real" / "a");
        std::filesystem::create_directory_symlink("real", base / "link");
        REQUIRE(plan_mounts(sqfs.string() + ":" + dir + "/link/a"));
        REQUIRE(!plan_mounts(sqfs.string() + ":" + dir + "/link/a", {},
                             dir + "/real/a"));
        // and the other way round
        REQUIRE(!plan_mounts(sqfs.string() + ":" + dir + "/real/a", {},
                             dir + "/link/a"));
    }

    // the images are sorted by mount point, whatever order they were given
    // in, and the order covers every entry
    {
        auto plan = plan_mounts(
            fmt::format("{0}:{1}/a/b,{0}:{1}/a", sqfs.string(), dir), {},
            dir + "/z");
        REQUIRE(plan);
        REQUIRE(plan->images().at(0).mount == base / "a");
        REQUIRE(plan->images().at(1).mount == base / "a" / "b");
        REQUIRE(destinations(*plan) ==
                D{base / "a", base / "a" / "b", base / "z"});
        REQUIRE(kinds(*plan) ==
                K{mount_kind::sqfs, mount_kind::sqfs, mount_kind::tmpfs});
    }

    // a mount point that is missing on the host is an error, unless it is
    // inside a --tmpfs
    REQUIRE(!plan_mounts(sqfs.string() + ":" + dir + "/z/new"));
    REQUIRE(plan_mounts(sqfs.string() + ":" + dir + "/z/new", {}, dir + "/z"));

    // a bind-mount source has to exist
    REQUIRE(!plan_mounts({}, dir + "/absent:" + dir + "/z"));

    // parse errors say which option they are from
    {
        auto plan = plan_mounts({}, {}, "relative:big");
        REQUIRE(!plan);
        REQUIRE_THAT(plan.error(), Catch::Matchers::ContainsSubstring(
                                       "failed to parse tmpfs"));
        plan = plan_mounts({}, dir + "/host", {});
        REQUIRE(!plan);
        REQUIRE_THAT(plan.error(), Catch::Matchers::ContainsSubstring(
                                       "failed to parse bind mounts"));
    }

    // nothing requested is an empty plan
    {
        auto plan = plan_mounts({});
        REQUIRE(plan);
        REQUIRE(plan->steps().empty());
    }

    // The size of a --tmpfs: none and 0 are the default size, and a tmpfs in
    // a plan never has a size that the kernel reads as "no limit".
    {
        using uenv::tmpfs_mount;
        const auto max = uenv::max_tmpfs_size;
        REQUIRE(max == 9223372036854775807ull);

        auto size_of = [&dir](const std::string& size) {
            auto plan = plan_mounts({}, {}, dir + "/z" + size);
            REQUIRE(plan);
            return entries_of<tmpfs_mount>(*plan).at(0).size;
        };
        REQUIRE(size_of("") == std::nullopt);
        REQUIRE(size_of(":0") == std::nullopt);
        REQUIRE(size_of(":1") == 1u);
        REQUIRE(size_of(":1048576") == 1048576u);
        REQUIRE(size_of(fmt::format(":{}", max)) == max);

        // larger than the maximum, up to the largest value that parses
        for (const std::uint64_t size : std::vector<std::uint64_t>{
                 max + 1, 18446744073709547520ull, 18446744073709551615ull}) {
            auto plan = plan_mounts({}, {}, fmt::format("{}/z:{}", dir, size));
            REQUIRE(!plan);
            REQUIRE(plan.error() ==
                    fmt::format("invalid --tmpfs size {} for {}/z: the "
                                "maximum is {}",
                                size, dir, max));
        }
        // 0 in one entry does not change another
        auto plan = plan_mounts({}, {}, dir + "/a:0," + dir + "/z:4096");
        REQUIRE(plan);
        REQUIRE(tmpfs_of_size(*plan, 4096) == base / "z");
        REQUIRE(entries_of<tmpfs_mount>(*plan).at(0).size == std::nullopt);
    }

    std::filesystem::remove_all(base);
}

TEST_CASE("mount_step::provider", "[mount]") {
    using uenv::bindmount_pair;
    using uenv::mount_kind;
    using uenv::mount_pair;
    using uenv::tmpfs_mount;

    // the kind of the provider of each step, in mount order
    auto providers = [](const uenv::mount_list& mounts,
                        const std::vector<bindmount_pair>& bind_mounts,
                        const std::vector<tmpfs_mount>& tmpfs) {
        auto plan =
            uenv::impl::plan_from_entries(entries(mounts, bind_mounts, tmpfs));
        REQUIRE(plan);
        std::vector<std::optional<mount_kind>> result;
        for (const auto& step : plan->steps()) {
            result.push_back(step.provider
                                 ? std::optional{uenv::kind_of(*step.provider)}
                                 : std::nullopt);
        }
        return result;
    };
    using P = std::vector<std::optional<mount_kind>>;

    // nothing nested: every mount point is on the host
    REQUIRE(providers({}, {{"/src", "/a"}}, {{"/b", std::nullopt}}) ==
            P{std::nullopt, std::nullopt});

    // a chain: tmpfs on the host, an image in the tmpfs, a bind-mount in the
    // image
    REQUIRE(providers({mount_pair{.sqfs = "/img.squashfs", .mount = "/t/s"}},
                      {{"/src", "/t/s/x"}}, {{"/t", std::nullopt}}) ==
            P{std::nullopt, mount_kind::tmpfs, mount_kind::sqfs});

    // the innermost provider wins: /t/s/x is in the image, not in the tmpfs
    REQUIRE(providers({mount_pair{.sqfs = "/img.squashfs", .mount = "/t/s"}},
                      {}, {{"/t", std::nullopt}, {"/t/s/x", std::nullopt}}) ==
            P{std::nullopt, mount_kind::tmpfs, mount_kind::sqfs});

    // a mount point in a bind-mount
    REQUIRE(providers({}, {{"/src", "/b"}}, {{"/b/inner", std::nullopt}}) ==
            P{std::nullopt, mount_kind::bind_mount});

    // an entry after a chain of nested ones: /a/d is in the tmpfs on /a,
    // not in the image or the bind-mount that come before it in the order,
    // and /a-b and /e are on the host
    REQUIRE(providers({mount_pair{.sqfs = "/img.squashfs", .mount = "/a/b"}},
                      {{"/src", "/a/b/c"}, {"/src", "/a-b"}, {"/src", "/e"}},
                      {{"/a", std::nullopt}, {"/a/d", std::nullopt}}) ==
            P{std::nullopt, mount_kind::tmpfs, mount_kind::sqfs,
              mount_kind::tmpfs, std::nullopt, std::nullopt});

    // a sibling with a shared string prefix is not a provider
    REQUIRE(providers({}, {{"/src", "/data2"}}, {{"/data", std::nullopt}}) ==
            P{std::nullopt, std::nullopt});

    // a bind source inside an image does not change the order or the
    // providers: /b and the tmpfs inside it, then /z and the image inside it
    REQUIRE(providers({mount_pair{.sqfs = "/img.squashfs", .mount = "/z/s"}},
                      {{"/z/s/env", "/b"}},
                      {{"/z", std::nullopt}, {"/b/inner", std::nullopt}}) ==
            P{std::nullopt, mount_kind::bind_mount, std::nullopt,
              mount_kind::tmpfs});
}

TEST_CASE("check_mount_points", "[mount]") {
    using uenv::bindmount_pair;
    using uenv::mount_pair;
    using uenv::tmpfs_mount;

    auto base =
        std::filesystem::weakly_canonical(util::make_temp_dir().value());
    std::filesystem::create_directories(base / "exists");
    const auto exists = base / "exists";
    const auto missing = base / "missing";
    // a bind-mount source that exists, with the mount point that the first
    // test below puts inside a bind of it onto `base`
    const auto src = base / "src";
    std::filesystem::create_directories(src / "exists");

    // mount points that exist on the host
    REQUIRE(check_mount_points(
        {mount_pair{.sqfs = "/img.squashfs", .mount = exists}}, {{src, base}},
        {}));
    REQUIRE(check_mount_points({}, {{src, exists}}, {{base, std::nullopt}}));

    // a duplicate destination is reported before any path is checked
    {
        auto r = check_mount_points(
            {mount_pair{.sqfs = "/img.squashfs", .mount = missing}},
            {{missing, missing}}, {});
        REQUIRE(!r);
        REQUIRE(r.error() ==
                fmt::format("the destination {} is used by more than one "
                            "--sqfs/--bind-mount/--tmpfs",
                            missing.string()));
    }

    // a mount point missing on the host is an error, whatever kind of mount
    // it is for
    {
        auto r = check_mount_points({}, {}, {{missing, std::nullopt}});
        REQUIRE(!r);
        REQUIRE(r.error() == fmt::format("the mount point {} does not exist",
                                         missing.string()));
        REQUIRE(!check_mount_points({}, {{src, missing}}, {}));
        REQUIRE(!check_mount_points(
            {mount_pair{.sqfs = "/img.squashfs", .mount = missing}}, {}, {}));
        // also one several levels deep, or under a file
        REQUIRE(!check_mount_points({}, {},
                                    {{missing / "new/deeper", std::nullopt}}));
        std::ofstream(base / "file").close();
        REQUIRE(
            !check_mount_points({}, {}, {{base / "file/new", std::nullopt}}));
    }

    // a missing mount point inside a --tmpfs or --sqfs is provided by that
    // mount, and is not checked on the host
    {
        const std::vector<tmpfs_mount> tmpfs = {{exists, std::nullopt}};
        REQUIRE(check_mount_points({}, {{src, exists / "new"}}, tmpfs));
        REQUIRE(check_mount_points(
            {mount_pair{.sqfs = "/img.squashfs", .mount = exists / "new"}}, {},
            tmpfs));
        REQUIRE(check_mount_points(
            {}, {}, {{exists, std::nullopt}, {exists / "new", std::nullopt}}));
        REQUIRE(check_mount_points(
            {}, {{src, exists / "new/x"}},
            {{exists, std::nullopt}, {exists / "new", std::nullopt}}));
    }
    {
        const uenv::mount_list mounts = {
            mount_pair{.sqfs = "/img.squashfs", .mount = exists}};
        REQUIRE(check_mount_points(mounts, {},
                                   {{exists / "in-image", std::nullopt}}));
    }

    // a mount point inside a --bind-mount is the path below its source on
    // the host, so it is checked, and never created
    {
        std::filesystem::remove_all(src / "in-source");
        auto r = check_mount_points({}, {{src, exists}},
                                    {{exists / "in-source", std::nullopt}});
        REQUIRE(!r);
        REQUIRE(r.error() ==
                fmt::format("the mount point {} is inside "
                            "the --bind-mount {}:{}, where {} does not exist",
                            (exists / "in-source").string(), src.string(),
                            exists.string(), (src / "in-source").string()));
        // the reason is the one check_dir gives, not always "does not exist"
        std::ofstream(src / "in-source").close();
        r = check_mount_points({}, {{src, exists}},
                               {{exists / "in-source", std::nullopt}});
        REQUIRE(!r);
        REQUIRE(r.error() ==
                fmt::format("the mount point {} is inside the --bind-mount "
                            "{}:{}, where {} is not a directory",
                            (exists / "in-source").string(), src.string(),
                            exists.string(), (src / "in-source").string()));
        std::filesystem::remove(src / "in-source");
        std::filesystem::create_directories(src / "in-source");
        REQUIRE(check_mount_points({}, {{src, exists}},
                                   {{exists / "in-source", std::nullopt}}));
        // only the innermost provider counts: a --tmpfs inside the bind
        // provides what is below it
        REQUIRE(check_mount_points(
            {mount_pair{.sqfs = "/img.squashfs",
                        .mount = exists / "in-source/new"}},
            {{src, exists}}, {{exists / "in-source", std::nullopt}}));
        // and the provider is the bind, not the host path it covers
        std::filesystem::create_directories(exists / "host-only");
        REQUIRE(!check_mount_points({}, {{src, exists}},
                                    {{exists / "host-only", std::nullopt}}));
        std::filesystem::remove_all(src / "in-source");
    }

    // but the provider itself has to exist
    REQUIRE(!check_mount_points({}, {{src, missing / "new"}},
                                {{missing, std::nullopt}}));

    // a bind-mount source on the host must be an existing directory
    {
        auto r = check_mount_points({}, {{missing, exists}}, {});
        REQUIRE(!r);
        REQUIRE(r.error() ==
                fmt::format("the bind-mount source {} does not exist",
                            missing.string()));
        std::ofstream(base / "src-file").close();
        REQUIRE(!check_mount_points({}, {{base / "src-file", exists}}, {}));
        // inside another destination: still the host's directory, checked
        REQUIRE(!check_mount_points(
            {mount_pair{.sqfs = "/img.squashfs", .mount = exists}},
            {{exists / "in-image", src}}, {}));
        REQUIRE(!check_mount_points({}, {{exists / "in-tmpfs", src}},
                                    {{exists, std::nullopt}}));
        std::filesystem::create_directories(exists / "on-host");
        REQUIRE(check_mount_points(
            {mount_pair{.sqfs = "/img.squashfs", .mount = exists}},
            {{exists / "on-host", src}}, {}));
        REQUIRE(check_mount_points({}, {{exists / "on-host", src}},
                                   {{exists, std::nullopt}}));
        // inside its own destination: the host path, checked
        REQUIRE(!check_mount_points({}, {{exists / "missing", exists}}, {}));
    }

    std::filesystem::remove_all(base);
}

TEST_CASE("validate_mounts error messages", "[mount]") {
    namespace fs = std::filesystem;

    auto root = util::make_temp_dir().value();
    auto sqfs = root / "image.squashfs";
    std::ofstream{sqfs} << "hsqsx";
    auto mount = util::make_temp_dir().value();

    auto validate = [&sqfs](const fs::path& m) {
        return plan_mounts(fmt::format("{}:{}", sqfs, m));
    };

    // fs::status sets its error code for a path that does not exist: that
    // must be reported as a missing path, not as a path that can't be examined
    SECTION("missing mount point") {
        auto result = validate(mount / "missing");
        REQUIRE(!result);
        REQUIRE_THAT(result.error(),
                     Catch::Matchers::ContainsSubstring("does not exist"));
        REQUIRE_THAT(result.error(),
                     !Catch::Matchers::ContainsSubstring("unable to access"));
    }

    SECTION("mount point is a file") {
        auto result = validate(sqfs);
        REQUIRE(!result);
        REQUIRE_THAT(result.error(),
                     Catch::Matchers::ContainsSubstring("is not a directory"));
    }

    // a mount point that can't be examined must be an error, not an
    // exception, and the error must give the reason. (It is caught when the
    // path is resolved, before the mount point is examined. A path
    // component longer than NAME_MAX can't be used here: the parser of the
    // mount list rejects it before the file system is touched.)
    SECTION("mount point that can't be examined") {
        if (geteuid() == 0) {
            SKIP("root ignores file permissions");
        }
        const auto locked = mount / "locked";
        fs::create_directories(locked / "mnt");
        fs::permissions(locked, fs::perms::none);
        auto restore = util::defer(
            [&locked]() { fs::permissions(locked, fs::perms::owner_all); });

        std::optional<decltype(validate(mount))> result;
        REQUIRE_NOTHROW(result = validate(locked / "mnt"));
        REQUIRE(!*result);
        REQUIRE_THAT((*result).error(),
                     Catch::Matchers::ContainsSubstring("Permission denied"));
    }
}
