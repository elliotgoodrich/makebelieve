// SPDX-License-Identifier: MIT
#include "dependencyindex.hpp"

#include "filesystemutil.hpp"

#include <utility>

namespace makebelieve {

void DependencyIndex::replace(const Path& output,
                              const std::vector<Input>& inputs) {
  remove(output);
  std::vector<Path> keys;
  keys.reserve(inputs.size());
  for (const Input& input : inputs) {
    const Path key = FileSystemUtil::path_key(input.path);
    const auto [read, inserted] =
        m_readers[key].try_emplace(output, input.listed);
    if (inserted) {
      keys.push_back(key);
    } else {
      read->second = read->second || input.listed;
    }
  }
  if (!keys.empty()) {
    m_inputs.emplace(output, std::move(keys));
  }
}

void DependencyIndex::remove(const Path& output) {
  const auto inputs = m_inputs.find(output);
  if (inputs == m_inputs.end()) {
    return;
  }
  for (const Path& key : inputs->second) {
    const auto readers = m_readers.find(key);
    readers->second.erase(output);
    if (readers->second.empty()) {
      m_readers.erase(readers);
    }
  }
  m_inputs.erase(inputs);
}

void DependencyIndex::add_readers(std::vector<Path>& into,
                                  const Path& path,
                                  bool listed_only) const {
  const auto readers = m_readers.find(FileSystemUtil::path_key(path));
  if (readers == m_readers.end()) {
    return;
  }
  for (const auto& [reader, listed] : readers->second) {
    if (listed || !listed_only) {
      into.push_back(reader);
    }
  }
}

void DependencyIndex::add_subtree_readers(std::vector<Path>& into,
                                          const Path& path) const {
  const Path key = FileSystemUtil::path_key(path);
  for (const auto& [input, readers] : m_readers.subtree(key)) {
    for (const auto& [reader, listed] : readers) {
      into.push_back(reader);
    }
  }
}

}  // namespace makebelieve
