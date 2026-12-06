#pragma once

// pqrs::osx::iokit_service_monitor v6.5.0

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

// `pqrs::osx::iokit_service_monitor` can be used safely in a multi-threaded environment.

#include <nod/nod.hpp>
#include <optional>
#include <pqrs/cf/run_loop_thread.hpp>
#include <pqrs/dispatcher.hpp>
#include <pqrs/gsl.hpp>
#include <pqrs/osx/iokit_iterator.hpp>
#include <pqrs/osx/iokit_object_ptr.hpp>
#include <pqrs/osx/iokit_registry_entry.hpp>
#include <pqrs/osx/iokit_types.hpp>
#include <pqrs/osx/kern_return.hpp>
#include <vector>

namespace pqrs::osx {
class iokit_service_monitor final {
public:
  // Signals (invoked from the dispatcher thread)

  nod::signal<void(iokit_registry_entry_id::value_t, iokit_object_ptr)> service_matched;
  nod::signal<void(iokit_registry_entry_id::value_t)> service_terminated;
  nod::signal<void(const std::string&, kern_return)> error_occurred;

  // Methods

  iokit_service_monitor(const iokit_service_monitor&) = delete;

  // Creating cf::run_loop_thread instances may rarely prevent CFRunLoop processing from starting,
  // particularly when the system is under heavy load on macOS 26.
  // In that situation, cf::run_loop_thread terminates the process to avoid hanging indefinitely.
  // If monitor owned its own cf::run_loop_thread, repeated monitor construction would also repeatedly expose that failure path.
  // For that reason, cf::run_loop_thread is injected from the outside.
  iokit_service_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                        pqrs::not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                        CFDictionaryRef _Nonnull matching_dictionary);

  ~iokit_service_monitor();

  void async_start();
  void async_stop();

private:
  struct dispatcher_state;
  struct run_loop_state;

  [[nodiscard]] static std::vector<iokit_registry_entry> make_services(const iokit_iterator& iterator);

  pqrs::not_null_shared_ptr_t<dispatcher_state> dispatcher_state_;
  pqrs::not_null_shared_ptr_t<run_loop_state> run_loop_state_;
};
} // namespace pqrs::osx

#include <pqrs/osx/iokit_service_monitor/impl/iokit_service_monitor.hpp>
