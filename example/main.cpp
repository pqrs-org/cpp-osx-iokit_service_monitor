#include <IOKit/hid/IOHIDDevice.h>
#include <csignal>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/iokit_service_monitor.hpp>
#include <pqrs/thread_wait.hpp>

namespace {
auto global_wait = pqrs::make_thread_wait();
}

int main() {
  std::signal(SIGINT, [](int) {
    global_wait->notify();
  });

  auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(
      time_source,
      pqrs::osx::autorelease_pool::execute_with_autorelease_pool);
  auto run_loop_thread = std::make_shared<pqrs::cf::run_loop_thread>(
      pqrs::cf::run_loop_thread::failure_policy::abort,
      pqrs::osx::autorelease_pool::execute_with_autorelease_pool);

  if (auto matching_dictionary = IOServiceMatching(kIOHIDDeviceKey)) {
    auto service_monitor = pqrs::osx::iokit_service_monitor::make(dispatcher,
                                                                  run_loop_thread,
                                                                  matching_dictionary);
    CFRelease(matching_dictionary);
    if (!service_monitor) {
      run_loop_thread->terminate();
      dispatcher->terminate();
      return 1;
    }

    const auto on_match = [](auto&& registry_entry_id, auto&& service_ptr) {
      std::cout << "service_matched registry_entry_id:" << registry_entry_id << std::endl;

      io_name_t name;
      pqrs::osx::kern_return r = IORegistryEntryGetName(*service_ptr, name);
      if (r) {
        std::cout << "IORegistryEntryGetName: " << name << std::endl;
      } else {
        std::cout << "IORegistryEntryGetName Error: " << r << std::endl;
      }

      std::cout << std::endl;
    };

    const auto on_termination = [](auto&& registry_entry_id) {
      std::cout << "service_terminated registry_entry_id:" << registry_entry_id << std::endl;
      std::cout << std::endl;
    };

    const auto on_error = [](auto&& message, auto&& result) {
      std::cerr << "error_occurred " << message << " " << result << std::endl;
    };

    auto subscription = service_monitor->connect({
        .service_matched = on_match,
        .service_terminated = on_termination,
        .error_occurred = on_error,
    });

    service_monitor->async_start();

    global_wait->wait_notice();

    auto shutdown = pqrs::make_thread_wait();
    service_monitor->async_shutdown([shutdown] {
      shutdown->notify();
    });
    shutdown->wait_notice();
  }

  run_loop_thread->terminate();
  run_loop_thread = nullptr;

  dispatcher->terminate();
  dispatcher = nullptr;

  std::cout << "finished" << std::endl;

  return 0;
}
