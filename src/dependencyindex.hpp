// SPDX-License-Identifier: MIT
#pragma once

#include "input.hpp"
#include "path.hpp"
#include "pathmap.hpp"

#include <boost_unordered.hpp>

#include <vector>

namespace makebelieve {

/// @class DependencyIndex
/// The inputs each output read, indexed to find the outputs that read a given
/// input. Inputs are matched by FileSystemUtil::path_key. Not synchronised.
class DependencyIndex {
  // Each input's key mapped to the outputs that read it, and whether each
  // listed it. Ordered, so that everything beneath a path is a run starting at
  // it.
  PathMap<boost::unordered_flat_map<Path, bool>> m_readers;

  // Each output mapped to the keys in m_readers it is under, each once.
  boost::unordered_flat_map<Path, std::vector<Path>> m_inputs;

 public:
  /// Records that @a output read @a inputs, and nothing it read before. An
  /// input named more than once is listed if any naming of it is.
  void replace(const Path& output, const std::vector<Input>& inputs);

  /// Forgets everything @a output read.
  void remove(const Path& output);

  /// Adds to @a into every output that read @a path - only those that listed
  /// it, if @a listed_only.
  void add_readers(std::vector<Path>& into,
                   const Path& path,
                   bool listed_only) const;

  /// Adds to @a into every output that read @a path or anything beneath it,
  /// once for each input it read there.
  void add_subtree_readers(std::vector<Path>& into, const Path& path) const;
};

}  // namespace makebelieve
