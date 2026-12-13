// SPDX-License-Identifier: MIT
#include "virtualfilesystem.hpp"

#include "directorytree.hpp"
#include "directorytreeutil.hpp"
#include "filesystemutil.hpp"
#include "iocontext.hpp"
#include "path.hpp"
#include "processinfo.hpp"
#include "senderutil.hpp"
#include "tracer.hpp"

#include <fuse_lowlevel.h>
#include <fuse_opt.h>
#include <exec/task.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace makebelieve {

namespace {

// The errno a tree error reaches FUSE as. Only the errno categories carry
// errno values; any other - a command's exit status, say - is a failure this
// filesystem has no errno for, and reads as an I/O error rather than as
// whatever errno shares its number.
int to_errno(const std::error_code& error) {
  if ((error.category() == std::generic_category() ||
       error.category() == std::system_category()) &&
      error.value() > 0) {
    return error.value();
  }
  return EIO;
}

// The process the thread @a thread belongs to, read from `/proc`, or why it
// could not be read: `std::errc::no_such_file_or_directory`, or
// `std::errc::no_such_process` mid-read, if the thread has gone. FUSE names the
// calling thread rather than the program behind it, and it is the program a
// trace should group a request under, so its Tgid is what we want.
std::expected<std::uint32_t, std::error_code> process_of_thread(
    std::uint32_t thread) {
  const std::expected<std::string, std::error_code> contents =
      FileSystemUtil::read_file("/proc/" + std::to_string(thread) + "/status");
  if (!contents.has_value()) {
    return std::unexpected(contents.error());
  }
  std::istringstream status(*contents);
  std::string line;
  while (std::getline(status, line)) {
    constexpr std::string_view k_field = "Tgid:";
    if (!line.starts_with(k_field)) {
      continue;
    }
    const std::size_t start = line.find_first_not_of(" \t", k_field.size());
    if (start != std::string::npos) {
      return static_cast<std::uint32_t>(
          std::strtoul(line.c_str() + start, nullptr, 10));
    }
  }
  return std::unexpected(std::make_error_code(std::errc::bad_message));
}

// As above, remembering each answer: a thread belongs to the same process for
// as long as it lives, and reading `/proc` for every request would cost more
// than the request itself.
std::uint32_t process_of_caller(std::uint32_t thread) {
  static std::mutex mutex;
  static std::unordered_map<std::uint32_t, std::uint32_t> processes;
  {
    const std::lock_guard<std::mutex> lock(mutex);
    if (const auto it = processes.find(thread); it != processes.end()) {
      return it->second;
    }
  }
  // Outside the lock: two threads asking about the same caller at once only
  // means reading `/proc` twice.
  const std::expected<std::uint32_t, std::error_code> found =
      process_of_thread(thread);
  if (!found.has_value() &&
      found.error() != std::errc::no_such_file_or_directory &&
      found.error() != std::errc::no_such_process) {
    // Perhaps passing - out of descriptors, say - so not remembered.
    return thread;
  }
  // A thread that has gone between making the request and this lookup leaves
  // only its own id to go on.
  const std::uint32_t process = found.value_or(thread);
  const std::lock_guard<std::mutex> lock(mutex);
  processes.insert_or_assign(thread, process);
  return process;
}

// The process a request came from, as a row's group in the trace.
TraceProcess calling_process(std::uint32_t thread) {
  // Only a process the trace has not seen needs a name looked up; the tracer
  // keeps the ones it has been given.
  const std::uint32_t process = process_of_caller(thread);
  return {.id = process,
          .name = g_tracer->knows_process(process)
                      ? std::string()
                      : ProcessInfo::name_of(process)};
}

// The mode every file is served with: read-only, and executable so that a
// generated program can be run. The kernel checks the execute bit before it
// opens a file, so it must be there before we know what a build will produce.
constexpr mode_t k_file_mode = S_IFREG | 0555;

bool same(const FileInfo& a, const FileInfo& b) {
  return a.size == b.size && a.mtime == b.mtime;
}

// Converts an EntryInfo mtime to the timespec a struct stat carries.
timespec to_timespec(std::chrono::file_clock::time_point time) {
  const auto system_time =
      std::chrono::clock_cast<std::chrono::system_clock>(time);
  const auto since_epoch = system_time.time_since_epoch();
  const auto seconds = std::chrono::floor<std::chrono::seconds>(since_epoch);
  const auto nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
      since_epoch - seconds);
  return {
      .tv_sec = static_cast<time_t>(seconds.count()),
      .tv_nsec = static_cast<long>(nanoseconds.count()),
  };
}

// The device FUSE talks to the kernel through.
constexpr const char* k_fuse_device = "/dev/fuse";

// Throw if `mountpoint` already exists, otherwise attempt to create it +
// parents. The path itself is looked at, never through: a live mount there
// would answer for whatever is behind it. Each error appends what its code
// says, and the path.
void create_mountpoint(const std::filesystem::path& mountpoint) {
  struct stat info {};
  if (::lstat(mountpoint.c_str(), &info) == 0) {
    // A mount point is on another device than the directory holding it.
    std::filesystem::path parent = mountpoint.lexically_normal();
    if (!parent.has_filename()) {
      parent = parent.parent_path();
    }
    parent = parent.parent_path();
    struct stat parent_info {};
    if (S_ISDIR(info.st_mode) && ::stat(parent.c_str(), &parent_info) == 0 &&
        parent_info.st_dev != info.st_dev) {
      throw std::filesystem::filesystem_error(
          "the mountpoint is already a mount point, most likely another "
          "makebelieve serving it; stop that one with `makebelieve "
          "unmount <the directory holding it>` and try again",
          mountpoint, std::make_error_code(std::errc::file_exists));
    }
    throw std::filesystem::filesystem_error(
        "the mountpoint already exists; makebelieve creates it itself and "
        "removes it on unmount, so delete it if nothing in it is needed "
        "and try again",
        mountpoint, std::make_error_code(std::errc::file_exists));
  }
  if (errno == ENOTCONN) {
    // What a FUSE mount whose process died without unmounting answers to
    // everything, until it is unmounted.
    throw std::filesystem::filesystem_error(
        std::format("the mountpoint is a stale mount left behind by a "
                    "makebelieve that stopped without unmounting; remove it "
                    "with `fusermount3 -u {0}` (or `umount {0}` as root) and "
                    "try again",
                    mountpoint.string()),
        mountpoint, std::error_code(ENOTCONN, std::system_category()));
  }
  if (errno != ENOENT) {
    throw std::filesystem::filesystem_error(
        "cannot use the mountpoint", mountpoint,
        std::error_code(errno, std::system_category()));
  }

  std::error_code error;
  std::filesystem::create_directories(mountpoint, error);
  if (error) {
    throw std::filesystem::filesystem_error("cannot create the mountpoint",
                                            mountpoint, error);
  }
}

// Removes a mountpoint this provider created, once the filesystem is unmounted.
// Not recursive: if the unmount silently failed we must not delete through the
// live mount. Don't throw as this is called from our destructors.
void remove_mountpoint(const std::filesystem::path& mountpoint) noexcept {
  std::error_code error;
  std::filesystem::remove(mountpoint, error);
}

constexpr std::string_view k_fake_write_contents{"\0", 1};

// How a change is announced. An addition dominates a modification when the two
// coalesce: a watcher that never heard of the new name only makes sense of an
// IN_CREATE.
enum class ChangeKind : std::uint8_t { modified, added };

using Changes = std::unordered_map<std::filesystem::path, ChangeKind>;

// What @a diff asks to be announced: a path that came or went as added -
// which of the two settled when it is announced, by whether it still exists -
// and a written file as modified. A directory whose entries changed is not
// announced at all: a watcher on it learns of that from the entry's own
// event.
Changes to_changes(const DirectoryTreeDiff& diff) {
  Changes changes;
  for (const std::filesystem::path& path : diff.changed_subtrees) {
    changes.emplace(path, ChangeKind::added);
  }
  for (const std::filesystem::path& path : diff.changed_paths) {
    changes.emplace(path, ChangeKind::modified);
  }
  return changes;
}

// Folds @a from into @a into, keeping the dominant kind for a repeated path.
void merge_changes(Changes& into, const Changes& from) {
  for (const auto& [path, kind] : from) {
    const auto [it, inserted] = into.try_emplace(path, kind);
    if (!inserted && kind == ChangeKind::added) {
      it->second = ChangeKind::added;
    }
  }
}

}  // namespace

// libfuse provider over a DirectoryTree.
class VirtualFileSystem::Impl {
  // One row per open being served at once, so a reader's whole request - the
  // build it waits for included - reads as one worker rather than as whichever
  // FUSE thread happened to take it.
  mutable TraceLanePool m_reader_lanes{"reader"};

  const DirectoryTree& m_tree;
  std::filesystem::path m_mountpoint;
  PathPool m_pool;

  // Where notifier passes run.
  exec::static_thread_pool::scheduler m_scheduler;
  fuse_args m_args{};
  fuse_session* m_fuse = nullptr;
  stdexec::inplace_stop_source m_request_stop;
  stdexec::counting_scope m_requests;
  IoContext m_file_io;
  struct FileHandle {
    std::filesystem::path path;
    std::vector<std::string> names;
    // Set for a file opened to be read, and what all its reads are served
    // from.
    std::shared_ptr<const OpenedFile> file;
  };
  // Unmount may discard kernel handles without sending release callbacks.
  std::mutex m_handle_mutex;
  std::uint64_t m_last_handle = 0;
  std::unordered_map<std::uint64_t, std::unique_ptr<FileHandle>> m_handles;
  // Each name's inode as of its latest lookup. A file's inode becomes one
  // version of it once an open has read it, as a file a build replaces on disk
  // is: when the file moves on, its name gets a new inode, and the old one
  // serves its version to whoever still has it - a running program, a mapping,
  // a reader part way through - until the kernel forgets it.
  std::mutex m_inode_mutex;
  std::unordered_map<Path, fuse_ino_t> m_ids{{Path{}, FUSE_ROOT_ID}};
  struct Node {
    Path path;
    std::uint64_t lookups = 0;
    // Set by the first open to read the file, fixing which version this inode
    // is: its attributes, its generation, and while anyone holds it, its
    // content.
    std::optional<FileInfo> opened;
    std::uint64_t generation = 0;
    std::weak_ptr<const OpenedFile> file;
  };
  std::unordered_map<fuse_ino_t, Node> m_paths{
      {FUSE_ROOT_ID, Node{.path = {}, .lookups = 1}}};
  fuse_ino_t m_next_inode = FUSE_ROOT_ID;

  std::thread m_loop;

  // Entries the kernel has seen through us, by lookup or in a listing, each
  // mapped to whether it is a directory. A watch on a directory covers children
  // nothing has looked up, so this does not bound who can be told about an
  // ordinary change. It is what an "everything changed" pass falls back on,
  // since walking our own mount from the notifier is not an option, and it is
  // the only record of what a removed entry was once the tree has let it go.
  // It only grows while the mount lives (minus what announce_removal()
  // forgets), which bounds it by what has actually been touched rather than
  // by the size of the tree.
  std::mutex m_known_mutex;
  std::unordered_map<Path, bool> m_known;

  // What the notifier is pretending about one path while it creates or
  // removes that path through the mount (see announce_creation() and
  // announce_removal()). Only the notifier's own requests see the pretence;
  // everyone else is always told what the tree holds.
  enum class Pretence : std::uint8_t {
    none,
    absent,
    present_file,
    present_directory
  };
  std::mutex m_pretence_mutex;
  std::filesystem::path m_pretence_path;
  Pretence m_pretence = Pretence::none;

  // The queue on_tree_changed hands the notifier, and whether a pass of it is
  // under way. m_pending coalesces: a path repeated across diffs is announced
  // once per pass, and m_everything_dirty supersedes the lot.
  std::mutex m_notify_mutex;

  // Change numbers used for inode selection and notification ordering.
  // Accessed under m_notify_mutex.
  std::uint64_t m_clock = 0;
  std::uint64_t m_everything_generation = 0;
  std::unordered_map<Path, std::uint64_t> m_generations;

  // The newest of @a path's own entry in @a numbers and those of the
  // directories above it, as a change to a directory is one to all beneath it.
  [[nodiscard]] static std::uint64_t newest_at_or_above(
      const std::unordered_map<Path, std::uint64_t>& numbers,
      Path path) {
    std::uint64_t newest = 0;
    while (true) {
      if (const auto it = numbers.find(path); it != numbers.end()) {
        newest = std::max(newest, it->second);
      }
      if (path.empty()) {
        return newest;
      }
      path = path.parent();
    }
  }

  // The generation of what is at @a path, which a change to it or to any
  // directory above it moves on.
  [[nodiscard]] std::uint64_t generation_locked(
      const std::filesystem::path& path) const {
    return std::max(
        m_everything_generation,
        newest_at_or_above(m_generations, m_pool.longest_prefix(path)));
  }

  // The generation @a path's own announcement covers, whatever may have
  // changed above it, which is announced in its own right.
  [[nodiscard]] std::uint64_t own_generation_locked(Path path) const {
    const auto it = m_generations.find(path);
    return it == m_generations.end() ? m_everything_generation : it->second;
  }
  std::uint64_t generation_of(const std::filesystem::path& path) {
    const std::lock_guard lock(m_notify_mutex);
    return generation_locked(path);
  }
  Changes m_pending;
  bool m_everything_dirty = false;
  bool m_stopping = false;
  bool m_notifying = false;

  // The newest generation of each file the notifier has announced, and of
  // every file at once, for an "everything changed".
  std::unordered_map<Path, std::uint64_t> m_announced;
  std::uint64_t m_announced_everything = 0;

  // Replies to opens held back until a generation of their file has been
  // announced (see reply_when_announced()).
  struct HeldOpen {
    std::filesystem::path path;
    std::uint64_t generation;
    std::move_only_function<void()> reply;
  };
  std::vector<HeldOpen> m_held_opens;

  // gettid() of the thread running a notifier pass, and 0 between passes,
  // which is never a valid tid.
  std::atomic<pid_t> m_notifier_tid{0};

  // The notifier pass under way, if any, joined on destruction.
  stdexec::counting_scope m_notifications;

  // Declared last so it is destroyed first, stopping notifications before the
  // state they touch goes away.
  std::optional<Subscription> m_subscription;

 public:
  // Selects the constructor that brings the object into existence without
  // starting anything, so that the one below can delegate to it.
  struct Unstarted {};

  Impl(const DirectoryTree& tree,
       const std::filesystem::path& mountpoint,
       exec::static_thread_pool::scheduler scheduler)
      : Impl(tree, mountpoint, scheduler, Unstarted{}) {
    m_args = FUSE_ARGS_INIT(0, nullptr);
    if (fuse_opt_add_arg(&m_args, "makebelieve") != 0) {
      const int error = errno != 0 ? errno : EIO;
      throw std::system_error(error, std::system_category(),
                              "fuse_opt_add_arg failed");
    }

    const fuse_lowlevel_ops operations = {
        .init = &Impl::op_init,
        .lookup = bridge<&Impl::lookup>,
        .forget = &Impl::op_forget,
        .getattr = bridge<&Impl::getattr>,
        .mknod = bridge<&Impl::mknod>,
        .mkdir = bridge<&Impl::mkdir>,
        .unlink = bridge<&Impl::unlink>,
        .rmdir = bridge<&Impl::rmdir>,
        .open = bridge<&Impl::open>,
        .read = bridge<&Impl::read>,
        .write = bridge<&Impl::write>,
        .release = bridge<&Impl::release>,
        .opendir = bridge<&Impl::opendir>,
        .readdir = bridge<&Impl::readdir>,
        .releasedir = bridge<&Impl::releasedir>,
        .create = bridge<&Impl::create>,
    };
    m_fuse = fuse_session_new(&m_args, &operations, sizeof(operations), this);
    if (!m_fuse) {
      throw std::system_error(errno ? errno : EIO, std::system_category(),
                              "fuse_session_new");
    }
    // libfuse only prints why it cannot reach the kernel, so the commonest
    // reason is checked for first, to say what to do about it.
    if (::access(k_fuse_device, F_OK) != 0) {
      // The error appends what the code says.
      throw std::system_error(
          std::make_error_code(std::errc::no_such_device),
          std::format(
              "cannot serve [{}] as {} does not exist, so FUSE, which "
              "makebelieve mounts through, is not available; install FUSE 3 "
              "(`sudo apt install fuse3` or your distribution's equivalent) "
              "and load it with `sudo modprobe fuse`, or in a container pass "
              "`--device /dev/fuse`",
              m_mountpoint.string(), k_fuse_device));
    }
    if (fuse_session_mount(m_fuse, m_mountpoint.c_str()) != 0) {
      throw std::system_error(
          std::error_code(errno != 0 ? errno : EIO, std::system_category()),
          std::format("cannot mount FUSE at [{}]; check that FUSE 3 is "
                      "installed, with `fusermount3` on PATH and {} readable "
                      "and writable by you (libfuse's own message above, if "
                      "any, says more)",
                      m_mountpoint.string(), k_fuse_device));
    }
    // A single dispatcher suffices: waiting requests retain their reply handle,
    // not this thread. Completions can reply concurrently from coroutine
    // workers.
    m_loop = std::thread([this] { fuse_session_loop(m_fuse); });

    // The subscription is taken last so no change can arrive before there is a
    // mount to poke.
    m_subscription.emplace(m_tree.subscribe_to_changes(
        [this](const DirectoryTreeDiff& diff) { on_tree_changed(diff); }));
  }

  ~Impl() {
    m_subscription.reset();

    // A pass under way sees m_stopping and ends after the change it is on.
    {
      const std::lock_guard<std::mutex> lock(m_notify_mutex);
      m_stopping = true;
    }
    stdexec::sync_wait(m_notifications.join());

    // Nothing more will be announced, so nothing more is worth waiting for.
    std::vector<HeldOpen> held;
    {
      const std::lock_guard<std::mutex> lock(m_notify_mutex);
      held = std::exchange(m_held_opens, {});
    }
    for (HeldOpen& open : held) {
      open.reply();
    }

    if (m_fuse != nullptr) {
      m_request_stop.request_stop();
      stdexec::sync_wait(m_requests.join());
      fuse_session_exit(m_fuse);
      fuse_session_unmount(m_fuse);
      if (m_loop.joinable()) {
        m_loop.join();
      }
      fuse_session_destroy(m_fuse);
    }
    fuse_opt_free_args(&m_args);

    // The mountpoint is an ordinary empty directory again now that the
    // filesystem is unmounted, so it is safe to remove. Reaching the
    // destructor at all means the constructor below created it, so this only
    // ever removes what this object made.
    remove_mountpoint(m_mountpoint);
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

 private:
  // Acquires the mountpoint and nothing else. Called from our other
  // constructor so if we throw from it, our destructor will be called and
  // we can cleanup.
  Impl(const DirectoryTree& tree,
       const std::filesystem::path& mountpoint,
       exec::static_thread_pool::scheduler scheduler,
       Unstarted)
      // Absolute, because the notifier reopens paths beneath it for as long
      // as the mount lives, by which time the process's working directory may
      // have moved on from whatever made a relative path meaningful.
      : m_tree(tree),
        m_mountpoint(std::filesystem::absolute(mountpoint)),
        m_scheduler(scheduler) {
    create_mountpoint(m_mountpoint);
  }

  template <auto Member>
  struct Bridge;
  template <class... Args, void (Impl::*Member)(fuse_req_t, Args...)>
  struct Bridge<Member> {
    static void call(fuse_req_t req, Args... args) noexcept {
      try {
        (static_cast<Impl*>(fuse_req_userdata(req))->*Member)(req, args...);
      } catch (const std::bad_alloc&) {
        fuse_reply_err(req, ENOMEM);
      } catch (const std::system_error& e) {
        fuse_reply_err(req, to_errno(e.code()));
      } catch (...) {
        fuse_reply_err(req, EIO);
      }
    }
  };
  template <auto Member>
  static constexpr auto bridge = Bridge<Member>::call;

  // Who made @a req, for the tree to tell what it depends on.
  static OpenContext requester(fuse_req_t req) {
    return OpenContext{.requester_pid =
                           static_cast<std::uint32_t>(fuse_req_ctx(req)->pid)};
  }

  bool is_self_request(fuse_req_t req) const {
    const auto writer = m_notifier_tid.load(std::memory_order_relaxed);
    return writer && fuse_req_ctx(req)->pid == writer;
  }
  static void op_init(void*, fuse_conn_info* conn) {
    if (conn->capable & FUSE_CAP_AUTO_INVAL_DATA) {
      conn->want |= FUSE_CAP_AUTO_INVAL_DATA;
      conn->want &= ~FUSE_CAP_EXPLICIT_INVAL_DATA;
    }
  }
  // The inode @a name is now, given what it is now: @a file for a file, empty
  // for a directory. Its inode so far, unless an open has fixed that to a
  // version of the file it has since moved on from.
  //
  // Lookup references belong to the kernel. Open handles own their path and
  // content separately, so forgetting a lookup never invalidates an existing
  // handle.
  fuse_ino_t inode(const std::filesystem::path& name,
                   const std::optional<FileInfo>& file) {
    const std::uint64_t generation = file ? generation_of(name) : 0;
    const Path key = m_pool.intern(name);
    const std::lock_guard lock(m_inode_mutex);
    if (const auto it = m_ids.find(key); it != m_ids.end()) {
      Node& node = m_paths.at(it->second);
      if (!node.opened || (file && node.generation == generation &&
                           same(*node.opened, *file))) {
        ++node.lookups;
        return it->second;
      }
    }
    const fuse_ino_t id = m_next_inode + 1;
    m_paths.emplace(id, Node{.path = key, .lookups = 1});
    try {
      m_ids.insert_or_assign(key, id);
    } catch (...) {
      m_paths.erase(id);
      throw;
    }
    m_next_inode = id;
    return id;
  }

  // The version of its file an open of @a ino serves, given that @a current
  // is the file as the open found it - or null if the inode's version is gone.
  // The first open fixes the version: whatever the file is by then, which for
  // a file being built is the build that open waited for. Later ones get that
  // same version: an open the kernel makes of this inode rather than by name
  // (reopening /proc/self/fd/N, say), or a lookup that raced a change.
  std::shared_ptr<const OpenedFile> version_for(
      fuse_ino_t ino,
      std::shared_ptr<const OpenedFile> current,
      const FileInfo& info,
      std::uint64_t generation) {
    const std::lock_guard lock(m_inode_mutex);
    const auto found = m_paths.find(ino);
    if (found == m_paths.end()) {
      return current;
    }
    Node& node = found->second;
    if (!node.opened) {
      node.opened = info;
      node.generation = generation;
      node.file = current;
      return current;
    }
    if (std::shared_ptr<const OpenedFile> held = node.file.lock()) {
      return held;
    }
    if (node.generation == generation && same(*node.opened, info)) {
      node.file = current;
      return current;
    }
    return nullptr;
  }
  std::filesystem::path path(fuse_ino_t ino, PathName child = {}) {
    Path key;
    {
      const std::lock_guard lock(m_inode_mutex);
      key = m_paths.at(ino).path;
    }
    return key.native(child);
  }
  // Inode numbers and lookup counts share a platform integer type.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  void forget_inode(fuse_ino_t ino, std::uint64_t count) noexcept {
    const std::lock_guard lock(m_inode_mutex);
    const auto found = m_paths.find(ino);
    if (found == m_paths.end() || ino == FUSE_ROOT_ID) {
      return;
    }
    found->second.lookups -= std::min(count, found->second.lookups);
    if (found->second.lookups == 0) {
      // The name may have a newer inode by now, which stays.
      if (const auto it = m_ids.find(found->second.path);
          it != m_ids.end() && it->second == ino) {
        m_ids.erase(it);
      }
      m_paths.erase(found);
    }
  }
  // Forget has no error reply. Bypass the exception-to-errno bridge, and keep
  // reference cleanup non-throwing, including after a failed entry reply.
  static void op_forget(fuse_req_t req,
                        fuse_ino_t ino,
                        std::uint64_t count) noexcept {
    static_cast<Impl*>(fuse_req_userdata(req))->forget_inode(ino, count);
    fuse_reply_none(req);
  }
  std::uint64_t retain(std::unique_ptr<FileHandle> handle) {
    const std::lock_guard lock(m_handle_mutex);
    const auto result = ++m_last_handle;
    m_handles.emplace(result, std::move(handle));
    return result;
  }
  FileHandle& file_handle(std::uint64_t handle) {
    const std::lock_guard lock(m_handle_mutex);
    return *m_handles.at(handle);
  }
  std::shared_ptr<const OpenedFile> opened_file_of(std::uint64_t handle) {
    const std::lock_guard lock(m_handle_mutex);
    const auto it = m_handles.find(handle);
    return it != m_handles.end() ? it->second->file : nullptr;
  }
  // May run after fuse_reply_open has consumed the request. Never unwind into
  // the bridge and cause a second reply if cleanup cannot take its lock.
  void drop(std::uint64_t handle) noexcept {
    const std::lock_guard lock(m_handle_mutex);
    m_handles.erase(handle);
  }
  void release(fuse_req_t req, fuse_ino_t, fuse_file_info* info) {
    drop(info->fh);
    fuse_reply_err(req, 0);
  }
  static void file_attributes(const FileInfo& file, struct stat* out) {
    std::memset(out, 0, sizeof(*out));
    out->st_mode = k_file_mode;
    out->st_nlink = 1;
    out->st_size = static_cast<off_t>(file.size);
    const timespec time = to_timespec(file.mtime);
    out->st_atim = time;
    out->st_mtim = time;
    out->st_ctim = time;
  }
  // Who @a req looks on behalf of. The notifier's own requests are nobody's,
  // so never wait: they are told what is there now, whatever that is.
  OpenContext context_of(fuse_req_t req) const {
    return is_self_request(req) ? OpenContext{} : requester(req);
  }

  // Calls @a answer(req, error, attributes, file) with the attributes of
  // @a relative for @a req once the tree says what is there - with, in
  // @a file, what it is if a file, and a negated errno if anything is wrong.
  template <std::invocable<fuse_req_t,
                           int,
                           struct stat&,
                           const std::optional<FileInfo>&> Answer>
  void with_attributes(fuse_req_t req,
                       std::filesystem::path relative,
                       Answer answer) {
    const Pretence pretence =
        is_self_request(req) ? pretence_for(relative) : Pretence::none;
    if (pretence == Pretence::absent) {
      struct stat none {};
      answer(req, -ENOENT, none, std::optional<FileInfo>());
      return;
    }
    // A build looking something up depends on what it finds, or that it
    // finds nothing - but not on what we make up for our own requests.
    StatusSender status = m_tree.status(
        relative, pretence == Pretence::none ? context_of(req) : OpenContext{});
    answer_with(
        req, std::move(status),
        [this, relative = std::move(relative), pretence,
         answer = std::move(answer)](
            fuse_req_t ready,
            const std::expected<EntryInfo, std::error_code>& found) mutable {
          struct stat value {};
          std::optional<FileInfo> file;
          const int error =
              attributes_of(relative, pretence, found, &value, &file);
          answer(ready, error, value, file);
        });
  }

  // The attributes of @a relative, given that the tree says @a status of it
  // and the notifier is pretending @a pretence about it, in @a out and, in
  // @a file, what it is if a file. Returns 0, or a negated errno.
  int attributes_of(const std::filesystem::path& relative,
                    Pretence pretence,
                    const std::expected<EntryInfo, std::error_code>& status,
                    struct stat* out,
                    std::optional<FileInfo>* file) {
    std::memset(out, 0, sizeof(*out));
    if (!status.has_value()) {
      // Made up only while the path really is gone. One recreated since its
      // removal was queued shares the kernel's inode with it, so made-up
      // attributes - a size of 0 - would be what everyone else read too.
      switch (pretence) {
        case Pretence::present_file:
          out->st_mode = k_file_mode;
          out->st_nlink = 1;
          return 0;
        case Pretence::present_directory:
          out->st_mode = S_IFDIR | 0555;
          out->st_nlink = 2;
          return 0;
        default:
          return -to_errno(status.error());
      }
    }

    // Every watch starts with a lookup, and entry caching is off, so every such
    // lookup lands here.
    remember(relative, std::holds_alternative<DirectoryInfo>(*status));
    if (const auto* info = std::get_if<FileInfo>(&*status)) {
      file_attributes(*info, out);
      *file = *info;
      return 0;
    }

    const auto& directory = std::get<DirectoryInfo>(*status);
    out->st_mode = S_IFDIR | 0555;
    out->st_nlink = 2;
    const timespec time = to_timespec(directory.mtime);
    out->st_atim = time;
    out->st_mtim = time;
    out->st_ctim = time;
    return 0;
  }

  // Replies to @a req with the entry @a name, once the tree says what it is:
  // by fuse_reply_create() given @a fi, otherwise fuse_reply_entry().
  void entry(fuse_req_t req,
             const std::filesystem::path& name,
             std::optional<fuse_file_info> fi = std::nullopt) {
    with_attributes(
        req, name,
        [this, name, fi](fuse_req_t ready, int error, struct stat& attributes,
                         const std::optional<FileInfo>& file) mutable {
          if (error) {
            fuse_reply_err(ready, -error);
            return;
          }
          fuse_entry_param value{};
          value.attr = attributes;
          value.ino = inode(name, file);
          value.generation = 1;
          value.attr.st_ino = value.ino;
          const int replied = fi ? fuse_reply_create(ready, &value, &*fi)
                                 : fuse_reply_entry(ready, &value);
          if (replied != 0) {
            forget_inode(value.ino, 1);
          }
        });
  }
  void lookup(fuse_req_t req, fuse_ino_t parent, const char* name) {
    entry(req, path(parent, name));
  }
  // The version of the file an inode or handle is fixed to, if it is, or
  // otherwise the tree as it is now.
  void getattr(fuse_req_t req, fuse_ino_t ino, fuse_file_info* handle) {
    std::optional<FileInfo> fixed;
    if (handle && handle->fh) {
      if (const std::shared_ptr<const OpenedFile> file =
              opened_file_of(handle->fh)) {
        const std::expected<FileInfo, std::error_code> info = file->stat();
        if (!info) {
          fuse_reply_err(req, to_errno(info.error()));
          return;
        }
        fixed = *info;
      }
    }
    if (!fixed) {
      const std::lock_guard lock(m_inode_mutex);
      if (const auto it = m_paths.find(ino); it != m_paths.end()) {
        fixed = it->second.opened;
      }
    }
    if (fixed) {
      struct stat value {};
      file_attributes(*fixed, &value);
      value.st_ino = ino;
      fuse_reply_attr(req, &value, 0);
      return;
    }
    with_attributes(
        req, handle && handle->fh ? file_handle(handle->fh).path : path(ino),
        [ino](fuse_req_t ready, int error, struct stat& value,
              const std::optional<FileInfo>& /*file*/) {
          value.st_ino = ino;
          if (error) {
            fuse_reply_err(ready, -error);
          } else {
            fuse_reply_attr(ready, &value, 0);
          }
        });
  }

  // The kernel request survives the dispatch callback. Its owner unregisters
  // interrupts before replying, and guarantees a reply even on cancellation or
  // an exception in the coroutine. No pointers to callback arguments escape.
  struct Request {
    // Guards req between a reply taking it and a watch() coming late.
    std::mutex mutex;
    fuse_req_t req;
    stdexec::inplace_stop_source stop;
    // Keep the first cancellation cause: shutdown and a kernel interrupt can
    // race, but only the latter should make the caller retry with EINTR.
    std::atomic<int> cancellation{0};
    void cancel(int error) noexcept {
      int none = 0;
      cancellation.compare_exchange_strong(none, error);
      stop.request_stop();
    }
    struct Stop {
      Request* self;
      void operator()() const noexcept { self->cancel(ECANCELED); }
    };
    std::optional<stdexec::inplace_stop_callback<Stop>> shutdown;
    // Watched for a kernel interrupt or a stop of @a token from the start.
    Request(fuse_req_t request, stdexec::inplace_stop_token token)
        : req(request) {
      watch(token);
    }
    // Watched only once watch() is called, if not replied to by then: an
    // interrupt or stop that came first is seen then.
    explicit Request(fuse_req_t request) : req(request) {}
    void watch(stdexec::inplace_stop_token token) {
      const std::lock_guard lock(mutex);
      if (!req) {
        return;
      }
      shutdown.emplace(token, Stop{this});
      fuse_req_interrupt_func(
          req,
          [](fuse_req_t, void* ptr) {
            static_cast<Request*>(ptr)->cancel(EINTR);
          },
          this);
    }
    ~Request() { reply_error(ECANCELED); }
    void reply_error(int error) {
      if (!req) {
        return;
      }
      // Unregister the interrupt callback before inspecting its final cause.
      // Also handles a stopped sender, whose coroutine never reaches a reply.
      const auto request = take();
      if (error == ECANCELED && cancellation.load() == EINTR) {
        error = EINTR;
      }
      fuse_reply_err(request, error);
    }
    fuse_req_t take() {
      const std::lock_guard lock(mutex);
      if (req) {
        fuse_req_interrupt_func(req, nullptr, nullptr);
      }
      return std::exchange(req, nullptr);
    }
  };

  // Replies to @a req by @a answer(req, value) with the value @a sender
  // completes with: at once, on this thread, if it completes as it starts,
  // and otherwise from a file I/O thread - holding no thread while it waits,
  // and cancelled by an interrupt or unmount, as an open is.
  template <std::move_constructible T,
            std::invocable<fuse_req_t, const std::expected<T, std::error_code>&>
                Answer>
  void answer_with(fuse_req_t req, FileSender<T> sender, Answer answer) {
    auto request = std::make_shared<Request>(req);
    // Ownership has passed to Request: errors below must not trigger a second
    // reply.
    try {
      SenderUtil::start_eagerly(
          std::move(sender), request->stop.get_token(),
          m_file_io.get_scheduler(), m_requests.get_token(),
          [request, answer = std::move(answer)](
              FileOutcome<T> outcome, bool /*at_once*/) mutable noexcept {
            if (!outcome) {
              return;  // Request's destructor replies that it was cancelled
            }
            fuse_req_t ready = request->take();
            if (!ready) {
              return;
            }
            // Answered as at once, its errors included.
            try {
              answer(ready, *outcome);
            } catch (const std::bad_alloc&) {
              fuse_reply_err(ready, ENOMEM);
            } catch (const std::system_error& e) {
              fuse_reply_err(ready, to_errno(e.code()));
            } catch (...) {
              fuse_reply_err(ready, EIO);
            }
          });
    } catch (...) {
      return;  // The final request owner supplies a failure reply.
    }
    // Only now, so an answer given at once costs no interrupt registration.
    request->watch(m_request_stop.get_token());
  }
  // Opens @a ino, named @a name, to be read: waits for the tree to settle the
  // file, takes the version of it this inode serves, and replies once that
  // version has been announced.
  exec::task<void> open_file(std::shared_ptr<Request> request,
                             fuse_ino_t ino,
                             std::filesystem::path name,
                             fuse_file_info info,
                             std::uint32_t caller) {
    TraceAsyncScope trace;
    if (g_tracer) {
      trace.open(m_reader_lanes, calling_process(caller), name);
    }
    try {
      const stdexec::prop stop{stdexec::get_stop_token,
                               request->stop.get_token()};
      // A change during open may follow the capture of the handle, even
      // when both versions have identical attributes. In that case a fresh
      // lookup must use a fresh inode. Wait for announcements through the
      // end of open as well, including any build this open started.
      const std::uint64_t generation = generation_of(name);
      std::expected<std::shared_ptr<const OpenedFile>, std::error_code> opened =
          co_await stdexec::write_env(
              m_tree.open(name, OpenContext{.requester_pid = caller,
                                            .trace_lane = trace.lane()}),
              stop);
      if (!opened) {
        request->reply_error(to_errno(opened.error()));
        co_return;
      }
      const std::expected<FileInfo, std::error_code> attrs = (*opened)->stat();
      if (!attrs) {
        request->reply_error(to_errno(attrs.error()));
        co_return;
      }
      const std::uint64_t announce_through = generation_of(name);
      std::shared_ptr<const OpenedFile> version =
          version_for(ino, std::move(*opened), *attrs, generation);
      if (!version) {
        // The kernel takes this to mean its idea of the name is out of date,
        // and looks the name up again - finding the file's new inode - before
        // trying the open once more.
        request->reply_error(ESTALE);
        co_return;
      }
      info.fh = retain(std::make_unique<FileHandle>(
          FileHandle{.path = name, .file = std::move(version)}));
      // Pages the kernel already has of this inode stay: an inode is one
      // version of its file, fixed by the first open to read it, and a change
      // gives the name a new inode that an open by name looks up afresh. So
      // a file opened again unchanged is read from memory, not through us.
      info.keep_cache = 1;
      reply_when_announced(name, announce_through,
                           [this, request, info]() mutable noexcept {
                             if (fuse_reply_open(request->take(), &info) != 0) {
                               drop(info.fh);
                             }
                           });
    } catch (...) {
      request->reply_error(EIO);
    }
  }
  void open(fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi) {
    if ((fi->flags & O_ACCMODE) != O_RDONLY) {
      if (!is_self_request(req)) {
        fuse_reply_err(req, EACCES);
        return;
      }
      fi->direct_io = 1;
      fuse_reply_open(req, fi);
      return;
    }
    auto name = path(ino);
    auto caller = static_cast<std::uint32_t>(fuse_req_ctx(req)->pid);
    auto request = std::make_shared<Request>(req, m_request_stop.get_token());
    // Ownership has passed to Request: errors below must not trigger a second
    // reply.
    try {
      stdexec::spawn(
          stdexec::starts_on(
              m_file_io.get_scheduler(),
              open_file(request, ino, std::move(name), *fi, caller)) |
              stdexec::upon_error([](const std::exception_ptr&) noexcept {}),
          m_requests.get_token());
    } catch (...) {
      request.reset();  // The final request owner supplies a failure reply.
    }
  }
  exec::task<void> read_file(std::shared_ptr<Request> request,
                             std::shared_ptr<const OpenedFile> file,
                             std::filesystem::path name,
                             size_t size,
                             off_t offset) {
    try {
      std::expected<std::string, std::error_code> bytes =
          co_await stdexec::write_env(
              file ? file->read(offset, size)
                   : DirectoryTreeUtil::read_range(m_tree, name, offset, size),
              stdexec::prop{stdexec::get_stop_token,
                            request->stop.get_token()});
      if (!bytes) {
        request->reply_error(to_errno(bytes.error()));
      } else {
        fuse_reply_buf(request->take(), bytes->data(),
                       std::min(size, bytes->size()));
      }
    } catch (...) {
      request->reply_error(EIO);
    }
  }
  // NOLINTBEGIN(bugprone-easily-swappable-parameters): libfuse callback
  // signature.
  void read(fuse_req_t req,
            fuse_ino_t ino,
            size_t size,
            off_t offset,
            fuse_file_info* info) {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    std::shared_ptr<const OpenedFile> file = opened_file_of(info->fh);
    std::filesystem::path name;
    if (!file) {
      name = info->fh ? file_handle(info->fh).path : path(ino);
    }
    auto request = std::make_shared<Request>(req, m_request_stop.get_token());
    try {
      stdexec::spawn(
          stdexec::starts_on(m_file_io.get_scheduler(),
                             read_file(request, std::move(file),
                                       std::move(name), size, offset)) |
              stdexec::upon_error([](const std::exception_ptr&) noexcept {}),
          m_requests.get_token());
    } catch (...) {
      request.reset();  // The final request owner supplies a failure reply.
    }
  }
  void write(fuse_req_t req,
             fuse_ino_t,
             const char*,
             size_t size,
             off_t,
             fuse_file_info*) {
    if (!is_self_request(req)) {
      fuse_reply_err(req, EACCES);
    } else {
      fuse_reply_write(req, size);
    }
  }
  using Directory = FileHandle;
  // The listing is taken here, once the tree gives it, and read back by
  // readdir().
  void opendir(fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi) {
    std::filesystem::path name = path(ino);
    // A build depends on the entries of a directory it lists.
    ListSender listing = m_tree.ls(name, context_of(req));
    answer_with(
        req, std::move(listing),
        [this, name = std::move(name), info = *fi](
            fuse_req_t ready,
            const std::expected<std::vector<TreeEntry>, std::error_code>&
                entries) mutable { list(ready, name, entries, &info); });
  }
  void list(
      fuse_req_t req,
      const std::filesystem::path& name,
      const std::expected<std::vector<TreeEntry>, std::error_code>& entries,
      fuse_file_info* fi) {
    if (!entries) {
      fuse_reply_err(req, to_errno(entries.error()));
      return;
    }
    auto directory = std::make_unique<Directory>();
    directory->path = name;
    directory->names = {".", ".."};
    for (const auto& item : *entries) {
      directory->names.push_back(item.name.string());
      remember(name / item.name,
               std::holds_alternative<DirectoryInfo>(item.info));
    }
    fi->fh = retain(std::move(directory));
    if (fuse_reply_open(req, fi) != 0) {
      drop(fi->fh);
    }
  }
  // NOLINTBEGIN(bugprone-easily-swappable-parameters): libfuse callback
  // signature.
  void readdir(fuse_req_t req,
               fuse_ino_t,
               size_t size,
               off_t offset,
               fuse_file_info* fi) {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    const auto& names = file_handle(fi->fh).names;
    std::string buffer(size, '\0');
    size_t used = 0;
    for (auto i = static_cast<size_t>(offset); i < names.size(); ++i) {
      const struct stat info {};
      const size_t count =
          fuse_add_direntry(req, buffer.data() + used, size - used,
                            names[i].c_str(), &info, static_cast<off_t>(i + 1));
      if (count > size - used) {
        break;
      }
      used += count;
    }
    fuse_reply_buf(req, buffer.data(), used);
  }
  void releasedir(fuse_req_t req, fuse_ino_t, fuse_file_info* fi) {
    drop(fi->fh);
    fuse_reply_err(req, 0);
  }
  void create(fuse_req_t req,
              fuse_ino_t parent,
              const char* name,
              mode_t,
              fuse_file_info* fi) {
    const auto relative = path(parent, name);
    if (!end_pretence(req, relative, Pretence::absent)) {
      fuse_reply_err(req, EACCES);
      return;
    }
    fi->direct_io = 1;
    entry(req, relative, *fi);
  }
  void mknod(fuse_req_t req,
             fuse_ino_t parent,
             const char* name,
             mode_t,
             dev_t) {
    const auto relative = path(parent, name);
    if (!end_pretence(req, relative, Pretence::absent)) {
      fuse_reply_err(req, EACCES);
      return;
    }
    entry(req, relative);
  }
  void mkdir(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t) {
    const auto relative = path(parent, name);
    if (!end_pretence(req, relative, Pretence::absent)) {
      fuse_reply_err(req, EACCES);
      return;
    }
    entry(req, relative);
  }
  void unlink(fuse_req_t req, fuse_ino_t parent, const char* name) {
    fuse_reply_err(req,
                   end_pretence(req, path(parent, name), Pretence::present_file)
                       ? 0
                       : EACCES);
  }
  void rmdir(fuse_req_t req, fuse_ino_t parent, const char* name) {
    fuse_reply_err(
        req, end_pretence(req, path(parent, name), Pretence::present_directory)
                 ? 0
                 : EACCES);
  }

  // What the notifier's own requests should be told about @a path.
  [[nodiscard]] Pretence pretence_for(const std::filesystem::path& path) {
    const std::lock_guard<std::mutex> lock(m_pretence_mutex);
    return path == m_pretence_path ? m_pretence : Pretence::none;
  }

  // Pretends, to the notifier alone, that @a path is in state @a pretence.
  void pretend(const std::filesystem::path& path, Pretence pretence) {
    const std::lock_guard<std::mutex> lock(m_pretence_mutex);
    m_pretence_path = path;
    m_pretence = pretence;
  }

  // Ends the pretence if it is the notifier asking about the path it is
  // pretending @a expected for, and reports whether it was.
  bool end_pretence(fuse_req_t req,
                    const std::filesystem::path& relative,
                    Pretence expected) {
    if (!is_self_request(req)) {
      return false;
    }
    const std::lock_guard<std::mutex> lock(m_pretence_mutex);
    if (m_pretence != expected || m_pretence_path != relative) {
      return false;
    }
    m_pretence = Pretence::none;
    return true;
  }

  // Records an entry the kernel has seen through us.
  void remember(const std::filesystem::path& path, bool is_directory) {
    const std::lock_guard<std::mutex> lock(m_known_mutex);
    m_known.insert_or_assign(m_pool.intern(path), is_directory);
  }

  // Queues a tree change for the notifier, starting a pass if none is under
  // way.
  //
  // Runs on whichever thread the tree notifies from, so it does no I/O. A
  // poke writes into our own mount and blocks until the FUSE loop has
  // serviced it, which is not something to make the tree's watcher wait on:
  // stall that thread and its own event queue is what overflows.
  void on_tree_changed(const DirectoryTreeDiff& diff) {
    // Worked out before the lock, as it allocates.
    const Changes changes =
        diff.everything_dirty ? Changes() : to_changes(diff);
    const std::lock_guard<std::mutex> lock(m_notify_mutex);
    // Under the same lock as the queueing below, so that every generation
    // there is of a file is either announced or on its way to it - so only
    // what is announced gets one.
    if (diff.everything_dirty) {
      m_everything_generation = ++m_clock;
      m_generations.clear();
    } else {
      for (const auto& [path, kind] : changes) {
        m_generations.insert_or_assign(m_pool.intern(path), ++m_clock);
      }
    }
    if (m_stopping) {
      return;
    }
    if (diff.everything_dirty) {
      m_everything_dirty = true;
    } else {
      merge_changes(m_pending, changes);
    }
    start_notifying();
  }

  // The newest generation of @a path announced so far.
  // @pre m_notify_mutex is held.
  [[nodiscard]] std::uint64_t announced(
      const std::filesystem::path& path) const {
    return std::max(
        m_announced_everything,
        newest_at_or_above(m_announced, m_pool.longest_prefix(path)));
  }

  // Calls @a reply, to an open of generation @a generation of @a path, now -
  // or once the notifier has announced that generation, if it has yet to.
  // Announcing a change opens the file for writing through the mount (see
  // poke()), and the kernel refuses to run a file that is open for writing,
  // so a program started from this open must not overlap that write. The wait
  // always ends: every generation comes from a change that queued its
  // announcement under the same lock.
  void reply_when_announced(const std::filesystem::path& path,
                            std::uint64_t generation,
                            std::move_only_function<void()> reply) {
    {
      const std::lock_guard<std::mutex> lock(m_notify_mutex);
      if (!m_stopping && generation > announced(path)) {
        m_held_opens.push_back({.path = path,
                                .generation = generation,
                                .reply = std::move(reply)});
        start_notifying();
        return;
      }
    }
    reply();
  }

  // Records that the notifier has announced generation @a generation of
  // @a path, or of everything if @a path is empty, and takes the held opens
  // that were waiting for it.
  // @pre m_notify_mutex is held.
  std::vector<HeldOpen> mark_announced(std::optional<Path> path,
                                       std::uint64_t generation) {
    if (path) {
      std::uint64_t& announced_so_far = m_announced[*path];
      announced_so_far = std::max(announced_so_far, generation);
    } else {
      m_announced_everything = std::max(m_announced_everything, generation);
    }
    std::vector<HeldOpen> ready;
    std::erase_if(m_held_opens, [&](HeldOpen& open) {
      if (open.generation > announced(open.path)) {
        return false;
      }
      ready.push_back(std::move(open));
      return true;
    });
    return ready;
  }

  // Starts a pass announcing the queued changes, unless one is under way or we
  // are stopping. A pass that cannot be started is retried by the next change.
  // @pre m_notify_mutex is held.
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

  // One pass of the notifier: pokes each affected path in turn until nothing
  // is queued, then stands down.
  void notify_pending() noexcept {
    MB_TRACE_SCOPE("vfs", "notify");
    // Claimed for the whole pass rather than per write: only one pass runs at
    // a time, and this thread runs nothing else meanwhile, so a request
    // carrying this tid is ours by construction (see is_self_request).
    m_notifier_tid.store(::gettid(), std::memory_order_relaxed);

    std::unique_lock<std::mutex> lock(m_notify_mutex);
    // Best-effort: a change dropped for want of memory goes unannounced, as
    // one a watcher's own queue overflows on does.
    try {
      while (!m_stopping && (m_everything_dirty || !m_pending.empty())) {
        Changes batch;
        std::optional<std::uint64_t> everything;
        if (m_everything_dirty) {
          everything = m_clock;
          // The tree lost track of what changed, so everything we have handed
          // out could be stale. Announce the paths we know the kernel has seen
          // rather than walking the mount: an enumeration of our own
          // mountpoint would re-enter the FUSE callbacks from here and wait on
          // a loop that is waiting on us.
          m_everything_dirty = false;
          m_pending.clear();
          const std::lock_guard<std::mutex> known_lock(m_known_mutex);
          for (const auto& [path, is_directory] : m_known) {
            batch.emplace(path.native(), ChangeKind::modified);
          }
        } else {
          batch = std::exchange(m_pending, {});
        }
        // What each announcement covers: every change to a path moved its
        // generation on before queueing it, under this lock.
        // The batch stays unchanged through both passes.
        std::vector<std::pair<Path, std::uint64_t>> generations;
        generations.reserve(batch.size());
        for (const auto& [path, kind] : batch) {
          const Path key = m_pool.intern(path);
          generations.emplace_back(key, own_generation_locked(key));
        }

        // Unlocked for the announcements themselves, so a change arriving
        // mid-batch simply queues up for the next round.
        lock.unlock();
        auto next = generations.begin();
        for (const auto& [path, kind] : batch) {
          const auto [key, generation] = *next++;
          announce(path, kind);
          lock.lock();
          std::vector<HeldOpen> ready = mark_announced(key, generation);
          lock.unlock();
          for (HeldOpen& open : ready) {
            open.reply();
          }
        }
        lock.lock();
        if (everything) {
          std::vector<HeldOpen> ready =
              mark_announced(std::nullopt, *everything);
          lock.unlock();
          for (HeldOpen& open : ready) {
            open.reply();
          }
          lock.lock();
        }
      }
    } catch (...) {  // NOLINT(bugprone-empty-catch)
      if (!lock.owns_lock()) {
        lock.lock();
      }
    }

    // Every change queued by now has been announced, so nothing should still
    // be held; anything that is - its announcement lost to a failure above -
    // waits no longer.
    std::vector<HeldOpen> held = std::exchange(m_held_opens, {});

    // Released before the next pass can start, which only this lets happen.
    m_notifier_tid.store(0, std::memory_order_relaxed);
    m_notifying = false;
    lock.unlock();
    for (HeldOpen& open : held) {
      open.reply();
    }
  }

  // Makes the kernel raise the inotify event that describes one change. FUSE
  // has no way to announce a change directly: the kernel raises an event only
  // for an operation that really passes through the VFS. So the notifier
  // performs the operation itself, through the mount, and the callbacks above
  // let exactly that request through.
  //
  // Every changed path is announced, whether or not the kernel has seen it: a
  // watch on its directory reports changes to children nothing has looked up.
  void announce(const std::filesystem::path& path, ChangeKind kind) {
    // Nobody's look, so told what is there now, never made to wait.
    const std::expected<EntryInfo, std::error_code> status =
        DirectoryTreeUtil::status(m_tree, path);
    if (!status.has_value()) {
      announce_removal(path);
    } else if (kind == ChangeKind::added) {
      announce_creation(path, std::holds_alternative<DirectoryInfo>(*status));
    } else if (std::holds_alternative<FileInfo>(*status)) {
      poke(path);
    }
    // A directory that changed without being added has nothing a watcher can
    // be told: its own events are its children's.
  }

  // Raises IN_CREATE on the parent by creating @a path through the mount. The
  // tree already holds it, so the notifier's lookup is told it is absent;
  // otherwise the kernel would refuse to create what already exists.
  void announce_creation(const std::filesystem::path& path, bool is_directory) {
    const std::filesystem::path mounted = m_mountpoint / path;
    pretend(path, Pretence::absent);
    // Best effort, like poke(): if the kernel refuses, a watcher simply learns
    // of the entry the next time it looks.
    if (is_directory) {
      static_cast<void>(::mkdir(mounted.c_str(), 0555));
    } else {
      static_cast<void>(::mknod(mounted.c_str(), k_file_mode, 0));
    }
    pretend(path, Pretence::none);
    remember(path, is_directory);
  }

  // Raises IN_DELETE on the parent by removing @a path through the mount. The
  // tree no longer holds it, so the notifier's lookup is told it is still
  // there, as whatever the kernel last saw it as.
  void announce_removal(const std::filesystem::path& path) {
    std::optional<bool> is_directory;
    {
      // Forgotten either way, so a path that comes back is re-learned by the
      // lookup that finds it.
      const std::lock_guard<std::mutex> lock(m_known_mutex);
      if (const auto key = m_pool.find(path); key) {
        if (const auto it = m_known.find(*key); it != m_known.end()) {
          is_directory = it->second;
          m_known.erase(it);
        }
      }
    }
    // Something the kernel never saw has no dentry and nothing watching it by
    // name, and something whose parent went too is covered by that parent's
    // own removal.
    if (!is_directory.has_value() ||
        !DirectoryTreeUtil::status(m_tree, path.parent_path()).has_value()) {
      return;
    }

    const std::filesystem::path mounted = m_mountpoint / path;
    if (*is_directory) {
      pretend(path, Pretence::present_directory);
      static_cast<void>(::rmdir(mounted.c_str()));
    } else {
      pretend(path, Pretence::present_file);
      static_cast<void>(::unlink(mounted.c_str()));
    }
    pretend(path, Pretence::none);
  }

  // Makes the kernel raise IN_MODIFY for one changed file, by opening it
  // through the mount and writing a byte that op_write throws away.
  void poke(const std::filesystem::path& path) {
    const std::filesystem::path mounted = m_mountpoint / path;
    const int fd = ::open(mounted.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
      return;
    }
    // A (void) cast does not silence warn_unused_result on GCC, so the result
    // is bound and discarded the way handle_signal does it. Nothing here could
    // act on a failed write anyway: the poke is best effort.
    const ssize_t written =
        ::write(fd, k_fake_write_contents.data(), k_fake_write_contents.size());
    static_cast<void>(written);
    ::close(fd);
  }
};

VirtualFileSystem::VirtualFileSystem(
    const DirectoryTree& tree,
    const std::filesystem::path& mountpoint,
    exec::static_thread_pool::scheduler scheduler)
    : m_impl(std::make_unique<Impl>(tree, mountpoint, scheduler)) {}

VirtualFileSystem::~VirtualFileSystem() = default;

}  // namespace makebelieve
