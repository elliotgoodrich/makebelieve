// SPDX-License-Identifier: MIT
#include "builddirectorytree.hpp"

#include "buildcache.hpp"
#include "buildcoordinator.hpp"
#include "buildmode.hpp"
#include "buildpermits.hpp"
#include "buildprocesstracker.hpp"
#include "buildqueue.hpp"
#include "directorytreeutil.hpp"
#include "filesystemutil.hpp"
#include "inmemorydirectorytree.hpp"
#include "iocontext.hpp"
#include "realdirectorytree.hpp"
#include "shellrunner.hpp"
#include "testsupport.hpp"
#include "testsupportutil.hpp"
#include "tracer.hpp"

#include <gtest/gtest.h>
#include <exec/single_thread_context.hpp>
#include <exec/static_thread_pool.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <ios>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace makebelieve;

// The tests here care about an output's bytes, not its traced inputs, so wrap a
// plain string as a successful BuildResult carrying no inputs.
BuildResult built(std::string bytes) {
  return BuildOutput{.content = std::move(bytes), .inputs = {}};
}

// Adds to @a named every path @a diff names, once each and in order.
void append_named(std::vector<Path>& named, const DirectoryTreeDiff& diff) {
  std::set<Path> paths(diff.changed_paths.begin(), diff.changed_paths.end());
  paths.insert(diff.changed_listings.begin(), diff.changed_listings.end());
  paths.insert(diff.changed_subtrees.begin(), diff.changed_subtrees.end());
  named.insert(named.end(), paths.begin(), paths.end());
}

// A runner that produces fixed bytes for any command, so the tree's behaviour
// can be tested without a shell.
CommandRunner returning(std::string output) {
  return [output = std::move(output)](Command /*command*/) {
    return TestSupportUtil::finished(built(output));
  };
}

// A runner that reports a fixed set of traced @a inputs alongside its output,
// and whose output ("build N") reflects how many times it has run, so a rebuild
// is observable. @a runs is bumped on every invocation.
CommandRunner counting_with_inputs(int& runs, std::vector<Input> inputs) {
  return [&runs, inputs = std::move(inputs)](Command /*command*/) {
    ++runs;
    return TestSupportUtil::finished(BuildOutput{
        .content = "build " + std::to_string(runs), .inputs = inputs});
  };
}

// As counting_with_inputs, but leaving what it builds ("build N") in a file
// of its own in @a directory, as a real runner does, rather than giving bytes.
CommandRunner counting_into_files(int& runs,
                                  std::filesystem::path directory,
                                  std::vector<Input> inputs) {
  return [&runs, directory = std::move(directory),
          inputs = std::move(inputs)](Command /*command*/) {
    ++runs;
    const std::filesystem::path file =
        directory / ("build-" + std::to_string(runs) + ".out");
    std::ofstream(file, std::ios::binary) << "build " << runs;
    return TestSupportUtil::finished(
        BuildOutput{.content = file, .inputs = inputs});
  };
}

// The entries in @a directory.
std::vector<std::filesystem::path> entries_of(
    const std::filesystem::path& directory) {
  std::vector<std::filesystem::path> entries;
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    entries.push_back(entry.path().filename());
  }
  std::ranges::sort(entries);
  return entries;
}

class BuildDirectoryTreeTest : public ::testing::Test {
 protected:
  InMemoryDirectoryTree source;

  // What the tests driving real commands run them with, and what a real source
  // is watched through. Declared before (and so outliving) every tree a test
  // makes.
  exec::static_thread_pool pool{2};
  IoContext io;

  // A real, throwaway directory for the tests that drive real commands.
  std::filesystem::path work =
      std::filesystem::temp_directory_path() /
      ("makebelieve-test-" +
       std::string(
           ::testing::UnitTest::GetInstance()->current_test_info()->name()));

  // Where the tests driving real commands build into, beside `work`.
  std::filesystem::path scratch = work.string() + "-scratch";

  // Runs real commands in `work`, as if the outputs were mounted beside it.
  [[nodiscard]] auto shell() {
    return ShellRunner(work, work.string() + "-mnt", scratch,
                       scratch / "directories", io, BuildProcessTracker::none(),
                       pool.get_scheduler());
  }

  void SetUp() override {
    std::error_code ec;
    std::filesystem::remove_all(work, ec);
    std::filesystem::remove_all(scratch, ec);
    std::filesystem::create_directories(work);
    std::filesystem::create_directories(scratch);
  }

  void TearDown() override {
    std::error_code ec;
    std::filesystem::remove_all(work, ec);
    std::filesystem::remove_all(scratch, ec);
  }

  void write_manifest(std::string_view text) {
    source.write_file("build.makebelieve", text);
  }

  void write_input(std::string_view name, std::string_view content) {
    std::ofstream stream(work / name, std::ios::binary);
    stream << content;
  }

  static std::size_t output_size(const BuildDirectoryTree& tree,
                                 const Path& path) {
    const auto info = tree.status_sync(path);
    EXPECT_TRUE(info.has_value());
    return std::get<FileInfo>(*info).size;
  }

  // Opens (which builds) then reads a whole output.
  static std::string read_output(const BuildDirectoryTree& tree,
                                 const Path& path) {
    const std::expected<std::string, std::error_code> bytes =
        DirectoryTreeUtil::wait_read(DirectoryTreeUtil::read_whole(tree, path));
    EXPECT_TRUE(bytes.has_value());
    return bytes.value_or(std::string{});
  }
};

// A tracer installed to `g_tracer` for as long as the fixture's threads run.
struct InstalledTracer {
  Tracer tracer;
  TracerInstallation installed{tracer};
};

// As `BuildDirectoryTreeTest`, recording to `tracer`. A base installs it so
// that it is installed before the fixture's threads start and is uninstalled
// only after they have finished, as `g_tracer` requires.
class BuildDirectoryTreeTracingTest : protected InstalledTracer,
                                      public BuildDirectoryTreeTest {};

// Most likely started in the wrong directory, so it says so rather than serve
// nothing.
TEST_F(BuildDirectoryTreeTest, NoManifestAtStartupThrows) {
  int runs = 0;
  try {
    const BuildDirectoryTree tree(source, [&runs](Command) {
      ++runs;
      return TestSupportUtil::finished(built(std::string{}));
    });
    ADD_FAILURE() << "a tree was made without a manifest";
  } catch (const std::runtime_error& error) {
    EXPECT_TRUE(
        std::string_view(error.what())
            .starts_with("no build.makebelieve in the source directory"))
        << error.what();
  }
  EXPECT_EQ(runs, 0);
}

// A manifest by another name is the one read, and the one whose edits apply.
TEST_F(BuildDirectoryTreeTest, ReadsTheManifestItIsGiven) {
  write_manifest("@/default.txt = run anything %out\n");
  source.write_file("other.makebelieve", "@/before.txt = run anything %out\n");
  const BuildDirectoryTree tree(
      source,
      [](Command) { return TestSupportUtil::finished(built(std::string{})); },
      {}, nullptr, {}, BuildMode::predicted,
      BuildDirectoryTree::k_default_unread_timeout, "other.makebelieve");
  EXPECT_TRUE(DirectoryTreeUtil::status(tree, "before.txt").has_value());
  EXPECT_FALSE(DirectoryTreeUtil::status(tree, "default.txt").has_value());

  source.write_file("other.makebelieve", "@/after.txt = run anything %out\n");
  EXPECT_TRUE(DirectoryTreeUtil::status(tree, "after.txt").has_value());
  EXPECT_FALSE(DirectoryTreeUtil::status(tree, "before.txt").has_value());
}

// Only open() builds; until then an output reports size 1.
TEST_F(BuildDirectoryTreeTest, OnlyOpenBuilds) {
  write_manifest("@/output.txt = run anything %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, [&runs](Command) {
    ++runs;
    return TestSupportUtil::finished(built("built"));
  });

  const auto root = tree.ls_sync("");
  ASSERT_TRUE(root.has_value());
  ASSERT_EQ(root->size(), 1U);
  EXPECT_EQ((*root)[0].path, "output.txt");
  EXPECT_EQ(output_size(tree, "output.txt"), 1U);
  EXPECT_EQ(runs, 0);

  const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
      opened = makebelieve::DirectoryTreeUtil::open(tree, "output.txt");
  ASSERT_TRUE(opened.has_value());
  EXPECT_EQ((*opened)->stat().value().size, 5U);
  EXPECT_EQ(DirectoryTreeUtil::wait_read((*opened)->read(0, 5)).value(),
            "built");
  EXPECT_EQ(runs, 1);
}

TEST_F(BuildDirectoryTreeTest, OpenOfAnythingButAnOutputIsNotABuild) {
  write_manifest("@/out/file.txt = run anything %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));

  EXPECT_EQ(makebelieve::DirectoryTreeUtil::open(tree, "out").error(),
            std::errc::is_a_directory);
  EXPECT_EQ(makebelieve::DirectoryTreeUtil::open(tree, "missing.txt").error(),
            std::errc::no_such_file_or_directory);
  EXPECT_EQ(runs, 0);
}

TEST_F(BuildDirectoryTreeTest, ReadHandsTheRawCommandToTheRunner) {
  write_manifest("@/output.txt = run cp input.txt %out\n");

  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, [&commands](Command command) {
    commands.push_back(std::move(command.text));
    return TestSupportUtil::finished(built("result"));
  });

  EXPECT_EQ(read_output(tree, "output.txt"), "result");
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0], "cp input.txt %out");  // %out is the runner's concern
}

// A `copy` rule reaches the runner as an action and the path it names, with
// no shell command anywhere in sight.
TEST_F(BuildDirectoryTreeTest, ReadHandsACopysSourceToTheRunner) {
  write_manifest("@/output.txt = copy src/input.txt\n");

  std::vector<Command> commands;
  const BuildDirectoryTree tree(source, [&commands](Command command) {
    commands.push_back(std::move(command));
    return TestSupportUtil::finished(built("result"));
  });

  EXPECT_EQ(read_output(tree, "output.txt"), "result");
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0].action, Manifest::Action::Copy);
  EXPECT_EQ(commands[0].text, "src/input.txt");
}

// A copy of another output never reaches the runner: the tree builds that
// output as an open would and takes its bytes.
TEST_F(BuildDirectoryTreeTest, CopiesAnotherOutputWithoutTheRunner) {
  write_manifest(
      "@/copy.txt = copy @/out/original.txt\n"
      "@/out/original.txt = run build %out\n");

  std::vector<Command> commands;
  const BuildDirectoryTree tree(source, [&commands](Command command) {
    commands.push_back(std::move(command));
    return TestSupportUtil::finished(built("original"));
  });

  EXPECT_EQ(read_output(tree, "copy.txt"), "original");
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0].output, Path("out") / "original.txt");

  // The original was built on the way, so reading it builds nothing more.
  EXPECT_EQ(read_output(tree, "out/original.txt"), "original");
  EXPECT_EQ(commands.size(), 1U);
}

// The copy fails, with its error, when the output it copies does.
TEST_F(BuildDirectoryTreeTest, ACopyOfAFailingOutputFails) {
  write_manifest(
      "@/copy.txt = copy @/original.txt\n"
      "@/original.txt = run build %out\n");

  const std::error_code failure = exit_status_error(3);
  const BuildDirectoryTree tree(source, [&failure](Command) {
    return TestSupportUtil::finished(std::unexpected(failure));
  });

  const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
      opened = makebelieve::DirectoryTreeUtil::open(tree, "copy.txt");
  ASSERT_FALSE(opened.has_value());
  EXPECT_EQ(opened.error(), failure);
}

// Outputs copying each other would wait on each other forever; the cycle is
// caught instead.
TEST_F(BuildDirectoryTreeTest, OutputsCopyingEachOtherFailAsACycle) {
  write_manifest("@/a.txt = copy @/b.txt\n@/b.txt = copy @/a.txt\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));

  const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
      opened = makebelieve::DirectoryTreeUtil::open(tree, "a.txt");
  ASSERT_FALSE(opened.has_value());
  EXPECT_EQ(opened.error(), std::errc::resource_deadlock_would_occur);
  EXPECT_EQ(runs, 0);
}

// A copy of an output is out of date whenever that output is, so a change to
// the original's input rebuilds both, the original first.
TEST_F(BuildDirectoryTreeTest, RebuildsACopyWhenTheOutputItCopiesChanges) {
  source.write_file("input.txt", "v1");
  write_manifest(
      "@/copy.txt = copy @/original.txt\n"
      "@/original.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}));

  EXPECT_EQ(read_output(tree, "copy.txt"), "build 1");

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(read_output(tree, "copy.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// An output that read another (an `@/` input) is out of date whenever that one
// is, however far down the change started.
TEST_F(BuildDirectoryTreeTest,
       AChangeReachesEveryOutputReadingThroughTheMount) {
  source.write_file("input.txt", "v1");
  write_manifest(
      "@/first.txt = run first %out\n"
      "@/second.txt = run second %out\n"
      "@/third.txt = copy @/second.txt\n");

  std::map<std::string, int> runs;
  const BuildDirectoryTree tree(source, [&runs](Command command) {
    const int run = ++runs[command.text];
    std::vector<Input> inputs;
    if (command.text == "first %out") {
      inputs = {"input.txt"};
    } else {
      inputs = {Path("@") / "first.txt"};
    }
    return TestSupportUtil::finished(
        BuildOutput{.content = command.text + " " + std::to_string(run),
                    .inputs = std::move(inputs)});
  });

  // The runner only claims to read first.txt, so build it here.
  EXPECT_EQ(read_output(tree, "first.txt"), "first %out 1");
  EXPECT_EQ(read_output(tree, "second.txt"), "second %out 1");
  EXPECT_EQ(read_output(tree, "third.txt"), "second %out 1");

  // Every one of them was opened, so each is rebuilt eagerly, in order.
  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs["second %out"], 2);
  EXPECT_EQ(read_output(tree, "third.txt"), "second %out 2");
  EXPECT_EQ(runs["second %out"], 2);
}

// Removing an output that another read makes the reader out of date, since
// what it read is gone.
TEST_F(BuildDirectoryTreeTest, RemovingAnOutputRebuildsWhatReadIt) {
  write_manifest(
      "@/first.txt = run first %out\n"
      "@/second.txt = run second %out\n");

  int second_runs = 0;
  const BuildDirectoryTree tree(source, [&second_runs](Command command) {
    if (command.text == "first %out") {
      return TestSupportUtil::finished(built("first"));
    }
    ++second_runs;
    return TestSupportUtil::finished(BuildOutput{
        .content = std::string("second"), .inputs = {Path("@") / "first.txt"}});
  });

  EXPECT_EQ(read_output(tree, "second.txt"), "second");
  write_manifest("@/second.txt = run second %out\n");
  EXPECT_EQ(second_runs, 2);
}

// A command also names the output it is building, so a runner can give the
// scratch file it hands to `%out` the same name.
TEST_F(BuildDirectoryTreeTest, ReadHandsTheOutputBeingBuiltToTheRunner) {
  write_manifest("@/out/report.pdf = run build %out\n");

  std::vector<Command> commands;
  const BuildDirectoryTree tree(source, [&commands](Command command) {
    commands.push_back(std::move(command));
    return TestSupportUtil::finished(built("result"));
  });

  EXPECT_EQ(read_output(tree, "out/report.pdf"), "result");
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0].output, Path("out/report.pdf"));
}

TEST_F(BuildDirectoryTreeTest, BuildsLazilyAndOncePerOutputOnSuccess) {
  write_manifest("@/output.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, [&runs](Command) {
    ++runs;
    return TestSupportUtil::finished(built("hello world"));
  });

  EXPECT_EQ(runs, 0);
  EXPECT_EQ(read_output(tree, "output.txt"), "hello world");
  EXPECT_EQ(output_size(tree, "output.txt"), 11U);
  EXPECT_EQ(runs, 1);
  EXPECT_EQ(read_output(tree, "output.txt"), "hello world");
  EXPECT_EQ(runs, 1);  // not rebuilt
}

TEST_F(BuildDirectoryTreeTest, RetriesAfterAFailedBuild) {
  write_manifest("@/output.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, [&runs](Command) {
    ++runs;
    if (runs == 1) {
      return TestSupportUtil::finished(
          std::unexpected(std::make_error_code(std::errc::io_error)));
    } else {
      return TestSupportUtil::finished(built("recovered"));
    }
  });

  // The failed first build fails the open...
  const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
      failed = makebelieve::DirectoryTreeUtil::open(tree, "output.txt");
  ASSERT_FALSE(failed.has_value());
  EXPECT_EQ(failed.error(), std::errc::io_error);
  EXPECT_EQ(runs, 1);
  EXPECT_EQ(output_size(tree, "output.txt"), 1U);

  // ...so a later open tries again, and this time it sticks.
  EXPECT_EQ(read_output(tree, "output.txt"), "recovered");
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(read_output(tree, "output.txt"), "recovered");
  EXPECT_EQ(runs, 2);
}

TEST_F(BuildDirectoryTreeTest, OnlyGeneratedOutputsAreVisible) {
  // The source files - the manifest included - are not part of the output
  // namespace; only the declared `@/` outputs are.
  source.write_file("input.txt", "some input");
  write_manifest("@/output.txt = run build %out\n");

  const BuildDirectoryTree tree(source, returning("built"));

  const auto root = tree.ls_sync("");
  ASSERT_TRUE(root.has_value());
  ASSERT_EQ(root->size(), 1U);
  EXPECT_EQ((*root)[0].path, "output.txt");
  EXPECT_FALSE(tree.status_sync("input.txt").has_value());
  EXPECT_FALSE(tree.status_sync("build.makebelieve").has_value());
}

TEST_F(BuildDirectoryTreeTest, CreatesParentDirectoriesForNestedOutputs) {
  write_manifest("@/out/deep/file.txt = run build %out\n");

  const BuildDirectoryTree tree(source, returning("nested"));

  const auto out = tree.status_sync("out");
  ASSERT_TRUE(out.has_value());
  EXPECT_TRUE(std::holds_alternative<DirectoryInfo>(*out));
  EXPECT_EQ(read_output(tree, "out/deep/file.txt"), "nested");
}

// A runner may return any sender that fits, without naming BuildSender.
TEST_F(BuildDirectoryTreeTest, RunnerCanReturnAnyFittingSender) {
  write_manifest("@/output.txt = run build %out\n");

  const BuildDirectoryTree tree(source, [](Command) {
    return stdexec::just(std::string("generic")) | stdexec::then(built);
  });

  EXPECT_EQ(read_output(tree, "output.txt"), "generic");
}

// A runner that throws, or a build that completes with an exception, fails the
// build rather than wedging the open waiting on it.
TEST_F(BuildDirectoryTreeTest, ARunnerOrBuildThatThrowsFailsTheBuild) {
  write_manifest(
      "@/thrown.txt = run build %out\n@/raised.txt = run build %out\n");

  const BuildDirectoryTree tree(source, [](Command command) -> BuildSender {
    if (command.output == "thrown.txt") {
      throw std::system_error(
          std::make_error_code(std::errc::permission_denied));
    }
    return stdexec::just() | stdexec::then([]() -> BuildResult {
             throw std::system_error(
                 std::make_error_code(std::errc::bad_message));
           });
  });

  EXPECT_EQ(makebelieve::DirectoryTreeUtil::open(tree, "thrown.txt").error(),
            std::errc::permission_denied);
  EXPECT_EQ(makebelieve::DirectoryTreeUtil::open(tree, "raised.txt").error(),
            std::errc::bad_message);
}

// open() waits for the build to report back; status() does not.
TEST_F(BuildDirectoryTreeTest, OpenBlocksUntilTheBuildReportsBack) {
  write_manifest("@/output.txt = run build %out\n");

  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());

  std::atomic<bool> returned = false;
  std::string content;
  std::thread reader([&] {
    content = read_output(tree, "output.txt");
    returned = true;
  });

  ASSERT_TRUE(builds.wait_for_runs(1));
  // Its build is still pending.
  EXPECT_FALSE(returned);
  EXPECT_EQ(output_size(tree, "output.txt"), 1U);

  builds.complete(built("done later"));
  reader.join();
  EXPECT_EQ(content, "done later");
  EXPECT_EQ(output_size(tree, "output.txt"), 10U);
  EXPECT_EQ(builds.runs(), 1);
}

// Two opens of one unbuilt output share one build.
TEST_F(BuildDirectoryTreeTest, ConcurrentOpensShareOneBuild) {
  write_manifest("@/output.txt = run build %out\n");

  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());

  std::string first;
  std::string second;
  std::thread first_reader([&] { first = read_output(tree, "output.txt"); });
  ASSERT_TRUE(builds.wait_for_runs(1));
  std::thread second_reader([&] { second = read_output(tree, "output.txt"); });

  builds.complete(built("shared"));
  first_reader.join();
  second_reader.join();
  EXPECT_EQ(first, "shared");
  EXPECT_EQ(second, "shared");
  EXPECT_EQ(builds.runs(), 1);
}

// Destroying the tree stops the builds under way and waits for them, rather
// than leaving them to complete into a tree that is gone.
TEST_F(BuildDirectoryTreeTest, DestructionStopsBuildsUnderWay) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");

  const DeferredRunner builds;
  {
    const BuildDirectoryTree tree(source, builds.runner());
    std::thread first(
        [&] { EXPECT_EQ(read_output(tree, "output.txt"), "v1"); });
    ASSERT_TRUE(builds.wait_for_runs(1));
    builds.complete(
        BuildOutput{.content = std::string("v1"), .inputs = {"input.txt"}});
    first.join();

    // An unasked rebuild, left in flight.
    source.write_file("input.txt", "v2");
    ASSERT_TRUE(builds.wait_for_runs(2));
    EXPECT_EQ(builds.stopped(), 0);
  }

  EXPECT_EQ(builds.stopped(), 1);
}

// ---------------------------------------------------------------------------
// Holding lookups beneath a directory until an output is built.
// ---------------------------------------------------------------------------

// A look on behalf of somebody, as through the mount, who is not one of our
// builds.
const OpenContext k_somebody{.requester_pid = 99};

// A generated manifest, whose directory of outputs holds every look there until
// it is built.
constexpr std::string_view k_holding =
    "@/gen.txt = run gen %out\n@/sub/ = import @/gen.txt\n";

// What it builds: the one rule of `@/sub/a.txt`.
constexpr std::string_view k_held_rule = "@/a.txt = run a %out\n";

TEST_F(BuildDirectoryTreeTest, MountMissIsRetainedOnlyWhenABuildCanProvideIt) {
  write_manifest("@/gen.txt = run gen %out\n@/sub/a.txt = run a %out\n");
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());
  const PathString name =
      FileSystemUtil::path_from_utf8("unseen-from-mount-" +
                                     std::to_string(Path::component_count()))
          .native();
  for (const Path parent : {"sub", "out"}) {
    const PathString full = parent.native(name);
    ASSERT_FALSE(Path::find(full));
    EXPECT_FALSE(tree.lookup(parent, name, k_somebody));
    EXPECT_FALSE(tree.lookup({}, full, k_somebody));
    EXPECT_FALSE(Path::find(full));
  }

  // In a generated manifest's directory of outputs, and in a directory output.
  write_manifest(std::string(k_holding) + "@/out/** = run tsc %out\n");
  for (const Path parent : {"sub", "out"}) {
    const std::optional<Path> held =
        tree.lookup({}, parent.native(name), k_somebody);
    ASSERT_TRUE(held);
    EXPECT_EQ(*held, parent / name);
    EXPECT_EQ(tree.lookup(parent, name, k_somebody), held);
  }
}

// A look in a generated manifest's directory of outputs waits for the manifest,
// building it once for all of them, then answers with what is there; one
// anywhere else - at the directory itself, say - and nobody's look, do not.
TEST_F(BuildDirectoryTreeTest, HeldLooksWaitForTheOutputToBeBuilt) {
  write_manifest(k_holding);
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());

  EXPECT_TRUE(
      TestSupportUtil::completes_at_once(tree.status("gen.txt", k_somebody)));
  EXPECT_TRUE(TestSupportUtil::completes_at_once(tree.ls("", k_somebody)));
  EXPECT_TRUE(
      TestSupportUtil::completes_at_once(tree.status("sub", k_somebody)));
  EXPECT_TRUE(TestSupportUtil::completes_at_once(tree.status("sub/a.txt")));
  EXPECT_TRUE(TestSupportUtil::completes_at_once(tree.ls("sub")));
  EXPECT_EQ(builds.runs(), 0);

  auto looked = std::async(std::launch::async, [&] {
    return TestSupportUtil::await_look(tree.status("sub/a.txt", k_somebody));
  });
  ASSERT_TRUE(builds.wait_for_runs(1));
  auto listed = std::async(std::launch::async, [&] {
    return TestSupportUtil::await_look(tree.ls("sub", k_somebody));
  });
  EXPECT_EQ(looked.wait_for(std::chrono::milliseconds(50)),
            std::future_status::timeout);
  EXPECT_EQ(listed.wait_for(std::chrono::milliseconds(0)),
            std::future_status::timeout);
  builds.complete(built(std::string(k_held_rule)));

  const auto status = looked.get();
  ASSERT_TRUE(status.has_value());
  ASSERT_TRUE(status->has_value());
  EXPECT_TRUE(std::holds_alternative<FileInfo>(**status));
  const auto listing = listed.get();
  ASSERT_TRUE(listing.has_value());
  ASSERT_TRUE(listing->has_value());
  ASSERT_EQ((*listing)->size(), 1U);
  EXPECT_EQ((**listing)[0].path, "sub/a.txt");
  EXPECT_EQ(builds.runs(), 1);
  EXPECT_EQ(read_output(tree, "gen.txt"), k_held_rule);
  // Up to date, so nothing to wait for.
  EXPECT_TRUE(
      TestSupportUtil::completes_at_once(tree.status("sub/a.txt", k_somebody)));
  EXPECT_TRUE(TestSupportUtil::completes_at_once(tree.ls("sub", k_somebody)));
}

// A look in a directory output waits for it, and fails as its build does; one
// at the directory itself, which is there already, does not wait.
TEST_F(BuildDirectoryTreeTest, HeldLooksFailAsTheOutputsBuildDoes) {
  write_manifest("@/out/** = run tsc %out\n");
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());
  EXPECT_TRUE(
      TestSupportUtil::completes_at_once(tree.status("out", k_somebody)));
  EXPECT_EQ(builds.runs(), 0);

  auto looked = std::async(std::launch::async, [&] {
    return TestSupportUtil::await_look(tree.status("out/a.txt", k_somebody));
  });
  ASSERT_TRUE(builds.wait_for_runs(1));
  auto listed = std::async(std::launch::async, [&] {
    return TestSupportUtil::await_look(tree.ls("out", k_somebody));
  });
  EXPECT_EQ(listed.wait_for(std::chrono::milliseconds(50)),
            std::future_status::timeout);
  builds.complete(std::unexpected(
      BuildFailure(std::make_error_code(std::errc::permission_denied))));
  const auto result = looked.get();
  ASSERT_TRUE(result.has_value());
  ASSERT_FALSE(result->has_value());
  EXPECT_EQ(result->error(), std::errc::permission_denied);
  const auto listing = listed.get();
  ASSERT_TRUE(listing.has_value());
  ASSERT_FALSE(listing->has_value());
  EXPECT_EQ(listing->error(), std::errc::permission_denied);
}

// An open in a generated manifest's directory of outputs waits for the
// manifest first, then builds its own output.
TEST_F(BuildDirectoryTreeTest, HeldOpensWaitForTheOutputThenBuildTheirOwn) {
  write_manifest(k_holding);
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());

  auto reader = std::async(std::launch::async,
                           [&] { return read_output(tree, "sub/a.txt"); });
  ASSERT_TRUE(builds.wait_for_runs(1));
  EXPECT_EQ(builds.runs(), 1);
  builds.complete(built(std::string(k_held_rule)));
  ASSERT_TRUE(builds.wait_for_runs(2));
  builds.complete(built("a"));
  EXPECT_EQ(reader.get(), "a");
  EXPECT_EQ(read_output(tree, "gen.txt"), k_held_rule);
}

// A held look stopped while it waits completes at once - stopped, or with
// `operation_canceled` as the coordinator has a stopped wait do - leaving the
// build to the tree.
TEST_F(BuildDirectoryTreeTest, AHeldLookCanBeStopped) {
  write_manifest(k_holding);
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());

  stdexec::inplace_stop_source stop;
  auto listed = std::async(std::launch::async, [&] {
    return TestSupportUtil::await_look(tree.ls("sub", k_somebody),
                                       stop.get_token());
  });
  ASSERT_TRUE(builds.wait_for_runs(1));
  stop.request_stop();
  ASSERT_EQ(listed.wait_for(std::chrono::seconds(10)),
            std::future_status::ready);
  const auto result = listed.get();
  if (result.has_value()) {
    ASSERT_FALSE(result->has_value());
    EXPECT_EQ(result->error(), std::errc::operation_canceled);
  }
}

// Once the rule or import that held them goes, looks wait for nothing.
TEST_F(BuildDirectoryTreeTest, RemovingWhatHeldThemLetsLooksThrough) {
  write_manifest(std::string(k_holding) + "@/out/** = run tsc %out\n");
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());
  write_manifest(
      "@/gen.txt = run gen %out\n@/sub/a.txt = run a %out\n"
      "@/out/a.txt = run a %out\n");
  for (const Path directory : {"sub", "out"}) {
    EXPECT_TRUE(TestSupportUtil::completes_at_once(
        tree.status(directory / "a.txt", k_somebody)));
    EXPECT_TRUE(
        TestSupportUtil::completes_at_once(tree.ls(directory, k_somebody)));
  }
  EXPECT_EQ(builds.runs(), 0);
}

// ---------------------------------------------------------------------------
// Rebuilding when a traced input changes.
// ---------------------------------------------------------------------------

// Once an output has been read, a change to one of the inputs its build traced
// rebuilds it unasked - the new content is in place before anyone reads again.
TEST_F(BuildDirectoryTreeTest, RebuildsAReadOutputWhenATracedInputChanges) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}));

  // The first read builds it lazily and records input.txt as a dependency.
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(runs, 1);

  // Changing that input rebuilds the output without a new read...
  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 2);

  // ...and the fresh content is already in place for the next read.
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  EXPECT_EQ(runs, 2);  // that read did not trigger yet another build
}

// The unasked rebuild's new content reaches the tree's own subscribers, so a
// downstream watcher learns the output changed.
TEST_F(BuildDirectoryTreeTest, AnUnaskedRebuildNotifiesSubscribers) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}));
  read_output(tree, "output.txt");  // build and materialise it

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });

  source.write_file("input.txt", "v2");  // rebuild -> notification

  EXPECT_EQ(runs, 2);
  ASSERT_EQ(changed.size(), 1U);
  EXPECT_EQ(changed[0], Path("output.txt"));
}

// A change to a file the output never read leaves it alone.
TEST_F(BuildDirectoryTreeTest, IgnoresChangesToUntrackedFiles) {
  source.write_file("input.txt", "v1");
  source.write_file("other.txt", "x");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(runs, 1);

  source.write_file("other.txt", "y");  // not a dependency of output.txt
  EXPECT_EQ(runs, 1);                   // so no rebuild
}

// A never-read output is not eagerly built: with nothing having read it, it has
// no recorded dependencies to react to, and stays lazy until first read.
TEST_F(BuildDirectoryTreeTest, DoesNotEagerlyBuildAnUnreadOutput) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}));

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 0);  // never read, so never built

  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");  // built on first read
  EXPECT_EQ(runs, 1);
}

// Predicting, an output whose rebuild nobody read in time is left stale -
// telling nobody, as its subscribers were told of that rebuild - until it is
// opened, after which it is rebuilt again.
TEST_F(BuildDirectoryTreeTest, PredictedStopsRebuildingAnOutputLeftUnread) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(
      source, counting_with_inputs(runs, {"input.txt"}), {}, nullptr, {},
      BuildMode::predicted, std::chrono::milliseconds(0));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 2);  // rebuilt unasked, which nobody reads

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });
  source.write_file("input.txt", "v3");
  EXPECT_EQ(runs, 2);
  EXPECT_TRUE(changed.empty());

  EXPECT_EQ(read_output(tree, "output.txt"), "build 3");
  source.write_file("input.txt", "v4");
  EXPECT_EQ(runs, 4);  // read again, so rebuilt unasked again
}

// Predicting, an output whose rebuilds are read goes on being rebuilt.
TEST_F(BuildDirectoryTreeTest, PredictedKeepsRebuildingAnOutputThatIsRead) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(
      source, counting_with_inputs(runs, {"input.txt"}), {}, nullptr, {},
      BuildMode::predicted, std::chrono::milliseconds(0));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  for (int i = 2; i <= 4; ++i) {
    source.write_file("input.txt", std::format("v{}", i));
    EXPECT_EQ(runs, i);
    EXPECT_EQ(read_output(tree, "output.txt"), std::format("build {}", i));
  }
}

// Predicting, the time a rebuild has to be read in starts at the first nobody
// read, and later ones do not restart it, so an output that changes faster
// than that, unread, still stops.
TEST_F(BuildDirectoryTreeTest, PredictedStopsAnOutputChangingUnread) {
  using namespace std::chrono_literals;
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}), {},
                                nullptr, {}, BuildMode::predicted, 1s);
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 2);
  std::this_thread::sleep_for(500ms);
  source.write_file("input.txt", "v3");
  EXPECT_EQ(runs, 3);  // still within the second
  std::this_thread::sleep_for(700ms);
  source.write_file("input.txt", "v4");
  EXPECT_EQ(runs, 3);  // a second since v2's build, though not since v3's
}

// Building only what is opened, a change to a read output's input marks it
// stale and tells its subscribers, but builds nothing until it is read again.
TEST_F(BuildDirectoryTreeTest, RequestedLeavesAStaleOutputUntilRead) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}), {},
                                nullptr, {}, BuildMode::requested);
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 1);
  ASSERT_EQ(changed.size(), 1U);
  EXPECT_EQ(changed[0], Path("output.txt"));

  // Told again, though it is already stale: nothing rebuilt it to tell them.
  source.write_file("input.txt", "v3");
  EXPECT_EQ(runs, 1);
  EXPECT_EQ(changed.size(), 2U);

  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// Building only what is opened, a stale output read by another is told of too,
// and neither is built until opened - then each only once.
TEST_F(BuildDirectoryTreeTest, RequestedLeavesWhatReadAStaleOutputUntilRead) {
  source.write_file("input.txt", "v1");
  write_manifest(
      "@/a.txt = run build input.txt %out\n"
      "@/b.txt = copy @/a.txt\n");

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}), {},
                                nullptr, {}, BuildMode::requested);
  EXPECT_EQ(read_output(tree, "b.txt"), "build 1");

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 1);
  std::ranges::sort(changed);
  EXPECT_EQ(changed, (std::vector<Path>{"a.txt", "b.txt"}));

  EXPECT_EQ(read_output(tree, "b.txt"), "build 2");
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(read_output(tree, "a.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// Building only what is opened, a change to what an output that was never
// opened read tells nobody, as nobody has seen it.
TEST_F(BuildDirectoryTreeTest, RequestedTellsNothingOfAnUnopenedOutput) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}), {},
                                nullptr, {}, BuildMode::requested);

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 0);
  EXPECT_TRUE(changed.empty());
}

// A change landing while an open waits on its output's build abandons that
// build, telling subscribers at once and giving the output a new mtime, and
// the open gets the build that replaced it - not content already out of date.
TEST_F(BuildDirectoryTreeTest, AChangeWhileAnOpenWaitsAbandonsItsBuild) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");

  exec::static_thread_pool threads(2);
  BuildCoordinator coordinator(unlimited_permits(), BuildProcessTracker::none(),
                               threads.get_scheduler());
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner(), coordinator);
  const auto result = [](std::string bytes) {
    return BuildOutput{.content = std::move(bytes), .inputs = {"input.txt"}};
  };

  std::thread first([&] { EXPECT_EQ(read_output(tree, "output.txt"), "v1"); });
  ASSERT_TRUE(builds.wait_for_runs(1));
  builds.complete(result("v1"));
  first.join();

  // A rebuild nobody waits on yet, which an open then joins.
  source.write_file("input.txt", "v2");
  ASSERT_TRUE(builds.wait_for_runs(2));
  std::atomic<bool> returned = false;
  std::thread second([&] {
    EXPECT_EQ(read_output(tree, "output.txt"), "v3");
    returned = true;
  });
  // Joined, so waited on.
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while (coordinator.stats().waits != 1 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_EQ(coordinator.stats().waits, 1U);

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });
  const auto before = std::get<FileInfo>(*tree.status_sync("output.txt")).mtime;

  source.write_file("input.txt", "v3");
  EXPECT_EQ(changed, (std::vector<Path>{"output.txt"}));
  EXPECT_NE(std::get<FileInfo>(*tree.status_sync("output.txt")).mtime, before);
  ASSERT_TRUE(builds.wait_for_runs(3));
  EXPECT_EQ(builds.stopped(), 1);
  EXPECT_FALSE(returned);

  builds.complete(result("v3"));
  second.join();
  EXPECT_EQ(builds.runs(), 3);
}

// An output changing faster than it builds still gets built: after a few
// builds in a row are abandoned, the next is let finish, and an open waiting
// on it gets what it built, though it is already out of date.
TEST_F(BuildDirectoryTreeTest, OnlyAFewBuildsInARowAreAbandoned) {
  source.write_file("input.txt", "0");
  write_manifest("@/output.txt = run build %out\n");

  exec::static_thread_pool threads(2);
  BuildCoordinator coordinator(unlimited_permits(), BuildProcessTracker::none(),
                               threads.get_scheduler());
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner(), coordinator, {},
                                nullptr, {}, BuildMode::requested);
  const auto result = [](std::string bytes) {
    return BuildOutput{.content = std::move(bytes), .inputs = {"input.txt"}};
  };

  std::thread first([&] { EXPECT_EQ(read_output(tree, "output.txt"), "0"); });
  ASSERT_TRUE(builds.wait_for_runs(1));
  builds.complete(result("0"));
  first.join();

  source.write_file("input.txt", "1");
  std::thread second([&] { EXPECT_EQ(read_output(tree, "output.txt"), "4"); });
  ASSERT_TRUE(builds.wait_for_runs(2));
  for (int i = 2; i <= 4; ++i) {
    source.write_file("input.txt", std::to_string(i));
    ASSERT_TRUE(builds.wait_for_runs(i + 1));
  }
  EXPECT_EQ(builds.stopped(), 3);

  // One too many: this build goes on. Completed only once the open waits on
  // it: one still to come back from the build abandoned before would find it
  // finished, the output out of date, and start another.
  using namespace std::chrono_literals;
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while (coordinator.stats().waits != 1 &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  ASSERT_EQ(coordinator.stats().waits, 1U);
  source.write_file("input.txt", "5");
  builds.complete(result("4"));
  second.join();
  EXPECT_EQ(builds.runs(), 5);
  EXPECT_EQ(builds.stopped(), 3);

  // Its output is out of date, so the next open builds it.
  std::thread third([&] { EXPECT_EQ(read_output(tree, "output.txt"), "5"); });
  ASSERT_TRUE(builds.wait_for_runs(6));
  builds.complete(result("5"));
  third.join();
}

// A rebuild replaces the tracked dependency set: an input the command stops
// reading no longer triggers rebuilds, and one it starts reading now does.
TEST_F(BuildDirectoryTreeTest, ARebuildRefreshesTheTrackedInputs) {
  source.write_file("a.txt", "1");
  source.write_file("b.txt", "1");
  write_manifest("@/output.txt = run build %out\n");

  int runs = 0;
  // The first build reads a.txt; every rebuild thereafter reads b.txt instead.
  const BuildDirectoryTree tree(source, [&runs](Command) {
    ++runs;
    std::vector<Input> inputs =
        runs == 1 ? std::vector<Input>{"a.txt"} : std::vector<Input>{"b.txt"};
    return TestSupportUtil::finished(
        BuildOutput{.content = "build " + std::to_string(runs),
                    .inputs = std::move(inputs)});
  });

  read_output(tree, "output.txt");  // runs=1, depends on a.txt
  EXPECT_EQ(runs, 1);

  source.write_file("a.txt", "2");  // rebuilds; now depends on b.txt
  EXPECT_EQ(runs, 2);

  source.write_file("a.txt", "3");  // no longer a dependency
  EXPECT_EQ(runs, 2);

  source.write_file("b.txt", "2");  // now it is
  EXPECT_EQ(runs, 3);
}

// An input change that lands while a rebuild is in flight does not start a
// second concurrent build; instead the in-flight one, on completing, notices it
// went stale and rebuilds once more - coalescing the changes.
TEST_F(BuildDirectoryTreeTest, CoalescesInputChangesDuringAnInFlightRebuild) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");

  // Build #1 completes at once; later ones are held in flight.
  const DeferredRunner deferred;
  int runs = 0;
  const BuildDirectoryTree tree(
      source, [&, held = deferred.runner()](Command command) {
        ++runs;
        if (runs == 1) {
          return TestSupportUtil::finished(BuildOutput{
              .content = std::string("build 1"), .inputs = {"input.txt"}});
        }
        return held(std::move(command));
      });

  const auto complete = [&deferred](std::string bytes) {
    deferred.complete(
        BuildOutput{.content = std::move(bytes), .inputs = {"input.txt"}});
  };

  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(runs, 1);
  EXPECT_EQ(deferred.runs(), 0);

  // An input change starts unasked rebuild #2 (in flight, not yet reported).
  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(deferred.runs(), 1);

  // A second change while #2 is in flight starts no new build yet.
  source.write_file("input.txt", "v3");
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(deferred.runs(), 1);

  // Completing #2 sees the output went stale mid-build and kicks off #3.
  complete("build 2");
  EXPECT_EQ(runs, 3);
  EXPECT_EQ(deferred.runs(), 2);

  // #3 settles it: no further change arrived, so no rebuild #4.
  complete("build 3");
  EXPECT_EQ(read_output(tree, "output.txt"), "build 3");
  EXPECT_EQ(runs, 3);
}

// Opening a dirty output waits for its rebuild; status() meanwhile reports the
// previous build's size.
TEST_F(BuildDirectoryTreeTest, OpeningADirtyOutputWaitsForItsRebuild) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");

  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());
  const auto result = [](std::string bytes) {
    return BuildOutput{.content = std::move(bytes), .inputs = {"input.txt"}};
  };

  std::thread first([&] { EXPECT_EQ(read_output(tree, "output.txt"), "v1"); });
  ASSERT_TRUE(builds.wait_for_runs(1));
  builds.complete(result("v1"));
  first.join();

  // Starts an unasked rebuild, held in flight.
  source.write_file("input.txt", "v2 is longer");
  ASSERT_TRUE(builds.wait_for_runs(2));
  EXPECT_EQ(output_size(tree, "output.txt"), 2U);

  std::atomic<bool> returned = false;
  std::string content;
  std::thread reader([&] {
    content = read_output(tree, "output.txt");
    returned = true;
  });
  // Its rebuild is still pending.
  EXPECT_FALSE(returned);

  builds.complete(result("v2 is longer"));
  reader.join();
  EXPECT_EQ(content, "v2 is longer");
  EXPECT_EQ(builds.runs(), 2);
}

// ---------------------------------------------------------------------------
// Reloading the rules when build.makebelieve changes.
// ---------------------------------------------------------------------------

// A runner whose output names the command it ran, recording each command.
CommandRunner echoing(std::vector<std::string>& commands) {
  return [&commands](Command command) {
    commands.push_back(command.text);
    return TestSupportUtil::finished(built("ran " + command.text));
  };
}

TEST_F(BuildDirectoryTreeTest, AManifestWrittenBackAddsItsOutputs) {
  write_manifest("");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  source.remove("build.makebelieve");
  EXPECT_TRUE(tree.ls_sync("")->empty());

  write_manifest("@/out/file.txt = run first %out\n");

  EXPECT_EQ(output_size(tree, "out/file.txt"), 1U);  // unbuilt
  EXPECT_TRUE(commands.empty());
  EXPECT_EQ(read_output(tree, "out/file.txt"), "ran first %out");
}

TEST_F(BuildDirectoryTreeTest, AddingARuleLeavesTheOthersBuilt) {
  write_manifest("@/a.txt = run a %out\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  EXPECT_EQ(read_output(tree, "a.txt"), "ran a %out");

  write_manifest("@/a.txt = run a %out\n@/b.txt = run b %out\n");

  EXPECT_EQ(output_size(tree, "a.txt"), 10U);  // kept its built content
  EXPECT_EQ(output_size(tree, "b.txt"), 1U);   // new and unbuilt
  EXPECT_EQ(commands.size(), 1U);
  EXPECT_EQ(read_output(tree, "b.txt"), "ran b %out");
}

TEST_F(BuildDirectoryTreeTest, RemovingARuleRemovesItsOutputAndEmptyParents) {
  write_manifest(
      "@/keep.txt = run keep %out\n@/gone/deep/file.txt = run gone %out\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  EXPECT_EQ(read_output(tree, "gone/deep/file.txt"), "ran gone %out");

  write_manifest("@/keep.txt = run keep %out\n");

  EXPECT_FALSE(tree.status_sync("gone/deep/file.txt").has_value());
  EXPECT_FALSE(tree.status_sync("gone").has_value());
  EXPECT_EQ(
      makebelieve::DirectoryTreeUtil::open(tree, "gone/deep/file.txt").error(),
      std::errc::no_such_file_or_directory);
  const auto root = tree.ls_sync("");
  ASSERT_TRUE(root.has_value());
  ASSERT_EQ(root->size(), 1U);
  EXPECT_EQ((*root)[0].path, "keep.txt");
}

TEST_F(BuildDirectoryTreeTest, AnOutputCanReplaceADirectoryOfRemovedOutputs) {
  write_manifest("@/out/file.txt = run nested %out\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));

  write_manifest("@/out = run flat %out\n");

  EXPECT_EQ(read_output(tree, "out"), "ran flat %out");
}

TEST_F(BuildDirectoryTreeTest, DeletingTheManifestRemovesEveryOutput) {
  write_manifest("@/a.txt = run a %out\n@/dir/b.txt = run b %out\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));

  source.remove("build.makebelieve");

  const auto root = tree.ls_sync("");
  ASSERT_TRUE(root.has_value());
  EXPECT_TRUE(root->empty());
}

// A changed command rebuilds an opened output eagerly, like a changed input,
// and leaves outputs whose rule did not change alone.
TEST_F(BuildDirectoryTreeTest, ChangingACommandRebuildsAnOpenedOutput) {
  write_manifest("@/a.txt = run a1 %out\n@/b.txt = run b %out\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  EXPECT_EQ(read_output(tree, "a.txt"), "ran a1 %out");
  EXPECT_EQ(read_output(tree, "b.txt"), "ran b %out");

  write_manifest("@/a.txt = run a2 %out\n@/b.txt = run b %out\n");

  ASSERT_EQ(commands.size(), 3U);
  EXPECT_EQ(commands[2], "a2 %out");
  EXPECT_EQ(read_output(tree, "a.txt"), "ran a2 %out");
  EXPECT_EQ(commands.size(), 3U);
}

TEST_F(BuildDirectoryTreeTest, ChangingACommandLeavesAnUnopenedOutputLazy) {
  write_manifest("@/a.txt = run a1 %out\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));

  write_manifest("@/a.txt = run a2 %out\n");

  EXPECT_TRUE(commands.empty());
  EXPECT_EQ(read_output(tree, "a.txt"), "ran a2 %out");
}

// Materializing everything builds every output at once, as though each had
// been opened - except a trace, which each open takes afresh anyway - and an
// open afterwards finds it built.
TEST_F(BuildDirectoryTreeTest, MaterializingAllBuildsEveryOutputButATrace) {
  write_manifest(
      "@/a.txt = run a %out\n@/dir/b.txt = run b %out\n"
      "@/trace.json = tracing\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands), {}, nullptr, {},
                                BuildMode::all);
  EXPECT_TRUE(commands.empty());

  tree.start();

  std::ranges::sort(commands);
  EXPECT_EQ(commands, (std::vector<std::string>{"a %out", "b %out"}));
  EXPECT_EQ(output_size(tree, "dir/b.txt"), 10U);
  EXPECT_EQ(read_output(tree, "a.txt"), "ran a %out");
  EXPECT_EQ(commands.size(), 2U);
}

// Once everything is materialized, an output declared later is built as soon
// as it appears, and one never opened is still rebuilt when an input changes.
TEST_F(BuildDirectoryTreeTest, MaterializingAllCoversLaterOutputsAndChanges) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");
  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}), {},
                                nullptr, {}, BuildMode::all);
  tree.start();
  EXPECT_EQ(runs, 1);

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 2);

  write_manifest(
      "@/output.txt = run build input.txt %out\n"
      "@/later.txt = run build input.txt %out\n");
  EXPECT_EQ(runs, 3);
  EXPECT_EQ(output_size(tree, "later.txt"), std::string("build 3").size());
}

// How a tree in one mode builds an output whose `%build` says otherwise: how
// many builds of it there have been once each step is done.
struct BuildSettingCase {
  std::string_view name;
  BuildMode mode;
  std::string_view build;
  // Started; its input changed before it was opened; opened; its input changed
  // after; and opened again.
  std::vector<int> runs;
};

class BuildDirectoryTreeSettingTest
    : public BuildDirectoryTreeTest,
      public ::testing::WithParamInterface<BuildSettingCase> {};

TEST_P(BuildDirectoryTreeSettingTest, WinsOverTheMountsMode) {
  const BuildSettingCase& c = GetParam();
  source.write_file("input.txt", "v1");
  write_manifest(std::format(
      "@/output.txt = run build input.txt %out\n    %build = {}\n", c.build));

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}), {},
                                nullptr, {}, c.mode);
  std::vector<int> seen;
  tree.start();
  seen.push_back(runs);
  source.write_file("input.txt", "v2");
  seen.push_back(runs);
  read_output(tree, "output.txt");
  seen.push_back(runs);
  source.write_file("input.txt", "v3");
  seen.push_back(runs);
  read_output(tree, "output.txt");
  seen.push_back(runs);
  EXPECT_EQ(seen, c.runs);
  EXPECT_EQ(tree.is_requested("output.txt"), c.build == "requested");
}

INSTANTIATE_TEST_SUITE_P(
    Settings,
    BuildDirectoryTreeSettingTest,
    ::testing::Values(BuildSettingCase{"RequestedUnderPredicted",
                                       BuildMode::predicted,
                                       "requested",
                                       {0, 0, 1, 1, 2}},
                      BuildSettingCase{"RequestedUnderAll",
                                       BuildMode::all,
                                       "requested",
                                       {0, 0, 1, 1, 2}},
                      BuildSettingCase{"RequestedUnderOnce",
                                       BuildMode::once,
                                       "requested",
                                       {0, 0, 1, 1, 2}},
                      BuildSettingCase{"PredictedUnderRequested",
                                       BuildMode::requested,
                                       "predicted",
                                       {0, 0, 1, 2, 2}},
                      BuildSettingCase{"PredictedUnderAll",
                                       BuildMode::all,
                                       "predicted",
                                       {0, 0, 1, 2, 2}},
                      BuildSettingCase{"PredictedUnderOnce",
                                       BuildMode::once,
                                       "predicted",
                                       {0, 0, 1, 1, 2}},
                      BuildSettingCase{"AllUnderRequested",
                                       BuildMode::requested,
                                       "all",
                                       {1, 2, 2, 3, 3}},
                      BuildSettingCase{"AllUnderPredicted",
                                       BuildMode::predicted,
                                       "all",
                                       {1, 2, 2, 3, 3}},
                      BuildSettingCase{"AllUnderOnce",
                                       BuildMode::once,
                                       "all",
                                       {1, 2, 2, 3, 3}},
                      BuildSettingCase{"DefaultUnderAll",
                                       BuildMode::all,
                                       "default",
                                       {1, 2, 2, 3, 3}},
                      BuildSettingCase{"DefaultUnderPredicted",
                                       BuildMode::predicted,
                                       "default",
                                       {0, 0, 1, 2, 2}}),
    [](const ::testing::TestParamInfo<BuildSettingCase>& info) {
      return std::string(info.param.name);
    });

// An output set to `predicted` stops being rebuilt once a rebuild goes unread,
// whatever the mount's mode, while one set to `all` never does.
TEST_F(BuildDirectoryTreeTest, OnlyAPredictedSettingStopsWhenLeftUnread) {
  source.write_file("input.txt", "v1");
  write_manifest(
      "@/predicted.txt = run p %out\n    %build = predicted\n"
      "@/all.txt = run a %out\n    %build = all\n");
  for (const BuildMode mode :
       {BuildMode::requested, BuildMode::predicted, BuildMode::all}) {
    std::map<Path, int> runs;
    const BuildDirectoryTree tree(
        source,
        [&runs](const Command& command) {
          ++runs[command.output];
          return TestSupportUtil::finished(BuildOutput{
              .content = std::string("built"), .inputs = {"input.txt"}});
        },
        {}, nullptr, {}, mode, std::chrono::milliseconds(0));
    tree.start();
    read_output(tree, "predicted.txt");
    EXPECT_EQ(runs["predicted.txt"], 1);
    for (int i = 0; i < 3; ++i) {
      source.write_file("input.txt", std::format("changed {}", i));
    }
    EXPECT_EQ(runs["predicted.txt"], 2);
    EXPECT_EQ(runs["all.txt"], 4);
  }
}

// An output built from the start still builds one only built when opened that
// it reads, and goes out of date with it.
TEST_F(BuildDirectoryTreeTest, AnAllOutputBuildsTheRequestedOneItReads) {
  source.write_file("input.txt", "v1");
  write_manifest(
      "@/read.txt = run build input.txt %out\n    %build = requested\n"
      "@/unread.txt = run build input.txt %out\n    %build = requested\n"
      "@/copy.txt = copy @/read.txt\n    %build = all\n");
  std::map<Path, int> runs;
  const BuildDirectoryTree tree(
      source,
      [&runs](const Command& command) {
        const int run = ++runs[command.output];
        return TestSupportUtil::finished(BuildOutput{
            .content = std::format("build {}", run), .inputs = {"input.txt"}});
      },
      {}, nullptr, {}, BuildMode::requested);
  EXPECT_TRUE(runs.empty());
  tree.start();
  EXPECT_EQ(runs, (std::map<Path, int>{{"read.txt", 1}}));
  EXPECT_EQ(output_size(tree, "copy.txt"), std::string("build 1").size());

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, (std::map<Path, int>{{"read.txt", 2}}));
  EXPECT_EQ(read_output(tree, "copy.txt"), "build 2");
  EXPECT_EQ(runs, (std::map<Path, int>{{"read.txt", 2}}));
}

// Changing only when an output is built leaves what is built, and whatever
// read it, alone - but one out of date that is now built from the start is
// built at once.
TEST_F(BuildDirectoryTreeTest, ChangingOnlyTheSettingRebuildsNothing) {
  source.write_file("input.txt", "v1");
  const auto set = [this](std::string_view build) {
    write_manifest(
        std::format("@/output.txt = run build input.txt %out\n    %build = {}\n"
                    "@/copy.txt = copy @/output.txt\n    %build = requested\n",
                    build));
  };
  set("requested");
  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}));
  tree.start();
  EXPECT_EQ(read_output(tree, "copy.txt"), "build 1");

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });
  for (const std::string_view build :
       {"all", "predicted", "default", "requested"}) {
    set(build);
    EXPECT_EQ(runs, 1) << build;
  }
  EXPECT_TRUE(changed.empty());

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 1);
  set("predicted");
  EXPECT_EQ(runs, 1);
  set("all");
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(output_size(tree, "output.txt"), std::string("build 2").size());

  // And from then on without being opened, until it is set otherwise.
  source.write_file("input.txt", "v3");
  EXPECT_EQ(runs, 3);
  set("requested");
  source.write_file("input.txt", "v4");
  EXPECT_EQ(runs, 3);
}

// An output that was only ever built from the start has not been opened, so
// once set to `predicted` it waits to be.
TEST_F(BuildDirectoryTreeTest, BuiltFromTheStartIsNotOpened) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n    %build = all\n");
  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}));
  tree.start();
  EXPECT_EQ(runs, 1);
  write_manifest("@/output.txt = run build %out\n    %build = predicted\n");
  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 1);
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  source.write_file("input.txt", "v3");
  EXPECT_EQ(runs, 3);
}

// An edit to the manifest that leaves an output's setting alone does not
// retry a failed build.
TEST_F(BuildDirectoryTreeTest, AnUnrelatedEditDoesNotRetryAnAllOutput) {
  write_manifest("@/output.txt = run build %out\n    %build = all\n");
  int runs = 0;
  const BuildDirectoryTree tree(source, [&runs](const Command&) {
    ++runs;
    return TestSupportUtil::finished(std::unexpected(exit_status_error(1)));
  });
  tree.start();
  EXPECT_EQ(runs, 1);
  write_manifest(
      "@/output.txt = run build %out\n    %build = all\n"
      "@/other.txt = run other %out\n");
  EXPECT_EQ(runs, 1);
}

// Each output a pattern makes is built as the pattern's rule says, as soon as
// it is declared, and one of its own setting apart from the rule's.
TEST_F(BuildDirectoryTreeTest, APatternsSettingCoversEachMatch) {
  source.make_directory("src");
  source.write_file("src/a.c", "a");
  write_manifest(
      "!cc = run cc %in -o %out\n    %build = all\n"
      "@/$name.o = !cc src/*{name}.c\n"
      "@/other.o = !cc other.c\n    %build = default\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  tree.start();
  EXPECT_EQ(commands, (std::vector<std::string>{"cc src/a.c -o %out"}));

  source.write_file("src/b.c", "b");
  EXPECT_EQ(commands, (std::vector<std::string>{"cc src/a.c -o %out",
                                                "cc src/b.c -o %out"}));
}

// Nobody builds a report, so its setting does nothing.
TEST_F(BuildDirectoryTreeTest, AnAllReportIsNotBuilt) {
  write_manifest(
      "@/trace.json = tracing\n    %build = all\n"
      "@/status.txt = status\n    %build = all\n");
  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));
  tree.start();
  EXPECT_EQ(runs, 0);
  EXPECT_EQ(output_size(tree, "trace.json"), 1U);
  EXPECT_EQ(read_output(tree, "status.txt"), "");
}

// Building once, a failed build stands even for an output built from the
// start: neither opening it, nor what reads it, nor setting it again runs it
// again.
TEST_F(BuildDirectoryTreeTest, OnceKeepsTheFailureOfAnAllOutput) {
  source.write_file("input.txt", "v1");
  constexpr std::string_view k_manifest =
      "@/output.txt = run build input.txt %out\n    %build = {}\n"
      "@/copy.txt = copy @/output.txt\n";
  write_manifest(std::vformat(k_manifest, std::make_format_args("all")));

  const std::error_code failure = exit_status_error(3);
  int runs = 0;
  const BuildDirectoryTree tree(
      source,
      [&](const Command& /*command*/) {
        ++runs;
        return TestSupportUtil::finished(
            std::unexpected(BuildFailure(failure, {"input.txt"})));
      },
      {}, nullptr, {}, BuildMode::once);
  tree.start();
  EXPECT_EQ(runs, 1);
  for (const char* path : {"output.txt", "copy.txt", "output.txt"}) {
    const auto opened = DirectoryTreeUtil::open(tree, path);
    ASSERT_FALSE(opened.has_value()) << path;
    EXPECT_EQ(opened.error(), failure) << path;
  }
  for (const std::string_view build : {"requested", "all"}) {
    write_manifest(std::vformat(k_manifest, std::make_format_args(build)));
  }
  EXPECT_EQ(runs, 1);
}

// Building once, one that failed as it was opened before the tree was started
// is not built again by starting it.
TEST_F(BuildDirectoryTreeTest, StartingDoesNotRepeatAFailureThatStands) {
  write_manifest("@/output.txt = run build %out\n    %build = all\n");
  int runs = 0;
  const BuildDirectoryTree tree(
      source,
      [&runs](const Command& /*command*/) {
        ++runs;
        return TestSupportUtil::finished(std::unexpected(exit_status_error(1)));
      },
      {}, nullptr, {}, BuildMode::once);
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "output.txt").has_value());
  tree.start();
  EXPECT_EQ(runs, 1);
}

// A path that several rules claim is only built when opened if they all say
// so, and one that nothing declares is not.
TEST_F(BuildDirectoryTreeTest, AConflictIsRequestedOnlyIfEveryClaimIs) {
  source.make_directory("a");
  source.make_directory("b");
  for (const char* file : {"a/x.txt", "b/x.txt", "a/y.txt", "b/y.log"}) {
    source.write_file(file, "content");
  }
  write_manifest(
      "@/$n.txt = copy a/*{n}.txt\n    %build = requested\n"
      "@/$n.txt = copy b/*{n}.txt\n    %build = requested\n"
      "@/$n.txt = copy b/*{n}.log\n");
  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));
  EXPECT_TRUE(tree.is_requested("x.txt"));
  EXPECT_FALSE(tree.is_requested("y.txt"));
  EXPECT_FALSE(tree.is_requested("missing.txt"));
  EXPECT_FALSE(tree.is_requested(""));
}

// A build that finishes after its rule was removed does not bring the output
// back, and the open waiting on it reports it missing.
TEST_F(BuildDirectoryTreeTest, ABuildFinishingAfterItsRuleIsRemovedIsDropped) {
  write_manifest("@/output.txt = run build %out\n");

  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());

  std::expected<std::shared_ptr<const OpenedFile>, std::error_code> opened;
  std::thread reader([&] {
    opened = makebelieve::DirectoryTreeUtil::open(tree, "output.txt");
  });
  ASSERT_TRUE(builds.wait_for_runs(1));

  write_manifest("");
  EXPECT_FALSE(tree.status_sync("output.txt").has_value());

  builds.complete(built("too late"));
  reader.join();
  ASSERT_FALSE(opened.has_value());
  EXPECT_EQ(opened.error(), std::errc::no_such_file_or_directory);
  EXPECT_FALSE(tree.status_sync("output.txt").has_value());
  EXPECT_EQ(builds.runs(), 1);
}

TEST_F(BuildDirectoryTreeTest, ABadManifestAtStartupThrows) {
  write_manifest("@/ok.txt = run a %out\nnot a rule\n");
  std::vector<std::string> commands;
  try {
    const BuildDirectoryTree tree(source, echoing(commands));
    ADD_FAILURE() << "expected the manifest to be rejected";
  } catch (const std::runtime_error& error) {
    EXPECT_TRUE(
        std::string_view(error.what()).starts_with("build.makebelieve:2: "))
        << error.what();
  }
}

// A bad edit - a typo, or rules that clash - is reported and ignored, leaving
// the previous rules and their built outputs in place until it is fixed.
TEST_F(BuildDirectoryTreeTest, ABadEditKeepsThePreviousRules) {
  write_manifest("@/a.txt = run a %out\n");
  std::vector<std::string> commands;
  std::vector<std::string> problems;
  const BuildDirectoryTree tree(
      source, echoing(commands),
      [&problems](const std::string& text) { problems.push_back(text); });
  EXPECT_EQ(read_output(tree, "a.txt"), "ran a %out");

  write_manifest("@/a.txt = run a %out\n@/b.txt run b %out\n");
  write_manifest("@/a.txt = run a %out\n@/a.txt/b = run b %out\n");

  ASSERT_EQ(problems.size(), 2U);
  EXPECT_TRUE(problems[0].starts_with("build.makebelieve:2: ")) << problems[0];
  EXPECT_TRUE(problems[1].starts_with("build.makebelieve:2: ")) << problems[1];
  EXPECT_EQ(output_size(tree, "a.txt"), 10U);  // still built
  EXPECT_FALSE(tree.status_sync("b.txt").has_value());

  write_manifest("@/a.txt = run a %out\n@/b.txt = run b %out\n");
  EXPECT_EQ(problems.size(), 2U);
  EXPECT_EQ(output_size(tree, "a.txt"), 10U);
  EXPECT_EQ(read_output(tree, "b.txt"), "ran b %out");
}

// The tree a test double forwards to, as a base listed before ForwardingTree
// so that it is built first.
struct InnerTree {
  InMemoryDirectoryTree inner;
};

// Forwards to an InMemoryDirectoryTree, but can be told to fail every read.
class FlakyTree : public InnerTree, public ForwardingTree {
 public:
  using InnerTree::inner;

  std::atomic<bool> fail_reads = false;

  FlakyTree() : ForwardingTree(inner) {}

  [[nodiscard]] makebelieve::OpenSender open(
      Path path,
      const makebelieve::OpenContext& context) const override {
    if (fail_reads) {
      return stdexec::just(
          std::expected<std::shared_ptr<const OpenedFile>, std::error_code>(
              std::unexpected(
                  std::make_error_code(std::errc::permission_denied))));
    }
    return inner.open(std::move(path), context);
  }
};

// A manifest that exists but cannot be read (say, locked by an editor) is not
// mistaken for an empty one.
TEST_F(BuildDirectoryTreeTest, AnUnreadableManifestKeepsThePreviousRules) {
  FlakyTree flaky;
  flaky.inner.write_file("build.makebelieve", "@/a.txt = run a %out\n");
  std::vector<std::string> commands;
  std::vector<std::string> problems;
  const BuildDirectoryTree tree(
      flaky, echoing(commands),
      [&problems](const std::string& text) { problems.push_back(text); });

  flaky.fail_reads = true;
  flaky.inner.write_file("build.makebelieve", "@/b.txt = run b %out\n");

  ASSERT_EQ(problems.size(), 1U);
  EXPECT_TRUE(problems[0].starts_with("build.makebelieve: ")) << problems[0];
  EXPECT_TRUE(tree.status_sync("a.txt").has_value());

  flaky.fail_reads = false;
  flaky.inner.write_file("build.makebelieve", "@/b.txt = run b %out\n");
  EXPECT_FALSE(tree.status_sync("a.txt").has_value());
  EXPECT_TRUE(tree.status_sync("b.txt").has_value());
}

TEST_F(BuildDirectoryTreeTest, AnUnreadableManifestAtStartupThrows) {
  FlakyTree flaky;
  flaky.inner.write_file("build.makebelieve", "@/a.txt = run a %out\n");
  flaky.fail_reads = true;
  std::vector<std::string> commands;
  EXPECT_THROW(BuildDirectoryTree(flaky, echoing(commands)),
               std::runtime_error);
}

// Removing a rule forgets its traced inputs, so they no longer rebuild it once
// it is declared again.
TEST_F(BuildDirectoryTreeTest, ARemovedRuleForgetsItsDependencies) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");
  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");

  write_manifest("");
  write_manifest("@/output.txt = run build %out\n");
  source.write_file("input.txt", "v2");

  EXPECT_EQ(runs, 1);  // re-declared unbuilt, so nothing to rebuild eagerly
  EXPECT_EQ(output_size(tree, "output.txt"), 1U);
}

// A `tracing` output is the installed tracer's trace, served by the tree
// without involving the runner, and it shows the builds that went before.
TEST_F(BuildDirectoryTreeTracingTest, ATracingOutputServesTheTrace) {
  write_manifest(
      "@/trace.json = tracing\n"
      "@/output.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));

  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  const std::string trace = read_output(tree, "trace.json");
  EXPECT_EQ(runs, 1);
  EXPECT_TRUE(trace.starts_with("[")) << trace;
  EXPECT_TRUE(trace.ends_with("]\n")) << trace;
  EXPECT_TRUE(trace.contains(R"("ph":"B","cat":"build","name":"output.txt")"))
      << trace;
  EXPECT_TRUE(trace.contains(R"("ph":"E","cat":"build","name":"output.txt")"))
      << trace;
  EXPECT_TRUE(trace.contains(R"("command":"build %out")")) << trace;
  // The build runs on a row of its own.
  EXPECT_TRUE(trace.contains(R"("args":{"name":"build"})")) << trace;
  // Its own build is left out, as its snapshot could only ever show it begun.
  EXPECT_FALSE(trace.contains(R"("name":"trace.json")")) << trace;
}

// The lines of @a trace recording one end of a flow, `s` or `f`.
std::vector<std::string> flow_ends(const std::string& trace, char phase) {
  const std::string marker = std::string(R"("ph":")") + phase + '"';
  std::vector<std::string> ends;
  std::size_t start = 0;
  while (start < trace.size()) {
    std::size_t end = trace.find('\n', start);
    if (end == std::string::npos) {
      end = trace.size();
    }
    std::string line = trace.substr(start, end - start);
    if (line.contains(marker)) {
      ends.push_back(std::move(line));
    }
    start = end + 1;
  }
  return ends;
}

// A build's arrow leaves the span of whatever asked for it, and is left out
// when nothing traced did: an end outside every span has nothing for a viewer
// to bind it to.
TEST_F(BuildDirectoryTreeTracingTest, ABuildsArrowLeavesTheSpanThatAskedForIt) {
  source.write_file("input.txt", "v1");
  write_manifest(
      "@/asked.txt = run build input.txt %out\n"
      "@/unasked.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source,
                                counting_with_inputs(runs, {"input.txt"}));

  // An open on a reader's row, as the filesystem makes, draws an arrow from
  // the reader's span.
  const TraceLane reader = tracer.lane(1234, "reader");
  tracer.begin(reader, "vfs", "asked.txt");
  EXPECT_TRUE(makebelieve::DirectoryTreeUtil::open(
                  tree, "asked.txt", OpenContext{.trace_lane = reader})
                  .has_value());
  tracer.end(reader, "vfs", "asked.txt");

  // One with no row draws none.
  read_output(tree, "unasked.txt");

  std::string trace = tracer.snapshot();
  std::vector<std::string> outs = flow_ends(trace, 's');
  ASSERT_EQ(outs.size(), 1U) << trace;
  EXPECT_TRUE(
      outs[0].contains(R"("pid":1234,"tid":)" + std::to_string(reader.row)))
      << trace;
  EXPECT_EQ(flow_ends(trace, 'f').size(), 1U) << trace;

  // Unasked rebuilds - both read input.txt - draw theirs from the source change
  // that dirtied them, traced on the thread that reported the change.
  source.write_file("input.txt", "v2");
  ASSERT_EQ(runs, 4);
  trace = tracer.snapshot();
  outs = flow_ends(trace, 's');
  ASSERT_EQ(outs.size(), 3U) << trace;
  const TraceLane here = tracer.here();
  const std::string here_row = R"("pid":)" + std::to_string(here.process) +
                               R"(,"tid":)" + std::to_string(here.row);
  EXPECT_TRUE(outs[1].contains(here_row)) << trace;
  EXPECT_TRUE(outs[2].contains(here_row)) << trace;
  EXPECT_TRUE(trace.contains(R"("name":"source change")")) << trace;
  EXPECT_EQ(flow_ends(trace, 'f').size(), 3U) << trace;
}

// Every open takes a fresh snapshot, so the trace includes whatever happened
// since the last one.
TEST_F(BuildDirectoryTreeTracingTest, ATracingOutputIsFreshOnEveryOpen) {
  write_manifest(
      "@/trace.json = tracing\n"
      "@/output.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));

  const std::string before = read_output(tree, "trace.json");
  EXPECT_FALSE(before.contains(R"("name":"output.txt")")) << before;

  read_output(tree, "output.txt");
  const std::string after = read_output(tree, "trace.json");
  EXPECT_TRUE(after.contains(R"("name":"output.txt")")) << after;
  EXPECT_EQ(output_size(tree, "trace.json"), after.size());
}

TEST_F(BuildDirectoryTreeTest, ATracingOutputWithoutATracerIsAnEmptyTrace) {
  write_manifest("@/trace.json = tracing\n");

  ASSERT_EQ(g_tracer, nullptr);
  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));

  EXPECT_EQ(read_output(tree, "trace.json"), "[]\n");
  EXPECT_EQ(runs, 0);
}

// A failed build is retried when an input it read changes, as a successful one
// is rebuilt - eagerly, once materialized, so the fix for what it failed on
// builds it without anything opening it, along with the outputs that read it
// through the mount and failed for it.
TEST_F(BuildDirectoryTreeTest, ChangingAnInputOfAFailedBuildRetriesIt) {
  source.write_file("source.txt", "two");
  write_manifest(
      "@/compiled.txt = run compile source.txt %out\n"
      "@/copied.txt = copy @/compiled.txt\n"
      "@/reader.txt = run read @/compiled.txt %out\n");

  bool broken = true;
  std::map<std::string, int> runs;
  const BuildDirectoryTree tree(
      source,
      [&](const Command& command) {
        ++runs[command.text];
        const bool compiles = command.text.starts_with("compile");
        std::vector<Input> inputs = {compiles ? Path("source.txt")
                                              : Path("@") / "compiled.txt"};
        return TestSupportUtil::finished(
            broken ? BuildResult(std::unexpected(
                         BuildFailure(exit_status_error(1), std::move(inputs))))
                   : BuildResult(BuildOutput{
                         .content = std::string(compiles ? "compiled" : "read"),
                         .inputs = std::move(inputs)}));
      },
      {}, nullptr, {}, BuildMode::all);
  tree.start();
  // Each is still the placeholder of an unbuilt output.
  EXPECT_EQ(output_size(tree, "compiled.txt"), 1U);
  EXPECT_EQ(output_size(tree, "copied.txt"), 1U);
  EXPECT_EQ(output_size(tree, "reader.txt"), 1U);

  // The copy retried the failure it read, so count from here.
  const std::map<std::string, int> before = runs;
  broken = false;
  source.write_file("source.txt", "2");
  EXPECT_EQ(runs["compile source.txt %out"],
            before.at("compile source.txt %out") + 1);
  EXPECT_EQ(runs["read @/compiled.txt %out"],
            before.at("read @/compiled.txt %out") + 1);
  EXPECT_EQ(output_size(tree, "compiled.txt"), std::string("compiled").size());
  EXPECT_EQ(output_size(tree, "copied.txt"), std::string("compiled").size());
  EXPECT_EQ(output_size(tree, "reader.txt"), std::string("read").size());
}

// Without materializing, a failed build that was opened is retried eagerly
// too.
TEST_F(BuildDirectoryTreeTest, ChangingAnInputOfAnOpenedFailureRetriesIt) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  bool broken = true;
  const BuildDirectoryTree tree(source, [&](const Command& /*command*/) {
    ++runs;
    return TestSupportUtil::finished(
        broken ? BuildResult(std::unexpected(
                     BuildFailure(exit_status_error(1), {"input.txt"})))
               : built("built"));
  });
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "output.txt").has_value());
  EXPECT_EQ(runs, 1);

  broken = false;
  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(read_output(tree, "output.txt"), "built");
  EXPECT_EQ(runs, 2);
}

// Building only what is opened, a failure is retried only when opened again,
// though its subscribers are told when what it read changes.
TEST_F(BuildDirectoryTreeTest, RequestedRetriesAFailureOnlyWhenOpened) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  bool broken = true;
  const BuildDirectoryTree tree(
      source,
      [&](const Command& /*command*/) {
        ++runs;
        return TestSupportUtil::finished(
            broken ? BuildResult(std::unexpected(
                         BuildFailure(exit_status_error(1), {"input.txt"})))
                   : built("built"));
      },
      {}, nullptr, {}, BuildMode::requested);
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "output.txt").has_value());
  EXPECT_EQ(runs, 1);

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });

  broken = false;
  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 1);
  EXPECT_EQ(changed, (std::vector<Path>{"output.txt"}));
  EXPECT_EQ(read_output(tree, "output.txt"), "built");
  EXPECT_EQ(runs, 2);
}

// Building once, a failure stands: opening the output again, or a copy of
// it, fails as it did without building it again, until one of its inputs
// changes.
TEST_F(BuildDirectoryTreeTest, OnceKeepsAFailureUntilAnInputChanges) {
  source.write_file("input.txt", "v1");
  write_manifest(
      "@/output.txt = run build input.txt %out\n"
      "@/copy.txt = copy @/output.txt\n");

  const std::error_code failure = exit_status_error(3);
  int runs = 0;
  bool broken = true;
  const BuildDirectoryTree tree(
      source,
      [&](const Command& /*command*/) {
        ++runs;
        return TestSupportUtil::finished(
            broken ? BuildResult(
                         std::unexpected(BuildFailure(failure, {"input.txt"})))
                   : built("built"));
      },
      {}, nullptr, {}, BuildMode::once);

  for (const char* path : {"output.txt", "copy.txt", "output.txt"}) {
    const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
        opened = DirectoryTreeUtil::open(tree, path);
    ASSERT_FALSE(opened.has_value()) << path;
    EXPECT_EQ(opened.error(), failure) << path;
  }
  EXPECT_EQ(runs, 1);

  // Nothing is built unasked, as with BuildMode::requested...
  broken = false;
  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 1);
  // ...but the change lets the next open build it again.
  EXPECT_EQ(read_output(tree, "copy.txt"), "built");
  EXPECT_EQ(runs, 2);
}

// A failure that read nothing - one that never got to run its command, say -
// says nothing of what the output depends on, so it keeps the inputs its last
// build read, and a change to them still retries it, rather than recording
// that it has none.
TEST_F(BuildDirectoryTreeTest, AFailureThatReadNothingKeepsItsInputs) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, [&runs](const Command& /*command*/) {
    ++runs;
    return TestSupportUtil::finished(
        runs == 2 ? BuildResult(std::unexpected(exit_status_error(1)))
                  : BuildResult(
                        BuildOutput{.content = "build " + std::to_string(runs),
                                    .inputs = {"input.txt"}}));
  });
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");

  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 2);

  source.write_file("input.txt", "v3");
  EXPECT_EQ(runs, 3);
  EXPECT_EQ(read_output(tree, "output.txt"), "build 3");
}

// A failed build whose input changed while it ran is retried as it finishes,
// as a successful one is rebuilt, once materialized.
TEST_F(BuildDirectoryTreeTest, AFailureWhoseInputChangedMidBuildIsRetried) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");

  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());
  // Fails once, recording its input.
  std::thread first([&tree] {
    EXPECT_FALSE(DirectoryTreeUtil::open(tree, "output.txt").has_value());
  });
  ASSERT_TRUE(builds.wait_for_runs(1));
  builds.complete(
      std::unexpected(BuildFailure(exit_status_error(1), {"input.txt"})));
  first.join();

  // The retry is under way when the input changes again.
  source.write_file("input.txt", "v2");
  ASSERT_TRUE(builds.wait_for_runs(2));
  source.write_file("input.txt", "v3");
  builds.complete(
      std::unexpected(BuildFailure(exit_status_error(1), {"input.txt"})));
  ASSERT_TRUE(builds.wait_for_runs(3));
  builds.complete(built("fixed"));
  EXPECT_EQ(output_size(tree, "output.txt"), std::string("fixed").size());
}

// Whether @a holds comes to be true within a generous timeout, checking often.
template <class Predicate>
bool eventually(const Predicate& holds) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (!holds()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

// As counting_with_inputs, but calling @a edit during its first build, as a
// change to the source landing while that runs.
CommandRunner edited_during_first(int& runs,
                                  std::vector<Input> inputs,
                                  std::function<void()> edit) {
  return [&runs, inputs = std::move(inputs),
          edit = std::move(edit)](const Command& /*command*/) {
    if (++runs == 1) {
      edit();
    }
    return TestSupportUtil::finished(BuildOutput{
        .content = "build " + std::to_string(runs), .inputs = inputs});
  };
}

// What a first build reads is known only once it ends, but a change to it
// meanwhile counts all the same, so the open waiting gets the build after it.
TEST_F(BuildDirectoryTreeTest, AnInputEditedDuringAFirstBuildRebuilds) {
  source.write_file("input.txt", "old");
  write_manifest("@/output.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(
      source, edited_during_first(runs, {"input.txt"}, [this] {
        source.write_file("input.txt", "newer");
      }));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");

  // That build saw the change, so is up to date.
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// Each kind of change is matched as one after the build is.
TEST_F(BuildDirectoryTreeTest, AnEntryAddedDuringAFirstBuildRebuildsAListing) {
  source.make_directory("src");
  write_manifest("@/output.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(
      source, edited_during_first(runs, {Input("src", true)}, [this] {
        source.write_file("src/new.txt", "new");
      }));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

TEST_F(BuildDirectoryTreeTest, AMissingPathAppearingDuringAFirstBuildRebuilds) {
  write_manifest("@/output.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(
      source,
      edited_during_first(runs, {Path("generated") / "missing.h"},
                          [this] { source.make_directory("generated"); }));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

TEST_F(BuildDirectoryTreeTest, AnUnrelatedEditDuringAFirstBuildDoesNotRebuild) {
  source.make_directory("src");
  source.write_file("src/a.txt", "a");
  source.write_file("input.txt", "v1");
  source.write_file("other.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");

  int runs = 0;
  // Only looks at `src`, whose entries it so does not depend on.
  const BuildDirectoryTree tree(
      source, edited_during_first(runs, {"input.txt", "src"}, [this] {
        source.write_file("other.txt", "v2");
        source.write_file("src/a.txt", "changed");
        source.write_file("src/b.txt", "new");
      }));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(runs, 1);
}

// A change is held against only the builds it landed during, not one started
// since, though another build under way still has it to answer for.
TEST_F(BuildDirectoryTreeTest, AnEditBeforeAFirstBuildDoesNotRebuildIt) {
  source.write_file("input.txt", "v1");
  write_manifest(
      "@/slow.txt = run slow %out\n"
      "@/output.txt = run build %out\n");

  const DeferredRunner slow;
  int runs = 0;
  const BuildDirectoryTree tree(
      source, [&, held = slow.runner()](Command command) {
        if (command.output == "slow.txt") {
          return held(std::move(command));
        }
        ++runs;
        return TestSupportUtil::finished(BuildOutput{
            .content = std::string("built"), .inputs = {"input.txt"}});
      });
  std::thread reader(
      [&] { EXPECT_EQ(read_output(tree, "slow.txt"), "slow 2"); });
  ASSERT_TRUE(slow.wait_for_runs(1));
  source.write_file("input.txt", "v2");

  EXPECT_EQ(read_output(tree, "output.txt"), "built");
  EXPECT_EQ(runs, 1);

  slow.complete(
      BuildOutput{.content = std::string("slow 1"), .inputs = {"input.txt"}});
  ASSERT_TRUE(slow.wait_for_runs(2));
  slow.complete(
      BuildOutput{.content = std::string("slow 2"), .inputs = {"input.txt"}});
  reader.join();
}

// A rebuild may read what the build before it did not.
TEST_F(BuildDirectoryTreeTest, ANewInputEditedDuringARebuildRebuilds) {
  source.write_file("a.txt", "v1");
  source.write_file("b.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");

  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());
  const auto result = [](std::string bytes, std::vector<Input> inputs) {
    return BuildOutput{.content = std::move(bytes),
                       .inputs = std::move(inputs)};
  };
  std::thread first([&] { EXPECT_EQ(read_output(tree, "output.txt"), "1"); });
  ASSERT_TRUE(builds.wait_for_runs(1));
  builds.complete(result("1", {"a.txt"}));
  first.join();

  source.write_file("a.txt", "v2");
  ASSERT_TRUE(builds.wait_for_runs(2));
  source.write_file("b.txt", "v2");
  EXPECT_EQ(builds.runs(), 2);
  builds.complete(result("2", {"a.txt", "b.txt"}));

  ASSERT_TRUE(builds.wait_for_runs(3));
  builds.complete(result("3", {"a.txt", "b.txt"}));
  EXPECT_EQ(read_output(tree, "output.txt"), "3");
  EXPECT_EQ(builds.runs(), 3);
}

// The edit may be what fixes the failure - even building once, when a failure
// otherwise stands.
TEST_F(BuildDirectoryTreeTest, AnInputEditedDuringAFailingFirstBuildRetriesIt) {
  write_manifest("@/output.txt = run build %out\n");
  for (const BuildMode mode : {BuildMode::predicted, BuildMode::once}) {
    source.write_file("input.txt", "broken");
    int runs = 0;
    const BuildDirectoryTree tree(
        source,
        [&](const Command& /*command*/) {
          if (++runs > 1) {
            return TestSupportUtil::finished(built("fixed"));
          }
          source.write_file("input.txt", "mended");
          return TestSupportUtil::finished(std::unexpected(
              BuildFailure(exit_status_error(1), {"input.txt"})));
        },
        {}, nullptr, {}, mode);
    EXPECT_EQ(read_output(tree, "output.txt"), "fixed");
    EXPECT_EQ(runs, 2);
  }
}

// A command that writes what it reads changes its own input every time, which
// cannot be told from an edit. It is not rebuilt for that without end.
TEST_F(BuildDirectoryTreeTest, AFirstBuildWritingItsInputIsNotRebuiltForever) {
  source.write_file("input.txt", "");
  write_manifest("@/output.txt = run build %out\n");

  int runs = 0;
  std::vector<std::string> reports;
  const BuildDirectoryTree tree(
      source,
      [&](const Command& /*command*/) {
        // Ends, so that a loop fails this test rather than hangs it.
        if (++runs < 50) {
          source.write_file("input.txt", std::to_string(runs));
        }
        return TestSupportUtil::finished(
            BuildOutput{.content = "build " + std::to_string(runs),
                        .inputs = {"input.txt"}});
      },
      {}, nullptr,
      [&reports](const std::string& report) { reports.push_back(report); },
      BuildMode::all);

  // Nobody waits on these.
  tree.start();
  EXPECT_EQ(runs, 4);
  ASSERT_EQ(reports.size(), 1U);
  EXPECT_TRUE(reports[0].starts_with("@/output.txt is out of date but"))
      << reports[0];
  EXPECT_TRUE(reports[0].contains("last 4 builds: run build %out\n"))
      << reports[0];
}

// Nor does an open wait for it to settle without end: it gets what the build
// after a few abandoned ones built, which is not followed by another.
TEST_F(BuildDirectoryTreeTest, AnOpenOfWhatWritesItsInputEnds) {
  source.write_file("input.txt", "");
  write_manifest("@/output.txt = run build %out\n");

  exec::static_thread_pool threads(2);
  BuildCoordinator coordinator(unlimited_permits(), BuildProcessTracker::none(),
                               threads.get_scheduler());
  const DeferredRunner builds;
  std::vector<std::string> reports;
  const BuildDirectoryTree tree(
      source, builds.runner(), coordinator, {}, nullptr,
      [&reports](const std::string& report) { reports.push_back(report); });

  // Told of it the first time only, though each open tries again.
  for (const int before : {0, 4}) {
    std::thread reader([&] {
      EXPECT_EQ(read_output(tree, "output.txt"), std::to_string(before + 4));
    });
    for (int i = before + 1; i <= before + 4; ++i) {
      ASSERT_TRUE(builds.wait_for_runs(i));
      ASSERT_TRUE(eventually([&] { return coordinator.stats().waits == 1; }));
      // Once its input is known, the edit itself stops all but the last.
      const int stopped = builds.stopped();
      source.write_file("input.txt", std::to_string(i));
      if (builds.stopped() == stopped) {
        builds.complete(
            BuildOutput{.content = std::to_string(i), .inputs = {"input.txt"}});
      }
    }
    reader.join();
    EXPECT_EQ(builds.runs(), before + 4);
    EXPECT_EQ(reports.size(), 1U);
  }

  // A build that settles is the end of it.
  std::thread reader([&] { EXPECT_EQ(read_output(tree, "output.txt"), "9"); });
  ASSERT_TRUE(builds.wait_for_runs(9));
  builds.complete(
      BuildOutput{.content = std::string("9"), .inputs = {"input.txt"}});
  reader.join();
  EXPECT_EQ(builds.runs(), 9);
  EXPECT_EQ(reports.size(), 1U);
}

// A runner whose builds of the outputs in @a failures fail as given there, and
// whose others build "built", counting them all in @a runs.
CommandRunner failing(int& runs,
                      const std::unordered_map<Path, BuildResult>& failures) {
  return [&runs, &failures](const Command& command) {
    ++runs;
    const auto failure = failures.find(command.output);
    return TestSupportUtil::finished(
        failure != failures.end() ? failure->second : built("built"));
  };
}

// Nothing has failed, so there is nothing to report - and reading the report
// builds nothing.
TEST_F(BuildDirectoryTreeTest, AStatusOutputIsEmptyWhileNothingIsToDo) {
  write_manifest(
      "@/status.txt = status\n"
      "@/output.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));

  // Current from the start, rather than the placeholder of an unbuilt output.
  EXPECT_EQ(output_size(tree, "status.txt"), 0U);
  EXPECT_EQ(read_output(tree, "status.txt"), "");
  EXPECT_EQ(runs, 0);
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(read_output(tree, "status.txt"), "");
  EXPECT_EQ(tree.status_report(), "");
}

// A failed build is reported with what it ran, its exit status and what it
// wrote to standard error, until it next builds.
TEST_F(BuildDirectoryTreeTest, AStatusOutputReportsAFailureUntilItBuilds) {
  write_manifest(
      "@/status.txt = status\n"
      "@/bad.txt = run build %out\n");

  int runs = 0;
  std::unordered_map<Path, BuildResult> failures;
  failures.emplace("bad.txt",
                   std::unexpected(BuildFailure(exit_status_error(2), {},
                                                "oops\r\n\nagain\n\n\r\n")));
  const BuildDirectoryTree tree(source, failing(runs, failures));

  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());
  // A blank line within what it wrote is kept, but not those at the end.
  const std::string report =
      "@/bad.txt failed (exit 2): run build %out\n"
      "    oops\n"
      "\n"
      "    again\n";
  EXPECT_EQ(read_output(tree, "status.txt"), report);
  EXPECT_EQ(tree.status_report(), report);
  EXPECT_EQ(runs, 1);

  failures.clear();
  EXPECT_EQ(read_output(tree, "bad.txt"), "built");
  EXPECT_EQ(read_output(tree, "status.txt"), "");
}

// An error that is no exit status is reported as itself.
TEST_F(BuildDirectoryTreeTest, AStatusOutputReportsAnyError) {
  write_manifest("@/bad.txt = copy missing.txt\n");

  int runs = 0;
  const std::error_code error =
      std::make_error_code(std::errc::no_such_file_or_directory);
  const std::unordered_map<Path, BuildResult> failures = {
      {"bad.txt", std::unexpected(error)}};
  const BuildDirectoryTree tree(source, failing(runs, failures));

  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());
  EXPECT_EQ(tree.status_report(), std::format("@/bad.txt failed ({}): copy "
                                              "missing.txt\n",
                                              error.message()));
}

// An output that failed only because one it read had failed says so in a
// line, rather than repeating that output's failure.
TEST_F(BuildDirectoryTreeTest, AnOutputThatReadAFailureIsReportedInALine) {
  write_manifest(
      "@/copy.txt = copy @/original.txt\n"
      "@/original.txt = run build %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"original.txt",
       std::unexpected(BuildFailure(exit_status_error(3), {}, "broken\n"))}};
  const BuildDirectoryTree tree(source, failing(runs, failures));

  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "copy.txt").has_value());
  EXPECT_EQ(tree.status_report(),
            "@/copy.txt failed because @/original.txt failed\n"
            "@/original.txt failed (exit 3): run build %out\n"
            "    broken\n");
}

// A rule that is gone takes its failure with it.
TEST_F(BuildDirectoryTreeTest, RemovingARuleDropsItsFailure) {
  write_manifest(
      "@/bad.txt = run build %out\n"
      "@/also-bad.txt = run build %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"bad.txt", std::unexpected(exit_status_error(1))},
      {"also-bad.txt", std::unexpected(exit_status_error(1))}};
  const BuildDirectoryTree tree(source, failing(runs, failures));
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "also-bad.txt").has_value());

  write_manifest("@/also-bad.txt = run build %out\n");
  EXPECT_EQ(tree.status_report(),
            "@/also-bad.txt failed (exit 1): run build %out\n");
}

// Why a change to the manifest was rejected is reported, in the manifest's
// own terms, until a change is accepted.
TEST_F(BuildDirectoryTreeTest, AStatusOutputReportsARejectedManifest) {
  write_manifest("@/status.txt = status\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}),
                                [](const std::string&) {});

  write_manifest("@/status.txt = status\n@/b.txt run b %out\n");
  const std::string report = read_output(tree, "status.txt");
  EXPECT_TRUE(report.starts_with("build.makebelieve:2: ")) << report;
  EXPECT_TRUE(report.ends_with("\n")) << report;
  EXPECT_EQ(std::ranges::count(report, '\n'), 1);

  write_manifest("@/status.txt = status\n@/b.txt = run b %out\n");
  EXPECT_EQ(read_output(tree, "status.txt"), "");
}

// Each build that fails is told to the build failure handler as it finishes,
// in the same terms; one that builds is not.
TEST_F(BuildDirectoryTreeTest, TellsTheBuildFailureHandlerOfEachFailure) {
  write_manifest(
      "@/bad.txt = run build %out\n"
      "@/warned.txt = capture build\n"
      "@/quiet.txt = capture build\n");

  int runs = 0;
  std::unordered_map<Path, BuildResult> failures = {
      {"bad.txt",
       std::unexpected(BuildFailure(exit_status_error(2), {}, "no\n"))},
      {"warned.txt", BuildOutput{.content = std::string("ok"), .inputs = {}}}};
  std::vector<std::string> reports;
  const BuildDirectoryTree tree(
      source, failing(runs, failures), {}, nullptr,
      [&reports](const std::string& report) { reports.push_back(report); });

  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());
  EXPECT_EQ(read_output(tree, "warned.txt"), "ok");
  EXPECT_EQ(read_output(tree, "quiet.txt"), "built");
  EXPECT_EQ(reports,
            (std::vector<std::string>{
                "@/bad.txt failed (exit 2): run build %out\n    no\n"}));
  EXPECT_EQ(tree.status_report(),
            "@/bad.txt failed (exit 2): run build %out\n    no\n");
}

// A build under way is reported as building, then leaves the report once it
// has built.
TEST_F(BuildDirectoryTreeTest, AStatusOutputShowsABuildUnderWay) {
  write_manifest(
      "@/status.txt = status\n"
      "@/slow.txt = run build %out\n");

  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());
  std::thread reader([&tree] {
    EXPECT_TRUE(DirectoryTreeUtil::open(tree, "slow.txt").has_value());
  });
  ASSERT_TRUE(builds.wait_for_runs(1));
  EXPECT_EQ(read_output(tree, "status.txt"),
            "@/slow.txt building: run build %out\n");

  builds.complete(built("built"));
  reader.join();
  EXPECT_EQ(read_output(tree, "status.txt"), "");
}

// A build waiting its turn for a permit says so, as does one retrying an
// output whose last build failed.
TEST_F(BuildDirectoryTreeTest, AStatusOutputShowsABuildWaitingItsTurn) {
  write_manifest(
      "@/a.txt = run build a %out\n"
      "@/b.txt = run build b %out\n");

  exec::static_thread_pool threads(1);
  BuildQueue queue(1, threads.get_scheduler());
  BuildCoordinator coordinator(permits_from(queue), BuildProcessTracker::none(),
                               threads.get_scheduler());
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner(), coordinator, {},
                                nullptr, {}, BuildMode::all);
  tree.start();
  ASSERT_TRUE(builds.wait_for_runs(1));
  EXPECT_EQ(tree.status_report(),
            "@/a.txt building: run build a %out\n"
            "@/b.txt waiting to build: run build b %out\n");

  // Its permit given back, the other runs.
  builds.complete(std::unexpected(exit_status_error(1)));
  ASSERT_TRUE(builds.wait_for_runs(2));
  EXPECT_EQ(tree.status_report(),
            "@/b.txt building: run build b %out\n"
            "@/a.txt failed (exit 1): run build a %out\n");

  // Retried, the failure shows as the build under way.
  std::thread reader([&tree] {
    EXPECT_FALSE(DirectoryTreeUtil::open(tree, "a.txt").has_value());
  });
  ASSERT_TRUE(eventually([&tree] {
    return tree.status_report().contains("@/a.txt waiting to build");
  }));
  EXPECT_EQ(tree.status_report(),
            "@/a.txt waiting to build: run build a %out (its last build "
            "failed)\n"
            "@/b.txt building: run build b %out\n");
  builds.complete(built("b"));
  ASSERT_TRUE(builds.wait_for_runs(3));
  builds.complete(std::unexpected(exit_status_error(1)));
  reader.join();
  EXPECT_EQ(tree.status_report(),
            "@/a.txt failed (exit 1): run build a %out\n");
}

// Whatever watches the report hears that it changed once after each read of
// it, however much changes before the next: the first change is announced, and
// nothing more until it is read again - which is no announcement either.
TEST_F(BuildDirectoryTreeTest, AStatusOutputIsAnnouncedOnceAfterEachRead) {
  write_manifest(
      "@/status.txt = status\n"
      "@/bad.txt = run build %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"bad.txt", std::unexpected(exit_status_error(1))}};
  const BuildDirectoryTree tree(source, failing(runs, failures));
  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });

  read_output(tree, "status.txt");
  read_output(tree, "status.txt");
  EXPECT_TRUE(changed.empty());

  // Waiting, running and failing are three changes, announced once.
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());
  EXPECT_EQ(changed, std::vector<Path>{"status.txt"});

  // Until it is read, nothing more is.
  changed.clear();
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());
  EXPECT_TRUE(changed.empty());

  // Reading it shows what it shows now, and rearms the announcement.
  EXPECT_EQ(read_output(tree, "status.txt"),
            "@/bad.txt failed (exit 1): run build %out\n");
  EXPECT_TRUE(changed.empty());
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());
  EXPECT_EQ(changed, std::vector<Path>{"status.txt"});
  EXPECT_EQ(runs, 3);
}

// Something that changes nothing the report shows - reading a trace, say -
// does not use up the one announcement a change after a read gets.
TEST_F(BuildDirectoryTreeTracingTest,
       AStatusOutputIsAnnouncedAfterATraceIsRead) {
  write_manifest(
      "@/status.txt = status\n"
      "@/trace.json = tracing\n"
      "@/bad.txt = run build %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"bad.txt", std::unexpected(exit_status_error(1))}};
  const BuildDirectoryTree tree(source, failing(runs, failures));
  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });

  read_output(tree, "status.txt");
  read_output(tree, "trace.json");
  EXPECT_TRUE(changed.empty());
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());
  EXPECT_EQ(changed, std::vector<Path>{"status.txt"});
}

// A rule changed to `status` holds the report from then on, building nothing,
// and one changed back is built again.
TEST_F(BuildDirectoryTreeTest, ARuleChangedToOrFromStatusFollowsIt) {
  write_manifest("@/out.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));
  EXPECT_EQ(read_output(tree, "out.txt"), "build 1");

  write_manifest("@/out.txt = status\n");
  EXPECT_EQ(read_output(tree, "out.txt"), "");
  EXPECT_EQ(runs, 1);

  write_manifest("@/out.txt = run build %out\n");
  EXPECT_EQ(read_output(tree, "out.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// A failure of what an output used to run says nothing of what it runs now,
// so it goes when the command changes, and the output - watched, as it was
// opened - rebuilds with its new command.
TEST_F(BuildDirectoryTreeTest, AChangedCommandDropsItsOldFailure) {
  write_manifest("@/bad.txt = run build %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"bad.txt", std::unexpected(exit_status_error(1))}};
  const BuildDirectoryTree tree(source, failing(runs, failures));
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());
  EXPECT_EQ(tree.status_report(),
            "@/bad.txt failed (exit 1): run build %out\n");

  write_manifest("@/bad.txt = run rebuild %out\n");
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(tree.status_report(),
            "@/bad.txt failed (exit 1): run rebuild %out\n");
}

// An output blamed on one it read that failed is reported in full once that
// one builds, since the blame no longer explains it.
TEST_F(BuildDirectoryTreeTest, AnInputThatBuildsTakesNoMoreBlame) {
  write_manifest(
      "@/copy.txt = copy @/original.txt\n"
      "@/original.txt = run build %out\n");

  int runs = 0;
  std::unordered_map<Path, BuildResult> failures = {
      {"original.txt", std::unexpected(exit_status_error(3))}};
  const BuildDirectoryTree tree(source, failing(runs, failures));
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "copy.txt").has_value());
  EXPECT_EQ(tree.status_report(),
            "@/copy.txt failed because @/original.txt failed\n"
            "@/original.txt failed (exit 3): run build %out\n");

  failures.clear();
  EXPECT_EQ(read_output(tree, "original.txt"), "built");
  EXPECT_EQ(tree.status_report(),
            "@/copy.txt failed (exit 3): copy @/original.txt\n");
}

// A build of a command that was changed while it ran - a rebuild nobody
// waited on, so not abandoned - says nothing of the command now: its failure
// is not kept, and the output - watched, as it was opened - builds with its new
// command, which has never failed.
TEST_F(BuildDirectoryTreeTest, AFailureOfACommandSinceChangedIsNotKept) {
  source.write_file("input.txt", "v1");
  write_manifest("@/out.txt = run old %out\n");

  const DeferredRunner builds;
  std::vector<std::string> failures;
  const BuildDirectoryTree tree(
      source, builds.runner(), {}, nullptr,
      [&failures](const std::string& failure) { failures.push_back(failure); });
  std::thread reader([&tree] {
    EXPECT_TRUE(DirectoryTreeUtil::open(tree, "out.txt").has_value());
  });
  ASSERT_TRUE(builds.wait_for_runs(1));
  builds.complete(
      BuildOutput{.content = std::string("old"), .inputs = {"input.txt"}});
  reader.join();

  source.write_file("input.txt", "v2");
  ASSERT_TRUE(builds.wait_for_runs(2));
  write_manifest("@/out.txt = run new %out\n");
  builds.complete(std::unexpected(BuildFailure(
      exit_status_error(1), {"input.txt"}, "the old one broke\n")));

  ASSERT_TRUE(builds.wait_for_runs(3));
  EXPECT_EQ(tree.status_report(), "@/out.txt building: run new %out\n");
  // What happened is still told, as it happened.
  EXPECT_EQ(failures,
            std::vector<std::string>{"@/out.txt failed (exit 1): run old %out\n"
                                     "    the old one broke\n"});
  builds.complete(built("new"));
  EXPECT_EQ(tree.status_report(), "");
}

// A rule changed from `status` to a command is built at once under
// `--build=all`, as a new rule would be.
TEST_F(BuildDirectoryTreeTest, ARuleChangedFromStatusIsBuiltWhenAllAre) {
  write_manifest("@/out.txt = status\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}), {},
                                nullptr, {}, BuildMode::all);
  tree.start();
  EXPECT_EQ(runs, 0);

  write_manifest("@/out.txt = run build %out\n");
  EXPECT_EQ(runs, 1);
  EXPECT_EQ(output_size(tree, "out.txt"), std::string("build 1").size());
}

// A rule changed to `status` while its build runs stops showing as building
// at once, and that build ending - however it ends - changes nothing.
TEST_F(BuildDirectoryTreeTest, ARuleChangedToStatusMidBuildLeavesTheReport) {
  write_manifest(
      "@/status.txt = status\n"
      "@/out.txt = run build %out\n");

  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());
  std::thread reader([&tree] {
    EXPECT_FALSE(DirectoryTreeUtil::open(tree, "out.txt").has_value());
  });
  ASSERT_TRUE(builds.wait_for_runs(1));
  EXPECT_EQ(read_output(tree, "status.txt"),
            "@/out.txt building: run build %out\n");

  write_manifest(
      "@/status.txt = status\n"
      "@/out.txt = status\n");
  EXPECT_EQ(read_output(tree, "status.txt"), "");
  builds.complete(std::unexpected(exit_status_error(1)));
  reader.join();
  EXPECT_EQ(read_output(tree, "status.txt"), "");
  EXPECT_EQ(read_output(tree, "out.txt"), "");
  EXPECT_EQ(builds.runs(), 1);
}

// A build waiting its turn whose rule goes leaves the report with it.
TEST_F(BuildDirectoryTreeTest, AStatusOutputForgetsAWaitingBuildWhoseRuleWent) {
  write_manifest(
      "@/a.txt = run build a %out\n"
      "@/b.txt = run build b %out\n");

  exec::static_thread_pool threads(1);
  BuildQueue queue(1, threads.get_scheduler());
  BuildCoordinator coordinator(permits_from(queue), BuildProcessTracker::none(),
                               threads.get_scheduler());
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner(), coordinator, {},
                                nullptr, {}, BuildMode::all);
  tree.start();
  ASSERT_TRUE(builds.wait_for_runs(1));
  EXPECT_EQ(tree.status_report(),
            "@/a.txt building: run build a %out\n"
            "@/b.txt waiting to build: run build b %out\n");

  write_manifest("@/a.txt = run build a %out\n");
  EXPECT_EQ(tree.status_report(), "@/a.txt building: run build a %out\n");
  builds.complete(built("a"));
  EXPECT_EQ(tree.status_report(), "");
}

// A subscriber told that the report changed may read it at once, from within
// its callback, without waiting on the tree for good - and, having read it,
// hears of the next change, so one that reads only when told sees each change
// through to the last.
TEST_F(BuildDirectoryTreeTest, AStatusOutputCanBeReadWhenItIsAnnounced) {
  write_manifest(
      "@/status.txt = status\n"
      "@/bad.txt = run build %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"bad.txt", std::unexpected(exit_status_error(1))}};
  const BuildDirectoryTree tree(source, failing(runs, failures));
  std::vector<std::string> seen;
  const Subscription subscription =
      tree.subscribe_to_changes([&](const DirectoryTreeDiff& diff) {
        if (diff.changes(Path("status.txt"))) {
          seen.push_back(read_output(tree, "status.txt"));
        }
      });

  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());
  EXPECT_EQ(seen, (std::vector<std::string>{
                      "@/bad.txt waiting to build: run build %out\n",
                      "@/bad.txt building: run build %out\n",
                      "@/bad.txt failed (exit 1): run build %out\n"}));
}

// A change that comes while another is being announced - a second build
// failing as the first's failure is being read - is announced in turn once
// the reader has read the first, so it is not left behind.
TEST_F(BuildDirectoryTreeTest, AStatusChangeDuringAnAnnouncementIsAnnounced) {
  write_manifest(
      "@/status.txt = status\n"
      "@/a.txt = run build a %out\n"
      "@/b.txt = run build b %out\n");

  exec::static_thread_pool threads(4);
  BuildCoordinator coordinator(unlimited_permits(), BuildProcessTracker::none(),
                               threads.get_scheduler());
  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner(), coordinator);
  std::thread a([&tree] {
    EXPECT_FALSE(DirectoryTreeUtil::open(tree, "a.txt").has_value());
  });
  ASSERT_TRUE(builds.wait_for_runs(1));
  std::thread b([&tree] {
    EXPECT_FALSE(DirectoryTreeUtil::open(tree, "b.txt").has_value());
  });
  ASSERT_TRUE(builds.wait_for_runs(2));
  read_output(tree, "status.txt");

  std::mutex mutex;
  std::vector<std::string> seen;
  bool held = false;
  const Subscription subscription =
      tree.subscribe_to_changes([&](const DirectoryTreeDiff& diff) {
        if (!diff.changes(Path("status.txt"))) {
          return;
        }
        // The first time a's failure is announced, b fails before the
        // announcement is read.
        if (!std::exchange(held, true)) {
          builds.complete(std::unexpected(exit_status_error(2)));
          EXPECT_TRUE(eventually([&tree] {
            return tree.status_report().contains("@/b.txt failed");
          }));
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        std::string report = read_output(tree, "status.txt");
        const std::lock_guard lock(mutex);
        seen.push_back(std::move(report));
      });

  builds.complete(std::unexpected(exit_status_error(1)));
  a.join();
  b.join();
  const std::string report =
      "@/a.txt failed (exit 1): run build a %out\n"
      "@/b.txt failed (exit 2): run build b %out\n";
  ASSERT_TRUE(eventually([&] {
    const std::lock_guard lock(mutex);
    return !seen.empty() && seen.back() == report;
  }));
  EXPECT_EQ(read_output(tree, "status.txt"), report);
}

// A subscriber to one tree reading another tree's `status` output from its
// callback reads it as any other reader would, bringing it up to date.
TEST_F(BuildDirectoryTreeTest,
       AStatusOutputReadFromAnotherTreesCallbackIsFresh) {
  InMemoryDirectoryTree other_source;
  other_source.write_file("build.makebelieve",
                          "@/status.txt = status\n"
                          "@/x.txt = run build x %out\n"
                          "@/y.txt = run build y %out\n");
  write_manifest(
      "@/status.txt = status\n"
      "@/a.txt = run build a %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"a.txt", std::unexpected(exit_status_error(1))},
      {"x.txt", std::unexpected(exit_status_error(1))},
      {"y.txt", std::unexpected(exit_status_error(1))}};
  const BuildDirectoryTree other(other_source, failing(runs, failures));
  const BuildDirectoryTree tree(source, failing(runs, failures));

  // x's failure is announced; y's, unread since, is not yet written.
  read_output(other, "status.txt");
  EXPECT_FALSE(DirectoryTreeUtil::open(other, "x.txt").has_value());
  EXPECT_FALSE(DirectoryTreeUtil::open(other, "y.txt").has_value());

  std::vector<std::string> seen;
  const Subscription subscription =
      tree.subscribe_to_changes([&](const DirectoryTreeDiff& diff) {
        if (diff.changes(Path("status.txt"))) {
          seen.push_back(read_output(other, "status.txt"));
        }
      });
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "a.txt").has_value());

  const std::string report =
      "@/x.txt failed (exit 1): run build x %out\n"
      "@/y.txt failed (exit 1): run build y %out\n";
  ASSERT_FALSE(seen.empty());
  EXPECT_EQ(seen.back(), report);
  EXPECT_EQ(read_output(other, "status.txt"), report);
}

// Two trees whose subscribers each read the other's `status` output as they
// are told of a change to their own wait on neither, even when both are told
// at once.
TEST_F(BuildDirectoryTreeTest, TreesReadingEachOthersStatusDoNotDeadlock) {
  InMemoryDirectoryTree other_source;
  other_source.write_file("build.makebelieve",
                          "@/status.txt = status\n"
                          "@/x.txt = run build x %out\n");
  write_manifest(
      "@/status.txt = status\n"
      "@/a.txt = run build a %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"a.txt", std::unexpected(exit_status_error(1))},
      {"x.txt", std::unexpected(exit_status_error(1))}};
  std::mutex runs_mutex;
  const auto runner = [&](const Command& command) {
    {
      const std::lock_guard lock(runs_mutex);
      ++runs;
    }
    return TestSupportUtil::finished(failures.at(command.output));
  };
  const BuildDirectoryTree tree(source, runner);
  const BuildDirectoryTree other(other_source, runner);

  // Each subscriber, told of its tree's first change, waits until the other is
  // told of its own too - holding whatever it holds - and only then reads the
  // other tree's `status` output.
  std::mutex mutex;
  std::condition_variable told;
  int arrived = 0;
  const auto meet_then_read = [&](const BuildDirectoryTree& them) {
    {
      std::unique_lock lock(mutex);
      ++arrived;
      told.notify_all();
      told.wait_for(lock, std::chrono::seconds(10),
                    [&] { return arrived >= 2; });
    }
    read_output(them, "status.txt");
  };
  bool tree_told = false;
  bool other_told = false;
  const Subscription a_subscription =
      tree.subscribe_to_changes([&](const DirectoryTreeDiff& diff) {
        if (diff.changes(Path("status.txt")) &&
            !std::exchange(tree_told, true)) {
          meet_then_read(other);
        }
      });
  const Subscription x_subscription =
      other.subscribe_to_changes([&](const DirectoryTreeDiff& diff) {
        if (diff.changes(Path("status.txt")) &&
            !std::exchange(other_told, true)) {
          meet_then_read(tree);
        }
      });

  auto a = std::async(std::launch::async, [&] {
    return DirectoryTreeUtil::open(tree, "a.txt").has_value();
  });
  auto x = std::async(std::launch::async, [&] {
    return DirectoryTreeUtil::open(other, "x.txt").has_value();
  });
  ASSERT_EQ(a.wait_for(std::chrono::seconds(30)), std::future_status::ready);
  ASSERT_EQ(x.wait_for(std::chrono::seconds(30)), std::future_status::ready);
  EXPECT_FALSE(a.get());
  EXPECT_FALSE(x.get());
  EXPECT_EQ(read_output(tree, "status.txt"),
            "@/a.txt failed (exit 1): run build a %out\n");
  EXPECT_EQ(read_output(other, "status.txt"),
            "@/x.txt failed (exit 1): run build x %out\n");
}

// A build that counts a change to the status just as the last `status` rule
// goes - before writing it - finds nothing left to bring up to date, and
// finishes.
TEST_F(BuildDirectoryTreeTest, RemovingTheLastStatusRuleMidAnnouncementIsFine) {
  write_manifest(
      "@/status.txt = status\n"
      "@/bad.txt = run build %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"bad.txt", std::unexpected(exit_status_error(1))}};
  const BuildDirectoryTree tree(source, failing(runs, failures));
  BuildDirectoryTreeTestUtil::before_next_status_write(
      [this] { write_manifest("@/bad.txt = run build %out\n"); });

  auto opened = std::async(std::launch::async, [&tree] {
    return DirectoryTreeUtil::open(tree, "bad.txt").has_value();
  });
  ASSERT_EQ(opened.wait_for(std::chrono::seconds(10)),
            std::future_status::ready);
  EXPECT_FALSE(opened.get());
  EXPECT_FALSE(tree.status_sync("status.txt").has_value());
}

// An output that read one whose rule becomes `status` read something else
// now, so is rebuilt, reading the report.
TEST_F(BuildDirectoryTreeTest, AReaderOfARuleChangedToStatusIsRebuilt) {
  write_manifest(
      "@/a.txt = capture build\n"
      "@/b.txt = copy @/a.txt\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures;
  const BuildDirectoryTree tree(source, failing(runs, failures));
  EXPECT_EQ(read_output(tree, "b.txt"), "built");

  // Its rebuild copies the report as it is then, which shows that rebuild.
  write_manifest(
      "@/a.txt = status\n"
      "@/b.txt = copy @/a.txt\n");
  EXPECT_EQ(read_output(tree, "b.txt"), "@/b.txt building: copy @/a.txt\n");
}

// A command that read a failed output may have dealt with that and failed for
// a reason of its own, so its own error is kept, with the output it read named
// beside it - unlike a copy of a failed output, whose only reason that is.
TEST_F(BuildDirectoryTreeTest, AFailureThatReadAFailedOutputKeepsItsOwnError) {
  write_manifest(
      "@/a.txt = run build a %out\n"
      "@/b.txt = run build b %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"a.txt", std::unexpected(exit_status_error(1))},
      {"b.txt",
       std::unexpected(BuildFailure(exit_status_error(2), {Path("@") / "a.txt"},
                                    "b broke on its own\n"))}};
  const BuildDirectoryTree tree(source, failing(runs, failures));
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "a.txt").has_value());
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "b.txt").has_value());
  EXPECT_EQ(tree.status_report(),
            "@/a.txt failed (exit 1): run build a %out\n"
            "@/b.txt failed (exit 2; it read @/a.txt, which failed): run build "
            "b %out\n"
            "    b broke on its own\n");
}

// A build under way is reported with the command it runs, not one its rule
// was changed to meanwhile - until that one starts. Nothing waits on this
// rebuild, so it is not abandoned.
TEST_F(BuildDirectoryTreeTest, AStatusOutputShowsTheCommandThatIsRunning) {
  source.write_file("input.txt", "v1");
  write_manifest("@/out.txt = run old %out\n");

  const DeferredRunner builds;
  const BuildDirectoryTree tree(source, builds.runner());
  const auto result = [](std::string bytes) {
    return BuildOutput{.content = std::move(bytes), .inputs = {"input.txt"}};
  };
  std::thread reader([&tree] {
    EXPECT_TRUE(DirectoryTreeUtil::open(tree, "out.txt").has_value());
  });
  ASSERT_TRUE(builds.wait_for_runs(1));
  builds.complete(result("old"));
  reader.join();

  source.write_file("input.txt", "v2");
  ASSERT_TRUE(builds.wait_for_runs(2));
  write_manifest("@/out.txt = run new %out\n");
  EXPECT_EQ(tree.status_report(), "@/out.txt building: run old %out\n");

  builds.complete(result("old"));
  ASSERT_TRUE(builds.wait_for_runs(3));
  EXPECT_EQ(tree.status_report(), "@/out.txt building: run new %out\n");
  builds.complete(built("new"));
  EXPECT_EQ(tree.status_report(), "");
}

// A `status` output added by an edit holds the report at once - before
// anything opens it - rather than an unbuilt output's placeholder.
TEST_F(BuildDirectoryTreeTest, AStatusOutputAddedLaterHoldsTheReportAtOnce) {
  write_manifest("@/bad.txt = run build %out\n");

  int runs = 0;
  const std::unordered_map<Path, BuildResult> failures = {
      {"bad.txt", std::unexpected(exit_status_error(1))}};
  const BuildDirectoryTree tree(source, failing(runs, failures));
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "bad.txt").has_value());

  write_manifest(
      "@/bad.txt = run build %out\n"
      "@/status.txt = status\n");
  const std::string report = "@/bad.txt failed (exit 1): run build %out\n";
  EXPECT_EQ(output_size(tree, "status.txt"), report.size());
  EXPECT_EQ(DirectoryTreeUtil::read(tree, "status.txt", 0, 1024), report);
}

// Nor does building every output build the report, which nobody builds.
TEST_F(BuildDirectoryTreeTest, MaterializingAllLeavesAStatusOutputAlone) {
  write_manifest("@/status.txt = status\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}), {},
                                nullptr, {}, BuildMode::all);
  tree.start();
  EXPECT_EQ(output_size(tree, "status.txt"), 0U);
  EXPECT_EQ(runs, 0);
}

// Builds share a pool of rows in the trace: one row each while they overlap,
// and a row goes back in the pool for the next build once its own span is
// closed.
TEST_F(BuildDirectoryTreeTracingTest, BuildsShareRowsInTheTrace) {
  write_manifest(
      "@/a.txt = run build a %out\n"
      "@/b.txt = run build b %out\n"
      "@/c.txt = run build c %out\n");

  const DeferredRunner runner;
  const BuildDirectoryTree tree(source, runner.runner());

  // Two builds at once, so they cannot share a row.
  std::thread first([&tree] {
    EXPECT_TRUE(
        makebelieve::DirectoryTreeUtil::open(tree, "a.txt").has_value());
  });
  std::thread second([&tree] {
    EXPECT_TRUE(
        makebelieve::DirectoryTreeUtil::open(tree, "b.txt").has_value());
  });
  ASSERT_TRUE(runner.wait_for_runs(2));
  runner.complete(built("one"));
  runner.complete(built("two"));
  first.join();
  second.join();

  // Both rows are free again, so a third build takes one rather than adding to
  // them.
  std::thread third([&tree] {
    EXPECT_TRUE(
        makebelieve::DirectoryTreeUtil::open(tree, "c.txt").has_value());
  });
  ASSERT_TRUE(runner.wait_for_runs(3));
  runner.complete(built("three"));
  third.join();

  // Two rows were needed for the builds that overlapped, and the third build
  // took one of them back rather than making another.
  const std::string trace = tracer.snapshot();
  std::size_t rows = 0;
  for (std::size_t at = trace.find(R"("args":{"name":"build"})");
       at != std::string::npos;
       at = trace.find(R"("args":{"name":"build"})", at + 1)) {
    ++rows;
  }
  EXPECT_EQ(rows, 2U) << trace;
}

// A failed output can be opened again before the failure's own span is closed:
// each build closes the span it began, on the row it began it on.
TEST_F(BuildDirectoryTreeTracingTest, ARetryLeavesTheFailedBuildsRowAlone) {
  write_manifest("@/a.txt = run build %out\n");

  const DeferredRunner runner;
  const BuildDirectoryTree* opened = nullptr;
  std::thread retry;
  bool retrying = false;
  const BuildDirectoryTree tree(
      source, runner.runner(), {}, nullptr, [&](const std::string&) {
        // Told once the output may build again, but before its span is closed.
        retry = std::thread([&opened] {
          EXPECT_TRUE(DirectoryTreeUtil::open(*opened, "a.txt").has_value());
        });
        retrying = runner.wait_for_runs(2);
      });
  opened = &tree;

  std::thread first([&tree] {
    EXPECT_FALSE(DirectoryTreeUtil::open(tree, "a.txt").has_value());
  });
  EXPECT_TRUE(runner.wait_for_runs(1));
  runner.complete(std::unexpected(std::make_error_code(std::errc::io_error)));
  first.join();
  ASSERT_TRUE(retry.joinable());
  EXPECT_TRUE(retrying);
  // The retry is still under way, so only the failure's span has closed.
  const auto spans = [this](std::string_view phase) {
    const std::string trace = tracer.snapshot();
    std::size_t count = 0;
    for (std::size_t at = trace.find(phase); at != std::string::npos;
         at = trace.find(phase, at + 1)) {
      ++count;
    }
    return count;
  };
  EXPECT_EQ(spans(R"("ph":"B")"), 2U) << tracer.snapshot();
  EXPECT_EQ(spans(R"("ph":"E")"), 1U) << tracer.snapshot();
  runner.complete(built("fixed"));
  retry.join();
  EXPECT_EQ(spans(R"("ph":"E")"), 2U) << tracer.snapshot();
}

// Reading the trace rewrites it; announcing that would have a watcher that
// rereads changed files reread the trace forever. Adding the output is still
// announced.
TEST_F(BuildDirectoryTreeTracingTest, RewritingATracingOutputIsNotAnnounced) {
  write_manifest("@/output.txt = run build %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });

  write_manifest(
      "@/output.txt = run build %out\n"
      "@/trace.json = tracing\n");
  // It appearing changes the root's entries too.
  EXPECT_EQ(changed, (std::vector<Path>{"", "trace.json"}));

  changed.clear();
  read_output(tree, "trace.json");
  read_output(tree, "trace.json");
  read_output(tree, "output.txt");
  ASSERT_EQ(changed.size(), 1U);
  EXPECT_EQ(changed[0], Path("output.txt"));
}

#if defined(_WIN32) || defined(__linux__)
// End to end: a real watched source, real shell builds, and real tracing.
// Editing a traced input on disk rebuilds the output that read it, with no one
// re-reading it. Guarded to the platforms where tracing is wired up.
TEST_F(BuildDirectoryTreeTest, RebuildsThroughRealTracingWhenAnInputChanges) {
  using namespace std::chrono_literals;

  write_input("input.txt", "v1");
  // `cmake -E copy` reads input.txt (which the tracer sees) into %out.
  std::ofstream(work / "build.makebelieve", std::ios::binary)
      << "@/output.txt = run cmake -E copy input.txt %out\n";

  const RealDirectoryTree real_source(work, io);
  const BuildDirectoryTree tree(real_source, shell());

  // First read builds it and traces input.txt as a dependency.
  EXPECT_EQ(read_output(tree, "output.txt"), "v1");

  // Change the input on disk; the watcher notices and the output rebuilds. That
  // is asynchronous (it runs on the watcher thread), so poll for it.
  write_input("input.txt", "v2-changed");

  std::string content;
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  do {
    std::this_thread::sleep_for(50ms);
    content = read_output(tree, "output.txt");
  } while (content != "v2-changed" &&
           std::chrono::steady_clock::now() < deadline);

  EXPECT_EQ(content, "v2-changed");
}

// End to end: a `copy` rule reports the file it names as its input, so the
// output rebuilds when that file changes - with no command tracing involved.
TEST_F(BuildDirectoryTreeTest, RebuildsACopyWhenItsSourceChanges) {
  using namespace std::chrono_literals;

  write_input("input.txt", "v1");
  std::ofstream(work / "build.makebelieve", std::ios::binary)
      << "@/output.txt = copy input.txt\n";

  const RealDirectoryTree real_source(work, io);
  const BuildDirectoryTree tree(real_source, shell());

  EXPECT_EQ(read_output(tree, "output.txt"), "v1");

  // A copy builds in microseconds, so this gets here well before the watcher
  // has finished arming and a single write could go unseen; keep rewriting the
  // input until the rebuild it triggers lands.
  std::string content;
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  do {
    write_input("input.txt", "v2-changed");
    std::this_thread::sleep_for(50ms);
    content = read_output(tree, "output.txt");
  } while (content != "v2-changed" &&
           std::chrono::steady_clock::now() < deadline);

  EXPECT_EQ(content, "v2-changed");
}

// End to end: editing build.makebelieve on disk reloads the rules.
TEST_F(BuildDirectoryTreeTest, ReloadsTheManifestWhenItChangesOnDisk) {
  using namespace std::chrono_literals;

  std::ofstream(work / "build.makebelieve", std::ios::binary)
      << "@/old.txt = run cmake -E echo_append old > %out\n";

  const RealDirectoryTree real_source(work, io);
  const BuildDirectoryTree tree(real_source, shell());
  ASSERT_TRUE(tree.status_sync("old.txt").has_value());

  // The watcher arms asynchronously, so a single early write can go unseen;
  // keep rewriting the manifest until the change is picked up.
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  while ((tree.status_sync("old.txt").has_value() ||
          !tree.status_sync("new.txt").has_value()) &&
         std::chrono::steady_clock::now() < deadline) {
    std::ofstream(work / "build.makebelieve", std::ios::binary)
        << "@/new.txt = run cmake -E echo_append new > %out\n";
    std::this_thread::sleep_for(100ms);
  }

  EXPECT_FALSE(tree.status_sync("old.txt").has_value());
  EXPECT_EQ(read_output(tree, "new.txt"), "new");
}
#endif

// A wildcard rule declares one output per source file its pattern matches,
// each built by the command with that file's stem in place of every `*`.
TEST_F(BuildDirectoryTreeTest, AWildcardDeclaresAnOutputPerMatchingSource) {
  source.make_directory("src");
  source.make_directory("src/nested.md");
  source.write_file("src/a.md", "a");
  source.write_file("src/b.md", "b");
  source.write_file("src/c.txt", "c");
  write_manifest("@/out/$n.html = run render src/*{n}.md %out\n");

  const BuildDirectoryTree tree(source, [](Command command) {
    return TestSupportUtil::finished(built(command.text));
  });

  const auto out = tree.ls_sync("out");
  ASSERT_TRUE(out.has_value());
  std::vector<Path> names;
  for (const TreeEntry& entry : *out) {
    names.push_back(entry.path);
  }
  std::ranges::sort(names);
  EXPECT_EQ(names, (std::vector<Path>{"out/a.html", "out/b.html"}));
  EXPECT_EQ(read_output(tree, "out/b.html"), "render src/b.md %out");
}

// The outputs follow the source files as they come and go, and those that
// stay keep what was built.
TEST_F(BuildDirectoryTreeTest, AWildcardFollowsItsSourceFiles) {
  write_manifest("@/out/$n.html = run render src/*{n}.md %out\n");

  int runs = 0;
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}));
  EXPECT_FALSE(tree.status_sync("out").has_value());

  // The directory itself arrives after the tree does.
  source.make_directory("src");
  source.write_file("src/a.md", "a");
  EXPECT_EQ(read_output(tree, "out/a.html"), "build 1");

  source.write_file("src/b.md", "b");
  EXPECT_EQ(output_size(tree, "out/b.html"), 1U);
  EXPECT_EQ(read_output(tree, "out/a.html"), "build 1");
  EXPECT_EQ(runs, 1);

  source.remove("src/a.md");
  EXPECT_FALSE(tree.status_sync("out/a.html").has_value());
  EXPECT_TRUE(tree.status_sync("out/b.html").has_value());

  source.remove("src/b.md");
  EXPECT_FALSE(tree.status_sync("out").has_value());
}

// Captures can lay source files out differently, making the directories the
// outputs are in from what they captured. A path no file maps to is not an
// output, even if it would parse.
TEST_F(BuildDirectoryTreeTest, APatternLaysOutWhatItCaptured) {
  source.make_directory("posts");
  source.write_file("posts/2024-01-02-my-post.md", "post");
  source.write_file("posts/2024-01-02-x-post.md", "post");
  write_manifest(
      "@/$year/$month/$day/$name.html = run pandoc "
      "posts/*{year}-*{month}-*{day}-*{name}.md -o %out\n");

  const BuildDirectoryTree tree(source, [](Command command) {
    return TestSupportUtil::finished(built(command.text));
  });
  EXPECT_EQ(read_output(tree, "2024/01/02/my-post.html"),
            "pandoc posts/2024-01-02-my-post.md -o %out");
  EXPECT_TRUE(tree.status_sync("2024/01/02/x-post.html").has_value());
  EXPECT_FALSE(tree.status_sync("2024/01/02-x/post.html").has_value());
}

// A `**` capture reaches into every directory beneath the literal start of its
// pattern, following files as they arrive anywhere there.
TEST_F(BuildDirectoryTreeTest, APatternReachesIntoSubdirectories) {
  source.make_directory("content");
  source.make_directory("content/blog");
  source.write_file("content/blog/intro.md", "intro");
  source.write_file("content/top.md", "top");
  write_manifest("@/$dir/index/$name.html = copy content/**{dir}/*{name}.md\n");

  const BuildDirectoryTree tree(source, [](Command command) {
    return TestSupportUtil::finished(built(command.text));
  });
  EXPECT_EQ(read_output(tree, "blog/index/intro.html"),
            "content/blog/intro.md");
  EXPECT_FALSE(tree.status_sync("index").has_value());

  source.make_directory("content/blog/2024");
  source.write_file("content/blog/2024/new.md", "new");
  EXPECT_TRUE(tree.status_sync("blog/2024/index/new.html").has_value());

  source.remove("content/blog/2024/new.md");
  EXPECT_FALSE(tree.status_sync("blog/2024").has_value());
  EXPECT_TRUE(tree.status_sync("blog/index/intro.html").has_value());
}

// A wildcard over outputs matches whatever is declared, including what other
// wildcards declare, and follows it as that changes.
TEST_F(BuildDirectoryTreeTest, AWildcardMatchesOtherOutputs) {
  source.make_directory("src");
  source.write_file("src/a.txt", "a");
  write_manifest(
      "@/site/$n.html = run pandoc @/gen/*{n}.md -o %out\n"
      "@/copy/$n.html = copy @/site/*{n}.html\n"
      "@/gen/$n.md = capture render src/*{n}.txt\n"
      "@/gen/other.txt = capture echo other\n");

  const BuildDirectoryTree tree(source, [](Command command) {
    return TestSupportUtil::finished(built(command.text));
  });

  EXPECT_EQ(read_output(tree, "site/a.html"), "pandoc @/gen/a.md -o %out");
  EXPECT_EQ(read_output(tree, "copy/a.html"), "pandoc @/gen/a.md -o %out");
  EXPECT_FALSE(tree.status_sync("site/other.html").has_value());

  source.write_file("src/b.txt", "b");
  EXPECT_TRUE(tree.status_sync("copy/b.html").has_value());

  source.remove("src/a.txt");
  EXPECT_FALSE(tree.status_sync("gen/a.md").has_value());
  EXPECT_FALSE(tree.status_sync("site/a.html").has_value());
  EXPECT_FALSE(tree.status_sync("copy/a.html").has_value());
  EXPECT_TRUE(tree.status_sync("copy/b.html").has_value());
}

// The error of opening @a path in @a tree, or no error if it opens.
std::error_code open_error(const BuildDirectoryTree& tree, const Path& path) {
  const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
      opened = DirectoryTreeUtil::open(tree, path);
  return opened.has_value() ? std::error_code() : opened.error();
}

// A path that a wildcard and a simple rule both produce fails, with no rule
// taking precedence, for as long as the source file making the wildcard
// produce it exists. Nothing builds it meanwhile, and every other path is
// left alone.
TEST_F(BuildDirectoryTreeTest, AConflictComesAndGoesWithItsSourceFile) {
  source.make_directory("src");
  source.write_file("src/about.md", "about");
  write_manifest(
      "@/site/$n.html = run pandoc src/*{n}.md -o %out\n"
      "@/site/index.html = run ./gen.sh\n");

  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  EXPECT_EQ(read_output(tree, "site/index.html"), "ran ./gen.sh");

  source.write_file("src/index.md", "index");
  EXPECT_EQ(open_error(tree, "site/index.html"), std::errc::io_error);
  // Still there, with only its placeholder.
  EXPECT_EQ(output_size(tree, "site/index.html"), 1U);
  EXPECT_EQ(read_output(tree, "site/about.html"),
            "ran pandoc src/about.md -o %out");
  EXPECT_EQ(
      tree.status_report(),
      "@/site/index.html is claimed by more than one rule:\n"
      "    build.makebelieve:1: @/site/$n.html = run pandoc src/*{n}.md -o "
      "%out (matching src/index.md)\n"
      "    build.makebelieve:2: @/site/index.html = run ./gen.sh\n");
  EXPECT_EQ(commands, (std::vector<std::string>{
                          "./gen.sh", "pandoc src/about.md -o %out"}));

  source.remove("src/index.md");
  EXPECT_EQ(tree.status_report(), "");
  EXPECT_EQ(read_output(tree, "site/index.html"), "ran ./gen.sh");
  EXPECT_EQ(commands.size(), 3U);
}

// Two wildcards may share an output pattern: only the names both produce
// conflict, each naming the source file that made its wildcard produce it.
TEST_F(BuildDirectoryTreeTest, WildcardsConflictOnlyWhereBothProduceAPath) {
  source.make_directory("src");
  source.write_file("src/a.js", "a");
  source.write_file("src/b.ts", "b");
  source.write_file("src/c.js", "c");
  source.write_file("src/c.ts", "c");
  write_manifest(
      "@/src/$n.js = copy src/*{n}.js\n"
      "@/src/$n.js = run esbuild src/*{n}.ts --outfile=%out\n");

  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  EXPECT_EQ(read_output(tree, "src/a.js"), "ran src/a.js");
  EXPECT_EQ(read_output(tree, "src/b.js"),
            "ran esbuild src/b.ts --outfile=%out");
  EXPECT_EQ(open_error(tree, "src/c.js"), std::errc::io_error);
  EXPECT_EQ(tree.status_report(),
            "@/src/c.js is claimed by more than one rule:\n"
            "    build.makebelieve:1: @/src/$n.js = copy src/*{n}.js (matching "
            "src/c.js)\n"
            "    build.makebelieve:2: @/src/$n.js = run esbuild src/*{n}.ts "
            "--outfile=%out (matching src/c.ts)\n");
  EXPECT_EQ(commands.size(), 2U);
}

// A wildcard over outputs can produce a path another rule does too. A copy of
// it fails as a copy of any failing output does.
TEST_F(BuildDirectoryTreeTest, AWildcardOverOutputsCanConflict) {
  source.make_directory("src");
  source.write_file("src/a.txt", "a");
  source.write_file("src/index.txt", "index");
  write_manifest(
      "@/gen/$n.md = capture render src/*{n}.txt\n"
      "@/site/$n.html = run pandoc @/gen/*{n}.md -o %out\n"
      "@/site/index.html = run ./index.sh\n"
      "@/copy.html = copy @/site/index.html\n");

  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  EXPECT_EQ(read_output(tree, "site/a.html"), "ran pandoc @/gen/a.md -o %out");
  EXPECT_EQ(open_error(tree, "site/index.html"), std::errc::io_error);
  EXPECT_EQ(open_error(tree, "copy.html"), std::errc::io_error);
  EXPECT_EQ(
      tree.status_report(),
      "@/site/index.html is claimed by more than one rule:\n"
      "    build.makebelieve:2: @/site/$n.html = run pandoc @/gen/*{n}.md -o "
      "%out (matching @/gen/index.md)\n"
      "    build.makebelieve:3: @/site/index.html = run ./index.sh\n"
      "@/copy.html failed because @/site/index.html failed\n");

  // Resolved, the copy is retried along with it.
  source.remove("src/index.txt");
  EXPECT_EQ(read_output(tree, "copy.html"), "ran ./index.sh");
  EXPECT_EQ(tree.status_report(), "");
}

// A rule that would make a file of a directory another rule's output is in
// conflicts with that output, which fails while the directory stays one.
TEST_F(BuildDirectoryTreeTest, AFileWhereADirectoryIsNeededConflicts) {
  source.make_directory("src");
  source.write_file("src/a.foo", "a");
  write_manifest(
      "@/out/$n.foo = copy src/*{n}.foo\n"
      "@/out/x.foo/y = run b\n");

  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  EXPECT_EQ(read_output(tree, "out/x.foo/y"), "ran b");

  source.write_file("src/x.foo", "x");
  EXPECT_EQ(open_error(tree, "out/x.foo/y"), std::errc::io_error);
  const auto directory = tree.status_sync("out/x.foo");
  ASSERT_TRUE(directory.has_value());
  EXPECT_TRUE(std::holds_alternative<DirectoryInfo>(*directory));
  EXPECT_EQ(read_output(tree, "out/a.foo"), "ran src/a.foo");
  EXPECT_EQ(
      tree.status_report(),
      "@/out/x.foo/y is claimed by more than one rule:\n"
      "    build.makebelieve:1: @/out/$n.foo = copy src/*{n}.foo (matching "
      "src/x.foo; it makes @/out/x.foo a file)\n"
      "    build.makebelieve:2: @/out/x.foo/y = run b\n");

  source.remove("src/x.foo");
  EXPECT_EQ(read_output(tree, "out/x.foo/y"), "ran b");
  EXPECT_EQ(tree.status_report(), "");
}

// Whatever read a path that becomes a conflict, or stops being one, is
// rebuilt as it would be for any other change.
TEST_F(BuildDirectoryTreeTest, AConflictRebuildsWhatReadThePath) {
  source.make_directory("src");
  write_manifest(
      "@/gen/$n.h = copy src/*{n}.h\n"
      "@/gen/config.h = run configure %out\n"
      "@/app = run cc %out\n");

  int app_runs = 0;
  const BuildDirectoryTree tree(source, [&app_runs](Command command) {
    if (command.text != "cc %out") {
      return TestSupportUtil::finished(built(command.text));
    }
    ++app_runs;
    return TestSupportUtil::finished(
        BuildOutput{.content = std::string("app"),
                    .inputs = {Path("@") / "gen" / "config.h"}});
  });
  EXPECT_EQ(read_output(tree, "app"), "app");
  EXPECT_EQ(app_runs, 1);

  source.write_file("src/config.h", "config");
  EXPECT_EQ(app_runs, 2);

  source.remove("src/config.h");
  EXPECT_EQ(app_runs, 3);
}

// The failure handler hears of a conflict once as it starts - from the start,
// even - and again only if the rules claiming the path change.
TEST_F(BuildDirectoryTreeTest, TellsTheBuildFailureHandlerOfEachConflict) {
  source.make_directory("src");
  source.write_file("src/a.md", "a");
  write_manifest(
      "@/site/$n.html = run pandoc src/*{n}.md -o %out\n"
      "@/site/a.html = run ./gen.sh\n"
      "@/site/b.html = copy src/b.html\n"
      "@/site/c.html = copy src/c.html\n");

  std::vector<std::string> reports;
  const BuildDirectoryTree tree(
      source, returning("built"), {}, nullptr,
      [&reports](const std::string& report) { reports.push_back(report); });
  EXPECT_EQ(reports, (std::vector<std::string>{
                         "@/site/a.html is claimed by more than one rule:\n"
                         "    build.makebelieve:1: @/site/$n.html = run pandoc "
                         "src/*{n}.md -o %out (matching src/a.md)\n"
                         "    build.makebelieve:2: @/site/a.html = run "
                         "./gen.sh\n"}));

  // Matched again, but nothing about it changed.
  source.write_file("src/b.md", "b");
  ASSERT_EQ(reports.size(), 2U);
  EXPECT_EQ(
      reports[1],
      "@/site/b.html is claimed by more than one rule:\n"
      "    build.makebelieve:1: @/site/$n.html = run pandoc src/*{n}.md -o "
      "%out (matching src/b.md)\n"
      "    build.makebelieve:3: @/site/b.html = copy src/b.html\n");

  // A third rule claiming it changes what it is claimed by.
  write_manifest(
      "@/site/$n.html = run pandoc src/*{n}.md -o %out\n"
      "@/site/$n.html = copy src/*{n}.md\n"
      "@/site/a.html = run ./gen.sh\n"
      "@/site/b.html = copy src/b.html\n"
      "@/site/c.html = copy src/c.html\n");
  EXPECT_EQ(reports.size(), 4U);

  // Resolving them says nothing.
  source.remove("src/a.md");
  source.remove("src/b.md");
  EXPECT_EQ(reports.size(), 4U);
  EXPECT_EQ(tree.status_report(), "");
}

// Subscribers hear of a path as it becomes a conflict and as it stops being
// one, as either changes what opening it gives.
TEST_F(BuildDirectoryTreeTest, AConflictStartingAndEndingIsAnnounced) {
  source.make_directory("src");
  write_manifest(
      "@/site/$n.html = run pandoc src/*{n}.md -o %out\n"
      "@/site/index.html = run ./gen.sh\n");

  const BuildDirectoryTree tree(source, returning("built"));
  EXPECT_EQ(read_output(tree, "site/index.html"), "built");

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });
  const Path index = Path("site") / "index.html";

  source.write_file("src/index.md", "index");
  EXPECT_EQ(changed, (std::vector<Path>{index}));

  changed.clear();
  source.remove("src/index.md");
  EXPECT_EQ(changed, (std::vector<Path>{index}));
}

// Building everything leaves a conflict alone, and builds it once resolved.
TEST_F(BuildDirectoryTreeTest, MaterializingAllLeavesAConflictUnbuilt) {
  source.make_directory("src");
  source.write_file("src/index.md", "index");
  write_manifest(
      "@/site/$n.html = run pandoc src/*{n}.md -o %out\n"
      "@/site/index.html = run ./gen.sh\n"
      "@/other.txt = run other\n");

  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands), {}, nullptr, {},
                                BuildMode::all);
  tree.start();
  EXPECT_EQ(commands, (std::vector<std::string>{"other"}));

  source.remove("src/index.md");
  EXPECT_EQ(commands, (std::vector<std::string>{"other", "./gen.sh"}));
}

// A file a runner leaves is served from that file, opened, and - with no cache
// to keep it in - deleted at once. An open of it reads on after a rebuild
// replaces it, and is told the size and mtime the tree gave it.
TEST_F(BuildDirectoryTreeTest, ServesTheFileARunnerLeftAndDeletesIt) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");
  int runs = 0;
  const BuildDirectoryTree tree(
      source, counting_into_files(runs, scratch, {"input.txt"}));

  const std::shared_ptr<const OpenedFile> first =
      DirectoryTreeUtil::open(tree, "output.txt").value();
  EXPECT_TRUE(entries_of(scratch).empty());
  const FileInfo info = first->stat().value();
  EXPECT_EQ(info.size, 7U);
  EXPECT_EQ(info.mtime,
            std::get<FileInfo>(*tree.status_sync("output.txt")).mtime);

  source.write_file("input.txt", "v2");
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  EXPECT_TRUE(entries_of(scratch).empty());
  EXPECT_EQ(DirectoryTreeUtil::wait_read(first->read(0, 16)).value(),
            "build 1");
  EXPECT_EQ(first->stat().value().size, info.size);
  EXPECT_EQ(first->stat().value().mtime, info.mtime);
}

// A copy of an output shares what that output was when it copied it, reading
// nothing itself, but is stamped with when it was built.
TEST_F(BuildDirectoryTreeTest, ACopyOfAnOutputSharesItsFile) {
  source.write_file("input.txt", "v1");
  write_manifest("@/a.txt = run build %out\n@/b.txt = copy @/a.txt\n");
  int runs = 0;
  const BuildDirectoryTree tree(
      source, counting_into_files(runs, scratch, {"input.txt"}));

  const std::shared_ptr<const OpenedFile> a =
      DirectoryTreeUtil::open(tree, "a.txt").value();
  const std::shared_ptr<const OpenedFile> b =
      DirectoryTreeUtil::open(tree, "b.txt").value();
  EXPECT_EQ(DirectoryTreeUtil::wait_read(b->read(0, 16)).value(), "build 1");
  EXPECT_EQ(b->stat().value().size, 7U);
  EXPECT_GE(b->stat().value().mtime, a->stat().value().mtime);
  EXPECT_EQ(runs, 1);

  source.write_file("input.txt", "v2");
  EXPECT_EQ(read_output(tree, "b.txt"), "build 2");
  EXPECT_EQ(DirectoryTreeUtil::wait_read(b->read(0, 16)).value(), "build 1");
}

// A file a runner leaves that cannot be opened fails the build, as the reader
// would otherwise get nothing.
TEST_F(BuildDirectoryTreeTest,
       AFileARunnerLeftThatCannotBeOpenedFailsTheBuild) {
  write_manifest("@/output.txt = run build %out\n");
  const BuildDirectoryTree tree(source, [this](Command /*command*/) {
    return TestSupportUtil::finished(
        BuildOutput{.content = scratch / "missing.out", .inputs = {}});
  });
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "output.txt").has_value());
}

// As `BuildDirectoryTreeTest`, keeping builds in a cache that each test can
// close and reopen, as a restart would.
class BuildDirectoryTreeCacheTest : public BuildDirectoryTreeTest {
 protected:
  std::filesystem::path cache_directory = work.string() + ".makebelieve";
  std::optional<BuildCache> cache;

  void SetUp() override {
    BuildDirectoryTreeTest::SetUp();
    std::error_code ignored;
    std::filesystem::remove_all(cache_directory, ignored);
    cache.emplace(cache_directory);
  }

  void TearDown() override {
    cache.reset();
    std::error_code ignored;
    std::filesystem::remove_all(cache_directory, ignored);
    BuildDirectoryTreeTest::TearDown();
  }

  // Builds @a outputs, in that order, with @a runner, in a tree keeping
  // them in the cache, as a run would; then ends that run. Returns what each
  // built.
  std::vector<std::string> first_run(CommandRunner runner,
                                     std::initializer_list<Path> outputs) {
    const BuildDirectoryTree tree(source, std::move(runner), {}, &*cache);
    std::vector<std::string> built;
    for (Path output : outputs) {
      built.push_back(read_output(tree, output));
    }
    return built;
  }

  // Closes the cache and opens it afresh, as the next run would.
  BuildCache& reopen() {
    cache.reset();
    return cache.emplace(cache_directory);
  }

  [[nodiscard]] std::vector<Path> recorded() const {
    std::vector<Path> outputs;
    for (const BuildCache::Record& record : cache->records()) {
      outputs.push_back(record.command.output);
    }
    std::ranges::sort(outputs);
    return outputs;
  }
};

TEST_F(BuildDirectoryTreeCacheTest, ARestartServesWhatWasBuiltWithoutBuilding) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");
  int runs = 0;
  std::chrono::file_clock::time_point built_at;
  {
    const BuildDirectoryTree tree(
        source, counting_with_inputs(runs, {"input.txt"}), {}, &*cache);
    EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
    built_at = std::get<FileInfo>(*tree.status_sync("output.txt")).mtime;
  }

  const BuildDirectoryTree tree(
      source, counting_with_inputs(runs, {"input.txt"}), {}, &reopen());

  // Built already, before anything opens it, and as of when it was built.
  const auto info = tree.status_sync("output.txt");
  ASSERT_TRUE(info.has_value());
  EXPECT_EQ(std::get<FileInfo>(*info).size, 7U);
  EXPECT_EQ(std::get<FileInfo>(*info).mtime, built_at);
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(runs, 1);
}

TEST_F(BuildDirectoryTreeCacheTest, AnInputChangedMeanwhileRebuilds) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");
  int runs = 0;
  EXPECT_EQ(
      first_run(counting_with_inputs(runs, {"input.txt"}), {"output.txt"}),
      (std::vector<std::string>{"build 1"}));

  source.write_file("input.txt", "changed while nothing watched");

  const BuildDirectoryTree tree(
      source, counting_with_inputs(runs, {"input.txt"}), {}, &reopen());
  EXPECT_EQ(output_size(tree, "output.txt"), 1U);
  EXPECT_TRUE(recorded().empty());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
}

// Content built from an input since edited is not recorded as built from what
// that input holds now, so a restart does not serve it.
TEST_F(BuildDirectoryTreeCacheTest, AnInputEditedDuringAFirstBuildIsNotLost) {
  source.write_file("input.txt", "old");
  write_manifest("@/output.txt = run build %out\n");
  int runs = 0;
  const auto runner = [&] {
    return edited_during_first(runs, {"input.txt"}, [this] {
      source.write_file("input.txt", "newer");
    });
  };
  EXPECT_EQ(first_run(runner(), {"output.txt"}),
            (std::vector<std::string>{"build 2"}));

  const BuildDirectoryTree tree(source, runner(), {}, &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// Nor is content served meanwhile, as nothing waited for its build.
TEST_F(BuildDirectoryTreeCacheTest, ABuildOutOfDateAsItEndsIsNotRecorded) {
  source.write_file("input.txt", "old");
  write_manifest("@/output.txt = run build %out\n");
  const DeferredRunner builds;
  const auto result = [](std::string bytes) {
    return BuildOutput{.content = std::move(bytes), .inputs = {"input.txt"}};
  };
  const BuildDirectoryTree tree(source, builds.runner(), {}, &*cache, {},
                                BuildMode::all);
  tree.start();
  ASSERT_TRUE(builds.wait_for_runs(1));
  source.write_file("input.txt", "newer");
  builds.complete(result("old"));
  EXPECT_TRUE(recorded().empty());

  ASSERT_TRUE(builds.wait_for_runs(2));
  builds.complete(result("newer"));
  EXPECT_EQ(read_output(tree, "output.txt"), "newer");
  EXPECT_EQ(recorded(), (std::vector<Path>{"output.txt"}));
  EXPECT_EQ(builds.runs(), 2);
}

// Forwards to another tree, but never tells of a change, as if each were still
// on its way.
class SilentTree : public ForwardingTree {
 public:
  using ForwardingTree::ForwardingTree;

  [[nodiscard]] Subscription subscribe_to_changes(
      const std::function<void(const DirectoryTreeDiff&)>& /*callback*/)
      const override {
    return Subscription([] {});
  }
};

// @a path as a command looking at it in @a source now sees it.
Input looked_at(const InMemoryDirectoryTree& source, const Path& path) {
  const std::expected<EntryInfo, std::error_code> info =
      DirectoryTreeUtil::status(source, path);
  if (!info.has_value()) {
    return {path, false, Seen{.kind = Seen::Kind::missing}};
  }
  if (const auto* const file = std::get_if<FileInfo>(&*info)) {
    return {path, false,
            Seen{.kind = Seen::Kind::file,
                 .mtime = file->mtime,
                 .size = file->size}};
  }
  return {path, false, Seen{.kind = Seen::Kind::directory}};
}

// As AnInputEditedDuringAFirstBuildIsNotLost, but the run ends before it hears
// of the change, whatever it was.
TEST_F(BuildDirectoryTreeCacheTest, AChangeNotHeardOfBeforeExitIsNotLost) {
  const auto written = std::chrono::file_clock::now();
  const std::vector<std::pair<std::string, std::function<void()>>> changes = {
      {"edited",
       [&] {
         source.write_file("input.txt", "new",
                           written + std::chrono::seconds(1));
       }},
      {"replaced by an older file",
       [&] {
         source.write_file("input.txt", "new", written - std::chrono::hours(1));
       }},
      {"resized with the same mtime",
       [&] { source.write_file("input.txt", "newer", written); }},
      {"deleted", [&] { source.remove("input.txt"); }},
      {"created", [&] { source.write_file("missing.txt", "new"); }},
  };
  write_manifest("@/output.txt = run build %out\n");
  for (const auto& [name, change] : changes) {
    SCOPED_TRACE(name);
    source.write_file("input.txt", "old", written);
    int runs = 0;
    {
      const SilentTree silent(source);
      const BuildDirectoryTree tree(
          silent,
          edited_during_first(runs,
                              {looked_at(source, "input.txt"),
                               looked_at(source, "missing.txt")},
                              change),
          {}, &reopen());
      EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
      EXPECT_TRUE(recorded().empty());
    }

    const BuildDirectoryTree tree(
        source, counting_with_inputs(runs, {"input.txt", "missing.txt"}), {},
        &reopen());
    EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  }
}

// Even if all the command saw of a file was that it was there.
TEST_F(BuildDirectoryTreeCacheTest, AFileFoundThenDeletedUnheardOfIsNotLost) {
  source.write_file("input.txt", "old");
  write_manifest("@/output.txt = run build %out\n");
  const Input found("input.txt", false, Seen{.kind = Seen::Kind::present});
  int runs = 0;
  EXPECT_EQ(first_run(counting_with_inputs(runs, {found}), {"output.txt"}),
            (std::vector<std::string>{"build 1"}));
  EXPECT_EQ(recorded(), (std::vector<Path>{"output.txt"}));

  source.write_file("input.txt", "new");
  const SilentTree silent(source);
  int edited_runs = 0;
  const BuildDirectoryTree tree(
      silent,
      edited_during_first(edited_runs, {found},
                          [this] { source.remove("input.txt"); }),
      {}, &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(edited_runs, 1);
  EXPECT_TRUE(recorded().empty());
}

// Nor does such a build leave the record of an earlier one behind.
TEST_F(BuildDirectoryTreeCacheTest, AChangeNotHeardOfLeavesNoOlderRecord) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");
  int runs = 0;
  EXPECT_EQ(
      first_run(counting_with_inputs(runs, {"input.txt"}), {"output.txt"}),
      (std::vector<std::string>{"build 1"}));
  EXPECT_EQ(recorded(), (std::vector<Path>{"output.txt"}));

  source.write_file("input.txt", "changed");
  const SilentTree silent(source);
  int edited_runs = 0;
  const BuildDirectoryTree tree(
      silent,
      edited_during_first(
          edited_runs, {looked_at(source, "input.txt")},
          [this] { source.write_file("input.txt", "changed again"); }),
      {}, &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(edited_runs, 1);
  EXPECT_TRUE(recorded().empty());
}

// A build is kept if what it saw is still there, however lately written.
TEST_F(BuildDirectoryTreeCacheTest, ABuildOfWhatIsStillThereIsKept) {
  source.write_file("input.txt", "new",
                    std::chrono::file_clock::now() + std::chrono::hours(1));
  source.make_directory("src");
  write_manifest("@/output.txt = run build %out\n");
  const std::vector<Input> inputs = {looked_at(source, "input.txt"),
                                     looked_at(source, "missing.txt"),
                                     looked_at(source, "src")};
  int runs = 0;
  EXPECT_EQ(first_run(counting_with_inputs(runs, inputs), {"output.txt"}),
            (std::vector<std::string>{"build 1"}));

  const BuildDirectoryTree tree(source, counting_with_inputs(runs, inputs), {},
                                &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(runs, 1);
}

// A file that changed while the command was looking at it may not be what it
// read, even if it is as it was again.
TEST_F(BuildDirectoryTreeCacheTest, ABuildThatSawAnInputChangeIsNotKept) {
  source.write_file("input.txt", "old");
  write_manifest("@/output.txt = run build %out\n");
  int runs = 0;
  EXPECT_EQ(first_run(counting_with_inputs(
                          runs, {Input("input.txt", false,
                                       Seen{.kind = Seen::Kind::changed})}),
                      {"output.txt"}),
            (std::vector<std::string>{"build 1"}));
  EXPECT_TRUE(recorded().empty());
}

TEST_F(BuildDirectoryTreeCacheTest, ADeletedInputRebuilds) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");
  int runs = 0;
  static_cast<void>(
      first_run(counting_with_inputs(runs, {"input.txt"}), {"output.txt"}));

  source.remove("input.txt");

  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}), {},
                                &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
}

TEST_F(BuildDirectoryTreeCacheTest, AChangedCommandRebuilds) {
  write_manifest("@/a.txt = run a1 %out\n@/b.txt = run b %out\n");
  std::vector<std::string> commands;
  static_cast<void>(first_run(echoing(commands), {"a.txt", "b.txt"}));

  write_manifest("@/a.txt = run a2 %out\n@/b.txt = run b %out\n");

  const BuildDirectoryTree tree(source, echoing(commands), {}, &reopen());
  EXPECT_EQ(read_output(tree, "b.txt"), "ran b %out");
  EXPECT_EQ(read_output(tree, "a.txt"), "ran a2 %out");
  ASSERT_EQ(commands.size(), 3U);
  EXPECT_EQ(commands[2], "a2 %out");
}

// When an output is built is no part of what it was built by, so changing that
// between runs or while serving keeps its record.
TEST_F(BuildDirectoryTreeCacheTest, ChangingOnlyTheSettingKeepsTheRecord) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");
  int runs = 0;
  static_cast<void>(
      first_run(counting_with_inputs(runs, {"input.txt"}), {"output.txt"}));

  write_manifest("@/output.txt = run build input.txt %out\n    %build = all\n");
  const BuildDirectoryTree tree(
      source, counting_with_inputs(runs, {"input.txt"}), {}, &reopen());
  tree.start();
  EXPECT_EQ(recorded(), (std::vector<Path>{"output.txt"}));
  write_manifest(
      "@/output.txt = run build input.txt %out\n    %build = requested\n");
  EXPECT_EQ(recorded(), (std::vector<Path>{"output.txt"}));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(runs, 1);
}

TEST_F(BuildDirectoryTreeCacheTest, ARemovedRuleLeavesNothingBehind) {
  write_manifest("@/a.txt = run a %out\n@/b.txt = run b %out\n");
  std::vector<std::string> commands;
  static_cast<void>(first_run(echoing(commands), {"a.txt", "b.txt"}));
  ASSERT_EQ(recorded(), (std::vector<Path>{"a.txt", "b.txt"}));

  write_manifest("@/b.txt = run b %out\n");

  const BuildDirectoryTree tree(source, echoing(commands), {}, &reopen());
  EXPECT_EQ(recorded(), std::vector<Path>{"b.txt"});
  EXPECT_FALSE(cache->open(BuildCache::hash("ran a %out")).has_value());
}

// A file a runner leaves in the cache's scratch directory becomes the cache's
// content for that output - moved, not copied - and a restart serves it from
// there.
TEST_F(BuildDirectoryTreeCacheTest, KeepsTheFileARunnerLeftAsItsContent) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");
  int runs = 0;
  EXPECT_EQ(first_run(counting_into_files(runs, cache->scratch_directory(),
                                          {"input.txt"}),
                      {"output.txt"}),
            (std::vector<std::string>{"build 1"}));
  EXPECT_TRUE(entries_of(cache->scratch_directory()).empty());
  EXPECT_EQ(entries_of(cache_directory / "objects"),
            std::vector<std::filesystem::path>{BuildCache::hash("build 1")});

  const BuildDirectoryTree tree(
      source,
      counting_into_files(runs, cache->scratch_directory(), {"input.txt"}), {},
      &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  EXPECT_EQ(runs, 1);
}

// An output opened from the cache's content reads on once a rebuild drops
// that content, as a reader of a file renamed over would.
TEST_F(BuildDirectoryTreeCacheTest, AnOpenOutputOutlivesItsDroppedContent) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");
  int runs = 0;
  static_cast<void>(first_run(
      counting_into_files(runs, cache->scratch_directory(), {"input.txt"}),
      {"output.txt"}));
  const BuildDirectoryTree tree(
      source,
      counting_into_files(runs, cache->scratch_directory(), {"input.txt"}), {},
      &reopen());
  const std::shared_ptr<const OpenedFile> restored =
      DirectoryTreeUtil::open(tree, "output.txt").value();

  source.write_file("input.txt", "v2");
  // Dropped as the input changed, before the rebuild started.
  EXPECT_FALSE(std::filesystem::exists(cache_directory / "objects" /
                                       BuildCache::hash("build 1")));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  EXPECT_EQ(DirectoryTreeUtil::wait_read(restored->read(0, 16)).value(),
            "build 1");
}

// A copy of an output is kept naming that output's content, and both come
// back on a restart.
TEST_F(BuildDirectoryTreeCacheTest, KeepsACopyOfAnOutputAsItsContent) {
  source.write_file("input.txt", "v1");
  write_manifest("@/a.txt = run build %out\n@/b.txt = copy @/a.txt\n");
  int runs = 0;
  EXPECT_EQ(first_run(counting_into_files(runs, cache->scratch_directory(),
                                          {"input.txt"}),
                      {"b.txt"}),
            (std::vector<std::string>{"build 1"}));
  EXPECT_EQ(recorded(), (std::vector<Path>{"a.txt", "b.txt"}));

  const BuildDirectoryTree tree(
      source,
      counting_into_files(runs, cache->scratch_directory(), {"input.txt"}), {},
      &reopen());
  EXPECT_EQ(read_output(tree, "b.txt"), "build 1");
  EXPECT_EQ(runs, 1);
}

TEST_F(BuildDirectoryTreeCacheTest, RemovingARuleWhileServingDropsItsRecord) {
  write_manifest("@/a.txt = run a %out\n@/b.txt = run b %out\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands), {}, &*cache);
  read_output(tree, "a.txt");
  read_output(tree, "b.txt");

  write_manifest("@/b.txt = run b %out\n");

  EXPECT_EQ(recorded(), std::vector<Path>{"b.txt"});
}

// An output that read another is kept with the hash of what it read, and both
// come back together.
TEST_F(BuildDirectoryTreeCacheTest, AnOutputComesBackWithTheOutputItRead) {
  source.write_file("input.txt", "v1");
  write_manifest("@/a.txt = run a %out\n@/b.txt = copy @/a.txt\n");
  int runs = 0;
  EXPECT_EQ(first_run(counting_with_inputs(runs, {"input.txt"}), {"b.txt"}),
            (std::vector<std::string>{"build 1"}));

  const BuildDirectoryTree tree(
      source, counting_with_inputs(runs, {"input.txt"}), {}, &reopen());
  EXPECT_EQ(read_output(tree, "b.txt"), "build 1");
  EXPECT_EQ(read_output(tree, "a.txt"), "build 1");
  EXPECT_EQ(runs, 1);
}

// When the output it read is stale, so is the output that read it: both are
// built afresh on the next open.
TEST_F(BuildDirectoryTreeCacheTest, AnOutputThatReadAStaleOneIsStaleToo) {
  source.write_file("input.txt", "v1");
  write_manifest("@/a.txt = run a %out\n@/b.txt = copy @/a.txt\n");
  int runs = 0;
  EXPECT_EQ(first_run(counting_with_inputs(runs, {"input.txt"}), {"b.txt"}),
            (std::vector<std::string>{"build 1"}));

  source.write_file("input.txt", "changed while nothing watched");

  const BuildDirectoryTree tree(
      source, counting_with_inputs(runs, {"input.txt"}), {}, &reopen());
  EXPECT_EQ(output_size(tree, "b.txt"), 1U);
  EXPECT_EQ(read_output(tree, "b.txt"), "build 2");
}

// An output that goes stale while served loses its record at once, so a
// restart before it is rebuilt does not take the old content as current.
TEST_F(BuildDirectoryTreeCacheTest, GoingStaleDropsTheRecord) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build %out\n");
  int runs = 0;
  // The first build succeeds, and every rebuild fails, leaving it stale.
  const BuildDirectoryTree tree(
      source,
      [&runs](Command) -> BuildSender {
        if (++runs == 1) {
          return TestSupportUtil::finished(BuildOutput{
              .content = std::string("built"), .inputs = {"input.txt"}});
        }
        return TestSupportUtil::finished(
            std::unexpected(std::make_error_code(std::errc::io_error)));
      },
      {}, &*cache);
  read_output(tree, "output.txt");
  ASSERT_EQ(recorded(), std::vector<Path>{"output.txt"});

  source.write_file("input.txt", "v2, which fails to build");

  EXPECT_EQ(runs, 2);
  EXPECT_TRUE(recorded().empty());
}

// A rebuild while served replaces the record with what it built.
TEST_F(BuildDirectoryTreeCacheTest, ARebuildIsKeptInPlaceOfTheOldBuild) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run build input.txt %out\n");
  int runs = 0;
  {
    const BuildDirectoryTree tree(
        source, counting_with_inputs(runs, {"input.txt"}), {}, &*cache);
    read_output(tree, "output.txt");
    source.write_file("input.txt", "v2, rebuilt eagerly");
    EXPECT_EQ(runs, 2);
  }

  const BuildDirectoryTree tree(
      source, counting_with_inputs(runs, {"input.txt"}), {}, &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// Content that no longer matches its hash - as a crash mid-write could leave
// it - is built afresh rather than served.
TEST_F(BuildDirectoryTreeCacheTest, DamagedContentIsBuiltAfresh) {
  write_manifest("@/output.txt = run build %out\n");
  int runs = 0;
  static_cast<void>(first_run(counting_with_inputs(runs, {}), {"output.txt"}));
  ASSERT_FALSE(FileSystemUtil::write_file(
      cache_directory / "objects" / BuildCache::hash("build 1"), "damaged"));

  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {}), {},
                                &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
}

TEST_F(BuildDirectoryTreeCacheTest, ATraceIsNeverKept) {
  write_manifest("@/trace.json = tracing\n");
  const BuildDirectoryTree tree(source, returning("unused"), {}, &*cache);
  read_output(tree, "trace.json");
  EXPECT_TRUE(recorded().empty());
}

TEST_F(BuildDirectoryTreeCacheTest, AStatusOutputIsNeverKept) {
  write_manifest("@/status.txt = status\n");
  const BuildDirectoryTree tree(source, returning("unused"), {}, &*cache);
  read_output(tree, "status.txt");
  EXPECT_TRUE(recorded().empty());
}

// Nor is what read one, as the next run has no report to check it against -
// even one whose output was built by a command before.
TEST_F(BuildDirectoryTreeCacheTest, WhatReadAReportIsNeverKept) {
  write_manifest(
      "@/report.txt = run x %out\n@/reader.txt = copy @/report.txt\n");
  const BuildDirectoryTree tree(source, returning("built"), {}, &*cache);
  EXPECT_EQ(read_output(tree, "reader.txt"), "built");
  EXPECT_EQ(recorded().size(), 2U);

  write_manifest("@/report.txt = status\n@/reader.txt = copy @/report.txt\n");
  EXPECT_NE(read_output(tree, "reader.txt"), "built");
  EXPECT_FALSE(std::ranges::contains(recorded(), Path("reader.txt")));
}

// A failed build is not kept; one that looked at an output not yet built,
// which has nothing to stamp it by, is not either.
TEST_F(BuildDirectoryTreeCacheTest, OnlyBuildsThatCanBeCheckedAreKept) {
  write_manifest(
      "@/failed.txt = run x %out\n@/unbuilt.txt = run y %out\n"
      "@/stats.txt = run z %out\n");
  const BuildDirectoryTree tree(
      source,
      [](const Command& command) -> BuildSender {
        if (command.output == "failed.txt") {
          return TestSupportUtil::finished(
              std::unexpected(std::make_error_code(std::errc::io_error)));
        }
        return TestSupportUtil::finished(BuildOutput{
            .content = std::string("z"), .inputs = {"@/unbuilt.txt"}});
      },
      {}, &*cache);
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "failed.txt").has_value());
  read_output(tree, "stats.txt");
  EXPECT_TRUE(recorded().empty());
}

// A path found missing is kept as missing: still missing on the next run, the
// build is served; there by then, it is built afresh.
TEST_F(BuildDirectoryTreeCacheTest, AMissingInputIsCheckedOnResume) {
  write_manifest("@/output.txt = run build %out\n");
  int runs = 0;
  EXPECT_EQ(
      first_run(counting_with_inputs(runs, {"missing.h"}), {"output.txt"}),
      (std::vector<std::string>{"build 1"}));
  {
    const BuildDirectoryTree tree(
        source, counting_with_inputs(runs, {"missing.h"}), {}, &reopen());
    EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  }

  source.write_file("missing.h", "here now");
  const BuildDirectoryTree tree(
      source, counting_with_inputs(runs, {"missing.h"}), {}, &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
}

// A directory listed is kept by its entries: one added while nothing watched
// builds afresh, but a file in it rewritten - or the directory's own mtime
// moving - does not.
TEST_F(BuildDirectoryTreeCacheTest, AListedDirectoryIsCheckedByItsEntries) {
  source.make_directory("src");
  source.write_file("src/a.txt", "a");
  write_manifest("@/output.txt = run ls src %out\n");
  int runs = 0;
  const std::vector<Input> inputs = {Input("src", true)};
  EXPECT_EQ(first_run(counting_with_inputs(runs, inputs), {"output.txt"}),
            (std::vector<std::string>{"build 1"}));

  source.write_file("src/a.txt", "rewritten");
  source.set_mtime("src",
                   std::chrono::file_clock::now() + std::chrono::hours(1));
  {
    const BuildDirectoryTree tree(source, counting_with_inputs(runs, inputs),
                                  {}, &reopen());
    EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  }

  source.write_file("src/b.txt", "b");
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, inputs), {},
                                &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
}

// A directory only looked at is kept by there being one there: one added to
// while nothing watched still holds, but one gone builds afresh.
TEST_F(BuildDirectoryTreeCacheTest, AStattedDirectoryIsCheckedByBeingThere) {
  source.make_directory("src");
  write_manifest("@/output.txt = run test -d src %out\n");
  int runs = 0;
  EXPECT_EQ(first_run(counting_with_inputs(runs, {"src"}), {"output.txt"}),
            (std::vector<std::string>{"build 1"}));

  source.write_file("src/b.txt", "b");
  {
    const BuildDirectoryTree tree(source, counting_with_inputs(runs, {"src"}),
                                  {}, &reopen());
    EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  }

  source.remove("src");
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, {"src"}), {},
                                &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
}

// A file only statted is kept by its mtime and size, as one read is: one
// touched while nothing watched builds afresh.
TEST_F(BuildDirectoryTreeCacheTest,
       AStattedFileIsCheckedByItsModificationTime) {
  source.write_file("input.txt", "v1");
  write_manifest("@/output.txt = run test -e input.txt %out\n");
  int runs = 0;
  EXPECT_EQ(
      first_run(counting_with_inputs(runs, {"input.txt"}), {"output.txt"}),
      (std::vector<std::string>{"build 1"}));

  source.set_mtime("input.txt",
                   std::chrono::file_clock::now() + std::chrono::hours(1));
  const BuildDirectoryTree tree(
      source, counting_with_inputs(runs, {"input.txt"}), {}, &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
}

// An output path looked up through the mount and found missing, or a
// directory of outputs listed there, is kept as what it was, and checked
// against the outputs the manifest declares on the next run.
TEST_F(BuildDirectoryTreeCacheTest, OutputPathsLookedAtAreCheckedOnResume) {
  write_manifest("@/output.txt = run build %out\n@/site/a.html = run a %out\n");
  int runs = 0;
  const std::vector<Input> inputs = {"@/later.txt", Input("@/site", true),
                                     Input("@", true)};
  {
    const BuildDirectoryTree tree(source, counting_with_inputs(runs, inputs),
                                  {}, &*cache);
    EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
    EXPECT_EQ(recorded().size(), 1U);
  }
  {
    const BuildDirectoryTree tree(source, counting_with_inputs(runs, inputs),
                                  {}, &reopen());
    EXPECT_EQ(read_output(tree, "output.txt"), "build 1");
  }

  write_manifest(
      "@/output.txt = run build %out\n@/site/a.html = run a %out\n"
      "@/site/b.html = run b %out\n");
  const BuildDirectoryTree tree(source, counting_with_inputs(runs, inputs), {},
                                &reopen());
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");
}

// A path that became a conflict while nothing watched is not served from what
// was built before, and its record goes; nor is one that becomes a conflict
// while served kept.
TEST_F(BuildDirectoryTreeCacheTest, AConflictIsNeverServedFromTheCache) {
  source.make_directory("src");
  write_manifest(
      "@/site/$n.html = run pandoc src/*{n}.md -o %out\n"
      "@/site/index.html = run ./gen.sh\n");
  {
    const BuildDirectoryTree tree(source, returning("built"), {}, &*cache);
    EXPECT_EQ(read_output(tree, "site/index.html"), "built");
    EXPECT_EQ(recorded(), (std::vector<Path>{Path("site") / "index.html"}));
    source.write_file("src/index.md", "index");
    EXPECT_TRUE(recorded().empty());
    source.remove("src/index.md");
    EXPECT_EQ(read_output(tree, "site/index.html"), "built");
  }

  source.write_file("src/index.md", "index");
  const BuildDirectoryTree tree(source, returning("built"), {}, &reopen());
  EXPECT_EQ(open_error(tree, "site/index.html"), std::errc::io_error);
  EXPECT_TRUE(recorded().empty());
}

// What a build depends on is the value of each path it looked at: a file's
// content, that a directory is there - and, of one it listed, its entries -
// or that nothing is there. Each test below has a build look at one path,
// then changes the source.
class BuildDirectoryTreeInputTest : public BuildDirectoryTreeTest {
 protected:
  int runs = 0;

  // A tree whose one output looked at @a input, read once so it is built
  // and rebuilt eagerly as that changes.
  std::unique_ptr<BuildDirectoryTree> built_reading(const Input& input) {
    write_manifest("@/output.txt = run build %out\n");
    auto tree = std::make_unique<BuildDirectoryTree>(
        source, counting_with_inputs(runs, {input}));
    EXPECT_EQ(read_output(*tree, "output.txt"), "build 1");
    return tree;
  }
};

TEST_F(BuildDirectoryTreeInputTest, ANewFileInAListedDirectoryRebuilds) {
  source.make_directory("src");
  source.write_file("src/a.txt", "a");
  const auto tree = built_reading(Input("src", true));

  source.write_file("src/b.txt", "b");
  EXPECT_EQ(runs, 2);
}

TEST_F(BuildDirectoryTreeInputTest, AFileRemovedFromAListedDirectoryRebuilds) {
  source.make_directory("src");
  source.write_file("src/a.txt", "a");
  const auto tree = built_reading(Input("src", true));

  source.remove("src/a.txt");
  EXPECT_EQ(runs, 2);
}

TEST_F(BuildDirectoryTreeInputTest, ANewDirectoryInAListedDirectoryRebuilds) {
  source.make_directory("src");
  const auto tree = built_reading(Input("src", true));

  source.make_directory("src/sub");
  EXPECT_EQ(runs, 2);
}

// A directory's value is its entries, which a file in it being rewritten, or
// the directory's own mtime moving, leaves alone.
TEST_F(BuildDirectoryTreeInputTest, ARewriteInAListedDirectoryDoesNotRebuild) {
  source.make_directory("src");
  source.write_file("src/a.txt", "a");
  const auto tree = built_reading(Input("src", true));

  source.write_file("src/a.txt", "rewritten");
  source.set_mtime("src",
                   std::chrono::file_clock::now() + std::chrono::hours(1));
  EXPECT_EQ(runs, 1);
}

TEST_F(BuildDirectoryTreeInputTest, ANewFileAtTheListedRootRebuilds) {
  const auto tree = built_reading(Input("", true));

  source.write_file("new.txt", "new");
  EXPECT_EQ(runs, 2);
}

TEST_F(BuildDirectoryTreeInputTest, CreatingAPathFoundMissingRebuilds) {
  const auto tree = built_reading("missing.h");

  source.write_file("missing.h", "here now");
  EXPECT_EQ(runs, 2);
}

// A directory that appears may have arrived full, and is not gone through to
// find out, so what found a path beneath it missing rebuilds; as it does once
// the path itself appears.
TEST_F(BuildDirectoryTreeInputTest, AMissingPathRebuildsAsADirectoryAppears) {
  const auto tree = built_reading(Path("generated") / "missing.h");

  source.make_directory("generated");
  EXPECT_EQ(runs, 2);

  source.write_file("generated/missing.h", "here now");
  EXPECT_EQ(runs, 3);
}

// A path found missing keeps the case it was asked for, and the file that
// then appears has the case it was made with. They are one path wherever the
// filesystem ignores case.
TEST_F(BuildDirectoryTreeInputTest, AMissingPathMatchesAsTheFilesystemDoes) {
  const auto tree = built_reading("CONFIG.H");

  source.write_file("config.h", "here now");
#ifdef _WIN32
  EXPECT_EQ(runs, 2);
#else
  EXPECT_EQ(runs, 1);
#endif
}

// A directory that goes takes everything beneath it, so whatever read beneath
// it rebuilds.
TEST_F(BuildDirectoryTreeInputTest, RemovingADirectoryRebuildsWhatReadInIt) {
  source.make_directory("src");
  source.write_file("src/a.h", "a");
  const auto tree = built_reading("src/a.h");

  source.remove("src");
  EXPECT_EQ(runs, 2);
}

TEST_F(BuildDirectoryTreeInputTest, TouchingAStattedFileRebuilds) {
  source.write_file("input.txt", "v1");
  const auto tree = built_reading("input.txt");

  source.set_mtime("input.txt",
                   std::chrono::file_clock::now() + std::chrono::hours(1));
  EXPECT_EQ(runs, 2);
}

TEST_F(BuildDirectoryTreeInputTest, RemovingAStattedDirectoryRebuilds) {
  source.make_directory("src");
  const auto tree = built_reading("src");

  source.remove("src");
  EXPECT_EQ(runs, 2);
}

// All a stat of a directory sees is that one is there, which an entry coming
// or going in it leaves alone - so walking through it to a file beneath it
// depends on no more than that either.
TEST_F(BuildDirectoryTreeInputTest, ANewFileInAStattedDirectoryDoesNotRebuild) {
  source.make_directory("src");
  source.write_file("src/a.txt", "a");
  const auto tree = built_reading("src");

  source.write_file("src/b.txt", "b");
  source.remove("src/a.txt");
  source.make_directory("src/sub");
  EXPECT_EQ(runs, 1);
}

// Forwards to an InMemoryDirectoryTree, but lets a test announce changes of
// its own - as a real tree does a directory moved away, naming it alone.
class AnnouncingTree : public InnerTree, public ForwardingTree {
 public:
  using InnerTree::inner;

  AnnouncingTree() : ForwardingTree(inner) {}

  [[nodiscard]] Subscription subscribe_to_changes(
      const std::function<void(const DirectoryTreeDiff&)>& callback)
      const override {
    const std::lock_guard lock(m_mutex);
    m_callbacks.push_back(callback);
    return inner.subscribe_to_changes(callback);
  }

  void announce(const DirectoryTreeDiff& diff) const {
    std::vector<std::function<void(const DirectoryTreeDiff&)>> callbacks;
    {
      const std::lock_guard lock(m_mutex);
      callbacks = m_callbacks;
    }
    for (const auto& callback : callbacks) {
      callback(diff);
    }
  }

 private:
  mutable std::mutex m_mutex;
  mutable std::vector<std::function<void(const DirectoryTreeDiff&)>>
      m_callbacks;
};

TEST_F(BuildDirectoryTreeTest, OverlappingChangesRebuildEachReaderOnce) {
  AnnouncingTree announcing;
  announcing.inner.write_file("build.makebelieve",
                              "@/obj/file = run compile %out\n"
                              "@/copy = copy @/obj/file\n");
  int runs = 0;
  const BuildDirectoryTree tree(announcing,
                                counting_with_inputs(runs, {"src/a", "src/b"}));
  ASSERT_EQ(read_output(tree, "copy"), "build 1");

  announcing.announce(DirectoryTreeDiff{.changed_paths = {"src/a", "src/b"},
                                        .changed_listings = {""},
                                        .changed_subtrees = {"src"}});
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(read_output(tree, "copy"), "build 2");
  EXPECT_EQ(runs, 2);
}

// A directory named alone stands for everything that was beneath it, which
// once it has moved away can no longer be named.
TEST_F(BuildDirectoryTreeTest, ADirectoryMovedAwayRebuildsWhatReadBeneathIt) {
  AnnouncingTree announcing;
  announcing.inner.write_file("build.makebelieve",
                              "@/output.txt = run build %out\n");
  announcing.inner.make_directory("src");
  announcing.inner.make_directory("src/deep");
  announcing.inner.write_file("src/deep/input.txt", "v1");
  int runs = 0;
  const BuildDirectoryTree tree(
      announcing, counting_with_inputs(runs, {"src/deep/input.txt"}));
  EXPECT_EQ(read_output(tree, "output.txt"), "build 1");

  // A neighbour going is no change to it.
  announcing.announce(DirectoryTreeDiff{.changed_listings = {""},
                                        .changed_subtrees = {"srcs"}});
  EXPECT_EQ(runs, 1);

  announcing.announce(
      DirectoryTreeDiff{.changed_listings = {""}, .changed_subtrees = {"src"}});
  EXPECT_EQ(runs, 2);
}

// Forwards to another tree whose changes it never tells of, until told to say
// that it lost track of them - as a real tree does on more at once than the
// system queues.
class OverflowingTree : public ForwardingTree {
  mutable std::function<void(const DirectoryTreeDiff&)> m_callback;

 public:
  using ForwardingTree::ForwardingTree;

  [[nodiscard]] Subscription subscribe_to_changes(
      const std::function<void(const DirectoryTreeDiff&)>& callback)
      const override {
    m_callback = callback;
    return Subscription([this] { m_callback = nullptr; });
  }

  void overflow() const {
    m_callback(DirectoryTreeDiff{.changed_subtrees = {Path{}}});
  }
};

TEST_F(BuildDirectoryTreeTest, LosingTrackOfChangesRebuildsWhatReadAnything) {
  write_manifest(
      "@/reads.txt = run reads\n"
      "@/missed.txt = run missed\n"
      "@/copy.txt = copy @/reads.txt\n"
      "@/alone.txt = run alone\n");
  const OverflowingTree watched(source);
  std::map<std::string, int> runs;
  const BuildDirectoryTree tree(watched, [&](const Command& command) {
    std::vector<Input> inputs;
    if (command.text == "reads") {
      inputs.emplace_back("src/deep/input.txt", false);
    } else if (command.text == "missed") {
      inputs.emplace_back("missing.txt", false);
    }
    return TestSupportUtil::finished(
        BuildOutput{.content = "build " + std::to_string(++runs[command.text]),
                    .inputs = std::move(inputs)});
  });
  for (const char* const output :
       {"reads.txt", "missed.txt", "copy.txt", "alone.txt"}) {
    ASSERT_EQ(read_output(tree, output), "build 1") << output;
  }

  watched.overflow();
  EXPECT_EQ(read_output(tree, "reads.txt"), "build 2");
  EXPECT_EQ(read_output(tree, "missed.txt"), "build 2");
  EXPECT_EQ(read_output(tree, "copy.txt"), "build 2");
  // One that read nothing cannot be out of date.
  EXPECT_EQ(read_output(tree, "alone.txt"), "build 1");
}

TEST_F(BuildDirectoryTreeTest, LosingTrackOfChangesRereadsTheManifest) {
  write_manifest("@/old.txt = run build\n");
  const OverflowingTree watched(source);
  int runs = 0;
  const BuildDirectoryTree tree(watched, counting_with_inputs(runs, {}));

  write_manifest("@/new.txt = run build\n");
  watched.overflow();
  EXPECT_EQ(read_output(tree, "new.txt"), "build 1");
  EXPECT_FALSE(makebelieve::DirectoryTreeUtil::status(tree, "old.txt"));
}

TEST_F(BuildDirectoryTreeTest, LosingTrackOfChangesMatchesPatternsAgain) {
  write_manifest("@/$n.out = run build src/*{n}.txt %out\n");
  source.make_directory("src");
  const OverflowingTree watched(source);
  int runs = 0;
  const BuildDirectoryTree tree(watched, counting_with_inputs(runs, {}));

  source.write_file("src/a.txt", "a");
  watched.overflow();
  EXPECT_TRUE(makebelieve::DirectoryTreeUtil::status(tree, "a.out"));
}

// What a first build reads is not known until it ends, by when its input has
// changed.
TEST_F(BuildDirectoryTreeTest, LosingTrackOfChangesMidBuildRebuilds) {
  write_manifest("@/output.txt = run cp input.txt %out\n");
  source.write_file("input.txt", "old");
  const OverflowingTree watched(source);
  int runs = 0;
  const BuildDirectoryTree tree(watched, [&](const Command& /*command*/) {
    std::string bytes =
        makebelieve::DirectoryTreeUtil::read(source, "input.txt", 0, 3).value();
    if (++runs == 1) {
      source.write_file("input.txt", "new");
      watched.overflow();
    }
    return TestSupportUtil::finished(BuildOutput{
        .content = std::move(bytes), .inputs = {{"input.txt", false}}});
  });

  (void)read_output(tree, "output.txt");
  EXPECT_EQ(read_output(tree, "output.txt"), "new");
  EXPECT_EQ(runs, 2);
}

// As AnnouncingTree, but runs a hook once, just after the next look at a path
// has found what it returns - so as if a change landed right after that look.
class ChangedAfterLookTree : public AnnouncingTree {
 public:
  void after_next_look_at(Path path, std::function<void()> hook) {
    const std::lock_guard lock(m_hook_mutex);
    m_path = std::move(path);
    m_hook = std::move(hook);
  }

  [[nodiscard]] StatusSender status(
      Path path,
      const makebelieve::OpenContext& context = {}) const override {
    return AnnouncingTree::status(path, context) |
           stdexec::then(
               [this, path](std::expected<EntryInfo, std::error_code> found) {
                 std::function<void()> hook;
                 {
                   const std::lock_guard lock(m_hook_mutex);
                   if (path == m_path) {
                     hook = std::exchange(m_hook, nullptr);
                   }
                 }
                 if (hook) {
                   hook();
                 }
                 return found;
               });
  }

 private:
  mutable std::mutex m_hook_mutex;
  mutable Path m_path;
  mutable std::function<void()> m_hook;
};

// A build's inputs are stamped holding no lock, so a change can land between
// its stamp and its store. The stale stamp is not recorded, and the rebuild
// that change causes keeps its own record.
TEST_F(BuildDirectoryTreeTest, AChangeWhileStampingKeepsOnlyTheNewerBuild) {
  ChangedAfterLookTree changing;
  changing.inner.write_file("build.makebelieve",
                            "@/output.txt = run build %out\n");
  changing.inner.write_file("input.txt", "v1");
  BuildCache cache(work / "cache");
  int runs = 0;
  const BuildDirectoryTree tree(
      changing, counting_with_inputs(runs, {"input.txt"}), {}, &cache);

  const std::string changed = "changed";
  changing.after_next_look_at(
      "input.txt", [&] { changing.inner.write_file("input.txt", changed); });
  (void)read_output(tree, "output.txt");
  EXPECT_EQ(read_output(tree, "output.txt"), "build 2");

  const std::vector<BuildCache::Record> records = cache.records();
  ASSERT_EQ(records.size(), 1U);
  ASSERT_EQ(records[0].inputs.size(), 1U);
  EXPECT_EQ(records[0].inputs[0].size,
            static_cast<std::int64_t>(changed.size()));
}

// Finds each build by the pid its command makes requests with: pid N is the
// build of the output a test names for it.
class NamingTracker final : public BuildProcessTracker {
  std::map<std::uint32_t, Path> m_outputs;

 public:
  explicit NamingTracker(std::map<std::uint32_t, Path> outputs)
      : m_outputs(std::move(outputs)) {}

  std::expected<Token, std::error_code> add(
      Path /*output*/,
      const ProcessHandle& process) override {
    return Token{process.pid};
  }
  void remove(Token /*token*/) noexcept override {}
  std::optional<Path> find(std::uint32_t requester_pid) override {
    const auto it = m_outputs.find(requester_pid);
    return it == m_outputs.end() ? std::nullopt
                                 : std::optional<Path>(it->second);
  }
};

// The pid reader.txt's command makes requests through the mount with.
constexpr std::uint32_t k_reader_pid = 7;

// What a build looks at through the mount, without opening it, is among its
// inputs - an output, a directory of them, or a path with no output there.
class BuildDirectoryTreeMountLookupTest : public BuildDirectoryTreeTest {
 protected:
  exec::static_thread_pool workers{2};
  NamingTracker tracker{{{k_reader_pid, "reader.txt"}}};
  BuildCoordinator coordinator{unlimited_permits(), tracker,
                               workers.get_scheduler()};
  int runs = 0;
  const BuildDirectoryTree* tree = nullptr;

  // A runner for reader.txt that, as its command, looks up @a looked through
  // the mount - or lists it, if @a listed; any other output builds as
  // "other".
  CommandRunner looking_up(Path looked, bool listed = false) {
    return [this, looked = std::move(looked), listed](const Command& command) {
      if (command.output != "reader.txt") {
        return TestSupportUtil::finished(built("other"));
      }
      ++runs;
      const OpenContext context{.requester_pid = k_reader_pid};
      if (listed) {
        static_cast<void>(tree->ls_sync(looked, context));
      } else {
        static_cast<void>(tree->status_sync(looked, context));
      }
      return TestSupportUtil::finished(built("build " + std::to_string(runs)));
    };
  }
};

TEST_F(BuildDirectoryTreeMountLookupTest,
       AnOutputFoundMissingRebuildsOnceItIs) {
  write_manifest("@/reader.txt = run read %out\n");
  const BuildDirectoryTree mounted(source, looking_up("later.txt"),
                                   coordinator);
  tree = &mounted;
  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 1");

  write_manifest("@/reader.txt = run read %out\n@/later.txt = run l %out\n");
  EXPECT_EQ(runs, 2);
}

TEST_F(BuildDirectoryTreeMountLookupTest,
       AListedDirectoryRebuildsOnANewOutput) {
  write_manifest("@/reader.txt = run read %out\n@/site/a.html = run a %out\n");
  const BuildDirectoryTree mounted(source, looking_up("site", true),
                                   coordinator);
  tree = &mounted;
  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 1");

  write_manifest(
      "@/reader.txt = run read %out\n@/site/a.html = run a %out\n"
      "@/site/b.html = run b %out\n");
  EXPECT_EQ(runs, 2);
}

// One only looked up depends on there being a directory there, which a new
// output in it leaves alone; that directory going does not.
TEST_F(BuildDirectoryTreeMountLookupTest,
       AStattedDirectoryRebuildsOnlyOnceItGoes) {
  write_manifest("@/reader.txt = run read %out\n@/site/a.html = run a %out\n");
  const BuildDirectoryTree mounted(source, looking_up("site"), coordinator);
  tree = &mounted;
  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 1");

  write_manifest(
      "@/reader.txt = run read %out\n@/site/a.html = run a %out\n"
      "@/site/b.html = run b %out\n");
  EXPECT_EQ(runs, 1);

  write_manifest("@/reader.txt = run read %out\n");
  EXPECT_EQ(runs, 2);
}

TEST_F(BuildDirectoryTreeMountLookupTest, ListingTheRootRebuildsOnANewOutput) {
  write_manifest("@/reader.txt = run read %out\n");
  const BuildDirectoryTree mounted(source, looking_up("", true), coordinator);
  tree = &mounted;
  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 1");

  write_manifest("@/reader.txt = run read %out\n@/new.txt = run n %out\n");
  EXPECT_EQ(runs, 2);
}

// One that looked up an output still to be built saw it as it was, and so is
// out of date once it is built.
TEST_F(BuildDirectoryTreeMountLookupTest,
       AnUnbuiltOutputLookedUpRebuildsOnceBuilt) {
  write_manifest("@/reader.txt = run read %out\n@/other.txt = run o %out\n");
  const BuildDirectoryTree mounted(source, looking_up("other.txt"),
                                   coordinator);
  tree = &mounted;
  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 1");

  EXPECT_EQ(read_output(mounted, "other.txt"), "other");
  EXPECT_EQ(runs, 2);
}

// One still building when the rule of an output it looked up goes saw what is
// no longer there.
TEST_F(BuildDirectoryTreeMountLookupTest,
       AnOutputRemovedAfterALookupMidBuildRebuilds) {
  write_manifest("@/reader.txt = run read %out\n@/other.txt = run o %out\n");
  const BuildDirectoryTree mounted(
      source,
      [this](const Command&) {
        ++runs;
        static_cast<void>(tree->status_sync(
            "other.txt", OpenContext{.requester_pid = k_reader_pid}));
        if (runs == 1) {
          write_manifest("@/reader.txt = run read %out\n");
        }
        return TestSupportUtil::finished(
            built("build " + std::to_string(runs)));
      },
      coordinator);
  tree = &mounted;
  read_output(mounted, "reader.txt");

  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// One that looks an output up in the moment before its build puts it in place
// sees it as it was, however late in that build it looks.
TEST_F(BuildDirectoryTreeMountLookupTest,
       ALookupJustBeforeAnOutputIsPublishedRebuilds) {
  write_manifest("@/reader.txt = run read %out\n@/other.txt = run o %out\n");
  const BuildDirectoryTree mounted(
      source,
      [this](const Command& command) {
        if (command.output != "reader.txt") {
          return TestSupportUtil::finished(built("other"));
        }
        ++runs;
        if (runs == 1) {
          BuildDirectoryTreeTestUtil::before_next_publish([this] {
            static_cast<void>(tree->status_sync(
                "other.txt", OpenContext{.requester_pid = k_reader_pid}));
          });
          EXPECT_EQ(read_output(*tree, "other.txt"), "other");
        }
        return TestSupportUtil::finished(
            built("build " + std::to_string(runs)));
      },
      coordinator);
  tree = &mounted;
  read_output(mounted, "reader.txt");

  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// One that opens an output it looked up reads it up to date, so is not out of
// date for having looked, though the output was built between the two.
TEST_F(BuildDirectoryTreeMountLookupTest,
       AnOutputBuiltBetweenALookupAndAnOpenDoesNotRebuild) {
  write_manifest("@/reader.txt = run read %out\n@/other.txt = run o %out\n");
  const BuildDirectoryTree mounted(
      source,
      [this](const Command& command) {
        if (command.output != "reader.txt") {
          return TestSupportUtil::finished(built("other"));
        }
        ++runs;
        const OpenContext context{.requester_pid = k_reader_pid};
        static_cast<void>(tree->status_sync("other.txt", context));
        EXPECT_EQ(read_output(*tree, "other.txt"), "other");
        const auto opened =
            stdexec::sync_wait(tree->open("other.txt", context));
        EXPECT_TRUE(opened.has_value() && std::get<0>(*opened).has_value());
        return TestSupportUtil::finished(
            built("build " + std::to_string(runs)));
      },
      coordinator);
  tree = &mounted;
  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 1");

  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 1");
  EXPECT_EQ(runs, 1);
}

// One that never opens it is out of date, and what waits on it gets the build
// that replaces it.
TEST_F(BuildDirectoryTreeMountLookupTest,
       AnOutputBuiltAfterALookupMidBuildRebuildsBeforeItIsRead) {
  write_manifest("@/reader.txt = run read %out\n@/other.txt = run o %out\n");
  const BuildDirectoryTree mounted(
      source,
      [this](const Command& command) {
        if (command.output != "reader.txt") {
          return TestSupportUtil::finished(built("other"));
        }
        ++runs;
        static_cast<void>(tree->status_sync(
            "other.txt", OpenContext{.requester_pid = k_reader_pid}));
        EXPECT_EQ(read_output(*tree, "other.txt"), "other");
        return TestSupportUtil::finished(
            built("build " + std::to_string(runs)));
      },
      coordinator);
  tree = &mounted;
  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// An output opened during a first build is an input of it too, so an edit that
// puts that output out of date meanwhile does the same to what read it.
TEST_F(BuildDirectoryTreeMountLookupTest,
       AnOutputReadThenOutOfDateDuringAFirstBuildRebuilds) {
  source.write_file("input.txt", "old");
  write_manifest("@/reader.txt = run read %out\n@/other.txt = run o %out\n");
  const BuildDirectoryTree mounted(
      source,
      [this](const Command& command) {
        if (command.output != "reader.txt") {
          return TestSupportUtil::finished(BuildOutput{
              .content = std::string("other"), .inputs = {"input.txt"}});
        }
        ++runs;
        const auto opened = stdexec::sync_wait(tree->open(
            "other.txt", OpenContext{.requester_pid = k_reader_pid}));
        EXPECT_TRUE(opened.has_value() && std::get<0>(*opened).has_value());
        if (runs == 1) {
          source.write_file("input.txt", "newer");
        }
        return TestSupportUtil::finished(
            built("build " + std::to_string(runs)));
      },
      coordinator);
  tree = &mounted;
  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 2");
  EXPECT_EQ(runs, 2);
}

// So is an output looked for and not found, which a new rule then declares -
// but one looked for only after that saw it as it is.
TEST_F(BuildDirectoryTreeMountLookupTest,
       ARuleAddedDuringAFirstBuildRebuildsOnlyWhatLookedBefore) {
  const std::string_view rules = "@/reader.txt = run read %out\n";
  for (const bool looks_before : {true, false}) {
    write_manifest(rules);
    runs = 0;
    const BuildDirectoryTree mounted(
        source,
        [&](const Command&) {
          ++runs;
          const OpenContext context{.requester_pid = k_reader_pid};
          if (looks_before) {
            static_cast<void>(tree->ls_sync("", context));
          }
          if (runs == 1) {
            write_manifest(std::string(rules) + "@/later.txt = run l %out\n");
          }
          static_cast<void>(tree->ls_sync("", context));
          return TestSupportUtil::finished(
              built("build " + std::to_string(runs)));
        },
        coordinator);
    tree = &mounted;
    EXPECT_EQ(read_output(mounted, "reader.txt"),
              looks_before ? "build 2" : "build 1");
  }
}

// What reads an output whose command writes its own input goes out of date
// each time that builds, and is not rebuilt for that without end either.
TEST_F(BuildDirectoryTreeMountLookupTest,
       AReaderOfAnOutputWritingItsInputIsNotRebuiltForever) {
  source.write_file("input.txt", "");
  const auto rules = [](std::string_view command) {
    return std::format(
        "@/reader.txt = run read %out\n"
        "    %build = all\n"
        "@/other.txt = run {} %out\n",
        command);
  };
  write_manifest(rules("settle"));

  const DeferredRunner readers;
  const DeferredRunner others;
  const BuildDirectoryTree mounted(
      source,
      [read = readers.runner(), other = others.runner()](Command command) {
        return command.output == "reader.txt" ? read(std::move(command))
                                              : other(std::move(command));
      },
      coordinator, {}, nullptr, {}, BuildMode::requested);

  // Each build of the reader opens the other output.
  std::atomic<bool> done = false;
  std::atomic<int> read = 0;
  std::thread reading([&] {
    while (!done) {
      if (readers.runs() == read) {
        std::this_thread::yield();
        continue;
      }
      const auto opened = stdexec::sync_wait(mounted.open(
          "other.txt", OpenContext{.requester_pid = k_reader_pid}));
      EXPECT_TRUE(opened.has_value() && std::get<0>(*opened).has_value());
      ++read;
      readers.complete(built("read"));
    }
  });
  // Settled, so far.
  mounted.start();
  EXPECT_TRUE(others.wait_for_runs(1));
  others.complete(built("settled"));
  EXPECT_TRUE(eventually([&] { return mounted.status_report().empty(); }));
  EXPECT_EQ(readers.runs(), 1);

  write_manifest(rules("write-input"));
  for (int i = 2;; ++i) {
    if (!eventually([&] {
          return others.runs() >= i || mounted.status_report().empty();
        }) ||
        others.runs() < i) {
      break;
    }
    // Only once waited on, or an open yet to come back from the build before
    // would start another.
    EXPECT_TRUE(eventually([&] { return coordinator.stats().waits == 1; }));
    // Ends, so that a loop fails this test rather than hangs it.
    if (i >= 50) {
      others.complete(built("settled"));
      continue;
    }
    const int stopped = others.stopped();
    source.write_file("input.txt", std::to_string(i));
    if (others.stopped() == stopped) {
      others.complete(
          BuildOutput{.content = std::to_string(i), .inputs = {"input.txt"}});
    }
  }
  EXPECT_TRUE(mounted.status_report().empty());
  EXPECT_EQ(readers.runs(), 5);
  EXPECT_EQ(others.runs(), 17);

  done = true;
  reading.join();
}

// A lookup from no build of ours - a person at a shell, say - records nothing.
TEST_F(BuildDirectoryTreeMountLookupTest, ALookupFromNoBuildIsNotAnInput) {
  write_manifest("@/reader.txt = run read %out\n");
  const BuildDirectoryTree mounted(source, looking_up("nothing"), coordinator);
  tree = &mounted;
  static_cast<void>(
      mounted.status_sync("later.txt", OpenContext{.requester_pid = 99}));
  EXPECT_EQ(read_output(mounted, "reader.txt"), "build 1");

  write_manifest("@/reader.txt = run read %out\n@/later.txt = run l %out\n");
  EXPECT_EQ(runs, 1);
}

// Imports: other manifests whose outputs go under a directory of `@/`.
// ---------------------------------------------------------------------------

// A runner whose output names the command it ran and where, recording each.
CommandRunner echoing_where(std::vector<Command>& commands) {
  return [&commands](Command command) {
    commands.push_back(command);
    return TestSupportUtil::finished(built(
        "ran " + command.text + " in " + std::format("{}", command.directory)));
  };
}

TEST_F(BuildDirectoryTreeTest, ServesAnImportedManifestUnderItsPrefix) {
  write_manifest(
      "@/style.css = run sass style.scss %out\n"
      "@/blog/ = import blog/build.makebelieve\n"
      "    css = @/style.css\n");
  source.make_directory("blog");
  source.write_file("blog/build.makebelieve",
                    "@/index.html = run pandoc --css $css index.md -o %out\n"
                    "@/about.md = copy about.md\n");
  std::vector<Command> commands;
  const BuildDirectoryTree tree(source, echoing_where(commands));

  EXPECT_EQ(read_output(tree, "blog/index.html"),
            "ran pandoc --css @/style.css index.md -o %out in blog");
  ASSERT_EQ(commands.size(), 1U);
  EXPECT_EQ(commands[0].output, Path("blog/index.html"));
  EXPECT_EQ(commands[0].directory, Path("blog"));
  EXPECT_EQ(read_output(tree, "blog/about.md"), "ran blog/about.md in ");
  EXPECT_EQ(commands[1].action, Manifest::Action::Copy);
  EXPECT_EQ(read_output(tree, "style.css"), "ran sass style.scss %out in ");
}

TEST_F(BuildDirectoryTreeTest, AnEditToAnImportedManifestIsApplied) {
  write_manifest("@/blog/ = import blog.makebelieve\n");
  source.write_file("blog.makebelieve", "@/a.txt = run a %out\n");
  std::vector<std::string> commands;
  std::vector<std::string> problems;
  const BuildDirectoryTree tree(
      source, echoing(commands),
      [&problems](const std::string& text) { problems.push_back(text); });
  EXPECT_EQ(read_output(tree, "blog/a.txt"), "ran a %out");

  source.write_file("blog.makebelieve",
                    "@/a.txt = run a %out\n@/b.txt = run b %out\n");
  EXPECT_EQ(output_size(tree, "blog/a.txt"), 10U);  // kept its built content
  EXPECT_EQ(read_output(tree, "blog/b.txt"), "ran b %out");

  // A bad edit names its file and keeps what was there, until it is fixed.
  source.write_file("blog.makebelieve", "@/a.txt = run a %out\nnot a rule\n");
  ASSERT_EQ(problems.size(), 1U);
  EXPECT_TRUE(problems[0].starts_with("blog.makebelieve:2: ")) << problems[0];
  EXPECT_EQ(output_size(tree, "blog/b.txt"), 10U);
  EXPECT_EQ(tree.status_report().substr(0, 20), "blog.makebelieve:2: ");

  source.write_file("blog.makebelieve", "@/c.txt = run c %out\n");
  EXPECT_FALSE(tree.status_sync("blog/a.txt").has_value());
  EXPECT_EQ(read_output(tree, "blog/c.txt"), "ran c %out");
  EXPECT_EQ(tree.status_report(), "");

  // Removing it is an edit too.
  source.remove("blog.makebelieve");
  ASSERT_EQ(problems.size(), 2U);
  EXPECT_TRUE(problems[1].starts_with("blog.makebelieve: ")) << problems[1];
  source.write_file("blog.makebelieve", "@/d.txt = run d %out\n");
  EXPECT_EQ(read_output(tree, "blog/d.txt"), "ran d %out");
}

TEST_F(BuildDirectoryTreeTest, APatternImportFollowsTheFilesItMatches) {
  write_manifest(
      "@/$name/ = import posts/*{name}.makebelieve\n"
      "    site = Example\n");
  source.make_directory("posts");
  source.write_file("posts/a.makebelieve",
                    "@/extra.html = run render $name $site %out\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  EXPECT_EQ(read_output(tree, "a/extra.html"), "ran render a Example %out");

  source.write_file("posts/b.makebelieve",
                    "@/extra.html = run render $name $site %out\n");
  EXPECT_EQ(read_output(tree, "b/extra.html"), "ran render b Example %out");

  source.remove("posts/a.makebelieve");
  EXPECT_FALSE(tree.status_sync("a").has_value());
  EXPECT_EQ(output_size(tree, "b/extra.html"), 25U);
}

TEST_F(BuildDirectoryTreeTest, ImportsSeeTheRulesAboveThemAndNestInTurn) {
  write_manifest(
      "!page = run pandoc %in -o %out\n"
      "@/blog/ = import blog/build.makebelieve\n");
  source.make_directory("blog");
  source.make_directory("blog/drafts");
  source.write_file("blog/build.makebelieve",
                    "@/index.html = !page index.md\n"
                    "@/drafts/ = import drafts/build.makebelieve\n");
  source.write_file("blog/drafts/build.makebelieve",
                    "@/first.html = !page first.md\n");
  std::vector<Command> commands;
  const BuildDirectoryTree tree(source, echoing_where(commands));
  EXPECT_EQ(read_output(tree, "blog/index.html"),
            "ran pandoc index.md -o %out in blog");
  EXPECT_EQ(read_output(tree, "blog/drafts/first.html"),
            "ran pandoc first.md -o %out in blog/drafts");
}

TEST_F(BuildDirectoryTreeTest, ABadImportIsReportedInTheFileImportingIt) {
  const std::vector<
      std::tuple<std::string_view, std::string_view, std::string_view>>
      cases = {
          {"@/blog/ = import missing.makebelieve\n", "",
           "missing.makebelieve: "},
          {"@/blog/ = import blog.makebelieve\n    css = x\n",
           "@/a.txt = run a %out\n",
           "build.makebelieve:2: `@/blog/ = import blog.makebelieve` sets "
           "`$css`, which `blog.makebelieve` never uses"},
          {"@/blog/ = import blog.makebelieve\n",
           "@/again/ = import build.makebelieve\n",
           "blog.makebelieve:1: `@/again/ = import build.makebelieve` "
           "imports `build.makebelieve`, which imports it in turn"},
          {"@/blog/ = import blog.makebelieve\n", "@/a.txt = copy @/b.txt\n",
           "blog.makebelieve:1: `@/blog/a.txt` copies `@/blog/b.txt`, which "
           "is not declared"},
      };
  for (const auto& [manifest, imported, problem] : cases) {
    write_manifest(manifest);
    if (!imported.empty()) {
      source.write_file("blog.makebelieve", imported);
    }
    std::vector<std::string> commands;
    try {
      const BuildDirectoryTree tree(source, echoing(commands));
      ADD_FAILURE() << "expected " << manifest << " to be rejected";
    } catch (const std::runtime_error& error) {
      EXPECT_TRUE(std::string_view(error.what()).starts_with(problem))
          << error.what();
    }
    if (!imported.empty()) {
      source.remove("blog.makebelieve");
    }
  }
}

TEST_F(BuildDirectoryTreeTest, AConflictAcrossFilesNamesEachFile) {
  write_manifest(
      "@/blog/index.html = run ./gen.sh\n"
      "@/blog/ = import blog.makebelieve\n");
  source.write_file("blog.makebelieve", "@/index.html = run pandoc\n");
  std::vector<std::string> commands;
  const BuildDirectoryTree tree(source, echoing(commands));
  EXPECT_EQ(open_error(tree, "blog/index.html"), std::errc::io_error);
  EXPECT_EQ(tree.status_report(),
            "@/blog/index.html is claimed by more than one rule:\n"
            "    blog.makebelieve:1: @/index.html = run pandoc\n"
            "    build.makebelieve:1: @/blog/index.html = run ./gen.sh\n");
}

// A command an import gives a working directory runs there, though what it
// reads is still relative to the manifest's directory, so changing it
// rebuilds the output.
TEST_F(BuildDirectoryTreeTest, RunsAnImportedCommandInItsWorkingDirectory) {
  using namespace std::chrono_literals;

  std::filesystem::create_directories(work / "blog");
  write_input("blog/post.txt", "v1");
  write_input("build.makebelieve", "@/blog/ = import blog/build.makebelieve\n");
  write_input("blog/build.makebelieve",
              "@/post.txt = capture cmake -E cat post.txt\n");
  const RealDirectoryTree real_source(work, io);
  const BuildDirectoryTree tree(real_source, shell());
  EXPECT_EQ(read_output(tree, "blog/post.txt"), "v1");

  write_input("blog/post.txt", "v2-changed");
  std::string content;
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  do {
    std::this_thread::sleep_for(50ms);
    content = read_output(tree, "blog/post.txt");
  } while (content != "v2-changed" &&
           std::chrono::steady_clock::now() < deadline);
  EXPECT_EQ(content, "v2-changed");
}

// A runner whose `gen %out` builds a manifest - `text`, or fails if `fails` -
// reading gen.txt, and whose other commands say what they ran and where.
class Generator {
  std::mutex m_mutex;
  std::string m_text;
  bool m_fails = false;
  int m_runs = 0;

 public:
  void set(std::string text, bool fails = false) {
    const std::lock_guard lock(m_mutex);
    m_text = std::move(text);
    m_fails = fails;
  }

  [[nodiscard]] int runs() {
    const std::lock_guard lock(m_mutex);
    return m_runs;
  }

  [[nodiscard]] CommandRunner runner() {
    return [this](const Command& command) {
      if (command.text != "gen %out") {
        return TestSupportUtil::finished(
            built("ran " + command.text + " in " +
                  std::format("{}", command.directory)));
      }
      const std::lock_guard lock(m_mutex);
      ++m_runs;
      if (m_fails) {
        return TestSupportUtil::finished(std::unexpected(BuildFailure(
            std::make_error_code(std::errc::io_error), {Input("gen.txt")})));
      }
      return TestSupportUtil::finished(
          BuildOutput{.content = m_text, .inputs = {Input("gen.txt")}});
    };
  }
};

constexpr std::string_view k_generating =
    "@/gen/blog.makebelieve = run gen %out\n"
    "@/blog/ = import @/gen/blog.makebelieve\n";

// Whether a look at @a path, as through the mount, finds something there.
bool found(const BuildDirectoryTree& tree, const Path& path) {
  const auto looked =
      TestSupportUtil::await_look(tree.status(path, k_somebody));
  return looked.has_value() && looked->has_value();
}

// A generated manifest has no rules until it is built - which a look in its
// directory of outputs waits for - and then its commands run beside it; once
// what it read changes, it is rebuilt, and its rules follow.
TEST_F(BuildDirectoryTreeTest, ServesAGeneratedManifestOnceBuilt) {
  source.write_file("gen.txt", "v1");
  write_manifest(k_generating);
  Generator generator;
  generator.set("@/a.txt = run a %out\n@/b.txt = copy @/a.txt\n");
  const BuildDirectoryTree tree(source, generator.runner());
  EXPECT_FALSE(tree.status_sync("blog/a.txt").has_value());
  EXPECT_EQ(generator.runs(), 0);

  EXPECT_TRUE(found(tree, "blog/a.txt"));
  EXPECT_EQ(generator.runs(), 1);
  EXPECT_EQ(read_output(tree, "blog/a.txt"), "ran a %out in @/gen");
  EXPECT_EQ(read_output(tree, "blog/b.txt"), "ran a %out in @/gen");

  generator.set("@/c.txt = run c %out\n");
  source.write_file("gen.txt", "v2");
  EXPECT_TRUE(found(tree, "blog/c.txt"));
  EXPECT_EQ(generator.runs(), 2);
  EXPECT_FALSE(tree.status_sync("blog/a.txt").has_value());
  EXPECT_EQ(read_output(tree, "blog/c.txt"), "ran c %out in @/gen");
}

// The names a listing of @a path, as through the mount, gives, sorted, or
// nothing if it cannot be listed.
std::optional<std::vector<std::string>> listed(const BuildDirectoryTree& tree,
                                               const Path& path) {
  const auto entries = TestSupportUtil::await_look(tree.ls(path, k_somebody));
  if (!entries.has_value() || !entries->has_value()) {
    return std::nullopt;
  }
  std::vector<std::string> names;
  for (const TreeEntry& entry : **entries) {
    names.push_back(std::format("{}", entry.path.relative_to(path)));
  }
  std::ranges::sort(names);
  return names;
}

// The directory a generated manifest is imported to is there from the start,
// with those on the way to it, so whatever walks the tree finds it. Only
// looking inside it builds the manifest, not listing its parent or looking at
// the directory itself.
TEST_F(BuildDirectoryTreeTest,
       ListsAGeneratedManifestsDirectoryBeforeItIsBuilt) {
  using Names = std::vector<std::string>;
  source.write_file("gen.txt", "v1");
  write_manifest(
      "@/gen/blog.makebelieve = run gen %out\n"
      "@/a/b/ = import @/gen/blog.makebelieve\n");
  Generator generator;
  generator.set("@/a.txt = run a %out\n");
  const BuildDirectoryTree tree(source, generator.runner());
  EXPECT_EQ(listed(tree, {}), (Names{"a", "gen"}));
  EXPECT_EQ(listed(tree, "a"), Names{"b"});
  EXPECT_TRUE(found(tree, "a/b"));
  EXPECT_EQ(generator.runs(), 0);

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });
  EXPECT_EQ(listed(tree, "a/b"), Names{"a.txt"});
  EXPECT_EQ(generator.runs(), 1);
  // Its entries changed, but it did not itself come.
  EXPECT_TRUE(std::ranges::contains(changed, Path("a/b")));
  EXPECT_TRUE(std::ranges::contains(changed, Path("a/b/a.txt")));
  EXPECT_FALSE(std::ranges::contains(changed, Path("a")));
}

// A runner that builds each output holding what @a contents maps it to, or
// fails if that is empty, counting its runs in @a runs.
CommandRunner building(std::map<Path, std::string> contents, int& runs) {
  return [contents = std::move(contents), &runs](const Command& command) {
    ++runs;
    const std::string& content = contents.at(command.output);
    if (content.empty()) {
      return TestSupportUtil::finished(std::unexpected(
          BuildFailure(std::make_error_code(std::errc::io_error))));
    }
    return TestSupportUtil::finished(built(content));
  };
}

// A copy, in the manifest importing it, of an output only a generated manifest
// declares builds that manifest first, and follows what it then says.
TEST_F(BuildDirectoryTreeTest, CopiesAnOutputAGeneratedManifestDeclares) {
  source.write_file("gen.txt", "v1");
  write_manifest(std::string(k_generating) +
                 "@/copy.txt = copy @/blog/a.txt\n");
  Generator generator;
  generator.set("@/a.txt = run a %out\n");
  std::vector<std::string> problems;
  const BuildDirectoryTree tree(
      source, generator.runner(),
      [&](const std::string& text) { problems.push_back(text); });
  EXPECT_EQ(generator.runs(), 0);
  // Copied once: its source being declared meanwhile puts nothing out of date.
  int published = 0;
  {
    const Subscription subscription =
        tree.subscribe_to_changes([&published](const DirectoryTreeDiff& diff) {
          published += diff.changed_paths.contains("copy.txt") ? 1 : 0;
        });
    EXPECT_EQ(read_output(tree, "copy.txt"), "ran a %out in @/gen");
  }
  EXPECT_EQ(published, 1);
  EXPECT_EQ(generator.runs(), 1);

  generator.set("@/a.txt = run other %out\n");
  source.write_file("gen.txt", "v2");
  EXPECT_EQ(read_output(tree, "copy.txt"), "ran other %out in @/gen");
  EXPECT_EQ(problems, std::vector<std::string>{});
}

// One it turns out not to declare, or to declare as a directory, fails the
// copy alone, until it does.
TEST_F(BuildDirectoryTreeTest, ACopyOfWhatAGeneratedManifestLacksFails) {
  source.write_file("gen.txt", "v1");
  write_manifest(std::string(k_generating) +
                 "@/copy.txt = copy @/blog/a.txt\n"
                 "@/other.txt = run other %out\n");
  Generator generator;
  generator.set("@/b.txt = run b %out\n");
  std::vector<std::string> problems;
  const BuildDirectoryTree tree(
      source, generator.runner(),
      [&](const std::string& text) { problems.push_back(text); });
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "copy.txt").has_value());
  EXPECT_TRUE(tree.status_report().contains(
      "cannot copy [@/blog/a.txt]: it is not declared"))
      << tree.status_report();
  EXPECT_EQ(read_output(tree, "other.txt"), "ran other %out in ");
  EXPECT_TRUE(found(tree, "blog/b.txt"));

  generator.set("@/a.txt/** = run a %out\n");
  source.write_file("gen.txt", "v2");
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "copy.txt").has_value());
  EXPECT_TRUE(tree.status_report().contains(
      "cannot copy [@/blog/a.txt]: it is a directory output"))
      << tree.status_report();

  generator.set("@/a.txt = run a %out\n");
  source.write_file("gen.txt", "v3");
  EXPECT_EQ(read_output(tree, "copy.txt"), "ran a %out in @/gen");
  EXPECT_EQ(tree.status_report(), "");
  EXPECT_EQ(problems, std::vector<std::string>{});
}

// A generated manifest reading a copy of what it alone could declare cannot
// wait on itself, so the copy fails.
TEST_F(BuildDirectoryTreeTest, AGeneratedManifestCopyingFromItselfFails) {
  write_manifest(
      "@/gen.makebelieve = copy @/blog/a.txt\n"
      "@/blog/ = import @/gen.makebelieve\n");
  int runs = 0;
  const BuildDirectoryTree tree(source, building({}, runs));
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "gen.makebelieve").has_value());
  EXPECT_FALSE(found(tree, "blog/a.txt"));
  EXPECT_EQ(runs, 0);
}

// A look that comes once a generated manifest is built, but before its rules
// are in place, waits for them as one that came while it was building does.
TEST_F(BuildDirectoryTreeTest, LooksWaitForAGeneratedManifestsRules) {
  using namespace std::chrono_literals;
  // The problems of one manifest are reported as the other's rules are about to
  // be put in place, which is when to look.
  write_manifest(
      "@/bad.makebelieve = run bad %out\n"
      "@/bad/ = import @/bad.makebelieve\n"
      "@/good.makebelieve = run good %out\n"
      "@/good/ = import @/good.makebelieve\n"
      "@/copy.txt = copy @/good/a.txt\n");
  int runs = 0;
  std::function<void()> on_problem;
  const BuildDirectoryTree tree(
      source,
      building({{"bad.makebelieve", "not a rule\n"},
                {"good.makebelieve", "@/a.txt = run a %out\n"},
                {"good/a.txt", "a"}},
               runs),
      [&on_problem](const std::string&) {
        if (on_problem) {
          std::exchange(on_problem, nullptr)();
        }
      });
  EXPECT_FALSE(found(tree, "bad/x.txt"));

  std::future<bool> look;
  std::future<std::string> copy;
  on_problem = [&] {
    look = std::async(std::launch::async,
                      [&tree] { return found(tree, "good/a.txt"); });
    copy = std::async(std::launch::async,
                      [&tree] { return read_output(tree, "copy.txt"); });
    // Time for either to go ahead without the rules, were it to.
    EXPECT_EQ(look.wait_for(100ms), std::future_status::timeout);
    EXPECT_EQ(copy.wait_for(100ms), std::future_status::timeout);
  };
  EXPECT_TRUE(found(tree, "good/a.txt"));
  ASSERT_TRUE(look.valid());
  EXPECT_TRUE(look.get());
  EXPECT_EQ(copy.get(), "a");
}

constexpr std::string_view k_chained =
    "@/gen.makebelieve = run gen %out\n"
    "@/a/ = import @/z/inner.makebelieve\n"
    "@/z/ = import @/gen.makebelieve\n";

// A generated manifest may be declared by another, which a look in the
// directory the first fills then waits for as well, however it looks.
TEST_F(BuildDirectoryTreeTest, LooksWaitForTheManifestDeclaringTheirs) {
  write_manifest(k_chained);
  const std::map<Path, std::string> contents = {
      {"gen.makebelieve", "@/inner.makebelieve = run inner %out\n"},
      {"z/inner.makebelieve", "@/x.txt = run x %out\n"},
      {"a/x.txt", "x"}};
  {
    int runs = 0;
    const BuildDirectoryTree tree(source, building(contents, runs));
    EXPECT_EQ(listed(tree, {}),
              (std::vector<std::string>{"a", "gen.makebelieve", "z"}));
    EXPECT_EQ(runs, 0);
    EXPECT_EQ(listed(tree, "a"), std::vector<std::string>{"x.txt"});
    EXPECT_EQ(runs, 2);
  }
  {
    int runs = 0;
    const BuildDirectoryTree tree(source, building(contents, runs));
    EXPECT_TRUE(found(tree, "a/x.txt"));
    EXPECT_EQ(runs, 2);
  }
  {
    int runs = 0;
    const BuildDirectoryTree tree(source, building(contents, runs));
    EXPECT_EQ(read_output(tree, "a/x.txt"), "x");
    EXPECT_EQ(runs, 3);
  }
}

// So does a look in a directory only a generated manifest's import, or
// directory output, gives.
TEST_F(BuildDirectoryTreeTest, LooksWaitForWhatAGeneratedManifestImports) {
  write_manifest(
      "@/gen.makebelieve = run gen %out\n@/z/ = import @/gen.makebelieve\n");
  int runs = 0;
  const BuildDirectoryTree tree(
      source, building({{"gen.makebelieve",
                         "@/inner.makebelieve = run inner %out\n"
                         "@/sub/ = import @/inner.makebelieve\n"},
                        {"z/inner.makebelieve", "@/x.txt = run x %out\n"},
                        {"z/sub/x.txt", "x"}},
                       runs));
  EXPECT_TRUE(found(tree, "z/sub/x.txt"));
  EXPECT_EQ(runs, 2);
}

// So does a copy, whether the manifest importing the last in the chain is the
// one it is in or is generated too, and nothing else is built for it.
TEST_F(BuildDirectoryTreeTest, CopiesWaitForAChainOfGeneratedManifests) {
  const std::string unrelated =
      "@/other.makebelieve = run other %out\n"
      "@/other/ = import @/other.makebelieve\n";
  {
    write_manifest(std::string(k_chained) + unrelated +
                   "@/copy.txt = copy @/a/x.txt\n");
    int runs = 0;
    const BuildDirectoryTree tree(
        source,
        building({{"gen.makebelieve", "@/inner.makebelieve = run inner %out\n"},
                  {"z/inner.makebelieve", "@/x.txt = run x %out\n"},
                  {"a/x.txt", "x"}},
                 runs));
    EXPECT_EQ(read_output(tree, "copy.txt"), "x");
    EXPECT_EQ(runs, 3);
  }
  write_manifest(
      "@/one.makebelieve = run one %out\n"
      "@/z/ = import @/one.makebelieve\n" +
      unrelated + "@/copy.txt = copy @/z/sub/deep/x.txt\n");
  int runs = 0;
  const BuildDirectoryTree tree(
      source, building({{"one.makebelieve",
                         "@/two.makebelieve = run two %out\n"
                         "@/sub/ = import @/two.makebelieve\n"},
                        {"z/two.makebelieve",
                         "@/three.makebelieve = run three %out\n"
                         "@/deep/ = import @/three.makebelieve\n"},
                        {"z/sub/three.makebelieve", "@/x.txt = run x %out\n"},
                        {"z/sub/deep/x.txt", "x"}},
                       runs));
  EXPECT_EQ(read_output(tree, "copy.txt"), "x");
  EXPECT_EQ(runs, 4);
}

// One in a chain that fails leaves what it would have filled empty, and is
// built only once for a look; and manifests that only each other would declare
// hold nothing.
TEST_F(BuildDirectoryTreeTest, LooksEndWhereAChainOfManifestsDoes) {
  write_manifest(k_chained);
  {
    int runs = 0;
    const BuildDirectoryTree tree(source,
                                  building({{"gen.makebelieve", ""}}, runs));
    EXPECT_EQ(listed(tree, "a"), std::vector<std::string>{});
    EXPECT_EQ(runs, 1);
  }
  write_manifest(
      "@/a/ = import @/z/a.makebelieve\n@/z/ = import @/a/z.makebelieve\n");
  int runs = 0;
  const BuildDirectoryTree tree(source, building({}, runs));
  EXPECT_EQ(listed(tree, "a"), std::vector<std::string>{});
  EXPECT_FALSE(found(tree, "z/x.txt"));
  EXPECT_EQ(runs, 0);
}

// That directory stays, empty, while the manifest fails to build or declares
// nothing, and goes with the import.
TEST_F(BuildDirectoryTreeTest, AGeneratedManifestsDirectoryStaysWhileImported) {
  using Names = std::vector<std::string>;
  source.write_file("gen.txt", "v1");
  write_manifest(k_generating);
  Generator generator;
  generator.set("", true);
  const BuildDirectoryTree tree(source, generator.runner());
  EXPECT_EQ(listed(tree, "blog"), Names{});
  EXPECT_EQ(generator.runs(), 1);
  EXPECT_EQ(listed(tree, {}), (Names{"blog", "gen"}));

  generator.set("@/a.txt = run a %out\n");
  source.write_file("gen.txt", "v2");
  EXPECT_EQ(listed(tree, "blog"), Names{"a.txt"});

  generator.set("");
  source.write_file("gen.txt", "v3");
  EXPECT_EQ(listed(tree, "blog"), Names{});
  EXPECT_EQ(listed(tree, {}), (Names{"blog", "gen"}));

  write_manifest("@/gen/blog.makebelieve = run gen %out\n");
  EXPECT_EQ(listed(tree, {}), Names{"gen"});

  write_manifest(k_generating);
  EXPECT_EQ(listed(tree, {}), (Names{"blog", "gen"}));
}

// An output can take the place of a generated manifest's directory, and give
// it back.
TEST_F(BuildDirectoryTreeTest, AnOutputCanReplaceAGeneratedManifestsDirectory) {
  source.write_file("gen.txt", "v1");
  write_manifest(k_generating);
  Generator generator;
  generator.set("");
  const BuildDirectoryTree tree(source, generator.runner());

  write_manifest(std::string(k_generating) + "@/blog = run b %out\n");
  EXPECT_TRUE(std::holds_alternative<FileInfo>(*tree.status_sync("blog")));
  EXPECT_EQ(read_output(tree, "blog"), "ran b %out in ");

  write_manifest(k_generating);
  EXPECT_TRUE(std::holds_alternative<DirectoryInfo>(*tree.status_sync("blog")));

  write_manifest(std::string(k_generating) + "@/blog/** = run b %out\n");
  EXPECT_TRUE(std::holds_alternative<DirectoryInfo>(*tree.status_sync("blog")));

  write_manifest(k_generating);
  EXPECT_TRUE(std::holds_alternative<DirectoryInfo>(*tree.status_sync("blog")));
}

// A build that listed the directory a generated manifest's directory is in is
// rebuilt when the import goes, but not when the manifest is built.
TEST_F(BuildDirectoryTreeTest, AGeneratedManifestsDirectoryIsAnInput) {
  source.write_file("gen.txt", "v1");
  const std::string importing =
      std::string(k_generating) + "@/list.txt = run list %out\n";
  write_manifest(importing);
  Generator generator;
  generator.set("@/a.txt = run a %out\n");
  int runs = 0;
  const BuildDirectoryTree tree(
      source, [&](const Command& command) -> BuildSender {
        if (command.output != "list.txt") {
          return generator.runner()(command);
        }
        ++runs;
        return TestSupportUtil::finished(BuildOutput{
            .content = std::string("listed"), .inputs = {Input("@/", true)}});
      });
  EXPECT_EQ(read_output(tree, "list.txt"), "listed");
  EXPECT_TRUE(found(tree, "blog/a.txt"));
  EXPECT_EQ(read_output(tree, "list.txt"), "listed");
  EXPECT_EQ(runs, 1);

  write_manifest(
      "@/gen/blog.makebelieve = run gen %out\n@/list.txt = run list %out\n");
  EXPECT_EQ(read_output(tree, "list.txt"), "listed");
  EXPECT_EQ(runs, 2);
}

// Building only what is opened, a generated manifest is still rebuilt as soon
// as what it read changes, so the outputs it declares follow.
TEST_F(BuildDirectoryTreeTest, RequestedStillRebuildsAGeneratedManifest) {
  source.write_file("gen.txt", "v1");
  write_manifest(k_generating);
  Generator generator;
  generator.set("@/a.txt = run a %out\n");
  const BuildDirectoryTree tree(source, generator.runner(), {}, nullptr, {},
                                BuildMode::requested);
  EXPECT_TRUE(found(tree, "blog/a.txt"));
  EXPECT_EQ(generator.runs(), 1);

  generator.set("@/c.txt = run c %out\n");
  source.write_file("gen.txt", "v2");
  EXPECT_EQ(generator.runs(), 2);
  EXPECT_TRUE(tree.status_sync("blog/c.txt").has_value());
}

// A generated manifest is first built as its `%build` says - so where
// everything else is built from the start, one held back holds back what it
// declares - and is then kept up to date whatever that is.
TEST_F(BuildDirectoryTreeTest, AGeneratedManifestIsKeptUpWhateverItsSetting) {
  for (const std::string_view build : {"requested", "predicted", "all"}) {
    for (const BuildMode mode :
         {BuildMode::requested, BuildMode::predicted, BuildMode::all}) {
      SCOPED_TRACE(std::format("{} under {}", build, static_cast<int>(mode)));
      source.write_file("gen.txt", "v1");
      write_manifest(
          std::format("@/gen/blog.makebelieve = run gen %out\n    %build = {}\n"
                      "@/blog/ = import @/gen/blog.makebelieve\n",
                      build));
      Generator generator;
      generator.set("@/a.txt = run a %out\n    %build = all\n");
      const BuildDirectoryTree tree(source, generator.runner(), {}, nullptr, {},
                                    mode);
      tree.start();
      EXPECT_EQ(generator.runs(), build == "all" ? 1 : 0);
      EXPECT_TRUE(found(tree, "blog/a.txt"));
      EXPECT_EQ(generator.runs(), 1);
      // What it declares is built as soon as it is, unopened.
      EXPECT_EQ(output_size(tree, "blog/a.txt"),
                std::string("ran a %out in @/gen").size());

      generator.set("@/c.txt = run c %out\n");
      source.write_file("gen.txt", "v2");
      EXPECT_EQ(generator.runs(), 2);
      EXPECT_TRUE(tree.status_sync("blog/c.txt").has_value());
    }
  }
}

// A generated manifest with bad lines, or whose build fails, is reported and
// keeps the rules it last had - and a look in its directory of outputs goes
// through to them - until it is fixed.
TEST_F(BuildDirectoryTreeTest, AGeneratedManifestKeepsItsLastGoodRules) {
  source.write_file("gen.txt", "v1");
  write_manifest(k_generating);
  Generator generator;
  generator.set("@/a.txt = run a %out\n");
  std::mutex mutex;
  std::vector<std::string> problems;
  const BuildDirectoryTree tree(source, generator.runner(),
                                [&](const std::string& text) {
                                  const std::lock_guard lock(mutex);
                                  problems.push_back(text);
                                });
  EXPECT_TRUE(found(tree, "blog/a.txt"));

  generator.set("@/a.txt = run a %out\nnot a rule\n");
  source.write_file("gen.txt", "v2");
  EXPECT_TRUE(found(tree, "blog/a.txt"));
  EXPECT_EQ(generator.runs(), 2);
  {
    const std::lock_guard lock(mutex);
    ASSERT_EQ(problems.size(), 1U);
    EXPECT_TRUE(problems[0].starts_with("@/gen/blog.makebelieve:2: "))
        << problems[0];
  }
  EXPECT_TRUE(tree.status_report().starts_with("@/gen/blog.makebelieve:2: "))
      << tree.status_report();

  generator.set("", true);
  source.write_file("gen.txt", "v3");
  EXPECT_TRUE(found(tree, "blog/a.txt"));
  EXPECT_EQ(generator.runs(), 3);
  EXPECT_EQ(read_output(tree, "blog/a.txt"), "ran a %out in @/gen");

  generator.set("@/b.txt = run b %out\n");
  source.write_file("gen.txt", "v4");
  EXPECT_TRUE(found(tree, "blog/b.txt"));
  EXPECT_FALSE(tree.status_sync("blog/a.txt").has_value());
  EXPECT_EQ(tree.status_report(), "");
}

// A generated manifest restored from the cache brings back the outputs it
// declares, built as they were, with nothing built again.
TEST_F(BuildDirectoryTreeCacheTest, AGeneratedManifestComesBackWithItsOutputs) {
  source.write_file("gen.txt", "v1");
  write_manifest(k_generating);
  Generator generator;
  generator.set("@/a.txt = run a %out\n");
  EXPECT_EQ(first_run(generator.runner(), {"blog/a.txt"}),
            std::vector<std::string>{"ran a %out in @/gen"});
  EXPECT_EQ(generator.runs(), 1);

  int others = 0;
  const BuildDirectoryTree tree(
      source,
      [&](const Command& command) {
        ++others;
        return generator.runner()(command);
      },
      {}, &reopen());
  ASSERT_TRUE(tree.status_sync("blog/a.txt").has_value());
  EXPECT_EQ(read_output(tree, "blog/a.txt"), "ran a %out in @/gen");
  EXPECT_EQ(others, 0);
  EXPECT_EQ(recorded(),
            (std::vector<Path>{"blog/a.txt", "gen/blog.makebelieve"}));
}

}  // namespace

// A runner for a directory output: each run calls @a write with how many runs
// there have been and the directory it builds in - the same each time, in
// @a root, as a real runner keeps it - and reports @a inputs.
CommandRunner writing_directory(
    int& runs,
    std::filesystem::path root,
    std::function<void(int, const std::filesystem::path&)> write,
    std::vector<Input> inputs = {}) {
  return [&runs, root = std::move(root), write = std::move(write),
          inputs = std::move(inputs)](const Command& command) {
    ++runs;
    const std::filesystem::path out = root / command.output.filename();
    std::filesystem::create_directories(out);
    write(runs, out);
    return TestSupportUtil::finished(BuildOutput{
        .content = DirectoryContent{.path = out}, .inputs = inputs});
  };
}

// Writes @a content to the file @a path, making its directories.
void write_file(const std::filesystem::path& path, std::string_view content) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << content;
}

// The names in the directory @a path of @a tree, sorted.
std::vector<std::string> names_in(const BuildDirectoryTree& tree,
                                  const Path& path) {
  std::vector<std::string> names;
  const auto entries = tree.ls_sync(path);
  EXPECT_TRUE(entries.has_value());
  for (const TreeEntry& entry : entries.value_or(std::vector<TreeEntry>{})) {
    names.push_back(
        std::format("{}", entry.path.relative_to(entry.path.parent())));
  }
  std::ranges::sort(names);
  return names;
}

// A directory output serves whatever its command left in its directory, files
// and directories alike - nothing before its first build.
TEST_F(BuildDirectoryTreeTest, ADirectoryOutputServesWhatItsCommandWrote) {
  write_manifest("@/out/** = run tsc --outDir %out\n");
  int runs = 0;
  const BuildDirectoryTree tree(
      source, writing_directory(
                  runs, scratch, [](int, const std::filesystem::path& out) {
                    write_file(out / "a.js", "a");
                    write_file(out / "lib" / "b.js", "b");
                    std::filesystem::create_directories(out / "empty");
                  }));
  EXPECT_EQ(runs, 0);
  EXPECT_TRUE(std::holds_alternative<DirectoryInfo>(*tree.status_sync("out")));
  EXPECT_TRUE(names_in(tree, "out").empty());

  EXPECT_EQ(read_output(tree, "out/lib/b.js"), "b");
  EXPECT_EQ(runs, 1);
  EXPECT_EQ(read_output(tree, "out/a.js"), "a");
  EXPECT_EQ(names_in(tree, "out"),
            (std::vector<std::string>{"a.js", "empty", "lib"}));
  EXPECT_TRUE(names_in(tree, "out/empty").empty());
  EXPECT_EQ(runs, 1);
  EXPECT_FALSE(DirectoryTreeUtil::open(tree, "out/missing.js").has_value());
}

// A directory output is built from the start, or only when something looks in
// it, as its `%build` says.
TEST_F(BuildDirectoryTreeTest, ADirectoryOutputIsBuiltAsItsSettingSays) {
  write_manifest(
      "@/all/** = run build %out\n    %build = all\n"
      "@/requested/** = run build %out\n    %build = requested\n");
  int runs = 0;
  const BuildDirectoryTree tree(
      source,
      writing_directory(runs, scratch,
                        [](int, const std::filesystem::path& out) {
                          write_file(out / "sub" / "a.txt", "a");
                        }),
      {}, nullptr, {}, BuildMode::all);
  tree.start();
  EXPECT_EQ(runs, 1);
  EXPECT_EQ(names_in(tree, "all/sub"), (std::vector<std::string>{"a.txt"}));
  EXPECT_FALSE(tree.is_requested("all"));
  EXPECT_TRUE(tree.is_requested("requested"));

  EXPECT_EQ(read_output(tree, "requested/sub/a.txt"), "a");
  EXPECT_EQ(runs, 2);
  EXPECT_TRUE(tree.is_requested("requested/sub/a.txt"));
}

TEST_F(BuildDirectoryTreeTest, ADirectoryOutputKeepsSiblingSubtreesSeparate) {
  write_manifest("@/dist/out/** = run build %out\n");
  int runs = 0;
  const BuildDirectoryTree tree(
      source, writing_directory(
                  runs, scratch, [](int, const std::filesystem::path& out) {
                    write_file(out / "left" / "nested" / "file", "left");
                    write_file(out / "right" / "nested" / "file", "right");
                  }));
  EXPECT_EQ(read_output(tree, "dist/out/left/nested/file"), "left");
  EXPECT_EQ(read_output(tree, "dist/out/right/nested/file"), "right");
  EXPECT_EQ(runs, 1);
}

// A rebuild hands the command what it left last time, serves what it leaves
// now - its own copy, so the next build can rewrite it - and tells
// subscribers of only what changed: a file it left alone is not rewritten.
TEST_F(BuildDirectoryTreeTest, ADirectoryOutputRebuildChangesOnlyWhatChanged) {
  source.write_file("input.txt", "v1");
  write_manifest("@/out/** = run build %out\n");
  int runs = 0;
  bool saw_last_build = false;
  const BuildDirectoryTree tree(
      source, writing_directory(
                  runs, scratch,
                  [&saw_last_build](int run, const std::filesystem::path& out) {
                    if (run == 1) {
                      write_file(out / "kept.txt", "kept");
                      write_file(out / "changed.txt", "old");
                      write_file(out / "gone" / "x.txt", "x");
                      return;
                    }
                    saw_last_build = std::filesystem::exists(out / "kept.txt");
                    write_file(out / "changed.txt", "new");
                    std::filesystem::remove_all(out / "gone");
                    write_file(out / "added.txt", "added");
                  },
                  {"input.txt"}));
  EXPECT_EQ(read_output(tree, "out/changed.txt"), "old");
  const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
      before = DirectoryTreeUtil::open(tree, "out/changed.txt");
  ASSERT_TRUE(before.has_value());
  const auto kept_mtime =
      std::get<FileInfo>(*tree.status_sync("out/kept.txt")).mtime;

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });
  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 2);
  EXPECT_TRUE(saw_last_build);

  EXPECT_EQ(names_in(tree, "out"),
            (std::vector<std::string>{"added.txt", "changed.txt", "kept.txt"}));
  EXPECT_EQ(read_output(tree, "out/changed.txt"), "new");
  EXPECT_EQ(read_output(tree, "out/added.txt"), "added");
  EXPECT_EQ(std::get<FileInfo>(*tree.status_sync("out/kept.txt")).mtime,
            kept_mtime);
  // What was opened before reads as it was.
  EXPECT_EQ(DirectoryTreeUtil::wait_read((*before)->read(0, 16)), "old");
  EXPECT_FALSE(std::ranges::contains(changed, "out/kept.txt"));
  EXPECT_TRUE(std::ranges::contains(changed, "out/changed.txt"));
  EXPECT_TRUE(std::ranges::contains(changed, "out/added.txt"));
}

// A file the command writes again with the bytes it held is unchanged, keeping
// the mtime it is served with, while one written with other bytes of the same
// size has changed.
TEST_F(BuildDirectoryTreeTest,
       ADirectoryOutputFileRewrittenAsItWasIsUnchanged) {
  source.write_file("input.txt", "v1");
  write_manifest("@/out/** = run build %out\n");
  int runs = 0;
  const BuildDirectoryTree tree(
      source, writing_directory(
                  runs, scratch,
                  [](int run, const std::filesystem::path& out) {
                    write_file(out / "same.txt", "same");
                    write_file(out / "other.txt", run == 1 ? "abc" : "xyz");
                    if (run == 1) {
                      // Long enough ago that the stamps are trusted, so only
                      // the rewrite makes them differ.
                      const auto old =
                          std::filesystem::file_time_type::clock::now() -
                          std::chrono::hours(1);
                      std::filesystem::last_write_time(out / "same.txt", old);
                      std::filesystem::last_write_time(out / "other.txt", old);
                    }
                  },
                  {"input.txt"}));
  EXPECT_EQ(read_output(tree, "out/same.txt"), "same");
  const auto same_mtime =
      std::get<FileInfo>(*tree.status_sync("out/same.txt")).mtime;

  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });
  source.write_file("input.txt", "v2");
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(read_output(tree, "out/other.txt"), "xyz");
  EXPECT_EQ(read_output(tree, "out/same.txt"), "same");
  EXPECT_EQ(std::get<FileInfo>(*tree.status_sync("out/same.txt")).mtime,
            same_mtime);
  EXPECT_FALSE(std::ranges::contains(changed, "out/same.txt"));
  EXPECT_TRUE(std::ranges::contains(changed, "out/other.txt"));
}

// Whatever read a file inside a directory output is out of date once the
// directory output is, and is rebuilt once it is.
TEST_F(BuildDirectoryTreeTest, AReaderOfADirectoryOutputIsRebuiltWithIt) {
  source.write_file("input.txt", "v1");
  write_manifest(
      "@/out/** = run build %out\n@/bundle.txt = run bundle @/out/a.js\n");
  int out_runs = 0;
  int bundle_runs = 0;
  const CommandRunner directory =
      writing_directory(out_runs, scratch,
                        [](int run, const std::filesystem::path& out) {
                          write_file(out / "a.js", "a" + std::to_string(run));
                        },
                        {"input.txt"});
  const BuildDirectoryTree tree(
      source, [&](const Command& command) -> BuildSender {
        if (command.output == "out") {
          return directory(command);
        }
        ++bundle_runs;
        return TestSupportUtil::finished(
            BuildOutput{.content = "bundle " + std::to_string(bundle_runs),
                        .inputs = {"@/out/a.js"}});
      });
  EXPECT_EQ(read_output(tree, "out/a.js"), "a1");
  EXPECT_EQ(read_output(tree, "bundle.txt"), "bundle 1");

  source.write_file("input.txt", "v2");
  EXPECT_EQ(out_runs, 2);
  EXPECT_EQ(read_output(tree, "bundle.txt"), "bundle 2");
}

// A rule that is a directory output in one manifest and a file in the next,
// or the other way about, is served as what it is now.
TEST_F(BuildDirectoryTreeTest, AnOutputCanBecomeADirectoryOutputAndBack) {
  write_manifest("@/out = run build %out\n");
  int runs = 0;
  const CommandRunner directory = writing_directory(
      runs, scratch, [](int, const std::filesystem::path& out) {
        write_file(out / "a.txt", "a");
      });
  const BuildDirectoryTree tree(
      source, [&](const Command& command) -> BuildSender {
        if (command.directory_output) {
          return directory(command);
        }
        return TestSupportUtil::finished(built("file"));
      });
  EXPECT_EQ(read_output(tree, "out"), "file");

  write_manifest("@/out/** = run build %out\n");
  EXPECT_EQ(read_output(tree, "out/a.txt"), "a");

  write_manifest("@/out = run build %out\n");
  EXPECT_EQ(read_output(tree, "out"), "file");
}

// A failed build fails every look inside, as an open of a failed output does.
TEST_F(BuildDirectoryTreeTest, AFailedDirectoryOutputFailsLooksInside) {
  write_manifest("@/out/** = run build %out\n");
  const BuildDirectoryTree tree(source, [](const Command&) {
    return TestSupportUtil::finished(BuildResult(std::unexpected(
        BuildFailure(std::make_error_code(std::errc::io_error)))));
  });
  EXPECT_EQ(DirectoryTreeUtil::open(tree, "out/a.js").error(),
            std::errc::io_error);
  EXPECT_NE(tree.status_report().find("@/out failed"), std::string::npos);
}

// A restart serves a directory output as its last build left it - each file
// with the mtime it had - without building it.
TEST_F(BuildDirectoryTreeCacheTest, ARestartServesADirectoryOutput) {
  source.write_file("input.txt", "v1");
  write_manifest("@/out/** = run build %out\n");
  int runs = 0;
  const auto write = [](int, const std::filesystem::path& out) {
    write_file(out / "a.js", "a");
    write_file(out / "lib" / "b.js", "b");
    std::filesystem::create_directories(out / "empty");
  };
  std::chrono::file_clock::time_point built_a;
  {
    const BuildDirectoryTree tree(
        source, writing_directory(runs, scratch, write, {"input.txt"}), {},
        &*cache);
    EXPECT_EQ(read_output(tree, "out/a.js"), "a");
    built_a = std::get<FileInfo>(*tree.status_sync("out/a.js")).mtime;
  }
  EXPECT_EQ(recorded(), std::vector<Path>{"out"});

  const BuildDirectoryTree tree(
      source, writing_directory(runs, scratch, write, {"input.txt"}), {},
      &reopen());
  EXPECT_EQ(names_in(tree, "out"),
            (std::vector<std::string>{"a.js", "empty", "lib"}));
  EXPECT_TRUE(names_in(tree, "out/empty").empty());
  EXPECT_EQ(std::get<FileInfo>(*tree.status_sync("out/a.js")).mtime, built_a);
  EXPECT_EQ(read_output(tree, "out/lib/b.js"), "b");
  EXPECT_EQ(read_output(tree, "out/a.js"), "a");
  EXPECT_EQ(runs, 1);
}

// A rebuild of a restored directory output gets the directory its last build
// left, and the files the command leaves alone there keep the copy and mtime
// they were restored with.
TEST_F(BuildDirectoryTreeCacheTest, ARestoredDirectoryOutputRebuildsInPlace) {
  source.write_file("input.txt", "v1");
  write_manifest("@/out/** = run build %out\n");
  int runs = 0;
  bool saw_last_build = false;
  const auto write = [&saw_last_build](int run,
                                       const std::filesystem::path& out) {
    if (run == 1) {
      write_file(out / "kept.txt", "kept");
    } else {
      saw_last_build = std::filesystem::exists(out / "kept.txt");
    }
    write_file(out / "changed.txt", "run " + std::to_string(run));
  };
  EXPECT_EQ(first_run(writing_directory(runs, scratch, write, {"input.txt"}),
                      {"out/changed.txt"}),
            std::vector<std::string>{"run 1"});

  const BuildDirectoryTree tree(
      source, writing_directory(runs, scratch, write, {"input.txt"}), {},
      &reopen());
  const auto kept = std::get<FileInfo>(*tree.status_sync("out/kept.txt")).mtime;
  std::vector<Path> changed;
  const Subscription subscription =
      tree.subscribe_to_changes([&changed](const DirectoryTreeDiff& diff) {
        append_named(changed, diff);
      });
  source.write_file("input.txt", "v2");
  EXPECT_EQ(read_output(tree, "out/changed.txt"), "run 2");
  EXPECT_EQ(runs, 2);
  EXPECT_TRUE(saw_last_build);
  EXPECT_EQ(std::get<FileInfo>(*tree.status_sync("out/kept.txt")).mtime, kept);
  EXPECT_FALSE(std::ranges::contains(changed, "out/kept.txt"));
}

// A directory output whose input changed while nothing served it is built
// again on a restart - and the files its command leaves as they were keep the
// copy and mtime its last build gave them, as if it had never stopped.
TEST_F(BuildDirectoryTreeCacheTest,
       ADirectoryOutputChangedMeanwhileKeepsWhatItLeft) {
  source.write_file("input.txt", "v1");
  write_manifest("@/out/** = run build %out\n");
  int runs = 0;
  const auto write = [](int run, const std::filesystem::path& out) {
    if (run == 1) {
      write_file(out / "kept.txt", "kept");
    }
    write_file(out / "changed.txt", "run " + std::to_string(run));
  };
  std::chrono::file_clock::time_point kept;
  {
    const BuildDirectoryTree tree(
        source, writing_directory(runs, scratch, write, {"input.txt"}), {},
        &*cache);
    EXPECT_EQ(read_output(tree, "out/changed.txt"), "run 1");
    kept = std::get<FileInfo>(*tree.status_sync("out/kept.txt")).mtime;
  }

  source.write_file("input.txt", "v2");
  const BuildDirectoryTree tree(
      source, writing_directory(runs, scratch, write, {"input.txt"}), {},
      &reopen());
  EXPECT_EQ(read_output(tree, "out/changed.txt"), "run 2");
  EXPECT_EQ(runs, 2);
  EXPECT_EQ(read_output(tree, "out/kept.txt"), "kept");
  EXPECT_EQ(std::get<FileInfo>(*tree.status_sync("out/kept.txt")).mtime, kept);
}

// What read a file in a directory output, listed it, or found nothing there,
// is restored with it - and built again once it is.
TEST_F(BuildDirectoryTreeCacheTest, AReaderOfADirectoryOutputIsRestoredWithIt) {
  source.write_file("input.txt", "v1");
  write_manifest(
      "@/out/** = run build %out\n@/bundle.txt = run bundle @/out/a.js\n");
  int out_runs = 0;
  int bundle_runs = 0;
  const auto runner = [&]() -> CommandRunner {
    CommandRunner directory =
        writing_directory(out_runs, scratch,
                          [](int run, const std::filesystem::path& out) {
                            write_file(out / "a.js", "a" + std::to_string(run));
                            std::filesystem::create_directories(out / "lib");
                          },
                          {"input.txt"});
    return [&, directory = std::move(directory)](
               const Command& command) -> BuildSender {
      if (command.output == "out") {
        return directory(command);
      }
      ++bundle_runs;
      return TestSupportUtil::finished(
          BuildOutput{.content = "bundle " + std::to_string(bundle_runs),
                      .inputs = {"@/out/a.js", Input("@/out", true),
                                 "@/out/lib", "@/out/missing.js"}});
    };
  };
  {
    const BuildDirectoryTree tree(source, runner(), {}, &*cache);
    EXPECT_EQ(read_output(tree, "out/a.js"), "a1");
    EXPECT_EQ(read_output(tree, "bundle.txt"), "bundle 1");
  }
  EXPECT_EQ(recorded(), (std::vector<Path>{"bundle.txt", "out"}));
  {
    const BuildDirectoryTree tree(source, runner(), {}, &reopen());
    EXPECT_EQ(read_output(tree, "bundle.txt"), "bundle 1");
    EXPECT_EQ(out_runs, 1);
    EXPECT_EQ(bundle_runs, 1);
  }

  source.write_file("input.txt", "v2");
  const BuildDirectoryTree tree(source, runner(), {}, &reopen());
  EXPECT_EQ(read_output(tree, "out/a.js"), "a2");
  EXPECT_EQ(read_output(tree, "bundle.txt"), "bundle 2");
  EXPECT_EQ(out_runs, 2);
}
