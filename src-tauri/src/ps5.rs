//! PS5 Remote Play. The protocol lives in `another-ps5`, a separate program built from `ps5/`; this
//! side keeps the paired consoles, opens the PlayStation sign-in and shows the helper's video, in
//! the calling window's native layer on a Mac and in its page elsewhere.

use crate::clipboard;
use crate::keychain;
use crate::commands::MIRROR_MIN_SIZE;
use crate::live_keys;
use crate::mini;
use crate::native_video::{self, NativeVideo};
use crate::stream_ws;
use crate::twitch::SignIn;
use crate::video::{self, FrameEvent, VideoCodec};
use anyhow::{anyhow, bail, Context, Result};
use base64::Engine;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::HashMap;
use std::path::PathBuf;
use std::process::Stdio;
use std::sync::{Arc, LazyLock, Mutex};
use std::time::Duration;
use tauri::ipc::Channel;
use tauri::{AppHandle, Emitter, Manager, WebviewUrl, WebviewWindow, WebviewWindowBuilder, WindowEvent};
use tauri_plugin_opener::OpenerExt;
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::process::{Child, Command};
use tokio::sync::{mpsc, oneshot, Notify};

const HELPER: &str = if cfg!(windows) { "another-ps5.exe" } else { "another-ps5" };
const STORE_FILE: &str = "ps5.json";
const SIGN_IN_LABEL: &str = "ps5-sign-in";
const SIGN_IN_END: &str = "https://remoteplay.dl.playstation.net/remoteplay/redirect";
const HELPER_TIMEOUT: Duration = Duration::from_secs(45);
/// Long enough to say goodbye to viewers and close a recording.
const STOP_TIMEOUT: Duration = Duration::from_secs(6);
const FIRST_PICTURE: Duration = Duration::from_secs(4);
/// How long the page may take to open the video once the helper runs.
const PAGE_TIMEOUT: Duration = Duration::from_secs(10);
const PICTURE_EVERY: Duration = Duration::from_secs(10);
const BIT_RATE_KBPS: u32 = 20_000;
/// Low enough for the upload of most homes.
const AWAY_BIT_RATE_KBPS: u32 = 8_000;
const ACCOUNT_SERVICE: &str = "Another PlayStation sign-in";
const ACCOUNT_NAME: &str = "playstation";

#[cfg(windows)]
const CREATE_NO_WINDOW: u32 = 0x08000000;

/// Streams by the label of the window that shows them, as the way to send each helper a command.
static STREAMS: LazyLock<Mutex<HashMap<String, mpsc::UnboundedSender<String>>>> = LazyLock::new(Default::default);

/// The last copied sign-in address that was used.
static TRIED_LINK: Mutex<String> = Mutex::new(String::new());

/// Cancels the sign-in that is waiting for approval when it is dropped.
static SIGNING_IN: LazyLock<Mutex<Option<oneshot::Sender<()>>>> = LazyLock::new(Default::default);

/// Views that follow this computer's controller, by window label and the view's own number.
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
    /// Whether the Keychain holds what is needed to reach consoles over the internet.
    #[serde(default)]
    away: bool,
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
    away: bool,
    consoles: Vec<Console>,
}

fn helper_path() -> Option<PathBuf> {
    let beside = std::env::current_exe().ok().and_then(|exe| Some(exe.parent()?.join(HELPER)));
    let built = cfg!(debug_assertions).then(|| PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../ps5/build").join(HELPER));
    [beside, built].into_iter().flatten().find(|path| path.is_file())
}

fn spawn_helper(command: &str) -> Result<Child> {
    let path = helper_path().ok_or_else(|| anyhow!("The PS5 helper is not installed"))?;
    let mut helper = Command::new(path);
    #[cfg(windows)]
    helper.creation_flags(CREATE_NO_WINDOW);
    helper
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

/// Asks the whole network, and these addresses directly for networks that drop the broadcast.
async fn discover(hosts: &[&str]) -> Result<Vec<FoundConsole>> {
    Ok(serde_json::from_value(ask("discover", json!({ "hosts": hosts })).await?)?)
}

async fn discover_with(paired: &[PairedConsole]) -> Result<Vec<FoundConsole>> {
    let hosts: Vec<&str> = paired.iter().map(|c| c.host.as_str()).collect();
    discover(&hosts).await
}

fn console_at(consoles: Vec<Console>, host: &str) -> Option<Console> {
    consoles.into_iter().find(|c| c.host == host && c.state != "offline")
}

#[tauri::command]
pub async fn ps5_consoles(app: AppHandle) -> Result<Consoles, String> {
    if helper_path().is_none() {
        return Ok(Consoles { available: false, signed_in: false, away: false, consoles: Vec::new() });
    }
    let store = read_store(&app);
    let found = discover_with(&store.consoles).await.map_err(|e| e.to_string())?;
    let store = read_store(&app);
    Ok(Consoles {
        available: true,
        signed_in: store.account_id.is_some(),
        away: store.away,
        consoles: merge(&store.consoles, found),
    })
}

/// The PS5 at an address someone typed.
#[tauri::command]
pub async fn ps5_find(app: AppHandle, host: String) -> Result<Console, String> {
    let host = host.trim().parse::<std::net::Ipv4Addr>().map_err(|_| "Type an address like 192.168.1.24")?.to_string();
    let found = discover(&[&host]).await.map_err(|e| e.to_string())?;
    console_at(merge(&read_store(&app).consoles, found), &host).ok_or_else(|| "No PS5 answered there. Check it is on or in rest mode".into())
}

async fn finish_sign_in(app: &AppHandle, link: &str) -> Result<()> {
    let account = ask("account", json!({ "link": link })).await?;
    let mut store = read_store(app);
    store.account_id = Some(text(&account, "account_id")?);
    let kept = text(&account, "refresh_token").ok().filter(|token| !token.is_empty());
    store.away = kept.is_some_and(|token| keychain::save(ACCOUNT_SERVICE, ACCOUNT_NAME, &token).is_ok());
    write_store(app, &store)
}

/// What the helper needs to find a console over the internet, or why it cannot.
async fn away_request(app: &AppHandle, console: &PairedConsole) -> Option<Value> {
    let store = read_store(app);
    if !store.away {
        return None;
    }
    let token = async {
        let kept = keychain::read(ACCOUNT_SERVICE, ACCOUNT_NAME)?.unwrap_or_default();
        let answer = ask("token", json!({ "refresh_token": kept })).await?;
        if answer["signed_out"] == true {
            let mut store = read_store(app);
            store.away = false;
            write_store(app, &store)?;
            bail!("Your PlayStation sign-in ran out. Turn on Play away from home again");
        }
        keychain::save(ACCOUNT_SERVICE, ACCOUNT_NAME, &text(&answer, "refresh_token")?)?;
        text(&answer, "token")
    };
    Some(match token.await {
        Ok(token) => json!({ "token": token, "account_id": store.account_id, "name": console.name, "bitrate": AWAY_BIT_RATE_KBPS }),
        Err(e) => json!({ "error": e.to_string() }),
    })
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

/// Whether copied text is the address the sign-in ends on, so nothing else on the clipboard is ever used.
fn is_sign_in_link(text: &str) -> bool {
    text.strip_prefix(SIGN_IN_END).is_some_and(|rest| {
        rest.strip_prefix('?').is_some_and(|query| query.split('&').any(|part| part.strip_prefix("code=").is_some_and(|code| !code.is_empty())))
            && rest.chars().all(|c| c.is_ascii_graphic())
    })
}

/// Finishes a browser sign-in with the address that was just copied. False when there is none, or
/// when it was tried before, since each one works once.
#[tauri::command]
pub async fn ps5_take_sign_in(app: AppHandle) -> Result<bool, String> {
    let Some(text) = clipboard::read_text().await.map_err(|e| e.to_string())? else {
        return Ok(false);
    };
    let link = text.trim();
    if !is_sign_in_link(link) {
        return Ok(false);
    }
    if let Ok(mut tried) = TRIED_LINK.lock() {
        if *tried == link {
            return Ok(false);
        }
        *tried = link.to_string();
    }
    finish_sign_in(&app, link).await.map_err(|e| e.to_string())?;
    Ok(true)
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

/// Only the characters a console's id is made of, so it cannot name a file somewhere else.
fn picture_path(app: &AppHandle, id: &str) -> Result<PathBuf> {
    if id.is_empty() || !id.chars().all(|c| c.is_ascii_alphanumeric()) {
        bail!("That is not a console");
    }
    Ok(app.path().app_data_dir()?.join(format!("ps5-{}.jpg", id)))
}

/// Keeps the last picture of the game for the console's page.
async fn keep_picture(app: AppHandle, id: String, pictures: native_video::Pictures) {
    let Ok(path) = picture_path(&app, &id) else {
        return;
    };
    let pictures = Arc::new(pictures);
    tokio::time::sleep(FIRST_PICTURE).await;
    while !pictures.ended() {
        let (from, to) = (pictures.clone(), path.clone());
        let saved = tokio::task::spawn_blocking(move || {
            let partial = to.with_extension("jpg.part");
            from.take().is_some_and(|jpeg| std::fs::write(&partial, jpeg).and_then(|()| std::fs::rename(partial, to)).is_ok())
        });
        if saved.await.unwrap_or(false) {
            let _ = app.emit("ps5-preview", &id);
        }
        tokio::time::sleep(PICTURE_EVERY).await;
    }
}

/// The last picture of this console's game, as an address an image can show.
#[tauri::command(async)]
pub fn ps5_preview(app: AppHandle, id: String) -> Option<String> {
    let jpeg = std::fs::read(picture_path(&app, &id).ok()?).ok()?;
    Some(format!("data:image/jpeg;base64,{}", base64::engine::general_purpose::STANDARD.encode(jpeg)))
}

#[tauri::command]
pub async fn ps5_forget(app: AppHandle, id: String) -> Result<(), String> {
    if let Ok(path) = picture_path(&app, &id) {
        let _ = std::fs::remove_file(path);
    }
    let mut store = read_store(&app);
    store.consoles.retain(|c| c.id != id);
    write_store(&app, &store).map_err(|e| e.to_string())
}

/// Starts the stream in the calling window. Video goes to the window's native layer, or to the
/// address this gives back for the page to draw it. What the helper reports (waking, connected,
/// controller, quit) goes to `on_event`.
#[tauri::command]
pub async fn ps5_connect(
    window: WebviewWindow,
    id: String,
    codec: VideoCodec,
    on_frame: Channel<FrameEvent>,
    on_event: Channel<Value>,
) -> Result<Option<String>, String> {
    let label = window.label().to_string();
    end(&label);
    let app = window.app_handle().clone();
    let mut console = read_store(&app).consoles.into_iter().find(|c| c.id == id).ok_or("Pair this PS5 first")?;
    let mut away = None;
    if let Some(live) = discover(&[&console.host]).await.ok().and_then(|found| found.into_iter().find(|f| f.id == id)) {
        console.host = live.host;
    } else {
        away = away_request(&app, &console).await;
    }
    start(window, label, console, away, codec, on_frame, on_event).await.map_err(|e| e.to_string())
}

async fn start(
    window: WebviewWindow,
    label: String,
    console: PairedConsole,
    away: Option<Value>,
    codec: VideoCodec,
    on_frame: Channel<FrameEvent>,
    on_event: Channel<Value>,
) -> Result<Option<String>> {
    #[cfg(target_os = "macos")]
    window.run_on_main_thread(crate::controller_buttons::claim)?;
    let app = window.app_handle().clone();
    let (native, page) = if cfg!(target_os = "macos") {
        (Some(NativeVideo::attach(window, on_frame.clone(), true)?), None)
    } else {
        (None, Some(stream_ws::bind().await?))
    };
    let page_url = page.as_ref().map(|page| page.url.clone());
    let pictures = native.as_ref().map(NativeVideo::pictures);
    let mut child = spawn_helper("stream")?;
    let (Some(mut stdin), Some(stdout), Some(stderr)) = (child.stdin.take(), child.stdout.take(), child.stderr.take()) else {
        bail!("Could not talk to the PS5 helper");
    };
    let request = json!({
        "host": console.host,
        "regist_key": console.regist_key,
        "morning": console.morning,
        "codec": codec,
        "bitrate": BIT_RATE_KBPS,
        "away": away,
    });
    stdin.write_all(format!("{}\n", request).as_bytes()).await?;

    let (commands, mut queue) = mpsc::unbounded_channel::<String>();
    if let Ok(mut streams) = STREAMS.lock() {
        streams.insert(label.clone(), commands);
    }

    if let Some(pictures) = pictures {
        tokio::spawn(keep_picture(app, console.id, pictures));
    }

    let shutdown = Arc::new(Notify::new());
    let stream = Box::new(tokio::io::join(stdout, tokio::io::sink()));
    let ended = shutdown.clone();
    tokio::spawn(async move {
        let page = match page {
            Some(page) => match page.accept(PAGE_TIMEOUT).await {
                Ok(page) => Some(page),
                Err(e) => {
                    let _ = on_frame.send(FrameEvent::Disconnected { reason: e.to_string() });
                    return;
                }
            },
            None => None,
        };
        video::stream_video(label, stream, on_frame, page, native, ended, codec).await;
    });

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
    Ok(page_url)
}

/// Reports the controller connected to this computer and what is pressed on it, until the view stops watching.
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

pub(crate) fn send(label: &str, command: String) {
    if let Ok(streams) = STREAMS.lock() {
        if let Some(stream) = streams.get(label) {
            let _ = stream.send(command);
        }
    }
}

/// Asks for a whole new picture after one that could not be decoded.
pub fn refresh(label: &str) {
    send(label, "refresh".into());
}

/// The same for a page that draws the video itself.
#[tauri::command]
pub fn ps5_refresh(window: WebviewWindow) {
    refresh(window.label());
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

/// Sends the controller's microphone, or this computer's, to the PS5.
#[tauri::command]
pub fn ps5_mic(window: WebviewWindow, on: bool) {
    send(window.label(), format!("mic {}", u8::from(on)));
}

/// Chooses which microphone the PS5 hears, and whether everything but the voice is taken out.
#[tauri::command]
pub fn ps5_mic_input(window: WebviewWindow, mac: bool, isolated: bool) {
    let source = if mac { "mac" } else { "controller" };
    send(window.label(), format!("mic_input {} {}", source, u8::from(isolated)));
}

#[derive(Clone, Copy, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum RecordingQuality {
    High,
    Medium,
    Small,
}

impl RecordingQuality {
    fn name(self) -> &'static str {
        match self {
            Self::High => "high",
            Self::Medium => "medium",
            Self::Small => "small",
        }
    }
}

/// Records the game to an MP4 file, or finishes the recording when there is no path.
#[tauri::command]
pub fn ps5_record(window: WebviewWindow, path: Option<String>, quality: RecordingQuality) -> Result<(), String> {
    let path = path.unwrap_or_default();
    if path.contains(['\n', '\r']) {
        return Err("That folder's name cannot be used".into());
    }
    send(window.label(), format!("record {} {}", quality.name(), path));
    Ok(())
}

/// Keeps the last half minute of the game in memory, ready to be saved.
#[tauri::command]
pub fn ps5_keep_clips(window: WebviewWindow, on: bool) {
    send(window.label(), format!("keep_clips {}", u8::from(on)));
}

/// Saves the last half minute to an MP4 file.
#[tauri::command]
pub fn ps5_clip(window: WebviewWindow, path: String) -> Result<(), String> {
    if path.contains(['\n', '\r']) {
        return Err("That folder's name cannot be used".into());
    }
    send(window.label(), format!("clip {}", path));
    Ok(())
}

#[derive(Clone, Copy, serde::Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum LiveSite {
    Youtube,
    Twitch,
    Kick,
    Facebook,
    Tiktok,
    Custom,
}

impl LiveSite {
    const ALL: [Self; 6] = [Self::Youtube, Self::Twitch, Self::Kick, Self::Facebook, Self::Tiktok, Self::Custom];

    fn name(self) -> &'static str {
        match self {
            Self::Youtube => "youtube",
            Self::Twitch => "twitch",
            Self::Kick => "kick",
            Self::Facebook => "facebook",
            Self::Tiktok => "tiktok",
            Self::Custom => "custom",
        }
    }

    /// Where the site takes streams. The others give each person an address with their key.
    fn url(self) -> Option<&'static str> {
        match self {
            Self::Youtube => Some("rtmps://a.rtmps.youtube.com:443/live2"),
            Self::Twitch => Some("rtmps://ingest.global-contribute.live-video.net:443/app"),
            Self::Kick => Some("rtmps://fa723fc1b171.global-contribute.live-video.net:443/app"),
            Self::Facebook => Some("rtmps://live-api-s.facebook.com:443/rtmp"),
            Self::Tiktok | Self::Custom => None,
        }
    }
}

#[derive(Clone, Copy, serde::Deserialize, serde::Serialize)]
pub enum LiveQuality {
    #[serde(rename = "1080p")]
    Full,
    #[serde(rename = "720p")]
    Small,
}

/// Which sites have a stream key in the Keychain.
#[tauri::command(async)]
pub fn ps5_live_saved() -> Value {
    let saved = |site: LiveSite| live_keys::read(site.name()).is_ok_and(|key| key.is_some());
    LiveSite::ALL.map(|site| (site.name().to_string(), json!(saved(site)))).into_iter().collect::<serde_json::Map<_, _>>().into()
}

#[derive(Default, Serialize)]
pub struct Copied {
    key: bool,
    server: Option<String>,
}

/// Takes the key or server address that was just copied on the site. The key goes straight to the
/// Keychain, and one that is already there does not count, since it may be the one that failed.
#[tauri::command]
pub async fn ps5_live_copied(site: LiveSite) -> Result<Copied, String> {
    let Some(text) = clipboard::read_text().await.map_err(|e| e.to_string())? else {
        return Ok(Copied::default());
    };
    let text = text.trim();
    if site.url().is_none() {
        if let Ok(server) = live_keys::clean_server(text) {
            return Ok(Copied { key: false, server: Some(server.to_string()) });
        }
    }
    let take = || -> Result<bool> {
        if !live_keys::belongs(site.name(), text) || live_keys::read(site.name())?.as_deref() == Some(text) {
            return Ok(false);
        }
        live_keys::save(site.name(), live_keys::clean(text)?)?;
        Ok(true)
    };
    Ok(Copied { key: take().map_err(|e| e.to_string())?, server: None })
}

/// Signs in to Twitch in the browser and saves the stream key it gives. False when it was cancelled.
#[tauri::command]
pub async fn ps5_live_sign_in(app: AppHandle, client_id: String) -> Result<bool, String> {
    let (cancel, cancelled) = oneshot::channel();
    if let Ok(mut waiting) = SIGNING_IN.lock() {
        *waiting = Some(cancel);
    }
    let sign_in = async {
        let sign_in = SignIn::start(client_id).await?;
        app.opener().open_url(sign_in.page(), None::<&str>).context("Could not open your browser")?;
        let key = sign_in.stream_key().await?;
        live_keys::save(LiveSite::Twitch.name(), live_keys::clean(&key)?)
    };
    tokio::select! {
        done = sign_in => done.map(|()| true).map_err(|e: anyhow::Error| e.to_string()),
        _ = cancelled => Ok(false),
    }
}

#[tauri::command]
pub fn ps5_live_cancel_sign_in() {
    if let Ok(mut waiting) = SIGNING_IN.lock() {
        *waiting = None;
    }
}

/// Streams the game to a site. A new key is saved first, and without one the saved key is used.
#[tauri::command(async)]
pub fn ps5_live_start(
    window: WebviewWindow,
    site: LiveSite,
    server: Option<String>,
    key: Option<String>,
    quality: LiveQuality,
    mic: bool,
) -> Result<(), String> {
    let url = match site.url() {
        Some(url) => url,
        None => live_keys::clean_server(server.as_deref().unwrap_or_default()).map_err(|e| e.to_string())?,
    };
    let key = live_key(site, key.as_deref()).map_err(|e| e.to_string())?;
    let request = json!({ "url": url, "key": key, "quality": quality, "mic": mic });
    send(window.label(), format!("live {}", request));
    Ok(())
}

fn live_key(site: LiveSite, pasted: Option<&str>) -> Result<String> {
    let Some(pasted) = pasted else {
        return live_keys::read(site.name())?.context("Paste your stream key first");
    };
    let key = live_keys::clean(pasted)?;
    live_keys::save(site.name(), key)?;
    Ok(key.to_string())
}

#[tauri::command]
pub fn ps5_live_stop(window: WebviewWindow) {
    send(window.label(), "live".into());
}

/// Lets the people watching hear the microphone.
#[tauri::command]
pub fn ps5_live_mic(window: WebviewWindow, on: bool) {
    send(window.label(), format!("live_mic {}", u8::from(on)));
}

/// Shows the people watching a card instead of the game.
#[tauri::command]
pub fn ps5_live_hide(window: WebviewWindow, hidden: bool) {
    send(window.label(), format!("live_hide {}", u8::from(hidden)));
}

/// How strongly the controller shakes, from 0 to 2, and whether its triggers push back.
#[tauri::command]
pub fn ps5_feel(window: WebviewWindow, strength: f32, triggers: bool) {
    send(window.label(), format!("feel {:.2} {}", strength.clamp(0.0, 2.0), u8::from(triggers)));
}

/// Trades an Xbox controller's View and Share buttons.
#[tauri::command]
pub fn ps5_swap_view(window: WebviewWindow, on: bool) {
    send(window.label(), format!("swap_view {}", u8::from(on)));
}

/// Plays with this Mac's trackpad: the left half moves and the right half turns the camera.
#[tauri::command]
pub fn ps5_trackpad(window: WebviewWindow, on: bool) -> Result<(), String> {
    #[cfg(target_os = "macos")]
    {
        if on {
            return crate::trackpad::start(&window).map_err(|e| e.to_string());
        }
        let label = window.label().to_string();
        window.run_on_main_thread(move || crate::trackpad::stop(&label)).map_err(|e| e.to_string())
    }
    #[cfg(not(target_os = "macos"))]
    {
        let _ = (window, on);
        Err("The trackpad only works on a Mac".into())
    }
}

/// Gives the pointer back when a window with a game loses focus or goes away.
pub fn leave_trackpad(label: &str) {
    #[cfg(target_os = "macos")]
    crate::trackpad::stop(label);
    #[cfg(not(target_os = "macos"))]
    let _ = label;
}

/// Fills in the text box that is open on the PS5.
#[tauri::command]
pub fn ps5_type(window: WebviewWindow, text: String) {
    send(window.label(), format!("text {}", json!(text)));
}

/// Closes the PS5's text box, keeping what was typed or not.
#[tauri::command]
pub fn ps5_type_done(window: WebviewWindow, keep: bool) {
    send(window.label(), format!("text_done {}", u8::from(keep)));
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

/// Shrinks the window to a small one above all others, or brings the full one back.
#[tauri::command]
pub fn ps5_mini(window: WebviewWindow, on: bool) -> Result<(), String> {
    if window.is_fullscreen().unwrap_or(false) {
        return Err("Leave full screen first".into());
    }
    mini::set(&window, on, MIRROR_MIN_SIZE).map_err(|e| e.to_string())?;
    if !on {
        focus(window.label(), window.is_focused().unwrap_or(true));
    }
    Ok(())
}

/// Only the focused window's console hears the controller, unless it is the small one, which is for
/// playing while another app is in front.
pub fn focus(label: &str, focused: bool) {
    let focused = focused || mini::is_mini(label);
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

    #[test]
    fn a_typed_address_finds_only_a_console_that_answered_there() {
        let list = || merge(&[paired("A")], vec![found("B", "192.168.1.3")]);
        assert_eq!(console_at(list(), "192.168.1.3").map(|c| c.id).as_deref(), Some("B"));
        assert!(console_at(list(), "192.168.1.2").is_none());
        assert!(console_at(list(), "192.168.1.4").is_none());
    }

    #[test]
    fn only_the_end_of_a_sign_in_is_taken() {
        assert!(is_sign_in_link("https://remoteplay.dl.playstation.net/remoteplay/redirect?code=v3.AbC&cid=1"));
        assert!(is_sign_in_link("https://remoteplay.dl.playstation.net/remoteplay/redirect?cid=1&code=v3.AbC"));
        for other in [
            "https://remoteplay.dl.playstation.net/remoteplay/redirect?error=denied",
            "https://remoteplay.dl.playstation.net/remoteplay/redirect?code=",
            "https://remoteplay.dl.playstation.net/remoteplay/redirected?code=a",
            "https://example.com/?code=a",
            "a password",
        ] {
            assert!(!is_sign_in_link(other), "{other}");
        }
    }
}
