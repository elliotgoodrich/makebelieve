// SPDX-License-Identifier: MIT
#pragma once

#include "buildprocesstracker.hpp"
#include "commandrunner.hpp"

#include <exec/task.hpp>
#include <stdexec/execution.hpp>

#include <cstddef>
#include <filesystem>
#include <system_error>
#include <utility>

namespace makebelieve {

class IoContext;

/// The category of the error a build fails with when its command exits with a
/// nonzero status, whose value is that status.
[[nodiscard]] const std::error_category& exit_status_category();

/// At most how much of what a command wrote - to standard error, and for a
/// `Run` command standard output - is kept with its failure.
inline constexpr std::size_t k_kept_diagnostics = std::size_t{16} * 1024;

/// The error a build fails with when its command exits with @a status.
[[nodiscard]] inline std::error_code exit_status_error(int status) {
  return {status, exit_status_category()};
}

/// Why a build failed through a fault in its rule, rather than an error from
/// the system - one a reader opening the output would otherwise mistake for an
/// error about the output itself, such as it not existing.
enum class BuildError : int {
  /// A `Run` command exited successfully without leaving a file at `%out`.
  out_not_written = 1,

  /// The file a `Copy` rule names could not be read.
  copy_source_unreadable,
};

/// The category of the errors @link BuildError names.
[[nodiscard]] const std::error_category& build_error_category();

/// The error a build fails with for @a error.
[[nodiscard]] inline std::error_code make_error_code(BuildError error) {
  return {static_cast<int>(error), build_error_category()};
}

namespace detail {

// Carries out @a command as `ShellRunner` describes, waiting on a command it
// runs through @a io and adding it to @a tracker, under `command.output`,
// before it runs. Its synchronous steps run wherever the task is started, and
// it resumes there after each wait. @a stop cancels a command still running.
exec::task<BuildResult> run_shell_command(
    IoContext& io,
    std::filesystem::path working_directory,
    std::filesystem::path mountpoint,
    std::filesystem::path scratch_directory,
    std::filesystem::path output_directories,
    Command command,
    BuildProcessTracker& tracker,
    stdexec::inplace_stop_token stop);

}  // namespace detail

/// @class ShellRunner
/// A `CommandRunner` that carries out each rule it is
/// given, with no limit of its own on how many run at once. Its
/// brief synchronous steps - preparing and removing a scratch directory,
/// starting a command, moving what it wrote out of it - run on @a Scheduler,
/// and it waits on a command through an `IoContext`, holding no thread while it
/// runs.
///
/// Each rule runs through the system shell with the working directory set to
/// the one given at construction - or to `Command::directory` beneath it, or
/// beneath the mountpoint for one under `@/` - so relative inputs resolve
/// against that. Every
/// rule builds into a file of its own, in a directory of its own in the
/// scratch directory given at construction, with the same file name as the
/// output it builds. A `Run` command has `%out` substituted with that file - so
/// a tool that chooses its format from the extension needs no extra flag - and
/// produces what it wrote there, failing with `BuildError::out_not_written` if
/// it left no file there. A `Capture` command has its standard output written
/// to that file. A command that exits with a nonzero status fails. Each
/// `@/<path>` in either becomes that output's path under the mountpoint. A
/// `Copy` rule runs no command at all: it copies the file it names, from under
/// the working directory, and reports that file as its one input, failing with
/// `BuildError::copy_source_unreadable` if that file cannot be read.
/// (`BuildDirectoryTree` serves a copy of an output itself.) Once built, the
/// file is moved out beside its directory - which goes, with anything else the
/// build left in it - and handed over as the `BuildOutput`'s content.
///
/// Whatever a command writes to standard error - and a `Run` command's
/// standard output, which is not its output but may say why it failed - is
/// kept with its failure (`BuildFailure::standard_error`) - its first
/// @link k_kept_diagnostics bytes, and a line saying how many more there were -
/// and dropped once it builds. Either `BuildError` is explained there too, by a
/// line of its own. Each command it runs is added to the @link
/// BuildProcessTracker given at construction, before it runs, under the output
/// it builds
/// (`Command::output`).
/// Traced inputs are reported relative to the working directory, so for
/// dependency tracking to line up it should be the filesystem root that the
/// tree's source mirrors.
///
/// @tparam Scheduler Where each build's synchronous steps run, and where it
/// resumes, and completes, after waiting on its command. Satisfying
/// `stdexec::scheduler` is not enough: those steps block - on the filesystem,
/// on starting a process, on copying a file that may be large - so
/// @a Scheduler must run work on threads meant for that, such as a worker
/// pool's. An inline scheduler, or any whose work runs on the thread that
/// started it, would leave them on the caller's thread, which may be the
/// `IoContext`'s or a filesystem dispatcher's.
template <stdexec::scheduler Scheduler>
class ShellRunner {
  std::filesystem::path m_working_directory;
  std::filesystem::path m_mountpoint;
  std::filesystem::path m_scratch_directory;
  std::filesystem::path m_output_directories;
  IoContext* m_io;
  BuildProcessTracker* m_tracker;
  Scheduler m_scheduler;

 public:
  /// Creates a runner working in @a working_directory, with outputs mounted
  /// at the absolute path @a mountpoint, building into files in
  /// @a scratch_directory - a build cache's, which what it builds can then be
  /// moved into with a rename - running its synchronous steps on
  /// @a scheduler, waiting through @a io, and adding the commands it runs to
  /// @a tracker - `BuildProcessTracker::none()` if nothing needs to tell them
  /// apart.
  /// @pre @a io, @a tracker, and whatever runs @a scheduler's work, outlive
  /// every build it starts.
  /// @pre @a scratch_directory exists, outside @a working_directory, so no
  /// command reads what is built there as an input - as is
  /// @a output_directories, which need not exist yet.
  ShellRunner(std::filesystem::path working_directory,
              std::filesystem::path mountpoint,
              std::filesystem::path scratch_directory,
              std::filesystem::path output_directories,
              IoContext& io,
              BuildProcessTracker& tracker,
              Scheduler scheduler)
      : m_working_directory(std::move(working_directory)),
        m_mountpoint(std::move(mountpoint)),
        m_scratch_directory(std::move(scratch_directory)),
        m_output_directories(std::move(output_directories)),
        m_io(&io),
        m_tracker(&tracker),
        m_scheduler(std::move(scheduler)) {}

  /// The build of @a command, as this class describes.
  [[nodiscard]] BuildSender operator()(Command command) const {
    // Started on the scheduler, where the task then resumes after each wait.
    // Spelled as schedule-then-let_value because stdexec cannot type-erase a
    // starts_on onto some schedulers, a static_thread_pool's among them.
    return stdexec::schedule(m_scheduler) |
           stdexec::let_value([io = m_io, tracker = m_tracker,
                               working_directory = m_working_directory,
                               mountpoint = m_mountpoint,
                               scratch_directory = m_scratch_directory,
                               output_directories = m_output_directories,
                               command = std::move(command)]() mutable {
             return stdexec::read_env(stdexec::get_stop_token) |
                    stdexec::let_value([&](stdexec::inplace_stop_token stop) {
                      return detail::run_shell_command(
                          *io, working_directory, mountpoint, scratch_directory,
                          output_directories, std::move(command), *tracker,
                          stop);
                    });
           });
  }
};

}  // namespace makebelieve
