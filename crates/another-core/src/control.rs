use crate::transport::ControlWriter;
use anyhow::{anyhow, Result};
use byteorder::{BigEndian, WriteBytesExt};
use tokio::io::{AsyncRead, AsyncReadExt, AsyncWriteExt};
use tokio::sync::Mutex;

const MSG_TYPE_INJECT_KEYCODE: u8 = 0;
const MSG_TYPE_INJECT_TEXT: u8 = 1;
const MSG_TYPE_INJECT_TOUCH: u8 = 2;
const MSG_TYPE_INJECT_SCROLL: u8 = 3;
#[allow(dead_code)]
const MSG_TYPE_BACK_OR_SCREEN_ON: u8 = 4;
const MSG_TYPE_GET_CLIPBOARD: u8 = 8;
const MSG_TYPE_SET_CLIPBOARD: u8 = 9;
const MSG_TYPE_ROTATE_DEVICE: u8 = 11;
const MSG_TYPE_SET_VIDEO_BIT_RATE: u8 = 100;
const MSG_TYPE_REQUEST_KEY_FRAME: u8 = 101;
const MSG_TYPE_SET_VIDEO_SIZE: u8 = 102;

pub const KEYCODE_HOME: u32 = 3;
pub const KEYCODE_BACK: u32 = 4;
pub const KEYCODE_POWER: u32 = 26;
pub const KEYCODE_VOLUME_UP: u32 = 24;
pub const KEYCODE_VOLUME_DOWN: u32 = 25;
pub const KEYCODE_APP_SWITCH: u32 = 187;
pub const KEYCODE_WAKEUP: u32 = 224;

const DEVICE_MSG_CLIPBOARD: u8 = 0;
const DEVICE_MSG_ACK_CLIPBOARD: u8 = 1;
const DEVICE_MSG_UHID_OUTPUT: u8 = 2;
const ACK_SEQUENCE_LEN: usize = 8;
const COPY_KEY_COPY: u8 = 1;
const COPY_KEY_CUT: u8 = 2;
/// What scrcpy 2.7 accepts in one control message, less its header.
pub const MAX_CLIPBOARD_BYTES: usize = (1 << 18) - 14;
const MAX_DEVICE_MSG_BYTES: usize = 1 << 18;

const POINTER_MOUSE: u64 = u64::MAX;
const PINCH_POINTERS: [u64; 2] = [u64::MAX - 1, u64::MAX - 2];

const ACTION_DOWN: u8 = 0;
const ACTION_UP: u8 = 1;
const ACTION_MOVE: u8 = 2;

fn action_from_str(s: &str) -> u8 {
    match s {
        "down" => ACTION_DOWN,
        "up" => ACTION_UP,
        "move" => ACTION_MOVE,
        _ => ACTION_DOWN,
    }
}

fn build_touch_msg(action: &str, pointer: u64, x: u32, y: u32, screen_w: u16, screen_h: u16) -> Vec<u8> {
    let mut buf: Vec<u8> = Vec::with_capacity(32);
    WriteBytesExt::write_u8(&mut buf, MSG_TYPE_INJECT_TOUCH).unwrap();
    WriteBytesExt::write_u8(&mut buf, action_from_str(action)).unwrap();
    WriteBytesExt::write_u64::<BigEndian>(&mut buf, pointer).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, x).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, y).unwrap();
    WriteBytesExt::write_u16::<BigEndian>(&mut buf, screen_w).unwrap();
    WriteBytesExt::write_u16::<BigEndian>(&mut buf, screen_h).unwrap();
    let pressure: u16 = if action == "up" { 0 } else { 0xFFFF };
    WriteBytesExt::write_u16::<BigEndian>(&mut buf, pressure).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, 1).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, 1).unwrap();
    buf
}

pub async fn inject_touch(
    socket: &Mutex<ControlWriter>,
    action: &str,
    x: u32,
    y: u32,
    screen_w: u16,
    screen_h: u16,
) -> Result<()> {
    let buf = build_touch_msg(action, POINTER_MOUSE, x, y, screen_w, screen_h);
    let mut stream = socket.lock().await;
    stream.write_all(&buf).await?;
    Ok(())
}

/// Moves two fingers at once, for a pinch.
pub async fn inject_pinch(
    socket: &Mutex<ControlWriter>,
    action: &str,
    fingers: [(u32, u32); 2],
    screen_w: u16,
    screen_h: u16,
) -> Result<()> {
    socket.lock().await.write_all(&pinch_message(action, fingers, screen_w, screen_h)).await?;
    Ok(())
}

fn pinch_message(action: &str, fingers: [(u32, u32); 2], screen_w: u16, screen_h: u16) -> Vec<u8> {
    PINCH_POINTERS
        .into_iter()
        .zip(fingers)
        .flat_map(|(pointer, (x, y))| build_touch_msg(action, pointer, x, y, screen_w, screen_h))
        .collect()
}

pub async fn inject_keycode(
    socket: &Mutex<ControlWriter>,
    action: &str,
    keycode: u32,
    repeat: u32,
    metastate: u32,
) -> Result<()> {
    let mut buf: Vec<u8> = Vec::with_capacity(14);
    WriteBytesExt::write_u8(&mut buf, MSG_TYPE_INJECT_KEYCODE).unwrap();
    WriteBytesExt::write_u8(&mut buf, action_from_str(action)).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, keycode).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, repeat).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, metastate).unwrap();

    let mut stream = socket.lock().await;
    stream.write_all(&buf).await?;
    Ok(())
}

/// Types text on the phone. Key events only exist for the characters on Android's virtual keyboard,
/// so text with anything else, such as ą, é or emoji, is put on the phone's clipboard and pasted.
pub async fn type_text(socket: &Mutex<ControlWriter>, text: &str) -> Result<()> {
    if text.is_ascii() {
        inject_text(socket, text).await
    } else {
        set_clipboard(socket, text, true).await
    }
}

/// Sets the phone's clipboard, and pastes it into the focused field when `paste` is set.
pub async fn set_clipboard(socket: &Mutex<ControlWriter>, text: &str, paste: bool) -> Result<()> {
    if text.len() > MAX_CLIPBOARD_BYTES {
        return Err(anyhow!("The text is too long to send to the phone"));
    }
    socket.lock().await.write_all(&set_clipboard_message(text, paste)).await?;
    Ok(())
}

/// Copies or cuts what is selected on the phone. The text comes back through `next_clipboard`.
pub async fn copy_selection(socket: &Mutex<ControlWriter>, cut: bool) -> Result<()> {
    let key = if cut { COPY_KEY_CUT } else { COPY_KEY_COPY };
    socket.lock().await.write_all(&[MSG_TYPE_GET_CLIPBOARD, key]).await?;
    Ok(())
}

/// Waits for the next text copied on the phone, skipping the server's other messages.
pub async fn next_clipboard(messages: &mut (impl AsyncRead + Unpin)) -> Result<String> {
    loop {
        match messages.read_u8().await? {
            DEVICE_MSG_CLIPBOARD => {
                let size = messages.read_u32().await? as usize;
                if size > MAX_DEVICE_MSG_BYTES {
                    return Err(anyhow!("The phone sent a clipboard of {} bytes", size));
                }
                let mut text = vec![0u8; size];
                messages.read_exact(&mut text).await?;
                return Ok(String::from_utf8_lossy(&text).into_owned());
            }
            DEVICE_MSG_ACK_CLIPBOARD => {
                messages.read_exact(&mut [0u8; ACK_SEQUENCE_LEN]).await?;
            }
            DEVICE_MSG_UHID_OUTPUT => {
                let _id = messages.read_u16().await?;
                let size = messages.read_u16().await?;
                messages.read_exact(&mut vec![0u8; usize::from(size)]).await?;
            }
            other => return Err(anyhow!("Unknown message type {} from the phone", other)),
        }
    }
}

fn set_clipboard_message(text: &str, paste: bool) -> Vec<u8> {
    let bytes = text.as_bytes();
    let mut buf = Vec::with_capacity(14 + bytes.len());
    buf.push(MSG_TYPE_SET_CLIPBOARD);
    buf.extend_from_slice(&0u64.to_be_bytes());
    buf.push(u8::from(paste));
    buf.extend_from_slice(&(bytes.len() as u32).to_be_bytes());
    buf.extend_from_slice(bytes);
    buf
}

pub async fn inject_text(socket: &Mutex<ControlWriter>, text: &str) -> Result<()> {
    let bytes = text.as_bytes();
    let mut buf: Vec<u8> = Vec::with_capacity(5 + bytes.len());
    WriteBytesExt::write_u8(&mut buf, MSG_TYPE_INJECT_TEXT).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, bytes.len() as u32).unwrap();
    std::io::Write::write_all(&mut buf, bytes).unwrap();

    let mut stream = socket.lock().await;
    stream.write_all(&buf).await?;
    Ok(())
}

pub async fn set_video_bit_rate(socket: &Mutex<ControlWriter>, bit_rate: u32) -> Result<()> {
    let mut buf = Vec::with_capacity(5);
    buf.push(MSG_TYPE_SET_VIDEO_BIT_RATE);
    buf.extend_from_slice(&bit_rate.to_be_bytes());
    let mut stream = socket.lock().await;
    stream.write_all(&buf).await?;
    Ok(())
}

/// Restarts the encoder with a new max size and fps (0 keeps the device's native size). Another server only.
pub async fn set_video_size(socket: &Mutex<ControlWriter>, max_size: u16, max_fps: u16) -> Result<()> {
    let mut buf = Vec::with_capacity(5);
    buf.push(MSG_TYPE_SET_VIDEO_SIZE);
    buf.extend_from_slice(&max_size.to_be_bytes());
    buf.extend_from_slice(&max_fps.to_be_bytes());
    let mut stream = socket.lock().await;
    stream.write_all(&buf).await?;
    Ok(())
}

pub async fn request_key_frame(socket: &Mutex<ControlWriter>) -> Result<()> {
    let mut stream = socket.lock().await;
    stream.write_all(&[MSG_TYPE_REQUEST_KEY_FRAME]).await?;
    Ok(())
}

pub async fn rotate_device(socket: &Mutex<ControlWriter>) -> Result<()> {
    let buf = vec![MSG_TYPE_ROTATE_DEVICE];
    let mut stream = socket.lock().await;
    stream.write_all(&buf).await?;
    Ok(())
}

pub async fn inject_scroll(
    socket: &Mutex<ControlWriter>,
    x: u32,
    y: u32,
    screen_w: u16,
    screen_h: u16,
    scroll_x: i16,
    scroll_y: i16,
) -> Result<()> {
    let mut buf: Vec<u8> = Vec::with_capacity(21);
    WriteBytesExt::write_u8(&mut buf, MSG_TYPE_INJECT_SCROLL).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, x).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, y).unwrap();
    WriteBytesExt::write_u16::<BigEndian>(&mut buf, screen_w).unwrap();
    WriteBytesExt::write_u16::<BigEndian>(&mut buf, screen_h).unwrap();
    WriteBytesExt::write_i16::<BigEndian>(&mut buf, scroll_x).unwrap();
    WriteBytesExt::write_i16::<BigEndian>(&mut buf, scroll_y).unwrap();
    WriteBytesExt::write_u32::<BigEndian>(&mut buf, 0).unwrap();

    let mut stream = socket.lock().await;
    stream.write_all(&buf).await?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::{next_clipboard, pinch_message, set_clipboard_message};

    #[test]
    fn set_clipboard_matches_the_scrcpy_layout() {
        let message = set_clipboard_message("zażółć", true);
        assert_eq!(message[0], 9);
        assert_eq!(&message[1..9], &[0; 8]);
        assert_eq!(message[9], 1);
        assert_eq!(u32::from_be_bytes(message[10..14].try_into().unwrap()), "zażółć".len() as u32);
        assert_eq!(&message[14..], "zażółć".as_bytes());
    }

    #[test]
    fn a_pinch_is_two_touches_with_their_own_pointers() {
        let message = pinch_message("down", [(10, 20), (30, 40)], 1080, 2400);
        assert_eq!(message.len(), 64);
        for (touch, pointer, x) in [(&message[..32], u64::MAX - 1, 10u32), (&message[32..], u64::MAX - 2, 30)] {
            assert_eq!(touch[..2], [2, 0]);
            assert_eq!(touch[2..10], pointer.to_be_bytes());
            assert_eq!(touch[10..14], x.to_be_bytes());
        }
    }

    #[tokio::test]
    async fn reads_copied_text_past_other_messages() {
        let mut stream = vec![1, 0, 0, 0, 0, 0, 0, 0, 7, 2, 0, 1, 0, 2, 9, 9, 0];
        stream.extend_from_slice(&("jaźń".len() as u32).to_be_bytes());
        stream.extend_from_slice("jaźń".as_bytes());
        let mut messages = stream.as_slice();
        assert_eq!(next_clipboard(&mut messages).await.unwrap(), "jaźń");
        assert!(next_clipboard(&mut messages).await.is_err());
    }

    #[tokio::test]
    async fn rejects_oversized_and_unknown_messages() {
        assert!(next_clipboard(&mut [0u8, 0xFF, 0xFF, 0xFF, 0xFF].as_slice()).await.is_err());
        assert!(next_clipboard(&mut [42u8].as_slice()).await.is_err());
    }
}
