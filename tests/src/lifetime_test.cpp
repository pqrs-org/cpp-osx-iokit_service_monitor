#include <CoreFoundation/CFRunLoop.h>
#include <IOKit/IOKitLib.h>
#include <algorithm>
#include <atomic>
#include <boost/ut.hpp>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;

// The real dispatcher and run loop are used with synthetic IOKit iterators.
// Each iterator is consumed on the same thread that created it.
thread_local unsigned int remaining_services = 0;
thread_local bool scanning_services = false;
unsigned int initially_matched_services = 0;
unsigned int scanned_services = 0;
unsigned int notification_registrations = 0;
unsigned int notification_ports_destroyed = 0;
unsigned int scans = 0;
std::atomic<unsigned int> registry_id_queries{0};
std::function<kern_return_t()> scan_result;
std::optional<io_registry_entry_t> unreadable_scanned_service;
struct notification_callback final {
  IOServiceMatchingCallback callback;
  void* refcon;
  io_iterator_t iterator;
};
std::function<void(bool, notification_callback)> observe_notification_registration;
std::function<void(CFDictionaryRef)> observe_registration_dictionary;
std::function<void(CFDictionaryRef)> observe_scan_dictionary;
bool fail_notification_port = false;
std::optional<kern_return_t> match_registration_error;
std::optional<kern_return_t> termination_registration_error;
thread_local bool watch_run_loop_enqueues = false;
std::atomic<unsigned int> run_loop_enqueues_after_stop{0};

void fake_perform_run_loop_block(CFRunLoopRef loop, CFTypeRef mode, void (^block)()) {
  if (watch_run_loop_enqueues) {
    ++run_loop_enqueues_after_stop;
  }
  CFRunLoopPerformBlock(loop, mode, block);
}

IONotificationPortRef fake_create_notification_port(mach_port_t port) {
  return fail_notification_port ? nullptr : IONotificationPortCreate(port);
}

kern_return_t fake_add_matching_notification(IONotificationPortRef,
                                             const io_name_t type,
                                             CFDictionaryRef matching,
                                             IOServiceMatchingCallback callback,
                                             void* refcon,
                                             io_iterator_t* iterator) {
  if (observe_registration_dictionary) {
    observe_registration_dictionary(matching);
  }
  CFRelease(matching);
  ++notification_registrations;
  const auto is_match = std::strcmp(type, kIOFirstMatchNotification) == 0;
  if (const auto& error = is_match ? match_registration_error : termination_registration_error) {
    return *error;
  }
  remaining_services = is_match ? initially_matched_services : 0;
  *iterator = 1;
  if (observe_notification_registration) {
    observe_notification_registration(is_match, {callback, refcon, *iterator});
  }
  return KERN_SUCCESS;
}

void fake_destroy_notification_port(IONotificationPortRef port) {
  IONotificationPortDestroy(port);
  ++notification_ports_destroyed;
}

kern_return_t fake_get_matching_services(mach_port_t, CFDictionaryRef matching, io_iterator_t* iterator) {
  if (observe_scan_dictionary) {
    observe_scan_dictionary(matching);
  }
  CFRelease(matching);
  ++scans;
  scanning_services = true;
  if (scan_result) {
    return scan_result();
  }
  remaining_services = scanned_services;
  *iterator = 1;
  return KERN_SUCCESS;
}

io_object_t fake_iterator_next(io_iterator_t) {
  if (remaining_services == 0) {
    return IO_OBJECT_NULL;
  }
  return 100 + remaining_services--;
}

kern_return_t fake_get_registry_entry_id(io_registry_entry_t service, uint64_t* id) {
  ++registry_id_queries;
  if (scanning_services && unreadable_scanned_service == service) {
    return kIOReturnNotReadable;
  }
  *id = service;
  return KERN_SUCCESS;
}

kern_return_t fake_retain_or_release(io_object_t) {
  return KERN_SUCCESS;
}
} // namespace

#define CFRunLoopPerformBlock fake_perform_run_loop_block
#define IONotificationPortCreate fake_create_notification_port
#define IONotificationPortDestroy fake_destroy_notification_port
#define IOServiceAddMatchingNotification fake_add_matching_notification
#define IOServiceGetMatchingServices fake_get_matching_services
#define IOIteratorNext fake_iterator_next
#define IORegistryEntryGetRegistryEntryID fake_get_registry_entry_id
#define IOObjectRetain fake_retain_or_release
#define IOObjectRelease fake_retain_or_release
#include <pqrs/osx/iokit_service_monitor.hpp>

namespace {
using monitor = pqrs::osx::iokit_service_monitor;

template <typename T>
T wait(std::future<T> future) {
  if (!boost::ut::expect(future.wait_for(5s) == std::future_status::ready)) {
    // A stuck destructor cannot be joined by fixture cleanup.
    std::abort();
  }
  return future.get();
}

struct fixture final {
  fixture(unsigned int initial_services,
          unsigned int scan_services,
          pqrs::dispatcher::dispatcher::execution_wrapper wrapper = {})
      : dispatcher(std::make_shared<pqrs::dispatcher::dispatcher>(clock, std::move(wrapper))) {
    initially_matched_services = initial_services;
    scanned_services = scan_services;
    notification_registrations = 0;
    notification_ports_destroyed = 0;
    scans = 0;
    registry_id_queries = 0;
    scan_result = {};
    unreadable_scanned_service.reset();
    observe_notification_registration = {};
    observe_registration_dictionary = {};
    observe_scan_dictionary = {};
    fail_notification_port = false;
    match_registration_error.reset();
    termination_registration_error.reset();
    run_loop_enqueues_after_stop = 0;
    clock->set_now(pqrs::dispatcher::time_point(2ms));
  }

  ~fixture() {
    run_loop->terminate();
    dispatcher->terminate();
  }

  auto make_monitor() const {
    auto matching = pqrs::cf::adopt_cf_ptr(CFDictionaryCreate(kCFAllocatorDefault, nullptr, nullptr, 0, nullptr, nullptr));
    return std::make_unique<monitor>(dispatcher, run_loop, *matching);
  }

  auto sync_run_loop() const {
    auto done = std::make_shared<std::promise<void>>();
    run_loop->enqueue(^{ done->set_value(); });
    wait(done->get_future());
  }

  void with_dispatcher_paused(const auto& commands) const {
    auto object_id = pqrs::dispatcher::make_new_object_id();
    dispatcher->attach(object_id);
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();
    dispatcher->enqueue(object_id, [&] {
      entered.set_value();
      gate.wait();
    });
    wait(entered.get_future());
    commands();

    // Immediate work, including work queued by the timer, runs before this
    // barrier. The fixed clock keeps periodic scans beyond the barrier.
    std::promise<void> drained;
    dispatcher->enqueue(object_id, [&] {
      drained.set_value();
    },
                        clock->now());
    release.set_value();
    wait(drained.get_future());
    dispatcher->detach(object_id);
  }

  std::shared_ptr<pqrs::dispatcher::pseudo_time_source> clock = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
  std::shared_ptr<pqrs::dispatcher::dispatcher> dispatcher;
  std::shared_ptr<pqrs::cf::run_loop_thread> run_loop = std::make_shared<pqrs::cf::run_loop_thread>();
};
} // namespace

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "start completion reports successful, degraded, and failed registration"_test = [] {
    fixture f(0, 0);
    auto m = f.make_monitor();

    auto start = [&] {
      std::promise<monitor::start_result> started;
      m->async_start([&](auto result) {
        started.set_value(result);
      });
      return wait(started.get_future());
    };
    auto stop = [&] {
      std::promise<monitor::stop_status> stopped;
      m->async_stop([&](auto status) {
        stopped.set_value(status);
      });
      expect(wait(stopped.get_future()) == monitor::stop_status::stopped);
    };

    fail_notification_port = true;
    auto failed = start();
    expect(failed.status == monitor::start_status::failed);
    expect(failed.setup_error && failed.setup_error->get() == kIOReturnError);

    fail_notification_port = false;
    match_registration_error = kIOReturnNoResources;
    termination_registration_error = kIOReturnUnsupported;
    auto degraded = start();
    expect(degraded.status == monitor::start_status::degraded);
    expect(degraded.match_registration_error &&
           degraded.match_registration_error->get() == kIOReturnNoResources);
    expect(degraded.termination_registration_error &&
           degraded.termination_registration_error->get() == kIOReturnUnsupported);
    f.with_dispatcher_paused([] {});
    expect(scans == 1_u);
    stop();

    match_registration_error.reset();
    termination_registration_error.reset();
    auto started = start();
    expect(started.status == monitor::start_status::started);
    expect(!started.setup_error && !started.match_registration_error && !started.termination_registration_error);
    stop();
  };

  "fallback scan publishes initial matches and reports errors before start completes"_test = [] {
    for (auto error : std::initializer_list<kern_return_t>{KERN_SUCCESS, kIOReturnNoResources, kIOReturnNotReadable}) {
      fixture f(0, 2);
      auto m = f.make_monitor();
      match_registration_error = kIOReturnUnsupported;
      if (error == kIOReturnNoResources) {
        scan_result = [error] {
          return error;
        };
      } else if (error == kIOReturnNotReadable) {
        unreadable_scanned_service = 102;
      }

      unsigned int matches = 0;
      unsigned int matches_at_completion = 0;
      std::promise<monitor::start_result> started;
      auto match_subscription = m->connect({.service_matched = [&](auto, auto) {
        ++matches;
      }});
      f.with_dispatcher_paused([&] {
        m->async_start([&](auto result) {
          matches_at_completion = matches;
          started.set_value(result);
        });
        f.sync_run_loop();
      });

      auto result = wait(started.get_future());
      expect(result.status == monitor::start_status::degraded);
      if (error == KERN_SUCCESS) {
        expect(!result.initial_scan_error);
        expect(matches_at_completion == 2_u);
      } else {
        expect(result.initial_scan_error && result.initial_scan_error->get() == error);
        expect(matches_at_completion == (error == kIOReturnNotReadable ? 1u : 0u));
      }
      expect(scans == 1_u);

      std::promise<void> shutdown;
      m->async_shutdown([&] {
        shutdown.set_value();
      });
      wait(shutdown.get_future());
    }
  };

  "a throwing fallback match handler preserves start completion"_test = [] {
    std::promise<std::string> exception_reported;
    fixture f(0, 2, [&](const auto& task) {
      try {
        task();
      } catch (const std::runtime_error& e) {
        exception_reported.set_value(e.what());
      }
    });
    match_registration_error = kIOReturnUnsupported;
    unreadable_scanned_service = 102;

    auto m = f.make_monitor();
    auto subscription = m->connect({
        .service_matched = [](auto, auto) {
          throw std::runtime_error("fallback match failed");
        },
    });
    std::promise<monitor::start_result> started;
    m->async_start([&](auto result) {
      started.set_value(result);
    });

    auto result = wait(started.get_future());
    expect(result.status == monitor::start_status::degraded);
    expect(result.match_registration_error == pqrs::osx::kern_return(kIOReturnUnsupported));
    expect(result.initial_scan_error == pqrs::osx::kern_return(kIOReturnNotReadable));
    expect(wait(exception_reported.get_future()) == "fallback match failed");

    std::promise<void> shutdown;
    m->async_shutdown([&] {
      shutdown.set_value();
    });
    wait(shutdown.get_future());
  };

  "throwing subscribers leave notifications deliverable to later subscribers"_test = [] {
    std::vector<std::string> exceptions;
    fixture f(0, 2, [&](const auto& task) {
      try {
        task();
      } catch (const std::runtime_error& e) {
        exceptions.emplace_back(e.what());
      }
    });
    match_registration_error = kIOReturnUnsupported;

    auto m = f.make_monitor();
    auto throwing = m->connect({
        .service_matched = [](auto, auto) {
          throw std::runtime_error("match handler failed");
        },
        .service_terminated = [](auto) {
          throw std::runtime_error("termination handler failed");
        },
        .error_occurred = [](const auto&, auto) {
          throw std::runtime_error("error handler failed");
        },
    });

    using registry_id = pqrs::osx::iokit_registry_entry_id::value_t;
    std::vector<registry_id> matches;
    std::vector<registry_id> terminations;
    unsigned int errors = 0;
    auto observer = m->connect({
        .service_matched = [&](auto id, auto) {
          matches.push_back(id);
        },
        .service_terminated = [&](auto id) {
          terminations.push_back(id);
        },
        .error_occurred = [&](const auto&, auto) {
          ++errors;
        },
    });

    std::promise<monitor::start_result> started;
    f.with_dispatcher_paused([&] {
      m->async_start([&](auto result) {
        started.set_value(result);
      });
      f.sync_run_loop();
    });
    expect(wait(started.get_future()).status == monitor::start_status::degraded);
    expect(errors == 1_u);
    expect(matches == std::vector{registry_id(102), registry_id(101)});

    f.with_dispatcher_paused([&] {
      f.clock->set_now(f.clock->now() + 3s);
    });
    expect(scans == 2_u);
    expect(matches == std::vector{registry_id(102), registry_id(101)});

    f.with_dispatcher_paused([&] {
      scanned_services = 0;
      f.clock->set_now(f.clock->now() + 3s);
    });
    std::ranges::sort(terminations);
    expect(terminations == std::vector{registry_id(101), registry_id(102)});
    expect(exceptions == std::vector<std::string>{"error handler failed", "match handler failed", "termination handler failed"});

    std::promise<void> shutdown;
    m->async_shutdown([&] {
      shutdown.set_value();
    });
    wait(shutdown.get_future());
  };

  "a throwing start completion preserves the earlier notification exception"_test = [] {
    for (bool destroy_in_completion : {false, true}) {
      std::vector<std::string> exceptions;
      fixture f(0, 1, [&](const auto& task) {
        try {
          task();
        } catch (const std::runtime_error& e) {
          exceptions.emplace_back(e.what());
        }
      });
      match_registration_error = kIOReturnUnsupported;
      auto m = f.make_monitor();
      auto subscription = m->connect({
          .service_matched = [](auto, auto) {
            throw std::runtime_error("match handler failed");
          },
      });

      std::promise<monitor::start_result> started;
      f.with_dispatcher_paused([&] {
        m->async_start([&](auto result) {
          started.set_value(result);
          if (destroy_in_completion) {
            m.reset();
          }
          throw std::runtime_error("start completion failed");
        });
        f.sync_run_loop();
      });
      expect(wait(started.get_future()).status == monitor::start_status::degraded);
      expect(exceptions == std::vector<std::string>{"match handler failed", "start completion failed"});

      if (m) {
        std::promise<void> shutdown;
        m->async_shutdown([&] {
          shutdown.set_value();
        });
        wait(shutdown.get_future());
      } else {
        f.sync_run_loop();
      }
    }
  };

  "shutdown from an initial fallback match cancels start"_test = [] {
    fixture f(0, 2);
    auto m = f.make_monitor();
    match_registration_error = kIOReturnUnsupported;

    unsigned int matches = 0;
    std::promise<void> shutdown;
    auto match_subscription = m->connect({
        .service_matched = [&](auto, auto) {
          ++matches;
          m->async_shutdown([&] {
            shutdown.set_value();
          });
        },
    });
    std::promise<monitor::start_result> started;
    m->async_start([&](auto result) {
      started.set_value(result);
    });
    expect(wait(started.get_future()).status == monitor::start_status::cancelled);
    wait(shutdown.get_future());
    expect(matches == 1_u);
  };

  "notification registration and scans use the same immutable matching snapshot"_test = [] {
    fixture f(0, 0);
    auto input = pqrs::cf::adopt_cf_ptr(CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    auto properties = pqrs::cf::adopt_cf_ptr(CFDictionaryCreateMutable(kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks));
    auto name = pqrs::cf::adopt_cf_ptr(CFStringCreateMutableCopy(kCFAllocatorDefault, 0, CFSTR("original")));
    CFDictionarySetValue(*properties, CFSTR("name"), *name);
    CFDictionarySetValue(*input, CFSTR("properties"), *properties);
    CFDictionarySetValue(*input, CFSTR("class"), CFSTR("original"));
    auto m = std::make_unique<monitor>(f.dispatcher, f.run_loop, *input);

    auto matches_original = [](CFDictionaryRef dictionary) {
      auto nested = static_cast<CFDictionaryRef>(CFDictionaryGetValue(dictionary, CFSTR("properties")));
      auto name = nested ? CFDictionaryGetValue(nested, CFSTR("name")) : nullptr;
      auto service_class = CFDictionaryGetValue(dictionary, CFSTR("class"));
      return name && service_class && CFEqual(name, CFSTR("original")) && CFEqual(service_class, CFSTR("original"));
    };
    bool registration_used_snapshot = true;
    bool scan_used_snapshot = false;
    observe_registration_dictionary = [&](auto dictionary) {
      registration_used_snapshot &= matches_original(dictionary);
    };
    observe_scan_dictionary = [&](auto dictionary) {
      scan_used_snapshot = matches_original(dictionary);
    };
    CFDictionarySetValue(*input, CFSTR("class"), CFSTR("changed"));

    std::promise<monitor::start_result> started;
    f.with_dispatcher_paused([&] {
      m->async_start([&](auto result) {
        CFStringAppend(*name, CFSTR(" changed"));
        started.set_value(result);
      });
      f.sync_run_loop();
    });

    expect(wait(started.get_future()).status == monitor::start_status::started);
    expect(notification_registrations == 2_u);
    expect(registration_used_snapshot);
    expect(scan_used_snapshot);
    std::promise<void> shutdown;
    m->async_shutdown([&] {
      shutdown.set_value();
    });
    wait(shutdown.get_future());
  };

  "dispatcher code can chain start and stop through their completion handlers"_test = [] {
    fixture f(1, 1);
    auto m = f.make_monitor();
    bool matched_on_dispatcher = false;
    auto match_subscription = m->connect({
        .service_matched = [&](auto, auto) {
          matched_on_dispatcher = f.dispatcher->dispatcher_thread();
        },
    });
    bool start_on_dispatcher = false;
    bool started_after_match = false;
    auto start_status = monitor::start_status::failed;
    bool stop_on_dispatcher = false;
    unsigned int ports_destroyed_before_stop = 0;
    std::promise<monitor::stop_status> stopped;
    auto object_id = pqrs::dispatcher::make_new_object_id();
    f.dispatcher->attach(object_id);
    f.dispatcher->enqueue(object_id, [&] {
      m->async_start([&](auto result) {
        start_on_dispatcher = f.dispatcher->dispatcher_thread();
        started_after_match = matched_on_dispatcher;
        start_status = result.status;

        m->async_stop([&](auto status) {
          stop_on_dispatcher = f.dispatcher->dispatcher_thread();
          ports_destroyed_before_stop = notification_ports_destroyed;
          stopped.set_value(status);
        });
      });
    });

    expect(wait(stopped.get_future()) == monitor::stop_status::stopped);
    f.dispatcher->detach(object_id);
    expect(start_status == monitor::start_status::started);
    expect(start_on_dispatcher);
    expect(started_after_match);
    expect(stop_on_dispatcher);
    expect(ports_destroyed_before_stop == 1_u);
  };

  "registered IOKit notifications reach the dispatcher before stop completes"_test = [] {
    fixture f(0, 0);
    auto m = f.make_monitor();
    std::optional<notification_callback> native_match;
    std::optional<notification_callback> native_termination;
    observe_notification_registration = [&](bool is_match, notification_callback notification) {
      (is_match ? native_match : native_termination) = notification;
    };

    using registry_id = pqrs::osx::iokit_registry_entry_id::value_t;
    std::vector<registry_id> matched;
    std::vector<registry_id> terminated;
    unsigned int errors = 0;
    bool delivered_on_dispatcher = true;
    const auto on_match = [&](auto id, auto) {
      delivered_on_dispatcher &= f.dispatcher->dispatcher_thread();
      matched.push_back(id);
    };
    const auto on_termination = [&](auto id) {
      delivered_on_dispatcher &= f.dispatcher->dispatcher_thread();
      terminated.push_back(id);
    };
    const auto on_error = [&](const auto&, auto) {
      delivered_on_dispatcher &= f.dispatcher->dispatcher_thread();
      ++errors;
    };
    auto subscription = m->connect({
        .service_matched = on_match,
        .service_terminated = on_termination,
        .error_occurred = on_error,
    });
    expect(subscription.connected());

    fail_notification_port = true;
    std::promise<monitor::start_result> failed_start;
    m->async_start([&](auto result) {
      failed_start.set_value(result);
    });
    expect(wait(failed_start.get_future()).status == monitor::start_status::failed);
    fail_notification_port = false;

    std::promise<monitor::start_result> started;
    m->async_start([&](auto result) {
      started.set_value(result);
    });
    expect(wait(started.get_future()).status == monitor::start_status::started);
    observe_notification_registration = {};
    if (!expect(native_match && native_match->callback && native_termination && native_termination->callback)) {
      return;
    }

    const auto match = *native_match;
    const auto termination = *native_termination;
    std::promise<monitor::stop_status> stopped;
    bool delivered_before_stop = false;
    f.with_dispatcher_paused([&] {
      f.run_loop->enqueue(^{
        remaining_services = 2;
        match.callback(match.refcon, match.iterator);
        remaining_services = 1;
        termination.callback(termination.refcon, termination.iterator);
      });
      f.sync_run_loop();
      m->async_stop([&](auto status) {
        delivered_before_stop = matched.size() == 2 && terminated.size() == 1;
        stopped.set_value(status);
      });
      f.sync_run_loop();
    });

    expect(wait(stopped.get_future()) == monitor::stop_status::stopped);
    expect(delivered_on_dispatcher);
    expect(errors == 1_u);
    expect(delivered_before_stop);
    expect(matched == std::vector{registry_id(102), registry_id(101)});
    expect(terminated == std::vector{registry_id(101)});

    std::promise<void> shutdown;
    m->async_shutdown([&] {
      shutdown.set_value();
    });
    wait(shutdown.get_future());
  };

  "a stop handler runs after the last run-loop enqueue for its request"_test = [] {
    fixture f(0, 0);
    auto m = f.make_monitor();
    std::promise<monitor::start_result> started;
    m->async_start([&](auto result) {
      started.set_value(result);
    });
    expect(wait(started.get_future()).status == monitor::start_status::started);

    std::promise<monitor::stop_status> stopped;
    m->async_stop([&](auto status) {
      watch_run_loop_enqueues = true;
      stopped.set_value(status);
    });
    expect(wait(stopped.get_future()) == monitor::stop_status::stopped);
    f.with_dispatcher_paused([] {});
    f.sync_run_loop();
    expect(run_loop_enqueues_after_stop.load() == 0_u);
  };

  "a completion handler can destroy its monitor on the dispatcher"_test = [] {
    fixture f(0, 0);
    auto m = f.make_monitor();
    std::promise<monitor::start_result> started;
    m->async_start([&](auto result) {
      started.set_value(result);
    });
    expect(wait(started.get_future()).status == monitor::start_status::started);

    bool on_dispatcher = false;
    std::promise<monitor::stop_status> stopped;
    m->async_stop([&](auto status) {
      on_dispatcher = f.dispatcher->dispatcher_thread();
      m.reset();
      // Let disposal run before the stop handler returns.
      f.sync_run_loop();
      stopped.set_value(status);
    });

    expect(wait(stopped.get_future()) == monitor::stop_status::stopped);
    expect(on_dispatcher);
    expect(m == nullptr);
    expect(notification_ports_destroyed == 1_u);
  };

  "dispatcher termination discards handlers without draining its queue"_test = [] {
    fixture f(0, 0);
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();
    auto object_id = pqrs::dispatcher::make_new_object_id();
    f.dispatcher->attach(object_id);
    f.dispatcher->enqueue(object_id, [&] {
      entered.set_value();
      gate.wait();
    });
    wait(entered.get_future());

    auto m = f.make_monitor();
    std::atomic<unsigned int> callbacks{0};
    std::promise<void> discarded;
    auto capture = std::shared_ptr<std::promise<void>>(&discarded, [](auto* signal) {
      signal->set_value();
    });
    m->async_start([&, capture](auto) {
      ++callbacks;
    });
    m->async_stop([&, capture](auto) {
      ++callbacks;
    });
    m->async_start([&, capture](auto) {
      ++callbacks;
    });
    capture.reset();
    f.sync_run_loop();
    expect(notification_ports_destroyed == 1_u);

    std::jthread terminate([&] {
      f.dispatcher->terminate();
    });
    wait(discarded.get_future());
    expect(notification_ports_destroyed == 2_u);
    release.set_value();
    terminate.join();
    f.dispatcher->detach(object_id);

    m->async_start([&](auto) {
      ++callbacks;
    });
    f.sync_run_loop();
    expect(notification_registrations == 4_u);
    expect(callbacks.load() == 0_u);
  };

  "destruction cancels pending completions without waiting for the dispatcher"_test = [] {
    fixture f(0, 0);
    auto m = f.make_monitor();
    std::atomic<unsigned int> callbacks{0};

    std::promise<void> discarded;
    auto capture = std::shared_ptr<std::promise<void>>(&discarded, [](auto* signal) {
      signal->set_value();
    });
    f.with_dispatcher_paused([&] {
      m->async_start([&, capture](auto) {
        ++callbacks;
      });
      m->async_stop([&, capture](auto) {
        ++callbacks;
      });
      capture.reset();
      f.sync_run_loop();
      m.reset();
      f.sync_run_loop();
      wait(discarded.get_future());
    });
    expect(notification_ports_destroyed == 1_u);
    expect(callbacks.load() == 0_u);
  };

  "destroying captures leaves the run loop available to the dispatcher"_test = [] {
    struct client final : pqrs::dispatcher::extra::dispatcher_client {
      using dispatcher_client::dispatcher_client;

      ~client() override {
        detaching->set_value();
        detach_from_dispatcher();
        detached->set_value();
      }

      std::shared_ptr<std::promise<void>> detaching = std::make_shared<std::promise<void>>();
      std::shared_ptr<std::promise<void>> detached = std::make_shared<std::promise<void>>();
    };

    enum class handler_kind {
      retained_stop,
      retained_subscription,
      rejected_start,
      rejected_stop,
      rejected_subscription,
      rejected_named_subscription,
    };

    for (auto kind : {handler_kind::retained_stop,
                      handler_kind::retained_subscription,
                      handler_kind::rejected_start,
                      handler_kind::rejected_stop,
                      handler_kind::rejected_subscription,
                      handler_kind::rejected_named_subscription}) {
      const auto retained = kind == handler_kind::retained_stop || kind == handler_kind::retained_subscription;
      fixture f(0, 0);
      auto owner = std::make_shared<client>(f.dispatcher);
      auto detaching = owner->detaching->get_future();
      auto detached = owner->detached->get_future();
      auto m = f.make_monitor();

      if (!retained) {
        std::promise<void> shutdown;
        m->async_shutdown([&] {
          shutdown.set_value();
        });
        wait(shutdown.get_future());
      }

      std::promise<void> entered;
      std::promise<void> release;
      auto gate = release.get_future();
      std::promise<void> returned;
      owner->enqueue_to_dispatcher([&] {
        entered.set_value();
        gate.wait();

        auto barrier = std::make_shared<std::promise<void>>();
        f.run_loop->enqueue(^{ barrier->set_value(); });
        barrier->get_future().wait();
        returned.set_value();
      });
      wait(entered.get_future());

      std::promise<bool> named_subscription_consumed;
      pqrs::signal_slot::scoped_connection subscription;
      if (retained) {
        if (kind == handler_kind::retained_subscription) {
          subscription = m->connect({.service_matched = [owner](auto, auto) {}});
        } else {
          m->async_stop([owner](auto) {});
        }
        owner.reset();
        f.sync_run_loop();
        m.reset();
      } else {
        auto pending = std::make_shared<std::shared_ptr<client>>(std::move(owner));
        auto monitor = m.get();
        auto consumed = &named_subscription_consumed;
        f.run_loop->enqueue(^{
          auto capture = std::move(*pending);
          switch (kind) {
            case handler_kind::rejected_start:
              monitor->async_start([capture = std::move(capture)](auto) {});
              break;
            case handler_kind::rejected_stop:
              monitor->async_stop([capture = std::move(capture)](auto) {});
              break;
            case handler_kind::rejected_subscription:
              static_cast<void>(monitor->connect({.service_matched = [capture = std::move(capture)](auto, auto) {}}));
              break;
            case handler_kind::rejected_named_subscription: {
              using monitor_type = pqrs::osx::iokit_service_monitor;
              monitor_type::handlers callbacks{.service_matched = [capture = std::move(capture)](auto, auto) {}};
              auto rejected = monitor->connect(std::move(callbacks));
              consumed->set_value(!callbacks.service_matched && !rejected.connected());
              break;
            }
            default:
              std::abort();
          }
        });
      }

      // The last owner is released while its dispatcher task still needs to
      // cross a run-loop barrier before it can return.
      wait(std::move(detaching));
      release.set_value();
      wait(returned.get_future());
      wait(std::move(detached));
      if (kind == handler_kind::rejected_named_subscription) {
        expect(wait(named_subscription_consumed.get_future()));
      }
    }
  };

  "moving completion handlers from the run loop releases captures in the background"_test = [] {
    fixture f(0, 0);
    auto m = f.make_monitor();
    std::promise<void> shutdown;
    const monitor::shutdown_completion_handler on_shutdown = [&] {
      shutdown.set_value();
    };
    m->async_shutdown(on_shutdown);
    wait(shutdown.get_future());
    expect(static_cast<bool>(on_shutdown));

    const auto object_id = pqrs::dispatcher::make_new_object_id();
    f.dispatcher->attach(object_id);
    const auto* barrier_id = &object_id;
    auto dispatcher = f.dispatcher.get();
    auto run_loop = f.run_loop.get();
    auto target = m.get();

    enum class request { start,
                         stop,
                         shutdown };
    for (auto kind : {request::start, request::stop, request::shutdown}) {
      auto consumed = std::make_shared<std::promise<bool>>();
      auto retired = std::make_shared<std::promise<bool>>();
      f.run_loop->enqueue(^{
        const auto run_loop_id = std::this_thread::get_id();
        auto capture = std::shared_ptr<void>(nullptr, [retired, dispatcher, run_loop, barrier_id, run_loop_id](void*) {
          auto barrier = std::make_shared<std::promise<void>>();
          auto crossed_run_loop = barrier->get_future();
          dispatcher->enqueue(*barrier_id, [barrier, run_loop] {
            run_loop->enqueue(^{ barrier->set_value(); });
          });
          crossed_run_loop.wait();
          retired->set_value(std::this_thread::get_id() != run_loop_id);
        });

        auto handler = [capture = std::move(capture)](auto&&...) {};
        switch (kind) {
          case request::start: {
            monitor::start_completion_handler completion(std::move(handler));
            target->async_start(std::move(completion));
            consumed->set_value(!completion);
            break;
          }
          case request::stop: {
            monitor::stop_completion_handler completion(std::move(handler));
            target->async_stop(std::move(completion));
            consumed->set_value(!completion);
            break;
          }
          case request::shutdown: {
            monitor::shutdown_completion_handler completion(std::move(handler));
            target->async_shutdown(std::move(completion));
            consumed->set_value(!completion);
            break;
          }
        }
      });

      expect(wait(consumed->get_future()));
      expect(wait(retired->get_future()));
    }
    f.dispatcher->detach(object_id);
  };

  "shutdown cancels accepted start and stop requests once on the dispatcher"_test = [] {
    for (bool pause_run_loop : {false, true}) {
      fixture f(0, 0);
      auto m = f.make_monitor();
      std::vector<monitor::start_result> starts;
      std::vector<monitor::stop_status> stops;
      bool start_on_dispatcher = false;
      bool stop_on_dispatcher = false;
      size_t results_at_shutdown = 0;
      std::promise<void> shutdown;
      std::promise<void> release_run_loop;

      f.with_dispatcher_paused([&] {
        if (pause_run_loop) {
          auto gate = std::make_shared<std::future<void>>(release_run_loop.get_future());
          f.run_loop->enqueue(^{ gate->wait(); });
        }

        m->async_start([&](auto result) {
          start_on_dispatcher = f.dispatcher->dispatcher_thread();
          starts.push_back(result);
        });
        m->async_stop([&](auto status) {
          stop_on_dispatcher = f.dispatcher->dispatcher_thread();
          stops.push_back(status);
        });
        m->async_stop();
        if (!pause_run_loop) {
          f.sync_run_loop();
        }

        m->async_shutdown([&] {
          results_at_shutdown = starts.size() + stops.size();
          shutdown.set_value();
        });
        if (pause_run_loop) {
          release_run_loop.set_value();
        }
        f.sync_run_loop();
      });

      wait(shutdown.get_future());
      expect(start_on_dispatcher);
      expect(stop_on_dispatcher);
      expect(results_at_shutdown == 2_u);
      if (expect(starts.size() == 1_u)) {
        expect(starts.front().status == monitor::start_status::cancelled);
        expect(!starts.front().setup_error && !starts.front().match_registration_error &&
               !starts.front().termination_registration_error);
      }
      if (expect(stops.size() == 1_u)) {
        expect(stops.front() == monitor::stop_status::cancelled);
      }
      expect(notification_registrations == (pause_run_loop ? 0U : 2U));
      expect(notification_ports_destroyed == (pause_run_loop ? 0U : 1U));
    }
  };

  "shutdown waits for capture destructors that need both workers"_test = [] {
    fixture f(0, 0);
    auto m = f.make_monitor();
    std::promise<void> destructor_entered;
    std::promise<void> release_destructor;
    auto destructor_gate = release_destructor.get_future().share();

    std::atomic<bool> released{false};
    std::atomic<bool> earlier_capture_released{false};
    std::promise<void> earlier_destructor_entered;
    std::shared_ptr<void> earlier_capture(nullptr, [&](void*) {
      earlier_destructor_entered.set_value();
      destructor_gate.wait();
      earlier_capture_released = true;
    });
    auto earlier_connection = m->connect({.service_matched = [earlier_capture](auto, auto) {}});
    earlier_capture.reset();
    earlier_connection.reset();
    wait(earlier_destructor_entered.get_future());
    auto dispatcher_barrier = pqrs::dispatcher::make_new_object_id();
    f.dispatcher->attach(dispatcher_barrier);

    // The last reference belongs to the subscription and the queued stop.
    std::shared_ptr<void> capture(nullptr, [&](void*) {
      destructor_entered.set_value();
      destructor_gate.wait();

      auto run_loop_ready = std::make_shared<std::promise<void>>();
      f.run_loop->enqueue(^{ run_loop_ready->set_value(); });
      run_loop_ready->get_future().wait();

      std::promise<void> dispatcher_ready;
      f.dispatcher->enqueue(dispatcher_barrier, [&] {
        dispatcher_ready.set_value();
      });
      dispatcher_ready.get_future().wait();
      released = true;
    });

    auto connection = m->connect({.service_matched = [capture](auto, auto) {}});
    std::optional<monitor::stop_status> stop_result;
    std::promise<void> shutdown;
    auto completed = shutdown.get_future();
    bool completed_on_dispatcher = false;
    bool released_before_completion = false;
    unsigned int ports_destroyed_at_completion = 0;

    f.with_dispatcher_paused([&] {
      m->async_start();
      f.sync_run_loop();
      m->async_stop([&, capture](auto status) {
        stop_result = status;
      });
      capture.reset();
      m->async_shutdown([&] {
        completed_on_dispatcher = f.dispatcher->dispatcher_thread();
        released_before_completion = released.load() && earlier_capture_released.load();
        ports_destroyed_at_completion = notification_ports_destroyed;
        shutdown.set_value();
      });
      f.sync_run_loop();
    });

    wait(destructor_entered.get_future());
    expect(completed.wait_for(0s) == std::future_status::timeout);
    release_destructor.set_value();
    wait(std::move(completed));
    expect(completed_on_dispatcher);
    expect(released_before_completion);
    expect(ports_destroyed_at_completion == 1_u);
    expect(stop_result && *stop_result == monitor::stop_status::cancelled);
    expect(!connection.connected());
    f.dispatcher->detach(dispatcher_barrier);
  };

  "a throwing shutdown handler leaves later completions deliverable"_test = [] {
    std::promise<std::string> exception_reported;
    fixture f(0, 0, [&](const auto& task) {
      try {
        task();
      } catch (const std::runtime_error& e) {
        exception_reported.set_value(e.what());
      }
    });
    auto m = f.make_monitor();
    std::promise<bool> completed;

    f.with_dispatcher_paused([&] {
      m->async_shutdown([] {
        throw std::runtime_error("first shutdown handler failed");
      });
      m->async_shutdown([&] {
        completed.set_value(f.dispatcher->dispatcher_thread());
      });
      f.sync_run_loop();
    });

    expect(wait(exception_reported.get_future()) == "first shutdown handler failed");
    expect(wait(completed.get_future()));
  };

  "shutdown is terminal and can notify additional callers on the dispatcher"_test = [] {
    fixture f(0, 0);
    auto m = f.make_monitor();
    auto capture = std::make_shared<int>(42);
    auto weak_capture = std::weak_ptr(capture);

    auto object_id = pqrs::dispatcher::make_new_object_id();
    f.dispatcher->attach(object_id);
    std::promise<void> shutdown;
    bool completed_on_dispatcher = false;
    bool completion_kept_capture = false;
    auto match_handler = [](auto, auto) {};
    std::atomic<unsigned int> late_matches{0};

    f.dispatcher->enqueue(object_id, [&] {
      m->async_shutdown();
      m->async_shutdown([&, capture] {
        completion_kept_capture = !weak_capture.expired();
        m->async_shutdown([&] {
          completed_on_dispatcher = f.dispatcher->dispatcher_thread();
          shutdown.set_value();
        });
      });
      capture.reset();
    });

    wait(shutdown.get_future());
    expect(completed_on_dispatcher);
    expect(completion_kept_capture);
    expect(!m->connect({.service_matched = match_handler}).connected());
    m->async_start([&](auto) {
      ++late_matches;
    });
    m->async_stop([&](auto) {
      ++late_matches;
    });
    f.sync_run_loop();
    f.with_dispatcher_paused([] {});
    expect(notification_registrations == 0_u);
    expect(late_matches.load() == 0_u);
    f.dispatcher->detach(object_id);
  };

  "a stopped monitor can shut down before its workers terminate"_test = [] {
    std::weak_ptr<pqrs::cf::run_loop_thread> run_loop;
    {
      fixture f(0, 0);
      run_loop = f.run_loop;
      auto m = f.make_monitor();
      std::promise<monitor::start_result> started;
      m->async_start([&](auto result) {
        started.set_value(result);
      });
      expect(wait(started.get_future()).status == monitor::start_status::started);
      std::promise<monitor::stop_status> stopped;
      m->async_stop([&](auto status) {
        stopped.set_value(status);
      });
      expect(wait(stopped.get_future()) == monitor::stop_status::stopped);
      expect(notification_ports_destroyed == 1_u);

      std::promise<void> shutdown;
      m->async_shutdown([&] {
        shutdown.set_value();
      });
      wait(shutdown.get_future());
      f.run_loop->terminate();
      f.dispatcher->terminate();
      m.reset();
    }
    expect(run_loop.expired());
  };

  "destroying a monitor on its run loop skips pending start and stop"_test = [] {
    fixture f(0, 0);
    auto m = f.make_monitor();
    auto owner = &m;
    f.run_loop->enqueue(^{
      (*owner)->async_start();
      (*owner)->async_stop();
      owner->reset();
    });
    f.sync_run_loop();
    // The first barrier can be in the same run-loop turn that queued start and stop.
    f.sync_run_loop();
    expect(m == nullptr);
    expect(notification_registrations == 0_u);
  };

  "monitors sharing a run loop and dispatcher can be destroyed on both threads"_test = [] {
    fixture f(0, 1);
    auto run_loop_destroyed = std::make_shared<std::promise<void>>();
    std::promise<void> dispatcher_destroyed;
    auto on_run_loop = f.make_monitor();
    auto on_dispatcher = f.make_monitor();

    auto match_subscription = on_run_loop->connect({
        .service_matched = [&](auto, auto) {
          auto destroy_on_run_loop = &on_run_loop;
          auto run_loop_entered = std::make_shared<std::promise<void>>();
          auto destroyed = run_loop_destroyed;
          f.run_loop->enqueue(^{
            run_loop_entered->set_value();
            destroy_on_run_loop->reset();
            destroyed->set_value();
          });
          wait(run_loop_entered->get_future());

          // The other destructor can return while this dispatcher callback is running.
          wait(run_loop_destroyed->get_future());
          on_dispatcher.reset();
          dispatcher_destroyed.set_value();
        },
    });

    on_dispatcher->async_start();
    f.sync_run_loop();
    on_run_loop->async_start();

    wait(dispatcher_destroyed.get_future());
    f.sync_run_loop();
    expect(notification_registrations == 4_u);
    expect(notification_ports_destroyed == 2_u);
  };

  "stopping skips queued scans even when observation restarts"_test = [] {
    for (bool restart : {false, true}) {
      fixture f(0, 1);
      unsigned int matches = 0;
      auto m = f.make_monitor();
      auto match_subscription = m->connect({.service_matched = [&](auto, auto) {
        ++matches;
      }});

      f.with_dispatcher_paused([&] {
        m->async_start();
        m->async_stop();
        f.sync_run_loop();
        expect(notification_ports_destroyed == 1_u);
        if (restart) {
          m->async_start();
          f.sync_run_loop();
        }
      });

      const auto expected = restart ? 1U : 0U;
      expect(scans == expected);
      expect(matches == expected);
    }
  };

  "stopping skips a queued scan error"_test = [] {
    fixture f(0, 0);
    unsigned int errors = 0;
    auto m = f.make_monitor();
    auto error_subscription = m->connect({.error_occurred = [&](const auto&, auto) {
      ++errors;
    }});
    scan_result = [&] {
      m->async_stop();
      f.sync_run_loop();
      return kIOReturnError;
    };

    f.with_dispatcher_paused([&] {
      m->async_start();
      f.sync_run_loop();
    });
    expect(scans == 1_u);
    expect(notification_ports_destroyed == 1_u);
    expect(errors == 0_u);

    scan_result = [] {
      return kIOReturnError;
    };
    f.with_dispatcher_paused([&] {
      m->async_start();
      f.sync_run_loop();
    });
    expect(scans == 2_u);
    expect(errors == 1_u);
  };

  "a scan resolves each registry ID once when reconciling services"_test = [] {
    fixture f(3, 2);
    std::vector<pqrs::osx::iokit_registry_entry_id::value_t> terminated_ids;
    auto m = f.make_monitor();
    auto termination_subscription = m->connect({.service_terminated = [&](auto id) {
      terminated_ids.push_back(id);
    }});

    f.with_dispatcher_paused([&] {
      m->async_start();
      f.sync_run_loop();
    });

    expect(scans == 1_u);
    expect(registry_id_queries.load() == 5_u);
    expect(terminated_ids == std::vector{pqrs::osx::iokit_registry_entry_id::value_t(103)});
  };

  "incomplete scans track consecutive misses separately and complete scans terminate immediately"_test = [] {
    fixture f(3, 2);
    auto m = f.make_monitor();
    using registry_id = pqrs::osx::iokit_registry_entry_id::value_t;
    std::vector<registry_id> terminated;
    auto termination_subscription = m->connect({.service_terminated = [&](auto id) {
      terminated.push_back(id);
    }});
    unreadable_scanned_service = 102;
    f.with_dispatcher_paused([&] {
      m->async_start();
      f.sync_run_loop();
    });

    auto advance_scan = [&](unsigned int services, std::optional<io_registry_entry_t> unreadable, bool enumeration_fails = false) {
      f.with_dispatcher_paused([&] {
        scanned_services = services;
        unreadable_scanned_service = unreadable;
        scan_result = enumeration_fails ? std::function<kern_return_t()>([] {
          return kIOReturnNoResources;
        })
                                        : nullptr;
        f.clock->set_now(f.clock->now() + 3s);
      });
      f.with_dispatcher_paused([] {});
    };

    expect(scans == 1_u);
    expect(terminated.empty());
    advance_scan(2, 102);
    expect(terminated.empty());
    advance_scan(2, 101); // 102 returns; only 103 has missed all three scans.
    expect(terminated == std::vector{registry_id(103)});
    advance_scan(2, 102);
    advance_scan(2, 102, true); // A failed enumeration breaks the streak.
    advance_scan(2, 102);
    advance_scan(2, 102);
    expect(terminated == std::vector{registry_id(103)});
    advance_scan(2, 102);
    expect(terminated == std::vector{registry_id(103), registry_id(102)});

    advance_scan(2, std::nullopt); // 102 is visible again.
    advance_scan(1, 101);          // Only one unfinished scan misses 102.
    expect(terminated.size() == 2_u);
    advance_scan(1, std::nullopt); // A complete scan confirms that 102 is gone.
    expect(terminated == std::vector{registry_id(103), registry_id(102), registry_id(102)});
    expect(scans == 11_u);

    std::promise<void> shutdown;
    m->async_shutdown([&] {
      shutdown.set_value();
    });
    wait(shutdown.get_future());
  };

  "stopping and restarting publishes the same service again"_test = [] {
    fixture f(1, 1);
    std::promise<void> first_match;
    std::promise<void> second_match;
    std::vector<pqrs::osx::iokit_registry_entry_id::value_t> matched_ids;
    auto m = f.make_monitor();
    auto match_subscription = m->connect({
        .service_matched = [&](auto id, auto) {
          matched_ids.push_back(id);
          if (matched_ids.size() == 1) {
            first_match.set_value();
          } else if (matched_ids.size() == 2) {
            second_match.set_value();
          }
        },
    });

    m->async_start();
    wait(first_match.get_future());
    m->async_stop();
    m->async_start();
    wait(second_match.get_future());
    m.reset();
    f.sync_run_loop();

    if (expect(matched_ids.size() == 2_u)) {
      expect(matched_ids[0] == matched_ids[1]);
    }
    expect(notification_registrations == 4_u);
    expect(notification_ports_destroyed == 2_u);
  };

  "disconnecting a subscription skips it during the current notification"_test = [] {
    fixture f(2, 2);
    auto m = f.make_monitor();
    pqrs::signal_slot::scoped_connection later;
    unsigned int first_calls = 0;
    unsigned int later_calls = 0;
    bool connected_after_disconnect = true;

    auto match_subscription = m->connect({
        .service_matched = [&](auto, auto) {
          ++first_calls;
          later.reset();
          connected_after_disconnect = later.connected();
        },
    });
    later = m->connect({.service_matched = [&](auto, auto) {
      ++later_calls;
    }});
    expect(later.connected());

    std::promise<monitor::start_result> started;
    m->async_start([&](auto result) {
      started.set_value(result);
    });
    expect(wait(started.get_future()).status == monitor::start_status::started);
    std::promise<void> shutdown;
    m->async_shutdown([&] {
      shutdown.set_value();
    });
    wait(shutdown.get_future());

    expect(first_calls == 2_u);
    expect(later_calls == 0_u);
    expect(!connected_after_disconnect);
  };

  "subscription scope controls notification delivery"_test = [] {
    fixture f(2, 2);
    auto m = f.make_monitor();
    unsigned int calls = 0;
    expect(!m->connect({}).connected());
    {
      const monitor::handlers callbacks{.service_matched = [&](auto, auto) {
        ++calls;
      }};
      auto subscription = m->connect(callbacks);
      expect(subscription.connected());
      expect(static_cast<bool>(callbacks.service_matched));
    }

    auto active_subscription = m->connect({.service_matched = [&](auto, auto) {
      ++calls;
    }});
    std::promise<monitor::start_result> started;
    m->async_start([&](auto result) {
      started.set_value(result);
    });
    expect(wait(started.get_future()).status == monitor::start_status::started);
    std::promise<void> shutdown;
    m->async_shutdown([&] {
      shutdown.set_value();
    });
    wait(shutdown.get_future());

    expect(calls == 2_u);
    expect(!active_subscription.connected());
  };

  "subscription callbacks retain their mutable state across notifications"_test = [] {
    fixture f(2, 2);
    auto m = f.make_monitor();
    std::vector<unsigned int> counts;
    auto match_subscription = m->connect({
        .service_matched = [&counts, count = 0u](auto, auto) mutable {
          counts.push_back(++count);
        },
    });

    std::promise<monitor::start_result> started;
    m->async_start([&](auto result) {
      started.set_value(result);
    });
    expect(wait(started.get_future()).status == monitor::start_status::started);
    std::promise<void> shutdown;
    m->async_shutdown([&] {
      shutdown.set_value();
    });
    wait(shutdown.get_future());

    expect(counts == std::vector{1u, 2u});
  };

  "a scan stops after its match callback destroys the monitor"_test = [] {
    fixture f(0, 2);
    std::promise<void> destroyed;
    unsigned int matches = 0;
    unsigned int later_matches = 0;
    auto m = f.make_monitor();
    auto match_subscription = m->connect({
        .service_matched = [&](auto, auto) {
          if (++matches == 1) {
            m.reset();
            destroyed.set_value();
          }
        },
    });
    auto later_subscription = m->connect({.service_matched = [&](auto, auto) {
      ++later_matches;
    }});
    m->async_start();

    wait(destroyed.get_future());
    f.dispatcher->terminate();
    expect(matches == 1_u);
    expect(later_matches == 0_u);
  };

  "a scan stops after its termination callback destroys the monitor"_test = [] {
    fixture f(2, 0);
    std::promise<void> destroyed;
    unsigned int matches = 0;
    unsigned int terminations = 0;
    auto m = f.make_monitor();
    const auto on_termination = [&](auto) {
      if (++terminations == 1) {
        m.reset();
        destroyed.set_value();
      }
    };
    auto subscription = m->connect({
        .service_matched = [&](auto, auto) {
          ++matches;
        },
        .service_terminated = on_termination,
    });
    m->async_start();

    wait(destroyed.get_future());
    f.dispatcher->terminate();
    expect(matches == 2_u);
    expect(terminations == 1_u);
  };
}
