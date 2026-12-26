// SPDX-License-Identifier: MIT
#pragma once

#include "buildcache.hpp"
#include "commandrunner.hpp"
#include "directorysnapshot.hpp"
#include "directorytree.hpp"
#include "path.hpp"

#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <variant>

namespace makebelieve {

class InputStamper;

/// @class CacheRestorer
/// Works out which of the builds a @link BuildCache recorded still hold, given
/// the rules in force and what is in the source tree now, and opens what they
/// built. It changes neither the cache nor any tree. Not synchronised.
class CacheRestorer {
 public:
  /// The content of an output that is a file, and the size and mtime to serve
  /// it with.
  struct File {
    std::shared_ptr<const OpenedFile> file;
    FileInfo served;
  };

  /// What a build that holds left: a snapshot, for a directory output.
  using Restored = std::variant<File, DirectorySnapshot>;

  /// Checks @a records, each of a different output and as read from @a cache,
  /// against @a commands: the command of every output declared.
  /// @pre @a cache, @a stamper and what @a records views outlive this.
  CacheRestorer(const BuildCache& cache,
                const InputStamper& stamper,
                std::span<const BuildCache::Record> records,
                std::unordered_map<Path, Command> commands);

  /// What @a output's recorded build left, valid as long as this is, or null if
  /// it does not hold. It does if its rule is unchanged, every source path it
  /// read is stamped as it is now, every output it read holds too with the
  /// content it read, and its own content is intact. An output on a cycle does
  /// not. Each output is checked once, however often it is asked about.
  [[nodiscard]] const Restored* restore(const Path& output);

  /// What @a output, still declared as a directory output but whose recorded
  /// build does not hold, held at that build - so its next one can tell which
  /// files it left as they were. Nothing for any other output, or if any of
  /// that content is missing.
  [[nodiscard]] std::optional<DirectorySnapshot> baseline(const Path& output);

 private:
  const BuildCache& m_cache;
  const InputStamper& m_stamper;

  // Every record, by the output it is of.
  std::unordered_map<Path, const BuildCache::Record*> m_records;

  // The rules in force.
  std::unordered_map<Path, Command> m_commands;

  // What restore() found of each output it was asked about. Empty for one whose
  // build does not hold, and while it is being checked.
  std::unordered_map<Path, std::optional<Restored>> m_checked;

  // Works out what restore() says of @a output.
  [[nodiscard]] std::optional<Restored> check(const Path& output);

  // The directory output that the output path @a path is, or lies within, if
  // there is one.
  [[nodiscard]] std::optional<Path> directory_output_of(const Path& path) const;

  // What the directory output @a record is of held when it was built, its
  // content opened from the cache - or nothing if any of that is missing.
  [[nodiscard]] std::optional<DirectorySnapshot> open_snapshot(
      const BuildCache::Record& record) const;
};

}  // namespace makebelieve
