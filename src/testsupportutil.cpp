// SPDX-License-Identifier: MIT
#include "testsupportutil.hpp"

#include <stdexec/execution.hpp>

#include <concepts>
#include <exception>
#include <expected>
#include <memory>
#include <optional>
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

}  // namespace makebelieve
