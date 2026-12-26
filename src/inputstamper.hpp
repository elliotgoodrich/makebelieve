// SPDX-License-Identifier: MIT
#pragma once

#include "buildcache.hpp"
#include "directorytree.hpp"
#include "input.hpp"

#include <optional>
#include <string>

namespace makebelieve {

class InMemoryDirectoryTree;

/// @class InputStamper
/// Takes the stamps a @link BuildCache keeps of what a build read, both to
/// record them and to compare them with what is there later. Thread-safe, as
/// far as the trees it looks at are.
class InputStamper {
  const DirectoryTree& m_source;
  const InMemoryDirectoryTree& m_outputs;

 public:
  /// Stamps source paths by what is in @a source, and those under `@/` by what
  /// is in @a outputs. Both must outlive this.
  InputStamper(const DirectoryTree& source,
               const InMemoryDirectoryTree& outputs);

  /// The stamp of whatever is at @a input's path now: a source file's mtime
  /// and size, standing in for its content; an output's @a hash, which is of
  /// its content; a directory's entries, if @a input is listed, or else that a
  /// directory is there; or that nothing is there. Nothing if it cannot be
  /// had, as for an output when @a hash is null.
  [[nodiscard]] std::optional<BuildCache::Input> stamp(
      const Input& input,
      const std::string* hash = nullptr) const;

  /// The input @a stamp is of.
  [[nodiscard]] static Input input_of(const BuildCache::Input& stamp);
};

}  // namespace makebelieve
