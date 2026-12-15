// SPDX-License-Identifier: MIT
#include "buildpermits.hpp"

#include "buildqueue.hpp"

#include <exec/static_thread_pool.hpp>
#include <stdexec/execution.hpp>

#include <utility>

namespace makebelieve {

template PermitProvider permits_from(
    BuildQueue<exec::static_thread_pool::scheduler>& queue);

PermitProvider unlimited_permits() {
  return {
      .schedule = [](QueueTicket& /*ticket*/,
                     PermitProvider::MakeWork make) -> AttemptSender {
        return stdexec::just(std::move(make)) |
               stdexec::let_value([](PermitProvider::MakeWork& make) {
                 return make(PermitLease::unlimited());
               });
      },
      .promote = [](QueueTicket& /*ticket*/) {},
  };
}

}  // namespace makebelieve
