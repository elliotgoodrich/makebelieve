// SPDX-License-Identifier: MIT
#include "cacherestorer.hpp"

#include "input.hpp"
#include "inputstamper.hpp"
#include "manifest.hpp"

#include <cstdint>
#include <expected>
#include <system_error>
#include <utility>
#include <vector>

namespace makebelieve {

namespace {

// What stamping @a input would give once @a snapshot is served as the
// directory output @a directory, which the output path it names, @a read, is
// or lies within.
BuildCache::Input stamp_in_snapshot(const BuildCache::Input& input,
                                    const DirectorySnapshot& snapshot,
                                    const Path& directory,
                                    const Path& read) {
  using Kind = BuildCache::Input::Kind;
  if (const auto file = snapshot.files.find(read);
      file != snapshot.files.end()) {
    return BuildCache::Input{
        .path = input.path, .kind = Kind::output, .hash = file->second.hash};
  }
  if (read != directory && !snapshot.directories.contains(read)) {
    return BuildCache::Input{.path = input.path, .kind = Kind::missing};
  }
  if (input.kind != Kind::listing) {
    return BuildCache::Input{.path = input.path, .kind = Kind::directory};
  }
  std::vector<TreeEntry> entries;
  for (const Path& path : snapshot.directories) {
    if (path.parent() == read) {
      entries.push_back(TreeEntry{.path = path, .info = DirectoryInfo{}});
    }
  }
  for (const auto& [path, file] : snapshot.files) {
    if (path.parent() == read) {
      entries.push_back(TreeEntry{.path = path, .info = FileInfo{}});
    }
  }
  return BuildCache::Input{.path = input.path,
                           .kind = Kind::listing,
                           .hash = BuildCache::hash_entries(entries)};
}

}  // namespace

CacheRestorer::CacheRestorer(const BuildCache& cache,
                             const InputStamper& stamper,
                             std::span<const BuildCache::Record> records,
                             std::unordered_map<Path, Command> commands)
    : m_cache(cache), m_stamper(stamper), m_commands(std::move(commands)) {
  for (const BuildCache::Record& record : records) {
    m_records.emplace(record.command.output, &record);
  }
}

// NOLINTNEXTLINE(misc-no-recursion): through what it read; m_checked ends it
const CacheRestorer::Restored* CacheRestorer::restore(const Path& output) {
  const auto [it, inserted] = m_checked.try_emplace(output);
  // Kept by reference, as checking what it read may add to m_checked.
  std::optional<Restored>& restored = it->second;
  if (inserted) {
    restored = check(output);
  }
  return restored.has_value() ? &*restored : nullptr;
}

// NOLINTNEXTLINE(misc-no-recursion): see restore
std::optional<CacheRestorer::Restored> CacheRestorer::check(
    const Path& output) {
  const auto found = m_records.find(output);
  const auto command = m_commands.find(output);
  if (found == m_records.end() || command == m_commands.end() ||
      Manifest::is_report(command->second.action) ||
      found->second->command != command->second) {
    return std::nullopt;
  }
  const BuildCache::Record& record = *found->second;
  for (const BuildCache::Input& input : record.inputs) {
    if (const std::optional<Path> read = output_named_by(input.path)) {
      // Whatever is in a directory output is as it was, once that holds - as
      // nothing is served in it yet, its record says what will be.
      if (const std::optional<Path> directory = directory_output_of(*read)) {
        const Restored* const holds = restore(*directory);
        if (holds == nullptr ||
            stamp_in_snapshot(input, std::get<DirectorySnapshot>(*holds),
                              *directory, *read) != input) {
          return std::nullopt;
        }
        continue;
      }
      // An output holds, with the content that was read. A directory of
      // outputs, or nothing, is stamped below as a source path is.
      if (input.kind == BuildCache::Input::Kind::output) {
        if (restore(*read) == nullptr ||
            m_records.at(*read)->hash != input.hash) {
          return std::nullopt;
        }
        continue;
      }
    }
    if (m_stamper.stamp(InputStamper::input_of(input)) != input) {
      return std::nullopt;
    }
  }
  if (record.command.directory_output) {
    return open_snapshot(record);
  }
  std::expected<std::shared_ptr<const OpenedFile>, std::error_code> file =
      m_cache.open(record.hash);
  if (!file.has_value()) {
    return std::nullopt;
  }
  const std::expected<FileInfo, std::error_code> info = (*file)->stat();
  if (!info.has_value()) {
    return std::nullopt;
  }
  return File{.file = std::move(*file),
              .served = FileInfo{.size = info->size, .mtime = record.mtime}};
}

std::optional<DirectorySnapshot> CacheRestorer::baseline(const Path& output) {
  const auto record = m_records.find(output);
  const auto command = m_commands.find(output);
  if (record == m_records.end() || command == m_commands.end() ||
      !record->second->command.directory_output ||
      !command->second.directory_output || restore(output) != nullptr) {
    return std::nullopt;
  }
  return open_snapshot(*record->second);
}

std::optional<Path> CacheRestorer::directory_output_of(const Path& path) const {
  for (Path output = path; !output.empty(); output = output.parent()) {
    if (const auto command = m_commands.find(output);
        command != m_commands.end() && command->second.directory_output) {
      return output;
    }
  }
  return std::nullopt;
}

std::optional<DirectorySnapshot> CacheRestorer::open_snapshot(
    const BuildCache::Record& record) const {
  DirectorySnapshot snapshot{
      .files = {}, .directories = {}, .taken = record.mtime};
  for (const BuildCache::Entry& entry : record.entries) {
    const Path path = record.command.output / entry.path;
    if (entry.hash.empty()) {
      snapshot.directories.insert(path);
      continue;
    }
    std::expected<std::shared_ptr<const OpenedFile>, std::error_code> file =
        m_cache.open(entry.hash);
    if (!file.has_value()) {
      return std::nullopt;
    }
    const std::expected<FileInfo, std::error_code> info = (*file)->stat();
    if (!info.has_value()) {
      return std::nullopt;
    }
    snapshot.files.emplace(
        path,
        DirectorySnapshot::File{
            .written = entry.written,
            .written_size = static_cast<std::uintmax_t>(entry.written_size),
            .file = std::move(*file),
            .served = FileInfo{.size = info->size, .mtime = entry.mtime},
            .hash = entry.hash,
            // As it was worked out when this was taken.
            .racy = entry.written + DirectorySnapshot::k_racy_window >
                    record.mtime});
  }
  return snapshot;
}

}  // namespace makebelieve
