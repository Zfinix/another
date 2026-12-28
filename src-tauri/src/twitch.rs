//! Signs in to Twitch in the browser, only to fetch the stream key. The sign-in is given back as
//! soon as the key is here.

use anyhow::{anyhow, bail, Context, Result};
use serde::Deserialize;
use std::time::{Duration, Instant};

const AUTH: &str = "https://id.twitch.tv/oauth2";
const API: &str = "https://api.twitch.tv/helix";
const SCOPE: &str = "channel:read:stream_key";
const GRANT: &str = "urn:ietf:params:oauth:grant-type:device_code";
const REQUEST_TIMEOUT: Duration = Duration::from_secs(20);

#[derive(Deserialize)]
struct Device {
    device_code: String,
    verification_uri: String,
    expires_in: u64,
    interval: u64,
}

#[derive(Deserialize)]
struct Token {
    access_token: String,
}

#[derive(Deserialize)]
struct Account {
    user_id: String,
}

#[derive(Deserialize)]
struct Keys {
    data: Vec<Key>,
}

#[derive(Deserialize)]
struct Key {
    stream_key: String,
}

#[derive(Default, Deserialize)]
struct Refusal {
    #[serde(default)]
    message: String,
}

pub struct SignIn {
    http: reqwest::Client,
    auth: String,
    api: String,
    client_id: String,
    device: Device,
}

impl SignIn {
    pub async fn start(client_id: String) -> Result<Self> {
        Self::start_at(AUTH, API, client_id).await
    }

    async fn start_at(auth: &str, api: &str, client_id: String) -> Result<Self> {
        let _ = rustls::crypto::ring::default_provider().install_default();
        let http = reqwest::Client::builder().timeout(REQUEST_TIMEOUT).build()?;
        let answer = http
            .post(format!("{}/device", auth))
            .form(&[("client_id", client_id.as_str()), ("scopes", SCOPE)])
            .send()
            .await
            .map_err(|_| anyhow!("Could not reach Twitch"))?;
        if !answer.status().is_success() {
            bail!("Twitch did not accept the sign-in");
        }
        let device = answer.json().await.context("Twitch sent an answer that could not be read")?;
        Ok(Self { http, auth: auth.into(), api: api.into(), client_id, device })
    }

    /// The page where the account's owner approves the sign-in.
    pub fn page(&self) -> &str {
        &self.device.verification_uri
    }

    /// Waits for the approval, then returns the account's stream key.
    pub async fn stream_key(&self) -> Result<String> {
        let token = self.token().await?;
        let key = self.key(&token).await;
        let given_back = [("client_id", self.client_id.as_str()), ("token", token.as_str())];
        let _ = self.http.post(format!("{}/revoke", self.auth)).form(&given_back).send().await;
        key
    }

    async fn token(&self) -> Result<String> {
        let deadline = Instant::now() + Duration::from_secs(self.device.expires_in);
        let request = [
            ("client_id", self.client_id.as_str()),
            ("scopes", SCOPE),
            ("device_code", self.device.device_code.as_str()),
            ("grant_type", GRANT),
        ];
        while Instant::now() < deadline {
            tokio::time::sleep(Duration::from_secs(self.device.interval)).await;
            let Ok(answer) = self.http.post(format!("{}/token", self.auth)).form(&request).send().await else {
                continue;
            };
            if answer.status().is_success() {
                return Ok(answer.json::<Token>().await?.access_token);
            }
            let refusal = answer.json::<Refusal>().await.unwrap_or_default();
            if refusal.message != "authorization_pending" {
                bail!("The Twitch sign-in was not approved");
            }
        }
        bail!("The Twitch sign-in took too long. Try again")
    }

    async fn key(&self, token: &str) -> Result<String> {
        let account: Account = self
            .http
            .get(format!("{}/validate", self.auth))
            .header("Authorization", format!("OAuth {}", token))
            .send()
            .await?
            .error_for_status()?
            .json()
            .await?;
        let answer = self
            .http
            .get(format!("{}/streams/key?broadcaster_id={}", self.api, account.user_id))
            .header("Client-Id", &self.client_id)
            .bearer_auth(token)
            .send()
            .await?;
        if answer.status() == reqwest::StatusCode::FORBIDDEN {
            bail!("Twitch needs you to finish setting up streaming in your Twitch dashboard first");
        }
        let keys: Keys = answer.error_for_status()?.json().await?;
        keys.data.into_iter().next().map(|key| key.stream_key).context("Twitch sent no stream key")
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::{Arc, Mutex};
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::net::TcpListener;

    /// Answers each request with the next reply and keeps what was asked.
    async fn site(replies: Vec<(u16, &'static str)>) -> (String, Arc<Mutex<Vec<String>>>) {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let address = format!("http://{}", listener.local_addr().unwrap());
        let asked = Arc::new(Mutex::new(Vec::new()));
        let seen = asked.clone();
        tokio::spawn(async move {
            for (status, body) in replies {
                let (mut socket, _) = listener.accept().await.unwrap();
                let mut request = Vec::new();
                let mut part = [0; 4096];
                loop {
                    let got = socket.read(&mut part).await.unwrap();
                    request.extend_from_slice(&part[..got]);
                    let text = String::from_utf8_lossy(&request).to_lowercase();
                    let Some((head, sent)) = text.split_once("\r\n\r\n") else { continue };
                    let length = head.split("content-length: ").nth(1).and_then(|l| l.lines().next()?.parse().ok()).unwrap_or(0);
                    if got == 0 || sent.len() >= length {
                        break;
                    }
                }
                seen.lock().unwrap().push(String::from_utf8_lossy(&request).into_owned());
                let reply = format!("HTTP/1.1 {} X\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}", status, body.len(), body);
                socket.write_all(reply.as_bytes()).await.unwrap();
            }
        });
        (address, asked)
    }

    const DEVICE: &str = r#"{"device_code":"dev","expires_in":60,"interval":0,"user_code":"AB","verification_uri":"https://www.twitch.tv/activate?device-code=AB"}"#;

    #[tokio::test]
    async fn an_approved_sign_in_brings_the_key_and_is_given_back() {
        let (address, asked) = site(vec![
            (200, DEVICE),
            (400, r#"{"status":400,"message":"authorization_pending"}"#),
            (200, r#"{"access_token":"secret","refresh_token":"r"}"#),
            (200, r#"{"user_id":"42","login":"me"}"#),
            (200, r#"{"data":[{"stream_key":"live_42_abc"}]}"#),
            (200, ""),
        ])
        .await;
        let sign_in = SignIn::start_at(&address, &address, "app".into()).await.unwrap();
        assert_eq!(sign_in.page(), "https://www.twitch.tv/activate?device-code=AB");
        assert_eq!(sign_in.stream_key().await.unwrap(), "live_42_abc");
        let asked = asked.lock().unwrap();
        assert!(asked[4].starts_with("GET /streams/key?broadcaster_id=42 "));
        assert!(asked[5].starts_with("POST /revoke "));
    }

    #[tokio::test]
    async fn a_refused_sign_in_ends_the_wait() {
        let (address, _) = site(vec![(200, DEVICE), (400, r#"{"status":400,"message":"invalid device code"}"#)]).await;
        let sign_in = SignIn::start_at(&address, &address, "app".into()).await.unwrap();
        assert!(sign_in.stream_key().await.is_err());
    }
}
