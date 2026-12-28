//! Turns fingers on a trackpad into a game's two sticks. A finger that lands on the left half moves,
//! one on the right half turns the camera. Distances are in points on the trackpad, y upwards.

use std::time::Duration;

/// How far a finger slides from where it landed to push the left stick all the way.
const MOVE_REACH: f64 = 55.0;
const MOVE_REST: f64 = 4.0;
/// How far a finger slides per second at the camera's full speed.
const CAMERA_SPEED: f64 = 420.0;
/// Quick swipes ask for more than full speed. The rest is paid out over this long at most, so the
/// camera never keeps turning well after the finger stopped.
const CAMERA_DEBT_S: f64 = 0.15;
const CAMERA_SMOOTHING_S: f64 = 0.03;
const CAMERA_REST: f64 = 0.02;
/// Games ignore a stick this close to its middle, so slow swipes start past it.
const GAME_DEAD_ZONE: f64 = 0.16;

#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct Sticks {
    pub left: (f64, f64),
    pub right: (f64, f64),
}

#[derive(Default)]
pub struct TouchSticks {
    moving: Option<Finger>,
    looking: Option<Finger>,
    left: (f64, f64),
    owed: (f64, f64),
}

struct Finger {
    id: usize,
    at: (f64, f64),
}

impl TouchSticks {
    pub fn down(&mut self, id: usize, at: (f64, f64), pad_width: f64) {
        let side = if at.0 < pad_width / 2.0 { &mut self.moving } else { &mut self.looking };
        side.get_or_insert(Finger { id, at });
    }

    pub fn slide(&mut self, id: usize, to: (f64, f64)) {
        if let Some(finger) = self.moving.as_mut().filter(|finger| finger.id == id) {
            let (x, y) = (to.0 - finger.at.0, to.1 - finger.at.1);
            let far = x.hypot(y);
            if far > MOVE_REACH {
                // The middle follows the finger, so turning around takes effect at once.
                let extra = 1.0 - MOVE_REACH / far;
                finger.at.0 += x * extra;
                finger.at.1 += y * extra;
            }
            let push = ((far - MOVE_REST) / (MOVE_REACH - MOVE_REST)).clamp(0.0, 1.0);
            self.left = if push > 0.0 { past_dead_zone((x / far, y / far), push) } else { (0.0, 0.0) };
        }
        if let Some(finger) = self.looking.as_mut().filter(|finger| finger.id == id) {
            self.owed.0 += to.0 - finger.at.0;
            self.owed.1 += to.1 - finger.at.1;
            finger.at = to;
            let most = CAMERA_SPEED * CAMERA_DEBT_S;
            let owed = self.owed.0.hypot(self.owed.1);
            if owed > most {
                self.owed.0 *= most / owed;
                self.owed.1 *= most / owed;
            }
        }
    }

    pub fn up(&mut self, id: usize) {
        if self.moving.as_ref().is_some_and(|finger| finger.id == id) {
            self.moving = None;
            self.left = (0.0, 0.0);
        }
        if self.looking.as_ref().is_some_and(|finger| finger.id == id) {
            self.looking = None;
        }
    }

    /// The sticks for the next moment, which lasts `time`.
    pub fn step(&mut self, time: Duration) -> Sticks {
        let owed = self.owed.0.hypot(self.owed.1);
        let speed = (owed / (CAMERA_SPEED * CAMERA_SMOOTHING_S)).min(1.0);
        if speed < CAMERA_REST {
            self.owed = (0.0, 0.0);
            return Sticks { left: self.left, right: (0.0, 0.0) };
        }
        let way = (self.owed.0 / owed, self.owed.1 / owed);
        let paid = (speed * CAMERA_SPEED * time.as_secs_f64()).min(owed);
        self.owed.0 -= way.0 * paid;
        self.owed.1 -= way.1 * paid;
        Sticks { left: self.left, right: past_dead_zone(way, speed) }
    }
}

fn past_dead_zone(way: (f64, f64), push: f64) -> (f64, f64) {
    let push = GAME_DEAD_ZONE + (1.0 - GAME_DEAD_ZONE) * push;
    (way.0 * push, way.1 * push)
}

#[cfg(test)]
mod tests {
    use super::*;

    const WIDTH: f64 = 400.0;
    const STEP: Duration = Duration::from_millis(8);

    #[test]
    fn the_left_half_moves_and_the_right_half_looks_at_the_same_time() {
        let mut touch = TouchSticks::default();
        touch.down(1, (100.0, 100.0), WIDTH);
        touch.down(2, (300.0, 100.0), WIDTH);
        touch.slide(1, (100.0, 180.0));
        touch.slide(2, (320.0, 100.0));
        let sticks = touch.step(STEP);
        assert!((sticks.left.1 - 1.0).abs() < 1e-9 && sticks.left.0.abs() < 1e-9);
        assert!(sticks.right.0 > 0.5 && sticks.right.1.abs() < 1e-9);
    }

    #[test]
    fn a_still_finger_keeps_moving_but_stops_the_camera() {
        let mut touch = TouchSticks::default();
        touch.down(1, (100.0, 100.0), WIDTH);
        touch.down(2, (300.0, 100.0), WIDTH);
        touch.slide(1, (130.0, 100.0));
        touch.slide(2, (310.0, 100.0));
        let held = (0..60).map(|_| touch.step(STEP)).last().unwrap_or_default();
        assert!(held.left.0 > 0.3);
        assert_eq!(held.right, (0.0, 0.0));
    }

    #[test]
    fn lifting_a_finger_lets_go_of_only_its_stick() {
        let mut touch = TouchSticks::default();
        touch.down(1, (100.0, 100.0), WIDTH);
        touch.down(2, (300.0, 100.0), WIDTH);
        touch.slide(1, (160.0, 100.0));
        touch.up(2);
        assert!(touch.step(STEP).left.0 > 0.9);
        touch.up(1);
        assert_eq!(touch.step(STEP), Sticks::default());
    }

    #[test]
    fn turning_around_takes_effect_at_once() {
        let mut touch = TouchSticks::default();
        touch.down(1, (50.0, 100.0), WIDTH);
        touch.slide(1, (190.0, 100.0));
        touch.slide(1, (110.0, 100.0));
        assert!(touch.step(STEP).left.0 < -0.3);
    }

    #[test]
    fn a_quick_swipe_never_turns_the_camera_for_long() {
        let mut touch = TouchSticks::default();
        touch.down(2, (210.0, 100.0), WIDTH);
        touch.slide(2, (390.0, 100.0));
        let turning = (0..200).filter(|_| touch.step(STEP).right.0 > 0.0).count();
        assert!(turning as f64 * 0.008 < 0.3, "{turning} steps");
    }

    #[test]
    fn a_finger_keeps_its_stick_when_it_crosses_the_middle() {
        let mut touch = TouchSticks::default();
        touch.down(1, (180.0, 100.0), WIDTH);
        touch.slide(1, (260.0, 100.0));
        let sticks = touch.step(STEP);
        assert!(sticks.left.0 > 0.9);
        assert_eq!(sticks.right, (0.0, 0.0));
    }
}
