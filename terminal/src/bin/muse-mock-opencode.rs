/* Mock `opencode serve` for the smoke tests.
 *
 * Listens on 127.0.0.1:4096 (the port muse-server talks to) and speaks just
 * enough of the opencode API for the chat proxy path to be exercised end to
 * end without a real provider account or network. It also checks the Basic
 * auth token from $HOME/muse-code/.opencode-serve-token so a token mismatch
 * fails the test instead of passing silently.
 */

use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::sync::Mutex;

const PORT: u16 = 4096;

fn b64encode(data: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::new();
    let mut i = 0;
    while i + 3 <= data.len() {
        let v = ((data[i] as u32) << 16) | ((data[i + 1] as u32) << 8) | data[i + 2] as u32;
        out.push(T[((v >> 18) & 63) as usize] as char);
        out.push(T[((v >> 12) & 63) as usize] as char);
        out.push(T[((v >> 6) & 63) as usize] as char);
        out.push(T[(v & 63) as usize] as char);
        i += 3;
    }
    match data.len() - i {
        1 => {
            let v = (data[i] as u32) << 16;
            out.push(T[((v >> 18) & 63) as usize] as char);
            out.push(T[((v >> 12) & 63) as usize] as char);
            out.push_str("==");
        }
        2 => {
            let v = ((data[i] as u32) << 16) | ((data[i + 1] as u32) << 8);
            out.push(T[((v >> 18) & 63) as usize] as char);
            out.push(T[((v >> 12) & 63) as usize] as char);
            out.push(T[((v >> 6) & 63) as usize] as char);
            out.push('=');
        }
        _ => {}
    }
    out
}

fn json_escape(s: &str) -> String {
    let mut out = String::new();
    for c in s.chars() {
        match c {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out
}

/* Pulls the value of a "key" string out of a small JSON object. The prompt
 * body is {"text":"..."} and the mock only ever needs that one field. */
fn extract_text(body: &str) -> String {
    let key = "\"text\"";
    let Some(pos) = body.find(key) else {
        return String::new();
    };
    let rest = &body[pos + key.len()..];
    let Some(colon) = rest.find(':') else {
        return String::new();
    };
    let rest = rest[colon + 1..].trim_start();
    if !rest.starts_with('"') {
        return String::new();
    }
    let bytes: Vec<char> = rest[1..].chars().collect();
    let mut out = String::new();
    let mut i = 0;
    while i < bytes.len() {
        let c = bytes[i];
        if c == '"' {
            break;
        }
        if c == '\\' && i + 1 < bytes.len() {
            i += 1;
            match bytes[i] {
                'n' => out.push('\n'),
                't' => out.push('\t'),
                'r' => out.push('\r'),
                '"' => out.push('"'),
                '\\' => out.push('\\'),
                other => out.push(other),
            }
        } else {
            out.push(c);
        }
        i += 1;
    }
    out
}

struct State {
    last_prompt: String,
}

fn respond(s: &mut TcpStream, status: &str, body: &str) {
    let resp = format!(
        "HTTP/1.1 {}\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
        status,
        body.len(),
        body
    );
    let _ = s.write_all(resp.as_bytes());
    let _ = s.flush();
}

fn handle(mut s: TcpStream, token: String, state: &Mutex<State>) {
    let mut reader = match s.try_clone() {
        Ok(c) => BufReader::new(c),
        Err(_) => return,
    };
    let mut line = String::new();
    if reader.read_line(&mut line).unwrap_or(0) == 0 {
        return;
    }
    let mut parts = line.split_whitespace();
    let method = parts.next().unwrap_or("").to_string();
    let path = parts.next().unwrap_or("/").to_string();

    let mut content_length = 0usize;
    let mut auth = String::new();
    loop {
        let mut h = String::new();
        match reader.read_line(&mut h) {
            Ok(0) => break,
            Ok(_) => {
                if h == "\r\n" || h == "\n" {
                    break;
                }
                if let Some(idx) = h.find(':') {
                    let k = h[..idx].trim().to_ascii_lowercase();
                    let v = h[idx + 1..].trim().to_string();
                    if k == "content-length" {
                        content_length = v.parse().unwrap_or(0);
                    } else if k == "authorization" {
                        auth = v;
                    }
                }
            }
            Err(_) => break,
        }
    }
    let mut body = vec![0u8; content_length];
    if content_length > 0 {
        if reader.read_exact(&mut body).is_err() {
            return;
        }
    }
    let body_s = String::from_utf8_lossy(&body).into_owned();

    let expected = format!("Basic {}", b64encode(format!("opencode:{}", token).as_bytes()));
    if auth != expected {
        respond(&mut s, "401 Unauthorized", r#"{"message":"unauthorized"}"#);
        return;
    }

    if method == "GET" && path == "/api/info" {
        respond(&mut s, "200 OK", r#"{"version":"mock-1.0","hostname":"smoke-test"}"#);
    } else if method == "GET" && path == "/api/provider" {
        respond(&mut s, "200 OK", r#"{"data":[{"id":"mock-provider"}]}"#);
    } else if method == "POST" && path == "/api/session" {
        respond(&mut s, "200 OK", r#"{"data":{"id":"ses_mock"}}"#);
    } else if method == "POST" && path == "/api/session/ses_mock/prompt" {
        let text = extract_text(&body_s);
        if text == "PROVIDER_ERROR" {
            respond(&mut s, "400 Bad Request", r#"{"message":"model not found: mock"}"#);
            return;
        }
        state.lock().unwrap().last_prompt = text;
        respond(&mut s, "200 OK", r#"{"data":{}}"#);
    } else if method == "POST" && path == "/api/experimental/session/ses_mock/wait" {
        respond(&mut s, "200 OK", r#"{"data":{}}"#);
    } else if method == "GET" && path == "/api/session/ses_mock/message" {
        let p = state.lock().unwrap().last_prompt.clone();
        let pe = json_escape(&p);
        let reply = json_escape(&format!("mock reply: {}", p));
        let out = format!(
            "{{\"data\":[{{\"type\":\"user\",\"text\":\"{}\"}},{{\"type\":\"assistant\",\"content\":[{{\"type\":\"text\",\"text\":\"{}\"}}]}}]}}",
            pe, reply
        );
        respond(&mut s, "200 OK", &out);
    } else {
        respond(&mut s, "404 Not Found", r#"{"error":"not found"}"#);
    }
}

fn main() {
    let home = std::env::var("HOME").unwrap_or_else(|_| "/".to_string());
    let token_path = format!("{}/muse-code/.opencode-serve-token", home);
    /* The token is written by muse-server before it calls us; read it per
     * connection would race the first request, so wait briefly for the file. */
    let mut token = String::new();
    for _ in 0..100 {
        if let Ok(t) = std::fs::read_to_string(&token_path) {
            let t = t.trim().to_string();
            if !t.is_empty() {
                token = t;
                break;
            }
        }
        std::thread::sleep(std::time::Duration::from_millis(50));
    }
    let listener = match TcpListener::bind(("127.0.0.1", PORT)) {
        Ok(l) => l,
        Err(e) => {
            eprintln!("mock-opencode: bind 127.0.0.1:{}: {}", PORT, e);
            std::process::exit(1);
        }
    };
    println!("mock opencode on 127.0.0.1:{}", PORT);
    let state = Mutex::new(State { last_prompt: String::new() });
    for conn in listener.incoming() {
        if let Ok(s) = conn {
            let token = token.clone();
            let st = &state as *const Mutex<State> as usize;
            std::thread::spawn(move || {
                handle(s, token, unsafe { &*(st as *const Mutex<State>) });
            });
        }
    }
}
