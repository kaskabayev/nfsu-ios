# Kernel timer

KeSetTimer followed by KeWaitForSingleObject on the same KTIMER, through the
bridge. Same seam as `tests/kernel_bridge`: guest stack in memory, dispatch via
`recomp_lookup_kernel`. No game files are needed.

```
cmake -S tests/kernel_timer_posix -B build/kernel-timer
cmake --build build/kernel-timer
ctest --test-dir build/kernel-timer --output-on-failure
```

POSIX only. Unlike `kernel_bridge` this needs a loaded image: the timer thread
gives itself a guest TIB, which needs a TLS directory, and without that thread
no timer ever fires. The test loads `tools/conformance/test.xbe` and patches an
empty TLS directory into a copy of its header.

## What it guarantees

A one-shot 1 ms timer always wakes its waiter. 28 threads each own a KTIMER and
loop: arm it for 1 ms with no DPC, then wait on it with a 5 s limit. A wait
that returns STATUS_TIMEOUT is a lost wakeup and fails the test. A wait that
never returns is caught by the ctest `TIMEOUT`.

The bug it pins: `kernel_set_timer` used to call `ResetEvent` on the timer's
shadow event after releasing `g_timer_lock`. The timer thread could fire the
1 ms one-shot in that gap, and the late `ResetEvent` wiped the signal. The
waiter then blocked forever; NFSU1's EA heartbeat timer froze this way.

## Why it is noisy

The gap is a few instructions wide. Loops of waiters alone did not fail on the
old code in 48,000 waits. Three things widen it, and the test runs all three:

- Two CPU-burning threads per core, so an arming thread is often preempted
  inside the gap.
- Two threads calling KeSetEvent on a VA with no object. That takes the
  shadow-object lock, which the old arming path took inside the gap.
- One thread signalling the interrupt-line event, so the timer thread scans its
  table at once instead of on its 10 ms tick.

Measured on a 12-core host, default build: the code before the fix failed 8 of 8 runs; the
fixed code passed 15 of 15. A run takes 15 to 30 s on the fixed code.

## First-call race, avoided on purpose

`ke_shadow_init` sets up the shadow-object table lazily and without a lock.
Many threads making their first kernel call together can wipe each other's
entries, which shows up here as a lost wakeup at iteration 0. That is a
different bug from the one tested. The test makes one call from the main thread
before it starts any other.
