/* PTY proof test for muse-terminal (port 4748 by default).
 *
 * Same checks the old test_term.py ran, using our own websocket codec so the
 * test has no dependencies either:
 *   (a) shell prompt arrives
 *   (b) echo MUSETERM_$((40+2)) -> MUSETERM_42
 *   (c) cd /tmp then pwd -> /tmp  (state lives in the shell)
 *   (d) resize 33x111 then stty size -> 33 111
 *   (e) ANSI escapes come through untouched
 *   (f) an Origin that is not the local IDE is refused with 403
 */

use muse_terminal::ws;

use std::io::{BufRead, BufReader, Read, Write};
use std::net::TcpStream;
use std::sync::mpsc::{self, Receiver};
use std::thread;
use std::time::{Duration, Instant};

const KEY: &str = "dGhlIHNhbXBsZSBub25jZQ==";
const KEY_ACCEPT: &str = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=";

fn build_request(origin: &str) -> String {
    format!(
        "GET / HTTP/1.1\r\nHost: 127.0.0.1:4748\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\
         Sec-WebSocket-Key: {}\r\nSec-WebSocket-Version: 13\r\nOrigin: {}\r\n\r\n",
        KEY, origin
    )
}

fn read_head(r: &mut BufReader<TcpStream>) -> String {
    let mut head = String::new();
    loop {
        let mut line = String::new();
        match r.read_line(&mut line) {
            Ok(0) => break,
            Ok(_) => {
                head.push_str(&line);
                if line == "\r\n" || line == "\n" {
                    break;
                }
            }
            Err(_) => break,
        }
    }
    head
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

fn send_json(s: &mut TcpStream, body: &str) {
    ws::write_masked_frame(s, ws::OP_TEXT, body.as_bytes(), [0x11, 0x22, 0x33, 0x44]).unwrap();
}

fn contains(buf: &[u8], needle: &[u8]) -> bool {
    buf.windows(needle.len()).any(|w| w == needle)
}

fn drain(rx: &Receiver<ws::Msg>, buf: &mut Vec<u8>, seconds: f64, until: Option<&[u8]>) {
    let deadline = Instant::now() + Duration::from_secs_f64(seconds);
    loop {
        let now = Instant::now();
        if now >= deadline {
            break;
        }
        match rx.recv_timeout(deadline - now) {
            Ok(ws::Msg::Binary(b)) => buf.extend_from_slice(&b),
            Ok(ws::Msg::Text(t)) => buf.extend_from_slice(t.as_bytes()),
            Ok(_) => {}
            Err(_) => break,
        }
        if let Some(u) = until {
            if contains(buf, u) {
                break;
            }
        }
    }
}

fn main() {
    let mut port: u16 = std::env::var("MUSE_TERM_PORT")
        .ok()
        .and_then(|s| s.parse().ok())
        .unwrap_or(4748);
    let args: Vec<String> = std::env::args().collect();
    let mut i = 1;
    while i < args.len() {
        if args[i] == "--port" && i + 1 < args.len() {
            if let Ok(p) = args[i + 1].parse() {
                port = p;
            }
            i += 2;
        } else {
            i += 1;
        }
    }

    let mut fails: Vec<String> = Vec::new();
    let addr = format!("127.0.0.1:{}", port);

    /* (f) bad origin must get 403 before any upgrade. */
    {
        let mut s = TcpStream::connect(&addr).expect("connect for origin test");
        s.set_read_timeout(Some(Duration::from_secs(5))).unwrap();
        s.write_all(build_request("http://evil.example").as_bytes()).unwrap();
        let mut r = BufReader::new(s.try_clone().unwrap());
        let head = read_head(&mut r);
        let ok = head.starts_with("HTTP/1.1 403");
        println!("(f) bad origin refused with 403: {}", ok);
        if !ok {
            fails.push("origin".to_string());
        }
    }

    let mut stream = TcpStream::connect(&addr).expect("connect to terminal server");
    stream.set_nodelay(true).unwrap();
    stream.write_all(build_request("http://127.0.0.1:4747").as_bytes()).unwrap();
    let mut reader = BufReader::new(stream.try_clone().unwrap());
    let head = read_head(&mut reader);
    let accept_ok = head.starts_with("HTTP/1.1 101")
        && head.to_ascii_lowercase().contains(&format!("sec-websocket-accept: {}", KEY_ACCEPT).to_ascii_lowercase());
    println!("(0) handshake 101 + RFC test-vector accept key: {}", accept_ok);
    if !accept_ok {
        eprintln!("--- handshake response ---\n{}", head);
        fails.push("handshake".to_string());
        println!("TEST RESULT: FAIL {}", fails.join(","));
        std::process::exit(1);
    }

    let (tx, rx) = mpsc::channel::<ws::Msg>();
    let mut r_stream = reader.into_inner();
    thread::spawn(move || {
        let mut br = BufReader::new(&mut r_stream);
        loop {
            match ws::read_msg(&mut br) {
                Ok(m) => {
                    if tx.send(m).is_err() {
                        break;
                    }
                }
                Err(_) => break,
            }
        }
    });

    let mut buf: Vec<u8> = Vec::new();
    drain(&rx, &mut buf, 3.0, Some(b"$"));
    let prompt_ok = contains(&buf, b"$") || contains(&buf, b"muse");
    println!("(a) prompt received: {}", prompt_ok);
    if !prompt_ok {
        fails.push("no prompt".to_string());
    }

    buf.clear();
    send_json(&mut stream, &format!("{{\"type\":\"input\",\"data\":\"{}\"}}", json_escape("echo MUSETERM_$((40+2))\n")));
    drain(&rx, &mut buf, 3.0, Some(b"MUSETERM_42"));
    let echo_ok = contains(&buf, b"MUSETERM_42");
    println!("(b) MUSETERM_42 in output: {}", echo_ok);
    if !echo_ok {
        fails.push("echo math".to_string());
    }

    buf.clear();
    send_json(&mut stream, "{\"type\":\"input\",\"data\":\"cd /tmp\\n\"}");
    drain(&rx, &mut buf, 1.5, Some(b"$"));
    buf.clear();
    send_json(&mut stream, "{\"type\":\"input\",\"data\":\"pwd\\n\"}");
    drain(&rx, &mut buf, 3.0, Some(b"/tmp"));
    let cd_ok = contains(&buf, b"/tmp");
    println!("(c) pwd after cd /tmp: {}", cd_ok);
    if !cd_ok {
        fails.push("state persist".to_string());
    }

    buf.clear();
    send_json(&mut stream, "{\"type\":\"resize\",\"cols\":111,\"rows\":33}");
    thread::sleep(Duration::from_millis(400));
    send_json(&mut stream, "{\"type\":\"input\",\"data\":\"stty size\\n\"}");
    drain(&rx, &mut buf, 3.0, Some(b"33 111"));
    let size_ok = contains(&buf, b"33 111");
    println!("(d) stty size after resize 33x111: {}", size_ok);
    if !size_ok {
        fails.push("resize".to_string());
    }

    buf.clear();
    send_json(&mut stream, &format!("{{\"type\":\"input\",\"data\":\"{}\"}}", json_escape("printf 'X\\033[31mRED\\033[0mY\\n'\n")));
    drain(&rx, &mut buf, 3.5, None);
    let ansi_ok = contains(&buf, b"\x1b[31m") && contains(&buf, b"\x1b[0m");
    println!("(e) ANSI escapes preserved: {}", ansi_ok);
    if !ansi_ok {
        fails.push("ansi".to_string());
    }

    /* restart: shell must come back and accept input again */
    buf.clear();
    send_json(&mut stream, "{\"type\":\"restart\"}");
    drain(&rx, &mut buf, 2.0, Some(b"[restarting shell]"));
    let restart_notice = contains(&buf, b"[restarting shell]");
    buf.clear();
    send_json(&mut stream, &format!("{{\"type\":\"input\",\"data\":\"{}\"}}", json_escape("echo AFTER_RESTART\n")));
    drain(&rx, &mut buf, 3.0, Some(b"AFTER_RESTART"));
    let restart_ok = restart_notice && contains(&buf, b"AFTER_RESTART");
    println!("(g) restart notice + shell answers again: {}", restart_ok);
    if !restart_ok {
        fails.push("restart".to_string());
    }

    let _ = ws::write_masked_frame(&mut stream, ws::OP_CLOSE, &1000u16.to_be_bytes(), [0x55, 0x66, 0x77, 0x88]);
    let _ = stream.flush();
    let _ = (&mut stream).read(&mut [0u8; 1]);

    if fails.is_empty() {
        println!("TEST RESULT: ALL PASS");
    } else {
        println!("TEST RESULT: FAIL {}", fails.join(","));
        std::process::exit(1);
    }
}
