#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

namespace pqrs::osx {
struct iokit_service_monitor::run_loop_state final {
  run_loop_state(pqrs::not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                 CFDictionaryRef _Nonnull matching_dictionary,
                 pqrs::not_null_shared_ptr_t<dispatcher_state> dispatcher_state)
      : run_loop_thread_(run_loop_thread),
        matching_dictionary_(matching_dictionary),
        dispatcher_state_(dispatcher_state) {
  }

  // This method is executed in run_loop_thread_.
  void start() {
    if (!dispatcher_state_->active_.load()) {
      return;
    }

    if (!notification_port_) {
      notification_port_ = IONotificationPortCreate(type_safe::get(iokit_mach_port::null));
      if (!notification_port_) {
        dispatcher_state_->post([](dispatcher_state& output) {
          output.report_error("IONotificationPortCreate is failed.", kIOReturnError);
        });
        return;
      }

      if (auto loop_source = IONotificationPortGetRunLoopSource(notification_port_)) {
        run_loop_thread_->add_source(loop_source);
      } else {
        IONotificationPortDestroy(notification_port_);
        notification_port_ = nullptr;

        dispatcher_state_->post([](dispatcher_state& output) {
          output.report_error("IONotificationPortGetRunLoopSource is failed.", kIOReturnError);
        });
        return;
      }
    }

    // kIOMatchedNotification

    if (!matched_notification_.get() &&
        *matching_dictionary_) {
      io_iterator_t it = IO_OBJECT_NULL;
      CFRetain(*matching_dictionary_);
      kern_return r = IOServiceAddMatchingNotification(notification_port_,
                                                       kIOFirstMatchNotification,
                                                       *matching_dictionary_,
                                                       &static_matched_callback,
                                                       static_cast<void*>(this),
                                                       &it);
      if (r) {
        matched_notification_ = adopt_iokit_iterator(it);
        matched_callback(make_services(matched_notification_));
      } else {
        dispatcher_state_->post([r](dispatcher_state& output) {
          output.report_error("IOServiceAddMatchingNotification is failed.", r);
        });
      }
    }

    // kIOTerminatedNotification

    if (!terminated_notification_.get() &&
        *matching_dictionary_) {
      io_iterator_t it = IO_OBJECT_NULL;
      CFRetain(*matching_dictionary_);
      kern_return r = IOServiceAddMatchingNotification(notification_port_,
                                                       kIOTerminatedNotification,
                                                       *matching_dictionary_,
                                                       &static_terminated_callback,
                                                       static_cast<void*>(this),
                                                       &it);
      if (r) {
        terminated_notification_ = adopt_iokit_iterator(it);
        terminated_callback(make_services(terminated_notification_));
      } else {
        dispatcher_state_->post([r](dispatcher_state& output) {
          output.report_error("IOServiceAddMatchingNotification is failed.", r);
        });
      }
    }

    dispatcher_state_->post([](dispatcher_state& output) {
      output.start_scan_timer();
    });
  }

  // This method is executed in run_loop_thread_.
  void stop() {
    if (!dispatcher_state_->active_.load()) {
      return;
    }

    stop_notifications();
    dispatcher_state_->post([](dispatcher_state& output) {
      output.stop();
    });
  }

  // This method is executed in run_loop_thread_.
  void stop_notifications() {
    matched_notification_ = iokit_iterator();
    terminated_notification_ = iokit_iterator();

    if (notification_port_) {
      if (auto loop_source = IONotificationPortGetRunLoopSource(notification_port_)) {
        run_loop_thread_->remove_source(loop_source);
      }

      IONotificationPortDestroy(notification_port_);
      notification_port_ = nullptr;
    }
  }

  static void static_matched_callback(void* _Nonnull refcon, io_iterator_t iterator) {
    auto self = static_cast<run_loop_state*>(refcon);
    if (!self) {
      return;
    }

    self->matched_callback(make_services(iokit_iterator(iterator)));
  }

  void matched_callback(const std::vector<iokit_registry_entry>& services) {
    for (const auto& s : services) {
      if (auto registry_entry_id = s.find_registry_entry_id()) {
        dispatcher_state_->post([registry_entry_id, s](dispatcher_state& output) {
          output.invoke_service_matched(*registry_entry_id, s);
        });
      }
    }
  }

  static void static_terminated_callback(void* _Nonnull refcon, io_iterator_t iterator) {
    auto self = static_cast<run_loop_state*>(refcon);
    if (!self) {
      return;
    }

    self->terminated_callback(make_services(iokit_iterator(iterator)));
  }

  void terminated_callback(const std::vector<iokit_registry_entry>& services) {
    for (const auto& s : services) {
      if (auto registry_entry_id = s.find_registry_entry_id()) {
        dispatcher_state_->post([registry_entry_id](dispatcher_state& output) {
          output.invoke_service_terminated(*registry_entry_id);
        });
      }
    }
  }

  pqrs::not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread_;
  cf::cf_ptr<CFDictionaryRef> matching_dictionary_;
  pqrs::not_null_shared_ptr_t<dispatcher_state> dispatcher_state_;

  IONotificationPortRef _Nullable notification_port_{nullptr};
  iokit_iterator matched_notification_;
  iokit_iterator terminated_notification_;
};

inline std::vector<iokit_registry_entry> iokit_service_monitor::make_services(const iokit_iterator& iterator) {
  std::vector<iokit_registry_entry> services;

  while (auto next = iterator.next()) {
    services.emplace_back(iokit_registry_entry(next));
  }

  return services;
}
} // namespace pqrs::osx
