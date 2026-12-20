// SPDX-License-Identifier: MIT
#pragma once

#include "path.hpp"

#include "commandrunner.hpp"
#include "directorytree.hpp"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <system_error>
#include <vector>

// Test doubles, compiled once here rather than in each test file that uses
// them: they are mostly sender chains and type erasure, which cost a test file
// far more to compile than its tests do. testsupportutil.hpp has the helpers
// that go with them.

namespace makebelieve {

/// @class ForwardingTree
/// A `DirectoryTree` that forwards everything to another, for a test double
/// to override only what it changes.
class ForwardingTree : public DirectoryTree {
  const DirectoryTree& m_inner;

 public:
  /// @pre @a inner outlives this tree.
  explicit ForwardingTree(const DirectoryTree& inner);

  [[nodiscard]] StatusSender status(Path path, const OpenContext& context = {})
      const override;
  [[nodiscard]] ListSender ls(Path path,
                              const OpenContext& context = {}) const override;
  [[nodiscard]] OpenSender open(Path path,
                                const OpenContext& context = {}) const override;
  [[nodiscard]] Subscription subscribe_to_changes(
      const std::function<void(const DirectoryTreeDiff&)>& callback)
      const override;

 protected:
  /// The tree everything is forwarded to.
  [[nodiscard]] const DirectoryTree& inner() const { return m_inner; }
};

/// @class WrappedFile
/// An opened file whose stat() is another's, and whose reads a test decides.
class WrappedFile : public OpenedFile {
 public:
  /// Reads @a size bytes at @a offset of the file wrapped.
  using Reader = std::function<
      ReadSender(const OpenedFile& file, Offset offset, std::size_t size)>;

  WrappedFile(std::shared_ptr<const OpenedFile> file, Reader read);

  [[nodiscard]] std::expected<FileInfo, std::error_code> stat() const override;
  [[nodiscard]] ReadSender read(Offset offset, std::size_t size) const override;

 private:
  std::shared_ptr<const OpenedFile> m_file;
  Reader m_read;
};

/// @class HoldingTree
/// Forwards to another tree, but makes what it is told to wait - opens,
/// reads, lookups and listings - until release(), as a build would make
/// them wait: holding no thread, and cancelled through the receiver's stop
/// token. Once released, nothing waits.
class HoldingTree : public ForwardingTree {
 public:
  /// What waits.
  struct Holds {
    /// Opens of the paths this matches.
    std::function<bool(const Path&)> opens;

    /// Reads of files opened at the paths this matches.
    std::function<bool(const Path&)> reads;

    /// Lookups beneath this directory and listings of it or beneath it, for
    /// a requester: a look on nobody's behalf never waits.
    std::optional<Path> looks_beneath;
  };

  /// @pre @a inner outlives this tree.
  HoldingTree(const DirectoryTree& inner, Holds holds);
  ~HoldingTree() override;

  HoldingTree(const HoldingTree&) = delete;
  HoldingTree& operator=(const HoldingTree&) = delete;
  HoldingTree(HoldingTree&&) = delete;
  HoldingTree& operator=(HoldingTree&&) = delete;

  /// Waits, for at most @a timeout, until @a count requests have been held,
  /// in all, and reports whether they have.
  [[nodiscard]] bool wait_until_holding(
      std::size_t count,
      std::chrono::milliseconds timeout = std::chrono::seconds(10)) const;

  /// Lets everything held through, and everything after until hold().
  void release();

  /// Holds what it is told to again, after release().
  void hold();

  [[nodiscard]] StatusSender status(Path path, const OpenContext& context = {})
      const override;
  [[nodiscard]] ListSender ls(Path path,
                              const OpenContext& context = {}) const override;
  [[nodiscard]] OpenSender open(Path path,
                                const OpenContext& context = {}) const override;

 private:
  class State;
  Holds m_holds;
  std::unique_ptr<State> m_state;

  [[nodiscard]] bool holds_look(const Path& path,
                                bool listing,
                                const OpenContext& context) const;
};

/// @class TemporaryDirectory
/// A new, empty directory of a name no other run shares, removed with all it
/// holds on destruction.
class TemporaryDirectory {
  std::filesystem::path m_path;

 public:
  /// @throws std::runtime_error if none could be created.
  TemporaryDirectory();
  ~TemporaryDirectory();

  TemporaryDirectory(const TemporaryDirectory&) = delete;
  TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;
  TemporaryDirectory(TemporaryDirectory&&) = delete;
  TemporaryDirectory& operator=(TemporaryDirectory&&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const { return m_path; }
};

/// @class DeferredRunner
/// A thread-safe runner that holds each build in flight until the test
/// completes it. A build stopped while held completes stopped instead, from a
/// thread of the runner's own, since a build must not complete from within
/// its stop callback.
class DeferredRunner {
  class State;
  std::shared_ptr<State> m_state;

 public:
  DeferredRunner();
  ~DeferredRunner();

  DeferredRunner(const DeferredRunner&) = delete;
  DeferredRunner& operator=(const DeferredRunner&) = delete;
  DeferredRunner(DeferredRunner&&) = delete;
  DeferredRunner& operator=(DeferredRunner&&) = delete;

  /// A runner whose builds this holds.
  [[nodiscard]] CommandRunner runner() const;

  /// Waits (bounded) until @a count builds have started.
  [[nodiscard]] bool wait_for_runs(int count) const;

  /// Completes the oldest pending build, or fails the test if none is.
  void complete(BuildResult result) const;

  /// How many builds have started.
  [[nodiscard]] int runs() const;

  /// How many builds were stopped rather than completed.
  [[nodiscard]] int stopped() const;
};

}  // namespace makebelieve
