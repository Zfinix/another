use another_core::control;
use another_core::transport::ControlReader;
use anyhow::{anyhow, Result};
use arboard::Clipboard;
use std::sync::{LazyLock, Mutex};

/// Kept open because on Linux copied text is only available while the clipboard that set it lives.
static CLIPBOARD: LazyLock<Mutex<Option<Clipboard>>> = LazyLock::new(Default::default);

async fn with_clipboard<T: Send + 'static>(
    run: impl FnOnce(&mut Clipboard) -> Result<T, arboard::Error> + Send + 'static,
) -> Result<T> {
    tokio::task::spawn_blocking(move || {
        let mut slot = CLIPBOARD.lock().map_err(|_| anyhow!("The clipboard is unavailable"))?;
        if slot.is_none() {
            *slot = Some(Clipboard::new()?);
        }
        let clipboard = slot.as_mut().ok_or_else(|| anyhow!("The clipboard is unavailable"))?;
        Ok(run(clipboard)?)
    })
    .await?
}

/// The computer's copied text, or None when it holds something else, such as an image.
pub async fn read_text() -> Result<Option<String>> {
    with_clipboard(|clipboard| match clipboard.get_text() {
        Ok(text) => Ok(Some(text).filter(|text| !text.is_empty())),
        Err(arboard::Error::ContentNotAvailable) => Ok(None),
        Err(e) => Err(e),
    })
    .await
}

/// Puts text copied on the phone on the computer's clipboard until the phone goes away.
pub async fn follow_phone(mut messages: ControlReader) {
    loop {
        match control::next_clipboard(&mut messages).await {
            Ok(text) => {
                if let Err(e) = with_clipboard(move |clipboard| clipboard.set_text(text)).await {
                    eprintln!("[clipboard] {}", e);
                }
            }
            Err(e) => {
                let ended = e.downcast_ref::<std::io::Error>().is_some_and(|e| e.kind() == std::io::ErrorKind::UnexpectedEof);
                if !ended {
                    eprintln!("[clipboard] stopped following the phone: {}", e);
                }
                return;
            }
        }
    }
}
