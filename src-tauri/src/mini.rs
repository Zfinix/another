//! Shrinks a PS5's window to a small one that floats in a corner, above every other window.

use objc2::rc::Retained;
use objc2_app_kit::{NSWindow, NSWindowButton};
use objc2_foundation::{NSPoint, NSRect, NSSize};
use std::collections::HashMap;
use std::sync::{LazyLock, Mutex};
use tauri::{LogicalSize, WebviewWindow};

const SIZE: NSSize = NSSize { width: 480.0, height: 270.0 };
const MIN_SIZE: (f64, f64) = (320.0, 180.0);
const MARGIN: f64 = 16.0;

#[derive(Default)]
struct Frames {
    /// Where the full window goes back to, for windows that are small now.
    full: HashMap<String, NSRect>,
    /// Where each small window was last left.
    mini: HashMap<String, NSRect>,
}

static FRAMES: LazyLock<Mutex<Frames>> = LazyLock::new(Default::default);

pub fn is_mini(label: &str) -> bool {
    FRAMES.lock().is_ok_and(|frames| frames.full.contains_key(label))
}

pub fn forget(label: &str) {
    if let Ok(mut frames) = FRAMES.lock() {
        frames.full.remove(label);
        frames.mini.remove(label);
    }
}

pub fn set(window: &WebviewWindow, on: bool, full_min_size: (f64, f64)) -> tauri::Result<()> {
    if is_mini(window.label()) == on {
        return Ok(());
    }
    if on {
        window.set_min_size(Some(LogicalSize::new(MIN_SIZE.0, MIN_SIZE.1)))?;
    }
    window.set_always_on_top(on)?;
    window.set_visible_on_all_workspaces(on)?;
    let target = window.clone();
    window.run_on_main_thread(move || {
        let Ok(pointer) = target.ns_window() else {
            return;
        };
        if let Some(native) = unsafe { Retained::retain(pointer.cast::<NSWindow>()) } {
            resize(&native, target.label(), on);
        }
    })?;
    if !on {
        // Any sooner and the small window would grow before its place is remembered.
        window.set_min_size(Some(LogicalSize::new(full_min_size.0, full_min_size.1)))?;
    }
    Ok(())
}

fn resize(window: &NSWindow, label: &str, on: bool) {
    let Ok(mut frames) = FRAMES.lock() else {
        return;
    };
    let now = window.frame();
    let next = if on {
        frames.full.insert(label.into(), now);
        let screen = window.screen().map_or(now, |screen| screen.visibleFrame());
        Some(frames.mini.get(label).map_or_else(|| corner(screen), |last| inside(*last, screen)))
    } else {
        frames.mini.insert(label.into(), now);
        frames.full.remove(label)
    };
    // Moving the window reports back here through its events.
    drop(frames);
    for button in [NSWindowButton::CloseButton, NSWindowButton::MiniaturizeButton, NSWindowButton::ZoomButton] {
        if let Some(button) = window.standardWindowButton(button) {
            button.setHidden(on);
        }
    }
    if on {
        window.setContentAspectRatio(SIZE);
    } else {
        // Setting the steps is how AppKit lets go of a fixed shape.
        window.setContentResizeIncrements(NSSize::new(1.0, 1.0));
    }
    if let Some(next) = next {
        window.setFrame_display(next, true);
    }
}

fn corner(screen: NSRect) -> NSRect {
    let x = screen.origin.x + screen.size.width - SIZE.width - MARGIN;
    NSRect::new(NSPoint::new(x, screen.origin.y + MARGIN), SIZE)
}

fn inside(frame: NSRect, screen: NSRect) -> NSRect {
    let fit = |at: f64, length: f64, start: f64, room: f64| at.min(start + room - length).max(start);
    let x = fit(frame.origin.x, frame.size.width, screen.origin.x, screen.size.width);
    let y = fit(frame.origin.y, frame.size.height, screen.origin.y, screen.size.height);
    NSRect::new(NSPoint::new(x, y), frame.size)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn rect(x: f64, y: f64, width: f64, height: f64) -> NSRect {
        NSRect::new(NSPoint::new(x, y), NSSize::new(width, height))
    }

    #[test]
    fn the_small_window_starts_in_the_bottom_right() {
        assert_eq!(corner(rect(0.0, 80.0, 1512.0, 860.0)), rect(1016.0, 96.0, 480.0, 270.0));
    }

    #[test]
    fn a_small_window_left_on_another_screen_comes_back() {
        let screen = rect(0.0, 80.0, 1512.0, 860.0);
        assert_eq!(inside(rect(2400.0, -300.0, 480.0, 270.0), screen), rect(1032.0, 80.0, 480.0, 270.0));
        assert_eq!(inside(rect(40.0, 200.0, 480.0, 270.0), screen), rect(40.0, 200.0, 480.0, 270.0));
    }
}
