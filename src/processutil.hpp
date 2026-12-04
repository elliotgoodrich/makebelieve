// SPDX-License-Identifier: MIT
#pragma once

#include "buildprocesstracker.hpp"
#include "input.hpp"

#include <exec/task.hpp>
#include <stdexec/execution.hpp>

#include <cstddef>
#include <expected>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace makebelieve {

class IoContext;

/// Where a run of a command sends its output streams.
struct CaptureOptions {
  /// At most how much of each stream the run keeps: the rest is counted, but
  /// not kept, so a command that writes without end cannot use up memory.
  std::size_t standard_output = std::numeric_limits<std::size_t>::max();
  std::size_t standard_error = std::numeric_limits<std::size_t>::max();

  /// If given, the file the command's standard output goes to instead,
  /// created or truncated: none of it passes through this process, so
  /// `standard_output` does not apply and Output::standard_output is empty.
  std::optional<std::filesystem::path> standard_output_file;

  /// The directory the command runs in, relative to the working directory it
  /// is traced under - empty for that directory itself - or absolute. What it
  /// looks at is still reported under the working directory.
  std::filesystem::path directory;
};

/// @class ProcessUtil
/// Provides a namespace for running external commands.
struct ProcessUtil {
  /// What a command produced: the bytes it wrote to standard output and to
  /// standard error, and what it looked at while running - its discovered
  /// input dependencies.
  struct Output {
    std::string standard_output;
    std::string standard_error;

    /// Absolute paths, under @a working_directory, that the command (or
    /// anything it started) looked at, as Input describes, sorted and each
    /// once: each file it read or got the attributes of, each directory it
    /// got the attributes of - passing through it on the way to something
    /// beneath it included - or listed, and each path it looked for and found
    /// nothing at. Tracing is required, so this is complete: a run whose
    /// lookups could not all be recorded fails rather than reporting fewer of
    /// them, and an empty list means the command really looked at nothing
    /// under @a working_directory.
    std::vector<Input> inputs;

    /// The status the command exited with - on Linux, 128 plus the signal
    /// that ended it, if one did, as a shell reports it. What a nonzero
    /// status means is for the caller to decide.
    int exit_status = 0;

    /// How many bytes it wrote to standard output and to standard error beyond
    /// what @link CaptureOptions let the run keep.
    std::size_t standard_output_omitted = 0;
    std::size_t standard_error_omitted = 0;
  };

  /// The Output a command produced, or an `error_code` when it could not be
  /// run to completion.
  using Result = std::expected<Output, std::error_code>;

  /// Returns a sender that runs @a command through the system shell with the
  /// working directory set to @a working_directory, and completes with its
  /// standard output and standard error, the files it read (see
  /// Output::inputs) and its exit status once it has run to completion,
  /// whatever that status - as @a options says: keeping no more of each
  /// stream than it allows, or sending standard output to a file, one that
  /// cannot be created failing the run before the command starts. It
  /// completes with
  /// `std::errc::operation_canceled` if @a stop was requested, in which case
  /// the command is terminated first, or with the platform error if the command
  /// could not be started or waited on - or could not be traced, whether
  /// because tracing could not be set up or because it failed while the command
  /// ran. A command that cannot be traced never runs, or is terminated.
  ///
  /// Once the command has exited, whatever it started and left running is
  /// killed, and the sender completes only once all of it has exited too -
  /// however it detached, so nothing the command started can go on to change
  /// files after the run.
  ///
  /// The command's process is created paused, added to @a tracker as the
  /// build of @a output, and only let run once added - so nothing it does can
  /// come before it is in the tracker. It is removed from the tracker only
  /// once the command, and whatever it started, has exited (see above). Failing
  /// to add it leaves the command never having run, and the sender completes
  /// with that error.
  ///
  /// The sender does its brief synchronous work - starting the command,
  /// reading back what it traced - on whatever thread it is started on, and
  /// waits on the command through @a io without holding a thread, resuming
  /// where it started. It ignores stop requests from whatever awaits it:
  /// cancelling is @a stop's job, so that it always completes only once the
  /// command has gone.
  /// @pre @a io outlives the sender's run, as does the source of @a stop.
  [[nodiscard]] static auto run(IoContext& io,
                                std::filesystem::path working_directory,
                                std::string command,
                                BuildProcessTracker& tracker,
                                std::filesystem::path output,
                                stdexec::inplace_stop_token stop,
                                CaptureOptions options = {}) {
    return stdexec::write_env(
        run_task(io, std::move(working_directory), std::move(command), tracker,
                 std::move(output), stop, std::move(options)),
        stdexec::prop{stdexec::get_stop_token, stdexec::never_stop_token{}});
  }

 private:
  static exec::task<Result> run_task(IoContext& io,
                                     std::filesystem::path working_directory,
                                     std::string command,
                                     BuildProcessTracker& tracker,
                                     std::filesystem::path output,
                                     stdexec::inplace_stop_token stop,
                                     CaptureOptions options);
};

/// @class ProcessUtilTestUtil
/// Test-only injection points for the ways `ProcessUtil::run` fails when a
/// command cannot be traced, which otherwise depend on the operating system
/// refusing - so that those paths, and that nothing is left behind after
/// them, can be exercised deterministically. Not intended for production use.
class ProcessUtilTestUtil {
 public:
  enum class Failure : int {
    /// Setting tracing up fails with the given error, before the command can
    /// run: on Linux, in the command's own process, before it does anything
    /// else; on Windows, before it is launched.
    tracing_setup,

    /// Linux: serving the command's FUSE mount fails with the given error at
    /// the first request.
    tracing_service,

    /// Windows: the trace log is gone by the time it is read back. The given
    /// error is not used.
    trace_log,

    /// Windows: the hook reports, in every process it is injected into, that
    /// it could not install. The given error is not used.
    trace_hook_install,

    /// Windows: the hook does nothing in any process it is injected into, as
    /// though it had never been. The given error is not used.
    trace_hook_absent,

    /// Windows: the hook works in the command itself but does nothing in
    /// anything the command starts. The given error is not used.
    trace_hook_absent_in_children,
  };

  /// Makes the next `ProcessUtil::run` to reach @a failure's step behave as
  /// though it failed there with @a error. One-shot: consumed by that run,
  /// and by nothing else. A failure a platform has no step for never fires.
  static void fail_next(Failure failure, std::error_code error = {});

  /// Clears a failure set by `fail_next()` that has not fired.
  static void reset();
};

}  // namespace makebelieve
