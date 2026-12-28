use gtk::gio::{bus_get_sync, prelude::*, BusType, Cancellable, DBusCallFlags};
use gtk::glib::{Error, Variant};

const DISPLAY_VARS: [&str; 4] = ["DISPLAY", "WAYLAND_DISPLAY", "XAUTHORITY", "XDG_CURRENT_DESKTOP"];
const TIMEOUT_MS: i32 = 1000;

/// What this app knows about the screen and the session does not, as `NAME=value`.
fn missing(session: &[String], ours: impl Fn(&str) -> Option<String>) -> Vec<String> {
    DISPLAY_VARS
        .iter()
        .filter(|name| !session.iter().any(|entry| entry.split('=').next() == Some(**name)))
        .filter_map(|name| ours(name).filter(|value| !value.is_empty()).map(|value| format!("{}={}", name, value)))
        .collect()
}

/// Tells the user's session which screen is in use, for window managers that do not. Without it the
/// desktop portal cannot start, and GTK waits 25 seconds for it before the first window opens.
pub fn share_display() -> Result<(), Error> {
    let bus = bus_get_sync(BusType::Session, Cancellable::NONE)?;
    let call = |interface: &str, method: &str, parameters: Variant| {
        bus.call_sync(
            Some("org.freedesktop.systemd1"),
            "/org/freedesktop/systemd1",
            interface,
            method,
            Some(&parameters),
            None,
            DBusCallFlags::NO_AUTO_START,
            TIMEOUT_MS,
            Cancellable::NONE,
        )
    };
    let manager = "org.freedesktop.systemd1.Manager";
    let answer = call("org.freedesktop.DBus.Properties", "Get", (manager, "Environment").to_variant())?;
    let Some((session,)) = answer.get::<(Variant,)>() else {
        return Ok(());
    };
    let Some(session) = session.get::<Vec<String>>() else {
        return Ok(());
    };
    let vars = missing(&session, |name| std::env::var(name).ok());
    if !vars.is_empty() {
        call(manager, "SetEnvironment", (vars,).to_variant())?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_what_the_session_lacks_is_shared() {
        let ours = |name: &str| match name {
            "DISPLAY" => Some(":5".to_string()),
            "XAUTHORITY" => Some("/run/user/1000/auth".to_string()),
            "WAYLAND_DISPLAY" => Some(String::new()),
            _ => None,
        };
        let session = ["DISPLAY=:0".to_string(), "HOME=/home/u".to_string()];
        assert_eq!(missing(&session, ours), ["XAUTHORITY=/run/user/1000/auth"]);
        assert_eq!(missing(&[], ours), ["DISPLAY=:5", "XAUTHORITY=/run/user/1000/auth"]);
    }
}
