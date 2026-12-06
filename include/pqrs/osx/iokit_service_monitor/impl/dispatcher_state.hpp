#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <atomic>
#include <cstdint>
#include <dispatch/dispatch.h>
#include <mutex>
#include <unordered_set>

namespace pqrs::osx {
struct iokit_service_monitor::dispatcher_state final : dispatcher::extra::dispatcher_client,
                                                       std::enable_shared_from_this<dispatcher_state> {
  dispatcher::extra::dispatcher_client_constructor_exception_guard guard_{*this};

  dispatcher_state(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                   CFDictionaryRef _Nonnull matching_dictionary)
      : dispatcher_client(std::move(weak_dispatcher)),
        matching_dictionary_(matching_dictionary) {
    guard_.initialize();
  }

  ~dispatcher_state() override {
    detach_from_dispatcher();
  }

  [[nodiscard]] bool available() const {
    // Reattaching an existing ID is idempotent. A terminating dispatcher
    // rejects it even if it still owns queued functions for this client.
    if (auto dispatcher = weak_dispatcher_.lock()) {
      return dispatcher->attach(object_id_);
    }
    return false;
  }

  struct signals final {
    nod::signal<void(iokit_registry_entry_id::value_t, iokit_object_ptr)> service_matched;
    nod::signal<void(iokit_registry_entry_id::value_t)> service_terminated;
    nod::signal<void(const std::string&, kern_return)> error_occurred;
  };

  template <typename Signal, typename Handler>
  nod::connection connect(Signal signals::* _Nonnull signal, Handler handler) {
    std::lock_guard lock(handlers_mutex_);
    if (!active_.load() || !handler) {
      return {};
    }

    return (signals_.get()->*signal).connect([weak = weak_from_this(), handler = retain_handler(std::move(handler))](const auto&... args) {
      if (auto self = weak.lock(); self && self->active_.load()) {
        auto callback = *handler;
        callback(args...);
      }
    });
  }

  template <typename Handler, typename Submit>
  void submit(Handler handler, Submit submit) {
    // Admission and enqueue are ordered with the shutdown request. No new
    // work can be queued on the run loop after native cleanup is requested.
    std::lock_guard lock(handlers_mutex_);
    if (active_.load()) {
      submit(handler ? retain_handler(std::move(handler)) : nullptr);
    }
  }

  [[nodiscard]] bool begin_shutdown(shutdown_completion_handler completion) {
    std::lock_guard lock(handlers_mutex_);
    if (completion) {
      // Shutdown completions report retirement of the other handlers.
      shutdown_completions_.push_back(store_handler(
          std::make_unique<stored_handler<shutdown_completion_handler>>(std::weak_ptr<dispatcher_state>{}, std::move(completion))));
    }
    const auto was_active = active_.exchange(false);
    post_shutdown_if_ready();
    return was_active;
  }

  void finish_shutdown() {
    enqueue_to_dispatcher([weak = weak_from_this()] {
      if (auto self = weak.lock()) {
        self->stop();
        // Destroy the signals without holding a signal mutex. Nod may wait
        // for an in-flight connection::disconnect during signal destruction.
        self->signals_.reset();

        std::lock_guard lock(self->handlers_mutex_);
        self->shutdown_drained_ = true;
        self->post_shutdown_if_ready();
      }
    });
  }

  [[nodiscard]] bool abandon() {
    std::lock_guard lock(handlers_mutex_);
    const auto needs_cleanup = active_.exchange(false);
    abandoned_ = true;
    shutdown_completions_.clear();
    return needs_cleanup;
  }

  template <typename Function>
  bool post(Function function) {
    return active_.load() && post_request([function = std::move(function)](dispatcher_state& output) {
             if (output.active_.load()) {
               function(output);
             }
           });
  }

  // Accepted requests still need to deliver cancellation during shutdown.
  template <typename Function>
  bool post_request(Function function) {
    return !abandoned() && enqueue_to_dispatcher([weak = weak_from_this(), function = std::move(function)] {
      if (auto self = weak.lock(); self && !self->abandoned()) {
        function(*self);
      }
    });
  }

  [[nodiscard]] bool abandoned() const noexcept {
    return abandoned_.load();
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
      signals_->service_matched(registry_entry_id, service.get());
    }
  }

  void invoke_service_terminated(iokit_registry_entry_id::value_t registry_entry_id) {
    if (registry_entry_ids_.contains(registry_entry_id)) {
      registry_entry_ids_.erase(registry_entry_id);
      signals_->service_terminated(registry_entry_id);
    }
  }

  void report_error(const std::string& message, kern_return result) {
    signals_->error_occurred(message, result);
  }

  std::atomic<bool> active_{true};

private:
  template <typename Handler>
  struct stored_handler final {
    std::weak_ptr<dispatcher_state> tracker;
    Handler callback;
  };

  template <typename Handler>
  static std::shared_ptr<Handler> store_handler(std::unique_ptr<stored_handler<Handler>> storage) {
    auto owner = std::shared_ptr<stored_handler<Handler>>(storage.release(), [](stored_handler<Handler>* value) {
      // Capture destruction can depend on either worker. Report retirement
      // after the destructor returns, without blocking either worker.
      dispatch_async_f(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), value, [](void* context) {
        auto value = static_cast<stored_handler<Handler>*>(context);
        auto tracker = std::move(value->tracker);
        delete value;
        if (auto self = tracker.lock()) {
          std::lock_guard lock(self->handlers_mutex_);
          --self->retained_handlers_;
          self->post_shutdown_if_ready();
        }
      });
    });
    return std::shared_ptr<Handler>(owner, &owner->callback);
  }

  // Called with handlers_mutex_ held.
  template <typename Handler>
  std::shared_ptr<Handler> retain_handler(Handler handler) {
    auto storage = std::make_unique<stored_handler<Handler>>(weak_from_this(), std::move(handler));
    ++retained_handlers_;
    return store_handler(std::move(storage));
  }

  // Called with handlers_mutex_ held. The task delivers outside the lock.
  void post_shutdown_if_ready() {
    if (!shutdown_drained_ || retained_handlers_ != 0 || shutdown_completions_.empty()) {
      return;
    }

    enqueue_to_dispatcher([weak = weak_from_this(), completions = std::exchange(shutdown_completions_, {})] {
      if (auto self = weak.lock()) {
        for (const auto& completion : completions) {
          if (self->abandoned_.load()) {
            return;
          }
          (*completion)();
        }
      }
    });
  }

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

  std::unordered_set<iokit_registry_entry_id::value_t> registry_entry_ids_;
  uint64_t scan_generation_{0};

  std::unique_ptr<signals> signals_ = std::make_unique<signals>();
  std::mutex handlers_mutex_;
  size_t retained_handlers_{0};
  bool shutdown_drained_{false};
  std::vector<std::shared_ptr<shutdown_completion_handler>> shutdown_completions_;
  std::atomic<bool> abandoned_{false};

  // Construct after potentially throwing members; destruction requires detach.
  dispatcher::extra::timer scan_timer_{*this};
};
} // namespace pqrs::osx
