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
    : dispatcher_state_(std::make_shared<dispatcher_state>(std::move(weak_dispatcher), matching_dictionary)),
      run_loop_state_(std::make_shared<run_loop_state>(run_loop_thread, matching_dictionary, dispatcher_state_)) {
}

inline iokit_service_monitor::~iokit_service_monitor() {
  if (dispatcher_state_->abandon()) {
    auto state = run_loop_state_;
    state->run_loop_thread_->enqueue(^{
      state->dispose();
    });
  }
}

inline nod::connection iokit_service_monitor::connect_service_matched(service_matched_handler handler) {
  return dispatcher_state_->connect(&dispatcher_state::signals::service_matched, std::move(handler));
}

inline nod::connection iokit_service_monitor::connect_service_terminated(service_terminated_handler handler) {
  return dispatcher_state_->connect(&dispatcher_state::signals::service_terminated, std::move(handler));
}

inline nod::connection iokit_service_monitor::connect_error_occurred(error_handler handler) {
  return dispatcher_state_->connect(&dispatcher_state::signals::error_occurred, std::move(handler));
}

inline void iokit_service_monitor::async_start(start_completion_handler completion) {
  auto state = run_loop_state_;
  dispatcher_state_->submit(std::move(completion), [state](auto handler) {
    state->run_loop_thread_->enqueue(^{
      state->start(handler);
    });
  });
}

inline void iokit_service_monitor::async_stop(stop_completion_handler completion) {
  auto state = run_loop_state_;
  dispatcher_state_->submit(std::move(completion), [state](auto handler) {
    state->run_loop_thread_->enqueue(^{
      state->stop(handler);
    });
  });
}
inline void iokit_service_monitor::async_shutdown(shutdown_completion_handler completion) {
  auto state = run_loop_state_;
  if (dispatcher_state_->begin_shutdown(std::move(completion))) {
    state->run_loop_thread_->enqueue(^{
      state->shutdown();
    });
  }
}
} // namespace pqrs::osx
