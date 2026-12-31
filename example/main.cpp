#include <IOKit/hid/IOHIDDevice.h>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <pqrs/osx/autorelease_pool.hpp>
#include <pqrs/osx/iokit_service_monitor.hpp>
#include <pthread.h>

int main() {
  // Worker threads inherit this mask. Handle SIGINT on the main thread so
  // shutdown can safely wait for callbacks and release the monitor.
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals,
            SIGINT);
  if (const auto error = pthread_sigmask(SIG_BLOCK,
                                         &signals,
                                         nullptr);
      error != 0) {
    std::cerr << "pthread_sigmask failed: " << std::strerror(error) << std::endl;
    return EXIT_FAILURE;
  }

  auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
  auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(
      time_source,
      pqrs::osx::autorelease_pool::execute_with_autorelease_pool);
  pqrs::osx::iokit_service_monitor::initialize_shared_run_loop_thread(
      pqrs::cf::run_loop_thread::failure_policy::exit);

  int wait_error = 0;
  if (auto matching_dictionary = IOServiceMatching(kIOHIDDeviceKey)) {
    const auto on_match = [](auto&& registry_entry_id,
                             auto&& service_ptr) {
      std::cout << "service_matched registry_entry_id:" << registry_entry_id << std::endl;

      io_name_t name;
      pqrs::osx::kern_return r = IORegistryEntryGetName(*service_ptr,
                                                        name);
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

    const auto on_error = [](auto&& message,
                             auto&& result) {
      std::cerr << "error_occurred " << message << " " << result << std::endl;
    };

    auto result = pqrs::osx::iokit_service_monitor::make({
        .dispatcher = dispatcher,
        .matching_dictionary = matching_dictionary,
        .handlers = {
            .service_matched = on_match,
            .service_terminated = on_termination,
            .error_occurred = on_error,
        },
    });
    CFRelease(matching_dictionary);
    if (!result) {
      std::cerr << "Failed to create IOKit service monitor: "
                << pqrs::osx::iokit_service_monitor::make_error_message(result.error()) << std::endl;
      dispatcher->terminate();
      pqrs::osx::iokit_service_monitor::terminate_shared_run_loop_thread();
      return 1;
    }

    auto service_monitor = std::move(*result);
    int received_signal = 0;
    wait_error = sigwait(&signals,
                         &received_signal);
    if (wait_error != 0) {
      std::cerr << "sigwait failed: " << std::strerror(wait_error) << std::endl;
    }

    service_monitor.reset();
  }

  dispatcher->terminate();
  dispatcher = nullptr;
  pqrs::osx::iokit_service_monitor::terminate_shared_run_loop_thread();

  std::cout << "finished" << std::endl;

  return wait_error == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
