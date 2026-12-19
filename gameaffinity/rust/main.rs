// SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
// SPDX-License-Identifier: Apache-2.0

//! onyx-gameaffinity in Rust: a port of `gameaffinity/main.cpp`, same rules and timing.
//!
//! Lets the threads a game binds to the prime core run on every big core. Games split their
//! threads by core size from the CPU capacities, and on this SoC only cpu7 has the highest
//! capacity, so a game puts all of its heavy threads on that one core. Every couple of seconds,
//! any app thread in front (the top-app cpuset) bound to the prime core only is bound to all the
//! cores above the little ones instead (cpu2-7). A thread the app binds back right after each
//! widening is left to it after a few tries. When scans keep finding nothing to widen, they slow
//! down until the set of threads in front changes. It also moves Xiaomi's THP touch daemon off the
//! congested cpu0-1 and gives its timer thread FIFO priority.

use std::collections::{HashMap, HashSet};
use std::fs;
use std::thread;
use std::time::{Duration, Instant};

use log::{info, LevelFilter};

const TOP_APP_TASKS: &str = "/dev/cpuset/top-app/tasks";
const ROOT_CPUSET_TASKS: &str = "/dev/cpuset/tasks";
const BACKLIGHT_BRIGHTNESS: &str = "/sys/class/backlight/panel0-backlight/brightness";
// Xiaomi THP realtime worker priority (matches touch-main-loop and touch-frame-fi: PRI 89 = FIFO 49)
const THP_FIFO_PRIORITY: i32 = 49;
const THP_MAX_CPU: usize = 4;
const SCAN_PERIOD: Duration = Duration::from_secs(2);
// After this many scans in a row that widened nothing, scan at IDLE_SCAN_PERIOD instead
const IDLE_SCANS: i32 = 5;
const IDLE_SCAN_PERIOD: Duration = Duration::from_secs(10);
// How often a screen that is off is checked; the first scan after it turns on is right away
const SCREEN_OFF_SCAN_PERIOD: Duration = Duration::from_secs(15);
// A full scan for the THP threads that does not find both is tried again only after this long
const THP_RETRY_PERIOD: Duration = Duration::from_secs(60);
// This many threads in front that the last scan did not see bring the scans back to SCAN_PERIOD
const NEW_THREADS_FOR_FAST_SCAN: usize = 8;
// How many times in a row one thread is bound back to the prime core right after a widening (or
// cannot be widened at all) before it is left as the app wants it
const MAX_REVERTS: i32 = 3;

/// cpu_set_t of bionic: CPU_SETSIZE 1024 bits on LP64.
#[derive(Clone, Copy, PartialEq, Eq)]
#[repr(C)]
struct CpuSet([u64; 16]);

impl CpuSet {
    const SIZE: usize = 1024;

    fn new() -> Self {
        Self([0; 16])
    }

    fn set(&mut self, cpu: usize) {
        self.0[cpu / 64] |= 1 << (cpu % 64);
    }

    fn count(&self) -> u32 {
        self.0.iter().map(|w| w.count_ones()).sum()
    }

    /// Bound to `prime` only: a non-empty mask with no CPU outside it.
    fn on_only(&self, prime: &CpuSet) -> bool {
        self.count() != 0 && self.0.iter().zip(prime.0.iter()).all(|(m, p)| m & !p == 0)
    }

    fn get_affinity(tid: libc::pid_t) -> Option<Self> {
        let mut set = Self::new();
        // SAFETY: set is a writable buffer of size_of::<CpuSet>() bytes, the size passed.
        let r = unsafe {
            libc::sched_getaffinity(tid, std::mem::size_of::<CpuSet>(), (&mut set as *mut CpuSet).cast())
        };
        (r == 0).then_some(set)
    }

    fn set_affinity(&self, tid: libc::pid_t) -> bool {
        // SAFETY: self is a readable buffer of size_of::<CpuSet>() bytes, the size passed.
        unsafe { libc::sched_setaffinity(tid, std::mem::size_of::<CpuSet>(), (self as *const CpuSet).cast()) == 0 }
    }
}

fn read_int(path: &str) -> Option<i32> {
    fs::read_to_string(path).ok()?.split_whitespace().next()?.parse::<i32>().ok()
}

fn is_screen_on() -> bool {
    if fs::metadata(BACKLIGHT_BRIGHTNESS).is_err() {
        return true;
    }
    read_int(BACKLIGHT_BRIGHTNESS).unwrap_or(1) > 0
}

fn read_capacity(cpu: usize) -> i32 {
    read_int(&format!("/sys/devices/system/cpu/cpu{cpu}/cpu_capacity")).unwrap_or(-1)
}

/// The prime cores (highest capacity), the cores a prime-bound thread may move to (everything
/// above the lowest capacity), and the cores Xiaomi's THP daemon may run on (cpu0..THP_MAX_CPU).
fn read_topology() -> Option<(CpuSet, CpuSet, CpuSet)> {
    // SAFETY: sysconf has no preconditions.
    let ncpus = unsafe { libc::sysconf(libc::_SC_NPROCESSORS_CONF) };
    if ncpus <= 0 || ncpus as usize > CpuSet::SIZE {
        return None;
    }
    let ncpus = ncpus as usize;
    let mut capacity = Vec::with_capacity(ncpus);
    let (mut lo, mut hi) = (0, 0);
    for cpu in 0..ncpus {
        let cap = read_capacity(cpu);
        if cap <= 0 {
            return None;
        }
        if cpu == 0 || cap < lo {
            lo = cap;
        }
        if cap > hi {
            hi = cap;
        }
        capacity.push(cap);
    }
    let (mut prime, mut big, mut thp) = (CpuSet::new(), CpuSet::new(), CpuSet::new());
    for (cpu, &cap) in capacity.iter().enumerate() {
        if cap == hi {
            prime.set(cpu);
        }
        if cap > lo {
            big.set(cpu);
        }
        if cpu <= THP_MAX_CPU {
            thp.set(cpu);
        }
    }
    (big.count() > prime.count()).then_some((prime, big, thp))
}

fn tids(path: &str) -> Option<Vec<libc::pid_t>> {
    let text = fs::read_to_string(path).ok()?;
    // fscanf("%d") stops at the first word that is not a number
    Some(text.split_whitespace().map_while(|w| w.parse::<libc::pid_t>().ok()).collect())
}

fn sched_policy(tid: libc::pid_t) -> i32 {
    // SAFETY: sched_getscheduler has no memory preconditions.
    unsafe { libc::sched_getscheduler(tid) }
}

struct TouchDaemon {
    main_tid: libc::pid_t,
    timer_tid: libc::pid_t,
    next_full_scan: Option<Instant>,
}

impl TouchDaemon {
    fn tune(&mut self, thp: &CpuSet) {
        if self.main_tid > 0 && self.timer_tid > 0 {
            if let Some(cur) = CpuSet::get_affinity(self.main_tid) {
                if cur.count() > 2 && sched_policy(self.timer_tid) == libc::SCHED_FIFO {
                    return;
                }
            }
        }
        let now = Instant::now();
        if self.next_full_scan.is_some_and(|t| now < t) {
            return;
        }
        let Some(tasks) = tids(ROOT_CPUSET_TASKS) else { return };
        let mut tuned = 0;
        let (mut found_main, mut found_timer) = (-1, -1);
        for tid in tasks {
            let Ok(comm) = fs::read_to_string(format!("/proc/{tid}/comm")) else { continue };
            // fgets into char[32]: at most 31 bytes, cut at the first line break
            let comm: String = comm.chars().take(31).take_while(|c| *c != '\r' && *c != '\n').collect();
            if !comm.starts_with("touch-") {
                continue;
            }
            if let Some(cur) = CpuSet::get_affinity(tid) {
                if cur != *thp && thp.set_affinity(tid) {
                    tuned += 1;
                }
            }
            if comm == "touch-main-loop" {
                found_main = tid;
            } else if comm == "touch-timer-thr" {
                if sched_policy(tid) != libc::SCHED_FIFO {
                    let param = libc::sched_param { sched_priority: THP_FIFO_PRIORITY };
                    // SAFETY: param is a valid sched_param for the duration of the call.
                    if unsafe { libc::sched_setscheduler(tid, libc::SCHED_FIFO, &param) } == 0 {
                        tuned += 1;
                    }
                }
                if sched_policy(tid) == libc::SCHED_FIFO {
                    found_timer = tid;
                }
            }
        }
        if found_main > 0 {
            self.main_tid = found_main;
        }
        if found_timer > 0 {
            self.timer_tid = found_timer;
        }
        self.next_full_scan = if found_main > 0 && found_timer > 0 { None } else { Some(now + THP_RETRY_PERIOD) };
        if tuned > 0 {
            info!(
                "Tuned {tuned} Xiaomi THP threads onto cpu0-{THP_MAX_CPU} (main={}, timer={} FIFO {THP_FIFO_PRIORITY})",
                self.main_tid, self.timer_tid
            );
        }
    }
}

#[derive(Default)]
struct Thread {
    /// We set the wide mask, and no scan has seen the thread keep it yet
    just_widened: bool,
    /// Times in a row the thread was back on the prime core at the scan after a widening
    reverts: i32,
}

fn main() {
    logger::init(logger::Config::default().with_tag_on_device("onyx-gameaffinity").with_max_level(LevelFilter::Info));
    // A panic otherwise only reaches stderr, which init sends to /dev/null
    std::panic::set_hook(Box::new(|info| {
        let thread = std::thread::current();
        log::error!("thread '{}' {info}", thread.name().unwrap_or("<unnamed>"));
    }));
    let Some((prime, big, thp)) = read_topology() else {
        // Exiting would make init start the service again every 5 s, for nothing
        info!("No cores to widen the prime cores to, idling");
        loop {
            // SAFETY: pause has no preconditions.
            unsafe { libc::pause() };
        }
    };

    // Threads bound to the prime core only that we widened or tried to; dropped once the thread
    // is gone from the top-app cpuset
    let mut threads: HashMap<libc::pid_t, Thread> = HashMap::new();
    let mut seen: HashSet<libc::pid_t> = HashSet::with_capacity(256);
    let mut last_seen: HashSet<libc::pid_t> = HashSet::with_capacity(256);
    let mut touch = TouchDaemon { main_tid: -1, timer_tid: -1, next_full_scan: None };
    touch.tune(&thp);
    let mut idle_scans = 0;
    let mut screen_off = false;
    loop {
        if !is_screen_on() {
            screen_off = true;
            thread::sleep(SCREEN_OFF_SCAN_PERIOD);
            continue;
        }
        if screen_off {
            // Just turned on: scan now and at the fast period, threads may have been bound again
            screen_off = false;
            idle_scans = 0;
        } else {
            thread::sleep(if idle_scans >= IDLE_SCANS { IDLE_SCAN_PERIOD } else { SCAN_PERIOD });
        }
        touch.tune(&thp);
        let Some(tasks) = tids(TOP_APP_TASKS) else { continue };
        seen.clear();
        let mut new_threads = 0usize;
        let mut moved = 0;
        for tid in tasks {
            if !seen.insert(tid) {
                continue;
            }
            if !last_seen.contains(&tid) {
                new_threads += 1;
            }
            let Some(mask) = CpuSet::get_affinity(tid) else { continue };
            if !mask.on_only(&prime) {
                // It kept a wider mask for a whole scan: a later bind back is a new one
                threads.remove(&tid);
                continue;
            }
            let t = threads.entry(tid).or_default();
            if t.reverts >= MAX_REVERTS {
                continue;
            }
            // Back on the prime core before any scan saw it keep our mask: the app fights us
            if t.just_widened {
                t.reverts += 1;
            }
            t.just_widened = false;
            if t.reverts < MAX_REVERTS {
                if big.set_affinity(tid) {
                    t.just_widened = true;
                    moved += 1;
                } else {
                    // A thread that cannot be moved counts the same, so it is not tried forever
                    t.reverts += 1;
                }
            }
            if t.reverts >= MAX_REVERTS {
                info!("Thread {tid} keeps going back to the prime core, leaving it there");
            }
        }
        threads.retain(|tid, _| seen.contains(tid));
        if moved > 0 {
            info!("Moved {moved} threads from the prime core to all big cores");
            idle_scans = 0;
        } else if new_threads >= NEW_THREADS_FOR_FAST_SCAN {
            idle_scans = 0;
        } else if idle_scans < IDLE_SCANS {
            idle_scans += 1;
        }
        std::mem::swap(&mut seen, &mut last_seen);
    }
}
