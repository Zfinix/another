//! Stream keys, kept in the Mac's Keychain. The page never gets one back.

use crate::keychain;
use anyhow::{bail, Result};

const SERVICE: &str = "Another live stream key";
const MAX_LENGTH: usize = 256;

/// Trims what was pasted, and refuses text that cannot be a key.
pub fn clean(key: &str) -> Result<&str> {
    let key = key.trim();
    if key.is_empty() || key.len() > MAX_LENGTH || !key.chars().all(|c| c.is_ascii_graphic()) {
        bail!("That does not look like a stream key");
    }
    Ok(key)
}

/// Whether copied text is a key from this site, so nothing else on the clipboard is ever taken.
pub fn belongs(site: &str, text: &str) -> bool {
    let word = |part: &str| !part.is_empty() && part.chars().all(|c| c.is_ascii_alphanumeric());
    match site {
        "youtube" => text.split('-').count() >= 4 && text.split('-').all(|part| part.len() == 4 && word(part)),
        "twitch" => text.strip_prefix("live_").and_then(|rest| rest.split_once('_')).is_some_and(|(id, secret)| {
            id.chars().all(|c| c.is_ascii_digit()) && !id.is_empty() && word(secret)
        }),
        "kick" => text.strip_prefix("sk_").and_then(|rest| rest.split_once('_')).is_some_and(|(region, _)| region.contains('-')),
        "facebook" => text.strip_prefix("FB-").is_some_and(|rest| rest.starts_with(|c: char| c.is_ascii_digit())),
        "tiktok" => text.strip_prefix("stream-").is_some_and(|rest| rest.starts_with(|c: char| c.is_ascii_digit())),
        _ => false,
    }
}

/// Tidies a streaming server's address, and refuses anything that is not one.
pub fn clean_server(server: &str) -> Result<&str> {
    let server = server.trim().trim_end_matches('/');
    let host = server.strip_prefix("rtmps://").or_else(|| server.strip_prefix("rtmp://")).unwrap_or_default();
    if host.is_empty() || host.starts_with(['/', ':']) || server.len() > MAX_LENGTH || !server.chars().all(|c| c.is_ascii_graphic()) {
        bail!("The server address should start with rtmp:// or rtmps://");
    }
    Ok(server)
}

pub fn save(site: &str, key: &str) -> Result<()> {
    keychain::save(SERVICE, site, key)
}

pub fn read(site: &str) -> Result<Option<String>> {
    keychain::read(SERVICE, site)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_pasted_key_loses_the_space_around_it() {
        assert_eq!(clean(" ab12-cd34\n").ok(), Some("ab12-cd34"));
    }

    #[test]
    fn a_copied_key_is_taken_only_for_its_own_site() {
        let keys = [
            ("youtube", "ab12-cd34-ef56-gh78-ij90"),
            ("twitch", "live_123456789_AbCdEf123456"),
            ("kick", "sk_us-west-2_AbCdEf_123456"),
            ("facebook", "FB-1234567890-0-AbCdEf"),
            ("tiktok", "stream-1234567890?expire=1&sign=ab"),
        ];
        for (site, key) in keys {
            for (other, _) in keys {
                assert_eq!(belongs(other, key), site == other, "{key} for {other}");
            }
        }
    }

    #[test]
    fn other_copied_text_is_left_alone() {
        for text in ["", "hello", "1234", "4111-1111-1111", "sk_live_AbCdEf", "live_stream", "stream-of-text", "https://twitch.tv"] {
            for site in ["youtube", "twitch", "kick", "facebook", "tiktok", "custom"] {
                assert!(!belongs(site, text), "{text:?} for {site}");
            }
        }
    }

    #[test]
    fn only_a_streaming_server_is_accepted() {
        assert_eq!(clean_server(" rtmp://push.example.com/game/ ").ok(), Some("rtmp://push.example.com/game"));
        for text in ["", "rtmp://", "rtmps:///app", "https://example.com/live", "rtmp://a b/live", "rtmp://a/\nb"] {
            assert!(clean_server(text).is_err(), "{text:?}");
        }
    }

    #[test]
    fn text_that_cannot_be_a_key_is_refused() {
        for text in ["", "  ", "two words", "line\nbreak", &"a".repeat(MAX_LENGTH + 1)] {
            assert!(clean(text).is_err(), "{text:?}");
        }
    }
}
