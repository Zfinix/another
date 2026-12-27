//! PS5 Remote Play. The protocol lives in `another-ps5`, a separate program built from `ps5/`; this
//! side keeps the paired consoles, opens the PlayStation sign-in and shows the helper's video in
//! the calling window's native layer.

use crate::native_video::{self, NativeVideo};
use crate::video::{self, FrameEvent, VideoCodec};
use anyhow::{anyhow, bail, Context, Result};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::HashMap;
use std::path::PathBuf;
use std::process::Stdio;
use std::sync::{Arc, LazyLock, Mutex};
use std::time::Duration;
use tauri::ipc::Channel;
use tauri::{AppHandle, Manager, WebviewUrl, WebviewWindow, WebviewWindowBuilder, WindowEvent};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::process::{Child, Command};
use tokio::sync::{mpsc, oneshot, Notify};

const HELPER: &str = "another-ps5";
const STORE_FILE: &str = "ps5.json";
const SIGN_IN_LABEL: &str = "ps5-sign-in";
const HELPER_TIMEOUT: Duration = Duration::from_secs(45);
const STOP_TIMEOUT: Duration = Duration::from_secs(3);
const BIT_RATE_KBPS: u32 = 20_000;

/// Streams by the label of the window that shows them, as the way to send each helper a command.
static STREAMS: LazyLock<Mutex<HashMap<String, mpsc::UnboundedSender<String>>>> = LazyLock::new(Default::default);

/// Views that follow the Mac's controller, by window label and the view's own number.
static WATCHERS: LazyLock<Mutex<HashMap<(String, u32), oneshot::Sender<()>>>> = LazyLock::new(Default::default);

#[derive(Clone, Serialize, Deserialize)]
struct PairedConsole {
    id: String,
    name: String,
    host: String,
    regist_key: String,
    morning: String,
}

#[derive(Default, Serialize, Deserialize)]
struct Store {
    account_id: Option<String>,
    #[serde(default)]
    consoles: Vec<PairedConsole>,
}

#[derive(Deserialize)]
struct FoundConsole {
    id: String,
    name: String,
    host: String,
    state: String,
    app: String,
}

#[derive(Serialize)]
pub struct Console {
    id: String,
    name: String,
    host: String,
    state: String,
    app: String,
    paired: bool,
}

#[derive(Serialize)]
pub struct Consoles {
    available: bool,
    signed_in: bool,
    consoles: Vec<Console>,
}

fn helper_path() -> Option<PathBuf> {
    let beside = std::env::current_exe().ok().and_then(|exe| Some(exe.parent()?.join(HELPER)));
    let built = cfg!(debug_assertions).then(|| PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../ps5/build").join(HELPER));
    [beside, built].into_iter().flatten().find(|path| path.is_file())
}

fn spawn_helper(command: &str) -> Result<Child> {
    let path = helper_path().ok_or_else(|| anyhow!("The PS5 helper is not installed"))?;
    Command::new(path)
        .arg(command)
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .kill_on_drop(true)
        .spawn()
        .context("Could not start the PS5 helper")
}

/// Runs one helper command. The request goes over stdin, so keys stay out of the process list.
async fn ask(command: &str, request: Value) -> Result<Value> {
    let mut child = spawn_helper(command)?;
    if let Some(mut stdin) = child.stdin.take() {
        stdin.write_all(format!("{}\n", request).as_bytes()).await?;
    }
    let output = tokio::time::timeout(HELPER_TIMEOUT, child.wait_with_output())
        .await
        .map_err(|_| anyhow!("The PS5 did not answer"))??;
    let log = String::from_utf8_lossy(&output.stderr);
    if !log.trim().is_empty() {
        eprintln!("[ps5] {}: {}", command, log.trim());
    }
    let answer: Value = serde_json::from_slice(&output.stdout).map_err(|_| anyhow!("The PS5 helper stopped unexpectedly"))?;
    match answer.get("error").and_then(Value::as_str) {
        Some(error) => bail!("{}", error),
        None => Ok(answer),
    }
}

fn text(value: &Value, key: &str) -> Result<String> {
    value[key].as_str().map(str::to_string).ok_or_else(|| anyhow!("The PS5 helper sent no {}", key))
}

fn store_path(app: &AppHandle) -> Result<PathBuf> {
    Ok(app.path().app_data_dir()?.join(STORE_FILE))
}

fn read_store(app: &AppHandle) -> Store {
    store_path(app)
        .ok()
        .and_then(|path| std::fs::read(path).ok())
        .and_then(|bytes| serde_json::from_slice(&bytes).ok())
        .unwrap_or_default()
}

/// The pairing keys can start and wake the console, so only this user may read the file.
fn write_store(app: &AppHandle, store: &Store) -> Result<()> {
    use std::io::Write;
    let path = store_path(app)?;
    if let Some(dir) = path.parent() {
        std::fs::create_dir_all(dir)?;
    }
    let partial = path.with_extension("json.part");
    let _ = std::fs::remove_file(&partial);
    let mut options = std::fs::OpenOptions::new();
    options.write(true).create_new(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
    }
    options.open(&partial)?.write_all(&serde_json::to_vec_pretty(store)?)?;
    std::fs::rename(partial, path)?;
    Ok(())
}

/// Paired consoles first, then new ones, with what the network says about each right now.
fn merge(paired: &[PairedConsole], mut found: Vec<FoundConsole>) -> Vec<Console> {
    let mut consoles: Vec<Console> = paired
        .iter()
        .map(|known| {
            let live = found.iter().position(|f| f.id == known.id).map(|i| found.remove(i));
            Console {
                id: known.id.clone(),
                name: live.as_ref().map_or(&known.name, |f| &f.name).clone(),
                host: live.as_ref().map_or(&known.host, |f| &f.host).clone(),
                state: live.as_ref().map_or("offline", |f| &f.state).to_string(),
                app: live.map(|f| f.app).unwrap_or_default(),
                paired: true,
            }
        })
        .collect();
    found.sort_by(|a, b| a.id.cmp(&b.id));
    consoles.extend(found.into_iter().map(|f| Console {
        id: f.id,
        name: f.name,
        host: f.host,
        state: f.state,
        app: f.app,
        paired: false,
    }));
    consoles
}

async fn discover() -> Result<Vec<FoundConsole>> {
    Ok(serde_json::from_value(ask("discover", json!({})).await?)?)
}

#[tauri::command]
pub async fn ps5_consoles(app: AppHandle) -> Result<Consoles, String> {
    if helper_path().is_none() {
        return Ok(Consoles { available: false, signed_in: false, consoles: Vec::new() });
    }
    let found = discover().await.map_err(|e| e.to_string())?;
    let store = read_store(&app);
    Ok(Consoles {
        available: true,
        signed_in: store.account_id.is_some(),
        consoles: merge(&store.consoles, found),
    })
}

async fn finish_sign_in(app: &AppHandle, link: &str) -> Result<()> {
    let account = ask("account", json!({ "link": link })).await?;
    let mut store = read_store(app);
    store.account_id = Some(text(&account, "account_id")?);
    write_store(app, &store)
}

/// Shows PlayStation's own sign-in page and waits for it to finish. The password only ever goes to
/// Sony; the page's last redirect carries a one-time code that is traded for the account's ID.
#[tauri::command]
pub async fn ps5_sign_in(app: AppHandle) -> Result<(), String> {
    if let Some(open) = app.get_webview_window(SIGN_IN_LABEL) {
        let _ = open.destroy();
    }
    let login = ask("login-url", json!({})).await.map_err(|e| e.to_string())?;
    let url = text(&login, "url").map_err(|e| e.to_string())?.parse().map_err(|_| "Could not open the sign-in page")?;
    let redirect = text(&login, "redirect").map_err(|e| e.to_string())?;

    let (tx, mut rx) = mpsc::unbounded_channel::<Option<String>>();
    let found = tx.clone();
    let window = WebviewWindowBuilder::new(&app, SIGN_IN_LABEL, WebviewUrl::External(url))
        .title("Sign in to PlayStation")
        .inner_size(480.0, 720.0)
        .center()
        .incognito(true)
        .on_navigation(move |url| {
            let done = url.as_str().starts_with(&redirect);
            if done {
                let _ = found.send(Some(url.to_string()));
            }
            !done
        })
        .build()
        .map_err(|e| e.to_string())?;
    window.on_window_event(move |event| {
        if matches!(event, WindowEvent::Destroyed) {
            let _ = tx.send(None);
        }
    });
    let link = rx.recv().await.flatten();
    let _ = window.destroy();
    match link {
        Some(link) => finish_sign_in(&app, &link).await.map_err(|e| e.to_string()),
        None => Err("Cancelled".into()),
    }
}

/// The sign-in page for the default browser, for when the built-in window does not work.
#[tauri::command]
pub async fn ps5_sign_in_url() -> Result<String, String> {
    let login = ask("login-url", json!({})).await.map_err(|e| e.to_string())?;
    text(&login, "url").map_err(|e| e.to_string())
}

/// Finishes a browser sign-in with the address of the page it ended on.
#[tauri::command]
pub async fn ps5_finish_sign_in(app: AppHandle, link: String) -> Result<(), String> {
    finish_sign_in(&app, link.trim()).await.map_err(|e| e.to_string())
}

#[tauri::command]
pub async fn ps5_pair(app: AppHandle, id: String, host: String, pin: String) -> Result<(), String> {
    let account = read_store(&app).account_id.ok_or("Sign in to PlayStation first")?;
    let pair = async {
        let paired = ask("pair", json!({ "host": host, "account_id": account, "pin": pin })).await?;
        let console = PairedConsole {
            id: id.clone(),
            name: text(&paired, "name")?,
            host,
            regist_key: text(&paired, "regist_key")?,
            morning: text(&paired, "morning")?,
        };
        let mut store = read_store(&app);
        store.consoles.retain(|c| c.id != id);
        store.consoles.push(console);
        write_store(&app, &store)
    };
    pair.await.map_err(|e: anyhow::Error| e.to_string())
}

#[tauri::command]
pub async fn ps5_forget(app: AppHandle, id: String) -> Result<(), String> {
    let mut store = read_store(&app);
    store.consoles.retain(|c| c.id != id);
    write_store(&app, &store).map_err(|e| e.to_string())
}

/// Starts the stream in the calling window. Video goes to the window's native layer; what the
/// helper reports (waking, connected, controller, quit) goes to `on_event`.
#[tauri::command]
pub async fn ps5_connect(
    window: WebviewWindow,
    id: String,
    on_frame: Channel<FrameEvent>,
    on_event: Channel<Value>,
) -> Result<(), String> {
    let label = window.label().to_string();
    end(&label);
    let app = window.app_handle().clone();
    let mut console = read_store(&app).consoles.into_iter().find(|c| c.id == id).ok_or("Pair this PS5 first")?;
    if let Some(live) = discover().await.ok().and_then(|found| found.into_iter().find(|f| f.id == id)) {
        console.host = live.host;
    }
    start(window, label, console, on_frame, on_event).await.map_err(|e| e.to_string())
}

async fn start(
    window: WebviewWindow,
    label: String,
    console: PairedConsole,
    on_frame: Channel<FrameEvent>,
    on_event: Channel<Value>,
) -> Result<()> {
    #[cfg(target_os = "macos")]
    window.run_on_main_thread(crate::controller_buttons::claim)?;
    let native = NativeVideo::attach(window, on_frame.clone(), true)?;
    let mut child = spawn_helper("stream")?;
    let (Some(mut stdin), Some(stdout), Some(stderr)) = (child.stdin.take(), child.stdout.take(), child.stderr.take()) else {
        bail!("Could not talk to the PS5 helper");
    };
    let request = json!({
        "host": console.host,
        "regist_key": console.regist_key,
        "morning": console.morning,
        "codec": "h265",
        "bitrate": BIT_RATE_KBPS,
    });
    stdin.write_all(format!("{}\n", request).as_bytes()).await?;

    let (commands, mut queue) = mpsc::unbounded_channel::<String>();
    if let Ok(mut streams) = STREAMS.lock() {
        streams.insert(label.clone(), commands);
    }

    let shutdown = Arc::new(Notify::new());
    let stream = Box::new(tokio::io::join(stdout, tokio::io::sink()));
    tokio::spawn(video::stream_video(label, stream, on_frame, None, Some(native), shutdown.clone(), VideoCodec::H265));

    tokio::spawn(async move {
        let mut lines = BufReader::new(stderr).lines();
        while let Ok(Some(line)) = lines.next_line().await {
            match serde_json::from_str::<Value>(&line) {
                Ok(event) if event.is_object() => {
                    let _ = on_event.send(event);
                }
                _ => eprintln!("[ps5] {}", line),
            }
        }
    });

    tokio::spawn(async move {
        loop {
            tokio::select! {
                command = queue.recv() => {
                    let Some(command) = command else { break };
                    if stdin.write_all(format!("{}\n", command).as_bytes()).await.is_err() {
                        break;
                    }
                }
                _ = child.wait() => break,
            }
        }
        let _ = stdin.write_all(b"stop\n").await;
        drop(stdin);
        if tokio::time::timeout(STOP_TIMEOUT, child.wait()).await.is_err() {
            let _ = child.kill().await;
        }
        shutdown.notify_one();
    });
    Ok(())
}

/// Reports the controller connected to this Mac and what is pressed on it, until the view stops watching.
#[tauri::command]
pub fn ps5_watch_controller(window: WebviewWindow, watch: u32, on_event: Channel<Value>) {
    let (stop, mut stopped) = oneshot::channel();
    if let Ok(mut watchers) = WATCHERS.lock() {
        watchers.insert((window.label().to_string(), watch), stop);
    }
    tauri::async_runtime::spawn(async move {
        let Ok(mut child) = spawn_helper("controller") else {
            return;
        };
        let Some(stderr) = child.stderr.take() else {
            return;
        };
        let mut lines = BufReader::new(stderr).lines();
        loop {
            tokio::select! {
                line = lines.next_line() => {
                    let Ok(Some(line)) = line else { break };
                    if let Ok(event) = serde_json::from_str::<Value>(&line) {
                        let _ = on_event.send(event);
                    }
                }
                _ = &mut stopped => break,
            }
        }
    });
}

#[tauri::command]
pub fn ps5_unwatch_controller(window: WebviewWindow, watch: u32) {
    if let Ok(mut watchers) = WATCHERS.lock() {
        watchers.remove(&(window.label().to_string(), watch));
    }
}

/// Stops every controller view of a window that closed or reloaded.
pub fn unwatch(label: &str) {
    if let Ok(mut watchers) = WATCHERS.lock() {
        watchers.retain(|(window, _), _| window != label);
    }
}

/// Ends the window's stream. Dropping the sender makes its task stop the helper.
pub fn end(label: &str) {
    if let Ok(mut streams) = STREAMS.lock() {
        streams.remove(label);
    }
}

fn send(label: &str, command: String) {
    if let Ok(streams) = STREAMS.lock() {
        if let Some(stream) = streams.get(label) {
            let _ = stream.send(command);
        }
    }
}

/// Asks for a whole new picture after one that could not be decoded.
#[cfg(target_os = "macos")]
pub fn refresh(label: &str) {
    send(label, "refresh".into());
}

/// The controls held on the keyboard: chiaki's button bits, then the sticks' directions.
#[tauri::command]
pub fn ps5_keys(window: WebviewWindow, keys: u32) {
    send(window.label(), format!("keys {}", keys));
}

#[tauri::command]
pub fn ps5_mute(window: WebviewWindow, muted: bool) {
    send(window.label(), format!("mute {}", u8::from(muted)));
}

/// Sends the controller's microphone, or this Mac's, to the PS5.
#[tauri::command]
pub fn ps5_mic(window: WebviewWindow, on: bool) {
    send(window.label(), format!("mic {}", u8::from(on)));
}

/// Keeps the controller and keyboard away from the game while their buttons are being changed.
#[tauri::command]
pub fn ps5_pause_input(window: WebviewWindow, paused: bool) {
    send(window.label(), format!("pause {}", u8::from(paused)));
}

#[tauri::command]
pub fn ps5_can_smooth() -> bool {
    native_video::can_smooth()
}

#[tauri::command]
pub fn ps5_smooth(window: WebviewWindow, on: bool) {
    native_video::set_smooth(window.label(), on);
}

#[tauri::command]
pub fn ps5_login_pin(window: WebviewWindow, pin: String) -> Result<(), String> {
    if pin.is_empty() || !pin.chars().all(|c| c.is_ascii_digit()) {
        return Err("The passcode is digits only".into());
    }
    send(window.label(), format!("pin {}", pin));
    Ok(())
}

#[tauri::command]
pub fn ps5_sleep(window: WebviewWindow) {
    send(window.label(), "sleep".into());
}

/// Only the focused window's console hears the controller.
pub fn focus(label: &str, focused: bool) {
    send(label, format!("focus {}", u8::from(focused)));
}

#[tauri::command]
pub fn ps5_disconnect(window: WebviewWindow) {
    end(window.label());
    native_video::detach(window.label());
}

#[cfg(test)]
mod tests {
    use super::*;

    fn paired(id: &str) -> PairedConsole {
        PairedConsole {
            id: id.into(),
            name: "Living room".into(),
            host: "192.168.1.2".into(),
            regist_key: "a".into(),
            morning: "b".into(),
        }
    }

    fn found(id: &str, host: &str) -> FoundConsole {
        FoundConsole {
            id: id.into(),
            name: "PS5".into(),
            host: host.into(),
            state: "ready".into(),
            app: String::new(),
        }
    }

    #[test]
    fn a_paired_console_follows_its_new_address() {
        let consoles = merge(&[paired("A")], vec![found("A", "192.168.1.9")]);
        assert_eq!(consoles.len(), 1);
        assert_eq!(consoles[0].host, "192.168.1.9");
        assert_eq!(consoles[0].state, "ready");
        assert!(consoles[0].paired);
    }

    #[test]
    fn missing_consoles_stay_listed_and_new_ones_follow() {
        let consoles = merge(&[paired("A")], vec![found("C", "192.168.1.4"), found("B", "192.168.1.3")]);
        let listed: Vec<_> = consoles.iter().map(|c| (c.id.as_str(), c.state.as_str(), c.paired)).collect();
        assert_eq!(listed, [("A", "offline", true), ("B", "ready", false), ("C", "ready", false)]);
    }
}
