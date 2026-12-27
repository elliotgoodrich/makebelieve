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
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <format>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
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

// The error errno holds, or an I/O error if a failure left it unset.
std::error_code last_error() {
  return {errno != 0 ? errno : EIO, std::system_category()};
}

// Replies to @a req with the errno for the exception being handled.
void reply_current_exception(fuse_req_t req) noexcept {
  try {
    throw;
  } catch (const std::bad_alloc&) {
    fuse_reply_err(req, ENOMEM);
  } catch (const std::system_error& e) {
    fuse_reply_err(req, to_errno(e.code()));
  } catch (...) {
    fuse_reply_err(req, EIO);
  }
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
  constexpr std::string_view k_field = "\nTgid:";
  const std::size_t field = contents->find(k_field);
  if (field == std::string::npos) {
    return std::unexpected(std::make_error_code(std::errc::bad_message));
  }
  return static_cast<std::uint32_t>(
      std::strtoul(contents->c_str() + field + k_field.size(), nullptr, 10));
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

bool is_directory(const EntryInfo& entry) {
  return std::holds_alternative<DirectoryInfo>(entry);
}

// Converts an EntryInfo mtime to the timespec a struct stat carries.
timespec to_timespec(std::chrono::file_clock::time_point time) {
  const auto since_epoch =
      std::chrono::clock_cast<std::chrono::system_clock>(time)
          .time_since_epoch();
  const auto seconds = std::chrono::floor<std::chrono::seconds>(since_epoch);
  return {
      .tv_sec = static_cast<time_t>(seconds.count()),
      .tv_nsec = static_cast<long>(
          std::chrono::nanoseconds(since_epoch - seconds).count()),
  };
}

// What the kernel is told of @a entry, served as inode @a ino.
struct stat attributes(const EntryInfo& entry, fuse_ino_t ino) {
  struct stat out {};
  out.st_ino = ino;
  if (const auto* file = std::get_if<FileInfo>(&entry)) {
    out.st_mode = k_file_mode;
    out.st_nlink = 1;
    out.st_size = static_cast<off_t>(file->size);
  } else {
    out.st_mode = S_IFDIR | 0555;
    out.st_nlink = 2;
  }
  out.st_mtim = to_timespec(
      std::visit([](const auto& info) { return info.mtime; }, entry));
  out.st_atim = out.st_mtim;
  out.st_ctim = out.st_mtim;
  return out;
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

}  // namespace

// libfuse provider over a DirectoryTree.
class VirtualFileSystem::Impl {
  // One row per open being served at once, so a reader's whole request - the
  // build it waits for included - reads as one worker rather than as whichever
  // FUSE thread happened to take it.
  mutable TraceLanePool m_reader_lanes{"reader"};

  const DirectoryTree& m_tree;
  std::filesystem::path m_mountpoint;

  // Where notifier passes run.
  exec::static_thread_pool::scheduler m_scheduler;
  fuse_session* m_fuse = nullptr;
  std::thread m_loop;
  stdexec::inplace_stop_source m_request_stop;
  stdexec::counting_scope m_requests;
  IoContext m_file_io;

  // What the kernel holds open: a file, which all its reads are served from, or
  // the names listed in a directory. Owned here, as an unmount may discard
  // kernel handles without sending release callbacks.
  struct Handle {
    std::shared_ptr<const OpenedFile> file;
    std::vector<std::string> names;
  };
  std::mutex m_handle_mutex;
  std::uint64_t m_last_handle = 0;
  std::unordered_map<std::uint64_t, Handle> m_handles;

  // Each name's inode as of its latest lookup. A file's inode becomes one
  // version of it once an open has read it, as a file a build replaces on disk
  // is: when the file moves on, its name gets a new inode, and the old one
  // serves its version to whoever still has it - a running program, a mapping,
  // a reader part way through - until the kernel forgets it.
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
  std::mutex m_inode_mutex;
  fuse_ino_t m_last_inode = FUSE_ROOT_ID;
  std::unordered_map<Path, fuse_ino_t> m_ids{{Path{}, FUSE_ROOT_ID}};
  std::unordered_map<fuse_ino_t, Node> m_nodes{
      {FUSE_ROOT_ID, Node{.path = {}, .lookups = 1}}};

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
  Path m_pretence_path;
  Pretence m_pretence = Pretence::none;

  // Guards everything from here to m_held_opens.
  std::mutex m_notify_mutex;

  // The number of the latest change to each path, its generation. A change to a
  // directory is one to all beneath it, so a change to everything is one to the
  // root.
  std::uint64_t m_clock = 0;
  std::unordered_map<Path, std::uint64_t> m_generations;
  // The newest generation of each path the notifier has announced.
  std::unordered_map<Path, std::uint64_t> m_announced;

  // The changes waiting for the notifier, and whether a pass of it is under
  // way. A path changed repeatedly is announced once per pass, and
  // m_everything_dirty supersedes the lot.
  struct Change {
    // Whether the path came or went, rather than being written. Dominates when
    // the two coalesce: a watcher that never heard of the new name only makes
    // sense of an IN_CREATE.
    bool added = false;
    std::uint64_t generation = 0;
  };
  std::unordered_map<Path, Change> m_pending;
  bool m_everything_dirty = false;
  bool m_stopping = false;
  bool m_notifying = false;

  // Replies to opens held back until a generation of their file has been
  // announced (see reply_when_announced()).
  struct HeldOpen {
    Path path;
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
  // Only creates the mountpoint, so that the destructor cleans up after a
  // mount() that throws.
  Impl(const DirectoryTree& tree,
       const std::filesystem::path& mountpoint,
       exec::static_thread_pool::scheduler scheduler)
      // Absolute, because the notifier reopens paths beneath it for as long
      // as the mount lives, by which time the process's working directory may
      // have moved on from whatever made a relative path meaningful.
      : m_tree(tree),
        m_mountpoint(std::filesystem::absolute(mountpoint)),
        m_scheduler(scheduler) {
    create_mountpoint(m_mountpoint);
  }

  void mount() {
    const fuse_lowlevel_ops operations = {
        .lookup = bridge<&Impl::lookup>,
        .forget = &Impl::forget,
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
        .releasedir = bridge<&Impl::release>,
    };
    auto name = std::to_array("makebelieve");
    char* argv = name.data();
    fuse_args args = FUSE_ARGS_INIT(1, &argv);
    m_fuse = fuse_session_new(&args, &operations, sizeof(operations), this);
    const std::error_code session_error = last_error();
    fuse_opt_free_args(&args);
    if (!m_fuse) {
      throw std::system_error(session_error, "fuse_session_new");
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
          last_error(),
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
      const std::lock_guard lock(m_notify_mutex);
      m_stopping = true;
    }
    stdexec::sync_wait(m_notifications.join());

    // Nothing more will be announced, so nothing more is worth waiting for.
    for (HeldOpen& open : m_held_opens) {
      open.reply();
    }

    if (m_fuse) {
      m_request_stop.request_stop();
      stdexec::sync_wait(m_requests.join());
      fuse_session_exit(m_fuse);
      fuse_session_unmount(m_fuse);
      if (m_loop.joinable()) {
        m_loop.join();
      }
      fuse_session_destroy(m_fuse);
    }

    // An ordinary empty directory again, which our constructor made. Not
    // removed recursively: if the unmount silently failed we must not delete
    // through the live mount.
    std::error_code ignored;
    std::filesystem::remove(m_mountpoint, ignored);
  }

  Impl(const Impl&) = delete;
  Impl& operator=(const Impl&) = delete;
  Impl(Impl&&) = delete;
  Impl& operator=(Impl&&) = delete;

 private:
  // The libfuse callback that calls Member, replying with any exception.
  template <auto Member>
  struct Bridge;
  template <class... Args, void (Impl::*Member)(fuse_req_t, Args...)>
  struct Bridge<Member> {
    static void call(fuse_req_t req, Args... args) noexcept {
      try {
        (static_cast<Impl*>(fuse_req_userdata(req))->*Member)(req, args...);
      } catch (...) {
        reply_current_exception(req);
      }
    }
  };
  template <auto Member>
  static constexpr auto bridge = Bridge<Member>::call;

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
    struct Stop {
      Request* self;
      void operator()() const noexcept { self->cancel(ECANCELED); }
    };
    std::optional<stdexec::inplace_stop_callback<Stop>> shutdown;

    explicit Request(fuse_req_t request) : req(request) {}
    ~Request() { reply_error(ECANCELED); }

    void cancel(int error) noexcept {
      int none = 0;
      cancellation.compare_exchange_strong(none, error);
      stop.request_stop();
    }
    // Cancels this on a kernel interrupt or a stop of @a token, including one
    // that came first, unless it has been replied to already.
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
    // Unregisters the interrupt callback and hands over the reply, or null if
    // it has been taken already.
    fuse_req_t take() {
      const std::lock_guard lock(mutex);
      if (req) {
        fuse_req_interrupt_func(req, nullptr, nullptr);
      }
      return std::exchange(req, nullptr);
    }
    void reply_error(int error) {
      // Taken before inspecting the cause of a cancellation, which is final
      // only then. Also handles a stopped sender, whose coroutine never
      // reaches a reply.
      if (fuse_req_t request = take()) {
        const bool interrupted =
            error == ECANCELED && cancellation.load() == EINTR;
        fuse_reply_err(request, interrupted ? EINTR : error);
      }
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
            if (fuse_req_t ready = request->take()) {
              try {
                answer(ready, *outcome);
              } catch (...) {
                reply_current_exception(ready);
              }
            }
          });
    } catch (...) {
      return;  // The final request owner supplies a failure reply.
    }
    // Only now, so an answer given at once costs no interrupt registration.
    request->watch(m_request_stop.get_token());
  }

  // Replies to @a req from the coroutine @a make_task(request) returns, run on
  // a file I/O thread, or with EIO if that throws.
  template <std::invocable<std::shared_ptr<Request>> MakeTask>
  void reply_from_task(fuse_req_t req, MakeTask make_task) {
    const auto request = std::make_shared<Request>(req);
    // Ownership has passed to Request: errors below must not trigger a second
    // reply.
    try {
      request->watch(m_request_stop.get_token());
      stdexec::spawn(
          stdexec::starts_on(m_file_io.get_scheduler(), make_task(request)) |
              stdexec::upon_error(
                  [request](const std::exception_ptr&) noexcept {
                    request->reply_error(EIO);
                  }),
          m_requests.get_token());
    } catch (...) {  // NOLINT(bugprone-empty-catch)
      // The final request owner supplies a failure reply.
    }
  }

  bool is_self_request(fuse_req_t req) const {
    const auto writer = m_notifier_tid.load(std::memory_order_relaxed);
    return writer && fuse_req_ctx(req)->pid == writer;
  }

  // Who @a req looks on behalf of, for the tree to tell what it depends on. The
  // notifier's own requests are nobody's, so never wait: they are told what is
  // there now, whatever that is.
  OpenContext context_of(fuse_req_t req) const {
    if (is_self_request(req)) {
      return {};
    }
    return {.requester_pid =
                static_cast<std::uint32_t>(fuse_req_ctx(req)->pid)};
  }

  std::uint64_t retain(Handle handle) {
    const std::lock_guard lock(m_handle_mutex);
    m_handles.emplace(++m_last_handle, std::move(handle));
    return m_last_handle;
  }

  // The handle @a id, which the kernel keeps until it has no more requests of
  // it to make.
  const Handle& handle(std::uint64_t id) {
    const std::lock_guard lock(m_handle_mutex);
    return m_handles.at(id);
  }

  // May run after fuse_reply_open has consumed the request. Never unwind into
  // the bridge and cause a second reply if cleanup cannot take its lock.
  void drop(std::uint64_t id) noexcept {
    const std::lock_guard lock(m_handle_mutex);
    m_handles.erase(id);
  }

  void release(fuse_req_t req, fuse_ino_t, fuse_file_info* info) {
    drop(info->fh);
    fuse_reply_err(req, 0);
  }

  // The inode @a key is now, given that it is now @a entry. Its inode so far,
  // unless an open has fixed that to a version of the file it has since moved
  // on from.
  //
  // Lookup references belong to the kernel. Open handles own their content
  // separately, so forgetting a lookup never invalidates an existing handle.
  fuse_ino_t inode(const Path& key, const EntryInfo& entry) {
    const auto* file = std::get_if<FileInfo>(&entry);
    const std::uint64_t generation = file ? generation_of(key) : 0;
    const std::lock_guard lock(m_inode_mutex);
    if (const auto it = m_ids.find(key); it != m_ids.end()) {
      Node& node = m_nodes.at(it->second);
      if (!node.opened || (file && node.generation == generation &&
                           same(*node.opened, *file))) {
        ++node.lookups;
        return it->second;
      }
    }
    // The node first, so that m_ids never names a missing one.
    const fuse_ino_t id = ++m_last_inode;
    m_nodes.emplace(id, Node{.path = key, .lookups = 1});
    m_ids.insert_or_assign(key, id);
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
    const auto found = m_nodes.find(ino);
    if (found == m_nodes.end()) {
      return current;
    }
    Node& node = found->second;
    if (!node.opened) {
      node.opened = info;
      node.generation = generation;
    } else if (std::shared_ptr<const OpenedFile> held = node.file.lock()) {
      return held;
    } else if (node.generation != generation || !same(*node.opened, info)) {
      return nullptr;
    }
    node.file = current;
    return current;
  }

  Path path(fuse_ino_t ino) {
    const std::lock_guard lock(m_inode_mutex);
    return m_nodes.at(ino).path;
  }

  // Inode numbers and lookup counts share a platform integer type.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  void forget_inode(fuse_ino_t ino, std::uint64_t count) noexcept {
    const std::lock_guard lock(m_inode_mutex);
    const auto found = m_nodes.find(ino);
    if (found == m_nodes.end() || ino == FUSE_ROOT_ID) {
      return;
    }
    Node& node = found->second;
    node.lookups -= std::min(count, node.lookups);
    if (node.lookups == 0) {
      // The name may have a newer inode by now, which stays.
      if (const auto it = m_ids.find(node.path);
          it != m_ids.end() && it->second == ino) {
        m_ids.erase(it);
      }
      m_nodes.erase(found);
    }
  }

  // Forget has no error reply. Bypass the exception-to-errno bridge, and keep
  // reference cleanup non-throwing, including after a failed entry reply.
  static void forget(fuse_req_t req,
                     fuse_ino_t ino,
                     std::uint64_t count) noexcept {
    static_cast<Impl*>(fuse_req_userdata(req))->forget_inode(ino, count);
    fuse_reply_none(req);
  }

  // Calls @a answer(req, info) with what is at @a relative once the tree says,
  // or replies to @a req with the error if nothing is.
  template <std::invocable<fuse_req_t, const EntryInfo&> Answer>
  void with_info(fuse_req_t req, const Path& relative, Answer answer) {
    const Pretence pretence =
        is_self_request(req) ? pretence_for(relative) : Pretence::none;
    if (pretence == Pretence::absent) {
      fuse_reply_err(req, ENOENT);
      return;
    }
    answer_with(
        req, m_tree.status(relative, context_of(req)),
        [this, relative, pretence, answer = std::move(answer)](
            fuse_req_t ready,
            const std::expected<EntryInfo, std::error_code>& found) mutable {
          if (found) {
            // Every watch starts with a lookup, and entry caching is off, so
            // every such lookup lands here.
            remember(relative, is_directory(*found));
            answer(ready, *found);
            return;
          }
          // Made up only while the path really is gone. One recreated since its
          // removal was queued shares the kernel's inode with it, so made-up
          // attributes - a size of 0 - would be what everyone else read too.
          switch (pretence) {
            case Pretence::present_file:
              answer(ready, FileInfo{});
              break;
            case Pretence::present_directory:
              answer(ready, DirectoryInfo{});
              break;
            default:
              fuse_reply_err(ready, to_errno(found.error()));
          }
        });
  }

  // Replies to @a req with the entry @a name, once the tree says what it is.
  void entry(fuse_req_t req, const Path& name) {
    with_info(req, name, [this, name](fuse_req_t ready, const EntryInfo& info) {
      fuse_entry_param value{};
      value.ino = inode(name, info);
      value.generation = 1;
      value.attr = attributes(info, value.ino);
      if (fuse_reply_entry(ready, &value) != 0) {
        forget_inode(value.ino, 1);
      }
    });
  }

  void lookup(fuse_req_t req, fuse_ino_t parent, const char* name) {
    if (const std::optional<Path> child =
            m_tree.lookup(path(parent), name, context_of(req))) {
      entry(req, *child);
    } else {
      fuse_reply_err(req, ENOENT);
    }
  }

  // The version of the file an inode or handle is fixed to, if it is, or
  // otherwise the tree as it is now.
  void getattr(fuse_req_t req, fuse_ino_t ino, fuse_file_info* info) {
    const auto reply = [ino](fuse_req_t ready, const EntryInfo& entry) {
      const struct stat value = attributes(entry, ino);
      fuse_reply_attr(ready, &value, 0);
    };
    // The notifier's own opens have no handle.
    if (info && info->fh) {
      if (const auto file = handle(info->fh).file) {
        const std::expected<FileInfo, std::error_code> now = file->stat();
        if (now) {
          reply(req, *now);
        } else {
          fuse_reply_err(req, to_errno(now.error()));
        }
        return;
      }
    }
    std::unique_lock lock(m_inode_mutex);
    const Node node = m_nodes.at(ino);
    lock.unlock();
    if (node.opened) {
      reply(req, *node.opened);
    } else {
      with_info(req, node.path, reply);
    }
  }

  // Opens @a ino, named @a name, to be read: waits for the tree to settle the
  // file, takes the version of it this inode serves, and replies once that
  // version has been announced.
  exec::task<void> open_file(std::shared_ptr<Request> request,
                             fuse_ino_t ino,
                             Path name,
                             fuse_file_info info,
                             std::uint32_t caller) {
    TraceAsyncScope trace;
    if (g_tracer) {
      trace.open(m_reader_lanes, calling_process(caller), name);
    }
    // A change during open may follow the capture of the handle, even
    // when both versions have identical attributes. In that case a fresh
    // lookup must use a fresh inode. Wait for announcements through the
    // end of open as well, including any build this open started.
    const std::uint64_t generation = generation_of(name);
    std::expected<std::shared_ptr<const OpenedFile>, std::error_code> opened =
        co_await stdexec::write_env(
            m_tree.open(name, OpenContext{.requester_pid = caller,
                                          .trace_lane = trace.lane()}),
            stdexec::prop{stdexec::get_stop_token, request->stop.get_token()});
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
    info.fh = retain({.file = std::move(version), .names = {}});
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
  }

  void open(fuse_req_t req, fuse_ino_t ino, fuse_file_info* info) {
    if ((info->flags & O_ACCMODE) != O_RDONLY) {
      if (!is_self_request(req)) {
        fuse_reply_err(req, EACCES);
        return;
      }
      info->direct_io = 1;
      fuse_reply_open(req, info);
      return;
    }
    const Path name = path(ino);
    const auto caller = static_cast<std::uint32_t>(fuse_req_ctx(req)->pid);
    reply_from_task(req, [&](std::shared_ptr<Request> request) {
      return open_file(std::move(request), ino, name, *info, caller);
    });
  }

  static exec::task<void> read_file(std::shared_ptr<Request> request,
                                    std::shared_ptr<const OpenedFile> file,
                                    size_t size,
                                    off_t offset) {
    const std::expected<std::string, std::error_code> bytes =
        co_await stdexec::write_env(
            file->read(offset, size),
            stdexec::prop{stdexec::get_stop_token, request->stop.get_token()});
    if (!bytes) {
      request->reply_error(to_errno(bytes.error()));
    } else {
      fuse_reply_buf(request->take(), bytes->data(),
                     std::min(size, bytes->size()));
    }
  }

  // NOLINTBEGIN(bugprone-easily-swappable-parameters): libfuse callback
  // signature.
  void read(fuse_req_t req,
            fuse_ino_t,
            size_t size,
            off_t offset,
            fuse_file_info* info) {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    // Only the notifier's own opens, which are for writing, have no file.
    const std::shared_ptr<const OpenedFile> file = handle(info->fh).file;
    reply_from_task(req, [&](std::shared_ptr<Request> request) {
      return read_file(std::move(request), file, size, offset);
    });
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

  // The listing is taken here, once the tree gives it, and read back by
  // readdir().
  void opendir(fuse_req_t req, fuse_ino_t ino, fuse_file_info* fi) {
    // A build depends on the entries of a directory it lists.
    answer_with(
        req, m_tree.ls(path(ino), context_of(req)),
        [this, info = *fi](
            fuse_req_t ready,
            const std::expected<std::vector<TreeEntry>, std::error_code>&
                entries) mutable {
          if (!entries) {
            fuse_reply_err(ready, to_errno(entries.error()));
            return;
          }
          std::vector<std::string> names{".", ".."};
          for (const TreeEntry& item : *entries) {
            names.emplace_back(item.path.filename());
            remember(item.path, is_directory(item.info));
          }
          info.fh = retain({.file = nullptr, .names = std::move(names)});
          if (fuse_reply_open(ready, &info) != 0) {
            drop(info.fh);
          }
        });
  }

  // NOLINTBEGIN(bugprone-easily-swappable-parameters): libfuse callback
  // signature.
  void readdir(fuse_req_t req,
               fuse_ino_t,
               size_t size,
               off_t offset,
               fuse_file_info* info) {
    // NOLINTEND(bugprone-easily-swappable-parameters)
    const std::vector<std::string>& names = handle(info->fh).names;
    std::string buffer(size, '\0');
    size_t used = 0;
    for (auto i = static_cast<size_t>(offset); i < names.size(); ++i) {
      const struct stat unknown {};
      const size_t count = fuse_add_direntry(
          req, buffer.data() + used, size - used, names[i].c_str(), &unknown,
          static_cast<off_t>(i + 1));
      if (count > size - used) {
        break;
      }
      used += count;
    }
    fuse_reply_buf(req, buffer.data(), used);
  }

  // The operations below only ever succeed for the notifier, on the path it is
  // pretending about. There is no create(): the kernel falls back on mknod(),
  // which refuses everyone else.
  void mknod(fuse_req_t req,
             fuse_ino_t parent,
             const char* name,
             mode_t,
             dev_t) {
    add_entry(req, parent, name);
  }
  void mkdir(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t) {
    add_entry(req, parent, name);
  }
  void unlink(fuse_req_t req, fuse_ino_t parent, const char* name) {
    remove_entry(req, parent, name, Pretence::present_file);
  }
  void rmdir(fuse_req_t req, fuse_ino_t parent, const char* name) {
    remove_entry(req, parent, name, Pretence::present_directory);
  }

  void add_entry(fuse_req_t req, fuse_ino_t parent, const char* name) {
    if (const std::optional<Path> added =
            end_pretence(req, parent, name, Pretence::absent)) {
      entry(req, *added);
    } else {
      fuse_reply_err(req, EACCES);
    }
  }
  void remove_entry(fuse_req_t req,
                    fuse_ino_t parent,
                    const char* name,
                    Pretence expected) {
    fuse_reply_err(req, end_pretence(req, parent, name, expected) ? 0 : EACCES);
  }

  // What the notifier's own requests should be told about @a path.
  [[nodiscard]] Pretence pretence_for(const Path& path) {
    const std::lock_guard lock(m_pretence_mutex);
    return path == m_pretence_path ? m_pretence : Pretence::none;
  }

  // Pretends, to the notifier alone, that @a path is in state @a pretence.
  void pretend(const Path& path, Pretence pretence) {
    const std::lock_guard lock(m_pretence_mutex);
    m_pretence_path = path;
    m_pretence = pretence;
  }

  // Ends the pretence if it is the notifier asking about the path it is
  // pretending @a expected for, and returns that path if it was.
  std::optional<Path> end_pretence(fuse_req_t req,
                                   fuse_ino_t parent,
                                   const char* name,
                                   Pretence expected) {
    if (!is_self_request(req)) {
      return std::nullopt;
    }
    std::optional<Path> child = Path::find(path(parent), name);
    const std::lock_guard lock(m_pretence_mutex);
    if (m_pretence != expected || child != m_pretence_path) {
      return std::nullopt;
    }
    m_pretence = Pretence::none;
    return child;
  }

  // Records an entry the kernel has seen through us.
  void remember(const Path& path, bool is_directory) {
    const std::lock_guard lock(m_known_mutex);
    m_known.insert_or_assign(path, is_directory);
  }

  // The newest of the generations in @a generations of @a path and of the
  // directories above it.
  [[nodiscard]] static std::uint64_t newest(
      const std::unordered_map<Path, std::uint64_t>& generations,
      const Path& path) {
    std::uint64_t result = 0;
    for (Path at = path;; at = at.parent()) {
      if (const auto it = generations.find(at); it != generations.end()) {
        result = std::max(result, it->second);
      }
      if (at.empty()) {
        return result;
      }
    }
  }

  // The generation of what is at @a path, which a change to it or to any
  // directory above it moves on.
  std::uint64_t generation_of(const Path& path) {
    const std::lock_guard lock(m_notify_mutex);
    return newest(m_generations, path);
  }

  // Queues a tree change for the notifier, starting a pass if none is under
  // way.
  //
  // Runs on whichever thread the tree notifies from, so it does no I/O. A
  // poke writes into our own mount and blocks until the FUSE loop has
  // serviced it, which is not something to make the tree's watcher wait on:
  // stall that thread and its own event queue is what overflows.
  void on_tree_changed(const DirectoryTreeDiff& diff) {
    const std::lock_guard lock(m_notify_mutex);
    // Generations move on under the same lock as the queueing, so that each is
    // either announced or on its way to it - so only what is announced gets
    // one. A directory whose entries changed is not: a watcher on it learns of
    // that from the entry's own event.
    if (diff.everything_dirty) {
      m_generations = {{Path{}, ++m_clock}};
      m_everything_dirty = true;
    }
    const auto queue = [this](const Path& path, bool added) {
      m_generations.insert_or_assign(path, ++m_clock);
      Change& change = m_pending[path];
      change.added |= added;
      change.generation = m_clock;
    };
    for (const Path& path : diff.changed_subtrees) {
      queue(path, true);
    }
    for (const Path& path : diff.changed_paths) {
      queue(path, false);
    }
    start_notifying();
  }

  // Calls @a reply, to an open of generation @a generation of @a path, now -
  // or once the notifier has announced that generation, if it has yet to.
  // Announcing a change opens the file for writing through the mount (see
  // poke()), and the kernel refuses to run a file that is open for writing,
  // so a program started from this open must not overlap that write. The wait
  // always ends: every generation comes from a change that queued its
  // announcement under the same lock.
  void reply_when_announced(const Path& path,
                            std::uint64_t generation,
                            std::move_only_function<void()> reply) {
    {
      const std::lock_guard lock(m_notify_mutex);
      if (!m_stopping && generation > newest(m_announced, path)) {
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
  // @a path, and replies to the held opens that were waiting for it.
  void mark_announced(const Path& path, std::uint64_t generation) {
    std::vector<HeldOpen> ready;
    {
      const std::lock_guard lock(m_notify_mutex);
      std::uint64_t& announced = m_announced[path];
      announced = std::max(announced, generation);
      std::erase_if(m_held_opens, [&](HeldOpen& open) {
        if (open.generation > newest(m_announced, open.path)) {
          return false;
        }
        ready.push_back(std::move(open));
        return true;
      });
    }
    for (HeldOpen& open : ready) {
      open.reply();
    }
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

  // Takes the queued changes. If the tree lost track of what changed,
  // everything we have handed out could be stale, so those are the paths we
  // know the kernel has seen. The mount is not walked for them: an enumeration
  // of our own mountpoint would re-enter the FUSE callbacks from here and wait
  // on a loop that is waiting on us.
  // @pre m_notify_mutex is held.
  std::unordered_map<Path, Change> take_pending() {
    if (std::exchange(m_everything_dirty, false)) {
      m_pending.clear();
      const std::lock_guard known_lock(m_known_mutex);
      for (const auto& [path, is_directory] : m_known) {
        // Its own generation, whatever may have changed above it, which is
        // announced in its own right.
        const auto own = m_generations.find(path);
        m_pending[path].generation =
            own != m_generations.end() ? own->second : m_generations.at(Path{});
      }
    }
    return std::exchange(m_pending, {});
  }

  // One pass of the notifier: pokes each affected path in turn until nothing
  // is queued, then stands down.
  void notify_pending() noexcept {
    MB_TRACE_SCOPE("vfs", "notify");
    // Claimed for the whole pass rather than per write: only one pass runs at
    // a time, and this thread runs nothing else meanwhile, so a request
    // carrying this tid is ours by construction (see is_self_request).
    m_notifier_tid.store(::gettid(), std::memory_order_relaxed);

    std::unique_lock lock(m_notify_mutex);
    // Best-effort: a change dropped for want of memory goes unannounced, as
    // one a watcher's own queue overflows on does.
    try {
      while (!m_stopping && (m_everything_dirty || !m_pending.empty())) {
        const bool everything = m_everything_dirty;
        const std::uint64_t latest = m_clock;
        const std::unordered_map<Path, Change> batch = take_pending();

        // Unlocked for the announcements themselves, so a change arriving
        // mid-batch simply queues up for the next round.
        lock.unlock();
        for (const auto& [path, change] : batch) {
          announce(path, change.added);
          mark_announced(path, change.generation);
        }
        if (everything) {
          mark_announced(Path{}, latest);
        }
        lock.lock();
      }
    } catch (...) {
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
  void announce(const Path& path, bool added) {
    // Nobody's look, so told what is there now, never made to wait. Whether an
    // added path came or went is settled here, by whether it still exists.
    const std::expected<EntryInfo, std::error_code> status =
        DirectoryTreeUtil::status(m_tree, path);
    if (!status) {
      announce_removal(path);
    } else if (added) {
      announce_creation(path, is_directory(*status));
    } else if (!is_directory(*status)) {
      poke(path);
    }
    // A directory that changed without being added has nothing a watcher can
    // be told: its own events are its children's.
  }

  // Raises IN_CREATE on the parent by creating @a path through the mount. The
  // tree already holds it, so the notifier's lookup is told it is absent;
  // otherwise the kernel would refuse to create what already exists.
  void announce_creation(const Path& path, bool is_directory) {
    const std::filesystem::path mounted = m_mountpoint / path.native();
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
  void announce_removal(const Path& path) {
    std::optional<bool> is_directory;
    {
      // Forgotten either way, so a path that comes back is re-learned by the
      // lookup that finds it.
      const std::lock_guard<std::mutex> lock(m_known_mutex);
      if (const auto it = m_known.find(path); it != m_known.end()) {
        is_directory = it->second;
        m_known.erase(it);
      }
    }
    // Something the kernel never saw has no dentry and nothing watching it by
    // name, and something whose parent went too is covered by that parent's
    // own removal.
    if (!is_directory.has_value() ||
        !DirectoryTreeUtil::status(m_tree, path.parent()).has_value()) {
      return;
    }

    const std::filesystem::path mounted = m_mountpoint / path.native();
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
  // through the mount and writing a byte that write() throws away.
  void poke(const Path& path) {
    const std::filesystem::path mounted = m_mountpoint / path.native();
    const int fd = ::open(mounted.c_str(), O_WRONLY | O_CLOEXEC);
    if (fd < 0) {
      return;
    }
    // Best effort, as nothing here could act on a failed write. A (void) cast
    // would not silence warn_unused_result on GCC.
    [[maybe_unused]] const ssize_t written = ::write(fd, "\0", 1);
    ::close(fd);
  }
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
