#pragma once

// (C) Copyright Takayama Fumihiko 2018.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <pqrs/osx/iokit_service_monitor/impl/dispatcher_state.hpp>
#include <pqrs/osx/iokit_service_monitor/impl/run_loop_state.hpp>

namespace pqrs::osx {
inline iokit_service_monitor::iokit_service_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                                                    pqrs::not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                                                    CFDictionaryRef _Nonnull matching_dictionary)
    : dispatcher_state_(std::make_shared<dispatcher_state>(std::move(weak_dispatcher), matching_dictionary, *this)),
      run_loop_state_(std::make_shared<run_loop_state>(run_loop_thread, matching_dictionary, dispatcher_state_)) {
}

inline iokit_service_monitor::~iokit_service_monitor() {
  auto state = run_loop_state_;
  dispatcher_state_->active_ = false;

  const auto on_dispatcher = dispatcher_state_->dispatcher_thread();
  dispatcher_state_->detach_from_dispatcher();

  if (CFRunLoopGetCurrent() == state->run_loop_thread_->get_run_loop()) {
    state->stop_notifications();
  } else if (on_dispatcher) {
    // A destructor on the run loop can be waiting for the dispatcher.
    // Keep the native callback context alive until the run loop can clean up.
    state->run_loop_thread_->enqueue(^{
      state->stop_notifications();
    });
  } else {
    auto wait = make_thread_wait();
    state->run_loop_thread_->enqueue(^{
      state->stop_notifications();
      wait->notify();
    });
    wait->wait_notice();
  }
}

inline void iokit_service_monitor::async_start() {
  auto state = run_loop_state_;
  state->run_loop_thread_->enqueue(^{
    state->start();
  });
}

inline void iokit_service_monitor::async_stop() {
  auto state = run_loop_state_;
  state->run_loop_thread_->enqueue(^{
    state->stop();
  });
}
} // namespace pqrs::osx
