// SPDX-FileCopyrightText: 2026 Fakhri Adi Saputra
// SPDX-License-Identifier: Apache-2.0

//! onyx-thermalbreak in Rust: a port of `thermalbreak/main.cpp`, same tiers, nodes and timing.
//!
//! mi_thermald reads "boost:1 time:<ms> cpuN:<kHz>..." from thermal_message/boost and lifts its
//! limit on the cluster of each CPU named, until the time runs out or "boost:0". This is how stock
//! lifts the normal thermal profile's limits while scrolling and launching
//! (odm/etc/thermalbreakboostconfig.xml). The daemon boosts while the touchscreen is touched and
//! while the power HAL reports a launch, by tiers of the skin (or board) temperature.

use std::fs;
use std::io::Write;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::sync::{Arc, Mutex, OnceLock};
use std::thread;
use std::time::{Duration, Instant};

use log::{error, info, warn, LevelFilter};
use rustutils::android::system_properties::PropertyWatcher;

// The power HAL sets this to 1 while the LAUNCH mode or an INTERACTION boost is on.
const LAUNCH_PROP: &str = "vendor.powerhal.onyx.interaction";
const BOOST_NODE: &str = "/sys/devices/virtual/thermal/thermal_message/boost";
const BOARD_TEMP_NODE: &str = "/sys/devices/virtual/thermal/thermal_message/board_sensor_temp";
// The back of the phone, where it is held
const THERMAL_DIR: &str = "/sys/devices/virtual/thermal";
const SKIN_ZONE_TYPE: &str = "quiet_therm";
// The thermal scenario ZeroEngine picks: 0 normal, 50 per-normal, 18..20 game
const SCENARIO_NODE: &str = "/sys/devices/virtual/thermal/thermal_message/sconfig";
const GOLD_MAX_NODE: &str = "/sys/devices/system/cpu/cpufreq/policy2/scaling_max_freq";

struct Tier {
    below_milli_c: i32,
    /// The cpu2 target in limits
    gold_khz: i32,
    limits: &'static str,
}

const fn tier(below_milli_c: i32, gold_khz: i32, limits: &'static str) -> Tier {
    Tier { below_milli_c, gold_khz, limits }
}

// Normal profile (everyday apps, and games on Balanced or Battery), by the back of the phone
const NORMAL_TIERS: &[Tier] = &[
    tier(36500, 2803200, "cpu2:2803200 cpu5:2707200 cpu7:2841600"),
    tier(38500, 2611200, "cpu2:2611200 cpu5:2611200 cpu7:2745600"),
    tier(40000, 2438400, "cpu2:2438400 cpu5:2438400 cpu7:2515200"),
    tier(41500, 2208000, "cpu2:2208000 cpu5:2208000 cpu7:2400000"),
];
// App launches in the normal profile keep full burst headroom up to 40.5 C skin, as stock does
const NORMAL_LAUNCH_TIERS: &[Tier] = &[
    tier(40500, 2803200, "cpu2:2803200 cpu5:2707200 cpu7:2841600"),
    tier(41500, 2438400, "cpu2:2438400 cpu5:2438400 cpu7:2515200"),
];
// Normal but not Normal: relaxed skin ceiling (40 C)
const NORMAL_PLUS_TIERS: &[Tier] = &[tier(40000, 2803200, "cpu2:2803200 cpu5:2611200 cpu7:2841600")];
// A touch that goes on longer than this (scrolling a feed) is no longer boosted in the normal
// profile
const TOUCH_BURST: Duration = Duration::from_millis(1800);
const TOUCH_BURST_PLUS: Duration = Duration::from_millis(2500);
// Balanced game profile (sconfig 19 / mgame)
const BALANCED_GAME_TIERS: &[Tier] = &[
    tier(38500, 2611200, "cpu2:2611200 cpu5:2515200 cpu7:2745600"),
    tier(40500, 2438400, "cpu2:2438400 cpu5:2438400 cpu7:2515200"),
    tier(42000, 2208000, "cpu2:2208000 cpu5:2208000 cpu7:2284800"),
];
// The game profile (Performance: sconfig 18 / tgame), by the board temperature. Heavy Game
// (sconfig 20) is left to mi_thermald, which keeps CPU and GPU free up to 48 C.
const GAME_TIERS: &[Tier] = &[
    tier(39000, 3014400, "cpu2:3014400 cpu5:2803200 cpu7:3206400"),
    tier(41000, 2803200, "cpu2:2803200 cpu5:2611200 cpu7:2956800"),
    tier(43000, 2611200, "cpu2:2611200 cpu5:2515200 cpu7:2745600"),
    tier(45000, 2438400, "cpu2:2438400 cpu5:2438400 cpu7:2630400"),
];
// Ultra Performance (Bypass Everything): unconstrained hardware max clocks
const BYPASS_TIERS: &[Tier] = &[tier(100000, 3014400, "cpu2:3014400 cpu5:2803200 cpu7:3206400")];

// The boost is renewed every second while it is wanted, so it ends by itself within a few seconds
// if this daemon dies
const BOOST_TIME_MS: i32 = 3000;
const RENEW_INTERVAL: Duration = Duration::from_secs(1);
const SCENARIO_CACHE_TTL: Duration = Duration::from_millis(1500);
// The end of LAUNCH is waited for in short steps
const PROPERTY_POLL: Duration = Duration::from_millis(250);
// A touch keeps the boost for this long after its last event, which covers a fling
const TOUCH_HOLD: Duration = Duration::from_millis(500);
// While a finger moves, events are read in batches at this interval instead of one by one
const TOUCH_BATCH: Duration = Duration::from_millis(50);

#[derive(Default)]
struct State {
    touch: bool,
    launch: bool,
    boosting: bool,
    sustained: bool,
    boosted_gold_khz: i32,
    cached_scenario: String,
    scenario_read_time: Option<Instant>,
    touch_start: Option<Instant>,
    last_write: Option<Instant>,
}

#[derive(Default)]
struct Booster {
    state: Mutex<State>,
}

/// The scenarios where a touch that goes on past its burst is no longer boosted.
fn can_sustain(scenario: &str) -> bool {
    scenario == "0" || scenario == "50"
}

fn touch_burst(scenario: &str) -> Duration {
    if scenario == "50" {
        TOUCH_BURST_PLUS
    } else {
        TOUCH_BURST
    }
}

fn elapsed_since(t: Option<Instant>, now: Instant) -> Option<Duration> {
    t.map(|t| now.saturating_duration_since(t))
}

impl Booster {
    fn lock(&self) -> std::sync::MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn set_touch(&self, active: bool) {
        let mut s = self.lock();
        if s.touch == active {
            return;
        }
        s.touch = active;
        if active {
            s.scenario_read_time = None;
            s.touch_start = Some(Instant::now());
        }
        apply_locked(&mut s);
    }

    fn set_launch(&self, active: bool) {
        let mut s = self.lock();
        if s.launch == active {
            return;
        }
        s.launch = active;
        if active {
            s.scenario_read_time = None;
        }
        apply_locked(&mut s);
    }

    /// Renews the boost and picks the tier again, at most once per RENEW_INTERVAL, and right away
    /// when a touch has gone on past its burst.
    fn renew(&self) {
        let mut s = self.lock();
        if !s.touch && !s.launch {
            return;
        }
        let now = Instant::now();
        let need_renew = elapsed_since(s.last_write, now).is_none_or(|d| d >= RENEW_INTERVAL);
        // Only where a long touch actually ends the boost: in the game scenarios it never does
        let maybe_sustained = !s.sustained
            && s.touch
            && !s.launch
            && can_sustain(&s.cached_scenario)
            && elapsed_since(s.touch_start, now).is_some_and(|d| d >= touch_burst(&s.cached_scenario));
        if need_renew || maybe_sustained {
            apply_locked(&mut s);
        }
    }
}

fn sustained_locked(s: &State, scenario: &str, now: Instant) -> bool {
    if !s.touch || s.launch || !can_sustain(scenario) {
        return false;
    }
    elapsed_since(s.touch_start, now).is_some_and(|d| d >= touch_burst(scenario))
}

fn read_scenario_locked(s: &mut State, now: Instant) -> String {
    let stale = elapsed_since(s.scenario_read_time, now).is_none_or(|d| d >= SCENARIO_CACHE_TTL);
    if s.cached_scenario.is_empty() || stale {
        if let Ok(value) = fs::read_to_string(SCENARIO_NODE) {
            s.cached_scenario = value.trim().to_string();
            s.scenario_read_time = Some(now);
        }
    }
    s.cached_scenario.clone()
}

fn apply_locked(s: &mut State) {
    let now = Instant::now();
    let wanted = s.touch || s.launch;
    let scenario = if wanted { read_scenario_locked(s, now) } else { String::new() };
    s.sustained = sustained_locked(s, &scenario, now);
    let mut tier = if wanted { pick_tier(&scenario, s.launch, s.sustained) } else { None };
    // A boost sets the clusters to its targets, so it would lower limits that are higher. Only
    // start one where it lifts the gold cluster; if the temperature steps the tier down while a
    // boost is on, release it for one cycle so mi_thermald's real ceiling can be sampled again.
    if let Some(t) = tier {
        if (!s.boosting && current_gold_khz() >= t.gold_khz) || (s.boosting && t.gold_khz < s.boosted_gold_khz) {
            tier = None;
        }
    }
    if let Some(t) = tier {
        write(&format!("boost:1 time:{BOOST_TIME_MS} {}", t.limits));
        s.boosting = true;
        s.boosted_gold_khz = t.gold_khz;
    } else if s.boosting {
        write("boost:0");
        s.boosting = false;
        s.boosted_gold_khz = 0;
    }
    s.last_write = Some(now);
}

fn parse_int(text: &str) -> Option<i32> {
    text.trim().parse::<i32>().ok()
}

fn current_gold_khz() -> i32 {
    fs::read_to_string(GOLD_MAX_NODE).ok().and_then(|v| parse_int(&v)).unwrap_or(i32::MAX)
}

fn skin_temp_node() -> &'static str {
    static NODE: OnceLock<String> = OnceLock::new();
    NODE.get_or_init(|| {
        let mut result = String::new();
        if let Ok(dir) = fs::read_dir(THERMAL_DIR) {
            for entry in dir.flatten() {
                let name = entry.file_name();
                let Some(name) = name.to_str() else { continue };
                if !name.starts_with("thermal_zone") {
                    continue;
                }
                let zone = format!("{THERMAL_DIR}/{name}");
                if fs::read_to_string(format!("{zone}/type")).is_ok_and(|t| t.trim() == SKIN_ZONE_TYPE) {
                    result = format!("{zone}/temp");
                    break;
                }
            }
        }
        if result.is_empty() {
            error!("Cannot find the {SKIN_ZONE_TYPE} zone");
        }
        result
    })
}

fn pick_tier(scenario: &str, is_launch: bool, sustained_touch: bool) -> Option<&'static Tier> {
    let (tiers, temp_node): (&'static [Tier], &str) = match scenario {
        "" => return None,
        // Ultra Cool Battery: no boosts, to keep thermals strictly low
        "1" | "11" => return None,
        "0" => {
            if is_launch {
                (NORMAL_LAUNCH_TIERS, skin_temp_node())
            } else if sustained_touch {
                return None;
            } else {
                (NORMAL_TIERS, skin_temp_node())
            }
        }
        // Normal but not Normal (per-normal): relaxed skin ceiling and longer burst
        "50" => {
            if sustained_touch {
                return None;
            }
            (NORMAL_PLUS_TIERS, skin_temp_node())
        }
        "18" => (GAME_TIERS, BOARD_TEMP_NODE),
        "19" => (BALANCED_GAME_TIERS, BOARD_TEMP_NODE),
        // Heavy Game (yuanshen): mi_thermald already leaves CPU and GPU free up to 48 C
        "20" => return None,
        // Ultra Performance (Bypass Everything)
        "6" => (BYPASS_TIERS, BOARD_TEMP_NODE),
        _ => return None,
    };
    let milli_c = if temp_node.is_empty() {
        None
    } else {
        fs::read_to_string(temp_node).ok().and_then(|v| parse_int(&v))
    };
    let Some(milli_c) = milli_c else {
        error!("Cannot read the temperature from {temp_node}");
        return None;
    };
    tiers.iter().find(|t| milli_c < t.below_milli_c)
}

fn write(command: &str) {
    let result = fs::OpenOptions::new().write(true).truncate(true).open(BOOST_NODE).and_then(|mut f| f.write_all(command.as_bytes()));
    if let Err(e) = result {
        error!("Failed to write {BOOST_NODE}: {e}");
    }
}

// evdev, from linux/input.h and asm-generic/ioctl.h
const EV_ABS: u32 = 0x03;
const ABS_MT_POSITION_X: usize = 0x35;
const ABS_CNT: usize = 0x40;
const INPUT_PROP_DIRECT: usize = 0x01;
const INPUT_PROP_CNT: usize = 0x20;
const IOC_READ: u32 = 2;

const fn ioc(dir: u32, nr: u32, size: usize) -> u32 {
    (dir << 30) | ((size as u32) << 16) | ((b'E' as u32) << 8) | nr
}

fn test_bit(bit: usize, bits: &[u8]) -> bool {
    bits[bit / 8] & (1 << (bit % 8)) != 0
}

/// The touchscreen: the direct input device that reports multi-touch positions.
fn open_touchscreen() -> Option<OwnedFd> {
    let dir = match fs::read_dir("/dev/input") {
        Ok(d) => d,
        Err(e) => {
            error!("Failed to open /dev/input: {e}");
            return None;
        }
    };
    for entry in dir.flatten() {
        let name = entry.file_name();
        let Some(name) = name.to_str() else { continue };
        if !name.starts_with("event") {
            continue;
        }
        let path = format!("/dev/input/{name}\0");
        // SAFETY: path is NUL terminated and outlives the call.
        let raw = unsafe { libc::open(path.as_ptr().cast(), libc::O_RDONLY | libc::O_CLOEXEC | libc::O_NONBLOCK) };
        if raw < 0 {
            continue;
        }
        // SAFETY: raw is a file descriptor we just opened and own.
        let fd = unsafe { OwnedFd::from_raw_fd(raw) };
        let mut abs_bits = [0u8; ABS_CNT / 8];
        let mut prop_bits = [0u8; INPUT_PROP_CNT / 8];
        let mut dev_name = [0u8; 64];
        // SAFETY: each buffer is as large as the size encoded in its request and outlives the call.
        let ok = unsafe {
            libc::ioctl(fd.as_raw_fd(), ioc(IOC_READ, 0x20 + EV_ABS, abs_bits.len()) as _, abs_bits.as_mut_ptr()) >= 0
                && libc::ioctl(fd.as_raw_fd(), ioc(IOC_READ, 0x09, prop_bits.len()) as _, prop_bits.as_mut_ptr()) >= 0
        };
        if ok && test_bit(ABS_MT_POSITION_X, &abs_bits) && test_bit(INPUT_PROP_DIRECT, &prop_bits) {
            // SAFETY: dev_name holds 64 bytes and the request asks for at most 63.
            unsafe {
                libc::ioctl(fd.as_raw_fd(), ioc(IOC_READ, 0x06, dev_name.len() - 1) as _, dev_name.as_mut_ptr());
            }
            let end = dev_name.iter().position(|b| *b == 0).unwrap_or(dev_name.len());
            info!("Using touchscreen {} at /dev/input/{name}", String::from_utf8_lossy(&dev_name[..end]));
            return Some(fd);
        }
    }
    None
}

fn wait_for_touchscreen() -> OwnedFd {
    loop {
        if let Some(fd) = open_touchscreen() {
            return fd;
        }
        thread::sleep(Duration::from_secs(5));
    }
}

fn watch_touch(booster: Arc<Booster>) {
    let mut fd = wait_for_touchscreen();
    // 64 struct input_event of 24 bytes (arm64)
    let mut events = [0u8; 64 * 24];
    let mut last_event = Instant::now();
    let mut active = false;
    loop {
        let timeout_ms: i32 = if active {
            let left = TOUCH_HOLD.saturating_sub(last_event.elapsed());
            left.as_millis().min(1000) as i32
        } else {
            -1
        };
        let mut pfd = libc::pollfd { fd: fd.as_raw_fd(), events: libc::POLLIN, revents: 0 };
        let ret = loop {
            // SAFETY: pfd is one valid pollfd.
            let r = unsafe { libc::poll(&mut pfd, 1, timeout_ms) };
            if r < 0 && std::io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            break r;
        };
        if ret < 0 {
            error!("poll failed: {}", std::io::Error::last_os_error());
            thread::sleep(Duration::from_secs(1));
            continue;
        }

        if ret > 0 && (pfd.revents & (libc::POLLERR | libc::POLLHUP | libc::POLLNVAL)) != 0 {
            // The node is gone (the touch driver registered its input device again)
            warn!("Lost the touchscreen node, opening it again");
            if active {
                active = false;
                booster.set_touch(false);
            }
            drop(fd);
            fd = wait_for_touchscreen();
            continue;
        }

        if ret > 0 {
            let mut any = false;
            loop {
                // SAFETY: events is a writable buffer of the given length.
                let n = unsafe { libc::read(fd.as_raw_fd(), events.as_mut_ptr().cast(), events.len()) };
                if n > 0 {
                    any = true;
                    continue;
                }
                if n < 0 && std::io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                break;
            }
            if any {
                last_event = Instant::now();
                if !active {
                    active = true;
                    booster.set_touch(true);
                }
                booster.renew();
                thread::sleep(TOUCH_BATCH);
                continue;
            }
        }

        if active && last_event.elapsed() >= TOUCH_HOLD {
            active = false;
            booster.set_touch(false);
        } else {
            booster.renew();
        }
    }
}

/// WaitForProperty: true once `name` holds `value`, false when `timeout` ran out first.
fn wait_for_property(watcher: &mut PropertyWatcher, value: &str, timeout: Option<Duration>) -> bool {
    watcher.wait_for_value(value, timeout).is_ok()
}

fn main() {
    logger::init(logger::Config::default().with_tag_on_device("onyx-thermalbreak").with_max_level(LevelFilter::Info));
    // A panic otherwise only reaches stderr, which init sends to /dev/null
    std::panic::set_hook(Box::new(|info| {
        let thread = std::thread::current();
        log::error!("thread '{}' {info}", thread.name().unwrap_or("<unnamed>"));
    }));
    let booster = Arc::new(Booster::default());
    let touch = booster.clone();
    thread::Builder::new()
        .name("touch".into())
        .spawn(move || watch_touch(touch))
        .expect("cannot start the touch thread");

    let mut watcher = PropertyWatcher::new(LAUNCH_PROP).expect("bad property name");
    loop {
        if !wait_for_property(&mut watcher, "1", None) {
            // Only a failure ends an unbounded wait; do not spin on it
            thread::sleep(Duration::from_secs(1));
            continue;
        }
        booster.set_launch(true);
        while !wait_for_property(&mut watcher, "0", Some(PROPERTY_POLL)) {
            booster.renew();
        }
        booster.set_launch(false);
    }
}
