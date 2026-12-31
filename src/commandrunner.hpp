// SPDX-License-Identifier: MIT
#pragma once

#include "path.hpp"

#include "input.hpp"
#include "manifest.hpp"

#include <exec/any_sender_of.hpp>
#include <stdexec/execution.hpp>

#include <exception>
#include <expected>
#include <filesystem>
#include <functional>
#include <new>
#include <string>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

// What a `BuildDirectoryTree` hands a runner and what the runner hands back:
// the contract between deciding what to build and carrying a build out.

namespace makebelieve {

/// The directory a directory output's command wrote, which the tree reads but
/// does not take over: the runner hands the same directory to the next build
/// of that output, as it was left. The tree copies what it serves out of it,
/// so the next build may change it as it likes - but not while the tree reads
/// it, before the build that produced it has been handed over. The tree may
/// create, and delete again, files of its own beside it - in its parent
/// directory - so nothing else should be kept there.
struct DirectoryContent {
  std::filesystem::path path;
};

/// What running a command produced: the output it built, and the paths it
/// looked at (its dependencies), relative to the source tree's root - the
/// root itself as the empty path.
struct BuildOutput {
  /// The output it built: its bytes, or a file holding them, which the tree
  /// takes over - once it has opened it, it moves it into its cache or
  /// deletes it. So nothing else may write to, move or delete that file, and
  /// it is best placed in the cache's scratch directory, from where moving it
  /// in is a rename. For a directory output, the directory it wrote.
  std::variant<std::string, std::filesystem::path, DirectoryContent> content;

  /// Each path it looked at, as Input describes, so a change to what it
  /// depends on of one rebuilds it.
  std::vector<Input> inputs;
};

/// Why a build failed: the error; the input files it read on the way, relative
/// to the source tree's root - so a change to one, the fix for what failed,
/// say, retries it as it would rebuild a successful build; and whatever its
/// command wrote to standard error before failing, if it ran one, which the
/// tree keeps as it is, so a runner keeps it short.
struct BuildFailure {
  std::error_code error;
  std::vector<Input> inputs;
  std::string standard_error;

  /// A failure that read nothing and wrote nothing to standard error, unless
  /// given. Implicit, so a build can fail with `std::unexpected(error)`.
  // NOLINTNEXTLINE(google-explicit-constructor,hicpp-explicit-conversions)
  BuildFailure(std::error_code error,
               std::vector<Input> inputs = {},
               std::string standard_error = {})
      : error(error),
        inputs(std::move(inputs)),
        standard_error(std::move(standard_error)) {}
};

/// The outcome of running a command: a @link BuildOutput, or a
/// @link BuildFailure when it could not be run to completion.
using BuildResult = std::expected<BuildOutput, BuildFailure>;

/// One rule as the runner receives it: the output it builds, the action that
/// says where that output comes from - the file `%out` names for
/// `Manifest::Action::Run`, the command's standard output for
/// `Manifest::Action::Capture`, a file read as-is for
/// `Manifest::Action::Copy` - and the text that action applies to.
struct Command {
  /// The output this rule builds, relative to the build tree's root. A runner
  /// that hands the command a scratch file gives it this one's file name, so
  /// a tool that picks its format from the extension (pandoc and friends)
  /// sees the name the finished output will have.
  Path output;

  Manifest::Action action = Manifest::Action::Run;

  /// The command to run for `Run` and `Capture`; for `Copy`, the path of the
  /// file to read, relative to the source tree's root; empty for `Tracing`
  /// and `Status`.
  std::string text;

  /// The directory a `Run` or `Capture` command runs in, relative to the
  /// source tree's root - empty for the root itself, and for every other
  /// action - or, under `@/`, a directory of outputs. Set by the import that
  /// declared it: its `%cwd`, or the directory of the manifest it imports.
  Path directory;

  /// Whether @link output is a directory output, as
  /// `Manifest::Rule::directory_output` says: a `Run` command whose `%out` is
  /// a directory, and whose build gives a @link DirectoryContent.
  bool directory_output = false;

  [[nodiscard]] friend bool operator==(const Command&,
                                       const Command&) = default;
};

/// A build under way, as a sender: it completes with the @link BuildResult,
/// or with an `exception_ptr` or stopped, both of which a `BuildDirectoryTree`
/// records as a failed build. The tree cancels it through the stop token in the
/// receiver's environment when the result is no longer wanted (for instance
/// when the tree is being destroyed); a build that honours it should still
/// complete promptly, and completing stopped is fine. It must not complete
/// from within its stop callback, on the thread requesting the stop: the
/// stop sources stdexec interposes live inside the build and would be freed
/// while that request is still walking them. Completing from another thread
/// is fine.
using BuildSender = exec::any_sender<exec::any_receiver<
    stdexec::completion_signatures<stdexec::set_value_t(BuildResult),
                                   stdexec::set_error_t(std::exception_ptr),
                                   stdexec::set_stopped_t()>,
    exec::queries<stdexec::inplace_stop_token(
        stdexec::get_stop_token_t) noexcept>>>;

/// The error a build that completed with the exception @a error is recorded
/// as.
[[nodiscard]] inline std::error_code to_error_code(
    const std::exception_ptr& error) noexcept {
  try {
    std::rethrow_exception(error);
  } catch (const std::system_error& failure) {
    return failure.code();
  } catch (const std::bad_alloc&) {
    return std::make_error_code(std::errc::not_enough_memory);
  } catch (...) {
    return std::make_error_code(std::errc::io_error);
  }
}

/// Carries out one rule, returning the build as a sender that the caller -
/// a `BuildDirectoryTree` - starts. It is called only once the build may run,
/// so may look at the source there and then. A `Manifest::is_report` rule never
/// reaches it. The sender may complete inline, from within `start`, or later on
/// any thread. Any sender whose completions fit @link BuildSender converts to
/// it, so a runner with its answer to hand can return `stdexec::just(result)`.
using CommandRunner = std::function<BuildSender(Command command)>;

}  // namespace makebelieve
