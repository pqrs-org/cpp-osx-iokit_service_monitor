#include <boost/ut.hpp>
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

      auto monitor = pqrs::osx::iokit_service_monitor::make({
                                                                .dispatcher = dispatcher,
                                                                .matching_dictionary = matching_dictionary,
                                                                .handlers = {
                                                                    .service_matched = [](auto,
                                                                                          auto) {},
                                                                    .service_terminated = [](auto) {},
                                                                },
                                                            })
                         .value();

      CFRelease(matching_dictionary);
      expect(static_cast<bool>(monitor));

      monitor.reset();
    }

    std::cout << std::endl;

    dispatcher->terminate();
    dispatcher = nullptr;
    pqrs::osx::iokit_service_monitor::terminate_shared_run_loop_thread();
  };

  return 0;
}
