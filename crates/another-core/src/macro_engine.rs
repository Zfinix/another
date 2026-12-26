use crate::control;
use crate::transport::ControlWriter;
use anyhow::Result;
use serde::{Deserialize, Serialize};
use std::sync::Arc;
use tokio::sync::Mutex;

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(tag = "type")]
pub enum MacroEvent {
    #[serde(rename = "touch")]
    Touch { action: String, x: f64, y: f64 },
    #[serde(rename = "text")]
    Text { text: String },
    #[serde(rename = "key")]
    Key {
        keycode: u32,
        action: String,
        #[serde(default)]
        meta: u32,
    },
    #[serde(rename = "copy")]
    Copy { cut: bool },
    #[serde(rename = "pinch")]
    Pinch { action: String, fingers: [(f64, f64); 2] },
    #[serde(rename = "scroll")]
    Scroll { x: f64, y: f64, dx: f64, dy: f64 },
    #[serde(rename = "button")]
    Button { button: String },
    #[serde(rename = "wait")]
    Wait { ms: u64 },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct TimedEvent {
    pub timestamp_ms: u64,
    pub event: MacroEvent,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct Macro {
    pub name: String,
    pub events: Vec<TimedEvent>,
}

pub struct MacroRecorder {
    name: String,
    start_time: std::time::Instant,
    events: Vec<TimedEvent>,
}

impl MacroRecorder {
    pub fn new(name: String) -> Self {
        Self {
            name,
            start_time: std::time::Instant::now(),
            events: Vec::new(),
        }
    }

    pub fn record(&mut self, event: MacroEvent) {
        let elapsed = self.start_time.elapsed().as_millis() as u64;
        self.events.push(TimedEvent {
            timestamp_ms: elapsed,
            event,
        });
    }

    pub fn finish(self) -> Macro {
        Macro {
            name: self.name,
            events: self.events,
        }
    }
}

pub async fn play_events(
    events: &[TimedEvent],
    socket: &Arc<Mutex<ControlWriter>>,
    screen_w: u32,
    screen_h: u32,
) -> Result<()> {
    let mut last_ts = 0u64;

    for ev in events {
        let delay = ev.timestamp_ms.saturating_sub(last_ts);
        if delay > 0 {
            tokio::time::sleep(tokio::time::Duration::from_millis(delay)).await;
        }
        last_ts = ev.timestamp_ms;

        match &ev.event {
            MacroEvent::Touch { action, x, y } => {
                let px = (*x * screen_w as f64) as u32;
                let py = (*y * screen_h as f64) as u32;
                control::inject_touch(
                    socket,
                    action,
                    px,
                    py,
                    screen_w as u16,
                    screen_h as u16,
                )
                .await?;
            }
            MacroEvent::Text { text } => {
                control::type_text(socket, text).await?;
            }
            MacroEvent::Key { keycode, action, meta } => {
                control::inject_keycode(socket, action, *keycode, 0, *meta).await?;
            }
            MacroEvent::Copy { cut } => {
                control::copy_selection(socket, *cut).await?;
            }
            MacroEvent::Pinch { action, fingers } => {
                let fingers = fingers.map(|(x, y)| {
                    ((x * screen_w as f64) as u32, (y * screen_h as f64) as u32)
                });
                control::inject_pinch(socket, action, fingers, screen_w as u16, screen_h as u16).await?;
            }
            MacroEvent::Scroll { x, y, dx, dy } => {
                let px = (*x * screen_w as f64) as u32;
                let py = (*y * screen_h as f64) as u32;
                let sx = (*dx * 120.0) as i16;
                let sy = (*dy * 120.0) as i16;
                control::inject_scroll(
                    socket,
                    px,
                    py,
                    screen_w as u16,
                    screen_h as u16,
                    sx,
                    sy,
                )
                .await?;
            }
            MacroEvent::Button { button } => {
                let kc = match button.as_str() {
                    "home" => control::KEYCODE_HOME,
                    "back" => control::KEYCODE_BACK,
                    "recents" => control::KEYCODE_APP_SWITCH,
                    "power" => control::KEYCODE_POWER,
                    "volume_up" => control::KEYCODE_VOLUME_UP,
                    "volume_down" => control::KEYCODE_VOLUME_DOWN,
                    _ => continue,
                };
                control::inject_keycode(socket, "down", kc, 0, 0).await?;
                control::inject_keycode(socket, "up", kc, 0, 0).await?;
            }
            MacroEvent::Wait { ms } => {
                tokio::time::sleep(tokio::time::Duration::from_millis(*ms)).await;
            }
        }
    }

    Ok(())
}

#[cfg(test)]
mod tests {
    use super::{Macro, MacroEvent};

    #[test]
    fn keys_saved_before_modifiers_still_load() {
        let saved = r#"{"name":"Old","events":[{"timestamp_ms":5,"event":{"type":"key","keycode":66,"action":"down"}}]}"#;
        let loaded: Macro = serde_json::from_str(saved).unwrap();
        assert!(matches!(loaded.events[0].event, MacroEvent::Key { keycode: 66, meta: 0, .. }));
    }

    #[test]
    fn loads_the_editing_events_the_app_records() {
        let saved = r#"[
            {"type":"key","keycode":29,"action":"down","meta":12288},
            {"type":"copy","cut":true},
            {"type":"pinch","action":"move","fingers":[[0.5,0.4],[0.5,0.6]]}
        ]"#;
        let events: Vec<MacroEvent> = serde_json::from_str(saved).unwrap();
        assert!(matches!(events[0], MacroEvent::Key { keycode: 29, meta: 12288, .. }));
        assert!(matches!(events[1], MacroEvent::Copy { cut: true }));
        assert!(matches!(events[2], MacroEvent::Pinch { fingers: [(0.5, 0.4), (0.5, 0.6)], .. }));
    }
}
