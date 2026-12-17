#include <boost/ut.hpp>
#include <future>
#include <pqrs/osx/iokit_service_monitor.hpp>

int main() {
  using namespace boost::ut;
  using namespace boost::ut::literals;

  "iokit_service_monitor stress testing"_test = [] {
    pqrs::osx::iokit_service_monitor::initialize_shared_run_loop_thread(
        pqrs::cf::run_loop_thread::failure_policy::exit);
    auto time_source = std::make_shared<pqrs::dispatcher::hardware_time_source>();
    auto dispatcher = std::make_shared<pqrs::dispatcher::dispatcher>(time_source);

    for (int i = 0; i < 10000; ++i) {
      if (i % 100 == 0) {
        std::cout << "." << std::flush;
      }

      auto matching_dictionary = IOServiceNameMatching("IOHIDEventDriver");
      expect(matching_dictionary);

      auto monitor = pqrs::osx::iokit_service_monitor::make(dispatcher,
                                                            matching_dictionary);

      CFRelease(matching_dictionary);
      expect(static_cast<bool>(monitor));

      auto subscription = monitor->connect({
          .service_matched = [](auto, auto) {},
          .service_terminated = [](auto) {},
      });

      using service_monitor = pqrs::osx::iokit_service_monitor;
      std::promise<service_monitor::start_result> started;
      monitor->async_start([&](auto result) {
        started.set_value(result);
      });
      auto start_result = started.get_future().get();
      expect((start_result.status == service_monitor::start_status::failed) == start_result.setup_error.has_value());

      std::promise<service_monitor::stop_status> stopped;
      monitor->async_stop([&](auto status) {
        stopped.set_value(status);
      });
      expect(stopped.get_future().get() == service_monitor::stop_status::stopped);

      std::promise<bool> shut_down;
      monitor->async_shutdown([&] {
        shut_down.set_value(dispatcher->dispatcher_thread());
      });
      expect(shut_down.get_future().get());
    }

    std::cout << std::endl;

    dispatcher->terminate();
    dispatcher = nullptr;
    pqrs::osx::iokit_service_monitor::terminate_shared_run_loop_thread();
  };

  return 0;
}
