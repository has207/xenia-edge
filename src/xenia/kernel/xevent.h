/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XEVENT_H_
#define XENIA_KERNEL_XEVENT_H_

#include "xenia/base/mutex.h"
#include "xenia/base/threading.h"
#include "xenia/kernel/xobject.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

// https://www.nirsoft.net/kernel_struct/vista/KEVENT.html
struct X_KEVENT {
  X_DISPATCH_HEADER header;
};
static_assert_size(X_KEVENT, 0x10);

class XEvent : public XObject {
 public:
  static const XObject::Type kObjectType = XObject::Type::Event;

  explicit XEvent(KernelState* kernel_state, bool host_object = false);
  ~XEvent() override;

  void Initialize(bool manual_reset, bool initial_state);
  void InitializeNative(void* native_ptr, const X_DISPATCH_HEADER* header);

  int32_t Set(uint32_t priority_increment, bool wait);
  int32_t Pulse(uint32_t priority_increment, bool wait);
  int32_t Reset();
  void Query(uint32_t* out_type, uint32_t* out_state);
  void Clear();

 protected:
  xe::threading::WaitHandle* GetWaitHandle() override { return event_.get(); }
  void WaitCallback() override;
  void SyncFromGuest() override;

  void CooperativeWaitBegin(XThread* thread) override;
  bool CooperativeWaitEnd(XThread* thread) override;

 private:
  // Ends the wait of the first queued waiter, or of every one for a
  // manual-reset event. Returns true if that used up the signal, which then
  // never shows in the event's state. The caller holds
  // global_critical_region_.
  bool SignalWaiters();

  bool manual_reset_ = false;
  std::unique_ptr<xe::threading::Event> event_;
  // Guards the guest header, the mirror below and the host event together, so
  // a reconcile never samples a kernel write half done. A private mutex would
  // deadlock, since SyncFromGuest runs under the global region and a header
  // access can fault into the watch handler, which takes it too.
  xe::global_critical_region global_critical_region_;
  // Last signal_state this kernel wrote, so SyncFromGuest can tell a guest
  // write from one of ours. Guarded by global_critical_region_.
  bool host_signaled_ = false;
  // Cooperative waiters in the order signals go to them. A WaitAll isn't here,
  // it polls for all of its objects to be set at once.
  CooperativeWaiterFifo waiters_;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XEVENT_H_
