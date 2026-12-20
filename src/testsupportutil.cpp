// SPDX-License-Identifier: MIT
#include "testsupportutil.hpp"

#include "filesystemutil.hpp"
#include "inmemorydirectorytree.hpp"

#include <stdexec/execution.hpp>

#include <algorithm>
#include <concepts>
#include <exception>
#include <expected>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace makebelieve {

namespace {

template <std::move_constructible T>
std::optional<std::expected<T, std::error_code>> await_any(
    FileSender<T> look,
    stdexec::inplace_stop_token stop) {
  auto result = stdexec::sync_wait(stdexec::write_env(
      std::move(look), stdexec::prop{stdexec::get_stop_token, stop}));
  if (!result) {
    return std::nullopt;
  }
  return std::move(std::get<0>(*result));
}

// A receiver that notes it was completed, however.
struct NotingReceiver {
  using receiver_concept = stdexec::receiver_t;
  bool* completed;
  void set_value(
      const std::expected<EntryInfo, std::error_code>& /*value*/) noexcept {
    *completed = true;
  }
  void set_value(const std::expected<std::vector<TreeEntry>, std::error_code>&
                 /*value*/) noexcept {
    *completed = true;
  }
  void set_error(const std::exception_ptr& /*error*/) noexcept {
    *completed = true;
  }
  void set_stopped() noexcept { *completed = true; }
  [[nodiscard]] auto get_env() const noexcept {
    return stdexec::prop{stdexec::get_stop_token,
                         stdexec::inplace_stop_token{}};
  }
};

template <std::move_constructible T>
bool completes_at_once_any(FileSender<T> look) {
  bool completed = false;
  auto operation =
      stdexec::connect(std::move(look), NotingReceiver{&completed});
  stdexec::start(operation);
  return completed;
}

struct SampleEntry {
  std::string_view path;
  // nullopt for a directory.
  std::optional<std::string> contents;
};

// Each directory before what is in it.
const std::vector<SampleEntry>& sample() {
  static const std::vector<SampleEntry> entries{
      {"hello.txt", "hello world"},
      {"empty.txt", ""},
      // Byte by byte rather than from a literal: the embedded nul and the 0xff
      // both need to survive, and 0xff is not portably a char.
      {"binary.bin", std::string{'\r', '\n', '\0', static_cast<char>(0xff)}},
      {"sub", std::nullopt},
      {"sub/nested.txt", "nested"},
      {"sub/deeper", std::nullopt},
  };
  return entries;
}

}  // namespace

std::optional<std::expected<EntryInfo, std::error_code>>
TestSupportUtil::await_look(StatusSender look,
                            stdexec::inplace_stop_token stop) {
  return await_any(std::move(look), stop);
}

std::optional<std::expected<std::vector<TreeEntry>, std::error_code>>
TestSupportUtil::await_look(ListSender look, stdexec::inplace_stop_token stop) {
  return await_any(std::move(look), stop);
}

bool TestSupportUtil::completes_at_once(StatusSender look) {
  return completes_at_once_any(std::move(look));
}

bool TestSupportUtil::completes_at_once(ListSender look) {
  return completes_at_once_any(std::move(look));
}

BuildSender TestSupportUtil::finished(BuildResult result) {
  return stdexec::just(std::move(result));
}

OpenSender TestSupportUtil::read_through(OpenSender opened,
                                         WrappedFile::Reader read) {
  using Opened =
      std::expected<std::shared_ptr<const OpenedFile>, std::error_code>;
  return std::move(opened) |
         stdexec::then([read = std::move(read)](Opened file) -> Opened {
           if (!file.has_value()) {
             return file;
           }
           return std::make_shared<const WrappedFile>(std::move(*file), read);
         });
}

void TestSupportUtil::write_sample(InMemoryDirectoryTree& tree) {
  for (const SampleEntry& entry : sample()) {
    if (entry.contents.has_value()) {
      tree.write_file(entry.path, *entry.contents);
    } else {
      tree.make_directory(entry.path);
    }
  }
}

void TestSupportUtil::write_sample(const std::filesystem::path& root) {
  for (const SampleEntry& entry : sample()) {
    const std::filesystem::path path = root / entry.path;
    if (!entry.contents.has_value()) {
      std::filesystem::create_directory(path);
    } else if (const std::error_code error =
                   FileSystemUtil::write_file(path, *entry.contents)) {
      throw std::system_error(error, std::string(entry.path));
    }
  }
}

std::vector<std::string> TestSupportUtil::sorted_names(
    const std::vector<TreeEntry>& entries) {
  std::vector<std::string> names;
  names.reserve(entries.size());
  for (const TreeEntry& entry : entries) {
    names.push_back(
        std::format("{}", entry.path.relative_to(entry.path.parent())));
  }
  std::ranges::sort(names);
  return names;
}

}  // namespace makebelieve
