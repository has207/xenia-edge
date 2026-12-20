/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XOBJECT_H_
#define XENIA_KERNEL_XOBJECT_H_

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "xenia/base/threading.h"
#include "xenia/kernel/kernel.h"
#include "xenia/memory.h"

namespace xe {
class Emulator;
}  // namespace xe

namespace xe {
namespace kernel {

constexpr fourcc_t kXObjSignature = make_fourcc('X', 'E', 'N', '\0');

class KernelState;
class XThread;

template <typename T>
class object_ref;

// FIFO of cooperative fiber waiters, shared by the permit-gated types so a
// parked waiter is not starved by a running acquirer that never parks.
class CooperativeWaiterFifo {
 public:
  void Add(XThread* thread);
  // Unregisters |thread|, returning true if a waiter remains to be woken.
  bool Remove(XThread* thread);
  // True when |thread| is first in line (or no one is queued).
  bool MayAcquire(XThread* thread);
  // The first in line, or null if no one is queued.
  XThread* Front();

 private:
  std::mutex lock_;
  std::deque<XThread*> waiters_;
};

enum X_OBJECT_TYPES : uint8_t {
  EventNotificationObject = 0x0,     // Manual Reset
  EventSynchronizationObject = 0x1,  // Auto Reset
  MutantObject = 0x2,
  ProcessObject = 0x3,
  QueueObject = 0x4,
  SemaphoreObject = 0x5,
  ThreadObject = 0x6,
  Spare1Object = 0x7,  // GateObject?
  TimerNotificationObject = 0x8,
  TimerSynchronizationObject = 0x9,
  Spare2Object = 0xA,
  Spare3Object = 0xB,
  Spare4Object = 0xC,
  Spare5Object = 0xD,
  Spare6Object = 0xE,
  Spare7Object = 0xF,
  Spare8Object = 0x10,
  Spare9Object = 0x11,
  ApcObject = 0x12,
  DpcObject = 0x13,
  DeviceQueueObject = 0x14,
  EventPairObject = 0x15,
  InterruptObject = 0x16,
  ProfileObject = 0x17,
  UndefinedObject = 0xFF,
};

// https://www.nirsoft.net/kernel_struct/vista/DISPATCHER_HEADER.html
typedef struct {
  struct {
    X_OBJECT_TYPES type;

    union {
      uint8_t abandoned;
      uint8_t absolute;
      uint8_t npx_irql;
      uint8_t signalling;
    };
    union {
      uint8_t size;
      uint8_t hand;
      uint8_t process_type;
    };
    union {
      uint8_t inserted;
      uint8_t debug_active;
      uint8_t dpc_active;
    };
  };

  xe::be<uint32_t> signal_state;
  X_LIST_ENTRY wait_list;
} X_DISPATCH_HEADER;
static_assert_size(X_DISPATCH_HEADER, 0x10);

struct X_OBJECT_HEADER {
  xe::be<int32_t> pointer_count;
  xe::be<int32_t> handle_count;
  xe::be<uint32_t> object_type_ptr;  // X_OBJECT_TYPE*
  xe::be<int16_t> flags;
  xe::be<int8_t> hash_index;
  // Object lives after this header.
  // (There's actually a body field here which is the object itself)
};
static_assert_size(X_OBJECT_HEADER, 0x10);

// Pre-header pad in CreateNative so the body lands 32-byte aligned.
constexpr uint32_t kGuestObjectPrePad = 16;

class XObject {
 public:
  // 45410806 needs proper handle value for certain calculations
  // It gets handle value from TLS (without base handle value is 0x88)
  // and substract 0xF8000088. Without base we're receiving wrong address
  // Instead of receiving address that starts with 0x82... we're receiving
  // one with 0x8A... which causes crash
  static constexpr uint32_t kHandleBase = 0xF8000000;
  static constexpr uint32_t kHandleHostBase = 0x01000000;

  enum class Type : uint32_t {
    Undefined,
    Enumerator,
    Event,
    File,
    IOCompletion,
    Module,
    Mutant,
    NotifyListener,
    Semaphore,
    Session,
    Socket,
    SymbolicLink,
    Thread,
    Timer,
    Device
  };

  static bool HasDispatcherHeader(Type type) {
    switch (type) {
      case Type::Event:
      case Type::Mutant:
      case Type::Semaphore:
      case Type::Thread:
      case Type::Timer:
        return true;
      default:
        return false;
    }
  }

  static Type MapGuestTypeToHost(X_OBJECT_TYPES flag) {
    // TODO: This is not fully filled in.
    switch (flag) {
      case X_OBJECT_TYPES::EventNotificationObject:
      case X_OBJECT_TYPES::EventSynchronizationObject:
        return Type::Event;
      case X_OBJECT_TYPES::MutantObject:
        return Type::Mutant;
      case X_OBJECT_TYPES::SemaphoreObject:
        return Type::Semaphore;
      case X_OBJECT_TYPES::ThreadObject:
        return Type::Thread;
      case X_OBJECT_TYPES::TimerNotificationObject:
      case X_OBJECT_TYPES::TimerSynchronizationObject:
        return Type::Timer;
      default:
        return Type::Undefined;
        // assert_always();
    }
  }

  XObject(KernelState* kernel_state, Type type, bool host_object = false);
  virtual ~XObject();

  Emulator* emulator() const;
  KernelState* kernel_state() const;
  Memory* memory() const;

  Type type() const;

  // Returns the primary handle of this object.
  X_HANDLE handle() const { return handles_[0]; }

  // Returns all associated handles with this object.
  std::vector<X_HANDLE> handles() const { return handles_; }
  std::vector<X_HANDLE>& handles() { return handles_; }

  const std::string& name() const { return name_; }
  uint32_t guest_object() const { return guest_object_ptr_; }
  uint32_t guest_object_type() const { return guest_object_type_ptr_.load(); }
  // Whether CreateNative allocated the guest object.
  bool allocated_guest_object() const { return allocated_guest_object_; }

  // Has this object been created for use by the host?
  // Host objects are persisted through reloads/etc.
  bool is_host_object() const { return host_object_; }
  void set_host_object(bool host_object) { host_object_ = host_object; }

  template <typename T>
  T* guest_object() {
    return memory()->TranslateVirtual<T*>(guest_object_ptr_);
  }

  void RetainHandle();
  bool ReleaseHandle();
  void Retain();
  // Retains unless the last reference is already gone, for a lookup that can
  // race the object's destruction.
  bool TryRetain();
  void Release();
  X_STATUS Delete();

  static constexpr bool is_handle_host_object(X_HANDLE handle) {
    return handle > XObject::kHandleHostBase && handle < XObject::kHandleBase;
  };
  // Reference()
  // Dereference()

  void SetAttributes(uint32_t obj_attributes_ptr);

  void SetNativeType();

  // |interruptible| false keeps a terminate from ending a fiber inside the
  // wait, for a signaler that writes into the waiter's stack.
  X_STATUS Wait(uint32_t wait_reason, uint32_t processor_mode,
                uint32_t alertable, uint64_t* opt_timeout,
                bool interruptible = true);
  static X_STATUS SignalAndWait(XObject* signal_object, XObject* wait_object,
                                uint32_t wait_reason, uint32_t processor_mode,
                                uint32_t alertable, uint64_t* opt_timeout);
  static X_STATUS WaitMultiple(uint32_t count, XObject** objects,
                               uint32_t wait_type, uint32_t wait_reason,
                               uint32_t processor_mode, uint32_t alertable,
                               uint64_t* opt_timeout);

  static object_ref<XObject> GetNativeObject(
      KernelState* kernel_state, void* native_ptr,
      X_OBJECT_TYPES as_type = UndefinedObject, bool already_locked = false);
  template <typename T>
  static object_ref<T> GetNativeObject(KernelState* kernel_state,
                                       void* native_ptr,
                                       X_OBJECT_TYPES as_type = UndefinedObject,
                                       bool already_locked = false);
  // An event header no XObject wraps has no waiters, so these work on its
  // guest bytes and stash nothing, as the console only writes a header's wait
  // list when a thread blocks. The wait returns false when it has to block.
  static bool TryWaitUnwrappedEvent(KernelState* kernel_state,
                                    void* native_ptr);
  static bool TrySetUnwrappedEvent(KernelState* kernel_state, void* native_ptr,
                                   int32_t* old_signal_state);
  // Releases the handle stashed in a header that is about to be initialized
  // again, if it still belongs to the object for that header.
  static void ReleaseStashedHandle(KernelState* kernel_state,
                                   X_DISPATCH_HEADER* header);

  // Reconciles the host primitive with the guest dispatch header. The XDK
  // inlines KeInitializeEvent and KeResetEvent, so a title can change
  // signal_state with a plain store no export ever reports, leaving the host
  // primitive signaled and the next wait returning immediately.
  virtual void SyncFromGuest() {}

  // Priority increment stored by the most recent signal operation
  // (KeSetEvent, KeReleaseSemaphore, etc.).  Read by the waiter on wake
  // to apply a priority boost matching real Xenon scheduler behavior.
  // Atomic: a pooled object can be signalled again while a waiter reads it.
  uint32_t priority_increment() const {
    return priority_increment_.load(std::memory_order_relaxed);
  }
  void set_priority_increment(uint32_t inc) {
    priority_increment_.store(inc, std::memory_order_relaxed);
  }

 protected:
  // Called on successful wait.
  virtual void WaitCallback() {}
  virtual xe::threading::WaitHandle* GetWaitHandle() { return nullptr; }
  // True when the calling guest thread already satisfies this object without
  // consuming it, meaning a mutant it already owns.
  virtual bool IsReenteredByCurrentThread() { return false; }
  // Status for a successful acquire, letting a mutant report abandonment.
  virtual X_STATUS AcquireStatus() { return X_STATUS_SUCCESS; }

  // Fair FIFO wakeup for cooperative fiber waiters on fungible-permit objects.
  // Begin/End register the waiter and MayAcquire gates the poll to the queue
  // front. Call the Enter/Leave wrappers below rather than these directly.
  virtual void CooperativeWaitBegin(XThread* thread) {}
  // Returns true if the next in line has to be woken.
  virtual bool CooperativeWaitEnd(XThread* thread) { return false; }
  virtual bool CooperativeMayAcquire(XThread* thread) { return true; }

 public:
  // Bumped by every state change that could satisfy a cooperative waiter, so
  // the scheduler can skip re-polling a parked waiter until it moves.
  uint32_t cooperative_signal_epoch() const {
    return cooperative_signal_epoch_.load();
  }
  // Bumps the epoch, then wakes the dispatch threads. Call after the host
  // primitive is signaled, never before.
  void WakeCooperativeWaiters();

  // Ring of the most recent cooperative wakes, dumped by the scheduler's
  // no-progress report. A wedge is diagnosed by pairing what the parked fibers
  // wait on against what was last signalled, and the old boot-window trace ran
  // out of budget long before any steady-state freeze.
  struct SignalRecord {
    uint64_t seq;
    uint32_t handle;
    uint32_t signaler_thread;
    uint32_t signaler_lr;
    uint32_t uptime_ms;
    uint8_t type;
  };
  static void RecordCooperativeSignal(XObject* object);
  // Oldest-first, at most |max| entries.
  static std::vector<SignalRecord> RecentCooperativeSignals(size_t max);
  // Keeps an object signalled at I/O rates out of the ring above.
  void set_signal_ring_quiet(bool quiet) { signal_ring_quiet_ = quiet; }

  // Registers |thread| as a cooperative waiter on each of |objects|, which have
  // to outlive the registration. It is recorded on the thread, so a terminate
  // that never unwinds the parked stack can still release it.
  static void EnterCooperativeWait(XThread* thread, XObject* const* objects,
                                   uint32_t count);
  // Returns the object that ended the wait through SatisfyCooperativeWait, or
  // null if none did.
  static XObject* LeaveCooperativeWait(XThread* thread);
  // Releases whatever registration |thread| still holds, if any. Called when a
  // thread is torn down without returning through its wait.
  static void AbandonCooperativeWait(XThread* thread);

 protected:
  // Ends |thread|'s wait with a signal of this object, taking it out of every
  // queue so no other signal goes to it as well. The caller holds the global
  // critical region.
  void SatisfyCooperativeWait(XThread* thread);
  // One attempt of |self| to acquire this object, the only one it waits on.
  std::optional<X_STATUS> PollCooperativeWait(XThread* self, bool parked);

  // Handle to wait on for this object on behalf of the calling guest thread.
  // An already-owned mutant resolves to an always-signaled stand-in, so a
  // recursive acquire succeeds without consuming the primitive. |slot| is the
  // index in the caller's wait array, which cannot name one handle twice.
  xe::threading::WaitHandle* GetWaitHandleForCurrentThread(size_t slot);

  // Creates the kernel object for guest code to use. Typically not needed.
  uint8_t* CreateNative(uint32_t size);
  void SetNativePointer(uint32_t native_ptr, bool uninitialized = false);

  template <typename T>
  T* CreateNative() {
    return reinterpret_cast<T*>(CreateNative(sizeof(T)));
  }

  // Stash native pointer into X_DISPATCH_HEADER
  static void StashHandle(X_DISPATCH_HEADER* header, uint32_t handle) {
    header->wait_list.flink_ptr = kXObjSignature;
    header->wait_list.blink_ptr = handle;
  }

  static uint32_t TimeoutTicksToMs(int64_t timeout_ticks);

  KernelState* kernel_state_;

  std::atomic<uint32_t> priority_increment_{0};

  std::atomic<uint32_t> cooperative_signal_epoch_{0};

  // Host objects are persisted through resets/etc.
  bool host_object_ = false;
  bool signal_ring_quiet_ = false;

 private:
  std::atomic<int32_t> pointer_ref_count_;

  Type type_;
  std::vector<X_HANDLE> handles_;
  std::string name_;  // May be zero length.

  // Guest pointer for kernel object. Remember: X_OBJECT_HEADER precedes this
  // if we allocated it!
  uint32_t guest_object_ptr_ = 0;
  bool allocated_guest_object_ = false;

  std::atomic<uint32_t> guest_object_type_ptr_{0};
};

template <typename T>
class object_ref {
 public:
  object_ref() noexcept : value_(nullptr) {}
  object_ref(std::nullptr_t) noexcept  // NOLINT(runtime/explicit)
      : value_(nullptr) {}
  object_ref& operator=(std::nullptr_t) noexcept {
    reset();
    return (*this);
  }

  explicit object_ref(T* value) noexcept : value_(value) {
    // Assumes retained on call.
  }
  explicit object_ref(const object_ref& right) noexcept {
    reset(right.get());
    if (value_) {
      value_->Retain();
    }
  }
  template <class V>
    requires std::is_convertible_v<V*, T*>
  object_ref(const object_ref<V>& right) noexcept {
    reset(right.get());
    if (value_) {
      value_->Retain();
    }
  }

  object_ref(object_ref&& right) noexcept : value_(right.release()) {}
  object_ref& operator=(object_ref&& right) noexcept {
    object_ref(std::move(right)).swap(*this);
    return (*this);
  }
  template <typename V>
  object_ref& operator=(object_ref<V>&& right) noexcept {
    object_ref(std::move(right)).swap(*this);
    return (*this);
  }

  object_ref& operator=(const object_ref& right) noexcept {
    object_ref(right).swap(*this);  // NOLINT(runtime/explicit): misrecognized?
    return (*this);
  }
  template <typename V>
  object_ref& operator=(const object_ref<V>& right) noexcept {
    object_ref(right).swap(*this);  // NOLINT(runtime/explicit): misrecognized?
    return (*this);
  }

  void swap(object_ref& right) noexcept { std::swap(value_, right.value_); }

  ~object_ref() noexcept {
    if (value_) {
      value_->Release();
      value_ = nullptr;
    }
  }

  typename std::add_lvalue_reference<T>::type operator*() const {
    return (*get());
  }

  T* operator->() const noexcept {
    return std::pointer_traits<T*>::pointer_to(**this);
  }

  T* get() const noexcept { return value_; }

  template <typename V>
  V* get() const noexcept {
    return reinterpret_cast<V*>(value_);
  }

  explicit operator bool() const noexcept { return value_ != nullptr; }

  T* release() noexcept {
    T* value = value_;
    value_ = nullptr;
    return value;
  }

  void reset() noexcept { object_ref().swap(*this); }

  void reset(T* value) noexcept { object_ref(value).swap(*this); }

  inline bool operator==(const T* right) const noexcept {
    return value_ == right;
  }

 private:
  T* value_ = nullptr;
};

template <class _Ty>
bool operator==(const object_ref<_Ty>& _Left, std::nullptr_t) noexcept {
  return (_Left.get() == reinterpret_cast<_Ty*>(0));
}

template <class _Ty>
bool operator==(std::nullptr_t, const object_ref<_Ty>& _Right) noexcept {
  return (reinterpret_cast<_Ty*>(0) == _Right.get());
}

template <class _Ty>
bool operator!=(const object_ref<_Ty>& _Left, std::nullptr_t _Right) noexcept {
  return (!(_Left == _Right));
}

template <class _Ty>
bool operator!=(std::nullptr_t _Left, const object_ref<_Ty>& _Right) noexcept {
  return (!(_Left == _Right));
}

template <class T, class... Args>
  requires(!std::is_array_v<T>)
object_ref<T> make_object(Args&&... args) {
  return object_ref<T>(new T(std::forward<Args>(args)...));
}

template <typename T>
object_ref<T> retain_object(T* ptr) {
  if (ptr) {
    ptr->Retain();
  }
  return object_ref<T>(ptr);
}

template <typename T>
object_ref<T> XObject::GetNativeObject(KernelState* kernel_state,
                                       void* native_ptr, X_OBJECT_TYPES as_type,
                                       bool already_locked) {
  return object_ref<T>(reinterpret_cast<T*>(
      GetNativeObject(kernel_state, native_ptr, as_type, already_locked)
          .release()));
}

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XOBJECT_H_
