// SPDX-License-Identifier: MIT
#pragma once

#include "directorytree.hpp"

#include <stdexec/execution.hpp>

#include <atomic>
#include <concepts>
#include <cstdint>
#include <exception>
#include <expected>
#include <optional>
#include <system_error>
#include <type_traits>
#include <utility>

namespace makebelieve {

/// What a @link FileSender completed with: its value, or nothing if it was
/// stopped. An exception it completed with reads as an I/O error.
template <std::move_constructible T>
using FileOutcome = std::optional<std::expected<T, std::error_code>>;

/// Takes what a @link FileSender of `T` completed with, and whether that came
/// while it was starting, without throwing.
template <class Done, class T>
concept OutcomeHandler =
    std::move_constructible<Done> &&
    std::is_nothrow_invocable_v<Done&, FileOutcome<T>, bool>;

namespace detail {

// A sender that starts @a Inner as soon as it is started and calls Done with
// its outcome and whether it came while starting: on the starting thread if
// so, and otherwise once moved onto Scheduler - so never inside whatever
// completed the inner sender, which may be its own stop callback.
template <std::move_constructible T,
          stdexec::scheduler Scheduler,
          OutcomeHandler<T> Done>
class EagerSender {
  FileSender<T> m_inner;
  stdexec::inplace_stop_token m_stop;
  Scheduler m_scheduler;
  Done m_done;

  template <stdexec::receiver Receiver>
  class Operation {
    enum class State : std::uint8_t { starting, finished_starting, started };

    struct InnerReceiver {
      using receiver_concept = stdexec::receiver_t;
      Operation* self;
      stdexec::inplace_stop_token stop;
      void set_value(std::expected<T, std::error_code> value) noexcept {
        self->finish(std::move(value));
      }
      void set_error(const std::exception_ptr& /*error*/) noexcept {
        self->finish(std::expected<T, std::error_code>(
            std::unexpected(std::make_error_code(std::errc::io_error))));
      }
      void set_stopped() noexcept { self->finish(std::nullopt); }
      [[nodiscard]] auto get_env() const noexcept {
        return stdexec::prop{stdexec::get_stop_token, stop};
      }
    };

    struct HopReceiver {
      using receiver_concept = stdexec::receiver_t;
      Operation* self;
      void set_value() noexcept { self->complete(false); }
      // A scheduler that cannot run it leaves only here to finish.
      void set_error(const std::exception_ptr& /*error*/) noexcept {
        self->complete(false);
      }
      void set_stopped() noexcept { self->complete(false); }
    };

    using InnerOperation =
        stdexec::connect_result_t<FileSender<T>, InnerReceiver>;
    // The move onto the scheduler, built in place as it cannot be moved.
    struct Hop {
      stdexec::connect_result_t<stdexec::schedule_result_t<Scheduler&>,
                                HopReceiver>
          operation;
      Hop(Scheduler& scheduler, Operation* self)
          : operation(stdexec::connect(stdexec::schedule(scheduler),
                                       HopReceiver{self})) {}
    };

    Receiver m_receiver;
    Scheduler m_scheduler;
    Done m_done;
    FileOutcome<T> m_outcome;
    std::atomic<State> m_state = State::starting;
    InnerOperation m_inner;
    std::optional<Hop> m_hop;

    void finish(FileOutcome<T> outcome) noexcept {
      m_outcome = std::move(outcome);
      if (m_state.exchange(State::finished_starting) == State::starting) {
        return;  // start() finishes it
      }
      hop();
    }

    // Moves onto the scheduler, then completes.
    void hop() noexcept {
      try {
        m_hop.emplace(m_scheduler, this);
      } catch (...) {
        complete(false);
        return;
      }
      stdexec::start(m_hop->operation);
    }

    void complete(bool at_once) noexcept {
      m_done(std::move(m_outcome), at_once);
      stdexec::set_value(std::move(m_receiver));
    }

   public:
    using operation_state_concept = stdexec::operation_state_t;

    Operation(EagerSender&& sender, Receiver receiver)
        : m_receiver(std::move(receiver)),
          m_scheduler(std::move(sender.m_scheduler)),
          m_done(std::move(sender.m_done)),
          m_inner(stdexec::connect(std::move(sender.m_inner),
                                   InnerReceiver{this, sender.m_stop})) {}

    Operation(const Operation&) = delete;
    Operation& operator=(const Operation&) = delete;
    Operation(Operation&&) = delete;
    Operation& operator=(Operation&&) = delete;
    ~Operation() = default;

    void start() & noexcept {
      stdexec::start(m_inner);
      if (m_state.exchange(State::started) == State::finished_starting) {
        complete(true);
      }
    }
  };

 public:
  using sender_concept = stdexec::sender_t;
  using completion_signatures =
      stdexec::completion_signatures<stdexec::set_value_t()>;

  EagerSender(FileSender<T> inner,
              stdexec::inplace_stop_token stop,
              Scheduler scheduler,
              Done done)
      : m_inner(std::move(inner)),
        m_stop(stop),
        m_scheduler(std::move(scheduler)),
        m_done(std::move(done)) {}

  template <stdexec::receiver Receiver>
  Operation<Receiver> connect(Receiver receiver) && {
    return Operation<Receiver>(std::move(*this), std::move(receiver));
  }
};

}  // namespace detail

/// @class SenderUtil
/// Provides a namespace for sender-related utility functions.
struct SenderUtil {
  /// Starts @a sender at once, on this thread, stopped by @a stop, and calls
  /// @a done with what it completes with and whether that came while it was
  /// starting. If it did, @a done runs here before this returns; otherwise it
  /// runs on @a scheduler, never on the thread that completed @a sender - which
  /// may be inside its own stop callback, or holding a lock of its own. The
  /// work is spawned into @a scope, so joining that waits for @a done; if @a
  /// scope is closed, nothing starts and @a done is destroyed uncalled. Throws
  /// only if it cannot be spawned, in which case @a done is destroyed uncalled.
  ///
  /// So a caller that can answer a request at once does so without a thread
  /// hop, and one that cannot holds no thread while it waits.
  template <std::move_constructible T,
            stdexec::scheduler Scheduler,
            stdexec::scope_token Token,
            OutcomeHandler<T> Done>
  static void start_eagerly(FileSender<T> sender,
                            stdexec::inplace_stop_token stop,
                            Scheduler scheduler,
                            Token scope,
                            Done done) {
    stdexec::spawn(
        detail::EagerSender<T, Scheduler, Done>(
            std::move(sender), stop, std::move(scheduler), std::move(done)),
        std::move(scope));
  }
};

}  // namespace makebelieve
