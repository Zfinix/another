//! Shrinks a PS5's window to a small one that stays above the others, on Windows and Linux.

use std::collections::HashMap;
use std::sync::{LazyLock, Mutex};
use tauri::{LogicalSize, PhysicalPosition, PhysicalSize, WebviewWindow};

const SIZE: (f64, f64) = (480.0, 270.0);
const MIN_SIZE: (f64, f64) = (320.0, 180.0);
const MARGIN: f64 = 16.0;

type Place = (PhysicalPosition<i32>, PhysicalSize<u32>);

#[derive(Default)]
struct Places {
    /// Where the full window goes back to, for windows that are small now.
    full: HashMap<String, Place>,
    /// Where each small window was last left.
    mini: HashMap<String, Place>,
}

static PLACES: LazyLock<Mutex<Places>> = LazyLock::new(Default::default);

pub fn is_mini(label: &str) -> bool {
    PLACES.lock().is_ok_and(|places| places.full.contains_key(label))
}

pub fn forget(label: &str) {
    if let Ok(mut places) = PLACES.lock() {
        places.full.remove(label);
        places.mini.remove(label);
    }
}

pub fn set(window: &WebviewWindow, on: bool, full_min_size: (f64, f64)) -> tauri::Result<()> {
    let label = window.label();
    if is_mini(label) == on {
        return Ok(());
    }
    let now = (window.outer_position().unwrap_or_default(), window.inner_size()?);
    let next = if on {
        let corner = corner(window)?;
        let Ok(mut places) = PLACES.lock() else {
            return Ok(());
        };
        places.full.insert(label.into(), now);
        Some(places.mini.get(label).copied().unwrap_or(corner))
    } else {
        let Ok(mut places) = PLACES.lock() else {
            return Ok(());
        };
        places.mini.insert(label.into(), now);
        places.full.remove(label)
    };
    let min_size = if on { MIN_SIZE } else { full_min_size };
    window.set_decorations(!on)?;
    window.set_always_on_top(on)?;
    window.set_min_size(Some(LogicalSize::new(min_size.0, min_size.1)))?;
    if let Some((position, size)) = next {
        window.set_size(size)?;
        window.set_position(position)?;
    }
    Ok(())
}

/// The bottom right of the screen the window is on.
fn corner(window: &WebviewWindow) -> tauri::Result<Place> {
    let scale = window.scale_factor()?;
    let size = LogicalSize::new(SIZE.0, SIZE.1).to_physical::<u32>(scale);
    let Some(monitor) = window.current_monitor()? else {
        return Ok((window.outer_position().unwrap_or_default(), size));
    };
    let area = monitor.work_area();
    let margin = (MARGIN * scale) as i32;
    let x = area.position.x + area.size.width as i32 - size.width as i32 - margin;
    let y = area.position.y + area.size.height as i32 - size.height as i32 - margin;
    Ok((PhysicalPosition::new(x, y), size))
}
