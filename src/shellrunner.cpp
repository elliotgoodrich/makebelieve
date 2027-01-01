// SPDX-License-Identifier: MIT
#include "shellrunner.hpp"

#include "directorytreeutil.hpp"
#include "filesystemutil.hpp"
#include "iocontext.hpp"
#include "manifest.hpp"
#include "openedfileutil.hpp"
#include "processutil.hpp"
#include "scopeguard.hpp"
#include "tracer.hpp"

#include <exec/task.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace makebelieve {

namespace {

class ExitStatusCategory : public std::error_category {
 public:
  [[nodiscard]] const char* name() const noexcept override {
    return "exit status";
  }

  [[nodiscard]] std::string message(int status) const override {
    return "command exited with status " + std::to_string(status);
  }
};

class BuildErrorCategory : public std::error_category {
 public:
  [[nodiscard]] const char* name() const noexcept override { return "build"; }

  [[nodiscard]] std::string message(int error) const override {
    switch (static_cast<BuildError>(error)) {
      case BuildError::out_not_written:
        return "command did not write %out";
      case BuildError::copy_source_unreadable:
        return "could not read the file to copy";
    }
    return "unknown build error";
  }
};

// The placeholder in a command that is replaced with the output's path.
constexpr std::string_view k_out_placeholder = "%out";

// The prefix in a command naming another output, replaced with its path
// through the mount.
constexpr std::string_view k_generated_prefix = "@/";

// Besides whitespace, what ends an unquoted `@/` path.
constexpr std::string_view k_word_enders = "\"'<>|;&()";

bool is_space(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// Removes a directory and everything beneath it on destruction, so a command's
// scratch space does not outlive the build it was created for.
class TempDirectory {
  std::filesystem::path m_path;

 public:
  explicit TempDirectory(std::filesystem::path path)
      : m_path(std::move(path)) {}

  ~TempDirectory() {
    std::error_code ec;
    std::filesystem::remove_all(m_path, ec);
  }

  TempDirectory(const TempDirectory&) = delete;
  TempDirectory& operator=(const TempDirectory&) = delete;
  TempDirectory(TempDirectory&&) = delete;
  TempDirectory& operator=(TempDirectory&&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const { return m_path; }
};

// Creates a fresh directory in @a base, or says why it could not. Only a name
// that is taken already is retried.
std::expected<std::filesystem::path, std::error_code> make_temp_directory(
    const std::filesystem::path& base) {
  std::error_code ec;
  std::random_device device;
  std::uniform_int_distribution<unsigned> digit(0, 0xffffffU);
  constexpr int k_attempts = 100;
  for (int attempt = 0; attempt < k_attempts; ++attempt) {
    std::filesystem::path candidate =
        base / ("makebelieve-build-" + std::to_string(digit(device)));
    if (std::filesystem::create_directory(candidate, ec)) {
      return candidate;
    }
    // A directory already there is reported as nothing created; a file
    // there, as file_exists. Anything else will not go away by retrying.
    if (ec && ec != std::errc::file_exists) {
      return std::unexpected(ec);
    }
  }
  return std::unexpected(std::make_error_code(std::errc::file_exists));
}

// Replaces every `%out` in @a command with @a out_path, quoted so paths
// containing spaces survive the shell.
std::string substitute_out(std::string_view command,
                           const std::filesystem::path& out_path) {
  const std::string replacement =
      "\"" + FileSystemUtil::native_path_utf8(out_path) + "\"";
  std::string result;
  std::size_t pos = 0;
  while (true) {
    const std::size_t found = command.find(k_out_placeholder, pos);
    if (found == std::string_view::npos) {
      result += command.substr(pos);
      return result;
    }
    result += command.substr(pos, found - pos);
    result += replacement;
    pos = found + k_out_placeholder.size();
  }
}

// @a directory as a command runs in it: one under `@/` is that directory of
// outputs under @a mountpoint, as an absolute path; any other is left
// relative to the working directory.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): named by the comment
std::filesystem::path in_mount(const Path& directory,
                               const std::filesystem::path& mountpoint) {
  static const Path outputs = "@";
  if (directory.is_within(outputs)) {
    return mountpoint / directory.relative_to(outputs).native();
  }
  return directory.native();
}

// Replaces every `@/<path>` in @a command with that output's path under
// @a mountpoint, using native separators (cmd's built-ins read `/` as a
// switch). An unquoted path is quoted, as %out is; one already inside quotes
// runs to the closing quote.
std::string expand_generated(std::string_view command,
                             const std::filesystem::path& mountpoint) {
  // Without a trailing separator.
  const std::string root = FileSystemUtil::native_path_utf8(
      mountpoint.has_filename() ? mountpoint : mountpoint.parent_path());
  std::string result;
  char quote = 0;
  std::size_t pos = 0;
  while (pos < command.size()) {
    const char c = command[pos];
    if (!command.substr(pos).starts_with(k_generated_prefix)) {
      if (c == quote) {
        quote = 0;
      } else if (quote == 0 && (c == '"' || c == '\'')) {
        quote = c;
      }
      result += c;
      ++pos;
      continue;
    }

    const std::size_t start = pos + k_generated_prefix.size();
    std::size_t end = start;
    while (end < command.size() &&
           (quote != 0 ? command[end] != quote
                       : !is_space(command[end]) &&
                             !k_word_enders.contains(command[end]))) {
      ++end;
    }
    std::string path = root;
    if (end != start) {
      path += std::filesystem::path::preferred_separator;
      for (const char part : command.substr(start, end - start)) {
        path +=
            part == '/'
                ? static_cast<char>(std::filesystem::path::preferred_separator)
                : part;
      }
    }
    result += quote != 0 ? path : "\"" + path + "\"";
    pos = end;
  }
  return result;
}

// @a error, met reading the file @a path, put as the same error on every
// platform for the two a missing file gives: that it does not exist, or is a
// directory.
std::error_code explain(std::error_code error,
                        const std::filesystem::path& path) {
  std::error_code ec;
  const std::filesystem::file_status status = std::filesystem::status(path, ec);
  if (ec) {
    return ec;
  }
  if (!std::filesystem::exists(status)) {
    return std::make_error_code(std::errc::no_such_file_or_directory);
  }
  if (std::filesystem::is_directory(status)) {
    return std::make_error_code(std::errc::is_a_directory);
  }
  return error;
}

// Why a file of type @a type cannot be taken for a build's output.
std::error_code not_a_file(std::filesystem::file_type type) {
  switch (type) {
    case std::filesystem::file_type::not_found:
      return std::make_error_code(std::errc::no_such_file_or_directory);
    case std::filesystem::file_type::directory:
      return std::make_error_code(std::errc::is_a_directory);
    default:
      return std::make_error_code(std::errc::invalid_argument);
  }
}

// Creates @a to holding the bytes of the file @a from, or says why it could
// not. Neither is inherited by a command launched meanwhile.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): as std::filesystem's
std::error_code copy_into(const std::filesystem::path& from,
                          const std::filesystem::path& to) {
  const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
      source = OpenedFileUtil::open(from);
  return source.has_value() ? DirectoryTreeUtil::write_file(to, **source)
                            : source.error();
}

// What copying @a file, just opened from @a path, sees there.
Seen seen_in(const OpenedFile& file, const std::filesystem::path& path) {
#ifdef _WIN32
  // The source tree stamps a symlink as itself here, which says nothing of the
  // file it leads to.
  std::error_code ec;
  if (std::filesystem::is_symlink(path, ec)) {
    return Seen{.kind = Seen::Kind::changed};
  }
#else
  (void)path;  // the source tree follows a symlink, as opening it does
#endif
  return file.stat()
      .transform([](const FileInfo& info) {
        return Seen{
            .kind = Seen::Kind::file, .mtime = info.mtime, .size = info.size};
      })
      .value_or(Seen{.kind = Seen::Kind::changed});
}

// Moves the file @a written, which a `run` command left at %out, to @a kept,
// or says why it could not - that there is no file there, say. A symlink
// left there is taken for the file it names, whose bytes are copied, as a
// reader would take it: what it names may go with the build's directory.
std::error_code take(const std::filesystem::path& written,
                     const std::filesystem::path& kept) {
  std::error_code ec;
  const std::filesystem::file_type type =
      std::filesystem::symlink_status(written, ec).type();
  if (type == std::filesystem::file_type::regular) {
    std::filesystem::rename(written, kept, ec);
    return ec;
  }
  if (type != std::filesystem::file_type::symlink) {
    return not_a_file(type);
  }
  const std::filesystem::file_type target =
      std::filesystem::status(written, ec).type();
  return target == std::filesystem::file_type::regular
             ? copy_into(written, kept)
             : not_a_file(target);
}

// Recasts absolute traced input paths into paths relative to @a root - the
// root itself, which a command may list, as the empty path - dropping any that
// fall outside it.
std::vector<Input> relativize(const std::vector<ProcessInput>& inputs,
                              const std::filesystem::path& root) {
  // lexically_relative() only cancels root against an input whose leading
  // components match exactly. Traced inputs are beneath the canonical root,
  // which can differ in case from root as given, so canonicalise root to match.
  // Not std::filesystem::relative(), which canonicalises both paths, so looks
  // at the disk for every input.
  std::error_code ec;
  std::filesystem::path canonical_root =
      std::filesystem::weakly_canonical(root, ec);
  if (ec) {
    canonical_root = root;
  }

  std::vector<Input> result;
  result.reserve(inputs.size());
  for (const ProcessInput& input : inputs) {
    const std::filesystem::path relative =
        input.path.lexically_relative(canonical_root);
    if (relative.empty()) {
      continue;
    }
    const std::filesystem::path normal = relative.lexically_normal();
    if (normal.begin() != normal.end() && *normal.begin() == "..") {
      continue;  // escapes the root
    }
    result.emplace_back(normal.native(), input.listed, input.seen);
  }
  return result;
}

// The name of the directory, beneath the runner's output directories, holding
// the directory output @a output: a hash of its path, so nested outputs and
// any characters in their names need no care. Stable from one run to the
// next, so each build of an output finds what the last one left.
std::string directory_key(const Path& output) {
  constexpr std::uint64_t k_offset = 0xcbf29ce484222325ULL;
  constexpr std::uint64_t k_prime = 0x100000001b3ULL;
  std::uint64_t hash = k_offset;
  for (const char c : std::format("{}", FileSystemUtil::path_key(output))) {
    hash = (hash ^ static_cast<unsigned char>(c)) * k_prime;
  }
  return std::format("{:016x}", hash);
}

// @a diagnostics - what a command wrote, if anything - followed by @a reason on
// a line of its own: the standard error of a build that failed for a reason
// the command itself did not give, so whoever reads the failure finds out.
std::string with_reason(std::string diagnostics, std::string_view reason) {
  if (!diagnostics.empty() && !diagnostics.ends_with('\n')) {
    diagnostics += '\n';
  }
  diagnostics += reason;
  diagnostics += '\n';
  return diagnostics;
}

}  // namespace

const std::error_category& exit_status_category() {
  static const ExitStatusCategory category;
  return category;
}

const std::error_category& build_error_category() {
  static const BuildErrorCategory category;
  return category;
}

exec::task<BuildResult> detail::run_shell_command(
    IoContext& io,
    // NOLINTBEGIN(bugprone-easily-swappable-parameters): named by the header
    std::filesystem::path working_directory,
    std::filesystem::path mountpoint,
    std::filesystem::path scratch_directory,
    std::filesystem::path output_directories,
    // NOLINTEND(bugprone-easily-swappable-parameters)
    Command command,
    BuildProcessTracker& tracker,
    stdexec::inplace_stop_token stop) {
  MB_TRACE_THREAD_NAME("build worker");

  // Every build gets a private directory in the scratch directory, which goes
  // with whatever the build leaves in it, and what it builds ends up in a
  // file beside that directory - so with a name that cannot collide - for the
  // tree to take over. A `run` command builds into a file inside the
  // directory with the output's own file name, since plenty of tools (pandoc
  // and friends) pick their format from the extension, which is then moved
  // out; the other actions write that file directly.
  std::expected<std::filesystem::path, std::error_code> directory =
      make_temp_directory(scratch_directory);
  if (!directory.has_value()) {
    co_return std::unexpected(directory.error());
  }
  const TempDirectory scratch(std::move(*directory));
  std::filesystem::path kept = scratch.path();
  kept += ".out";
  // Unless it is handed over, as the build fails.
  ScopeGuard discard_kept([&kept] {
    std::error_code ignored;
    std::filesystem::remove(kept, ignored);
  });

  // A `copy` rule names a file rather than a command: nothing is run, the
  // output is that file's bytes, and the file itself is the build's one input -
  // so a copy tracks its source even on a platform where command tracing is
  // unavailable. The parser has already held the path to one inside the
  // working directory.
  if (command.action == Manifest::Action::Copy) {
    const Path source = command.text;
    const std::filesystem::path source_path =
        working_directory / source.native();
    const std::expected<std::shared_ptr<const OpenedFile>, std::error_code>
        file = OpenedFileUtil::open(source_path);
    // Of the very file copied, before any of it is.
    const std::optional<Seen> seen =
        file.has_value() ? std::optional(seen_in(**file, source_path))
                         : std::nullopt;
    // The reader sees the output, so the source's own error - that it does
    // not exist, say - would read as being about the output. The source is
    // still its input, so creating or fixing it retries the copy: a tracer
    // records only the files that opened, so nothing else would.
    if (const std::error_code error =
            file.has_value() ? DirectoryTreeUtil::write_file(kept, **file)
                             : file.error()) {
      co_return std::unexpected(BuildFailure(
          make_error_code(BuildError::copy_source_unreadable), {source},
          with_reason({}, std::format("cannot copy [{}]: {}", source,
                                      explain(error, source_path).message()))));
    }
    discard_kept.dismiss();
    co_return BuildOutput{.content = std::move(kept),
                          .inputs = {Input(source, false, seen)}};
  }

  // A `run` command has its file's path substituted in for %out, and its
  // build output is whatever it left there - not its standard output, which
  // a `> %out` rule leaves empty. A `capture` command's standard output is
  // its output, so goes straight to the file handed over.
  const bool capture = command.action == Manifest::Action::Capture;
  // A directory output's %out is a directory kept from one build of it to the
  // next, so a tool that works out what to redo from what it wrote last time
  // does no more than it must. It keeps the output's own name, and lives at
  // the same path every time, as some tools bake it into what they write.
  std::filesystem::path out_path = scratch.path() / command.output.filename();
  if (command.directory_output) {
    out_path = output_directories / directory_key(command.output) /
               command.output.filename();
    std::error_code error;
    std::filesystem::create_directories(out_path, error);
    if (error) {
      co_return std::unexpected(BuildFailure(error));
    }
  }
  std::string text = expand_generated(command.text, mountpoint);
  if (!capture) {
    text = substitute_out(text, out_path);
  }
  ProcessUtil::Result result = co_await ProcessUtil::run(
      io, working_directory, text, tracker, command.output, stop,
      CaptureOptions{
          .standard_output = k_kept_diagnostics,
          .standard_error = k_kept_diagnostics,
          .standard_output_file = capture ? std::optional(kept) : std::nullopt,
          .directory = in_mount(command.directory, mountpoint)});
  if (!result.has_value()) {
    co_return std::unexpected(result.error());
  }
  // A `run` command's standard output is not its output, but may say why it
  // failed - MSVC's tools give their errors there - so it is kept with its
  // standard error, ahead of it, as how the two interleaved is lost. No more
  // than k_kept_diagnostics of the two is, with a line saying how much more
  // there was.
  std::string diagnostics;
  std::size_t omitted = result->standard_error_omitted;
  if (!capture) {
    diagnostics = std::move(result->standard_output);
    omitted += result->standard_output_omitted;
  }
  diagnostics += result->standard_error;
  if (diagnostics.size() > k_kept_diagnostics) {
    omitted += diagnostics.size() - k_kept_diagnostics;
    diagnostics.resize(k_kept_diagnostics);
  }
  if (omitted != 0) {
    diagnostics =
        with_reason(std::move(diagnostics),
                    "... and " + std::to_string(omitted) + " more bytes");
  }
  // What it read, whether or not it built anything: a failure is retried when
  // one of these changes, as a success is rebuilt.
  std::vector<Input> inputs = relativize(result->inputs, working_directory);
  const auto fail = [&inputs](std::error_code error,
                              std::string standard_error) {
    return std::unexpected(
        BuildFailure(error, std::move(inputs), std::move(standard_error)));
  };
  // A command that reports failure has not built its output.
  if (result->exit_status != 0) {
    co_return fail(exit_status_error(result->exit_status),
                   std::move(diagnostics));
  }
  // A directory output is whatever the command left in %out, which it may
  // have deleted and made again, but must not have left gone.
  if (command.directory_output) {
    std::error_code error;
    if (!std::filesystem::is_directory(out_path, error)) {
      co_return fail(make_error_code(BuildError::out_not_written),
                     with_reason(std::move(diagnostics),
                                 "command exited successfully but left no "
                                 "directory at %out"));
    }
    discard_kept.dismiss();
    co_return BuildOutput{.content = DirectoryContent{.path = out_path},
                          .inputs = std::move(inputs)};
  }
  // A command that left nothing at %out has not built its output. Reading
  // the scratch file's own error back - that it does not exist, say - would
  // read as being about the output.
  if (const std::error_code error =
          capture ? std::error_code() : take(out_path, kept)) {
    co_return fail(
        make_error_code(BuildError::out_not_written),
        with_reason(
            std::move(diagnostics),
            error == std::errc::no_such_file_or_directory
                ? std::string(
                      "command exited successfully but wrote nothing to %out")
                : "command exited successfully but its %out could not be "
                  "read: " +
                      error.message()));
  }
  discard_kept.dismiss();
  // What it printed is dropped: it built, so there is nothing to explain.
  co_return BuildOutput{.content = std::move(kept),
                        .inputs = std::move(inputs)};
}

}  // namespace makebelieve
