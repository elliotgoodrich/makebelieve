// SPDX-License-Identifier: MIT
#include "testsupport.hpp"

#include "directorytreeutil.hpp"
#include "testsupportutil.hpp"

#include <gtest/gtest.h>
#include <exec/single_thread_context.hpp>
#include <stdexec/execution.hpp>

#include <algorithm>
#include <concepts>
#include <condition_variable>
#include <deque>
#include <expected>
#include <filesystem>
#include <list>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace makebelieve {

ForwardingTree::ForwardingTree(const DirectoryTree& inner) : m_inner(inner) {}

StatusSender ForwardingTree::status(Path path,
                                    const OpenContext& context) const {
  return m_inner.status(std::move(path), context);
}

ListSender ForwardingTree::ls(Path path, const OpenContext& context) const {
  return m_inner.ls(std::move(path), context);
}

OpenSender ForwardingTree::open(Path path, const OpenContext& context) const {
  return m_inner.open(std::move(path), context);
}

Subscription ForwardingTree::subscribe_to_changes(
    const std::function<void(const DirectoryTreeDiff&)>& callback) const {
  return m_inner.subscribe_to_changes(callback);
}

WrappedFile::WrappedFile(std::shared_ptr<const OpenedFile> file, Reader read)
    : m_file(std::move(file)), m_read(std::move(read)) {}

std::expected<FileInfo, std::error_code> WrappedFile::stat() const {
  return m_file->stat();
}

ReadSender WrappedFile::read(Offset offset, std::size_t size) const {
  return m_read(*m_file, offset, size);
}

// What every hold waits on: an event that release() sets. A wait completes
// with a value once it is set, or stopped once its receiver is stopped - from
// a thread of the event's own, as a sender must not complete inside its own
// stop callback.
class HoldingTree::State {
 public:
  // A wait under way, as the event sees it.
  class Waiter {
   public:
    virtual void finish(bool released) noexcept = 0;

   protected:
    Waiter() = default;
    ~Waiter() = default;

   public:
    Waiter(const Waiter&) = delete;
    Waiter& operator=(const Waiter&) = delete;
    Waiter(Waiter&&) = delete;
    Waiter& operator=(Waiter&&) = delete;
  };

  std::mutex mutex;
  std::condition_variable changed;
  std::size_t held = 0;
  bool released = false;
  std::list<Waiter*> waiting;

  // Where stopped waits complete. Declared last, so destroyed - joining the
  // completions it is running - before the state they touch.
  exec::single_thread_context stopper;
  stdexec::counting_scope stopping;

  ~State() { stdexec::sync_wait(stopping.join()); }

  // Hands @a waiter's stopped completion to the stopper thread.
  void complete_stopped(Waiter* waiter) noexcept {
    stdexec::spawn(
        stdexec::schedule(stopper.get_scheduler()) |
            stdexec::then([waiter]() noexcept { waiter->finish(false); }),
        stopping.get_token());
  }

  void release() {
    std::list<Waiter*> ready;
    {
      const std::lock_guard lock(mutex);
      released = true;
      ready = std::exchange(waiting, {});
    }
    for (Waiter* waiter : ready) {
      waiter->finish(true);
    }
  }

  template <stdexec::receiver Receiver>
  class Operation final : public Waiter {
    struct OnStop {
      Operation* self;
      void operator()() const noexcept { self->on_stop(); }
    };
    using Token = stdexec::stop_token_of_t<stdexec::env_of_t<Receiver>>;

    Receiver m_receiver;
    State* m_state;

    // Guarded by the state's mutex: whether start() has queued this wait,
    // and whether a stop came before it could.
    bool m_queued = false;
    bool m_stopped_early = false;

    // Last, so destroyed first - waiting out a stop callback running on
    // another thread - while the members it reads are still there.
    std::optional<stdexec::stop_callback_for_t<Token, OnStop>> m_on_stop;

    // Completes this wait stopped if it is still queued; if release() took it
    // first, completing it is release()'s job, and if start() has yet to
    // queue it, start()'s.
    void on_stop() noexcept {
      {
        const std::lock_guard lock(m_state->mutex);
        if (!m_queued) {
          m_stopped_early = true;
          return;
        }
        const auto it = std::ranges::find(m_state->waiting, this);
        if (it == m_state->waiting.end()) {
          return;
        }
        m_state->waiting.erase(it);
      }
      m_state->complete_stopped(this);
    }

   public:
    using operation_state_concept = stdexec::operation_state_t;

    Operation(Receiver receiver, State* state)
        : m_receiver(std::move(receiver)), m_state(state) {}

    Operation(const Operation&) = delete;
    Operation& operator=(const Operation&) = delete;
    Operation(Operation&&) = delete;
    Operation& operator=(Operation&&) = delete;
    ~Operation() = default;

    void start() & noexcept {
      // Before queueing, so a stop that runs it at once - even here - finds
      // nothing queued, and leaves completing to the block below.
      m_on_stop.emplace(stdexec::get_stop_token(stdexec::get_env(m_receiver)),
                        OnStop{this});
      bool was_stopped = false;
      bool was_released = false;
      {
        const std::lock_guard lock(m_state->mutex);
        ++m_state->held;
        was_stopped = m_stopped_early;
        was_released = m_state->released;
        if (!was_stopped && !was_released) {
          m_state->waiting.push_back(this);
          m_queued = true;
        }
      }
      m_state->changed.notify_all();
      if (was_stopped) {
        m_state->complete_stopped(this);
      } else if (was_released) {
        finish(true);
      }
    }

    void finish(bool released) noexcept override {
      if (released) {
        stdexec::set_value(std::move(m_receiver));
      } else {
        stdexec::set_stopped(std::move(m_receiver));
      }
    }
  };

  // A wait until released.
  struct Sender {
    using sender_concept = stdexec::sender_t;
    using completion_signatures =
        stdexec::completion_signatures<stdexec::set_value_t(),
                                       stdexec::set_stopped_t()>;
    State* state;

    template <stdexec::receiver Receiver>
    Operation<Receiver> connect(Receiver receiver) const {
      return Operation<Receiver>(std::move(receiver), state);
    }
  };

  // Waits until released, then gives what @a after gives.
  template <std::move_constructible T>
  FileSender<T> held_then(FileSender<T> after) {
    return Sender{this} |
           stdexec::let_value([after = std::move(after)]() mutable {
             return std::move(after);
           });
  }
};

HoldingTree::HoldingTree(const DirectoryTree& inner, Holds holds)
    : ForwardingTree(inner),
      m_holds(std::move(holds)),
      m_state(std::make_unique<State>()) {}

HoldingTree::~HoldingTree() = default;

bool HoldingTree::wait_until_holding(std::size_t count,
                                     std::chrono::milliseconds timeout) const {
  std::unique_lock lock(m_state->mutex);
  return m_state->changed.wait_for(lock, timeout,
                                   [&] { return m_state->held >= count; });
}

void HoldingTree::release() {
  m_state->release();
}

void HoldingTree::hold() {
  const std::lock_guard lock(m_state->mutex);
  m_state->released = false;
}

bool HoldingTree::holds_look(const Path& path,
                             bool listing,
                             const OpenContext& context) const {
  if (!m_holds.looks_beneath.has_value() || context.requester_pid == 0) {
    return false;
  }
  {
    const std::lock_guard lock(m_state->mutex);
    if (m_state->released) {
      return false;
    }
  }
  return DirectoryTreeUtil::is_within(path, *m_holds.looks_beneath) ||
         (listing && path == *m_holds.looks_beneath);
}

StatusSender HoldingTree::status(Path path, const OpenContext& context) const {
  // Asked only once let through, so it says what is there then: a sender is
  // started only once awaited.
  StatusSender looked = ForwardingTree::status(path, context);
  if (!holds_look(path, false, context)) {
    return looked;
  }
  return m_state->held_then(std::move(looked));
}

ListSender HoldingTree::ls(Path path, const OpenContext& context) const {
  ListSender listed = ForwardingTree::ls(path, context);
  if (!holds_look(path, true, context)) {
    return listed;
  }
  return m_state->held_then(std::move(listed));
}

OpenSender HoldingTree::open(Path path, const OpenContext& context) const {
  OpenSender opened = ForwardingTree::open(path, context);
  if (m_holds.reads && m_holds.reads(path)) {
    opened = TestSupportUtil::read_through(
        std::move(opened),
        [state = m_state.get()](const OpenedFile& file, Offset offset,
                                std::size_t size) {
          return state->held_then(file.read(offset, size));
        });
  }
  if (m_holds.opens && m_holds.opens(path)) {
    return m_state->held_then(std::move(opened));
  }
  return opened;
}

TemporaryDirectory::TemporaryDirectory() {
  std::random_device entropy;
  for (int attempt = 0; attempt < 5; ++attempt) {
    const std::filesystem::path candidate =
        std::filesystem::temp_directory_path() /
        ("makebelieve_test_" + std::to_string(entropy()) + "_" +
         std::to_string(entropy()));
    // False means the name already existed, which is the collision that must
    // not be silently shared with another run.
    std::error_code error;
    if (std::filesystem::create_directory(candidate, error) && !error) {
      m_path = candidate;
      return;
    }
  }
  throw std::runtime_error("could not create a temp directory");
}

TemporaryDirectory::~TemporaryDirectory() {
  std::error_code ignored;
  std::filesystem::remove_all(m_path, ignored);
}

// What a DeferredRunner and the builds it holds share.
class DeferredRunner::State {
 public:
  // A build being held, as the test sees it.
  class Pending {
   public:
    virtual void finish(BuildResult result) noexcept = 0;

   protected:
    Pending() = default;
    ~Pending() = default;

   public:
    Pending(const Pending&) = delete;
    Pending& operator=(const Pending&) = delete;
    Pending(Pending&&) = delete;
    Pending& operator=(Pending&&) = delete;
  };

  std::mutex mutex;
  std::condition_variable started;
  std::deque<Pending*> pending;
  int runs = 0;
  int stopped = 0;

  // Where stopped builds complete.
  exec::single_thread_context stopper;
  stdexec::counting_scope stopping;

  template <stdexec::receiver Receiver>
  class Operation final : public Pending {
    struct OnStop {
      Operation* self;
      void operator()() const noexcept { self->on_stop(); }
    };
    using Token = stdexec::stop_token_of_t<stdexec::env_of_t<Receiver>>;

    Receiver m_receiver;
    std::shared_ptr<State> m_state;

    // Set when a stop arrives before start() has queued this build, which
    // start() then completes stopped itself.
    bool m_stopped_early = false;
    std::optional<stdexec::stop_callback_for_t<Token, OnStop>> m_on_stop;

   public:
    using operation_state_concept = stdexec::operation_state_t;

    Operation(Receiver receiver, std::shared_ptr<State> state)
        : m_receiver(std::move(receiver)), m_state(std::move(state)) {}

    Operation(const Operation&) = delete;
    Operation& operator=(const Operation&) = delete;
    Operation(Operation&&) = delete;
    Operation& operator=(Operation&&) = delete;
    ~Operation() = default;

    void start() & noexcept {
      // Registered before this build is queued, so a stop arriving now - even
      // one that runs the callback inline, right here - finds nothing queued
      // to complete and leaves that to the block below.
      m_on_stop.emplace(stdexec::get_stop_token(stdexec::get_env(m_receiver)),
                        OnStop{this});
      // Its own copy, as once queued this build may be completed and destroyed
      // by another thread before the notification below.
      const std::shared_ptr<State> state = m_state;
      bool was_stopped = false;
      {
        const std::lock_guard lock(state->mutex);
        ++state->runs;
        was_stopped = m_stopped_early;
        if (was_stopped) {
          ++state->stopped;
        } else {
          state->pending.push_back(this);
        }
      }
      state->started.notify_all();
      if (was_stopped) {
        complete_stopped();
      }
    }

    void finish(BuildResult result) noexcept override {
      stdexec::set_value(std::move(m_receiver), std::move(result));
    }

   private:
    // Completes this build stopped if it is still queued; if complete() took
    // it first, completing it is complete()'s job.
    void on_stop() noexcept {
      {
        const std::lock_guard lock(m_state->mutex);
        const auto it = std::ranges::find(m_state->pending, this);
        if (it == m_state->pending.end()) {
          m_stopped_early = true;
          return;
        }
        m_state->pending.erase(it);
        ++m_state->stopped;
      }
      complete_stopped();
    }

    void complete_stopped() noexcept {
      stdexec::spawn(stdexec::schedule(m_state->stopper.get_scheduler()) |
                         stdexec::then([this]() noexcept {
                           stdexec::set_stopped(std::move(m_receiver));
                         }),
                     m_state->stopping.get_token());
    }
  };

  struct Sender {
    using sender_concept = stdexec::sender_t;
    using completion_signatures =
        stdexec::completion_signatures<stdexec::set_value_t(BuildResult),
                                       stdexec::set_stopped_t()>;

    std::shared_ptr<State> state;

    template <stdexec::receiver Receiver>
    Operation<Receiver> connect(Receiver receiver) && {
      return Operation<Receiver>(std::move(receiver), std::move(state));
    }
  };
};

DeferredRunner::DeferredRunner() : m_state(std::make_shared<State>()) {}

DeferredRunner::~DeferredRunner() {
  stdexec::sync_wait(m_state->stopping.join());
}

CommandRunner DeferredRunner::runner() const {
  return [state = m_state](Command /*command*/) {
    return BuildSender(State::Sender{state});
  };
}

bool DeferredRunner::wait_for_runs(int count) const {
  std::unique_lock lock(m_state->mutex);
  return m_state->started.wait_for(lock, std::chrono::seconds(10),
                                   [&] { return m_state->runs >= count; });
}

void DeferredRunner::complete(BuildResult result) const {
  State::Pending* pending = nullptr;
  {
    const std::lock_guard lock(m_state->mutex);
    if (m_state->pending.empty()) {
      ADD_FAILURE() << "no build is pending to complete";
      return;
    }
    pending = m_state->pending.front();
    m_state->pending.pop_front();
  }
  // Unlocked: completing may start the next build.
  pending->finish(std::move(result));
}

int DeferredRunner::runs() const {
  const std::lock_guard lock(m_state->mutex);
  return m_state->runs;
}

int DeferredRunner::stopped() const {
  const std::lock_guard lock(m_state->mutex);
  return m_state->stopped;
}

}  // namespace makebelieve
