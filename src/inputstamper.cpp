// SPDX-License-Identifier: MIT
#include "inputstamper.hpp"

#include "directorytreeutil.hpp"
#include "inmemorydirectorytree.hpp"

#include <cstdint>
#include <expected>
#include <system_error>
#include <variant>
#include <vector>

namespace makebelieve {

namespace {

// The stamp of nothing being at @a path, if that is what @a error says: neither
// it nor, perhaps, a directory on the way to it.
std::optional<BuildCache::Input> stamp_missing(const Path& path,
                                               const std::error_code& error) {
  if (error == std::errc::no_such_file_or_directory ||
      error == std::errc::not_a_directory) {
    return BuildCache::Input{.path = path,
                             .kind = BuildCache::Input::Kind::missing};
  }
  return std::nullopt;
}

}  // namespace

InputStamper::InputStamper(const DirectoryTree& source,
                           const InMemoryDirectoryTree& outputs)
    : m_source(source), m_outputs(outputs) {}

std::optional<BuildCache::Input> InputStamper::stamp(
    const Input& input,
    const std::string* hash) const {
  using Kind = BuildCache::Input::Kind;
  const Path& path = input.path;
  const std::optional<Path> output = output_named_by(path);
  const std::expected<EntryInfo, std::error_code> info =
      output.has_value() ? m_outputs.status_sync(*output)
                         : DirectoryTreeUtil::status(m_source, path);
  if (!info.has_value()) {
    return stamp_missing(path, info.error());
  }
  if (const auto* const file = std::get_if<FileInfo>(&*info)) {
    if (!output.has_value()) {
      return BuildCache::Input{.path = path,
                               .kind = Kind::file,
                               .mtime = BuildCache::raw_mtime(file->mtime),
                               .size = static_cast<std::int64_t>(file->size)};
    }
    if (hash == nullptr) {
      return std::nullopt;
    }
    return BuildCache::Input{.path = path, .kind = Kind::output, .hash = *hash};
  }
  if (!input.listed) {
    return BuildCache::Input{.path = path, .kind = Kind::directory};
  }
  const std::expected<std::vector<TreeEntry>, std::error_code> entries =
      output.has_value() ? m_outputs.ls_sync(*output)
                         : DirectoryTreeUtil::ls(m_source, path);
  if (!entries.has_value()) {
    return stamp_missing(path, entries.error());
  }
  return BuildCache::Input{.path = path,
                           .kind = Kind::listing,
                           .hash = BuildCache::hash_entries(*entries)};
}

Input InputStamper::input_of(const BuildCache::Input& stamp) {
  return {stamp.path, stamp.kind == BuildCache::Input::Kind::listing};
}

}  // namespace makebelieve
