/* muse-terminal -- the Muse IDE terminal server, in Rust (std only).
 *
 * Drop-in replacement for the old /opt/muse-ide/ide/terminal-server.py:
 *   - binds 127.0.0.1:4748, rejects websocket origins other than the local IDE
 *   - one persistent `$SHELL -i` PTY per websocket connection
 *   - same JSON protocol as the page speaks: {"type":"input"|"resize"|"restart"}
 *   - shell output goes back as binary websocket frames, notices as text frames
 *   - same "[shell exited ...]" / "[restarting shell]" messages
 */

use muse_terminal::json::{self, JVal};
use muse_terminal::pty::{self, PtyShell};
use muse_terminal::ws;

use std::fs::OpenOptions;
use std::io::{BufRead, BufReader, Write};
use std::net::{TcpListener, TcpStream};
use std::os::raw::c_int;
use std::io::ErrorKind;
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;

const HOST: &str = "127.0.0.1";
const DEFAULT_PORT: u16 = 4748;
const ALLOWED_ORIGIN_HOSTS: [&str; 2] = ["127.0.0.1:4747", "localhost:4747"];
const HEADER_LIMIT: usize = 16384;

/* ---- local-time timestamps for the log ---------------------------------- */

#[repr(C)]
struct Tm {
    tm_sec: i32,
    tm_min: i32,
    tm_hour: i32,
    tm_mday: i32,
    tm_mon: i32,
    tm_year: i32,
    tm_wday: i32,
    tm_yday: i32,
    tm_isdst: i32,
    tm_gmtoff: i64,
    tm_zone: *const i8,
}

extern "C" {
    fn time(t: *mut i64) -> i64;
    fn localtime_r(t: *const i64, tm: *mut Tm) -> *mut Tm;
}

fn now_stamp() -> String {
    unsafe {
        let mut t: i64 = 0;
        time(&mut t as *mut i64);
        let mut tm = std::mem::zeroed::<Tm>();
        localtime_r(&t as *const i64, &mut tm as *mut Tm);
        format!(
            "{:04}-{:02}-{:02} {:02}:{:02}:{:02}",
            tm.tm_year + 1900,
            tm.tm_mon + 1,
            tm.tm_mday,
            tm.tm_hour,
            tm.tm_min,
            tm.tm_sec
        )
    }
}

/// Appends one line to <root>/terminal.log, silently doing nothing if the log
/// can't be opened -- same as the Python's try/except around its logger.
fn log_line(root: &str, msg: &str) {
    if let Ok(mut f) = OpenOptions::new()
        .create(true)
        .append(true)
        .open(format!("{}/terminal.log", root))
    {
        let _ = writeln!(f, "{} {}", now_stamp(), msg);
    }
}

/* ---- one terminal session ---------------------------------------------- */

struct Session {
    root: String,
    writer: Arc<Mutex<TcpStream>>,
    shell: Option<PtyShell>,
    /* Generation tells each shell's reader thread whether it is still the
     * current shell. Bumped before the old shell is killed so a stale reader's
     * EOF never prints a bogus "shell exited" notice over a fresh shell. */
    gen: Arc<AtomicU64>,
    seq: u64,
    /* Remembered across restarts: the page only sends a resize on connect, so
     * resetting to 24x80 on restart would shrink the terminal until the user
     * drags the pane again. */
    rows: u16,
    cols: u16,
}

impl Session {
    fn new(root: String, writer: Arc<Mutex<TcpStream>>) -> Session {
        Session {
            root,
            writer,
            shell: None,
            gen: Arc::new(AtomicU64::new(0)),
            seq: 0,
            rows: 24,
            cols: 80,
        }
    }

    fn send_text(&self, s: &str) {
        let mut w = self.writer.lock().unwrap_or_else(|e| e.into_inner());
        let _ = ws::write_frame(&mut *w, ws::OP_TEXT, s.as_bytes());
    }

    fn start_shell(&mut self) {
        self.seq += 1;
        let this_gen = self.seq;
        self.gen.store(this_gen, Ordering::SeqCst);
        self.stop_shell();
        match PtyShell::start(&self.root, self.rows, self.cols) {
            Ok(sh) => {
                log_line(&self.root, &format!("shell started pid={}", sh.pid));
                let master = sh.master;
                self.shell = Some(sh);
                spawn_reader(master, this_gen, self.writer.clone(), self.gen.clone());
            }
            Err(e) => {
                log_line(&self.root, &format!("shell start failed: {}", e));
                self.shell = None;
            }
        }
    }

    fn stop_shell(&mut self) {
        if let Some(mut sh) = self.shell.take() {
            sh.stop();
        }
    }

    fn shell_alive(&mut self) -> bool {
        match self.shell.as_mut() {
            Some(sh) => sh.alive(),
            None => false,
        }
    }

    fn handle_input(&mut self, data: &str) {
        if !self.shell_alive() {
            self.send_text("\r\n\x1b[35m[shell exited -- restarting]\x1b[0m\r\n");
            self.start_shell();
        }
        if let Some(sh) = self.shell.as_ref() {
            sh.write_input(data.as_bytes());
        }
    }

    fn handle_text(&mut self, raw: &str) {
        let parsed = json::parse(raw).ok();
        /* Non-JSON is treated as raw input, same as the Python's fallback. */
        let doc = match parsed {
            Some(v) if matches!(v, JVal::Obj(_)) => v,
            _ => {
                self.handle_input(raw);
                return;
            }
        };
        let typ = doc.get("type").and_then(|v| v.as_str()).unwrap_or("");
        match typ {
            "input" => {
                let data = doc.get("data").map(|v| v.to_py_str()).unwrap_or_default();
                self.handle_input(&data);
            }
            "resize" => {
                let rows = doc.get("rows").and_then(|v| v.as_i64()).unwrap_or(24);
                let cols = doc.get("cols").and_then(|v| v.as_i64()).unwrap_or(80);
                if rows <= 0 || cols <= 0 || rows > 2000 || cols > 2000 {
                    return;
                }
                self.rows = rows as u16;
                self.cols = cols as u16;
                if let Some(sh) = self.shell.as_ref() {
                    if let Err(e) = sh.resize(self.rows, self.cols) {
                        log_line(&self.root, &format!("winsize failed: {}", e));
                    }
                }
            }
            "restart" => {
                self.send_text("\r\n\x1b[35m[restarting shell]\x1b[0m\r\n");
                self.start_shell();
            }
            _ => {}
        }
    }
}

fn spawn_reader(fd: c_int, gen: u64, writer: Arc<Mutex<TcpStream>>, current_gen: Arc<AtomicU64>) {
    thread::spawn(move || {
        let mut buf = [0u8; 65536];
        let mut send_failed = false;
        loop {
            let n = unsafe { pty::read_raw(fd, buf.as_mut_ptr(), buf.len()) };
            if n > 0 {
                let mut w = writer.lock().unwrap_or_else(|e| e.into_inner());
                if ws::write_frame(&mut *w, ws::OP_BIN, &buf[..n as usize]).is_err() {
                    send_failed = true;
                    break;
                }
            } else if n < 0 && pty::is_eintr(std::io::Error::last_os_error().raw_os_error().unwrap_or(0)) {
                continue;
            } else {
                break;
            }
        }
        if !send_failed && current_gen.load(Ordering::SeqCst) == gen {
            let mut w = writer.lock().unwrap_or_else(|e| e.into_inner());
            let _ = ws::write_frame(
                &mut *w,
                ws::OP_TEXT,
                b"\r\n\x1b[35m[shell exited -- send anything to restart it]\x1b[0m\r\n",
            );
        }
        unsafe { pty::close_raw(fd) };
    });
}

/* ---- HTTP upgrade + session loop ---------------------------------------- */

fn respond_plain(stream: &mut TcpStream, status: &str, body: &str) {
    let resp = format!(
        "HTTP/1.1 {}\r\nContent-Type: text/plain\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
        status,
        body.len(),
        body
    );
    let _ = stream.write_all(resp.as_bytes());
    let _ = stream.flush();
}

fn handle_conn(mut stream: TcpStream, root: &str) {
    let _ = stream.set_nodelay(true);
    let mut reader = match stream.try_clone() {
        Ok(s) => BufReader::new(s),
        Err(_) => return,
    };

    /* Read the HTTP request head, line by line, bounded so a junk client
     * can't make us allocate forever. */
    let mut hdr: Vec<u8> = Vec::new();
    loop {
        let mut line: Vec<u8> = Vec::new();
        match reader.read_until(b'\n', &mut line) {
            Ok(0) => return,
            Ok(_) => {
                hdr.extend_from_slice(&line);
                if hdr.len() > HEADER_LIMIT {
                    return;
                }
                if line == b"\r\n" || line == b"\n" {
                    break;
                }
            }
            Err(_) => return,
        }
    }

    let text = String::from_utf8_lossy(&hdr).into_owned();
    let mut lines = text.split("\r\n");
    let reqline = lines.next().unwrap_or("");
    let mut rparts = reqline.split(' ');
    let method = rparts.next().unwrap_or("");
    let _path = rparts.next().unwrap_or("/");

    let mut upgrade = String::new();
    let mut connection = String::new();
    let mut key = String::new();
    let mut origin = String::new();
    for line in lines {
        if let Some(idx) = line.find(':') {
            let k = line[..idx].trim().to_ascii_lowercase();
            let v = line[idx + 1..].trim().to_string();
            match k.as_str() {
                "sec-websocket-key" => key = v,
                "origin" => origin = v,
                "upgrade" => upgrade = v,
                "connection" => connection = v,
                _ => {}
            }
        }
    }

    /* Origin gate: only the local IDE page may open a terminal. Absent Origin
     * (non-browser client) is allowed, exactly like the Python gate. */
    if !origin.is_empty() {
        let hostpart = origin.split("://").nth(1).unwrap_or(&origin);
        let host = hostpart.split('/').next().unwrap_or("");
        if !ALLOWED_ORIGIN_HOSTS.contains(&host) {
            log_line(root, &format!("rejected origin {:?}", origin));
            respond_plain(&mut stream, "403 Forbidden", "Forbidden: local IDE only\n");
            return;
        }
    }
    log_line(root, &format!("connection from origin={:?}", origin));

    if method != "GET" || key.is_empty() || !upgrade.eq_ignore_ascii_case("websocket") {
        respond_plain(&mut stream, "400 Bad Request", "Bad Request\n");
        return;
    }
    if !connection.to_ascii_lowercase().contains("upgrade") {
        respond_plain(&mut stream, "400 Bad Request", "Bad Request\n");
        return;
    }

    let accept = ws::accept_key(&key);
    let resp = format!(
        "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n\
         Sec-WebSocket-Accept: {}\r\n\r\n",
        accept
    );
    if stream.write_all(resp.as_bytes()).is_err() || stream.flush().is_err() {
        return;
    }

    let writer = Arc::new(Mutex::new(stream));
    let mut sess = Session::new(root.to_string(), writer.clone());
    sess.start_shell();

    loop {
        match ws::read_msg(&mut reader) {
            Ok(ws::Msg::Close) => {
                let mut w = writer.lock().unwrap_or_else(|e| e.into_inner());
                /* 1000 = normal closure */
                let _ = ws::write_frame(&mut *w, ws::OP_CLOSE, &1000u16.to_be_bytes());
                break;
            }
            Ok(ws::Msg::Ping(p)) => {
                let mut w = writer.lock().unwrap_or_else(|e| e.into_inner());
                let _ = ws::write_frame(&mut *w, ws::OP_PONG, &p);
            }
            Ok(ws::Msg::Pong(_)) => {}
            Ok(ws::Msg::Text(t)) => sess.handle_text(&t),
            Ok(ws::Msg::Binary(b)) => sess.handle_text(&String::from_utf8_lossy(&b)),
            Err(e) => {
                if e.kind() != ErrorKind::UnexpectedEof {
                    log_line(root, &format!("session error: {:?}", e));
                }
                break;
            }
        }
    }
    sess.stop_shell();
    log_line(root, "session closed");
}

fn main() {
    let mut port: u16 = std::env::var("MUSE_TERM_PORT")
        .ok()
        .and_then(|s| s.parse().ok())
        .unwrap_or(DEFAULT_PORT);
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

    let home = std::env::var("HOME").unwrap_or_else(|_| "/".to_string());
    let root = format!("{}/muse-code", home);
    let addr = format!("{}:{}", HOST, port);

    let listener = match TcpListener::bind(&addr) {
        Ok(l) => l,
        Err(e) if e.kind() == ErrorKind::AddrInUse => {
            eprintln!(
                "Muse IDE terminal server: {} is already in use -- terminal server is already running, not starting a second copy.",
                addr
            );
            std::process::exit(0);
        }
        Err(e) => {
            eprintln!("muse-terminal: bind {}: {}", addr, e);
            std::process::exit(1);
        }
    };
    println!("Muse IDE terminal server on {} root={}", addr, root);
    let _ = std::io::stdout().flush();
    log_line(&root, &format!("terminal server listening on {}", addr));

    for conn in listener.incoming() {
        match conn {
            Ok(stream) => {
                let root = root.clone();
                thread::spawn(move || handle_conn(stream, &root));
            }
            Err(_) => continue,
        }
    }
}
