#include <CoreFoundation/CFPropertyList.h>
#include <CoreFoundation/CFRunLoop.h>
#include <IOKit/IOKitLib.h>
#include <algorithm>
#include <atomic>
#include <boost/ut.hpp>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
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
std::function<kern_return_t()> scan_result;
std::optional<io_registry_entry_t> unreadable_scanned_service;
struct notification_callback final {
  IOServiceMatchingCallback callback;
  void* refcon;
  io_iterator_t iterator;
};
std::function<void(bool,
                   notification_callback)>
    observe_notification_registration;
std::function<void(CFDictionaryRef)> observe_registration_dictionary;
std::function<void(CFDictionaryRef)> observe_scan_dictionary;
bool fail_notification_port = false;
bool fail_property_list_copy = false;
std::optional<kern_return_t> match_registration_error;
std::optional<kern_return_t> termination_registration_error;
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
  const auto is_match = std::strcmp(type,
                                    kIOFirstMatchNotification) == 0;
  if (const auto& error = is_match ? match_registration_error : termination_registration_error) {
    return *error;
  }
  remaining_services = is_match ? initially_matched_services : 0;
  *iterator = 1;
  if (observe_notification_registration) {
    observe_notification_registration(is_match, {callback,
                                                 refcon,
                                                 *iterator});
  }
  return KERN_SUCCESS;
}

CFPropertyListRef fake_copy_property_list(CFAllocatorRef allocator, CFPropertyListRef value, CFOptionFlags options) {
  return fail_property_list_copy ? nullptr : CFPropertyListCreateDeepCopy(allocator,
                                                                          value,
                                                                          options);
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

#define CFPropertyListCreateDeepCopy fake_copy_property_list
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

class dispatcher_test_task final : public pqrs::dispatcher::dispatcher_client {
public:
  explicit dispatcher_test_task(std::weak_ptr<pqrs::dispatcher::dispatcher> dispatcher)
      : dispatcher_client(std::move(dispatcher)) {
  }

  ~dispatcher_test_task() override {
    detach_from_dispatcher();
  }
};

template <typename T>
T wait(std::future<T> future) {
  if (!boost::ut::expect(future.wait_for(5s) == std::future_status::ready)) {
    // A stuck destructor cannot be joined by fixture cleanup.
    std::abort();
  }
  return future.get();
}

template <typename T, typename Error>
void expect_make_error(std::expected<T, Error> result, Error error) {
  boost::ut::expect(!result);
  if (!result) {
    boost::ut::expect(result.error() == error);
  }
}

struct fixture final {
  fixture(unsigned int initial_services,
          unsigned int scan_services,
          pqrs::dispatcher::dispatcher::execution_wrapper wrapper = {})
      : dispatcher(std::make_shared<pqrs::dispatcher::dispatcher>(clock,
                                                                  std::move(wrapper))) {
    monitor::initialize_shared_run_loop_thread(pqrs::cf::run_loop_thread::failure_policy::abort);
    run_loop = pqrs::osx::detail::iokit_service_monitor_shared_run_loop_thread::instance().acquire().thread();
    initially_matched_services = initial_services;
    scanned_services = scan_services;
    notification_registrations = 0;
    notification_ports_destroyed = 0;
    scans = 0;
    scan_result = {};
    unreadable_scanned_service.reset();
    observe_notification_registration = {};
    observe_registration_dictionary = {};
    observe_scan_dictionary = {};
    fail_notification_port = false;
    fail_property_list_copy = false;
    match_registration_error.reset();
    termination_registration_error.reset();
    clock->set_now(pqrs::dispatcher::time_point(2ms));
  }

  ~fixture() {
    dispatcher->terminate();
    run_loop = nullptr;
    monitor::terminate_shared_run_loop_thread();
  }

  auto make_monitor(monitor::handlers callbacks = {}) const {
    auto matching = pqrs::cf::adopt_cf_ptr(CFDictionaryCreate(kCFAllocatorDefault,
                                                              nullptr,
                                                              nullptr,
                                                              0,
                                                              nullptr,
                                                              nullptr));
    return monitor::make({
                             .dispatcher = dispatcher,
                             .matching_dictionary = *matching,
                             .handlers = std::move(callbacks),
                         })
        .value();
  }

  auto sync_run_loop() const {
    auto done = std::make_shared<std::promise<void>>();
    run_loop->enqueue(^{
      done->set_value();
    });
    wait(done->get_future());
  }

  void with_dispatcher_paused(const auto& commands) const {
    dispatcher_test_task dispatcher_task(dispatcher);
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();
    dispatcher_task.enqueue_to_dispatcher([&] {
      entered.set_value();
      gate.wait();
    });
    wait(entered.get_future());
    commands();

    // Immediate work, including work queued by the timer, runs before this
    // barrier. The fixed clock keeps periodic scans beyond the barrier.
    std::promise<void> drained;
    dispatcher_task.enqueue_to_dispatcher(
        [&] {
          drained.set_value();
        },
        clock->now());
    release.set_value();
    wait(drained.get_future());
  }

  std::shared_ptr<pqrs::dispatcher::pseudo_time_source> clock = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
  std::shared_ptr<pqrs::dispatcher::dispatcher> dispatcher;
  std::shared_ptr<pqrs::cf::run_loop_thread> run_loop;
};
} // namespace

extern char** environ;

int main(int argc, char* argv[]) {
  if (argc == 2 && std::strcmp(argv[1],
                               "--abort-run-loop") == 0) {
    fixture f(0,
              0);
    auto m = f.make_monitor();
    auto* owner = &m;
    std::promise<void> completed;
    auto* done = &completed;
    f.run_loop->enqueue(^{
      owner->reset();
      done->set_value();
    });
    wait(completed.get_future());
    return 1;
  }
  if (argc == 2 && std::strcmp(argv[1],
                               "--abort-notification") == 0) {
    fixture f(1,
              1);
    std::unique_ptr<monitor> m;
    f.with_dispatcher_paused([&] {
      m = f.make_monitor({.service_matched = [&](auto,
                                                 auto) {
        m.reset();
      }});
      f.sync_run_loop();
    });
    return 1;
  }

  using namespace boost::ut;
  using namespace boost::ut::literals;

  "destruction on the run loop or in a notification callback aborts"_test = [program = argv[0]] {
    for (const auto* mode : {"--abort-run-loop",
                             "--abort-notification"}) {
      pid_t child;
      char* arguments[] = {const_cast<char*>(program),
                           const_cast<char*>(mode),
                           nullptr};
      expect(posix_spawn(&child,
                         program,
                         nullptr,
                         nullptr,
                         arguments,
                         environ) == 0);
      int status = 0;
      expect(waitpid(child,
                     &status,
                     0) == child);
      expect(WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT);
    }
  };

  "make requires an initialized shared run loop"_test = [] {
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(
        std::make_shared<pqrs::dispatcher::pseudo_time_source>());
    auto matching = pqrs::cf::adopt_cf_ptr(CFDictionaryCreate(kCFAllocatorDefault,
                                                              nullptr,
                                                              nullptr,
                                                              0,
                                                              nullptr,
                                                              nullptr));
    expect_make_error(monitor::make({
                          .dispatcher = dispatcher,
                          .matching_dictionary = *matching,
                          .handlers = {},
                      }),
                      monitor::make_error::shared_run_loop_unavailable);
    dispatcher->terminate();
  };

  "make rejects missing or invalid matching dictionaries"_test = [] {
    fixture f(0,
              0);
    expect_make_error(monitor::make({
                          .dispatcher = f.dispatcher,
                          .matching_dictionary = nullptr,
                          .handlers = {},
                      }),
                      monitor::make_error::invalid_matching_dictionary);

    auto invalid = pqrs::cf::adopt_cf_ptr(CFDictionaryCreateMutable(kCFAllocatorDefault,
                                                                    0,
                                                                    &kCFTypeDictionaryKeyCallBacks,
                                                                    &kCFTypeDictionaryValueCallBacks));
    CFDictionarySetValue(*invalid,
                         CFSTR("invalid"),
                         kCFNull);
    expect_make_error(monitor::make({
                          .dispatcher = f.dispatcher,
                          .matching_dictionary = *invalid,
                          .handlers = {},
                      }),
                      monitor::make_error::invalid_matching_dictionary);
  };

  "make reports matching dictionary copy failure before native setup"_test = [] {
    fixture f(0,
              0);
    auto matching = pqrs::cf::adopt_cf_ptr(CFDictionaryCreate(kCFAllocatorDefault,
                                                              nullptr,
                                                              nullptr,
                                                              0,
                                                              nullptr,
                                                              nullptr));
    fail_property_list_copy = true;
    expect_make_error(monitor::make({.dispatcher = f.dispatcher,
                                     .matching_dictionary = *matching}),
                      monitor::make_error::matching_dictionary_copy_failed);
    fail_property_list_copy = false;
    expect(notification_registrations == 0_u);
    expect(notification_ports_destroyed == 0_u);
  };

  "make rejects an unavailable dispatcher"_test = [] {
    fixture f(0,
              0);
    auto matching = pqrs::cf::adopt_cf_ptr(CFDictionaryCreate(kCFAllocatorDefault,
                                                              nullptr,
                                                              nullptr,
                                                              0,
                                                              nullptr,
                                                              nullptr));
    expect_make_error(monitor::make({
                          .dispatcher = std::weak_ptr<pqrs::dispatcher::dispatcher>{},
                          .matching_dictionary = *matching,
                          .handlers = {},
                      }),
                      monitor::make_error::dispatcher_unavailable);

    f.dispatcher->terminate();
    expect_make_error(monitor::make({
                          .dispatcher = f.dispatcher,
                          .matching_dictionary = *matching,
                          .handlers = {},
                      }),
                      monitor::make_error::dispatcher_unavailable);
  };

  "make rejects unavailable dispatchers from the native run loop without constructing a monitor"_test = [] {
    fixture f(0,
              0);
    auto matching = pqrs::cf::adopt_cf_ptr(CFDictionaryCreate(kCFAllocatorDefault,
                                                              nullptr,
                                                              nullptr,
                                                              0,
                                                              nullptr,
                                                              nullptr));
    auto dispatcher = f.dispatcher;
    dispatcher->terminate();
    auto done = std::make_shared<std::promise<bool>>();
    f.run_loop->enqueue(^{
      auto missing = monitor::make({.matching_dictionary = *matching});
      auto stopped = monitor::make({
          .dispatcher = dispatcher,
          .matching_dictionary = *matching,
      });
      done->set_value(!missing && !stopped &&
                      missing.error() == monitor::make_error::dispatcher_unavailable &&
                      stopped.error() == monitor::make_error::dispatcher_unavailable);
    });
    expect(wait(done->get_future()));
    expect(notification_registrations == 0_u);
    expect(notification_ports_destroyed == 0_u);
  };

  "make supports named arguments with default empty handlers"_test = [] {
    fixture f(0,
              0);
    expect_make_error(monitor::make({}),
                      monitor::make_error::dispatcher_unavailable);
    expect_make_error(monitor::make({.dispatcher = f.dispatcher}),
                      monitor::make_error::invalid_matching_dictionary);
    auto matching = pqrs::cf::adopt_cf_ptr(CFDictionaryCreate(kCFAllocatorDefault,
                                                              nullptr,
                                                              nullptr,
                                                              0,
                                                              nullptr,
                                                              nullptr));
    auto m = monitor::make({
                               .dispatcher = f.dispatcher,
                               .matching_dictionary = *matching,
                           })
                 .value();
    expect(static_cast<bool>(m));
    f.sync_run_loop();
    expect(notification_registrations == 2_u);
    m.reset();
    expect(notification_ports_destroyed == 1_u);
  };

  "make installs handlers before starting monitoring"_test = [] {
    fixture f(1,
              1);
    std::promise<void> matched;
    auto m = monitor::make({
                               .dispatcher = f.dispatcher,
                               .matching_dictionary = *pqrs::cf::adopt_cf_ptr(CFDictionaryCreate(kCFAllocatorDefault,
                                                                                                 nullptr,
                                                                                                 nullptr,
                                                                                                 0,
                                                                                                 nullptr,
                                                                                                 nullptr)),
                               .handlers = {.service_matched = [&](auto,
                                                                   auto) {
                                 matched.set_value();
                               }},
                           })
                 .value();
    expect(static_cast<bool>(m));
    wait(matched.get_future());
    f.sync_run_loop();
    expect(notification_registrations == 2_u);
  };

  "make retries failed setup without another start request"_test = [] {
    fixture f(1,
              1);
    fail_notification_port = true;
    std::promise<void> failed;
    std::promise<void> matched;
    auto matching = pqrs::cf::adopt_cf_ptr(CFDictionaryCreate(kCFAllocatorDefault,
                                                              nullptr,
                                                              nullptr,
                                                              0,
                                                              nullptr,
                                                              nullptr));
    auto m = monitor::make({
                               .dispatcher = f.dispatcher,
                               .matching_dictionary = *matching,
                               .handlers = {
                                   .service_matched = [&](auto,
                                                          auto) {
                                     matched.set_value();
                                   },
                                   .error_occurred = [&](const auto&,
                                                         auto) {
                                     failed.set_value();
                                   },
                               },
                           })
                 .value();
    expect(static_cast<bool>(m));
    wait(failed.get_future());
    f.run_loop->enqueue(^{
      fail_notification_port = false;
    });
    f.sync_run_loop();
    wait(matched.get_future());
    f.sync_run_loop();
    expect(notification_registrations == 2_u);
  };

  "failed notification registration retries without restarting the scan timer"_test = [] {
    fixture f(0,
              0);
    termination_registration_error = kIOReturnUnsupported;
    std::promise<void> failed;
    std::promise<void> registered;
    observe_notification_registration = [&](bool is_match,
                                            auto) {
      if (!is_match) {
        registered.set_value();
      }
    };
    auto m = f.make_monitor({.error_occurred = [&](const auto&,
                                                   auto result) {
      if (result.get() == kIOReturnUnsupported) {
        failed.set_value();
      }
    }});
    wait(failed.get_future());
    f.with_dispatcher_paused([] {});
    expect(scans == 1_u);

    f.clock->set_now(pqrs::dispatcher::time_point(1s));
    f.run_loop->enqueue(^{
      termination_registration_error.reset();
    });
    f.sync_run_loop();
    wait(registered.get_future());
    f.with_dispatcher_paused([] {});
    expect(scans == 1_u);
  };

  "destruction cancels a pending start retry"_test = [] {
    fixture f(0,
              0);
    fail_notification_port = true;
    std::promise<void> failed;
    auto m = f.make_monitor({.error_occurred = [&](const auto&,
                                                   auto) {
      failed.set_value();
    }});
    wait(failed.get_future());

    m.reset();
    f.run_loop->enqueue(^{
      fail_notification_port = false;
    });
    f.sync_run_loop();
    std::this_thread::sleep_for(1100ms);
    f.sync_run_loop();
    expect(notification_registrations == 0_u);
  };

  "failed match registration scans initial services and reports errors"_test = [] {
    fixture f(0,
              2);
    match_registration_error = kIOReturnUnsupported;
    unreadable_scanned_service = 102;
    using registry_id = pqrs::osx::iokit_registry_entry_id::value_t;
    std::vector<registry_id> matched;
    std::vector<kern_return_t> errors;
    std::unique_ptr<monitor> m;
    f.with_dispatcher_paused([&] {
      m = f.make_monitor({
          .service_matched = [&](auto id,
                                 auto) {
            matched.push_back(id);
          },
          .error_occurred = [&](const auto&,
                                auto error) {
            errors.push_back(error.get());
          },
      });
      f.sync_run_loop();
    });
    expect(scans == 1_u);
    expect(matched == std::vector{registry_id(101)});
    expect(errors == std::vector<kern_return_t>{kIOReturnUnsupported,
                                                kIOReturnNotReadable});
  };

  "automatic start uses an immutable matching snapshot"_test = [] {
    fixture f(0,
              0);
    auto input = pqrs::cf::adopt_cf_ptr(CFDictionaryCreateMutable(kCFAllocatorDefault,
                                                                  0,
                                                                  &kCFTypeDictionaryKeyCallBacks,
                                                                  &kCFTypeDictionaryValueCallBacks));
    CFDictionarySetValue(*input,
                         CFSTR("class"),
                         CFSTR("original"));
    bool registration_used_snapshot = true;
    bool scan_used_snapshot = false;
    observe_registration_dictionary = [&](auto dictionary) {
      registration_used_snapshot &= CFEqual(CFDictionaryGetValue(dictionary,
                                                                 CFSTR("class")),
                                            CFSTR("original"));
    };
    observe_scan_dictionary = [&](auto dictionary) {
      scan_used_snapshot = CFEqual(CFDictionaryGetValue(dictionary,
                                                        CFSTR("class")),
                                   CFSTR("original"));
    };

    std::unique_ptr<monitor> m;
    f.with_dispatcher_paused([&] {
      m = monitor::make({
                            .dispatcher = f.dispatcher,
                            .matching_dictionary = *input,
                            .handlers = {},
                        })
              .value();
      CFDictionarySetValue(*input,
                           CFSTR("class"),
                           CFSTR("changed"));
      f.sync_run_loop();
    });
    expect(notification_registrations == 2_u);
    expect(registration_used_snapshot);
    expect(scan_used_snapshot);
  };

  "a throwing match handler is reported by the dispatcher"_test = [] {
    std::promise<std::string> reported;
    fixture f(1,
              1, [&](const auto& task) {
                try {
                  task();
                } catch (const std::runtime_error& error) {
                  reported.set_value(error.what());
                }
              });
    auto m = f.make_monitor({.service_matched = [](auto,
                                                   auto) {
      throw std::runtime_error("match handler failed");
    }});
    expect(static_cast<bool>(m));
    expect(wait(reported.get_future()) == "match handler failed");
  };

  "scan finishes all notifications and rethrows the first handler exception"_test = [] {
    std::vector<std::string> reported;
    fixture f(0,
              3, [&](const auto& task) {
                try {
                  task();
                } catch (const std::runtime_error& error) {
                  reported.emplace_back(error.what());
                }
              });
    unsigned int matches = 0;
    unsigned int terminations = 0;
    unsigned int errors = 0;
    std::unique_ptr<monitor> m;
    f.with_dispatcher_paused([&] {
      // The first scanned service is unreadable. The other two must still
      // be recorded and notified even when every handler throws.
      unreadable_scanned_service = 103;
      m = f.make_monitor({
          .service_matched = [&](auto,
                                 auto) {
            ++matches;
            throw std::runtime_error("match handler failed");
          },
          .service_terminated = [&](auto) {
            ++terminations;
            throw std::runtime_error("termination handler failed");
          },
          .error_occurred = [&](const auto&,
                                auto) {
            ++errors;
            throw std::runtime_error("scan error handler failed");
          },
      });
      f.sync_run_loop();
    });
    expect(matches == 2_u);
    expect(errors == 1_u);
    expect(terminations == 0_u);
    expect(reported == std::vector<std::string>{"scan error handler failed"});

    auto advance_scan = [&] {
      f.with_dispatcher_paused([&] {
        scanned_services = 0;
        unreadable_scanned_service.reset();
        f.clock->set_now(f.clock->now() + 3s);
      });
      f.with_dispatcher_paused([] {});
    };
    advance_scan();
    expect(terminations == 2_u);
    expect(reported == std::vector<std::string>{"scan error handler failed",
                                                "termination handler failed"});
    advance_scan();
    expect(terminations == 2_u);
    expect(reported.size() == 2_u);
    m.reset();
  };

  "monitor destruction waits for a handler passed to make"_test = [] {
    fixture f(1,
              1);
    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();
    auto matching = pqrs::cf::adopt_cf_ptr(CFDictionaryCreate(kCFAllocatorDefault,
                                                              nullptr,
                                                              nullptr,
                                                              0,
                                                              nullptr,
                                                              nullptr));
    auto m = monitor::make({
                               .dispatcher = f.dispatcher,
                               .matching_dictionary = *matching,
                               .handlers = {
                                   .service_matched = [&](auto,
                                                          auto) {
                                     entered.set_value();
                                     gate.wait();
                                   },
                               },
                           })
                 .value();
    expect(static_cast<bool>(m));
    wait(entered.get_future());

    std::promise<void> destroyed;
    auto finished = destroyed.get_future();
    std::thread destroyer([m = std::move(m), &destroyed]() mutable {
      m.reset();
      destroyed.set_value();
    });
    expect(finished.wait_for(20ms) == std::future_status::timeout);
    release.set_value();
    wait(std::move(finished));
    destroyer.join();
  };

  "dispatcher task can destroy a monitor outside notification delivery"_test = [] {
    fixture f(0,
              0);
    auto m = f.make_monitor();
    dispatcher_test_task task(f.dispatcher);
    std::promise<void> destroyed;
    task.enqueue_to_dispatcher([&] {
      m.reset();
      destroyed.set_value();
    });
    wait(destroyed.get_future());
    expect(m == nullptr);
  };

  "destruction waits for native cleanup on the run loop"_test = [] {
    fixture f(0,
              0);
    auto m = f.make_monitor();
    f.sync_run_loop();

    std::promise<void> entered;
    std::promise<void> release;
    auto gate = release.get_future();
    auto* gate_ptr = &gate;
    auto* entered_ptr = &entered;
    f.run_loop->enqueue(^{
      entered_ptr->set_value();
      gate_ptr->wait();
    });
    wait(entered.get_future());

    std::promise<unsigned int> destroyed;
    auto completed = destroyed.get_future();
    std::thread thread([&] {
      m.reset();
      destroyed.set_value(notification_ports_destroyed);
    });
    expect(completed.wait_for(0s) == std::future_status::timeout);
    release.set_value();
    expect(wait(std::move(completed)) == 1_u);
    thread.join();
  };

  "destruction releases handler captures before returning"_test = [] {
    fixture f(0,
              0);
    std::atomic<bool> destroyed{false};
    auto capture = std::shared_ptr<void>(nullptr, [&](void*) {
      destroyed = true;
    });
    auto m = f.make_monitor({.service_matched = [capture = std::move(capture)](auto,
                                                                               auto) {}});

    m.reset();
    expect(destroyed.load());
  };

  "incomplete scans track consecutive misses separately and complete scans terminate immediately"_test = [] {
    fixture f(3,
              2);
    using registry_id = pqrs::osx::iokit_registry_entry_id::value_t;
    std::vector<registry_id> terminated;
    unreadable_scanned_service = 102;
    std::unique_ptr<monitor> m;
    f.with_dispatcher_paused([&] {
      m = f.make_monitor({.service_terminated = [&](auto id) {
        terminated.push_back(id);
      }});
      f.sync_run_loop();
    });

    auto advance_scan = [&](unsigned int services,
                            std::optional<io_registry_entry_t> unreadable,
                            bool enumeration_fails = false) {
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
    advance_scan(2,
                 102);
    expect(terminated.empty());
    advance_scan(2,
                 101); // 102 returns; only 103 has missed all three scans.
    expect(terminated == std::vector{registry_id(103)});
    advance_scan(2,
                 102);
    advance_scan(2,
                 102,
                 true); // A failed enumeration breaks the streak.
    advance_scan(2,
                 102);
    advance_scan(2,
                 102);
    expect(terminated == std::vector{registry_id(103)});
    advance_scan(2,
                 102);
    expect(terminated == std::vector{registry_id(103),
                                     registry_id(102)});

    advance_scan(2,
                 std::nullopt); // 102 is visible again.
    advance_scan(1,
                 101); // Only one unfinished scan misses 102.
    expect(terminated.size() == 2_u);
    advance_scan(1,
                 std::nullopt); // A complete scan confirms that 102 is gone.
    expect(terminated == std::vector{registry_id(103),
                                     registry_id(102),
                                     registry_id(102)});
    expect(scans == 11_u);

    m.reset();
  };
}
