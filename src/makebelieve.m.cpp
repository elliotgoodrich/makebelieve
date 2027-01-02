// SPDX-License-Identifier: MIT
#include "buildcache.hpp"
#include "buildcoordinator.hpp"
#include "builddirectorytree.hpp"
#include "buildmode.hpp"
#include "buildpermits.hpp"
#include "buildqueue.hpp"
#include "consoleinterrupthandler.hpp"
#include "dependencygraph.hpp"
#include "filesystemutil.hpp"
#include "iocontext.hpp"
#include "osbuildprocesstracker.hpp"
#include "realdirectorytree.hpp"
#include "scopeguard.hpp"
#include "shellrunner.hpp"
#include "stringutil.hpp"
#include "tracer.hpp"
#include "unmountchannel.hpp"
#include "virtualfilesystem.hpp"

#include <exec/static_thread_pool.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <ios>
#include <mutex>
#include <optional>
#include <print>
#include <semaphore>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/resource.h>
#endif

namespace {

using namespace makebelieve;

// Raises the soft limit on open files to the hard limit: the mount, and each
// of the many commands it may run at once, all draw on this one process's fds.
// Best-effort, as the soft limit is only a default that suits smaller programs.
void raise_open_file_limit() {
#ifndef _WIN32
  rlimit limit{};
  if (::getrlimit(RLIMIT_NOFILE, &limit) == 0 &&
      limit.rlim_cur < limit.rlim_max) {
    limit.rlim_cur = limit.rlim_max;
    ::setrlimit(RLIMIT_NOFILE, &limit);
  }
#endif
}

int usage(const char* program) {
  std::println(
      stderr,
      "usage: {0} mount [-j <builds>] [--build=requested|predicted|all]\n"
      "                [--unread-timeout=<seconds>] [<manifest>] <directory>\n"
      "       {0} unmount <directory>\n"
      "       {0} build [-j <builds>] [<manifest>] <directory> "
      "--output <outdir>\n"
      "       {0} deps [-i|--invert] [--depth <n>] "
      "[--prefix <indent|depth|none>]\n"
      "            [--charset <utf8|ascii>] [--no-dedupe] [--all]\n"
      "            <directory> <path>...\n"
      "<manifest> is build.makebelieve in the current directory if not given;\n"
      "outputs are served at <directory>/mount and kept in\n"
      "<directory>/.makebelieve; options may also follow the directory",
      program);
  return 1;
}

// Where the outputs of the build directory @a directory are served.
std::filesystem::path mountpoint_for(const std::filesystem::path& directory) {
  return directory / "mount";
}

// Where the builds served from @a directory are kept between runs.
std::filesystem::path cache_directory_for(
    const std::filesystem::path& directory) {
  return directory / ".makebelieve";
}

// A reason to stop: a token, and the exit status to end with once a stop is
// requested on it.
struct StopReason {
  std::stop_token token;
  int exit_status;
};

// Blocks until any of @a reasons has a stop requested, returning at once if one
// is already stopped, and returns the highest exit status among those stopped
// by then, so a failure stopping at the same time as a request is not lost.
// One semaphore permit per reason, so however many callbacks fire, the count
// reaches at most sizeof...(Reasons) - the semaphore's capacity.
template <std::same_as<StopReason>... Reasons>
int wait_for_stop(const Reasons&... reasons) {
  static_assert(sizeof...(Reasons) > 0, "wait_for_stop needs a reason");
  std::counting_semaphore<sizeof...(Reasons)> stopped{0};
  auto on_stop = [&stopped] { stopped.release(); };
  const std::array callbacks{std::stop_callback{reasons.token, on_stop}...};
  stopped.acquire();
  return std::max(
      {(reasons.token.stop_requested() ? reasons.exit_status : 0)...});
}

// Reads @a text as `-j`'s value into @a jobs, returning whether it is a whole
// number of builds above zero.
bool parse_jobs(std::string_view text, unsigned& jobs) {
  const auto [end, error] =
      std::from_chars(text.data(), text.data() + text.size(), jobs);
  return error == std::errc() && end == text.data() + text.size() && jobs != 0;
}

// Which manifest to build, and where.
struct Location {
  // The manifest, whose directory is the source.
  std::string_view manifest = BuildDirectoryTree::k_default_manifest;
  // Holds the mount and the cache.
  const char* directory = nullptr;

  // Reads @a positional, the arguments that are not options, as the directory
  // or the manifest and then the directory, returning whether they are either.
  bool parse(std::span<const char* const> positional) {
    if (positional.empty() || positional.size() > 2) {
      return false;
    }
    if (positional.size() == 2) {
      manifest = positional.front();
    }
    directory = positional.back();
    return true;
  }

  [[nodiscard]] std::filesystem::path manifest_path() const {
    return std::filesystem::absolute(FileSystemUtil::path_from_utf8(manifest))
        .lexically_normal();
  }

  [[nodiscard]] std::filesystem::path directory_path() const {
    return std::filesystem::absolute(FileSystemUtil::path_from_utf8(directory))
        .lexically_normal();
  }
};

// How `mount` was asked to serve.
struct MountOptions {
  Location location;
  // At most this many builds hold a permit at once; one per core if 0.
  unsigned jobs = 0;
  // When to build outputs with no `%build` of their own; `predicted` if not
  // given.
  std::optional<BuildMode> build;
  // With `predicted`, how long a build nobody waited on may go unread before
  // its output stops being rebuilt unasked; the tree's default if not given.
  std::optional<std::chrono::milliseconds> unread_timeout;
};

// Reads `mount`'s arguments - @a args, those after the command - or nothing if
// they are not a directory, perhaps after a manifest, and options, each given
// at most once, with `--unread-timeout` only for `predicted`.
std::optional<MountOptions> parse_mount(std::span<char* const> args) {
  constexpr std::string_view k_build_option = "--build=";
  constexpr std::string_view k_unread_timeout_option = "--unread-timeout=";
  MountOptions options;
  std::vector<const char*> positional;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (arg == "-j") {
      ++i;
      if (i == args.size() || options.jobs != 0 ||
          !parse_jobs(args[i], options.jobs)) {
        return std::nullopt;
      }
    } else if (arg.starts_with(k_build_option)) {
      const std::optional<BuildMode> mode =
          BuildModeUtil::from_string(arg.substr(k_build_option.size()));
      if (!mode.has_value() || options.build.has_value()) {
        return std::nullopt;
      }
      options.build = mode;
    } else if (arg.starts_with(k_unread_timeout_option)) {
      const std::string_view text = arg.substr(k_unread_timeout_option.size());
      unsigned seconds = 0;
      const auto [end, error] =
          std::from_chars(text.data(), text.data() + text.size(), seconds);
      if (error != std::errc() || end != text.data() + text.size() ||
          options.unread_timeout.has_value()) {
        return std::nullopt;
      }
      options.unread_timeout = std::chrono::seconds(seconds);
    } else if (arg.starts_with('-')) {
      return std::nullopt;
    } else {
      positional.push_back(args[i]);
    }
  }
  if (!options.location.parse(positional) ||
      (options.unread_timeout.has_value() &&
       options.build.value_or(BuildMode::predicted) != BuildMode::predicted)) {
    return std::nullopt;
  }
  return options;
}

// What serve() hands whatever it serves for, once the mount is up and its
// builds have started.
struct Serving {
  // Where the outputs are served.
  std::filesystem::path mountpoint;
  // What is served there. Outlives the thread serve() is given to join.
  const BuildDirectoryTree& tree;
  // Stopped on Ctrl+C.
  std::stop_token interrupted;
  // Stopped by `makebelieve unmount`.
  std::stop_token unmount_requested;
  // Stopped once watching the source fails, which has said why on stderr. The
  // mount can then neither keep up with the source nor be stopped as asked.
  std::stop_token watch_failed;
};

// Mounts the outputs of the manifest at @a location from its build directory,
// building with at most @a jobs builds holding a permit at once (one per core
// if 0), each output when its `%build` or else @a mode - and for `predicted` @a
// unread_timeout - say. Once the mount is up, calls @a served and returns what
// it does once the mount is torn down. @a served may start a thread in the
// `std::optional<std::jthread>` it is given, which is joined only after the
// mount is torn down - so a call it makes through the mount is cancelled then,
// not waited out.
int serve(const Location& location,
          unsigned jobs,
          BuildMode mode,
          std::chrono::milliseconds unread_timeout,
          const std::function<int(const Serving&,
                                  std::optional<std::jthread>&)>& served) {
  // Always recording, so a `tracing` rule added to the manifest at any point
  // shows the history leading up to it. Installed before anything below starts
  // a thread that records, and uninstalled only once they are all gone.
  Tracer tracer;
  const TracerInstallation installed_tracer(tracer);
  MB_TRACE_THREAD_NAME("main");

  // Every wait on the operating system - source changes, interrupts, unmount
  // requests - happens on this context's one thread.
  IoContext io;

  // Where the brief synchronous steps of builds, and mount notifications,
  // run. Outlives everything below, which waits out its work on the pool when
  // it goes.
  const unsigned cores = std::max(1U, std::thread::hardware_concurrency());
  exec::static_thread_pool workers(cores);

  const ConsoleInterruptHandler interrupt(io);

  // Holds `makebelieve unmount` until it is destroyed, so it is declared before
  // - and outlives - everything a mount tears down. Listens once the mount is
  // up, below.
  UnmountChannel unmount_channel;

  const std::filesystem::path manifest = location.manifest_path();
  const std::filesystem::path source = manifest.parent_path();
  const std::filesystem::path directory = location.directory_path();

  // It holds the mount and the cache, whose writes must not reach the source's
  // change notifications, nor be taken for what a build read.
  if (!FileSystemUtil::are_disjoint(directory, source)) {
    std::println(stderr,
                 "makebelieve: directory [{}] must not be, contain or be "
                 "inside the source directory [{}], the one the manifest is "
                 "in; serve from somewhere else, such as a directory beside "
                 "it",
                 FileSystemUtil::path_to_utf8(directory),
                 FileSystemUtil::path_to_utf8(source));
    return 1;
  }
  const std::filesystem::path mountpoint = mountpoint_for(directory);
  const std::filesystem::path cache_directory = cache_directory_for(directory);

  // Outlives the build tree, which keeps its builds here.
  BuildCache cache(cache_directory);

  const RealDirectoryTree tree(source, io);

  // Tracks which build each process the runner launches belongs to: the
  // runner adds its commands, and the coordinator looks up who an open comes
  // from. Outlives both, and the tree and the mount, which use them until
  // they are torn down.
  OsBuildProcessTracker tracker;

  // Runs each build through the shell. Its working directory is the source
  // root, so the inputs it traces line up with the source's own change
  // notifications. It builds into the cache's scratch directory, from where
  // what it built is moved into the cache and served.
  // A directory output is built in a directory of its own in the cache's,
  // kept between runs, so its command can do what it needs and no more.
  const ShellRunner run(source, mountpoint, cache.scratch_directory(),
                        cache_directory / "directories", io, tracker,
                        workers.get_scheduler());

  // How many builds hold a permit at once: -j, or one per core. A build whose
  // command waits on another output gives its permit back meanwhile, so this
  // limits permit-holding builds, not runnable processes or CPU use.
  BuildQueue builds(jobs != 0 ? jobs : cores, workers.get_scheduler());

  BuildCoordinator coordinator(permits_from(builds), tracker,
                               workers.get_scheduler());

  // Presents the manifest's declared outputs, building each lazily - except
  // those the cache still holds up to date, which it serves at once.
  const BuildDirectoryTree build_tree(
      tree, run, coordinator,
      [](const std::string& problems) {
        // Best-effort, as this runs on the IoContext's thread, or wherever a
        // generated manifest's build finished.
        try {
          std::println(stderr,
                       "makebelieve: ignoring the change to the manifest "
                       "until it is fixed:\n{}",
                       problems);
        } catch (...) {  // NOLINT(bugprone-empty-catch)
        }
      },
      &cache,
      [](const std::string& report) {
        // Best-effort, as this runs wherever the build finished - or, for a
        // path more than one rule claims, on the IoContext's thread. One
        // print, so builds finishing at once do not interleave.
        try {
          std::print(stderr, "makebelieve: {}", report);
        } catch (...) {  // NOLINT(bugprone-empty-catch)
        }
      },
      mode, unread_timeout, Path(manifest.filename().native()));

  // Joined only once the mount below is gone, which cancels whatever this
  // thread still waits on through it.
  std::optional<std::jthread> background;

  const VirtualFileSystem vfs(build_tree, mountpoint, workers.get_scheduler());

  // Only after the mount, so the mount root exists to canonicalize.
  unmount_channel.listen(mountpoint, io);

  // Only once the mount is up, as a command may read another output through
  // it the moment its build starts.
  build_tree.start();

  return served(Serving{.mountpoint = mountpoint,
                        .tree = build_tree,
                        .interrupted = interrupt.token(),
                        .unmount_requested = unmount_channel.token(),
                        .watch_failed = io.watch_failure_token()},
                background);
}

// Serves the manifest's outputs as @a options asks, blocking until torn down.
int mount(const MountOptions& options) {
  return serve(
      options.location, options.jobs,
      options.build.value_or(BuildMode::predicted),
      options.unread_timeout.value_or(
          BuildDirectoryTree::k_default_unread_timeout),
      [&options](const Serving& serving, std::optional<std::jthread>&) {
        const auto directory =
            FileSystemUtil::path_from_utf8(options.location.directory);
        std::println(stderr,
                     "makebelieve serving [{}], press Ctrl+C or run "
                     "`makebelieve unmount {}` to stop",
                     FileSystemUtil::path_to_utf8(mountpoint_for(directory)),
                     FileSystemUtil::path_to_utf8(directory));

        // A failed watch is torn down like any other stop, but ends with a
        // failing exit status.
        return wait_for_stop(
            StopReason{.token = serving.interrupted, .exit_status = 0},
            StopReason{.token = serving.unmount_requested, .exit_status = 0},
            StopReason{.token = serving.watch_failed, .exit_status = 1});
      });
}

// How `build` was asked to build.
struct BuildOptions {
  Location location;
  // Where the outputs are copied to.
  const char* output = nullptr;
  // At most this many builds hold a permit at once; one per core if 0.
  unsigned jobs = 0;
};

// Reads `build`'s arguments - @a args, those after the command - or nothing
// if they are not a directory, perhaps after a manifest, `--output` and
// options, each given at most once. `--output`'s value may be the next argument
// or follow an `=`.
std::optional<BuildOptions> parse_build(std::span<char* const> args) {
  constexpr std::string_view k_output_option = "--output";
  BuildOptions options;
  std::vector<const char*> positional;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    if (arg == "-j") {
      ++i;
      if (i == args.size() || options.jobs != 0 ||
          !parse_jobs(args[i], options.jobs)) {
        return std::nullopt;
      }
    } else if (arg == k_output_option ||
               arg.starts_with(std::string(k_output_option) + "=")) {
      if (options.output != nullptr) {
        return std::nullopt;
      }
      if (arg.size() != k_output_option.size()) {
        options.output = args[i] + k_output_option.size() + 1;
      } else if (++i < args.size()) {
        options.output = args[i];
      } else {
        return std::nullopt;
      }
      if (*options.output == '\0') {
        return std::nullopt;
      }
    } else if (arg.starts_with('-')) {
      return std::nullopt;
    } else {
      positional.push_back(args[i]);
    }
  }
  if (!options.location.parse(positional) || options.output == nullptr) {
    return std::nullopt;
  }
  return options;
}

// Reports, unless @a stop is stopped, that @a path, relative to the mount,
// could not be copied, for @a error. Best-effort, as it runs on the threads
// copying.
void report_uncopied(const Path& path,
                     const std::error_code& error,
                     const std::stop_token& stop) {
  if (stop.stop_requested()) {
    return;
  }
  try {
    std::println(stderr, "makebelieve: could not copy @/{}: {}", path,
                 error.message());
  } catch (...) {  // NOLINT(bugprone-empty-catch)
  }
}

// Something beneath the mount to copy, relative to it.
struct CopyWork {
  Path path;
  // Listed, its directory made and what is inside it copied, rather than
  // copied as a file.
  bool directory = false;
};

// Lists the directory @a relative beneath @a from, where @a tree is mounted,
// and adds what is in it to @a found - but for each output built only when
// opened, which is not asked for here. Makes it at the same place beneath @a to
// if it holds a file that is, or nothing at all, as only a directory output's
// or a generated manifest's can: one that holds only outputs left out, or
// directories of them, is left out too. Each directory that cannot be listed or
// made is reported, unless a stop is requested on @a stop, and counted; returns
// the count. A listing that waits on an output - such as a directory output -
// waits here.
std::size_t list_directory(const BuildDirectoryTree& tree,
                           const std::filesystem::path& from,
                           const std::filesystem::path& to,
                           const Path& relative,
                           std::vector<CopyWork>& found,
                           const std::stop_token& stop) {
  // Listed in full before anything inside is looked at, so the directory is
  // not held open meanwhile.
  std::vector<std::filesystem::directory_entry> entries;
  std::error_code error;
  for (std::filesystem::directory_iterator it(from / relative.native(), error);
       !error && it != std::filesystem::directory_iterator();
       it.increment(error)) {
    entries.push_back(*it);
  }
  if (error) {
    report_uncopied(relative, error, stop);
    return 1;
  }

  std::size_t failures = 0;
  bool wanted = entries.empty();
  for (const std::filesystem::directory_entry& entry : entries) {
    const Path path = relative / entry.path().filename();
    if (tree.is_requested(path)) {
      continue;
    }
    const bool directory = entry.is_directory(error);
    if (error) {
      report_uncopied(path, error, stop);
      ++failures;
      continue;
    }
    wanted = wanted || !directory;
    found.push_back({.path = path, .directory = directory});
  }
  // Above it may be only directories, which have not been made either.
  if (wanted &&
      (std::filesystem::create_directories(to / relative.native(), error),
       error)) {
    report_uncopied(relative, error, stop);
    ++failures;
    found.clear();
  }
  return failures;
}

// Copies the file @a from to the new file @a to, opening @a from once - as
// each open of an output whose last build failed builds it again - and
// returns what went wrong, if anything.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): as named
std::error_code copy_once(const std::filesystem::path& from,
                          const std::filesystem::path& to) {
  std::ifstream in(from, std::ios::binary);
  if (!in) {
    // As the mount fails an open of an output whose build failed, which says
    // why itself. A stream says nothing more, and errno is not reliably set.
    return std::make_error_code(std::errc::io_error);
  }
  std::ofstream out(to, std::ios::binary);
  std::vector<char> buffer(std::size_t{1} << 16U);
  while (out &&
         (in.read(buffer.data(), std::ssize(buffer)) || in.gcount() > 0)) {
    out.write(buffer.data(), in.gcount());
  }
  out.close();
  if (in.bad() || !out) {
    return std::make_error_code(std::errc::io_error);
  }
#ifndef _WIN32
  // Keeps an executable output executable. Looked at only now that the open
  // has waited for its build; Windows has nothing comparable to keep. Unlike
  // what the mount serves, the copy is the user's to change, so is writable,
  // as it is on Windows.
  std::error_code error;
  const std::filesystem::file_status status =
      std::filesystem::status(from, error);
  if (!error) {
    std::filesystem::permissions(
        to, status.permissions() | std::filesystem::perms::owner_write, error);
  }
  return error;
#else
  return {};
#endif
}

// Copies everything beneath @a from, where @a tree is mounted, to the same
// place beneath @a to - but for outputs built only when opened, as
// list_directory() says - until a stop is requested on @a stop, with @a threads
// directories listed or files copied at once - so a listing that waits for a
// directory output to build holds up nothing else. Each entry that cannot be
// copied - an output whose build failed, say - is reported on stderr, unless
// stopped by then, and counted; returns the count.
std::size_t copy_outputs(const BuildDirectoryTree& tree,
                         const std::filesystem::path& from,
                         const std::filesystem::path& to,
                         unsigned threads,
                         const std::stop_token& stop) {
  std::mutex mutex;
  std::condition_variable_any changed;
  // What is still to be done, guarded by `mutex`. Directories are taken
  // first, so what they hold is found, and starts building, early.
  std::deque<CopyWork> pending{{.path = {}, .directory = true}};
  // How many threads are doing something, which may find more to do.
  unsigned busy = 0;
  std::atomic<std::size_t> failures = 0;
  {
    std::vector<std::jthread> workers;
    workers.reserve(threads);
    for (unsigned i = 0; i < threads; ++i) {
      workers.emplace_back([&] {
        std::unique_lock lock(mutex);
        while (changed.wait(lock, stop,
                            [&] { return !pending.empty() || busy == 0; }) &&
               !pending.empty() && !stop.stop_requested()) {
          const CopyWork work = pending.front();
          pending.pop_front();
          ++busy;
          lock.unlock();

          std::vector<CopyWork> found;
          if (work.directory) {
            failures += list_directory(tree, from, to, work.path, found, stop);
          } else if (const std::error_code error = copy_once(
                         from / work.path.native(), to / work.path.native())) {
            report_uncopied(work.path, error, stop);
            ++failures;
          }

          lock.lock();
          for (const CopyWork& more : found) {
            if (more.directory) {
              pending.push_front(more);
            } else {
              pending.push_back(more);
            }
          }
          --busy;
          // Either more to do, or, with nothing left and nobody busy, done.
          changed.notify_all();
        }
      });
    }
  }
  return failures;
}

// Builds every output the manifest declares but those whose `%build` is
// `requested`, as @a options asks, and copies each into its output directory;
// stops early on Ctrl+C or `unmount`. Fails if any could not be copied -
// because its build failed, say - or it stopped before they all were.
int build(const BuildOptions& options) {
  const std::filesystem::path source =
      options.location.manifest_path().parent_path();
  const std::filesystem::path directory = options.location.directory_path();
  const std::filesystem::path output =
      std::filesystem::absolute(FileSystemUtil::path_from_utf8(options.output))
          .lexically_normal();

  // Copying into the source would change what the builds read, and into the
  // build directory what is served or kept.
  for (const auto& [what, path] : {std::pair{"source directory", source},
                                   std::pair{"build directory", directory}}) {
    if (!FileSystemUtil::are_disjoint(output, path)) {
      std::println(stderr,
                   "makebelieve: output directory [{}] must not be, contain "
                   "or be inside the {} [{}]",
                   FileSystemUtil::path_to_utf8(output), what,
                   FileSystemUtil::path_to_utf8(path));
      return 1;
    }
  }

  // So nothing from an earlier build is mistaken for what this one made.
  std::filesystem::create_directories(output);
  if (!std::filesystem::is_empty(output)) {
    std::println(stderr, "makebelieve: output directory [{}] is not empty",
                 FileSystemUtil::path_to_utf8(output));
    return 1;
  }

  return serve(
      options.location, options.jobs, BuildMode::once,
      BuildDirectoryTree::k_default_unread_timeout,
      [&options, &output](const Serving& serving,
                          std::optional<std::jthread>& background) {
        // Requested once the copy is done, after its count is set.
        // Not const, as MSVC's request_stop() is not.
        // NOLINTNEXTLINE(misc-const-correctness)
        std::stop_source finished;
        std::promise<std::size_t> copied;
        std::future<std::size_t> failures = copied.get_future();

        // Opening each output through the mount builds it and waits, so as
        // many are copied at once as may build at once. Only what its
        // `%build` says to build at once is built unasked, and has started by
        // now. A failed build stands, so an output that fails is built once -
        // not again when its copy, or whatever reads it, opens it.
        const unsigned threads =
            options.jobs != 0
                ? options.jobs
                : std::max(1U, std::thread::hardware_concurrency());
        background.emplace([finished, copied = std::move(copied),
                            &tree = serving.tree, from = serving.mountpoint,
                            to = output,
                            threads](const std::stop_token& stop) mutable {
          try {
            copied.set_value(copy_outputs(tree, from, to, threads, stop));
          } catch (...) {
            copied.set_exception(std::current_exception());
          }
          finished.request_stop();
        });

        const int stopped = wait_for_stop(
            StopReason{.token = serving.interrupted, .exit_status = 1},
            StopReason{.token = serving.unmount_requested, .exit_status = 1},
            StopReason{.token = serving.watch_failed, .exit_status = 1},
            StopReason{.token = finished.get_token(), .exit_status = 0});
        background->request_stop();
        if (stopped != 0) {
          return stopped;
        }
        const std::size_t count = failures.get();
        if (count != 0) {
          std::println(stderr, "makebelieve: {} {} could not be copied to [{}]",
                       count, count == 1 ? "entry" : "entries",
                       FileSystemUtil::path_to_utf8(output));
          return 1;
        }
        return 0;
      });
}

// Signals the daemon serving from @a directory_arg to shut down and waits for
// it to go.
int unmount(const char* directory_arg) {
  const auto directory = FileSystemUtil::path_from_utf8(directory_arg);
  switch (UnmountChannel::request_unmount(mountpoint_for(directory))) {
    case UnmountChannel::Result::ok:
      return 0;
    case UnmountChannel::Result::not_mounted:
      std::println(stderr, "makebelieve: nothing is mounted from [{}]",
                   FileSystemUtil::path_to_utf8(directory));
      return 1;
  }
  std::unreachable();
}

// How `deps` was asked to print.
struct DepsOptions {
  // Holds the cache.
  const char* directory = nullptr;
  // The paths to print the dependencies of.
  std::vector<std::string> paths;
  DependencyGraph::Options graph;
};

// The prefix style @a name names, as `--prefix` spells it, if any.
std::optional<DependencyGraph::Prefix> parse_prefix(std::string_view name) {
  if (name == "indent") {
    return DependencyGraph::Prefix::indent;
  }
  if (name == "depth") {
    return DependencyGraph::Prefix::depth;
  }
  if (name == "none") {
    return DependencyGraph::Prefix::none;
  }
  return std::nullopt;
}

// The charset @a name names, as `--charset` spells it, if any.
std::optional<DependencyGraph::Charset> parse_charset(std::string_view name) {
  if (name == "utf8") {
    return DependencyGraph::Charset::utf8;
  }
  if (name == "ascii") {
    return DependencyGraph::Charset::ascii;
  }
  return std::nullopt;
}

// Reads `deps`' arguments - @a args, those after the command - or nothing if
// they are not a directory, at least one path and options, each given at most
// once. An option's value may be the next argument or follow an `=`.
std::optional<DepsOptions> parse_deps(std::span<char* const> args) {
  DepsOptions options;
  bool prefix_given = false;
  bool charset_given = false;
  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string_view arg = args[i];
    const std::string_view name = arg.substr(0, arg.find('='));
    if (name == "--depth" || name == "--prefix" || name == "--charset") {
      std::string_view value;
      if (name.size() != arg.size()) {
        value = arg.substr(name.size() + 1);
      } else if (++i < args.size()) {
        value = args[i];
      } else {
        return std::nullopt;
      }
      if (name == "--depth") {
        std::size_t depth = 0;
        const auto [end, error] =
            std::from_chars(value.data(), value.data() + value.size(), depth);
        if (error != std::errc() || end != value.data() + value.size() ||
            options.graph.depth.has_value()) {
          return std::nullopt;
        }
        options.graph.depth = depth;
      } else if (name == "--charset") {
        const std::optional<DependencyGraph::Charset> charset =
            parse_charset(value);
        if (!charset.has_value() || charset_given) {
          return std::nullopt;
        }
        options.graph.charset = *charset;
        charset_given = true;
      } else {
        const std::optional<DependencyGraph::Prefix> prefix =
            parse_prefix(value);
        if (!prefix.has_value() || prefix_given) {
          return std::nullopt;
        }
        options.graph.prefix = *prefix;
        prefix_given = true;
      }
    } else if (arg == "-i" || arg == "--invert") {
      if (options.graph.invert) {
        return std::nullopt;
      }
      options.graph.invert = true;
    } else if (arg == "--no-dedupe") {
      if (options.graph.no_dedupe) {
        return std::nullopt;
      }
      options.graph.no_dedupe = true;
    } else if (arg == "--all") {
      if (options.graph.all) {
        return std::nullopt;
      }
      options.graph.all = true;
    } else if (arg.starts_with('-')) {
      return std::nullopt;
    } else if (options.directory == nullptr) {
      options.directory = args[i];
    } else {
      options.paths.emplace_back(arg);
    }
  }
  if (options.directory == nullptr || options.paths.empty()) {
    return std::nullopt;
  }
  return options;
}

// Writes the UTF-8 @a text to standard output. A Windows console decodes what
// it is given by its output code page, which is rarely UTF-8, so that is
// switched for the write and put back after.
void print_utf8(std::string_view text) {
#ifdef _WIN32
  // Zero if there is no console.
  const UINT code_page = ::GetConsoleOutputCP();
  if (code_page != 0) {
    ::SetConsoleOutputCP(CP_UTF8);
  }
  const ScopeGuard restore([code_page] {
    if (code_page != 0) {
      ::SetConsoleOutputCP(code_page);
    }
  });
#endif
  std::print("{}", text);
  std::fflush(stdout);
}

// Prints what @a options asks about the builds kept in its directory, which
// may be being served from at the time.
int deps(const DepsOptions& options) {
  const std::vector<BuildCache::Record> records = BuildCache::read_records(
      cache_directory_for(FileSystemUtil::path_from_utf8(options.directory)));
  const DependencyGraph graph(records);
  const std::expected<std::string, std::string> printed =
      graph.print(options.paths, options.graph);
  if (!printed.has_value()) {
    std::println(stderr, "makebelieve: {}", printed.error());
    return 1;
  }
  print_utf8(*printed);
  return 0;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** wide) {
#else
int main(int argc, char** argv) {
#endif
  raise_open_file_limit();
  try {
#ifdef _WIN32
    // The narrow CRT argv has already lost names outside the active code page.
    std::vector<std::string> arguments;
    arguments.reserve(argc);
    std::vector<char*> pointers;
    for (int i = 0; i < argc; ++i) {
      pointers.push_back(
          arguments.emplace_back(makebelieve::StringUtil::to_utf8(wide[i]))
              .data());
    }
    char** argv = pointers.data();
#endif
    if (argc < 3) {
      return usage(argv[0]);
    }

    const std::string_view command = argv[1];
    if (command == "mount") {
      const std::optional<MountOptions> options = parse_mount(
          std::span<char* const>(argv, static_cast<std::size_t>(argc))
              .subspan(2));
      if (!options.has_value()) {
        return usage(argv[0]);
      }
      return mount(*options);
    }
    if (command == "build") {
      const std::optional<BuildOptions> options = parse_build(
          std::span<char* const>(argv, static_cast<std::size_t>(argc))
              .subspan(2));
      if (!options.has_value()) {
        return usage(argv[0]);
      }
      return build(*options);
    }
    if (command == "unmount" && argc == 3) {
      return unmount(argv[2]);
    }
    if (command == "deps") {
      const std::optional<DepsOptions> options = parse_deps(
          std::span<char* const>(argv, static_cast<std::size_t>(argc))
              .subspan(2));
      if (!options.has_value()) {
        return usage(argv[0]);
      }
      return deps(*options);
    }
    return usage(argv[0]);
  } catch (const std::exception& error) {
    // Best-effort: a failure to report the failure has nowhere left to go.
    try {
      std::println(stderr, "makebelieve: {}", error.what());
    } catch (...) {  // NOLINT(bugprone-empty-catch)
    }
    return 1;
  } catch (...) {
    return 1;
  }
}
