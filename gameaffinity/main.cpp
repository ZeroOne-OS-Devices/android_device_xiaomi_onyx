/*
 * SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Lets the threads a game binds to the prime core run on every big core.
 *
 * Games split their threads by core size from the CPU capacities: the heavy ones (game logic,
 * render, job workers) go to the "big" cores, the cores of the highest capacity, and the rest to
 * the others. On this SoC only cpu7 has the highest capacity (569 569 852 852 852 792 792 1024),
 * so a game puts all of its heavy threads on that one core. Recorded on Zenless Zone Zero: 54
 * threads bound to cpu7 alone, UnityMain and UnityGfxDeviceW taking turns on it at ~80% busy and
 * 1.4-1.8 GHz, the five gold and titanium cores idle at 787 MHz and the GPU at its lowest level,
 * 28 fps on average with frames of 50-100 ms.
 *
 * Every couple of seconds, any app thread in front (the top-app cpuset) bound to the prime core
 * only is bound to all the cores above the little ones instead (cpu2-7), where the scheduler
 * keeps the heaviest thread on the prime core and moves the next ones to the gold cores. Threads
 * bound to anything wider are left as they are. A thread the app binds back to the prime core
 * right after each widening is left to it after a few tries, so the two never fight over it; one
 * that keeps the wider mask for a while and is bound back later (a game does that at each scene
 * load) is widened again. When scans keep finding nothing to widen, they slow down until the set
 * of threads in front changes.
 */

#define LOG_TAG "onyx-gameaffinity"

#include <log/log.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include <chrono>
#include <iterator>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

using namespace std::chrono_literals;

static constexpr char kTopAppTasks[] = "/dev/cpuset/top-app/tasks";
static constexpr char kRootCpusetTasks[] = "/dev/cpuset/tasks";
static constexpr char kBacklightBrightness[] = "/sys/class/backlight/panel0-backlight/brightness";
// Xiaomi THP realtime worker priority (matches touch-main-loop and touch-frame-fi: PRI 89 = FIFO 49)
static constexpr int kThpFifoPriority = 49;
static constexpr int kThpMaxCpu = 4;
static constexpr auto kScanPeriod = 2s;
// After this many scans in a row that widened nothing, scan at kIdleScanPeriod instead
static constexpr int kIdleScans = 5;
static constexpr auto kIdleScanPeriod = 10s;
// How often a screen that is off is checked; the first scan after it turns on is right away
static constexpr auto kScreenOffScanPeriod = 15s;
// A full scan for the THP threads that does not find both (the daemon not started yet, or the
// timer thread refused FIFO) is tried again only after this long, not on every scan
static constexpr auto kThpRetryPeriod = 60s;
// This many threads in front that the last scan did not see (an app or a game scene starting)
// bring the scans back to kScanPeriod
static constexpr size_t kNewThreadsForFastScan = 8;
// How many times in a row one thread is bound back to the prime core right after a widening
// (or cannot be widened at all) before it is left as the app wants it
static constexpr int kMaxReverts = 3;

static bool IsScreenOn() {
    FILE* f = fopen(kBacklightBrightness, "re");
    if (!f) return true;
    int brightness = 1;
    if (fscanf(f, "%d", &brightness) != 1) brightness = 1;
    fclose(f);
    return brightness > 0;
}

static int ReadCapacity(int cpu) {
    char path[64];
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpu_capacity", cpu);
    FILE* f = fopen(path, "re");
    if (!f) return -1;
    int capacity = -1;
    if (fscanf(f, "%d", &capacity) != 1) capacity = -1;
    fclose(f);
    return capacity;
}

// The prime cores (highest capacity), the cores a prime-bound thread may move to (everything
// above the lowest capacity), and the cores Xiaomi's THP daemon may run on (cpu0..kThpMaxCpu,
// freeing it from the congested cpu0-1 background cpuset while keeping cpu5-7 for games).
static bool ReadTopology(cpu_set_t* prime, cpu_set_t* big, cpu_set_t* thp) {
    int ncpus = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF));
    if (ncpus <= 0 || ncpus > CPU_SETSIZE) return false;
    int capacity[CPU_SETSIZE];
    int lo = 0, hi = 0;
    for (int cpu = 0; cpu < ncpus; cpu++) {
        capacity[cpu] = ReadCapacity(cpu);
        if (capacity[cpu] <= 0) return false;
        if (cpu == 0 || capacity[cpu] < lo) lo = capacity[cpu];
        if (capacity[cpu] > hi) hi = capacity[cpu];
    }
    CPU_ZERO(prime);
    CPU_ZERO(big);
    CPU_ZERO(thp);
    for (int cpu = 0; cpu < ncpus; cpu++) {
        if (capacity[cpu] == hi) CPU_SET(cpu, prime);
        if (capacity[cpu] > lo) CPU_SET(cpu, big);
        if (cpu <= kThpMaxCpu) CPU_SET(cpu, thp);
    }
    return CPU_COUNT(big) > CPU_COUNT(prime);
}

static void TuneTouchDaemon(const cpu_set_t& thp, pid_t* mainTid, pid_t* timerTid) {
    static std::chrono::steady_clock::time_point nextFullScan;
    if (*mainTid > 0 && *timerTid > 0) {
        cpu_set_t cur;
        CPU_ZERO(&cur);
        if (sched_getaffinity(*mainTid, sizeof(cur), &cur) == 0 &&
            CPU_COUNT(&cur) > 2 &&
            sched_getscheduler(*timerTid) == SCHED_FIFO) {
            return;
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now < nextFullScan) return;
    FILE* tasks = fopen(kRootCpusetTasks, "re");
    if (!tasks) return;
    int tuned = 0;
    pid_t foundMain = -1, foundTimer = -1;
    pid_t tid;
    while (fscanf(tasks, "%d", &tid) == 1) {
        char path[64];
        snprintf(path, sizeof(path), "/proc/%d/comm", tid);
        FILE* cf = fopen(path, "re");
        if (!cf) continue;
        char comm[32] = {};
        bool ok = fgets(comm, sizeof(comm), cf) != nullptr;
        fclose(cf);
        if (!ok) continue;
        size_t len = strcspn(comm, "\r\n");
        comm[len] = '\0';
        if (strncmp(comm, "touch-", 6) != 0) continue;

        cpu_set_t cur;
        CPU_ZERO(&cur);
        if (sched_getaffinity(tid, sizeof(cur), &cur) == 0 && !CPU_EQUAL(&cur, &thp)) {
            if (sched_setaffinity(tid, sizeof(thp), &thp) == 0) tuned++;
        }
        if (strcmp(comm, "touch-main-loop") == 0) {
            foundMain = tid;
        } else if (strcmp(comm, "touch-timer-thr") == 0) {
            if (sched_getscheduler(tid) != SCHED_FIFO) {
                struct sched_param param = {};
                param.sched_priority = kThpFifoPriority;
                if (sched_setscheduler(tid, SCHED_FIFO, &param) == 0) tuned++;
            }
            if (sched_getscheduler(tid) == SCHED_FIFO) foundTimer = tid;
        }
    }
    fclose(tasks);
    if (foundMain > 0) *mainTid = foundMain;
    if (foundTimer > 0) *timerTid = foundTimer;
    nextFullScan = (foundMain > 0 && foundTimer > 0) ? std::chrono::steady_clock::time_point{}
                                                     : now + kThpRetryPeriod;
    if (tuned > 0) {
        ALOGI("Tuned %d Xiaomi THP threads onto cpu0-%d (main=%d, timer=%d FIFO %d)",
              tuned, kThpMaxCpu, *mainTid, *timerTid, kThpFifoPriority);
    }
}

// Bound to the prime cores only: a non-empty mask with no CPU outside them
static bool OnPrimeOnly(const cpu_set_t& mask, const cpu_set_t& prime) {
    if (CPU_COUNT(&mask) == 0) return false;
    cpu_set_t outside;
    CPU_XOR(&outside, &mask, &prime);
    CPU_AND(&outside, &outside, &mask);
    return CPU_COUNT(&outside) == 0;
}

namespace {

struct Thread {
    // We set the wide mask, and no scan has seen the thread keep it yet
    bool justWidened = false;
    // Times in a row the thread was back on the prime core at the scan after a widening
    int reverts = 0;
};

}  // namespace

int main() {
    cpu_set_t prime, big, thp;
    if (!ReadTopology(&prime, &big, &thp)) {
        // Exiting would make init start the service again every 5 s, for nothing
        ALOGI("No cores to widen the prime cores to, idling");
        for (;;) pause();
    }

    // Threads bound to the prime core only that we widened or tried to; dropped once the thread
    // is gone from the top-app cpuset
    std::unordered_map<pid_t, Thread> threads;
    std::unordered_set<pid_t> seen, lastSeen;
    seen.reserve(256);
    lastSeen.reserve(256);
    pid_t thpMainTid = -1, thpTimerTid = -1;
    TuneTouchDaemon(thp, &thpMainTid, &thpTimerTid);
    int idleScans = 0;
    bool screenOff = false;
    while (true) {
        if (!IsScreenOn()) {
            screenOff = true;
            std::this_thread::sleep_for(kScreenOffScanPeriod);
            continue;
        }
        if (screenOff) {
            // Just turned on: scan now and at the fast period, threads may have been bound again
            screenOff = false;
            idleScans = 0;
        } else {
            std::this_thread::sleep_for(idleScans >= kIdleScans ? kIdleScanPeriod : kScanPeriod);
        }
        TuneTouchDaemon(thp, &thpMainTid, &thpTimerTid);
        FILE* tasks = fopen(kTopAppTasks, "re");
        if (!tasks) continue;
        seen.clear();
        size_t newThreads = 0;
        int moved = 0;
        pid_t tid;
        while (fscanf(tasks, "%d", &tid) == 1) {
            if (!seen.insert(tid).second) continue;
            if (!lastSeen.count(tid)) newThreads++;
            cpu_set_t mask;
            CPU_ZERO(&mask);
            if (sched_getaffinity(tid, sizeof(mask), &mask) != 0) continue;
            auto it = threads.find(tid);
            if (!OnPrimeOnly(mask, prime)) {
                // It kept a wider mask for a whole scan: a later bind back is a new one
                if (it != threads.end()) threads.erase(it);
                continue;
            }
            Thread& t = it != threads.end() ? it->second : threads[tid];
            if (t.reverts >= kMaxReverts) continue;
            // Back on the prime core before any scan saw it keep our mask: the app fights us
            if (t.justWidened) t.reverts++;
            t.justWidened = false;
            if (t.reverts < kMaxReverts) {
                if (sched_setaffinity(tid, sizeof(big), &big) == 0) {
                    t.justWidened = true;
                    moved++;
                } else {
                    // A thread that cannot be moved counts the same, so it is not tried forever
                    t.reverts++;
                }
            }
            if (t.reverts >= kMaxReverts) {
                ALOGI("Thread %d keeps going back to the prime core, leaving it there", tid);
            }
        }
        fclose(tasks);
        for (auto it = threads.begin(); it != threads.end();) {
            it = seen.count(it->first) ? std::next(it) : threads.erase(it);
        }
        if (moved > 0) {
            ALOGI("Moved %d threads from the prime core to all big cores", moved);
            idleScans = 0;
        } else if (newThreads >= kNewThreadsForFastScan) {
            idleScans = 0;
        } else if (idleScans < kIdleScans) {
            idleScans++;
        }
        std::swap(seen, lastSeen);
    }
}
