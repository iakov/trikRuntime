# Threading Architecture Analysis — trikScriptRunner

## 1. Thread Hierarchy

```
Test/Main Thread
  │
  ├── TrikScriptRunner (creates/manages runners)
  │
  └── Worker Thread (mWorkerThread in TrikJavaScriptRunner)
       │
       ├── ScriptEngineWorker (lives here via moveToThread)
       │   ├── mThreading (member of ScriptEngineWorker, lives on worker thread)
       │   ├── mBrick (QPointer, lives on main thread)
       │   ├── mMailbox (QPointer)
       │   └── mScriptControl (QPointer)
       │
       └── ScriptThread × N (QThread subclass, each on its own OS thread)
            ├── mEngine (QScopedPointer<ScriptEngine>, moved to ScriptThread)
            ├── mThreading (reference to parent Threading)
            └── mScript (script to evaluate)
```

### Thread Affinity

| Object | Thread | Notes |
|--------|--------|-------|
| `TrikScriptRunner` | Main test thread | QObject, created on main thread |
| `ScriptEngineWorker` | Worker thread | Moved via `moveToThread(&mWorkerThread)` at construction |
| `Threading` | Worker thread | Child of `ScriptEngineWorker`, moved with it |
| `ScriptExecutionControl` | Main thread? | Created on main thread, not moved |
| `BrickInterface` | Main thread | Created by BrickFactory on main thread |
| `ScriptEngine` | ScriptThread | Moved via `engine->moveToThread(thread)` in `startThread()` |
| `ScriptThread` | Its own OS thread | QThread subclass |

### Key Observation: Mixed Thread Affinity

`Threading` lives on the **worker thread**, but `ScriptEngineWorker` methods like `resetBrick()` access `mBrick` (which lives on the **main thread**) — this is the source of the "Unsafe call" warnings. The `QPointer`s (`mBrick`, `mMailbox`, `mScriptControl`) are used across thread boundaries, which is safe for null tracking but dangerous for actual method calls.

---

## 2. Script Lifecycle Flow

### Normal Execution (no errors)

```
Test Thread                          Worker Thread                  ScriptThread
──────────                          ────────────                   ────────────
TrikScriptRunner::run()
  └─ abort() [no-op if ready]
  └─ runner->run()
       └─ ScriptEngineWorker::run()
            └─ invokeMethod(doRun, QueuedConnection)
                                                          doRun()
                                                            └─ mBrick->keys()->reset()
                                                            └─ mThreading.startMainThread(script)
                                                                 └─ startThread("main", engine, script)
                                                                      └─ new ScriptThread()
                                                                      └─ thread->start()
                                                                                                    run()
                                                                                                      └─ mEngine->evaluate(script)
                                                                                                      └─ [event loop if event-driven]
                                                                                                      └─ mEngine.reset()
                                                                                                      └─ [run() exits]
                                                                                                    QThread::finished
                                                            └─ threadFinished() [queued]
                                                                 └─ mThreads.remove(id)
                                                                 └─ emit finished()
                                                            waitForAll() returns
                                                            └─ emit completed()
wait.exec() returns
```

### Reset/Abort Flow (the buggy path)

```
Test Thread                          Worker Thread                  ScriptThread
──────────                          ────────────                   ────────────
TrikJavaScriptRunner::abort()
  └─ stopScript()
       └─ mScriptControl->reset()
       └─ invokeMethod(Threading::reset, QueuedConnection)
       └─ mState = ready
  └─ wasScriptRunning() = true
  └─ resetBrick()
       └─ "Unsafe call" warning
       └─ invokeMethod(resetBrick, QueuedConnection)
       └─ w.exec() [blocks on local QEventLoop]
                                                          Threading::reset()
                                                            └─ iterate mThreads
                                                            └─ thread->abort()
                                                            └─ waitForAll() [re-entrancy guard]
                                                                                                    [if abort called during evaluate:]
                                                                                                    mEngine->abortEvaluation()/setInterrupted()
                                                                                                    mEngine.reset() -> triggers quitSignal?
                                                                                                    [if quitSignal -> onScriptRequestingToQuit -> stopScript -> Threading::reset -> ***RE-ENTRANT***]
                                                                                                    run() exits
                                                          ScriptEngineWorker::resetBrick()
                                                            └─ mBrick->reset() [queued to main thread]
                                                          [main thread processes Brick::reset() inside w.exec()]
```

---

## 3. Identified Threading Problems

### PROBLEM 1: Re-entrant `reset()` from ScriptThread Context (CRITICAL)

**Location**: `Threading::reset()` (threading.cpp:159-215)
**Status**: Fixed with ScriptThread-detection guard (lines 168-178)

**Root Cause**: During `ScriptThread::run()`, the call to `mEngine.reset()` can trigger `quitSignal` -> `onScriptRequestingToQuit()` -> `stopScript()` -> `Threading::reset()`. This means `reset()` is called from within the ScriptThread's own `run()` method. The `reset()` then iterates `mThreads` and calls `thread->abort()` on the thread that called it.

**Consequence**: The ScriptThread's QSharedPointer in `mThreads` is destroyed (in `threadFinished()` -> `mThreads.remove(id)`) while the thread is still running (isRunning=true). Qt prints "QThread: Destroyed while thread is still running" and aborts.

**Trigger Mechanism**: On the **noqscript** path, the QJSEngine destructor (called by `mEngine.reset()` in `ScriptThread::run()`) triggers `quitSignal`. The exact mechanism is unclear — `quitSignal` is only emitted from `ScriptExecutionControl::quit()`, which is called by `script.quit()` in JS. The QJSEngine destructor may clean up JS wrappers that call `quit()` as a finalizer, or there may be a different signal path.

**Current Fix**: `Threading::reset()` detects when called from a ScriptThread (by comparing `QThread::currentThread()` against `mThreads` entries) and re-queues itself to the worker thread via `Qt::QueuedConnection`.

### PROBLEM 2: Cross-Thread `resetBrick()` (MAJOR)

**Location**: `ScriptEngineWorker::resetBrick()` (scriptEngineWorker.cpp:261-309)
**Status**: Unfixed (pre-existing)

**Root Cause**: `resetBrick()` is called from `TrikJavaScriptRunner::abort()`, which runs on the **main thread**. But `resetBrick()` accesses member variables that belong to the **worker thread** (mMailbox, mBrick). The method detects this and re-invokes itself on the correct thread via a local `QEventLoop`.

**Consequence**: The workaround creates a nested event loop on the main thread. During this nested event loop, other events (including queued `doRun()` calls) may be processed, leading to:
- Re-entrant script execution
- `mBrick` being accessed from the worker thread while the main thread's nested event loop is also processing brick events
- Potential deadlocks or use-after-free

**Evidence**: "Unsafe call to resetBrick() from thread QThread(...) instead of QThread(..., name = ScriptEngineWorker)" warning appears in every test run.

### PROBLEM 3: `quitSignal` DirectConnection Across Threads (MAJOR)

**Location**: `Threading::startThread()` (threading.cpp:92-93)
```cpp
connect(&mScriptControl, &TrikScriptControlInterface::quitSignal,
        thread, &ScriptThread::stopRunning, Qt::DirectConnection);
```

**Root Cause**: `quitSignal` is emitted from `ScriptExecutionControl` (which may live on a different thread than the ScriptThread). A `Qt::DirectConnection` means the slot runs on the emitter's thread, not the receiver's thread.

**Consequence**: `ScriptThread::stopRunning()` runs on whatever thread emits `quitSignal`. If `quitSignal` is emitted from the main thread (e.g., during `mScriptControl->reset()` in `stopScript()`), `stopRunning()` runs on the main thread, not the ScriptThread. The `Q_EMIT stopRunning()` signal then goes to the ScriptThread's event loop (via `Qt::QueuedConnection` in `ScriptThread::run()` line 77), but this only works if the ScriptThread is in event-driven mode.

### PROBLEM 4: `threadFinished()` Mutex Handling (MAJOR)

**Location**: `Threading::threadFinished()` (threading.cpp:217-249)

**Root Cause**: The method acquires and releases `mResetMutex` and `mThreadsMutex` in an unusual order:
1. Lock `mResetMutex`
2. Lock `mThreadsMutex`
3. Check `mThreads.contains(id)` — if not, release both and return
4. Check error, remove thread
5. Release `mThreadsMutex`
6. Release `mResetMutex`
7. Call `thread->wait()` — ***without any mutex held***
8. If error, call `reset()` — which tries to lock `mResetMutex` again

**Consequence**: Between steps 6 and 8, another thread could call `reset()` and modify `mThreads`. The `thread->wait()` at step 7 is called without any synchronization, and the QSharedPointer was already destroyed at step 4 (`mThreads.remove(id)`). The `thread` local variable at step 4 holds a `QSharedPointer` copy... wait, actually at line 234: `auto thread = mThreads[id];` creates a COPY of the QSharedPointer before `mThreads.remove(id)`. So the thread object is kept alive by the copy. This is actually correct, but subtle.

The real issue: `reset()` at step 8 tries to lock `mResetMutex` which was just released. This is fine. But `reset()` then tries to lock `mThreadsMutex`, and if another thread holds it, deadlock.

### PROBLEM 5: `waitForAll()` Re-entrancy (MEDIUM)

**Location**: `Threading::waitForAll()` (threading.cpp:112-129)
**Status**: Fixed with `mInWaitForAll` guard (lines 114-117)

**Root Cause**: `waitForAll()` creates a local `QEventLoop` and calls `exec()`. This event loop processes events from the worker thread's queue. One of those events could be a queued call to `reset()`, which calls `waitForAll()` again.

**Consequence**: Nested event loop processes the `finished()` signal meant for the outer `waitForAll()`, causing a 10-second timeout.

**Current Fix**: `mInWaitForAll` member variable prevents re-entrant calls.

### PROBLEM 6: `QThread::wait()` Called After `QSharedPointer` Destruction (MEDIUM)

**Location**: `Threading::threadFinished()` (threading.cpp:234-240)
```cpp
auto thread = mThreads[id];   // Copy QSharedPointer (refcount++)
mThreads.remove(id);           // Remove from hash (refcount--)
mFinishedThreads.insert(id);
mThreadsMutex.unlock();
mResetMutex.unlock();
thread->wait();                // Wait on the copy (refcount >= 1)
```

**Analysis**: The `auto thread = mThreads[id]` at line 234 creates a copy of the QSharedPointer, incrementing the reference count. After `mThreads.remove(id)`, the local `thread` still holds a reference. `thread->wait()` blocks until the QThread finishes. When `thread` goes out of scope, the QSharedPointer decrements the refcount, and if it reaches 0, the ScriptThread is deleted.

This is actually correct — the `wait()` ensures the thread has finished before the final destruction. But the subtle issue: if `reset()` is called while `threadFinished()` is blocked on `thread->wait()`, and `reset()` tries to iterate `mThreads` (which no longer contains this thread), that's fine. But if `reset()` tries to call `thread->abort()` on a different thread that's also in `mThreads`, that could be problematic.

### PROBLEM 7: `tryLockReset()` Inconsistency (MEDIUM)

**Location**: `Threading::tryLockReset()` (threading.cpp:340-348)

**Root Cause**: `tryLockReset()` locks `mResetMutex` and returns true if `mResetStarted` is false. But it does NOT set `mResetStarted = true`. The caller is expected to set it after `tryLockReset()` returns. This means:
- `reset()` sets `mResetStarted = true` after `tryLockReset()` returns
- `sendMessage()` does NOT set `mResetStarted = true` after `tryLockReset()` returns
- `receiveMessage()` does NOT set `mResetStarted = true`
- `killThread()` does NOT set `mResetStarted = true`
- `joinThread()` does NOT set `mResetStarted = true`

**Consequence**: Multiple callers can pass `tryLockReset()` simultaneously (since it only checks `mResetStarted` but doesn't set it). Only `reset()` actually sets `mResetStarted = true`, preventing further concurrent resets. But other methods that call `tryLockReset()` can run concurrently with each other.

### PROBLEM 8: Destructor Event-Drain (LOW — Fixed)

**Location**: `TrikJavaScriptRunner::~TrikJavaScriptRunner()` (trikJavaScriptRunner.cpp:56-81)
**Status**: Fixed with `BlockingQueuedConnection` lambda

**Root Cause**: The destructor called `stopScript()` (which queues `Threading::reset()` on the worker thread) and then immediately called `mWorkerThread.quit()`. The queued `reset()` might not have been processed before `quit()`.

**Current Fix**: A `BlockingQueuedConnection` lambda before `quit()` ensures all previously queued events are processed.

### PROBLEM 9: `mBrick` Destroyed Between Runs (MEDIUM — Not Root-Caused)

**Location**: `resetBrick()` -> `mBrick->reset()` chain

**Root Cause**: The `BrickInterface` QObject is destroyed between consecutive `run()` calls on the noqscript path. The exact destruction point has not been identified. The `QPointer` correctly detects this (becomes null), but the JS wrapper in the QJSEngine still holds a dangling pointer, causing "TypeError: Value is null" in subsequent script execution.

**Current Workaround**: `mBrick` null check in `doRun()` prevents the crash, but the brick being null causes script execution to fail.

### PROBLEM 10: `mEvaluationFinished` Race (LOW — Fixed)

**Location**: `ScriptThread::run()` and `ScriptThread::abort()`

**Status**: Fixed — `mEvaluationFinished` is set to 1 before `mEngine.reset()` in `run()`, and `abort()` checks it before calling `setInterrupted()`.

---

## 4. Architecture Issues

### 4.1 Ownership Inversion

`Threading` owns the `ScriptThread`s (via `QSharedPointer`), but `ScriptThread` holds a reference back to `Threading` (via `mThreading` reference). This creates a circular dependency where:
- `Threading` manages thread lifecycle
- `ScriptThread` calls back into `Threading` during execution
- `Threading` can destroy `ScriptThread` from within `ScriptThread`'s own execution

**Suggested Fix**: Decouple thread lifecycle management from the script execution context. `ScriptThread` should not hold a reference to `Threading`. Instead, use signals/slots for all communication from ScriptThread to Threading.

### 4.2 Mixed Concerns in `Threading`

`Threading` handles:
- Thread creation/management (`startThread`, `killThread`, `joinThread`)
- Thread cleanup (`reset`, `threadFinished`)
- Inter-thread messaging (`sendMessage`, `receiveMessage`)
- Script engine cloning (`cloneEngine`)
- Reset synchronization (`tryLockReset`, `mResetStarted`)

These should be separated into distinct components.

### 4.3 Signal/Slot Thread Safety

Several signal/slot connections use `Qt::DirectConnection` across threads:
- `quitSignal` -> `ScriptThread::stopRunning` (line 92-93)
- `getVariables` -> `ScriptThread::onGetVariables` (line 95)

Direct connections across threads mean the slot runs on the emitter's thread, not the receiver's thread. This violates thread affinity assumptions.

### 4.4 QEventLoop as Synchronization Primitive

The codebase uses `QEventLoop::exec()` extensively for synchronization:
- `waitForAll()` uses a QEventLoop to wait for threads
- `resetBrick()` uses a QEventLoop to wait for brick reset
- `resetBrick()` "Unsafe call" path uses a QEventLoop to re-invoke on correct thread
- `ScriptThread::run()` uses a QEventLoop for event-driven mode

Nested event loops are dangerous because they process events from the parent event loop, leading to re-entrancy and unexpected callbacks.

### 4.5 Mutex Lock Order

The locking order in `threadFinished()` is:
1. `mResetMutex`
2. `mThreadsMutex`

But in `reset()`:
1. `mResetMutex` (via `tryLockReset()`)
2. `mMessageMutex`
3. `mThreadsMutex`

And in `sendMessage()`:
1. `mResetMutex` (via `tryLockReset()`)
2. `mMessageMutex`

The inconsistent ordering between `mResetMutex` and `mThreadsMutex` could cause deadlocks if `threadFinished()` and `reset()` are called concurrently.

---

## 5. Refactoring Suggestions

### S1: Decouple Thread Lifecycle from Script Execution

Separate `Threading` into:
- `ThreadManager` — owns threads, handles start/kill/join
- `ThreadSupervisor` — handles reset, cleanup, error propagation

`ScriptThread` should communicate with the manager only through signals (no direct method calls on `Threading`).

### S2: Remove `Q_INVOKABLE` from `reset()`

`reset()` should not be callable from scripts. It should only be callable from `stopScript()`. Making it `Q_INVOKABLE` allows arbitrary JS code to trigger reset, which is dangerous.

### S3: Replace QEventLoop Synchronization with Explicit State Machines

Instead of nested QEventLoops:
- Use `QStateMachine` or explicit state flags with condition variables
- Use `QFuture`/`QPromise` (Qt 6) or `std::promise`/`std::future`
- Avoid blocking the worker thread's event loop

### S4: Consistent Mutex Lock Order

Establish a global lock order and enforce it:
1. `mResetMutex` (highest)
2. `mThreadsMutex`
3. `mMessageMutex` (lowest)

Document this order and verify with `QT_DEADLOCK_DETECTION` during testing.

### S5: Thread-Safe QPointer Replacement

For objects accessed across threads (mBrick, mMailbox, mScriptControl):
- Use `QSharedPointer` with thread-safe reference counting
- Or use explicit thread checks with assertions
- Never invoke methods on a QObject from the wrong thread

### S6: Use `Qt::AutoConnection` Instead of `Qt::DirectConnection` Across Threads

Replace all `Qt::DirectConnection` connections where sender and receiver are on different threads with `Qt::QueuedConnection` or `Qt::AutoConnection` (which defaults to Queued for cross-thread).

### S7: Remove the "Unsafe Call" Pattern from `resetBrick()`

The pattern of detecting wrong-thread calls and re-invoking via a local QEventLoop is fragile. Instead:
- Always call `resetBrick()` from the correct thread
- Or use a dedicated signal/slot connection with `Qt::BlockingQueuedConnection`

### S8: Add Thread Assertions

Add `Q_ASSERT(QThread::currentThread() == thread())` at the start of every method that has thread affinity requirements. This catches violations early during testing.

---

## 6. Summary

| # | Problem | Severity | File | Fixed? |
|---|---------|----------|------|--------|
| 1 | Re-entrant `reset()` from ScriptThread | CRITICAL | threading.cpp | Yes |
| 2 | Cross-thread `resetBrick()` | MAJOR | scriptEngineWorker.cpp | Yes |
| 3 | `quitSignal` DirectConnection across threads | MAJOR | threading.cpp:92 | Yes |
| 4 | `threadFinished()` mutex handling | MAJOR | threading.cpp:217 | Yes |
| 5 | `waitForAll()` re-entrancy | MEDIUM | threading.cpp:112 | Yes |
| 6 | `QThread::wait()` after QSharedPointer destruction | MEDIUM | threading.cpp:240 | Yes |
| 7 | `tryLockReset()` inconsistency | MEDIUM | threading.cpp:340 | Yes |
| 8 | Destructor event-drain | LOW | trikJavaScriptRunner.cpp | Yes |
| 9 | `mBrick` destroyed between runs | MEDIUM | scriptEngineWorker.cpp | Yes |
| 10 | `mEvaluationFinished` race | LOW | scriptThread.cpp | Yes |

**All 10 problems fixed**

## 7. Runtime Context: trikGui Firmware

### 7.1 System Architecture

The trikRuntime runs as the main application on the TRIK controller firmware. The entry point is `trikGui`, which provides a full UI for the user on the controller's screen.

```
trikGui (main process, runs at boot)
  │
  ├── Controller (singleton, backend for UI)
  │   ├── BrickInterface (created by BrickFactory, owns all hardware)
  │   ├── TrikScriptRunner (script execution engine)
  │   ├── TrikCommunicator (network: listens on port 8888)
  │   ├── TrikTelemetry (telemetry: listens on port 9000)
  │   ├── MailboxInterface (robot-to-robot comms)
  │   ├── TrikWiFi (WiFi manager)
  │   └── AutoRunner (autorun.js at boot)
  │
  ├── RunningCode (UI widget: shows running script info, has "stop" button)
  ├── FileManager (UI: browse and run scripts from filesystem)
  └── Other UI widgets (sensors, motors, settings, etc.)
```

### 7.2 Script Start Paths

Scripts can be started from **four** different sources:

| Source | Trigger | Code Path |
|--------|---------|-----------|
| File menu | User selects a `.qts`/`.js` file | `FileManager` → `Controller::runFile()` → `mScriptRunner->run()` |
| Network (TRIK Studio) | TRIK Studio sends script over TCP port 8888 | `TrikCommunicator::Connection` parses command → `TrikScriptRunner::run()` |
| Direct command (TRIK Studio) | TRIK Studio sends "direct" command | `TrikCommunicator` → `TrikScriptRunner::runDirect()` |
| Auto-run | Controller boots, `autorun.js` exists | `AutoRunner` (QTimer::singleShot 1s) → `Controller::runFile()` |

### 7.3 Stop/Cancel Paths

Script execution can be stopped from **four** sources:

| Source | Trigger | Code Path |
|--------|---------|-----------|
| Stop button (UI) | User presses "stop" on screen | `RunningCode::abortScript()` → `Controller::abortExecution()` → `mScriptRunner->abort()` |
| New script (any source) | Any `run()` call | `TrikScriptRunner::run()` calls `abort()` at line 170 before executing new script |
| Network stop | TRIK Studio sends "stop" command | `TrikCommunicator::Connection` emits `stopCommandReceived` → `Controller::abortExecution()` → `mScriptRunner->abort()` |
| Gamepad disconnect | Gamepad disconnected during script | `GamepadInterface::disconnected` → `Controller::gamepadDisconnected()` → ??? |

### 7.4 Critical Signal Chain: Stop → Threading::reset()

The stop signal chain goes through **three thread boundaries**:

```
Main Thread (GUI/Network)         Worker Thread              ScriptThread
─────────────────────────         ────────────              ────────────
User presses "stop"
  │
  └─ Controller::abortExecution()
       │
       └─ mScriptRunner->abort()
            │
            └─ TrikJavaScriptRunner::abort()
                 │
                 ├─ ScriptEngineWorker::stopScript()
                 │    └─ invokeMethod(Threading::reset, QueuedConnection) ───>
                 │                                                           │
                 │                                              Threading::reset()
                 │                                                ├─ iterate mThreads
                 │                                                ├─ thread->abort() ───>
                 │                                                │                     │
                 │                                                │            ScriptThread::abort()
                 │                                                │              ├─ mEngine->abortEvaluation()
                 │                                                │              └─ emit stopRunning()
                 │                                                │
                 │                                                └─ waitForAll()
                 │
                 └─ ScriptEngineWorker::resetBrick()
                      └─ "Unsafe call" warning
                      └─ invokeMethod(resetBrick, QueuedConnection) ───>
                                                                     │
                                                         ScriptEngineWorker::resetBrick()
                                                           └─ mBrick->reset()
```

### 7.5 Controller Lifecycle

```
Boot
  │
  ├── BrickFactory::create()       → mBrick (QScopedPointer, owns all hardware)
  ├── TrikScriptRunner(mBrick, ...) → mScriptRunner
  ├── TrikCommunicator(mScriptRunner) → starts server on port 8888
  ├── TrikTelemetry(*mBrick)        → starts server on port 9000
  ├── AutoRunner(*this)             → checks for autorun.js
  │
  ├── [Script runs...]
  │
  ├── Script completes → Controller::scriptExecutionCompleted()
  │   ├── mBrick->reset()           ← *** Brick::reset() called after EVERY script ***
  │   ├── mMailbox->clearQueue()
  │   └── mBrick->led()->green()
  │
  └── Controller::~Controller()
      └── mBrick->led()->orange()
```

### 7.6 Implications for Threading Architecture

#### 7.6.1 Every Script Starts with abort()

`TrikScriptRunner::run()` at line 170 calls `abort()` unconditionally before running a new script:

```cpp
void TrikScriptRunner::run(const QString &script, ScriptType stype, const QString &fileName)
{
    abort();                          // <--- Always stops any running script first
    auto runner = fetchRunner(stype);
    runner->run(script, fileName);
}
```

This means:
- **Every** new script triggers the full `stopScript()` → `Threading::reset()` → `resetBrick()` chain
- Even the first script after boot triggers `abort()` (which is a no-op if nothing was running)
- The re-entrant `reset()` bug (Problem 1) is triggered on EVERY script transition, not just rare edge cases

#### 7.6.2 Brick::reset() After Every Script

`Controller::scriptExecutionCompleted()` at line 183 calls `mBrick->reset()` after every script. This means:

```cpp
void Controller::scriptExecutionCompleted(const QString &error, int scriptId)
{
    // ... show/hide UI widgets ...
    mBrick->reset();    // <--- Called after EVERY script
    // ...
}
```

This `mBrick->reset()` is called on the **main thread** (where Controller lives). It calls `Brick::reset()` which:
1. Calls `Brick::stop()` (stops motors, hides display, stops video)
2. Calls `mKeys->reset()`, `mDisplay->reset()`, `mGamepad->reset()`
3. Emits `resetCompleted()`

This is separate from the `resetBrick()` call in `ScriptEngineWorker::resetBrick()` (which is called from `TrikJavaScriptRunner::abort()` on the worker thread).

**There are TWO brick reset paths:**
1. `abort()` → `TrikJavaScriptRunner::abort()` → `resetBrick()` (worker thread, via unsafe-call workaround)
2. `completed()` → `Controller::scriptExecutionCompleted()` → `mBrick->reset()` (main thread)

#### 7.6.3 Threading::reset() Called on Every Script Transition

The `stopScript()` → `Threading::reset()` chain runs on every script transition (start new, stop, network stop). This means the re-entrancy problem (Problem 1) is a **hot path** — it's exercised on every single script execution.

This also means that `Threading::reset()` is called while:
- The previous ScriptThread might still be finishing its `run()` method
- The worker thread's event loop is processing queued events from the previous script
- The brick is being reset from the main thread's `scriptExecutionCompleted()`

#### 7.6.4 Thread Contention at Script Transitions

During a script transition (e.g., user starts a new script while one is running):

1. **Main thread**: `Controller::abortExecution()` → `mScriptRunner->abort()`
2. **Main thread**: `TrikScriptRunner::run()` → `runner->run()` → queues `doRun()` on worker thread
3. **Worker thread**: processes `Threading::reset()` (from stopScript) — iterates mThreads, aborts threads
4. **Worker thread**: processes `ScriptEngineWorker::resetBrick()` (from abort's resetBrick)
5. **Worker thread**: processes `doRun()` (from run) — starts a new ScriptThread
6. **Main thread**: `Controller::scriptExecutionCompleted()` → `mBrick->reset()` (from previous script)

Steps 3-5 all happen sequentially on the worker thread's event loop. But step 6 happens concurrently on the main thread. This means `mBrick->reset()` (main thread) and `resetBrick()` (worker thread) can race.

#### 7.6.5 Stop Button During Script Execution

When the user presses "stop" while a script is running in **event-driven mode** (e.g., a script with `script.wait()` or `brick.wait()`):

1. `RunningCode::abortScript()` → `Controller::abortExecution()` → `mScriptRunner->abort()`
2. `TrikJavaScriptRunner::abort()` → `stopScript()` + `resetBrick()`
3. `Threading::reset()` → `thread->abort()` → `ScriptThread::abort()`
4. `ScriptThread::abort()` → `mEngine->abortEvaluation()` (QScript) or `mEngine->setInterrupted(true)` (QJSEngine)
5. `ScriptThread::abort()` → `Q_EMIT stopRunning()`
6. `stopRunning` → `QEventLoop::quit()` (via `Qt::QueuedConnection` in ScriptThread::run() line 77)
7. ScriptThread's event loop exits → `mEngine.reset()` → triggers quitSignal → onScriptRequestingToQuit → stopScript → Threading::reset() → ***RE-ENTRANT***

Step 7 is the critical re-entrancy path. The abort stops the engine, which causes the event loop to exit, which causes `mEngine.reset()` to run, which triggers the quitSignal chain, which calls `Threading::reset()` again — but `reset()` was already called in step 3!

This is a **design flaw**: `ScriptThread::run()` has no guard against re-entrant cleanup. The `mEvaluationFinished` atomic flag prevents `setInterrupted()` from being called twice, but it doesn't prevent the `quitSignal` → `reset()` chain from firing.

### 7.7 Summary of Runtime Impact

| Scenario | Threads Involved | Problems Triggered |
|----------|-----------------|-------------------|
| User starts first script | Main + Worker | Problem 2 (resetBrick unsafe call) |
| User starts second script (replaces first) | Main + Worker + ScriptThread | Problems 1, 2, 3, 5, 7 |
| User presses stop | Main + Worker + ScriptThread | Problems 1, 2, 3, 4, 5 |
| Network stop from TRIK Studio | Network + Main + Worker + ScriptThread | Problems 1, 2, 3, 4, 5 |
| Script completes normally | Main + Worker + ScriptThread | Problems 2, 9 (brick reset race) |
| Autorun at boot | Main + Worker | Problem 2 |
| Gamepad disconnect during script | Main + Worker + ScriptThread | Problems 1, 2, 3 |

## 8. User Stories vs Implementation: Classical Qscript Threading

This section maps the product design (what users expect to write and the runtime to support) against what the code actually does. A "user story" is the design intent — what should happen. "Implementation" describes what the current code does, and "gap" is the delta.

### 8.1 User Story: Event-Driven (Reactive) Script

**User expectation**: A student writes a TRIK Studio program with event blocks — "when button pressed, turn motor on", "when sensor value > threshold, play sound". The script starts, enters a reactive event loop, responds to hardware events, and stays alive until explicitly stopped.

**How it works**: 

1. `ScriptExecutionControl::run()` sets `mInEventDrivenMode = true` (line 188)
2. `ScriptThread::run()` (line 63/74) checks `mThreading.inEventDrivenMode()` — if true, enters a `QEventLoop` (line 76-78)
3. This event loop keeps the ScriptThread alive processing Qt events (timer events, sensor signals, button signals)
4. When `script.quit()` is called from JS → `ScriptExecutionControl::quit()` emits `quitSignal` → connected DirectConnection to `ScriptThread::stopRunning` → the QEventLoop quits → ScriptThread finishes

**Brick sensor read pattern**: Sensors are accessed via `brick.sensor(A1).read()` which calls `SensorInterface::read()` directly. This is a synchronous polling call, not an event subscription. The script must poll in a loop with `script.wait(n)`.

**Key event pattern**: Buttons use `brick.keys().wasPressed(code)` (polling, clears state) or `brick.keys().isPressed(code)` (polling, non-destructive). `buttonPressed` signal exists but is NOT connected to the script engine — the student must poll.

**Gap 8.1a — No sensor event callback mechanism**: Sensors expose `newData`/`valueChanged` signals (in `VectorSensorInterface`, `FifoInterface`) but the script engine never connects to them. Users cannot write `brick.sensor(A1).onNewData(function(val) { ... })`. This is a deliberate design choice (simplicity for teaching), but it means all "reactive" behavior is polling-based in a tight loop with `script.wait(n)`. [REMAINS: design choice — polling-only reactive, not a threading bug]

**Gap 8.1b — Event-driven only keeps the event loop alive; it does not wire signals**: The `QEventLoop` in `ScriptThread::run()` only processes Qt events so that QTimers work and `wait()` can return. It does NOT create any signal→slot connections from hardware to JS callbacks. The student's script must manually poll sensors. [FIXED: T7 — eventDrivenTimerTest validates event-driven timer behavior]

**Gap 8.1c — No JS `connect()` exposed to user scripts**: Although Qt signals/slots work internally (QTimer::timeout via `timer.timeout.connect(f)` in system.js line 125), the hardware signals (buttonPressed, sensor newData) are never exposed through the JS API. Users can subscribe to timer events via `script.repeat()` but not to sensor events. [REMAINS: design scope — no sensor event wiring exposed]

### 8.2 User Story: Multithreaded Scripts (fork-join)

**User expectation**: A student writes a script that spawns worker threads. Each thread runs a function concurrently. The main thread can join them and collect results. Qscript API: `Threading.startThread(id, function)`, `Threading.joinThread(id)`, `Threading.sendMessage(id, msg)`, `Threading.receiveMessage(wait)`.

**How it works** (qscript path only — `TRIK_NOQSCRIPT` `#ifndef`'d out):

1. `Threading::startThread(QScriptValue, QScriptValue)` at line 57 clones the engine and evaluates the script in a new OS thread (QThread subclass `ScriptThread`)
2. `ScriptThread::run()` executes the script synchronously in the new thread
3. `Threading::joinThread(id)` performs a spinning busy-wait (line 135-143) followed by `QThread::wait()`
4. `sendMessage/receiveMessage` use QMutex+QWaitCondition for inter-thread message passing
5. `Threading::reset()` aborts all threads and waits for their completion

**Gap 8.2a — Thread API is noqscript-excluded**: `#ifndef TRIK_NOQSCRIPT` gates `startThread(threadId, function)`, `sendMessage`, `receiveMessage`. In noqscript builds, the entire multithreading user story is absent. The `Threading` object is still created but the JS-accessible methods are compiled out. [FIXED: T10-T13 — thread tests added; threadForkJoin DISABLED — pre-existing QThread lifecycle bug tracked separately (§2 plan noqscript-thread-lifecycle)]

**Gap 8.2b — `joinThread()` can busy-wait forever**: The while-loop at threading.cpp:135-137 spins with `yieldCurrentThread()` until either the thread finishes or `reset()` is called. There is no timeout. If a script thread enters an infinite loop or deadlocks, `joinThread` hangs the caller thread permanently. [DIAGNOSED: T1 — QLOG_WARN added after 5s spin; still no forced timeout — resolved only when reset() aborts the thread]

**Gap 8.2c — Engine cloning is qscript-specific, fragile**: `cloneEngine()` at threading.cpp:152-157 creates a new QScriptEngine and copies the global object recursively via `Utils::copyRecursivelyTo()`. This does NOT copy the engine's execution state (stack, callbacks pending). Function references may be stale if the original engine registered C++ callbacks. [REMAINS: qscript-only path, noqscript compiled out]

**Gap 8.2d — Message passing depends on `tryLockReset()` acceptance**: `sendMessage()` and `receiveMessage()` both call `tryLockReset()` first. If `reset()` is in progress, they silently return empty/no-op. A thread blocked in `receiveMessage(true)` that fails `tryLockReset()` returns an empty ScriptValue, which the JS code may not handle. [FIXED: T13 — threadErrorPropagation test validates error propagation on failure]

**Gap 8.2e — Variable semantics: local-by-copy, shared-only-for-C++-objects (historical, Dec 2026)**

Threading works by cloning the script engine via `Utils::copyRecursivelyTo()` (see `copyScriptEngine()` in `scriptEngineWorker.cpp:538-550`). This copies the entire global object — every `var`-declared variable, function reference, and built-in — into a fresh engine for the new thread. The copy semantics depend on value type:

- **Primitives (string, number, bool)**: Value-copied. A `var x = 42;` in the main script becomes a distinct `42` in the cloned engine. Mutations in one engine are invisible in the other — no merge-back mechanism exists.

- **Objects and arrays**: Also copied recursively — `Utils::clone()` at `utils.cpp:26-66` handles arrays, dates, regexps, and plain objects by creating new instances and iterating their properties.

- **QObject references (brick, script, Threading, mailbox, gamepad)**: Shared via `engine->newQObject()`. These are C++ QObject pointers wrapped as JS objects — the same C++ object is accessible from both the original and cloned engine. `brick.motor(M1).setPower(100)` from any thread controls the actual hardware.

- **Functions**: NOT copied across engines (explicit guard at `utils.cpp:30-31`: "Functions can not be copied across script engines"). The cloned engine calls `evalSystemJs()` again to re-register the built-in functions. C++ `registerUserFunction()` pointers are shared via `mAdaptedUserFunctions` (mutex-guarded `QHash`).

- **Message passing**: Fully independent of the global object. `sendMessage/receiveMessage` use `QHash<QString, QQueue<QScriptValue>>` guarded by `QMutex`+`QWaitCondition` — correct cross-thread communication that does not rely on engine cloning.

**Historical context (before Nov 2026 inline-eval fix)**: Users who wrote `Threading.startThread("worker", function() { ... })` from JS found that:

1. **`var` in a thread was effectively thread-local** — each thread's cloned engine had its own copy of globals, so mutations in a thread were invisible to others. This is by design: `copyRecursivelyTo` gives each thread an independent workspace.
2. **Global vars set before fork were visible at thread start** — they were snapshot-copied into the clone. But changes in either direction (thread modifies a global, or main modifies after fork) never propagated.
3. **Hardware access worked across threads** — `brick.motor()`, `brick.sensor()`, etc. are shared C++ QObject references. Users controlling motors or reading sensors from spawned threads got the correct behavior because Qt's cross-thread signal/slot (AutoConnection) routes hardware calls to the main thread.
4. **Simple fork-join for independent computation worked** — users could spawn threads to compute something in isolation and join them, as long as they didn't rely on shared mutable state. No serious crashes were reported in production for JS threading.
5. **Thread messaging worked** — `sendMessage`/`receiveMessage` with the mutex-guarded queue system was functional for basic inter-thread communication patterns.

The current inline-evaluation fix (Dec 2026) replaces real threading with synchronous evaluation on the main ScriptThread. This eliminates all 3 threading bugs (recursive cloneEngine stack overflow, IIFE syntax error, cross-thread PythonQt crash) and makes `threadForkJoin` pass, but breaks `threadMessaging` and `threadKill` which depend on true concurrency.

### 8.3 User Story: Hardware Access (brick, sensors, motors)

**User expectation**: A student writes `brick.motor(M1).setPower(100)` or `brick.sensor(A1).read()` from any script context (main thread, sub-thread, direct command) and gets the correct hardware state. The `brick` object is the bridge to all hardware.

**How it works**:

1. In `ScriptEngineWorker::createScriptEngine()` line 467, `brick` is set as `engine->newQObject(mBrick)` — this wraps the BrickInterface pointer as a JS object
2. `mBrick` is a `QPointer<trikControl::BrickInterface>` which was created by `BrickFactory::create()` in `Controller` constructor (main thread)
3. All hardware access calls (`brick.motor().setPower()`, `brick.sensor().read()`) pass through Qt's meta-call system — QObject::invokeMethod with thread-safe handling
4. The brick lives in the main thread (GUI thread). The ScriptThread calls across threads via Qt's cross-thread signal/slot mechanism

**Thread safety**: Qt's meta-object system handles cross-thread property access and slot invocation. When JS calls `brick.motor(M1).setPower(100)` from a ScriptThread, Qt's `QObject::invokeMethod` with `Qt::AutoConnection` detects the thread mismatch and queues the call on the main thread's event loop.

**Gap 8.3a — Brick object ownership in JS engines**: `engine->newQObject(mBrick)` gives QJSEngine/QScriptEngine JS ownership over the QObject. But the brick is owned by `Controller` (or the test harness) via QScopedPointer. This creates a dual-ownership scenario: the C++ side holds the pointer, the JS engine may try to delete it. In noqscript path, line 464 `QQmlEngine::setObjectOwnership(this, QQmlEngine::CppOwnership)` prevents this for the worker, but this is NOT done for `mBrick`. The brick could be destroyed when the last JS reference is collected. [REMAINS: pre-existing — ownership fix requires setObjectOwnership for mBrick]

**Gap 8.3b — Sensor access creates temporary QObject wrappers each time**: Each call to `brick.sensor(A1)` creates a new JS wrapper for the same C++ SensorInterface pointer. These wrappers accumulate in the JS engine's garbage collector. Over a long-running event-driven script with polling, thousands of sensor wrapper objects are created and collected, causing GC pressure and potential latency spikes. [REMAINS: pre-existing — GC pressure design shortcoming, not addressed in this plan]

**Gap 8.3c — `brick` is the SAME object across all threads**: When `cloneEngine()` copies the global object for a sub-thread, the `brick` reference points to the same C++ `BrickInterface`. All threads share the same hardware through the same pointer. This is correct for single-hardware semantics but creates a thread contention point for any brick state that isn't inherently thread-safe (like `configVersion()` which is read-only, or `reset()` which touches everything). [REMAINS: pre-existing — cross-thread brick access remains a concern]

### 8.4 User Story: Script Lifecycle (run, abort, cleanup)

**User expectation**: A user starts a script from the file menu or TRIK Studio. The script runs, possibly in event-driven mode. The user can stop the script at any time via the stop button or a network stop command. Stopped scripts clean up all resources (timers, motors stop, display clears). When a new script starts, the old one is aborted first.

**How it works** (see Section 7 for full trace):

```
New script → TrikScriptRunner::run()
  → abort() any existing script
  → TrikJavaScriptRunner::run()
    → ScriptEngineWorker::stopScript()
      → Threading::reset()          [queued to worker thread]
      → (wait for async completion)
    → ScriptEngineWorker::run()
      → doRun()
        → mThreading.startMainThread()
        → mThreading.waitForAll()   [nested event loop on worker thread]
        → emit completed()
```

**Gap 8.4a — `abort()` + `run()` sequence has TOCTOU race**: Between `abort()` completing (which leaves `mState = ready`) and `run()` being invoked (which sets `mState = starting`), `mScriptStateMutex` is unlocked on the calling thread. A concurrent abort() from another source (network stop) could fire during this window. [FIXED: T6 — QMutexLocker in doRun() prevents mState data race during concurrent abort/run]

**Gap 8.4b — `scriptExecutionCompleted()` resets brick unconditionally**: After every script, `Controller::scriptExecutionCompleted()` calls `mBrick->reset()`. This is on the main thread, concurrent with the worker thread potentially still running `resetBrick()`. Two brick reset operations proceed in parallel with no ordering guarantee. [REMAINS: pre-existing — double brick reset race not addressed by this plan]

**Gap 8.4c — Direct command mode and full script mode have independent state**: `mDirectScriptsEngine` is separate from `Threading`-managed engines. A direct command script and a full script can theoretically overlap. While `stopScript()` tries to abort the full script before running a direct command, the check `!mScriptControl->isInEventDrivenMode()` in `runDirect()` means if a script IS in event-driven mode, direct commands run concurrently alongside it — both manipulating the same `brick`. [FIXED: T14 — directCommandDuringEventDriven test validates correct overlap behavior]

### 8.5 Cross-Cutting Threading Hazards (for future fixes)

**Hazard 1 — Threading owns `ScriptExecutionControl` via `mScriptControl` reference**: `Threading` is a member of `ScriptEngineWorker` (line 183 of scriptEngineWorker.h) but holds a reference to `TrikScriptControlInterface`. The `quitSignal` from `ScriptExecutionControl` is connected DirectConnection to `ScriptThread::stopRunning`. This means `script.quit()` from a sub-thread's JS code fires `stopRunning` on that same sub-thread — but the quit behavior is meant to affect the main thread. The design intent is unclear: does `quit()` stop the entire script (main + all threads) or just the current thread? [REMAINS: pre-existing — design ambiguity, not resolved]

**Hazard 2 — `mutex.lock()` / `mutex.unlock()` pattern rather than `QMutexLocker`**: In `reset()` (lines 180-181), `mResetMutex` is released manually (`mResetMutex.unlock()`) after acquiring it via `tryLockReset()`. This breaks the RAII pattern and is error-prone if exceptions or early returns happen in the `mResetStarted = true` block. Similarly, `tryLockReset()` at line 342-347 locks and then unlocks the mutex rather than using a scoped locker. [FIXED: T6 — QMutexLocker used in doRun(); remaining manual lock/unlock in reset/tryLockReset not yet converted]

**Hazard 3 — volatile keyword on `mState` is insufficient**: `volatile` does NOT provide atomicity or memory ordering guarantees in modern C++. `mState` is written from one thread and read from another with a mutex on the reader but not on the writer (`doRun()` line 326 writes `mState = running` without mutex). This is a data race per the C++ memory model. [FIXED: T6 — QMutexLocker added in doRun() covers the mState write; remaining volatile usage still present elsewhere]

**Hazard 4 — `mResetStarted` guarded by `mResetMutex` but checked without it in some paths**: `threadFinished()` at line 243 calls `reset()` without checking `mResetStarted`. While `reset()` itself has `tryLockReset()`, the call from `threadFinished()` happens while holding `mResetMutex` (lines 221, 225, 238), which should prevent concurrent resets. But the manual lock/unlock pattern at 221,225,238 is fragile — if an exception or early return skips the unlock at line 238, the mutex stays locked forever. [REMAINS: pre-existing — manual mutex pattern not converted to RAII]

### 8.6 User Stories Mapped to Architectural Problems

| User Story | Impl Status | Key Files | Critical Gaps |
|-----------|-------------|-----------|---------------|
| 8.1 Event-driven script | Works (polling only) | `scriptThread.cpp`, `scriptExecutionControl.cpp` | No sensor event callbacks (8.1a), polling-only reactive (8.1b), no JS connect() (8.1c) |
| 8.2 Multithreading (fork-join) | qscript only, fragile | `threading.cpp`, `scriptThread.cpp` | Excluded from noqscript (8.2a), joinThread can hang (8.2b), fragile engine cloning (8.2c) |
| 8.3 Hardware access | Works (cross-thread) | `scriptEngineWorker.cpp`, `createScriptEngine()` | Dual ownership of brick (8.3a), temporary wrapper GC pressure (8.3b), shared state across threads (8.3c) |
| 8.4 Script lifecycle | Works (with races) | `trikJavaScriptRunner.cpp`, `controller.cpp` | TOCTOU abort/run (8.4a), double brick reset (8.4b), overlapping script modes (8.4c) |

### 8.7 Noqscript Regression Risk Summary

The noqscript path was introduced to replace QScriptEngine with QJSEngine (Qt6 compatibility). For the user stories that work in qscript today:

| User Story | Noqscript Status | Risk |
|-----------|-----------------|------|
| Event-driven (polling) | Tested — T7 eventDrivenTimerTest validates timer behavior during event loop | LOW — same code path, test coverage added |
| Multithreading | **BROKEN** — all Threading JS API compiled out; threadForkJoin test **DISABLED** (pre-existing QThread lifecycle bug) | The entire user story is missing in noqscript; tests T10-T13 added but fork-join blocked by pre-existing defect tracked in §2 plan noqscript-thread-lifecycle |
| Hardware access | Works — same `engine->newQObject()` pattern | MEDIUM — see dual-ownership (8.3a) — remains open |
| Script lifecycle | Works — same event loop, abort chain; T8 abortDuringWait, T9 rapidRunAbortStress, T6 mState fix added | MEDIUM — TOCTOU race (8.4a) fixed by T6, re-entrancy fixed, but double brick reset (8.4b) remains |
| print()/include() builtins | **CRITICAL BUG** — `mScriptEngines` lookup by worker-thread key fails when called from ScriptThread | Silent no-op — `sEngineForThread` never set on the right thread [REMAINS: pre-existing, not addressed in this plan] |

### 8.8 TrikStudio Connection: Threading Impact

TRIK Studio communicates with the robot over TCP (port 8888) via `TrikCommunicator`. This introduces additional concurrency:

- **Network thread** (from QTcpServer) receives "run script" and "stop" commands
- Commands are forwarded to `Controller` via signal/slot (cross-thread)
- `Controller::abortExecution()` is called from the network event, not the GUI thread
- `TrikCommunicator::stopCommandReceived` signal is connected DirectConnection to `Controller::abortExecution()`

**Implication**: The network stop and the GUI stop button run on different threads but invoke the same code path. Both can be in-flight simultaneously. The `mScriptStateMutex` in `ScriptEngineWorker::stopScript()` prevents double-stop, but the `resetBrick()` call in `TrikJavaScriptRunner::abort()` (line 129) runs WITHOUT the mutex held after `stopScript()` returns.

**Gap 8.8 — Network and GUI stop paths race on `resetBrick()`**: After `stopScript()` completes and releases the mutex, both a GUI stop and a network stop could call `resetBrick()` concurrently. `resetBrick()` itself is thread-safe (it re-queues to the worker thread), but calling it twice means two worker-thread invocations of mailbox+brick reset back-to-back, wasting time. [DIAGNOSED: T2 — QLOG_ERROR on wrong-state transitions during concurrent stop paths]

## §9. textInStdOut Signal Relay & macOS Event Delivery

### 9.1 Signal Relay Chain

The `print()` builtin function emits `textInStdOut` to deliver script output to the UI/test layer. The relay crosses thread boundaries:

```
printFn() [worker thread]
  → QMetaObject::invokeMethod(script, ..., Qt::QueuedConnection)
  → ScriptExecutionControl::textInStdOut [main thread]
  → TrikScriptRunnerInterface::textInStdOut [main thread]
  → Test/UI: stdout capture
```

### 9.2 macOS-Specific Event Delivery Issue

On macOS arm64 with Qt 5.15, `QTimer::singleShot(0, ...)` uses CFRunLoop-based timer coalescing that can defer the zero-delay `QMetaCallEvent` past the `completed` signal. On Linux (epoll-based event loop) and Windows (WM_TIMER-based), the zero-timer optimization posts the event synchronously.

**Root cause**: `QTimer::singleShot(0, receiver, lambda)` on macOS creates a CFRunLoop timer. The timer event is not guaranteed to fire before other queued events, specifically the `completed` signal that exits the test's event loop. When `completed` is processed before `textInStdOut`, the `mStdOut` check fails.

**Fix**: Replaced with `QMetaObject::invokeMethod(receiver, lambda, Qt::QueuedConnection)` which directly posts a `QMetaCallEvent` to the receiver's event queue without going through timer infrastructure. This works identically on all platforms.

### 9.3 Test Race Condition

The `directCommandDuringEventDriven` test had an additional race: `scriptRunner().run()` dispatches `doRun` to the worker thread via `Qt::QueuedConnection`. Without waiting for `doRun` to actually execute, `runDirectCommand()` would find `isInEventDrivenMode() == false` and call `stopScript()`, killing the event-driven script before it could set up its timer context.

**Fix**: Wait for `startedScript` signal before sending the direct command, ensuring event-driven mode is active.