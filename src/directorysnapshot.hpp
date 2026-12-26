// SPDX-License-Identifier: MIT
#pragma once

#include "directorytree.hpp"
#include "path.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>

namespace makebelieve {

/// @struct DirectorySnapshot
/// What a directory output's last build left in it: each file, and each
/// directory, by its output path - and when it was taken, which is when each
/// file it copied is served as written.
struct DirectorySnapshot {
  /// How close to being copied out of a directory output a file may have been
  /// written for a later write to keep its mtime, on a filesystem whose clock
  /// ticks coarsely - two seconds, on FAT. Within it, the next build compares
  /// what the file holds rather than trust its mtime and size.
  static constexpr std::chrono::seconds k_racy_window{2};

  /// One file: when the command last wrote it, and its size, as it was in the
  /// directory the command wrote - which tell whether a later build left it
  /// alone - and the copy of it that is served, with the size and mtime it is
  /// served with.
  struct File {
    std::filesystem::file_time_type written;
    std::uintmax_t written_size = 0;
    std::shared_ptr<const OpenedFile> file;
    FileInfo served;

    /// The hash of its content, worked out only while there is a cache.
    std::string hash;

    /// Whether it was written within @link k_racy_window of being copied, so
    /// the next build compares its content rather than trust its stamp.
    bool racy = false;
  };

  std::unordered_map<Path, File> files;
  std::set<Path> directories;
  std::chrono::file_clock::time_point taken;
};

}  // namespace makebelieve
