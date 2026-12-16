#pragma once

// (C) Copyright Takayama Fumihiko 2026.
// Distributed under the Boost Software License, Version 1.0.
// (See https://www.boost.org/LICENSE_1_0.txt)

#include <CoreFoundation/CFPropertyList.h>
#include <pqrs/osx/iokit_service_monitor/impl/dispatcher_state.hpp>
#include <pqrs/osx/iokit_service_monitor/impl/run_loop_state.hpp>

namespace pqrs::osx {
inline std::unique_ptr<iokit_service_monitor> iokit_service_monitor::make(
    std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
    pqrs::not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
    CFDictionaryRef _Nullable matching_dictionary) {
  if (!matching_dictionary ||
      !CFPropertyListIsValid(matching_dictionary, kCFPropertyListBinaryFormat_v1_0)) {
    return nullptr;
  }

  auto snapshot = cf::adopt_cf_ptr(static_cast<CFDictionaryRef>(
      CFPropertyListCreateDeepCopy(kCFAllocatorDefault, matching_dictionary, kCFPropertyListImmutable)));
  if (!snapshot) {
    return nullptr;
  }

  return std::unique_ptr<iokit_service_monitor>(
      new iokit_service_monitor(std::move(weak_dispatcher), run_loop_thread, std::move(snapshot)));
}

inline iokit_service_monitor::iokit_service_monitor(std::weak_ptr<dispatcher::dispatcher> weak_dispatcher,
                                                    pqrs::not_null_shared_ptr_t<cf::run_loop_thread> run_loop_thread,
                                                    cf::cf_ptr<CFDictionaryRef> matching_dictionary)
    : dispatcher_state_(std::make_shared<dispatcher_state>(std::move(weak_dispatcher), *matching_dictionary)),
      run_loop_state_(std::make_shared<run_loop_state>(run_loop_thread, *matching_dictionary, dispatcher_state_)) {
}

inline iokit_service_monitor::~iokit_service_monitor() {
  if (dispatcher_state_->abandon()) {
    auto state = run_loop_state_;
    state->run_loop_thread_->enqueue(^{
      state->dispose();
    });
  }
}

inline signal_slot::scoped_connection iokit_service_monitor::connect(const handlers& callbacks) {
  return connect(handlers(callbacks));
}

inline signal_slot::scoped_connection iokit_service_monitor::connect(handlers&& callbacks) {
  return dispatcher_state_->connect(callbacks);
}

inline void iokit_service_monitor::async_start(const start_completion_handler& completion) {
  async_start(start_completion_handler(completion));
}

inline void iokit_service_monitor::async_start(start_completion_handler&& completion) {
  auto state = run_loop_state_;
  dispatcher_state_->submit(completion, [state](auto handler) {
    state->run_loop_thread_->enqueue(^{
      state->start(handler);
    });
  });
}

inline void iokit_service_monitor::async_stop(const stop_completion_handler& completion) {
  async_stop(stop_completion_handler(completion));
}

inline void iokit_service_monitor::async_stop(stop_completion_handler&& completion) {
  auto state = run_loop_state_;
  dispatcher_state_->submit(completion, [state](auto handler) {
    state->run_loop_thread_->enqueue(^{
      state->stop(handler);
    });
  });
}

inline void iokit_service_monitor::async_shutdown(const shutdown_completion_handler& completion) {
  async_shutdown(shutdown_completion_handler(completion));
}

inline void iokit_service_monitor::async_shutdown(shutdown_completion_handler&& completion) {
  auto state = run_loop_state_;
  if (dispatcher_state_->begin_shutdown(completion)) {
    state->run_loop_thread_->enqueue(^{
      state->shutdown();
    });
  }
}
} // namespace pqrs::osx
