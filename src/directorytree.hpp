// SPDX-License-Identifier: MIT
#pragma once

#include "path.hpp"
#include "tracer.hpp"

#include <boost_unordered.hpp>
#include <exec/any_sender_of.hpp>
#include <stdexec/execution.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <expected>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#ifndef WIN32
#include <sys/types.h>  // off_t
#else
#include <basetsd.h>  // INT64
#endif

namespace makebelieve {

/// \class Offset
/// Offset index into a file.
#ifdef WIN32
using Offset = INT64;
#else
using Offset = off_t;
#endif

/// \class FileInfo
/// Describes a file in a DirectoryTree.
struct FileInfo {
  std::size_t size;
  std::chrono::file_clock::time_point mtime;
};

/// \class DirectoryInfo
/// Describes a directory in a DirectoryTree.
struct DirectoryInfo {
  std::chrono::file_clock::time_point mtime;
};

class OpenedFile;

/// \class EntryInfo
/// Describes a file or directory in a DirectoryTree.
using EntryInfo = std::variant<FileInfo, DirectoryInfo>;

/// \class TreeEntry
/// Describes a directory entry in a DirectoryTree - either a file or a
/// directory.
class TreeEntry {
 public:
  /// Where the entry is, relative to the tree root rather than to the directory
  /// listed: its name is path.filename(). A tree that holds its paths already
  /// shares them here, so listing it interns nothing.
  Path path;
  EntryInfo info;
};

/// \class DirectoryTreeDiff
/// Describes a change in between states of a DirectoryTree.  Paths are
/// relative to the tree root; the root itself is the empty path.
///
/// A diff says what a consumer must treat as out of date, in three sets that
/// are independent of each other, so that combining two diffs is a union:
///
/// | Change            | changed_paths | changed_listings | changed_subtrees |
/// |-------------------|---------------|------------------|------------------|
/// | file written      | it            |                  |                  |
/// | file/dir created  |               | its parent       | it               |
/// | file/dir deleted  |               | its parent       | it               |
/// | file/dir renamed  |               | both parents     | old and new      |
/// | dir mtime/attrs   |               |                  |                  |
///
/// A path in `changed_subtrees` came or went, so nothing at or beneath it can
/// be assumed to be as it was - and it need not be said what is beneath it,
/// which by then may be gone, or may be a whole directory that was moved in.
///
/// False positives are allowed: a path may be named that did not really
/// change, such as a file rewritten with the same bytes, or whose
/// modification time alone moved, since telling those apart would mean
/// reading it. They cost the consumer work, so are best avoided where that
/// is cheap. A change that is not reported is never allowed.
class DirectoryTreeDiff {
 public:
  /// Set when the tree lost track of what changed and everything could
  /// be dirty.  If this is true then the sets below are empty.
  bool everything_dirty = false;

  /// Files whose content changed where they are.
  boost::unordered_flat_set<Path> changed_paths;

  /// Directories that are still there but whose entries changed.
  boost::unordered_flat_set<Path> changed_listings;

  /// Paths that came or went, along with anything beneath them.
  boost::unordered_flat_set<Path> changed_subtrees;

  /// Whether this says nothing has changed.
  [[nodiscard]] bool empty() const {
    return !everything_dirty && changed_paths.empty() &&
           changed_listings.empty() && changed_subtrees.empty();
  }

  /// Whether what is at @a path is named as changed, in any of the sets or by
  /// lying in a changed subtree.
  [[nodiscard]] bool changes(const Path& path) const {
    if (changed_paths.contains(path) || changed_listings.contains(path)) {
      return true;
    }
    for (Path at = path;; at = at.parent()) {
      if (changed_subtrees.contains(at)) {
        return true;
      }
      if (at.empty()) {
        return false;
      }
    }
  }
};

/// \class Subscription
/// RAII guard that unsubscribes on destruction.
class Subscription {
  std::move_only_function<void()> m_unsubscribe;

 public:
  /// Creates a `Subscription` object that will call @a unsubscribe
  /// on destruction if `(bool)unsubscribe`.
  explicit Subscription(std::move_only_function<void()> unsubscribe)
      : m_unsubscribe(std::move(unsubscribe)) {}

  /// Calls the held unsubscribe function if it it comparable to true.
  ~Subscription() {
    if (m_unsubscribe) {
      m_unsubscribe();
    }
  }

  Subscription(Subscription&& other) noexcept
      : m_unsubscribe(std::exchange(other.m_unsubscribe, nullptr)) {}

  Subscription& operator=(Subscription other) noexcept {
    using std::swap;
    swap(m_unsubscribe, other.m_unsubscribe);
    return *this;
  }

  Subscription(const Subscription&) = delete;
};

/// The process requesting a file. Cancellation travels in the sender
/// environment.
struct OpenContext {
  /// Native process id of the requester; zero means no attributed process.
  std::uint32_t requester_pid = 0;

  /// The trace row the request is recorded on, if any, which a build the open
  /// starts draws its arrow from.
  std::optional<TraceLane> trace_lane;
};

/// A file operation yielding a value or filesystem error, an exception, or
/// stopped. Cancellation propagates through the receiver's stop token.
/// Implementations may use coroutines or ordinary sender composition.
/// No completion-thread affinity is promised, including for cancellation:
/// a sender may complete inside its stop callback. Consumers whose completion
/// code cannot run there must transfer completion to a suitable scheduler.
template <class T>
using FileSender = exec::any_sender<exec::any_receiver<
    stdexec::completion_signatures<stdexec::set_value_t(
                                       std::expected<T, std::error_code>),
                                   stdexec::set_error_t(std::exception_ptr),
                                   stdexec::set_stopped_t()>,
    exec::queries<stdexec::inplace_stop_token(
        stdexec::get_stop_token_t) noexcept>>>;
/// An asynchronous open yielding a file handle or an error.
using OpenSender = FileSender<std::shared_ptr<const OpenedFile>>;
/// An asynchronous read yielding file bytes or an error.
using ReadSender = FileSender<std::string>;
/// An asynchronous look at an entry, yielding what it is or an error.
using StatusSender = FileSender<EntryInfo>;
/// An asynchronous listing of a directory, yielding its entries or an error.
using ListSender = FileSender<std::vector<TreeEntry>>;

/// A handle to the file that was opened. If another file replaces it at the
/// same path, stat() and read() still refer to the original file. Its contents
/// may change while the handle is open. Keep the handle alive until each read
/// sender has finished.
class OpenedFile {
 public:
  virtual ~OpenedFile() = default;
  [[nodiscard]] virtual std::expected<FileInfo, std::error_code> stat()
      const = 0;
  /// Reads up to size bytes at offset. A short read indicates EOF.
  [[nodiscard]] virtual ReadSender read(Offset offset,
                                        std::size_t size) const = 0;

  /// As read(), but straight into @a out on the calling thread, returning how
  /// many bytes it read - or nullopt, having read nothing, for a file that can
  /// only be read through read(). Saves a large read a buffer and a copy.
  [[nodiscard]] virtual std::optional<
      std::expected<std::size_t, std::error_code>>
  read_into(Offset /*offset*/, std::span<char> /*out*/) const {
    return std::nullopt;
  }
};

/// @class DirectoryTree
/// An abstract base class to describe an observable directory tree.
class DirectoryTree {
  // A disk-backed tree can have entries we have never seen.
  [[nodiscard]] virtual bool needs_lookup(const Path&,
                                          const OpenContext&) const {
    return true;
  }

 public:
  virtual ~DirectoryTree() = default;

  /// The entry at @a path, or an error_code when it is missing or unreachable.
  ///
  /// @a context identifies the requester, as for open(). A tree that depends
  /// on who looks at what, as a `BuildDirectoryTree` does, takes a look on
  /// behalf of a requester as one of what that requester depends on, which
  /// may read `/proc` to find out who it is - so start it for a requester
  /// holding no lock. A tree may also make a requester's look wait until what
  /// is there is ready to be seen, as it may an open; it holds no thread
  /// meanwhile, and cancellation comes from the receiver's stop token.
  ///
  /// A look on nobody's behalf, such as one a tree or a mount makes for its
  /// own ends, passes no requester. It never waits: it completes before
  /// start() returns, with what is there now. So it is safe to make from
  /// anywhere, even while something it might otherwise wait for waits on the
  /// caller.
  ///
  /// Completion follows the @link FileSender threading contract.
  [[nodiscard]] virtual StatusSender status(
      Path path,
      const OpenContext& context = {}) const = 0;

  /// Resolve a mount request to a key for status(). FUSE supplies one
  /// child under a known parent. WinFsp supplies a full name from the root.
  /// A miss can be final for a tree whose entries are already interned.
  [[nodiscard]] std::optional<Path> lookup(const Path& parent,
                                           PathName name,
                                           const OpenContext& context) const {
    const std::optional<Path> key =
        parent.empty() ? Path::find(name) : Path::find(parent, name);
    if (key) {
      return key;
    }
    const Path prefix = parent.empty() ? Path::longest_prefix(name) : parent;
    if (!needs_lookup(prefix, context)) {
      return std::nullopt;
    }
    return parent / name;
  }

  /// The children of @a path, or an error_code when it cannot be listed. An
  /// existing but empty directory yields an empty vector, in no particular
  /// order. @a context is as for status(): a listing for a requester depends
  /// on the directory's entries, and may wait as a look may.
  [[nodiscard]] virtual ListSender ls(
      Path path,
      const OpenContext& context = {}) const = 0;

  /// Opens @a path and retains its file identity for the life of the handle.
  /// Returns `is_a_directory` for a directory. @a context identifies the
  /// requester. Cancellation
  /// detaches this reader without stopping a build shared by other readers.
  /// Completion follows the @link FileSender threading contract.
  [[nodiscard]] virtual OpenSender open(
      Path path,
      const OpenContext& context = {}) const = 0;

  /// Subscribes to changes in this object by calling @a callback and returns an
  /// RAII guard that will unsubscribe on destruction.
  /// @note Paths in the diff are relative to the tree root.
  /// @pre The returned object does not outlive this `DirectoryTree`.
  [[nodiscard]] virtual Subscription subscribe_to_changes(
      const std::function<void(const DirectoryTreeDiff&)>& callback) const = 0;
};

}  // namespace makebelieve
