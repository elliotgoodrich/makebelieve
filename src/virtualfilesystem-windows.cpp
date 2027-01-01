// SPDX-License-Identifier: MIT
#include "virtualfilesystem.hpp"

#include "directorytree.hpp"
#include "directorytreeutil.hpp"
#include "filesystemutil.hpp"
#include "iocontext.hpp"
#include "path.hpp"
#include "processinfo.hpp"
#include "scopeguard.hpp"
#include "senderutil.hpp"
#include "tracer.hpp"

#include <exec/task.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <windows.h>

#include <bcrypt.h>  // PNTSTATUS
#include <sddl.h>

// WinFsp requires the Windows and bcrypt types declared above.
#include <winfsp/winfsp.h>

namespace makebelieve {

namespace {

// The process a request came from, as a row's group in the trace. WinFsp
// names the process itself, so there is nothing to resolve.
TraceProcess calling_process(std::uint32_t process) {
  // Only a process the trace has not seen needs a name looked up; the tracer
  // keeps the ones it has been given.
  return {.id = process,
          .name = g_tracer->knows_process(process)
                      ? std::string()
                      : ProcessInfo::name_of(process)};
}

// A nominal capacity to report for the volume. Nothing is ever written here,
// so this only exists to keep tools that divide by it happy.
constexpr UINT64 k_volume_size = UINT64{1} << 30;

// The unit WinFsp's samples use for sector size and allocation rounding.
constexpr UINT16 k_allocation_unit = 4096;

// The longest name this filesystem will hand out, and the bound on the
// over-allocated buffers below that carry one.
constexpr UINT16 k_max_component_length = 255;

// FspFileSystemNotifyBegin blocks concurrent renames, so it fails with
// STATUS_CANT_WAIT while one is in flight. Renames cannot happen on a
// read-only volume, but a retry is still cheaper than dropping the batch.
constexpr ULONG k_notify_timeout_ms = 500;
constexpr int k_notify_attempts = 5;
constexpr std::chrono::milliseconds k_notify_retry_delay{50};

// Full access for everyone, which is not the contradiction it looks like:
// ReadOnlyVolume below is what actually makes the projection read-only, at the
// volume level, and it does so whatever this says. Narrowing this instead
// would only add a second, subtler way for a legitimate read to be refused.
// This is the descriptor WinFsp's own samples use.
constexpr wchar_t k_security_descriptor[] =
    L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;WD)";

// Storage for one variable-length WinFsp record. Both FSP_FSCTL_DIR_INFO and
// FSP_FSCTL_NOTIFY_INFO end in a flexible array member holding a name, so they
// have to be over-allocated - and C++, unlike C, refuses to declare an object
// of such a type at all. Reserving the bytes and laying the record over them
// is how WinFsp's own C++ sample gets around that.
template <typename Record, std::size_t NameChars>
class RecordBuffer {
  static constexpr std::size_t k_size =
      sizeof(Record) + (NameChars * sizeof(WCHAR));

  alignas(Record) std::array<unsigned char, k_size> m_storage{};

 public:
  // The name is written through here, so the caller needs the room it has.
  static constexpr std::size_t max_name_chars = NameChars;

  [[nodiscard]] Record* get() {
    return reinterpret_cast<Record*>(m_storage.data());
  }
};

// sizeof() is the offset of the trailing name in both records - the flexible
// array member adds nothing to the size - which is what makes it the right
// base for the Size field each one carries.
static_assert(sizeof(FSP_FSCTL_DIR_INFO) ==
              FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf));
static_assert(sizeof(FSP_FSCTL_NOTIFY_INFO) ==
              FIELD_OFFSET(FSP_FSCTL_NOTIFY_INFO, FileNameBuf));

using DirEntryBuffer = RecordBuffer<FSP_FSCTL_DIR_INFO, k_max_component_length>;
using NotifyBuffer = RecordBuffer<FSP_FSCTL_NOTIFY_INFO, MAX_PATH>;

[[noreturn]] void throw_status(NTSTATUS status, const char* what) {
  // The tree, the standard library and every caller above us deal in Win32
  // codes, so an NTSTATUS is translated here rather than leaking outwards.
  throw std::system_error(static_cast<int>(FspWin32FromNtStatus(status)),
                          std::system_category(), what);
}

// WinFsp names paths from the volume root with backslashes and a leading
// separator, which is how the root itself arrives as "\". A DirectoryTree
// wants them relative to its own root, with the root as the empty path.
PathString to_tree_path(PWSTR name) {
  std::wstring_view view(name);
  if (!view.empty() && view.front() == L'\\') {
    view.remove_prefix(1);
  }
  return PathString(view);
}

// MSVC's file_clock already counts 100ns ticks from the Windows epoch, which
// is precisely what every timestamp in FSP_FSCTL_FILE_INFO wants.
UINT64 to_filetime(std::chrono::file_clock::time_point time) {
  return static_cast<UINT64>(time.time_since_epoch().count());
}

// The attributes a tree entry is projected with. No FILE_ATTRIBUTE_READONLY on
// a directory, unlike a file: on a directory that flag does not mean "cannot
// be modified" - Windows uses it to mark customised folders.
UINT32 to_attributes(const EntryInfo& status) {
  return std::holds_alternative<FileInfo>(status) ? FILE_ATTRIBUTE_READONLY
                                                  : FILE_ATTRIBUTE_DIRECTORY;
}

// Describes a tree entry to WinFsp.
FSP_FSCTL_FILE_INFO make_file_info(const EntryInfo& status) {
  const auto* file = std::get_if<FileInfo>(&status);
  const UINT64 size = file != nullptr ? file->size : 0;
  const UINT64 time = to_filetime(
      file != nullptr ? file->mtime : std::get<DirectoryInfo>(status).mtime);
  return {
      .FileAttributes = to_attributes(status),
      .AllocationSize = (size + k_allocation_unit - 1) / k_allocation_unit *
                        k_allocation_unit,
      .FileSize = size,
      .CreationTime = time,
      .LastAccessTime = time,
      .LastWriteTime = time,
      .ChangeTime = time,
  };
}

// The NTSTATUS each portable error condition surfaces as. Windows has no
// errno-to-NTSTATUS translation of its own, so this is the one place that
// spells it out.
constexpr auto k_errc_statuses = std::to_array<std::pair<std::errc, NTSTATUS>>({
    {std::errc::no_such_file_or_directory, STATUS_OBJECT_NAME_NOT_FOUND},
    {std::errc::permission_denied, STATUS_ACCESS_DENIED},
    {std::errc::operation_not_permitted, STATUS_ACCESS_DENIED},
    {std::errc::is_a_directory, STATUS_FILE_IS_A_DIRECTORY},
    {std::errc::not_a_directory, STATUS_NOT_A_DIRECTORY},
    {std::errc::invalid_argument, STATUS_INVALID_PARAMETER},
    {std::errc::file_exists, STATUS_OBJECT_NAME_COLLISION},
    {std::errc::directory_not_empty, STATUS_DIRECTORY_NOT_EMPTY},
    {std::errc::filename_too_long, STATUS_NAME_TOO_LONG},
    {std::errc::not_enough_memory, STATUS_INSUFFICIENT_RESOURCES},
    {std::errc::no_space_on_device, STATUS_DISK_FULL},
    {std::errc::read_only_file_system, STATUS_MEDIA_WRITE_PROTECTED},
    {std::errc::device_or_resource_busy, STATUS_DEVICE_BUSY},
    {std::errc::too_many_files_open, STATUS_TOO_MANY_OPENED_FILES},
    {std::errc::operation_canceled, STATUS_CANCELLED},
    // An open that would wait on a cycle of builds.
    {std::errc::resource_deadlock_would_occur, STATUS_POSSIBLE_DEADLOCK},
    {std::errc::resource_unavailable_try_again, STATUS_INSUFFICIENT_RESOURCES},
    {std::errc::timed_out, STATUS_IO_TIMEOUT},
    {std::errc::io_error, STATUS_IO_DEVICE_ERROR},
    {std::errc::function_not_supported, STATUS_NOT_SUPPORTED},
    {std::errc::not_supported, STATUS_NOT_SUPPORTED},
    {std::errc::operation_not_supported, STATUS_NOT_SUPPORTED},
});

// Translates a tree error into the NTSTATUS WinFsp expects. The two
// DirectoryTree implementations report from different categories -
// RealDirectoryTree hands back Win32 codes, the in-memory trees hand back
// std::errc - so each is translated on its own terms rather than feeding a
// POSIX errno to a function that expects a Win32 error. Anything else is
// matched by the portable condition it is equivalent to, and a category with
// none - a command's exit status, say - reads as an I/O error.
NTSTATUS to_ntstatus(const std::error_code& error) {
  if (error.category() == std::system_category()) {
    return FspNtStatusFromWin32(static_cast<DWORD>(error.value()));
  }
  for (const auto& [condition, status] : k_errc_statuses) {
    if (error == condition) {
      return status;
    }
  }
  return STATUS_IO_DEVICE_ERROR;
}

// The NTSTATUS @a error surfaces as.
NTSTATUS to_ntstatus(const std::exception_ptr& error) noexcept {
  try {
    std::rethrow_exception(error);
  } catch (const std::bad_alloc&) {
    return STATUS_INSUFFICIENT_RESOURCES;
  } catch (const std::system_error& e) {
    return to_ntstatus(e.code());
  } catch (...) {
    return STATUS_IO_DEVICE_ERROR;
  }
}

// An absolute mountpoint with no trailing separator. `mnt\` names the same
// directory as `mnt`, but its parent_path() is `mnt` itself - which would have
// create_mountpoint make the very directory WinFsp needs to create - and WinFsp
// crashes when handed a mount point spelled with the separator.
std::filesystem::path normalize_mountpoint(
    const std::filesystem::path& mountpoint) {
  std::filesystem::path result =
      std::filesystem::absolute(mountpoint).lexically_normal();
  while (!result.has_filename() && result.has_relative_path()) {
    result = result.parent_path();
  }
  return result;
}

// Readies `mountpoint` for WinFsp, which creates the mount directory itself -
// as a reparse point into the volume - and removes it again on unmount. So
// unlike a provider that virtualizes an existing directory, this refuses a
// path that is already there and only makes sure the parent exists for WinFsp
// to create into.
//
// The path itself is looked at, never through: a live mount there would answer
// for whatever is behind it, if it answers at all.
void create_mountpoint(const std::filesystem::path& mountpoint) {
  std::error_code error;
  const std::filesystem::file_type type =
      std::filesystem::symlink_status(mountpoint, error).type();
  if (type == std::filesystem::file_type::junction) {
    // What a WinFsp mount is on disk: a junction into its volume. Not
    // necessarily another makebelieve's, but nothing else is as likely.
    // The errors below append what their code says, and the path.
    throw std::filesystem::filesystem_error(
        "the mountpoint is already a mount point, most likely another "
        "makebelieve serving it; stop that one with `makebelieve unmount <the "
        "directory holding it>` and try again",
        mountpoint, std::make_error_code(std::errc::file_exists));
  }
  if (type != std::filesystem::file_type::not_found && error) {
    throw std::filesystem::filesystem_error("cannot use the mountpoint",
                                            mountpoint, error);
  }
  if (type != std::filesystem::file_type::not_found) {
    throw std::filesystem::filesystem_error(
        "the mountpoint already exists; makebelieve creates it itself and "
        "removes it on unmount, so delete it if nothing in it is needed and "
        "try again",
        mountpoint, std::make_error_code(std::errc::file_exists));
  }

  const std::filesystem::path parent = mountpoint.parent_path();
  if (parent.empty()) {
    return;
  }
  std::filesystem::create_directories(parent, error);
  if (error) {
    throw std::filesystem::filesystem_error(
        "cannot create the directory to hold the mountpoint", parent, error);
  }
}

// The single security descriptor every entry in this filesystem reports.
struct LocalFreeDeleter {
  void operator()(void* memory) const { LocalFree(memory); }
};
using SecurityDescriptor = std::unique_ptr<void, LocalFreeDeleter>;

SecurityDescriptor make_security_descriptor() {
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          k_security_descriptor, SDDL_REVISION_1, &descriptor, nullptr)) {
    throw std::system_error(
        static_cast<int>(GetLastError()), std::system_category(),
        "ConvertStringSecurityDescriptorToSecurityDescriptorW failed");
  }
  return SecurityDescriptor(descriptor);
}

}  // namespace

// WinFsp provider over a DirectoryTree.
//
// WinFsp dispatches operations on its own pool threads, concurrently, so every
// member here is either immutable after construction or guarded. The tree's
// own const-means-thread-safe contract is what makes querying it from those
// threads sound.
class VirtualFileSystem::Impl {
 public:
  // Only claims the mountpoint, so that the destructor tears down exactly what
  // a mount() that throws got started.
  //
  // Absolute, because WinFsp holds the mount point for as long as the
  // filesystem lives, by which time the process's working directory may have
  // moved on from whatever made a relative path meaningful.
  Impl(const DirectoryTree& tree,
       const std::filesystem::path& mountpoint,
       exec::static_thread_pool::scheduler scheduler)
      : m_tree(tree),
        m_mountpoint(normalize_mountpoint(mountpoint)),
        m_root(m_mountpoint.wstring()),
        m_scheduler(scheduler) {
    create_mountpoint(m_mountpoint);
  }

  void mount() {
    // WinFsp's DLL lives in its own install directory rather than anywhere the
    // loader searches, so the import library is delay-loaded and this is what
    // resolves it. It has to run before any other WinFsp call, and it is what
    // turns "WinFsp is not installed" into a diagnosable error rather than a
    // loader failure before main().
    if (const NTSTATUS status = FspLoad(nullptr); !NT_SUCCESS(status)) {
      // The error appends what the status says.
      throw std::system_error(
          static_cast<int>(FspWin32FromNtStatus(status)),
          std::system_category(),
          std::format("cannot serve [{}] as WinFsp, which makebelieve mounts "
                      "through, is not installed or failed to load; install "
                      "it from https://winfsp.dev/rel/ (or `winget install "
                      "WinFsp.WinFsp`) and try again",
                      FileSystemUtil::path_to_utf8(m_mountpoint)));
    }

    const UINT64 created = to_filetime(std::chrono::file_clock::now());
    const FSP_FSCTL_VOLUME_PARAMS params = {
        .SectorSize = k_allocation_unit,
        .SectorsPerAllocationUnit = 1,
        .MaxComponentLength = k_max_component_length,
        .VolumeCreationTime = created,
        .VolumeSerialNumber = static_cast<UINT32>(created >> 16U),
        // No metadata caching at all: every stat and every read reaches the
        // tree, which is what lets a lazily built output be correct the moment
        // it is asked for rather than whenever an invalidation catches up.
        .FileInfoTimeout = 0,
        // Case-sensitive, because the tree is: a lookup reaches it with the
        // case the caller typed and it matches exactly. Declaring otherwise
        // has Windows promise case-insensitive lookups the tree cannot keep,
        // and also changes what FspFileSystemNotify expects names to look like
        // - a case-insensitive volume that does not normalize names must
        // announce them upper-cased, and anything else below the root is
        // silently dropped.
        .CaseSensitiveSearch = 1,
        .CasePreservedNames = 1,
        .UnicodeOnDisk = 1,
        .PersistentAcls = 0,
        // The whole projection is read-only; this is what enforces it, so no
        // operation below has to check.
        .ReadOnlyVolume = 1,
        // Every Cleanup reaches user mode, not only those for modified files:
        // the last handle closing is what releases notifications held back
        // for an open file (see cleanup()).
        .PostCleanupWhenModifiedOnly = 0,
        // Drop a file's cached pages when its last handle closes. Otherwise
        // the pages of a version that has since changed stay until the
        // notifier announces the change, which it does on its own thread, and
        // an open that gets in first maps them - keeping them for as long as
        // that view is mapped. Cleanup comes before CloseHandle returns, so a
        // mapping that has gone is gone before the next open. Pages a view
        // still maps cannot be dropped, which is the case COMPAT.md describes.
        .FlushAndPurgeOnCleanup = 1,
        // The context open() hands back is one OpenFile per handle, not one
        // per file. By default WinFsp assumes the latter - every open of a
        // name must return the same pointer while any handle to it is live -
        // and it keeps just one of them per file, closing that one pointer
        // once per handle. Handing it a fresh OpenFile each time then
        // double-frees whenever two handles to one file overlap. This flag
        // makes the context per-handle, which is what OpenFile, its directory
        // buffer and m_open_counts assume.
        .UmFileContextIsUserContext2 = 1,
        .FileSystemName = L"makebelieve",
    };

    // FspFileSystemCreate requires a mutable pointer to the device name.
    auto device = std::to_array(L"" FSP_FSCTL_DISK_DEVICE_NAME);
    if (const NTSTATUS status = FspFileSystemCreate(
            device.data(), &params, &interface_table(), &m_filesystem);
        !NT_SUCCESS(status)) {
      throw_status(status, "FspFileSystemCreate failed");
    }
    m_filesystem->UserContext = this;
    // The high-level Open callback cannot pend. The operation layer can:
    // run WinFsp's access checks and handle setup first, then defer its reply.
    FspFileSystemSetOperation(m_filesystem, FspFsctlTransactCreateKind,
                              &Impl::dispatch_open);
    // Nor can GetFileInfo, which the tree may have to wait to answer.
    FspFileSystemSetOperation(m_filesystem,
                              FspFsctlTransactQueryInformationKind,
                              &Impl::dispatch_query_information);

    if (const NTSTATUS status =
            FspFileSystemSetMountPoint(m_filesystem, m_root.data());
        !NT_SUCCESS(status)) {
      throw_status(status,
                   std::format("cannot mount WinFsp at [{}]",
                               FileSystemUtil::path_to_utf8(m_mountpoint))
                       .c_str());
    }
    m_mounted = true;

    // Dispatchers only accept requests; file coroutines defer their replies.
    if (const NTSTATUS status = FspFileSystemStartDispatcher(m_filesystem, 2);
        !NT_SUCCESS(status)) {
      throw_status(status, "FspFileSystemStartDispatcher failed");
    }
    m_dispatching = true;
    // The subscription is taken last so no notification can arrive before
    // there is a filesystem to announce it through.
    m_subscription.emplace(m_tree.subscribe_to_changes(
        [this](const DirectoryTreeDiff& diff) { on_tree_changed(diff); }));
  }

  ~Impl() {
    // Unsubscribe first: a notification landing after the dispatcher stops
    // would call into a torn-down filesystem.
    m_subscription.reset();

    // Then stop the notifier and wait out a pass under way, which sees
    // m_stopping and ends after the batch it is on. It issues
    // FspFileSystemNotify against m_filesystem, so it has to be gone before
    // that object is deleted.
    {
      const std::lock_guard lock(m_mutex);
      m_stopping = true;
    }
    stdexec::sync_wait(m_notifications.join());

    if (m_filesystem != nullptr) {
      if (m_dispatching) {
        m_request_stop.request_stop();
        FspFileSystemStopDispatcher(m_filesystem);
      }
      if (m_mounted) {
        // Takes the mount directory with it. Done before the delete below so
        // that reaching the end of this destructor really does mean the mount
        // is gone, which is what this class promises.
        FspFileSystemRemoveMountPoint(m_filesystem);
      }
      stdexec::sync_wait(m_requests.join());
      FspFileSystemDelete(m_filesystem);
    }

    // WinFsp normally takes the directory away with the mount, so this only
    // catches the case where it did not. Before WinFsp has had the path nothing
    // here created it, and whatever is there is not ours to remove.
    if (m_mounted) {
      std::error_code ignored;
      std::filesystem::remove(m_mountpoint, ignored);
    }
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

 private:
  using Changes = std::unordered_map<Path, bool>;
  using Listing = std::expected<std::vector<TreeEntry>, std::error_code>;

  // What Open hands back to WinFsp and every later operation on that handle
  // hands us - one per handle, see UmFileContextIsUserContext2.
  struct OpenFile {
    Path key;

    // Who opened it, which a listing or a query through it is put down to: they
    // come with no process of their own.
    OpenContext requester;

    // How it was asked to be opened, which the tree's answer is checked
    // against once it comes.
    UINT32 create_options = 0;

    // Set once an open to read the file completes, and what its reads - and
    // the paging reads of a mapping or running program made through it - are
    // served from, however the file changes after.
    std::shared_ptr<const OpenedFile> file;

    // Whether this handle is still counted in m_open_counts. Cleared by
    // whichever of cleanup() and close() gets there first.
    bool counted = false;

    // The listing taken when a directory was opened to be listed, for the
    // first ReadDirectory to fill its buffer from.
    std::optional<Listing> listing;

    // WinFsp's directory buffer: filled on the first ReadDirectory for this
    // handle, then read back from in sorted, resumable order.
    PVOID directory_buffer = nullptr;
  };

  // Bridges an FSP_FILE_SYSTEM_INTERFACE C callback to a member function,
  // recovering the instance from FSP_FILE_SYSTEM::UserContext.
  template <auto MemFn>
  struct Bridge;

  template <typename... Args, NTSTATUS (Impl::*MemFn)(Args...)>
  struct Bridge<MemFn> {
    static NTSTATUS call(FSP_FILE_SYSTEM* filesystem, Args... args) {
      try {
        auto* self = static_cast<Impl*>(filesystem->UserContext);
        return (self->*MemFn)(args...);
      } catch (...) {
        return to_ntstatus(std::current_exception());
      }
    }
  };

  template <typename... Args, VOID (Impl::*MemFn)(Args...)>
  struct Bridge<MemFn> {
    static VOID call(FSP_FILE_SYSTEM* filesystem, Args... args) {
      try {
        auto* self = static_cast<Impl*>(filesystem->UserContext);
        (self->*MemFn)(args...);
      } catch (...) {  // NOLINT(bugprone-empty-catch)
        // Cleanup and Close are the void operations, and neither has
        // anywhere to report a failure to.
      }
    }
  };

  template <auto MemFn>
  static constexpr auto trampoline = Bridge<MemFn>::call;

  // The operations this filesystem implements. Everything left out is
  // unsupported, which for a read-only projection is most of the interface.
  // FspFileSystemCreate keeps the pointer rather than copying, so this outlives
  // every filesystem built from it.
  static const FSP_FILE_SYSTEM_INTERFACE& interface_table() {
    static const FSP_FILE_SYSTEM_INTERFACE table = {
        .GetVolumeInfo = trampoline<&Impl::get_volume_info>,
        .GetSecurityByName = trampoline<&Impl::get_security_by_name>,
        .Create = trampoline<&Impl::create>,
        .Open = trampoline<&Impl::open>,
        .Overwrite = trampoline<&Impl::overwrite>,
        .Cleanup = trampoline<&Impl::cleanup>,
        .Close = trampoline<&Impl::close>,
        .Read = trampoline<&Impl::read>,
        .CanDelete = trampoline<&Impl::can_delete>,
        .ReadDirectory = trampoline<&Impl::read_directory>,
    };
    return table;
  }

  NTSTATUS get_volume_info(FSP_FSCTL_VOLUME_INFO* info) {
    *info = {
        .TotalSize = k_volume_size,
        .FreeSize = 0,  // nothing can ever be written here
        // In bytes, and without the terminator the literal carries.
        .VolumeLabelLength = sizeof(L"makebelieve") - sizeof(WCHAR),
        .VolumeLabel = L"makebelieve",
    };
    return STATUS_SUCCESS;
  }

  // Answers "who may touch this path" without opening anything. WinFsp
  // calls this while resolving a path, so it runs for every component on the
  // way to a file as well as for the file itself.
  //
  // It cannot wait, and the tree may have to, so it does not ask: every entry
  // has the same descriptor, so all that would tell is whether the path is
  // there and what it is, and dispatch_open() finds that out instead. Until
  // then the path is taken to be what assumed_attributes() says, which is
  // read-only either way, as the volume is, so whatever access is granted for
  // it is no more than it could be granted for what is really there.
  NTSTATUS get_security_by_name(PWSTR name,
                                PUINT32 attributes,
                                PSECURITY_DESCRIPTOR descriptor,
                                SIZE_T* descriptor_size) {
    if (attributes != nullptr) {
      *attributes = assumed_attributes(name);
    }
    if (descriptor_size != nullptr) {
      const SIZE_T size = GetSecurityDescriptorLength(m_security.get());
      const SIZE_T room = std::exchange(*descriptor_size, size);
      if (size > room) {
        return STATUS_BUFFER_OVERFLOW;  // come back with a buffer this big
      }
      if (descriptor != nullptr) {
        std::memcpy(descriptor, m_security.get(), size);
      }
    }
    return STATUS_SUCCESS;
  }

  // The attributes @a name is taken to have during the create being
  // dispatched, until the tree says (see get_security_by_name()): a directory
  // if it is not what the create opens - one on the way to it, which a caller
  // lacking the traverse privilege has checked, or the parent an
  // open-target-directory create opens - or the create asks for a directory,
  // and otherwise a file.
  static UINT32 assumed_attributes(PWSTR name) {
    constexpr UINT32 k_directory =
        FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY;
    const FSP_FSCTL_TRANSACT_REQ* request =
        FspFileSystemGetOperationContext()->Request;
    if (request == nullptr || request->Kind != FspFsctlTransactCreateKind) {
      return FILE_ATTRIBUTE_READONLY;
    }
    // The size of the whole name a create opens, terminator included, which
    // WinFsp cuts short in place to check the directories on the way to it.
    const std::size_t size =
        (std::wstring_view(name).size() + 1) * sizeof(WCHAR);
    if (size != request->FileName.Size ||
        request->Req.Create.OpenTargetDirectory != 0 ||
        (request->Req.Create.CreateOptions & FILE_DIRECTORY_FILE) != 0) {
      return k_directory;
    }
    return FILE_ATTRIBUTE_READONLY;
  }

  // Nothing here can be created or truncated, and ReadOnlyVolume means the FSD
  // turns such a request away before it ever reaches user mode. These two exist
  // anyway because WinFsp treats Create, Open and Overwrite as one block and
  // refuses to dispatch a create request at all - a plain FILE_OPEN of an
  // existing file included - unless all three are wired. Leaving either out
  // fails every open with STATUS_INVALID_DEVICE_REQUEST.
  NTSTATUS create(PWSTR,
                  UINT32,
                  UINT32,
                  UINT32,
                  PSECURITY_DESCRIPTOR,
                  UINT64,
                  PVOID*,
                  FSP_FSCTL_FILE_INFO*) {
    return STATUS_MEDIA_WRITE_PROTECTED;
  }

  NTSTATUS overwrite(PVOID, UINT32, BOOLEAN, UINT64, FSP_FSCTL_FILE_INFO*) {
    return STATUS_MEDIA_WRITE_PROTECTED;
  }

  // Makes a handle, on a path the tree has yet to be asked about:
  // dispatch_open() does that next, holding the response until it has an
  // answer, as this callback cannot.
  NTSTATUS open(PWSTR name,
                UINT32 create_options,
                UINT32 /*granted_access*/,
                PVOID* file_context,
                FSP_FSCTL_FILE_INFO* file_info) {
    // Who made the request, for the tree to tell what it depends on. Only
    // Create, Open and Rename say.
    const OpenContext requester{.requester_pid =
                                    FspFileSystemOperationProcessId()};
    const std::optional<Path> key =
        m_tree.lookup({}, to_tree_path(name), requester);
    if (!key) {
      return STATUS_OBJECT_NAME_NOT_FOUND;
    }
    *file_info = {.FileAttributes = assumed_attributes(name)};
    *file_context = new OpenFile{
        .key = *key, .requester = requester, .create_options = create_options};
    return STATUS_SUCCESS;
  }

  // The one reply to a request, sent once the last owner of this has gone if
  // not before. One sent while the request is still being dispatched is left
  // for the dispatcher, which replies as it asks for its next request.
  class Response {
    enum class State : std::uint8_t { dispatching, sent, dispatched };

    Impl& m_owner;
    // Only the response itself: nothing replied to here carries anything after
    // it.
    RecordBuffer<FSP_FSCTL_TRANSACT_RSP, 0> m_storage;
    std::atomic<State> m_state = State::dispatching;
    bool m_replied = false;

   public:
    // The handle this replies to the open of, closed if that fails.
    OpenFile* opening = nullptr;

    Response(Impl& owner, const FSP_FSCTL_TRANSACT_RSP& response)
        : m_owner(owner) {
      const auto size =
          std::min<std::size_t>(response.Size, sizeof(FSP_FSCTL_TRANSACT_RSP));
      std::memcpy(m_storage.get(), &response, size);
      m_storage.get()->Size = static_cast<UINT16>(size);
    }
    Response(const Response&) = delete;
    Response& operator=(const Response&) = delete;
    Response(Response&&) = delete;
    Response& operator=(Response&&) = delete;
    ~Response() { send(STATUS_CANCELLED); }

    FSP_FSCTL_TRANSACT_RSP* operator->() { return m_storage.get(); }

    // Replies with @a status, unless this already has.
    void send(NTSTATUS status) noexcept {
      if (std::exchange(m_replied, true)) {
        return;
      }
      if (opening != nullptr && !NT_SUCCESS(status)) {
        m_owner.close(opening);
      }
      m_storage.get()->IoStatus.Status = status;
      if (m_state.exchange(State::sent) == State::dispatched) {
        FspFileSystemSendResponse(m_owner.m_filesystem, m_storage.get());
      }
    }

    // Ends the dispatch of the request, returning what the dispatcher should:
    // the status sent, having filled in @a response, or STATUS_PENDING if it is
    // to be sent later.
    NTSTATUS end_dispatch(FSP_FSCTL_TRANSACT_RSP& response) noexcept {
      if (m_state.exchange(State::dispatched) != State::sent) {
        return STATUS_PENDING;
      }
      std::memcpy(&response, m_storage.get(), m_storage.get()->Size);
      return response.IoStatus.Status;
    }
  };
  using ResponsePtr = std::shared_ptr<Response>;

  // Calls @a answer with the value @a sender completes with, or sends
  // @a response the error: at once, on this thread, if it completes as it
  // starts, and otherwise from a file I/O thread, holding none while it waits.
  // Whatever stops @a answer being called leaves @a response to its other
  // owners.
  template <std::move_constructible T,
            std::invocable<std::expected<T, std::error_code>> Answer>
  void answer_with(ResponsePtr response, FileSender<T> sender, Answer answer) {
    SenderUtil::start_eagerly(
        std::move(sender), m_request_stop.get_token(),
        m_file_io.get_scheduler(), m_requests.get_token(),
        [response = std::move(response), answer = std::move(answer)](
            FileOutcome<T> outcome, bool /*at_once*/) mutable noexcept {
          if (!outcome) {
            return;  // Response's destructor replies that it was cancelled
          }
          try {
            answer(*std::move(outcome));
          } catch (...) {
            response->send(to_ntstatus(std::current_exception()));
          }
        });
  }

  // Sends @a response the status @a task returns, run on a file I/O thread.
  void reply_from_task(const ResponsePtr& response, exec::task<NTSTATUS> task) {
    stdexec::spawn(
        stdexec::starts_on(m_file_io.get_scheduler(), std::move(task)) |
            stdexec::then([response](NTSTATUS status) noexcept {
              response->send(status);
            }) |
            stdexec::upon_error([response](std::exception_ptr error) noexcept {
              response->send(to_ntstatus(error));
            }),
        m_requests.get_token());
  }

  // Dispatches a request by calling @a start with what replies to it, which it
  // may do at once or later, holding no dispatcher thread meanwhile.
  template <std::invocable<const ResponsePtr&> Start>
  NTSTATUS dispatch(FSP_FSCTL_TRANSACT_RSP& response, Start start) {
    const auto reply = std::make_shared<Response>(*this, response);
    try {
      start(reply);
    } catch (...) {
      reply->send(to_ntstatus(std::current_exception()));
    }
    return reply->end_dispatch(response);
  }

  // Finishes a create once WinFsp has checked access and made the handle: asks
  // the tree what is there, then opens a file to be read or lists a directory
  // to be listed.
  static NTSTATUS dispatch_open(FSP_FILE_SYSTEM* fs,
                                FSP_FSCTL_TRANSACT_REQ* request,
                                FSP_FSCTL_TRANSACT_RSP* response) noexcept {
    const NTSTATUS status = FspFileSystemOpCreate(fs, request, response);
    if (status != STATUS_SUCCESS) {
      return status;
    }
    auto* self = static_cast<Impl*>(fs->UserContext);
    auto* handle =
        reinterpret_cast<OpenFile*>(response->Rsp.Create.Opened.UserContext2);
    try {
      return self->dispatch(*response, [&](const ResponsePtr& reply) {
        reply->opening = handle;
        // A stat is an open for attributes alone, which reaches the tree no
        // further than this, so a build depends on what it finds here.
        self->answer_with(
            reply, self->m_tree.status(handle->key, handle->requester),
            [self, reply,
             handle](const std::expected<EntryInfo, std::error_code>& found) {
              if (found) {
                self->open_as(reply, *handle, *found);
              } else {
                reply->send(to_ntstatus(found.error()));
              }
            });
      });
    } catch (...) {  // before anything owned the handle
      self->close(handle);
      return STATUS_INSUFFICIENT_RESOURCES;
    }
  }

  // Opens @a handle as what @a status says it is, if its create options let
  // it be opened as that.
  void open_as(const ResponsePtr& response,
               OpenFile& handle,
               const EntryInfo& status) {
    const bool is_directory = std::holds_alternative<DirectoryInfo>(status);
    if (is_directory &&
        (handle.create_options & FILE_NON_DIRECTORY_FILE) != 0) {
      response->send(STATUS_FILE_IS_A_DIRECTORY);
      return;
    }
    if (!is_directory && (handle.create_options & FILE_DIRECTORY_FILE) != 0) {
      response->send(STATUS_NOT_A_DIRECTORY);
      return;
    }
    if (!is_directory) {
      const std::lock_guard lock(m_mutex);
      ++m_open_counts[handle.key];
      handle.counted = true;
    }

    auto& opened = (*response)->Rsp.Create.Opened;
    opened.FileInfo = make_file_info(status);
    // To be read - or run, which reads it too - or, for a directory, to be
    // listed, as FILE_LIST_DIRECTORY is FILE_READ_DATA.
    if ((opened.GrantedAccess & (FILE_READ_DATA | FILE_EXECUTE)) == 0) {
      response->send(STATUS_SUCCESS);
    } else if (!is_directory) {
      reply_from_task(response, read_open(response, handle));
    } else {
      // Listed here rather than by its first ReadDirectory, as WinFsp holds a
      // directory while one of those is pending, so every other open of it
      // would wait too - one by whatever the listing waits for included. An
      // open waiting here holds nothing.
      answer_with(response, m_tree.ls(handle.key, handle.requester),
                  [response, &handle](Listing listing) {
                    // An error is what the listing comes to, not the open.
                    handle.listing = std::move(listing);
                    response->send(STATUS_SUCCESS);
                  });
    }
  }

  // Opens the file of @a handle to be read, once the tree has. @a response owns
  // the handle until it is sent, which is after this.
  exec::task<NTSTATUS> read_open(ResponsePtr response, OpenFile& handle) {
    TraceAsyncScope trace;
    OpenContext context = handle.requester;
    if (g_tracer) {
      trace.open(m_reader_lanes, calling_process(context.requester_pid),
                 handle.key);
      context.trace_lane = trace.lane();
    }
    std::expected<std::shared_ptr<const OpenedFile>, std::error_code> file =
        co_await stdexec::write_env(
            m_tree.open(handle.key, context),
            stdexec::prop{stdexec::get_stop_token, m_request_stop.get_token()});
    if (!file) {
      co_return to_ntstatus(file.error());
    }
    const std::expected<FileInfo, std::error_code> attrs = (*file)->stat();
    if (!attrs) {
      co_return to_ntstatus(attrs.error());
    }
    (*response)->Rsp.Create.Opened.FileInfo = make_file_info(*attrs);
    handle.file = *std::move(file);
    co_return STATUS_SUCCESS;
  }

  // Answers a query for a handle's attributes: those of the file it opened, so
  // that replacing its path cannot redirect it, and otherwise of what the tree
  // says is at its path for whoever opened it. FileInfoTimeout is 0, so Windows
  // asks again each time.
  static NTSTATUS dispatch_query_information(
      FSP_FILE_SYSTEM* fs,
      FSP_FSCTL_TRANSACT_REQ* request,
      FSP_FSCTL_TRANSACT_RSP* response) noexcept {
    auto* self = static_cast<Impl*>(fs->UserContext);
    // A handle's context, as UmFileContextIsUserContext2 has it.
    const auto& handle = *reinterpret_cast<const OpenFile*>(
        request->Req.QueryInformation.UserContext2);
    try {
      return self->dispatch(*response, [&](const ResponsePtr& reply) {
        const auto answer =
            [reply](const std::expected<EntryInfo, std::error_code>& found) {
              if (found) {
                (*reply)->Rsp.QueryInformation.FileInfo =
                    make_file_info(*found);
              }
              reply->send(found ? STATUS_SUCCESS : to_ntstatus(found.error()));
            };
        if (handle.file) {
          answer(handle.file->stat());
        } else {
          self->answer_with(
              reply, self->m_tree.status(handle.key, handle.requester), answer);
        }
      });
    } catch (...) {
      return STATUS_INSUFFICIENT_RESOURCES;
    }
  }

  // The handle is gone from the process that held it. The file itself can
  // outlive this - a memory mapping keeps it referenced, and Close only comes
  // once the mapping goes too - so this, not close(), is where the handle
  // stops counting as open.
  VOID cleanup(PVOID file_context, PWSTR /*name*/, ULONG /*flags*/) {
    uncount(*static_cast<OpenFile*>(file_context));
  }

  // Normally leaves the count alone, since cleanup() already dropped it; it
  // still covers a handle WinFsp closes without cleaning it up first.
  VOID close(PVOID file_context) {
    const std::unique_ptr<OpenFile> handle(
        static_cast<OpenFile*>(file_context));
    FspFileSystemDeleteDirectoryBuffer(&handle->directory_buffer);
    uncount(*handle);
  }

  // Nothing can be deleted. ReadOnlyVolume refuses writes and a file's
  // read-only attribute refuses its deletion, but neither covers deleting a
  // directory: without this, that reports success and does nothing.
  NTSTATUS can_delete(PVOID /*file_context*/, PWSTR /*name*/) {
    return STATUS_MEDIA_WRITE_PROTECTED;
  }

  // Drops @a handle from m_open_counts, once, and announces any change held
  // back for its file if it was the last handle on it.
  void uncount(OpenFile& handle) {
    const std::lock_guard lock(m_mutex);
    if (!std::exchange(handle.counted, false)) {
      return;
    }
    const auto it = m_open_counts.find(handle.key);
    if (--it->second == 0) {
      m_open_counts.erase(it);
      if (m_pending.contains(handle.key)) {
        start_notifying();
      }
    }
  }

  NTSTATUS read(PVOID file_context,
                PVOID buffer,
                UINT64 offset,
                ULONG length,
                PULONG bytes_transferred) {
    // Only a handle opened to be read has a file.
    const auto& file = static_cast<const OpenFile*>(file_context)->file;
    if (!file) {
      return STATUS_ACCESS_DENIED;
    }
    auto& response = *FspFileSystemGetOperationContext()->Response;
    const NTSTATUS status = dispatch(response, [&](const ResponsePtr& reply) {
      reply_from_task(reply, read_file(reply, file, buffer, offset, length));
    });
    // WinFsp fills this in from here if the read is already over.
    *bytes_transferred = static_cast<ULONG>(response.IoStatus.Information);
    return status;
  }

  exec::task<NTSTATUS> read_file(ResponsePtr response,
                                 std::shared_ptr<const OpenedFile> file,
                                 PVOID buffer,
                                 UINT64 offset,
                                 ULONG length) {
    const std::expected<std::string, std::error_code> bytes =
        co_await stdexec::write_env(
            file->read(static_cast<Offset>(offset), length),
            stdexec::prop{stdexec::get_stop_token, m_request_stop.get_token()});
    if (!bytes) {
      co_return to_ntstatus(bytes.error());
    }
    if (bytes->empty() && length != 0) {
      co_return STATUS_END_OF_FILE;
    }
    const std::size_t count = std::min<std::size_t>(length, bytes->size());
    std::memcpy(buffer, bytes->data(), count);
    (*response)->IoStatus.Information = static_cast<UINT32>(count);
    co_return STATUS_SUCCESS;
  }

  // Lists a directory through WinFsp's directory buffer, which is what makes
  // an unordered ls() usable: it sorts what goes in and resumes from `marker`
  // on the calls that drain it. The buffer is filled once per handle, so a
  // listing cannot duplicate or skip entries because the tree shifted halfway
  // through being read out.
  NTSTATUS read_directory(PVOID file_context,
                          PWSTR /*pattern*/,
                          PWSTR marker,
                          PVOID buffer,
                          ULONG length,
                          PULONG bytes_transferred) {
    auto& handle = *static_cast<OpenFile*>(file_context);
    NTSTATUS result = STATUS_SUCCESS;
    // Only when the listing starts, or starts over.
    if (FspFileSystemAcquireDirectoryBuffer(&handle.directory_buffer,
                                            marker == nullptr, &result)) {
      const ScopeGuard release([&] {
        FspFileSystemReleaseDirectoryBuffer(&handle.directory_buffer);
      });
      result = fill_directory_buffer(handle);
    }
    if (NT_SUCCESS(result)) {
      FspFileSystemReadDirectoryBuffer(&handle.directory_buffer, marker, buffer,
                                       length, bytes_transferred);
    }
    return result;
  }

  // Fills the directory buffer of @a handle from the listing taken as it was
  // opened or, starting over, from a fresh one. That is taken on nobody's
  // behalf, which never waits: a ReadDirectory pending would hold the
  // directory, and anything the listing waited on that opened it would wait on
  // the listing. Whoever opened it waited, if there was anything to wait for,
  // in open_as(), and depends on its entries since.
  NTSTATUS fill_directory_buffer(OpenFile& handle) {
    std::optional<Listing> listing =
        std::exchange(handle.listing, std::nullopt);
    if (!listing) {
      listing = DirectoryTreeUtil::ls(m_tree, handle.key);
    }
    if (!*listing) {
      return to_ntstatus(listing->error());
    }

    NTSTATUS result = STATUS_SUCCESS;
    // Windows expects the dot entries from every directory but the volume
    // root, where there is no parent to name. Nobody's looks, so at once.
    if (!handle.key.empty()) {
      const auto self = DirectoryTreeUtil::status(m_tree, handle.key);
      const auto parent =
          DirectoryTreeUtil::status(m_tree, handle.key.parent());
      if ((self && !add_dir_entry(handle, L".", *self, &result)) ||
          (parent && !add_dir_entry(handle, L"..", *parent, &result))) {
        return result;
      }
    }
    for (const TreeEntry& entry : **listing) {
      if (!add_dir_entry(handle, entry.path.filename(), entry.info, &result)) {
        break;
      }
    }
    return result;
  }

  static bool add_dir_entry(OpenFile& handle,
                            PathName name,
                            const EntryInfo& status,
                            PNTSTATUS result) {
    if (name.size() > DirEntryBuffer::max_name_chars) {
      return true;  // unnameable here, so skip it rather than fail the listing
    }

    // Field by field rather than from a braced initializer: MSVC will not
    // create even a temporary of a type ending in a flexible array member. The
    // storage starts zeroed, so the fields left alone are already right.
    DirEntryBuffer storage;
    FSP_FSCTL_DIR_INFO* entry = storage.get();
    entry->Size = static_cast<UINT16>(sizeof(FSP_FSCTL_DIR_INFO) +
                                      (name.size() * sizeof(WCHAR)));
    entry->FileInfo = make_file_info(status);
    std::memcpy(entry->FileNameBuf, name.data(), name.size() * sizeof(WCHAR));

    return FspFileSystemFillDirectoryBuffer(&handle.directory_buffer, entry,
                                            result);
  }

  // Queues a tree change for the notifier, starting a pass if none is under
  // way.
  //
  // Runs on whichever thread the tree notifies from, which may be in the middle
  // of servicing a WinFsp request, so it does not call into WinFsp itself.
  void on_tree_changed(const DirectoryTreeDiff& diff) {
    // A directory whose entries changed is not announced: a watcher on it
    // learns of that from the entry's own event. Nor is the root, which is
    // named when anything may have changed, but never comes or goes.
    const std::lock_guard lock(m_mutex);
    for (const Path& path : diff.changed_subtrees) {
      if (!path.empty()) {
        m_pending[path] = true;
      }
    }
    for (const Path& path : diff.changed_paths) {
      m_pending.try_emplace(path, false);
    }
    start_notifying();
  }

  // Starts a pass announcing the queued changes, unless one is under way or we
  // are stopping. A pass that cannot be started is retried by the next change.
  // @pre m_mutex is held.
  void start_notifying() noexcept {
    if (m_notifying || m_stopping) {
      return;
    }
    m_notifying = true;
    try {
      stdexec::spawn(stdexec::schedule(m_scheduler) |
                         stdexec::then([this]() noexcept { notify_pending(); }),
                     m_notifications.get_token());
    } catch (...) {
      m_notifying = false;
    }
  }

  // Takes the queued changes that can be announced now. Windows silently drops
  // a notification naming a file that has a handle open on it -
  // FspFileSystemNotify still reports success - so a change to one stays queued
  // until uncount() finds its last reader gone. That is exactly the shape of a
  // first build: the read that triggers it is still holding the file when the
  // build reports back.
  // @pre m_mutex is held.
  Changes take_announceable() {
    Changes batch;
    for (auto it = m_pending.begin(); it != m_pending.end();) {
      const auto change = it++;
      if (!m_open_counts.contains(change->first)) {
        batch.insert(m_pending.extract(change));
      }
    }
    return batch;
  }

  // One pass of the notifier: announces what it can until nothing is left that
  // it can, then stands down.
  void notify_pending() noexcept {
    MB_TRACE_SCOPE("vfs", "notify");
    std::unique_lock lock(m_mutex);
    while (!m_stopping) {
      const Changes batch = take_announceable();
      if (batch.empty()) {
        break;
      }
      // Unlocked meanwhile, so a change arriving simply queues up.
      lock.unlock();
      send_notifications(batch);
      lock.lock();
    }
    m_notifying = false;
  }

  // Best effort: a change dropped for want of memory goes unannounced, as one a
  // watcher's own buffer overflows on does.
  void send_notifications(const Changes& batch) noexcept {
    for (int attempt = 0; attempt < k_notify_attempts; ++attempt) {
      if (FspFileSystemNotifyBegin(m_filesystem, k_notify_timeout_ms) ==
          STATUS_SUCCESS) {
        for (const auto& [path, added] : batch) {
          try {
            notify(path, added);
          } catch (...) {  // NOLINT(bugprone-empty-catch)
          }
        }
        FspFileSystemNotifyEnd(m_filesystem);
        return;
      }
      std::this_thread::sleep_for(k_notify_retry_delay);
    }
  }

  // Announces one changed path, so anything watching the mount with
  // ReadDirectoryChangesW hears about it.
  //
  // This is only ever a message. Nothing about the file itself has to be
  // pushed anywhere, because FileInfoTimeout is 0 and Windows caches none of
  // it: a reader that comes back after this reaches the tree and gets whatever
  // is there now.
  void notify(const Path& path, bool added) {
    const std::wstring name = L"\\" + path.native();
    if (name.size() > NotifyBuffer::max_name_chars) {
      return;
    }

    // Nobody's look, so told what is there now, never made to wait.
    const std::expected<EntryInfo, std::error_code> status =
        DirectoryTreeUtil::status(m_tree, path);
    // A path that came or went is taken to be there or not by now. If gone, so
    // is any record of whether it was a file or a directory, so both kinds of
    // watcher are told.
    UINT32 filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME;
    UINT32 action = FILE_ACTION_REMOVED;
    if (status && added) {
      filter = std::holds_alternative<DirectoryInfo>(*status)
                   ? FILE_NOTIFY_CHANGE_DIR_NAME
                   : FILE_NOTIFY_CHANGE_FILE_NAME;
      action = FILE_ACTION_ADDED;
    } else if (status) {
      filter = FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE;
      action = FILE_ACTION_MODIFIED;
    }

    // Field by field for the same reason as in add_dir_entry.
    NotifyBuffer storage;
    FSP_FSCTL_NOTIFY_INFO* info = storage.get();
    info->Size = static_cast<UINT16>(sizeof(FSP_FSCTL_NOTIFY_INFO) +
                                     (name.size() * sizeof(WCHAR)));
    info->Filter = filter;
    info->Action = action;
    std::memcpy(info->FileNameBuf, name.data(), name.size() * sizeof(WCHAR));

    FspFileSystemNotify(m_filesystem, info, info->Size);
  }

  // One row per open being served at once, so a reader's whole request - the
  // build it waits for included - reads as one worker rather than as whichever
  // WinFsp thread happened to take it.
  mutable TraceLanePool m_reader_lanes{"reader"};

  const DirectoryTree& m_tree;
  const std::filesystem::path m_mountpoint;

  // The mount point as WinFsp wants it: its own buffer, because
  // FspFileSystemSetMountPoint takes a mutable pointer.
  std::wstring m_root;

  // Where notifier passes run.
  exec::static_thread_pool::scheduler m_scheduler;

  const SecurityDescriptor m_security = make_security_descriptor();

  FSP_FILE_SYSTEM* m_filesystem = nullptr;
  bool m_mounted = false;
  bool m_dispatching = false;

  stdexec::inplace_stop_source m_request_stop;
  stdexec::counting_scope m_requests;
  IoContext m_file_io;

  // Guards everything from here to m_stopping. Never held while calling the
  // tree, which may tell us of a change - and so take this - under its own.
  std::mutex m_mutex;

  // Files with a handle open right now, counted because one file can be open
  // several times over.
  std::unordered_map<Path, int> m_open_counts;

  // The changed paths waiting for the notifier, or for the file to be closed,
  // each mapped to whether it came or went rather than being written. The
  // former dominates when a path changes repeatedly: a watcher that never heard
  // of the new name only makes sense of an "added".
  Changes m_pending;

  bool m_notifying = false;
  bool m_stopping = false;

  // The notifier pass under way, if any, joined on destruction.
  stdexec::counting_scope m_notifications;

  // Declared last so it is destroyed first, stopping notifications before the
  // state they touch goes away.
  std::optional<Subscription> m_subscription;
};

VirtualFileSystem::VirtualFileSystem(
    const DirectoryTree& tree,
    const std::filesystem::path& mountpoint,
    exec::static_thread_pool::scheduler scheduler)
    : m_impl(std::make_unique<Impl>(tree, mountpoint, scheduler)) {
  m_impl->mount();
}

VirtualFileSystem::~VirtualFileSystem() = default;

}  // namespace makebelieve
