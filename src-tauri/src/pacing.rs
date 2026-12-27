//! Turns frames that arrive unevenly into frames shown at an even rate. Every frame carries its
//! time on the sender's clock; the pacer maps that clock onto this Mac's and adds just enough
//! delay that nearly every frame is ready by its turn. All times are in seconds.

use std::collections::VecDeque;

const FIT_SAMPLES: usize = 120;
const MIN_FIT_SAMPLES: usize = 10;
/// How many of the latest frames decide the delay.
const RECENT: usize = 60;
/// How much waiting it is worth to keep every frame on time. A delay that saves only a few frames
/// is not worth its lag.
const LATE_COST: f64 = 0.12;
/// Real seconds per second on the sender's clock. Games that miss 60 frames a second stretch it.
const MIN_RATE: f64 = 0.99;
const MAX_RATE: f64 = 4.0;
/// Within this of 60 frames a second, frames can line up with refreshes.
const STEADY: f64 = 0.01;
/// How quickly the schedule follows a stream that does not line up with refreshes.
const FOLLOW_SHARE: f64 = 0.1;
const MAX_WAIT: f64 = 0.018;
/// How far the schedule may be off, in refreshes, before it moves. It only moves by whole
/// refreshes, so the wide gap between the two keeps it from going back and forth.
const LATE: f64 = 0.25;
const EARLY: f64 = 1.1;
/// How long the schedule has to be too cautious before it gives a refresh back.
const CALM_FRAMES: u32 = 90;
/// How quickly frames settle halfway between two refreshes, where small errors change nothing.
const CENTER_SHARE: f64 = 0.02;
const JUMP: f64 = 0.25;
const MAX_QUEUE: usize = 12;
const USUAL_REFRESH: f64 = 1.0 / 120.0;

/// Predicts when each frame should be on screen from its time on the sender's clock.
#[derive(Default)]
struct Clock {
    samples: VecDeque<(f64, f64)>,
    rate: f64,
    anchor: Option<(f64, f64)>,
    calm: u32,
}

impl Clock {
    fn due(&self, pts: f64) -> Option<f64> {
        self.anchor.map(|(at, due)| due + (pts - at) * self.rate)
    }

    /// Learns from a frame that became ready. Returns whether the sender's clock jumped, which
    /// starts the schedule over.
    fn observe(&mut self, pts: f64, ready: f64, refresh: f64) -> bool {
        let jumped = self.due(pts).map_or(true, |due| (ready - due).abs() > JUMP);
        if jumped {
            *self = Self { rate: 1.0, anchor: Some((pts, ready)), ..Self::default() };
        }
        self.samples.push_back((pts, ready));
        if self.samples.len() > FIT_SAMPLES {
            self.samples.pop_front();
        }
        let due = self.due(pts).unwrap_or(ready);
        if self.samples.len() >= MIN_FIT_SAMPLES {
            self.rate = self.fit();
        }
        let need = self.need(pts, due);
        let step = if (self.rate - 1.0).abs() > STEADY {
            self.calm = 0;
            (need * FOLLOW_SHARE).min(ready + MAX_WAIT - due)
        } else {
            self.step(need / refresh) * refresh
        };
        self.anchor = Some((pts, due + step));
        jumped
    }

    /// How many refreshes to move a 60 fps schedule by.
    fn step(&mut self, need: f64) -> f64 {
        self.calm = if need < -EARLY { self.calm + 1 } else { 0 };
        if need > LATE {
            (need - LATE).ceil()
        } else if self.calm > CALM_FRAMES {
            self.calm = 0;
            need.ceil().min(-1.0)
        } else {
            0.0
        }
    }

    /// Moves the schedule towards the middle between two refreshes, given how long before a
    /// refresh a frame was due.
    fn center(&mut self, early: f64, refresh: f64) {
        if let Some((_, due)) = self.anchor.as_mut().filter(|_| early < refresh) {
            *due += (early - refresh / 2.0) * CENTER_SHARE;
        }
    }

    /// How much faster or slower the sender's clock runs, from a line through the recent frames.
    fn fit(&self) -> f64 {
        let count = self.samples.len() as f64;
        let (pts_sum, ready_sum) = self.samples.iter().fold((0.0, 0.0), |sum, s| (sum.0 + s.0, sum.1 + s.1));
        let (pts_mean, ready_mean) = (pts_sum / count, ready_sum / count);
        let (mut shared, mut spread) = (0.0, 0.0);
        for (pts, ready) in &self.samples {
            shared += (pts - pts_mean) * (ready - ready_mean);
            spread += (pts - pts_mean).powi(2);
        }
        if spread > 0.0 {
            (shared / spread).clamp(MIN_RATE, MAX_RATE)
        } else {
            1.0
        }
    }

    /// How far the schedule is behind (positive) or ahead of the best trade between lag and frames
    /// that miss their turn.
    fn need(&self, pts: f64, due: f64) -> f64 {
        let mut late: Vec<f64> = self
            .samples
            .iter()
            .rev()
            .take(RECENT)
            .map(|(at, ready)| ready - (due + (at - pts) * self.rate))
            .collect();
        late.sort_by(f64::total_cmp);
        let count = late.len() as f64;
        let cost = |(on_time, delay): (usize, &f64)| delay + LATE_COST * (count - on_time as f64 - 1.0) / count;
        late.iter().enumerate().min_by(|a, b| cost(*a).total_cmp(&cost(*b))).map_or(0.0, |(_, delay)| *delay)
    }
}

fn percentile(sorted: &[f64], share: f64) -> f64 {
    let last = sorted.len().saturating_sub(1);
    sorted.get((last as f64 * share).round() as usize).copied().unwrap_or(0.0)
}

#[derive(Debug, Default, PartialEq)]
pub struct PaceStats {
    pub frames: u32,
    /// How unevenly frames came in and went on screen, against the sender's own spacing. 95% of
    /// frames did better than this.
    pub arrive_jitter: f64,
    pub shown_jitter: f64,
    /// The average time a frame waited for its turn.
    pub wait: f64,
}

pub struct Pacer<T> {
    clock: Clock,
    queue: VecDeque<(f64, f64, T)>,
    last_arrival: Option<(f64, f64)>,
    last_shown: Option<(f64, f64)>,
    arrive_jitter: Vec<f64>,
    shown_jitter: Vec<f64>,
    waits: Vec<f64>,
    refresh: f64,
}

impl<T> Default for Pacer<T> {
    fn default() -> Self {
        Self {
            clock: Clock::default(),
            queue: VecDeque::new(),
            last_arrival: None,
            last_shown: None,
            arrive_jitter: Vec::new(),
            shown_jitter: Vec::new(),
            waits: Vec::new(),
            refresh: USUAL_REFRESH,
        }
    }
}

impl<T> Pacer<T> {
    /// Notes when a frame from the sender came in, for the stats.
    pub fn arrived(&mut self, pts: f64, at: f64) {
        if let Some((last_pts, last_at)) = self.last_arrival.replace((pts, at)) {
            self.arrive_jitter.push(((at - last_at) - (pts - last_pts)).abs());
        }
    }

    /// Fits the schedule to a frame that became ready.
    pub fn observe(&mut self, pts: f64, ready: f64) {
        if self.clock.observe(pts, ready, self.refresh) {
            self.queue.clear();
            self.last_shown = None;
        }
    }

    /// Forgets past delays, for when frames start needing more or less work before they are ready.
    pub fn refit(&mut self) {
        self.clock.samples.clear();
    }

    /// Whether the frame's turn has already gone to a later one.
    pub fn is_past(&self, pts: f64) -> bool {
        self.last_shown.is_some_and(|(shown, _)| pts <= shown)
    }

    pub fn push(&mut self, pts: f64, ready: f64, frame: T) {
        if self.is_past(pts) {
            return;
        }
        let at = self.queue.iter().rposition(|(other, _, _)| *other < pts).map_or(0, |i| i + 1);
        self.queue.insert(at, (pts, ready, frame));
        if self.queue.len() > MAX_QUEUE {
            self.queue.pop_front();
        }
    }

    /// The frame to put on screen now, or none when the current one should stay. `refresh` is how
    /// long the screen shows each picture.
    pub fn pick(&mut self, now: f64, refresh: f64) -> Option<T> {
        if refresh > 0.0 {
            self.refresh = refresh;
        }
        let mut picked = None;
        while self.queue.front().and_then(|(pts, _, _)| self.clock.due(*pts)).is_some_and(|due| due <= now) {
            picked = self.queue.pop_front();
        }
        let (pts, ready, frame) = picked?;
        if let Some(due) = self.clock.due(pts) {
            self.clock.center(now - due, self.refresh);
        }
        if let Some((last_pts, last_at)) = self.last_shown.replace((pts, now)) {
            self.shown_jitter.push(((now - last_at) - (pts - last_pts)).abs());
        }
        self.waits.push((now - ready).max(0.0));
        Some(frame)
    }

    /// The stats since the last call.
    pub fn take_stats(&mut self) -> PaceStats {
        let spread = |values: &mut Vec<f64>| {
            values.sort_by(f64::total_cmp);
            let spread = percentile(values, 0.95);
            values.clear();
            spread
        };
        let frames = self.waits.len();
        let wait = self.waits.drain(..).sum::<f64>() / frames.max(1) as f64;
        PaceStats {
            frames: frames as u32,
            arrive_jitter: spread(&mut self.arrive_jitter),
            shown_jitter: spread(&mut self.shown_jitter),
            wait,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const REFRESH: f64 = 1.0 / 120.0;
    const FRAME: f64 = 1.0 / 60.0;

    struct Run {
        shown: Vec<(u32, u32)>,
        arrive_jitter: f64,
        shown_jitter: f64,
        wait: f64,
    }

    impl Run {
        /// The share of frames that stayed on screen for a different time than they were made for.
        fn uneven(&self, refreshes: u32) -> f64 {
            let wrong = self.shown.windows(2).filter(|w| w[1].0 - w[0].0 != (w[1].1 - w[0].1) * refreshes).count();
            wrong as f64 / self.shown.len() as f64
        }
    }

    /// Plays 3600 frames through the pacer on a 120 Hz screen and reports all but the first 10 s.
    fn play(rate: f64, delay: impl Fn(u32, f64) -> Option<f64>) -> Run {
        let mut seed = 7u64;
        let mut random = || {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            (seed >> 11) as f64 / (1u64 << 53) as f64
        };
        let mut last = 0.0f64;
        let mut arrivals: VecDeque<(u32, f64)> = (0..3600u32)
            .filter_map(|i| delay(i, random()).map(|d| (i, 5.0 + f64::from(i) * FRAME * rate + d)))
            .map(|(i, at)| {
                last = last.max(at);
                (i, last)
            })
            .collect();
        let mut pacer = Pacer::default();
        let mut shown = Vec::new();
        for tick in 0..(7800.0 * rate.max(1.0)) as u32 {
            let now = 5.0 + f64::from(tick) * REFRESH;
            while arrivals.front().is_some_and(|(_, at)| *at <= now) {
                let Some((i, at)) = arrivals.pop_front() else { break };
                let pts = f64::from(i) * FRAME;
                pacer.arrived(pts, at);
                pacer.observe(pts, at);
                pacer.push(pts, at, i);
            }
            if tick == 1200 {
                pacer.take_stats();
            }
            if let Some(i) = pacer.pick(now, REFRESH) {
                if tick >= 1200 {
                    shown.push((tick, i));
                }
            }
        }
        let stats = pacer.take_stats();
        Run { shown, arrive_jitter: stats.arrive_jitter, shown_jitter: stats.shown_jitter, wait: stats.wait }
    }

    #[test]
    fn wifi_jitter_is_gone_from_the_screen() {
        let run = play(1.0, |_, random| Some(0.003 + random * 0.008));
        assert!(run.arrive_jitter > 0.004);
        assert!(run.uneven(2) < 0.06, "{} of frames uneven", run.uneven(2));
        assert!(run.shown_jitter < 0.002, "{}", run.shown_jitter);
        assert!(run.wait < 0.012, "{}", run.wait);
    }

    #[test]
    fn rough_wifi_leaves_only_rare_hitches() {
        for rate in [1.0, 1.001] {
            let run = play(rate, |_, random| Some(0.002 + (-(1.0 - random).ln() * 0.0045).min(0.022)));
            assert!(run.arrive_jitter > 0.01);
            assert!(run.uneven(2) < 0.05, "{} of frames uneven", run.uneven(2));
            assert!(run.wait < 0.024, "{}", run.wait);
        }
    }

    #[test]
    fn a_steady_stream_waits_less_than_two_refreshes() {
        let run = play(1.0, |_, _| Some(0.004));
        assert!(run.uneven(2) < 0.01, "{}", run.uneven(2));
        assert!(run.wait < 2.0 * REFRESH, "{}", run.wait);
    }

    #[test]
    fn a_console_clock_at_59_94_does_not_drift_away() {
        let run = play(1.001, |_, random| Some(0.003 + random * 0.004));
        assert!(run.uneven(2) < 0.06, "{}", run.uneven(2));
        assert!(run.wait < 0.014, "{}", run.wait);
    }

    #[test]
    fn a_game_below_60_fps_is_still_paced() {
        for fps in [56.0, 47.0, 30.0] {
            let run = play(60.0 / fps, |_, random| Some(0.002 + (-(1.0 - random).ln() * 0.0045).min(0.022)));
            let refreshes = 120.0 / fps;
            let uneven = run.shown.windows(2).filter(|w| (f64::from(w[1].0 - w[0].0) - refreshes).abs() > 1.5).count();
            assert!(uneven * 50 < run.shown.len(), "{uneven} of {} frames uneven at {fps} fps", run.shown.len());
            assert!(run.wait < 0.024, "{} at {fps} fps", run.wait);
        }
    }

    #[test]
    fn long_stalls_do_not_add_lasting_lag() {
        let run = play(1.0, |i, random| {
            let stall = 0.08 - f64::from(i % 31) * FRAME;
            Some(0.003 + random * 0.004 + stall.max(0.0))
        });
        assert!(run.wait < 0.02, "{}", run.wait);
    }

    #[test]
    fn a_burst_of_lost_frames_leaves_the_rest_on_time() {
        let run = play(1.0, |i, random| (i % 600 > 8).then_some(0.003 + random * 0.004));
        assert!(run.uneven(2) < 0.06, "{}", run.uneven(2));
    }

    #[test]
    fn a_restarted_sender_starts_the_schedule_over() {
        let mut pacer = Pacer::default();
        for i in 0..200 {
            let at = 10.0 + f64::from(i) * FRAME;
            pacer.observe(f64::from(i) * FRAME, at);
            pacer.push(f64::from(i) * FRAME, at, i);
            pacer.pick(at, REFRESH);
        }
        pacer.observe(0.0, 30.0);
        pacer.push(0.0, 30.0, 999);
        assert_eq!(pacer.pick(30.0, REFRESH), Some(999));
    }

    #[test]
    fn frames_made_between_others_go_in_their_place() {
        let mut pacer = Pacer::default();
        pacer.observe(0.0, 1.0);
        for (pts, frame) in [(0.0, 0), (0.2, 2), (0.1, 1)] {
            pacer.push(pts, 1.0, frame);
        }
        assert_eq!([1.0, 1.1, 1.2].map(|now| pacer.pick(now + 1e-6, REFRESH)), [Some(0), Some(1), Some(2)]);
        pacer.push(0.15, 1.0, 9);
        assert_eq!(pacer.pick(2.0, REFRESH), None);
    }
}
