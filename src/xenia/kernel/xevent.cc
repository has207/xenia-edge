/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xevent.h"

#include "xenia/base/logging.h"
#include "xenia/kernel/guest_scheduler.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/memory.h"

namespace xe {
namespace kernel {

XEvent::XEvent(KernelState* kernel_state, bool host_object)
    : XObject(kernel_state, kObjectType, host_object) {}

XEvent::~XEvent() = default;

void XEvent::Initialize(bool manual_reset, bool initial_state) {
  assert_false(event_);

  manual_reset_ = manual_reset;
  CreateNative<X_KEVENT>();
  auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
  // Don't touch header.wait_list: SetNativePointer stashes the handle there.
  kevent->header.type = manual_reset
                            ? X_OBJECT_TYPES::EventNotificationObject
                            : X_OBJECT_TYPES::EventSynchronizationObject;
  kevent->header.signal_state = initial_state ? 1 : 0;
  host_signaled_ = initial_state;

  if (manual_reset) {
    event_ = xe::threading::Event::CreateManualResetEvent(initial_state);
  } else {
    event_ = xe::threading::Event::CreateAutoResetEvent(initial_state);
  }
  assert_not_null(event_);
}

void XEvent::InitializeNative(void* native_ptr,
                              const X_DISPATCH_HEADER* header) {
  assert_false(event_);

  switch (header->type) {
    case X_OBJECT_TYPES::EventNotificationObject:
      manual_reset_ = true;
      break;
    case X_OBJECT_TYPES::EventSynchronizationObject:
      manual_reset_ = false;
      break;
    default:
      assert_always();
      return;
  }

  bool initial_state = header->signal_state ? true : false;
  host_signaled_ = initial_state;
  if (manual_reset_) {
    event_ = xe::threading::Event::CreateManualResetEvent(initial_state);
  } else {
    event_ = xe::threading::Event::CreateAutoResetEvent(initial_state);
  }
  assert_not_null(event_);
  SetNativePointer(memory()->HostToGuestVirtual(native_ptr), true);
}

int32_t XEvent::Set(uint32_t priority_increment, bool wait) {
  set_priority_increment(priority_increment);
  // KeSetEvent returns the signal state from before.
  int32_t old_signal_state;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
    old_signal_state = kevent->header.signal_state;
    if (!SignalWaiters()) {
      kevent->header.signal_state = 1;
      host_signaled_ = true;
      event_->Set();
    }
  }
  WakeCooperativeWaiters();
  return old_signal_state;
}

int32_t XEvent::Pulse(uint32_t priority_increment, bool wait) {
  set_priority_increment(priority_increment);
  // KePulseEvent returns the pre-pulse signal state.
  int32_t old_signal_state;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
    old_signal_state = kevent->header.signal_state;
    // Pulsing an event that is already set only resets it.
    if (!old_signal_state && SignalWaiters()) {
      event_->Reset();
    } else {
      event_->Pulse();
    }
    // Pulse leaves the event reset after releasing waiters.
    kevent->header.signal_state = 0;
    host_signaled_ = false;
  }
  WakeCooperativeWaiters();
  return old_signal_state;
}

int32_t XEvent::Reset() {
  auto global_lock = global_critical_region_.Acquire();
  // KeResetEvent returns the signal state from before.
  auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
  const int32_t old_signal_state = kevent->header.signal_state;
  kevent->header.signal_state = 0;
  host_signaled_ = false;
  event_->Reset();
  return old_signal_state;
}

void XEvent::WaitCallback() {
  // Auto-reset events atomically clear on successful wait; manual stay set.
  if (!manual_reset_) {
    auto global_lock = global_critical_region_.Acquire();
    memory()->TranslateVirtual<X_KEVENT*>(guest_object())->header.signal_state =
        0;
    host_signaled_ = false;
  }
}

void XEvent::SyncFromGuest() {
  if (!guest_object()) {
    return;
  }
  bool guest_signaled = false;
  {
    auto global_lock = global_critical_region_.Acquire();
    auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
    guest_signaled = kevent->header.signal_state ? true : false;
    if (guest_signaled == host_signaled_) {
      return;
    }
    host_signaled_ = guest_signaled;
    if (guest_signaled) {
      event_->Set();
    } else {
      event_->Reset();
    }
  }
  if (guest_signaled) {
    WakeCooperativeWaiters();
  }
}

void XEvent::CooperativeWaitBegin(XThread* thread) { waiters_.Add(thread); }

bool XEvent::CooperativeWaitEnd(XThread* thread) {
  waiters_.Remove(thread);
  return false;
}

bool XEvent::SignalWaiters() {
  while (XThread* waiter = waiters_.Front()) {
    SatisfyCooperativeWait(waiter);
    if (!manual_reset_) {
      return true;
    }
  }
  return false;
}

void XEvent::Query(uint32_t* out_type, uint32_t* out_state) {
  auto* kevent = memory()->TranslateVirtual<X_KEVENT*>(guest_object());
  *out_type = kevent->header.type;
  *out_state = kevent->header.signal_state;
}
void XEvent::Clear() { Reset(); }

}  // namespace kernel
}  // namespace xe
