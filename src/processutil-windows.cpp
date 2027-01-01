// SPDX-License-Identifier: MIT
#include "processutil.hpp"

#include "iocontext.hpp"
#include "processutilinternal.hpp"
#include "scopeguard.hpp"
#include "stringutil.hpp"
#include "tracestatus.hpp"
#include "tracingenvironment.hpp"

#include <exec/when_any.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <format>
#include <fstream>
#include <ios>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <windows.h>

// Detours requires the Windows types declared above.
#include <detours.h>

namespace makebelieve {

namespace {

// Environment variables the injected hook DLL reads: the log to append reads
// to, and the root under which a read counts as a dependency.

std::error_code last_error_code() {
  return {static_cast<int>(GetLastError()), std::system_category()};
}

// Closes a HANDLE on scope exit, tolerating a null handle.
class ScopedHandle {
  HANDLE m_handle;

 public:
  explicit ScopedHandle(HANDLE handle) : m_handle(handle) {}

  ~ScopedHandle() {
    if (m_handle != nullptr) {
      CloseHandle(m_handle);
    }
  }

  [[nodiscard]] HANDLE get() const { return m_handle; }

  // Closes the handle held, if any, and holds @a handle instead.
  void reset(HANDLE handle) {
    if (m_handle != nullptr) {
      CloseHandle(m_handle);
    }
    m_handle = handle;
  }

  ScopedHandle(ScopedHandle&& other) noexcept
      : m_handle(std::exchange(other.m_handle, nullptr)) {}

  ScopedHandle& operator=(ScopedHandle&& other) noexcept {
    reset(std::exchange(other.m_handle, nullptr));
    return *this;
  }

  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;
};

// Locates makebelievehook.dll next to the running executable. Fails if absent,
// since tracing is mandatory.
std::expected<std::filesystem::path, std::error_code> find_hook_dll() {
  std::array<wchar_t, 32768> self{};
  const DWORD len =
      GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
  if (len == 0 || len >= self.size()) {
    return std::unexpected(last_error_code());
  }
  std::filesystem::path path(std::wstring_view(self.data(), len));
  path.replace_filename(L"makebelievehook.dll");
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    return std::unexpected(ec);
  }
  return path;
}

// Creates a uniquely-named empty temp file for the hook's log. GetTempFileNameW
// names it atomically, so concurrent runs cannot collide.
std::expected<std::filesystem::path, std::error_code> make_trace_log() {
  std::array<wchar_t, MAX_PATH + 1> dir{};
  const DWORD n = GetTempPathW(static_cast<DWORD>(dir.size()), dir.data());
  if (n == 0 || n > dir.size()) {
    return std::unexpected(last_error_code());
  }
  std::array<wchar_t, MAX_PATH + 1> file{};
  if (GetTempFileNameW(dir.data(), L"mbt", 0, file.data()) == 0) {
    return std::unexpected(last_error_code());
  }
  return std::filesystem::path(file.data());
}

// Resolves @a directory to the canonical form the hook derives for the files it
// opens (via GetFinalPathNameByHandleW), so the two line up when it filters
// reads against the traced root - in particular expanding any 8.3 short-name
// components, which a caller's temp path can carry. Returns @a directory
// unchanged if it cannot be opened or resolved.
std::filesystem::path canonical_directory(
    const std::filesystem::path& directory) {
  const HANDLE handle =
      CreateFileW(directory.c_str(), 0,
                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return directory;
  }
  const ScopeGuard close_handle([handle] { CloseHandle(handle); });
  std::array<wchar_t, 32768> buffer{};
  const DWORD len = GetFinalPathNameByHandleW(
      handle, buffer.data(), static_cast<DWORD>(buffer.size()),
      FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
  if (len == 0 || len >= buffer.size()) {
    return directory;
  }
  std::wstring_view resolved(buffer.data(), len);
  constexpr std::wstring_view k_extended_prefix = L"\\\\?\\";
  if (resolved.starts_with(k_extended_prefix)) {
    resolved.remove_prefix(k_extended_prefix.size());
  }
  return std::filesystem::path(resolved);
}

// The run's TraceStatus, in shared memory the command and everything it starts
// open by name.
class SharedStatus {
  ScopedHandle m_mapping;
  TraceStatus* m_status;
  std::wstring m_name;
  ScopedHandle m_failed;

  SharedStatus(ScopedHandle mapping,
               TraceStatus* status,
               std::wstring name,
               ScopedHandle failed)
      : m_mapping(std::move(mapping)),
        m_status(status),
        m_name(std::move(name)),
        m_failed(std::move(failed)) {}

 public:
  // Creates a zeroed status, and its failure event, under a name no other run
  // has, or says why it could not.
  static std::expected<SharedStatus, std::error_code> create() {
    static std::atomic<std::uint64_t> s_next{0};
    std::wstring name =
        std::format(L"Local\\makebelieve-trace-{}-{}", GetCurrentProcessId(),
                    s_next.fetch_add(1, std::memory_order_relaxed));
    ScopedHandle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr,
                                            PAGE_READWRITE, 0,
                                            sizeof(TraceStatus), name.c_str()));
    if (mapping.get() == nullptr) {
      return std::unexpected(last_error_code());
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
      // Someone else's: its contents cannot be trusted.
      return std::unexpected(std::make_error_code(std::errc::file_exists));
    }
    ScopedHandle failed(
        CreateEventW(nullptr, TRUE, FALSE,
                     (name + TraceStatus::k_failure_event_suffix).c_str()));
    if (failed.get() == nullptr) {
      return std::unexpected(last_error_code());
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
      return std::unexpected(std::make_error_code(std::errc::file_exists));
    }
    auto* status = static_cast<TraceStatus*>(
        MapViewOfFile(mapping.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
                      sizeof(TraceStatus)));
    if (status == nullptr) {
      return std::unexpected(last_error_code());
    }
    // The command itself, which is launched by us rather than by a hook.
    status->expect_process();
    return SharedStatus(std::move(mapping), status, std::move(name),
                        std::move(failed));
  }

  SharedStatus(SharedStatus&& other) noexcept
      : m_mapping(std::move(other.m_mapping)),
        m_status(std::exchange(other.m_status, nullptr)),
        m_name(std::move(other.m_name)),
        m_failed(std::move(other.m_failed)) {}

  ~SharedStatus() {
    if (m_status != nullptr) {
      UnmapViewOfFile(m_status);
    }
  }

  SharedStatus(const SharedStatus&) = delete;
  SharedStatus& operator=(const SharedStatus&) = delete;
  SharedStatus& operator=(SharedStatus&&) = delete;

  [[nodiscard]] const std::wstring& name() const { return m_name; }

  // Signalled once any hook reports a failure.
  [[nodiscard]] HANDLE failed() const { return m_failed.get(); }

  // Nothing if every process expected installed the hook and none reported
  // a failure, or why what was logged cannot be trusted.
  // @pre Every traced process has exited.
  [[nodiscard]] std::error_code verdict() const {
    if (m_status->any_failed()) {
      // A hook failed to install or to record a read: a lost dependency.
      return std::make_error_code(std::errc::io_error);
    }
    if (m_status->installs() < m_status->expected_processes()) {
      // A process ran untraced, so the log may be missing its reads.
      return std::make_error_code(std::errc::operation_not_supported);
    }
    return {};
  }
};

// What @a text, which a line of the hook's log leads with, says was seen, as
// TraceStatus describes, or nothing if it says that is not known; or that it
// is malformed.
std::expected<std::optional<Seen>, std::error_code> parse_seen(
    std::string_view text) {
  const auto malformed = [] {
    return std::unexpected(std::make_error_code(std::errc::bad_message));
  };
  if (text.empty()) {
    return std::nullopt;
  }
  const char kind = text.front();
  text.remove_prefix(1);
  if (kind == TraceStatus::k_seen_file) {
    std::int64_t mtime = 0;
    std::uint64_t size = 0;
    const char* const end = text.data() + text.size();
    const auto after_mtime = std::from_chars(text.data(), end, mtime);
    if (after_mtime.ec != std::errc() || after_mtime.ptr == end ||
        *after_mtime.ptr != ' ') {
      return malformed();
    }
    const auto after_size = std::from_chars(after_mtime.ptr + 1, end, size);
    if (after_size.ec != std::errc() || after_size.ptr != end) {
      return malformed();
    }
    // MSVC's file_clock counts as FILETIME does.
    return Seen{.kind = Seen::Kind::file,
                .mtime = std::chrono::file_clock::time_point(
                    std::chrono::file_clock::duration(mtime)),
                .size = size};
  }
  if (!text.empty()) {
    return malformed();
  }
  switch (kind) {
    case TraceStatus::k_seen_directory:
      return Seen{.kind = Seen::Kind::directory};
    case TraceStatus::k_seen_present:
      return Seen{.kind = Seen::Kind::present};
    case TraceStatus::k_seen_missing:
      return Seen{.kind = Seen::Kind::missing};
    case TraceStatus::k_seen_changed:
      return Seen{.kind = Seen::Kind::changed};
    default:
      return malformed();
  }
}

// Reads the hook's UTF-8, newline-terminated log of the paths the command
// looked at, each led by what it saw there - and by a `*`, which no path
// holds, if it listed it - sorted, each once. An empty log means the command
// looked at nothing; a log that is missing, or cannot be read or decoded, is an
// error rather than an empty list, since tracing is required and a lost read is
// a lost dependency.
std::expected<std::vector<ProcessInput>, std::error_code> read_trace_log(
    const std::filesystem::path& log) {
  std::ifstream stream(log, std::ios::binary);
  if (!stream) {
    std::error_code ec;
    return std::unexpected(
        std::filesystem::exists(log, ec)
            ? std::make_error_code(std::errc::io_error)
            : std::make_error_code(std::errc::no_such_file_or_directory));
  }
  std::vector<ProcessInput> inputs;
  std::string line;
  while (std::getline(stream, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty()) {
      continue;
    }
    const std::size_t seen_end = line.find(TraceStatus::k_seen_end);
    if (seen_end == std::string::npos) {
      return std::unexpected(std::make_error_code(std::errc::bad_message));
    }
    const std::expected<std::optional<Seen>, std::error_code> seen =
        parse_seen(std::string_view(line).substr(0, seen_end));
    if (!seen.has_value()) {
      return std::unexpected(seen.error());
    }
    std::string_view path = std::string_view(line).substr(seen_end + 1);
    const bool listed = path.starts_with(TraceStatus::k_listed_marker);
    if (listed) {
      path.remove_prefix(1);
    }
    std::expected<std::wstring, std::error_code> wide =
        StringUtil::to_wide(path);
    if (!wide.has_value()) {
      return std::unexpected(wide.error());
    }
    inputs.emplace_back(std::filesystem::path(std::move(*wide)), listed, *seen);
  }
  if (stream.bad()) {
    return std::unexpected(std::make_error_code(std::errc::io_error));
  }
  merge_inputs(inputs);
  return inputs;
}

// Creates a job object that terminates every process still in it when its last
// handle closes. Enrolling the command means a stop, or simply returning, tears
// down the whole tree it spawned.
std::expected<ScopedHandle, std::error_code> create_kill_on_close_job() {
  ScopedHandle job(CreateJobObjectW(nullptr, nullptr));
  if (job.get() == nullptr) {
    return std::unexpected(last_error_code());
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation,
                               &limits, sizeof(limits))) {
    return std::unexpected(last_error_code());
  }
  return job;
}

// The size of the pipe a command's output goes through, and of each read from
// it.
constexpr DWORD k_pipe_bytes = 64 * 1024;

// Creates a pipe a command writes its standard output or error to: @a read,
// ours, opened for overlapped reads and kept out of the command, and @a write,
// the command's, inheritable. Anonymous pipes cannot be read asynchronously, so
// it is a named pipe with a name no other can take.
std::error_code make_output_pipe(ScopedHandle& read, ScopedHandle& write) {
  static std::atomic<std::uint64_t> next_id{0};
  const std::wstring name = std::format(L"\\\\.\\pipe\\makebelieve-{}-{}",
                                        GetCurrentProcessId(), ++next_id);
  const HANDLE server =
      CreateNamedPipeW(name.c_str(),
                       PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED |
                           FILE_FLAG_FIRST_PIPE_INSTANCE,
                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                           PIPE_REJECT_REMOTE_CLIENTS,
                       1, 0, k_pipe_bytes, 0, nullptr);
  if (server == INVALID_HANDLE_VALUE) {
    return last_error_code();
  }
  read.reset(server);

  SECURITY_ATTRIBUTES inheritable = {
      .nLength = sizeof(inheritable),
      .bInheritHandle = TRUE,
  };
  const HANDLE client =
      CreateFileW(name.c_str(), GENERIC_WRITE, 0, &inheritable, OPEN_EXISTING,
                  FILE_ATTRIBUTE_NORMAL, nullptr);
  if (client == INVALID_HANDLE_VALUE) {
    return last_error_code();
  }
  write.reset(client);
  return {};
}

// Collects a command's output from our end of its pipe, keeping one
// overlapped read outstanding at a time and signalling event() whenever it
// completes - and never again once the pipe has closed, so it may go on being
// waited on alongside a pipe that is still open. Given no pipe, it has nothing
// to read, so is closed from the start.
class OutputReader {
  HANDLE m_pipe;
  ScopedHandle m_event;
  OVERLAPPED m_overlapped{};
  std::vector<char> m_buffer = std::vector<char>(k_pipe_bytes);
  bool m_pending = false;
  bool m_open;
  std::string m_output;
  std::size_t m_limit;
  std::size_t m_omitted = 0;

  // Keeps the @a size bytes at @a data, as far as the limit allows, and
  // counts the rest.
  void keep(const char* data, std::size_t size) {
    const std::size_t kept = std::min(size, m_limit - m_output.size());
    m_output.append(data, kept);
    m_omitted += size - kept;
  }

  // Stops reading, with no read outstanding to signal the event again.
  void close() {
    m_open = false;
    ResetEvent(m_event.get());
  }

  // Stops the outstanding read, keeping whatever it delivered first.
  void cancel() {
    if (!m_pending) {
      return;
    }
    CancelIoEx(m_pipe, &m_overlapped);
    DWORD bytes = 0;
    if (GetOverlappedResult(m_pipe, &m_overlapped, &bytes, TRUE)) {
      keep(m_buffer.data(), bytes);
    }
    m_pending = false;
  }

 public:
  // Manual reset, so a read that completes before the wait on it starts is
  // not missed. Keeps no more than @a limit bytes.
  OutputReader(HANDLE pipe, std::size_t limit)
      : m_pipe(pipe),
        m_event(CreateEventW(nullptr, TRUE, FALSE, nullptr)),
        m_open(pipe != nullptr),
        m_limit(limit) {}

  // The kernel may yet write into m_buffer, so no read may outlive it.
  ~OutputReader() { cancel(); }

  OutputReader(const OutputReader&) = delete;
  OutputReader& operator=(const OutputReader&) = delete;
  OutputReader(OutputReader&&) = delete;
  OutputReader& operator=(OutputReader&&) = delete;

  [[nodiscard]] bool valid() const { return m_event.get() != nullptr; }

  // Signalled whenever the outstanding read completes.
  [[nodiscard]] HANDLE event() const { return m_event.get(); }

  // Whether the command's end of the pipe is still open.
  [[nodiscard]] bool open() const { return m_open; }

  // Keeps what completed reads delivered and issues the next, until one is
  // left outstanding or the pipe has closed.
  void pump() {
    while (m_open) {
      if (m_pending) {
        DWORD bytes = 0;
        if (!GetOverlappedResult(m_pipe, &m_overlapped, &bytes, FALSE)) {
          if (GetLastError() == ERROR_IO_INCOMPLETE) {
            return;  // Still outstanding.
          }
          // ERROR_BROKEN_PIPE is end of file; anything else ends reading too.
          m_pending = false;
          close();
          return;
        }
        m_pending = false;
        keep(m_buffer.data(), bytes);
      }
      ResetEvent(m_event.get());
      m_overlapped = OVERLAPPED{};
      m_overlapped.hEvent = m_event.get();
      if (!ReadFile(m_pipe, m_buffer.data(),
                    static_cast<DWORD>(m_buffer.size()), nullptr,
                    &m_overlapped) &&
          GetLastError() != ERROR_IO_PENDING) {
        close();
        return;
      }
      // Finished at once or not, GetOverlappedResult() reports it.
      m_pending = true;
    }
  }

  // Once the command has exited: keeps what the pipe still holds, without
  // waiting on anything it started that still has the pipe open.
  void finish() {
    pump();
    cancel();
  }

  [[nodiscard]] std::string take() && { return std::move(m_output); }

  // How many bytes it read beyond its limit.
  [[nodiscard]] std::size_t omitted() const { return m_omitted; }
};

// Traces the files one command, and everything it starts, reads under a root:
// the hook DLL injected into them, and the private log the hook appends each
// read to. Prepared before the launch, which it supplies the DLL and the
// environment for, and read back once everything the command started has
// finished.
class TracingSession {
  std::filesystem::path m_log;
  SharedStatus m_status;
  std::string m_hook;
  std::wstring m_environment;

  TracingSession(std::filesystem::path log,
                 SharedStatus status,
                 std::string hook,
                 std::wstring environment)
      : m_log(std::move(log)),
        m_status(std::move(status)),
        m_hook(std::move(hook)),
        m_environment(std::move(environment)) {}

 public:
  // Finds the hook DLL, and creates the log and the status it reports through,
  // for a command run in @a working_directory - or says why it cannot:
  // tracing is required, so any missing fails the run.
  static std::expected<std::unique_ptr<TracingSession>, std::error_code>
  prepare(const std::filesystem::path& working_directory) {
    if (const std::optional<std::error_code> forced =
            detail::take_forced_failure(
                ProcessUtilTestUtil::Failure::tracing_setup)) {
      return std::unexpected(*forced);
    }
    const std::expected<std::filesystem::path, std::error_code> hook =
        find_hook_dll();
    if (!hook.has_value()) {
      return std::unexpected(hook.error());
    }
    std::expected<std::filesystem::path, std::error_code> log =
        make_trace_log();
    if (!log.has_value()) {
      return std::unexpected(log.error());
    }
    std::expected<SharedStatus, std::error_code> status =
        SharedStatus::create();
    if (!status.has_value()) {
      std::error_code ec;
      std::filesystem::remove(*log, ec);
      return std::unexpected(status.error());
    }
    std::wstring_view test_failure;
    if (detail::take_forced_failure(
            ProcessUtilTestUtil::Failure::trace_hook_install)) {
      test_failure = TraceStatus::k_fail_install;
    } else if (detail::take_forced_failure(
                   ProcessUtilTestUtil::Failure::trace_hook_absent)) {
      test_failure = TraceStatus::k_fail_absent;
    } else if (detail::take_forced_failure(ProcessUtilTestUtil::Failure::
                                               trace_hook_absent_in_children)) {
      test_failure = TraceStatus::k_fail_absent_in_children;
    }
    // The hook reports each read in canonical form, so hand it the root in the
    // same form or its under-the-root filter drops everything on a caller
    // whose working directory carries an 8.3 short component.
    const std::wstring root = canonical_directory(working_directory).wstring();
    const std::wstring log_value = log->wstring();
    std::vector<TracingEnvironment::Variable> variables = {
        {TraceStatus::k_log_var, log_value},
        {TraceStatus::k_root_var, root},
        {TraceStatus::k_status_var, status->name()}};
    if (!test_failure.empty()) {
      variables.emplace_back(TraceStatus::k_test_failure_var, test_failure);
    }
    // Any tracing variables this process was itself given, as a traced
    // command would have been, give way to this run's.
    std::wstring environment =
        TracingEnvironment::build(TracingEnvironment::own_entries(), variables);
    return std::unique_ptr<TracingSession>(new TracingSession(
        std::move(*log), std::move(*status),
        StringUtil::to_utf8(hook->wstring()), std::move(environment)));
  }

  ~TracingSession() {
    std::error_code ec;
    std::filesystem::remove(m_log, ec);
  }

  TracingSession(const TracingSession&) = delete;
  TracingSession& operator=(const TracingSession&) = delete;
  TracingSession(TracingSession&&) = delete;
  TracingSession& operator=(TracingSession&&) = delete;

  // The hook DLL to inject, as Detours wants it.
  [[nodiscard]] const std::string& hook() const { return m_hook; }

  // The command's environment block. CreateProcessW may write to it.
  [[nodiscard]] std::wstring& environment() { return m_environment; }

  // Signalled once any hook reports that it failed to record a read.
  [[nodiscard]] HANDLE failed() const { return m_status.failed(); }

  // What the command and everything it started looked at - or why it cannot
  // be known: a hook reported a failure, none reported installing, or the
  // log could not be read. @pre Everything traced has exited.
  [[nodiscard]] std::expected<std::vector<ProcessInput>, std::error_code>
  take_inputs() const {
    if (const std::error_code error = m_status.verdict()) {
      return std::unexpected(error);
    }
    if (detail::take_forced_failure(ProcessUtilTestUtil::Failure::trace_log)) {
      std::error_code ec;
      std::filesystem::remove(m_log, ec);
    }
    return read_trace_log(m_log);
  }
};

// A running command, in a job of its own along with everything it starts.
// terminate() ends the job and waits, through the IoContext, until every
// process in it has exited. Closing the job - when this is destroyed - asks
// the system to kill whatever is left, as a last resort, but does not wait
// for it.
//
// How long terminate() can take is bounded by the processes themselves: it
// waits on each one it can open, which the system kills promptly, and polls
// for any it cannot open only until a short deadline, after which it reports
// that their exit could not be confirmed.
class ChildProcess {
  ScopedHandle m_job;
  ScopedHandle m_process;
  ScopedHandle m_thread;

  ChildProcess(ScopedHandle job, ScopedHandle process, ScopedHandle thread)
      : m_job(std::move(job)),
        m_process(std::move(process)),
        m_thread(std::move(thread)) {}

  // The processes still in the job, opened to be waited on - or why the job
  // could not be asked. Those that have exited already, or cannot be opened,
  // are left out.
  [[nodiscard]] std::expected<std::vector<ScopedHandle>, std::error_code>
  open_processes_left() const {
    constexpr DWORD k_max_ids = 256;
    std::vector<std::byte> buffer(sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) +
                                  k_max_ids * sizeof(ULONG_PTR));
    auto* list =
        reinterpret_cast<JOBOBJECT_BASIC_PROCESS_ID_LIST*>(buffer.data());
    // More than fit are waited on a batch at a time, so a partial list will
    // do.
    if (!QueryInformationJobObject(m_job.get(), JobObjectBasicProcessIdList,
                                   list, static_cast<DWORD>(buffer.size()),
                                   nullptr) &&
        GetLastError() != ERROR_MORE_DATA) {
      return std::unexpected(last_error_code());
    }
    std::vector<ScopedHandle> handles;
    for (DWORD i = 0; i < list->NumberOfProcessIdsInList; ++i) {
      if (const HANDLE handle = OpenProcess(
              SYNCHRONIZE, FALSE, static_cast<DWORD>(list->ProcessIdList[i]));
          handle != nullptr) {
        handles.emplace_back(handle);
      }
    }
    return handles;
  }

  // How many processes are still in the job, or why the job could not say.
  [[nodiscard]] std::expected<DWORD, std::error_code> active_processes() const {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting{};
    if (!QueryInformationJobObject(m_job.get(),
                                   JobObjectBasicAccountingInformation,
                                   &accounting, sizeof(accounting), nullptr)) {
      return std::unexpected(last_error_code());
    }
    return accounting.ActiveProcesses;
  }

 public:
  // How to start a command.
  struct Launch {
    std::wstring& command_line;  // CreateProcessW may write to it
    std::wstring& environment;   // as may it to this
    const std::string& hook;     // the DLL to inject, as Detours wants it
    const std::filesystem::path& working_directory;
    HANDLE standard_output;
    HANDLE standard_error;
    BuildProcessTracker& tracker;  // added to before the command runs
    Path output;                   // what to add the command under
    // Set to the command's record in the tracker as soon as it is added, for
    // the caller to remove.
    std::optional<BuildProcessTracker::Token>& added_as;
  };

  // Starts the command @a spec describes, with the hook it names injected,
  // or says why it could not. A command that cannot be enrolled in a job never
  // runs: without one, what it started could be neither ended nor waited for.
  // Nor does one that cannot be added to the build process tracker.
  static std::expected<std::unique_ptr<ChildProcess>, std::error_code> launch(
      const Launch& spec) {
    // Created before the suspended launch so the command is enrolled before it
    // can start anything.
    std::expected<ScopedHandle, std::error_code> job =
        create_kill_on_close_job();
    if (!job.has_value()) {
      return std::unexpected(job.error());
    }

    // The command reads nothing: given our stdin, one reading it would block
    // on the console for good.
    SECURITY_ATTRIBUTES inheritable = {
        .nLength = sizeof(inheritable),
        .bInheritHandle = TRUE,
    };
    const HANDLE null_device = CreateFileW(
        L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inheritable,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (null_device == INVALID_HANDLE_VALUE) {
      return std::unexpected(last_error_code());
    }
    const ScopedHandle standard_input(null_device);

    // The command inherits its standard handles alone, not every inheritable
    // handle this process has - which includes the pipe of any other command
    // being launched meanwhile, and would hold it open for as long as this
    // one lived.
    std::array<HANDLE, 3> inherited = {
        spec.standard_output, spec.standard_error, standard_input.get()};
    SIZE_T attributes_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributes_size);
    std::vector<std::byte> attributes_buffer(attributes_size);
    auto* const attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
        attributes_buffer.data());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0,
                                           &attributes_size)) {
      return std::unexpected(last_error_code());
    }
    const ScopeGuard delete_attributes(
        [attributes] { DeleteProcThreadAttributeList(attributes); });
    if (!UpdateProcThreadAttribute(
            attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
            inherited.size() * sizeof(HANDLE), nullptr, nullptr)) {
      return std::unexpected(last_error_code());
    }

    STARTUPINFOEXW startup = {
        .StartupInfo =
            {
                .cb = sizeof(startup),
                .dwFlags = STARTF_USESTDHANDLES,
                .hStdInput = standard_input.get(),
                .hStdOutput = spec.standard_output,
                .hStdError = spec.standard_error,
            },
        .lpAttributeList = attributes,
    };

    // Suspended, so the command is enrolled in the job before its code runs.
    // Detours injects into the suspended process and, given CREATE_SUSPENDED,
    // leaves the resume to us. The hook is in place before the command's code
    // runs, and re-injects into anything it starts.
    const DWORD creation_flags = CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT |
                                 CREATE_SUSPENDED |
                                 EXTENDED_STARTUPINFO_PRESENT;
    PROCESS_INFORMATION info{};
    if (!DetourCreateProcessWithDllExW(
            nullptr, spec.command_line.data(), nullptr, nullptr, TRUE,
            creation_flags, spec.environment.data(),
            spec.working_directory.c_str(), &startup.StartupInfo, &info,
            spec.hook.c_str(), nullptr)) {
      return std::unexpected(last_error_code());
    }
    ScopedHandle process(info.hProcess);
    ScopedHandle thread(info.hThread);

    // Any failure leaves the command suspended, so it is ended - promptly -
    // before any of its code has run.
    const auto abandon = [&process](std::error_code error) {
      TerminateProcess(process.get(), 1);
      WaitForSingleObject(process.get(), INFINITE);
      return std::unexpected(error);
    };
    if (!AssignProcessToJobObject(job->get(), process.get())) {
      return abandon(last_error_code());
    }
    // In the job, so the record covers everything the command will
    // start, and still suspended, so the command has done nothing yet.
    const std::expected<BuildProcessTracker::Token, std::error_code> added =
        spec.tracker.add(spec.output, ProcessHandle{.pid = info.dwProcessId,
                                                    .job = job->get()});
    if (!added.has_value()) {
      return abandon(added.error());
    }
    // At once, so the caller removes it whatever happens from here on.
    spec.added_as = *added;
    if (ResumeThread(thread.get()) == static_cast<DWORD>(-1)) {
      return abandon(last_error_code());
    }
    return std::unique_ptr<ChildProcess>(new ChildProcess(
        std::move(*job), std::move(process), std::move(thread)));
  }

  ChildProcess(const ChildProcess&) = delete;
  ChildProcess& operator=(const ChildProcess&) = delete;
  ChildProcess(ChildProcess&&) = delete;
  ChildProcess& operator=(ChildProcess&&) = delete;
  ~ChildProcess() = default;

  // Signalled once the command itself - cmd.exe - has exited.
  [[nodiscard]] HANDLE exited() const { return m_process.get(); }

  // The status the command exited with, or why it could not be read.
  // @pre It has exited.
  [[nodiscard]] std::expected<int, std::error_code> exit_code() const {
    DWORD code = 0;
    if (!GetExitCodeProcess(m_process.get(), &code)) {
      return std::unexpected(last_error_code());
    }
    return static_cast<int>(code);
  }

  // Asks for the command, and everything it started, to be killed.
  void kill() const noexcept { TerminateJobObject(m_job.get(), 1); }

  // Kills the command and everything it started, then waits through @a io
  // until every one of them has exited. Completes with nothing once that is
  // confirmed, or with why it could not be: `std::errc::timed_out` if a
  // process that cannot be opened outlived the deadline, or the error that
  // kept the job from being ended, asked what is left in it, or waited on.
  exec::task<std::error_code> terminate(IoContext& io) {
    const auto wait = [&io](HANDLE handle) {
      return stdexec::write_env(io.async_wait(handle),
                                stdexec::prop{stdexec::get_stop_token,
                                              stdexec::never_stop_token{}}) |
             stdexec::then([]() noexcept { return std::error_code{}; }) |
             stdexec::upon_error(
                 [](std::error_code error) noexcept { return error; });
    };
    if (!TerminateJobObject(m_job.get(), 1)) {
      // Nothing in the tree will exit for us to wait on: end cmd.exe at least,
      // wait for that alone, and report that the rest was not ended.
      const std::error_code error = last_error_code();
      TerminateProcess(m_process.get(), 1);
      co_await wait(m_process.get());
      co_return error;
    }
    // Termination takes effect asynchronously, so wait on whatever is still
    // in the job until nothing is. A process there that cannot be opened -
    // its access denies it - cannot be waited on, so it is polled for, but
    // only until the deadline, so that one that also never exits cannot hold
    // the run forever.
    constexpr auto k_unopenable_deadline = std::chrono::seconds(2);
    const auto deadline =
        std::chrono::steady_clock::now() + k_unopenable_deadline;
    while (true) {
      const std::expected<DWORD, std::error_code> active = active_processes();
      if (!active.has_value()) {
        co_return active.error();
      }
      if (*active == 0) {
        co_return std::error_code{};
      }
      const std::expected<std::vector<ScopedHandle>, std::error_code> left =
          open_processes_left();
      if (!left.has_value()) {
        co_return left.error();
      }
      if (left->empty()) {
        if (std::chrono::steady_clock::now() >= deadline) {
          co_return std::make_error_code(std::errc::timed_out);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      for (const ScopedHandle& handle : *left) {
        if (const std::error_code error = co_await wait(handle.get())) {
          co_return error;
        }
      }
    }
  }
};

// Kills @a child on stop.
struct Kill {
  const ChildProcess* child;

  void operator()() const noexcept { child->kill(); }
};

}  // namespace

exec::task<ProcessUtil::Result> ProcessUtil::run_task(
    IoContext& io,
    std::filesystem::path working_directory,
    std::string command,
    BuildProcessTracker& tracker,
    Path output,
    stdexec::inplace_stop_token stop,
    CaptureOptions options) {
  if (stop.stop_requested()) {
    co_return std::unexpected(
        std::make_error_code(std::errc::operation_canceled));
  }

  std::expected<std::unique_ptr<TracingSession>, std::error_code> tracing =
      TracingSession::prepare(working_directory);
  if (!tracing.has_value()) {
    co_return std::unexpected(tracing.error());
  }

  ScopedHandle read_end(nullptr);
  ScopedHandle write_end(nullptr);
  ScopedHandle error_read_end(nullptr);
  ScopedHandle error_write_end(nullptr);
  if (options.standard_output_file.has_value()) {
    // The command's alone, as its pipe's end would be. Others may read it,
    // or move it away, while it writes.
    SECURITY_ATTRIBUTES inheritable = {
        .nLength = sizeof(inheritable),
        .bInheritHandle = TRUE,
    };
    const HANDLE file =
        CreateFileW(options.standard_output_file->c_str(), GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_DELETE, &inheritable,
                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
      co_return std::unexpected(last_error_code());
    }
    write_end.reset(file);
  } else if (const std::error_code error =
                 make_output_pipe(read_end, write_end)) {
    co_return std::unexpected(error);
  }
  if (const std::error_code error =
          make_output_pipe(error_read_end, error_write_end)) {
    co_return std::unexpected(error);
  }
  OutputReader reader(read_end.get(), options.standard_output);
  OutputReader error_reader(error_read_end.get(), options.standard_error);
  if (!reader.valid() || !error_reader.valid()) {
    co_return std::unexpected(last_error_code());
  }

  const std::expected<std::wstring, std::error_code> wcommand =
      StringUtil::to_wide(command);
  if (!wcommand.has_value()) {
    co_return std::unexpected(wcommand.error());
  }
  // CreateProcessW takes a mutable command line. Without /s, cmd strips the
  // first and last quote of a command that starts with one, so a quoted
  // program followed by a quoted argument loses both; with /s it strips only
  // the extra pair wrapped around the command here.
  std::wstring command_line = L"cmd.exe /s /c \"" + *wcommand + L"\"";

  // The command's record in the tracker, once added. Removed only once the
  // command, and everything it started, has gone - declared before the child
  // so it is removed only after that.
  std::optional<BuildProcessTracker::Token> added_as;
  const ScopeGuard remove_from_tracker([&tracker, &added_as] {
    if (added_as.has_value()) {
      tracker.remove(*added_as);
    }
  });

  // Traced under the working directory, whichever directory beneath it the
  // command runs in.
  const std::filesystem::path run_in =
      options.directory.empty() ? working_directory
                                : working_directory / options.directory;
  std::expected<std::unique_ptr<ChildProcess>, std::error_code> child =
      ChildProcess::launch({.command_line = command_line,
                            .environment = (*tracing)->environment(),
                            .hook = (*tracing)->hook(),
                            .working_directory = run_in,
                            .standard_output = write_end.get(),
                            .standard_error = error_write_end.get(),
                            .tracker = tracker,
                            .output = std::move(output),
                            .added_as = added_as});
  // Close our copy of the command's ends, so only it can write to the pipes
  // and they close once it has gone.
  write_end.reset(nullptr);
  error_write_end.reset(nullptr);
  if (!child.has_value()) {
    co_return std::unexpected(child.error());
  }

  // Collect output until the command exits, or tracing fails - after which
  // it has lost a dependency, so ending it at once keeps it from holding its
  // build slot for however long it would otherwise run. Waiting on the
  // process rather than on the pipe closing is what keeps anything it started
  // that inherited the pipe from wedging us, and reading as it arrives keeps a
  // full pipe from blocking the command.
  std::error_code wait_error;
  {
    const stdexec::inplace_stop_callback<Kill> on_stop(stop,
                                                       Kill{child->get()});
    const auto failed = [&wait_error](std::error_code error) noexcept {
      wait_error = error;
      return -1;
    };
    constexpr int k_output = 0;
    constexpr int k_exited = 1;
    constexpr int k_tracing_failed = 2;
    reader.pump();
    error_reader.pump();
    while (true) {
      auto exited = io.async_wait((*child)->exited()) |
                    stdexec::then([]() noexcept { return k_exited; }) |
                    stdexec::upon_error(failed);
      auto tracing_failed =
          io.async_wait((*tracing)->failed()) |
          stdexec::then([]() noexcept { return k_tracing_failed; }) |
          stdexec::upon_error(failed);
      // A closed reader's event is never signalled again, so it is waited on
      // all the same.
      const int which = co_await exec::when_any(
          io.async_wait(reader.event()) | stdexec::then([]() noexcept {
            return k_output;
          }) | stdexec::upon_error(failed),
          io.async_wait(error_reader.event()) | stdexec::then([]() noexcept {
            return k_output;
          }) | stdexec::upon_error(failed),
          std::move(exited), std::move(tracing_failed));
      if (which != k_output) {
        // Ended, with everything it started, by terminate() below; the
        // verdict then reports why.
        break;
      }
      reader.pump();
      error_reader.pump();
    }
  }
  // Whatever the command wrote just before it exited.
  reader.finish();
  error_reader.finish();

  // Everything the command started has gone too, and so has finished writing
  // to the trace log, once this confirms it.
  const std::error_code terminate_error = co_await (*child)->terminate(io);

  if (wait_error) {
    co_return std::unexpected(wait_error);
  }
  if (stop.stop_requested()) {
    co_return std::unexpected(
        std::make_error_code(std::errc::operation_canceled));
  }
  const std::expected<int, std::error_code> exit_code = (*child)->exit_code();
  if (!exit_code.has_value()) {
    co_return std::unexpected(exit_code.error());
  }
  // Something the command started may still be writing to the trace log.
  if (terminate_error) {
    co_return std::unexpected(terminate_error);
  }
  std::expected<std::vector<ProcessInput>, std::error_code> inputs =
      (*tracing)->take_inputs();
  if (!inputs.has_value()) {
    co_return std::unexpected(inputs.error());
  }
  const std::size_t output_omitted = reader.omitted();
  const std::size_t error_omitted = error_reader.omitted();
  co_return Output{.standard_output = std::move(reader).take(),
                   .standard_error = std::move(error_reader).take(),
                   .inputs = std::move(*inputs),
                   .exit_status = *exit_code,
                   .standard_output_omitted = output_omitted,
                   .standard_error_omitted = error_omitted};
}

}  // namespace makebelieve
