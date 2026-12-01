// Handle table, dispatcher objects and waits.
#include "objects.h"
#include "import_support.h"
#include "../log.h"
#include "../debug/thread_times.h"

#include <algorithm>
#include <thread>
#include <unordered_map>

using namespace mem;

namespace
{
    constexpr uint32_t STATUS_TIMEOUT = 0x00000102;
    constexpr uint32_t STATUS_INVALID_HANDLE = 0xC0000008;
    constexpr uint32_t STATUS_OBJECT_TYPE_MISMATCH = 0xC0000024;

    // DISPATCHER_HEADER types
    constexpr uint8_t kNotificationEvent = 0, kSynchronizationEvent = 1, kSemaphore = 5;

    std::mutex g_tableLock;
    std::unordered_map<uint32_t, kernel::Object*> g_handles; // handle -> object
    std::unordered_map<uint32_t, kernel::Object*> g_byGuest; // guest address -> object
    uint32_t g_nextHandle = 0xF8000004;

    thread_local kernel::Thread* t_thread = nullptr;

    bool isSignaled(kernel::Object* o)
    {
        using T = kernel::Object::Type;
        switch (o->type)
        {
        case T::Event: case T::Timer: return static_cast<kernel::Event*>(o)->signaled;
        case T::Semaphore: return static_cast<kernel::Semaphore*>(o)->count > 0;
        case T::Thread: return static_cast<kernel::Thread*>(o)->exited;
        // A socket never becomes signaled: offline, no data arrives and no connection completes.
        case T::Socket: return false;
        default: return true;
        }
    }

    void syncGuestState(kernel::Object* o)
    {
        if (!o->guest)
            return;
        // SignalState. Only events (timers among them) and semaphores have one to write back:
        // threads, sockets, files and enumerators don't
        if (auto* s = kernel::objectAs<kernel::Semaphore>(o))
            write32(o->guest + 4, uint32_t(s->count));
        else if (auto* e = kernel::objectAs<kernel::Event>(o))
            write32(o->guest + 4, uint32_t(e->signaled));
    }

    void acquire(kernel::Object* o)
    {
        if (auto* e = kernel::objectAs<kernel::Event>(o))
        {
            if (!e->manualReset) e->signaled = false;
        }
        else if (auto* s = kernel::objectAs<kernel::Semaphore>(o))
        {
            s->count--;
        }
        syncGuestState(o);
    }
}

namespace kernel
{
    std::mutex g_dispatchLock;
    std::condition_variable g_dispatchCv;

    void signalObjectsChanged() { g_dispatchCv.notify_all(); }

    void signalObject(Object* o)
    {
        for (Waiter* w : o->waiters)
        {
            w->woken = true;
            w->cv.notify_one();
        }
    }

    uint32_t registerObject(Object* o)
    {
        std::lock_guard guard(g_tableLock);
        if (!o->guest)
        {
            // Give handle-created objects a guest header so ObReferenceObjectByHandle works.
            o->guest = kernelAlloc(0x20);
            uint8_t type = o->type == Object::Type::Semaphore ? kSemaphore
                         : (o->type == Object::Type::Event && !static_cast<Event*>(o)->manualReset) ? kSynchronizationEvent
                         : kNotificationEvent;
            write8(o->guest, type);
        }
        g_byGuest[o->guest] = o;
        uint32_t h = g_nextHandle;
        g_nextHandle += 4;
        g_handles[h] = o;
        syncGuestState(o);
        return h;
    }

    uint32_t duplicateHandle(uint32_t handle)
    {
        Object* o = objectFromHandle(handle);
        if (!o) return 0;
        std::lock_guard guard(g_tableLock);
        uint32_t h = g_nextHandle;
        g_nextHandle += 4;
        g_handles[h] = o;
        return h;
    }

    void closeHandle(uint32_t handle)
    {
        // Objects are kept alive: guest code may still hold pointers to their headers.
        std::lock_guard guard(g_tableLock);
        g_handles.erase(handle);
    }

    Object* objectFromHandle(uint32_t handle)
    {
        if (handle == kCurrentThreadHandle)
            return t_thread;
        std::lock_guard guard(g_tableLock);
        auto it = g_handles.find(handle);
        return it == g_handles.end() ? nullptr : it->second;
    }

    Object* objectFromGuest(uint32_t guest)
    {
        std::lock_guard guard(g_tableLock);
        auto it = g_byGuest.find(guest);
        if (it != g_byGuest.end())
            return it->second;

        // First time we see a guest-initialized object (KeInitializeEvent etc. are inlined by the game).
        uint8_t type = host(guest)[0];
        int32_t state = int32_t(read32(guest + 4));
        Object* o;
        if (type == kNotificationEvent || type == kSynchronizationEvent)
            o = new Event(type == kNotificationEvent, state != 0);
        else if (type == kSemaphore)
            o = new Semaphore(state, int32_t(read32(guest + 0x10)));
        else
        {
            warn("unknown dispatcher object type %u at %08X - treating as event", type, guest);
            o = new Event(true, state != 0);
        }
        o->guest = guest;
        g_byGuest[guest] = o;
        return o;
    }

    Thread* currentThreadObject() { return t_thread; }

    Thread* adoptCurrentThread(GuestThread* gt, PPCContext* ctx)
    {
        auto* t = new Thread();
        t->guestThread = gt;
        t->ctx = ctx;
        t->guest = gt->kthread;
        {
            std::lock_guard guard(g_tableLock);
            g_byGuest[t->guest] = t;
        }
        t_thread = t;
        return t;
    }

    void adoptExistingThread(Thread* t) { t_thread = t; }

    Deadline deadlineFromGuest(uint32_t pTimeout)
    {
        if (!pTimeout)
            return std::nullopt;
        int64_t t = int64_t(read64(pTimeout));
        auto now = std::chrono::steady_clock::now();
        if (t <= 0)
            return now + std::chrono::nanoseconds(-t * 100);
        // Absolute FILETIME: convert via the system clock (same base as KeQuerySystemTime)
        using namespace std::chrono;
        int64_t nowFt = int64_t(kernel::systemTime());
        return now + nanoseconds(std::max<int64_t>(0, t - nowFt) * 100);
    }

    uint32_t waitForObjects(const std::vector<Object*>& objects, bool waitAll, Deadline deadline)
    {
        std::unique_lock lock(g_dispatchLock);
        // On the objects' waiter lists from the first time it has to wait until it returns: a
        // change to one of them wakes this thread (signalObject), and nothing else does
        Waiter me;
        bool listed = false;
        auto done = [&](uint32_t result) {
            if (listed)
                for (Object* o : objects) o->waiters.erase(std::remove(o->waiters.begin(), o->waiters.end(), &me), o->waiters.end());
            return result;
        };
        // The wait's result if it can be satisfied now: an object signaled, or one a pulse released
        // this thread for while it waited (that pulse already left it not signaled)
        auto satisfied = [&](uint32_t& result) {
            if (waitAll)
            {
                for (Object* o : objects)
                    if (!isSignaled(o) && o != me.pulsedBy)
                    {
                        me.pulsedBy = nullptr; // a pulse that can't complete a wait for all counts for nothing, as in NT
                        return false;
                    }
                for (Object* o : objects)
                    if (o != me.pulsedBy) acquire(o);
                result = STATUS_SUCCESS;
                return true;
            }
            for (size_t i = 0; i < objects.size(); i++)
            {
                if (objects[i] == me.pulsedBy)
                {
                    result = uint32_t(i);
                    return true;
                }
                if (isSignaled(objects[i]))
                {
                    acquire(objects[i]);
                    result = uint32_t(i);
                    return true;
                }
            }
            return false;
        };
        for (;;)
        {
            if (uint32_t result = 0; satisfied(result)) return done(result);
            if (!listed)
            {
                for (Object* o : objects) o->waiters.push_back(&me);
                listed = true;
            }
            me.woken = false;
            if (deadline)
            {
                if (!me.cv.wait_until(lock, *deadline, [&] { return me.woken; }))
                {
                    // one last check after the timeout
                    if (uint32_t result = 0; !waitAll && satisfied(result)) return done(result);
                    return done(STATUS_TIMEOUT);
                }
            }
            else
            {
                me.cv.wait(lock, [&] { return me.woken; });
            }
        }
    }

    void setEvent(Event* e)
    {
        std::lock_guard lock(g_dispatchLock);
        e->signaled = true;
        syncGuestState(e);
        signalObject(e);
    }
}

using namespace kernel;

namespace
{
    Object* resolve(uint32_t handle, const char* who)
    {
        Object* o = objectFromHandle(handle);
        if (!o) warn("%s: invalid handle %08X", who, handle);
        return o;
    }

    // The T behind a handle for an Nt* import, or null with the import's status set: no such handle,
    // or a handle of another kind (#211), which leaves that object as it is
    template <class T> T* resolveAs(PPCContext& ctx, uint32_t handle, const char* who)
    {
        Object* o = resolve(handle, who);
        if (!o) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return nullptr; }
        T* t = objectAs<T>(o);
        if (!t)
        {
            warn("%s: handle %08X is not the kind of object this call takes", who, handle);
            ctx.r3.u64 = STATUS_OBJECT_TYPE_MISMATCH;
        }
        return t;
    }

    // The event at a guest address for a Ke* call, or null: what is there is a semaphore, a thread
    // or another registered object, and stays as it is
    Event* eventFromGuest(uint32_t guest, const char* who)
    {
        Event* e = objectAs<Event>(objectFromGuest(guest));
        if (!e) warn("%s: the object at %08X is not an event", who, guest);
        return e;
    }
}

// ---- Events ----
// NTSTATUS NtCreateEvent(HANDLE* Handle, OBJECT_ATTRIBUTES* Attr, u32 EventType, BOOL InitialState)
GUEST_IMPORT(NtCreateEvent)
{
    auto* e = new Event(ctx.r5.u32 == 0, ctx.r6.u32 != 0); // 0 = NotificationEvent (manual reset)
    write32(ctx.r3.u32, registerObject(e));
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(NtSetEvent)
{
    auto* e = resolveAs<Event>(ctx, ctx.r3.u32, "NtSetEvent");
    if (!e) return;
    uint32_t prev;
    {
        std::lock_guard lock(g_dispatchLock);
        prev = e->signaled;
        e->signaled = true;
        syncGuestState(e);
        signalObject(e);
    }
    if (ctx.r4.u32) write32(ctx.r4.u32, prev);
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(NtClearEvent)
{
    auto* e = resolveAs<Event>(ctx, ctx.r3.u32, "NtClearEvent");
    if (!e) return;
    std::lock_guard lock(g_dispatchLock);
    e->signaled = false;
    syncGuestState(e);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// Pulse: the threads waiting for it now are released - all of them for a notification event, one for
// a synchronization event - and it's left not signaled, as NT does. It used to be set, a yield and a
// reset, and a waiter that didn't get the lock in between missed the pulse: on Linux one missed
// 1,700 of them in a row at startup, 25 s with nothing on screen (#174). A waiter released here
// returns from its wait as if the event had been signaled for it (waitForObjects, pulsedBy).
GUEST_IMPORT(NtPulseEvent)
{
    auto* e = resolveAs<Event>(ctx, ctx.r3.u32, "NtPulseEvent");
    if (!e) return;
    std::lock_guard lock(g_dispatchLock);
    for (Waiter* w : e->waiters)
    {
        if (w->pulsedBy) continue; // released already, by an earlier pulse it hasn't woken for yet
        w->pulsedBy = e;
        w->woken = true;
        w->cv.notify_one();
        if (!e->manualReset) break; // a synchronization event releases one waiter
    }
    e->signaled = false;
    syncGuestState(e);
    ctx.r3.u64 = STATUS_SUCCESS;
}

// LONG KeSetEvent(KEVENT* Event, KPRIORITY Increment, BOOLEAN Wait)
GUEST_IMPORT(KeSetEvent)
{
    auto* e = eventFromGuest(ctx.r3.u32, "KeSetEvent");
    if (!e) { ctx.r3.u64 = 0; return; }
    std::lock_guard lock(g_dispatchLock);
    uint32_t prev = e->signaled;
    e->signaled = true;
    syncGuestState(e);
    signalObject(e);
    ctx.r3.u64 = prev;
}

GUEST_IMPORT(KeResetEvent)
{
    auto* e = eventFromGuest(ctx.r3.u32, "KeResetEvent");
    if (!e) { ctx.r3.u64 = 0; return; }
    std::lock_guard lock(g_dispatchLock);
    uint32_t prev = e->signaled;
    e->signaled = false;
    syncGuestState(e);
    ctx.r3.u64 = prev;
}

// ---- Semaphores ----
// NTSTATUS NtCreateSemaphore(HANDLE* Handle, OBJECT_ATTRIBUTES* Attr, LONG InitialCount, LONG MaximumCount)
GUEST_IMPORT(NtCreateSemaphore)
{
    auto* s = new Semaphore(int32_t(ctx.r5.u32), int32_t(ctx.r6.u32));
    write32(ctx.r3.u32, registerObject(s));
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NTSTATUS NtReleaseSemaphore(HANDLE Handle, LONG ReleaseCount, LONG* PreviousCount)
GUEST_IMPORT(NtReleaseSemaphore)
{
    auto* s = resolveAs<Semaphore>(ctx, ctx.r3.u32, "NtReleaseSemaphore");
    if (!s) return;
    int32_t prev;
    {
        std::lock_guard lock(g_dispatchLock);
        prev = s->count;
        s->count = std::min(s->count + int32_t(ctx.r4.u32), s->maximum);
        syncGuestState(s);
        signalObject(s);
    }
    if (ctx.r5.u32) write32(ctx.r5.u32, uint32_t(prev));
    ctx.r3.u64 = STATUS_SUCCESS;
}

// ---- Waits ----
// NTSTATUS NtWaitForSingleObjectEx(HANDLE Handle, u32 WaitMode, BOOL Alertable, i64* Timeout)
GUEST_IMPORT(NtWaitForSingleObjectEx)
{
    auto* o = resolve(ctx.r3.u32, "NtWaitForSingleObjectEx");
    if (!o) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
    debug::threadtimes::Timer timer(debug::threadtimes::kGuestWait, uint32_t(ctx.lr));
    ctx.r3.u64 = waitForObjects({ o }, false, deadlineFromGuest(ctx.r6.u32));
}

// NTSTATUS NtWaitForMultipleObjectsEx(u32 Count, HANDLE* Handles, u32 WaitType, u32 WaitMode, BOOL Alertable, i64* Timeout)
GUEST_IMPORT(NtWaitForMultipleObjectsEx)
{
    std::vector<Object*> objs;
    for (uint32_t i = 0; i < ctx.r3.u32; i++)
    {
        auto* o = resolve(read32(ctx.r4.u32 + i * 4), "NtWaitForMultipleObjectsEx");
        if (!o) { ctx.r3.u64 = STATUS_INVALID_HANDLE; return; }
        objs.push_back(o);
    }
    debug::threadtimes::Timer timer(debug::threadtimes::kGuestWait, uint32_t(ctx.lr));
    ctx.r3.u64 = waitForObjects(objs, ctx.r5.u32 == 0, deadlineFromGuest(ctx.r8.u32));
}

// NTSTATUS KeWaitForSingleObject(void* Object, u32 Reason, u32 Mode, BOOL Alertable, i64* Timeout)
GUEST_IMPORT(KeWaitForSingleObject)
{
    debug::threadtimes::Timer timer(debug::threadtimes::kGuestWait, uint32_t(ctx.lr));
    ctx.r3.u64 = waitForObjects({ objectFromGuest(ctx.r3.u32) }, false, deadlineFromGuest(ctx.r7.u32));
}

// NTSTATUS KeWaitForMultipleObjects(u32 Count, void** Objects, u32 WaitType, u32 Reason, u32 Mode, BOOL Alertable, i64* Timeout, void* WaitBlocks)
GUEST_IMPORT(KeWaitForMultipleObjects)
{
    std::vector<Object*> objs;
    for (uint32_t i = 0; i < ctx.r3.u32; i++)
        objs.push_back(objectFromGuest(read32(ctx.r4.u32 + i * 4)));
    debug::threadtimes::Timer timer(debug::threadtimes::kGuestWait, uint32_t(ctx.lr));
    ctx.r3.u64 = waitForObjects(objs, ctx.r5.u32 == 0, deadlineFromGuest(ctx.r9.u32));
}

// ---- Object manager ----
GUEST_IMPORT(NtClose) { closeHandle(ctx.r3.u32); ctx.r3.u64 = STATUS_SUCCESS; }

// NTSTATUS NtDuplicateObject(HANDLE Source, HANDLE* Target, u32 Options)
GUEST_IMPORT(NtDuplicateObject)
{
    uint32_t h = duplicateHandle(ctx.r3.u32);
    if (ctx.r4.u32) write32(ctx.r4.u32, h);
    ctx.r3.u64 = h ? STATUS_SUCCESS : STATUS_INVALID_HANDLE;
}

// NTSTATUS ObReferenceObjectByHandle(HANDLE Handle, void* ObjectType, void** Object)
GUEST_IMPORT(ObReferenceObjectByHandle)
{
    Object* o = objectFromHandle(ctx.r3.u32);
    if (!o)
    {
        warn("ObReferenceObjectByHandle: invalid handle %08X", ctx.r3.u32);
        if (ctx.r5.u32) write32(ctx.r5.u32, 0);
        ctx.r3.u64 = STATUS_INVALID_HANDLE;
        return;
    }
    if (ctx.r5.u32) write32(ctx.r5.u32, o->guest);
    ctx.r3.u64 = STATUS_SUCCESS;
}

GUEST_IMPORT(ObReferenceObject) {}
GUEST_IMPORT(ObDereferenceObject) {}

// ---- Timers ----
// A timer is an event that a host thread signals at its due time (and again every period).
// Re-arming or cancelling bumps a generation counter so stale sleeper threads do nothing.
namespace
{
    struct Timer : Event
    {
        std::atomic<uint64_t> generation{0};
        explicit Timer(bool manual) : Event(manual, false) { type = Type::Timer; }
        static bool isType(Type t) { return t == Type::Timer; }
    };
}

// NTSTATUS NtCreateTimer(HANDLE* Handle, OBJECT_ATTRIBUTES* Attr, u32 TimerType)  (0 = notification, 1 = sync)
GUEST_IMPORT(NtCreateTimer)
{
    auto* t = new Timer(ctx.r5.u32 == 0);
    write32(ctx.r3.u32, registerObject(t));
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NTSTATUS NtSetTimerEx(HANDLE Timer, i64* DueTime, void* ApcRoutine, u32 ApcMode, void* ApcContext,
//                       BOOL Resume, LONG Period /* ms */, BOOL* PreviousState)
GUEST_IMPORT(NtSetTimerEx)
{
    auto* t = resolveAs<Timer>(ctx, ctx.r3.u32, "NtSetTimerEx");
    if (!t) return;
    uint32_t apc = ctx.r5.u32;
    int32_t period = int32_t(ctx.r9.u32);
    uint32_t pPrev = ctx.r10.u32;
    if (apc)
        warn("NtSetTimerEx: APC routine %08X not supported, timer will only be signaled", apc);
    Deadline due = deadlineFromGuest(ctx.r4.u32);
    {
        std::lock_guard lock(g_dispatchLock);
        if (pPrev) write32(pPrev, t->signaled);
        t->signaled = false;
        syncGuestState(t);
    }
    uint64_t gen = ++t->generation;
    std::thread([t, gen, due, period] {
        auto when = due ? *due : std::chrono::steady_clock::now();
        for (;;)
        {
            std::this_thread::sleep_until(when);
            if (t->generation != gen) return;
            {
                std::lock_guard lock(g_dispatchLock);
                t->signaled = true;
                syncGuestState(t);
                signalObject(t);
            }
            if (period <= 0) return;
            when += std::chrono::milliseconds(period);
        }
    }).detach();
    ctx.r3.u64 = STATUS_SUCCESS;
}

// NTSTATUS NtCancelTimer(HANDLE Timer, BOOL* CurrentState)
GUEST_IMPORT(NtCancelTimer)
{
    auto* t = resolveAs<Timer>(ctx, ctx.r3.u32, "NtCancelTimer");
    if (!t) return;
    t->generation++;
    if (ctx.r4.u32) write32(ctx.r4.u32, t->signaled);
    ctx.r3.u64 = STATUS_SUCCESS;
}
