#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <atomic>
#include <cstdint>
#include <unordered_set>

namespace pqrs::osx {
struct iokit_service_monitor::dispatcher_state final : dispatcher::extra::dispatcher_client,
                                                       std::enable_shared_from_this<dispatcher_state> {
  dispatcher::extra::dispatcher_client_constructor_exception_guard guard_{*this};

  dispatcher_state(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                   CFDictionaryRef _Nonnull matching_dictionary,
                   iokit_service_monitor& monitor)
      : dispatcher_client(std::move(weak_dispatcher)),
        matching_dictionary_(matching_dictionary),
        service_matched_(monitor.service_matched),
        service_terminated_(monitor.service_terminated),
        error_occurred_(monitor.error_occurred) {
    guard_.initialize();
  }

  ~dispatcher_state() override {
    detach_from_dispatcher();
  }

  template <typename Function>
  void post(Function function) {
    if (active_.load()) {
      enqueue_to_dispatcher([weak = weak_from_this(), function = std::move(function)] {
        if (auto self = weak.lock(); self && self->active_.load()) {
          function(*self);
        }
      });
    }
  }

  void start_scan_timer() {
    // Rescan periodically to recover missed IOKit match or termination notifications.
    const auto generation = ++scan_generation_;
    scan_timer_.start(
        [weak = weak_from_this(), generation] {
          if (auto self = weak.lock(); self && self->active_.load() && self->scan_generation_ == generation) {
            self->scan(generation);
          }
        },
        std::chrono::milliseconds(3000));
  }

  void stop() {
    // The timer can already have queued its callback on the dispatcher.
    ++scan_generation_;
    scan_timer_.stop();
    registry_entry_ids_.clear();
  }

  void invoke_service_matched(iokit_registry_entry_id::value_t registry_entry_id,
                              iokit_registry_entry service) {
    if (!registry_entry_ids_.contains(registry_entry_id)) {
      registry_entry_ids_.insert(registry_entry_id);
      service_matched_(registry_entry_id, service.get());
    }
  }

  void invoke_service_terminated(iokit_registry_entry_id::value_t registry_entry_id) {
    if (registry_entry_ids_.contains(registry_entry_id)) {
      registry_entry_ids_.erase(registry_entry_id);
      service_terminated_(registry_entry_id);
    }
  }

  void report_error(const std::string& message, kern_return result) {
    error_occurred_(message, result);
  }

  std::atomic<bool> active_{true};

private:
  void scan(uint64_t generation) {
    if (!*matching_dictionary_) {
      return;
    }

    io_iterator_t it = IO_OBJECT_NULL;
    CFRetain(*matching_dictionary_);
    kern_return r = IOServiceGetMatchingServices(type_safe::get(iokit_mach_port::null),
                                                 *matching_dictionary_,
                                                 &it);
    if (!r) {
      post([generation, r](dispatcher_state& output) {
        if (output.scan_generation_ == generation) {
          output.report_error("IOServiceGetMatchingServices is failed.", r);
        }
      });
      return;
    }

    auto services = make_services(adopt_iokit_iterator(it));
    std::unordered_set<iokit_registry_entry_id::value_t> current_registry_entry_ids;
    current_registry_entry_ids.reserve(services.size());

    for (const auto& s : services) {
      if (auto registry_entry_id = s.find_registry_entry_id()) {
        current_registry_entry_ids.insert(*registry_entry_id);
        invoke_service_matched(*registry_entry_id, s);
        if (!active_.load()) {
          return;
        }
      }
    }

    std::unordered_set<iokit_registry_entry_id::value_t> terminated_registry_entry_ids;
    for (const auto stored_registry_entry_id : registry_entry_ids_) {
      if (!current_registry_entry_ids.contains(stored_registry_entry_id)) {
        terminated_registry_entry_ids.insert(stored_registry_entry_id);
      }
    }

    for (const auto terminated_registry_entry_id : terminated_registry_entry_ids) {
      invoke_service_terminated(terminated_registry_entry_id);
      if (!active_.load()) {
        return;
      }
    }
  }

  cf::cf_ptr<CFDictionaryRef> matching_dictionary_;

  // The monitor detaches before these public signals can be destroyed.
  // Scan callbacks check active_ after each signal because a slot can destroy the monitor.
  nod::signal<void(iokit_registry_entry_id::value_t, iokit_object_ptr)>& service_matched_;
  nod::signal<void(iokit_registry_entry_id::value_t)>& service_terminated_;
  nod::signal<void(const std::string&, kern_return)>& error_occurred_;

  std::unordered_set<iokit_registry_entry_id::value_t> registry_entry_ids_;
  uint64_t scan_generation_{0};

  // Construct after potentially throwing members; destruction requires detach.
  dispatcher::extra::timer scan_timer_{*this};
};
} // namespace pqrs::osx
