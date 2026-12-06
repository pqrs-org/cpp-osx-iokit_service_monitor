#include <IOKit/IOKitLib.h>
#include <atomic>
#include <boost/ut.hpp>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <vector>

namespace {
using namespace std::chrono_literals;

// The real dispatcher and run loop are used with synthetic IOKit iterators.
// Each iterator is consumed on the same thread that created it.
thread_local unsigned int remaining_services = 0;
unsigned int initially_matched_services = 0;
unsigned int scanned_services = 0;
unsigned int notification_registrations = 0;
unsigned int notification_ports_destroyed = 0;
unsigned int scans = 0;
std::atomic<unsigned int> registry_id_queries{0};
std::function<kern_return_t()> scan_result;

kern_return_t fake_add_matching_notification(IONotificationPortRef,
                                             const io_name_t type,
                                             CFDictionaryRef matching,
                                             IOServiceMatchingCallback,
                                             void*,
                                             io_iterator_t* iterator) {
  CFRelease(matching);
  ++notification_registrations;
  remaining_services = std::strcmp(type, kIOFirstMatchNotification) == 0 ? initially_matched_services : 0;
  *iterator = 1;
  return KERN_SUCCESS;
}

void fake_destroy_notification_port(IONotificationPortRef port) {
  IONotificationPortDestroy(port);
  ++notification_ports_destroyed;
}

kern_return_t fake_get_matching_services(mach_port_t, CFDictionaryRef matching, io_iterator_t* iterator) {
  CFRelease(matching);
  ++scans;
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
  *id = service;
  return KERN_SUCCESS;
}

kern_return_t fake_retain_or_release(io_object_t) {
  return KERN_SUCCESS;
}
} // namespace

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

void wait(std::future<void> future) {
  if (!boost::ut::expect(future.wait_for(5s) == std::future_status::ready)) {
    // A stuck destructor cannot be joined by fixture cleanup.
    std::abort();
  }
  future.get();
}

struct fixture final {
  fixture(unsigned int initial_services, unsigned int scan_services) {
    initially_matched_services = initial_services;
    scanned_services = scan_services;
    notification_registrations = 0;
    notification_ports_destroyed = 0;
    scans = 0;
    registry_id_queries = 0;
    scan_result = {};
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
    dispatcher->enqueue(object_id, [&] { drained.set_value(); }, clock->now());
    release.set_value();
    wait(drained.get_future());
    dispatcher->detach(object_id);
  }

  std::shared_ptr<pqrs::dispatcher::pseudo_time_source> clock = std::make_shared<pqrs::dispatcher::pseudo_time_source>();
  std::shared_ptr<pqrs::dispatcher::dispatcher> dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(clock);
  std::shared_ptr<pqrs::cf::run_loop_thread> run_loop = std::make_shared<pqrs::cf::run_loop_thread>();
};
} // namespace

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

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

    on_run_loop->service_matched.connect([&](auto, auto) {
      auto destroy_on_run_loop = &on_run_loop;
      auto run_loop_entered = std::make_shared<std::promise<void>>();
      auto destroyed = run_loop_destroyed;
      f.run_loop->enqueue(^{
        run_loop_entered->set_value();
        destroy_on_run_loop->reset();
        destroyed->set_value();
      });
      wait(run_loop_entered->get_future());

      // The other destructor must wait for this in-flight callback to return.
      on_dispatcher.reset();
      dispatcher_destroyed.set_value();
    });

    on_dispatcher->async_start();
    f.sync_run_loop();
    on_run_loop->async_start();

    wait(dispatcher_destroyed.get_future());
    wait(run_loop_destroyed->get_future());
    f.sync_run_loop();
    expect(notification_registrations == 4_u);
    expect(notification_ports_destroyed == 2_u);
  };

  "stopping skips queued scans even when observation restarts"_test = [] {
    for (bool restart : {false, true}) {
      fixture f(0, 1);
      unsigned int matches = 0;
      auto m = f.make_monitor();
      m->service_matched.connect([&](auto, auto) { ++matches; });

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
    m->error_occurred.connect([&](const auto&, auto) { ++errors; });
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

    scan_result = [] { return kIOReturnError; };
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
    m->service_terminated.connect([&](auto id) { terminated_ids.push_back(id); });

    f.with_dispatcher_paused([&] {
      m->async_start();
      f.sync_run_loop();
    });

    expect(scans == 1_u);
    expect(registry_id_queries.load() == 5_u);
    expect(terminated_ids == std::vector{pqrs::osx::iokit_registry_entry_id::value_t(103)});
  };

  "stopping and restarting publishes the same service again"_test = [] {
    fixture f(1, 1);
    std::promise<void> first_match;
    std::promise<void> second_match;
    std::vector<pqrs::osx::iokit_registry_entry_id::value_t> matched_ids;
    auto m = f.make_monitor();
    m->service_matched.connect([&](auto id, auto) {
      matched_ids.push_back(id);
      if (matched_ids.size() == 1) {
        first_match.set_value();
      } else if (matched_ids.size() == 2) {
        second_match.set_value();
      }
    });

    m->async_start();
    wait(first_match.get_future());
    m->async_stop();
    m->async_start();
    wait(second_match.get_future());
    m.reset();

    if (expect(matched_ids.size() == 2_u)) {
      expect(matched_ids[0] == matched_ids[1]);
    }
    expect(notification_registrations == 4_u);
    expect(notification_ports_destroyed == 2_u);
  };

  "a scan stops after its match callback destroys the monitor"_test = [] {
    fixture f(0, 2);
    std::promise<void> destroyed;
    unsigned int matches = 0;
    auto m = f.make_monitor();
    m->service_matched.connect([&](auto, auto) {
      if (++matches == 1) {
        m.reset();
        destroyed.set_value();
      }
    });
    m->async_start();

    wait(destroyed.get_future());
    f.dispatcher->terminate();
    expect(matches == 1_u);
  };

  "a scan stops after its termination callback destroys the monitor"_test = [] {
    fixture f(2, 0);
    std::promise<void> destroyed;
    unsigned int matches = 0;
    unsigned int terminations = 0;
    auto m = f.make_monitor();
    m->service_matched.connect([&](auto, auto) { ++matches; });
    m->service_terminated.connect([&](auto) {
      if (++terminations == 1) {
        m.reset();
        destroyed.set_value();
      }
    });
    m->async_start();

    wait(destroyed.get_future());
    f.dispatcher->terminate();
    expect(matches == 2_u);
    expect(terminations == 1_u);
  };
}
